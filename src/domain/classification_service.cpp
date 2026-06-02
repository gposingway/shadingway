#include "pch.h"
// shadingway/src/domain/classification_service.cpp

#include "classification_service.h"

#include "../infra/sha256.h"

#include <algorithm>
#include <string>
#include <vector>

namespace shadingway::domain {

namespace {

// Canonical text form of a GroupSignature for hashing. Sort the
// predicate lists by their primary key so reordering of inputs/outputs
// inside builtin_signatures() (or as the synthesizer adds them) doesn't
// change the fingerprint. Field order is fixed at write time.
void emit_signature(const infra::GroupSignature& s, std::string& buf) {
    auto opt_or = [](const std::optional<std::size_t>& v) {
        return v ? std::to_string(*v) : std::string("-");
    };
    buf += "signature\n";
    buf += "name="; buf += s.name; buf += '\n';
    buf += "group="; buf += group_name(s.group); buf += '\n';
    buf += "rationale="; buf += s.rationale; buf += '\n';
    buf += "shader_type=";
    switch (s.shader_type) {
        case infra::ShaderTypeRequirement::Any:     buf += "any"; break;
        case infra::ShaderTypeRequirement::Pixel:   buf += "pixel"; break;
        case infra::ShaderTypeRequirement::Compute: buf += "compute"; break;
    }
    buf += '\n';
    buf += "confidence=" + std::to_string(s.confidence) + '\n';
    buf += "min_bytecode_size=" + std::to_string(s.min_bytecode_size) + '\n';
    buf += "max_bytecode_size=" + std::to_string(s.max_bytecode_size) + '\n';
    buf += "exact_output_count=" + opt_or(s.exact_output_count) + '\n';
    buf += "min_output_count="   + opt_or(s.min_output_count)   + '\n';
    buf += "max_output_count="   + opt_or(s.max_output_count)   + '\n';
    buf += "min_input_count="    + opt_or(s.min_input_count)    + '\n';
    buf += "max_input_count="    + opt_or(s.max_input_count)    + '\n';

    auto outs = s.required_outputs;
    std::sort(outs.begin(), outs.end(),
        [](const auto& a, const auto& b) {
            if (a.semantic_name  != b.semantic_name)  return a.semantic_name  < b.semantic_name;
            if (a.register_index != b.register_index) return a.register_index < b.register_index;
            return a.component_mask < b.component_mask;
        });
    buf += "required_outputs=" + std::to_string(outs.size()) + '\n';
    for (const auto& p : outs) {
        buf += "  o sem=" + p.semantic_name +
               " reg=" + std::to_string(p.register_index) +
               " mask=" + std::to_string(p.component_mask) +
               " type=" + std::string(pipeline::component_type_name(p.component_type)) +
               " label=" + p.label + '\n';
    }

    auto ins = s.required_inputs;
    std::sort(ins.begin(), ins.end(),
        [](const auto& a, const auto& b) {
            if (a.semantic_name  != b.semantic_name)  return a.semantic_name  < b.semantic_name;
            return a.register_index < b.register_index;
        });
    buf += "required_inputs=" + std::to_string(ins.size()) + '\n';
    for (const auto& p : ins) {
        buf += "  i sem=" + p.semantic_name +
               " reg=" + std::to_string(p.register_index) +
               " label=" + p.label + '\n';
    }
}

} // namespace

void ClassificationService::install_signature(infra::GroupSignature sig) {
    auto it = std::find_if(signature_library_.begin(), signature_library_.end(),
        [&](const infra::GroupSignature& existing) { return existing.name == sig.name; });
    if (it == signature_library_.end())
        signature_library_.push_back(std::move(sig));
    else
        *it = std::move(sig);
}

Classification ClassificationService::classify_layer1(const ShaderId& id) const {
    const auto& table = id.is_compute ? seed_compute_ : seed_pixel_;
    const auto it = table.find(id.crc32);
    if (it == table.end()) {
        return {ShaderGroup::None, ClassificationProvenance::Unknown, 0.0f, ""};
    }
    Classification c;
    c.group       = it->second;
    c.provenance  = ClassificationProvenance::Layer1Seed;
    c.confidence  = 1.0f;
    c.evidence    = "seed hash match";
    return c;
}

Classification ClassificationService::classify_layer2(bool is_compute,
                                                       const DxbcFeatures& features) const {
    const auto best = infra::match_best(is_compute, features, signature_library_);
    if (!best.has_value()) {
        return {ShaderGroup::None, ClassificationProvenance::Unknown, 0.0f, ""};
    }
    Classification c;
    c.group       = best->group;
    c.provenance  = ClassificationProvenance::Layer2Signature;
    c.confidence  = static_cast<float>(best->confidence) / 200.0f; // confidence is 100-150 typical
    c.evidence    = "signature: " + best->signature_name;
    return c;
}

Classification ClassificationService::classify(const ShaderId& id,
                                                const DxbcFeatures& features) const {
    auto c = classify_layer1(id);
    if (c.resolved()) return c;
    if (!features.valid) return c; // no features → can't try Layer 2
    return classify_layer2(id.is_compute, features);
}

std::string ClassificationService::library_fingerprint() const {
    if (signature_library_.empty()) return {};
    // Sort signatures by name to make the canonical form order-insensitive.
    auto sorted = signature_library_;
    std::sort(sorted.begin(), sorted.end(),
        [](const infra::GroupSignature& a, const infra::GroupSignature& b) {
            return a.name < b.name;
        });
    std::string canonical;
    canonical.reserve(sorted.size() * 256);
    for (const auto& s : sorted) emit_signature(s, canonical);
    return pipeline::to_hex(pipeline::sha256(
        reinterpret_cast<const uint8_t*>(canonical.data()), canonical.size()));
}

ClassificationService& classification_service() {
    static ClassificationService instance;
    return instance;
}

} // namespace shadingway::domain
