// shadingway/extraction/ui_bypass.cpp

#include "pch.h"
#include "ui_bypass.h"

#include "../core/logging.h"
#include "../core/rendering_steady.h"
#include "../pipeline/command_list_state.h"
#include "../pipeline/event_metrics.h"
#include "../pipeline/state_tracking.h"

namespace shadingway::extraction {

void UiBypass::on_init_device(reshade::api::device*) {}

void UiBypass::on_destroy_device(reshade::api::device*) {
    std::lock_guard lock(mutex_);
    last_error_.clear();
}

void UiBypass::on_init_effect_runtime(reshade::api::effect_runtime* rt) {
    runtime_.store(rt, std::memory_order_release);
}

void UiBypass::on_destroy_effect_runtime(reshade::api::effect_runtime* rt) {
    auto* cur = runtime_.load(std::memory_order_acquire);
    if (cur != rt) return;
    runtime_.store(nullptr, std::memory_order_release);
}

void UiBypass::set_enabled(bool on) { enabled_.store(on, std::memory_order_release); }
bool UiBypass::enabled() const     { return enabled_.load(std::memory_order_acquire); }

void UiBypass::note_draw_with_classified_group(reshade::api::command_list* cl,
                                               ffxiv::GroupId group) {
    if (!enabled_.load(std::memory_order_acquire)) return;
    if (group != ffxiv::GroupId::UI && group != ffxiv::GroupId::UI_2) return;
    if (cl == nullptr) return;
    // v0.17.0 — gate on rendering-steady. Any transient discontinuity
    // (alt-tab, Dalamud load, runtime/device swap, pipeline surge during
    // a cutscene) flips this false. We resume firing render_effects()
    // only after the render loop has been quiet for kRecoveryFramesRequired.
    // Cost: one relaxed atomic load (~2 ns). Same shape as the safe_call
    // boundary check above.
    if (!::shadingway::core::rendering_steady().is_steady()) return;
    auto* s = cl->get_private_data<pipeline::CommandListState>();
    if (s == nullptr || s->rendered_effects_this_frame) return;
    auto* rt = runtime_.load(std::memory_order_acquire);
    if (rt == nullptr) return;

    // Capture → render → restore. Time the whole sequence under a metric
    // category so its cost is visible.
    pipeline::metrics::ScopedTimer _t(pipeline::metrics::Category::UiBypassTrigger);

    auto snap = pipeline::state_tracking::capture(cl);
    rt->render_effects(cl, { 0 }, { 0 });  // {0},{0} = back buffer ReShade tracks
    pipeline::state_tracking::apply(cl, snap);

    s->rendered_effects_this_frame = true;
    triggers_total_.fetch_add(1, std::memory_order_relaxed);
    last_trigger_frame_ = frame_index_.load(std::memory_order_relaxed);
}

void UiBypass::on_present(uint64_t frame_index) {
    frame_index_.store(frame_index, std::memory_order_relaxed);
    // The per-cmd_list `rendered_effects_this_frame` flag is reset in
    // event_router::on_reset_command_list, which is the natural per-frame
    // boundary for cmd_list reuse. No per-cmd_list iteration needed here.
}

UiBypass::Snapshot UiBypass::snapshot() const {
    Snapshot s;
    std::lock_guard lock(mutex_);
    s.enabled            = enabled_.load(std::memory_order_acquire);
    s.triggers_total     = triggers_total_.load(std::memory_order_relaxed);
    s.last_trigger_frame = last_trigger_frame_;
    s.current_frame      = frame_index_.load(std::memory_order_relaxed);
    s.runtime_active     = runtime_.load(std::memory_order_acquire) != nullptr;
    s.last_error         = last_error_;
    return s;
}

UiBypass& ui_bypass() {
    static UiBypass b;
    return b;
}

} // namespace shadingway::extraction
