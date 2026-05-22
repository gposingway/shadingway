# v0.16 — Full state tracking + UI bypass

**Goal:** Port REST's `state_tracking` 1:1 (adapted to our codebase), then call `runtime->render_effects()` before the first UI draw of each frame so ReShade's post-processing lands underneath the HUD rather than blurring it.

## Discovery

Calling `render_effects()` mid-frame issues GPU commands using whatever state our addon happens to set up. The game's subsequent draws then inherit that state — wrong viewport, wrong blend mode, wrong descriptor tables, wrong dynamic state — producing visual corruption (flickering UI, missing icons, wrong colors).

REST's `state_tracking` ([`StateTracking.{h,cpp}`](../../REST/src/StateTracking.cpp)) snapshots full cmd_list state before `render_effects()` and restores it after. ~700 LoC. Hard-won edge cases over years of community use.

**Approach:** carefully port to our naming, structure, and conventions. **Conservative on omissions** — when in doubt, port it. Anything we leave out becomes a visual-regression source later.

## What REST tracks (full inventory)

| State | REST source | Our v0.13.3 status | Required for UI bypass |
|---|---|---|---|
| Pipeline handle | StateTracking.{h,cpp} | We store hashes, not handle | YES |
| Render targets + depth stencil | StateTracking | ✓ tracked | YES |
| Viewports (array) | StateTracking | ✗ | YES |
| Scissor rects (array) | StateTracking | ✗ | YES |
| Primitive topology | StateTracking | ✗ | YES |
| Blend constant | StateTracking | ✗ | YES |
| Sample mask | StateTracking | ✗ | YES |
| Stencil reference value | StateTracking | ✗ | YES |
| Depth bias (3 floats) | StateTracking | ✗ | YES |
| Per-stage descriptor tables (6 stages) | StateTracking + DescriptorTracking | ✗ in v0.13.3; v0.14 adds compute, v0.16 extends to all 6 | YES |
| Push constants | StateTracking | ✗ | Skip — DX11 doesn't use |
| DX9-only states | StateTracking (legacy) | n/a | Skip — FFXIV is DX11 |
| Stream-output buffers | (not in StateTracking; ResourceManager?) | ✗ | Skip — FFXIV doesn't use |
| Tessellation factors | (limited) | ✗ | Skip for v1; revisit if visual regression appears |

## Our adaptation

### Extend `pipeline/command_list_state.h`

```cpp
struct CommandListState {
    // ============ Existing (v0.13.3) ============
    uint32_t active_ps_hash = kUnknownHash;
    uint32_t active_cs_hash = kUnknownHash;
    std::array<reshade::api::resource_view, kMaxRenderTargets> render_targets{};
    uint32_t render_target_count = 0;
    reshade::api::resource_view depth_stencil{ 0 };

    // ============ v0.14 (descriptor tracking) ============
    // Pre-v0.16, this was 'compute_srvs[16]' indexed by slot; v0.14 generalized
    // it. v0.16 doesn't change the shape.
    static constexpr std::size_t kStageCount = 6;
    static constexpr std::size_t kMaxRootParams = 16;
    std::array<std::array<reshade::api::descriptor_table, kMaxRootParams>,
               kStageCount> bound_tables;

    // ============ v0.16 (full state tracking) ============
    reshade::api::pipeline current_pipeline{ 0 };
    reshade::api::pipeline_layout bound_layout{ 0 };  // for state restore correctness

    static constexpr std::size_t kMaxViewports = 16;
    std::array<reshade::api::viewport, kMaxViewports> viewports{};
    uint32_t viewport_count = 0;

    std::array<reshade::api::rect, kMaxViewports> scissors{};
    uint32_t scissor_count = 0;

    reshade::api::primitive_topology topology = reshade::api::primitive_topology::undefined;
    uint32_t blend_constant = 0;       // packed RGBA8
    uint32_t sample_mask = 0xFFFFFFFFu;
    uint32_t stencil_ref = 0;
    float    depth_bias = 0.0f;
    float    depth_bias_clamp = 0.0f;
    float    depth_bias_slope_scaled = 0.0f;

    // Used by extraction/ui_bypass to ensure render_effects fires at most
    // once per frame, even if multiple UI-group draws happen.
    bool     rendered_effects_this_frame = false;

    void reset() {
        // ... reset all of the above to defaults
    }
};
```

