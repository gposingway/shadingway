// shadingway/ffxiv/seed_loader.cpp

#include "pch.h"
#include "seed_loader.h"

#include "../core/logging.h"

#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>

namespace shadingway::ffxiv {

namespace {

constexpr const char* kShadingwaySeedFilename = "shadingway-seed-hashes.ini";
constexpr const char* kRestIniFilename        = "ReshadeEffectShaderToggler.ini";

// Atomic-swap globals. Render-thread readers grab a shared_ptr snapshot;
// load_seed swaps a new map in atomically.
std::atomic<std::shared_ptr<const std::unordered_map<uint32_t, GroupId>>> g_pixel_map;
std::atomic<std::shared_ptr<const std::unordered_map<uint32_t, GroupId>>> g_compute_map;

std::mutex      g_seed_mutex;
SeedStats       g_last_stats;

// Trim whitespace + carriage returns from both ends. REST INIs use
// CRLF line endings; strip trailing \r explicitly.
std::string trim(std::string s) {
    auto is_ws = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && is_ws(s.front())) s.erase(s.begin());
    while (!s.empty() && is_ws(s.back()))  s.pop_back();
    return s;
}

std::string iso_now() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto t   = system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

// Map REST INI group name (the `Name=` value of `[GroupN]`) to our
// GroupId enum. REST-FFXIV uses these names:
//   Group 0 - MotionVectors
//   Group 1 - Normals
//   Group 2 - UI
//   Group 3 - DecalNormals
//   Group 4 - Material
//   Group 5 - Transforms
//   Group 6 - UI_2
//   Group 7 - BeforeWaterEnvFogEffects
//   Group 8 - BeforeEffects
//   Group 9 - DecalNormalsWaterOnly
// Case-insensitive comparison so casing drift in the INI doesn't break
// the mapping.
GroupId resolve_group_by_name(std::string_view name) {
    auto lc = std::string(name);
    for (auto& c : lc) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lc == "motionvectors")              return GroupId::MotionVectors;
    if (lc == "normals")                    return GroupId::Normals;
    if (lc == "ui")                         return GroupId::UI;
    if (lc == "decalnormals")               return GroupId::DecalNormals;
    if (lc == "material")                   return GroupId::Material;
    if (lc == "transforms")                 return GroupId::Transforms;
    if (lc == "ui_2" || lc == "ui2")        return GroupId::UI_2;
    if (lc == "beforewaterenvfogeffects")   return GroupId::BeforeWaterEnvFogEffects;
    if (lc == "beforeeffects")              return GroupId::BeforeEffects;
    if (lc == "decalnormalswateronly")      return GroupId::DecalNormalsWaterOnly;
    return GroupId::None;
}

// REST INI section header — `[Group5_PixelShaders]` style. We extract
// the group number and the kind (pixel/compute/constants/root).
enum class SectionKind {
    Unknown,
    GroupRoot,     // [GroupN]
    PixelShaders,  // [GroupN_PixelShaders]
    ComputeShaders,// [GroupN_ComputeShaders]
    Constants,     // [GroupN_Constants] — ignored here, future enrichment
};

struct SectionId {
    SectionKind kind = SectionKind::Unknown;
    int         group_number = -1;
};

SectionId parse_section_header(std::string_view header) {
    // header is e.g. "Group5_PixelShaders" (brackets already stripped)
    SectionId out;
    if (header.size() < 6) return out;
    if (header.substr(0, 5) != "Group") return out;
    // After "Group", grab the number.
    std::size_t i = 5;
    int num = 0;
    while (i < header.size() && std::isdigit(static_cast<unsigned char>(header[i]))) {
        num = num * 10 + (header[i] - '0');
        ++i;
    }
    if (i == 5) return out; // no digits
    out.group_number = num;

    if (i == header.size()) {
        out.kind = SectionKind::GroupRoot;
        return out;
    }
    if (header[i] != '_') return out;
    auto suffix = header.substr(i + 1);
    if      (suffix == "PixelShaders")   out.kind = SectionKind::PixelShaders;
    else if (suffix == "ComputeShaders") out.kind = SectionKind::ComputeShaders;
    else if (suffix == "Constants")      out.kind = SectionKind::Constants;
    return out;
}

struct ParsedInI {
    // group_number → GroupId derived from [GroupN] Name=
    std::unordered_map<int, GroupId>      group_id_by_number;
    // group_number → list of pixel hashes
    std::unordered_map<int, std::vector<uint32_t>> pixel_hashes;
    // group_number → list of compute hashes
    std::unordered_map<int, std::vector<uint32_t>> compute_hashes;
    std::vector<std::string>              warnings;
};

