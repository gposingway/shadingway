// shadingway/src/domain/ui_bypass_service.h
//
// Without this, ReShade's post-processing pipeline runs at the END of
// the frame on the back buffer — which already has the FFXIV HUD/UI
// drawn on top. DoF blurs the HUD; bloom bleeds menus; color grading
// affects on-screen text. The fix v0.22 used (and that v0.30 had not
// yet restored, hence the v0.30.18 regression report): call
// `runtime->render_effects()` ONCE per frame at the moment the first
// UI shader is about to draw. ReShade's effects then process the
// pre-UI image; the UI draws on top, untouched.
//
// Field-validated knobs from v0.22:
//   - Trigger on the UI group (NOT UI_2 — too late in the frame).
//   - Fire BEFORE the draw is recorded (we hook in on_draw, the
//     copy/effects work goes onto the cmd_list ahead of the draw).
//   - Target the UI shader's OWN render target slot 0, NOT the back
//     buffer. FFXIV's subsequent composition lifts our work onto the
//     back buffer naturally; subsequent UI draws on the same RT land
//     ON TOP of the effects.
//   - Resolution gate: only fire when RT 0 is at backbuffer res, so
//     render_effects doesn't latch to a tiny offscreen UI element
//     (name plate, icon, cursor pre-render) firing earlier in the
//     frame.
//
// Observability — every UI-classified draw the bridge dispatches here
// is captured in a small ring buffer with the shader SHA, RT
// dimensions/format, and the decision we made. The /api/v1/ui-bypass/
// observations endpoint reads it; this is how we debug live without
// rebuild-and-pray.
//
// Cooperative-mode discipline: when REST is detected, default OFF.
// REST owns the bypass; we don't compete. Configuration.ui_bypass_enabled
// is the single source of truth; composition::apply_ui_bypass wires it
// to the atomic flag here and ANDs with the publishing-mode gate.

#pragma once

#include "../infra/sha256.h"
#include "shader.h"

#include <reshade.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace shadingway::domain {

class UiBypassService {
public:
    void on_init_runtime(reshade::api::effect_runtime* rt);
    void on_destroy_runtime(reshade::api::effect_runtime* rt);

    void set_enabled(bool on) { enabled_.store(on, std::memory_order_release); }
    bool enabled() const      { return enabled_.load(std::memory_order_acquire); }

    // Called from reshade_bridge::on_draw on every classified UI draw
    // BEFORE the draw is recorded onto the cmd_list. Decides whether
    // to fire render_effects + captures an observation entry for the
    // debug ring regardless.
    //
    // `ps_handle` is the pipeline_handle of the bound pixel shader
    // (for SHA lookup via the bridge's pipeline cache; SHA goes into
    // the observation ring for cross-referencing with /api/v1/shaders).
    void trigger_pre_draw(reshade::api::command_list* cmd_list,
                          ShaderGroup group,
                          uint64_t ps_handle,
                          const ::shadingway::pipeline::Sha256Digest& sha,
                          const reshade::api::resource_view* render_targets,
                          uint32_t render_target_count,
                          uint64_t current_frame);

    enum class Decision : uint8_t {
        Fired               = 0,
        SkippedWrongTarget  = 1,  // RT 0 not at backbuffer resolution
        SkippedAlreadyFired = 2,  // gate already fired this frame
        SkippedNoTarget     = 3,  // RT 0 was null
        SkippedDisabled     = 4,  // service or runtime not ready
    };
    static const char* decision_name(Decision d);

    struct Observation {
        uint64_t                              frame              = 0;
        uint64_t                              pipeline_handle    = 0;
        ::shadingway::pipeline::Sha256Digest  sha{};
        uint32_t                              rt_width           = 0;
        uint32_t                              rt_height          = 0;
        uint32_t                              rt_format          = 0;  // reshade::api::format value
        Decision                              decision           = Decision::SkippedDisabled;
    };

    struct Stats {
        bool        enabled                = false;
        bool        runtime_attached       = false;
        uint64_t    triggers_total         = 0;
        uint64_t    last_trigger_frame     = 0;
        uint32_t    last_target_width      = 0;
        uint32_t    last_target_height     = 0;
        uint64_t    skipped_wrong_target   = 0;
        uint32_t    last_skipped_width     = 0;
        uint32_t    last_skipped_height    = 0;
    };
    Stats stats() const;

    // Returns a copy of the most recent N observations (most recent
    // first), capped at the ring capacity. Called by
    // /api/v1/ui-bypass/observations.
    std::vector<Observation> recent_observations(std::size_t limit = 64) const;

private:
    void push_observation(const Observation& obs);

    // 512 entries × ~1 useful entry per frame (we skip recording the
    // "already fired this frame" noise) = ~8 seconds of debug data
    // at 60Hz. With ~256 UI draws per frame in FFXIV the previous 256
    // ring filled up inside ONE frame, making cross-frame debugging
    // impossible.
    static constexpr std::size_t kRingCapacity = 512;

    std::atomic<bool>                                enabled_{false};
    std::atomic<reshade::api::effect_runtime*>       runtime_{nullptr};
    std::atomic<uint64_t>                            last_trigger_frame_{0};
    std::atomic<uint64_t>                            triggers_total_{0};
    std::atomic<uint64_t>                            last_target_wh_{0};
    std::atomic<uint64_t>                            skipped_wrong_target_{0};
    std::atomic<uint64_t>                            last_skipped_wh_{0};

    // Ring buffer of recent UI-group draws. Render-thread writer,
    // API-thread reader; serialised via ring_mutex_.
    mutable std::mutex                               ring_mutex_;
    std::array<Observation, kRingCapacity>           ring_{};
    std::size_t                                      ring_head_  = 0;  // next write index
    std::size_t                                      ring_count_ = 0;  // entries written (capped)
};

UiBypassService& ui_bypass_service();

} // namespace shadingway::domain
