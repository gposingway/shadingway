// shadingway/extraction/constant_extraction.h
//
// Runtime capture and ReShade-uniform exposure for promoted constants.
//
// Architecture (v0.16.4 - surface-based, lock-free hot path):
//
//   producer (DX11 callback thread, on_unmap_buffer_region):
//      ↓ filter: is res.handle in interesting_handles_?  (atomic shared_ptr<set>)
//      ↓ find: which mapped_slots_ entry tracks this resource?  (small atomic array)
//      ↓ publish: ConstantSurface::publish(bytes)  (seqlock, ~50 ns, no mutex)
//
//   consumer (ReShade present, /api/v1/constants, overlay panel):
//      ↓ for each tracked constant: ConstantSurface::read(bytes)  (~50 ns, no mutex)
//      ↓ push_uniform to ReShade  (only on_present)
//
// The shared `mutex_` is GONE from the hot path. The only synchronisation
// is:
//   * Atomic seq counters inside each ConstantSurface (lock-free seqlock).
//   * Atomic-CAS slot claim/release in the small fixed-size mapped_slots_ array.
//   * Atomic shared_ptr swap for the immutable ConstantTable + interesting set
//     (rebuilt on promotion/demotion; readers grab a snapshot in ~10 ns).
//
// .fx side pattern (unchanged):
//
//   uniform float4x4 g_View < source = "shadingway:g_View"; >;

#pragma once