ParsedInI parse_rest_ini(const std::filesystem::path& path) {
    ParsedInI out;
    std::ifstream in(path);
    if (!in) {
        out.warnings.push_back("seed_loader: could not open " + path.string());
        return out;
    }

    SectionId       current;
    std::string     line;
    int             line_no = 0;

    while (std::getline(in, line)) {
        ++line_no;
        line = trim(line);
        if (line.empty()) continue;
        if (line.front() == ';' || line.front() == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            const std::string header(line.begin() + 1, line.end() - 1);
            current = parse_section_header(header);
            continue;
        }

        // Key=Value lines. Only relevant ones interpreted.
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key   = trim(line.substr(0, eq));
        const std::string value = trim(line.substr(eq + 1));

        if (current.kind == SectionKind::GroupRoot) {
            if (key == "Name") {
                const auto g = resolve_group_by_name(value);
                if (g != GroupId::None) {
                    out.group_id_by_number[current.group_number] = g;
                } else {
                    out.warnings.push_back("seed_loader: unknown group name '" + value +
                                           "' at line " + std::to_string(line_no));
                }
            }
        } else if (current.kind == SectionKind::PixelShaders ||
                   current.kind == SectionKind::ComputeShaders) {
            // Lines like "ShaderHash0=391640091". Reject AmountHashes.
            if (key.rfind("ShaderHash", 0) != 0) continue;
            uint32_t hash = 0;
            try {
                hash = static_cast<uint32_t>(std::stoul(value));
            } catch (...) {
                out.warnings.push_back("seed_loader: invalid hash '" + value +
                                       "' at line " + std::to_string(line_no));
                continue;
            }
            auto& vec = (current.kind == SectionKind::PixelShaders)
                            ? out.pixel_hashes[current.group_number]
                            : out.compute_hashes[current.group_number];
            vec.push_back(hash);
        }
        // Constants section: ignored in seed_loader. The rest_alias_registry
        // already has its own ingestion path; future enrichment can pull
        // here too.
    }
    return out;
}

// Convert a ParsedInI into the two crc32 → GroupId maps. Warnings from
// the parser propagate to SeedStats.
void install_from_parsed(const ParsedInI&      parsed,
                         SeedSource             source,
                         const std::filesystem::path& source_path,
                         SeedStats&             stats_out) {
    auto pix = std::make_shared<std::unordered_map<uint32_t, GroupId>>();
    auto cs  = std::make_shared<std::unordered_map<uint32_t, GroupId>>();

    for (const auto& [group_num, hashes] : parsed.pixel_hashes) {
        const auto it = parsed.group_id_by_number.find(group_num);
        if (it == parsed.group_id_by_number.end()) {
            stats_out.warnings.push_back("seed_loader: pixel hashes in [Group" +
                std::to_string(group_num) +
                "_PixelShaders] but no Name= declared in [Group" +
                std::to_string(group_num) + "] — skipped");
            continue;
        }
        const auto gid = it->second;
        for (auto h : hashes) {
            // Last-writer-wins — matches the previous unordered_map semantics
            // where Material entries can shadow Normals on collision.
            (*pix)[h] = gid;
        }
        stats_out.per_group_count[static_cast<int>(gid)] += hashes.size();
    }
    for (const auto& [group_num, hashes] : parsed.compute_hashes) {
        const auto it = parsed.group_id_by_number.find(group_num);
        if (it == parsed.group_id_by_number.end()) {
            stats_out.warnings.push_back("seed_loader: compute hashes in [Group" +
                std::to_string(group_num) +
                "_ComputeShaders] but no Name= declared — skipped");
            continue;
        }
        const auto gid = it->second;
        for (auto h : hashes) {
            (*cs)[h] = gid;
        }
        stats_out.per_group_count[static_cast<int>(gid)] += hashes.size();
    }

    stats_out.source                 = source;
    stats_out.source_path            = source_path;
    stats_out.pixel_hashes_loaded    = pix->size();
    stats_out.compute_hashes_loaded  = cs->size();
    stats_out.groups_present         = parsed.group_id_by_number.size();
    stats_out.warnings.insert(stats_out.warnings.end(),
                              parsed.warnings.begin(), parsed.warnings.end());
    stats_out.loaded_at_iso          = iso_now();

    g_pixel_map.store(std::move(pix), std::memory_order_release);
    g_compute_map.store(std::move(cs), std::memory_order_release);
}

void install_from_embedded(SeedStats& stats_out) {
    const auto& embed_pix = embedded_pixel_hashes();
    const auto& embed_cs  = embedded_compute_hashes();

    auto pix = std::make_shared<std::unordered_map<uint32_t, GroupId>>(embed_pix);
    auto cs  = std::make_shared<std::unordered_map<uint32_t, GroupId>>(embed_cs);

    // Bucket by group for per_group_count.
    std::unordered_map<int, std::size_t> per;
    for (const auto& [h, g] : *pix) per[static_cast<int>(g)] += 1;
    for (const auto& [h, g] : *cs)  per[static_cast<int>(g)] += 1;

    stats_out.source                 = SeedSource::Embedded;
    stats_out.source_path            = std::filesystem::path{};
    stats_out.pixel_hashes_loaded    = pix->size();
    stats_out.compute_hashes_loaded  = cs->size();
    stats_out.groups_present         = per.size();
    stats_out.per_group_count        = std::move(per);
    stats_out.loaded_at_iso          = iso_now();

    g_pixel_map.store(std::move(pix), std::memory_order_release);
    g_compute_map.store(std::move(cs), std::memory_order_release);
}

} // namespace

