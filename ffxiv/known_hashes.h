// shadingway/ffxiv/known_hashes.h
//
// Compiled-in static Layer 1 lookup table for FFXIV shader CRC32s. Seeded
// directly from 4lex4nder/ReshadeEffectShaderToggler-FFXIV's
// ReshadeEffectShaderToggler.ini (the [GroupN_PixelShaders] /
// [GroupN_ComputeShaders] arrays). Groups mirror the INI labels so external
// tools can correlate output with REST's documentation.
//
// Phase 1 uses this table for OBSERVATION ONLY - we count hits per group and
// expose via the instrumentation API. Phase 2+ wires extraction actions to
// specific groups.

#pragma once

#include <cstdint>
#include <unordered_map>

namespace shadingway::ffxiv
{

    // Group identities. Numbering matches REST-FFXIV's [GroupN] sections so the
    // correlation is one-to-one with REST's published INI.
    enum class GroupId : uint8_t
    {
        None = 0,                 // unmatched
        MotionVectors,            // Group 0 - compute shader, MV source
        Normals,                  // Group 1 - pixel shader, G-buffer normals
        UI,                       // Group 2 - pixel shader, HUD/UI
        DecalNormals,             // Group 3 - pixel shader, decal normals
        Material,                 // Group 4 - pixel shader, G-buffer material
        Transforms,               // Group 5 - pixel shader, CB-only (Phase 8+)
        UI_2,                     // Group 6 - pixel shader, secondary UI
        BeforeWaterEnvFogEffects, // Group 7 - pixel shader, fog/effects gate
        BeforeEffects,            // Group 8 - pixel shader, effects gate
        DecalNormalsWaterOnly,    // Group 9 - pixel shader, water-only decals
        Count
    };

    // Group metadata for instrumentation output.
    const char *group_name(GroupId group);
    const char *group_description(GroupId group);

    // Phase that brings the group online (1 = observation only, 2/3/4/8 = action).
    int group_target_phase(GroupId group);

    // Returns the group containing this pixel-shader CRC32, or GroupId::None.
    GroupId resolve_pixel_hash(uint32_t crc32);

    // Returns the group containing this compute-shader CRC32, or GroupId::None.
    GroupId resolve_compute_hash(uint32_t crc32);

    // Total counts for diagnostics. Useful in /api/v1/pipeline/hashes to report
    // "we know about N hashes total; we've seen M of them."
    std::size_t total_known_pixel_hashes();
    std::size_t total_known_compute_hashes();

    // All known pixel hashes in insertion order (group-major). Lets the
    // instrumentation API enumerate the entire Layer 1 table.
    const std::unordered_map<uint32_t, GroupId> &known_pixel_hashes();
    const std::unordered_map<uint32_t, GroupId> &known_compute_hashes();

} // namespace shadingway::ffxiv
