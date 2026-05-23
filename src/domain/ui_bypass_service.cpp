// shadingway/src/domain/ui_bypass_service.cpp

#include "pch.h"

#include "ui_bypass_service.h"

#include "../infra/logging.h"
#include "publishing_service.h"

namespace shadingway::domain {

const char* UiBypassService::decision_name(Decision d) {
    switch (d) {
        case Decision::Fired:               return "fired";
        case Decision::SkippedWrongTarget:  return "skipped_wrong_target";
        case Decision::SkippedAlreadyFired: return "skipped_already_fired";
        case Decision::SkippedNoTarget:     return "skipped_no_target";
        case Decision::SkippedDisabled:     return "skipped_disabled";
    }
    return "unknown";
}

void UiBypassService::on_init_runtime(reshade::api::effect_runtime* rt) {
    runtime_.store(rt, std::memory_order_release);
    ::shadingway::logging::info("ui_bypass: runtime attached");
}

void UiBypassService::on_destroy_runtime(reshade::api::effect_runtime* /*rt*/) {
    runtime_.store(nullptr, std::memory_order_release);
    last_trigger_frame_.store(0, std::memory_order_release);
    ::shadingway::logging::info("ui_bypass: runtime released");
}

void UiBypassService::push_observation(const Observation& obs) {
    // SkippedAlreadyFired is noise — every UI draw AFTER the first
    // each frame gets it. With ~256 UI-classified draws per frame in
    // FFXIV the ring would fill up inside a single frame and we'd
    // never see cross-frame patterns. The interesting decisions are:
    // Fired (what target did we latch to?), SkippedWrongTarget
    // (which offscreen UIs are we rejecting?), SkippedNoTarget /
    // SkippedDisabled (edge cases).
    if (obs.decision == Decision::SkippedAlreadyFired) return;
    std::lock_guard lock(ring_mutex_);
    ring_[ring_head_] = obs;
    ring_head_ = (ring_head_ + 1) % kRingCapacity;
    if (ring_count_ < kRingCapacity) ++ring_count_;
}

void UiBypassService::trigger_pre_draw(reshade::api::command_list* cmd_list,
                                       ShaderGroup group,
                                       uint64_t ps_handle,
                                       const ::shadingway::pipeline::Sha256Digest& sha,
                                       const reshade::api::resource_view* render_targets,
                                       uint32_t render_target_count,
                                       uint64_t current_frame) {
    // We're called only for ShaderGroup::UI draws from reshade_bridge;
    // the group check has already happened there. Keep it as an
    // assertion-equivalent for safety.
    if (group != ShaderGroup::UI) return;

    // Observation entry — we'll fill in decision below and push at end.
    Observation obs;
    obs.frame           = current_frame;
    obs.pipeline_handle = ps_handle;
    obs.sha             = sha;

    // Quick out: service or runtime not ready.
    auto* rt = runtime_.load(std::memory_order_acquire);
    if (!enabled_.load(std::memory_order_acquire) || rt == nullptr ||
        cmd_list == nullptr) {
        obs.decision = Decision::SkippedDisabled;
        push_observation(obs);
        return;
    }
    if (render_target_count == 0 || render_targets[0].handle == 0) {
        obs.decision = Decision::SkippedNoTarget;
        push_observation(obs);
        return;
    }

    const auto target = render_targets[0];

    // Resolve target dimensions via the cmd_list's device.
    auto* dev = cmd_list->get_device();
    if (dev == nullptr) {
        obs.decision = Decision::SkippedNoTarget;
        push_observation(obs);
        return;
    }
    const auto src_res = dev->get_resource_from_view(target);
    if (src_res.handle == 0) {
        obs.decision = Decision::SkippedNoTarget;
        push_observation(obs);
        return;
    }
    const auto src_desc = dev->get_resource_desc(src_res);
    if (src_desc.type != reshade::api::resource_type::texture_2d) {
        obs.decision = Decision::SkippedNoTarget;
        push_observation(obs);
        return;
    }
    obs.rt_width  = src_desc.texture.width;
    obs.rt_height = src_desc.texture.height;
    obs.rt_format = static_cast<uint32_t>(src_desc.texture.format);

    // Resolution gate: only fire when RT 0 is at backbuffer res.
    // Prevents render_effects from latching to a small offscreen UI
    // element (name plates, icons, cursor pre-render) — the "DoF
    // doesn't work in some scenes" bug.
    const auto bb_w = ::shadingway::domain::publishing_service().backbuffer_width();
    const auto bb_h = ::shadingway::domain::publishing_service().backbuffer_height();
    if (bb_w == 0 || bb_h == 0 ||
        obs.rt_width != bb_w || obs.rt_height != bb_h) {
        skipped_wrong_target_.fetch_add(1, std::memory_order_relaxed);
        const uint64_t packed = (uint64_t(obs.rt_width) << 32) | uint64_t(obs.rt_height);
        last_skipped_wh_.store(packed, std::memory_order_release);
        obs.decision = Decision::SkippedWrongTarget;
        push_observation(obs);
        return;
    }

    // Once per frame.
    uint64_t last = last_trigger_frame_.load(std::memory_order_acquire);
    if (last >= current_frame) {
        obs.decision = Decision::SkippedAlreadyFired;
        push_observation(obs);
        return;
    }
    if (!last_trigger_frame_.compare_exchange_strong(
            last, current_frame,
            std::memory_order_acq_rel, std::memory_order_acquire)) {
        obs.decision = Decision::SkippedAlreadyFired;
        push_observation(obs);
        return;
    }

    // Target the UI shader's own RT slot 0. ReShade's effects process
    // the pre-UI image; the UI then draws on top, untouched.
    rt->render_effects(cmd_list, target, target);
    triggers_total_.fetch_add(1, std::memory_order_relaxed);
    const uint64_t packed = (uint64_t(obs.rt_width) << 32) | uint64_t(obs.rt_height);
    last_target_wh_.store(packed, std::memory_order_release);
    obs.decision = Decision::Fired;
    push_observation(obs);
}

UiBypassService::Stats UiBypassService::stats() const {
    Stats s;
    s.enabled               = enabled_.load(std::memory_order_acquire);
    s.runtime_attached      = runtime_.load(std::memory_order_acquire) != nullptr;
    s.triggers_total        = triggers_total_.load(std::memory_order_acquire);
    s.last_trigger_frame    = last_trigger_frame_.load(std::memory_order_acquire);
    const auto last_wh      = last_target_wh_.load(std::memory_order_acquire);
    s.last_target_width     = static_cast<uint32_t>(last_wh >> 32);
    s.last_target_height    = static_cast<uint32_t>(last_wh & 0xFFFFFFFFu);
    s.skipped_wrong_target  = skipped_wrong_target_.load(std::memory_order_acquire);
    const auto skip_wh      = last_skipped_wh_.load(std::memory_order_acquire);
    s.last_skipped_width    = static_cast<uint32_t>(skip_wh >> 32);
    s.last_skipped_height   = static_cast<uint32_t>(skip_wh & 0xFFFFFFFFu);
    return s;
}

std::vector<UiBypassService::Observation>
UiBypassService::recent_observations(std::size_t limit) const {
    std::vector<Observation> out;
    std::lock_guard lock(ring_mutex_);
    const std::size_t n = (limit == 0 || limit > ring_count_) ? ring_count_ : limit;
    out.reserve(n);
    // Walk backwards from ring_head_ (most recent first).
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t idx =
            (ring_head_ + kRingCapacity - 1 - i) % kRingCapacity;
        out.push_back(ring_[idx]);
    }
    return out;
}

UiBypassService& ui_bypass_service() {
    static UiBypassService instance;
    return instance;
}

} // namespace shadingway::domain
