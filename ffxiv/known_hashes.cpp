// shadingway/ffxiv/known_hashes.cpp
//
// Layer 1 static hash table. Values are copied verbatim from
// REST-FFXIV/ReshadeEffectShaderToggler.ini (4lex4nder, MIT). Each section
// corresponds to a [GroupN_PixelShaders] / [GroupN_ComputeShaders] block.
//
// To update for a new FFXIV patch:
//   1. Fetch the latest REST-FFXIV INI.
//   2. Diff the hash arrays against the kPixel/kCompute initializers below.
//   3. Replace the affected blocks; rebuild.
// (Phase 5's Layer 3 probing will eventually do this automatically - until
// then this is the source of truth.)

#include "pch.h"
#include "known_hashes.h"

#include <array>

namespace shadingway::ffxiv
{

    namespace
    {

        struct StaticHashEntry
        {
            uint32_t hash;
            GroupId group;
        };

        // --- Pixel shader hashes ---
        // REST-FFXIV INI sections: [Group1_PixelShaders], [Group2_PixelShaders], ...

        constexpr std::array kPixelEntries = {
            // Group 1 - Normals (G-buffer pixel shaders writing normals to RT0)
            StaticHashEntry{367008326u, GroupId::Normals},
            StaticHashEntry{261866633u, GroupId::Normals},
            StaticHashEntry{4158341598u, GroupId::Normals},
            StaticHashEntry{2455613235u, GroupId::Normals},
            StaticHashEntry{1332475019u, GroupId::Normals},
            StaticHashEntry{4084183368u, GroupId::Normals},
            StaticHashEntry{2809089175u, GroupId::Normals},
            StaticHashEntry{1983890234u, GroupId::Normals},
            StaticHashEntry{1464256434u, GroupId::Normals},
            StaticHashEntry{2025719463u, GroupId::Normals},
            StaticHashEntry{413202513u, GroupId::Normals},
            StaticHashEntry{460791914u, GroupId::Normals},
            StaticHashEntry{2294943294u, GroupId::Normals},
            StaticHashEntry{331516824u, GroupId::Normals},
            StaticHashEntry{1964475649u, GroupId::Normals},
            StaticHashEntry{3261677874u, GroupId::Normals},
            StaticHashEntry{3930188368u, GroupId::Normals},
            StaticHashEntry{2820232588u, GroupId::Normals},
            StaticHashEntry{1853137649u, GroupId::Normals},

            // Group 2 - UI
            StaticHashEntry{3865947726u, GroupId::UI},
            StaticHashEntry{4076256744u, GroupId::UI},
            StaticHashEntry{2966694105u, GroupId::UI},
            StaticHashEntry{1823062889u, GroupId::UI},
            StaticHashEntry{3759127293u, GroupId::UI},

            // Group 3 - Decal normals
            StaticHashEntry{597570389u, GroupId::DecalNormals},
            StaticHashEntry{401681360u, GroupId::DecalNormals},

            // Group 4 - Material (RT1 of the same MRT used by Normals; many hashes
            // overlap with Group 1 because the same shader writes both RTs).
            StaticHashEntry{4084183368u, GroupId::Material},
            StaticHashEntry{2809089175u, GroupId::Material},
            StaticHashEntry{2294943294u, GroupId::Material},
            StaticHashEntry{3261677874u, GroupId::Material},
            StaticHashEntry{331516824u, GroupId::Material},
            StaticHashEntry{1964475649u, GroupId::Material},
            StaticHashEntry{2820232588u, GroupId::Material},
            StaticHashEntry{3930188368u, GroupId::Material},
            StaticHashEntry{1853137649u, GroupId::Material},
            StaticHashEntry{3645887308u, GroupId::Material},
            StaticHashEntry{2871777128u, GroupId::Material},
            StaticHashEntry{3333398889u, GroupId::Material},
            StaticHashEntry{771579147u, GroupId::Material},

            // Group 5 - Transforms (constant buffer extraction only; observed for
            // diagnostics in Phase 1)
            StaticHashEntry{391640091u, GroupId::Transforms},
            StaticHashEntry{3236058778u, GroupId::Transforms},
            StaticHashEntry{887612551u, GroupId::Transforms},
            StaticHashEntry{2431976643u, GroupId::Transforms},
            StaticHashEntry{1695458953u, GroupId::Transforms},
            StaticHashEntry{1057346571u, GroupId::Transforms},
            StaticHashEntry{2923325900u, GroupId::Transforms},
            StaticHashEntry{4067982083u, GroupId::Transforms},
            StaticHashEntry{4152766991u, GroupId::Transforms},

            // Group 6 - UI 2
            StaticHashEntry{4142406171u, GroupId::UI_2},

            // Group 7 - Before: Water, Env fog, Effects (XeGTAO injection point)
            StaticHashEntry{2966307513u, GroupId::BeforeWaterEnvFogEffects},

            // Group 8 - Before: Effects (XeGTAO decals injection point)
            StaticHashEntry{1132949329u, GroupId::BeforeEffects},
            StaticHashEntry{466957953u, GroupId::BeforeEffects},
            StaticHashEntry{3601637036u, GroupId::BeforeEffects},
            StaticHashEntry{1825454019u, GroupId::BeforeEffects},

            // Group 9 - Decal normals (water only)
            StaticHashEntry{2861741233u, GroupId::DecalNormalsWaterOnly},
            StaticHashEntry{1116712199u, GroupId::DecalNormalsWaterOnly},
        };

