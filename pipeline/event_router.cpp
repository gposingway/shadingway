// shadingway/pipeline/event_router.cpp

#include "pch.h"
#include "event_router.h"

#include "../core/activity_controller.h"
#include "../core/app_info.h"
#include "../core/boot_sequencer.h"
#include "../core/effect_signals.h"
#include "../core/logging.h"
#include "../core/rendering_steady.h"
#include "../core/safe_call.h"
#include "../core/training_controller.h"
#include "../extraction/constant_extraction.h"
#include "../extraction/extraction_manager.h"
#include "../extraction/rt_census.h"
#include "../extraction/srv_census.h"
#include "../extraction/ui_bypass.h"
#include "../ffxiv/known_hashes.h"
#include "../ui/overlay.h"
#include "command_list_state.h"
#include "descriptor_tracking.h"
#include "event_log.h"
#include "event_metrics.h"
#include "frame_stats.h"
#include "hash_overrides.h"
#include "resolution_pipeline.h"
#include "shader_hash.h"
#include "shader_manager.h"
#include "shader_profile.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <format>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>

namespace shadingway::pipeline::event_router
{

    namespace
    {

        using reshade::api::command_list;
        using reshade::api::descriptor_table_update;
        using reshade::api::descriptor_type;
        using reshade::api::device;
        using reshade::api::effect_runtime;
        using reshade::api::pipeline;
        using reshade::api::pipeline_layout;
        using reshade::api::pipeline_stage;
        using reshade::api::pipeline_subobject;
        using reshade::api::pipeline_subobject_type;
        using reshade::api::resource_view;
        using reshade::api::shader_desc;
        using reshade::api::shader_stage;

        // --- Active runtime tracking (for deferred control actions) ---
        std::atomic<effect_runtime *> g_active_runtime{nullptr};
        std::atomic<bool> g_pending_reload{false};

        // --- Master kill-switch (FPS A/B testing + emergency bypass) ---
        // When false, every hot-path handler returns immediately. Default: true.
        std::atomic<bool> g_enabled{true};

        // --- First-hit tracking for event_log noise reduction ---
        std::shared_mutex g_first_hit_mutex;
        std::unordered_set<uint64_t> g_first_hit_seen;

        uint64_t first_hit_key(uint32_t hash, ffxiv::GroupId group)
        {
            return (static_cast<uint64_t>(hash) << 8) | static_cast<uint8_t>(group);
        }

        bool mark_first_hit(uint32_t hash, ffxiv::GroupId group)
        {
            const uint64_t key = first_hit_key(hash, group);
            {
                std::shared_lock<std::shared_mutex> lock(g_first_hit_mutex);
                if (g_first_hit_seen.contains(key))
                    return false;
            }
            std::unique_lock<std::shared_mutex> lock(g_first_hit_mutex);
            return g_first_hit_seen.insert(key).second;
        }

        // --- Command list lifecycle ---

        void on_init_command_list(command_list *cmd_list)
        {
            metrics::ScopedTimer _t(metrics::Category::InitCommandList);
            cmd_list->create_private_data<CommandListState>();
        }

        void on_destroy_command_list(command_list *cmd_list)
        {
            metrics::ScopedTimer _t(metrics::Category::DestroyCommandList);
            cmd_list->destroy_private_data<CommandListState>();
        }

        void on_reset_command_list(command_list *cmd_list)
        {
            metrics::ScopedTimer _t(metrics::Category::ResetCommandList);
            if (auto *state = cmd_list->get_private_data<CommandListState>())
            {
                state->reset();
            }
        }

        // --- Pipeline lifecycle ---

