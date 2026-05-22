// shadingway/pipeline/frame_stats.cpp

#include "pch.h"
#include "frame_stats.h"

namespace shadingway::pipeline {

namespace {

constexpr std::memory_order kRelax = std::memory_order_relaxed;

}

void FrameStats::note_draw() {
    draws_this_frame_.fetch_add(1, kRelax);
    draws_total_.fetch_add(1, kRelax);
}

void FrameStats::note_dispatch() {
    dispatches_this_frame_.fetch_add(1, kRelax);
    dispatches_total_.fetch_add(1, kRelax);
}

void FrameStats::note_pipeline_created() {
    pipelines_created_total_.fetch_add(1, kRelax);
}

void FrameStats::note_pipeline_destroyed() {
    pipelines_destroyed_total_.fetch_add(1, kRelax);
}

void FrameStats::note_group_hit(ffxiv::GroupId group) {
    const auto i = static_cast<std::size_t>(group);
    if (i >= kGroupCount) return;
    group_hits_total_[i].fetch_add(1, kRelax);
    group_hits_this_frame_[i].fetch_add(1, kRelax);
}

void FrameStats::note_miss(uint32_t hash, bool is_compute) {
    const uint64_t frame = frame_index_.load(kRelax);
    std::lock_guard<std::mutex> lock(miss_ring_mutex_);
    miss_ring_[miss_ring_head_] = RecentMissEntry{ hash, frame, is_compute };
    miss_ring_head_ = (miss_ring_head_ + 1) % kRecentMissCapacity;
    if (miss_ring_size_ < kRecentMissCapacity) ++miss_ring_size_;
}

void FrameStats::note_present() {
    frame_index_.fetch_add(1, kRelax);
    draws_this_frame_.store(0, kRelax);
    dispatches_this_frame_.store(0, kRelax);
    for (auto& slot : group_hits_this_frame_) slot.store(0, kRelax);
}

FrameStatsSnapshot FrameStats::snapshot() const {
    FrameStatsSnapshot s;
    s.frame_index               = frame_index_.load(kRelax);
    s.draws_this_frame          = draws_this_frame_.load(kRelax);
    s.dispatches_this_frame     = dispatches_this_frame_.load(kRelax);
    s.draws_total               = draws_total_.load(kRelax);
    s.dispatches_total          = dispatches_total_.load(kRelax);
    s.pipelines_created_total   = pipelines_created_total_.load(kRelax);
    s.pipelines_destroyed_total = pipelines_destroyed_total_.load(kRelax);
    for (std::size_t i = 0; i < kGroupCount; ++i) {
        s.group_hits_total[i]      = group_hits_total_[i].load(kRelax);
        s.group_hits_this_frame[i] = group_hits_this_frame_[i].load(kRelax);
    }
    return s;
}

std::vector<RecentMissEntry> FrameStats::recent_misses() const {
    std::vector<RecentMissEntry> out;
    std::lock_guard<std::mutex> lock(miss_ring_mutex_);
    out.reserve(miss_ring_size_);
    // Iterate from oldest to newest.
    const std::size_t start = (miss_ring_size_ < kRecentMissCapacity)
        ? 0
        : miss_ring_head_;
    for (std::size_t i = 0; i < miss_ring_size_; ++i) {
        const std::size_t idx = (start + i) % kRecentMissCapacity;
        out.push_back(miss_ring_[idx]);
    }
    return out;
}

void FrameStats::clear() {
    frame_index_.store(0, kRelax);
    draws_this_frame_.store(0, kRelax);
    dispatches_this_frame_.store(0, kRelax);
    draws_total_.store(0, kRelax);
    dispatches_total_.store(0, kRelax);
    pipelines_created_total_.store(0, kRelax);
    pipelines_destroyed_total_.store(0, kRelax);
    for (auto& slot : group_hits_total_)      slot.store(0, kRelax);
    for (auto& slot : group_hits_this_frame_) slot.store(0, kRelax);
    std::lock_guard<std::mutex> lock(miss_ring_mutex_);
    miss_ring_head_ = 0;
    miss_ring_size_ = 0;
}

FrameStats& frame_stats() {
    static FrameStats stats;
    return stats;
}

} // namespace shadingway::pipeline
