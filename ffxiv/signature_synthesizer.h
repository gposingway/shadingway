// shadingway/ffxiv/signature_synthesizer.h
//
// Derives Layer-2 structural signatures from the seed truth (known
// crc32 → group mappings) combined with the captured shader profile
// table. The missing piece called out by ADR 0001 — "discover by shape,
// name by shape" at the constants/shaders layer becomes load-bearing.
//
// Algorithm (per group):
//   1. Gather members — every seed hash whose profile is parsed and
//      whose resolved_group matches the seed.
//   2. Intersect features — bytecode size range, input/output counts,
//      per-register semantic + mask + component_type predicates.
//   3. Emit a candidate GroupSignature with those predicates.
//   4. Cross-validate against the full profile table:
//       - TRUE POSITIVE: seed member that matches.
//       - FALSE NEGATIVE: seed member that DOES NOT match (sig too tight).
//       - CONFLICT POSITIVE: seed member of a DIFFERENT group that matches
//         (sig too loose; needs tightening — this is the bug case).
//       - WILD POSITIVE: non-seed shader that matches (acceptable —
//         could be a true generalization OR a false positive).
//   5. Report achieved / conflict / confidence per group.
//
// The synthesizer never auto-installs into the signature_registry. It
// returns candidates; the caller (HTTP endpoint, future TrainingController)
// decides whether to persist.

#pragma once

#include "group_signatures.h"
#include "known_hashes.h"
#include "../pipeline/sha256.h"

#include <cstdint>
#include <string>
#include <vector>

namespace shadingway::ffxiv {

    // Per-shader sample reported back to the caller for diagnostics.
    struct DerivationSampleShader {
        std::string sha256;
        uint32_t    crc32 = 0;
        bool        is_compute = false;
        std::size_t bytecode_size = 0;
        std::string actual_group;     // GroupId::* — what the profile resolved to
    };

    // Per-group derivation result. The signature is a candidate; the
    // counts describe how well it covers the seed set without bleeding
    // into other groups.
    struct DerivationResult {
        GroupId         group = GroupId::None;
        GroupSignature  candidate;          // synthesized signature
        std::size_t     seed_members         = 0; // hashes in the seed for this group
        std::size_t     seed_members_parsed  = 0; // members with parsed DXBC
        std::size_t     true_positives       = 0; // members the candidate matches
        std::size_t     false_negatives      = 0; // members the candidate misses
        std::size_t     conflict_positives   = 0; // OTHER-group seed members the candidate matches
        std::size_t     wild_positives       = 0; // non-seed shaders the candidate matches
        std::vector<DerivationSampleShader> false_negative_samples;     // first N misses
        std::vector<DerivationSampleShader> conflict_positive_samples;  // first N conflicts
        std::vector<DerivationSampleShader> wild_positive_samples;      // first N wild hits

        // Confidence in [0,1]. 1.0 = perfectly covers members with no
        // conflicts. Conflict-positives are weighted heavily because
        // they're proof of incorrect classification, not ambiguity.
        float confidence = 0.0f;

        // True if all seed members match AND no conflict positives.
        bool acceptable = false;

        // Free-text notes explaining derivation decisions. Useful for
        // human review of candidates.
        std::string notes;
    };

    struct DerivationConfig {
        // Skip groups whose seed has fewer than this many parsed members.
        std::size_t min_members_for_derivation = 3;

        // Maximum number of sample shaders to include in per-group
        // diagnostic vectors.
        std::size_t sample_cap = 5;

        // Bytecode size bounds — emit min_bytecode = observed_min * (1 - tolerance)
        // and max_bytecode = observed_max * (1 + tolerance). Set to 0 for
        // exact bounds (brittle).
        float bytecode_size_tolerance = 0.20f;

        // Acceptance threshold: confidence below this is reported but
        // doesn't get the "acceptable" flag.
        float acceptance_threshold = 0.95f;

        // When true, only consider profiles that have actually been bound
        // at runtime (bind_count > 0). Pre-cache replay leaves many
        // profiles with bind_count == 0 — those have valid DXBC but no
        // operational confirmation. Default false so the synthesizer can
        // leverage every observation.
        bool require_bind_count = false;
    };

    // Run the full derivation pass. Returns one DerivationResult per
    // group with sufficient seed members. Caller decides whether to
    // install candidates via signature_registry().add(...).
    //
    // Cost: O(groups * profiles). On a steady-state FFXIV session (~30K
    // profiles, ~10 groups) this is a few hundred ms — fine as an
    // on-demand operation, not for the hot path.
    std::vector<DerivationResult> derive_signatures(const DerivationConfig& cfg);

    // Conservatively apply the results to the live signature registry.
    // For each `acceptable` result, replace any signature with the same
    // candidate name (or add if absent). Returns the number of signatures
    // installed.
    std::size_t install_derived(const std::vector<DerivationResult>& results);

} // namespace shadingway::ffxiv
