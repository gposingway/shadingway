# v0.14 — Descriptor tracking + SRV census + probe-SRV path

**Goal:** Unblock MOTIONVECTORS extraction (the `compute SRV at slot 3 is null at dispatch` diagnostic) and equip the albedo investigation with full SRV-input visibility.

## Discovery

We hook `push_descriptors` to track compute-stage SRV bindings. That alone is insufficient: DX11's `CSSetShaderResources` translates (in ReShade's emulation) to `update_descriptor_tables` (puts the SRV into an emulated heap slot) + `bind_descriptor_tables` (binds the heap to the compute stage). Neither emits `push_descriptors`. We're listening for the wrong door.

REST's working architecture ([`DescriptorTracking.cpp:178-186`](../../REST/src/DescriptorTracking.cpp), [`StateTracking.cpp:340-400`](../../REST/src/StateTracking.cpp), [`RenderingManager.cpp:154-176`](../../REST/src/RenderingManager.cpp)) is two-tier:

1. **Device-global descriptor-heap state.** Maps `descriptor_table` handle → vector of `descriptor_data` (which holds the SRV/sampler/buffer view payload for each slot). Populated by `update_descriptor_tables` and `copy_descriptor_tables`.
2. **Per-cmd_list root-table bindings.** Records "compute-stage root parameter N is bound to descriptor_table T". Populated by `bind_descriptor_tables` and `push_descriptors`.

At extraction time: query (stage, root_param, binding) → walks both tiers → returns the `resource_view`.

## Architecture

### New module: `pipeline/descriptor_tracking.{h,cpp}`

Device-global state. Hooks `update_descriptor_tables` and `copy_descriptor_tables`.

```cpp
namespace shadingway::pipeline::descriptor_tracking {

// One descriptor slot's payload. Tagged-union of the resource-view types
// ReShade emits in descriptor_table_update::descriptors.
struct DescriptorData {
    reshade::api::descriptor_type type = reshade::api::descriptor_type::sampler;
    reshade::api::resource_view   view{ 0 };          // for SRV / UAV / sampler-with-view variants
    reshade::api::sampler         sampler{ 0 };       // for sampler variants
    reshade::api::buffer_range    buffer{};           // for CBV variants
};

class DeviceDescriptorTracker {
public:
    void on_init_device(reshade::api::device* dev);
    void on_destroy_device(reshade::api::device* dev);

    // Hooked from event_router
    void on_update(reshade::api::device* dev, uint32_t count,
                   const reshade::api::descriptor_table_update* updates);
    void on_copy(reshade::api::device* dev, uint32_t count,
                 const reshade::api::descriptor_table_copy* copies);

    // Query (called during extraction at dispatch/draw time).
    // Returns nullptr if the table isn't tracked or the slot is empty.
    const DescriptorData* lookup(reshade::api::descriptor_table table,
                                std::size_t binding) const;

private:
    mutable std::shared_mutex mutex_;
    std::unordered_map<uint64_t, std::vector<DescriptorData>> tables_; // keyed by descriptor_table.handle
};

DeviceDescriptorTracker& descriptor_tracker();

} // namespace
```

Sizing: descriptor tables can have variable slot count; we grow the vector lazily on writes via `resize(max(current_size, binding + count))`.

### Extend `pipeline/command_list_state.h`

Per-cmd_list root-table bindings, one slot per shader stage:

```cpp
struct CommandListState {
    // ... existing fields ...

    // v0.14 — per-stage descriptor table bindings (replaces compute_srvs[16]
    // which only worked for push_descriptors path).
    //
    // Indexed: bound_tables[stage_index][root_param] = the descriptor_table
    // currently bound to that (stage, root_param) tuple. ReShade's pipeline
    // layout dictates how many root params a stage has.
    static constexpr std::size_t kStageCount = 6;     // vs, hs, ds, gs, ps, cs
    static constexpr std::size_t kMaxRootParams = 16; // generous

    std::array<std::array<reshade::api::descriptor_table, kMaxRootParams>,
               kStageCount> bound_tables;
};
```

Stage index encoding follows REST's convention: `vertex=0, hull=1, domain=2, geometry=3, pixel=4, compute=5`. A helper converts ReShade's `shader_stage` flag mask to the index range.

### New event handlers in `pipeline/event_router.cpp`