        void on_init_pipeline(device * /*dev*/, reshade::api::pipeline_layout /*layout*/,
                              uint32_t subobject_count, const pipeline_subobject *subobjects,
                              pipeline pipeline_handle)
        {
            metrics::ScopedTimer _t(metrics::Category::InitPipeline);
            if (!g_enabled.load(std::memory_order_acquire))
                return;
            ::shadingway::core::safe_call(::shadingway::core::modules::kEventRouter, [&]()
                                          {
    // Lazy-mode capture: only compute CRC32 + memcpy bytecode + try static
    // hash lookup synchronously on the render thread. SHA-256, DXBC parsing,
    // and signature matching happen on background stage workers, rate-limited
    // to 5 per ReShade present in Discovering mode.
    for (uint32_t i = 0; i < subobject_count; ++i) {
        const auto& sub = subobjects[i];
        const bool is_pixel   = (sub.type == pipeline_subobject_type::pixel_shader);
        const bool is_compute = (sub.type == pipeline_subobject_type::compute_shader);
        if (!is_pixel && !is_compute) continue;

        const auto* sd = static_cast<const shader_desc*>(sub.data);
        if (sd == nullptr || sd->code == nullptr || sd->code_size == 0) continue;

        const auto* code = static_cast<const uint8_t*>(sd->code);
        const uint32_t crc = compute_crc32(code, sd->code_size);

        // Always maintain the shader_manager handle→hash map. Required
        // even in Settled because bind_pipeline still has to resolve.
        if (is_compute) {
            compute_shader_manager().on_pipeline_created(pipeline_handle.handle, crc);
        } else {
            pixel_shader_manager().on_pipeline_created(pipeline_handle.handle, crc);
        }
        // Signal the boot sequencer that a new pipeline appeared (always).
        ::shadingway::core::boot_sequencer().note_pipeline_created();
        // Feed the rendering-steady surge detector. High pipeline-creation
        // rate within a 3-present window = zone transition / cutscene
        // boundary; render-effects shouldn't fire mid-transition.
        ::shadingway::core::rendering_steady().note_pipeline_created();

        const bool settled = ::shadingway::core::activity_controller().is_settled();
        if (settled) {
            // SETTLED FAST PATH. We have a stable hash set; the analysis
            // pipeline (SHA-256, DXBC parsing, signature matching, bytecode
            // capture) is shut down. Two jobs remain:
            //   1. Resolve this pipeline's hash so bind_pipeline can later
            //      classify draws - handled by shader_profiles() with a
            //      cache-only path that doesn't capture bytecode.
            //   2. Tell the activity controller whether this is a known or
            //      unknown hash, to drive the auto-demote watchdog.
            const auto result = shader_profiles().on_pipeline_created_lite(
                pipeline_handle.handle, is_compute, crc);
            if (result.resolved_by_static) {
                ::shadingway::core::activity_controller().note_new_pipeline_known();
            } else {
                ::shadingway::core::activity_controller().note_new_pipeline_unknown();
            }
            continue;
        }

        // DISCOVERING PATH. Full analysis machinery runs.
        event_log().note_pipeline_created(crc, is_compute);
        frame_stats().note_pipeline_created();

        const auto result = shader_profiles().on_pipeline_created(
            pipeline_handle.handle,
            code, sd->code_size,
            is_compute, crc,
            event_log().latest_seq());

        if (result.created) {
            resolution_controller().note_capture(result.resolved_by_static);
        }
        if (result.resolved_by_static) {
            ::shadingway::core::activity_controller().note_new_pipeline_known();
        } else {
            ::shadingway::core::activity_controller().note_new_pipeline_unknown();
        }
    } });
        }

        void on_destroy_pipeline(device * /*dev*/, pipeline pipeline_handle)
        {
            metrics::ScopedTimer _t(metrics::Category::DestroyPipeline);
            if (!g_enabled.load(std::memory_order_acquire))
                return;
            ::shadingway::core::safe_call(::shadingway::core::modules::kEventRouter, [&]()
                                          {
    const uint32_t ps_hash = pixel_shader_manager().lookup(pipeline_handle.handle);
    const uint32_t cs_hash = compute_shader_manager().lookup(pipeline_handle.handle);

    if (ps_hash != kUnknownHash) {
        event_log().note_pipeline_destroyed(ps_hash, false);
        pixel_shader_manager().on_pipeline_destroyed(pipeline_handle.handle);
        frame_stats().note_pipeline_destroyed();
    }
    if (cs_hash != kUnknownHash) {
        event_log().note_pipeline_destroyed(cs_hash, true);
        compute_shader_manager().on_pipeline_destroyed(pipeline_handle.handle);
        frame_stats().note_pipeline_destroyed();
    }
    // Profile entries are KEPT (training data) - we only drop the
    // handle→sha mapping so future binds of this handle don't increment counters.
    shader_profiles().on_pipeline_destroyed(pipeline_handle.handle); });
        }

        // --- Per-command-list state mutations ---

        void on_bind_pipeline(command_list *cmd_list, pipeline_stage stages, pipeline pipeline_handle)
        {
            metrics::ScopedTimer _t(metrics::Category::BindPipeline);
            if (!g_enabled.load(std::memory_order_acquire))
                return;
            ::shadingway::core::safe_call(::shadingway::core::modules::kEventRouter, [&]()
                                          {
    auto* state = cmd_list->get_private_data<CommandListState>();
    if (!state) return;
    // Record the pipeline handle itself so state_tracking::apply can
    // rebind it during UI bypass.
    state->current_pipeline = pipeline_handle;
    const uint64_t stage_mask = static_cast<uint64_t>(stages);
    if (stage_mask & static_cast<uint64_t>(pipeline_stage::pixel_shader)) {
        state->active_ps_hash = pixel_shader_manager().lookup(pipeline_handle.handle);
    }
    if (stage_mask & static_cast<uint64_t>(pipeline_stage::compute_shader)) {
        state->active_cs_hash = compute_shader_manager().lookup(pipeline_handle.handle);
    }
    shader_profiles().note_bind(pipeline_handle.handle); });
        }

