// shadingway/pipeline/event_log.h
//
// Process-wide bounded ring buffer of observable events. Producers (render
// thread) push events via append(); consumers (instrumentation HTTP handlers)
// read snapshots starting at a given sequence number.
//
// Each event gets a monotonic 64-bit sequence number so polling clients can
// subscribe by storing the last-seen seq and asking "anything newer than X?"
// The ring is bounded; older events are overwritten silently, but the seq
// numbers continue monotonically so clients can detect missed events
// (consumer's last_seen + 1 < oldest_in_ring → "we missed N events").

#pragma once

#include "../ffxiv/known_hashes.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace shadingway::pipeline {

enum class EventKind : uint8_t {
    Unknown = 0,
    PipelineCreated,
    PipelineDestroyed,
    GroupHit,
    GroupMiss,
    Present,
    Note,
};

struct Event {
    uint64_t   seq         = 0;        // assigned by append()
    uint64_t   timestamp_us = 0;       // microseconds since addon start
    EventKind  kind        = EventKind::Unknown;
    uint32_t   hash        = 0;        // PipelineCreated/Destroyed, GroupHit, GroupMiss
    ffxiv::GroupId group   = ffxiv::GroupId::None; // GroupHit
    bool       is_compute  = false;    // PipelineCreated/Destroyed, GroupHit, GroupMiss
    uint64_t   frame_index = 0;        // Present, GroupHit, GroupMiss
    std::string note;                  // Note (free-form), or empty
};

class EventLog {
public:
    static constexpr std::size_t kCapacity = 1024;

    // Append a new event. Assigns the next sequence number and overwrites the
    // oldest entry if the ring is full. Thread-safe.
    uint64_t append(Event ev);

    // Returns events with seq strictly greater than `since_seq`, up to `limit`
    // entries. If the consumer's `since_seq` is older than the oldest entry
    // in the ring, returns the oldest available with a `missed` count set.
    struct Page {
        std::vector<Event> events;
        uint64_t latest_seq = 0;     // highest seq known to the log (whether returned or not)
        uint64_t missed = 0;         // events the consumer can't see anymore (lost to overwrite)
    };
    Page read_since(uint64_t since_seq, std::size_t limit = 256) const;

    // Returns the most recently assigned sequence number.
    uint64_t latest_seq() const;

    // Convenience producers.
    void note_pipeline_created(uint32_t hash, bool is_compute);
    void note_pipeline_destroyed(uint32_t hash, bool is_compute);
    void note_group_hit(uint32_t hash, ffxiv::GroupId group, bool is_compute, uint64_t frame_index);
    void note_group_miss(uint32_t hash, bool is_compute, uint64_t frame_index);
    void note_present(uint64_t frame_index);
    void note(std::string text);

private:
    uint64_t now_microseconds() const;

    mutable std::mutex mutex_;
    std::array<Event, kCapacity> ring_{};
    std::size_t head_ = 0;          // next write index
    std::size_t size_ = 0;          // how many entries currently in ring (<= kCapacity)
    std::atomic<uint64_t> next_seq_{1};
};

EventLog& event_log();

// Stable string accessors for JSON serialization.
const char* event_kind_name(EventKind k);

} // namespace shadingway::pipeline
