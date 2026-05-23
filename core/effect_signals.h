// shadingway/core/effect_signals.h
//
// Preprocessor-definition signals exposed to ReShade .fx shaders. Lets
// community FFXIV shaders detect Shadingway's state at compile time and
// self-coordinate (KeepUI/RestoreUI shaders no-opping under bypass,
// CAS-style shaders skipping hardware sRGB conversion when render_effects
// fires mid-frame, etc.).
//
// We follow ReShade's `ADDON_<NAME>` namespace for state symbols so they
// sit next to the presence symbol ReShade auto-publishes (`ADDON_SHADINGWAY`
// for us, `ADDON_RESHADE_EFFECT_SHADER_TOGGLER` for REST). No need to
// publish a separate "installed" symbol - `ADDON_SHADINGWAY` IS that.
//
// Definitions published (via effect_runtime::set_preprocessor_definition):
//
//   ADDON_SHADINGWAY_ACTIVE              - 1 when extraction + bypass are
//                                          wired to the effect runtime.
//                                          0 in degenerate states (no
//                                          runtime, init failure).
//
//   ADDON_SHADINGWAY_PRESERVE_UI_ACTIVE  - 1 when FFXIV UI bypass is active
//                                          in the process, regardless of
//                                          who is driving it: true in
//                                          Standalone (Shadingway's own
//                                          bypass) AND in Cooperative
//                                          (REST detected). Shaders should
//                                          treat this as "mid-frame
//                                          render_effects is happening
//                                          against a pre-UI RT" and
//                                          compensate accordingly (e.g.,
//                                          drop SRGBTexture/SRGBWriteEnable
//                                          when targeting :COLOR). 0 when
//                                          nothing is doing UI bypass.
//
// Values are set ONCE at on_init_effect_runtime. Runtime toggles (e.g., the
// overlay's "enable UI bypass" checkbox) update the stored state but do NOT
// trigger a reshade reload - calling reload_effects() from within an addon
// event handler risks re-entrancy. Users who toggle bypass mid-session
// should reload effects manually via ReShade's "Reload" button to pick up
// the new ADDON_SHADINGWAY_PRESERVE_UI_ACTIVE value.

#pragma once

#include <atomic>
#include <reshade.hpp>

namespace shadingway::core
{

    class EffectSignals
    {
    public:
        // Called from event_router::on_init_effect_runtime. Records the runtime
        // and immediately publishes the current values of all three definitions.
        void on_init_effect_runtime(reshade::api::effect_runtime *runtime);

        // Called from event_router::on_destroy_effect_runtime. Clears the
        // runtime pointer so subsequent toggles don't try to use a dead runtime.
        void on_destroy_effect_runtime(reshade::api::effect_runtime *runtime);

        // Called by ui_bypass::set_enabled when the bypass toggle changes. Stores
        // the new value and publishes it to the runtime (if any). NOTE: does NOT
        // call reload_effects - the new preprocessor value will only take effect
        // on the next manual effect reload. v1 trade-off; v2 may queue a reload
        // via a deferred-action mechanism if this becomes a UX friction point.
        void set_preserve_ui_active(bool active);

        // Mode setter - called once at DllMain after REST detection. Encodes
        // whether we're in Standalone (no REST) or Cooperative (REST present).
        // ADDON_SHADINGWAY_ACTIVE reads as 1 in both modes today; reserved for
        // future granularity (e.g., 0 when extraction is forced off by config).
        void set_active(bool active);

        // Called from event_router's reshade_reloaded_effects hook. The user
        // (or our own deferred-reload action) triggered an effect reload, which
        // re-compiled every .fx with the current preprocessor definitions -
        // so any pending "needs_reload" state is now resolved. Clears the flag.
        void on_effects_reloaded(reshade::api::effect_runtime *runtime);

        // Overlay queries this to render the "Reload ReShade effects to apply"
        // hint near the UI bypass toggle. True when a signal value has changed
        // AFTER the initial publish (so already-compiled effects are stale).
        bool needs_reload() const noexcept
        {
            return needs_reload_.load(std::memory_order_acquire);
        }

    private:
        void publish_all();
        void publish_one(reshade::api::effect_runtime *rt,
                         const char *name, const char *value);

        std::atomic<reshade::api::effect_runtime *> runtime_{nullptr};
        std::atomic<bool> active_{true};              // ADDON_SHADINGWAY_ACTIVE
        std::atomic<bool> preserve_ui_active_{false}; // ADDON_SHADINGWAY_PRESERVE_UI_ACTIVE
        // True if a signal value changed after on_init_effect_runtime - the
        // .fx shaders compiled with the OLD value and need a reload to pick
        // up the new one. Cleared on on_effects_reloaded.
        std::atomic<bool> needs_reload_{false};
    };

    EffectSignals &effect_signals();

} // namespace shadingway::core
