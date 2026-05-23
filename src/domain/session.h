// shadingway/src/domain/session.h
//
// The Session aggregate. The runtime singleton — holds global state
// that doesn't belong inside any one Shader or Surface.
//
// One state machine. Three states. The boot phases / settle watchdogs /
// six-state controllers of v0.22 collapse here.

#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>

namespace shadingway::domain {

// ─────────────────────────────────────────────────────────────────────
// Value objects
// ─────────────────────────────────────────────────────────────────────

enum class Activity : uint8_t {
    Bootstrapping,  // pre-first-present
    Discovering,    // building up the classification picture
    Steady,         // hit rate stable; lite-mode-eligible (but no work skipped)
};

const char* activity_name(Activity a);

enum class PublishingMode : uint8_t {
    Disabled,       // master kill: emit nothing
    Standalone,     // emit to ReShade as the sole publisher
    Cooperative,    // REST detected; we observe, REST publishes
};

const char* publishing_mode_name(PublishingMode m);

enum class TrainingLifecycle : uint8_t {
    Initialized,    // no classifications yet
    Operational,    // seed loaded, matcher has classified at least 1 shader
    Validated,      // all known aspects have crossed their threshold
};

const char* training_lifecycle_name(TrainingLifecycle l);

struct GameTarget {
    std::string  exe_filename;
    std::string  exe_path;
    std::string  file_version;       // PE FileVersion (e.g. "7.5.0.0")
    std::string  product_version;    // PE ProductVersion (e.g. "Dawntrail 7.5")
};

struct TrainingState {
    TrainingLifecycle                       lifecycle      = TrainingLifecycle::Initialized;
    std::unordered_map<std::string, float>  achieved_by_aspect; // e.g. "shader_hash:Normals" → 0.99
    std::string                             last_trained_at;    // ISO-8601 UTC
};

struct Counters {
    uint64_t presents     = 0;
    uint64_t draws        = 0;
    uint64_t dispatches   = 0;
    uint64_t pipelines    = 0;
};

// ─────────────────────────────────────────────────────────────────────
// Aggregate root
// ─────────────────────────────────────────────────────────────────────

class Session {
public:
    Session() = default;

    Activity         activity()        const { return activity_; }
    PublishingMode   publishing_mode() const { return publishing_mode_; }
    const GameTarget&     target()           const { return target_; }
    const TrainingState&  training()         const { return training_; }
    const Counters&       counters()         const { return counters_; }
    uint64_t              frame_index()      const { return frame_index_; }

    // ── State transitions ────────────────────────────────────────────

    void set_target(GameTarget t)            { target_ = std::move(t); }
    void set_publishing_mode(PublishingMode m) { publishing_mode_ = m; }

    // Activity transitions are explicit operations, not setters. Each one
    // names *why* the transition happened so the caller can't accidentally
    // demote a Steady session without reason.
    void promote_to_discovering() {
        if (activity_ == Activity::Bootstrapping)
            activity_ = Activity::Discovering;
    }
    void promote_to_steady() {
        if (activity_ == Activity::Discovering)
            activity_ = Activity::Steady;
    }
    void demote_to_discovering(const std::string& reason) {
        if (activity_ == Activity::Steady) {
            activity_ = Activity::Discovering;
            last_demotion_reason_ = reason;
        }
    }
    const std::string& last_demotion_reason() const { return last_demotion_reason_; }

    // ── Observation feed ─────────────────────────────────────────────

    void note_present() {
        ++counters_.presents;
        ++frame_index_;
    }
    void note_draw()       { ++counters_.draws; }
    void note_dispatch()   { ++counters_.dispatches; }
    void note_pipeline()   { ++counters_.pipelines; }

    // Bulk-add counters. reshade_bridge accumulates draws/dispatches
    // via atomic deltas on the hot path and flushes here once per
    // present so we don't take the repository mutex per event.
    void add_counters(uint64_t draws, uint64_t dispatches) {
        counters_.draws      += draws;
        counters_.dispatches += dispatches;
    }

    // ── Training updates ─────────────────────────────────────────────

    void record_training_run(TrainingState state) {
        training_ = std::move(state);
    }

    bool is_validated() const {
        return training_.lifecycle == TrainingLifecycle::Validated;
    }

private:
    Activity         activity_         = Activity::Bootstrapping;
    PublishingMode   publishing_mode_  = PublishingMode::Standalone;
    GameTarget       target_;
    TrainingState    training_;
    Counters         counters_;
    uint64_t         frame_index_      = 0;
    std::string      last_demotion_reason_;
};

} // namespace shadingway::domain
