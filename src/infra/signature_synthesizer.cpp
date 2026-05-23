#include "pch.h"
// shadingway/src/infra/signature_synthesizer.cpp

#include "signature_synthesizer.h"

#include "logging.h"
#include "sha256.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <map>
#include <unordered_map>

namespace shadingway::infra {

namespace {

// Per-output-register consensus across the members of a group.
struct OutputRegisterFeature {
    std::string                  semantic_name;   // empty = no consensus
    int                          register_index   = -1;
    int                          component_mask   = -1;
    pipeline::DxbcComponentType  component_type   = pipeline::DxbcComponentType::Unknown;
    std::size_t                  seen_in          = 0;
};

std::map<int, OutputRegisterFeature> aggregate_outputs(
    const std::vector<const domain::Shader*>& members) {
    std::map<int, OutputRegisterFeature> per_reg;
    for (const auto* m : members) {
        for (const auto& o : m->features().outputs) {
            auto& f = per_reg[static_cast<int>(o.register_index)];
            f.register_index = static_cast<int>(o.register_index);
            f.seen_in += 1;
            if (f.semantic_name.empty()) f.semantic_name = o.semantic_name;
            else if (f.semantic_name != o.semantic_name) f.semantic_name = "";
            if (f.component_mask == -1) f.component_mask = o.component_mask;
            else                         f.component_mask &= o.component_mask;
            if (f.component_type == pipeline::DxbcComponentType::Unknown)
                f.component_type = o.component_type;
            else if (f.component_type != o.component_type)
                f.component_type = pipeline::DxbcComponentType::Unknown;
        }
    }
    return per_reg;
}

struct InputRegisterFeature {
    std::string  semantic_name;
    int          register_index = -1;
    std::size_t  seen_in        = 0;
};

std::map<int, InputRegisterFeature> aggregate_inputs(
    const std::vector<const domain::Shader*>& members) {
    std::map<int, InputRegisterFeature> per_reg;
    for (const auto* m : members) {
        for (const auto& i : m->features().inputs) {
            auto& f = per_reg[static_cast<int>(i.register_index)];
            f.register_index = static_cast<int>(i.register_index);
            f.seen_in += 1;
            if (f.semantic_name.empty()) f.semantic_name = i.semantic_name;
            else if (f.semantic_name != i.semantic_name) f.semantic_name = "";
        }
    }
    return per_reg;
}

GroupSignature derive_signature_for(
    domain::ShaderGroup target,
    const std::vector<const domain::Shader*>& members,
    const DerivationConfig& cfg) {

    GroupSignature sig;
    sig.group     = target;
    sig.name      = std::string("auto:") + domain::group_name(target);
    sig.rationale = std::format(
        "Auto-derived from {} members; predicates intersect what they have in common.",
        members.size());
    sig.confidence = 110; // slightly above hand-curated default so derived wins ties

    bool any_pixel = false, any_compute = false;
    for (const auto* m : members) {
        if (m->id().is_compute) any_compute = true;
        else                    any_pixel   = true;
    }
    if (any_pixel && !any_compute)      sig.shader_type = ShaderTypeRequirement::Pixel;
    else if (any_compute && !any_pixel) sig.shader_type = ShaderTypeRequirement::Compute;
    else                                sig.shader_type = ShaderTypeRequirement::Any;

    std::vector<std::size_t> out_counts;
    out_counts.reserve(members.size());
    for (const auto* m : members) out_counts.push_back(m->features().outputs.size());
    const auto [min_o, max_o] = std::minmax_element(out_counts.begin(), out_counts.end());
    if (*min_o == *max_o) sig.exact_output_count = *min_o;
    else {
        sig.min_output_count = *min_o;
        sig.max_output_count = *max_o;
    }

    std::vector<std::size_t> in_counts;
    in_counts.reserve(members.size());
    for (const auto* m : members) in_counts.push_back(m->features().inputs.size());
    if (!in_counts.empty())
        sig.min_input_count = *std::min_element(in_counts.begin(), in_counts.end());

    std::vector<std::size_t> sizes;
    sizes.reserve(members.size());
    for (const auto* m : members) sizes.push_back(m->features().bytecode_size);
    if (!sizes.empty()) {
        const auto [smin, smax] = std::minmax_element(sizes.begin(), sizes.end());
        const double tol = cfg.bytecode_size_tolerance;
        sig.min_bytecode_size = static_cast<std::size_t>(static_cast<double>(*smin) * (1.0 - tol));
        sig.max_bytecode_size = static_cast<std::size_t>(static_cast<double>(*smax) * (1.0 + tol));
    }

    // Output predicates — for every register present in ALL members
    const auto out_features = aggregate_outputs(members);
    for (const auto& [reg, f] : out_features) {
        if (f.seen_in != members.size()) continue;
        OutputPredicate p;
        p.register_index = reg;
        if (!f.semantic_name.empty()) p.semantic_name = f.semantic_name;
        if (f.component_mask != 0)    p.component_mask = f.component_mask;
        p.component_type = f.component_type;
        p.label = std::format("RT{}", reg);
        sig.required_outputs.push_back(std::move(p));
    }

    const auto in_features = aggregate_inputs(members);
    for (const auto& [reg, f] : in_features) {
        if (f.seen_in != members.size()) continue;
        if (f.semantic_name.empty())    continue;
        InputPredicate p;
        p.register_index = reg;
        p.semantic_name  = f.semantic_name;
        p.label = std::format("Input register {}", reg);
        sig.required_inputs.push_back(std::move(p));
    }

    return sig;
}

DerivationSampleShader make_sample(const domain::Shader& s) {
    DerivationSampleShader d;
    d.sha256        = pipeline::to_hex(s.id().sha256);
    d.crc32         = s.id().crc32;
    d.is_compute    = s.id().is_compute;
    d.bytecode_size = s.features().bytecode_size;
    d.actual_group  = domain::group_name(s.classification().group);
    return d;
}

void cross_validate(DerivationResult& r,
                    const std::vector<domain::Shader>& shaders,
                    const DerivationConfig& cfg) {
    for (const auto& s : shaders) {
        if (!s.features().valid) continue;

        const auto attempt = evaluate(s.id().is_compute, s.features(), r.candidate);
        const bool is_member = (s.classification().group == r.group);

        if (is_member) {
            if (attempt.matched) {
                ++r.true_positives;
            } else {
                ++r.false_negatives;
                if (r.false_negative_samples.size() < cfg.sample_cap)
                    r.false_negative_samples.push_back(make_sample(s));
            }
            continue;
        }

        if (!attempt.matched) continue;

        if (s.classification().group != domain::ShaderGroup::None) {
            ++r.conflict_positives;
            if (r.conflict_positive_samples.size() < cfg.sample_cap)
                r.conflict_positive_samples.push_back(make_sample(s));
        } else {
            ++r.wild_positives;
            if (r.wild_positive_samples.size() < cfg.sample_cap)
                r.wild_positive_samples.push_back(make_sample(s));
        }
    }

    const float base = r.members > 0
        ? static_cast<float>(r.true_positives) / static_cast<float>(r.members)
        : 0.0f;
    const float conflict_penalty = static_cast<float>(r.conflict_positives) * 0.02f;
    r.confidence = std::clamp(base - conflict_penalty, 0.0f, 1.0f);

    const float recall = r.members > 0
        ? static_cast<float>(r.true_positives) / static_cast<float>(r.members)
        : 0.0f;
    r.acceptable = (r.confidence >= cfg.acceptance_threshold)
                && (r.conflict_positives == 0)
                && (recall >= cfg.acceptance_threshold);
}

} // namespace

std::vector<DerivationResult> derive_signatures(
    const std::vector<domain::Shader>& shaders,
    const DerivationConfig& cfg) {

    std::unordered_map<int, std::vector<const domain::Shader*>> by_group;
    for (const auto& s : shaders) {
        if (!s.features().valid) continue;
        if (cfg.require_bind_count && s.observation().bind_count == 0) continue;
        by_group[static_cast<int>(s.classification().group)].push_back(&s);
    }

    std::vector<DerivationResult> out;
    out.reserve(by_group.size());

    for (const auto& [g_int, members] : by_group) {
        const auto g = static_cast<domain::ShaderGroup>(g_int);
        if (g == domain::ShaderGroup::None) continue;

        DerivationResult r;
        r.group   = g;
        r.members = members.size();

        if (members.size() < cfg.min_members_for_derivation) {
            r.candidate.group = g;
            r.candidate.name  = std::string("auto:") + domain::group_name(g);
            r.notes = std::format("Skipped: {} members (need >= {}).",
                                  members.size(), cfg.min_members_for_derivation);
            out.push_back(std::move(r));
            continue;
        }

        r.candidate = derive_signature_for(g, members, cfg);
        cross_validate(r, shaders, cfg);

        r.notes = std::format(
            "true_pos={} miss={} conflict={} wild={} confidence={:.2f}{}",
            r.true_positives, r.false_negatives, r.conflict_positives, r.wild_positives,
            r.confidence, r.acceptable ? " [acceptable]" : " [needs review]");

        out.push_back(std::move(r));
    }

    return out;
}

} // namespace shadingway::infra
