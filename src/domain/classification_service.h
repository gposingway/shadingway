// shadingway/src/domain/classification_service.h
//
// Stateless. Given a Shader's identity + features, produce a
// Classification. Pipeline: Layer 1 (seed) → Layer 2 (signatures).
// Layer 3 (probe) is on-demand only; not part of the default chain.
//
// Service objects don't mutate the Shader directly. The caller
// commits the result via Shader::set_classification.

#pragma once

#include "../infra/signature_evaluator.h"
#include "shader.h"

#include <unordered_map>
#include <vector>

namespace shadingway::domain {

class ClassificationService {
public:
    // Layer 1 seed: hash table from a runtime-loaded INI. The caller
    // populates it at addon load (via the REST-INI loader) and the
    // service queries it for fast classification.
    void set_seed_pixel(std::unordered_map<uint32_t, ShaderGroup> seed) {
        seed_pixel_ = std::move(seed);
    }
    void set_seed_compute(std::unordered_map<uint32_t, ShaderGroup> seed) {
        seed_compute_ = std::move(seed);
    }

    // Layer 2 signature library. Hand-curated + auto-derived.
    void set_signature_library(std::vector<infra::GroupSignature> sigs) {
        signature_library_ = std::move(sigs);
    }

    const std::vector<infra::GroupSignature>& signature_library() const {
        return signature_library_;
    }

    // Add or replace a single signature (used by TrainingService when
    // it installs a derived signature).
    void install_signature(infra::GroupSignature sig);

    // ── Classification ──

    // Run the layered classification pipeline. Returns a Classification
    // with provenance set. If no layer matches, returns one with
    // group=None and provenance=Unknown.
    Classification classify(const ShaderId& id, const DxbcFeatures& features) const;

    // Single-layer accessors for diagnostics.
    Classification classify_layer1(const ShaderId& id) const;
    Classification classify_layer2(bool is_compute, const DxbcFeatures& features) const;

    std::size_t seed_pixel_count() const { return seed_pixel_.size(); }
    std::size_t seed_compute_count() const { return seed_compute_.size(); }

private:
    std::unordered_map<uint32_t, ShaderGroup> seed_pixel_;
    std::unordered_map<uint32_t, ShaderGroup> seed_compute_;
    std::vector<infra::GroupSignature>        signature_library_;
};

// Process-wide service. Caller injects seed/library at startup.
ClassificationService& classification_service();

} // namespace shadingway::domain
