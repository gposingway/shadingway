// shadingway/pipeline/descriptor_tracking.cpp

#include "pch.h"
#include "descriptor_tracking.h"

#include "../core/logging.h"

#include <algorithm>

namespace shadingway::pipeline::descriptor_tracking
{

    namespace
    {

        // Reads one descriptor payload from a descriptor_table_update::descriptors
        // pointer at index i, based on the update's type. Mirrors the union-style
        // dispatch documented at reshade_api_pipeline.hpp:1162-1167.
        DescriptorData read_descriptor_at(const reshade::api::descriptor_table_update &upd,
                                          uint32_t i)
        {
            DescriptorData out;
            out.type = upd.type;
            if (upd.descriptors == nullptr)
                return out;
            switch (upd.type)
            {
            case reshade::api::descriptor_type::sampler:
            {
                const auto *arr = static_cast<const reshade::api::sampler *>(upd.descriptors);
                out.sampler = arr[i];
                break;
            }
            case reshade::api::descriptor_type::sampler_with_resource_view:
            {
                const auto *arr = static_cast<const reshade::api::sampler_with_resource_view *>(upd.descriptors);
                out.sampler = arr[i].sampler;
                out.view = arr[i].view;
                break;
            }
            case reshade::api::descriptor_type::texture_shader_resource_view:
            case reshade::api::descriptor_type::buffer_shader_resource_view:
            case reshade::api::descriptor_type::texture_unordered_access_view:
            case reshade::api::descriptor_type::buffer_unordered_access_view:
            {
                const auto *arr = static_cast<const reshade::api::resource_view *>(upd.descriptors);
                out.view = arr[i];
                break;
            }
            case reshade::api::descriptor_type::constant_buffer:
            case reshade::api::descriptor_type::shader_storage_buffer:
            {
                const auto *arr = static_cast<const reshade::api::buffer_range *>(upd.descriptors);
                out.buffer = arr[i];
                break;
            }
            default:
                // acceleration_structure or other future types: leave fields zeroed.
                break;
            }
            return out;
        }

    } // namespace

    void DeviceDescriptorTracker::on_init_device(reshade::api::device *dev)
    {
        device_.store(dev, std::memory_order_release);
        std::unique_lock lock(mutex_);
        tables_.clear();
        updates_total_.store(0, std::memory_order_relaxed);
        copies_total_.store(0, std::memory_order_relaxed);
        ::shadingway::logging::info("descriptor_tracking: device initialized");
    }

    void DeviceDescriptorTracker::on_destroy_device(reshade::api::device *dev)
    {
        auto *cur = device_.load(std::memory_order_acquire);
        if (cur != dev)
            return; // defensive
        std::unique_lock lock(mutex_);
        tables_.clear();
        device_.store(nullptr, std::memory_order_release);
        ::shadingway::logging::info("descriptor_tracking: device destroyed; table state cleared");
    }

    void DeviceDescriptorTracker::on_update(reshade::api::device * /*dev*/, uint32_t count,
                                            const reshade::api::descriptor_table_update *updates)
    {
        if (count == 0 || updates == nullptr)
            return;
        updates_total_.fetch_add(count, std::memory_order_relaxed);

        // v0.16.7 introduced an is_settled() short-circuit here claiming "no
        // production extraction reads the heap mirror." That was incorrect -
        // extraction_manager::on_dispatch DOES call lookup() to find the
        // SRV/UAV for engine-buffer extraction (MOTIONVECTORS et al). The
        // short-circuit silently froze the heap mirror at the moment Settled
        // was entered and broke MV copies after that point. Reverted in
        // v0.16.13.
        std::unique_lock lock(mutex_);
        for (uint32_t u = 0; u < count; ++u)
        {
            const auto &upd = updates[u];
            if (upd.table.handle == 0)
                continue;
            auto &slots = tables_[upd.table.handle];
            const uint32_t end = upd.binding + upd.count;
            if (slots.size() < end)
            {
                slots.resize(end);
            }
            for (uint32_t i = 0; i < upd.count; ++i)
            {
                slots[upd.binding + i] = read_descriptor_at(upd, i);
            }
        }
    }