        // --- Compute shader hashes ---
        // REST-FFXIV INI: [Group0_ComputeShaders] = motion vectors source.

        constexpr std::array kComputeEntries = {
            StaticHashEntry{1281990654u, GroupId::MotionVectors},
        };

        // Notes on Material vs Normals duplication:
        // Some shader hashes appear in BOTH the Group 1 (Normals) and Group 4
        // (Material) arrays in REST-FFXIV's INI. That's because the SAME pixel shader
        // writes to multiple MRT slots (slot 0 = normals, slot 1 = material).
        // Our `unordered_map<uint32_t, GroupId>` lookup can only return ONE group per
        // hash; the last insertion wins. For Phase 1 observation this means we'll
        // record those collisions as Material hits (Material entries come after
        // Normals in kPixelEntries). Phase 2's extractor will need a multi-group
        // model anyway - for now, this is logged so we understand the count.

        const std::unordered_map<uint32_t, GroupId> &build_pixel_map()
        {
            static const std::unordered_map<uint32_t, GroupId> map = []
            {
                std::unordered_map<uint32_t, GroupId> m;
                m.reserve(kPixelEntries.size() * 2);
                for (const auto &e : kPixelEntries)
                    m[e.hash] = e.group;
                return m;
            }();
            return map;
        }

        const std::unordered_map<uint32_t, GroupId> &build_compute_map()
        {
            static const std::unordered_map<uint32_t, GroupId> map = []
            {
                std::unordered_map<uint32_t, GroupId> m;
                m.reserve(kComputeEntries.size() * 2);
                for (const auto &e : kComputeEntries)
                    m[e.hash] = e.group;
                return m;
            }();
            return map;
        }

    } // namespace

    const char *group_name(GroupId g)
    {
        switch (g)
        {
        case GroupId::None:
            return "None";
        case GroupId::MotionVectors:
            return "MotionVectors";
        case GroupId::Normals:
            return "Normals";
        case GroupId::UI:
            return "UI";
        case GroupId::DecalNormals:
            return "DecalNormals";
        case GroupId::Material:
            return "Material";
        case GroupId::Transforms:
            return "Transforms";
        case GroupId::UI_2:
            return "UI_2";
        case GroupId::BeforeWaterEnvFogEffects:
            return "BeforeWaterEnvFogEffects";
        case GroupId::BeforeEffects:
            return "BeforeEffects";
        case GroupId::DecalNormalsWaterOnly:
            return "DecalNormalsWaterOnly";
        case GroupId::Count:
            break;
        }
        return "Unknown";
    }

    const char *group_description(GroupId g)
    {
        switch (g)
        {
        case GroupId::MotionVectors:
            return "FFXIV native motion-vector compute pass";
        case GroupId::Normals:
            return "G-buffer normals (R16G16B16A16_UNORM, RT0)";
        case GroupId::UI:
            return "HUD/UI primary draws";
        case GroupId::DecalNormals:
            return "Decal normals (RT0)";
        case GroupId::Material:
            return "G-buffer material/roughness (RT1)";
        case GroupId::Transforms:
            return "Camera/view/proj matrix constant buffer";
        case GroupId::UI_2:
            return "HUD/UI secondary draws";
        case GroupId::BeforeWaterEnvFogEffects:
            return "Last draw before water/fog/effects (XeGTAO gate)";
        case GroupId::BeforeEffects:
            return "Last draw before effects (XeGTAO decals gate)";
        case GroupId::DecalNormalsWaterOnly:
            return "Decal normals applied during water rendering";
        case GroupId::None:
            return "Unmatched / unknown";
        case GroupId::Count:
            break;
        }
        return "";
    }

    int group_target_phase(GroupId g)
    {
        switch (g)
        {
        case GroupId::MotionVectors:
            return 2; // Phase 2 - extraction
        case GroupId::Normals:
        case GroupId::DecalNormals:
        case GroupId::Material:
        case GroupId::DecalNormalsWaterOnly:
            return 3; // Phase 3 - extraction
        case GroupId::UI:
        case GroupId::UI_2:
            return 4; // Phase 4 - UI bypass
        case GroupId::BeforeWaterEnvFogEffects:
        case GroupId::BeforeEffects:
            return 4; // Phase 4 - XeGTAO timing
        case GroupId::Transforms:
            return 8; // Phase 8 - CB extraction
        case GroupId::None:
        case GroupId::Count:
            return 0;
        }
        return 0;
    }

    GroupId resolve_pixel_hash(uint32_t crc32)
    {
        const auto &m = build_pixel_map();
        const auto it = m.find(crc32);
        return (it == m.end()) ? GroupId::None : it->second;
    }

    GroupId resolve_compute_hash(uint32_t crc32)
    {
        const auto &m = build_compute_map();
        const auto it = m.find(crc32);
        return (it == m.end()) ? GroupId::None : it->second;
    }

    std::size_t total_known_pixel_hashes() { return build_pixel_map().size(); }
    std::size_t total_known_compute_hashes() { return build_compute_map().size(); }

    const std::unordered_map<uint32_t, GroupId> &known_pixel_hashes() { return build_pixel_map(); }
    const std::unordered_map<uint32_t, GroupId> &known_compute_hashes() { return build_compute_map(); }

} // namespace shadingway::ffxiv
