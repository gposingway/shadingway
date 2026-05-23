// shadingway/core/addon_state.h
//
// Owns the in-memory + on-disk model of shadingway.addon-state.json. Producers
// (ReShade event handlers running on whatever thread the runtime calls them on)
// call publish_snapshot() - that runs synchronously enough to read everything
// from the runtime, packages a self-contained Snapshot, and hands it to the
// DiagnosticsWorker via the queue. The worker writes JSON off-thread.
//
// The output JSON SCHEMA is preserved bit-for-bit from the pre-refactor build
// (pid, preset, effects, display, definitions, static_properties). Phase 1+
// will add new top-level keys (shadingway, engine_data) without disturbing the
// existing ones.

#pragma once

#include "diagnostics_queue.h"

#include <cstdint>
#include <map>
#include <memory>
#include <reshade.hpp>
#include <string>

namespace shadingway::core
{

    // Self-contained, owns all strings, safe to move across threads.
    struct AddonStateSnapshot
    {
        uint32_t process_id = 0;
        std::string preset_path;
        std::string preset_name;
        std::string preset_collection;
        bool effects_enabled = true;
        uint32_t display_width = 0;
        uint32_t display_height = 0;
        float display_aspect_ratio = 0.0f;
        std::string display_screen_type;
        bool include_definitions = false; // mirrors debug_mode at the time of snapshot
        std::map<std::string, std::string> definitions;
        std::map<std::string, std::string> static_properties;
    };

    // --- Current preset path (thread-safe single source of truth) ---
    // The preset path is set when on_preset_change fires (which receives the path
    // directly) and read by all other producers. Mutated rarely; readers can use
    // the snapshot returned by get_current_preset_path() without locking.
    void set_current_preset_path(std::string path);
    std::string get_current_preset_path();

    // Producer side. Builds an AddonStateSnapshot from the runtime (must be called
    // on the runtime's event thread) and publishes it to the DiagnosticsWorker's
    // queue. Returns false if the queue is full / closed; producer never blocks.
    bool publish_snapshot(reshade::api::effect_runtime *runtime,
                          DiagnosticsQueue<AddonStateSnapshot> &queue);

    // Worker side. Serializes the snapshot to shadingway.addon-state.json using an
    // atomic .tmp + rename. Should only be invoked from the DiagnosticsWorker
    // thread. Returns true on success.
    bool write_snapshot_to_disk(const AddonStateSnapshot &snapshot);

    // Pure function: build the JSON document for a snapshot. Shared by the disk
    // writer and the instrumentation server's GET /api/v1/state handler.
    // (Returns nlohmann::json via void* opaque pointer to avoid pulling the JSON
    // header into this header file - the caller in addon_state.cpp /
    // instrumentation_server.cpp directly produces nlohmann::json.)
    // The actual implementation lives in addon_state.cpp; callers include
    // <nlohmann/json.hpp> and call the inline shim below.
    std::string snapshot_to_json_string(const AddonStateSnapshot &s, int indent = 4);

} // namespace shadingway::core