        void on_bind_render_targets_and_depth_stencil(command_list *cmd_list, uint32_t count,
                                                      const resource_view *rtvs,
                                                      resource_view dsv)
        {
            metrics::ScopedTimer _t(metrics::Category::BindRenderTargets);
            if (!g_enabled.load(std::memory_order_acquire))
                return;
            ::shadingway::core::safe_call(::shadingway::core::modules::kEventRouter, [&]()
                                          {
    auto* state = cmd_list->get_private_data<CommandListState>();
    if (!state) return;
    const uint32_t cap = static_cast<uint32_t>(state->render_targets.size());
    const uint32_t to_copy = (count < cap) ? count : cap;
    for (uint32_t i = 0; i < to_copy; ++i) state->render_targets[i] = rtvs[i];
    for (uint32_t i = to_copy; i < cap; ++i) state->render_targets[i] = { 0 };
    state->render_target_count = to_copy;
    state->depth_stencil = dsv; });

            // bind_render_target-event bypass trigger path. Mirrors the on_draw
            // classification: if the bound pixel shader has
            // a known group, give the bypass a chance to fire on this RT-bind
            // event. UiBypass internally checks trigger_event() and short-circuits
            // when configured for the Draw path instead.
            if (auto *state2 = cmd_list->get_private_data<CommandListState>();
                state2 != nullptr && state2->active_ps_hash != kUnknownHash)
            {
                const auto group = ::shadingway::pipeline::resolve_pixel(state2->active_ps_hash);
                if (group != ffxiv::GroupId::None)
                {
                    ::shadingway::core::safe_call(::shadingway::core::modules::kUiBypass, [&]()
                                                  { extraction::ui_bypass().note_bind_rt_with_classified_group(cmd_list, group); });
                }
            }

            // RT census - off by default, only pays the resolve-and-descriptor-
            // query cost when explicitly enabled by the user via the API.
            // Isolated module - failures here disable only RT census, not the
            // upstream RTV tracking the rest of the system depends on.
            auto &census = extraction::rt_census();
            if (census.enabled())
            {
                ::shadingway::core::safe_call(::shadingway::core::modules::kRtCensus, [&]()
                                              {
            auto* device = cmd_list->get_device();
            if (device == nullptr) return;
            const uint32_t cap = static_cast<uint32_t>(kMaxRenderTargets);
            const uint32_t to_copy = (count < cap) ? count : cap;
            const uint64_t fi = frame_stats().snapshot().frame_index;
            for (uint32_t i = 0; i < to_copy; ++i) {
                if (rtvs[i].handle == 0) continue;
                const auto res = device->get_resource_from_view(rtvs[i]);
                if (res.handle == 0) continue;
                const auto desc = device->get_resource_desc(res);
                if (desc.type != reshade::api::resource_type::texture_2d) continue;
                census.note_bound(res.handle, desc.texture.format,
                                 desc.texture.width, desc.texture.height,
                                 i, fi);
            } });
            }
        }

        // --- v0.16 state-tracking event handlers ---

        void on_bind_viewports(command_list *cmd_list, uint32_t first, uint32_t count,
                               const reshade::api::viewport *vps)
        {
            metrics::ScopedTimer _t(metrics::Category::BindViewports);
            if (!g_enabled.load(std::memory_order_acquire))
                return;
            ::shadingway::core::safe_call(::shadingway::core::modules::kStateTracking, [&]()
                                          {
    auto* s = cmd_list->get_private_data<CommandListState>();
    if (!s) return;
    const uint32_t cap = static_cast<uint32_t>(s->viewports.size());
    for (uint32_t i = 0; i < count && (first + i) < cap; ++i) {
        s->viewports[first + i] = vps[i];
    }
    if (first + count > s->viewport_count) s->viewport_count = first + count;
    if (s->viewport_count > cap) s->viewport_count = cap; });
        }

        void on_bind_scissor_rects(command_list *cmd_list, uint32_t first, uint32_t count,
                                   const reshade::api::rect *rs)
        {
            metrics::ScopedTimer _t(metrics::Category::BindScissorRects);
            if (!g_enabled.load(std::memory_order_acquire))
                return;
            ::shadingway::core::safe_call(::shadingway::core::modules::kStateTracking, [&]()
                                          {
    auto* s = cmd_list->get_private_data<CommandListState>();
    if (!s) return;
    const uint32_t cap = static_cast<uint32_t>(s->scissors.size());
    for (uint32_t i = 0; i < count && (first + i) < cap; ++i) {
        s->scissors[first + i] = rs[i];
    }
    if (first + count > s->scissor_count) s->scissor_count = first + count;
    if (s->scissor_count > cap) s->scissor_count = cap; });
        }

        void on_bind_pipeline_states(command_list *cmd_list, uint32_t count,
                                     const reshade::api::dynamic_state *states,
                                     const uint32_t *values)
        {
            metrics::ScopedTimer _t(metrics::Category::BindPipelineStates);
            if (!g_enabled.load(std::memory_order_acquire))
                return;
            ::shadingway::core::safe_call(::shadingway::core::modules::kStateTracking, [&]()
                                          {
    auto* s = cmd_list->get_private_data<CommandListState>();
    if (!s) return;
    for (uint32_t i = 0; i < count; ++i) {
        switch (states[i]) {
            case reshade::api::dynamic_state::blend_constant:
                s->blend_constant = values[i]; break;
            case reshade::api::dynamic_state::sample_mask:
                s->sample_mask = values[i]; break;
            case reshade::api::dynamic_state::front_stencil_reference_value:
                s->front_stencil_ref = values[i]; break;
            case reshade::api::dynamic_state::back_stencil_reference_value:
                s->back_stencil_ref = values[i]; break;
            case reshade::api::dynamic_state::primitive_topology:
                s->topology = static_cast<reshade::api::primitive_topology>(values[i]); break;
            case reshade::api::dynamic_state::depth_bias:
                std::memcpy(&s->depth_bias, &values[i], 4); break;
            case reshade::api::dynamic_state::depth_bias_clamp:
                std::memcpy(&s->depth_bias_clamp, &values[i], 4); break;
            case reshade::api::dynamic_state::depth_bias_slope_scaled:
                std::memcpy(&s->depth_bias_slope_scaled, &values[i], 4); break;
            default: break; // states we don't restore are ignored
        }
    } });
        }

