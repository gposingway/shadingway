# Lessons Learned

Hard-won discoveries about ReShade, FFXIV's renderer, DirectX 11, and our own
architecture. Each entry captures a symptom → cause → fix that future
maintainers (us) would otherwise rediscover the hard way.

Add entries here when:

- A subtle bug took non-trivial debugging time
- A non-obvious invariant must be preserved
- An API behaves contrary to its documentation or naming

Do **not** add entries about routine version bumps, refactors, or
implementation choices that are obvious from reading the code. Comments and
git history cover those.

---

## ReShade addon API

### `set_preprocessor_definition` triggers an automatic effect reload

Calling `effect_runtime::set_preprocessor_definition(name, value)` marks all
loaded effects as dirty; ReShade queues an automatic reload for the next
frame, which fires the `reshade_reloaded_effects` event.

**Trap:** if the `reshade_reloaded_effects` handler also calls
`set_preprocessor_definition` (e.g., to defensively re-publish definitions),
it triggers another reload → another handler call → infinite loop.

**Fix:** publish definitions only on init and on value-change. Never in the
reload handler. ReShade persists definitions across reloads on its own - no
defensive re-publish is needed.

### Texture exposure: `update_texture_bindings`, NOT `set_resource_name`

The natural-sounding `device::set_resource_name()` is a debug label for
tools like RenderDoc - calling it does NOT expose a texture to .fx
shaders. The actual exposure API is
`effect_runtime::update_texture_bindings(semantic, srv, srv_srgb)`,
paired with `texture x : SEMANTIC;` on the .fx side.

### `render_effects(cmd_list, {0}, {0})` selects the back buffer

Passing `resource_view{0}` for both the RTV and sRGB-RTV args of
`render_effects` tells ReShade to use its tracked back-buffer view.
Use this when bypassing to a generic target; pass an explicit RTV when
you want effects rendered to a specific buffer (e.g., the UI bypass
`CurrentRtvSlot0` mode).

### `render_effects` view args must be a paired (linear, sRGB) duo

The two RTV parameters of `render_effects(cmd_list, rtv, rtv_srgb)` aren't
interchangeable - passing the same view for both compiles and runs without
error but silently breaks `SRGBWriteEnable` passes. Hardware sRGB encoding
only fires when the bound RTV is sRGB-typed; if both args point at the same
linear (UNORM) view, the encode step is skipped and the shader writes
linear values into a buffer the next stage reads as sRGB-encoded. The
visible symptom is CAS-style shaders rendering noticeably darker than
normal. Derive both views from the underlying resource via
`get_resource_from_view` + `format_to_default_typed(fmt, 0/1)` and cache
the pair per resource - the wasted views are cheap; the wrong color
isn't.

### ReShade auto-publishes `ADDON_<NAME>` for every loaded addon

For each registered addon, ReShade's effect compiler defines a
preprocessor macro derived from the addon's exported `NAME`, uppercased
with word boundaries separated by underscores. Examples seen in the
field: REST's `NAME = "ReshadeEffectShaderToggler"` →
`ADDON_RESHADE_EFFECT_SHADER_TOGGLER`; Shadingway's `NAME = "Shadingway"`
→ `ADDON_SHADINGWAY`. Community shaders (KeepUI.fx, CAS.fx, …) rely on
this convention to detect peer addons at compile time without any cooperation from the addon itself - searching an addon's source for
`set_preprocessor_definition` will turn up nothing because ReShade does
the publishing. Use this for "is X installed" checks; use explicit
`set_preprocessor_definition` only for _state_ signals that change at
runtime (e.g., `ADDON_SHADINGWAY_PRESERVE_UI_ACTIVE` flips when the user
toggles UI bypass). Keep the `ADDON_<NAME>_<STATE>` shape for your own
state symbols so they sit in the same namespace as ReShade's presence
symbols.

### `reload_effects` is not a public method - use `reload_effect_next_frame(nullptr)`

The natural-sounding `effect_runtime::reload_effects()` does not exist.
The correct API is `reload_effect_next_frame(const char* effect_name)` with
`nullptr` to reload every loaded effect. The reload is deferred to the next
frame, which makes it safe to call from inside overlay or event-handler
callbacks where an immediate reload would re-enter ReShade.

---

## DirectX 11 / state tracking

### `CSSetShaderResources` does NOT emit `push_descriptors`

In ReShade's DX11 emulation, `CSSetShaderResources` (and friends) translates
to `update_descriptor_tables` + `bind_descriptor_tables`, NOT `push_descriptors`.
A naive "track compute SRVs via `push_descriptors` only" tracker captures
zero of FFXIV's real compute-stage bindings.

**Required architecture (two-tier):**

1. **Device-global descriptor-heap state** - maps `descriptor_table` handle →
   vector of slot payloads (SRV / sampler / CBV). Populated by
   `update_descriptor_tables` and `copy_descriptor_tables`.
