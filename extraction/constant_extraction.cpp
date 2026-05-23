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

#include "../core/app_info.h"
#include "../core/logging.h"
#include "../pipeline/constant_surface.h"
#include "rest_alias_registry.h"

#include <algorithm>
#include <cstring>
#include <format>

namespace shadingway::extraction
{

    namespace
    {

        constexpr const char *kSourcePrefix = "shadingway:";
        constexpr std::size_t kSourcePrefixLen = 11;

        std::size_t bytes_for_tuple(const pipeline::ConstantTuple &t)
        {
            if (t.size_bytes > 0)
                return t.size_bytes;
            std::size_t per = 0;
            switch (t.base_type)
            {
            case pipeline::CbVarBase::Float:
            case pipeline::CbVarBase::Int:
            case pipeline::CbVarBase::UInt:
                per = 4;
                break;
            case pipeline::CbVarBase::Double:
                per = 8;
                break;
            case pipeline::CbVarBase::Bool:
                per = 4;
                break;
            default:
                return 0;
            }
            return std::size_t(t.rows) * std::size_t(t.columns) * per;
        }

        void push_uniform_value(reshade::api::effect_runtime *rt,
                                reshade::api::effect_uniform_variable var,
                                const pipeline::ConstantTuple &t,
                                const uint8_t *bytes, std::size_t n)
        {
            if (rt == nullptr || var.handle == 0 || bytes == nullptr || n == 0)
                return;
            const std::size_t element_count = std::max<std::size_t>(1u,
                                                                    std::size_t(t.rows) * std::size_t(t.columns));
            switch (t.base_type)
            {
            case pipeline::CbVarBase::Float:
            {
                const auto *p = reinterpret_cast<const float *>(bytes);
                rt->set_uniform_value_float(var, p, element_count, 0);
                break;
            }
            case pipeline::CbVarBase::Int:
            {
                const auto *p = reinterpret_cast<const int32_t *>(bytes);
                rt->set_uniform_value_int(var, p, element_count, 0);
                break;
            }
            case pipeline::CbVarBase::UInt:
            case pipeline::CbVarBase::Bool:
            {
                const auto *p = reinterpret_cast<const uint32_t *>(bytes);
                rt->set_uniform_value_uint(var, p, element_count, 0);
                break;
            }
            default:
                break;
            }
        }

    } // namespace

    void ConstantExtraction::on_init_device(reshade::api::device *dev)
    {
        device_.store(dev, std::memory_order_release);
        // Reset the mapped-slot table - any stale entries from a previous device
        // are invalid now. Cheap; runs once per device init.
        for (auto &s : mapped_slots_)
        {
            s.handle.store(0, std::memory_order_release);
            s.ptr.store(0, std::memory_order_release);
            s.map_offset = 0;
            s.map_size = 0;
        }
        mapped_count_.store(0, std::memory_order_release);
    }

    void ConstantExtraction::on_destroy_device(reshade::api::device *dev)
    {
        auto *cur = device_.load(std::memory_order_acquire);
        if (cur != dev)
            return;
        // Tear down. Retired tables stay alive - they back the raw pointer
        // we'd hand out next session, but the addon-lifetime singleton means
        // they're dropped at process exit.
        table_.store(nullptr, std::memory_order_release);
        interesting_handles_.clear();
        for (auto &s : mapped_slots_)
        {
            s.handle.store(0, std::memory_order_release);
            s.ptr.store(0, std::memory_order_release);
        }
        mapped_count_.store(0, std::memory_order_release);
        device_.store(nullptr, std::memory_order_release);
    }

    void ConstantExtraction::install_table(std::shared_ptr<const ConstantTable> rebuilt)
    {
        // Hold ownership in the retired vector so the raw pointer we publish
        // remains valid for the lifetime of the addon. Old tables linger but
        // promotions are rare (single-digit per session) so memory is bounded.
        const ConstantTable *raw = rebuilt.get();
        {
            std::lock_guard lock(retired_tables_mutex_);
            retired_tables_.push_back(std::move(rebuilt));
        }
        table_.store(raw, std::memory_order_release);
    }

    const ConstantTable *ConstantExtraction::current_table_raw() const noexcept
    {
        return table_.load(std::memory_order_acquire);
    }

