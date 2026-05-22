# v0.15 — Self-healing constant buffer discovery + extraction + uniform exposure

**Goal:** Expose FFXIV's camera matrices (view, projection, viewProj, inverse variants), camera position, time, and any other discoverable per-frame constants to ReShade `.fx` shaders via the standard `uniform float4x4 m < source = "g_View"; >` pattern. **Self-healing across patches by design** — no sigmatch.

## Discovery

REST exposes camera matrices via `ConstantCopyFFXIV.cpp` + a sigmatch scan of `ffxiv_dx11.exe`. The pattern: find a known byte sequence near the matrix-write call, then MinHook the constant-buffer `Map` call, copy out the matrix data. Brittle by definition — every FFXIV patch shifts code addresses and may change the sigmatch target.

**The insight:** every DXBC shader carries an **RDEF chunk** declaring its constant buffer layouts at HLSL source level. The chunk lists each CB's name, slot, size, and the **named variables inside** (offset, size, type — `g_View`, `float4x4`, offset `0x40`, etc.). FFXIV patches change *bytecode* — they don't restructure renderer-level CB layouts unless they fundamentally rewrite the renderer.

So instead of memory-scanning the game DLL, we **discover constants from the shader corpus**. Then capture them via standard ReShade `map_buffer_region` events. No MinHook. No game-DLL pattern matching.

## Architecture

Three phases, each a self-contained module:

### Phase A — Discovery (analysis stage)

```
For each shader profile with parsed RDEF + assigned group:
  Walk each CB descriptor:
    For each variable within the CB:
      tuple_key := (cb_slot, offset, size_bytes, hlsl_type)
      identity   := (group, tuple_key, hlsl_name)
      frequency_table[identity]++

After N profiles processed (or on-demand via API):
  Promote any (tuple_key, name) appearing in >promotion_threshold% of group members
    → ConstantDescriptor
  Multiple groups can promote the same tuple_key — that's the strongest signal
  (e.g., "g_View at CB2 offset 0x40" promoted by Normals, Decals, AND Material)
```

Each promotion is **probabilistic and observable**. Users can query the frequency table via API and adjust thresholds.

#### Files

- `pipeline/dxbc_rdef.{h,cpp}` — RDEF chunk parser. Mirrors the existing OSGN/ISGN walker. Output type:

```cpp
struct CbVariable {
    std::string  name;       // "g_View"
    uint32_t     start_offset_bytes;
    uint32_t     size_bytes;
    enum class Type : uint8_t {
        Unknown, Float, Float2, Float3, Float4,
        Int, Int2, Int3, Int4,
        Float4x4, Float4x3, Float3x3,
        StructOpaque
    } type = Type::Unknown;
    uint32_t     element_count = 1;  // 1 = scalar, >1 = array
};

struct CbDescriptor {
    std::string             name;          // "GlobalParameters"
    uint32_t                bind_point;    // CB slot
    uint32_t                bind_count;
    uint32_t                size_bytes;    // total CB size
    std::vector<CbVariable> variables;
};

struct ParsedRdef {
    bool                       valid = false;
    std::vector<CbDescriptor>  constant_buffers;
};

ParsedRdef parse_rdef(const uint8_t* dxbc, std::size_t size);
```

- Extend `pipeline/shader_profile.h` with `ParsedRdef parsed_rdef;` and `std::atomic<bool> rdef_parsed{false};`. Mirror existing `dxbc_parsed`.

- New stage worker in `resolution_pipeline.cpp`:

```cpp
// Stage 4.5: RDEF parsing. Runs in parallel with signature matching since
// signature matching needs only OSGN/ISGN, not RDEF.
class RdefStageJob final : public StageJob {
    // Drains shader_profiles().handles_needing_rdef_parse() and calls
    // parse_rdef + shader_profiles().set_parsed_rdef.
};
```

Add `handles_needing_rdef_parse()` to `ShaderProfileTable`, and `set_parsed_rdef()`. Mirror existing methods.

- `pipeline/constant_discovery.{h,cpp}` — statistical aggregator:

```cpp
struct DiscoveredConstant {
    std::string       canonical_name;  // user-facing label ("g_View", or anonymized "cb2_off40_mat4")
    uint32_t          cb_slot;
    uint32_t          offset_bytes;
    uint32_t          size_bytes;
    CbVariable::Type  type;
    uint32_t          element_count;

    // Promotion evidence
    std::map<ffxiv::GroupId, uint64_t> group_read_counts;
    uint64_t          first_promoted_frame = 0;
    double            best_group_share     = 0.0;  // max(group_read_counts[g] / group_total_count)
};

class ConstantDiscovery {
public:
    static constexpr double kPromotionThreshold = 0.50;     // 50% of group's shaders must read it
    static constexpr uint64_t kMinAbsoluteReads = 100;       // and at least 100 absolute reads

    // Called by RdefStageJob after parsing each profile's RDEF.
    void note_profile(const ShaderProfileSnapshot& snap, const ParsedRdef& rdef);

    // Triggers promotion sweep — called on a configurable cadence
    // (e.g., every 60 presents during Discovering, on-demand via Job otherwise).
    void run_promotion_sweep();

    // Discovered constants, snapshot.
    std::vector<DiscoveredConstant> list_promoted() const;

    // Full frequency table (for API + UI debugging).
    struct FrequencyEntry {
        uint32_t cb_slot;
        uint32_t offset_bytes;
        uint32_t size_bytes;
        CbVariable::Type type;
        std::string most_common_name;
        std::map<ffxiv::GroupId, uint64_t> group_counts;
    };
    std::vector<FrequencyEntry> list_frequency_table() const;

    // User can override the canonical name (e.g., to label an anonymous
    // tuple as "g_View" when RDEF stripped). Persists to settings.
    bool set_label(uint32_t cb_slot, uint32_t offset, uint32_t size,
                  CbVariable::Type type, std::string label);
};

ConstantDiscovery& constant_discovery();
```

