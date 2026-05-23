// shadingway/extraction/layout_discoverer.cpp

#include "pch.h"
#include "layout_discoverer.h"

#include "../core/logging.h"

#include <algorithm>
#include <format>

namespace shadingway::extraction
{

    const char *layout_kind_name(LayoutKind k) noexcept
    {
        switch (k)
        {
        case LayoutKind::ShaderResourceView:
            return "srv";
        case LayoutKind::UnorderedAccessView:
            return "uav";
        case LayoutKind::RenderTarget:
            return "rt";
        case LayoutKind::Unknown:
            break;
        }
        return "unknown";
    }

    LayoutKind layout_kind_from_string(std::string_view s) noexcept
    {
        if (s == "srv")
            return LayoutKind::ShaderResourceView;
        if (s == "uav")
            return LayoutKind::UnorderedAccessView;
        if (s == "rt")
            return LayoutKind::RenderTarget;
        return LayoutKind::Unknown;
    }

    void LayoutDiscoverer::register_hint(LayoutHint hint)
    {
        std::lock_guard lock(mutex_);
        // Replace existing entry for the same group (idempotent registration).
        for (std::size_t i = 0; i < hints_.size(); ++i)
        {
            if (hints_[i].group == hint.group)
            {
                hints_[i] = hint;
                return;
            }
        }
        hints_.push_back(std::move(hint));
        DiscoveredLayout s{};
        s.group = hints_.back().group;
        state_.push_back(s);
    }

    bool LayoutDiscoverer::matches_kind(const ObservedBinding &b, LayoutKind k) const noexcept
    {
        using DT = reshade::api::descriptor_type;
        switch (k)
        {
        case LayoutKind::ShaderResourceView:
            return b.type == DT::shader_resource_view ||
                   b.type == DT::texture_shader_resource_view ||
                   b.type == DT::buffer_shader_resource_view;
        case LayoutKind::UnorderedAccessView:
            return b.type == DT::unordered_access_view ||
                   b.type == DT::texture_unordered_access_view ||
                   b.type == DT::buffer_unordered_access_view;
        case LayoutKind::RenderTarget:
            // RTs aren't represented in descriptor tables in DX11 - this
            // kind is reserved for future on_draw-based discovery using
            // the bound_render_targets state. The current pathway feeds
            // descriptor inventories only.
            return false;
        case LayoutKind::Unknown:
            return false;
        }
        return false;
    }

    bool LayoutDiscoverer::matches_format(const ObservedBinding &b, const LayoutHint &h) const noexcept
    {
        // Empty list = accept any format.
        bool any_set = false;
        for (const auto &fmt : h.acceptable_formats)
        {
            if (fmt == reshade::api::format::unknown)
                continue;
            any_set = true;
            if (b.format == fmt)
                return true;
        }
        return !any_set;
    }

    bool LayoutDiscoverer::matches_resolution(const ObservedBinding &b,
                                              uint32_t sw, uint32_t sh,
                                              bool need_screen) const noexcept
    {
        if (!need_screen)
            return true;
        if (sw == 0 || sh == 0)
            return true; // unknown swap dims → don't filter
        return b.width == sw && b.height == sh;
    }

    void LayoutDiscoverer::observe(ffxiv::GroupId group,
                                   const std::vector<ObservedBinding> &bindings,
                                   uint32_t screen_w,
                                   uint32_t screen_h,
                                   uint64_t frame_index)
    {
        std::lock_guard lock(mutex_);

        // Find this group's hint + state. If we don't have a hint for the
        // group, there's nothing to discover.
        std::size_t idx = hints_.size();
        for (std::size_t i = 0; i < hints_.size(); ++i)
        {
            if (hints_[i].group == group)
            {
                idx = i;
                break;
            }
        }
        if (idx >= hints_.size())
            return;

        auto &hint = hints_[idx];
        auto &state = state_[idx];
        if (state.promoted)
            return; // already settled, no further observation

        // Scan bindings for matches.
        int matched_rp = -1;
        int matched_slot = -1;
        uint32_t matched_fmt = 0;
        int match_count = 0;
        for (const auto &b : bindings)
        {
            if (!matches_kind(b, hint.kind))
                continue;
            if (!matches_format(b, hint))
                continue;
            if (!matches_resolution(b, screen_w, screen_h, hint.screen_resolution))
                continue;
            ++match_count;
            matched_rp = static_cast<int>(b.root_param);
            matched_slot = static_cast<int>(b.slot);
            matched_fmt = static_cast<uint32_t>(b.format);
        }

        state.observations += 1;
        state.last_observed_frame = frame_index;
        if (state.first_observed_frame == 0)
            state.first_observed_frame = frame_index;

        // Treat ambiguous (0 or >1 candidates) as no-signal - reset the
        // consecutive-match counter so we only promote when the SHAPE is
        // genuinely unique within the bindings.
        if (match_count != 1)
        {
            state.consecutive_matches = 0;
            return;
        }

        // Same (rp, slot) as last time? increment. Different? reset.
        if (state.candidate_root_param == matched_rp &&
            state.candidate_slot == matched_slot)
        {
            ++state.consecutive_matches;
        }
        else
        {
            state.candidate_root_param = matched_rp;
            state.candidate_slot = matched_slot;
            state.candidate_format = matched_fmt;
            state.consecutive_matches = 1;
        }

        if (state.consecutive_matches >= kPromotionThreshold)
        {
            state.root_param = state.candidate_root_param;
            state.slot = state.candidate_slot;
            state.format = state.candidate_format;
            state.stage = hint.stage;
            state.kind = hint.kind;
            state.promoted = true;
            ::shadingway::logging::info(std::format(
                "layout_discoverer: PROMOTED {} → stage={} kind={} root_param={} slot={} format={} "
                "(after {} consecutive matching observations across {} dispatches)",
                ffxiv::group_name(group),
                state.stage,
                layout_kind_name(state.kind),
                state.root_param,
                state.slot,
                state.format,
                state.consecutive_matches,
                state.observations));
        }
    }

