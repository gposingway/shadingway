# Shadingway - Architecture

A ReShade addon for FFXIV that publishes engine-data textures (motion vectors,
normals, decals, material, albedo) and renders post-processing effects beneath
the game's UI. Coexists with REST in a **cooperative silence** mode (v0.20+):
when REST is installed, Shadingway emits **nothing** to the ReShade surface -
REST owns the texture and uniform bindings. The capture pipeline keeps running
so the HTTP API still publishes engine state to external consumers; only the
calls to `update_texture_bindings()` and the uniform pushes are suppressed.
In standalone mode (REST absent or `mode.force=standalone`), Shadingway is the
publisher, and the REST-compat alias table lets existing REST-targeted .fx
files (FFXIV_XeGTAO, ReBlur, ...) bind unmodified to Shadingway's promoted
constants.

Companion docs:

- [PHILOSOPHY.md](PHILOSOPHY.md) - the signature-vs-shape design principle.
- [LESSONS.md](LESSONS.md) - hard-won discoveries about ReShade, DX11, and
  FFXIV's renderer.
- [research/albedo-mrt-mapping.md](research/albedo-mrt-mapping.md) - open
  investigation of static-environment albedo extraction.
- [probes/albedo_hunt.fx](probes/albedo_hunt.fx) - the user-facing .fx for the
  live RT probe.

---

## What it does

1. **Captures every D3D11 shader** ReShade sees - bytecode + CRC32 + lazily
   SHA-256 + parsed DXBC ISGN/OSGN/RDEF signatures, in a background-worker
   pipeline.
2. **Auto-classifies** shaders into FFXIV groups via three layers:
   - **Layer 1 (CRC32 static table)**: hashes seeded from REST-FFXIV's INI.
   - **Layer 2 (structural signature matcher)**: predicates against parsed
     DXBC - case-insensitive semantic match, multi-RT predicates, input/
     output counts, bytecode-size bounds.
   - **Layer 3 (live probe)**: user-configurable runtime probe pointing at
     any RT during any classified group's draws.
3. **State machine drives the pipeline** - `Layer1Only → Settling →
Discovering → Settled` based on bind hit-rate. Stays Settled while the
   static table is good; enters Discovering only when hit rate drops.
4. **Engine-data extraction** - per-semantic owned-texture allocation,
   `cmd_list->copy_resource` from the source RT/SRV, exposure via
   `runtime->update_texture_bindings`. Semantics shipped: `MOTIONVECTORS`,
   `NORMALS`, `MATERIAL`, `DECALS`, `DECALS_WATER`, `ALBEDO` (dynamic-only,
   see albedo-mrt-mapping.md).
5. **UI bypass** - calls `runtime->render_effects()` before FFXIV's first UI
   draw of the frame, targeting the UI shader's own RT so FFXIV's
   composition naturally lifts effects onto the back buffer underneath the
   crisp HUD.
6. **Constant discovery** - RDEF-based statistical extraction of view/proj
   matrices and other per-frame uniforms; exposed via
   `runtime->update_uniform_value` as `uniform float4x4 g_View < source =
"g_View"; >;` on the .fx side.
7. **Preprocessor signals** - `ADDON_SHADINGWAY_ACTIVE` and
   `ADDON_SHADINGWAY_PRESERVE_UI_ACTIVE` published to all loaded effects
   so community shaders (KeepUI/RestoreUI, CAS, etc.) can self-coordinate.
   Presence is covered by ReShade's auto-published `ADDON_SHADINGWAY` -
   no need for a separate "installed" symbol.
8. **Background work via a Job framework** - three pipeline stages (Hashing,
   DXBC Parsing, Signature Matching) running rate-limited per present,
   plus one-shot operational jobs (persist-dump, re-resolve, fidelity-test,
   bundle-export, reload-effects) behind a unified API + overlay surface.
9. **Live HTTP introspection on 127.0.0.1:48756** - ~45 endpoints across
   status / settings / shaders / events / signatures / jobs / extraction /
   diagnostics. The investigation workflow (edit
   `shadingway-signatures.json` → POST `/api/v1/signatures/reload` → POST
   `/api/v1/jobs/re-resolve/start`) runs without restarting the game.