### Phase B — Extraction (runtime capture)

The game writes constant buffers via Map/Memcpy/Unmap or via UpdateSubresource. Both fire ReShade events. We hook them, identify "this CB is one of our discovered tracking targets", and capture the relevant byte ranges.

```cpp
// extraction/constant_extraction.{h,cpp}

struct ConstantSlot {
    DiscoveredConstant  descriptor;
    std::vector<uint8_t> latest_value;  // size_bytes; populated on each capture
    uint64_t            last_capture_frame = 0;
    uint64_t            capture_count = 0;
    std::string         last_error;
};

class ConstantExtraction {
public:
    void on_init_device(reshade::api::device*);
    void on_destroy_device(reshade::api::device*);
    void on_init_effect_runtime(reshade::api::effect_runtime*);
    void on_destroy_effect_runtime(reshade::api::effect_runtime*);

    // Adds/removes a discovered constant from active tracking.
    void track(const DiscoveredConstant& dc);
    void untrack(const std::string& canonical_name);

    // Hooked from event_router. Called when game maps a CB resource for
    // write — if the resource has been observed bound at the cb_slot we're
    // tracking, record the mapped pointer so we can read at unmap time.
    void on_map_buffer_region(reshade::api::device* dev,
                              reshade::api::resource res,
                              uint64_t offset, uint64_t size,
                              reshade::api::map_access access,
                              void** data_ptr);
    void on_unmap_buffer_region(reshade::api::device* dev,
                               reshade::api::resource res);

    // Update_buffer_region is the non-Map variant — game passes data inline.
    void on_update_buffer_region(reshade::api::device* dev,
                                 const void* data,
                                 reshade::api::resource res,
                                 uint64_t offset, uint64_t size);

    // Per-frame: push captured values into ReShade uniforms.
    void on_present(uint64_t frame_index);

    // Diagnostics
    struct Snapshot {
        std::vector<ConstantSlot> slots;
    };
    Snapshot snapshot() const;
};
```

The tricky bit is **resource → CB-slot mapping**. We learn this from `bind_descriptor_tables` (v0.14 infra): when a buffer resource is bound at CB slot 2 via a `descriptor_type::constant_buffer` descriptor, we record `resource_handle → cb_slot`. Then at `on_map_buffer_region`, we look up the slot and capture the bytes at the configured offset.

This depends on v0.14's descriptor tracking. The slot binding event for CBs is the same `bind_descriptor_tables` + `update_descriptor_tables` pair that carries SRVs.

### Phase C — Exposure (ReShade uniforms)

```cpp
void ConstantExtraction::on_present(uint64_t frame_index) {
    if (runtime_ == nullptr) return;
    std::lock_guard lock(mutex_);
    for (const auto& slot : slots_) {
        if (slot.latest_value.empty()) continue;
        // ReShade looks up the .fx-side `< source = "name"; >` annotation.
        runtime_->update_uniform_value(
            slot.descriptor.canonical_name.c_str(),
            slot.latest_value.data(),
            slot.latest_value.size());
    }
}
```

`.fx` side:

```hlsl
uniform float4x4 g_View < source = "g_View"; >;
uniform float4x4 g_Proj < source = "g_Proj"; >;
uniform float3   g_CameraPosition < source = "g_CameraPosition"; >;

// In shader: project a screen-space UV back to world space via
//   float4 world_pos = mul(inverse(g_View) * inverse(g_Proj), float4(uv, depth, 1.0));
```

## File layout

| New file | Lines (est) | Purpose |
|---|---:|---|
| `pipeline/dxbc_rdef.h` | 60 | Types: `CbVariable`, `CbDescriptor`, `ParsedRdef` |
| `pipeline/dxbc_rdef.cpp` | 250 | RDEF chunk walker |
| `pipeline/constant_discovery.h` | 80 | `DiscoveredConstant`, `ConstantDiscovery` class |
| `pipeline/constant_discovery.cpp` | 250 | Frequency table, promotion logic, label persistence |
| `extraction/constant_extraction.h` | 70 | `ConstantSlot`, `ConstantExtraction` class |
| `extraction/constant_extraction.cpp` | 350 | Map/unmap/update hooks, capture, exposure |
| Extend `shader_profile.{h,cpp}` | +60 | `parsed_rdef`, `rdef_parsed`, `set_parsed_rdef`, `handles_needing_rdef_parse` |
| Extend `resolution_pipeline.cpp` | +80 | `RdefStageJob` |
| Extend `instrumentation_server.cpp` | +180 | New endpoints (below) |
| Extend `ui/overlay.cpp` | +120 | Constants panel |
| Extend `event_router.cpp` | +100 | Three new event hooks + registrations |
| Extend `event_metrics.{h,cpp}` | +12 | New categories |
| **Total** | **~1610** | |

