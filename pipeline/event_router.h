// shadingway/pipeline/event_router.h
//
// Single entry point for Phase 1 ReShade event registration. Handles all the
// pipeline-tracking / observation work; dispatches to subsystems (shader_manager,
// frame_stats, event_log) and the per-command-list state container.
//
// The router also owns:
//   - The atomic active-runtime pointer (set by init_effect_runtime, consumed
//     by deferred control actions like reload-effects).
//   - The pending-reload-effects flag, exposed for the instrumentation API.

#pragma once

#include <reshade.hpp>

namespace shadingway::pipeline::event_router
{

    // Register all Phase 1 events. Call once at addon load (after register_addon
    // but before init_device fires).
    void register_events();

    // Unregister. Call at addon unload.
    void unregister_events();

    // Queues a ReShade reload_effects() call to fire on the next reshade_present.
    // Returns immediately; safe to call from any thread (e.g., the
    // instrumentation HTTP handler).
    void request_reload_effects();

    // Returns whether we currently hold a live runtime pointer (i.e., a ReShade
    // runtime has been initialized and not yet destroyed). Diagnostic only.
    bool has_active_runtime();

    // Master kill-switch. When disabled, every hot-path event handler returns
    // immediately at the top of the function - no CRC32, no profile lookup, no
    // extraction, no census, no state-machine tick. Command-list lifecycle and
    // device/runtime lifecycle still fire normally so things stay consistent
    // when re-enabled. Intended for A/B FPS measurement and emergency bypass.
    //
    // Default: enabled.
    //
    // Thread-safe: backed by std::atomic with acquire/release ordering.
    void set_enabled(bool enabled);
    bool is_enabled();

} // namespace shadingway::pipeline::event_router
