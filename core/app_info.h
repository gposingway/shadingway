// shadingway/core/app_info.h
//
// Process-wide "set once at startup, read many times" facts about the host
// process and adjacent addons. Populated by detect_target() / detect_rest()
// called from DllMain on a worker thread; surfaced via the instrumentation
// API's /info and /status endpoints.

#pragma once

#include "../ffxiv/target_detector.h"
#include "../integration/rest_detector.h"

namespace shadingway::core
{

    // Initial population (idempotent). Call once after detectors complete.
    void set_target_info(const ffxiv::TargetInfo &info);
    void set_rest_info(const integration::RestInfo &info);

    // Thread-safe read of the captured snapshots. Returns a copy.
    ffxiv::TargetInfo get_target_info();
    integration::RestInfo get_rest_info();

    // Effective mode resolution: combines forced_mode setting with rest_present.
    // Returns "standalone" or "cooperative" - the actual operating mode given
    // current state. Useful for /status output.
    const char *resolve_effective_mode_string();

    // v0.20 — Cooperative silence gate. Returns true when Shadingway is the
    // active publisher to ReShade's surface (texture bindings + uniform
    // pushes). False in cooperative mode, where REST owns the surface and
    // Shadingway is a pure observer. Capture pipelines still run regardless;
    // only emission to ReShade is gated.
    //
    // Cheap to call (one mutex acquisition for settings snapshot + one for
    // rest_info), but the only positive bind sites query it. Per-frame hot
    // paths never see it.
    bool publishing_armed();

} // namespace shadingway::core
