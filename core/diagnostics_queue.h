// shadingway/core/diagnostics_queue.h
//
// Mutex-based MPSC bounded queue for Phase 0 / Phase 1. Producers (ReShade event
// handlers and other callers running on render/UI threads) push messages; one
// consumer thread drains them. If the queue is full, push() drops the message
// and increments a counter - we never block the producer.
//
// This is deliberately conservative for v1. The queue is only exercised on
// preset-change and technique-toggle events (a few times per minute at most),
// so contention is irrelevant. Phase 5's heuristic probing path will introduce
// a lock-free SPSC variant before any high-frequency producer goes live.

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace shadingway::core
{

    template <typename T>
    class DiagnosticsQueue
    {
    public:
        explicit DiagnosticsQueue(std::size_t capacity)
            : capacity_(capacity), buffer_(capacity), head_(0), tail_(0), size_(0), dropped_(0), closed_(false) {}

        DiagnosticsQueue(const DiagnosticsQueue &) = delete;
        DiagnosticsQueue &operator=(const DiagnosticsQueue &) = delete;

        // Non-blocking push. Returns true on success, false if the queue is full
        // (in which case the dropped counter is incremented and the message is
        // discarded). The producer thread is never blocked.
        bool try_push(T value)
        {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (closed_)
                    return false;
                if (size_ == capacity_)
                {
                    dropped_.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
                buffer_[tail_] = std::move(value);
                tail_ = (tail_ + 1) % capacity_;
                ++size_;
            }
            cv_.notify_one();
            return true;
        }

        // Blocking pop with timeout. Returns std::nullopt if the queue is closed
        // and empty, or the timeout elapsed with no message available. Intended
        // for the single consumer thread.
        std::optional<T> pop(std::chrono::milliseconds timeout)
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (!cv_.wait_for(lock, timeout, [&]
                              { return size_ > 0 || closed_; }))
                return std::nullopt;
            if (size_ == 0)
                return std::nullopt; // closed and drained
            T value = std::move(buffer_[head_]);
            head_ = (head_ + 1) % capacity_;
            --size_;
            return value;
        }

        // Signal the consumer to wake up and exit once the queue drains.
        void close()
        {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                closed_ = true;
            }
            cv_.notify_all();
        }

        std::size_t dropped_count() const { return dropped_.load(std::memory_order_relaxed); }

        std::size_t approximate_size() const
        {
            std::lock_guard<std::mutex> lock(mutex_);
            return size_;
        }

    private:
        const std::size_t capacity_;
        std::vector<T> buffer_;
        std::size_t head_;
        std::size_t tail_;
        std::size_t size_;
        mutable std::mutex mutex_;
        std::condition_variable cv_;
        std::atomic<std::size_t> dropped_;
        bool closed_;
    };

} // namespace shadingway::core
