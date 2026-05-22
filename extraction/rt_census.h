// shadingway/extraction/rt_census.h
//
// Diagnostic accumulator for "every distinct render target seen, per MRT slot,
// over a session window." Intended for the albedo (and other unmapped G-buffer
// channel) hunt: once enabled, a brief gameplay sample will surface every RT
// resource bound at swap-chain resolution with color formats, ranked by how
// often it lands in each MRT slot. The user then probes the most promising
// (resource, slot) pair via /api/v1/extraction/probe.
//
// Disabled by default so it never costs cycles in production. Enable via:
//   POST /api/v1/diagnostics/rt-census/enable {"enabled": true}
//   ... gameplay window ...
//   GET  /api/v1/diagnostics/rt-census
//   POST /api/v1/diagnostics/rt-census/reset  (optional)

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <reshade.hpp>
#include <unordered_map>
#include <vector>

namespace shadingway::extraction {

// Per-RT, per-session aggregated record.
struct RTCensusRecord {
    uint64_t                    resource_handle = 0;
    reshade::api::format        format = reshade::api::format::unknown;
    uint32_t                    width  = 0;
    uint32_t                    height = 0;

    uint64_t                    total_binds = 0;
    std::array<uint64_t, 8>     binds_by_index{};  // MRT slot 0..7

    uint64_t                    first_seen_frame = 0;
    uint64_t                    last_seen_frame  = 0;
};

class RTCensus {
public:
    // Hard cap on tracked RTs. Above this, note_bound becomes a no-op for
    // any newly-seen resource (existing records still update their counters).
    // Protects against the diagnostic mode being left enabled across a long
    // session and accumulating unbounded state.
    static constexpr std::size_t kMaxRecords = 512;

    void set_enabled(bool on);
    bool enabled() const;
    bool capacity_reached() const;

    // Called by event_router for each RT view bound at slot rt_index. The
    // caller has already resolved the view to its underlying resource via
    // device->get_resource_from_view (cheap; nothing else to query for free
    // here). Format/dimensions come from device->get_resource_desc.
    void note_bound(uint64_t resource_handle,
                   reshade::api::format fmt,
                   uint32_t width, uint32_t height,
                   uint32_t rt_index,
                   uint64_t frame_index);

    // Drop all accumulated data. Stays enabled.
    void reset();

    // Returns a copy of every tracked RT, sorted by total_binds descending.
    // Caller can re-filter / re-sort for display.
    std::vector<RTCensusRecord> snapshot() const;

    std::size_t record_count() const;

private:
    mutable std::mutex                       mutex_;
    std::atomic<bool>                        enabled_{false};
    std::unordered_map<uint64_t, RTCensusRecord> records_;
};

RTCensus& rt_census();

} // namespace shadingway::extraction
