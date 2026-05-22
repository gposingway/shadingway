// shadingway/extraction/srv_census.h
//
// Diagnostic accumulator mirroring rt_census but for the SRV side: per
// (resource, group, stage, slot) tuples, count how often the resource is
// sampled by classified-group shaders. Combined with rt_census, gives a
// full read/write graph — "this resource is written to RT2 by Normals
// shaders 1.2M times, then sampled by Lighting shaders at pixel SRV slot 7
// 800K times." That's the path to albedo discovery.
//
// Opt-in (default off). When enabled, the cost is paid on every draw/dispatch
// of a classified-group shader (typically thousands per frame in busy scenes),
// so it's not always-on like the per-handler metrics.

#pragma once

#include "../ffxiv/known_hashes.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <reshade.hpp>
#include <unordered_map>
#include <vector>

namespace shadingway::pipeline { struct CommandListState; }

namespace shadingway::extraction {

struct SRVCensusRecord {
    uint64_t                                       resource_handle = 0;
    reshade::api::format                           format = reshade::api::format::unknown;
    uint32_t                                       width  = 0;
    uint32_t                                       height = 0;

    uint64_t                                       total_binds = 0;

    // Indexed by [ffxiv::GroupId] in numeric order — same convention as
    // frame_stats::group_hits_total.
    std::array<uint64_t, static_cast<std::size_t>(ffxiv::GroupId::Count)> binds_by_group{};

    // Indexed by [stage_index]; 6 stages (vertex..compute) — see
    // pipeline::descriptor_tracking::kStageCount.
    std::array<uint64_t, 6> binds_by_stage{};

    uint64_t                                       first_seen_frame = 0;
    uint64_t                                       last_seen_frame  = 0;
};

class SRVCensus {
public:
    // Cap on tracked resources. SRVs are more numerous than RTs, but we
    // expect only a small handful to be actively sampled per frame.
    static constexpr std::size_t kMaxRecords = 1024;

    void set_enabled(bool on);
    bool enabled() const;
    bool capacity_reached() const;
    void reset();

    // Called from on_draw and on_dispatch when the active shader's group is
    // classified. Walks the cmd_list's bound_tables for the relevant stage,
    // queries descriptor_tracker for each slot, records the resource.
    //
    // For each non-null SRV bound, queries the resource_desc to capture
    // format/dimensions (cheap for already-tracked resources; the first
    // bind pays the device->get_resource_desc cost).
    void note_at_event(reshade::api::device* dev,
                      const pipeline::CommandListState& state,
                      std::size_t stage_index,
                      ffxiv::GroupId group,
                      uint64_t frame_index);

    std::vector<SRVCensusRecord> snapshot() const;
    std::size_t                  record_count() const;

private:
    mutable std::mutex mutex_;
    std::atomic<bool>  enabled_{false};
    std::unordered_map<uint64_t, SRVCensusRecord> records_;
};

SRVCensus& srv_census();

} // namespace shadingway::extraction
