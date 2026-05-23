// shadingway/pipeline/pipeline_state.h
//
// Compact, plain-old-data snapshot of the relevant pieces of a graphics
// pipeline's state, captured from ReShade's pipeline_subobject array at
// init_pipeline time.
//
// We don't deep-copy ReShade's full reshade::api::*_desc structs (they include
// fields we don't care about and may change shape between API versions).
// Instead we extract the dimensions we believe matter for FFXIV shader
// identification, normalized to plain integer types so JSON serialization is
// trivial.

#pragma once

#include <array>
#include <cstdint>
#include <reshade.hpp>

namespace shadingway::pipeline
{

    struct BlendRTDigest
    {
        bool blend_enable = false;
        bool logic_op_enable = false;
        uint8_t source_color_blend_factor = 0;
        uint8_t dest_color_blend_factor = 0;
        uint8_t color_blend_op = 0;
        uint8_t source_alpha_blend_factor = 0;
        uint8_t dest_alpha_blend_factor = 0;
        uint8_t alpha_blend_op = 0;
        uint8_t render_target_write_mask = 0;
    };

    struct DepthStencilDigest
    {
        bool depth_enable = false;
        bool depth_write_mask_enable = false;
        uint8_t depth_func = 0;
        bool stencil_enable = false;
        uint8_t front_stencil_func = 0;
        uint8_t back_stencil_func = 0;
        uint8_t front_stencil_read_mask = 0xFF;
        uint8_t front_stencil_write_mask = 0xFF;
    };

    struct RasterizerDigest
    {
        uint8_t fill_mode = 0;
        uint8_t cull_mode = 0;
        bool front_counter_clockwise = false;
        bool depth_clip_enable = true;
        bool scissor_enable = false;
        bool multisample_enable = false;
        bool antialiased_line_enable = false;
    };

    // 50ish bytes per pipeline; ~1.5 MB for 32K pipelines. Cheap.
    struct PipelineStateDigest
    {
        // Validity flags - we only populate dimensions whose subobjects we saw.
        bool has_blend = false;
        bool has_depth_stencil = false;
        bool has_rasterizer = false;
        bool has_render_target_formats = false;
        bool has_depth_stencil_format = false;
        bool has_input_signature = false;

        bool alpha_to_coverage = false;
        bool independent_blend = false;
        std::array<BlendRTDigest, 8> rt_blend{};
        DepthStencilDigest depth_stencil{};
        RasterizerDigest rasterizer{};

        uint32_t render_target_count = 0;
        std::array<uint32_t, 8> render_target_formats{};
        uint32_t depth_stencil_format = 0;

        // Input-layout signature: number of elements (formats vary across patches,
        // but element count is a strong rough match for "same kind of geometry").
        uint32_t input_element_count = 0;

        // Whether the subobjects array contained vertex_shader / pixel_shader /
        // compute_shader entries. Inferred-from-presence, not the actual code.
        bool has_vertex_shader = false;
        bool has_pixel_shader = false;
        bool has_compute_shader = false;
    };

    // Walks a subobjects array and fills a PipelineStateDigest. Safe to call only
    // during the init_pipeline callback (pointers in subobjects[].data are
    // callback-scoped).
    PipelineStateDigest digest_from_subobjects(uint32_t subobject_count,
                                               const reshade::api::pipeline_subobject *subobjects);

} // namespace shadingway::pipeline
