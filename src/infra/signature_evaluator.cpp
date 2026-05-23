#include "pch.h"
// shadingway/src/infra/signature_evaluator.cpp

#include "signature_evaluator.h"

#include <algorithm>
#include <cctype>
#include <format>

namespace shadingway::infra {

namespace {

using pipeline::DxbcComponentType;
using pipeline::DxbcSignatureElement;

// HLSL semantic names are case-insensitive in source, but fxc preserves
// the original casing in DXBC OSGN/ISGN strings. Compare CI so a single
// predicate handles SV_Target / SV_TARGET / sv_target uniformly.
bool semantic_name_equal_ci(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

bool element_matches_output(const DxbcSignatureElement& e, const OutputPredicate& p) {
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

bool element_matches_input(const DxbcSignatureElement& e, const InputPredicate& p) {
    if (!p.semantic_name.empty() && !semantic_name_equal_ci(p.semantic_name, e.semantic_name))
        return false;
    if (p.register_index >= 0 && e.register_index != static_cast<uint32_t>(p.register_index))
        return false;
    return true;
}

bool shader_type_matches(bool is_compute, ShaderTypeRequirement req) {
    switch (req) {
        case ShaderTypeRequirement::Any:     return true;
        case ShaderTypeRequirement::Pixel:   return !is_compute;
        case ShaderTypeRequirement::Compute: return is_compute;
    }
    return true;
}

std::vector<GroupSignature> make_builtin_signatures() {
    std::vector<GroupSignature> sigs;

    // ── G-buffer Normals + Material (dual-RT pixel shader, multi-input) ──
    //
    // FFXIV's canonical G-buffer write: pixel shaders emitting both
    // SV_TARGET0 (normals) and SV_TARGET1 (material/roughness) as float4.
    // The dual-RT pattern is the load-bearing signature: it survives
    // every patch because the renderer's deferred shading topology
    // hasn't changed across the 7.x line. As of v0.22 testing it
    // classifies ~16K profiles cleanly on FFXIV 7.5.
    //
    // The min_input_count and min_bytecode_size predicates exclude
    // fullscreen post-process dual-RT passes that share the SV_TARGET0+1
    // output shape but have minimal input layouts and small bytecode.
    {
        GroupSignature s;
        s.group       = domain::ShaderGroup::Normals;
        s.name        = "Normals+Material (dual-RT pixel shader, multi-input)";
        s.rationale   = "Pixel shaders writing to SV_TARGET0 + SV_TARGET1 simultaneously, both "
                        "float4. The dual-RT pattern is FFXIV's canonical G-buffer write: RT0 "
                        "receives normals, RT1 receives material/roughness. Real writers consume "
                        "multiple TEXCOORD interpolants (tangent space etc.); we require ≥4 inputs "
                        "and ≥1500 bytes to exclude fullscreen post-process dual-RT passes.";
        s.shader_type        = ShaderTypeRequirement::Pixel;
        s.exact_output_count = 2;
        s.min_input_count    = 4;
        s.min_bytecode_size  = 1500;

        OutputPredicate rt0;
        rt0.semantic_name   = "SV_TARGET";
        rt0.register_index  = 0;
        rt0.component_mask  = -1; // any non-zero (OSG5 uses 0xFF, OSGN uses 0xF)
        rt0.component_type  = DxbcComponentType::Float32;
        rt0.label           = "SV_TARGET0 float";
        s.required_outputs.push_back(rt0);

        OutputPredicate rt1;
        rt1.semantic_name   = "SV_TARGET";
        rt1.register_index  = 1;
        rt1.component_mask  = -1;
        rt1.component_type  = DxbcComponentType::Float32;
        rt1.label           = "SV_TARGET1 float";
        s.required_outputs.push_back(rt1);

        s.confidence = 150;
        sigs.push_back(std::move(s));
    }

    return sigs;
}

} // namespace

// ─────────────────────────────────────────────────────────────────────
// Evaluate one signature
// ─────────────────────────────────────────────────────────────────────

MatchAttempt evaluate(bool is_compute,
                      const domain::DxbcFeatures& features,
                      const GroupSignature& sig) {
    MatchAttempt attempt;
    attempt.signature_name = sig.name;
    attempt.group          = sig.group;
    attempt.matched        = true;

    auto fail = [&](const std::string& msg) {
        attempt.failed_predicates.push_back(msg);
        attempt.matched = false;
    };
    auto pass = [&](const std::string& msg) {
        attempt.passed_predicates.push_back(msg);
    };

    // Shader type
    if (!shader_type_matches(is_compute, sig.shader_type)) {
        const char* want = (sig.shader_type == ShaderTypeRequirement::Pixel) ? "pixel" : "compute";
        fail(std::format("shader type: needed {}, got {}", want, is_compute ? "compute" : "pixel"));
    } else if (sig.shader_type != ShaderTypeRequirement::Any) {
        pass(std::format("shader type: {} ✓",
                         sig.shader_type == ShaderTypeRequirement::Pixel ? "pixel" : "compute"));
    }

    // Bytecode size
    if (sig.min_bytecode_size > 0 && features.bytecode_size < sig.min_bytecode_size)
        fail(std::format("bytecode_size: {} < required min {}",
                         features.bytecode_size, sig.min_bytecode_size));
    else if (sig.min_bytecode_size > 0)
        pass(std::format("bytecode_size >= {}", sig.min_bytecode_size));

    if (sig.max_bytecode_size > 0 && features.bytecode_size > sig.max_bytecode_size)
        fail(std::format("bytecode_size: {} > allowed max {}",
                         features.bytecode_size, sig.max_bytecode_size));
    else if (sig.max_bytecode_size > 0)
        pass(std::format("bytecode_size <= {}", sig.max_bytecode_size));

    // Output count
    const std::size_t output_count = features.outputs.size();
    if (sig.exact_output_count.has_value() && output_count != *sig.exact_output_count)
        fail(std::format("output_count: {} ≠ required {}", output_count, *sig.exact_output_count));
    else if (sig.exact_output_count.has_value())
        pass(std::format("output_count == {} ✓", *sig.exact_output_count));

    if (sig.min_output_count.has_value() && output_count < *sig.min_output_count)
        fail(std::format("output_count: {} < min {}", output_count, *sig.min_output_count));
    if (sig.max_output_count.has_value() && output_count > *sig.max_output_count)
        fail(std::format("output_count: {} > max {}", output_count, *sig.max_output_count));

    // Input count
    const std::size_t input_count = features.inputs.size();
    if (sig.min_input_count.has_value() && input_count < *sig.min_input_count)
        fail(std::format("input_count: {} < min {}", input_count, *sig.min_input_count));
    else if (sig.min_input_count.has_value())
        pass(std::format("input_count >= {} ({})", *sig.min_input_count, input_count));
    if (sig.max_input_count.has_value() && input_count > *sig.max_input_count)
        fail(std::format("input_count: {} > max {}", input_count, *sig.max_input_count));

    // Required output predicates
    for (const auto& req : sig.required_outputs) {
        bool found = std::any_of(features.outputs.begin(), features.outputs.end(),
            [&](const auto& e) { return element_matches_output(e, req); });
        if (!found)
            fail(std::format("required output not found: {}", req.label.empty() ? req.semantic_name : req.label));
        else
            pass(std::format("required output found: {}", req.label.empty() ? req.semantic_name : req.label));
    }

    // Required input predicates
    for (const auto& req : sig.required_inputs) {
        bool found = std::any_of(features.inputs.begin(), features.inputs.end(),
            [&](const auto& e) { return element_matches_input(e, req); });
        if (!found)
            fail(std::format("required input not found: {}", req.label.empty() ? req.semantic_name : req.label));
        else
            pass(std::format("required input found: {}", req.label.empty() ? req.semantic_name : req.label));
    }

    if (attempt.matched)
        attempt.confidence_if_matched = sig.confidence;
    return attempt;
}

// ─────────────────────────────────────────────────────────────────────
// Higher-level queries over a library
// ─────────────────────────────────────────────────────────────────────

std::optional<MatchResult> match_best(bool is_compute,
                                      const domain::DxbcFeatures& features,
                                      const std::vector<GroupSignature>& library) {
    std::optional<MatchResult> best;
    for (const auto& sig : library) {
        auto attempt = evaluate(is_compute, features, sig);
        if (!attempt.matched) continue;
        if (!best || attempt.confidence_if_matched > best->confidence) {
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

std::vector<MatchAttempt> match_all(bool is_compute,
                                    const domain::DxbcFeatures& features,
                                    const std::vector<GroupSignature>& library) {
    std::vector<MatchAttempt> attempts;
    attempts.reserve(library.size());
    for (const auto& sig : library)
        attempts.push_back(evaluate(is_compute, features, sig));
    return attempts;
}

const std::vector<GroupSignature>& builtin_signatures() {
    static const std::vector<GroupSignature> sigs = make_builtin_signatures();
    return sigs;
}

} // namespace shadingway::infra
