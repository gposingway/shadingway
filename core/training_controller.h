// shadingway/core/training_controller.h
//
// The v0.22 progressive-training-lifecycle controller — the unified
// surface over all learnable aspects (shader_hash signatures,
// texture_slot promotions, constant_tuple promotions, rest_alias
// mappings, shape_fingerprint records). Implements ADR 0001's
// per-aspect arm/disarm semantics with achieved-derived thresholds.
//
// On-disk artifact: shadingway-trained.json. Single JSON document
// holding every learnable signature with provenance + confidence +
// achieved score. Replaces today's fragmented persistence
// (shadingway-cache.json + shadingway-signatures.json +
// shadingway-rest-aliases.json — all of which are migrated to .bak
// on first v0.22 launch).
//
// Lifecycle states are DERIVED PREDICATES, not stored flags. The
// controller answers them on demand:
//   INITIALIZED   — no signatures of any kind installed
//   OPERATIONAL   — seed loaded, no training has produced signatures
//   TRAINING      — a training cycle is currently running
//   VALIDATED     — every aspect's armed predicate is true
//   PARTIAL       — some aspects armed, some not
//
// Per-aspect arm rule (ADR 0001 §"Per-aspect arming"):
//   threshold[aspect]  = max(2 * achieved - 100%, 50%)
//   live_hit_rate      = exponentially smoothed observation
//   armed              = live_hit_rate >= threshold
//                        AFTER kWarmupFrames frames past load
//                        (during warmup, live_hit_rate = achieved)
//
// Below kHardFloor (50% achieved): aspect doesn't arm at all,
// regardless of threshold. Honest signal that "we don't understand
// this aspect yet."

#pragma once

