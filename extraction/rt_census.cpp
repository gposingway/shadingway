// shadingway/extraction/rt_census.cpp

#include "pch.h"
#include "rt_census.h"

#include <algorithm>

namespace shadingway::extraction {

void RTCensus::set_enabled(bool on) {
    enabled_.store(on, std::memory_order_release);
}

bool RTCensus::enabled() const {
    return enabled_.load(std::memory_order_acquire);
}

void RTCensus::note_bound(uint64_t resource_handle,
                          reshade::api::format fmt,
                          uint32_t width, uint32_t height,
                          uint32_t rt_index,
                          uint64_t frame_index) {
    if (!enabled_.load(std::memory_order_acquire)) return;
    if (resource_handle == 0) return;

    std::lock_guard lock(mutex_);
    auto it = records_.find(resource_handle);
    if (it == records_.end()) {
        // New resource. Enforce the cap before inserting.
        if (records_.size() >= kMaxRecords) {
            // Update last_seen for existing records, but reject new ones.
            // (Counters remain accurate for tracked resources; we simply
            // stop accumulating new ones.)
            return;
        }
        auto& rec = records_[resource_handle];
        rec.resource_handle  = resource_handle;
        rec.format           = fmt;
        rec.width            = width;
        rec.height           = height;
        rec.first_seen_frame = frame_index;
        rec.total_binds      = 1;
        if (rt_index < rec.binds_by_index.size()) rec.binds_by_index[rt_index] = 1;
        rec.last_seen_frame  = frame_index;
        return;
    }
    auto& rec = it->second;
    rec.total_binds += 1;
    if (rt_index < rec.binds_by_index.size()) {
        rec.binds_by_index[rt_index] += 1;
    }
    rec.last_seen_frame = frame_index;
}

bool RTCensus::capacity_reached() const {
    std::lock_guard lock(mutex_);
    return records_.size() >= kMaxRecords;
}

void RTCensus::reset() {
    std::lock_guard lock(mutex_);
    records_.clear();
}

std::vector<RTCensusRecord> RTCensus::snapshot() const {
    std::vector<RTCensusRecord> out;
    {
        std::lock_guard lock(mutex_);
        out.reserve(records_.size());
        for (const auto& kv : records_) out.push_back(kv.second);
    }
    std::sort(out.begin(), out.end(),
        [](const RTCensusRecord& a, const RTCensusRecord& b) {
            return a.total_binds > b.total_binds;
        });
    return out;
}

std::size_t RTCensus::record_count() const {
    std::lock_guard lock(mutex_);
    return records_.size();
}

RTCensus& rt_census() {
    static RTCensus c;
    return c;
}

} // namespace shadingway::extraction
