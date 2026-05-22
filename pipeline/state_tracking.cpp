// shadingway/pipeline/state_tracking.cpp

#include "pch.h"
#include "state_tracking.h"

#include "descriptor_tracking.h"

#include <cstring>

namespace shadingway::pipeline::state_tracking {

StateSnapshot capture(reshade::api::command_list* cmd_list) {
    StateSnapshot snap;
    if (cmd_list == nullptr) return snap;
    auto* s = cmd_list->get_private_data<CommandListState>();
    if (s == nullptr) return snap;
    snap.state = *s;  // value copy of the entire tracked-state struct
    return snap;
}

namespace {

// Pack a 32-bit float into a uint32 word using bit-level memcpy (the
// dynamic_state API uses uint32 values for everything, including floats).
uint32_t f32_to_u32(float v) {
    uint32_t u = 0;
    std::memcpy(&u, &v, 4);
    return u;
}

} // namespace

void apply(reshade::api::command_list* cmd_list, const StateSnapshot& snap) {
    if (cmd_list == nullptr) return;
    const auto& s = snap.state;

    // ── 1. Pipeline ────────────────────────────────────────────────
    if (s.current_pipeline.handle != 0) {
        cmd_list->bind_pipeline(
            reshade::api::pipeline_stage::all_graphics, s.current_pipeline);
    }

    // ── 2. Render targets + depth stencil ──────────────────────────
    if (s.render_target_count > 0 || s.depth_stencil.handle != 0) {
        std::array<reshade::api::resource_view, kMaxRenderTargets> rtvs{};
        for (uint32_t i = 0; i < s.render_target_count && i < rtvs.size(); ++i) {
            rtvs[i] = s.render_targets[i];
        }
        cmd_list->bind_render_targets_and_depth_stencil(
            s.render_target_count, rtvs.data(), s.depth_stencil);
    }

    // ── 3. Viewports ───────────────────────────────────────────────
    if (s.viewport_count > 0) {
        cmd_list->bind_viewports(0, s.viewport_count, s.viewports.data());
    }

    // ── 4. Scissor rects ───────────────────────────────────────────
    if (s.scissor_count > 0) {
        cmd_list->bind_scissor_rects(0, s.scissor_count, s.scissors.data());
    }

    // ── 5. Descriptor tables per stage ─────────────────────────────
    // For each stage with a captured layout, walk the root-parameter slots
    // and re-bind any non-null descriptor_table. The layout MUST NOT be
    // {0} — DX11's emulation dereferences the layout handle internally
    // and crashes with ACCESS_VIOLATION otherwise (v0.16.1 → v0.16.2 fix).
    // If we never captured a layout for a stage (no bind_descriptor_tables
    // or push_descriptors fired for it), we skip — the apply is best-effort.
    for (std::size_t stage_idx = 0; stage_idx < descriptor_tracking::kStageCount; ++stage_idx) {
        const auto stage_flag = descriptor_tracking::stage_index_to_flag(stage_idx);
        const auto layout     = s.bound_layouts[stage_idx];
        if (layout.handle == 0) continue;  // never observed a layout for this stage — skip restore
        for (std::size_t root = 0; root < s.bound_tables[stage_idx].size(); ++root) {
            const auto& tbl = s.bound_tables[stage_idx][root];
            if (tbl.handle == 0) continue;
            cmd_list->bind_descriptor_tables(stage_flag, layout,
                                            static_cast<uint32_t>(root), 1, &tbl);
        }
    }

    // ── 6. Dynamic state ───────────────────────────────────────────
    {
        constexpr std::size_t kDynamicStateCount = 8;
        reshade::api::dynamic_state states[kDynamicStateCount] = {
            reshade::api::dynamic_state::blend_constant,
            reshade::api::dynamic_state::sample_mask,
            reshade::api::dynamic_state::front_stencil_reference_value,
            reshade::api::dynamic_state::back_stencil_reference_value,
            reshade::api::dynamic_state::depth_bias,
            reshade::api::dynamic_state::depth_bias_clamp,
            reshade::api::dynamic_state::depth_bias_slope_scaled,
            reshade::api::dynamic_state::primitive_topology,
        };
        uint32_t values[kDynamicStateCount] = {
            s.blend_constant,
            s.sample_mask,
            s.front_stencil_ref,
            s.back_stencil_ref,
            f32_to_u32(s.depth_bias),
            f32_to_u32(s.depth_bias_clamp),
            f32_to_u32(s.depth_bias_slope_scaled),
            static_cast<uint32_t>(s.topology),
        };
        cmd_list->bind_pipeline_states(kDynamicStateCount, states, values);
    }
}

} // namespace shadingway::pipeline::state_tracking
