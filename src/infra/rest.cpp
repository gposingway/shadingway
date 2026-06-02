// shadingway/src/infra/rest.cpp

#include "pch.h"

#include "rest.h"

#include "addon_paths.h"
#include "logging.h"
#include "sha256.h"
#include "state_repository.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace shadingway::infra {

const char* seed_source_name(SeedLoadResult::Source s) {
    switch (s) {
        case SeedLoadResult::Source::None:          return "none";
        case SeedLoadResult::Source::ShadingwayIni: return "shadingway_ini";
        case SeedLoadResult::Source::RestIni:       return "rest_ini";
        case SeedLoadResult::Source::Embedded:      return "embedded";
    }
    return "unknown";
}

namespace {

constexpr const char* kShadingwaySeed = "shadingway-seed-hashes.ini";
constexpr const char* kRestIni        = "ReshadeEffectShaderToggler.ini";
constexpr const char* kRestAddon64    = "ReshadeEffectShaderToggler.addon64";
constexpr const char* kRestAddon32    = "ReshadeEffectShaderToggler.addon";

// REST INI section header: [Group5_PixelShaders] / [Group5] / [Group5_Constants]
enum class SectionKind { Unknown, GroupRoot, PixelShaders, ComputeShaders };

struct SectionId { SectionKind kind = SectionKind::Unknown; int group_number = -1; };

SectionId parse_section_header(std::string_view header) {
    SectionId out;
    if (header.substr(0, 5) != "Group") return out;
    std::size_t i = 5;
    int num = 0;
    while (i < header.size() && std::isdigit(static_cast<unsigned char>(header[i]))) {
        num = num * 10 + (header[i] - '0');
        ++i;
    }
    if (i == 5) return out;
    out.group_number = num;

    if (i == header.size())  { out.kind = SectionKind::GroupRoot; return out; }
    if (header[i] != '_')    return out;
    const auto suffix = header.substr(i + 1);
    if      (suffix == "PixelShaders")   out.kind = SectionKind::PixelShaders;
    else if (suffix == "ComputeShaders") out.kind = SectionKind::ComputeShaders;
    return out;
}

std::string trim(std::string s) {
    auto is_ws = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && is_ws(s.front())) s.erase(s.begin());
    while (!s.empty() && is_ws(s.back()))  s.pop_back();
    return s;
}

std::optional<domain::ShaderGroup> resolve_group_by_name(std::string_view name) {
    // Normalise: lowercase, drop ANY non-alphanumeric character so we
    // tolerate REST's actual INI strings ("Motion vectors",
    // "Decal normals (water only)", "Before: Water, Env fog, Effects",
    // …) instead of forcing the file to be hand-edited.
    std::string lc;
    lc.reserve(name.size());
    for (char ch : name) {
        const auto uc = static_cast<unsigned char>(ch);
        if (std::isalnum(uc)) lc.push_back(static_cast<char>(std::tolower(uc)));
    }
    if (lc == "motionvectors")            return domain::ShaderGroup::MotionVectors;
    if (lc == "normals")                  return domain::ShaderGroup::Normals;
    if (lc == "ui")                       return domain::ShaderGroup::UI;
    if (lc == "decalnormals")             return domain::ShaderGroup::DecalNormals;
    if (lc == "material")                 return domain::ShaderGroup::Material;
    if (lc == "transforms")               return domain::ShaderGroup::Transforms;
    if (lc == "ui2")                      return domain::ShaderGroup::UI_2;
    if (lc == "beforewaterenvfogeffects") return domain::ShaderGroup::BeforeWaterEnvFogEffects;
    if (lc == "beforeeffects")            return domain::ShaderGroup::BeforeEffects;
    if (lc == "decalnormalswateronly")    return domain::ShaderGroup::DecalNormalsWaterOnly;
    return std::nullopt;
}

