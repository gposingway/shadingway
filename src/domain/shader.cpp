#include "pch.h"
// shadingway/src/domain/shader.cpp

#include "shader.h"

#include <cstring>

namespace shadingway::domain {

std::size_t ShaderIdHash::operator()(const ShaderId& id) const noexcept {
    // FNV-1a over SHA + CRC + is_compute. SHA already has ~uniform
    // distribution so it dominates; the rest just defends against
    // collisions in adversarial setups.
    std::uint64_t h = 0xcbf29ce484222325ULL;
    auto absorb = [&](const void* data, std::size_t n) {
        const auto* p = static_cast<const std::uint8_t*>(data);
        for (std::size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 0x100000001b3ULL;
        }
    };
    absorb(id.sha256.data(), id.sha256.size());
    absorb(&id.crc32, sizeof(id.crc32));
    const std::uint8_t is_compute_byte = id.is_compute ? 1 : 0;
    absorb(&is_compute_byte, 1);
    return static_cast<std::size_t>(h);
}

const char* group_name(ShaderGroup g) {
    switch (g) {
        case ShaderGroup::None:                     return "None";
        case ShaderGroup::MotionVectors:            return "MotionVectors";
        case ShaderGroup::Normals:                  return "Normals";
        case ShaderGroup::UI:                       return "UI";
        case ShaderGroup::DecalNormals:             return "DecalNormals";
        case ShaderGroup::Material:                 return "Material";
        case ShaderGroup::Transforms:               return "Transforms";
        case ShaderGroup::UI_2:                     return "UI_2";
        case ShaderGroup::BeforeWaterEnvFogEffects: return "BeforeWaterEnvFogEffects";
        case ShaderGroup::BeforeEffects:            return "BeforeEffects";
        case ShaderGroup::DecalNormalsWaterOnly:    return "DecalNormalsWaterOnly";
        case ShaderGroup::Count:                    break;
    }
    return "Unknown";
}

std::optional<ShaderGroup> parse_group(std::string_view s) {
    if (s == "None")                     return ShaderGroup::None;
    if (s == "MotionVectors")            return ShaderGroup::MotionVectors;
    if (s == "Normals")                  return ShaderGroup::Normals;
    if (s == "UI")                       return ShaderGroup::UI;
    if (s == "DecalNormals")             return ShaderGroup::DecalNormals;
    if (s == "Material")                 return ShaderGroup::Material;
    if (s == "Transforms")               return ShaderGroup::Transforms;
    if (s == "UI_2")                     return ShaderGroup::UI_2;
    if (s == "BeforeWaterEnvFogEffects") return ShaderGroup::BeforeWaterEnvFogEffects;
    if (s == "BeforeEffects")            return ShaderGroup::BeforeEffects;
    if (s == "DecalNormalsWaterOnly")    return ShaderGroup::DecalNormalsWaterOnly;
    return std::nullopt;
}

const char* provenance_name(ClassificationProvenance p) {
    switch (p) {
        case ClassificationProvenance::Unknown:             return "unknown";
        case ClassificationProvenance::Layer1Seed:          return "layer1_seed";
        case ClassificationProvenance::Layer2Signature:     return "layer2_signature";
        case ClassificationProvenance::Layer3Probe:         return "layer3_probe";
        case ClassificationProvenance::Manual:              return "manual";
        case ClassificationProvenance::DerivedFromTraining: return "derived_from_training";
    }
    return "unknown";
}

// ─────────────────────────────────────────────────────────────────────
// Shader
// ─────────────────────────────────────────────────────────────────────

Shader::Shader(ShaderId id) : id_(id) {}

void Shader::set_features(DxbcFeatures features) {
    features_ = std::move(features);
}

void Shader::set_classification(Classification c) {
    // Domain invariant: provenance is set iff group is set.
    if (c.group == ShaderGroup::None) {
        c.provenance = ClassificationProvenance::Unknown;
        c.confidence = 0.0f;
    } else if (c.provenance == ClassificationProvenance::Unknown) {
        // A group was assigned without provenance — log? assert? For
        // domain integrity we keep the data clean: refuse the
        // classification, leave the existing one in place.
        return;
    }
    classification_ = std::move(c);
}

void Shader::note_bind(uint64_t frame) {
    if (observation_.first_seen_frame == 0)
        observation_.first_seen_frame = frame;
    observation_.last_seen_frame = frame;
    ++observation_.bind_count;
}

void Shader::note_first_seen(uint64_t frame) {
    if (observation_.first_seen_frame == 0)
        observation_.first_seen_frame = frame;
}

void Shader::set_bytecode(std::vector<uint8_t> bytes) {
    bytecode_ = std::move(bytes);
}

void Shader::drop_bytecode() {
    bytecode_.clear();
    bytecode_.shrink_to_fit();
}

} // namespace shadingway::domain
