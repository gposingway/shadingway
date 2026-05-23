// shadingway/src/infra/signature_evaluator.h
//
// Structural signatures + their evaluator. The "shape-based shader
// recognition" layer the philosophy doc has long described. A signature
// is a set of predicates over DXBC structure (output count, output
// semantics, input layout, bytecode size). When FFXIV patches and CRC32
// hashes shift, signatures stay stable.
//
// Architectural note: this is infrastructure, not domain. The domain
// concern is "what group does this Shader belong to?" — answered by the
// ClassificationService, which uses signature_evaluator as one of three
// layers (Layer 1 hash, Layer 2 signature, Layer 3 probe).
//
// The evaluator takes raw structural features, not the Shader aggregate
// itself, so it's reusable both for live classification and for
// signature-synthesis cross-validation against historic features.

#pragma once

#include "../domain/shader.h"
#include "dxbc.h"

#include <optional>
#include <string>
#include <vector>

namespace shadingway::infra {

// One predicate against a single DXBC signature element. Fields set to
// their sentinel ("don't care") value pass automatically.
struct OutputPredicate {
    std::string                  semantic_name;   // empty → any
    int                          register_index   = -1; // -1 → any
    int                          component_mask   = -1; // -1 → any (0xF = xyzw)
    pipeline::DxbcComponentType  component_type   = pipeline::DxbcComponentType::Unknown; // Unknown → any
    std::string                  label;           // human-readable
};

struct InputPredicate {
    std::string semantic_name;          // empty → any
    int         register_index = -1;    // -1 → any
    std::string label;
};

enum class ShaderTypeRequirement : uint8_t {
    Any,
    Pixel,
    Compute,
};

struct GroupSignature {
    domain::ShaderGroup       group       = domain::ShaderGroup::None;
    std::string               name;       // e.g., "Normals+Material (dual-RT)"
    std::string               rationale;  // human-readable

    ShaderTypeRequirement     shader_type = ShaderTypeRequirement::Any;

    // Output count constraints
    std::optional<std::size_t> exact_output_count;
    std::optional<std::size_t> min_output_count;
    std::optional<std::size_t> max_output_count;

    // Input count constraints
    std::optional<std::size_t> min_input_count;
    std::optional<std::size_t> max_input_count;

    // Required predicates — ALL must match SOMEWHERE in the relevant set.
    std::vector<OutputPredicate> required_outputs;
    std::vector<InputPredicate>  required_inputs;

    // Bytecode size range. 0 = unrestricted.
    std::size_t min_bytecode_size = 0;
    std::size_t max_bytecode_size = 0;

    // Tiebreaker confidence when multiple signatures fit. Higher wins.
    int confidence = 100;
};

struct MatchResult {
    domain::ShaderGroup group;
    std::string         signature_name;
    int                 confidence;
    std::string         reason;
};

struct MatchAttempt {
    std::string             signature_name;
    domain::ShaderGroup     group;
    bool                    matched              = false;
    int                     confidence_if_matched = 0;
    std::vector<std::string> failed_predicates;
    std::vector<std::string> passed_predicates;
};

// ── Evaluation API ──────────────────────────────────────────────────
//
// All functions take raw structural features rather than the Shader
// aggregate so the same predicates can run against live observations,
// historic snapshots, or synthesised "what would this look like?"
// candidates.

// Evaluate one signature against features. Pure function; no side effects.
MatchAttempt evaluate(bool is_compute,
                      const domain::DxbcFeatures& features,
                      const GroupSignature& sig);

// Try every signature in the library; return the highest-confidence match.
std::optional<MatchResult> match_best(bool is_compute,
                                      const domain::DxbcFeatures& features,
                                      const std::vector<GroupSignature>& library);

// Try every signature; return all attempts (matched + failed).
std::vector<MatchAttempt> match_all(bool is_compute,
                                    const domain::DxbcFeatures& features,
                                    const std::vector<GroupSignature>& library);

// Built-in signature library. Hand-curated; the load-bearing Normals
// dual-RT signature lives here. Future work derives additional
// signatures via signature_synthesizer.
const std::vector<GroupSignature>& builtin_signatures();

} // namespace shadingway::infra
