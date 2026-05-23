# Shadingway HTTP API

The instrumentation server exposes Shadingway's live runtime state and
control surface over HTTP. Local tools, automation scripts, and external
overlays use it to read what the addon sees and to configure how it
behaves — without restarting the game or recompiling.

## Connection

- **Bind**: `127.0.0.1:48756` (loopback by default; see security notes
  below)
- **Content type**: `application/json` everywhere
- **Auth**: none — see [STATE.md § Threat model](STATE.md#threat-model-loopback-http-api)
  for the design rationale and the open browser-CSRF concern
- **Quick test**: `curl http://127.0.0.1:48756/api/v1/health` →
  `{"ok": true}`

## What's new in v0.22

Per [ADR 0001](adr/0001-progressive-training-lifecycle.md). All four
phases shipped:

- **Phase 1** — runtime seed-INI loader. Replaces compile-time baked
  hash tables. New endpoints: `/api/v1/pipeline/seed-status`,
  `/api/v1/pipeline/seed-status/reload`.
- **Phase 2** — signature derivation kernel. Automated feature
  intersection + cross-validation. New endpoint:
  `/api/v1/signatures/derive`.
- **Phase 3** — unified `TrainingController` + `shadingway-trained.json`.
  Per-aspect arm/disarm with achieved-derived thresholds. New
  endpoints: `/api/v1/training/lifecycle`, `/api/v1/training/train`.
- **Phase 4** — auto-revalidation triggers. Game-version mismatch +
  seed-INI mtime change detection. New endpoints:
  `/api/v1/training/revalidation`, `/api/v1/training/revalidate`.

The single best new endpoint for understanding addon state:
`GET /api/v1/training/lifecycle` — full per-aspect status board plus
the derived lifecycle predicate.

## Conventions

- **Success**: `200 OK` for queries, `200 OK` for accepted mutations,
  `202 Accepted` for some async job starts. Body is JSON.
- **Errors**: standard HTTP status codes (`400` invalid input, `404`
  not found, `409` conflict / not actionable, `500` internal,
  `503` not ready). Body: `{"error": "message"}`.
- **Identifiers**: `resource_id` and `view_id` returned in census-style
  endpoints are FNV-1a hashes of the underlying handles — stable per
  session, no ASLR leak.
- **Group names**: see `ffxiv::GroupId` (`Normals`, `MotionVectors`,
  `DecalNormals`, `DecalNormalsWaterOnly`, `BeforeWaterEnvFogEffects`,
  `BeforeEffects`, `Transforms`, `UI`, `UI_2`, `None`).
- **Shader stages**: `0=vertex`, `1=hull`, `2=domain`, `3=geometry`,
  `4=pixel`, `5=compute`.

---

## Meta

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/health` | Liveness probe. Always returns `{"ok": true}` while the server is up. |
| GET | `/api/v1/build-info` | Addon version + build timestamp. `{version, build_date, build_time}`. |
| GET | `/api/v1/status` | Addon, mode (configured + effective), target info, REST info, publishing state, workers, debug-mode flag. |
| GET | `/api/v1/info` | Superset of `/status` — adds build metadata and per-buffer enable flags. |
| GET | `/api/v1/state` | The JSON IPC snapshot (same shape as `shadingway.addon-state.json` on disk). `503` until the first preset / technique event arrives. |

---

## Settings

The on-disk `shadingway-settings.json` is the canonical store; these
endpoints read/write the live in-memory copy and persist to disk
atomically on every successful mutation.

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/settings` | Full settings document. |
| PUT | `/api/v1/settings` | Full replace — missing fields fall back to struct defaults. Body: full settings JSON. |
| PATCH | `/api/v1/settings` | RFC 7396 merge-patch. Body: only the fields you want to change. Null deletes; arrays/scalars replace. |
| POST | `/api/v1/settings` | Alias for PATCH (for tools that don't easily issue PATCH). Same merge semantics. |

The `instrumentation.*` block is force-preserved on every mutation — you
cannot tear down the running server via its own API. Edit
`shadingway-settings.json` and restart the game to change those.

---

## Logs

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/log/recent?limit=N` | Recent ring-buffer log entries (timestamp, level, message). `limit` 1-512, default 128. |

---

## Pipeline

Layer-1 hash table, frame statistics, and runtime miss tracking.

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/pipeline/hashes` | Full known-hash table (pixel + compute) plus runtime promotions via `hash_overrides`. |
| GET | `/api/v1/pipeline/frame-stats` | Per-frame and cumulative draw/dispatch/pipeline counters, with per-group hit counts. |
| GET | `/api/v1/pipeline/recent-misses` | Unmatched-hash sightings in the recent window — exemplar SHA, bind count, suspected group. |
| POST | `/api/v1/pipeline/clear-stats` | Zero the frame statistics counters. |
| POST | `/api/v1/pipeline/promote-hash` | Manually promote a hash. Body: `{hash: uint32, group: "Normals", is_compute: false}`. |
| DELETE | `/api/v1/pipeline/promote-hash?hash=N&is_compute=BOOL` | Clear a manual promotion. |
| GET | `/api/v1/pipeline/seed-status` | **v0.22** — where the Layer-1 hash table was loaded from (embedded / shadingway INI / REST INI), per-group hash counts, parse warnings, source file path. |
| POST | `/api/v1/pipeline/seed-status/reload` | **v0.22** — re-read the seed INI from disk. Hot-reloadable; signature library + manual promotions survive. |

---

## Events

Ring-buffer of discovery events (hash → group resolution, signature
matches, layout promotions). Poll with `since` cursor.

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/events/recent?since=N&limit=M` | Events with `seq > since`. `limit` 1-1024, default 256. |

---

## Control

Master kill-switch + effect-reload trigger.

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/control/enabled` | Master toggle state. |
| POST | `/api/v1/control/enabled` | Toggle. Body: `{enabled: bool}`. When `false`, every per-draw/dispatch/bind handler short-circuits at the top. Use for A/B FPS measurement. |
| POST | `/api/v1/control/reload-effects` | Schedule a ReShade effect reload for the next `reshade_present`. `503` if no active runtime. |

---

## Shaders

Captured shader profile table. ~30K entries during steady-state FFXIV
session.

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/shaders/stats` | Table-level stats: counts, pending per-stage work, bytecode storage. |
| GET | `/api/v1/shaders?group=X&limit=N&offset=M&min_binds=K&sort=FIELD&dir=asc\|desc` | List profiles, filtered + sorted. `group` accepts a group name or `None`. `sort` ∈ `bind_count` (default) / `bytecode_size` / `first_seen_seq`. |
| GET | `/api/v1/shaders/by-crc/{crc}?is_compute=BOOL` | Exact CRC32 lookup. |
| GET | `/api/v1/shaders/by-sha/{hex}` | SHA-256 lookup. Full 64-char → exact; shorter → prefix (up to 32 hits). |
| GET | `/api/v1/shaders/{sha_hex_64}/bytecode` | Raw DXBC bytes for the shader. `application/octet-stream`. |
| GET | `/api/v1/shaders/{sha_hex_64}/match-details` | Score this shader against every registered signature, return all attempts (matched + failed_predicates). |

---

## Signatures

The signature library that powers Layer-2 classification. Live, hot-reloadable.

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/signatures` | Full signature list + `file_path` of the on-disk JSON. |
| GET | `/api/v1/signatures/{name}` | One signature by name. |
| POST | `/api/v1/signatures` | Add. Body: full signature JSON. `409` on name collision. |
| PUT | `/api/v1/signatures/{name}` | Replace. Body: full signature JSON. |
| DELETE | `/api/v1/signatures/{name}` | Remove. |
| POST | `/api/v1/signatures/reload` | Re-read from `shadingway-signatures.json`. Picks up hand edits without restart. |
| POST | `/api/v1/signatures/reset-defaults` | Restore built-in defaults (overwriting current). |
| POST | `/api/v1/signatures/re-resolve?dry_run=BOOL&bypass_static=BOOL&samples=N` | Run every captured profile through the matcher. Returns per-group diffs (prior vs next count), fidelity score, and up to `N` example deltas. `dry_run=true&bypass_static=true` is the canonical **fidelity test** — measures pure signature recovery against the seed truth. |
| POST | `/api/v1/signatures/preview?examples=N` | Submit a candidate signature, get back `would_match` count + up to `N` exemplar matches + up to `N` near-misses (signatures that failed exactly one predicate). Powers iterative tuning without saving. |
| POST | `/api/v1/signatures/derive` | **v0.22** — automated signature derivation. Walks the seed truth + captured profile table, intersects features per group, emits candidate signatures + cross-validation report (true positives, false negatives, conflict positives, wild positives, confidence). Body (all optional): `{min_members, sample_cap, bytecode_tolerance, acceptance_threshold, require_bind_count, persist}`. When `persist=true`, acceptable signatures install (or replace) under names like `auto:Normals`. |

---

## Training

The v0.22 progressive training lifecycle plus the v0.21 guided session
endpoints.

### Lifecycle (v0.22)

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/training/lifecycle` | Per-aspect status board: every `(kind, target)` with achieved, threshold, live_hit_rate, armed, warming_up, learn_source. Aggregate lifecycle state (initialized / operational / training / validated / partial) plus `fraction_validated`. The single best endpoint for "what's the addon's current learnable-aspect health?" |
| POST | `/api/v1/training/train` | Synchronous full training cycle: derive signatures, install acceptable ones, snapshot every kind's achievements, write `shadingway-trained.json`. ~300ms; returns the per-aspect achieved map. |
| GET | `/api/v1/training/revalidation` | Revalidation status — auto-detection of game-version mismatch + seed INI mtime change. Shows whether a background cycle is pending or running. |
| POST | `/api/v1/training/revalidate` | Asynchronously trigger a training cycle in a background thread. Returns 409 if one is already running. Poll `/api/v1/training/revalidation` for status. |

### Guided session (v0.21)

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/training/status?refresh=BOOL` | Per-signature progress for the *guided training session* (separate from the unified lifecycle): matching count, actively-bound count, exemplar SHA, learned-at timestamp. |
| POST | `/api/v1/training/start` | Begin a guided training session. |
| POST | `/api/v1/training/finish` | End the current session. |
| POST | `/api/v1/training/reset` | Back to `Idle`, clears learned state. |
| POST | `/api/v1/training/bundle` | Export the trained bundle. Body (optional): `{path: "..."}` — path must canonicalize within the addon directory. |

---

## Persistence

Disk dumps of captured shader bytecode + manifest.

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/persistence/status` | Resolved dump root + whether it exists. |
| POST | `/api/v1/persistence/dump-all` | Flush every in-memory profile (and bytecode if captured) to disk. Content-addressed; safe to re-run across sessions. |

---

## Extraction

Engine-data extraction — the heart of Shadingway's publishing surface.

### Status

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/extraction/status` | Per-semantic snapshot: group mapping, allocated owned-texture dimensions, copy count, last error. |
| GET | `/api/v1/extraction/layouts` | Layout-discoverer state: per-semantic primary key (stage/root/slot/format) + candidate hints + consecutive-match count. |

### UI bypass (render-beneath-HUD)

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/extraction/ui-bypass` | Current snapshot: enabled flag, runtime active, trigger count, last frame triggered, last error. |
| POST | `/api/v1/extraction/ui-bypass/enable` | Body: `{enabled: bool}`. |
| GET | `/api/v1/extraction/ui-bypass/config` | Current trigger config + available choices (`trigger_groups`, `trigger_event` ∈ `draw`/`bind_render_target`, `target` ∈ `back_buffer`/`current_rtv_slot_0`). |
| POST | `/api/v1/extraction/ui-bypass/config` | Partial update of any subset of the three fields. |

### Live RT probe (user-configurable extraction target)

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/extraction/probe` | Current probe configuration + capture state. |
| POST | `/api/v1/extraction/probe` | Configure. Body: `{semantic_name, source_group, path: "pixel_rtv"\|"pixel_srv"\|"compute_srv", rt_index?, srv_root_param?, srv_slot?, capture_mode: "first"\|"last"}`. |
| DELETE | `/api/v1/extraction/probe` | Clear the active probe (drops the ReShade binding). |
| GET | `/api/v1/extraction/probe/candidates` | Ranked list of candidate (group, MRT-slot, format) tuples from the draw-bindings diagnostic, scored by "albedo-likeliness" heuristic. Starting menu for the user when hunting for static-environment albedo. |

### REST-compat alias registry

Maps unprefixed names that REST publishes (`mat_Proj`, `mat_View`, …)
to Shadingway-promoted constant canonical names. JSON-persisted in
`shadingway-rest-aliases.json`.

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/extraction/aliases` | List all aliases + the on-disk file path. |
| POST | `/api/v1/extraction/aliases` | Add. Body: alias JSON. `409` on `rest_name` collision. |
| PUT | `/api/v1/extraction/aliases/{rest_name}` | Replace. |
| DELETE | `/api/v1/extraction/aliases/{rest_name}` | Remove. |
| POST | `/api/v1/extraction/aliases/reload` | Re-read from disk. |
| POST | `/api/v1/extraction/aliases/reset` | Clear all aliases. |

### Shape-fingerprint learning (v0.21)

For each REST alias, Shadingway can learn a structural fingerprint that
identifies the same matrix even when its RDEF name changes across game
patches. Three learning sources, priority-ordered: REST observation
(gold standard), heuristic (cold-start fallback), manual `/teach`.

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/extraction/aliases/{rest_name}/shape` | Full fingerprint: mean / stddev / stability grids + boolean tags + sample count + learn source. |
| DELETE | `/api/v1/extraction/aliases/{rest_name}/shape` | Clear the learned shape, forcing re-learning. |
| POST | `/api/v1/extraction/aliases/{rest_name}/teach` | Manually attribute the alias to a specific canonical. Body: `{canonical_name: "..."}`. Captures the canonical's current fingerprint as `ManualTeach`. `409` if not enough samples yet. |
| GET | `/api/v1/extraction/aliases/{rest_name}/shape-candidates` | Score every available accumulator against this alias's stored fingerprint. Returns ranked `[{canonical_name, score}]`. |
| GET | `/api/v1/extraction/aliases/shape-candidates` | Same for all aliases at once — each alias's top-3 candidates plus `has_learned_shape`, `shape_samples`, `learned_from` metadata. |

---

## Constants

RDEF-discovered constant-buffer variables. Promoted constants become
ReShade uniforms via `< source = "shadingway:..."; >`.

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/constants/discovered` | Promoted constants (actively exposed): canonical name, CB tuple, promotion evidence, per-group read counts. |
| GET | `/api/v1/constants/frequency` | Full frequency table (every observed tuple), sorted by total count. Diagnostic. |
| GET | `/api/v1/constants/values` | Current captured byte data for promoted constants, decoded by type (float/int/uint arrays). |
| POST | `/api/v1/constants/promote` | Force-promote a tuple. Body: `{cb_slot, offset, size, rows, columns, base_type: "float"\|"int"\|"uint"\|"bool"\|"double", label: "g_View"}`. |
| POST | `/api/v1/constants/demote` | Remove from the promoted set. Body: `{name: "g_View"}`. |

---

## Activity controller

High-level discovery state machine + cache status.

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/activity` | Current activity level, ms in current level, transition counters, unknown-hash window stats. |
| POST | `/api/v1/activity/retrain` | Explicit demote to Discovering — resets the quiet-window counters so promotion has to be re-earned. |
| GET | `/api/v1/activity/cache` | Discovery cache status: hit at startup, on-disk metadata, replayed counts, last save. |

---

## Jobs

The job framework — unified surface over pipeline stages (hashing,
DXBC-parsing, signature-matching) and one-shot ops (persist-dump,
re-resolve, fidelity-test, bundle-export, reload-effects).

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/jobs` | All registered jobs + the resolution-controller snapshot (mode, hit rate, pending counts). One call gives the full pipeline state. |
| POST | `/api/v1/jobs/{id}/start` | `202` on accept, `404` if id unknown, `409` if not actionable (response includes `gate_reason`). |
| POST | `/api/v1/jobs/{id}/stop` | Stop a continuous job. No-op for one-shot ops. |

---

## Resolution controller

Mode override for the layered-resolution state machine.

| Method | Path | Description |
|---|---|---|
| POST | `/api/v1/resolution/force-mode` | Body: `{mode: "layer1_only"\|"settling"\|"discovering"\|"settled"\|null}`. Null (or empty body) clears the override and returns to auto policy. |

---

## Diagnostics

Cross-subsystem visibility. None of these affect runtime behavior
unless explicitly mutating (`/reset`, `/enable`, etc.).

### Performance + health

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/diagnostics/event-metrics` | Per-handler cycle accounting (calls, total_ns, mean_ns). Diff between `enabled=true/false` samples to isolate per-handler work cost. |
| POST | `/api/v1/diagnostics/event-metrics/reset` | Zero all counters. |
| GET | `/api/v1/diagnostics/rendering-steady` | Sliding-window watchdog: steady flag, consecutive steady frames, last pause reason, surge counters. UI Bypass gates on `steady`. |
| GET | `/api/v1/diagnostics/boot-phase` | Current boot phase + per-module requirement readiness. Explains why a module is currently waiting. |
| GET | `/api/v1/diagnostics/module-health` | Per-module status (`healthy` / `degraded` / `disabled`), failure counts, auto-disable flag, last error. |
| POST | `/api/v1/diagnostics/module-health/{id}/reenable` | Re-arm a module after auto-disable. |
| POST | `/api/v1/diagnostics/module-health/{id}/disable` | Force-disable a module (the boundary still wraps it but it short-circuits). |
| GET | `/api/v1/diagnostics/descriptor-tracker` | Device-global descriptor heap stats: tracked tables/slots, update/copy counts. Confirms the MOTIONVECTORS extraction prerequisite. |

### RT / SRV census (opt-in unknown-buffer discovery)

Disabled by default (writes to per-frame bind paths). Enable when
hunting for unmapped buffers.

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/diagnostics/rt-census` | Per-RT bind statistics: resource id (hashed), format, dimensions, total binds, binds-by-MRT-slot. Useful for spotting candidate buffers ("this RGBA8 1920x1080 resource is bound to slot 2 47K times" → albedo candidate). |
| POST | `/api/v1/diagnostics/rt-census/enable` | Body: `{enabled: bool}`. |
| POST | `/api/v1/diagnostics/rt-census/reset` | Clear records. |
| GET | `/api/v1/diagnostics/srv-census` | Mirror of rt-census for SRV bindings — also broken down by group and shader stage. |
| POST | `/api/v1/diagnostics/srv-census/enable` | Body: `{enabled: bool}`. |
| POST | `/api/v1/diagnostics/srv-census/reset` | Clear records. |

### Binding-failure forensics

When extraction can't find the expected buffer, these endpoints surface
"what was actually bound" so you can retune the configuration.

| Method | Path | Description |
|---|---|---|
| GET | `/api/v1/diagnostics/mv-bindings` | Up to 5 one-shot snapshots of "what was bound at compute stage when MOTIONVECTORS dispatch fired but found no SRV at the configured slot." Use to find the actual `(root_param, slot)` FFXIV uses. |
| POST | `/api/v1/diagnostics/mv-bindings/reset` | Re-arm the capture. |
| GET | `/api/v1/diagnostics/draw-bindings` | Per-group MRT inventory captured during the first N matched draws of each pixel-shader group. Use to identify the canonical MRT slot of each engine buffer (NORMALS/MATERIAL/DECALS/DECALS_WATER) and retune hints if discovery promoted a stale slot. |
| POST | `/api/v1/diagnostics/draw-bindings/reset` | Re-arm the capture. |

---

## Bundle dump

| Method | Path | Description |
|---|---|---|
| POST | `/api/v1/dump/state` | Write a timestamped state dump (info, frame stats, hashes, recent misses, events, logs, settings, addon-state snapshot) to a JSON file in the addon directory. Returns the path. Heavyweight — call on demand, not periodically. |

---

## Worked examples

### "What's the addon currently doing?"

```bash
curl http://127.0.0.1:48756/api/v1/status
curl http://127.0.0.1:48756/api/v1/activity
curl http://127.0.0.1:48756/api/v1/jobs
```

### "Did the addon survive the latest game patch?"

```bash
# Fidelity test — does the signature library alone recover all
# known-group hashes?
curl -X POST 'http://127.0.0.1:48756/api/v1/signatures/re-resolve?dry_run=true&bypass_static=true' | jq '.fidelity_score'
```

### "Add a new signature for a shader I observed"

```bash
# 1. Find the shader you want to characterize
curl 'http://127.0.0.1:48756/api/v1/shaders?group=None&sort=bind_count&dir=desc&limit=5'

# 2. Submit a candidate signature and see what it would match
curl -X POST http://127.0.0.1:48756/api/v1/signatures/preview \
    -d '{"name":"Test","group":"Normals","shader_type":"pixel",...}'

# 3. If you're happy, persist it
curl -X POST http://127.0.0.1:48756/api/v1/signatures \
    -d '{"name":"Test","group":"Normals","shader_type":"pixel",...}'

# 4. Apply to the captured profile table
curl -X POST 'http://127.0.0.1:48756/api/v1/signatures/re-resolve'
```

### "Teach Shadingway which constant corresponds to mat_Proj"

```bash
# See what the matcher thinks the candidates are
curl http://127.0.0.1:48756/api/v1/extraction/aliases/mat_Proj/shape-candidates

# Confirm one as ground truth
curl -X POST http://127.0.0.1:48756/api/v1/extraction/aliases/mat_Proj/teach \
    -d '{"canonical_name":"g_PS_ProjectionMatrix"}'

# Inspect the captured fingerprint
curl http://127.0.0.1:48756/api/v1/extraction/aliases/mat_Proj/shape
```

### "Configure a probe to capture some unmapped RT for inspection"

```bash
# See what looks like albedo
curl http://127.0.0.1:48756/api/v1/extraction/probe/candidates

# Point a probe at MRT slot 2 of the DecalNormals draws
curl -X POST http://127.0.0.1:48756/api/v1/extraction/probe \
    -d '{"semantic_name":"ALBEDO_PROBE","source_group":"DecalNormals","path":"pixel_rtv","rt_index":2,"capture_mode":"last"}'

# Inspect via the ReShade probe shader (docs/probes/albedo_hunt.fx)
# When you're done:
curl -X DELETE http://127.0.0.1:48756/api/v1/extraction/probe
```

### "I want to measure Shadingway's FPS overhead"

```bash
# Capture per-handler costs
curl -X POST http://127.0.0.1:48756/api/v1/diagnostics/event-metrics/reset
# ... play for 60 seconds ...
curl http://127.0.0.1:48756/api/v1/diagnostics/event-metrics | jq '.categories'

# OR: A/B with the master switch
curl -X POST http://127.0.0.1:48756/api/v1/control/enabled -d '{"enabled":false}'
# ... observe in-game FPS counter ...
curl -X POST http://127.0.0.1:48756/api/v1/control/enabled -d '{"enabled":true}'
```

---

## Stability notes

- The API is versioned via the `/api/v1/` prefix. Breaking changes
  bump the major version; field additions are non-breaking.
- The `instrumentation.*` subtree of settings is the only on-disk
  configuration that can't be mutated via this API — it would race
  with the live request handler. Edit
  `shadingway-settings.json` and restart.
- Endpoints marked as opt-in (`rt-census`, `srv-census`) write to the
  per-frame bind paths and have measurable cost. Disable when not in
  use.
- The shape-fingerprint endpoints (v0.21) are the leading edge of the
  unified-training work — see [ADR 0001](adr/0001-progressive-training-lifecycle.md)
  for the direction. Field shapes are stable but additional metadata
  will appear in `/aliases` responses as the trained-set schema lands
  in v0.22+.

## See also

- [STATE.md](STATE.md) — addon architecture and threading model
- [DISCOVERY.md](DISCOVERY.md) — how shader recognition works (the
  underlying mechanism most endpoints expose)
- [PHILOSOPHY.md](PHILOSOPHY.md) — the design principle the layered
  resolution + shape fingerprints are organized around
- [ADR 0001](adr/0001-progressive-training-lifecycle.md) — where the
  API surface is heading in v0.22+
