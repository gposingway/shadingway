// shadingway/src/domain/surface.h
//
// The Surface aggregate. The unit of *publication* to ReShade. Engine
// textures (NORMALS, MOTIONVECTORS, ...) and constant uniforms
// (mat_Proj, g_PS_ViewProjectionInverseMatrix, ...) unify under one
// concept: data Shadingway exposes to community shaders.
//
// The variant tag (kind) distinguishes Texture from Uniform — fields
// that only apply to one variant carry the variant's own value object.

#pragma once

#include "../infra/matrix_classifier.h"
#include "shader.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace shadingway::domain {

// ─────────────────────────────────────────────────────────────────────
// Value objects
// ─────────────────────────────────────────────────────────────────────

enum class SurfaceKind : uint8_t {
    Texture,    // bound via runtime->update_texture_bindings
    Uniform,    // pushed via runtime->set_uniform_value_*
};

const char* surface_kind_name(SurfaceKind k);

// Where the data is *captured* from. For Textures, a render-target or
// shader-resource binding observed during draws/dispatches by a
// classified group. For Uniforms, a constant-buffer variable observed
// in a shader's RDEF.
struct TextureSource {
    ShaderGroup  source_group   = ShaderGroup::None;
    enum class SlotKind : uint8_t { RenderTarget, ShaderResourceView, UnorderedAccessView } slot_kind = SlotKind::RenderTarget;
    int          slot           = -1;
    int          root_param     = 0; // for SRV/UAV in descriptor tables
    uint32_t     stage          = 4; // 4 = pixel, 5 = compute
};

struct UniformSource {
    uint32_t     cb_slot         = 0;
    uint32_t     offset_bytes    = 0;
    uint32_t     size_bytes      = 0;
    uint16_t     rows            = 0;
    uint16_t     columns         = 0;
    std::string  canonical_name; // RDEF-discovered (e.g. "g_PS_ViewProjectionInverseMatrix")
};

struct PublicationState {
    bool      bound                 = false;
    uint64_t  reshade_resource_id   = 0;  // hashed handle (no ASLR leak)
    uint64_t  last_bound_frame      = 0;
};

struct CaptureState {
    uint64_t     copy_count          = 0;
    uint64_t     last_capture_frame  = 0;
    std::string  last_error;
};

// REST-compatibility alias for Uniform surfaces.
struct RestAlias {
    std::string               rest_name;            // unprefixed REST name (e.g. "mat_Proj")
    std::vector<std::string>  candidate_canonicals; // priority-ordered candidates
    std::string               note;
    std::string               learn_source;         // rest_observation | heuristic | manual_teach | unknown
};

// ─────────────────────────────────────────────────────────────────────
// Aggregate root
// ─────────────────────────────────────────────────────────────────────

class Surface {
public:
    Surface(std::string name, SurfaceKind kind);

    const std::string& name() const { return name_; }
    SurfaceKind        kind() const { return kind_; }

    const PublicationState&  publication() const { return publication_; }
    const CaptureState&      capture()     const { return capture_; }

    // ── Texture variant ──
    const std::optional<TextureSource>& texture_source() const { return texture_source_; }
    void set_texture_source(TextureSource s) { texture_source_ = std::move(s); }

    // ── Uniform variant ──
    const std::optional<UniformSource>&   uniform_source() const { return uniform_source_; }
    const std::optional<RestAlias>&       rest_alias()     const { return rest_alias_; }
    const std::optional<infra::ShapeFingerprint>& learned_shape() const { return learned_shape_; }
    void set_uniform_source(UniformSource s) { uniform_source_ = std::move(s); }
    void set_rest_alias(RestAlias a)         { rest_alias_     = std::move(a); }
    void set_learned_shape(infra::ShapeFingerprint s) { learned_shape_ = std::move(s); }
    void clear_learned_shape() { learned_shape_.reset(); }

    // ── Mutations ──
    void note_capture(uint64_t frame);
    void note_capture_error(uint64_t frame, std::string error);
    void set_bound(uint64_t reshade_resource_id, uint64_t frame);
    void set_unbound();

private:
    std::string                              name_;
    SurfaceKind                              kind_;
    PublicationState                         publication_;
    CaptureState                             capture_;

    std::optional<TextureSource>             texture_source_;
    std::optional<UniformSource>             uniform_source_;
    std::optional<RestAlias>                 rest_alias_;
    std::optional<infra::ShapeFingerprint>   learned_shape_;
};

} // namespace shadingway::domain
