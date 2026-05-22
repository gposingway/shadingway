# Shadingway — Current State & Development Log

> **Snapshot taken at v0.13.3.0** (built, deployed). Pre-1.0 — 1.0 milestone reserved for when extraction (Phase 2b), UI bypass (Phase 4), and full validation are wrapped.
> Companion doc: [`docs/plans/ffxiv-layered-resolution.md`](plans/ffxiv-layered-resolution.md) — the original strategic plan.
> Companion doc: [`docs/probes/albedo_hunt.fx`](probes/albedo_hunt.fx) — the user-facing .fx test shader for the live RT probe.

---

## TL;DR

Shadingway is a ReShade addon for FFXIV that:

1. **Captures every D3D11 shader** ReShade sees (~32,599 profiles per session) — bytecode + CRC32 + lazily SHA-256 + parsed DXBC ISGN/OSGN signatures, in a background-worker pipeline.
2. **Auto-classifies** shaders into FFXIV groups via three layers:
   - **Layer 1 (CRC32 static table)**: hashes known to belong to each group (seeded from REST-FFXIV's INI). 41 of 47 have drifted in current FFXIV.
   - **Layer 2 (structural signature matcher)**: predicates against parsed DXBC — case-insensitive semantic match, multi-RT predicates, input/output counts, bytecode-size bounds. Recovers 16,000+ shaders the static table misses.
   - **Layer 3 (live probe)**: user-configurable runtime probe pointing at any RT during any classified group's draws. Visualizable through a tiny .fx shader.
3. **State machine driving the pipeline** — `Layer1Only → Settling → Discovering → Settled` based on bind hit-rate and pending-work counts. Hit-rate-based transitions: stay Settled if static table is good; enter Discovering only when hit rate drops below 5%.
4. **Background work via a Job framework** — three pipeline stages (Hashing, DXBC Parsing, Signature Matching) running rate-limited (5 per present in Discovering mode) plus five one-shot operational jobs (persist-dump, re-resolve, fidelity-test, bundle-export, reload-effects) all behind a unified API + overlay surface.
5. **Live HTTP introspection on 127.0.0.1:48756** — ~45 endpoints across status / settings / shaders / events / signatures / jobs / extraction / diagnostics. The investigation workflow (edit `shadingway-signatures.json` → POST `/api/v1/signatures/reload` → POST `/api/v1/jobs/re-resolve/start`) runs without restarting the game.
6. **Engine-data extraction (Phase 2a — copy plumbing only)**: per-semantic owned-texture allocation + `cmd_list->copy_resource`. Probe path is fully wired through `runtime->update_texture_bindings`; production semantics (MOTIONVECTORS, etc.) are not yet calling that — they're awaiting v0.14's descriptor tracking unblock.
7. **Master kill-switch + per-handler cycle metrics** — atomic toggle short-circuits every hot-path event; `ScopedTimer` on each handler accumulates `{calls, total_ns}` for A/B FPS measurement.

---

## Current version

- **Built, deployed**: `0.13.3.0`. Measured overhead in Limsa Lominsa aetheryte plaza: **~261 µs/frame ≈ 1.6% of 60fps budget** (down from ~12.6% pre-perf-fix).
- **Open feature work**: MOTIONVECTORS extraction is unfinished — overlay shows `compute SRV at slot 3 is null at dispatch`, meaning `push_descriptors` alone doesn't capture FFXIV's `CSSetShaderResources` calls (v0.14 unblock identified — see below).

---

## Version history

| Version | Theme | Key changes |
|---|---|---|
| 0.7.x | Signature library inception | First structural signatures (Normals dual-RT, MotionVectors compute, BeforeWaterEnvFogEffects, BeforeEffects). Fidelity test mode. |
| 0.8.x | Investigation HTTP server | Embedded cpp-httplib instrumentation surface. |
| 0.9.x | Live signature edit loop | `/api/v1/signatures/{reload, re-resolve, preview}` — edit JSON, reload, re-resolve without game restart. |
| 0.10.x | Training-mode UI | Per-signature evidence tracking; overlay buttons; bundle export. |
| 0.11.0 | **Lazy resolution + Jobs** | State machine (`Layer1Only → Settling → Discovering → Settled`). FrameBudget token bucket (5/present in Discovering). Three pipeline stage workers (Hashing/Dxbc/Match) registered as Jobs. Five ops wrapped as Jobs (dump, re-resolve, fidelity, bundle, reload-effects). Overlay redesign with engine-buffer panel + Jobs panel + Resolution panel. Compact-count helper across all counters. |
| 0.12.0 | **Phase 2a extraction MVP + case-insensitive matcher + signature consolidation** | `extraction/extraction_manager.{h,cpp}` (per-semantic owned textures + RTV/SRV + lifecycle). `push_descriptors` wired for compute SRV tracking. `on_dispatch` → copy_resource into shadingway texture (Phase 2a — no ReShade exposure yet). Case-insensitive `element_matches_{output,input}` collapses `SV_TARGET` ↔ `SV_Target` variants — caught the 5-RT character/equipment shaders the original signature missed. Material UX shows "co-located via Normals (multi-RT)" instead of "awaiting hit". JSON signatures consolidated to 8 entries (one Normals signature now, after collapsing the case-sibling). |
| 0.13.0 | **RT census + probe + UI redesign + albedo_hunt.fx** | `extraction/rt_census.{h,cpp}` — opt-in per-RT bind tracking. Runtime-configurable `Probe` in `extraction_manager` (POST `/api/v1/extraction/probe` to point a probe at `(group, rt_index)` or `(group, srv_slot)`). Calls `runtime->update_texture_bindings("ALBEDO_PROBE", srv, srv_srgb)` so a `.fx` shader can sample it. `docs/probes/albedo_hunt.fx` ships with the loop documented at the top. |
| 0.13.1 | **Professional QA pass** | Three parallel agent reviews (cpp-reviewer / security-reviewer / code-reviewer) — 0 surviving CRITICAL, 4 HIGH addressed: GPU API under mutex (refactor: stage under lock, release, then `copy_resource`), dangling `c_str()` into `update_texture_bindings` (unbind-before-rebind), data race on `probe_enabled_`/`device_` (atomics), GPU use-after-free on RT-resize (pending-release queue, drains on_present). Path-traversal guard on `/api/v1/training/bundle`. Semantic-name length cap + collision-with-static guard. rt_census max-record cap. Resource handles hashed in API output (no ASLR leak). |
| 0.13.2 | **Master kill-switch + per-handler metrics** | `event_router::set_enabled(bool)` atomic; every hot-path handler early-exits at top. `pipeline/event_metrics.{h,cpp}` — RAII `ScopedTimer` at top of each instrumented handler accumulates `{calls, total_ns}`. Toggle button + metrics collapsible in overlay. `GET /api/v1/control/enabled`, `POST /api/v1/control/enabled`, `GET /api/v1/diagnostics/event-metrics`, `POST .../reset`. |
| 0.13.3 | **Perf fix — O(N) → O(1)** | `find_by_crc` in `on_dispatch`/`on_draw` was a 32K-entry linear scan. Replaced with `pipeline::resolve_compute/resolve_pixel` (known_hashes + hash_overrides hashtable lookups). Dispatch dropped from 168 µs/call to 535 ns — **315× faster**. `ShaderProfileTable::stats()` was also O(N); replaced with running atomic counters mutated at each `{set_sha256, set_parsed_dxbc, mark_signature_evaluated}` transition via `exchange(true)` for idempotency. Present dropped from 164 µs/call to 2.9 µs — **56× faster**. Total per-frame overhead 1.6% of 60fps budget. |

---

## Architecture (v0.13.3)

### Threading model

Non-negotiable guiding philosophy:

1. Play nice with whatever else the user has installed (REST, other addons).
2. Never overwrite things we don't own without explicit consent.
3. Don't weight down the machine. The render thread does only the work that physically must happen on it.
4. Existing functionality (legacy `shadingway.addon-state.json` IPC) stays out of the hot path too.

| Thread | Responsibility |
|---|---|
| Render thread (ReShade event thread) | Event handlers — `init_pipeline`, `bind_pipeline`, `bind_render_targets_and_depth_stencil`, `push_descriptors`, `draw{,_indexed,_or_dispatch_indirect}`, `dispatch`, `reshade_present`, etc. Lock-free `g_enabled` early-exit + `ScopedTimer` measurement at top. Atomic counter updates + per-cmd_list state mutations under brief shared locks. **No O(N) work** anywhere on this thread. |
| Hashing stage worker | Rate-limited (5 per present via `FrameBudget`) — drains `handles_needing_hashing()`, computes SHA-256 via Windows BCrypt. |
| DxbcParsing stage worker | Drains `handles_needing_dxbc_parse()`, parses OSGN/ISGN/RDEF chunks. Currently OSGN/ISGN only; RDEF lands in v0.15. |
| SignatureMatching stage worker | Drains `handles_needing_match()`, runs signatures against parsed DXBC. Promotes hash → group via `hash_overrides().set()` so the render-thread fast path sees it next bind. |
| DiagnosticsWorker | Drains `AddonStateSnapshot` queue (preset/technique changes); coalesces within 250ms; writes `shadingway.addon-state.json` atomically. |
| InstrumentationServer (cpp-httplib worker pool) | HTTP listener on `127.0.0.1:48756`. Loopback-only by default. Handlers exclusively read atomic snapshots — never block the render thread. |
| Background ops workers | One detached thread per running ops job (persist-dump, re-resolve, fidelity-test, bundle-export). |

### Lock-free / wait-free patterns

- `hash_overrides` is `std::atomic<std::shared_ptr<const HashMap>>` for hot-path reads — no mutex.
- All counters are `std::atomic<uint64_t>` with relaxed memory order.
- `g_enabled` (master toggle) and `probe_enabled_` use acquire/release for hot-path early-out.
- `device_` and `frame_index_` in extraction_manager are `std::atomic` so render-thread reads don't race against lifecycle events.
- `shader_profile.stats()` reads four atomic counters (`pending_hashing_`, `pending_dxbc_parse_`, `pending_match_`, `signature_evaluated_`) maintained at stage transitions — replaced O(N) iteration in v0.13.3.

### File layout

```
shadingway/
  dllmain.cpp                 ── Addon lifecycle, device refcount, ResolutionController + extraction lifecycle wiring
  core/
    addon_state.{h,cpp}       ── Legacy JSON IPC writer (preserved unchanged)
    diagnostics_worker.{h,cpp}── Background JSON writer
    instrumentation_server.cpp── Embedded HTTP server, ~45 endpoints
    live_state.{h,cpp}        ── Atomic snapshot store for the live overlay/API to read from
    logging.{h,cpp}           ── ReShade log + ring buffer
    ops_jobs.{h,cpp}          ── Five one-shot Jobs (dump, re-resolve, fidelity, bundle, reload-effects)
    settings.{h,cpp}          ── shadingway-settings.json read/write + JSON merge-patch
    worker_thread.{h,cpp}     ── Shared lifecycle base for background workers
  pipeline/
    event_router.{h,cpp}      ── ReShade event registration + dispatch + master kill-switch + per-handler metric timers
    event_log.{h,cpp}         ── Ring buffer of discovery events (group hits, pipeline created/destroyed)
    event_metrics.{h,cpp}     ── ScopedTimer + per-category {calls, total_ns} accumulators
    command_list_state.h      ── Per-cmd_list state attached via ReShade's private_data
    frame_budget.{h,cpp}      ── Token bucket for "X operations per present" rate-limiting
    frame_stats.{h,cpp}       ── Per-frame and cumulative draw/dispatch/pipeline/group-hit counters
    hash_overrides.{h,cpp}    ── O(1) hash→group fast path for signature-matcher promotions
    jobs.{h,cpp}              ── Job interface + JobRegistry
    pipeline_state.{h,cpp}    ── PSO digest (DX11-empty per architectural quirk; preserved for future DX12)
    resolution_pipeline.{h,cpp}── ResolutionController + state machine + StageJob workers (Hashing/Dxbc/Match)
    sha256.{h,cpp}            ── Windows BCrypt SHA-256
    dxbc.{h,cpp}              ── DXBC OSGN/ISGN parser
    shader_hash.{h,cpp}       ── CRC32 (REST's table, MIT-attributed)
    shader_manager.{h,cpp}    ── pipeline_handle → CRC32 maps (pixel + compute)
    shader_persister.{h,cpp}  ── Content-addressed bytecode + manifest dump
    shader_profile.{h,cpp}    ── Process-wide profile table; lazy-evaluation flags; O(1) stats via running counters
  ffxiv/
    group_signatures.{h,cpp}  ── Signature predicates + evaluator; case-insensitive semantic match
    known_hashes.{h,cpp}      ── Static CRC32 → GroupId table (seeded from REST-FFXIV INI)
    signature_registry.{h,cpp}── Live signature library, JSON-backed, hot-reloadable
    target_detector.{h,cpp}   ── ffxiv_dx11.exe detection + version
  extraction/
    extraction_manager.{h,cpp}── Per-semantic owned textures + RTV/SRV pairs; on_dispatch / on_draw capture; probe; runtime/device lifecycle; pending-release queue
    rt_census.{h,cpp}         ── Opt-in per-RT bind tracking, 512-record cap
  integration/
    rest_detector.{h,cpp}     ── REST presence detection for cooperative mode
  training/
    training_session.{h,cpp}  ── Per-signature evidence tracking + bundle export with path-containment guard
  ui/
    overlay.{h,cpp}           ── ImGui overlay rendered inside the addon-settings pane
  docs/
    plans/ffxiv-layered-resolution.md  ── Original strategic plan
    plans/v0_14_descriptor_tracking.md ── v0.14 design doc (this build cycle, see below)
    plans/v0_15_constant_discovery.md  ── v0.15 design doc (this build cycle, see below)
    plans/v0_16_state_tracking.md      ── v0.16 design doc (this build cycle, see below)
    probes/albedo_hunt.fx              ── User-facing .fx for live RT probe visualization
    STATE.md                           ── (this file)
```

---

## Discoveries & decisions log

Substantive choices made across the build series, with rationale. New entries get appended chronologically.

### Lazy evaluation is the right model for shader analysis (v0.11)

**Discovery:** Doing SHA-256 + DXBC parse + signature matching synchronously inside `init_pipeline` (early architecture) stuttered hard during the initial shader compile burst — ~32K pipelines created in the first few seconds.

**Decision:** Move all analysis to background stage workers, fed by FrameBudget tokens (5 per present in Discovering mode). The render thread at `init_pipeline` only does CRC32 + bytecode memcpy + static-table lookup — 100% of which has always been cheap.

**Outcome:** Steady-state per-frame overhead now ~1.6% of 60fps budget. The 32K-shader analysis amortizes over a couple of minutes of gameplay invisibly.

### Hit-rate is the only signal worth driving the state machine off (v0.12 / v0.13.0 fix)

**Discovery:** The initial state machine flipped Settling → Discovering at present #600 by reading `last_hit_rate_pct` — which hadn't been computed yet (window roll happened after the decision). Result: every cold start eagerly hashed all 32K shaders regardless of whether the static table was actually good.

**Decision:** Roll the hit-rate window *before* the state-machine check. Decision based on measured hit rate: ≥50% → Settled; <5% → Discovering; in-between → stay Settling another window. Re-entry to Discovering from Settled is also hit-rate-based (drops below 5%), not pending-shader-count-based.

**Outcome:** First launch with a good static table now stays Settled and never burns cycles on unnecessary analysis. We only discover when the static table actually fails us.

### Signature matching is case-sensitive in DXBC strings (v0.12)

**Discovery:** Identical HLSL semantics (`SV_Target`) appear in DXBC OSGN strings as both `SV_TARGET` and `SV_Target` depending on which fxc version compiled the shader. Our case-sensitive matcher rejected the mixed-case variants — silently. The "5-RT character/equipment shader" pattern was invisible until we caught this.

**Decision:** Case-insensitive `semantic_name_equal_ci` in `element_matches_{output,input}`. One signature now covers both cases.

**Outcome:** Normals classification jumped from 16,168 → 23,000 in a single re-resolve. The character/equipment 5-RT shaders that were sitting in the unmatched bucket now classify correctly.

### Material isn't a separate shader — it's RT1 of the dual-RT G-buffer pass (v0.12)

**Discovery:** Querying `/api/v1/shaders?group=Material` returned 0 matches even with healthy Normals counts. Inspection of REST-FFXIV's INI revealed the Normals signature catches a "dual-RT pixel shader" that writes `SV_TARGET0` AND `SV_TARGET1` simultaneously — RT0 receives normals, RT1 receives material/roughness. **Same draw, two outputs.**

**Decision:** Don't try to find a separate Material signature. Treat Material as co-located with Normals via the dual-RT shader. UX shows `co-located via Normals (multi-RT, X hits)`. Phase 2/3 extraction will copy both `current_rtvs[0]` (Normals) and `current_rtvs[1]` (Material) from the same draws.

### O(N) hot-path lookups are catastrophic at scale (v0.13.3)

**Discovery:** Per-handler metrics revealed `dispatch` at 168 µs/call, `present` at 164 µs/call — 12.6% of 60fps frame budget. Root cause: `shader_profiles().find_by_crc()` and `shader_profiles().stats()` were both **linear scans of 32K profiles**, called on every dispatch and every present respectively.

**Decision:**
1. Switch hot path to `pipeline::resolve_compute/resolve_pixel` — O(1) hashtable lookups in `hash_overrides` + `known_hashes`. The signature matcher already calls `hash_overrides().set()` synchronously when it promotes a hash, so the fast-path table stays consistent with profile state.
2. Convert `stats()` to four running atomic counters mutated at each stage transition (`set_sha256` → `pending_hashing_-- + pending_dxbc_parse_++`, etc.). The transition uses `exchange(true)` for idempotency under concurrent stage workers.

**Outcome:** Dispatch from 168 µs to 535 ns (315×). Present from 164 µs to 2.9 µs (56×). Total per-frame overhead from 2.1 ms (12.6%) to ~261 µs (1.6%).

**Generalization:** Any per-event work that touches the shader-profile table must use the O(1) hash-overrides path, not the `by_handle_` map. The `by_handle_` map is for off-thread analysis (stage workers, dumping, re-resolving) — not the hot path.

### REST-FFXIV's `RenderingBindingManager` finds compute SRVs via a three-event architecture (v0.14 unblock)

**Discovery:** Our `MOTIONVECTORS copies=0` was traced to `compute SRV at slot 3 is null at dispatch`. We hook only `push_descriptors`, which doesn't fire for DX11 `CSSetShaderResources`. Investigation of REST's source ([`DescriptorTracking.cpp:178-186`](../../REST/src/DescriptorTracking.cpp#L178-L186), [`StateTracking.cpp:340-400`](../../REST/src/StateTracking.cpp#L340-L400), [`RenderingManager.cpp:154-176`](../../REST/src/RenderingManager.cpp#L154-L176)) revealed they hook **four** events:

1. `update_descriptor_tables` (device-global heap-content tracking)
2. `copy_descriptor_tables` (heap-to-heap copies)
3. `bind_descriptor_tables` (per-cmd_list "which heap is bound to which stage")
4. `push_descriptors` (inline pushes — the only one we currently hook)

`CSSetShaderResources(slot=3, srv)` translates to `update_descriptor_tables` (puts SRV into emulated heap slot) + `bind_descriptor_tables` (binds heap to compute stage) — **neither emits `push_descriptors`** in the DX11 path.

**Decision:** v0.14 implements a `DescriptorTracking` subsystem mirroring REST's. Device-global descriptor-heap state + per-cmd_list root-table bindings. Extraction queries `state.get_descriptor_at(stage=compute, root_param, binding=slot)` to retrieve the resource view at dispatch time. See [`docs/plans/v0_14_descriptor_tracking.md`](plans/v0_14_descriptor_tracking.md).

### RDEF is the ground truth for constant-buffer discovery (v0.15)

**Discovery:** REST's `ConstantCopyFFXIV` exposes camera matrices to ReShade via sigmatch — scans `ffxiv_dx11.exe` memory for known byte patterns. Brittle across patches; requires manual updates every release.

**Decision:** Don't sigmatch. Every DXBC shader's RDEF chunk declares its constant buffer layouts at HLSL source level — CB name, variable name, offset, type, size. We already parse DXBC; adding RDEF parsing is mechanical. We discover constants statistically: "across all 16,168 Normals-group shaders, the most-read matrix is a float4x4 at CB2 offset 0x40" → that's the view matrix. Capture is via `map_buffer_region` events (no MinHook). Exposure via `runtime->update_uniform_value`. Self-healing across patches by construction. See [`docs/plans/v0_15_constant_discovery.md`](plans/v0_15_constant_discovery.md).

### State-tracking for UI bypass must be 1:1 with REST's battle-tested implementation (v0.16)

**Discovery:** Calling `runtime->render_effects()` mid-frame without restoring game state corrupts subsequent draws (flickering UI, missing icons, wrong colors). REST has ~700 LoC of `state_tracking` with documented restore-order edge cases hard-won over time.

**Decision:** Port REST's `state_tracking` 1:1 to our naming, adapted to our `CommandListState`. Conservative on what we omit: skip DX9-only states, push_constants (DX12/Vulkan), stream-output, tessellation. Restore order preserved exactly: pipeline → RTs+DS → viewports → scissors → descriptor tables → dynamic state → topology. See [`docs/plans/v0_16_state_tracking.md`](plans/v0_16_state_tracking.md).

---

## Threat model (loopback HTTP API)

- **Default**: server listens only on `127.0.0.1:48756`. Configured via `instrumentation.bind_loopback_only` (defaults to `true`).
- **Mutating endpoints accept POST/PUT/DELETE with no auth.** Local-only by construction.
- **Known risk: browser-CSRF on mutating endpoints.** `Access-Control-Allow-Origin: *` (set globally on all responses) plus no session token means a webpage loaded in the FFXIV user's browser can POST to our endpoints via `fetch()`. Mitigation requires session-token design and is deferred. Current threat model accepts this for the diagnostic-only / single-user workflow.
- **Path-traversal guards in place** on `POST /api/v1/training/bundle` — caller-supplied paths must canonicalize within the addon directory.
- **No raw pointers leaked** via API. Resource handles are FNV-1a hashed before serialization.

---

## v0.14 / v0.15 / v0.16 design docs

The implementation plans for the next three versions live as separate documents so they can be discussed and revised without churning STATE.md:

- [`docs/plans/v0_14_descriptor_tracking.md`](plans/v0_14_descriptor_tracking.md) — DescriptorTracking + bind_descriptor_tables / update_descriptor_tables + SRV census + probe-SRV path → MOTIONVECTORS extraction unblocked, albedo investigation rig complete
- [`docs/plans/v0_15_constant_discovery.md`](plans/v0_15_constant_discovery.md) — RDEF parser + statistical constant discovery (Stage 5) + map_buffer_region capture + `update_uniform_value` exposure → camera matrices live for community .fx shaders
- [`docs/plans/v0_16_state_tracking.md`](plans/v0_16_state_tracking.md) — REST's `state_tracking` 1:1 port + capture/apply pair + UI bypass via `render_effects()` between game's last world draw and first UI draw → world post-effects + sharp HUD

---

## Open questions

- **Are there FFXIV scenes where the static table CRC32 hits actually fall to <5%?** We have the state machine to re-enter Discovering, but if it never triggers in practice we have a code path that's structurally unverified.
- **Albedo location is genuinely unknown.** Three hypotheses: (a) separate RT in 5-RT character pass, (b) encoded into existing G-buffer alpha channels, (c) generated transiently in the lit composition pass via SRV reads. v0.14's SRV census plus the descriptor tracking will let us distinguish (a) from (b)/(c).
- **Does FFXIV ever strip RDEF strings in release builds?** If so, v0.15's constant discovery falls back to anonymous tuples + user-supplied labels. We don't know yet.
- **Frame-pacing under heavy compute load.** Our per-handler metrics show steady-state ~1.6% overhead, but combat scenes with many compute dispatches haven't been measured. dispatch handler is now O(1) so we expect linear scaling, but worth verifying.
