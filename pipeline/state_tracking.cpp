// shadingway/pipeline/state_tracking.cpp

#include "pch.h"
#include "state_tracking.h"

#include <cstring>

namespace shadingway::pipeline::state_tracking
{

    StateSnapshot capture(reshade::api::command_list *cmd_list)
    {
        StateSnapshot snap;
        if (cmd_list == nullptr)
            return snap;
        auto *s = cmd_list->get_private_data<CommandListState>();
        if (s == nullptr)
            return snap;
        snap.state = *s; // value copy of the entire tracked-state struct
        return snap;
    }

    namespace
    {

        // Pack a 32-bit float into a uint32 word using bit-level memcpy (the
        // dynamic_state API uses uint32 values for everything, including floats).
        uint32_t f32_to_u32(float v)
        {
            uint32_t u = 0;
            std::memcpy(&u, &v, 4);
            return u;
        }

    } // namespace

    void apply(reshade::api::command_list *cmd_list, const StateSnapshot &snap)
    {
        if (cmd_list == nullptr)
            return;
        const auto &s = snap.state;

        // ── 1. Pipeline ────────────────────────────────────────────────
        if (s.current_pipeline.handle != 0)
        {
            cmd_list->bind_pipeline(
                reshade::api::pipeline_stage::all_graphics, s.current_pipeline);
        }

        // ── 2. Render targets + depth stencil ──────────────────────────
        if (s.render_target_count > 0 || s.depth_stencil.handle != 0)
        {
            std::array<reshade::api::resource_view, kMaxRenderTargets> rtvs{};
            for (uint32_t i = 0; i < s.render_target_count && i < rtvs.size(); ++i)
            {
                rtvs[i] = s.render_targets[i];
            }
            cmd_list->bind_render_targets_and_depth_stencil(
                s.render_target_count, rtvs.data(), s.depth_stencil);
        }

        // ── 3. Viewports ───────────────────────────────────────────────
        if (s.viewport_count > 0)
        {
            cmd_list->bind_viewports(0, s.viewport_count, s.viewports.data());
        }

        // ── 4. Scissor rects ───────────────────────────────────────────
        if (s.scissor_count > 0)
        {
            cmd_list->bind_scissor_rects(0, s.scissor_count, s.scissors.data());
        }

        // ── 5. Descriptor tables per stage ─────────────────────────────
        // INTENTIONALLY SKIPPED in v0.17.3.
        //
        // Field-validated finding: this loop was the source of every UI Bypass
        // ACCESS_VIOLATION since v0.16.1. The `bound_tables[stage][rp]` entries
        // we'd be binding back are SYNTHETIC table handles synthesized in
        // event_router::on_push_descriptors as
        //   `(cmd_list_addr) ^ (layout_param << 48) ^ (stage_idx << 56)`
        // - not real DX11 descriptor_table pointers. DX11's ReShade emulator
        // dereferences the handle internally as an ID3D11* object → SEH.
        //
        // Why skipping is safe for FFXIV's DX11 path: the game calls
        // CSSetShaderResources / PSSetShaderResources before EVERY draw that
        // uses different descriptors, which fires push_descriptors at our
        // event hooks. The next game-side draw will rebind whatever descriptors
        // it needs naturally. ReShade's render_effects also touches its own
        // descriptors via its internal command list machinery, not by stomping
        // ours.
        //
        // If a draw happens BETWEEN our render_effects and the game's next
        // CSSetShaderResources that depends on its previous descriptors, those
        // descriptors are still in DX11's slots from before render_effects
        // (the DX11 emulation layer doesn't unbind them). The game's draws
        // are unaffected.
        //
        // The right long-term fix per docs/PHILOSOPHY.md is to capture each
        // push_descriptors call's actual data and replay via push_descriptors
        // (REST's pattern, principle #3 from the UI Bypass harvest). For now,
        // skipping is the cheap correctness fix.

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
