// shadingway/core/rendering_steady.h
//
// Sliding-window "is the render loop currently steady?" gate.
//
// Distinct from BootSequencer (monotonic phases - never roll back inside
// a session) and ActivityController (discovery state machine - promoted
// once we've seen the world). RenderingSteady is the watchdog for
// transient discontinuities AT ANY POINT in the session:
//
//   - Long frame-time delta (alt-tab, minimize, Dalamud load, GPU stall)
//   - effect_runtime recreated (resolution change, swap-chain recreate)
//   - device recreated (display hot-plug, driver recovery)
//   - Pipeline surge (zone transition, cutscene boundary)
//
// Anything that risks ReShade + the cmd_list being in a half-consistent
// state - i.e. anything that risks `runtime->render_effects()` SEH'ing -
// is what we're guarding against here. The 3 historical UI Bypass faults
// happened DURING a pause; the boot sequencer's PipelinesStable phase
// caught the initial Dalamud-load window but doesn't protect against
// subsequent pauses.
//
// Same hot-path discipline as the other gates: one relaxed atomic load
// (~2 ns) per query. Consumers (today: ui_bypass) check `is_steady()`
// early; updates happen from real-world signals (per-present timing,
// init events, pipeline-creation surge detector).

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>

namespace shadingway::core
{

    class RenderingSteady
    {
    public:
        // Tunables.
        static constexpr double kPauseThresholdMs = 200.0; // single frame > this = pause
        static constexpr int kRecoveryFramesRequired = 30; // ~0.5 s @ 60 fps
        // Pipeline-surge detector: more than this many init_pipeline events
        // in `kPipelineSurgeWindowPresents` consecutive presents = surge.
        // Tuned to fire on zone transitions but stay quiet during normal play.
        static constexpr uint64_t kPipelineSurgeThreshold = 200;
        static constexpr uint64_t kPipelineSurgeWindowPresents = 3;

        void initialize() noexcept;

        // Hot path. Called from on_reshade_present. Measures frame-to-frame
        // wallclock delta; long delta → steady=false. Otherwise increments
        // the recovery counter and promotes back to steady=true once
        // kRecoveryFramesRequired consecutive normal frames pass.
        void on_present_tick() noexcept;

        // External pause signals. Each forces steady=false and resets the
        // recovery counter. Use these for events the per-present delta
        // can't observe (e.g., a runtime swap that happens within one frame).
        void note_runtime_recreated() noexcept;
        void note_device_recreated() noexcept;
        void note_pipeline_created() noexcept; // fed into surge detector

        // Hot path query - one relaxed atomic load.
        bool is_steady() const noexcept
        {
            return steady_.load(std::memory_order_relaxed);
        }

        struct Snapshot
        {
            bool steady;
            uint64_t consecutive_steady_frames;
            uint64_t pause_count_total;
            uint64_t last_pause_frame;
            std::string last_pause_reason;
            double last_frame_delta_ms;
            uint64_t pipelines_in_surge_window;
            uint64_t surge_window_start_frame;
            uint64_t frame_index;
        };
        Snapshot snapshot() const;

    private:
        void note_pause(const char *reason) noexcept;

        // Hot-path state.
        std::atomic<bool> steady_{false};
        std::atomic<uint64_t> consecutive_frames_{0};
        std::atomic<uint64_t> pause_count_total_{0};
        std::atomic<uint64_t> last_pause_frame_{0};
        std::atomic<uint64_t> frame_index_{0};

        // Pipeline surge detector (lock-free atomics).
        std::atomic<uint64_t> pipelines_in_window_{0};
        std::atomic<uint64_t> surge_window_start_frame_{0};

        // Cold-path: timestamps, reason strings.
        mutable std::mutex cold_mutex_;
        std::chrono::steady_clock::time_point last_present_time_{};
        std::string last_pause_reason_;
        double last_frame_delta_ms_ = 0.0;
    };

    RenderingSteady &rendering_steady();

} // namespace shadingway::core
