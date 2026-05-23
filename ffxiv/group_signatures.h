// shadingway/ffxiv/group_signatures.h
//
// Structural signatures for FFXIV shader groups. Each signature is a set of
// predicates that describe what a shader belonging to that group LOOKS LIKE
// (output count, output formats, bytecode size, input layout, etc).
//
// This is the runtime self-healing layer: when FFXIV patches and CRC32 hashes
// shift, the structural signatures stay stable. The matcher runs on every
// newly-captured shader profile and assigns it to a group based on shape,
// independent of the CRC32 (which is now just a fast cache once a shader has
// been resolved).
//
// Initial signatures are curated by hand from observed data. As the system
// matures we can grow the library, refine predicates, and eventually
// auto-extract signatures from confirmed positive examples.

#pragma once

#include "../pipeline/dxbc.h"
#include "../pipeline/shader_profile.h"
#include "known_hashes.h"

#include <optional>
#include <string>
#include <vector>

namespace shadingway::ffxiv
{

    // One predicate against a single DXBC signature element. Fields set to their
    // sentinel ("don't care") value pass automatically.
    struct OutputPredicate
    {
        std::string semantic_name; // empty → match any name
        int register_index = -1;   // -1 → any
        int component_mask = -1;   // -1 → any (0xF means xyzw written)
        pipeline::DxbcComponentType component_type =
            pipeline::DxbcComponentType::Unknown; // Unknown → any

        // Human-readable label for explanations / match-detail output.
        std::string label;
    };

    struct InputPredicate
    {
        std::string semantic_name; // empty → any
        int register_index = -1;   // -1 → any
        std::string label;
    };

    enum class ShaderTypeRequirement : uint8_t
    {
        Any,
        Pixel,
        Compute,
    };

    struct GroupSignature
    {
        GroupId group = GroupId::None;
        std::string name;      // e.g., "G-buffer Normals+Material (dual-RT)"
        std::string rationale; // why this signature identifies the group

        ShaderTypeRequirement shader_type = ShaderTypeRequirement::Any;

        // Output count constraint: exact count if set; alternative min/max if not.
        std::optional<std::size_t> exact_output_count;
        std::optional<std::size_t> min_output_count;
        std::optional<std::size_t> max_output_count;

        // Input count constraint (separate from required_inputs predicates).
        std::optional<std::size_t> min_input_count;
        std::optional<std::size_t> max_input_count;

        // Required output predicates - ALL must match SOMEWHERE in the outputs.
        std::vector<OutputPredicate> required_outputs;

        // Required input predicates - ALL must match SOMEWHERE in the inputs.
        std::vector<InputPredicate> required_inputs;

        // Bytecode size range. 0 = unrestricted.
        std::size_t min_bytecode_size = 0;
        std::size_t max_bytecode_size = 0; // 0 means unbounded above

        // Confidence weight contributed when this signature matches. Used to
        // pick the BEST match when multiple signatures fit (e.g., the dual-RT
        // pattern always beats a less-specific single-RT pattern).
        int confidence = 100;
    };

    // A successful match.
    struct MatchResult
    {
        GroupId group;
        std::string signature_name;
        int confidence;
        std::string reason; // human-readable
    };

    // Reasons a signature did NOT match - useful for /shaders/{sha}/match-details.
    struct MatchAttempt
    {
        std::string signature_name;
        GroupId group;
        bool matched = false;
        int confidence_if_matched = 0;
        std::vector<std::string> failed_predicates; // empty when matched
        std::vector<std::string> passed_predicates;
    };

    // Process-wide registry of curated signatures. Phase 2.0 ships built-in only;
    // later phases will support reload from disk.
    const std::vector<GroupSignature> &builtin_signatures();

    // Run the matcher against a profile snapshot. Returns the highest-confidence
    // match, or nullopt if no signature matches.
    std::optional<MatchResult> match_best(const pipeline::ShaderProfileSnapshot &profile);

    // Evaluate every signature against a profile and return per-signature
    // pass/fail details. Slow path; intended for the match-details API endpoint.
    std::vector<MatchAttempt> match_all(const pipeline::ShaderProfileSnapshot &profile);

    // Evaluate one specific signature against a profile. Used by the preview
    // endpoint to test candidate signatures before saving.
    MatchAttempt evaluate_signature(const pipeline::ShaderProfileSnapshot &profile,
                                    const GroupSignature &sig);

} // namespace shadingway::ffxiv
