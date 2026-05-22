// shadingway/pipeline/event_metrics.cpp

#include "pch.h"
#include "event_metrics.h"

#include <array>

namespace shadingway::pipeline::metrics {

namespace {

std::array<CategoryAccumulator, kCategoryCount> g_accumulators{};

} // namespace

const char* category_name(Category c) {
    switch (c) {
        case Category::InitPipeline:            return "init_pipeline";
        case Category::DestroyPipeline:         return "destroy_pipeline";
        case Category::BindPipeline:            return "bind_pipeline";
        case Category::BindRenderTargets:       return "bind_render_targets";
        case Category::BindViewports:           return "bind_viewports";
        case Category::BindScissorRects:        return "bind_scissor_rects";
        case Category::BindPipelineStates:      return "bind_pipeline_states";
        case Category::PushDescriptors:         return "push_descriptors";
        case Category::UpdateDescriptorTables:  return "update_descriptor_tables";
        case Category::CopyDescriptorTables:    return "copy_descriptor_tables";
        case Category::BindDescriptorTables:    return "bind_descriptor_tables";
        case Category::Draw:                    return "draw";
        case Category::DrawIndexed:             return "draw_indexed";
        case Category::DrawIndirect:            return "draw_or_dispatch_indirect";
        case Category::Dispatch:                return "dispatch";
        case Category::Present:                 return "reshade_present";
        case Category::UiBypassTrigger:         return "ui_bypass_trigger";
        case Category::MapBufferRegion:         return "map_buffer_region";
        case Category::UnmapBufferRegion:       return "unmap_buffer_region";
        case Category::UpdateBufferRegion:      return "update_buffer_region";
        case Category::InitCommandList:         return "init_command_list";
        case Category::DestroyCommandList:      return "destroy_command_list";
        case Category::ResetCommandList:        return "reset_command_list";
        case Category::Count:                   break;
    }
    return "unknown";
}

void note_call(Category c, uint64_t ns) {
    const auto idx = static_cast<std::size_t>(c);
    if (idx >= kCategoryCount) return;
    auto& a = g_accumulators[idx];
    a.calls.fetch_add(1, std::memory_order_relaxed);
    a.total_ns.fetch_add(ns, std::memory_order_relaxed);
}

void reset_all() {
    for (auto& a : g_accumulators) {
        a.calls.store(0, std::memory_order_relaxed);
        a.total_ns.store(0, std::memory_order_relaxed);
    }
}

CategorySnapshot snapshot(Category c) {
    const auto idx = static_cast<std::size_t>(c);
    CategorySnapshot s{};
    s.category = c;
    if (idx >= kCategoryCount) return s;
    s.calls    = g_accumulators[idx].calls.load(std::memory_order_relaxed);
    s.total_ns = g_accumulators[idx].total_ns.load(std::memory_order_relaxed);
    s.mean_ns  = s.calls > 0 ? (s.total_ns / s.calls) : 0;
    return s;
}

} // namespace shadingway::pipeline::metrics