```cpp
// update_descriptor_tables and copy_descriptor_tables fire on the device level.
bool on_update_descriptor_tables(reshade::api::device* dev, uint32_t count,
                                 const reshade::api::descriptor_table_update* updates) {
    metrics::ScopedTimer _t(metrics::Category::UpdateDescriptorTables);
    if (!g_enabled.load(std::memory_order_acquire)) return false;
    descriptor_tracking::descriptor_tracker().on_update(dev, count, updates);
    return false; // never intercept
}

bool on_copy_descriptor_tables(reshade::api::device* dev, uint32_t count,
                               const reshade::api::descriptor_table_copy* copies) {
    metrics::ScopedTimer _t(metrics::Category::CopyDescriptorTables);
    if (!g_enabled.load(std::memory_order_acquire)) return false;
    descriptor_tracking::descriptor_tracker().on_copy(dev, count, copies);
    return false;
}

// bind_descriptor_tables fires on the cmd_list level.
void on_bind_descriptor_tables(reshade::api::command_list* cl,
                               reshade::api::shader_stage stages,
                               reshade::api::pipeline_layout layout,
                               uint32_t first, uint32_t count,
                               const reshade::api::descriptor_table* tables) {
    metrics::ScopedTimer _t(metrics::Category::BindDescriptorTables);
    if (!g_enabled.load(std::memory_order_acquire)) return;
    auto* state = cl->get_private_data<CommandListState>();
    if (!state) return;

    // Iterate stages in the flag mask; for each, write the tables into the
    // bound_tables[stage][first..first+count] slots.
    for (std::size_t stage_idx = 0; stage_idx < CommandListState::kStageCount; ++stage_idx) {
        const auto flag = stage_index_to_flag(stage_idx);
        if ((stages & flag) != flag) continue;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t slot = first + i;
            if (slot >= CommandListState::kMaxRootParams) break;
            state->bound_tables[stage_idx][slot] = tables[i];
        }
    }
}
```

### Modify `extraction_manager::on_dispatch`

```cpp
// Before:
//   if (state->compute_srvs[slot].handle == 0) { ... }
//   const auto src_resource = dev->get_resource_from_view(state->compute_srvs[slot]);
//
// After:
//   const auto table = state->bound_tables[stage_compute][root_param];
//   const auto* data = descriptor_tracker().lookup(table, slot);
//   if (!data || data->view.handle == 0) { ... }
//   const auto src_resource = dev->get_resource_from_view(data->view);
```

The `root_param` for the MV extraction config defaults to 0 (the first root parameter of the bound layout). We surface it in the static-table SemanticConfig:

```cpp
struct SemanticConfig {
    const char* name;
    ffxiv::GroupId group;
    int srv_stage;       // 0..5; -1 = N/A
    int srv_root_param;  // typically 0 for DX11 SRV-only roots
    int srv_slot;        // binding within the table
    int rt_index;        // -1 = N/A (compute path)
    bool enabled;
};

constexpr SemanticConfig kSemanticTable[] = {
    // MOTIONVECTORS: compute stage (5), root param 0, slot 3, no RT
    { "MOTIONVECTORS", ffxiv::GroupId::MotionVectors, 5, 0, 3, -1, true  },
    // ... etc
};
```

### New: `extraction/srv_census.{h,cpp}`

Mirror of `rt_census`. Opt-in, capped, records (resource, group, stage, slot) tuples:

```cpp
struct SRVCensusRecord {
    uint64_t            resource_handle = 0;
    reshade::api::format format = reshade::api::format::unknown;
    uint32_t            width = 0;
    uint32_t            height = 0;

    uint64_t            total_binds = 0;
    std::array<uint64_t, ffxiv::kGroupCount> binds_by_group{};
    std::array<uint64_t, 16> binds_by_slot{};  // per (stage, slot)

    uint64_t            first_seen_frame = 0;
    uint64_t            last_seen_frame = 0;
};

class SRVCensus {
public:
    static constexpr std::size_t kMaxRecords = 1024;

    void set_enabled(bool on);
    bool enabled() const;
    bool capacity_reached() const;
    void reset();

    // Called from on_draw / on_dispatch when the active shader's group is
    // classified. Walks the cmd_list's bound_tables for the relevant stage,
    // queries descriptor_tracker for each slot, records the resource.
    void note_at_event(reshade::api::device* dev,
                       const CommandListState& state,
                       std::size_t stage_index,
                       ffxiv::GroupId group,
                       uint64_t frame_index);

    std::vector<SRVCensusRecord> snapshot() const;
    std::size_t record_count() const;

private:
    mutable std::mutex mutex_;
    std::atomic<bool> enabled_{false};
    std::unordered_map<uint64_t, SRVCensusRecord> records_;
};
```

