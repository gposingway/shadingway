// shadingway/src/domain/surface.h
//
// The Surface aggregate. The unit of *publication* to ReShade. A
// Surface is identified by its semantic name (NORMALS, ALBEDO, ...)
// and a TextureSource describing where in the render pipeline its
// content is captured from.
//
// v0.30.35 simplification: the Uniform variant (constants publication
// via runtime->set_uniform_value_*) was never wired in this rebuild
// — its corresponding UniformSource, RestAlias, and learned_shape
// fields had zero producers. They were deleted along with the
// matrix_classifier infra subsystem that fed learned_shape. If the
// constants-publication path returns, restore those fields then.

#pragma once

#include "shader.h"

#include <cstdint>
#include <optional>
#include <string>

namespace shadingway::domain {

// ─────────────────────────────────────────────────────────────────────
// Value objects
// ─────────────────────────────────────────────────────────────────────

// Where the data is *captured* from. A render-target or shader-resource
// binding observed during draws/dispatches by a classified shader group.
struct TextureSource {
    ShaderGroup  source_group   = ShaderGroup::None;
    enum class SlotKind : uint8_t { RenderTarget, ShaderResourceView, UnorderedAccessView } slot_kind = SlotKind::RenderTarget;
    int          slot           = -1;
    int          root_param     = 0; // for SRV/UAV in descriptor tables
    uint32_t     stage          = 4; // 4 = pixel, 5 = compute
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

// ─────────────────────────────────────────────────────────────────────
// Aggregate root
// ─────────────────────────────────────────────────────────────────────

class Surface {
public:
    explicit Surface(std::string name);

    const std::string& name() const { return name_; }

    const PublicationState&  publication() const { return publication_; }
    const CaptureState&      capture()     const { return capture_; }

    const std::optional<TextureSource>& texture_source() const { return texture_source_; }
    void set_texture_source(TextureSource s) { texture_source_ = std::move(s); }

    // ── Mutations ──
    void note_capture(uint64_t frame);
    void note_capture_error(uint64_t frame, std::string error);
    void set_bound(uint64_t reshade_resource_id, uint64_t frame);
    void set_unbound();

private:
    std::string                    name_;
    PublicationState               publication_;
    CaptureState                   capture_;
    std::optional<TextureSource>   texture_source_;
};

} // namespace shadingway::domain
