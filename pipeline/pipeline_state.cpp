// shadingway/pipeline/pipeline_state.cpp

#include "pch.h"
#include "pipeline_state.h"

namespace shadingway::pipeline
{

    namespace
    {

        using reshade::api::pipeline_subobject;
        using reshade::api::pipeline_subobject_type;

        void capture_blend(PipelineStateDigest &d, const pipeline_subobject &sub)
        {
            const auto *desc = static_cast<const reshade::api::blend_desc *>(sub.data);
            if (desc == nullptr)
                return;
            d.has_blend = true;
            d.alpha_to_coverage = desc->alpha_to_coverage_enable;
            d.independent_blend = desc->logic_op_enable[0]; // approximate flag - reshade exposes per-RT logic ops
            for (std::size_t i = 0; i < d.rt_blend.size(); ++i)
            {
                auto &rt = d.rt_blend[i];
                rt.blend_enable = desc->blend_enable[i];
                rt.logic_op_enable = desc->logic_op_enable[i];
                rt.source_color_blend_factor = static_cast<uint8_t>(desc->source_color_blend_factor[i]);
                rt.dest_color_blend_factor = static_cast<uint8_t>(desc->dest_color_blend_factor[i]);
                rt.color_blend_op = static_cast<uint8_t>(desc->color_blend_op[i]);
                rt.source_alpha_blend_factor = static_cast<uint8_t>(desc->source_alpha_blend_factor[i]);
                rt.dest_alpha_blend_factor = static_cast<uint8_t>(desc->dest_alpha_blend_factor[i]);
                rt.alpha_blend_op = static_cast<uint8_t>(desc->alpha_blend_op[i]);
                rt.render_target_write_mask = desc->render_target_write_mask[i];
            }
        }

        void capture_depth_stencil(PipelineStateDigest &d, const pipeline_subobject &sub)
        {
            const auto *desc = static_cast<const reshade::api::depth_stencil_desc *>(sub.data);
            if (desc == nullptr)
                return;
            d.has_depth_stencil = true;
            d.depth_stencil.depth_enable = desc->depth_enable;
            d.depth_stencil.depth_write_mask_enable = desc->depth_write_mask;
            d.depth_stencil.depth_func = static_cast<uint8_t>(desc->depth_func);
            d.depth_stencil.stencil_enable = desc->stencil_enable;
            d.depth_stencil.front_stencil_func = static_cast<uint8_t>(desc->front_stencil_func);
            d.depth_stencil.back_stencil_func = static_cast<uint8_t>(desc->back_stencil_func);
            d.depth_stencil.front_stencil_read_mask = desc->front_stencil_read_mask;
            d.depth_stencil.front_stencil_write_mask = desc->front_stencil_write_mask;
        }

        void capture_rasterizer(PipelineStateDigest &d, const pipeline_subobject &sub)
        {
            const auto *desc = static_cast<const reshade::api::rasterizer_desc *>(sub.data);
            if (desc == nullptr)
                return;
            d.has_rasterizer = true;
            d.rasterizer.fill_mode = static_cast<uint8_t>(desc->fill_mode);
            d.rasterizer.cull_mode = static_cast<uint8_t>(desc->cull_mode);
            d.rasterizer.front_counter_clockwise = desc->front_counter_clockwise;
            d.rasterizer.depth_clip_enable = desc->depth_clip_enable;
            d.rasterizer.scissor_enable = desc->scissor_enable;
            d.rasterizer.multisample_enable = desc->multisample_enable;
            d.rasterizer.antialiased_line_enable = desc->antialiased_line_enable;
        }

        void capture_rt_formats(PipelineStateDigest &d, const pipeline_subobject &sub)
        {
            const auto *formats = static_cast<const reshade::api::format *>(sub.data);
            if (formats == nullptr)
                return;
            d.has_render_target_formats = true;
            d.render_target_count = sub.count;
            const uint32_t cap = static_cast<uint32_t>(d.render_target_formats.size());
            const uint32_t to_copy = (sub.count < cap) ? sub.count : cap;
            for (uint32_t i = 0; i < to_copy; ++i)
            {
                d.render_target_formats[i] = static_cast<uint32_t>(formats[i]);
            }
        }

        void capture_ds_format(PipelineStateDigest &d, const pipeline_subobject &sub)
        {
            const auto *fmt = static_cast<const reshade::api::format *>(sub.data);
            if (fmt == nullptr)
                return;
            d.has_depth_stencil_format = true;
            d.depth_stencil_format = static_cast<uint32_t>(*fmt);
        }

        void capture_input_layout(PipelineStateDigest &d, const pipeline_subobject &sub)
        {
            d.has_input_signature = true;
            d.input_element_count = sub.count;
            // We deliberately do NOT copy the element array - semantic names live in
            // pointer fields that are callback-scoped. Element count alone is a useful
            // rough fingerprint; we can deepen later if needed.
        }

    } // namespace

    PipelineStateDigest digest_from_subobjects(uint32_t subobject_count,
                                               const reshade::api::pipeline_subobject *subobjects)
    {
        PipelineStateDigest d;
        for (uint32_t i = 0; i < subobject_count; ++i)
        {
            const auto &sub = subobjects[i];
            switch (sub.type)
            {
            case pipeline_subobject_type::vertex_shader:
                d.has_vertex_shader = true;
                break;
            case pipeline_subobject_type::pixel_shader:
                d.has_pixel_shader = true;
                break;
            case pipeline_subobject_type::compute_shader:
                d.has_compute_shader = true;
                break;
            case pipeline_subobject_type::blend_state:
                capture_blend(d, sub);
                break;
            case pipeline_subobject_type::depth_stencil_state:
                capture_depth_stencil(d, sub);
                break;
            case pipeline_subobject_type::rasterizer_state:
                capture_rasterizer(d, sub);
                break;
            case pipeline_subobject_type::render_target_formats:
                capture_rt_formats(d, sub);
                break;
            case pipeline_subobject_type::depth_stencil_format:
                capture_ds_format(d, sub);
                break;
            case pipeline_subobject_type::input_layout:
                capture_input_layout(d, sub);
                break;
            default:
                break;
            }
        }
        return d;
    }

} // namespace shadingway::pipeline
