// shadingway/core/training_controller.cpp

#include "pch.h"
#include "training_controller.h"

#include "app_info.h"
#include "logging.h"
#include "../extraction/constant_extraction.h"
#include "../extraction/layout_discoverer.h"
#include "../extraction/rest_alias_registry.h"
#include "../ffxiv/known_hashes.h"
#include "../ffxiv/seed_loader.h"
#include "../ffxiv/signature_registry.h"
#include "../ffxiv/signature_synthesizer.h"
#include "../pipeline/constant_discovery.h"
#include "../pipeline/shader_profile.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <thread>

namespace shadingway::core
{

namespace {

constexpr const char *kUnifiedFilename = "shadingway-trained.json";

// Legacy filenames that this controller absorbs on first launch.
constexpr const char *kLegacySignaturesFilename = "shadingway-signatures.json";
constexpr const char *kLegacyAliasesFilename    = "shadingway-rest-aliases.json";
constexpr const char *kLegacyCacheFilename      = "shadingway-cache.json";

std::string iso_now_utc() {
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

bool atomic_write_json(const std::filesystem::path &path, const nlohmann::json &doc) {
    try {
        const auto tmp = std::filesystem::path(path).concat(".tmp");
        {
            std::ofstream out(tmp);
            out << doc.dump(2);
        }
        std::filesystem::rename(tmp, path);
        return true;
    } catch (const std::exception &e) {
        logging::error(std::string("training_controller: write failed: ") + e.what());
        return false;
    }
}

} // namespace

// ─────────────────────────────────────────────────────────────────────
// AspectId hashing / labels
// ─────────────────────────────────────────────────────────────────────

std::string AspectId::label() const {
    return std::string(aspect_kind_name(kind)) + ":" + target;
}

std::size_t AspectIdHash::operator()(const AspectId &a) const noexcept {
    std::size_t h1 = std::hash<int>{}(static_cast<int>(a.kind));
    std::size_t h2 = std::hash<std::string>{}(a.target);
    return h1 ^ (h2 * 0x9e3779b97f4a7c15ULL);
}

const char *lifecycle_name(LifecycleState s) {
    switch (s) {
        case LifecycleState::Initialized:         return "initialized";
        case LifecycleState::Operational:         return "operational";
        case LifecycleState::Training:            return "training";
        case LifecycleState::Validated:           return "validated";
        case LifecycleState::PartiallyValidated:  return "partial";
    }
    return "unknown";
}

const char *aspect_kind_name(AspectKind k) {
    switch (k) {
        case AspectKind::ShaderHash:       return "shader_hash";
        case AspectKind::TextureSlot:      return "texture_slot";
        case AspectKind::ConstantTuple:    return "constant_tuple";
        case AspectKind::RestAlias:        return "rest_alias";
        case AspectKind::ShapeFingerprint: return "shape_fingerprint";
    }
    return "unknown";
}

std::optional<AspectKind> parse_aspect_kind(const std::string &s) {
    if (s == "shader_hash")       return AspectKind::ShaderHash;
    if (s == "texture_slot")      return AspectKind::TextureSlot;
    if (s == "constant_tuple")    return AspectKind::ConstantTuple;
    if (s == "rest_alias")        return AspectKind::RestAlias;
    if (s == "shape_fingerprint") return AspectKind::ShapeFingerprint;
    return std::nullopt;
}

// ─────────────────────────────────────────────────────────────────────
// TrainingController — bookkeeping
// ─────────────────────────────────────────────────────────────────────

TrainingController::AspectEntry &TrainingController::ensure_entry_unlocked(const AspectId &id) {
    auto it = index_.find(id);
    if (it != index_.end()) {
        return aspects_[it->second].second;
    }
    aspects_.emplace_back(id, AspectEntry{});
    index_[id] = aspects_.size() - 1;
    return aspects_.back().second;
}

AspectStatus TrainingController::build_status_unlocked(
    const AspectId &id, const AspectEntry &e, uint64_t now_frame) const {
    AspectStatus s;
    s.kind          = id.kind;
    s.target        = id.target;
    s.achieved      = e.achieved;
    s.threshold     = std::max(2.0f * e.achieved - 1.0f, kHardFloor);
    s.live_hit_rate = e.live_hit_rate;
    s.learn_source  = e.learn_source;
    s.last_observation_frame = e.last_observation_frame;

    const uint64_t init_frame = initialized_at_frame_.load(std::memory_order_acquire);
    s.warming_up = (now_frame - init_frame) < kWarmupFrames;

    // During warmup we *report* live = achieved so consumers don't see a
    // 0.0 cold-start. The atomic store is also primed at load to match,
    // but we belt-and-braces here too.
    if (s.warming_up) s.live_hit_rate = s.achieved;

    // Arming rules:
    //   1. achieved below kHardFloor → never arm (honest "we don't
    //      understand this aspect yet").
    //   2. else, threshold = max(2*achieved-1, kHardFloor).
    //   3. armed iff live_hit_rate >= threshold (warmup-grace applied).
    if (s.achieved < kHardFloor) {
        s.armed = false;
    } else {
        s.armed = s.live_hit_rate >= s.threshold;
    }
    return s;
}

// ─────────────────────────────────────────────────────────────────────
// Observation (hot path)
// ─────────────────────────────────────────────────────────────────────

void TrainingController::note_observation(AspectKind k, const std::string &target, bool positive) {
    if (!initialized_.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(mutex_);
    AspectId id{k, target};
    const auto it = index_.find(id);
    if (it == index_.end()) return; // unknown aspect — observation discarded
    auto &e = aspects_[it->second].second;
    const float obs = positive ? 1.0f : 0.0f;
    e.live_hit_rate += kHitRateSmoothing * (obs - e.live_hit_rate);
    e.last_observation_frame = frame_counter_.load(std::memory_order_relaxed);
}

void TrainingController::on_frame() {
    const uint64_t now = frame_counter_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!initialized_.load(std::memory_order_acquire)) return;

    // Phase 4: revalidation pending + warmup elapsed → kick a
    // background training cycle. Single-shot via the at-frame counter:
    // pending_revalidation_at_frame_ is zeroed once dispatched.
    const uint64_t pending = pending_revalidation_at_frame_.load(std::memory_order_acquire);
    if (pending != 0 && now >= pending &&
        !background_cycle_running_.load(std::memory_order_acquire)) {
        uint64_t expected = pending;
        if (pending_revalidation_at_frame_.compare_exchange_strong(
                expected, 0, std::memory_order_acq_rel)) {
            run_background_training_async();
        }
    }

    // Phase 4: periodic seed-INI mtime check.
    const uint64_t next_check = next_seed_check_frame_.load(std::memory_order_acquire);
    if (now >= next_check) {
        next_seed_check_frame_.store(now + kSeedCheckPeriodFrames, std::memory_order_release);
        std::lock_guard<std::mutex> lock(mutex_);
        check_for_seed_changes_unlocked();
    }
}

void TrainingController::check_for_seed_changes_unlocked() {
    if (last_seed_ini_path_.empty()) return;
    if (!std::filesystem::exists(last_seed_ini_path_)) return;
    std::error_code ec;
    const auto mtime = std::filesystem::last_write_time(last_seed_ini_path_, ec);
    if (ec) return;
    if (mtime != last_seed_ini_mtime_) {
        logging::info("training_controller: seed INI mtime changed; reloading + revalidating");
        last_seed_ini_mtime_ = mtime;
        // Reload the seed maps and schedule a training cycle.
        // Note: ffxiv::load_seed() acquires its own mutex; safe to call
        // while holding ours since the two don't share lock domain.
        ffxiv::load_seed();
        mark_revalidation_unlocked("seed_changed");
    }
}

void TrainingController::mark_revalidation_unlocked(const std::string &reason) {
    needs_revalidation_.store(true, std::memory_order_release);
    revalidation_reason_ = reason;
    const uint64_t now = frame_counter_.load(std::memory_order_acquire);
    pending_revalidation_at_frame_.store(now + kRevalidationDelayFrames,
                                         std::memory_order_release);
    logging::info(std::format(
        "training_controller: revalidation scheduled (reason={}, in {} frames)",
        reason, kRevalidationDelayFrames));
}

bool TrainingController::needs_revalidation() const {
    return needs_revalidation_.load(std::memory_order_acquire);
}

TrainingController::RevalidationStatus TrainingController::revalidation_status() const {
    RevalidationStatus s;
    s.needs_revalidation = needs_revalidation();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        s.reason                  = revalidation_reason_;
        s.trained_against_version = trained_against_file_version_;
        s.live_target_version     = revalidation_live_version_;
    }
    s.background_cycle_running        = background_cycle_running_.load(std::memory_order_acquire);
    s.background_cycle_frame_started  = background_cycle_started_frame_.load(std::memory_order_acquire);
    s.background_cycle_frame_finished = background_cycle_finished_frame_.load(std::memory_order_acquire);
    return s;
}

bool TrainingController::trigger_background_training() {
    if (background_cycle_running_.exchange(true, std::memory_order_acq_rel)) {
        // Already running; refuse.
        background_cycle_running_.store(true, std::memory_order_release);
        return false;
    }
    // We're now the owner of the background flag.
    background_cycle_running_.store(true, std::memory_order_release);
    background_cycle_started_frame_.store(
        frame_counter_.load(std::memory_order_acquire),
        std::memory_order_release);
    std::thread([this]() {
        try {
            run_training_cycle();
        } catch (const std::exception &e) {
            logging::error(std::string("training_controller: background cycle threw: ") + e.what());
        }
        background_cycle_finished_frame_.store(
            frame_counter_.load(std::memory_order_acquire),
            std::memory_order_release);
        background_cycle_running_.store(false, std::memory_order_release);
        // Mark revalidation as complete (the cycle wrote a fresh trained
        // file with the live target version).
        needs_revalidation_.store(false, std::memory_order_release);
    }).detach();
    return true;
}

void TrainingController::run_background_training_async() {
    trigger_background_training();
}

// ─────────────────────────────────────────────────────────────────────
// Read-only snapshots
// ─────────────────────────────────────────────────────────────────────

std::vector<AspectStatus> TrainingController::snapshot_aspects() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t now = frame_counter_.load(std::memory_order_relaxed);
    std::vector<AspectStatus> out;
    out.reserve(aspects_.size());
    for (const auto &[id, e] : aspects_) {
        out.push_back(build_status_unlocked(id, e, now));
    }
    return out;
}

