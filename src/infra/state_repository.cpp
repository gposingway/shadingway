#include "pch.h"
// shadingway/src/infra/state_repository.cpp

#include "state_repository.h"

#include "addon_paths.h"
#include "logging.h"
#include "sha256.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>

namespace shadingway::infra {

namespace {
constexpr const char* kStateFilename = "shadingway-state.json";
} // namespace

std::string StateRepository::sha_key(const pipeline::Sha256Digest& sha) {
    return pipeline::to_hex(sha);
}

std::filesystem::path StateRepository::file_path() const {
    auto p = addon_path_for(kStateFilename);
    if (!p.empty()) return p;
    // Fallback only if the addon module wasn't resolved (test harness,
    // not a real game session).
    return std::filesystem::absolute(kStateFilename);
}

// ── Lifecycle ──

namespace {

// Lightweight JSON serialisation. Mirrors src/api/server.cpp's
// to_json helpers but lives here because the repository owns
// persistence; the API just reads off snapshots. Keeping them
// separate avoids leaking nlohmann::json into the public domain
// headers.

nlohmann::json configuration_to_json(const domain::Configuration& c) {
    return {
        {"enabled",                  c.enabled()},
        {"seed_ini_path",            c.seed_ini_path()},
        {"rest_ini_path",            c.rest_ini_path()},
        {"rest_addon_path",          c.rest_addon_path()},
        {"publishing_mode_override", domain::publishing_mode_override_name(c.publishing_mode_override())},
        {"debug_logging",            c.debug_logging()},
        {"ui_bypass_enabled",        c.ui_bypass_enabled()},
    };
}

void configuration_from_json(const nlohmann::json& j, domain::Configuration& c) {
    if (j.contains("enabled") && j["enabled"].is_boolean())
        c.set_enabled(j["enabled"].get<bool>());
    if (j.contains("seed_ini_path") && j["seed_ini_path"].is_string())
        c.set_seed_ini_path(j["seed_ini_path"].get<std::string>());
    if (j.contains("rest_ini_path") && j["rest_ini_path"].is_string())
        c.set_rest_ini_path(j["rest_ini_path"].get<std::string>());
    if (j.contains("rest_addon_path") && j["rest_addon_path"].is_string())
        c.set_rest_addon_path(j["rest_addon_path"].get<std::string>());
    if (j.contains("publishing_mode_override") && j["publishing_mode_override"].is_string())
        c.set_publishing_mode_override(
            domain::parse_publishing_mode_override(j["publishing_mode_override"].get<std::string>()));
    if (j.contains("debug_logging") && j["debug_logging"].is_boolean())
        c.set_debug_logging(j["debug_logging"].get<bool>());
    if (j.contains("ui_bypass_enabled") && j["ui_bypass_enabled"].is_boolean())
        c.set_ui_bypass_enabled(j["ui_bypass_enabled"].get<bool>());
}

// ── GroupSignature persistence ────────────────────────────────────────
//
// Mirror of the predicate structure to/from JSON. Kept here (instead
// of in server.cpp's to_json helpers) because state_repository owns
// persistence; the API just reads off snapshots.

const char* shader_type_req_name(infra::ShaderTypeRequirement r) {
    switch (r) {
        case infra::ShaderTypeRequirement::Any:     return "any";
        case infra::ShaderTypeRequirement::Pixel:   return "pixel";
        case infra::ShaderTypeRequirement::Compute: return "compute";
    }
    return "any";
}
infra::ShaderTypeRequirement parse_shader_type_req(const std::string& s) {
    if (s == "pixel")   return infra::ShaderTypeRequirement::Pixel;
    if (s == "compute") return infra::ShaderTypeRequirement::Compute;
    return infra::ShaderTypeRequirement::Any;
}

pipeline::DxbcComponentType parse_component_type(const std::string& s) {
    if (s == "uint")  return pipeline::DxbcComponentType::UInt32;
    if (s == "sint")  return pipeline::DxbcComponentType::SInt32;
    if (s == "float") return pipeline::DxbcComponentType::Float32;
    return pipeline::DxbcComponentType::Unknown;
}

nlohmann::json signature_to_json(const infra::GroupSignature& sig) {
    nlohmann::json req_out = nlohmann::json::array();
    for (const auto& p : sig.required_outputs) req_out.push_back({
        {"semantic_name",  p.semantic_name},
        {"register_index", p.register_index},
        {"component_mask", p.component_mask},
        {"component_type", pipeline::component_type_name(p.component_type)},
        {"label",          p.label},
    });
    nlohmann::json req_in = nlohmann::json::array();
    for (const auto& p : sig.required_inputs) req_in.push_back({
        {"semantic_name",  p.semantic_name},
        {"register_index", p.register_index},
        {"label",          p.label},
    });
    nlohmann::json doc = {
        {"name",              sig.name},
        {"group",             domain::group_name(sig.group)},
        {"rationale",         sig.rationale},
        {"shader_type",       shader_type_req_name(sig.shader_type)},
        {"confidence",        sig.confidence},
        {"min_bytecode_size", sig.min_bytecode_size},
        {"max_bytecode_size", sig.max_bytecode_size},
        {"required_outputs",  req_out},
        {"required_inputs",   req_in},
    };
    if (sig.exact_output_count) doc["exact_output_count"] = *sig.exact_output_count;
    if (sig.min_output_count)   doc["min_output_count"]   = *sig.min_output_count;
    if (sig.max_output_count)   doc["max_output_count"]   = *sig.max_output_count;
    if (sig.min_input_count)    doc["min_input_count"]    = *sig.min_input_count;
    if (sig.max_input_count)    doc["max_input_count"]    = *sig.max_input_count;
    return doc;
}

infra::GroupSignature signature_from_json(const nlohmann::json& j) {
    infra::GroupSignature sig;
    if (j.contains("name") && j["name"].is_string()) sig.name = j["name"].get<std::string>();
    if (j.contains("group") && j["group"].is_string()) {
        if (const auto g = domain::parse_group(j["group"].get<std::string>()); g.has_value())
            sig.group = *g;
    }
    if (j.contains("rationale") && j["rationale"].is_string()) sig.rationale = j["rationale"].get<std::string>();
    if (j.contains("shader_type") && j["shader_type"].is_string())
        sig.shader_type = parse_shader_type_req(j["shader_type"].get<std::string>());
    if (j.contains("confidence") && j["confidence"].is_number_integer())
        sig.confidence = j["confidence"].get<int>();
    if (j.contains("min_bytecode_size") && j["min_bytecode_size"].is_number_integer())
        sig.min_bytecode_size = j["min_bytecode_size"].get<std::size_t>();
    if (j.contains("max_bytecode_size") && j["max_bytecode_size"].is_number_integer())
        sig.max_bytecode_size = j["max_bytecode_size"].get<std::size_t>();
    if (j.contains("exact_output_count") && j["exact_output_count"].is_number_integer())
        sig.exact_output_count = j["exact_output_count"].get<std::size_t>();
    if (j.contains("min_output_count") && j["min_output_count"].is_number_integer())
        sig.min_output_count = j["min_output_count"].get<std::size_t>();
    if (j.contains("max_output_count") && j["max_output_count"].is_number_integer())
        sig.max_output_count = j["max_output_count"].get<std::size_t>();
    if (j.contains("min_input_count") && j["min_input_count"].is_number_integer())
        sig.min_input_count = j["min_input_count"].get<std::size_t>();
    if (j.contains("max_input_count") && j["max_input_count"].is_number_integer())
        sig.max_input_count = j["max_input_count"].get<std::size_t>();

    if (j.contains("required_outputs") && j["required_outputs"].is_array()) {
        for (const auto& p : j["required_outputs"]) {
            infra::OutputPredicate op;
            if (p.contains("semantic_name") && p["semantic_name"].is_string()) op.semantic_name = p["semantic_name"];
            if (p.contains("register_index") && p["register_index"].is_number_integer()) op.register_index = p["register_index"];
            if (p.contains("component_mask") && p["component_mask"].is_number_integer()) op.component_mask = p["component_mask"];
            if (p.contains("component_type") && p["component_type"].is_string())
                op.component_type = parse_component_type(p["component_type"].get<std::string>());
            if (p.contains("label") && p["label"].is_string()) op.label = p["label"];
            sig.required_outputs.push_back(std::move(op));
        }
    }
    if (j.contains("required_inputs") && j["required_inputs"].is_array()) {
        for (const auto& p : j["required_inputs"]) {
            infra::InputPredicate ip;
            if (p.contains("semantic_name") && p["semantic_name"].is_string()) ip.semantic_name = p["semantic_name"];
            if (p.contains("register_index") && p["register_index"].is_number_integer()) ip.register_index = p["register_index"];
            if (p.contains("label") && p["label"].is_string()) ip.label = p["label"];
            sig.required_inputs.push_back(std::move(ip));
        }
    }
    return sig;
}

nlohmann::json shader_to_json(const domain::Shader& s) {
    nlohmann::json features;
    features["valid"]         = s.features().valid;
    features["bytecode_size"] = s.features().bytecode_size;
    // inputs/outputs are intentionally NOT persisted — they're
    // recoverable from the live pipeline. Persisting only what's
    // canonical (id + classification + observation).
    return {
        {"sha256",     pipeline::to_hex(s.id().sha256)},
        {"crc32",      s.id().crc32},
        {"is_compute", s.id().is_compute},
        {"features",   features},
        {"classification", {
            {"group",      domain::group_name(s.classification().group)},
            {"provenance", domain::provenance_name(s.classification().provenance)},
            {"confidence", s.classification().confidence},
            {"evidence",   s.classification().evidence},
        }},
        {"observation", {
            {"bind_count",       s.observation().bind_count},
            {"first_seen_frame", s.observation().first_seen_frame},
            {"last_seen_frame",  s.observation().last_seen_frame},
        }},
    };
}

nlohmann::json session_to_json(const domain::Session& s) {
    // v0.30.35: removed the "training" block (TrainingState was inert
    // at runtime — see session.h). Activity / counters / frame_index
    // are still written so external tooling that reads the file mid-
    // session sees plausible values, but session_from_json ignores
    // them on load — they're runtime state, not persistence.
    return {
        {"activity",        domain::activity_name(s.activity())},
        {"publishing_mode", domain::publishing_mode_name(s.publishing_mode())},
        {"target", {
            {"exe_filename",    s.target().exe_filename},
            {"exe_path",        s.target().exe_path},
            {"file_version",    s.target().file_version},
            {"product_version", s.target().product_version},
        }},
        {"counters", {
            {"presents",   s.counters().presents},
            {"draws",      s.counters().draws},
            {"dispatches", s.counters().dispatches},
            {"pipelines",  s.counters().pipelines},
        }},
        {"frame_index", s.frame_index()},
    };
}

void session_from_json(const nlohmann::json& j, domain::Session& session) {
    domain::GameTarget t;
    if (j.contains("target") && j["target"].is_object()) {
        const auto& tj = j["target"];
        if (tj.contains("exe_filename")    && tj["exe_filename"].is_string())    t.exe_filename    = tj["exe_filename"];
        if (tj.contains("exe_path")        && tj["exe_path"].is_string())        t.exe_path        = tj["exe_path"];
        if (tj.contains("file_version")    && tj["file_version"].is_string())    t.file_version    = tj["file_version"];
        if (tj.contains("product_version") && tj["product_version"].is_string()) t.product_version = tj["product_version"];
    }
    session.set_target(std::move(t));

    // Legacy "training" block (v0.30.34 and earlier) is silently
    // dropped — nothing to restore now that TrainingState is gone.
    // Activity / counters / frame_index are runtime state — not
    // restored from disk. The next session boots fresh in
    // Bootstrapping.
}

domain::Shader shader_from_json(const nlohmann::json& j) {
    domain::ShaderId id;
    if (j.contains("sha256") && j["sha256"].is_string())
        pipeline::from_hex(j["sha256"].get<std::string>(), id.sha256);
    if (j.contains("crc32") && j["crc32"].is_number_integer())
        id.crc32 = j["crc32"].get<uint32_t>();
    if (j.contains("is_compute") && j["is_compute"].is_boolean())
        id.is_compute = j["is_compute"].get<bool>();

    domain::Shader s(id);

    if (j.contains("features") && j["features"].is_object()) {
        domain::DxbcFeatures f;
        const auto& fj = j["features"];
        if (fj.contains("valid") && fj["valid"].is_boolean()) f.valid = fj["valid"].get<bool>();
        if (fj.contains("bytecode_size") && fj["bytecode_size"].is_number_integer())
            f.bytecode_size = fj["bytecode_size"].get<std::size_t>();
        s.set_features(std::move(f));
    }

    if (j.contains("classification") && j["classification"].is_object()) {
        domain::Classification c;
        const auto& cj = j["classification"];
        if (cj.contains("group") && cj["group"].is_string()) {
            if (const auto g = domain::parse_group(cj["group"].get<std::string>()); g.has_value())
                c.group = *g;
        }
        if (cj.contains("provenance") && cj["provenance"].is_string()) {
            const std::string p = cj["provenance"];
            if      (p == "layer1_seed")           c.provenance = domain::ClassificationProvenance::Layer1Seed;
            else if (p == "layer2_signature")      c.provenance = domain::ClassificationProvenance::Layer2Signature;
            else if (p == "layer3_probe")          c.provenance = domain::ClassificationProvenance::Layer3Probe;
            else if (p == "manual")                c.provenance = domain::ClassificationProvenance::Manual;
            else if (p == "derived_from_training") c.provenance = domain::ClassificationProvenance::DerivedFromTraining;
        }
        if (cj.contains("confidence") && cj["confidence"].is_number())
            c.confidence = cj["confidence"].get<float>();
        if (cj.contains("evidence") && cj["evidence"].is_string())
            c.evidence = cj["evidence"];
        s.set_classification(c);
    }

    return s;
}

} // namespace

void StateRepository::load() {
    std::lock_guard lock(mutex_);
    configuration_ = domain::Configuration{};
    session_  = domain::Session{};
    shaders_.clear();
    surfaces_.clear();
    persisted_signatures_.clear();

    const auto path = file_path();
    if (!std::filesystem::exists(path)) {
        ::shadingway::logging::info("state_repository: no state file at " + path.string() +
                                     " — starting fresh");
        return;
    }

    try {
        std::ifstream in(path);
        nlohmann::json doc;
        in >> doc;

        if (doc.contains("configuration") && doc["configuration"].is_object())
            configuration_from_json(doc["configuration"], configuration_);

        if (doc.contains("session") && doc["session"].is_object())
            session_from_json(doc["session"], session_);

        if (doc.contains("shaders") && doc["shaders"].is_array()) {
            for (const auto& entry : doc["shaders"]) {
                auto shader = shader_from_json(entry);
                shaders_.emplace(sha_key(shader.id().sha256), std::move(shader));
            }
        }

        if (doc.contains("installed_signatures") && doc["installed_signatures"].is_array()) {
            for (const auto& entry : doc["installed_signatures"]) {
                persisted_signatures_.push_back(signature_from_json(entry));
            }
        }
        // surfaces persistence intentionally minimal — their state is
        // mostly transient capture metadata; rebuilt on next session.

        // v0.30.39: cache-validity keys (top-level block).
        if (doc.contains("cache_keys") && doc["cache_keys"].is_object()) {
            const auto& ck = doc["cache_keys"];
            if (ck.contains("file_version") && ck["file_version"].is_string())
                cache_keys_.file_version = ck["file_version"].get<std::string>();
            if (ck.contains("seed_ini_hash") && ck["seed_ini_hash"].is_string())
                cache_keys_.seed_ini_hash = ck["seed_ini_hash"].get<std::string>();
            if (ck.contains("library_hash") && ck["library_hash"].is_string())
                cache_keys_.library_hash = ck["library_hash"].get<std::string>();
        }

        // Migration from v0.30.36-38: those versions persisted
        // file_version inside session.target. If the new top-level
        // cache_keys.file_version is empty but the legacy field is
        // populated, seed it forward so the upgrade boot doesn't
        // gratuitously lose a working invalidation signal (relevant
        // for non-FFXIV uses of Shadingway; FFXIV always has
        // "1.0.0.0" so this is a no-op there).
        if (cache_keys_.file_version.empty() &&
            !session_.target().file_version.empty()) {
            cache_keys_.file_version = session_.target().file_version;
        }

        ::shadingway::logging::info(
            "state_repository: loaded " + std::to_string(shaders_.size()) +
            " shaders from " + path.string());
    } catch (const std::exception& e) {
        ::shadingway::logging::error(
            std::string("state_repository: load failed (") + e.what() + "); starting fresh");
    }
}

bool StateRepository::save() const {
    std::lock_guard lock(mutex_);

    nlohmann::json doc;
    doc["schema_version"] = 1;
    doc["configuration"]  = configuration_to_json(configuration_);
    doc["session"]        = session_to_json(session_);

    nlohmann::json shaders = nlohmann::json::array();
    for (const auto& [_, s] : shaders_) shaders.push_back(shader_to_json(s));
    doc["shaders"] = shaders;

    nlohmann::json sigs = nlohmann::json::array();
    for (const auto& s : persisted_signatures_) sigs.push_back(signature_to_json(s));
    doc["installed_signatures"] = sigs;

    // v0.30.39: cache-validity keys as a top-level block.
    doc["cache_keys"] = {
        {"file_version",  cache_keys_.file_version},
        {"seed_ini_hash", cache_keys_.seed_ini_hash},
        {"library_hash",  cache_keys_.library_hash},
    };

    // Surfaces are recomputed at runtime — not persisted in v0.30.

    try {
        const auto path = file_path();
        const auto tmp  = std::filesystem::path(path).concat(".tmp");
        {
            std::ofstream out(tmp);
            out << doc.dump(2);
        }
        std::filesystem::rename(tmp, path);
        return true;
    } catch (const std::exception& e) {
        ::shadingway::logging::error(std::string("state_repository: save failed: ") + e.what());
        return false;
    }
}

// ── Configuration ──

domain::Configuration StateRepository::configuration() const {
    std::lock_guard lock(mutex_);
    return configuration_;
}

void StateRepository::mutate_configuration(
    const std::function<void(domain::Configuration&)>& fn) {
    std::lock_guard lock(mutex_);
    fn(configuration_);
}

// ── Persisted signatures ──

std::vector<infra::GroupSignature> StateRepository::persisted_signatures() const {
    std::lock_guard lock(mutex_);
    return persisted_signatures_;
}

void StateRepository::add_persisted_signature(infra::GroupSignature sig) {
    std::lock_guard lock(mutex_);
    // Idempotent on name: if an entry with the same name already
    // exists, replace it. Otherwise the list would grow each time
    // /training/run re-derived the same group.
    for (auto& existing : persisted_signatures_) {
        if (existing.name == sig.name) { existing = std::move(sig); return; }
    }
    persisted_signatures_.push_back(std::move(sig));
}

bool StateRepository::remove_persisted_signature(const std::string& name) {
    std::lock_guard lock(mutex_);
    const auto before = persisted_signatures_.size();
    persisted_signatures_.erase(
        std::remove_if(persisted_signatures_.begin(), persisted_signatures_.end(),
                       [&](const infra::GroupSignature& s) { return s.name == name; }),
        persisted_signatures_.end());
    return persisted_signatures_.size() != before;
}

void StateRepository::clear_persisted_signatures() {
    std::lock_guard lock(mutex_);
    persisted_signatures_.clear();
}

// ── Session ──

domain::Session StateRepository::session() const {
    std::lock_guard lock(mutex_);
    return session_;
}

void StateRepository::mutate_session(const std::function<void(domain::Session&)>& fn) {
    std::lock_guard lock(mutex_);
    fn(session_);
}

// ── Shaders ──

bool StateRepository::create_or_update_shader(
    const domain::ShaderId& id,
    const std::function<void(domain::Shader&)>& init) {
    std::lock_guard lock(mutex_);
    const auto key = sha_key(id.sha256);
    auto it = shaders_.find(key);
    if (it == shaders_.end()) {
        auto [inserted_it, _] = shaders_.emplace(key, domain::Shader(id));
        init(inserted_it->second);
        return true;
    }
    init(it->second);
    return false;
}

std::optional<domain::Shader> StateRepository::find_shader_by_sha(
    const pipeline::Sha256Digest& sha) const {
    std::lock_guard lock(mutex_);
    const auto it = shaders_.find(sha_key(sha));
    if (it == shaders_.end()) return std::nullopt;
    return it->second;
}

std::optional<domain::Shader> StateRepository::find_shader_by_crc(
    uint32_t crc, bool is_compute) const {
    std::lock_guard lock(mutex_);
    for (const auto& [_, s] : shaders_) {
        if (s.id().crc32 == crc && s.id().is_compute == is_compute)
            return s;
    }
    return std::nullopt;
}

std::vector<domain::Shader> StateRepository::list_shaders(
    std::optional<domain::ShaderGroup> filter) const {
    std::lock_guard lock(mutex_);
    std::vector<domain::Shader> out;
    out.reserve(shaders_.size());
    for (const auto& [_, s] : shaders_) {
        if (filter.has_value() && s.classification().group != *filter) continue;
        out.push_back(s);
    }
    return out;
}

StateRepository::ClassificationAggregate StateRepository::aggregate_classifications() const {
    std::lock_guard lock(mutex_);
    ClassificationAggregate agg;
    constexpr std::size_t kN = static_cast<std::size_t>(domain::ShaderGroup::Count);
    for (const auto& [_, s] : shaders_) {
        ++agg.total;
        const auto g = static_cast<std::size_t>(s.classification().group);
        if (g >= kN) continue;
        ++agg.total_per_group[g];
        if (s.observation().bind_count > 0) ++agg.bound_per_group[g];
    }
    return agg;
}

StateRepository::ReclassifyReport StateRepository::reclassify_all(
    const std::function<domain::Classification(
        const domain::ShaderId&, const domain::DxbcFeatures&)>& classifier,
    bool include_manual) {
    std::lock_guard lock(mutex_);
    ReclassifyReport r;
    for (auto& [_, s] : shaders_) {
        ++r.total;
        const auto old_c = s.classification();
        if (!include_manual &&
            old_c.provenance == domain::ClassificationProvenance::Manual) {
            ++r.skipped_manual;
            continue;
        }
        const auto new_c = classifier(s.id(), s.features());

        const bool g_changed = (old_c.group      != new_c.group);
        const bool p_changed = (old_c.provenance != new_c.provenance);
        if (!g_changed && !p_changed) continue;

        if (g_changed) ++r.changed_group;
        if (p_changed) ++r.changed_provenance;
        if (old_c.group == domain::ShaderGroup::None &&
            new_c.group != domain::ShaderGroup::None) ++r.resolved_now;
        if (old_c.group != domain::ShaderGroup::None &&
            new_c.group == domain::ShaderGroup::None) ++r.resolved_before;

        s.set_classification(new_c);
    }
    return r;
}

std::size_t StateRepository::shader_count() const {
    std::lock_guard lock(mutex_);
    return shaders_.size();
}

void StateRepository::clear_shaders() {
    std::lock_guard lock(mutex_);
    shaders_.clear();
}

// ── Surfaces ──

domain::Surface& StateRepository::upsert_surface(const std::string& name) {
    std::lock_guard lock(mutex_);
    auto it = surfaces_.find(name);
    if (it == surfaces_.end()) {
        auto [inserted, _] = surfaces_.emplace(name, domain::Surface(name));
        return inserted->second;
    }
    return it->second;
}

std::optional<domain::Surface> StateRepository::find_surface(const std::string& name) const {
    std::lock_guard lock(mutex_);
    const auto it = surfaces_.find(name);
    if (it == surfaces_.end()) return std::nullopt;
    return it->second;
}

std::vector<domain::Surface> StateRepository::list_surfaces() const {
    std::lock_guard lock(mutex_);
    std::vector<domain::Surface> out;
    out.reserve(surfaces_.size());
    for (const auto& [_, s] : surfaces_) out.push_back(s);
    return out;
}

void StateRepository::mutate_surface(
    const std::string& name,
    const std::function<void(domain::Surface&)>& fn) {
    std::lock_guard lock(mutex_);
    auto it = surfaces_.find(name);
    if (it == surfaces_.end()) return;
    fn(it->second);
}

// ── singleton ──

StateRepository& state_repository() {
    static StateRepository instance;
    return instance;
}

// ── Cache keys (v0.30.39) ──

StateRepository::CacheKeys StateRepository::cache_keys() const {
    std::lock_guard lock(mutex_);
    return cache_keys_;
}

void StateRepository::mutate_cache_keys(
    const std::function<void(CacheKeys&)>& fn) {
    std::lock_guard lock(mutex_);
    fn(cache_keys_);
}

} // namespace shadingway::infra
