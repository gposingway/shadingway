// shadingway/pipeline/frame_budget.cpp

#include "pch.h"
#include "frame_budget.h"

namespace shadingway::pipeline {

FrameBudget::FrameBudget(int max_per_grant) : max_per_grant_(max_per_grant) {}

void FrameBudget::grant() {
    {
        std::lock_guard lock(mutex_);
        if (closed_) return;
        tokens_ = max_per_grant_;
    }
    cv_.notify_all();
}

bool FrameBudget::acquire_for(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    if (!cv_.wait_for(lock, timeout, [&] { return tokens_ > 0 || closed_; })) {
        return false; // timeout
    }
    if (closed_) return false;
    --tokens_;
    return true;
}

void FrameBudget::close() {
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
    }
    cv_.notify_all();
}

void FrameBudget::open() {
    std::lock_guard lock(mutex_);
    closed_ = false;
}

} // namespace shadingway::pipeline
