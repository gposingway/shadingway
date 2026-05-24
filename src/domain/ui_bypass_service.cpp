// shadingway/src/domain/ui_bypass_service.cpp

#include "pch.h"

#include "ui_bypass_service.h"

#include "../infra/logging.h"
#include "publishing_service.h"

#include <algorithm>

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
    std::lock_guard lock(ring_mutex_);
    working_digest_       = FrameDigest{};
    working_digest_valid_ = false;
    ::shadingway::logging::info("ui_bypass: runtime released");
}

void UiBypassService::flush_digest_unlocked() {
    if (!working_digest_valid_) return;
    ring_[ring_head_] = working_digest_;
    ring_head_ = (ring_head_ + 1) % kRingCapacity;
    if (ring_count_ < kRingCapacity) ++ring_count_;
    working_digest_       = FrameDigest{};
    working_digest_valid_ = false;
}

void UiBypassService::trigger_pre_draw(reshade::api::command_list* cmd_list,
                                       ShaderGroup group,
                                       uint64_t ps_handle,
                                       const ::shadingway::pipeline::Sha256Digest& sha,
                                       const reshade::api::resource_view* render_targets,
                                       uint32_t render_target_count,
                                       uint64_t current_frame) {
    if (group != ShaderGroup::UI) return;

    // Pre-compute decision + target geometry. We'll merge into the
    // per-frame digest at the end.
    Decision decision  = Decision::SkippedDisabled;
    uint32_t rt_w      = 0;
    uint32_t rt_h      = 0;
    uint32_t rt_format = 0;

    auto* rt = runtime_.load(std::memory_order_acquire);
    const bool service_ready = enabled_.load(std::memory_order_acquire) &&
                               rt != nullptr && cmd_list != nullptr;

    do {
        if (!service_ready) { decision = Decision::SkippedDisabled; break; }
        if (render_target_count == 0 || render_targets[0].handle == 0) {
            decision = Decision::SkippedNoTarget; break;
        }

        const auto target = render_targets[0];
        auto* dev = cmd_list->get_device();
        if (dev == nullptr) { decision = Decision::SkippedNoTarget; break; }
        const auto src_res = dev->get_resource_from_view(target);
        if (src_res.handle == 0) { decision = Decision::SkippedNoTarget; break; }
        const auto src_desc = dev->get_resource_desc(src_res);
        if (src_desc.type != reshade::api::resource_type::texture_2d) {
            decision = Decision::SkippedNoTarget; break;
        }
        rt_w      = src_desc.texture.width;
        rt_h      = src_desc.texture.height;
        rt_format = static_cast<uint32_t>(src_desc.texture.format);

        // Resolution + format gate. Require the bound RT to match the
        // swap-chain back buffer EXACTLY — dimensions AND format. A
        // backbuffer-sized intermediate at the wrong format (e.g.
        // R8_UNORM mask, observed in Gridania pre-v0.30.24) still
        // looks like a "UI" draw to our Layer-2 signature but is the
        // wrong target for render_effects.
        const auto bb_w   = ::shadingway::domain::publishing_service().backbuffer_width();
        const auto bb_h   = ::shadingway::domain::publishing_service().backbuffer_height();
        const auto bb_fmt = ::shadingway::domain::publishing_service().backbuffer_format();
        const uint32_t bb_fmt_v = static_cast<uint32_t>(bb_fmt);
        if (bb_w == 0 || bb_h == 0 || bb_fmt_v == 0 ||
            rt_w != bb_w || rt_h != bb_h || rt_format != bb_fmt_v) {
            skipped_wrong_target_.fetch_add(1, std::memory_order_relaxed);
            const uint64_t packed = (uint64_t(rt_w) << 32) | uint64_t(rt_h);
            last_skipped_wh_.store(packed, std::memory_order_release);
            decision = Decision::SkippedWrongTarget;
            break;
        }

        // Once per frame.
        uint64_t last = last_trigger_frame_.load(std::memory_order_acquire);
        if (last >= current_frame) {
            decision = Decision::SkippedAlreadyFired; break;
        }
        if (!last_trigger_frame_.compare_exchange_strong(
                last, current_frame,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            decision = Decision::SkippedAlreadyFired; break;
        }

        rt->render_effects(cmd_list, target, target);
        triggers_total_.fetch_add(1, std::memory_order_relaxed);
        const uint64_t packed = (uint64_t(rt_w) << 32) | uint64_t(rt_h);
        last_target_wh_.store(packed, std::memory_order_release);
        decision = Decision::Fired;
    } while (false);

    // Update the per-frame digest under the ring mutex. Render thread
    // only path so the mutex is uncontested in steady state.
    {
        std::lock_guard lock(ring_mutex_);
        if (!working_digest_valid_ || working_digest_.frame != current_frame) {
            // Frame boundary — flush previous frame's accumulator into
            // the ring and start a new one whose FIRST observation is
            // the one we just made.
            flush_digest_unlocked();
            working_digest_.frame                 = current_frame;
            working_digest_.first_pipeline_handle = ps_handle;
            working_digest_.first_sha             = sha;
            working_digest_.first_rt_width        = rt_w;
            working_digest_.first_rt_height       = rt_h;
            working_digest_.first_rt_format       = rt_format;
            working_digest_.first_decision        = decision;
            working_digest_valid_                 = true;
        }
        // Always tally.
        ++working_digest_.total;
        switch (decision) {
            case Decision::Fired:               ++working_digest_.fired; break;
            case Decision::SkippedWrongTarget:  ++working_digest_.wrong_target; break;
            case Decision::SkippedAlreadyFired: ++working_digest_.already_fired; break;
            case Decision::SkippedNoTarget:     ++working_digest_.no_target; break;
            case Decision::SkippedDisabled:     ++working_digest_.disabled; break;
        }
    }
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

std::vector<UiBypassService::FrameDigest>
UiBypassService::query_digests(const DigestQuery& q) const {
    std::vector<FrameDigest> all;
    {
        std::lock_guard lock(ring_mutex_);
        all.reserve(ring_count_ + 1);
        // Walk oldest → newest from the ring.
        const std::size_t start = (ring_count_ < kRingCapacity) ? 0 : ring_head_;
        for (std::size_t i = 0; i < ring_count_; ++i) {
            const std::size_t idx = (start + i) % kRingCapacity;
            all.push_back(ring_[idx]);
        }
        // Include the in-flight working digest too — useful when the
        // user is debugging the current frame.
        if (working_digest_valid_) all.push_back(working_digest_);
    }

    // Filter and reverse to most-recent-first.
    std::vector<FrameDigest> out;
    out.reserve(all.size());
    for (auto it = all.rbegin(); it != all.rend(); ++it) {
        const auto& d = *it;
        if (d.frame < q.since_frame) continue;
        if (d.frame > q.until_frame) continue;
        if (q.format_filter != 0 && d.first_rt_format != q.format_filter) continue;
        if (!q.first_decision_in.empty()) {
            if (std::find(q.first_decision_in.begin(), q.first_decision_in.end(),
                          d.first_decision) == q.first_decision_in.end()) continue;
        }
        out.push_back(d);
        if (out.size() >= q.limit) break;
    }
    return out;
}

UiBypassService& ui_bypass_service() {
    static UiBypassService instance;
    return instance;
}

} // namespace shadingway::domain
