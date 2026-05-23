#include "pch.h"
// shadingway/src/domain/classification_service.cpp

#include "classification_service.h"

#include <algorithm>

namespace shadingway::domain {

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

ClassificationService& classification_service() {
    static ClassificationService instance;
    return instance;
}

} // namespace shadingway::domain
