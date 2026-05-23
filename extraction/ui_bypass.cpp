// shadingway/extraction/ui_bypass.cpp

#include "pch.h"
#include "ui_bypass.h"

#include "../core/app_info.h"
#include "../core/effect_signals.h"
#include "../core/logging.h"
#include "../core/rendering_steady.h"
#include "../core/safe_call.h"
#include "../pipeline/command_list_state.h"
#include "../pipeline/event_metrics.h"
#include "../pipeline/state_tracking.h"

#include <mutex>
#include <unordered_map>

namespace shadingway::extraction
{

    namespace
    {

        // Per-resource cache of correctly-paired (linear, sRGB) RTV views, used when
        // firing render_effects against a game-bound RT (CurrentRtvSlot0 mode).
        // Passing the same view for both render_effects arguments suppresses the
        // hardware sRGB encode for SRGBWriteEnable passes, which darkens shaders
        // like CAS.fx that rely on hardware gamma conversion.
        //
        // UI composite RTs in FFXIV are stable across the session (only recreated
        // on resolution change), so a simple resource-handle-keyed cache with no
        // per-resource invalidation is sufficient. Cleared on device destruction.
        struct RtvViewPair
        {
            reshade::api::resource_view linear{0};
            reshade::api::resource_view srgb{0};
        };

        std::mutex g_view_pair_mutex;
        std::unordered_map<uint64_t, RtvViewPair> g_view_pair_cache;

        void destroy_cached_view_pairs(reshade::api::device *dev)
        {
            std::lock_guard lock(g_view_pair_mutex);
            if (dev != nullptr)
            {
                for (auto &[_, pair] : g_view_pair_cache)
                {
                    if (pair.linear.handle != 0)
                        dev->destroy_resource_view(pair.linear);
                    if (pair.srgb.handle != 0)
                        dev->destroy_resource_view(pair.srgb);
                }
            }
            g_view_pair_cache.clear();
        }

        // Resolves the bound RTV to a paired (linear, sRGB) view of the same
        // underlying resource. Returns true on success; on failure the out-params
        // are left untouched so the caller can fall back to back-buffer mode.
        bool resolve_view_pair(reshade::api::device *dev,
                               reshade::api::resource_view src,
                               reshade::api::resource_view &out_linear,
                               reshade::api::resource_view &out_srgb)
        {
            if (dev == nullptr || src.handle == 0)
                return false;
            const auto res = dev->get_resource_from_view(src);
            if (res.handle == 0)
                return false;

            {
                std::lock_guard lock(g_view_pair_mutex);
                auto it = g_view_pair_cache.find(res.handle);
                if (it != g_view_pair_cache.end())
                {
                    out_linear = it->second.linear;
                    out_srgb = it->second.srgb;
                    return true;
                }
            }

            auto src_desc = dev->get_resource_view_desc(src);
            const auto base_fmt = src_desc.format;
            const auto linear_fmt = reshade::api::format_to_default_typed(base_fmt, 0);
            const auto srgb_fmt = reshade::api::format_to_default_typed(base_fmt, 1);

            auto linear_desc = src_desc;
            linear_desc.format = linear_fmt;
            auto srgb_desc = src_desc;
            srgb_desc.format = srgb_fmt;

            RtvViewPair pair;
            if (!dev->create_resource_view(res, reshade::api::resource_usage::render_target,
                                           linear_desc, &pair.linear))
            {
                return false;
            }
            if (!dev->create_resource_view(res, reshade::api::resource_usage::render_target,
                                           srgb_desc, &pair.srgb))
            {
                dev->destroy_resource_view(pair.linear);
                return false;
            }

            {
                std::lock_guard lock(g_view_pair_mutex);
                auto [it, inserted] = g_view_pair_cache.emplace(res.handle, pair);
                if (!inserted)
                {
                    dev->destroy_resource_view(pair.linear);
                    dev->destroy_resource_view(pair.srgb);
                    out_linear = it->second.linear;
                    out_srgb = it->second.srgb;
                    return true;
                }
            }
            out_linear = pair.linear;
            out_srgb = pair.srgb;
            return true;
        }

    } // namespace