        // --- Descriptor bindings (compute + pixel SRVs) ---

        // Fires whenever the application sets shader resources / samplers / UAVs on
        // a stage. We only care about shader_resource_view updates targeting the
        // compute stage (FFXIV's MV extraction reads the SRV at compute slot 3 per
        // REST-FFXIV INI Group 0). DX11 emits one push_descriptors per
        // CSSetShaderResources call; the update has `binding=StartSlot`,
        // `count=NumViews`, and `descriptors` points to a contiguous array of
        // `resource_view` handles.
        // push_descriptors fires when the game pushes descriptors inline (rare on DX11;
        // common on DX12/Vulkan). We route through the same DescriptorTracking tier
        // the bind_descriptor_tables event uses, then record an anonymous "synthetic"
        // descriptor_table handle so extraction can find these inline pushes too.
        //
        // For the common DX11 case (CSSetShaderResources etc.), the real path is
        // bind_descriptor_tables + update_descriptor_tables - push_descriptors here
        // is the fallback for engines that bypass tables entirely.
        void on_push_descriptors(command_list *cmd_list, shader_stage stages,
                                 pipeline_layout layout, uint32_t layout_param,
                                 const descriptor_table_update &update)
        {
            metrics::ScopedTimer _t(metrics::Category::PushDescriptors);
            if (!g_enabled.load(std::memory_order_acquire))
                return;
            ::shadingway::core::safe_call(::shadingway::core::modules::kDescriptorTracking, [&]()
                                          {
    if (update.descriptors == nullptr || update.count == 0) return;
    auto* state = cmd_list->get_private_data<CommandListState>();
    if (!state) return;

    // Synthesize a stable descriptor_table handle derived from the cmd_list
    // pointer + layout_param + stage. Same (cmd_list, layout_param, stage)
    // → same synthetic handle, so descriptor_tracker can re-find it across
    // multiple push_descriptors calls within the same draw scope.
    const auto cmd_handle = reinterpret_cast<uintptr_t>(cmd_list);
    const auto stage_idx_input = descriptor_tracking::shader_stage_to_index(stages);
    if (stage_idx_input >= descriptor_tracking::kStageCount) return;
    const uint64_t synthetic =
        (cmd_handle & 0xFFFFFFFFFFFFFFULL)
        ^ (static_cast<uint64_t>(layout_param) << 48)
        ^ (static_cast<uint64_t>(stage_idx_input) << 56);

    // Feed the device-global tracker so the slot contents are visible
    // alongside table-bound contents.
    descriptor_table_update synth = update;
    synth.table.handle = synthetic;
    auto* dev = cmd_list->get_device();
    if (dev != nullptr) {
        descriptor_tracking::descriptor_tracker().on_update(dev, 1, &synth);
    }

    // Record this synthetic table as the cmd_list's binding for the
    // affected stages × root_param, AND capture the pipeline_layout so
    // state_tracking::apply can pass it back to bind_descriptor_tables.
    // Calling bind_descriptor_tables with pipeline_layout{0} on DX11
    // crashes inside dxgi.dll; see docs/LESSONS.md.
    for (std::size_t i = 0; i < descriptor_tracking::kStageCount; ++i) {
        const auto flag = descriptor_tracking::stage_index_to_flag(i);
        if ((stages & flag) != flag) continue;
        if (layout_param >= kMaxRootParams) continue;
        state->bound_tables[i][layout_param] = reshade::api::descriptor_table{ synthetic };
        if (layout.handle != 0) state->bound_layouts[i] = layout;
    }

    // Feed the constant-extraction interesting-handle filter. Any
    // resource bound at a constant-buffer descriptor is a candidate CB;
    // constant_extraction adds it to its filter set so the map/unmap
    // hot path can short-circuit on uninteresting resources. Cost ~30 ns
    // when the handle is already known.
    if (update.type == reshade::api::descriptor_type::constant_buffer) {
        const auto* ranges = static_cast<const reshade::api::buffer_range*>(update.descriptors);
        for (uint32_t k = 0; k < update.count; ++k) {
            if (ranges[k].buffer.handle == 0) continue;
            extraction::constant_extraction().note_cb_descriptor_write(
                update.binding + update.array_offset + k,
                ranges[k].buffer.handle);
        }
    } });
        }

        // update_descriptor_tables: device-level. Populates the device-global
        // descriptor heap with slot contents. The DX11 emulator emits these for
        // CSSetShaderResources / PSSetShaderResources / etc.
        bool on_update_descriptor_tables(reshade::api::device *dev, uint32_t count,
                                         const reshade::api::descriptor_table_update *updates)
        {
            metrics::ScopedTimer _t(metrics::Category::UpdateDescriptorTables);
            if (!g_enabled.load(std::memory_order_acquire))
                return false;
            ::shadingway::core::safe_call(::shadingway::core::modules::kDescriptorTracking, [&]()
                                          { descriptor_tracking::descriptor_tracker().on_update(dev, count, updates); });
            return false; // never intercept
        }

