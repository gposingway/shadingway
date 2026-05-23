// shadingway/core/live_state.h
//
// Process-wide in-memory snapshots of the addon's observable state. The
// instrumentation server's GET endpoints read from these; the diagnostics
// worker updates them in lockstep with on-disk JSON writes. Holding an
// atomic<shared_ptr<const T>> lets readers grab an immutable view without
// any locking - they share ownership of the snapshot at the moment they read.

#pragma once

#include "addon_state.h"

#include <atomic>
#include <memory>

namespace shadingway::core
{

    // Replace the live AddonStateSnapshot. Called by the DiagnosticsWorker each
    // time it processes a snapshot from the queue. Old readers continue using
    // their already-held shared_ptr safely.
    void set_live_addon_state(std::shared_ptr<const AddonStateSnapshot> snapshot);

    // Returns the most recent snapshot or nullptr if none has been published yet.
    // The returned shared_ptr extends the snapshot's lifetime for as long as the
    // caller holds it - readers never see torn or in-progress state.
    std::shared_ptr<const AddonStateSnapshot> get_live_addon_state();

} // namespace shadingway::core
