// shadingway/ffxiv/group_signatures.cpp

#include "pch.h"
#include "group_signatures.h"

#include "signature_registry.h"

#include <algorithm>
#include <cctype>
#include <format>

namespace shadingway::ffxiv
{

    namespace
    {

        using pipeline::DxbcComponentType;
        using pipeline::DxbcSignatureElement;
        using pipeline::ShaderProfileSnapshot;

        // HLSL semantic names are case-insensitive in the source language, but fxc
        // preserves the original case in the DXBC OSGN/ISGN strings. The same SV_Target
        // declaration appears as "SV_Target" in some shaders and "SV_TARGET" in
        // others depending on how the original HLSL was written. We compare
        // case-insensitively so a single predicate handles both.
        bool semantic_name_equal_ci(const std::string &a, const std::string &b)
        {
            if (a.size() != b.size())
                return false;
            for (std::size_t i = 0; i < a.size(); ++i)
            {
                const unsigned char ca = static_cast<unsigned char>(a[i]);
                const unsigned char cb = static_cast<unsigned char>(b[i]);
                if (std::tolower(ca) != std::tolower(cb))
                    return false;
            }
            return true;
        }

        bool element_matches_output(const DxbcSignatureElement &e, const OutputPredicate &p)
        {
            if (!p.semantic_name.empty() && !semantic_name_equal_ci(p.semantic_name, e.semantic_name))
                return false;
            if (p.register_index >= 0 && e.register_index != static_cast<uint32_t>(p.register_index))
                return false;
            if (p.component_mask >= 0 && e.component_mask != static_cast<uint8_t>(p.component_mask))
                return false;
            if (p.component_type != DxbcComponentType::Unknown && e.component_type != p.component_type)
                return false;
            return true;
        }

        bool element_matches_input(const DxbcSignatureElement &e, const InputPredicate &p)
        {
            if (!p.semantic_name.empty() && !semantic_name_equal_ci(p.semantic_name, e.semantic_name))
                return false;
            if (p.register_index >= 0 && e.register_index != static_cast<uint32_t>(p.register_index))
                return false;
            return true;
        }

        bool shader_type_matches(const ShaderProfileSnapshot &s, ShaderTypeRequirement req)
        {
            switch (req)
            {
            case ShaderTypeRequirement::Any:
                return true;
            case ShaderTypeRequirement::Pixel:
                return !s.is_compute;
            case ShaderTypeRequirement::Compute:
                return s.is_compute;
            }
            return true;
        }