        // copy_descriptor_tables: device-level. Heap-to-heap copies.
        bool on_copy_descriptor_tables(reshade::api::device *dev, uint32_t count,
                                       const reshade::api::descriptor_table_copy *copies)
        {
            metrics::ScopedTimer _t(metrics::Category::CopyDescriptorTables);
            if (!g_enabled.load(std::memory_order_acquire))
                return false;
            ::shadingway::core::safe_call(::shadingway::core::modules::kDescriptorTracking, [&]()
                                          { descriptor_tracking::descriptor_tracker().on_copy(dev, count, copies); });
            return false;
        }

        // v0.15: buffer-map hooks. Constant-buffer writes flow through these; we
        // capture the bytes for any tracked DiscoveredConstant tuple.
        void on_map_buffer_region(reshade::api::device *dev,
                                  reshade::api::resource res,
                                  uint64_t offset, uint64_t size,
                                  reshade::api::map_access access,
                                  void **data)
        {
            metrics::ScopedTimer _t(metrics::Category::MapBufferRegion);
            if (!g_enabled.load(std::memory_order_acquire))
                return;
            ::shadingway::core::safe_call(::shadingway::core::modules::kConstantExtraction, [&]()
                                          { extraction::constant_extraction().on_map_buffer_region(dev, res, offset, size, access, data); });
        }

        void on_unmap_buffer_region(reshade::api::device *dev, reshade::api::resource res)
        {
            metrics::ScopedTimer _t(metrics::Category::UnmapBufferRegion);
            if (!g_enabled.load(std::memory_order_acquire))
                return;
            ::shadingway::core::safe_call(::shadingway::core::modules::kConstantExtraction, [&]()
                                          { extraction::constant_extraction().on_unmap_buffer_region(dev, res); });
        }

        bool on_update_buffer_region(reshade::api::device *dev, const void *data,
                                     reshade::api::resource res, uint64_t offset, uint64_t size)
        {
            metrics::ScopedTimer _t(metrics::Category::UpdateBufferRegion);
            if (!g_enabled.load(std::memory_order_acquire))
                return false;
            ::shadingway::core::safe_call(::shadingway::core::modules::kConstantExtraction, [&]()
                                          { extraction::constant_extraction().on_update_buffer_region(dev, data, res, offset, size); });
            return false; // never intercept
        }

        // bind_descriptor_tables: cmd_list-level. Records "compute stage's root_param
        // N is bound to descriptor_table T" in the cmd_list state. The common path
        // for DX11 CSSetShaderResources.
        void on_bind_descriptor_tables(reshade::api::command_list *cmd_list,
                                       reshade::api::shader_stage stages,
                                       reshade::api::pipeline_layout layout,
                                       uint32_t first, uint32_t count,
                                       const reshade::api::descriptor_table *tables)
        {
            metrics::ScopedTimer _t(metrics::Category::BindDescriptorTables);
            if (!g_enabled.load(std::memory_order_acquire))
                return;
            ::shadingway::core::safe_call(::shadingway::core::modules::kDescriptorTracking, [&]()
                                          {
    if (tables == nullptr) return;
    auto* state = cmd_list->get_private_data<CommandListState>();
    if (!state) return;

    // The stages flag may have multiple bits set - write to every selected
    // shader stage. Capture the layout so state_tracking::apply can pass it
    // back to bind_descriptor_tables (DX11 ACCESS_VIOLATION with handle=0).
    for (std::size_t stage_idx = 0; stage_idx < descriptor_tracking::kStageCount; ++stage_idx) {
        const auto flag = descriptor_tracking::stage_index_to_flag(stage_idx);
        if ((stages & flag) != flag) continue;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t slot = first + i;
            if (slot >= kMaxRootParams) break;
            state->bound_tables[stage_idx][slot] = tables[i];
        }
        if (layout.handle != 0) state->bound_layouts[stage_idx] = layout;
    } });
        }

        // --- Draw / dispatch observation ---
        //
        // These helpers do NOT wrap themselves in safe_call - they're called by
        // on_draw / on_dispatch which already wrap their full bodies. The census
        // + ui_bypass sub-modules wrap independently so failures in either don't
        // take out the core hash-resolution path.

        void check_pixel_hash_on_draw(command_list *cmd_list)
        {
            auto *state = cmd_list->get_private_data<CommandListState>();
            if (!state)
                return;
            if (state->active_ps_hash == kUnknownHash)
                return;
            const auto group = resolve_pixel(state->active_ps_hash);
            if (group != ffxiv::GroupId::None)
            {
                frame_stats().note_group_hit(group);
                resolution_controller().note_bind_resolved();
                if (mark_first_hit(state->active_ps_hash, group))
                {
                    event_log().note_group_hit(
                        state->active_ps_hash, group, false,
                        frame_stats().snapshot().frame_index);
                }
                // SRV census (opt-in): walk this cmd_list's pixel-stage descriptor
                // tables, record every SRV bound during a classified-group draw.
                // Isolated module - failure here doesn't taint the rest.
                auto &census = extraction::srv_census();
                if (census.enabled())
                {
                    ::shadingway::core::safe_call(::shadingway::core::modules::kSrvCensus, [&]()
                                                  { census.note_at_event(cmd_list->get_device(), *state,
                                                                         /*stage_index=pixel=*/4, group,
                                                                         frame_stats().snapshot().frame_index); });
                }
                // v0.16 UI bypass: if this is the first UI-group draw of the frame,
                // call runtime->render_effects() under state capture/restore.
                // Wrapped because render_effects() is the riskiest call we make.
                ::shadingway::core::safe_call(::shadingway::core::modules::kUiBypass, [&]()
                                              { extraction::ui_bypass().note_draw_with_classified_group(cmd_list, group); });
            }
            else
            {
                frame_stats().note_miss(state->active_ps_hash, false);
                resolution_controller().note_bind_unresolved();
            }
        }