### New module: `pipeline/state_tracking.{h,cpp}`

```cpp
namespace shadingway::pipeline::state_tracking {

// Opaque snapshot blob. Currently just a value copy of CommandListState,
// but typed separately to keep the snapshot/apply API stable if we change
// the underlying state struct later.
struct StateSnapshot {
    CommandListState state;
};

// Capture the current cmd_list's tracked state. Cheap — just a struct copy.
StateSnapshot capture(reshade::api::command_list* cmd_list);

// Apply a snapshot back to the cmd_list. Issues ReShade API calls to
// re-bind every tracked piece of state in the documented restore order:
//
//   1. pipeline (must come first — affects state object interpretation)
//   2. render targets + depth stencil
//   3. viewports
//   4. scissors
//   5. descriptor tables per shader stage (v=0, h=1, d=2, g=3, p=4, c=5)
//   6. dynamic state (blend constant, sample mask, stencil ref, depth bias 3-tuple)
//   7. primitive topology
//
// ORDER MATTERS. Pipeline first because state objects can have different
// semantics depending on the pipeline. Descriptor tables before dynamic state
// because some drivers reset dynamic state on table re-bind. Etc.
void apply(reshade::api::command_list* cmd_list, const StateSnapshot& snap);

} // namespace
```

### New event handlers in `event_router.cpp`

```cpp
void on_bind_viewports(reshade::api::command_list* cl, uint32_t first,
                       uint32_t count, const reshade::api::viewport* vps) {
    metrics::ScopedTimer _t(metrics::Category::BindViewports);
    if (!g_enabled.load(std::memory_order_acquire)) return;
    auto* s = cl->get_private_data<CommandListState>();
    if (!s) return;
    const uint32_t cap = static_cast<uint32_t>(s->viewports.size());
    for (uint32_t i = 0; i < count && (first + i) < cap; ++i) {
        s->viewports[first + i] = vps[i];
    }
    s->viewport_count = std::max(s->viewport_count, first + count);
}

void on_bind_scissor_rects(reshade::api::command_list* cl, uint32_t first,
                           uint32_t count, const reshade::api::rect* rs) {
    metrics::ScopedTimer _t(metrics::Category::BindScissorRects);
    if (!g_enabled.load(std::memory_order_acquire)) return;
    auto* s = cl->get_private_data<CommandListState>();
    if (!s) return;
    const uint32_t cap = static_cast<uint32_t>(s->scissors.size());
    for (uint32_t i = 0; i < count && (first + i) < cap; ++i) {
        s->scissors[first + i] = rs[i];
    }
    s->scissor_count = std::max(s->scissor_count, first + count);
}

void on_bind_pipeline_states(reshade::api::command_list* cl, uint32_t count,
                             const reshade::api::dynamic_state* states,
                             const uint32_t* values) {
    metrics::ScopedTimer _t(metrics::Category::BindPipelineStates);
    if (!g_enabled.load(std::memory_order_acquire)) return;
    auto* s = cl->get_private_data<CommandListState>();
    if (!s) return;
    for (uint32_t i = 0; i < count; ++i) {
        switch (states[i]) {
            case reshade::api::dynamic_state::blend_constant:
                s->blend_constant = values[i]; break;
            case reshade::api::dynamic_state::sample_mask:
                s->sample_mask = values[i]; break;
            case reshade::api::dynamic_state::stencil_reference_value:
                s->stencil_ref = values[i]; break;
            case reshade::api::dynamic_state::primitive_topology:
                s->topology = static_cast<reshade::api::primitive_topology>(values[i]); break;
            case reshade::api::dynamic_state::depth_bias:
                std::memcpy(&s->depth_bias, &values[i], 4); break;
            case reshade::api::dynamic_state::depth_bias_clamp:
                std::memcpy(&s->depth_bias_clamp, &values[i], 4); break;
            case reshade::api::dynamic_state::depth_bias_slope_scaled:
                std::memcpy(&s->depth_bias_slope_scaled, &values[i], 4); break;
            default: break;  // states we don't restore (line widths, etc.) ignored
        }
    }
}
```

Extend the existing `on_bind_pipeline` to also store `current_pipeline` and `bound_layout` (currently it only stores hashes for our classification path):