        MatchAttempt evaluate(const ShaderProfileSnapshot &profile, const GroupSignature &sig)
        {
            MatchAttempt attempt;
            attempt.signature_name = sig.name;
            attempt.group = sig.group;
            attempt.matched = true;

            auto fail = [&](const std::string &msg)
            {
                attempt.failed_predicates.push_back(msg);
                attempt.matched = false;
            };
            auto pass = [&](const std::string &msg)
            {
                attempt.passed_predicates.push_back(msg);
            };

            // Shader type.
            if (!shader_type_matches(profile, sig.shader_type))
            {
                const char *want = (sig.shader_type == ShaderTypeRequirement::Pixel) ? "pixel" : "compute";
                fail(std::format("shader type: needed {}, got {}",
                                 want, profile.is_compute ? "compute" : "pixel"));
            }
            else if (sig.shader_type != ShaderTypeRequirement::Any)
            {
                pass(std::format("shader type: {} ✓",
                                 sig.shader_type == ShaderTypeRequirement::Pixel ? "pixel" : "compute"));
            }

            // Bytecode size.
            if (sig.min_bytecode_size > 0 && profile.bytecode_size < sig.min_bytecode_size)
            {
                fail(std::format("bytecode_size: {} < required min {}",
                                 profile.bytecode_size, sig.min_bytecode_size));
            }
            else if (sig.min_bytecode_size > 0)
            {
                pass(std::format("bytecode_size >= {}", sig.min_bytecode_size));
            }
            if (sig.max_bytecode_size > 0 && profile.bytecode_size > sig.max_bytecode_size)
            {
                fail(std::format("bytecode_size: {} > allowed max {}",
                                 profile.bytecode_size, sig.max_bytecode_size));
            }
            else if (sig.max_bytecode_size > 0)
            {
                pass(std::format("bytecode_size <= {}", sig.max_bytecode_size));
            }

            // Output count.
            const std::size_t output_count = profile.parsed_dxbc.outputs.size();
            if (sig.exact_output_count.has_value() && output_count != *sig.exact_output_count)
            {
                fail(std::format("output_count: {} ≠ required {}", output_count, *sig.exact_output_count));
            }
            else if (sig.exact_output_count.has_value())
            {
                pass(std::format("output_count == {} ✓", *sig.exact_output_count));
            }
            if (sig.min_output_count.has_value() && output_count < *sig.min_output_count)
            {
                fail(std::format("output_count: {} < min {}", output_count, *sig.min_output_count));
            }
            if (sig.max_output_count.has_value() && output_count > *sig.max_output_count)
            {
                fail(std::format("output_count: {} > max {}", output_count, *sig.max_output_count));
            }

            // Input count.
            const std::size_t input_count = profile.parsed_dxbc.inputs.size();
            if (sig.min_input_count.has_value() && input_count < *sig.min_input_count)
            {
                fail(std::format("input_count: {} < min {}", input_count, *sig.min_input_count));
            }
            else if (sig.min_input_count.has_value())
            {
                pass(std::format("input_count >= {} ({})", *sig.min_input_count, input_count));
            }
            if (sig.max_input_count.has_value() && input_count > *sig.max_input_count)
            {
                fail(std::format("input_count: {} > max {}", input_count, *sig.max_input_count));
            }

            // Required output predicates: each must match SOME output element.
            for (const auto &req : sig.required_outputs)
            {
                bool found = false;
                for (const auto &e : profile.parsed_dxbc.outputs)
                {
                    if (element_matches_output(e, req))
                    {
                        found = true;
                        break;
                    }
                }
                if (!found)
                {
                    fail(std::format("required output not found: {}", req.label.empty() ? req.semantic_name : req.label));
                }
                else
                {
                    pass(std::format("required output found: {}", req.label.empty() ? req.semantic_name : req.label));
                }
            }

            // Required input predicates.
            for (const auto &req : sig.required_inputs)
            {
                bool found = false;
                for (const auto &e : profile.parsed_dxbc.inputs)
                {
                    if (element_matches_input(e, req))
                    {
                        found = true;
                        break;
                    }
                }
                if (!found)
                {
                    fail(std::format("required input not found: {}", req.label.empty() ? req.semantic_name : req.label));
                }
                else
                {
                    pass(std::format("required input found: {}", req.label.empty() ? req.semantic_name : req.label));
                }
            }

            if (attempt.matched)
            {
                attempt.confidence_if_matched = sig.confidence;
            }
            return attempt;
        }

        // --- The built-in signature library, hand-curated from observed data ---