        void check_compute_hash_on_dispatch(command_list *cmd_list)
        {
            auto *state = cmd_list->get_private_data<CommandListState>();
            if (!state)
                return;
            if (state->active_cs_hash == kUnknownHash)
                return;
            const auto group = resolve_compute(state->active_cs_hash);
            if (group != ffxiv::GroupId::None)
            {
                frame_stats().note_group_hit(group);
                resolution_controller().note_bind_resolved();
                if (mark_first_hit(state->active_cs_hash, group))
                {
                    event_log().note_group_hit(
                        state->active_cs_hash, group, true,
                        frame_stats().snapshot().frame_index);
                }
                auto &census = extraction::srv_census();
                if (census.enabled())
                {
                    ::shadingway::core::safe_call(::shadingway::core::modules::kSrvCensus, [&]()
                                                  { census.note_at_event(cmd_list->get_device(), *state,
                                                                         /*stage_index=compute=*/5, group,
                                                                         frame_stats().snapshot().frame_index); });
                }
            }
            else
            {
                frame_stats().note_miss(state->active_cs_hash, true);
                resolution_controller().note_bind_unresolved();
            }
        }

        bool on_draw(command_list *cmd_list, uint32_t /*vertex_count*/, uint32_t /*instance_count*/,
                     uint32_t /*first_vertex*/, uint32_t /*first_instance*/)
        {
            metrics::ScopedTimer _t(metrics::Category::Draw);
            if (!g_enabled.load(std::memory_order_acquire))
                return false;
            ::shadingway::core::safe_call(::shadingway::core::modules::kEventRouter, [&]()
                                          {
        check_pixel_hash_on_draw(cmd_list);
        ::shadingway::core::safe_call(::shadingway::core::modules::kExtractionManager, [&]() {
            extraction::extraction_manager().on_draw(cmd_list);
        });
        frame_stats().note_draw(); });
            return false;
        }

        bool on_draw_indexed(command_list *cmd_list, uint32_t /*index_count*/, uint32_t /*instance_count*/,
                             uint32_t /*first_index*/, int32_t /*vertex_offset*/,
                             uint32_t /*first_instance*/)
        {
            metrics::ScopedTimer _t(metrics::Category::DrawIndexed);
            if (!g_enabled.load(std::memory_order_acquire))
                return false;
            ::shadingway::core::safe_call(::shadingway::core::modules::kEventRouter, [&]()
                                          {
        check_pixel_hash_on_draw(cmd_list);
        ::shadingway::core::safe_call(::shadingway::core::modules::kExtractionManager, [&]() {
            extraction::extraction_manager().on_draw(cmd_list);
        });
        frame_stats().note_draw(); });
            return false;
        }

        bool on_draw_or_dispatch_indirect(command_list *cmd_list,
                                          reshade::api::indirect_command /*type*/,
                                          reshade::api::resource /*buffer*/, uint64_t /*offset*/,
                                          uint32_t /*draw_count*/, uint32_t /*stride*/)
        {
            metrics::ScopedTimer _t(metrics::Category::DrawIndirect);
            if (!g_enabled.load(std::memory_order_acquire))
                return false;
            ::shadingway::core::safe_call(::shadingway::core::modules::kEventRouter, [&]()
                                          {
        check_pixel_hash_on_draw(cmd_list);
        ::shadingway::core::safe_call(::shadingway::core::modules::kExtractionManager, [&]() {
            extraction::extraction_manager().on_draw(cmd_list);
        });
        frame_stats().note_draw(); });
            return false;
        }

        bool on_dispatch(command_list *cmd_list, uint32_t /*x*/, uint32_t /*y*/, uint32_t /*z*/)
        {
            metrics::ScopedTimer _t(metrics::Category::Dispatch);
            if (!g_enabled.load(std::memory_order_acquire))
                return false;
            ::shadingway::core::safe_call(::shadingway::core::modules::kEventRouter, [&]()
                                          {
        check_compute_hash_on_dispatch(cmd_list);
        ::shadingway::core::safe_call(::shadingway::core::modules::kExtractionManager, [&]() {
            extraction::extraction_manager().on_dispatch(cmd_list);
        });
        frame_stats().note_dispatch(); });
            return false;
        }

        // --- Frame lifecycle ---