10. **Master kill-switch + per-handler cycle metrics** - atomic toggle
    short-circuits every hot-path event; `ScopedTimer` on each handler
    accumulates `{calls, total_ns}` for A/B FPS measurement.

---

## Threading model

Non-negotiable guiding principles:

1. Play nice with whatever else the user has installed (REST, other addons).
2. Never overwrite things we don't own without explicit consent.
3. Don't weight down the machine. The render thread does only the work that
   physically must happen on it.

| Thread                                          | Responsibility                                                                                                                                                                                                                                                                                                                                                                                                   |
| ----------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Render thread (ReShade event thread)            | Event handlers - `init_pipeline`, `bind_pipeline`, `bind_render_targets_and_depth_stencil`, `bind_descriptor_tables`, `push_descriptors`, `draw{,_indexed,_or_dispatch_indirect}`, `dispatch`, `reshade_present`. Lock-free `g_enabled` early-exit + `ScopedTimer` measurement at top. Atomic counter updates + per-cmd_list state mutations under brief shared locks. **No O(N) work** anywhere on this thread. |
| Hashing stage worker                            | Rate-limited via `FrameBudget` - drains `handles_needing_hashing()`, computes SHA-256 via Windows BCrypt.                                                                                                                                                                                                                                                                                                        |
| DxbcParsing stage worker                        | Drains `handles_needing_dxbc_parse()`, parses OSGN/ISGN/RDEF chunks.                                                                                                                                                                                                                                                                                                                                             |
| SignatureMatching stage worker                  | Drains `handles_needing_match()`, runs signatures against parsed DXBC. Promotes hash → group via `hash_overrides().set()` so the render-thread fast path sees it next bind.                                                                                                                                                                                                                                      |
| DiagnosticsWorker                               | Drains `AddonStateSnapshot` queue; coalesces; writes `shadingway.addon-state.json` atomically.                                                                                                                                                                                                                                                                                                                   |
| InstrumentationServer (cpp-httplib worker pool) | HTTP listener on `127.0.0.1:48756`. Loopback-only by default. Handlers read atomic snapshots - never block the render thread.                                                                                                                                                                                                                                                                                    |
| Background ops workers                          | One detached thread per running ops job.                                                                                                                                                                                                                                                                                                                                                                         |

### Lock-free / wait-free patterns

- `hash_overrides` is `std::atomic<std::shared_ptr<const HashMap>>` for
  hot-path reads - immutable-map swap pattern, no mutex.
- All counters are `std::atomic<uint64_t>` with relaxed memory order.
- `g_enabled` (master toggle) and `probe_enabled_` use acquire/release for
  hot-path early-out.
- `device_` and `frame_index_` in extraction_manager are `std::atomic` so
  render-thread reads don't race against lifecycle events.
- `shader_profile.stats()` reads four atomic counters maintained at stage
  transitions - never iterates the profile table.

---

## File layout