LifecycleState TrainingController::lifecycle() const {
    if (training_active_.load(std::memory_order_acquire)) return LifecycleState::Training;
    std::lock_guard<std::mutex> lock(mutex_);
    if (aspects_.empty()) {
        return initialized_.load(std::memory_order_acquire)
            ? LifecycleState::Operational
            : LifecycleState::Initialized;
    }
    const uint64_t now = frame_counter_.load(std::memory_order_relaxed);
    bool all_armed = true;
    bool any_armed = false;
    for (const auto &[id, e] : aspects_) {
        const auto s = build_status_unlocked(id, e, now);
        if (s.armed) any_armed = true;
        else         all_armed = false;
    }
    if (all_armed) return LifecycleState::Validated;
    if (any_armed) return LifecycleState::PartiallyValidated;
    return LifecycleState::Operational;
}

float TrainingController::fraction_validated() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (aspects_.empty()) return 0.0f;
    const uint64_t now = frame_counter_.load(std::memory_order_relaxed);
    std::size_t armed = 0;
    for (const auto &[id, e] : aspects_) {
        if (build_status_unlocked(id, e, now).armed) ++armed;
    }
    return static_cast<float>(armed) / static_cast<float>(aspects_.size());
}

std::filesystem::path TrainingController::trained_file_path() const {
    return std::filesystem::absolute(kUnifiedFilename);
}

