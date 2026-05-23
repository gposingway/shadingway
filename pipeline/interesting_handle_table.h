// shadingway/pipeline/interesting_handle_table.h
//
// Lock-free fixed-size set of "interesting" 64-bit handles. Replaces the
// v0.16.4 `std::atomic<std::shared_ptr<std::unordered_set<uint64_t>>>` -
// MSVC's atomic<shared_ptr> uses an internal spinlock array (`_Atomic_lock_flags`)
// that costs ~200-500 ns per load even uncontended, and shares spinlock
// buckets across unrelated atomics via address hash, producing surprise
// false-contention. At our call rates (5M+ unmap callbacks per session)
// that overhead dominates the hot path.
//
// This table:
//   * 64 slots of `std::atomic<uint64_t>` (~512 bytes, 8 cache lines).
//   * `contains(h)` = 64 relaxed atomic loads with early-exit on match. ~5-15 ns
//     on hot cache.
//   * `insert(h)` = linear-probe CAS. Rare (only ~5-50 distinct handles ever).
//   * No spinlock, no ref-count work, no false sharing.
//
// Trade-off: small bounded capacity. If FFXIV ever needs more than 64
// interesting handles concurrently (unlikely for CB resources), inserts
// silently drop. The `dropped_inserts_` counter surfaces this so we'd
// notice in diagnostics rather than mysteriously miss captures.

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace shadingway::pipeline
{

    class InterestingHandleTable
    {
    public:
        static constexpr std::size_t kSize = 64;

        // Hot path. Returns true if `handle` is currently tracked. Lock-free.
        // Relaxed memory order: we tolerate seeing a slightly-stale view (a
        // very recent insert from another thread might not yet be visible).
        //
        // Early-exit at first zero slot. Combined with compact insertion
        // (always claim the lowest-index free slot), this means the scan stops
        // at the watermark of live entries, not at kSize. With 5 live entries
        // the typical scan is ~5 atomic loads (~25 ns), not 64 (~320 ns).
        bool contains(uint64_t handle) const noexcept
        {
            if (handle == 0)
                return false;
            for (std::size_t i = 0; i < kSize; ++i)
            {
                const auto h = slots_[i].load(std::memory_order_relaxed);
                if (h == handle)
                    return true;
                if (h == 0)
                    return false;
            }
            return false;
        }

        // Variant that returns the slot index (for callers that want to update
        // per-handle side state - see try_claim_frame). -1 if not found.
        int find_index(uint64_t handle) const noexcept
        {
            if (handle == 0)
                return -1;
            for (std::size_t i = 0; i < kSize; ++i)
            {
                const auto h = slots_[i].load(std::memory_order_relaxed);
                if (h == handle)
                    return static_cast<int>(i);
                if (h == 0)
                    return -1;
            }
            return -1;
        }

        // v0.16.9 - per-resource per-frame publish throttle. FFXIV maps/unmaps
        // each CB resource thousands of times per frame, but a ReShade uniform
        // only needs to see the latest value once per frame. After the first
        // call in a given frame succeeds (CAS bumps last_publish_frame_), all
        // subsequent calls for the same slot in the same frame fail and return
        // false - caller short-circuits without doing the publish work.
        //
        // Returns true iff the caller is the first to publish this slot in
        // `frame`. The CAS is the only synchronization; ~5-15 ns either way.
        bool try_claim_frame(int slot_idx, uint64_t frame) noexcept
        {
            if (slot_idx < 0 || slot_idx >= static_cast<int>(kSize))
                return false;
            auto cur = last_publish_frame_[slot_idx].load(std::memory_order_relaxed);
            if (cur >= frame)
                return false;
            // CAS: only one publisher per (slot, frame) wins.
            return last_publish_frame_[slot_idx].compare_exchange_strong(
                cur, frame,
                std::memory_order_acq_rel,
                std::memory_order_relaxed);
        }

        // Insert `handle` if not already present. Idempotent. Single-flight per
        // handle: if multiple threads try to insert the same handle concurrently,
        // only one CAS succeeds; the rest detect the existing entry and bail.
        //
        // Single-pass: walk the table once. If we see `handle` already present
        // → done. If we see a zero → try to claim it via CAS. CAS failure means
        // another thread filled this slot meanwhile; resume probing from here.
        void insert(uint64_t handle) noexcept
        {
            if (handle == 0)
                return;
            for (std::size_t i = 0; i < kSize; ++i)
            {
                const auto h = slots_[i].load(std::memory_order_acquire);
                if (h == handle)
                    return; // already inserted
                if (h == 0)
                {
                    uint64_t expected = 0;
                    if (slots_[i].compare_exchange_strong(
                            expected, handle,
                            std::memory_order_acq_rel,
                            std::memory_order_acquire))
                    {
                        inserts_.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                    // CAS failed; `expected` now holds the racing winner's value.
                    if (expected == handle)
                        return;
                    // Else this slot has another handle now - fall through to next i.
                }
            }
            dropped_inserts_.fetch_add(1, std::memory_order_relaxed);
        }

        // Removes `handle`. NOT CURRENTLY CALLED. Note that erasing breaks the
        // compact-watermark invariant that `contains()` and `insert()` rely on:
        // a zero hole punched in the middle of live entries causes both to
        // early-exit too soon. If you start calling erase(), update the lookup
        // paths to either swap-with-last or use a tombstone sentinel.
        void erase(uint64_t handle) noexcept
        {
            if (handle == 0)
                return;
            for (std::size_t i = 0; i < kSize; ++i)
            {
                uint64_t expected = handle;
                if (slots_[i].compare_exchange_strong(
                        expected, uint64_t{0},
                        std::memory_order_acq_rel,
                        std::memory_order_relaxed))
                {
                    return;
                }
            }
        }

        // Diagnostics - non-load-bearing.
        std::size_t count() const noexcept
        {
            std::size_t n = 0;
            for (std::size_t i = 0; i < kSize; ++i)
            {
                if (slots_[i].load(std::memory_order_relaxed) != 0)
                    ++n;
            }
            return n;
        }
        uint64_t inserts() const noexcept { return inserts_.load(std::memory_order_relaxed); }
        uint64_t dropped_inserts() const noexcept { return dropped_inserts_.load(std::memory_order_relaxed); }

        // Reset - used when the device tears down. Not thread-safe vs. concurrent
        // inserts; intended to be called from the cold path only.
        void clear() noexcept
        {
            for (auto &s : slots_)
                s.store(0, std::memory_order_release);
            for (auto &f : last_publish_frame_)
                f.store(0, std::memory_order_release);
        }

        // Diagnostics: bump the throttle-skip counter (caller invokes when
        // try_claim_frame returns false, i.e. the publish was throttled).
        void note_skipped_publish() noexcept
        {
            skipped_publishes_.fetch_add(1, std::memory_order_relaxed);
        }
        uint64_t skipped_publishes() const noexcept
        {
            return skipped_publishes_.load(std::memory_order_relaxed);
        }

    private:
        // 8 cache lines of atomic slots. Aligned so the array starts on a
        // cache-line boundary; consecutive slots share a line (8 per line) but
        // that's fine - we read all 64 sequentially so they all hit anyway.
        alignas(64) std::array<std::atomic<uint64_t>, kSize> slots_{};
        // Parallel array: last frame index in which slot[i] published. Used by
        // try_claim_frame() to gate per-frame publish-once semantics.
        alignas(64) std::array<std::atomic<uint64_t>, kSize> last_publish_frame_{};
        std::atomic<uint64_t> inserts_{0};
        std::atomic<uint64_t> dropped_inserts_{0};
        std::atomic<uint64_t> skipped_publishes_{0};
    };

} // namespace shadingway::pipeline
