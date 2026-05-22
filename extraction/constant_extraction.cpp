// shadingway/extraction/constant_extraction.cpp
//
// See header for the architectural commentary. The hot path
// (on_map_buffer_region / on_unmap_buffer_region) is mutex-free:
//
//   on_unmap (the 19.8 µs/call bottleneck pre-v0.16.4):
//     1. atomic load interesting_handles_ snapshot          (~10 ns)
//     2. set::contains(res.handle)                          (~30 ns)
//        ↳ miss (99% of unmaps): return
//     3. linear-probe mapped_slots_ for matching handle     (~50 ns)
//     4. atomic load table_ snapshot                        (~10 ns)
//     5. for each tracked constant: ConstantSurface::publish (~50 ns each)
//     6. release the mapped slot via CAS                    (~10 ns)
//
//   Total for an interesting unmap: ~5 × 50 ns + overhead ≈ 300-500 ns
//   Total for a non-interesting unmap (99%): ~50 ns

#include "pch.h"
#include "constant_extraction.h"

#include "../core/logging.h"
#include "../pipeline/constant_surface.h"

#include <algorithm>
#include <cstring>
#include <format>

namespace shadingway::extraction {

namespace {

constexpr const char* kSourcePrefix     = "shadingway:";
constexpr std::size_t kSourcePrefixLen  = 11;

std::size_t bytes_for_tuple(const pipeline::ConstantTuple& t) {
    if (t.size_bytes > 0) return t.size_bytes;
    std::size_t per = 0;
    switch (t.base_type) {
        case pipeline::CbVarBase::Float:
        case pipeline::CbVarBase::Int:
        case pipeline::CbVarBase::UInt:  per = 4; break;
        case pipeline::CbVarBase::Double: per = 8; break;
        case pipeline::CbVarBase::Bool:  per = 4; break;
        default: return 0;
    }
    return std::size_t(t.rows) * std::size_t(t.columns) * per;
}

void push_uniform_value(reshade::api::effect_runtime* rt,
                        reshade::api::effect_uniform_variable var,
                        const pipeline::ConstantTuple& t,
                        const uint8_t* bytes, std::size_t n) {
    if (rt == nullptr || var.handle == 0 || bytes == nullptr || n == 0) return;
    const std::size_t element_count = std::max<std::size_t>(1u,
        std::size_t(t.rows) * std::size_t(t.columns));
    switch (t.base_type) {
        case pipeline::CbVarBase::Float: {
            const auto* p = reinterpret_cast<const float*>(bytes);
            rt->set_uniform_value_float(var, p, element_count, 0);
            break;
        }
        case pipeline::CbVarBase::Int: {
            const auto* p = reinterpret_cast<const int32_t*>(bytes);
            rt->set_uniform_value_int(var, p, element_count, 0);
            break;
        }
        case pipeline::CbVarBase::UInt:
        case pipeline::CbVarBase::Bool: {
            const auto* p = reinterpret_cast<const uint32_t*>(bytes);
            rt->set_uniform_value_uint(var, p, element_count, 0);
            break;
        }
        default:
            break;
    }
}

} // namespace

void ConstantExtraction::on_init_device(reshade::api::device* dev) {
    device_.store(dev, std::memory_order_release);
    // Reset the mapped-slot table — any stale entries from a previous device
    // are invalid now. Cheap; runs once per device init.
    for (auto& s : mapped_slots_) {
        s.handle.store(0, std::memory_order_release);
        s.ptr.store(0,    std::memory_order_release);
        s.map_offset = 0;
        s.map_size   = 0;
    }
    mapped_count_.store(0, std::memory_order_release);
}

void ConstantExtraction::on_destroy_device(reshade::api::device* dev) {
    auto* cur = device_.load(std::memory_order_acquire);
    if (cur != dev) return;
    // Tear down. Retired tables stay alive — they back the raw pointer
    // we'd hand out next session, but the addon-lifetime singleton means
    // they're dropped at process exit.
    table_.store(nullptr, std::memory_order_release);
    interesting_handles_.clear();
    for (auto& s : mapped_slots_) {
        s.handle.store(0, std::memory_order_release);
        s.ptr.store(0,    std::memory_order_release);
    }
    mapped_count_.store(0, std::memory_order_release);
    device_.store(nullptr, std::memory_order_release);
}

void ConstantExtraction::install_table(std::shared_ptr<const ConstantTable> rebuilt) {
    // Hold ownership in the retired vector so the raw pointer we publish
    // remains valid for the lifetime of the addon. Old tables linger but
    // promotions are rare (single-digit per session) so memory is bounded.
    const ConstantTable* raw = rebuilt.get();
    {
        std::lock_guard lock(retired_tables_mutex_);
        retired_tables_.push_back(std::move(rebuilt));
    }
    table_.store(raw, std::memory_order_release);
}

const ConstantTable* ConstantExtraction::current_table_raw() const noexcept {
    return table_.load(std::memory_order_acquire);
}

void ConstantExtraction::on_init_effect_runtime(reshade::api::effect_runtime* rt) {
    runtime_.store(rt, std::memory_order_release);
    on_reload_effects(rt);
}

void ConstantExtraction::on_destroy_effect_runtime(reshade::api::effect_runtime* rt) {
    auto* cur = runtime_.load(std::memory_order_acquire);
    if (cur != rt) return;
    // Drop bound_uniforms by rebuilding the table without them.
    std::lock_guard lock(cold_path_mutex_);
    const auto* cur_table = table_.load(std::memory_order_acquire);
    if (cur_table) {
        auto rebuilt = std::make_shared<ConstantTable>();
        rebuilt->entries.reserve(cur_table->entries.size());
        rebuilt->surfaces.reserve(cur_table->surfaces.size());
        for (std::size_t i = 0; i < cur_table->entries.size(); ++i) {
            ConstantEntry e = cur_table->entries[i];
            e.bound_uniforms.clear();
            rebuilt->entries.push_back(std::move(e));
            // Copy shared_ptr — same surface object, two owners.
            rebuilt->surfaces.push_back(cur_table->surfaces[i]);
        }
        install_table(std::move(rebuilt));
    }
    runtime_.store(nullptr, std::memory_order_release);
}

void ConstantExtraction::on_reload_effects(reshade::api::effect_runtime* rt) {
    if (rt == nullptr) return;
    resync_tracked_constants();

    std::lock_guard lock(cold_path_mutex_);
    const auto* cur_table = table_.load(std::memory_order_acquire);
    if (!cur_table) return;

    // Build a fresh table copying static metadata + moving surfaces; then
    // populate bound_uniforms by enumerating the runtime's uniforms.
    auto rebuilt = std::make_shared<ConstantTable>();
    rebuilt->entries.reserve(cur_table->entries.size());
    rebuilt->surfaces.reserve(cur_table->surfaces.size());

    // Index canonical name → rebuilt-entry index.
    std::unordered_map<std::string, std::size_t> by_name;
    by_name.reserve(cur_table->entries.size());

    for (std::size_t i = 0; i < cur_table->entries.size(); ++i) {
        ConstantEntry e;
        e.descriptor = cur_table->entries[i].descriptor;
        // bound_uniforms cleared — we'll repopulate below.
        by_name[e.descriptor.canonical_name] = rebuilt->entries.size();
        rebuilt->entries.push_back(std::move(e));
        // Share the surface across both tables — publishers in mid-flight
        // through the OLD table continue safely.
        rebuilt->surfaces.push_back(cur_table->surfaces[i]);
    }

    rt->enumerate_uniform_variables(nullptr,
        [&](reshade::api::effect_runtime* /*r*/, reshade::api::effect_uniform_variable var) {
        char source[128] = {};
        if (!rt->get_annotation_string_from_uniform_variable(var, "source", source)) return;
        if (std::strncmp(source, kSourcePrefix, kSourcePrefixLen) != 0) return;
        const std::string canonical = source + kSourcePrefixLen;
        auto it = by_name.find(canonical);
        if (it == by_name.end()) return;
        rebuilt->entries[it->second].bound_uniforms.push_back(var);
    });

    std::size_t bound_total = 0;
    for (const auto& e : rebuilt->entries) bound_total += e.bound_uniforms.size();
    ::shadingway::logging::info(std::format(
        "constant_extraction: enumerated runtime uniforms, bound {} to {} promoted constants",
        bound_total, rebuilt->entries.size()));

    install_table(std::move(rebuilt));
}

void ConstantExtraction::resync_tracked_constants() {
    auto promoted = pipeline::constant_discovery().list_promoted();

    std::lock_guard lock(cold_path_mutex_);
    const auto* cur = table_.load(std::memory_order_acquire);

    auto rebuilt = std::make_shared<ConstantTable>();
    rebuilt->entries.reserve(promoted.size());
    rebuilt->surfaces.reserve(promoted.size());

    // For each promoted constant, either reuse the existing surface (pointer
    // stable across resyncs so producers don't see torn writes) or create a
    // new one.
    for (const auto& dc : promoted) {
        ConstantEntry e;
        e.descriptor = dc;
        std::shared_ptr<pipeline::ConstantSurface> surface;
        if (cur) {
            auto it = std::find_if(cur->entries.begin(), cur->entries.end(),
                [&](const ConstantEntry& old) {
                    return old.descriptor.canonical_name == dc.canonical_name;
                });
            if (it != cur->entries.end()) {
                const auto idx = static_cast<std::size_t>(it - cur->entries.begin());
                e.bound_uniforms = it->bound_uniforms;
                surface = cur->surfaces[idx];   // share — preserves seqlock state
            }
        }
        if (!surface) surface = std::make_shared<pipeline::ConstantSurface>();
        rebuilt->entries.push_back(std::move(e));
        rebuilt->surfaces.push_back(std::move(surface));
    }

    install_table(std::move(rebuilt));

    // v0.16.6: refresh the cb-slot bitmask used by note_cb_descriptor_write
    // to gate inserts into the interesting-handles table. Only CB slots
    // referenced by some tracked constant get a bit set; this prevents the
    // filter set from bloating with resources bound to slots no tracked
    // constant could possibly read from.
    uint32_t mask = 0;
    for (const auto& dc : promoted) {
        if (dc.tuple.cb_slot < 32) {
            mask |= (uint32_t{1} << dc.tuple.cb_slot);
        }
    }
    tracked_cb_slots_.store(mask, std::memory_order_release);
}

// ─────────────────────────────────────────────────────────────────────
// Mapped-slot table — small fixed-size lock-free claim/release.
// ─────────────────────────────────────────────────────────────────────

int ConstantExtraction::claim_mapped_slot(uint64_t handle, void* ptr,
                                          uint64_t offset, uint64_t size) noexcept {
    for (std::size_t i = 0; i < kMappedSlotCount; ++i) {
        uint64_t expected = 0;
        if (mapped_slots_[i].handle.compare_exchange_strong(
                expected, handle, std::memory_order_acq_rel)) {
            mapped_slots_[i].map_offset = offset;
            mapped_slots_[i].map_size   = size;
            mapped_slots_[i].ptr.store(reinterpret_cast<uint64_t>(ptr),
                                       std::memory_order_release);
            mapped_count_.fetch_add(1, std::memory_order_relaxed);
            return static_cast<int>(i);
        }
    }
    return -1; // table full — drop this entry, picked up next frame
}

int ConstantExtraction::find_mapped_slot(uint64_t handle) const noexcept {
    for (std::size_t i = 0; i < kMappedSlotCount; ++i) {
        if (mapped_slots_[i].handle.load(std::memory_order_acquire) == handle) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void ConstantExtraction::release_mapped_slot(int slot) noexcept {
    if (slot < 0 || slot >= static_cast<int>(kMappedSlotCount)) return;
    mapped_slots_[slot].ptr.store(0, std::memory_order_release);
    mapped_slots_[slot].handle.store(0, std::memory_order_release);
    mapped_count_.fetch_sub(1, std::memory_order_relaxed);
}

// ─────────────────────────────────────────────────────────────────────
// Hot-path event handlers.
// ─────────────────────────────────────────────────────────────────────

void ConstantExtraction::note_cb_descriptor_write(uint32_t slot, uint64_t resource_handle) {
    // v0.16.6 selectivity gate: only feed the interesting-handle filter
    // for CB slots that some tracked constant actually lives in. Single
    // atomic load + bit test (~2 ns); avoids polluting the set with
    // resources bound to CB slots no tracked constant could read from.
    if (slot >= 32) return;
    const auto mask = tracked_cb_slots_.load(std::memory_order_relaxed);
    if ((mask & (uint32_t{1} << slot)) == 0) return;
    interesting_handles_.insert(resource_handle);
}

void ConstantExtraction::on_map_buffer_region(reshade::api::device* /*dev*/,
                                              reshade::api::resource res,
                                              uint64_t offset, uint64_t size,
                                              reshade::api::map_access access,
                                              void** data) {
    if (data == nullptr || *data == nullptr) return;
    using A = reshade::api::map_access;
    if (access != A::write_only && access != A::write_discard && access != A::read_write) return;

    // Filter: skip if this resource is not in the interesting set. 99%+ of
    // map calls land here (textures, VBs, IBs, structured buffers, etc.).
    // Lock-free contains() ~5-15 ns.
    if (!interesting_handles_.contains(res.handle)) return;

    // Skip if no constants are tracked yet.
    auto table = table_.load();
    if (!table || table->entries.empty()) return;

    // Claim a slot. If the table is full, we drop this map — the next one
    // will pick it up. Worst case: a single missed capture.
    const uint64_t sentinel_size = (size == ~uint64_t(0)) ? 0 : size;
    claim_mapped_slot(res.handle, *data, offset, sentinel_size);
}

void ConstantExtraction::publish_constants(const ConstantTable& table,
                                           const void* base,
                                           uint64_t  map_offset,
                                           uint64_t  map_size) noexcept {
    const auto* bytes = static_cast<const uint8_t*>(base);
    for (std::size_t i = 0; i < table.entries.size(); ++i) {
        const auto& t = table.entries[i].descriptor.tuple;
        if (t.offset_bytes < map_offset) continue;
        const uint64_t rel = t.offset_bytes - map_offset;
        const std::size_t sz = bytes_for_tuple(t);
        if (sz == 0) continue;
        if (map_size != 0 && rel + sz > map_size) continue;
        table.surfaces[i]->publish(bytes + rel, sz);
        unmap_publishes_total_.fetch_add(1, std::memory_order_relaxed);
    }
}

void ConstantExtraction::on_unmap_buffer_region(reshade::api::device* /*dev*/,
                                                reshade::api::resource res) {
    // Filter + find-handle-slot in one scan. ~5-15 ns common case.
    const int hidx = interesting_handles_.find_index(res.handle);
    if (hidx < 0) return;

    // v0.16.9 per-resource per-frame throttle. FFXIV maps/unmaps the same
    // CB resource thousands of times per frame; a ReShade uniform only
    // needs to see the latest value once per frame. CAS the resource's
    // last_publish_frame to the current frame index — if we lose the race
    // (another unmap of this resource already won this frame), short-
    // circuit.
    const auto frame = frame_index_.load(std::memory_order_relaxed);
    if (!interesting_handles_.try_claim_frame(hidx, frame)) {
        // Someone else already published this resource this frame. Cheap
        // to bail: ~10 ns spent so far. Still need to release the mapped
        // slot if we claimed one at map time.
        const int slot = find_mapped_slot(res.handle);
        if (slot >= 0) release_mapped_slot(slot);
        interesting_handles_.note_skipped_publish();
        return;
    }

    const int slot = find_mapped_slot(res.handle);
    if (slot < 0) return;

    const auto ptr_raw  = mapped_slots_[slot].ptr.load(std::memory_order_acquire);
    const auto offset   = mapped_slots_[slot].map_offset;
    const auto map_size = mapped_slots_[slot].map_size;

    release_mapped_slot(slot);

    if (ptr_raw == 0) return;
    const auto* table_raw = table_.load(std::memory_order_acquire);
    if (table_raw == nullptr || table_raw->entries.empty()) return;

    publish_constants(*table_raw, reinterpret_cast<const void*>(ptr_raw),
                      offset, map_size);
}

void ConstantExtraction::on_update_buffer_region(reshade::api::device* /*dev*/,
                                                 const void* data,
                                                 reshade::api::resource res,
                                                 uint64_t offset, uint64_t size) {
    if (data == nullptr) return;
    const int hidx = interesting_handles_.find_index(res.handle);
    if (hidx < 0) return;
    // Per-frame throttle (same logic as on_unmap).
    const auto frame = frame_index_.load(std::memory_order_relaxed);
    if (!interesting_handles_.try_claim_frame(hidx, frame)) {
        interesting_handles_.note_skipped_publish();
        return;
    }
    const auto* table = table_.load(std::memory_order_acquire);
    if (table == nullptr || table->entries.empty()) return;
    publish_constants(*table, data, offset, size);
}

void ConstantExtraction::on_present(uint64_t frame_index) {
    frame_index_.store(frame_index, std::memory_order_relaxed);
    auto* rt = runtime_.load(std::memory_order_acquire);
    if (rt == nullptr) return;
    const auto* table = table_.load(std::memory_order_acquire);
    if (table == nullptr) return;

    // Single scratch buffer reused across all surfaces this frame.
    alignas(16) uint8_t scratch[pipeline::ConstantSurface::kMaxBytes];

    for (std::size_t i = 0; i < table->entries.size(); ++i) {
        const auto& entry = table->entries[i];
        if (entry.bound_uniforms.empty()) continue;
        const auto n = table->surfaces[i]->read(scratch);
        if (n == 0) continue;
        for (auto var : entry.bound_uniforms) {
            push_uniform_value(rt, var, entry.descriptor.tuple, scratch, n);
        }
    }
}

ConstantExtraction::Snapshot ConstantExtraction::snapshot() const {
    Snapshot out;
    const auto* table = table_.load(std::memory_order_acquire);
    if (table) {
        out.slots.reserve(table->entries.size());
        alignas(16) uint8_t scratch[pipeline::ConstantSurface::kMaxBytes];
        for (std::size_t i = 0; i < table->entries.size(); ++i) {
            ConstantSlotSnapshot s;
            s.descriptor      = table->entries[i].descriptor;
            s.bound_uniforms  = table->entries[i].bound_uniforms;
            s.capture_count   = table->surfaces[i]->publishes();
            s.torn_reads      = table->surfaces[i]->torn_reads();
            const auto n = table->surfaces[i]->read(scratch);
            s.latest_value.assign(scratch, scratch + n);
            out.torn_reads_total += s.torn_reads;
            out.slots.push_back(std::move(s));
        }
    }
    out.mapped_resources_tracked  = mapped_count_.load(std::memory_order_relaxed);
    out.interesting_handles_count = interesting_handles_.count();
    out.unmap_publishes_total     = unmap_publishes_total_.load(std::memory_order_relaxed);
    return out;
}

ConstantExtraction& constant_extraction() {
    static ConstantExtraction c;
    return c;
}

} // namespace shadingway::extraction