// ─────────────────────────────────────────────────────────────────────
// Achievement computation per kind
// ─────────────────────────────────────────────────────────────────────

std::unordered_map<std::string, float>
TrainingController::compute_shader_hash_achievements(std::string &learn_source) const {
    learn_source = "signature_derivation";
    std::unordered_map<std::string, float> out;

    // For each group present in the seed, ask the synthesizer what
    // confidence we have for that group's derived signature. Use last
    // training cycle's results; if none, run a fresh pass (cheap).
    ffxiv::DerivationConfig cfg;
    const auto results = ffxiv::derive_signatures(cfg);
    for (const auto &r : results) {
        if (r.seed_members == 0) continue;
        out[ffxiv::group_name(r.group)] = r.confidence;
    }
    return out;
}

std::unordered_map<std::string, float>
TrainingController::compute_texture_slot_achievements(std::string &learn_source) const {
    learn_source = "layout_discoverer";
    std::unordered_map<std::string, float> out;
    const auto snap = extraction::layout_discoverer().snapshot();
    for (const auto &dl : snap.entries) {
        // Achievement = "is the slot promoted to a stable value?"
        // promoted → 1.0; observations recorded but unpromoted → 0.5;
        // never observed → 0.0.
        const std::string key = ffxiv::group_name(dl.group) + std::string(":") +
                                std::string(extraction::layout_kind_name(dl.kind)) + std::string(":") +
                                std::to_string(dl.slot);
        float ach = 0.0f;
        if (dl.promoted)            ach = 1.0f;
        else if (dl.observations > 0) ach = 0.5f;
        out[key] = ach;
    }
    return out;
}