When enabled, fires from `on_draw` (with `stage_index = pixel`) and `on_dispatch` (with `stage_index = compute`) only for classified-group draws. Burns ~10-20 µs per classified event when enabled — explicit toggle is fine.

### Extend `extraction_manager::ProbeConfig`

Add `srv_root_param` field. The probe's runtime extraction in `on_draw`/`on_dispatch` walks the same path as production semantics when `is_pixel == false`. Existing `is_pixel == true` (RTV probe) is unchanged.

```cpp
struct ProbeConfig {
    std::string     semantic_name = "ALBEDO_PROBE";
    ffxiv::GroupId  source_group  = ffxiv::GroupId::None;
    bool            is_pixel      = true;
    int             rt_index      = -1; // for is_pixel=true (RTV path)
    int             srv_stage     = -1; // for is_pixel=false (SRV path): 0..5
    int             srv_root_param = 0;
    int             srv_slot      = -1;
};
```

API JSON shape:
```json
{ "semantic_name": "ALBEDO_PROBE",
  "source_group": "Normals",
  "path": "pixel_rtv" | "pixel_srv" | "compute_srv",
  "rt_index": 2,             // for pixel_rtv
  "srv_root_param": 0,       // for *_srv paths
  "srv_slot": 7 }            // for *_srv paths
```

### New API endpoints

- `GET /api/v1/diagnostics/srv-census` — mirror of rt-census endpoint
- `POST /api/v1/diagnostics/srv-census/enable {"enabled": bool}`
- `POST /api/v1/diagnostics/srv-census/reset`

Existing `/api/v1/extraction/probe` PUT body gains the new `path` value and `srv_*` fields.

### New metric categories

In `event_metrics.h`:
- `UpdateDescriptorTables`
- `CopyDescriptorTables`
- `BindDescriptorTables`

## Implementation order

1. `descriptor_tracking.{h,cpp}` — device-global state + on_update/on_copy
2. Extend `command_list_state.h` with `bound_tables`
3. Add three new event handlers in `event_router.cpp` + register them
4. Modify `extraction_manager::on_dispatch` and `on_draw` to use the new lookup path
5. Add `srv_census.{h,cpp}`
6. Extend `ProbeConfig` + the `configure_probe` validation + the `on_draw`/`on_dispatch` extraction logic
7. New API endpoints in `instrumentation_server.cpp`
8. New metric categories in `event_metrics.{h,cpp}`
9. Overlay updates — show SRV census state next to RT census
10. vcxproj + filters
11. Build + deploy

## Verification

1. After v0.14 boot: overlay should show `MOTIONVECTORS  copies > 0  src=WxH` (the source resource resolved successfully).
2. `GET /api/v1/extraction/status` returns non-zero `copy_count` for MOTIONVECTORS.
3. Enable SRV census → query `/api/v1/diagnostics/srv-census` → records contain non-zero entries with `binds_by_group[Normals] > 0` indicating Normals shaders sampling textures via SRV.
4. Configure probe at `path="pixel_srv", group="Normals", srv_stage=4 (pixel), srv_slot=0` → albedo_hunt.fx visualizes the first SRV bound by Normals shaders. Confirms the SRV-extraction loop works end-to-end.

## Risks

- **Descriptor heap lifetime.** If FFXIV recycles `descriptor_table` handles across destroys, our cache could return stale data. ReShade's API contract should prevent this, but we'll log first-100 destroys to confirm.
- **Root-parameter discovery.** We assume `srv_root_param=0` for the MV path. If FFXIV uses multiple root params for a single CSSetShaderResources call, slot 3 might live in a different table. The first-100 `bind_descriptor_tables` log will surface the actual layout.
- **Memory pressure from device-global heap tracker.** Bounded by the number of active descriptor tables, which is typically small (~dozens). Not a concern unless FFXIV stress-tests it.

## Defer to v0.14b (post-stable v0.14)

- Phase 2b production exposure: `runtime->update_texture_bindings("MOTIONVECTORS", ...)` once copies are stable.
- Real `ffxiv_crashpad.fx` integration test (community shader consumes MOTIONVECTORS).
- NORMALS / MATERIAL / DECALS production exposure (Phase 3 — mechanical replication once MV is proven).
