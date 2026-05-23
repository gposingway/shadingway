// shadingway/core/settings.h
//
// Persistent settings model. Loaded from shadingway-settings.json next to the
// addon DLL; auto-created with defaults on first launch; re-normalized on
// every load thereafter (drops unrecognized keys, fills missing sections).
//
// The JSON shape mirrors this C++ struct tree 1:1. Each sub-namespace is its
// own object in the JSON so it's clear which subsystem owns each option.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include <string>

namespace shadingway::core
{

    // Mode override. Auto = no override (detect REST and choose accordingly).
    enum class ForcedMode
    {
        Auto,
        Cooperative,
        Standalone,
    };

    const char *to_string(ForcedMode mode);

    // --- Per-subsystem settings groups ---

    struct ModeSettings
    {
        // ForcedMode::Auto serializes as null; Cooperative/Standalone as strings.
        ForcedMode force = ForcedMode::Auto;
    };

    struct LoggingSettings
    {
        bool debug_mode = false;
    };

    struct InstrumentationSettings
    {
        // DEV-phase default: enabled so first-launch testing works without edits.
        // Loopback-only by default; the threat model assumes anyone reachable on
        // 127.0.0.1 can already read shadingway.addon-state.json on disk.
        bool enabled = true;
        int port = 48756;
        bool bind_loopback_only = true;
    };

    struct EnabledBuffers
    {
        bool motion_vectors = true;
        bool normals = true;
        bool decals = true;
        bool decals_water = true;
        bool material = true;
        bool albedo = false; // Phase 6 research goal - opt-in once a stable source is found.
    };

    struct ExtractionSettings
    {
        EnabledBuffers enabled_buffers = {};
    };

    struct HeuristicsSettings
    {
        // Layer 3 probing budget: max unidentified shader hashes evaluated per frame.
        int probing_budget_per_frame = 5;
    };

    // --- Top-level config ---

    struct Settings
    {
        // Increment when the on-disk schema changes incompatibly. load_settings()
        // can use this to migrate old files; today we only have schema 1.
        int schema_version = 1;

        ModeSettings mode = {};
        LoggingSettings logging = {};
        InstrumentationSettings instrumentation = {};
        ExtractionSettings extraction = {};
        HeuristicsSettings heuristics = {};
    };

    // --- File I/O ---

    // Reads shadingway-settings.json next to the addon (CWD-resolved). On first
    // launch (file missing) writes a fully populated defaults file before
    // returning. After parsing, re-writes the normalized file so the on-disk
    // shape always reflects the current schema. Never throws.
    Settings load_settings();

    // Atomic write of the settings snapshot to shadingway-settings.json (.tmp +
    // rename). Returns true on success.
    bool save_settings(const Settings &settings);

    // --- Process-wide live snapshot ---

    // Returns a copy of the current in-memory settings. Thread-safe.
    Settings current_settings();

    // Replaces the live settings, persists to disk, and propagates side effects
    // (e.g., logging::set_debug_mode). Returns true if the disk write succeeded;
    // even on a false return, the in-memory snapshot HAS been updated.
    bool apply_settings(const Settings &settings);

    // Initialize the live snapshot from load_settings() output. Called once from
    // DllMain; does not trigger side effects (use apply_settings for that).
    void set_initial_settings(const Settings &settings);

    // --- JSON shape helpers (shared with the instrumentation API) ---

    // Serialize the settings into the canonical namespaced JSON shape.
    nlohmann::json settings_to_json(const Settings &settings);

    // Parse a JSON document into a Settings instance. Missing fields fall back to
    // defaults. On parse error, returns false and writes the message to `error`.
    bool settings_from_json(const nlohmann::json &doc, Settings &out, std::string &error);

} // namespace shadingway::core