        // reshade_present signature is `void (effect_runtime *runtime)`.
        void on_reshade_present(effect_runtime *runtime)
        {
            metrics::ScopedTimer _t(metrics::Category::Present);
            if (!g_enabled.load(std::memory_order_acquire))
                return;
            // Boot-sequencer tick: this drives FirstPresent and PipelinesStable
            // promotions. Runs unconditionally - it's a few atomic ops, can't
            // throw, and short-circuiting it would defeat the gate's purpose.
            ::shadingway::core::boot_sequencer().on_present_tick();
            // ActivityController tick: drives Discovering → Settled promotion
            // based on quiet-window counters maintained elsewhere.
            ::shadingway::core::activity_controller().on_present_tick();
            // RenderingSteady tick: measures frame-to-frame delta + advances
            // recovery counter. Long delta → steady=false; N consecutive
            // normal-tempo frames → steady=true.
            ::shadingway::core::rendering_steady().on_present_tick();

            // Each sub-section wraps independently so a failure in one (e.g.,
            // constant_extraction.on_present pushing uniform values) doesn't take
            // out the state-machine tick or break the deferred-reload servicing.
            frame_stats().note_present();
            ::shadingway::core::safe_call(::shadingway::core::modules::kResolutionPipeline, [&]()
                                          { resolution_controller().on_present(); });
            // After the resolution controller has ticked, observe its mode. Once
            // it has left Layer1Only / Settling we treat the warm-up window as
            // closed - this is the real-world signal that the game has reached a
            // steady state.
            {
                const auto m = resolution_controller().mode();
                if (m == ResolutionMode::Settled || m == ResolutionMode::Discovering)
                {
                    ::shadingway::core::boot_sequencer().note_resolution_settled();
                }
            }
            const uint64_t fi = frame_stats().snapshot().frame_index;
            ::shadingway::core::safe_call(::shadingway::core::modules::kExtractionManager, [&]()
                                          { extraction::extraction_manager().on_present(fi); });
            ::shadingway::core::safe_call(::shadingway::core::modules::kConstantExtraction, [&]()
                                          { extraction::constant_extraction().on_present(fi); });
            ::shadingway::core::safe_call(::shadingway::core::modules::kUiBypass, [&]()
                                          { extraction::ui_bypass().on_present(fi); });

            // v0.22 Phase 4 — TrainingController frame tick: drives the
            // warmup grace window, the auto-revalidation kick after
            // pending_revalidation_at_frame_, and the periodic seed-INI
            // mtime check. Cheap (a couple of atomic ops in the common
            // path); short-circuits before doing any actual work unless
            // a condition fires.
            ::shadingway::core::safe_call(::shadingway::core::modules::kConstantExtraction, [&]()
                                          { ::shadingway::core::training_controller().on_frame(); });

            // Service any deferred reload-effects request now that we're at a frame
            // boundary with a runtime in hand. NOT wrapped - failure here means
            // we lose a reload request, which we want surfaced as a hard error.
            if (g_pending_reload.exchange(false, std::memory_order_acq_rel))
            {
                if (runtime != nullptr)
                {
                    ::shadingway::logging::info("event_router: servicing reload_effects request");
                    runtime->reload_effect_next_frame(nullptr);
                }
                else
                {
                    ::shadingway::logging::warning("event_router: reload_effects requested but no active runtime");
                }
            }
        }

        // --- Runtime lifecycle (for deferred control actions) ---

        void on_init_effect_runtime(effect_runtime *runtime)
        {
            auto *prev = g_active_runtime.exchange(runtime, std::memory_order_acq_rel);
            if (prev != nullptr && prev != runtime)
            {
                // Runtime swap mid-session = a render-state discontinuity.
                ::shadingway::core::rendering_steady().note_runtime_recreated();
            }
            ::shadingway::core::boot_sequencer().note_runtime_ready();
            extraction::extraction_manager().on_init_effect_runtime(runtime);
            extraction::constant_extraction().on_init_effect_runtime(runtime);
            extraction::ui_bypass().on_init_effect_runtime(runtime);
            ::shadingway::ui::on_init_effect_runtime(runtime);
            // Publish SHADINGWAY_* preprocessor signals to .fx shaders. ui_bypass
            // init has run above, so its enabled() state reflects mode detection
            // (Standalone vs Cooperative). Seed the unified signal - true when
            // Shadingway OR REST is doing UI bypass, so shaders compensate the
            // same way in both modes.
            ::shadingway::core::effect_signals().set_preserve_ui_active(
                extraction::ui_bypass().enabled() ||
                ::shadingway::core::get_rest_info().detected);
            ::shadingway::core::effect_signals().on_init_effect_runtime(runtime);
            ::shadingway::logging::info("event_router: effect runtime initialized");
        }

        void on_destroy_effect_runtime(effect_runtime *runtime)
        {
            effect_runtime *expected = runtime;
            g_active_runtime.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
            ::shadingway::core::boot_sequencer().note_runtime_destroyed();
            extraction::extraction_manager().on_destroy_effect_runtime(runtime);
            extraction::constant_extraction().on_destroy_effect_runtime(runtime);
            extraction::ui_bypass().on_destroy_effect_runtime(runtime);
            ::shadingway::ui::on_destroy_effect_runtime(runtime);
            ::shadingway::core::effect_signals().on_destroy_effect_runtime(runtime);
            ::shadingway::logging::info("event_router: effect runtime destroyed");
        }

