// shadingway/src/domain/shader.h
//
// The Shader aggregate. The unit of identification in the FFXIV Shader
// Observation domain.
//
// Identity:        SHA-256 of bytecode (immutable across reclassification)
// Invariants:      classification.provenance ↔ classification.group != None
//                  features.bytecode_size > 0 ↔ bytecode is non-empty
//
// A Shader can be reclassified across its lifetime (Layer 1 → Layer 2 →
// derived from training) but its identity never changes. The Classification
// value object carries provenance so the downstream system always answers
// "how did we decide?" not just "what group is this?"

#pragma once

#include "../infra/dxbc.h"
#include "../infra/dxbc_rdef.h"
#include "../infra/sha256.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace shadingway::domain {

// ─────────────────────────────────────────────────────────────────────
// Value objects
// ─────────────────────────────────────────────────────────────────────

struct ShaderId {
    pipeline::Sha256Digest sha256{};
    uint32_t               crc32      = 0;
    bool                   is_compute = false;

    bool operator==(const ShaderId& other) const {
        return sha256 == other.sha256
            && crc32  == other.crc32
            && is_compute == other.is_compute;
    }
};

struct ShaderIdHash {
    std::size_t operator()(const ShaderId& id) const noexcept;
};

// What we observed about the shader's structure. Pure data — feeds the
// classification service.
struct DxbcFeatures {
    bool                                          valid          = false;
    std::size_t                                   bytecode_size  = 0;
    std::vector<pipeline::DxbcSignatureElement>   inputs;
    std::vector<pipeline::DxbcSignatureElement>   outputs;
    std::optional<pipeline::ParsedRdef>           rdef;            // present when RDEF chunk parsed cleanly
};

enum class ShaderGroup : uint8_t {
    None = 0,
    MotionVectors,
    Normals,
    UI,
    DecalNormals,
    Material,
    Transforms,
    UI_2,
    BeforeWaterEnvFogEffects,
    BeforeEffects,
    DecalNormalsWaterOnly,
    Count,
};

const char* group_name(ShaderGroup g);
std::optional<ShaderGroup> parse_group(std::string_view s);

enum class ClassificationProvenance : uint8_t {
    Unknown = 0,
    Layer1Seed,           // hash table from REST INI / embedded
    Layer2Signature,      // DXBC signature evaluator
    Layer3Probe,          // user-driven probe
    Manual,               // /api/v1/shaders/{id}/classify
    DerivedFromTraining,  // signature produced by TrainingService
};

const char* provenance_name(ClassificationProvenance p);

struct Classification {
    ShaderGroup              group       = ShaderGroup::None;
    ClassificationProvenance provenance  = ClassificationProvenance::Unknown;
    float                    confidence  = 0.0f;
    std::string              evidence;   // free-form human-readable

    bool resolved() const { return group != ShaderGroup::None; }
};

struct ObservationStats {
    uint64_t bind_count        = 0;
    uint64_t first_seen_frame  = 0;
    uint64_t last_seen_frame   = 0;
};

// ─────────────────────────────────────────────────────────────────────
// Aggregate root
// ─────────────────────────────────────────────────────────────────────

class Shader {
public:
    explicit Shader(ShaderId id);

    // Identity — immutable
    const ShaderId& id() const { return id_; }

    // Features — set once at parse time
    const DxbcFeatures& features() const { return features_; }
    void set_features(DxbcFeatures features);

    // Classification — mutable across lifecycle
    const Classification& classification() const { return classification_; }
    void set_classification(Classification c);

    // Observation — incremented from the ObservationFeed
    const ObservationStats& observation() const { return observation_; }
    void note_bind(uint64_t frame);
    void note_first_seen(uint64_t frame);

    // Raw bytecode — payload, exposed only for parsing pipeline + dumps.
    // Not part of identity; storing is opt-in subject to the repository's
    // capacity policy.
    const std::vector<uint8_t>& bytecode() const { return bytecode_; }
    void set_bytecode(std::vector<uint8_t> bytes);
    void drop_bytecode(); // release storage; identity + features unchanged

    bool has_features() const { return features_.valid; }
    bool has_bytecode() const { return !bytecode_.empty(); }

private:
    ShaderId             id_;
    DxbcFeatures         features_;
    Classification       classification_;
    ObservationStats     observation_;
    std::vector<uint8_t> bytecode_;
};

} // namespace shadingway::domain
