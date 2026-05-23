#include "pch.h"
// shadingway/src/infra/state_repository.cpp

#include "state_repository.h"

#include "addon_paths.h"
#include "logging.h"
#include "sha256.h"

#include <nlohmann/json.hpp>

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
    return {
        {"activity",        domain::activity_name(s.activity())},
        {"publishing_mode", domain::publishing_mode_name(s.publishing_mode())},
        {"target", {
            {"exe_filename",    s.target().exe_filename},
            {"exe_path",        s.target().exe_path},
            {"file_version",    s.target().file_version},
            {"product_version", s.target().product_version},
        }},
        {"training", {
            {"lifecycle",          domain::training_lifecycle_name(s.training().lifecycle)},
            {"last_trained_at",    s.training().last_trained_at},
            {"achieved_by_aspect", s.training().achieved_by_aspect},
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

    if (j.contains("training") && j["training"].is_object()) {
        domain::TrainingState ts;
        const auto& tj = j["training"];
        if (tj.contains("lifecycle") && tj["lifecycle"].is_string()) {
            const std::string lc = tj["lifecycle"];
            if      (lc == "validated")   ts.lifecycle = domain::TrainingLifecycle::Validated;
            else if (lc == "operational") ts.lifecycle = domain::TrainingLifecycle::Operational;
            else                          ts.lifecycle = domain::TrainingLifecycle::Initialized;
        }
        if (tj.contains("last_trained_at") && tj["last_trained_at"].is_string())
            ts.last_trained_at = tj["last_trained_at"];
        if (tj.contains("achieved_by_aspect") && tj["achieved_by_aspect"].is_object()) {
            for (auto& [k, v] : tj["achieved_by_aspect"].items())
                if (v.is_number()) ts.achieved_by_aspect[k] = v.get<float>();
        }
        session.record_training_run(std::move(ts));
    }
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
        // surfaces persistence intentionally minimal — their state is
        // mostly transient capture metadata; rebuilt on next session.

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

StateRepository::ReclassifyReport StateRepository::reclassify_all(
    const std::function<domain::Classification(
        const domain::ShaderId&, const domain::DxbcFeatures&)>& classifier) {
    std::lock_guard lock(mutex_);
    ReclassifyReport r;
    for (auto& [_, s] : shaders_) {
        ++r.total;
        const auto old_c = s.classification();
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

domain::Surface& StateRepository::upsert_surface(
    const std::string& name, domain::SurfaceKind kind) {
    std::lock_guard lock(mutex_);
    auto it = surfaces_.find(name);
    if (it == surfaces_.end()) {
        auto [inserted, _] = surfaces_.emplace(name, domain::Surface(name, kind));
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

} // namespace shadingway::infra