        // Fires after ReShade finishes reloading all effects (user clicked
        // "Reload" or our deferred-reload mechanism triggered one).
        // Clears the effect_signals "needs_reload" flag and re-publishes the
        // SHADINGWAY_* defs defensively (in case ReShade cleared them).
        void on_reshade_reloaded_effects(effect_runtime *runtime)
        {
            ::shadingway::core::effect_signals().on_effects_reloaded(runtime);
            ::shadingway::logging::info("event_router: effects reloaded; signals re-published");
        }

    } // namespace

    // --- Public API ---

    void set_enabled(bool enabled)
    {
        const bool prev = g_enabled.exchange(enabled, std::memory_order_acq_rel);
        if (prev != enabled)
        {
            ::shadingway::logging::info(std::string("event_router: master kill-switch → ") +
                                        (enabled ? "ENABLED" : "DISABLED (short-circuit)"));
        }
    }

    bool is_enabled()
    {
        return g_enabled.load(std::memory_order_acquire);
    }

    void register_events()
    {
        reshade::register_event<reshade::addon_event::init_command_list>(on_init_command_list);
        reshade::register_event<reshade::addon_event::destroy_command_list>(on_destroy_command_list);
        reshade::register_event<reshade::addon_event::reset_command_list>(on_reset_command_list);

        reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
        reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);

        reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
        reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_render_targets_and_depth_stencil);
        reshade::register_event<reshade::addon_event::bind_viewports>(on_bind_viewports);
        reshade::register_event<reshade::addon_event::bind_scissor_rects>(on_bind_scissor_rects);
        reshade::register_event<reshade::addon_event::bind_pipeline_states>(on_bind_pipeline_states);
        reshade::register_event<reshade::addon_event::push_descriptors>(on_push_descriptors);
        reshade::register_event<reshade::addon_event::update_descriptor_tables>(on_update_descriptor_tables);
        reshade::register_event<reshade::addon_event::copy_descriptor_tables>(on_copy_descriptor_tables);
        reshade::register_event<reshade::addon_event::bind_descriptor_tables>(on_bind_descriptor_tables);
        reshade::register_event<reshade::addon_event::map_buffer_region>(on_map_buffer_region);
        reshade::register_event<reshade::addon_event::unmap_buffer_region>(on_unmap_buffer_region);
        reshade::register_event<reshade::addon_event::update_buffer_region>(on_update_buffer_region);

        reshade::register_event<reshade::addon_event::draw>(on_draw);
        reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
        reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_or_dispatch_indirect);
        reshade::register_event<reshade::addon_event::dispatch>(on_dispatch);

        reshade::register_event<reshade::addon_event::reshade_present>(on_reshade_present);

        reshade::register_event<reshade::addon_event::init_effect_runtime>(on_init_effect_runtime);
        reshade::register_event<reshade::addon_event::destroy_effect_runtime>(on_destroy_effect_runtime);
        reshade::register_event<reshade::addon_event::reshade_reloaded_effects>(on_reshade_reloaded_effects);

        ::shadingway::logging::info("event_router: events registered");
    }

    void unregister_events()
    {
        reshade::unregister_event<reshade::addon_event::reshade_reloaded_effects>(on_reshade_reloaded_effects);
        reshade::unregister_event<reshade::addon_event::destroy_effect_runtime>(on_destroy_effect_runtime);
        reshade::unregister_event<reshade::addon_event::init_effect_runtime>(on_init_effect_runtime);
        reshade::unregister_event<reshade::addon_event::reshade_present>(on_reshade_present);
        reshade::unregister_event<reshade::addon_event::dispatch>(on_dispatch);
        reshade::unregister_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_or_dispatch_indirect);
        reshade::unregister_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
        reshade::unregister_event<reshade::addon_event::draw>(on_draw);
        reshade::unregister_event<reshade::addon_event::update_buffer_region>(on_update_buffer_region);
        reshade::unregister_event<reshade::addon_event::unmap_buffer_region>(on_unmap_buffer_region);
        reshade::unregister_event<reshade::addon_event::map_buffer_region>(on_map_buffer_region);
        reshade::unregister_event<reshade::addon_event::bind_descriptor_tables>(on_bind_descriptor_tables);
        reshade::unregister_event<reshade::addon_event::copy_descriptor_tables>(on_copy_descriptor_tables);
        reshade::unregister_event<reshade::addon_event::update_descriptor_tables>(on_update_descriptor_tables);
        reshade::unregister_event<reshade::addon_event::push_descriptors>(on_push_descriptors);
        reshade::unregister_event<reshade::addon_event::bind_pipeline_states>(on_bind_pipeline_states);
        reshade::unregister_event<reshade::addon_event::bind_scissor_rects>(on_bind_scissor_rects);
        reshade::unregister_event<reshade::addon_event::bind_viewports>(on_bind_viewports);
        reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_render_targets_and_depth_stencil);
        reshade::unregister_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
        reshade::unregister_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
        reshade::unregister_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
        reshade::unregister_event<reshade::addon_event::reset_command_list>(on_reset_command_list);
        reshade::unregister_event<reshade::addon_event::destroy_command_list>(on_destroy_command_list);
        reshade::unregister_event<reshade::addon_event::init_command_list>(on_init_command_list);

        ::shadingway::logging::info("event_router: events unregistered");
    }

    void request_reload_effects()
    {
        g_pending_reload.store(true, std::memory_order_release);
    }

    bool has_active_runtime()
    {
        return g_active_runtime.load(std::memory_order_acquire) != nullptr;
    }

} // namespace shadingway::pipeline::event_router
