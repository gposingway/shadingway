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
#include "publishing_service.h"   // for BoundRt
#include "shader.h"

#include <reshade.hpp>

#include <atomic>
#include <cstdint>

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
                          const BoundRt* bound_rts,
                          uint32_t bound_rt_count,
                          uint64_t current_frame);

    enum class Decision : uint8_t {
        Fired               = 0,
        SkippedWrongTarget  = 1,
        SkippedAlreadyFired = 2,
        SkippedNoTarget     = 3,
        SkippedDisabled     = 4,
    };
    static const char* decision_name(Decision d);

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

private:
    std::atomic<bool>                                enabled_{false};
    std::atomic<reshade::api::effect_runtime*>       runtime_{nullptr};
    std::atomic<uint64_t>                            last_trigger_frame_{0};
    std::atomic<uint64_t>                            triggers_total_{0};
    std::atomic<uint64_t>                            last_target_wh_{0};
    std::atomic<uint32_t>                            last_target_format_{0};
    std::atomic<uint64_t>                            skipped_wrong_target_{0};
    std::atomic<uint64_t>                            last_skipped_wh_{0};
    std::atomic<uint32_t>                            last_skipped_format_{0};
};

UiBypassService& ui_bypass_service();

} // namespace shadingway::domain
