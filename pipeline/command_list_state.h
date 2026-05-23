// shadingway/pipeline/command_list_state.h
//
// Per-command-list private data attached via ReShade's `command_list::create_private_data<T>()`
// mechanism. Holds the minimum state we need on the render thread to make
// O(1) decisions in draw/dispatch events:
//
//   - The CRC32 of the currently bound pixel and compute shaders
//   - The currently bound render-target view array + depth-stencil view
//
// Trimmed adaptation of REST's CommandListDataContainer. Deliberately
// skips REST's binding queue / techniques-to-render map - extraction
// logic lives in its own structures so the hot path stays minimal.

#pragma once

#include <array>
#include <cstdint>
#include <reshade.hpp>

namespace shadingway::pipeline
{

    // Sentinel for "no hash known for the currently bound pipeline."
    inline constexpr uint32_t kUnknownHash = 0xFFFFFFFFu;

    // Hard cap on tracked RTVs per command list. DX11 supports up to 8 MRT slots.
    inline constexpr std::size_t kMaxRenderTargets = 8;

    // Per-stage descriptor-table bindings. v0.14 replaces the v0.12-era
    // `compute_srvs[16]` field - which only tracked push_descriptors - with a
    // generic per-(stage, root_param) → descriptor_table map. Pairs with the
    // device-global pipeline::descriptor_tracking module which holds the
    // actual slot contents.
    inline constexpr std::size_t kStageCount = 6; // vertex=0 hull=1 domain=2 geometry=3 pixel=4 compute=5
    inline constexpr std::size_t kMaxRootParams = 16;

    // Full state-tracking constants.
    inline constexpr std::size_t kMaxViewports = 16;

    // UUID is unique to shadingway. ReShade indexes private data by this GUID.
    struct __declspec(uuid("4F7E5A6B-1234-5678-9ABC-DEF012345678")) CommandListState
    {
        uint32_t active_ps_hash = kUnknownHash;
        uint32_t active_cs_hash = kUnknownHash;

        // Current MRT binding (RT0..RT7). Unused slots stay { 0 }.
        std::array<reshade::api::resource_view, kMaxRenderTargets> render_targets{};
        uint32_t render_target_count = 0;
        reshade::api::resource_view depth_stencil{0};

        // bound_tables[stage_index][root_param] = the descriptor_table the game
        // has currently bound at that location. Populated by both
        // bind_descriptor_tables (the common DX11 path for CSSetShaderResources,
        // PSSetShaderResources, etc.) and push_descriptors (inline pushes).
        //
        // Extraction queries this at draw/dispatch time, then looks up the
        // specific slot via descriptor_tracker().lookup(table, binding).
        std::array<std::array<reshade::api::descriptor_table, kMaxRootParams>,
                   kStageCount>
            bound_tables{};

        // bound_layouts[stage_index] = the pipeline_layout the game associated
        // with descriptor table bindings for that shader stage. Captured at
        // bind_descriptor_tables / push_descriptors time. Required by
        // state_tracking::apply - calling cmd_list->bind_descriptor_tables
        // with pipeline_layout{0} causes ACCESS_VIOLATION inside dxgi.dll on
        // DX11 (the layout handle is dereferenced internally).
        std::array<reshade::api::pipeline_layout, kStageCount> bound_layouts{};

        // ============ Full state tracking for UI bypass ============
        reshade::api::pipeline current_pipeline{0};
        std::array<reshade::api::viewport, kMaxViewports> viewports{};
        uint32_t viewport_count = 0;
        std::array<reshade::api::rect, kMaxViewports> scissors{};
        uint32_t scissor_count = 0;
        reshade::api::primitive_topology topology = reshade::api::primitive_topology::undefined;
        uint32_t blend_constant = 0; // packed RGBA8
        uint32_t sample_mask = 0xFFFFFFFFu;
        uint32_t front_stencil_ref = 0;
        uint32_t back_stencil_ref = 0;
        float depth_bias = 0.0f;
        float depth_bias_clamp = 0.0f;
        float depth_bias_slope_scaled = 0.0f;

        // Used by extraction/ui_bypass to ensure render_effects fires at
        // most once per frame per cmd_list. Implemented as a frame-index
        // gate rather than a bool flag because FFXIV never fires the
        // `reset_command_list` event we'd need to clear the flag - the
        // frame index simply advances every present. See docs/LESSONS.md
        // ("FFXIV does not call reset_command_list per frame").
        uint64_t last_trigger_frame = 0;

        void reset()
        {
            active_ps_hash = kUnknownHash;
            active_cs_hash = kUnknownHash;
            render_targets.fill({0});
            render_target_count = 0;
            depth_stencil = {0};
            for (auto &stage : bound_tables)
                stage.fill({0});
            bound_layouts.fill({0});
            current_pipeline = {0};
            viewports.fill({});
            viewport_count = 0;
            scissors.fill({});
            scissor_count = 0;
            topology = reshade::api::primitive_topology::undefined;
            blend_constant = 0;
            sample_mask = 0xFFFFFFFFu;
            front_stencil_ref = 0;
            back_stencil_ref = 0;
            depth_bias = depth_bias_clamp = depth_bias_slope_scaled = 0.0f;
            last_trigger_frame = 0;
        }
    };

} // namespace shadingway::pipeline