2. **Per-cmd_list root-table bindings** - records "stage S, root_param R is
   bound to descriptor_table T". Populated by `bind_descriptor_tables` and
   `push_descriptors`.

Extraction queries (stage, root_param, binding) → walks both tiers → returns
the resource view. See `pipeline/descriptor_tracking.{h,cpp}`.

### Synthetic `bind_descriptor_tables` calls cause access violations in `dxgi.dll`

When restoring command-list state via the ReShade API after a `render_effects`
call (UI bypass path), do NOT replay descriptor-table binds using synthetic
`descriptor_table` handles built from tracked SRV pointers. DX11's internal
dereference of those handles inside `dxgi.dll` faults.

**Fix:** use real `push_descriptors` calls with the actual SRV data. We
discovered this by SEH-attributing each phase of the bypass (capture / render /
apply) to isolate the faulting module, then matching the fault site against
REST's published state-tracking restore code.

### `bind_descriptor_tables` requires a non-null `pipeline_layout`

Calling `cmd_list->bind_descriptor_tables` with `pipeline_layout{0}` causes
an access violation in `dxgi.dll` on DX11 - the layout handle is dereferenced
internally even though the docs don't require it. Capture the layout at
`bind_descriptor_tables` / `push_descriptors` time and re-bind with the same
handle on restore.

### Continuous state tracking beats immediate-capture

The pattern `capture() → render_effects() → apply()` is fragile: if any
per-event hook hasn't filled every field by the moment of capture (race,
or a state field not tracked), the snapshot is incomplete and apply
restores stale state - game draws break, sometimes via SEH.

The robust pattern: keep the cmd-list's private-data state struct
continuously updated by per-event hooks (`bind_render_targets`,
`bind_pipeline`, `bind_viewports`, `bind_pipeline_states`,
`push_descriptors`, `bind_descriptor_tables`). At bypass time, just call
`render_effects()` and then `apply()` reading the live struct - no
mid-frame capture step.

### Boot-phase gating handles other-addon races (Dalamud, etc.)

UI Bypass enabling immediately on `init_effect_runtime` races with
other addons (notably Dalamud) creating their ImGui overlay pipelines.
The race produced SEH faults during boot but never in steady state.

**Fix:** a `BootSequencer` with explicit phases (`AddonLoaded` →
`DeviceReady` → `RuntimeReady` → `FirstPresent` → `ResolutionSettled`
→ `PipelinesStable` → `DalamudReady`). Modules register their required
phase; bypass waits for `DalamudReady` if Dalamud is detected, falls
back to `PipelinesStable` otherwise. See `core/boot_sequencer.{h,cpp}`.

### State-tracking restore order matters

When restoring cmd-list state after `render_effects()`, the order of API
calls is not interchangeable. Documented restore sequence:

1. **Pipeline first** - state objects can mean different things depending
   on the pipeline they're attached to.
2. Render targets + depth stencil.
3. Viewports, then scissors.
4. Descriptor tables per shader stage (vs=0, hs=1, ds=2, gs=3, ps=4, cs=5)
   - and BEFORE dynamic state, because some drivers reset dynamic state
     on a descriptor-table re-bind.
5. Dynamic state - blend constant, sample mask, stencil ref, depth bias trio.
6. Primitive topology last.

Skipping or reordering steps produces visual artifacts that show up only
in specific scenes (custom blend-mode skills, certain particle systems).

### `OMSetRenderTargets` with fewer RTs unbinds the higher slots

DX11 binds are full state-replacing, not incremental. When the bind handler
sees `count=1`, slots 1-7 must be cleared in the cmd-list private data,
otherwise stale RTVs from earlier passes leak into draws that bound fewer RTs.

### A "group" in REST's classification can include both single-RT and multi-RT shader variants

The same FFXIV shader-group label (e.g., `Normals`, classified by REST via
many shader hashes) can fire in BOTH a single-RT context (slot 0 = pure
normals output, RGBA16F) and a 5-RT MRT context (BGRA8/BGRA8/BGRA8/RGBA16F/
BGRA8, used during the G-buffer fill of static environment geometry).

The draw-bindings diagnostic captures the first N matches per group; if the
first N happen to all be one variant, the other variant is invisible until
the diagnostic is reset and re-captured. Resetting the diagnostic
periodically is the lightweight way to surface both variants.

---

## FFXIV renderer specifics

### FFXIV does not call `reset_command_list` per frame

It allocates and destroys command lists each frame instead. Any "per-frame"
flag stored in cmd-list private data must be advanced via the present's
frame index (`if (last_trigger_frame == current_frame) return`), not via a
`reset_command_list` event hook - that event never fires.

### UI bypass must render effects to the UI shader's own RT, not the back buffer

