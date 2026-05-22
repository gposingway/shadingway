// shadingway/pipeline/event_log.cpp

#include "pch.h"
#include "event_log.h"

#include <chrono>

namespace shadingway::pipeline {

namespace {
const auto kStartTime = std::chrono::steady_clock::now();
}

uint64_t EventLog::now_microseconds() const {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - kStartTime).count();
}

uint64_t EventLog::append(Event ev) {
    ev.seq = next_seq_.fetch_add(1, std::memory_order_relaxed);
    ev.timestamp_us = now_microseconds();

    std::lock_guard<std::mutex> lock(mutex_);
    ring_[head_] = std::move(ev);
    head_ = (head_ + 1) % kCapacity;
    if (size_ < kCapacity) ++size_;
    return ring_[(head_ + kCapacity - 1) % kCapacity].seq;
}

uint64_t EventLog::latest_seq() const {
    return next_seq_.load(std::memory_order_relaxed) - 1;
}

EventLog::Page EventLog::read_since(uint64_t since_seq, std::size_t limit) const {
    Page page;
    std::lock_guard<std::mutex> lock(mutex_);
    page.latest_seq = next_seq_.load(std::memory_order_relaxed) - 1;
    if (size_ == 0) return page;

    // Oldest entry in the ring.
    const std::size_t oldest_idx = (size_ < kCapacity) ? 0 : head_;
    const uint64_t oldest_seq = ring_[oldest_idx].seq;
    if (since_seq + 1 < oldest_seq) {
        page.missed = oldest_seq - (since_seq + 1);
    }

    // Walk oldest -> newest, collecting events with seq > since_seq.
    for (std::size_t i = 0; i < size_ && page.events.size() < limit; ++i) {
        const std::size_t idx = (oldest_idx + i) % kCapacity;
        if (ring_[idx].seq > since_seq) {
            page.events.push_back(ring_[idx]);
        }
    }
    return page;
}

void EventLog::note_pipeline_created(uint32_t hash, bool is_compute) {
    Event ev;
    ev.kind = EventKind::PipelineCreated;
    ev.hash = hash;
    ev.is_compute = is_compute;
    append(std::move(ev));
}

void EventLog::note_pipeline_destroyed(uint32_t hash, bool is_compute) {
    Event ev;
    ev.kind = EventKind::PipelineDestroyed;
    ev.hash = hash;
    ev.is_compute = is_compute;
    append(std::move(ev));
}

void EventLog::note_group_hit(uint32_t hash, ffxiv::GroupId group, bool is_compute, uint64_t frame_index) {
    Event ev;
    ev.kind = EventKind::GroupHit;
    ev.hash = hash;
    ev.group = group;
    ev.is_compute = is_compute;
    ev.frame_index = frame_index;
    append(std::move(ev));
}

void EventLog::note_group_miss(uint32_t hash, bool is_compute, uint64_t frame_index) {
    Event ev;
    ev.kind = EventKind::GroupMiss;
    ev.hash = hash;
    ev.is_compute = is_compute;
    ev.frame_index = frame_index;
    append(std::move(ev));
}

void EventLog::note_present(uint64_t frame_index) {
    Event ev;
    ev.kind = EventKind::Present;
    ev.frame_index = frame_index;
    append(std::move(ev));
}

void EventLog::note(std::string text) {
    Event ev;
    ev.kind = EventKind::Note;
    ev.note = std::move(text);
    append(std::move(ev));
}

EventLog& event_log() {
    static EventLog log;
    return log;
}

const char* event_kind_name(EventKind k) {
    switch (k) {
        case EventKind::PipelineCreated:   return "pipeline_created";
        case EventKind::PipelineDestroyed: return "pipeline_destroyed";
        case EventKind::GroupHit:          return "group_hit";
        case EventKind::GroupMiss:         return "group_miss";
        case EventKind::Present:           return "present";
        case EventKind::Note:              return "note";
        case EventKind::Unknown:           break;
    }
    return "unknown";
}

} // namespace shadingway::pipeline
