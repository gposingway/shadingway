// shadingway/extraction/ui_bypass.h
//
// Calls `runtime->render_effects(cmd_list, ...)` ONCE per frame at a
// configurable trigger point. The goal: place ReShade's post-processing
// in the frame BEFORE the HUD/UI draws - so the world is affected by
// effects (DOF, color grading, etc.) but the UI on top stays crisp.
//
// The "right" moment in FFXIV's pipeline isn't fixed; it depends on the
// render-target chain layout, which can shift across versions / regions.
// The trigger axes are runtime-configurable via
// POST /api/v1/extraction/ui-bypass/config so iteration over the search
// space doesn't require a rebuild:
//   - which classified groups trigger the bypass
//   - whether the trigger fires on the group's draw OR bind_render_target
//   - whether render_effects targets the back buffer OR the currently
//     bound RT slot 0
//
// Cooperative mode (REST present): default to disabled. REST owns the
// bypass; we don't compete.

#pragma once

#include "../ffxiv/known_hashes.h"

#include <atomic>
#include <array>
#include <cstdint>
#include <mutex>
#include <reshade.hpp>
#include <string>

namespace shadingway::extraction
{

    // Configurable trigger axes.
    enum class BypassTriggerEvent : uint8_t
    {
        Draw = 0,             // hooked from on_draw (current default)
        BindRenderTarget = 1, // hooked from on_bind_render_targets_and_depth_stencil
    };
    enum class BypassTarget : uint8_t
    {
        BackBuffer = 0,      // render_effects(cmd_list, {0}, {0}) - ReShade picks back buffer
        CurrentRtvSlot0 = 1, // pass the cmd_list's bound RTV slot 0 (REST pattern)
    };

    const char *bypass_trigger_event_name(BypassTriggerEvent e) noexcept;
    const char *bypass_target_name(BypassTarget t) noexcept;
    BypassTriggerEvent parse_bypass_trigger_event(std::string_view s) noexcept;
    BypassTarget parse_bypass_target(std::string_view s) noexcept;

    class UiBypass
    {
    public:
        void on_init_device(reshade::api::device *dev);
        void on_destroy_device(reshade::api::device *dev);
        void on_init_effect_runtime(reshade::api::effect_runtime *rt);
        void on_destroy_effect_runtime(reshade::api::effect_runtime *rt);

        void set_enabled(bool on);
        bool enabled() const;

        // Configuration setters - all atomic, no rebuild needed.
        void set_trigger_groups_bitmask(uint32_t mask) noexcept
        {
            trigger_groups_mask_.store(mask, std::memory_order_release);
        }
        void set_trigger_event(BypassTriggerEvent e) noexcept
        {
            trigger_event_.store(static_cast<uint8_t>(e), std::memory_order_release);
        }
        void set_target(BypassTarget t) noexcept
        {
            target_.store(static_cast<uint8_t>(t), std::memory_order_release);
        }
        uint32_t trigger_groups_bitmask() const noexcept
        {
            return trigger_groups_mask_.load(std::memory_order_acquire);
        }
        BypassTriggerEvent trigger_event() const noexcept
        {
            return static_cast<BypassTriggerEvent>(trigger_event_.load(std::memory_order_acquire));
        }
        BypassTarget target() const noexcept
        {
            return static_cast<BypassTarget>(target_.load(std::memory_order_acquire));
        }

        // Hooked from on_draw - used when trigger_event() == Draw.
        void note_draw_with_classified_group(reshade::api::command_list *cl,
                                             ffxiv::GroupId group);

        // Hooked from on_bind_render_targets_and_depth_stencil - used when
        // trigger_event() == BindRenderTarget. The classified group of the
        // currently bound pixel shader is what we check.
        void note_bind_rt_with_classified_group(reshade::api::command_list *cl,
                                                ffxiv::GroupId group);

        void on_present(uint64_t frame_index);

        struct Snapshot
        {
            bool enabled = false;
            uint64_t triggers_total = 0;
            uint64_t last_trigger_frame = 0;
            uint64_t current_frame = 0;
            bool runtime_active = false;
            std::string last_error;
            uint32_t trigger_groups_mask = 0;
            BypassTriggerEvent trigger_event = BypassTriggerEvent::Draw;
            BypassTarget target = BypassTarget::BackBuffer;
        };
        Snapshot snapshot() const;

    private:
        // Returns true iff `group` is in the currently-configured trigger set.
        bool group_triggers(ffxiv::GroupId group) const noexcept
        {
            const uint32_t bit = (group < ffxiv::GroupId::Count)
                                     ? (1u << static_cast<uint32_t>(group))
                                     : 0u;
            return (trigger_groups_mask_.load(std::memory_order_relaxed) & bit) != 0;
        }

        // Common trigger path; invoked from either of the two note_*
        // entry points after group matching.
        void run_trigger(reshade::api::command_list *cl);

        mutable std::mutex mutex_;
        // Default ON for Standalone mode. dllmain.cpp explicitly disables
        // when REST is detected (Cooperative mode) so REST keeps ownership
        // of the bypass.
        std::atomic<bool> enabled_{true};
        std::atomic<reshade::api::effect_runtime *> runtime_{nullptr};
        std::atomic<uint64_t> frame_index_{0};
        std::atomic<uint64_t> triggers_total_{0};
        uint64_t last_trigger_frame_ = 0;
        std::string last_error_;

        // Field-validated defaults:
        //   trigger_groups = {UI}             (NOT UI_2 - too late in the frame)
        //   trigger_event  = Draw             (firing pre-draw of the matched shader)
        //   target         = CurrentRtvSlot0  (write effects to the UI shader's
        //                                       own RT, NOT the back buffer.
        //                                       FFXIV's subsequent composition
        //                                       lifts our effects to the back
        //                                       buffer naturally; subsequent UI
        //                                       draws on the same RT land ON
        //                                       TOP of the effects.)
        // See docs/LESSONS.md ("UI bypass must render effects to the UI
        // shader's own RT").
        std::atomic<uint32_t> trigger_groups_mask_{
            (1u << static_cast<uint32_t>(ffxiv::GroupId::UI))};
        std::atomic<uint8_t> trigger_event_{
            static_cast<uint8_t>(BypassTriggerEvent::Draw)};
        std::atomic<uint8_t> target_{
            static_cast<uint8_t>(BypassTarget::CurrentRtvSlot0)};
    };

    UiBypass &ui_bypass();

} // namespace shadingway::extraction