    void ConstantExtraction::on_init_effect_runtime(reshade::api::effect_runtime *rt)
    {
        runtime_.store(rt, std::memory_order_release);
        on_reload_effects(rt);
    }

    void ConstantExtraction::on_destroy_effect_runtime(reshade::api::effect_runtime *rt)
    {
        auto *cur = runtime_.load(std::memory_order_acquire);
        if (cur != rt)
            return;
        // Drop bound_uniforms by rebuilding the table without them.
        std::lock_guard lock(cold_path_mutex_);
        const auto *cur_table = table_.load(std::memory_order_acquire);
        if (cur_table)
        {
            auto rebuilt = std::make_shared<ConstantTable>();
            rebuilt->entries.reserve(cur_table->entries.size());
            rebuilt->surfaces.reserve(cur_table->surfaces.size());
            for (std::size_t i = 0; i < cur_table->entries.size(); ++i)
            {
                ConstantEntry e = cur_table->entries[i];
                e.bound_uniforms.clear();
                rebuilt->entries.push_back(std::move(e));
                // Copy shared_ptr - same surface object, two owners.
                rebuilt->surfaces.push_back(cur_table->surfaces[i]);
            }
            install_table(std::move(rebuilt));
        }
        runtime_.store(nullptr, std::memory_order_release);
    }

    void ConstantExtraction::on_reload_effects(reshade::api::effect_runtime *rt)
    {
        if (rt == nullptr)
            return;
        resync_tracked_constants();

        std::lock_guard lock(cold_path_mutex_);
        const auto *cur_table = table_.load(std::memory_order_acquire);
        if (!cur_table)
            return;

        // Build a fresh table copying static metadata + moving surfaces; then
        // populate bound_uniforms by enumerating the runtime's uniforms.
        auto rebuilt = std::make_shared<ConstantTable>();
        rebuilt->entries.reserve(cur_table->entries.size());
        rebuilt->surfaces.reserve(cur_table->surfaces.size());

        // Index canonical name → rebuilt-entry index.
        std::unordered_map<std::string, std::size_t> by_name;
        by_name.reserve(cur_table->entries.size());

        for (std::size_t i = 0; i < cur_table->entries.size(); ++i)
        {
            ConstantEntry e;
            e.descriptor = cur_table->entries[i].descriptor;
            // bound_uniforms cleared - we'll repopulate below.
            by_name[e.descriptor.canonical_name] = rebuilt->entries.size();
            rebuilt->entries.push_back(std::move(e));
            // Share the surface across both tables - publishers in mid-flight
            // through the OLD table continue safely.
            rebuilt->surfaces.push_back(cur_table->surfaces[i]);
        }

        // Snapshot the alias table once for the enumerate pass. Cheap copy;
        // small N (~6 aliases for the FFXIV REST surface today).
        const auto aliases = rest_alias_registry().all();

        // v0.21 — pre-build by_name → fingerprint snapshot for shape
        // detection (Pass C). Cheap; one accumulator per matrix.
        std::unordered_map<std::string, ShapeFingerprint> name_to_fp;
        {
            std::shared_lock<std::shared_mutex> alock(accumulator_mutex_);
            for (const auto& [name, acc] : accumulators_) {
                if (acc.samples() == 0) continue;
                name_to_fp.emplace(name, acc.snapshot(ShapeLearnSource::Unknown));
            }
        }

        std::size_t alias_bound = 0;
        std::size_t shape_bound = 0;
        struct ShapeBind {
            std::string rest_name;
            std::string canonical;
            float       score;
        };
        std::vector<ShapeBind> shape_binds;

        rt->enumerate_uniform_variables(nullptr,
                                        [&](reshade::api::effect_runtime * /*r*/, reshade::api::effect_uniform_variable var)
                                        {
                                            char source[128] = {};
                                            if (!rt->get_annotation_string_from_uniform_variable(var, "source", source))
                                                return;

                                            // Pass A — Shadingway-prefixed source.
                                            if (std::strncmp(source, kSourcePrefix, kSourcePrefixLen) == 0)
                                            {
                                                const std::string canonical = source + kSourcePrefixLen;
                                                auto it = by_name.find(canonical);
                                                if (it == by_name.end())
                                                    return;
                                                rebuilt->entries[it->second].bound_uniforms.push_back(var);
                                                return;
                                            }

                                            // Pass B — REST-compat alias by NAME. Search aliases by
                                            // rest_name; bind to the first candidate that appears in
                                            // the promoted set. on_present's publishing_armed() gate
                                            // controls whether the bound value actually gets pushed.
                                            for (const auto &a : aliases)
                                            {
                                                if (a.rest_name != source) continue;
                                                for (const auto &candidate : a.candidates)
                                                {
                                                    auto it = by_name.find(candidate);
                                                    if (it == by_name.end()) continue;
                                                    rebuilt->entries[it->second].bound_uniforms.push_back(var);
                                                    ++alias_bound;
                                                    return;
                                                }

                                                // Pass C — REST-compat alias by SHAPE. None of the
                                                // candidates matched; if the alias has a learned
                                                // fingerprint, score every available accumulator and
                                                // bind the best match above threshold.
                                                if (!a.shape.has_data()) return;
                                                std::string best_name;
                                                float best_score = 0.0f;
                                                for (const auto& [name, fp] : name_to_fp) {
                                                    const float s = fingerprint_similarity(a.shape, fp);
                                                    if (s > best_score) { best_score = s; best_name = name; }
                                                }
                                                constexpr float kShapeBindThreshold = 0.85f;
                                                if (best_score < kShapeBindThreshold || best_name.empty()) return;
                                                auto it = by_name.find(best_name);
                                                if (it == by_name.end()) return;
                                                rebuilt->entries[it->second].bound_uniforms.push_back(var);
                                                ++shape_bound;
                                                shape_binds.push_back({a.rest_name, best_name, best_score});
                                                return;
                                            }
                                        });

        std::size_t bound_total = 0;
        for (const auto &e : rebuilt->entries)
            bound_total += e.bound_uniforms.size();
        ::shadingway::logging::info(std::format(
            "constant_extraction: enumerated runtime uniforms, bound {} to {} promoted constants "
            "({} via name alias, {} via shape detection)",
            bound_total, rebuilt->entries.size(), alias_bound, shape_bound));

        install_table(std::move(rebuilt));

        // Promote shape-detected candidates outside the cold_path_mutex
        // lock — rest_alias_registry has its own lock and we don't want
        // nested acquisition.
        for (const auto& sb : shape_binds) {
            if (rest_alias_registry().promote_candidate(sb.rest_name, sb.canonical)) {
                ::shadingway::logging::info(std::format(
                    "constant_extraction: shape-bound '{}' → '{}' (score={:.2f}); "
                    "promoted as primary candidate for next session",
                    sb.rest_name, sb.canonical, sb.score));
            }
        }
    }

