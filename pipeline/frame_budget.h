// shadingway/pipeline/frame_budget.h
//
// A token-bucket-style rate limiter for "X operations per ReShade present."
// On each present, `grant()` is called; tokens are reset to the configured
// max. Consumer threads call `acquire_for(timeout)` which blocks until a
// token is available or the deadline elapses. If `grant()` is never called
// (e.g., ResolutionController is in Layer1Only mode), consumers idle.
//
// Used by the Hashing stage to enforce the user-specified "feathertouch"
// budget of 5 shaders processed per frame.

#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>

namespace shadingway::pipeline {

class FrameBudget {
public:
    explicit FrameBudget(int max_per_grant);

    // Reset tokens to max_per_grant. Wakes any consumers waiting on acquire.
    // Unused tokens from a previous grant are discarded (we do not accumulate).
    void grant();

    // Block until a token is available or `timeout` elapses. Returns true
    // on token acquired, false on timeout or close.
    bool acquire_for(std::chrono::milliseconds timeout);

    // Wake all consumers; subsequent acquire calls return false.
    void close();

    // Re-open after close.
    void open();

    int max_per_grant() const { return max_per_grant_; }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    const int max_per_grant_;
    int tokens_ = 0;
    bool closed_ = false;
};

} // namespace shadingway::pipeline
