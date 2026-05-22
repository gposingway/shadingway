// shadingway/core/diagnostics_worker.h
//
// Worker B in the threading model: consumes AddonStateSnapshot messages from
// the queue and writes shadingway.addon-state.json to disk. Throttles to at
// most one write per kMinWriteIntervalMs milliseconds; if multiple snapshots
// arrive within that window, only the latest is persisted (coalescing).

#pragma once

#include "addon_state.h"
#include "diagnostics_queue.h"
#include "worker_thread.h"

#include <chrono>
#include <cstddef>

namespace shadingway::core {

class DiagnosticsWorker : public WorkerThread {
public:
    DiagnosticsWorker();

    // The producer queue. Event handlers call publish_snapshot(runtime, worker.queue()).
    DiagnosticsQueue<AddonStateSnapshot>& queue() { return queue_; }

protected:
    void run_loop() override;

private:
    // How many snapshots can be in-flight before producers start dropping.
    // The queue is small because we coalesce; producers can lose a few writes
    // if the worker is briefly stalled without affecting correctness.
    static constexpr std::size_t kQueueCapacity = 32;

    // Minimum interval between disk writes (snapshots are coalesced inside).
    static constexpr int kMinWriteIntervalMs = 250;

    DiagnosticsQueue<AddonStateSnapshot> queue_;
};

} // namespace shadingway::core