#include "../ffxiv/known_hashes.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace shadingway::core
{

    enum class LifecycleState : uint8_t {
        Initialized,        // no signatures installed
        Operational,        // seed loaded, no derived signatures yet
        Training,           // a training cycle is running
        Validated,          // all aspects armed
        PartiallyValidated, // some armed, some not
    };

    const char *lifecycle_name(LifecycleState s);

    // The five learnable kinds. Each has its own validator that consumes
    // the kind-specific runtime state and produces an achieved score.
    enum class AspectKind : uint8_t {
        ShaderHash,        // GroupSignature against captured profiles
        TextureSlot,       // LayoutDiscoverer promotion
        ConstantTuple,     // constant_discovery promoted tuple
        RestAlias,         // rest_alias candidates resolved
        ShapeFingerprint,  // rest_alias shape stable across samples
    };

    const char *aspect_kind_name(AspectKind k);
    std::optional<AspectKind> parse_aspect_kind(const std::string &s);

    // Each aspect is identified by (kind, target). Target is the named
    // thing — group name for shader_hash, semantic name for texture_slot,
    // canonical name for constant_tuple, rest_name for rest_alias and
    // shape_fingerprint.
    struct AspectId {
        AspectKind   kind;
        std::string  target;

        std::string label() const; // e.g. "shader_hash:Normals"
        bool operator==(const AspectId &) const = default;
    };

    struct AspectIdHash {
        std::size_t operator()(const AspectId &a) const noexcept;
    };

    // Live status of one aspect. Computed fresh on each snapshot.
    struct AspectStatus {
        AspectKind  kind          = AspectKind::ShaderHash;
        std::string target;
        float       achieved      = 0.0f;  // recorded at last training pass
        float       threshold     = 0.0f;  // max(2*achieved - 100%, 50%)
        float       live_hit_rate = 0.0f;  // smoothed observation
        bool        armed         = false; // hit_rate >= threshold (past warmup)
        bool        warming_up    = false; // first kWarmupFrames after load
        std::string learn_source;          // free-form provenance (where the achieved came from)
        uint64_t    last_observation_frame = 0;
    };

    class TrainingController {
    public:
        // Constants
        static constexpr float    kHardFloor             = 0.50f;
        static constexpr uint64_t kWarmupFrames          = 300;  // ~5s at 60fps
        static constexpr float    kHitRateSmoothing      = 0.05f; // exp moving avg α
        static constexpr int      kCurrentSchemaVersion  = 1;

        // ── Lifecycle ─────────────────────────────────────────────────

        // Read shadingway-trained.json from the addon directory, populate
        // the in-memory state. If the file is absent:
        //   - if legacy files (shadingway-cache.json,
        //     shadingway-signatures.json, shadingway-rest-aliases.json)
        //     exist, migrate them into the unified file and rename
        //     legacy → .bak,
        //   - else, leave state empty and report INITIALIZED.
        // Idempotent. Should be called from DllMain after the registries
        // (signature_registry, rest_alias_registry) have initialized.
        void initialize();

        // Run a full training cycle: signature derivation, snapshot of
        // every kind's current runtime state, write the unified file with
        // updated achieved scores. Returns the achieved-aggregate.
        struct TrainCycleResult {
            std::size_t aspects_recorded   = 0;
            std::size_t signatures_derived = 0;
            std::size_t signatures_installed = 0;
            std::string error;
            // Achieved scores keyed by AspectId::label
            std::unordered_map<std::string, float> achieved_by_aspect;
            std::string saved_to_path;
        };
        TrainCycleResult run_training_cycle();

        // Bump the live_hit_rate observation. Called per frame from the
        // event router when a hash matches (positive observation) or is
        // unmatched (negative observation). Aspect-typed:
        //   note_observation(ShaderHash, "Normals", matched=true)
        // Lock-free fast-path: the per-aspect entry is hashed once;
        // updates are exp-moving-average over std::atomic<float>.
        void note_observation(AspectKind k, const std::string &target, bool positive);

        // Bump frame counter (for warmup grace). Called once per
        // reshade_present from event_router.
        void on_frame();

        // ── Read-only snapshots ───────────────────────────────────────

        // Aspect-by-aspect status board. Cheap; ~50 entries for a fully-
        // trained FFXIV session.
        std::vector<AspectStatus> snapshot_aspects() const;

        // Derived lifecycle state.
        LifecycleState lifecycle() const;

        // Where the unified file lives on disk.
        std::filesystem::path trained_file_path() const;

        // Aggregate fraction of aspects currently armed.
        float fraction_validated() const;

        // v0.22 Phase 4: revalidation triggers ────────────────────────

        // Set true when initialize() detects the game version doesn't
        // match what the trained set was trained against, OR when a
        // seed INI mtime change is observed. The controller will
        // schedule a training cycle on a background thread after a
        // brief warmup so the shader profile table has time to populate.
        bool needs_revalidation() const;

        // Last-observed seed INI mtime + content fingerprint. Compared
        // against current state every kSeedCheckPeriod frames; mtime
        // bump → set needs_revalidation, schedule a training cycle.
        struct RevalidationStatus {
            bool        needs_revalidation = false;
            std::string reason;            // "version_mismatch" | "seed_changed" | ""
            std::string trained_against_version;
            std::string live_target_version;
            bool        background_cycle_running = false;
            uint64_t    background_cycle_frame_started = 0;
            uint64_t    background_cycle_frame_finished = 0;
        };
        RevalidationStatus revalidation_status() const;

        // Manually trigger an asynchronous training cycle. Detached
        // thread; safe to call from API handler. Returns false if a
        // background cycle is already running.
        bool trigger_background_training();

        static constexpr uint64_t kRevalidationDelayFrames = 1800; // ~30s at 60fps
        static constexpr uint64_t kSeedCheckPeriodFrames   = 3600; // ~60s at 60fps

        // ── Persistence (mostly internal, exposed for tests/diagnostics) ─

        nlohmann::json snapshot_to_unified_json() const;
        bool load_from_unified_json(const nlohmann::json &doc, std::string &error);
        bool save_unified() const;

    private:
        struct AspectEntry {
            float          achieved      = 0.0f;
            std::string    learn_source;
            // Live state. Stored as plain values; protected by the
            // controller's mutex (note_observation and snapshot_aspects
            // both acquire the same lock, so atomics here would add
            // complexity without gain).
            float          live_hit_rate         = 0.0f;
            uint64_t       last_observation_frame = 0;
        };

        // Storage is a flat vector + an index map. Iteration is rare;
        // observation lookups go through the map for O(1).
        mutable std::mutex                                                       mutex_;
        std::vector<std::pair<AspectId, AspectEntry>>                            aspects_;
        std::unordered_map<AspectId, std::size_t, AspectIdHash>                  index_;

        std::atomic<uint64_t>                                                    frame_counter_{0};
        std::atomic<uint64_t>                                                    initialized_at_frame_{0};
        std::atomic<bool>                                                        initialized_{false};
        std::atomic<bool>                                                        training_active_{false};
        std::string                                                              loaded_from_path_;
        std::string                                                              trained_against_iso_;
        std::string                                                              trained_against_file_version_;

        // v0.22 Phase 4 — revalidation state.
        std::atomic<bool>                                                        needs_revalidation_{false};
        std::string                                                              revalidation_reason_;
        std::string                                                              revalidation_live_version_;
        std::atomic<uint64_t>                                                    pending_revalidation_at_frame_{0};
        std::atomic<bool>                                                        background_cycle_running_{false};
        std::atomic<uint64_t>                                                    background_cycle_started_frame_{0};
        std::atomic<uint64_t>                                                    background_cycle_finished_frame_{0};
        std::atomic<uint64_t>                                                    next_seed_check_frame_{kSeedCheckPeriodFrames};
        std::filesystem::file_time_type                                          last_seed_ini_mtime_{};
        std::filesystem::path                                                    last_seed_ini_path_;

        // Helpers
        AspectEntry &ensure_entry_unlocked(const AspectId &id);
        AspectStatus build_status_unlocked(const AspectId &id, const AspectEntry &e, uint64_t now_frame) const;

        // Phase 4 helpers
        void check_for_seed_changes_unlocked();
        void mark_revalidation_unlocked(const std::string &reason);
        void run_background_training_async();

        // Migration: read legacy JSON files, populate registries, write
        // unified file, rename legacy → .bak. Best-effort; failures
        // logged, not thrown.
        bool migrate_from_legacy_files();

        // Achievement computation per kind. Each function reads the
        // relevant runtime subsystem and returns a (target → achieved)
        // map plus a learn_source label.
        std::unordered_map<std::string, float> compute_shader_hash_achievements(std::string &learn_source) const;
        std::unordered_map<std::string, float> compute_texture_slot_achievements(std::string &learn_source) const;
        std::unordered_map<std::string, float> compute_constant_tuple_achievements(std::string &learn_source) const;
        std::unordered_map<std::string, float> compute_rest_alias_achievements(std::string &learn_source) const;
        std::unordered_map<std::string, float> compute_shape_fingerprint_achievements(std::string &learn_source) const;
    };

    TrainingController &training_controller();

} // namespace shadingway::core
