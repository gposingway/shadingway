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
//
// Cooperative-mode discipline: when REST is detected, default OFF.
// REST owns the bypass; we don't compete. Configuration.ui_bypass_enabled
// is the single source of truth; composition::apply_ui_bypass wires it
// to the atomic flag here.

#pragma once

#include "shader.h"

#include <reshade.hpp>

#include <atomic>
#include <cstdint>

namespace shadingway::domain {

class UiBypassService {
public:
    void on_init_runtime(reshade::api::effect_runtime* rt);
    void on_destroy_runtime(reshade::api::effect_runtime* rt);

    // Configuration mirror — Configuration.ui_bypass_enabled drives this
    // via composition::apply_ui_bypass. Default OFF so the addon doesn't
    // start meddling with frame composition until the user opts in
    // (auto-flipped ON when publishing mode = standalone, OFF when
    // cooperative).
    void set_enabled(bool on) { enabled_.store(on, std::memory_order_release); }
    bool enabled() const      { return enabled_.load(std::memory_order_acquire); }

    // Called from reshade_bridge::on_draw on every classified draw
    // BEFORE the draw is recorded onto the cmd_list. If the group is
    // the configured trigger (UI by default) and we haven't fired
    // this frame, runs render_effects() on the bound RT 0. Cheap
    // when conditions don't match; single atomic read on the fast
    // path.
    void trigger_pre_draw(reshade::api::command_list* cmd_list,
                          ShaderGroup group,
                          const reshade::api::resource_view* render_targets,
                          uint32_t render_target_count,
                          uint64_t current_frame);

    struct Stats {
        bool        enabled              = false;
        bool        runtime_attached     = false;
        uint64_t    triggers_total       = 0;
        uint64_t    last_trigger_frame   = 0;
    };
    Stats stats() const;

private:
    std::atomic<bool>                                enabled_{false};
    std::atomic<reshade::api::effect_runtime*>       runtime_{nullptr};
    std::atomic<uint64_t>                            last_trigger_frame_{0};
    std::atomic<uint64_t>                            triggers_total_{0};
};

UiBypassService& ui_bypass_service();

} // namespace shadingway::domain