        std::vector<GroupSignature> make_builtin_signatures()
        {
            std::vector<GroupSignature> sigs;

            // Design note: the structural matcher is the SELF-HEALING layer for groups
            // whose CRC32 hashes have drifted from REST-FFXIV's INI. For groups where
            // CRC32 still matches the current FFXIV build (MotionVectors, the gate
            // shaders, UI), the static known_hashes table is sufficient and we
            // deliberately do NOT add structural signatures - over-permissive
            // structural matches would generate false positives that the static table
            // wouldn't.
            //
            // First-round v0.6 had structural signatures for MV/gates and we measured
            // 18 MV matches (1 expected) and 26/126 gate matches (1/4 expected).
            // Removed in v0.7+; CRC32 alone handles them correctly.

            // ─── G-buffer Normals + Material (dual-RT pixel shader, RICH inputs) ─
            // Refined v0.7 from v0.6 data:
            //   * mask predicate relaxed to "any non-zero" - OSG5 variant uses 0xFF
            //     instead of 0xF for "all components written"; both encode xyzw.
            //   * min_input_count = 4 - real PBR/G-buffer writers have multiple
            //     TEXCOORD interpolants (tangent space, lightmap UVs, etc.);
            //     fullscreen post-process passes have only SV_POSITION.
            //   * min_bytecode_size = 1500 - eliminates 500-700 byte pass-through
            //     dual-RT writers (clear/blit shaders).
            //
            // v0.6 caught 15,702 false positives. v0.7 target: hundreds, not tens-of-K.
            {
                GroupSignature s;
                s.group = GroupId::Normals;
                s.name = "Normals+Material (dual-RT pixel shader, multi-input)";
                s.rationale = "Pixel shaders writing to SV_TARGET0 + SV_TARGET1 simultaneously, both "
                              "float4. The dual-RT pattern is FFXIV's canonical G-buffer write: RT0 "
                              "receives normals, RT1 receives material/roughness. Real writers consume "
                              "multiple TEXCOORD interpolants (tangent space etc.); we require ≥4 inputs "
                              "and ≥1500 bytes to exclude fullscreen post-process dual-RT passes.";
                s.shader_type = ShaderTypeRequirement::Pixel;
                s.exact_output_count = 2;
                s.min_input_count = 4;      // 1 SV_POSITION + ≥3 TEXCOORDs for tangent/UV/lightmap
                s.min_bytecode_size = 1500; // exclude pass-through quads

                OutputPredicate rt0;
                rt0.semantic_name = "SV_TARGET";
                rt0.register_index = 0;
                rt0.component_mask = -1; // accept any non-zero mask (OSG5 uses 0xFF, OSGN uses 0xF)
                rt0.component_type = DxbcComponentType::Float32;
                rt0.label = "SV_TARGET0 float";
                s.required_outputs.push_back(rt0);

                OutputPredicate rt1;
                rt1.semantic_name = "SV_TARGET";
                rt1.register_index = 1;
                rt1.component_mask = -1;
                rt1.component_type = DxbcComponentType::Float32;
                rt1.label = "SV_TARGET1 float";
                s.required_outputs.push_back(rt1);

                s.confidence = 150;
                sigs.push_back(std::move(s));
            }

            return sigs;
        }

    } // namespace

    const std::vector<GroupSignature> &builtin_signatures()
    {
        static const std::vector<GroupSignature> sigs = make_builtin_signatures();
        return sigs;
    }

    std::optional<MatchResult> match_best(const ShaderProfileSnapshot &profile)
    {
        // Read from the runtime registry (Phase 2.1) - falls through to built-in
        // defaults on first call before initialize() runs, since the registry's
        // initial state is empty.
        auto sigs = signature_registry().all();
        if (sigs.empty())
            sigs = builtin_signatures();

        std::optional<MatchResult> best;
        for (const auto &sig : sigs)
        {
            auto attempt = evaluate(profile, sig);
            if (!attempt.matched)
                continue;
            if (!best || attempt.confidence_if_matched > best->confidence)
            {
                best = MatchResult{
                    sig.group,
                    sig.name,
                    attempt.confidence_if_matched,
                    sig.rationale,
                };
            }
        }
        return best;
    }

    std::vector<MatchAttempt> match_all(const ShaderProfileSnapshot &profile)
    {
        auto sigs = signature_registry().all();
        if (sigs.empty())
            sigs = builtin_signatures();
        std::vector<MatchAttempt> attempts;
        attempts.reserve(sigs.size());
        for (const auto &sig : sigs)
        {
            attempts.push_back(evaluate(profile, sig));
        }
        return attempts;
    }

    MatchAttempt evaluate_signature(const ShaderProfileSnapshot &profile, const GroupSignature &sig)
    {
        return evaluate(profile, sig);
    }

} // namespace shadingway::ffxiv
