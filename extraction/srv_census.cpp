// shadingway/extraction/srv_census.cpp

#include "pch.h"
#include "srv_census.h"

#include "../pipeline/command_list_state.h"
#include "../pipeline/descriptor_tracking.h"

#include <algorithm>

namespace shadingway::extraction
{

    void SRVCensus::set_enabled(bool on) { enabled_.store(on, std::memory_order_release); }
    bool SRVCensus::enabled() const { return enabled_.load(std::memory_order_acquire); }

    bool SRVCensus::capacity_reached() const
    {
        std::lock_guard lock(mutex_);
        return records_.size() >= kMaxRecords;
    }

    void SRVCensus::reset()
    {
        std::lock_guard lock(mutex_);
        records_.clear();
    }

    void SRVCensus::note_at_event(reshade::api::device *dev,
                                  const pipeline::CommandListState &state,
                                  std::size_t stage_index,
                                  ffxiv::GroupId group,
                                  uint64_t frame_index)
    {
        if (!enabled_.load(std::memory_order_acquire))
            return;
        if (dev == nullptr)
            return;
        if (stage_index >= state.bound_tables.size())
            return;
        if (stage_index >= pipeline::descriptor_tracking::kStageCount)
            return;

        auto &tracker = pipeline::descriptor_tracking::descriptor_tracker();
        const auto group_idx = static_cast<std::size_t>(group);

        std::lock_guard lock(mutex_);

        // Walk every root parameter slot for this stage; for each bound table,
        // walk slots until we hit untracked or empty. Bounded by kMaxRootParams.
        for (std::size_t root = 0; root < state.bound_tables[stage_index].size(); ++root)
        {
            const auto table = state.bound_tables[stage_index][root];
            if (table.handle == 0)
                continue;
            // Sample at most 16 slots per root parameter - covers FFXIV's
            // typical bind width without pathological iteration.
            for (std::size_t slot = 0; slot < 16; ++slot)
            {
                const auto *desc = tracker.lookup(table, slot);
                if (desc == nullptr)
                    break; // table tracked but slot beyond end
                if (desc->view.handle == 0)
                    continue;
                // Only record SRV-typed descriptors (not samplers, CBs, UAVs).
                switch (desc->type)
                {
                case reshade::api::descriptor_type::texture_shader_resource_view:
                case reshade::api::descriptor_type::buffer_shader_resource_view:
                case reshade::api::descriptor_type::sampler_with_resource_view:
                    break;
                default:
                    continue;
                }
                const auto resource = dev->get_resource_from_view(desc->view);
                if (resource.handle == 0)
                    continue;

                // First-seen path: query format/dims; respect record cap.
                auto it = records_.find(resource.handle);
                if (it == records_.end())
                {
                    if (records_.size() >= kMaxRecords)
                        continue;
                    SRVCensusRecord r;
                    r.resource_handle = resource.handle;
                    const auto rd = dev->get_resource_desc(resource);
                    if (rd.type == reshade::api::resource_type::texture_2d)
                    {
                        r.format = rd.texture.format;
                        r.width = rd.texture.width;
                        r.height = rd.texture.height;
                    }
                    r.first_seen_frame = frame_index;
                    r.last_seen_frame = frame_index;
                    r.total_binds = 1;
                    if (group_idx < r.binds_by_group.size())
                        r.binds_by_group[group_idx] = 1;
                    if (stage_index < r.binds_by_stage.size())
                        r.binds_by_stage[stage_index] = 1;
                    records_.emplace(resource.handle, std::move(r));
                    continue;
                }
                auto &rec = it->second;
                ++rec.total_binds;
                if (group_idx < rec.binds_by_group.size())
                    ++rec.binds_by_group[group_idx];
                if (stage_index < rec.binds_by_stage.size())
                    ++rec.binds_by_stage[stage_index];
                rec.last_seen_frame = frame_index;
            }
        }
    }

    std::vector<SRVCensusRecord> SRVCensus::snapshot() const
    {
        std::vector<SRVCensusRecord> out;
        {
            std::lock_guard lock(mutex_);
            out.reserve(records_.size());
            for (const auto &kv : records_)
                out.push_back(kv.second);
        }
        std::sort(out.begin(), out.end(), [](const SRVCensusRecord &a, const SRVCensusRecord &b)
                  { return a.total_binds > b.total_binds; });
        return out;
    }

    std::size_t SRVCensus::record_count() const
    {
        std::lock_guard lock(mutex_);
        return records_.size();
    }

    SRVCensus &srv_census()
    {
        static SRVCensus c;
        return c;
    }

} // namespace shadingway::extraction