    void ConstantExtraction::resync_tracked_constants()
    {
        auto promoted = pipeline::constant_discovery().list_promoted();

        std::lock_guard lock(cold_path_mutex_);
        const auto *cur = table_.load(std::memory_order_acquire);

        auto rebuilt = std::make_shared<ConstantTable>();
        rebuilt->entries.reserve(promoted.size());
        rebuilt->surfaces.reserve(promoted.size());

        // For each promoted constant, either reuse the existing surface (pointer
        // stable across resyncs so producers don't see torn writes) or create a
        // new one.
        for (const auto &dc : promoted)
        {
            ConstantEntry e;
            e.descriptor = dc;
            std::shared_ptr<pipeline::ConstantSurface> surface;
            if (cur)
            {
                auto it = std::find_if(cur->entries.begin(), cur->entries.end(),
                                       [&](const ConstantEntry &old)
                                       {
                                           return old.descriptor.canonical_name == dc.canonical_name;
                                       });
                if (it != cur->entries.end())
                {
                    const auto idx = static_cast<std::size_t>(it - cur->entries.begin());
                    e.bound_uniforms = it->bound_uniforms;
                    surface = cur->surfaces[idx]; // share - preserves seqlock state
                }
            }
            if (!surface)
                surface = std::make_shared<pipeline::ConstantSurface>();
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
        for (const auto &dc : promoted)
        {
            if (dc.tuple.cb_slot < 32)
            {
                mask |= (uint32_t{1} << dc.tuple.cb_slot);
            }
        }
        tracked_cb_slots_.store(mask, std::memory_order_release);
    }

    // ─────────────────────────────────────────────────────────────────────
    // Mapped-slot table - small fixed-size lock-free claim/release.
    // ─────────────────────────────────────────────────────────────────────

    int ConstantExtraction::claim_mapped_slot(uint64_t handle, void *ptr,
                                              uint64_t offset, uint64_t size) noexcept
    {
        for (std::size_t i = 0; i < kMappedSlotCount; ++i)
        {
            uint64_t expected = 0;
            if (mapped_slots_[i].handle.compare_exchange_strong(
                    expected, handle, std::memory_order_acq_rel))
            {
                mapped_slots_[i].map_offset = offset;
                mapped_slots_[i].map_size = size;
                mapped_slots_[i].ptr.store(reinterpret_cast<uint64_t>(ptr),
                                           std::memory_order_release);
                mapped_count_.fetch_add(1, std::memory_order_relaxed);
                return static_cast<int>(i);
            }
        }
        return -1; // table full - drop this entry, picked up next frame
    }

    int ConstantExtraction::find_mapped_slot(uint64_t handle) const noexcept
    {
        for (std::size_t i = 0; i < kMappedSlotCount; ++i)
        {
            if (mapped_slots_[i].handle.load(std::memory_order_acquire) == handle)
            {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    void ConstantExtraction::release_mapped_slot(int slot) noexcept
    {
        if (slot < 0 || slot >= static_cast<int>(kMappedSlotCount))
            return;
        mapped_slots_[slot].ptr.store(0, std::memory_order_release);
        mapped_slots_[slot].handle.store(0, std::memory_order_release);
        mapped_count_.fetch_sub(1, std::memory_order_relaxed);
    }

    // ─────────────────────────────────────────────────────────────────────
    // Hot-path event handlers.
    // ─────────────────────────────────────────────────────────────────────

    void ConstantExtraction::note_cb_descriptor_write(uint32_t slot, uint64_t resource_handle)
    {
        // v0.16.6 selectivity gate: only feed the interesting-handle filter
        // for CB slots that some tracked constant actually lives in. Single
        // atomic load + bit test (~2 ns); avoids polluting the set with
        // resources bound to CB slots no tracked constant could read from.
        if (slot >= 32)
            return;
        const auto mask = tracked_cb_slots_.load(std::memory_order_relaxed);
        if ((mask & (uint32_t{1} << slot)) == 0)
            return;
        interesting_handles_.insert(resource_handle);
    }

    void ConstantExtraction::on_map_buffer_region(reshade::api::device * /*dev*/,
                                                  reshade::api::resource res,
                                                  uint64_t offset, uint64_t size,
                                                  reshade::api::map_access access,
                                                  void **data)
    {
        if (data == nullptr || *data == nullptr)
            return;
        using A = reshade::api::map_access;
        if (access != A::write_only && access != A::write_discard && access != A::read_write)
            return;

        // Filter: skip if this resource is not in the interesting set. 99%+ of
        // map calls land here (textures, VBs, IBs, structured buffers, etc.).
        // Lock-free contains() ~5-15 ns.
        if (!interesting_handles_.contains(res.handle))
            return;

        // Skip if no constants are tracked yet.
        auto table = table_.load();
        if (!table || table->entries.empty())
            return;

        // Claim a slot. If the table is full, we drop this map - the next one
        // will pick it up. Worst case: a single missed capture.
        const uint64_t sentinel_size = (size == ~uint64_t(0)) ? 0 : size;
        claim_mapped_slot(res.handle, *data, offset, sentinel_size);
    }

    void ConstantExtraction::publish_constants(const ConstantTable &table,
                                               const void *base,
                                               uint64_t map_offset,
                                               uint64_t map_size) noexcept
    {
        const auto *bytes = static_cast<const uint8_t *>(base);
        for (std::size_t i = 0; i < table.entries.size(); ++i)
        {
            const auto &t = table.entries[i].descriptor.tuple;
            if (t.offset_bytes < map_offset)
                continue;
            const uint64_t rel = t.offset_bytes - map_offset;
            const std::size_t sz = bytes_for_tuple(t);
            if (sz == 0)
                continue;
            if (map_size != 0 && rel + sz > map_size)
                continue;
            table.surfaces[i]->publish(bytes + rel, sz);
            unmap_publishes_total_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void ConstantExtraction::on_unmap_buffer_region(reshade::api::device * /*dev*/,
                                                    reshade::api::resource res)
    {
        // Filter + find-handle-slot in one scan. ~5-15 ns common case.
        const int hidx = interesting_handles_.find_index(res.handle);
        if (hidx < 0)
            return;

        // v0.16.9 per-resource per-frame throttle. FFXIV maps/unmaps the same
        // CB resource thousands of times per frame; a ReShade uniform only
        // needs to see the latest value once per frame. CAS the resource's
        // last_publish_frame to the current frame index - if we lose the race
        // (another unmap of this resource already won this frame), short-
        // circuit.
        const auto frame = frame_index_.load(std::memory_order_relaxed);
        if (!interesting_handles_.try_claim_frame(hidx, frame))
        {
            // Someone else already published this resource this frame. Cheap
            // to bail: ~10 ns spent so far. Still need to release the mapped
            // slot if we claimed one at map time.
            const int slot = find_mapped_slot(res.handle);
            if (slot >= 0)
                release_mapped_slot(slot);
            interesting_handles_.note_skipped_publish();
            return;
        }

        const int slot = find_mapped_slot(res.handle);
        if (slot < 0)
            return;

        const auto ptr_raw = mapped_slots_[slot].ptr.load(std::memory_order_acquire);
        const auto offset = mapped_slots_[slot].map_offset;
        const auto map_size = mapped_slots_[slot].map_size;

        release_mapped_slot(slot);

        if (ptr_raw == 0)
            return;
        const auto *table_raw = table_.load(std::memory_order_acquire);
        if (table_raw == nullptr || table_raw->entries.empty())
            return;

        publish_constants(*table_raw, reinterpret_cast<const void *>(ptr_raw),
                          offset, map_size);
    }

    void ConstantExtraction::on_update_buffer_region(reshade::api::device * /*dev*/,
                                                     const void *data,
                                                     reshade::api::resource res,
                                                     uint64_t offset, uint64_t size)
    {
        if (data == nullptr)
            return;
        const int hidx = interesting_handles_.find_index(res.handle);
        if (hidx < 0)
            return;
        // Per-frame throttle (same logic as on_unmap).
        const auto frame = frame_index_.load(std::memory_order_relaxed);
        if (!interesting_handles_.try_claim_frame(hidx, frame))
        {
            interesting_handles_.note_skipped_publish();
            return;
        }
        const auto *table = table_.load(std::memory_order_acquire);
        if (table == nullptr || table->entries.empty())
            return;
        publish_constants(*table, data, offset, size);
    }

    void ConstantExtraction::on_present(uint64_t frame_index)
    {
        frame_index_.store(frame_index, std::memory_order_relaxed);
        auto *rt = runtime_.load(std::memory_order_acquire);
        if (rt == nullptr)
            return;
        const auto *table = table_.load(std::memory_order_acquire);
        if (table == nullptr)
            return;

        // v0.21 — shape-learning pass runs REGARDLESS of publishing_armed.
        // The whole point of learning in cooperative mode is to observe
        // REST's ground-truth publishes and commit shapes to memory for
        // future standalone-mode sessions.
        if ((frame_index % kLearnPassPeriod) == 0)
            run_learn_pass(rt);

        // v0.20 — cooperative silence for the publishing path. The HTTP
        // API still reads surfaces; we just skip the ReShade pushes.
        if (!::shadingway::core::publishing_armed())
            return;

        // Single scratch buffer reused across all surfaces this frame.
        alignas(16) uint8_t scratch[pipeline::ConstantSurface::kMaxBytes];

        for (std::size_t i = 0; i < table->entries.size(); ++i)
        {
            const auto &entry = table->entries[i];
            if (entry.bound_uniforms.empty())
                continue;
            const auto n = table->surfaces[i]->read(scratch);
            if (n == 0)
                continue;
            for (auto var : entry.bound_uniforms)
            {
                push_uniform_value(rt, var, entry.descriptor.tuple, scratch, n);
            }
        }
    }

    // ─────────────────────────────────────────────────────────────────
    // v0.21 — shape learning + REST observation + heuristic seeding
    // ─────────────────────────────────────────────────────────────────

    namespace {

    // A constant is matrix-shaped if it's a 3x3, 3x4, 4x3, or 4x4 float
    // tuple. Smaller types (vec4, scalar) aren't worth fingerprinting
    // for the camera-matrix detection use case.
    bool is_matrix_shape(const pipeline::ConstantTuple& t) {
        if (t.base_type != pipeline::CbVarBase::Float) return false;
        const uint32_t r = t.rows;
        const uint32_t c = t.columns;
        if (r < 3 || c < 3) return false;
        if (r > kMaxMatrixRows || c > kMaxMatrixCols) return false;
        // Byte-size sanity: rows*cols*4 should match the declared size
        // (account for the 4x3-as-48-bytes packing seen in FFXIV).
        const uint32_t expected = r * c * 4;
        if (t.size_bytes < expected) return false;
        return true;
    }

    // Read up to N floats from a byte buffer, applying the
    // 4x3-as-48-bytes promotion when the source is logically 4x3.
    // Returns the number of floats written.
    std::size_t bytes_to_floats(const uint8_t* src, std::size_t n_bytes,
                                float* dst, std::size_t dst_capacity) {
        const std::size_t floats_in = n_bytes / sizeof(float);
        const std::size_t n = std::min(floats_in, dst_capacity);
        std::memcpy(dst, src, n * sizeof(float));
        return n;
    }

    // Compare two 16-float matrices for "essentially equal" — used by
    // REST observation to byte-match REST's published values against
    // our captured bytes. Float-aware tolerance to handle harmless
    // FMA / reordering differences.
    bool floats_match(const float* a, const float* b, std::size_t n, float tol = 0.001f) {
        for (std::size_t i = 0; i < n; ++i) {
            const float d = a[i] - b[i];
            if (std::fabs(d) > tol) return false;
        }
        return true;
    }

    } // namespace

    bool ConstantExtraction::read_matrix_bytes(const std::string& canonical_name,
                                                float out_floats[kMaxMatrixCells],
                                                uint32_t& out_rows, uint32_t& out_cols) const {
        const auto *table = table_.load(std::memory_order_acquire);
        if (table == nullptr) return false;
        alignas(16) uint8_t scratch[pipeline::ConstantSurface::kMaxBytes];
        for (std::size_t i = 0; i < table->entries.size(); ++i) {
            const auto &entry = table->entries[i];
            if (entry.descriptor.canonical_name != canonical_name) continue;
            if (!is_matrix_shape(entry.descriptor.tuple)) return false;
            const auto n = table->surfaces[i]->read(scratch);
            if (n == 0) return false;
            std::memset(out_floats, 0, kMaxMatrixCells * sizeof(float));
            const std::size_t produced = bytes_to_floats(scratch, n, out_floats, kMaxMatrixCells);
            if (produced == 0) return false;
            out_rows = entry.descriptor.tuple.rows;
            out_cols = entry.descriptor.tuple.columns;
            return true;
        }
        return false;
    }

    void ConstantExtraction::run_learn_pass(reshade::api::effect_runtime* rt) {
        if (rt == nullptr) return;
        const auto *table = table_.load(std::memory_order_acquire);
        if (table == nullptr) return;

        // ── Stage A: sample matrix-shaped promoted constants into their
        // accumulators. One observation per learn pass.
        {
            std::unique_lock<std::shared_mutex> lock(accumulator_mutex_);
            alignas(16) uint8_t scratch[pipeline::ConstantSurface::kMaxBytes];
            float fbuf[kMaxMatrixCells];
            for (std::size_t i = 0; i < table->entries.size(); ++i) {
                const auto &entry = table->entries[i];
                const auto &t = entry.descriptor.tuple;
                if (!is_matrix_shape(t)) continue;
                const auto n = table->surfaces[i]->read(scratch);
                if (n == 0) continue;
                std::memset(fbuf, 0, sizeof(fbuf));
                const std::size_t produced = bytes_to_floats(scratch, n, fbuf, kMaxMatrixCells);
                if (produced == 0) continue;

                auto it = accumulators_.find(entry.descriptor.canonical_name);
                if (it == accumulators_.end()) {
                    SampleAccumulator acc;
                    acc.reset(t.rows, t.columns);
                    it = accumulators_.emplace(entry.descriptor.canonical_name, std::move(acc)).first;
                } else if (it->second.rows() != t.rows || it->second.cols() != t.columns) {
                    it->second.reset(t.rows, t.columns);
                }
                it->second.append(fbuf, t.rows * t.columns);
            }
        }

        // ── Stage B: REST observation. Walk runtime uniforms with
        // non-shadingway source annotations. For each one whose source
        // matches an alias rest_name we haven't fully learned yet, read
        // the value REST is currently publishing and byte-match against
        // our promoted matrix catalog. On match, learn the fingerprint
        // from the matched canonical's accumulator (which has many
        // samples) and promote the candidate.
        struct PendingLearn {
            std::string rest_name;
            std::string canonical_name;
        };
        std::vector<PendingLearn> learns;

        rt->enumerate_uniform_variables(nullptr,
            [&](reshade::api::effect_runtime *r, reshade::api::effect_uniform_variable var) {
                char source[128] = {};
                if (!r->get_annotation_string_from_uniform_variable(var, "source", source))
                    return;
                if (source[0] == '\0') return;
                static constexpr const char *kPrefix = "shadingway:";
                if (std::strncmp(source, kPrefix, 11) == 0) return;

                // Read REST's currently-published value (up to 16 floats).
                float pubvals[kMaxMatrixCells] = {};
                // get_uniform_value_float fills `count` elements; we
                // request 16 and let the function clamp to the actual
                // variable size. Anything shorter than 9 floats is not
                // a matrix-shaped publish anyway.
                r->get_uniform_value_float(var, pubvals, kMaxMatrixCells, 0);
                // Treat all-zeros as "nothing learned yet from REST" —
                // skip to avoid learning the wrong canonical.
                bool any_nonzero = false;
                for (std::size_t i = 0; i < kMaxMatrixCells; ++i) {
                    if (pubvals[i] != 0.0f) { any_nonzero = true; break; }
                }
                if (!any_nonzero) return;

                // Byte-match against every matrix-shaped promoted constant.
                float catvals[kMaxMatrixCells] = {};
                for (std::size_t i = 0; i < table->entries.size(); ++i) {
                    const auto &entry = table->entries[i];
                    const auto &t = entry.descriptor.tuple;
                    if (!is_matrix_shape(t)) continue;
                    std::memset(catvals, 0, sizeof(catvals));
                    uint32_t rows = 0, cols = 0;
                    if (!read_matrix_bytes(entry.descriptor.canonical_name, catvals, rows, cols))
                        continue;
                    const std::size_t logical = static_cast<std::size_t>(rows) * cols;
                    if (logical == 0 || logical > kMaxMatrixCells) continue;
                    if (!floats_match(pubvals, catvals, logical)) continue;
                    // MATCH — queue a learn (we can't mutate the alias
                    // registry mid-enumerate because the registry uses a
                    // mutex that might recurse).
                    learns.push_back({std::string(source), entry.descriptor.canonical_name});
                    break;
                }
            });

        // Apply the queued learns outside the enumerate callback.
        for (const auto& pl : learns) {
            ShapeFingerprint fp{};
            {
                std::shared_lock<std::shared_mutex> lock(accumulator_mutex_);
                auto it = accumulators_.find(pl.canonical_name);
                if (it == accumulators_.end()) continue;
                if (it->second.samples() < 8) continue; // need a baseline of observations
                fp = it->second.snapshot(ShapeLearnSource::RestObservation);
            }
            rest_alias_registry().upsert_shape(pl.rest_name, fp);
            const bool promoted = rest_alias_registry().promote_candidate(pl.rest_name, pl.canonical_name);
            if (promoted) {
                ::shadingway::logging::info(std::format(
                    "constant_extraction: learned shape for '{}' from REST observation; "
                    "promoted '{}' as primary candidate (samples={})",
                    pl.rest_name, pl.canonical_name, fp.samples));
            }
        }

        // ── Stage C: heuristic seeding for aliases still without a
        // shape. Run the heuristic classifier against every accumulator
        // with >= 30 samples; if the role hypothesis matches an
        // unlearned alias's rest_name above the heuristic floor, learn
        // it as a Heuristic-source shape.
        const auto aliases_snap = rest_alias_registry().all();
        for (const auto& alias : aliases_snap) {
            if (alias.shape.has_data()) continue; // already learned

            ShapeFingerprint best_fp{};
            float best_score = 0.0f;
            std::string best_canonical;
            {
                std::shared_lock<std::shared_mutex> lock(accumulator_mutex_);
                for (const auto& [name, acc] : accumulators_) {
                    if (acc.samples() < 30) continue;
                    auto fp = acc.snapshot(ShapeLearnSource::Heuristic);
                    auto hyp = classify_heuristic(fp);
                    if (!hyp.has_value()) continue;
                    if (hyp->rest_name != alias.rest_name) continue;
                    if (hyp->confidence > best_score) {
                        best_score = hyp->confidence;
                        best_canonical = name;
                        best_fp = fp;
                    }
                }
            }
            if (best_score >= 0.75f && !best_canonical.empty()) {
                rest_alias_registry().upsert_shape(alias.rest_name, best_fp);
                rest_alias_registry().promote_candidate(alias.rest_name, best_canonical);
                ::shadingway::logging::info(std::format(
                    "constant_extraction: heuristically seeded '{}' from '{}' (confidence={:.2f})",
                    alias.rest_name, best_canonical, best_score));
            }
        }
    }

    std::optional<ShapeFingerprint> ConstantExtraction::current_fingerprint(const std::string& canonical_name) const {
        std::shared_lock<std::shared_mutex> lock(accumulator_mutex_);
        auto it = accumulators_.find(canonical_name);
        if (it == accumulators_.end()) return std::nullopt;
        if (it->second.samples() == 0) return std::nullopt;
        return it->second.snapshot(ShapeLearnSource::Unknown);
    }

    bool ConstantExtraction::teach_alias(const std::string& rest_name, const std::string& canonical_name) {
        ShapeFingerprint fp{};
        {
            std::shared_lock<std::shared_mutex> lock(accumulator_mutex_);
            auto it = accumulators_.find(canonical_name);
            if (it == accumulators_.end()) return false;
            if (it->second.samples() < 4) {
                // Not enough samples yet — return false so the API can
                // tell the caller "wait a few frames and retry."
                return false;
            }
            fp = it->second.snapshot(ShapeLearnSource::ManualTeach);
        }
        rest_alias_registry().upsert_shape(rest_name, fp);
        rest_alias_registry().promote_candidate(rest_name, canonical_name);
        ::shadingway::logging::info(std::format(
            "constant_extraction: manual teach '{}' ← '{}' (samples={})",
            rest_name, canonical_name, fp.samples));
        return true;
    }

    std::vector<ConstantExtraction::ShapeCandidate>
    ConstantExtraction::shape_candidates_for(const std::string& rest_name) const {
        std::vector<ShapeCandidate> out;
        const auto alias = rest_alias_registry().find(rest_name);
        if (!alias.has_value() || !alias->shape.has_data()) return out;
        const auto& target = alias->shape;

        std::shared_lock<std::shared_mutex> lock(accumulator_mutex_);
        out.reserve(accumulators_.size());
        for (const auto& [name, acc] : accumulators_) {
            if (acc.samples() == 0) continue;
            const auto fp = acc.snapshot(ShapeLearnSource::Unknown);
            const float s = fingerprint_similarity(target, fp);
            out.push_back({name, s});
        }
        std::sort(out.begin(), out.end(),
                  [](const ShapeCandidate& a, const ShapeCandidate& b) {
                      return a.score > b.score;
                  });
        return out;
    }

    ConstantExtraction::Snapshot ConstantExtraction::snapshot() const
    {
        Snapshot out;
        const auto *table = table_.load(std::memory_order_acquire);
        if (table)
        {
            out.slots.reserve(table->entries.size());
            alignas(16) uint8_t scratch[pipeline::ConstantSurface::kMaxBytes];
            for (std::size_t i = 0; i < table->entries.size(); ++i)
            {
                ConstantSlotSnapshot s;
                s.descriptor = table->entries[i].descriptor;
                s.bound_uniforms = table->entries[i].bound_uniforms;
                s.capture_count = table->surfaces[i]->publishes();
                s.torn_reads = table->surfaces[i]->torn_reads();
                const auto n = table->surfaces[i]->read(scratch);
                s.latest_value.assign(scratch, scratch + n);
                out.torn_reads_total += s.torn_reads;
                out.slots.push_back(std::move(s));
            }
        }
        out.mapped_resources_tracked = mapped_count_.load(std::memory_order_relaxed);
        out.interesting_handles_count = interesting_handles_.count();
        out.unmap_publishes_total = unmap_publishes_total_.load(std::memory_order_relaxed);
        return out;
    }

    ConstantExtraction &constant_extraction()
    {
        static ConstantExtraction c;
        return c;
    }

} // namespace shadingway::extraction
