// shadingway/core/discovery_cache.h
//
// Persists the result of a Discovering session keyed by ffxiv_dx11.exe's
// FileVersion. On addon load we read the cache: if the exe version matches,
// the runtime hash overrides + promoted constants are restored in-memory,
// and the ActivityController can fast-path to Settled after a short
// validation window.
//
// Why this is the right shape (Leon, v0.16.7): exe version cannot change
// within a process lifetime. The cache's "validity" question collapses to
// a single string compare. Once we've reached Settled in a prior session,
// the next launch on the same exe should jump straight to Settled.
//
// Cache file: `shadingway-cache.json` next to ffxiv_dx11.exe (same
// directory as `shadingway-settings.json`).
//
// Schema (version 1):
//
//   {
//     "schema_version": 1,
//     "exe_version": "2024.06.05.0000.0000",
//     "exe_path":    "...",
//     "saved_at_micros": 1234567890123,
//     "session_count":    7,                // increments each save
//     "discovered_pixel": {
//        "12345678": "Normals",
//        "23456789": "UI"
//     },
//     "discovered_compute": {
//        "34567890": "MotionVectors"
//     },
//     "promoted_constants": [
//        { "canonical_name": "g_View", "cb_slot": 0, "offset_bytes": 0,
//          "size_bytes": 64, "rows": 4, "columns": 4, "base_type": "float" }
//     ]
//   }

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace shadingway::core {

struct CachedConstant {
    std::string  canonical_name;
    uint32_t     cb_slot       = 0;
    uint32_t     offset_bytes  = 0;
    uint32_t     size_bytes    = 0;
    uint16_t     rows          = 1;
    uint16_t     columns       = 1;
    std::string  base_type;    // "float" | "int" | "uint" | "double" | "bool"
};

// v0.16.12: an extraction-layout the LayoutDiscoverer promoted in a prior
// session. Keyed by semantic group_name (matches ffxiv::group_name()).
// On a fresh launch with a matching exe_version, these get replayed into
// LayoutDiscoverer.seed_promoted() so the fast path is hot from frame 0.
struct CachedLayout {
    std::string  group_name;    // e.g. "MotionVectors"
    std::string  kind;          // "srv" | "uav" | "rt"
    int          stage         = -1;
    int          root_param    = -1;
    int          slot          = -1;
    uint32_t     format        = 0;
};

struct DiscoveryCache {
    int                                                  schema_version = 1;
    std::string                                          exe_version;
    std::string                                          exe_path;
    int64_t                                              saved_at_micros = 0;
    uint64_t                                             session_count   = 0;
    // (crc32 → group_name) for pixel + compute shaders.
    std::vector<std::pair<uint32_t, std::string>>        discovered_pixel;
    std::vector<std::pair<uint32_t, std::string>>        discovered_compute;
    std::vector<CachedConstant>                          promoted_constants;
    std::vector<CachedLayout>                            discovered_layouts;  // v0.16.12
};

// Read the cache from disk. Returns false if file missing / malformed / version mismatch.
bool load_discovery_cache(DiscoveryCache& out);

// Write the cache to disk. Returns false on I/O failure.
bool save_discovery_cache(const DiscoveryCache& cache);

// On addon-load: read the cache, and IF the exe_version matches the live
// detected target version, replay the cache into:
//   * `pipeline::hash_overrides()` — discovered (crc32 → group) tuples
//   * `pipeline::constant_discovery()` — force-promote each cached constant
// Returns true if a matching cache was applied; false otherwise (no file,
// version mismatch, or replay failure). On true, the ActivityController
// may use a shorter validation window before promoting to Settled.
bool apply_discovery_cache_if_matching(const std::string& live_exe_version);

// On Settled-promotion: gather the current hash overrides + promoted
// constants and write them to disk. Cheap; runs on the cold-path callback
// from ActivityController. Returns true on successful write.
bool save_current_state_to_cache(const std::string& live_exe_version,
                                 const std::string& live_exe_path);

// Returns true if the most recent apply_discovery_cache_if_matching()
// succeeded — i.e., we started this session with a hot cache.
bool cache_was_hit_at_startup();

// Diagnostics
struct CacheStatus {
    bool        hit_at_startup   = false;
    bool        present_on_disk  = false;
    std::string disk_exe_version;
    int64_t     disk_saved_at_micros = 0;
    uint64_t    disk_session_count   = 0;
    std::size_t replayed_pixel       = 0;
    std::size_t replayed_compute     = 0;
    std::size_t replayed_constants   = 0;
    std::size_t replayed_layouts     = 0;
    int64_t     last_save_micros     = 0;
    std::size_t saved_pixel          = 0;
    std::size_t saved_compute        = 0;
    std::size_t saved_constants      = 0;
    std::size_t saved_layouts        = 0;
};
CacheStatus discovery_cache_status();

} // namespace shadingway::core