std::unordered_map<std::string, float>
TrainingController::compute_constant_tuple_achievements(std::string &learn_source) const {
    learn_source = "constant_discovery";
    std::unordered_map<std::string, float> out;
    const auto promoted = pipeline::constant_discovery().list_promoted();
    for (const auto &dc : promoted) {
        if (dc.canonical_name.empty()) continue;
        // Achievement = 1.0 if promoted (it's in the catalog), modulated
        // by best_group_share which already tracks confidence.
        out[dc.canonical_name] = std::max(0.5f, dc.best_group_share > 0
                                                    ? static_cast<float>(dc.best_group_share)
                                                    : 0.9f);
    }
    return out;
}

std::unordered_map<std::string, float>
TrainingController::compute_rest_alias_achievements(std::string &learn_source) const {
    learn_source = "rest_alias_registry";
    std::unordered_map<std::string, float> out;
    const auto aliases = extraction::rest_alias_registry().all();
    for (const auto &a : aliases) {
        // Achievement = 1.0 when the alias has at least one candidate
        // that points to a real promoted constant. Without verifying
        // against the live catalog we default to 0.7 ("candidates exist,
        // not yet verified to bind").
        float ach = a.candidates.empty() ? 0.0f : 0.7f;
        out[a.rest_name] = ach;
    }
    return out;
}

std::unordered_map<std::string, float>
TrainingController::compute_shape_fingerprint_achievements(std::string &learn_source) const {
    learn_source = "matrix_classifier";
    std::unordered_map<std::string, float> out;
    const auto aliases = extraction::rest_alias_registry().all();
    for (const auto &a : aliases) {
        if (!a.shape.has_data()) continue;
        // Achievement scales with sample count, capped at 1.0 around
        // 240 samples (4 seconds at 60fps × K=60 cadence).
        const float samples = static_cast<float>(a.shape.samples);
        out[a.rest_name] = std::min(1.0f, samples / 240.0f);
    }
    return out;
}

// ─────────────────────────────────────────────────────────────────────
// Run a training cycle
// ─────────────────────────────────────────────────────────────────────

TrainingController::TrainCycleResult TrainingController::run_training_cycle() {
    TrainCycleResult result;
    training_active_.store(true, std::memory_order_release);

    // Phase 2 signature derivation
    ffxiv::DerivationConfig dcfg;
    const auto derivations = ffxiv::derive_signatures(dcfg);
    result.signatures_derived = derivations.size();
    result.signatures_installed = ffxiv::install_derived(derivations);

    // Snapshot every kind's current achievements
    std::vector<std::pair<AspectKind, std::unordered_map<std::string, float>>> per_kind;
    std::string ls;
    per_kind.emplace_back(AspectKind::ShaderHash,       compute_shader_hash_achievements(ls));
    per_kind.emplace_back(AspectKind::TextureSlot,      compute_texture_slot_achievements(ls));
    per_kind.emplace_back(AspectKind::ConstantTuple,    compute_constant_tuple_achievements(ls));
    per_kind.emplace_back(AspectKind::RestAlias,        compute_rest_alias_achievements(ls));
    per_kind.emplace_back(AspectKind::ShapeFingerprint, compute_shape_fingerprint_achievements(ls));

    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto &[kind, achievements] : per_kind) {
            for (const auto &[target, score] : achievements) {
                AspectId id{kind, target};
                auto &e = ensure_entry_unlocked(id);
                e.achieved = score;
                // Prime the live observation at the achieved value so
                // post-training queries don't see a stale 0.0.
                e.live_hit_rate = score;
                result.achieved_by_aspect[id.label()] = score;
            }
        }
        result.aspects_recorded = aspects_.size();

        // Reset warmup so callers see "warming up" while the live
        // observations catch up.
        initialized_at_frame_.store(frame_counter_.load(std::memory_order_relaxed),
                                    std::memory_order_release);

        const auto target_info = core::get_target_info();
        trained_against_file_version_ = target_info.file_version;
        trained_against_iso_          = iso_now_utc();
    }

    if (save_unified()) {
        result.saved_to_path = trained_file_path().string();
        logging::info("training_controller: training cycle complete, " +
                      std::to_string(result.aspects_recorded) + " aspects recorded, " +
                      "saved to " + result.saved_to_path);
    } else {
        result.error = "save_unified failed";
    }
    training_active_.store(false, std::memory_order_release);
    return result;
}

