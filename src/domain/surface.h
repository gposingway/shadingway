// shadingway/src/domain/surface.h
//
// The Surface aggregate. The unit of *publication* to ReShade. A
// Surface is identified by its semantic name (NORMALS, ALBEDO, ...)
// and a TextureSource describing where in the render pipeline its
// content is captured from.
//
// v0.30.35: dropped the Uniform variant (UniformSource, RestAlias,
// learned_shape) — never wired in this rebuild. matrix_classifier
// went with them.
//
// v0.30.38: dropped PublicationState + CaptureState + the four
// mutators (note_capture / note_capture_error / set_bound /
// set_unbound). They were a phantom mirror of
// PublishingService::OwnedTexture — only set_unbound was still
// called (from reset_one / reset_all, to keep the dead fields in
// sync with OwnedTexture), and the API/overlay already read live
// state from SurfaceSnapshot, not from Surface. Surface is now
// pure identity: (name, optional<TextureSource>).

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

// ─────────────────────────────────────────────────────────────────────
// Aggregate root
// ─────────────────────────────────────────────────────────────────────

class Surface {
public:
    explicit Surface(std::string name);

    const std::string& name() const { return name_; }

    const std::optional<TextureSource>& texture_source() const { return texture_source_; }
    void set_texture_source(TextureSource s) { texture_source_ = std::move(s); }

private:
    std::string                    name_;
    std::optional<TextureSource>   texture_source_;
};

} // namespace shadingway::domain