```cpp
void on_bind_pipeline(command_list* cl, pipeline_stage stages, pipeline handle) {
    metrics::ScopedTimer _t(metrics::Category::BindPipeline);
    if (!g_enabled.load(std::memory_order_acquire)) return;
    auto* s = cl->get_private_data<CommandListState>();
    if (!s) return;
    // existing hash tracking ...
    s->current_pipeline = handle;
    shader_profiles().note_bind(handle.handle);
}
```

(For `bound_layout`, ReShade emits it via `bind_descriptor_tables`'s layout parameter, which v0.14 already records — we propagate to a state field for restore.)

### New module: `extraction/ui_bypass.{h,cpp}`

```cpp
namespace shadingway::extraction {

class UiBypass {
public:
    void on_init_device(reshade::api::device*);
    void on_destroy_device(reshade::api::device*);
    void on_init_effect_runtime(reshade::api::effect_runtime*);
    void on_destroy_effect_runtime(reshade::api::effect_runtime*);

    void set_enabled(bool on);
    bool enabled() const;

    // Hooked from on_draw* — checks if active_ps's group is UI/UI_2 and
    // if so, calls render_effects() + state restore for the first UI draw
    // of the frame.
    void note_draw_with_classified_group(reshade::api::command_list* cl,
                                         ffxiv::GroupId group);

    // Reset per-frame state.
    void on_present(uint64_t frame_index);

    struct Snapshot {
        bool     enabled = false;
        uint64_t triggers_total = 0;
        uint64_t triggers_this_session = 0;
        uint64_t last_trigger_frame = 0;
        std::string last_error;
    };
    Snapshot snapshot() const;

private:
    std::atomic<bool> enabled_{true};
    std::atomic<reshade::api::effect_runtime*> runtime_{nullptr};
    // ... stats ...
};

UiBypass& ui_bypass();

} // namespace
```

The trigger logic:

```cpp
void UiBypass::note_draw_with_classified_group(command_list* cl, GroupId group) {
    if (!enabled_.load()) return;
    if (group != GroupId::UI && group != GroupId::UI_2) return;
    auto* s = cl->get_private_data<CommandListState>();
    if (!s || s->rendered_effects_this_frame) return;

    auto* rt = runtime_.load();
    if (rt == nullptr) return;

    // CAPTURE → RENDER → RESTORE
    auto snap = state_tracking::capture(cl);
    rt->render_effects(cl, { 0 }, { 0 });   // {0},{0} = use the back buffer ReShade tracks
    state_tracking::apply(cl, snap);

    s->rendered_effects_this_frame = true;
    ++triggers_total_;
    ++triggers_this_session_;
    last_trigger_frame_ = current_frame_;
}
```

Wire into `event_router::check_pixel_hash_on_draw`:

```cpp
void check_pixel_hash_on_draw(command_list* cmd_list) {
    auto* state = cmd_list->get_private_data<CommandListState>();
    if (!state) return;
    if (state->active_ps_hash == kUnknownHash) return;
    const auto group = resolve_pixel(state->active_ps_hash);
    if (group != ffxiv::GroupId::None) {
        // existing counters + resolution observation ...
        extraction::ui_bypass().note_draw_with_classified_group(cmd_list, group);
    }
    // ...
}
```

And reset the per-frame flag on `reshade_present`:

```cpp
void on_reshade_present(effect_runtime* runtime) {
    metrics::ScopedTimer _t(metrics::Category::Present);
    if (!g_enabled.load(std::memory_order_acquire)) return;
    // existing work ...
    extraction::ui_bypass().on_present(frame_stats().snapshot().frame_index);
}
```

`on_present` for ui_bypass walks every active cmd_list and resets `rendered_effects_this_frame = false`. Tricky because ReShade doesn't give us "iterate cmd_lists". Alternative: reset the flag at the START of each cmd_list's first draw (in `on_reset_command_list`). Simpler and works with ReShade's lifecycle.

### Cooperative mode interaction

When REST is detected (`mode == Cooperative`), `ui_bypass.enabled` defaults to false. REST is doing the bypass; we don't compete. The setting is overridable via API.

### API endpoints

- `GET /api/v1/extraction/ui-bypass` — current state + stats
- `POST /api/v1/extraction/ui-bypass/enable {"enabled": bool}`

### Metric categories

In `event_metrics.h`:
- `BindViewports`
- `BindScissorRects`
- `BindPipelineStates`
- `UiBypassTrigger` (we time the snapshot+render+apply sequence to see how much frame time it takes)

## File layout

| File | LoC (est) | Purpose |
|---|---:|---|
| `pipeline/state_tracking.h` | 60 | `StateSnapshot`, `capture`, `apply` |
| `pipeline/state_tracking.cpp` | 350 | Restore sequence — pipeline → RTs → viewports → scissors → tables → dynamic → topology |
| `extraction/ui_bypass.h` | 70 | `UiBypass` class |
| `extraction/ui_bypass.cpp` | 220 | Trigger logic + lifecycle + stats |
| Extend `command_list_state.h` | +60 | New state fields |
| Extend `event_router.cpp` | +120 | Three new event handlers + register + extend bind_pipeline + note_draw integration |
| Extend `instrumentation_server.cpp` | +60 | UI bypass endpoints |
| Extend `ui/overlay.cpp` | +80 | UI bypass status panel |
| Extend `event_metrics.{h,cpp}` | +16 | New categories |
| Extend `dllmain.cpp` | +6 | Lifecycle wiring |
| **Total** | **~1040** | |

## Implementation order

1. Extend `CommandListState` with new fields + reset
2. Add event handlers in `event_router.cpp` for viewports, scissors, pipeline_states
3. Extend `on_bind_pipeline` to track `current_pipeline` and `bound_layout`
4. `state_tracking.{h,cpp}` — capture + apply
5. Verify capture/apply round-trip via a synthetic test (capture state, immediately apply, verify cmd_list state unchanged — purely a sanity check)
6. `ui_bypass.{h,cpp}` — class + lifecycle
7. Wire `note_draw_with_classified_group` into `check_pixel_hash_on_draw`
8. Reset `rendered_effects_this_frame` per-cmd_list on `reset_command_list`
9. Hook runtime lifecycle from `event_router::on_init_effect_runtime` / `on_destroy_effect_runtime`
10. API endpoints
11. Overlay panel
12. vcxproj/filters
13. Build + deploy

## Verification

1. Install a ReShade effect that visibly affects the screen (strong DOF, vignette, color grading). With UI bypass DISABLED: world AND HUD both affected.
2. Enable UI bypass via overlay button or API. Toggle effect: world affected, HUD unaffected. Sharp HUD/icons.
3. Open in-game menus, character window, market board — all UI elements should stay sharp.
4. Combat scene: action bars, party list, chat all stay sharp; world post-effect intact.
5. `GET /api/v1/extraction/ui-bypass` shows `triggers_per_frame ≈ 1.0` and growing `triggers_total`.
6. Toggle off → confirm UI is affected again, no triggers fire.
7. Metric category `UiBypassTrigger` shows mean ~50-200 µs per trigger (capture + render_effects internal + apply).

## Risks

- **Missing-state bugs.** The single biggest risk. REST's restore order has been tuned across many edge cases. If we miss a state — e.g., a particular dynamic state value, or an obscure descriptor binding — we get visual artifacts in specific scenes (combat skills with custom blend modes, certain GPU particle systems). Mitigation: ship with a diagnostic mode that logs "applied state delta" so we can compare against REST behavior empirically.
- **Per-frame `triggers_per_frame > 1`.** Means our "first UI draw of the frame" detection is failing — likely because we're resetting `rendered_effects_this_frame` incorrectly. The cmd_list lifecycle nuance matters here.
- **render_effects() failure modes.** If ReShade's effect runtime isn't fully initialized, the call can fail silently. The implementation already has a runtime null-check; we should also log first-100 failures.
- **Cooperative-mode regression.** If we mis-detect REST, we might double-bypass (REST AND us call render_effects). Mitigation: hard-default `ui_bypass.enabled = false` in Cooperative mode regardless of saved settings, requiring explicit opt-in.
- **DX9 path doesn't exist in our scope** (FFXIV is DX11), so we don't need REST's DX9 fixups.

## Defer to v0.16b

- Per-cmd_list test mode that validates capture→apply round-trip on every present (computes diff between pre-snapshot and post-apply state, alerts on mismatch). Useful for debugging visual regressions.
- Configurable bypass-trigger granularity ("trigger before UI" vs "trigger before HUD elements" vs "trigger before tooltips") — currently we just bypass before the first UI-group draw of the frame.