FFXIV draws UI into a BGRA8 intermediate RT, then composites that RT onto
the back buffer in a later pass. If `render_effects(cmd_list, {0}, {0})`
targets the back buffer at the moment the first UI draw fires, the
subsequent composition overwrites our effects. Targeting the cmd-list's
currently-bound RTV slot 0 instead (the UI shader's own RT) lets FFXIV's
own composition lift the post-processed image to the back buffer.

The winning configuration (v0.17.4 experiment matrix):

- trigger groups = `{UI}` only (`UI_2` is too late in the frame)
- trigger event = `Draw` (fires pre-draw of the matched shader)
- target = `CurrentRtvSlot0`

### Environment albedo is not in any classified MRT slot

A full mapping of the 5-RT MRT shared by `Normals` and `DecalNormals` shows
every slot carries normals, packed G-buffer data, or detail masks - none
carries natural-color albedo of static walls/terrain/floor. Dynamic
geometry (characters, foliage, props) has its albedo in `DecalNormals` slot 2.

The "puky-colored background" sometimes visible at `Normals` slot 1 with
`capture_mode=first` is a stale RTV from a pre-Normals pass - the actual
albedo-writing shader is unclassified, and finding its hash requires a
dedicated unclassified-RT-writer diagnostic. Tracked under research, not
shipped.

Full investigation: [research/albedo-mrt-mapping.md](research/albedo-mrt-mapping.md).

### The "Normals" group's classification includes both static-fill and detail passes

Probing in `capture_mode=last` reveals the LAST writer to each MRT slot
per frame, which is usually a fine-detail shader (hair, eyes, earrings)
overwriting the broad-geometry writer that ran earlier. To capture the
broad-geometry state, you'd need a "capture at draw position N" mode that
skips the first N matches per frame - not yet built.

---

## Probe / extraction

### Per-frame throttle is mandatory for RT-extraction semantics

The Normals pixel shader fires on every world-object draw - hundreds of
times per frame in dense scenes. A naive "copy on every classified draw"
loop issues hundreds of 4K RGBA16 `copy_resource` calls per frame, which
measured at ~120 ms/frame in a dense outdoor scene (Limsa) - a full GPU
stall. One copy per frame per semantic is sufficient for any ReShade
consumer; the source RT contents don't change between the per-draw
rebinds of the same pixel shader within a frame.

**Pattern:** gate each semantic's copy on `last_copy_frame == cur_frame`;
update on every successful copy.

### First-draw probe captures pre-MRT-write state

Multi-RT G-buffer passes clear their RTs at pass start. A probe configured
with `capture_mode=first` copies on the first matching draw and stops - so
for a multi-RT MRT pass it captures the cleared (zero) state of all slots
the current shader doesn't write to.

**Fix:** `capture_mode=last` overwrites the same owned texture on every
matching draw. The final write of the frame wins, giving you the post-write
state. Heavier (one copy per matching draw) but the only way to see what's
actually been written across all draws in a multi-RT pass.

### Statistical promotion beats pattern matching for cross-patch survival

DXBC shaders carry an RDEF chunk declaring constant-buffer layouts at HLSL
source level (CB name, slot, size, each variable's offset/size/type/name).
FFXIV patches change shader bytecode but rarely restructure renderer-level
CB layouts. Discovering constants by aggregating RDEFs across the live
shader corpus and promoting tuples that appear in ≥50% of a group's shaders
(with ≥100 absolute reads as a floor) survives patches without sigmatch or
MinHook on the game DLL. See `pipeline/constant_discovery.{h,cpp}`.

### `update_uniform_value` must fire from the render thread

Constant-buffer Map / UpdateSubresource events can fire on any thread, but
the corresponding `effect_runtime::update_uniform_value` push to ReShade
must come from the render thread. The pattern: buffer captured values in
atomic per-slot storage at capture time, push in `on_present`.

### `httplib` POST with empty body returns 400 Bad Request

When testing instrumentation endpoints, always send
`-H "Content-Type: application/json" -d '{}'` even for endpoints that don't
need a body. An empty POST is rejected by httplib before our handler runs.

---

## Build / project structure

### ReShade addon overlays expect ImGui function-table version 19180

ReShade dispatches our overlay callback through an ImGui function-table
ABI pinned to a specific version (currently `IMGUI_VERSION_NUM 19180`,
matching ImGui 1.91.8). Using a newer ImGui header against ReShade's
runtime crashes silently or renders garbled UI. Vendor the matching
`imgui.h` + `imconfig.h` under `includes/imgui/`; we link only against
ReShade's runtime function table, never the ImGui implementation.

### Source files MUST include `pch.h` first or compilation fails with C1010

`error C1010: unexpected end of file while looking for precompiled header`
means the `.cpp` is missing `#include "pch.h"` as its first include. The
PCH directive in the project file forces every translation unit to start
with it.
