// shadingway/src/domain/ui_bypass_service.cpp

#include "pch.h"

#include "ui_bypass_service.h"

#include "../infra/logging.h"

namespace shadingway::domain {

void UiBypassService::on_init_runtime(reshade::api::effect_runtime* rt) {
    runtime_.store(rt, std::memory_order_release);
    ::shadingway::logging::info("ui_bypass: runtime attached");
}

void UiBypassService::on_destroy_runtime(reshade::api::effect_runtime* /*rt*/) {
    runtime_.store(nullptr, std::memory_order_release);
    last_trigger_frame_.store(0, std::memory_order_release);
    ::shadingway::logging::info("ui_bypass: runtime released");
}

void UiBypassService::trigger_pre_draw(reshade::api::command_list* cmd_list,
                                       ShaderGroup group,
                                       const reshade::api::resource_view* render_targets,
                                       uint32_t render_target_count,
                                       uint64_t current_frame) {
    if (!enabled_.load(std::memory_order_acquire)) return;
    // Trigger on the UI group only. UI_2 is too late in FFXIV's frame
    // (deferred / overlay variants); firing there blurs windows that
    // open on top of an existing HUD.
    if (group != ShaderGroup::UI) return;
    if (cmd_list == nullptr || render_target_count == 0) return;

    auto* rt = runtime_.load(std::memory_order_acquire);
    if (rt == nullptr) return;

    const auto target = render_targets[0];
    if (target.handle == 0) return;

    // Once per frame. Render-thread only path so a relaxed load + cmpxchg
    // is enough — but use acquire/release pair so triggers_total
    // observation from the API thread stays ordered.
    uint64_t last = last_trigger_frame_.load(std::memory_order_acquire);
    if (last >= current_frame) return;
    if (!last_trigger_frame_.compare_exchange_strong(
            last, current_frame,
            std::memory_order_acq_rel, std::memory_order_acquire)) {
        // Someone else fired this frame — bail.
        return;
    }

    // Target the UI shader's own RT slot 0 (NOT the back buffer). The
    // SRV variant is the same view — render_effects's sRGB pair is
    // about effect output gamma, not a different source.
    rt->render_effects(cmd_list, target, target);
    triggers_total_.fetch_add(1, std::memory_order_relaxed);
}

UiBypassService::Stats UiBypassService::stats() const {
    Stats s;
    s.enabled            = enabled_.load(std::memory_order_acquire);
    s.runtime_attached   = runtime_.load(std::memory_order_acquire) != nullptr;
    s.triggers_total     = triggers_total_.load(std::memory_order_acquire);
    s.last_trigger_frame = last_trigger_frame_.load(std::memory_order_acquire);
    return s;
}

UiBypassService& ui_bypass_service() {
    static UiBypassService instance;
    return instance;
}

} // namespace shadingway::domain
