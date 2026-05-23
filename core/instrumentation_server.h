// shadingway/core/instrumentation_server.h
//
// Worker F in the threading model. Runs an embedded HTTP listener (cpp-httplib)
// on 127.0.0.1 for live introspection of addon state. Opt-in via settings;
// disabled by default.
//
// Endpoints (Phase 0.5):
//   GET  /api/v1/status    - addon version, mode, worker stats
//   GET  /api/v1/state     - most recent AddonStateSnapshot as JSON
//   GET  /api/v1/settings  - current Settings snapshot as JSON
//   PUT  /api/v1/settings  - replace settings (validated; persisted to disk)
//
// More endpoints will be registered by later-phase modules. Phase 0.5 keeps
// the registration list hardcoded inside this class; if/when the endpoint set
// grows beyond ~10, refactor to a registration table.

#pragma once

#include "settings.h"
#include "worker_thread.h"

#include <memory>
#include <string>

// Forward declaration to avoid pulling httplib.h into the header. The Pimpl
// owns the httplib::Server instance.
namespace shadingway::core
{

    class InstrumentationServerImpl;

    class InstrumentationServer : public WorkerThread
    {
    public:
        explicit InstrumentationServer(InstrumentationSettings settings);
        ~InstrumentationServer() override;

    protected:
        void run_loop() override;
        void on_stop_requested() override;

    private:
        InstrumentationSettings settings_;
        std::unique_ptr<InstrumentationServerImpl> impl_;
    };

} // namespace shadingway::core