## New API endpoints

- `GET /api/v1/constants/frequency` — full frequency table (every observed tuple + per-group counts)
- `GET /api/v1/constants/discovered` — list of promoted constants
- `GET /api/v1/constants/values` — current captured byte data (base64-encoded + interpreted as float arrays)
- `POST /api/v1/constants/{name}/label {"name": "..."}` — relabel an anonymous tuple
- `POST /api/v1/constants/promote {"cb_slot": N, "offset": M, "size": K, "type": "float4x4", "label": "g_View"}` — force promote a tuple even if it's below threshold
- `POST /api/v1/constants/demote {"name": "g_View"}` — undo promotion
- `POST /api/v1/jobs/constant-discovery-sweep/start` — trigger promotion sweep on-demand (registered as a Job)

## Overlay additions

New collapsible section `Constants` showing:
- Promoted constants table: name | CB slot | offset | type | last capture frame
- Current captured values (matrix grid rendering)
- "Show frequency table" button → modal/expandable with the full grid

## Settings persistence

Add to `shadingway-settings.json`:

```json
{
  "constants": {
    "promotion_threshold_pct": 50,
    "min_absolute_reads": 100,
    "auto_promote": true,
    "labels": {
      "cb2_off40_mat4": "g_View",
      "cb2_off80_mat4": "g_Proj",
      "cb2_off0_float3": "g_CameraPosition"
    }
  }
}
```

The `labels` map persists user-supplied names for anonymous tuples across sessions. Keyed by the deterministic tuple signature.

## Implementation order

1. RDEF parser (`pipeline/dxbc_rdef.{h,cpp}`)
2. Profile field + transitions (`shader_profile.{h,cpp}` extensions, counter updates)
3. New stage worker (`resolution_pipeline.cpp` extensions)
4. Frequency-table aggregator (`pipeline/constant_discovery.{h,cpp}`)
5. Promotion sweep job
6. Map/unmap/update event hooks (`event_router.cpp`)
7. Resource → CB-slot mapping (via v0.14's descriptor tracking)
8. Per-frame `update_uniform_value` push
9. API endpoints
10. Overlay panel
11. Settings persistence
12. vcxproj/filters
13. Build + deploy

## Verification

1. Restart with v0.15 → wait for RDEF stage to finish (a few minutes during steady-state Discovering, or immediate if Settled and stage worker drains the backlog)
2. `GET /api/v1/constants/frequency` → see the candidate tuples ranked by group-share
3. After auto-promotion: `GET /api/v1/constants/discovered` lists promoted entries
4. Install a tiny test .fx shader:

```hlsl
uniform float4x4 g_View < source = "g_View"; >;
float4 PS(float2 uv : TEXCOORD) : SV_Target {
    // Render the view-matrix's diagonal as RGB if non-trivial → visual sanity check
    return float4(g_View[0][0], g_View[1][1], g_View[2][2], 1.0);
}
```

   Diagonal should be roughly `1, 1, 1` when looking straight ahead, and change as you rotate the camera. If it does → discovery + extraction + exposure all working end-to-end.

5. Stress test: rotate camera continuously, watch `GET /api/v1/constants/values` → matrix diagonal entries should change every frame.
6. Verify across a game patch (when one happens): re-run discovery — promoted tuples should still find their targets (RDEF survives).

## Risks

- **RDEF strings stripped in release builds.** If FFXIV strips, we get anonymous tuples and lose the auto-labeling — but discovery still works (anonymous tuples + user-supplied labels via API). Worth confirming early in the build.
- **Map vs UpdateSubresource.** Both paths exist; need to hook both. Verified ReShade emits events for both.
- **CB slot ambiguity.** A single resource can be bound at multiple CB slots in different stages over time. We need to remember the most-recent binding per (resource, stage) pair when mapping for capture. v0.14's descriptor tracking already gives us this — we just query at unmap time.
- **Partial CB updates.** Game might map only the lower N bytes of a 256-byte CB. Our offset+size must fall within the mapped range; if not, skip with diagnostic.
- **Threading: capture timing.** Map/unmap fire on whatever thread the game is on (typically the render thread or a worker). update_uniform_value must fire from the render thread. We buffer captured values in atomic per-slot storage and push them in on_present.

## Defer to v0.15b

- Full automatic camera-math derivation: given g_View and g_Proj, expose `g_ViewProj`, `g_InvViewProj`, `g_ScreenToWorld` as computed uniforms (saves the .fx shader from doing it).
- Bone matrices for character shaders (rare; needed for some advanced effects).
- Per-light data discovery (light direction, color — similar approach but more group-specific).