// v0.30.39: deterministic fingerprint of a seed table — hex SHA-256
// over a canonical text form. Sort by crc32 so reordering inside the
// INI doesn't change the hash. group_name() is the canonical string;
// renaming a group is intentionally a breaking change (it invalidates
// every user's cached classifications because the persisted "group"
// value is also stored as a string).
std::string fingerprint_seed_maps(
    const std::unordered_map<uint32_t, domain::ShaderGroup>& pixel,
    const std::unordered_map<uint32_t, domain::ShaderGroup>& compute) {
    if (pixel.empty() && compute.empty()) return {};
    auto emit_sorted = [](const std::unordered_map<uint32_t, domain::ShaderGroup>& m,
                          const char* tag, std::string& buf) {
        std::vector<std::pair<uint32_t, domain::ShaderGroup>> sorted(m.begin(), m.end());
        std::sort(sorted.begin(), sorted.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& [crc, group] : sorted) {
            buf += tag;
            buf += '=';
            buf += std::to_string(crc);
            buf += ':';
            buf += domain::group_name(group);
            buf += '\n';
        }
    };
    std::string canonical;
    canonical.reserve((pixel.size() + compute.size()) * 24);
    emit_sorted(pixel,   "p", canonical);
    emit_sorted(compute, "c", canonical);
    return pipeline::to_hex(pipeline::sha256(
        reinterpret_cast<const uint8_t*>(canonical.data()), canonical.size()));
}

void parse_rest_ini_stream(std::istream& in, SeedLoadResult& out) {
    std::unordered_map<int, domain::ShaderGroup>      group_id_by_number;
    std::unordered_map<int, std::vector<uint32_t>>    pixel_lists;
    std::unordered_map<int, std::vector<uint32_t>>    compute_lists;

    SectionId current;
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line.front() == ';' || line.front() == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            current = parse_section_header(std::string_view(line).substr(1, line.size() - 2));
            continue;
        }
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const auto key   = trim(line.substr(0, eq));
        const auto value = trim(line.substr(eq + 1));

        if (current.kind == SectionKind::GroupRoot) {
            if (key == "Name") {
                if (const auto g = resolve_group_by_name(value); g.has_value())
                    group_id_by_number[current.group_number] = *g;
            }
        } else if (current.kind == SectionKind::PixelShaders ||
                   current.kind == SectionKind::ComputeShaders) {
            if (key.rfind("ShaderHash", 0) != 0) continue;
            uint32_t hash = 0;
            try { hash = static_cast<uint32_t>(std::stoul(value)); }
            catch (...) { continue; }
            auto& vec = (current.kind == SectionKind::PixelShaders)
                            ? pixel_lists[current.group_number]
                            : compute_lists[current.group_number];
            vec.push_back(hash);
        }
    }

    for (const auto& [num, hashes] : pixel_lists) {
        const auto it = group_id_by_number.find(num);
        if (it == group_id_by_number.end()) continue;
        for (auto h : hashes) out.pixel_hashes[h] = it->second;
    }
    for (const auto& [num, hashes] : compute_lists) {
        const auto it = group_id_by_number.find(num);
        if (it == group_id_by_number.end()) continue;
        for (auto h : hashes) out.compute_hashes[h] = it->second;
    }
}

SeedLoadResult parse_rest_ini(const std::filesystem::path& path,
                              SeedLoadResult::Source source) {
    SeedLoadResult out;
    out.source      = source;
    out.source_path = path;

    std::ifstream in(path);
    if (!in) {
        out.warnings.push_back("could not open " + path.string());
        return out;
    }
    parse_rest_ini_stream(in, out);
    out.fingerprint = fingerprint_seed_maps(out.pixel_hashes, out.compute_hashes);
    return out;
}

} // namespace

namespace {
RestPresence g_last_rest_presence;
}

namespace {

// Resolve a configured override:
//   "" → default (addon_dir / fallback_filename)
//   absolute path → use as-is
//   relative path → addon_dir / path
std::filesystem::path resolve_override(const std::string& override_value,
                                       const char* fallback_filename) {
    if (override_value.empty()) return addon_path_for(fallback_filename);
    std::filesystem::path p(override_value);
    if (p.is_absolute()) return p;
    return addon_directory().empty() ? p : (addon_directory() / p);
}

} // namespace