    void DeviceDescriptorTracker::on_copy(reshade::api::device * /*dev*/, uint32_t count,
                                          const reshade::api::descriptor_table_copy *copies)
    {
        if (count == 0 || copies == nullptr)
            return;
        copies_total_.fetch_add(count, std::memory_order_relaxed);

        // v0.16.7 short-circuit reverted in v0.16.13 - see on_update for the
        // full rationale.
        std::unique_lock lock(mutex_);
        for (uint32_t c = 0; c < count; ++c)
        {
            const auto &cp = copies[c];
            if (cp.source_table.handle == 0 || cp.dest_table.handle == 0)
                continue;
            auto src_it = tables_.find(cp.source_table.handle);
            if (src_it == tables_.end())
                continue;
            const auto &src_slots = src_it->second;
            const uint32_t src_end = cp.source_binding + cp.count;
            if (src_slots.size() < src_end)
                continue; // source under-populated; skip

            auto &dst_slots = tables_[cp.dest_table.handle];
            const uint32_t dst_end = cp.dest_binding + cp.count;
            if (dst_slots.size() < dst_end)
            {
                dst_slots.resize(dst_end);
            }
            // src_it may have been invalidated by tables_[cp.dest_table.handle]
            // if it caused a rehash. Re-find.
            src_it = tables_.find(cp.source_table.handle);
            if (src_it == tables_.end())
                continue;
            for (uint32_t i = 0; i < cp.count; ++i)
            {
                dst_slots[cp.dest_binding + i] = src_it->second[cp.source_binding + i];
            }
        }
    }

    const DescriptorData *DeviceDescriptorTracker::lookup(
        reshade::api::descriptor_table table, std::size_t binding) const
    {
        if (table.handle == 0)
            return nullptr;
        std::shared_lock lock(mutex_);
        auto it = tables_.find(table.handle);
        if (it == tables_.end())
            return nullptr;
        if (binding >= it->second.size())
            return nullptr;
        // Safe to return pointer into the vector - caller is on the same thread
        // as updates (the ReShade event thread), and we hold the shared lock for
        // the read. The pointer's contents are by-value (descriptors don't have
        // pointer/reference fields), so the caller-side copy at the call site
        // makes this safe.
        return &it->second[binding];
    }

    DeviceDescriptorTracker::Stats DeviceDescriptorTracker::stats() const
    {
        Stats s;
        std::shared_lock lock(mutex_);
        s.tracked_tables = tables_.size();
        for (const auto &[h, slots] : tables_)
        {
            s.tracked_slots += slots.size();
        }
        s.updates_total = updates_total_.load(std::memory_order_relaxed);
        s.copies_total = copies_total_.load(std::memory_order_relaxed);
        return s;
    }

    DeviceDescriptorTracker &descriptor_tracker()
    {
        static DeviceDescriptorTracker t;
        return t;
    }

    // ─────────────────────────────────────────────────────────────────────────
    // Stage flag ↔ index helpers
    // ─────────────────────────────────────────────────────────────────────────

    std::size_t shader_stage_to_index(reshade::api::shader_stage stage)
    {
        using S = reshade::api::shader_stage;
        if ((stage & S::vertex) == S::vertex)
            return 0;
        if ((stage & S::hull) == S::hull)
            return 1;
        if ((stage & S::domain) == S::domain)
            return 2;
        if ((stage & S::geometry) == S::geometry)
            return 3;
        if ((stage & S::pixel) == S::pixel)
            return 4;
        if ((stage & S::compute) == S::compute)
            return 5;
        return kStageCount; // sentinel for "no recognized stage"
    }

    reshade::api::shader_stage stage_index_to_flag(std::size_t index)
    {
        using S = reshade::api::shader_stage;
        switch (index)
        {
        case 0:
            return S::vertex;
        case 1:
            return S::hull;
        case 2:
            return S::domain;
        case 3:
            return S::geometry;
        case 4:
            return S::pixel;
        case 5:
            return S::compute;
        default:
            return static_cast<S>(0);
        }
    }

    const char *stage_index_name(std::size_t index)
    {
        switch (index)
        {
        case 0:
            return "vertex";
        case 1:
            return "hull";
        case 2:
            return "domain";
        case 3:
            return "geometry";
        case 4:
            return "pixel";
        case 5:
            return "compute";
        default:
            return "?";
        }
    }

} // namespace shadingway::pipeline::descriptor_tracking
