// shadingway/pipeline/frame_stats.h
//
// Process-wide atomic counters for diagnostic observation. Hit-by-group
// counts let us see whether the Layer 1 hash table is matching reality.
// Recent-miss ring lets us spot what FFXIV is rendering that we don't know
// about (the leading indicator of "REST-FFXIV INI has drifted").
//
// All operations are lock-free atomic - safe to call from the render thread
// without measurable cost.

#pragma once

#include "../ffxiv/known_hashes.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace shadingway::pipeline
{

    struct FrameStatsSnapshot
    {
        uint64_t frame_index = 0; // monotonic; increments on reshade_present
        uint64_t draws_this_frame = 0;
        uint64_t dispatches_this_frame = 0;
        uint64_t draws_total = 0; // since addon load
        uint64_t dispatches_total = 0;
        uint64_t pipelines_created_total = 0;
        uint64_t pipelines_destroyed_total = 0;
        std::array<uint64_t, static_cast<size_t>(ffxiv::GroupId::Count)> group_hits_total{};
        std::array<uint64_t, static_cast<size_t>(ffxiv::GroupId::Count)> group_hits_this_frame{};
    };

    struct RecentMissEntry
    {
        uint32_t hash;
        uint64_t frame_index;
        bool is_compute;
    };

    class FrameStats
    {
    public:
        // Render-thread mutators (hot path) - all O(1) atomic ops.
        void note_draw();
        void note_dispatch();
        void note_pipeline_created();
        void note_pipeline_destroyed();
        void note_group_hit(ffxiv::GroupId group);
        void note_miss(uint32_t hash, bool is_compute);
        void note_present(); // resets per-frame counters; called by reshade_present handler

        // Reader helpers (cold path).
        FrameStatsSnapshot snapshot() const;
        std::vector<RecentMissEntry> recent_misses() const;

        // Manual reset (POST /api/v1/pipeline/clear-stats).
        void clear();

        static constexpr std::size_t kRecentMissCapacity = 64;

    private:
        static constexpr std::size_t kGroupCount = static_cast<size_t>(ffxiv::GroupId::Count);

        std::atomic<uint64_t> frame_index_{0};
        std::atomic<uint64_t> draws_this_frame_{0};
        std::atomic<uint64_t> dispatches_this_frame_{0};
        std::atomic<uint64_t> draws_total_{0};
        std::atomic<uint64_t> dispatches_total_{0};
        std::atomic<uint64_t> pipelines_created_total_{0};
        std::atomic<uint64_t> pipelines_destroyed_total_{0};
        std::array<std::atomic<uint64_t>, kGroupCount> group_hits_total_{};
        std::array<std::atomic<uint64_t>, kGroupCount> group_hits_this_frame_{};

        // Recent-miss ring (bounded; oldest overwritten).
        mutable std::mutex miss_ring_mutex_;
        std::array<RecentMissEntry, kRecentMissCapacity> miss_ring_{};
        std::size_t miss_ring_head_ = 0;
        std::size_t miss_ring_size_ = 0;
    };

    // Process-wide singleton.
    FrameStats &frame_stats();

} // namespace shadingway::pipeline