const char* seed_source_name(SeedSource s) {
    switch (s) {
        case SeedSource::None:           return "none";
        case SeedSource::Embedded:       return "embedded";
        case SeedSource::ShadingwayIni:  return "shadingway_ini";
        case SeedSource::RestIni:        return "rest_ini";
    }
    return "unknown";
}

SeedStats load_seed() {
    std::lock_guard<std::mutex> lock(g_seed_mutex);
    SeedStats stats;

    // Probe the candidate file paths, in order. Files are resolved
    // relative to CWD (= the FFXIV game directory where shadingway.addon
    // lives). std::filesystem::absolute() ensures we get an absolute
    // path for logging/UI.
    const auto sw_path   = std::filesystem::absolute(kShadingwaySeedFilename);
    const auto rest_path = std::filesystem::absolute(kRestIniFilename);

    if (std::filesystem::exists(sw_path)) {
        const auto parsed = parse_rest_ini(sw_path);
        if (!parsed.pixel_hashes.empty() || !parsed.compute_hashes.empty()) {
            install_from_parsed(parsed, SeedSource::ShadingwayIni, sw_path, stats);
            ::shadingway::logging::info(std::format(
                "seed_loader: loaded {} pixel + {} compute hashes from {}",
                stats.pixel_hashes_loaded, stats.compute_hashes_loaded,
                sw_path.string()));
            g_last_stats = stats;
            return stats;
        } else {
            stats.warnings.push_back("seed_loader: " + sw_path.string() +
                                     " present but parsed to empty; falling through");
        }
    }

    if (std::filesystem::exists(rest_path)) {
        const auto parsed = parse_rest_ini(rest_path);
        if (!parsed.pixel_hashes.empty() || !parsed.compute_hashes.empty()) {
            install_from_parsed(parsed, SeedSource::RestIni, rest_path, stats);
            ::shadingway::logging::info(std::format(
                "seed_loader: loaded {} pixel + {} compute hashes from REST INI {}",
                stats.pixel_hashes_loaded, stats.compute_hashes_loaded,
                rest_path.string()));
            g_last_stats = stats;
            return stats;
        } else {
            stats.warnings.push_back("seed_loader: " + rest_path.string() +
                                     " present but parsed to empty; falling through");
        }
    }

    install_from_embedded(stats);
    ::shadingway::logging::info(std::format(
        "seed_loader: no INI found; using embedded fallback ({} pixel + {} compute hashes)",
        stats.pixel_hashes_loaded, stats.compute_hashes_loaded));
    g_last_stats = stats;
    return stats;
}

SeedStats current_seed_stats() {
    std::lock_guard<std::mutex> lock(g_seed_mutex);
    return g_last_stats;
}

// --- Map accessors (replace the previous build_pixel_map / build_compute_map) ---
//
// These are called by resolve_pixel_hash / resolve_compute_hash and by
// the HTTP API enumeration endpoints. Pointer reads are atomic; the
// caller dereferences a stable snapshot.

const std::unordered_map<uint32_t, GroupId>& known_pixel_hashes() {
    auto snap = g_pixel_map.load(std::memory_order_acquire);
    if (!snap) {
        // First access before load_seed(): silently install embedded.
        // Safe because the embedded data is always available at link time.
        SeedStats discarded;
        install_from_embedded(discarded);
        snap = g_pixel_map.load(std::memory_order_acquire);
    }
    return *snap;
}

const std::unordered_map<uint32_t, GroupId>& known_compute_hashes() {
    auto snap = g_compute_map.load(std::memory_order_acquire);
    if (!snap) {
        SeedStats discarded;
        install_from_embedded(discarded);
        snap = g_compute_map.load(std::memory_order_acquire);
    }
    return *snap;
}

GroupId resolve_pixel_hash(uint32_t crc32) {
    const auto& m = known_pixel_hashes();
    const auto it = m.find(crc32);
    return (it == m.end()) ? GroupId::None : it->second;
}

GroupId resolve_compute_hash(uint32_t crc32) {
    const auto& m = known_compute_hashes();
    const auto it = m.find(crc32);
    return (it == m.end()) ? GroupId::None : it->second;
}

std::size_t total_known_pixel_hashes() { return known_pixel_hashes().size(); }
std::size_t total_known_compute_hashes() { return known_compute_hashes().size(); }

} // namespace shadingway::ffxiv
