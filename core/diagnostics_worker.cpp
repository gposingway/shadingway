// shadingway/core/diagnostics_worker.cpp

#include "pch.h"
#include "diagnostics_worker.h"

#include "live_state.h"
#include "logging.h"

#include <memory>
#include <optional>

namespace shadingway::core
{

    DiagnosticsWorker::DiagnosticsWorker()
        : WorkerThread("diagnostics"), queue_(kQueueCapacity) {}

    void DiagnosticsWorker::run_loop()
    {
        using clock = std::chrono::steady_clock;
        auto last_write = clock::time_point::min();

        while (!stop_requested())
        {
            // Wait up to 100ms for a snapshot; this lets us cooperate with stop().
            auto opt = queue_.pop(std::chrono::milliseconds(100));
            if (!opt.has_value())
                continue;

            AddonStateSnapshot latest = std::move(*opt);

            // Coalesce: drain any additional snapshots that arrived while we were
            // dequeuing. Keep only the latest.
            while (true)
            {
                auto more = queue_.pop(std::chrono::milliseconds(0));
                if (!more.has_value())
                    break;
                latest = std::move(*more);
            }

            const auto now = clock::now();
            const auto since_last = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_write);
            if (since_last.count() < kMinWriteIntervalMs)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(kMinWriteIntervalMs - since_last.count()));
            }

            // Publish to the in-memory live snapshot before disk write - the
            // instrumentation server reads from this without any disk round-trip.
            set_live_addon_state(std::make_shared<const AddonStateSnapshot>(latest));

            if (write_snapshot_to_disk(latest))
            {
                last_write = clock::now();
            }
        }

        // Drain remaining snapshots before exit so we don't drop the last write
        // on shutdown (e.g., DLL_PROCESS_DETACH after a final preset change).
        while (true)
        {
            auto opt = queue_.pop(std::chrono::milliseconds(0));
            if (!opt.has_value())
                break;
            set_live_addon_state(std::make_shared<const AddonStateSnapshot>(*opt));
            write_snapshot_to_disk(*opt);
        }

        if (queue_.dropped_count() > 0)
        {
            logging::warning(std::string("diagnostics: dropped ") +
                             std::to_string(queue_.dropped_count()) +
                             " snapshots during session (queue full)");
        }
    }

} // namespace shadingway::core