    const char *bypass_trigger_event_name(BypassTriggerEvent e) noexcept
    {
        switch (e)
        {
        case BypassTriggerEvent::Draw:
            return "draw";
        case BypassTriggerEvent::BindRenderTarget:
            return "bind_render_target";
        }
        return "?";
    }
    const char *bypass_target_name(BypassTarget t) noexcept
    {
        switch (t)
        {
        case BypassTarget::BackBuffer:
            return "back_buffer";
        case BypassTarget::CurrentRtvSlot0:
            return "current_rtv_slot_0";
        }
        return "?";
    }
    BypassTriggerEvent parse_bypass_trigger_event(std::string_view s) noexcept
    {
        if (s == "bind_render_target" || s == "bind-render-target")
            return BypassTriggerEvent::BindRenderTarget;
        return BypassTriggerEvent::Draw;
    }
    BypassTarget parse_bypass_target(std::string_view s) noexcept
    {
        if (s == "current_rtv_slot_0" || s == "current_rtv0" || s == "rtv0")
            return BypassTarget::CurrentRtvSlot0;
        return BypassTarget::BackBuffer;
    }

    void UiBypass::on_init_device(reshade::api::device *) {}

    void UiBypass::on_destroy_device(reshade::api::device *dev)
    {
        destroy_cached_view_pairs(dev);
        std::lock_guard lock(mutex_);
        last_error_.clear();
    }

    void UiBypass::on_init_effect_runtime(reshade::api::effect_runtime *rt)
    {
        runtime_.store(rt, std::memory_order_release);
    }

    void UiBypass::on_destroy_effect_runtime(reshade::api::effect_runtime *rt)
    {
        auto *cur = runtime_.load(std::memory_order_acquire);
        if (cur != rt)
            return;
        runtime_.store(nullptr, std::memory_order_release);
    }

    void UiBypass::set_enabled(bool on)
    {
        enabled_.store(on, std::memory_order_release);
        // ADDON_SHADINGWAY_PRESERVE_UI_ACTIVE is a unified signal: true whenever
        // FFXIV UI bypass is happening, whether Shadingway is driving it
        // (Standalone) or REST is (Cooperative). Shaders use this to opt
        // out of hardware sRGB conversion when render_effects fires mid-
        // frame against a pre-UI RT (see CAS.fx for the canonical case).
        const bool effective = on || ::shadingway::core::get_rest_info().detected;
        ::shadingway::core::effect_signals().set_preserve_ui_active(effective);
    }
    bool UiBypass::enabled() const { return enabled_.load(std::memory_order_acquire); }

    void UiBypass::note_draw_with_classified_group(reshade::api::command_list *cl,
                                                   ffxiv::GroupId group)
    {
        if (trigger_event() != BypassTriggerEvent::Draw)
            return;
        if (!group_triggers(group))
            return;
        run_trigger(cl);
    }

    void UiBypass::note_bind_rt_with_classified_group(reshade::api::command_list *cl,
                                                      ffxiv::GroupId group)
    {
        if (trigger_event() != BypassTriggerEvent::BindRenderTarget)
            return;
        if (!group_triggers(group))
            return;
        run_trigger(cl);
    }

