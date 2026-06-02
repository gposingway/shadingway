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

#include <filesystem>
#include <string>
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

    // Seed provenance — set alongside the seed maps so diagnostics can
    // report where the hashes came from.
    void set_seed_provenance(std::string source_name,
                             std::filesystem::path source_path,
                             std::vector<std::string> warnings,
                             std::vector<std::filesystem::path> attempted_paths) {
        seed_source_name_     = std::move(source_name);
        seed_source_path_     = std::move(source_path);
        seed_load_warnings_   = std::move(warnings);
        seed_attempted_paths_ = std::move(attempted_paths);
    }
    const std::string&            seed_source_name()    const { return seed_source_name_; }
    const std::filesystem::path&  seed_source_path()    const { return seed_source_path_; }
    const std::vector<std::string>& seed_load_warnings() const { return seed_load_warnings_; }
    const std::vector<std::filesystem::path>& seed_attempted_paths() const { return seed_attempted_paths_; }

    // v0.30.39: seed-INI fingerprint, set alongside the seed maps by
    // composition::wire_classification_service. Read by the cache-
    // validity gate at boot — when this changes, the persisted shader
    // cache is dropped. Stored separately from the seed maps so the
    // gate doesn't have to re-open the INI file.
    void set_seed_fingerprint(std::string fp) { seed_fingerprint_ = std::move(fp); }
    const std::string& seed_fingerprint() const { return seed_fingerprint_; }

    // v0.30.39: deterministic fingerprint of the active signature
    // library — hex SHA-256 over a hand-rolled canonical text form
    // (NOT a nlohmann::json::dump, which is fragile across nlohmann
    // variants). Recomputed on demand to avoid staleness when
    // install_signature() mutates the library mid-session.
    std::string library_fingerprint() const;

private:
    std::unordered_map<uint32_t, ShaderGroup> seed_pixel_;
    std::unordered_map<uint32_t, ShaderGroup> seed_compute_;
    std::vector<infra::GroupSignature>        signature_library_;

    std::string                               seed_source_name_;
    std::filesystem::path                     seed_source_path_;
    std::vector<std::string>                  seed_load_warnings_;
    std::vector<std::filesystem::path>        seed_attempted_paths_;
    std::string                               seed_fingerprint_;
};

// Process-wide service. Caller injects seed/library at startup.
ClassificationService& classification_service();

} // namespace shadingway::domain
