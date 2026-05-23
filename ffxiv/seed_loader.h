// shadingway/ffxiv/seed_loader.h
//
// Runtime seed-truth loader. Replaces the compile-time baked
// known_hashes.cpp arrays as the primary source for Layer-1 shader
// classification. Resolution order at addon startup:
//
//   1. shadingway-seed-hashes.ini in the addon directory
//      (preferred: Shadingway-specific filename, no REST collision)
//   2. ReshadeEffectShaderToggler.ini in the addon directory
//      (REST's own INI — read directly when present, never modified)
//   3. The compile-time embedded arrays from known_hashes.cpp
//      (last-resort fallback for cold-start when neither file exists)
//
// The seed loader is the *file-based* layer of the trained set's
// primary source (see ADR 0001 — "file > embed > seed INI" precedence).
// When v0.22+ ships the unified trained set, this seed becomes the
// bootstrap path for INITIALIZED → OPERATIONAL transitions.
//
// File format: REST's INI verbatim. The relevant sections per group:
//
//   [Group5]
//   Name=Transforms
//
//   [Group5_PixelShaders]
//   ShaderHash0=391640091
//   ShaderHash1=3236058778
//   ...
//   AmountHashes=9
//
//   [Group5_ComputeShaders]
//   AmountHashes=0
//
// Groups are mapped to GroupId by the Name= field. Group numbers in the
// INI are nominal and irrelevant to us — we resolve everything by name.

#pragma once

#include "known_hashes.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace shadingway::ffxiv {

    enum class SeedSource : uint8_t {
        None,             // load_seed() not yet called
        Embedded,         // compile-time arrays (no INI file found)
        ShadingwayIni,    // shadingway-seed-hashes.ini in addon dir
        RestIni,          // ReshadeEffectShaderToggler.ini in addon dir
    };

    const char* seed_source_name(SeedSource s);

    struct SeedStats {
        SeedSource                                source         = SeedSource::None;
        std::filesystem::path                     source_path;
        std::size_t                               pixel_hashes_loaded   = 0;
        std::size_t                               compute_hashes_loaded = 0;
        std::size_t                               groups_present        = 0;
        // Per-group hash counts (pixel + compute combined), keyed by group id.
        std::unordered_map<int, std::size_t>     per_group_count;
        // Non-fatal issues found while parsing. Loaded data may still be usable.
        std::vector<std::string>                 warnings;
        // Iso-formatted UTC time of the last load.
        std::string                               loaded_at_iso;
    };

    // Resolve seed data and install it into the global maps. Idempotent;
    // safe to re-call after the user drops a new INI in the addon folder.
    //
    // Behavior:
    //   - If neither INI is present, the embedded arrays are installed and
    //     SeedStats.source = Embedded.
    //   - If a Shadingway INI is found, it wins over REST's INI.
    //   - Parse failures fall through to the next source.
    //   - The global pixel/compute maps are atomically swapped so concurrent
    //     readers always see a complete table.
    //
    // Thread-safety: this function takes an internal mutex. The maps it
    // populates use shared_ptr swap semantics so per-frame readers don't
    // see torn state.
    SeedStats load_seed();

    // Returns the stats from the most recent load_seed() call.
    SeedStats current_seed_stats();

    // The embedded fallback. Exposed for the loader so the same data path is
    // used regardless of source. Returns const refs to compile-time tables.
    const std::unordered_map<uint32_t, GroupId>& embedded_pixel_hashes();
    const std::unordered_map<uint32_t, GroupId>& embedded_compute_hashes();

} // namespace shadingway::ffxiv