```
shadingway/
  dllmain.cpp                 ── Addon lifecycle, device refcount, controller wiring
  core/
    addon_state.{h,cpp}       ── Legacy JSON IPC writer
    boot_sequencer.{h,cpp}    ── Phase-gating for module readiness (Dalamud-aware)
    diagnostics_worker.{h,cpp}── Background JSON writer
    effect_signals.{h,cpp}    ── SHADINGWAY_* preprocessor definitions
    instrumentation_server.cpp── Embedded HTTP server
    live_state.{h,cpp}        ── Atomic snapshot store
    logging.{h,cpp}           ── ReShade log + ring buffer
    ops_jobs.{h,cpp}          ── One-shot Jobs (dump, re-resolve, fidelity, bundle, reload-effects)
    rendering_steady.{h,cpp}  ── Sliding-window pause/recovery watchdog
    safe_call.{h,cpp}         ── SEH-attributed boundary defense per module
    settings.{h,cpp}          ── shadingway-settings.json read/write
    worker_thread.{h,cpp}     ── Background-worker lifecycle base
  pipeline/
    event_router.{h,cpp}      ── ReShade event registration + master kill-switch + per-handler metrics
    event_log.{h,cpp}         ── Ring buffer of discovery events
    event_metrics.{h,cpp}     ── ScopedTimer + per-category accumulators
    command_list_state.h      ── Per-cmd_list state attached via private_data
    descriptor_tracking.{h,cpp}── Device-global descriptor-heap state + lookup
    state_tracking.{h,cpp}    ── Continuous state capture + restore for render_effects() bypass
    frame_budget.{h,cpp}      ── Token bucket for rate-limited workers
    frame_stats.{h,cpp}       ── Per-frame and cumulative counters
    hash_overrides.{h,cpp}    ── O(1) hash→group fast path for signature promotions
    jobs.{h,cpp}              ── Job interface + JobRegistry
    pipeline_state.{h,cpp}    ── PSO digest
    resolution_pipeline.{h,cpp}── ResolutionController + state machine + StageJob workers
    sha256.{h,cpp}            ── Windows BCrypt SHA-256
    dxbc.{h,cpp}              ── DXBC OSGN/ISGN/RDEF parser
    shader_hash.{h,cpp}       ── CRC32 (MIT-attributed)
    shader_manager.{h,cpp}    ── pipeline_handle → CRC32 maps
    shader_persister.{h,cpp}  ── Content-addressed bytecode + manifest dump
    shader_profile.{h,cpp}    ── Process-wide profile table; running counters
    constant_discovery.{h,cpp}── RDEF-based statistical constant discovery
  ffxiv/
    group_signatures.{h,cpp}  ── Signature predicates + evaluator
    known_hashes.{h,cpp}      ── Static CRC32 → GroupId table
    signature_registry.{h,cpp}── Live signature library, JSON-backed, hot-reloadable
    target_detector.{h,cpp}   ── ffxiv_dx11.exe detection + version
  extraction/
    extraction_manager.{h,cpp}── Per-semantic owned textures + capture + probe + lifecycle
    constant_extraction.{h,cpp}── map_buffer_region capture + update_uniform_value push
    ui_bypass.{h,cpp}         ── render_effects() trigger + state restore + per-frame gate
    layout_discoverer.{h,cpp} ── Runtime shape-based promotion for RT/SRV slot drift
    rt_census.{h,cpp}         ── Opt-in per-RT bind tracking
    srv_census.{h,cpp}        ── Opt-in per-SRV bind tracking
  integration/
    rest_detector.{h,cpp}     ── REST presence detection for cooperative mode
  training/
    training_session.{h,cpp}  ── Per-signature evidence tracking + bundle export
  ui/
    overlay.{h,cpp}           ── ImGui overlay in the addon-settings pane
  docs/
    PHILOSOPHY.md             ── Signature-vs-shape principle
    STATE.md                  ── (this file)
    LESSONS.md                ── Lessons learned
    research/                 ── Open investigations
    probes/                   ── User-facing .fx probes
```

---

## Threat model (loopback HTTP API)

- **Default**: server listens only on `127.0.0.1:48756`. Configured via
  `instrumentation.bind_loopback_only` (defaults to `true`).
- **Mutating endpoints accept POST/PUT/DELETE with no auth.** Local-only by
  construction.
- **Known risk: browser-CSRF on mutating endpoints.**
  `Access-Control-Allow-Origin: *` plus no session token means a webpage
  loaded in the FFXIV user's browser can POST to our endpoints via
  `fetch()`. Mitigation requires session-token design and is deferred.
  Current threat model accepts this for the diagnostic-only / single-user
  workflow.
- **Path-traversal guards** on file-writing endpoints - caller-supplied
  paths must canonicalize within the addon directory.
- **No raw pointers leaked** via API. Resource handles are FNV-1a hashed
  before serialization.

---

## Open research

- **Static-environment albedo extraction.** Dynamic-object albedo ships
  via `DecalNormals` slot 2. Static walls/floor/terrain are not in any
  classified MRT slot we've mapped. Full investigation in
  [research/albedo-mrt-mapping.md](research/albedo-mrt-mapping.md). Likely
  next step: unclassified-RT-writer diagnostic to surface the
  environment-G-buffer shader hash.
- **RDEF availability in FFXIV release builds.** If FFXIV ever strips RDEF
  strings, constant discovery falls back to anonymous tuples plus
  user-supplied labels. Not observed yet.
- **Frame-pacing under heavy combat compute load.** Steady-state overhead
  has been measured at ~1.6% of a 60fps budget in idle scenes; combat
  scenes with many compute dispatches haven't been profiled.
