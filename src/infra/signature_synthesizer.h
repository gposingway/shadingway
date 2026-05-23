// shadingway/src/infra/signature_synthesizer.h
//
// Derives Layer-2 structural signatures from observed Shaders. Walks a
// caller-provided set of Shader aggregates, intersects their structural
// features per group, emits candidate signatures, and cross-validates
// each candidate against the full set.
//
// Architectural note: this is infrastructure, decoupled from any
// repository. Caller (the TrainingService) hands in the Shader set —
// usually "all Shaders currently classified to some group." The
// synthesizer returns candidates + diagnostics; the caller decides
// whether to install them into the live signature library.

#pragma once

#include "../domain/shader.h"
#include "signature_evaluator.h"

#include <cstdint>
#include <string>
#include <vector>

namespace shadingway::infra {

// Per-shader diagnostic record returned in derivation samples.
struct DerivationSampleShader {
    std::string         sha256;
    uint32_t            crc32          = 0;
    bool                is_compute     = false;
    std::size_t         bytecode_size  = 0;
    std::string         actual_group;  // resolved_group at the time of derivation
};

// Per-group derivation result.
struct DerivationResult {
    domain::ShaderGroup  group              = domain::ShaderGroup::None;
    GroupSignature       candidate;
    std::size_t          members            = 0;  // shaders with resolved_group == this group
    std::size_t          true_positives     = 0;  // members the candidate matches
    std::size_t          false_negatives    = 0;  // members the candidate misses
    std::size_t          conflict_positives = 0;  // OTHER-group shaders the candidate matches (bug)
    std::size_t          wild_positives     = 0;  // unclassified shaders the candidate matches (generalisation)

    std::vector<DerivationSampleShader> false_negative_samples;
    std::vector<DerivationSampleShader> conflict_positive_samples;
    std::vector<DerivationSampleShader> wild_positive_samples;

    float                confidence = 0.0f; // [0,1]; conflict-penalty applied
    bool                 acceptable = false;
    std::string          notes;
};

struct DerivationConfig {
    std::size_t  min_members_for_derivation = 3;
    std::size_t  sample_cap                 = 5;
    float        bytecode_size_tolerance    = 0.20f;
    float        acceptance_threshold       = 0.95f;
    bool         require_bind_count         = false;
};

// Derive signatures for every group that appears in the input set.
//
// Input: all known Shaders (the caller filters/extracts from its
// repository). Each Shader contributes BOTH to derivation (if its
// classification is non-None and has features) AND to cross-validation
// (regardless of classification).
//
// Cost: O(groups × shaders). Cheap; intended as a synchronous request.
std::vector<DerivationResult> derive_signatures(
    const std::vector<domain::Shader>& shaders,
    const DerivationConfig& cfg = {});

} // namespace shadingway::infra