    void LayoutDiscoverer::observe_render_targets(
        ffxiv::GroupId group,
        const std::vector<ObservedRenderTarget> &rts,
        uint32_t screen_w,
        uint32_t screen_h,
        uint64_t frame_index)
    {
        std::lock_guard lock(mutex_);

        // Look up the matching RT hint for this group.
        std::size_t idx = hints_.size();
        for (std::size_t i = 0; i < hints_.size(); ++i)
        {
            if (hints_[i].group == group &&
                hints_[i].kind == LayoutKind::RenderTarget)
            {
                idx = i;
                break;
            }
        }
        if (idx >= hints_.size())
            return;

        auto &hint = hints_[idx];
        auto &state = state_[idx];
        if (state.promoted)
            return;

        int matched_slot = -1;
        uint32_t matched_fmt = 0;
        int match_count = 0;
        for (const auto &rt : rts)
        {
            // Format filter.
            bool fmt_ok = true;
            bool any_fmt_set = false;
            for (const auto &f : hint.acceptable_formats)
            {
                if (f == reshade::api::format::unknown)
                    continue;
                any_fmt_set = true;
                if (rt.format == f)
                {
                    fmt_ok = true;
                    break;
                }
                fmt_ok = false;
            }
            if (any_fmt_set && !fmt_ok)
                continue;
            // Resolution filter.
            if (hint.screen_resolution && screen_w != 0 && screen_h != 0)
            {
                if (rt.width != screen_w || rt.height != screen_h)
                    continue;
            }
            // MRT slot preference (when set, the hint pins the search to one slot).
            if (hint.preferred_mrt_slot >= 0 &&
                static_cast<int>(rt.mrt_slot) != hint.preferred_mrt_slot)
                continue;
            ++match_count;
            matched_slot = static_cast<int>(rt.mrt_slot);
            matched_fmt = static_cast<uint32_t>(rt.format);
        }

        state.observations += 1;
        state.last_observed_frame = frame_index;
        if (state.first_observed_frame == 0)
            state.first_observed_frame = frame_index;

        if (match_count != 1)
        {
            state.consecutive_matches = 0;
            return;
        }
        if (state.candidate_slot == matched_slot &&
            state.candidate_root_param == -1)
        {
            ++state.consecutive_matches;
        }
        else
        {
            state.candidate_root_param = -1; // RTs have no root_param
            state.candidate_slot = matched_slot;
            state.candidate_format = matched_fmt;
            state.consecutive_matches = 1;
        }
        if (state.consecutive_matches >= kPromotionThreshold)
        {
            state.root_param = -1;
            state.slot = state.candidate_slot;
            state.format = state.candidate_format;
            state.stage = hint.stage;
            state.kind = hint.kind;
            state.promoted = true;
            ::shadingway::logging::info(std::format(
                "layout_discoverer: PROMOTED {} → RT mrt_slot={} format={} "
                "(after {} consecutive matching observations across {} draws)",
                ffxiv::group_name(group),
                state.slot,
                state.format,
                state.consecutive_matches,
                state.observations));
        }
    }

    std::optional<DiscoveredLayout> LayoutDiscoverer::get(ffxiv::GroupId group) const
    {
        std::lock_guard lock(mutex_);
        for (std::size_t i = 0; i < hints_.size(); ++i)
        {
            if (hints_[i].group == group && state_[i].promoted)
            {
                return state_[i];
            }
        }
        return std::nullopt;
    }

    void LayoutDiscoverer::seed_promoted(const DiscoveredLayout &layout)
    {
        std::lock_guard lock(mutex_);
        for (std::size_t i = 0; i < hints_.size(); ++i)
        {
            if (hints_[i].group != layout.group)
                continue;
            // Replace state with the seeded layout. Cache trusts the values.
            state_[i] = layout;
            state_[i].promoted = true;
            ::shadingway::logging::info(std::format(
                "layout_discoverer: SEEDED {} → stage={} kind={} root_param={} slot={} format={} (from cache)",
                ffxiv::group_name(layout.group),
                layout.stage,
                layout_kind_name(layout.kind),
                layout.root_param,
                layout.slot,
                layout.format));
            return;
        }
        // No registered hint for this group - silently ignore. Means an old
        // cache references a semantic this build doesn't track.
    }

    void LayoutDiscoverer::reset()
    {
        std::lock_guard lock(mutex_);
        for (auto &s : state_)
        {
            const auto g = s.group;
            s = {};
            s.group = g;
        }
        ::shadingway::logging::info("layout_discoverer: state reset (all discovery counters cleared)");
    }

    LayoutDiscoverer::Snapshot LayoutDiscoverer::snapshot() const
    {
        Snapshot out;
        std::lock_guard lock(mutex_);
        out.entries = state_;
        return out;
    }

    LayoutDiscoverer &layout_discoverer()
    {
        static LayoutDiscoverer d;
        return d;
    }

} // namespace shadingway::extraction
