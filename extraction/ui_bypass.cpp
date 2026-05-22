// shadingway/extraction/ui_bypass.cpp

#include "pch.h"
#include "ui_bypass.h"

#include "../core/logging.h"
#include "../core/rendering_steady.h"
#include "../core/safe_call.h"
#include "../pipeline/command_list_state.h"
#include "../pipeline/event_metrics.h"
#include "../pipeline/state_tracking.h"

namespace shadingway::extraction {

const char* bypass_trigger_event_name(BypassTriggerEvent e) noexcept {
    switch (e) {
        case BypassTriggerEvent::Draw:             return "draw";
        case BypassTriggerEvent::BindRenderTarget: return "bind_render_target";
    }
    return "?";
}
const char* bypass_target_name(BypassTarget t) noexcept {
    switch (t) {
        case BypassTarget::BackBuffer:      return "back_buffer";
        case BypassTarget::CurrentRtvSlot0: return "current_rtv_slot_0";
    }
    return "?";
}
BypassTriggerEvent parse_bypass_trigger_event(std::string_view s) noexcept {
    if (s == "bind_render_target" || s == "bind-render-target") return BypassTriggerEvent::BindRenderTarget;
    return BypassTriggerEvent::Draw;
}
BypassTarget parse_bypass_target(std::string_view s) noexcept {
    if (s == "current_rtv_slot_0" || s == "current_rtv0" || s == "rtv0") return BypassTarget::CurrentRtvSlot0;
    return BypassTarget::BackBuffer;
}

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
    if (trigger_event() != BypassTriggerEvent::Draw) return;
    if (!group_triggers(group)) return;
    run_trigger(cl);
}

void UiBypass::note_bind_rt_with_classified_group(reshade::api::command_list* cl,
                                                  ffxiv::GroupId group) {
    if (trigger_event() != BypassTriggerEvent::BindRenderTarget) return;
    if (!group_triggers(group)) return;
    run_trigger(cl);
}

void UiBypass::run_trigger(reshade::api::command_list* cl) {
    if (!enabled_.load(std::memory_order_acquire)) return;
    if (cl == nullptr) return;
    // Gate on rendering-steady (v0.17.0). Any transient discontinuity
    // flips false; we resume firing only after kRecoveryFramesRequired.
    if (!::shadingway::core::rendering_steady().is_steady()) return;
    auto* s = cl->get_private_data<pipeline::CommandListState>();
    if (s == nullptr) return;
    // Frame-index gate (v0.17.2) — at most one trigger per frame per cmd_list.
    const auto cur_frame_idx = frame_index_.load(std::memory_order_relaxed);
    if (s->last_trigger_frame == cur_frame_idx && cur_frame_idx != 0) return;
    auto* rt = runtime_.load(std::memory_order_acquire);
    if (rt == nullptr) return;

    pipeline::metrics::ScopedTimer _t(pipeline::metrics::Category::UiBypassTrigger);

    // Resolve the destination RTV based on configured target mode.
    // BackBuffer: pass {0}, {0} — ReShade picks its tracked back buffer.
    // CurrentRtvSlot0: pass the cmd_list's bound RTV slot 0 (REST pattern)
    //   — render_effects lands on the same RT the matched shader is
    //   currently writing to, which is where the game expects the final
    //   image to materialise.
    reshade::api::resource_view dst_rtv{ 0 };
    reshade::api::resource_view dst_rtv_srgb{ 0 };
    if (target() == BypassTarget::CurrentRtvSlot0) {
        if (s->render_target_count > 0 &&
            s->render_targets[0].handle != 0) {
            dst_rtv      = s->render_targets[0];
            dst_rtv_srgb = s->render_targets[0]; // same view; ReShade tolerates
        }
        // If no RT bound, fall through with {0}, {0} (back buffer).
    }

    // v0.17.1 — per-phase SEH attribution.
    pipeline::state_tracking::StateSnapshot snap;
    bool capture_ok = ::shadingway::core::safe_call(
        ::shadingway::core::modules::kStateTracking, [&]() {
            snap = pipeline::state_tracking::capture(cl);
        });
    if (!capture_ok) return;

    bool render_ok = ::shadingway::core::safe_call(
        ::shadingway::core::modules::kUiBypass, [&]() {
            rt->render_effects(cl, dst_rtv, dst_rtv_srgb);
        });
    if (!render_ok) {
        ::shadingway::core::safe_call(
            ::shadingway::core::modules::kStateTracking, [&]() {
                pipeline::state_tracking::apply(cl, snap);
            });
        return;
    }

    bool apply_ok = ::shadingway::core::safe_call(
        ::shadingway::core::modules::kStateTracking, [&]() {
            pipeline::state_tracking::apply(cl, snap);
        });
    (void)apply_ok;

    s->last_trigger_frame = cur_frame_idx;
    triggers_total_.fetch_add(1, std::memory_order_relaxed);
    last_trigger_frame_ = cur_frame_idx;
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
    s.trigger_groups_mask = trigger_groups_mask_.load(std::memory_order_acquire);
    s.trigger_event       = static_cast<BypassTriggerEvent>(
        trigger_event_.load(std::memory_order_acquire));
    s.target              = static_cast<BypassTarget>(
        target_.load(std::memory_order_acquire));
    return s;
}

UiBypass& ui_bypass() {
    static UiBypass b;
    return b;
}

} // namespace shadingway::extraction