// ─────────────────────────────────────────────────────────────────────
// JSON persistence
// ─────────────────────────────────────────────────────────────────────

nlohmann::json TrainingController::snapshot_to_unified_json() const {
    std::lock_guard<std::mutex> lock(mutex_);
    nlohmann::json doc;
    doc["schema_version"] = kCurrentSchemaVersion;
    doc["trained_against"] = {
        {"ffxiv_file_version", trained_against_file_version_},
        {"trained_at_iso",     trained_against_iso_},
    };

    nlohmann::json aspects_arr = nlohmann::json::array();
    const uint64_t now = frame_counter_.load(std::memory_order_relaxed);
    for (const auto &[id, e] : aspects_) {
        const auto s = build_status_unlocked(id, e, now);
        aspects_arr.push_back({
            {"kind",          aspect_kind_name(id.kind)},
            {"target",        id.target},
            {"achieved",      s.achieved},
            {"threshold",     s.threshold},
            {"live_hit_rate", s.live_hit_rate},
            {"armed",         s.armed},
            {"warming_up",    s.warming_up},
            {"learn_source",  s.learn_source},
        });
    }
    doc["aspects"] = aspects_arr;
    return doc;
}

bool TrainingController::load_from_unified_json(const nlohmann::json &doc, std::string &error) {
    try {
        std::lock_guard<std::mutex> lock(mutex_);
        aspects_.clear();
        index_.clear();
        if (doc.contains("trained_against")) {
            const auto &ta = doc["trained_against"];
            if (ta.contains("ffxiv_file_version") && ta["ffxiv_file_version"].is_string())
                trained_against_file_version_ = ta["ffxiv_file_version"].get<std::string>();
            if (ta.contains("trained_at_iso") && ta["trained_at_iso"].is_string())
                trained_against_iso_ = ta["trained_at_iso"].get<std::string>();
        }
        if (doc.contains("aspects") && doc["aspects"].is_array()) {
            for (const auto &entry : doc["aspects"]) {
                if (!entry.contains("kind") || !entry["kind"].is_string()) continue;
                if (!entry.contains("target") || !entry["target"].is_string()) continue;
                const auto kind = parse_aspect_kind(entry["kind"].get<std::string>());
                if (!kind.has_value()) continue;
                AspectId id{*kind, entry["target"].get<std::string>()};
                auto &e = ensure_entry_unlocked(id);
                if (entry.contains("achieved") && entry["achieved"].is_number())
                    e.achieved = entry["achieved"].get<float>();
                if (entry.contains("learn_source") && entry["learn_source"].is_string())
                    e.learn_source = entry["learn_source"].get<std::string>();
                // Prime live hit rate to achieved so warmup behaves
                // predictably on cold-load.
                e.live_hit_rate = e.achieved;
            }
        }
        return true;
    } catch (const std::exception &e) {
        error = e.what();
        return false;
    }
}

bool TrainingController::save_unified() const {
    const auto doc = snapshot_to_unified_json();
    return atomic_write_json(trained_file_path(), doc);
}

// ─────────────────────────────────────────────────────────────────────
// Legacy migration
// ─────────────────────────────────────────────────────────────────────

