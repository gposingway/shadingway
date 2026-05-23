// shadingway/pipeline/constant_surface.h
//
// Lock-free "latest value" primitive for constant capture.
//
// Producer thread: the DX11 callback thread executing on_unmap_buffer_region.
// Consumer threads: on_present (publishes uniforms), HTTP /api/v1/constants,
//                   the overlay's Constants panel.
//
// Pattern: classic seqlock. The producer writes:
//   1. seq.fetch_add(1)  → seq is now odd (write-in-progress)
//   2. memcpy bytes
//   3. seq.fetch_add(1)  → seq is now even (stable)
// The consumer reads:
//   1. s1 = seq.load()
//   2. if (s1 & 1) retry (writer mid-update)
//   3. memcpy bytes
//   4. s2 = seq.load()
//   5. if (s1 != s2) retry (torn read; writer ran during step 3)
//
// On x86, acquire/release are essentially free - the seqlock costs ~50 ns
// publish, ~50 ns read, and avoids any mutex contention. The producer never
// blocks; the consumer only retries on torn reads, which require the writer
// to fire during the read window (microsecond-scale collision probability
// at our access rates).
//
// Storage: kMaxBytes (default 64) inline. All current FFXIV constants fit
// within 64 bytes (the largest is 4×4×float = 64 bytes). Larger constants
// would need a heap-allocated variant; not needed today.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || defined(__x86_64__)
#include <emmintrin.h> // _mm_pause
#define SHADINGWAY_CPU_PAUSE() _mm_pause()
#else
#define SHADINGWAY_CPU_PAUSE() ((void)0)
#endif

namespace shadingway::pipeline
{

    class ConstantSurface
    {
    public:
        static constexpr std::size_t kMaxBytes = 64;

        // Producer side. Single producer expected (DX11 callback thread). Concurrent
        // producers would still be safe but the "latest" value becomes ambiguous -
        // FFXIV's DX11 immediate context is the only writer in practice.
        void publish(const void *src, std::size_t n) noexcept
        {
            if (n > kMaxBytes)
                n = kMaxBytes;
            seq_.fetch_add(1, std::memory_order_acq_rel); // odd → write in progress
            size_.store(static_cast<uint32_t>(n), std::memory_order_relaxed);
            std::memcpy(bytes_, src, n);
            seq_.fetch_add(1, std::memory_order_release); // even → stable
            publishes_.fetch_add(1, std::memory_order_relaxed);
        }

        // Consumer side. `dst` must point to at least kMaxBytes of writable
        // memory. Returns the number of bytes copied (0 if no value has been
        // published yet). Retries on torn reads with a CPU-pause backoff.
        std::size_t read(void *dst) const noexcept
        {
            for (;;)
            {
                const uint64_t s1 = seq_.load(std::memory_order_acquire);
                if (s1 == 0)
                    return 0; // never published
                if (s1 & 1u)
                {
                    SHADINGWAY_CPU_PAUSE();
                    continue;
                }
                const std::size_t n = size_.load(std::memory_order_relaxed);
                std::memcpy(dst, bytes_, n);
                const uint64_t s2 = seq_.load(std::memory_order_acquire);
                if (s1 == s2)
                    return n;
                torn_reads_.fetch_add(1, std::memory_order_relaxed);
                SHADINGWAY_CPU_PAUSE();
            }
        }

        // Statistics - non-load-bearing, useful for diagnosing contention.
        uint64_t publishes() const noexcept { return publishes_.load(std::memory_order_relaxed); }
        uint64_t torn_reads() const noexcept { return torn_reads_.load(std::memory_order_relaxed); }
        uint64_t seq() const noexcept { return seq_.load(std::memory_order_relaxed); }

    private:
        // One full cache line per surface. Avoids false sharing when many
        // surfaces sit in a contiguous array and different threads publish
        // to neighbours.
        alignas(64) std::atomic<uint64_t> seq_{0};
        std::atomic<uint32_t> size_{0};
        uint8_t bytes_[kMaxBytes] = {};
        mutable std::atomic<uint64_t> torn_reads_{0};
        std::atomic<uint64_t> publishes_{0};
    };

    static_assert(alignof(ConstantSurface) == 64,
                  "ConstantSurface must be cache-line aligned to avoid false sharing");

} // namespace shadingway::pipeline