    void UiBypass::run_trigger(reshade::api::command_list *cl)
    {
        if (!enabled_.load(std::memory_order_acquire))
            return;
        if (cl == nullptr)
            return;
        // Gate on rendering-steady. Any transient discontinuity flips
        // is_steady() false; we resume firing only after the watchdog's
        // recovery-frame threshold elapses.
        if (!::shadingway::core::rendering_steady().is_steady())
            return;
        auto *s = cl->get_private_data<pipeline::CommandListState>();
        if (s == nullptr)
            return;
        // Frame-index gate - at most one trigger per frame per cmd_list.
        const auto cur_frame_idx = frame_index_.load(std::memory_order_relaxed);
        if (s->last_trigger_frame == cur_frame_idx && cur_frame_idx != 0)
            return;
        auto *rt = runtime_.load(std::memory_order_acquire);
        if (rt == nullptr)
            return;

        pipeline::metrics::ScopedTimer _t(pipeline::metrics::Category::UiBypassTrigger);

        // Resolve the destination RTV based on configured target mode.
        // BackBuffer: pass {0}, {0} - ReShade picks its tracked back buffer.
        // CurrentRtvSlot0: derive a paired (linear, sRGB) view of the resource
        //   currently bound at the cmd_list's RTV slot 0, so passes with
        //   SRGBWriteEnable get the sRGB-typed RTV and the hardware encode
        //   path runs. Passing the same view for both args silently disables
        //   that encode and visibly darkens sRGB-aware shaders (CAS.fx etc.).
        reshade::api::resource_view dst_rtv{0};
        reshade::api::resource_view dst_rtv_srgb{0};
        if (target() == BypassTarget::CurrentRtvSlot0)
        {
            if (s->render_target_count > 0 &&
                s->render_targets[0].handle != 0)
            {
                (void)resolve_view_pair(cl->get_device(), s->render_targets[0],
                                        dst_rtv, dst_rtv_srgb);
            }
            // On failure / no RT bound, fall through with {0}, {0} (back buffer).
        }

        // Per-phase SEH attribution - separate safe_call frames per phase
        // give us module-level fault attribution when something throws.
        pipeline::state_tracking::StateSnapshot snap;
        bool capture_ok = ::shadingway::core::safe_call(
            ::shadingway::core::modules::kStateTracking, [&]()
            { snap = pipeline::state_tracking::capture(cl); });
        if (!capture_ok)
            return;

        bool render_ok = ::shadingway::core::safe_call(
            ::shadingway::core::modules::kUiBypass, [&]()
            { rt->render_effects(cl, dst_rtv, dst_rtv_srgb); });
        if (!render_ok)
        {
            ::shadingway::core::safe_call(
                ::shadingway::core::modules::kStateTracking, [&]()
                { pipeline::state_tracking::apply(cl, snap); });
            return;
        }

        bool apply_ok = ::shadingway::core::safe_call(
            ::shadingway::core::modules::kStateTracking, [&]()
            { pipeline::state_tracking::apply(cl, snap); });
        (void)apply_ok;

        s->last_trigger_frame = cur_frame_idx;
        triggers_total_.fetch_add(1, std::memory_order_relaxed);
        last_trigger_frame_ = cur_frame_idx;
    }

    void UiBypass::on_present(uint64_t frame_index)
    {
        frame_index_.store(frame_index, std::memory_order_relaxed);
        // The per-cmd_list `rendered_effects_this_frame` flag is reset in
        // event_router::on_reset_command_list, which is the natural per-frame
        // boundary for cmd_list reuse. No per-cmd_list iteration needed here.
    }

    UiBypass::Snapshot UiBypass::snapshot() const
    {
        Snapshot s;
        std::lock_guard lock(mutex_);
        s.enabled = enabled_.load(std::memory_order_acquire);
        s.triggers_total = triggers_total_.load(std::memory_order_relaxed);
        s.last_trigger_frame = last_trigger_frame_;
        s.current_frame = frame_index_.load(std::memory_order_relaxed);
        s.runtime_active = runtime_.load(std::memory_order_acquire) != nullptr;
        s.last_error = last_error_;
        s.trigger_groups_mask = trigger_groups_mask_.load(std::memory_order_acquire);
        s.trigger_event = static_cast<BypassTriggerEvent>(
            trigger_event_.load(std::memory_order_acquire));
        s.target = static_cast<BypassTarget>(
            target_.load(std::memory_order_acquire));
        return s;
    }

    UiBypass &ui_bypass()
    {
        static UiBypass b;
        return b;
    }

} // namespace shadingway::extraction
