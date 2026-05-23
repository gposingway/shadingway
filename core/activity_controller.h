// shadingway/core/activity_controller.h
//
// Tool-level activity gate. Three monotonic states (within a session):
//
//   Bootstrapping → Discovering → Settled
//
// Insight (Leon, v0.16.7): the FFXIV exe version cannot change mid-process.
// So "do I need to rediscover shader hashes?" is a startup decision, not a
// continuous one. Once we've reached Settled - verified hash set covers
// the live exe and downstream extraction is producing - the entire
// discovery/analysis pipeline (SHA-256 worker, DXBC parser, signature
// matcher, profile-bytecode capture, statistical constant aggregation,
// descriptor heap mirroring) can shut down for the rest of the session.
//
// Only the runtime-output paths stay live in Settled:
//   * bind_pipeline hash→group classifier
//   * push_descriptors CB-slot observer (for constant capture filter)
//   * map/unmap/update_buffer_region constant capture
//   * draw/dispatch classifier + extraction trigger
//   * reshade_present uniform push
//
// Demotion path (Settled → Discovering): explicit user "Retrain" click,
// OR an auto-demote when a small threshold of unknown hashes accumulate
// in a short window (a safety net; the design expects this to be rare).

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace shadingway::core
{

    enum class ActivityLevel : uint8_t
    {
        Bootstrapping = 0, // boot phase < FirstPresent - nothing meaningful yet
        Discovering = 1,   // Layer 3 / DXBC / signature workers analysing
        Settled = 2,       // hash set + extraction complete; analysis machinery off
    };

    const char *activity_level_name(ActivityLevel l) noexcept;

    class ActivityController
    {
    public:
        // Tunables - promotion eligibility.
        static constexpr int kQuietPipelinesFrames = 180; // ~3 s @ 60 fps - cold start
        static constexpr int kQuietConstantsFrames = 180;
        static constexpr int kQuietPipelinesFramesHot = 30; // ~0.5 s - cache-hit fast path
        static constexpr int kQuietConstantsFramesHot = 30;
        static constexpr int kSettledHitRatePct = 50;
        // Auto-demote: more than this many unknown hashes in the window forces
        // a return to Discovering. Tunable; conservative defaults.
        static constexpr int kUnknownHashWindowSec = 10;
        static constexpr int kUnknownHashThreshold = 5;

        void initialize() noexcept;

        // Hot-path queries - relaxed atomic loads, ~2 ns each.
        ActivityLevel level() const noexcept
        {
            return static_cast<ActivityLevel>(level_.load(std::memory_order_relaxed));
        }
        bool is_settled() const noexcept
        {
            return level_.load(std::memory_order_relaxed) ==
                   static_cast<uint8_t>(ActivityLevel::Settled);
        }
        bool is_discovering() const noexcept
        {
            return level_.load(std::memory_order_relaxed) ==
                   static_cast<uint8_t>(ActivityLevel::Discovering);
        }

        // Signal observers. Called from event handlers / present.
        // `note_new_pipeline_known` and `note_new_pipeline_unknown` track the
        // "is steady?" signal during Discovering and the auto-demote signal
        // during Settled.
        void note_new_pipeline_known() noexcept;
        void note_new_pipeline_unknown() noexcept;
        void note_constant_promoted() noexcept;
        void on_present_tick() noexcept;

        // Called once at startup after boot reaches DeviceReady.
        void transition_to_discovering() noexcept;

        // v0.16.8: tell the controller whether a discovery cache was successfully
        // applied at startup. When true, the quiet-window thresholds shrink from
        // ~3 s to ~0.5 s - we only need a brief validation window before trusting
        // the cache. Default: false (cold-start full discovery).
        void set_cache_hit(bool hit) noexcept;
        bool cache_hit() const noexcept
        {
            return cache_hit_.load(std::memory_order_relaxed);
        }

        // User-initiated. Returns the addon to Discovering, resetting the
        // quiet-window counters so promotion to Settled has to be re-earned.
        void request_retrain() noexcept;

        // Cold-path callbacks. Modules that want to know about promotions
        // register a function to flip their internal short-circuit flag.
        // Callbacks fire once per transition, on the present-tick thread.
        void on_enter_settled(std::function<void()> cb);
        void on_exit_settled(std::function<void()> cb);

        struct Snapshot
        {
            ActivityLevel level;
            const char *level_label;
            uint64_t ms_in_current_level;
            uint64_t ms_since_init;
            uint64_t presents_at_level_entry;
            uint64_t presents_total;
            uint64_t quiet_pipelines_frames;
            uint64_t quiet_constants_frames;
            uint64_t unknown_hashes_in_window;
            uint64_t promotions_to_settled;
            uint64_t demotions_from_settled;
        };
        Snapshot snapshot() const;

    private:
        void promote_to_settled() noexcept;
        void demote_from_settled(const char *reason) noexcept;
        void fire_callbacks(bool entering_settled) noexcept;

        std::atomic<uint8_t> level_{static_cast<uint8_t>(ActivityLevel::Bootstrapping)};
        std::atomic<bool> cache_hit_{false};

        // Promotion-window counters.
        std::atomic<uint32_t> quiet_pipelines_frames_{0};
        std::atomic<uint32_t> quiet_constants_frames_{0};

        // Auto-demote window.
        std::atomic<uint64_t> unknown_hashes_window_start_us_{0};
        std::atomic<uint32_t> unknown_hashes_in_window_{0};

        // Diagnostics
        std::atomic<uint64_t> presents_total_{0};
        std::atomic<uint64_t> presents_at_level_entry_{0};
        std::atomic<uint64_t> promotions_to_settled_{0};
        std::atomic<uint64_t> demotions_from_settled_{0};

        std::chrono::steady_clock::time_point init_time_{};
        std::atomic<int64_t> level_entered_us_{0};

        // Callback registry - cold path only.
        mutable std::mutex cb_mutex_;
        std::vector<std::function<void()>> on_enter_settled_cbs_;
        std::vector<std::function<void()>> on_exit_settled_cbs_;
    };

    ActivityController &activity_controller();

} // namespace shadingway::core