bool TrainingController::migrate_from_legacy_files() {
    const auto legacy_sigs = std::filesystem::absolute(kLegacySignaturesFilename);
    const auto legacy_alia = std::filesystem::absolute(kLegacyAliasesFilename);
    const auto legacy_cach = std::filesystem::absolute(kLegacyCacheFilename);

    const bool any_legacy = std::filesystem::exists(legacy_sigs) ||
                            std::filesystem::exists(legacy_alia) ||
                            std::filesystem::exists(legacy_cach);
    if (!any_legacy) return false;

    logging::info("training_controller: legacy files detected; the registries already loaded them. "
                  "Snapshotting current state into shadingway-trained.json and renaming legacy → .bak.");

    // The registries (signature_registry, rest_alias_registry, discovery
    // cache) have all already loaded from legacy files during their own
    // initialize() calls. We just need to record their current state into
    // the unified file. Running a fresh training cycle covers this.
    // The aspects produced will reflect whatever achievement each
    // subsystem reports — already populated.

    // Rename each legacy file (best-effort). Don't fail the migration
    // if a rename fails — leave the legacy file in place and proceed.
    auto rename_to_bak = [](const std::filesystem::path &p) {
        if (!std::filesystem::exists(p)) return;
        try {
            const auto bak = std::filesystem::path(p).concat(".bak");
            // If a .bak already exists from a prior migration, leave it
            // alone and write a versioned name.
            if (std::filesystem::exists(bak)) {
                int n = 1;
                std::filesystem::path numbered;
                do {
                    numbered = std::filesystem::path(p).concat(".bak.").concat(std::to_string(n));
                    ++n;
                } while (std::filesystem::exists(numbered) && n < 100);
                std::filesystem::rename(p, numbered);
            } else {
                std::filesystem::rename(p, bak);
            }
        } catch (const std::exception &e) {
            logging::warning(std::string("training_controller: could not rename legacy file ") +
                             p.string() + " — " + e.what());
        }
    };

    rename_to_bak(legacy_sigs);
    // NOTE: rest_alias_registry still reads from shadingway-rest-aliases.json
    // until Phase 3 plumbing is fully wired. Leave the original in place
    // for now — the registry rewrites it on every mutation. After Phase 4
    // moves to unified-file-only writes, we can revisit.
    // For now: rename it (it'll be re-created on next mutation, OR the
    // registry's existing reads will get the .bak data on next startup
    // which is also fine because we've snapshotted into the unified file).
    rename_to_bak(legacy_alia);
    // shadingway-cache.json is still load-bearing for discovery_cache
    // replay on startup. Leave it alone for now — it's a runtime cache,
    // not a primary source.
    return true;
}

// ─────────────────────────────────────────────────────────────────────
// initialize
// ─────────────────────────────────────────────────────────────────────

void TrainingController::initialize() {
    const auto trained_path = trained_file_path();
    initialized_at_frame_.store(frame_counter_.load(std::memory_order_relaxed),
                                std::memory_order_release);

    if (std::filesystem::exists(trained_path)) {
        try {
            std::ifstream in(trained_path);
            nlohmann::json doc;
            in >> doc;
            std::string err;
            if (load_from_unified_json(doc, err)) {
                logging::info("training_controller: loaded " +
                              std::to_string(snapshot_aspects().size()) +
                              " aspects from " + trained_path.string());
                loaded_from_path_ = trained_path.string();
            } else {
                logging::warning("training_controller: parse error on " +
                                 trained_path.string() + " — " + err);
            }
        } catch (const std::exception &e) {
            logging::warning(std::string("training_controller: load failed: ") + e.what());
        }
    } else {
        // First v0.22 launch — migrate legacy files if present.
        migrate_from_legacy_files();
    }

    // Phase 4: detect version mismatch. If the loaded trained file was
    // produced against a different FFXIV file version than the running
    // game, schedule a revalidation cycle.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto target_info = core::get_target_info();
        revalidation_live_version_ = target_info.file_version;
        if (!trained_against_file_version_.empty() &&
            !target_info.file_version.empty() &&
            trained_against_file_version_ != target_info.file_version) {
            mark_revalidation_unlocked("version_mismatch");
            logging::info(std::format(
                "training_controller: trained set was for FFXIV {} but live target is {} — "
                "scheduling auto-revalidation",
                trained_against_file_version_, target_info.file_version));
        }

        // Record the seed INI path + mtime for future change detection.
        // Check both candidates in the same precedence order seed_loader
        // uses. The one that exists (if any) becomes our watched path.
        std::array<const char *, 2> candidates = {
            "shadingway-seed-hashes.ini",
            "ReshadeEffectShaderToggler.ini",
        };
        for (const auto *name : candidates) {
            const auto path = std::filesystem::absolute(name);
            if (std::filesystem::exists(path)) {
                last_seed_ini_path_ = path;
                std::error_code ec;
                last_seed_ini_mtime_ = std::filesystem::last_write_time(path, ec);
                break;
            }
        }
    }

    initialized_.store(true, std::memory_order_release);
}

// ─────────────────────────────────────────────────────────────────────
// singleton
// ─────────────────────────────────────────────────────────────────────

TrainingController &training_controller() {
    static TrainingController instance;
    return instance;
}

} // namespace shadingway::core
