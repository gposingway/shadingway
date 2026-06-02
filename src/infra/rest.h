// shadingway/src/infra/rest.h
//
// REST coexistence + REST INI seed loader. Two responsibilities, one
// module because they both deal with the REST surface:
//
//   detect_rest()   — scans the addon directory for REST's DLL/INI;
//                     reports whether REST is installed alongside us.
//
//   load_rest_ini() — parses REST's ReshadeEffectShaderToggler.ini
//                     into seed (crc32 → ShaderGroup) maps for the
//                     ClassificationService. Falls back to the
//                     project's own shadingway-seed-hashes.ini if the
//                     REST INI is absent.

#pragma once

#include "../domain/shader.h"

#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace shadingway::infra {

struct RestPresence {
    bool                  detected = false;
    std::filesystem::path addon_path;   // path to ReshadeEffectShaderToggler.addon[64]
    std::filesystem::path ini_path;     // path to adjacent ReshadeEffectShaderToggler.ini
};

// Scans the directory containing shadingway.addon for REST's DLL +
// INI. Best-effort, no exceptions. Also caches the result; subsequent
// `cached_rest_presence()` calls return the last detection without
// re-scanning the filesystem.
RestPresence detect_rest();

// Returns the most recent `detect_rest()` result. If detect_rest() has
// never been called this session, `detected` is false and paths are empty.
const RestPresence& cached_rest_presence();

struct SeedLoadResult {
    enum class Source { None, ShadingwayIni, RestIni, Embedded };
    Source                                      source = Source::None;
    std::filesystem::path                       source_path;
    std::unordered_map<uint32_t, domain::ShaderGroup>  pixel_hashes;
    std::unordered_map<uint32_t, domain::ShaderGroup>  compute_hashes;
    std::vector<std::string>                    warnings;
    // Every path the loader checked, in order. Useful for diagnosing
    // "why did nothing load?" without alt-tabbing to the log file.
    std::vector<std::filesystem::path>          attempted_paths;
    // v0.30.39: deterministic fingerprint of the parsed maps — hex
    // SHA-256 over a canonical (sort by crc32, group_name) form.
    // Used as a cache-validity signal: when this changes between
    // launches, the modder shipped a new seed INI (typically alongside
    // a content patch) and the persisted shader classifications may
    // be stale. Empty when source == None.
    std::string                                 fingerprint;
};

const char* seed_source_name(SeedLoadResult::Source s);

// Load the seed hash maps. Resolution order:
//   1. shadingway-seed-hashes.ini (REST INI format) in addon dir
//   2. ReshadeEffectShaderToggler.ini in addon dir
//   3. Empty (no embedded fallback in the v0.30 rebuild —
//      the algorithm modules survive a stale seed by leaning on
//      Layer-2 signatures)
SeedLoadResult load_seed();

// Parse REST INI text directly (no file I/O). Used by
// POST /api/v1/seed/upload so callers can swap the seed without
// touching the filesystem. Source defaults to ShadingwayIni; pass
// an explicit value to mark provenance differently.
SeedLoadResult parse_seed_text(const std::string& ini_text,
                                SeedLoadResult::Source source = SeedLoadResult::Source::ShadingwayIni);

} // namespace shadingway::infra