#include "matrix_classifier.h"
#include "../pipeline/constant_discovery.h"
#include "../pipeline/constant_surface.h"
#include "../pipeline/interesting_handle_table.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <reshade.hpp>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace shadingway::extraction
{

    // Per-constant runtime entry inside the immutable ConstantTable snapshot.
    // The mutable surface (bytes + seq counters) lives in a separate parallel
    // array so the table itself can stay immutable.
    struct ConstantEntry
    {
        pipeline::DiscoveredConstant descriptor;
        std::vector<reshade::api::effect_uniform_variable> bound_uniforms;
    };

    // Immutable table of promoted constants. Rebuilt and atomic-swapped on
    // promotion / demotion / effect-runtime reload. Readers grab a raw pointer
    // and iterate without locking.
    //
    // Surfaces use shared_ptr ownership so multiple ConstantTables (the current
    // one + retired ones still observed via cached pointers by mid-flight
    // readers) can hold the same surface. A given constant's surface persists
    // across resyncs - that's load-bearing because hot-path publishers might
    // be mid-write through a surface that the resync would otherwise move.
    struct ConstantTable
    {
        std::vector<ConstantEntry> entries;
        std::vector<std::shared_ptr<pipeline::ConstantSurface>> surfaces;
    };

    // Snapshot returned to overlay / API. Same data shape as before; the
    // production hot path no longer materialises full ConstantSlot structures.
    struct ConstantSlotSnapshot
    {
        pipeline::DiscoveredConstant descriptor;
        std::vector<uint8_t> latest_value;
        std::vector<reshade::api::effect_uniform_variable> bound_uniforms;
        uint64_t capture_count = 0;
        uint64_t torn_reads = 0;
    };

    class ConstantExtraction
    {
    public:
        void on_init_device(reshade::api::device *);
        void on_destroy_device(reshade::api::device *);
        void on_init_effect_runtime(reshade::api::effect_runtime *);
        void on_destroy_effect_runtime(reshade::api::effect_runtime *);
        void on_reload_effects(reshade::api::effect_runtime *);

        // Sync the active tracking set with constant_discovery().list_promoted().
        // Rebuilds the immutable ConstantTable and atomic-swaps it in. Cheap
        // enough to call on every effect-runtime reload; reentrant-safe.
        void resync_tracked_constants();

        // Hook entry points - wired from event_router.
        void on_map_buffer_region(reshade::api::device *dev,
                                  reshade::api::resource res,
                                  uint64_t offset, uint64_t size,
                                  reshade::api::map_access access,
                                  void **data);
        void on_unmap_buffer_region(reshade::api::device *dev,
                                    reshade::api::resource res);
        void on_update_buffer_region(reshade::api::device *dev,
                                     const void *data,
                                     reshade::api::resource res,
                                     uint64_t offset, uint64_t size);

        // Hook from push_descriptors. When a constant_buffer descriptor write
        // targets a slot that one of our tracked constants lives in, the
        // bound resource handle is added to interesting_handles_. Lock-free
        // fast path: hashes the candidate handle, checks set, returns if
        // already known. Cost ~50 ns when uninteresting.
        void note_cb_descriptor_write(uint32_t slot, uint64_t resource_handle);

        // Per-frame: read surfaces, push captured byte data into ReShade uniforms.
        void on_present(uint64_t frame_index);

        // Diagnostics
        struct Snapshot
        {
            std::vector<ConstantSlotSnapshot> slots;
            std::size_t mapped_resources_tracked = 0;
            std::size_t interesting_handles_count = 0;
            uint64_t unmap_publishes_total = 0;
            uint64_t torn_reads_total = 0;
        };
        Snapshot snapshot() const;

        // v0.21 — shape learning surface.
        //
        // current_fingerprint: snapshot the accumulator for a given
        // canonical_name. Returns nullopt if no samples have been
        // accumulated (e.g. constant isn't matrix-shaped or never
        // observed since the last reset). Threadsafe.
        std::optional<ShapeFingerprint> current_fingerprint(const std::string& canonical_name) const;

        // Force-attribute an alias to a Shadingway-promoted constant.
        // Captures the constant's current accumulator fingerprint as
        // ManualTeach, calls rest_alias_registry().upsert_shape and
        // promote_candidate. Returns false if the canonical_name isn't
        // in the catalog or isn't matrix-shaped.
        bool teach_alias(const std::string& rest_name, const std::string& canonical_name);

        // Score every matrix-shaped promoted constant against an
        // alias's stored fingerprint. Returns (canonical_name, score)
        // pairs sorted by score descending. Used by
        // /api/v1/extraction/aliases/shape-candidates for diagnostics.
        struct ShapeCandidate {
            std::string canonical_name;
            float       score = 0.0f;
        };
        std::vector<ShapeCandidate> shape_candidates_for(const std::string& rest_name) const;

    private:
        // Fixed-size lock-free table of active maps. DX11's immediate context
        // rarely has more than a handful of buffers mapped simultaneously; 16
        // slots is comfortable headroom. Each slot is claimed via CAS on map
        // and released via CAS on unmap. Lookup is linear-probe over 16
        // entries, ~50 ns.
        static constexpr std::size_t kMappedSlotCount = 16;
        struct MappedSlot
        {
            std::atomic<uint64_t> handle{0}; // 0 = free
            std::atomic<uint64_t> ptr{0};
            uint64_t map_offset = 0;
            uint64_t map_size = 0;
        };

        // Claims a free slot (sets handle, returns slot index). Returns -1 if
        // the table is full (drop the entry - we'll catch it next frame).
        int claim_mapped_slot(uint64_t handle, void *ptr,
                              uint64_t offset, uint64_t size) noexcept;
        // Looks up the slot for a handle. Returns -1 if not tracked.
        int find_mapped_slot(uint64_t handle) const noexcept;
        // Releases a slot (CAS handle → 0).
        void release_mapped_slot(int slot) noexcept;

        // Publishes captured bytes to all matching ConstantSurfaces.
        void publish_constants(const ConstantTable &table,
                               const void *base,
                               uint64_t map_offset,
                               uint64_t map_size) noexcept;

        // v0.16.9 - install a new immutable table. Holds the shared_ptr in
        // retired_tables_ so the raw pointer in table_ never dangles; stores
        // the raw pointer atomically for hot-path readers.
        void install_table(std::shared_ptr<const ConstantTable> rebuilt);

        // Raw-pointer accessor. Returned pointer remains valid for the lifetime
        // of the addon (we retain shared_ptr ownership of every table that ever
        // existed in retired_tables_).
        const ConstantTable *current_table_raw() const noexcept;

        // Hot-path storage:
        //   - `tracked_cb_slots_` is a 32-bit mask of CB slots that any
        //     tracked constant lives in. Updated by resync_tracked_constants()
        //     (cold path). Checked by note_cb_descriptor_write() (called from
        //     every push_descriptors of type constant_buffer) - single atomic
        //     load + bit test (~2 ns) to decide whether to bother inserting.
        //     Stops `interesting_handles_` from bloating with CB resources
        //     bound to slots no tracked constant could ever read from.
        //   - `interesting_handles_` is a fixed-size lock-free atomic table.
        //     Read by every map/unmap callback. With the slot filter above,
        //     this holds only ~5-10 distinct CB resources per session, so
        //     contains() early-exits within ~5 atomic loads (~25 ns).
        //   - `table_` is now a RAW atomic pointer (v0.16.9). The previous
        //     atomic<shared_ptr<>> implementation paid MSVC's spinlock-array
        //     cost on every load (~200-500 ns). Now: ~5 ns. Old tables stay
        //     alive in retired_tables_ for the addon lifetime so readers never
        //     see a dangling pointer.
        std::atomic<uint32_t> tracked_cb_slots_{0};
        pipeline::InterestingHandleTable interesting_handles_;
        std::atomic<const ConstantTable *> table_{nullptr};
        mutable std::mutex retired_tables_mutex_;
        std::vector<std::shared_ptr<const ConstantTable>> retired_tables_;

        std::array<MappedSlot, kMappedSlotCount> mapped_slots_;
        std::atomic<uint32_t> mapped_count_{0};

        // Light synchronisation only on the cold paths (resync, reload).
        mutable std::mutex cold_path_mutex_;

        std::atomic<reshade::api::device *> device_{nullptr};
        std::atomic<reshade::api::effect_runtime *> runtime_{nullptr};
        std::atomic<uint64_t> frame_index_{0};
        std::atomic<uint64_t> unmap_publishes_total_{0};

        // v0.21 — shape-learning state.
        //
        // accumulators_: matrix-shaped promoted constants → running
        // statistics for fingerprint computation. Keyed by
        // canonical_name. Mutated from on_present (ReShade thread)
        // under accumulator_mutex_; read by API endpoints under shared
        // lock. Cheap (one SampleAccumulator per promoted matrix —
        // typically <10 entries).
        mutable std::shared_mutex                       accumulator_mutex_;
        std::unordered_map<std::string, SampleAccumulator> accumulators_;

        // The K=60 frame cadence for the learning pass. on_present
        // executes the pass when frame_index % kLearnPassPeriod == 0.
        static constexpr uint64_t kLearnPassPeriod = 60;

        // Internal helpers (defined in .cpp).
        void run_learn_pass(reshade::api::effect_runtime* rt);
        // Source of truth: read the latest captured bytes for a given
        // canonical_name into a 16-float buffer. Returns false if the
        // constant isn't in the table or isn't matrix-shaped.
        bool read_matrix_bytes(const std::string& canonical_name,
                               float out_floats[kMaxMatrixCells],
                               uint32_t& out_rows, uint32_t& out_cols) const;
    };

    ConstantExtraction &constant_extraction();

} // namespace shadingway::extraction