RestPresence detect_rest() {
    const auto cfg = state_repository().configuration();

    RestPresence out;

    // Configured REST addon override wins if set; otherwise try both 64/32 filenames in addon dir.
    if (!cfg.rest_addon_path().empty()) {
        const auto p = resolve_override(cfg.rest_addon_path(), kRestAddon64);
        if (std::filesystem::exists(p)) { out.detected = true; out.addon_path = p; }
    } else {
        const auto addon64 = addon_path_for(kRestAddon64);
        const auto addon32 = addon_path_for(kRestAddon32);
        if (!addon64.empty() && std::filesystem::exists(addon64)) {
            out.detected = true;
            out.addon_path = addon64;
        } else if (!addon32.empty() && std::filesystem::exists(addon32)) {
            out.detected = true;
            out.addon_path = addon32;
        }
    }
    if (out.detected) {
        const auto ini = resolve_override(cfg.rest_ini_path(), kRestIni);
        if (!ini.empty() && std::filesystem::exists(ini)) out.ini_path = ini;
    }
    g_last_rest_presence = out;
    return out;
}

const RestPresence& cached_rest_presence() { return g_last_rest_presence; }

SeedLoadResult parse_seed_text(const std::string& ini_text,
                                SeedLoadResult::Source source) {
    SeedLoadResult out;
    out.source = source;
    std::istringstream in(ini_text);
    parse_rest_ini_stream(in, out);
    out.fingerprint = fingerprint_seed_maps(out.pixel_hashes, out.compute_hashes);
    return out;
}

SeedLoadResult load_seed() {
    const auto cfg = state_repository().configuration();

    std::vector<std::filesystem::path> attempted;

    // Resolution order:
    //   1. configured seed_ini_path override (or default shadingway INI)
    //   2. configured rest_ini_path override (or default REST INI)
    const auto sw   = resolve_override(cfg.seed_ini_path(), kShadingwaySeed);
    if (!sw.empty()) attempted.push_back(sw);
    if (!sw.empty() && std::filesystem::exists(sw)) {
        auto r = parse_rest_ini(sw, SeedLoadResult::Source::ShadingwayIni);
        if (!r.pixel_hashes.empty() || !r.compute_hashes.empty()) {
            r.attempted_paths = std::move(attempted);
            ::shadingway::logging::info(
                "rest: loaded " + std::to_string(r.pixel_hashes.size()) + " pixel + " +
                std::to_string(r.compute_hashes.size()) + " compute seed hashes from " +
                sw.string());
            return r;
        }
    }

    const auto rest = resolve_override(cfg.rest_ini_path(), kRestIni);
    if (!rest.empty()) attempted.push_back(rest);
    if (!rest.empty() && std::filesystem::exists(rest)) {
        auto r = parse_rest_ini(rest, SeedLoadResult::Source::RestIni);
        if (!r.pixel_hashes.empty() || !r.compute_hashes.empty()) {
            r.attempted_paths = std::move(attempted);
            ::shadingway::logging::info(
                "rest: loaded " + std::to_string(r.pixel_hashes.size()) + " pixel + " +
                std::to_string(r.compute_hashes.size()) + " compute seed hashes from REST INI " +
                rest.string());
            return r;
        }
    }

    SeedLoadResult empty;
    empty.source = SeedLoadResult::Source::None;
    empty.attempted_paths = std::move(attempted);
    std::string tried;
    for (const auto& p : empty.attempted_paths) {
        if (!tried.empty()) tried += "; ";
        tried += p.string();
    }
    ::shadingway::logging::info(
        std::string("rest: no seed INI found (tried: ") + tried +
        "); classification will rely on Layer-2 signatures alone");
    return empty;
}

} // namespace shadingway::infra
