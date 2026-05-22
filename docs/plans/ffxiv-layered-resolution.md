# Shadingway — FFXIV Layered Resolution Engine

> Canonical source of truth for the FFXIV-dedicated expansion of shadingway.
> A historical artifact of this plan also lives at `C:\Users\onose\.claude\plans\deep-zooming-nebula.md` (CLI plan-mode default location).

## Context

**Why this change is being made.** Today, shadingway is a small ReShade addon (~411 lines, single `dllmain.cpp`) that writes ReShade's preset/effects state to `shadingway.addon-state.json` for external tools to consume. It does not participate in the rendering pipeline.

This expansion turns shadingway into the **FFXIV-specialized counterpart to REST** (4lex4nder's *Reshade Effect Shader Toggler*), adding:

1. **Engine-data extraction** — exposing FFXIV's native motion vectors, normals, decal normals, water-decal normals, material/roughness, and (research goal) albedo as ReShade texture semantics so community `.fx` shaders consume them at zero cost via `texture x : SEMANTIC;`.
2. **UI bypass** — calling `runtime->render_effects()` *before* FFXIV's HUD/UI draws so ReShade's post-processing renders underneath the UI rather than blurring it.
3. **Layered Resolution Engine** — a Layer 1 (static hash cache) / Layer 2 (warm-up & steady-state) / Layer 3 (featherlight probing & self-training) cascade so shadingway can recover *automatically* when FFXIV patches change shader bytecode hashes — the chronic pain point that forces REST users to manually re-hunt shaders after every FFXIV patch.
4. **REST-cooperative mode** — if REST is detected at startup, shadingway defers extraction & bypass to REST and instead offers a manual **"Update REST definitions"** button that patches REST's `ReshadeEffectShaderToggler.ini` hash arrays from shadingway's discovered hashes.
5. **Instrumentation server** — an opt-in, loopback-only embedded HTTP endpoint exposing live state, settings, hash inventories, and (for the Albedo hunt) on-demand render-target dumps. Lets external tools and live RE sessions interact with the addon without disk round-trips.

**Intended outcome.** A single FFXIV-dedicated ReShade addon that (a) works standalone *or* alongside REST, (b) survives FFXIV patches without user re-hunting, and (c) preserves the existing JSON IPC surface unchanged for tools that depend on it.

## Guiding philosophy

Four invariants govern every architectural choice below. They are user-directed and non-negotiable:

1. **Play nice with whatever the user has installed.** If REST is present, collaborate, don't compete.
2. **Never overwrite things we don't own without explicit user consent.** REST's INI is only patched via a deliberate "Update REST definitions" button click, with backup, and only the hash arrays — never group config, keybindings, or constants.
3. **Don't weight down the machine.** The render thread does only the work that physically must happen on the render thread. All discretionary work moves to background workers fed by lock-free queues.
4. **Existing functionality stays out of the hot path too.** Today's `write_options_to_json()` runs synchronously inside `on_preset_change` / `on_technique_state_change`. That becomes a queue publish; the Diagnostics worker performs the actual write off-thread.

## Discovery anchored in evidence

All architectural decisions below are grounded in reading REST's source (`f:/Replica/NAS/Files/repo/github/_forks/ref-shadingway/REST/src/`), REST-FFXIV's INI (`REST-FFXIV/ReshadeEffectShaderToggler.ini`), and the ReShade headers shipping with shadingway (`shadingway/includes/reshade-main/include/`). Key validations:

- **CRC32 is the hashing function** — `compute_crc32(shader_desc.code, code_size)` inside the `init_pipeline` event. The hashes in REST-FFXIV's INI (e.g., `367008326`) are CRC32 outputs. (`REST/src/Main.cpp:107-114`).
- **`runtime->update_texture_bindings(semantic, srv, srv_srgb)`** is the correct exposure API — NOT `device->set_resource_name()`. (`reshade_api.hpp:518`). The original spec's API choice is wrong.
- **`runtime->render_effects(cmd_list, rtv, rtv_srgb)`** is the UI-bypass injection call (`reshade_api.hpp:95`). Pass `{0}, {0}` to use the active back buffer. (`REST/src/RenderingEffectManager.cpp:215`).
- **State save/restore** around `render_effects()` is mandatory; without it the game's subsequent draws break. REST uses a `state_tracking` class (`StateTracking.cpp:115-181`).
- **REST is MIT-licensed** — direct code reuse with attribution is permitted. `crc32_hash.hpp` is the highest-value reusable file.
- **MinHook is NOT needed for our v1 scope** — REST uses MinHook *only* inside `ResourceShimFFXIV.cpp` (resource-format shim) and `ConstantCopyFFXIV.cpp` (constant-buffer extraction). Our v1 scope (MV, Normals, Decals, Material, UI bypass) reaches every buffer via ReShade events alone.
- **ALBEDO is genuinely unsolved upstream** — `texture texAlbedo : ALBEDO;` is commented out in `REST-FFXIV/Shaders/ffxiv_common.fxh:33-34` because no stable extraction point has been found. REST-FFXIV's resource shim only enumerates three texture types (`RT_OFFSET_LIST` in `ResourceShimFFXIV.h:22-28`). This is a research deliverable we'll attack in a dedicated phase, not a routine port.
- **ReShade headers (Feb 2025) are current** with upstream `crosire/reshade` main — no header refresh needed.

## Spec corrections baked in

- The spec says "use `device->set_resource_name()` to expose extracted resources." This is wrong — `set_resource_name` is a debug label for tools like RenderDoc. The real mechanism is `runtime->update_texture_bindings(semantic, srv, srv_srgb)` paired with `.fx`-side `texture x : SEMANTIC;`.
- The spec's UI heuristic ("Vertex Count exactly 6") is too coarse — FFXIV UI is many draws of varied geometry. We will fingerprint with multiple dimensions (PSO depth state + blend state + RT format + descriptor signature + neighbouring-draw context) and require multi-frame stability before promoting to Layer 1.
- The spec's "Cloud fetch" feature is **deferred** per user direction — we ship with a baked-in static hash table seeded from REST-FFXIV's INI, plus a disk cache for probed hashes. Cloud hooks land later behind a settings flag.
- "Bypass" via the `draw` event returning `true` (which suppresses the draw entirely) would *hide* the UI, not let it render normally. Correct mechanism: `draw` returns `false` (allow native draw) but we trigger `render_effects()` *before* the first UI draw of the frame, then the game's subsequent UI draws naturally land on top.

---

## Architecture

### Mode of operation (detected once at startup)

| Mode | Trigger | Behavior |
|---|---|---|
| **Cooperative** | `ReshadeEffectShaderToggler.addon64` (or `.addon`) present next to game .exe | Run pipeline-tracking + Layer 1/2/3 discovery for diagnostics. Do NOT call `update_texture_bindings` or `render_effects` — REST owns those. Expose **"Update REST definitions"** button in the overlay. |
| **Standalone** | REST addon not detected | Full extraction + UI-bypass active. Layer 1/2/3 drives `update_texture_bindings` + per-frame `render_effects` injection. |

Mode is captured once during `init_addon` and surfaced as `"mode": "cooperative"|"standalone"` in `shadingway.addon-state.json`. A settings override (`shadingway-settings.json` → `"force_mode"`) allows the user to pin a mode if auto-detection misfires.

### Threading model — render-thread minimalism

**Core principle.** The render thread does ONLY the work that physically must happen on it. Everything else is queued to background workers.

| Work item | Thread | Rationale |
|---|---|---|
| Addon register/unregister, event handler registration, worker startup/shutdown | **DllMain / init thread** | One-time, OS-mandated. |
| `init_pipeline` / `destroy_pipeline` — capture `{pipeline_handle, shader bytecode ptr, code_size, type}` and enqueue | **Render thread (or game's loading thread)** | The bytecode pointer is only valid during this callback. We must capture it. **We do NOT compute CRC32 here** — that's queued. |
| `bind_pipeline` — write `active_ps_hash` / `active_cs_hash` to per-cmd_list state | **Render thread** | Per-cmd_list state must be synchronous. O(1) atomic-load lookup from the immutable Layer 1 map (snapshot pointer). |
| `bind_render_targets_and_depth_stencil`, `bind_descriptor_tables`, `push_descriptors` (compute SRVs only) | **Render thread** | Per-cmd_list state, synchronous. Direct array stores into fixed-size per-cmd_list slots. No allocation. |
| `draw` / `dispatch` — Layer 1 lookup of active hash | **Render thread** | O(1) hash lookup, atomic flag check. Miss → return immediately. Hit → enqueue extraction OR perform the in-graph operations (`copy_resource`, `update_texture_bindings`, `render_effects` + state snapshot/apply) **synchronously** because they MUST run on the render thread between game draws. |
| `reshade_present` — reset `rendered_effects` flag, push per-frame stats to diagnostics queue | **Render thread** | The flag reset is one atomic write. The diagnostics push is a single queue enqueue. |
| `on_preset_change` / `on_technique_state_change` — capture preset path string, push snapshot to diagnostics queue | **ReShade event thread (typically the runtime's UI thread)** | The existing JSON IPC writer moves from synchronous-here to "queue publish + return". |
| **CRC32 hash computation** for newly-created pipelines | **Worker A — Hash Computer** | Reads pipeline-create events from queue, computes CRC32 on the snapshotted bytecode, updates the build-in-progress hash map; on commit, atomically swaps the Layer 1 map pointer. |
| **`shadingway.addon-state.json` write**, **`shadingway.engine-data.json` write** | **Worker B — Diagnostics Writer** | Drains diagnostics queue, merges with last-known state, throttles disk writes (no more than 1/second). Existing JSON IPC behavior is preserved bit-for-bit; only the thread it runs on changes. |
| **Disk cache writes** (`FFXIV_BypassCache.json`) for Layer 3 promoted hashes | **Worker C — Cache Persister** | Triggered by Layer 3 promotion events. Batched atomic write (`.tmp` → `MoveFileExW`). |
| **Layer 3 scoring** & probing-budget evaluation | **Worker D — Probing Sieve** | Reads unidentified-hash queue from render thread (one push per unknown hash, bounded by per-frame budget). Computes scores, accumulates over frame windows, signals Layer 1 update when a hash promotes. |
| **REST INI patching** | **Worker E — One-shot UI handler** | Triggered by overlay button click. Read INI → backup → patch hash arrays → atomic write. |
| Overlay rendering (`reshade_overlay` event ImGui callback) | **ReShade overlay thread** | ReShade calls our overlay callback on whatever thread; we just read atomic snapshots of state. No expensive work inside the callback. |

**Queue types.** Lock-free MPSC (multi-producer single-consumer) ring buffers, fixed-capacity, pre-allocated at addon-init. One queue per worker. If a queue fills (back-pressure indicates the worker is stalled), the producer **drops the message** and increments a dropped-message counter visible in the overlay — we never block the render thread.

**The immutable-map swap pattern for Layer 1.** The Layer 1 hash map is wrapped in an `std::atomic<std::shared_ptr<const HashMap>>`. The render thread does `std::atomic_load(&map_ptr)` and reads via the shared_ptr. The Hash Computer worker builds new versions and `atomic_store`s the new shared_ptr; old readers continue using the previous version safely. This eliminates `shared_mutex` in the hot path (only the worker pays mutex cost).

**Memory constraint enforcement.** No `new`/`malloc`/`std::vector::push_back` in any render-thread event handler. All buffers (per-cmd_list state, queues, snapshot arenas) are pre-allocated with fixed capacity at addon-init. Hot-path operations are: atomic load, hash table lookup, fixed-array index write, atomic flag set, queue enqueue.

### Module decomposition

The current single-file architecture is no longer viable. New layout under `shadingway/` (project root):

```
dllmain.cpp                    # Slim: addon register/unregister, event router only
dllmain.h, framework.h, pch.{h,cpp}   # Existing
core/
  logging.{h,cpp}              # Extracted from current dllmain.cpp logging namespace
  settings.{h,cpp}             # NEW: shadingway-settings.json read/write
  addon_state.{h,cpp}          # EXTRACTED: existing JSON IPC writer (now queue-driven)
  diagnostics_queue.h          # NEW: lock-free MPSC queue template
  diagnostics_worker.{h,cpp}   # NEW: Worker B (state-write throttling)
  worker_thread.{h,cpp}        # NEW: base class for managed worker threads
  display_info.{h,cpp}         # EXTRACTED from current dllmain.cpp
  preset_info.{h,cpp}          # EXTRACTED from current dllmain.cpp
pipeline/
  event_router.{h,cpp}         # Central register_event<>() wiring; dispatches into ffxiv/extraction subsystems
  command_list_state.{h,cpp}   # Per-cmd_list private_data struct (active hashes, current RTs, current pipeline)
  shader_hash.{h,cpp}          # CRC32 wrapper (reuses REST/src/crc32_hash.hpp under MIT, with attribution)
  hash_computer.{h,cpp}        # NEW: Worker A (off-thread CRC32 computation + Layer 1 map updates)
  state_tracking.{h,cpp}       # Minimal subset of REST's state_tracking
ffxiv/
  target_detector.{h,cpp}      # Detects ffxiv_dx11.exe, extracts version (PE FileVersion or mtime hash)
  known_hashes.{h,cpp}         # Compiled-in static Layer 1 hash table seeded from REST-FFXIV's INI
  signature_profile.{h,cpp}    # PSO+RT signature struct + scoring fn
  disk_cache.{h,cpp}           # FFXIV_BypassCache.json read/write (Worker C)
  warmup_monitor.{h,cpp}       # Layer 2: hash-variance detector for loading-screen / steady-state
  probing_sieve.{h,cpp}        # Layer 3: budgeted scoring (Worker D)
  layer_resolver.{h,cpp}       # Cascade entry point: hash → group | null (Layer 1 → 2 → 3)
extraction/
  resource_bindings.{h,cpp}    # Owns shadingway-allocated textures + RTV/SRV pairs per semantic; lifecycle
  copier.{h,cpp}               # cmd_list->copy_resource() into our owned textures with format-compat fallback
  ui_bypass.{h,cpp}            # Per-frame "rendered_effects" atomic; trigger render_effects() + state restore
integration/
  rest_detector.{h,cpp}        # Scan for ReshadeEffectShaderToggler.addon64 next to game .exe at startup
  rest_ini_updater.{h,cpp}     # Worker E: "Update REST definitions" handler
ui/
  overlay.{h,cpp}              # register_overlay() callback: mode, buffer enables, diagnostics, REST button
```

~25 source files (added the threading infrastructure). Aligns with the "many small files, 200-400 lines typical, 800 max" rule.

### Data flow for a single extracted buffer (Standalone mode)

1. **`init_pipeline`** (render thread) → iterate `pipeline_subobject[]`; for `pixel_shader`/`compute_shader` subobjects, *capture* `.data` pointer + `code_size` + pipeline handle into a fixed-size queue message, enqueue to Hash Computer worker. Return immediately.
2. **Worker A — Hash Computer** → dequeues message, computes CRC32, inserts into the next-version of the Layer 1 map, atomically swaps the map pointer.
3. **`bind_pipeline`** (render thread) → look up incoming pipeline's hash via atomic-load of Layer 1 map pointer; write to per-cmd_list `command_list_state.active_ps_hash` / `active_cs_hash`. O(1).
4. **`bind_render_targets_and_depth_stencil`** (render thread) → store the current RTV array + DSV in `command_list_state.current_rtvs/dsv` (fixed-size array, no allocation).
5. **`draw` / `dispatch`** (render thread) → if `active_hash` resolves to an extraction-target group:
   - **Synchronous on render thread** because these operations MUST happen here, between game draws:
     - `cmd_list->copy_resource(src, our_owned_texture)`
     - `runtime->update_texture_bindings(group.semantic, our_srv, our_srgb_srv)`
6. **On `reshade_present`** (render thread) → reset `rendered_effects` flag, push per-frame stats to diagnostics queue, return immediately.

### UI-bypass timing (Standalone mode)

All steps below run on the render thread; they cannot be offloaded because they manipulate command-list state.

1. **`draw`** → if `active_ps_hash` matches a UI-bypass group AND `device_data.rendered_effects == false`:
   - `state_tracking.snapshot(cmd_list)` (RTs+DS, viewports, scissors, pipeline, dynamic state, descriptor tables only).
   - `runtime->render_effects(cmd_list, {0}, {0})` — `{0}, {0}` = use the back buffer ReShade tracks internally.
   - `state_tracking.apply(cmd_list)` to restore game state.
   - Atomically set `rendered_effects = true`.
2. The game's draw call then proceeds normally (we return `false` from the event handler, never `true`). The UI lands on top of the ReShade-processed scene.
3. **`reshade_present`** → `rendered_effects = false` for the next frame.

### Layer cascade

- **Layer 1 — Fast path** (`known_hashes` + `disk_cache` merged into an immutable `tsl::robin_map<uint32_t, GroupId>` referenced via `std::atomic<std::shared_ptr<const HashMap>>`). O(1) lookup, no mutex in the hot path. Hit → immediate route to extraction.
- **Layer 2 — Warm-up monitor.** Tracks new-hash rate per second. Until variance drops below threshold for 180 consecutive frames (≈3s @ 60fps), all unknown hashes pass-through (Layer 3 short-circuits). This is the loading-screen filter.
- **Layer 3 — Featherlight probing.** In steady state, push ≤5 unknown hashes/frame to Worker D. Worker D scores them against `signature_profile` (PSO state + RT format + ordinal-in-frame + descriptor signature) on its own thread. Hashes scoring ≥95 for 60 consecutive frames are promoted and signal Worker A to rebuild Layer 1; Worker C persists to disk.

### Instrumentation server (opt-in, loopback-only)

A new worker (Worker F — `InstrumentationServer`) runs an embedded HTTP listener on `127.0.0.1` only, gated behind `settings.instrumentation.enabled`. Disabled by default; zero footprint when off. The server exists to make discovery sessions tractable — especially Phase 6 Albedo hunting — by replacing disk-polling with live interactive queries.

**Implementation.** Single-header `cpp-httplib` (MIT) via vcpkg. ~300 LOC of glue. Endpoint handlers exclusively read atomic snapshots / shared_ptr<const> data — they never take render-thread locks and never block. Long-running operations (e.g., "dump next frame's RT2") are queued to the render thread and acknowledged immediately; results land in disk and are returned on a follow-up GET or via SSE.

**Endpoint surface.**

| Method | Path | Purpose | Phase |
|---|---|---|---|
| GET  | `/api/v1/status` | Mode, version, REST presence, worker thread stats, dropped-message counts | 0.5 |
| GET  | `/api/v1/state` | Live merge of `addon-state.json` + `engine-data.json` (same schema; no disk round-trip) | 0.5 |
| GET  | `/api/v1/settings` | Current `Settings` snapshot | 0.5 |
| PUT  | `/api/v1/settings` | Mutate live; persist to `shadingway-settings.json` | 0.5 |
| GET  | `/api/v1/pipeline/hashes` | All discovered shader hashes with extraction-group assignments | 1 |
| GET  | `/api/v1/pipeline/frame-stats` | Per-frame draws, dispatches, hits-by-group | 1 |
| GET  | `/api/v1/events?stream=sse` | Server-Sent Events stream: hash discovery, Layer 3 promotion, format mismatch | 1 |
| POST | `/api/v1/diagnostics/dump-rt` | Body `{rt_index, format_filter?}` → captures next-frame RT to `.dds`; returns path on completion | 6 |
| GET  | `/api/v1/diagnostics/rt-inventory` | Lists all RTs seen in the last N frames with format/dimensions | 6 |
| POST | `/api/v1/probing/promote` | Manually promote a hash (override Layer 3 scoring during RE sessions) | 5 |

**Security model.** Loopback-only binding (`127.0.0.1`). Default port `48756`. No authentication — the threat model is identical to the file-based IPC: a local process can already read `shadingway.addon-state.json`. If the port is in use, the server logs a warning and refuses to start; we never search for an alternative port (predictable URL is part of the contract).

**Settings extension.**
```json
"instrumentation": {
  "enabled": false,
  "port": 48756,
  "bind_loopback_only": true
}
```

### REST cooperative mode

- `rest_detector` scans for `ReshadeEffectShaderToggler.addon[64]` next to the game .exe at addon-init.
- In Cooperative mode, extraction & UI-bypass code paths short-circuit (boolean flag in event_router).
- The overlay shows: detected REST presence, discovered hashes per group, and a **"Update REST definitions"** button.
- Button handler (Worker E — `rest_ini_updater`):
  1. Back up `ReshadeEffectShaderToggler.ini` to `ReshadeEffectShaderToggler.ini.shadingway-backup-<unix_ts>`.
  2. Parse the INI (tiny in-house parser).
  3. For each known group (`Group0_ComputeShaders`, `Group1_PixelShaders`, etc.), replace the `ShaderHashN=` arrays + `AmountHashes=` with our discovered set. **Never touch** `[General]`, `[KeybindingsN]`, group config (`[GroupN]`), or `[GroupN_Constants]`.
  4. Write atomically: write to `.tmp` → `MoveFileExW` over the original.
  5. Log to JSON: `{"rest_ini_update": {"timestamp": ..., "backup_path": ..., "groups_updated": [...]}}`.

### JSON IPC additions (preserves existing)

- `shadingway.addon-state.json` — **unchanged keys** (`pid`, `preset`, `effects`, `display`, `definitions`, `static_properties`). Adds new top-level keys:
  - `"shadingway": { "mode": "cooperative"|"standalone", "version": "x.y.z.w", "rest_present": bool, "target_exe": "ffxiv_dx11.exe", "target_exe_version": "..." }`
  - `"engine_data": { "motion_vectors": { "discovered": bool, "hash": uint32, "frames_seen": uint }, "normals": {...}, ... }`
- `shadingway-settings.json` — NEW: `{ "force_mode": null|"cooperative"|"standalone", "enabled_buffers": { "motion_vectors": true, "normals": true, "decals": true, "decals_water": true, "material": true, "albedo": false }, "debug_mode": false, "probing_budget_per_frame": 5 }`.
- `FFXIV_BypassCache.json` — NEW (manual user wipe per spec): `{ "exe_version": "...", "promoted_hashes": { ... } }`.

---

## Phased delivery

Each phase ends with a concrete verification step. We do not advance to the next phase until verification passes.

### Phase 0 — Foundation refactor + threading scaffolding *(no behavior change)*

**Scope.** Split current `dllmain.cpp` into `core/` modules. Bring up the threading infrastructure: `worker_thread`, `diagnostics_queue`, `diagnostics_worker`. Reroute the existing JSON IPC (`addon_state.cpp`) so its `write_options_to_json` becomes a **queue publish** + the Diagnostics worker actually writes to disk. Add `register_overlay` stub showing an empty "Shadingway" tab. Stubs for `pipeline/`, `ffxiv/`, `extraction/`, `integration/`, `ui/`. Update `Shadingway.vcxproj` + `.vcxproj.filters`. Add `crc32_hash.hpp` from REST under `pipeline/` with MIT attribution comment.

**Files modified.**
- `dllmain.cpp` — slim down to ~80 lines.
- `Shadingway.vcxproj` — add new `ClCompile`/`ClInclude` entries.
- `Shadingway.vcxproj.filters` — add subdirectory filters.
- `pch.h` — add `#include <reshade.hpp>` for build-time savings.
- `vcpkg.json` — no change.

**Verification.** Build via `build.bat`. Drop `dist/shadingway.addon` into a FFXIV install. Confirm `shadingway.addon-state.json` continues to write identically to before (same keys, same content, just produced from a background thread). Confirm "Shadingway" overlay tab appears in ReShade. Confirm no observable performance change vs. pre-refactor build.

### Phase 0.5 — Instrumentation server skeleton

**Scope.** Bring up the embedded HTTP listener with the three baseline endpoints (`/api/v1/status`, `/api/v1/state`, `/api/v1/settings` GET+PUT). Add `cpp-httplib` to `vcpkg.json`. New module `core/instrumentation_server.{h,cpp}` (inherits `WorkerThread`). Opt-in: server only starts if `settings.instrumentation.enabled == true`. Defensive port-in-use handling.

**Files added.** `core/instrumentation_server.{h,cpp}`, additions to `core/settings.{h,cpp}` for the new settings struct.

**Verification.** Build with `enabled=true` in settings. Launch FFXIV. `curl http://127.0.0.1:48756/api/v1/status` returns JSON matching addon state. PUT to `/settings` updates the on-disk file. Disable in settings → no port open.

### Phase 1.5 — In-game debug pane *(post first-launch design)*

**Why deferred.** Build the pane *after* we've seen live data via the HTTP API, so the layout is informed by what's actually useful to surface in-game (rather than guessed). The HTTP API is the canonical machine interface; the pane is the human signal for end users and live-investigation work.

**Scope.** ~150 LOC in `ui/overlay.cpp`. Read-mostly diagnostic compact view; NOT a mirror of every API endpoint.

**Surface (target shape — refine after first launch):**
- Header row: addon version, mode (configured / effective), target exe + version, REST presence, instrumentation URL with running indicator.
- Frame stats: current frame index, draws/dispatches this-frame and total, tracked-pipeline counts (pixel/compute).
- Layer 1 hits-by-group table: rows for each FFXIV group, columns for this-frame and total. Collapsible.
- Recent unmatched hashes (top 10) — the INI-drift canary.
- Quick toggles: `debug_mode` + each `enabled_buffer` checkbox.
- Action buttons: Clear stats, Reload effects.

**Mutable widget policy.** Checkboxes call `apply_settings(...)` on click — persist to disk + propagate side-effects + reflect via the live snapshot. Matches end-user expectation for a settings widget. Mode override / port / probing budget stay JSON-file edits (out of pane scope).

**ImGui dependency.** Reshade's overlay system expects ImGui function table version 19180 (ImGui 1.91.8). Path of least resistance:
1. Try `imgui` from vcpkg. If the version macro matches at compile time → done.
2. If mismatched, vendor `imgui.h` + `imconfig.h` from the matching release into `includes/imgui/`. Headers-only — we use ReShade's runtime function table, never the ImGui implementation.

**What stays out of the pane:**
- Settings editing beyond toggles (port/budget remain JSON edits).
- Live event-timeline visualization (use an external client against `/api/v1/events/recent`).
- ALBEDO-hunt RT inventory (Phase 6's own tooling).

### Phase 1 — Pipeline tracking + Layer 1 + Diagnostics

**Scope.** Wire `init_pipeline`, `destroy_pipeline`, `bind_pipeline`, `bind_render_targets_and_depth_stencil`, `draw`, `dispatch`, `reshade_present`. Per-cmd_list `command_list_state`. Hash Computer worker handles CRC32 off-thread. Static `known_hashes` table seeded from REST-FFXIV's INI. On each draw/dispatch, look up `active_hash` (atomic load) and atomically increment per-group hit counters. Diagnostics worker writes `shadingway.engine-data.json` once per second.

**No extraction yet, no UI bypass.** Pure observation.

**Verification.** Launch FFXIV. Open the Shadingway overlay. Confirm hit counts on the Normals and Motion Vectors groups match expected ranges. Confirm `shadingway.engine-data.json` reflects discovered hashes. Use a frame profiler (PresentMon / RTSS / RenderDoc capture) to confirm no measurable per-frame overhead vs. Phase 0.

### Phase 2 — Extraction: MOTIONVECTORS

**Scope.** Implement `extraction/resource_bindings`, `extraction/copier`. For Group0 (motion vectors compute), copy the source resource into a shadingway-owned texture and call `update_texture_bindings("MOTIONVECTORS", srv, srgb_srv)`. Allocate the owned texture lazily on first hit with format/size matching the source. Empty-texture fallback on format mismatch.

**MV source.** Per REST-FFXIV INI Group0: `ExtractSRVs=True, SRVPipelineSlot=3, SRVShaderStage=2 (Compute)`. The data we want is the **input SRV** at compute slot 3. Requires `push_descriptors` / `bind_descriptor_tables` tracking for compute SRVs in `command_list_state`.

**Verification.** Install REST-FFXIV's `ffxiv_crashpad.fx`. Enable `FFXIV_Crashpad` with `SHOWME=true`. Confirm motion-vector visualization.

### Phase 3 — Extraction: NORMALS, DECALS, DECALS_WATER, MATERIAL

**Scope.** Add Groups 1, 3, 4, 9. Pixel shaders extracting from `current_rtvs[RenderTargetIndex]`. Format compatibility checks per buffer type.

**Verification.** Enable FFXIV_XeGTAO.fx. Confirm GTAO respects geometry edges. Toggle each buffer via overlay; confirm rendering changes accordingly.

### Phase 4 — UI bypass + State tracking

**Scope.** Port minimal subset of REST's `state_tracking` (RTs+DS, viewports, scissors, pipeline, dynamic state, descriptor tables only — no push-constants, no resource-barrier tracking, no DX9). Implement `extraction/ui_bypass`. Atomic `rendered_effects` flag in device-level container. Reset on `reshade_present`.

**Verification.** Enable a ReShade post-effect (strong DOF or color grading). Open FFXIV main menu. Confirm menu/HUD is NOT blurred, only world behind it is. Compare against same setup without UI bypass.

### Phase 5 — Heuristic engine (Layer 2 + Layer 3)

**Scope.** Implement `warmup_monitor`, `probing_sieve` (Worker D), `signature_profile`. Disk cache (Worker C) with exe-version keying. Promoted hashes signal Worker A to rebuild Layer 1.

**Verification.** Manually invalidate Layer 1 (clear `known_hashes` array in a debug build). Launch FFXIV, walk for ~5 minutes. Confirm overlay shows promoted hashes accumulating. Confirm `FFXIV_BypassCache.json` is written. Restart game; confirm Layer 1 boots from cache, extraction works without rediscovery.

### Phase 6 — ALBEDO hunt *(collaborative research)*

**Approach.**
1. Diagnostic mode dumps every render-target view created per frame: pointer, format, width, height, MIP count, bind ordinal.
2. Filter to RTs matching swap-chain resolution with color-buffer formats (`R8G8B8A8_UNORM`, `R11G11B10_FLOAT`, `R10G10B10A2_UNORM`).
3. Cross-reference with known Normals/Material RT extraction points — albedo, if exposed, is likely in the same MRT array (RenderTargetIndex 2 or 3).
4. Snapshot candidate RT contents via `copy_resource` into a CPU-readable texture, output to `.dds` for offline analysis.
5. Once confirmed, treat as a new group; expose as `texture texAlbedo : ALBEDO;`.

**Output.** Either a working ALBEDO semantic OR `docs/albedo-hunt-notes.md` documenting candidates tried and why each was rejected.

### Phase 7 — Cooperative mode + "Update REST definitions" button

**Scope.** `integration/rest_detector` scans game folder at addon-init. Cooperative mode toggles off extraction + UI-bypass. Overlay button → Worker E executes backup + INI patch.

**Verification.** Drop REST's `.addon64` alongside shadingway. Launch FFXIV. Confirm overlay shows "REST detected". Click "Update REST definitions". Confirm backup created, INI hash arrays updated, group config + keybindings unchanged. Restart with REST; confirm REST works normally.

### Phase 8+ — Deferred items *(documented, not implemented in v1)*

- **FFXIV constant-buffer extraction** for transform matrices (requires MinHook + sigmatch).
- **Cloud-fetched hash payload** (WinHTTP-based async fetch).
- **REST's hunting UI, technique exception filtering, NieR/non-FFXIV shims** — explicitly out of scope.

---

## Critical files & reuse map

| File / module | Source / pattern reused from | Notes |
|---|---|---|
| `pipeline/shader_hash.{h,cpp}` | `REST/src/crc32_hash.hpp` (MIT) | Direct copy of `compute_crc32`. Attribution comment required. |
| `pipeline/state_tracking.{h,cpp}` | `REST/src/StateTracking.{cpp,h}` patterns (MIT) | Subset only. |
| `pipeline/command_list_state.{h,cpp}` | `REST/src/PipelinePrivateData.h` patterns (MIT) | Smaller scope. |
| `extraction/resource_bindings.{h,cpp}` | `REST/src/RenderingBindingManager.cpp` data flow | Per-semantic owned texture + RTV/SRV pair. |
| `extraction/copier.{h,cpp}` | `REST/src/RenderingBindingManager.cpp:222-227` | `cmd_list->copy_resource(src, dst)` + format check. |
| `extraction/ui_bypass.{h,cpp}` | `REST/src/RenderingEffectManager.cpp:165-243` | Atomic flag + state save/restore around `render_effects()`. |
| `ffxiv/known_hashes.{h,cpp}` | `REST-FFXIV/ReshadeEffectShaderToggler.ini` Group0-9 hashes | Compiled-in static map. |
| `core/addon_state.{h,cpp}` | Current `dllmain.cpp:134-196` | Extracted; now queue-driven. JSON keys preserved. |
| `core/logging.{h,cpp}` | Current `dllmain.cpp:376-401` | Extracted verbatim. |
| `core/display_info.{h,cpp}`, `core/preset_info.{h,cpp}` | Current `dllmain.cpp:203-371` | Extracted verbatim. |

## Top-level project edits

- `Shadingway.vcxproj` — add `ClCompile`/`ClInclude` entries; bump `<Version>` to `0.1.0.0`.
- `Shadingway.vcxproj.filters` — add subdirectory filter entries.
- `pch.h` — add `#include <reshade.hpp>`.
- `README.md` — add FFXIV features section after Phase 4.
- `vcpkg.json` — no change initially.
- `build.bat` — no change.

## Verification (end-to-end)

After all phases, verify by:

1. **Standalone mode end-to-end.** Fresh FFXIV install with ReShade 6.3+, only `shadingway.addon`. Install `ffxiv_crashpad.fx`, `ffxiv_xegtao.fx`, `ReBlur.fx`. Walk in-game; confirm motion blur, GTAO, UI-not-blurred, existing IPC preserved, overlay shows `"mode": "standalone"`.

2. **Cooperative mode end-to-end.** REST `.addon64` + shadingway. Overlay shows `"mode": "cooperative"`. Click "Update REST definitions" — confirm backup + safe patch. Restart with patched INI — REST works.

3. **Patch survival.** Manually shuffle hashes in Layer 1. Launch. Confirm buffers go dark for ~3s (warm-up), Layer 3 promotes correct hashes within ~30s, cache writes, subsequent launches load instantly.

4. **Cache poisoning recovery.** Inject wrong hash into `FFXIV_BypassCache.json`. Launch — confirm misbehavior. Delete file. Relaunch — confirm clean rediscovery.

5. **Existing IPC preservation.** External tool reading `shadingway.addon-state.json` works unchanged.

## Risk register

- **ALBEDO may genuinely not be extractable** — Phase 6 may end with a documented "no". Acceptable.
- **State tracking gaps** — push-constants & barriers omitted. Mitigation: debug-mode logging of apply() before/after.
- **Heuristic false positives** — Layer 3 promotes wrong hash. Mitigation: high score threshold + manual cache delete.
- **REST INI format drift** — defensive parsing, refuse to write on unrecognized structure.
- **DX12 / Vulkan untested** — FFXIV is DX11-only; non-issue for primary target.
- **Queue back-pressure** — if a worker stalls, render-thread enqueues are dropped (visible in overlay diagnostics). Workers must be debugged via the dropped-message counter.
