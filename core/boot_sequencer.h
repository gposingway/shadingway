// shadingway/core/boot_sequencer.h
//
// Declarative boot-phase gate. Subsystems that need a stable runtime
// (UI bypass, extraction, etc.) declare the minimum phase they require;
// safe_call short-circuits modules whose required phase isn't met. No
// timer-based "wait 10 seconds and try again" - every advance is driven
// by a real-world signal observed from the ReShade event stream.
//
// Phase ladder (monotonic; never moves backward inside a session):
//
//   AddonLoaded         dllmain ran; static state initialised
//   DeviceReady         init_device fired; we have a live DX11 device
//   RuntimeReady        init_effect_runtime fired; effect runtime alive
//   FirstPresent        reshade_present fired at least once
//   ResolutionSettled   resolution_controller mode == Settled OR Discovering
//   PipelinesStable     no new init_pipeline events for the last N presents
//
// v0.16.5 - feather-touch synchronization. Module requirements live in
// a fixed-size `std::atomic<uint8_t>` array indexed by `ModuleId` enum.
// `module_ready()` is one relaxed atomic load (~2 ns); no `shared_mutex`,
// no hash, no string. Called from inside `safe_call` on every event
// handler, so this used to be ~80-150 ns of pure sync cost per event.

#pragma once

#include "module_id.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace shadingway::core
{

    enum class BootPhase : uint8_t
    {
        AddonLoaded = 0,
        DeviceReady = 1,
        RuntimeReady = 2,
        FirstPresent = 3,
        ResolutionSettled = 4,
        PipelinesStable = 5,
    };

    const char *phase_name(BootPhase p) noexcept;

    class BootSequencer
    {
    public:
        // Pipelines-stable threshold: number of consecutive presents with zero
        // new init_pipeline events before declaring stability. ~60 frames is one
        // second at 60 fps - long enough that mid-cutscene shader streaming
        // doesn't bounce us back, short enough that we don't wait forever.
        static constexpr int kPipelinesStableQuietFrames = 60;

        void initialize() noexcept;

        // Signal observers - called from the corresponding ReShade events.
        void note_device_ready() noexcept;
        void note_runtime_ready() noexcept;
        void note_first_present() noexcept;
        void note_resolution_settled() noexcept;
        void note_pipeline_created() noexcept;
        void on_present_tick() noexcept;

        void note_device_destroyed() noexcept;
        void note_runtime_destroyed() noexcept;

        BootPhase current_phase() const noexcept;
        bool is_at_least(BootPhase p) const noexcept;

        // Per-module required phase. ModuleId-indexed atomic array - one
        // relaxed atomic load per call.
        void register_required_phase(ModuleId id, BootPhase required) noexcept;
        BootPhase required_phase(ModuleId id) const noexcept;
        // Hot path: returns true iff the module's required phase has been
        // reached. One atomic load per call.
        bool module_ready(ModuleId id) const noexcept
        {
            const auto idx = static_cast<std::size_t>(id);
            if (idx >= kModuleCount)
                return true;
            const auto req = required_phase_[idx].load(std::memory_order_relaxed);
            return phase_.load(std::memory_order_relaxed) >= req;
        }

        struct Snapshot
        {
            BootPhase phase = BootPhase::AddonLoaded;
            const char *phase_label = "AddonLoaded";
            uint64_t pipelines_seen_total = 0;
            uint32_t quiet_present_frames = 0;
            bool device_alive = false;
            bool runtime_alive = false;
            uint64_t presents_total = 0;
            uint64_t ms_in_current_phase = 0;
            uint64_t ms_since_addon_loaded = 0;

            struct ModuleRequirement
            {
                std::string id; // snake_case (from module_id_string)
                BootPhase required;
                bool ready;
            };
            std::vector<ModuleRequirement> module_requirements;
        };

        Snapshot snapshot() const;

    private:
        void promote_to(BootPhase p) noexcept;

        std::atomic<uint8_t> phase_{static_cast<uint8_t>(BootPhase::AddonLoaded)};
        std::atomic<bool> device_alive_{false};
        std::atomic<bool> runtime_alive_{false};
        std::atomic<uint64_t> pipelines_seen_total_{0};
        std::atomic<uint64_t> presents_total_{0};
        std::atomic<uint32_t> quiet_frames_{0};
        std::atomic<bool> resolution_settled_signaled_{false};

        std::chrono::steady_clock::time_point boot_start_{};
        std::atomic<int64_t> phase_entered_us_{0};

        // ModuleId-indexed atomic array. Default 0 = AddonLoaded (always
        // open). register_required_phase() does a single atomic store.
        std::array<std::atomic<uint8_t>, kModuleCount> required_phase_{};

        // Cold-path tracking of which modules have registered, used by
        // snapshot() to emit only the meaningful rows in the API/overlay.
        mutable std::mutex cold_mutex_;
        std::array<bool, kModuleCount> registered_{};
    };

    BootSequencer &boot_sequencer();

} // namespace shadingway::core
