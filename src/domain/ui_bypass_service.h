// shadingway/src/domain/ui_bypass_service.h
//
// Without this, ReShade's post-processing pipeline runs at the END of
// the frame on the back buffer — which already has the FFXIV HUD/UI
// drawn on top. DoF blurs the HUD; bloom bleeds menus; color grading
// affects on-screen text. The fix: call `runtime->render_effects()`
// ONCE per frame at the moment the first UI shader is about to draw.
//
// Field-validated knobs from v0.22:
//   - Trigger on the UI group (NOT UI_2 — too late in the frame).
//   - Fire BEFORE the draw is recorded on the cmd_list.
//   - Target the UI shader's OWN render target slot 0, NOT the back
//     buffer.
//   - Resolution + colour-target gate: only fire when RT 0 is at
//     backbuffer dims AND in a colour-capable format (≥3 channels),
//     so render_effects doesn't latch to a tiny offscreen UI element
//     or a single-channel mask buffer.
//
// Observability — Observation events with per-frame dedup. Each
// UI-classified draw produces an event; events are deduped by
// (sha, decision) within a frame so the ring doesn't flood from
// ~256 UI draws/frame in FFXIV. The query engine reads the ring
// generically (see src/api/query_engine.{h,cpp}).

#pragma once

#include "../infra/sha256.h"
#include "shader.h"

#include <reshade.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace shadingway::domain {

class UiBypassService {
public:
    void on_init_runtime(reshade::api::effect_runtime* rt);
    void on_destroy_runtime(reshade::api::effect_runtime* rt);

    void set_enabled(bool on) { enabled_.store(on, std::memory_order_release); }
    bool enabled() const      { return enabled_.load(std::memory_order_acquire); }

    void trigger_pre_draw(reshade::api::command_list* cmd_list,
                          ShaderGroup group,
                          uint64_t ps_handle,
                          const ::shadingway::pipeline::Sha256Digest& sha,
                          const reshade::api::resource_view* render_targets,
                          uint32_t render_target_count,
                          uint64_t current_frame);

    enum class Decision : uint8_t {
        Fired               = 0,
        SkippedWrongTarget  = 1,
        SkippedAlreadyFired = 2,
        SkippedNoTarget     = 3,
        SkippedDisabled     = 4,
    };
    static const char* decision_name(Decision d);

    // Single observation event. Captured per UI-classified draw,
    // deduped within a frame by (sha, decision) so repeated identical
    // events from the same frame collapse to one entry.
    struct Observation {
        uint64_t                              frame              = 0;
        uint64_t                              pipeline_handle    = 0;
        ::shadingway::pipeline::Sha256Digest  sha{};
        uint32_t                              rt_width           = 0;
        uint32_t                              rt_height          = 0;
        uint32_t                              rt_format          = 0;
        Decision                              decision           = Decision::SkippedDisabled;
    };

    struct Stats {
        bool        enabled              = false;
        bool        runtime_attached     = false;
        uint64_t    triggers_total       = 0;
        uint64_t    last_trigger_frame   = 0;
        uint32_t    last_target_width    = 0;
        uint32_t    last_target_height   = 0;
        uint32_t    last_target_format   = 0;
        uint64_t    skipped_wrong_target = 0;
        uint32_t    last_skipped_width   = 0;
        uint32_t    last_skipped_height  = 0;
        uint32_t    last_skipped_format  = 0;
    };
    Stats stats() const;

    // Returns a copy of all observations in the ring (oldest first).
    // The query_engine source provider walks this for the
    // "ui_bypass_observations" table.
    std::vector<Observation> all_observations() const;

private:
    static constexpr std::size_t kRingCapacity = 4096;  // ~hundreds of frames at 5-10 events/frame after dedup

    void push_observation_unlocked(const Observation& obs);

    std::atomic<bool>                                enabled_{false};
    std::atomic<reshade::api::effect_runtime*>       runtime_{nullptr};
    std::atomic<uint64_t>                            last_trigger_frame_{0};
    std::atomic<uint64_t>                            triggers_total_{0};
    std::atomic<uint64_t>                            last_target_wh_{0};
    std::atomic<uint32_t>                            last_target_format_{0};
    std::atomic<uint64_t>                            skipped_wrong_target_{0};
    std::atomic<uint64_t>                            last_skipped_wh_{0};
    std::atomic<uint32_t>                            last_skipped_format_{0};

    mutable std::mutex                               ring_mutex_;
    std::array<Observation, kRingCapacity>           ring_{};
    std::size_t                                      ring_head_  = 0;
    std::size_t                                      ring_count_ = 0;
    // Per-frame dedup key set. Cleared on frame boundary. Key is
    // (sha first-8-bytes << 8) | decision_byte. Bounds ring growth
    // from FFXIV's ~256 UI draws/frame down to ~5-10 unique events.
    std::unordered_set<uint64_t>                     frame_dedup_keys_;
    uint64_t                                         frame_dedup_frame_ = 0;
};

UiBypassService& ui_bypass_service();

} // namespace shadingway::domain
