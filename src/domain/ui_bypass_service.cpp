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
    std::lock_guard lock(ring_mutex_);
    frame_dedup_keys_.clear();
    frame_dedup_frame_ = 0;
    ::shadingway::logging::info("ui_bypass: runtime released");
}

void UiBypassService::push_observation_unlocked(const Observation& obs) {
    // Per-frame dedup by (sha first-8-bytes, decision). Multiple
    // identical events within a frame collapse to one ring entry.
    if (obs.frame != frame_dedup_frame_) {
        frame_dedup_keys_.clear();
        frame_dedup_frame_ = obs.frame;
    }
    uint64_t sha_prefix8 = 0;
    for (int i = 0; i < 8; ++i)
        sha_prefix8 = (sha_prefix8 << 8) | obs.sha[i];
    const uint64_t key = (sha_prefix8 & ~0xFFull) | static_cast<uint64_t>(obs.decision);
    if (!frame_dedup_keys_.insert(key).second) return;  // duplicate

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
    if (group != ShaderGroup::UI) return;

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

        // Resolution + colour-target gate.
        const auto bb_w = ::shadingway::domain::publishing_service().backbuffer_width();
        const auto bb_h = ::shadingway::domain::publishing_service().backbuffer_height();
        const auto is_colour_target = [](uint32_t f) {
            using F = reshade::api::format;
            switch (static_cast<F>(f)) {
                case F::r8g8b8a8_typeless:
                case F::r8g8b8a8_unorm:
                case F::r8g8b8a8_unorm_srgb:
                case F::r8g8b8a8_snorm:
                case F::r8g8b8a8_uint:
                case F::r8g8b8a8_sint:
                case F::b8g8r8a8_typeless:
                case F::b8g8r8a8_unorm:
                case F::b8g8r8a8_unorm_srgb:
                case F::b8g8r8x8_typeless:
                case F::b8g8r8x8_unorm:
                case F::b8g8r8x8_unorm_srgb:
                case F::r10g10b10a2_typeless:
                case F::r10g10b10a2_unorm:
                case F::r10g10b10a2_uint:
                case F::r11g11b10_float:
                case F::r16g16b16a16_typeless:
                case F::r16g16b16a16_unorm:
                case F::r16g16b16a16_snorm:
                case F::r16g16b16a16_uint:
                case F::r16g16b16a16_sint:
                case F::r16g16b16a16_float:
                case F::r32g32b32_typeless:
                case F::r32g32b32_float:
                case F::r32g32b32_uint:
                case F::r32g32b32_sint:
                case F::r32g32b32a32_typeless:
                case F::r32g32b32a32_float:
                case F::r32g32b32a32_uint:
                case F::r32g32b32a32_sint:
                    return true;
                default:
                    return false;
            }
        };
        if (bb_w == 0 || bb_h == 0 ||
            rt_w != bb_w || rt_h != bb_h ||
            !is_colour_target(rt_format)) {
            skipped_wrong_target_.fetch_add(1, std::memory_order_relaxed);
            const uint64_t packed = (uint64_t(rt_w) << 32) | uint64_t(rt_h);
            last_skipped_wh_.store(packed, std::memory_order_release);
            last_skipped_format_.store(rt_format, std::memory_order_release);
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
        last_target_format_.store(rt_format, std::memory_order_release);
        decision = Decision::Fired;
    } while (false);

    Observation obs;
    obs.frame           = current_frame;
    obs.pipeline_handle = ps_handle;
    obs.sha             = sha;
    obs.rt_width        = rt_w;
    obs.rt_height       = rt_h;
    obs.rt_format       = rt_format;
    obs.decision        = decision;
    std::lock_guard lock(ring_mutex_);
    push_observation_unlocked(obs);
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
    s.last_target_format    = last_target_format_.load(std::memory_order_acquire);
    s.skipped_wrong_target  = skipped_wrong_target_.load(std::memory_order_acquire);
    const auto skip_wh      = last_skipped_wh_.load(std::memory_order_acquire);
    s.last_skipped_width    = static_cast<uint32_t>(skip_wh >> 32);
    s.last_skipped_height   = static_cast<uint32_t>(skip_wh & 0xFFFFFFFFu);
    s.last_skipped_format   = last_skipped_format_.load(std::memory_order_acquire);
    return s;
}

std::vector<UiBypassService::Observation>
UiBypassService::all_observations() const {
    std::vector<Observation> out;
    std::lock_guard lock(ring_mutex_);
    out.reserve(ring_count_);
    const std::size_t start = (ring_count_ < kRingCapacity) ? 0 : ring_head_;
    for (std::size_t i = 0; i < ring_count_; ++i) {
        const std::size_t idx = (start + i) % kRingCapacity;
        out.push_back(ring_[idx]);
    }
    return out;
}

UiBypassService& ui_bypass_service() {
    static UiBypassService instance;
    return instance;
}

} // namespace shadingway::domain
