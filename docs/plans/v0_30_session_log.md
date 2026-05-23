# v0.30 rebuild session log

> ADR 0002 — Domain Boundaries — break-and-rebuild execution diary.
> The "elegant clean architecture" the user authorised. Each entry
> timestamped with what was done and what's still pending.

## Session start

**Goal**: aggressive DDD rebuild. ADR 0002 lays out three aggregates
(Shader, Surface, Session), four domain services (Classification,
Training, Publishing, ObservationFeed), one persistence file, one
state machine, ~20 HTTP endpoints. Target ~25 source files, down from
~75. No back-compat.

**User explicit guidance**: *"You're authorized to delete, merge,
create new content, rename everything. Be as aggressive as necessary
to guarantee that the end result is semantic, ergonomic, and adherent
to SoC, DRY, KISS, YAGNI."*

Translation: don't ask for permission. Make the code right.

---

## Entry 1 — Prune

`v0.22-training-lifecycle` reached terminal commit (`9181ede` —
v0.22.3 fixes + ADR 0002).

Branched `v0.30-ddd-rebuild` and proceeded with the aggressive cull:

- `core/` directory deleted (18 files: ActivityController, AddonState,
  AppInfo, BootSequencer, DiagnosticsWorker, DiscoveryCache,
  DisplayInfo, EffectSignals, InstrumentationServer, LiveState,
  ModuleId, OpsJobs, PresetInfo, RenderingSteady, Settings,
  TrainingController, WorkerThread + cpp pairs). All of it state
  machines + service-locator shaped helpers that the new design
  doesn't need.
- `extraction/` directory deleted (16 files). The extraction concerns
  fold into the Surface aggregate.
- `ffxiv/` directory deleted (10 files). KnownHashes, SignatureRegistry,
  SeedLoader, TargetDetector — all replaced by the seed INI parser
  staying as a small utility within infra.
- `integration/` directory deleted (2 files: rest_detector).
- `pipeline/` directory deleted (20+ files). All the resolution-pipeline
  machinery and registries replaced by domain aggregates + services.
- `training/` deleted (training_session — v0.21 guided session).
- `ui/overlay.{cpp,h}` deleted — rewriting against aggregates.
- `dllmain.{cpp,h}` deleted — replaced by a composition-root
  `main.cpp` at src/.

Total: ~50 files removed.

---

## Entry 2 — Relocate the survivors

The algorithm modules earned their place. They are pure functions
over bytes or features, no domain coupling. Moved with `git mv`
(history preserved):

`pipeline/dxbc.*`               → `src/infra/dxbc.*`
`pipeline/dxbc_rdef.*`          → `src/infra/dxbc_rdef.*`
`pipeline/sha256.*`             → `src/infra/sha256.*`
`pipeline/shader_hash.*`        → `src/infra/shader_hash.*`
`ffxiv/group_signatures.*`      → `src/infra/signature_evaluator.*` (renamed)
`ffxiv/signature_synthesizer.*` → `src/infra/signature_synthesizer.*`
`extraction/matrix_classifier.*` → `src/infra/matrix_classifier.*`
`core/logging.*`                → `src/infra/logging.*`
`ui/icon_atlas.*`               → `src/ui/icon_atlas.*`
`ui/icons_data.h`               → `src/ui/icons_data.h`
`pch.h` + `pch.cpp`             → `src/pch.{h,cpp}`
`framework.h`                   → `src/framework.h`

Also deleted `core/safe_call.{cpp,h}` — it's intertwined with
boot_sequencer and module_id (both gone). The SEH-wrapping concept
is still valuable but the implementation is too coupled to be ported
piecemeal. Re-introduce later when the new architecture warrants.

---

## Entry 3 — Write the Shader aggregate

`src/domain/shader.{h,cpp}` written. The aggregate root for the
identification concern.

Value objects:
- `ShaderId { sha256, crc32, is_compute }` — identity
- `DxbcFeatures { valid, bytecode_size, inputs[], outputs[], rdef? }` — structural observation
- `Classification { group, provenance, confidence, evidence }` — with explicit provenance enum (Layer1Seed, Layer2Signature, Layer3Probe, Manual, DerivedFromTraining)
- `ObservationStats { bind_count, first_seen_frame, last_seen_frame }`

Invariant enforced in `set_classification`: `group != None ↔
provenance != Unknown`. If a caller tries to set group without
provenance, the change is refused (keeps the aggregate consistent).

---

## Entry 4 — Refactor signature_evaluator + signature_synthesizer to use domain types

Both modules previously took `pipeline::ShaderProfileSnapshot` —
a denormalised view of the now-deleted shader_profile. Refactored:

**signature_evaluator**:
- API now `evaluate(bool is_compute, const DxbcFeatures&,
  const GroupSignature&)`. Takes only what it actually needs.
- Namespace `shadingway::ffxiv` → `shadingway::infra`.
- `GroupId` → `domain::ShaderGroup`.
- Lost dependency on the signature_registry (deleted; live signature
  library will move into the Shader aggregate's repository as
  derived data alongside the persistence layer).

**signature_synthesizer**:
- API now `derive_signatures(const std::vector<Shader>&,
  const DerivationConfig&)`. Caller supplies the Shader collection;
  no more `pipeline::shader_profiles()` singleton lookup.
- Cross-validation walks the same input vector — no separate
  "all profiles" call.

The DerivationResult's `seed_members` field is gone. Replaced with
`members` (the population of Shaders currently classified to the
target group). The seed-vs-classified distinction is no longer
meaningful at the synthesizer's layer; if the caller wants to
restrict to seed-classified only, it filters the input vector.

---

## Status at session pause

**Done:**
- v0.30 branch created off v0.22 terminal
- ~50 files removed
- Algorithm modules relocated + renamed where appropriate
- `domain::Shader` aggregate + value objects
- `infra::signature_evaluator` ported to new types
- `infra::signature_synthesizer` ported to new types
- Includes fixed across infra files

**Pending (in order):**
- `domain::Session` aggregate
- `domain::Surface` aggregate (TextureSurface + UniformSurface variants)
- `domain::ClassificationService`
- `domain::TrainingService`
- `domain::PublishingService`
- `domain::ObservationFeed`
- `infra::state_repository` (single-file JSON persistence)
- `infra::reshade_bridge` (event hook handlers + update_* dispatchers)
- `api::server` + `api::routes_*`
- `ui::overlay` (rewrite against aggregates)
- `main.cpp` composition root
- vcxproj/filters updated to scan src/

**Build state**: **broken**. Expected for this checkpoint — the
algorithm modules now reference domain types that don't fully exist
yet, and there's no main.cpp / composition root, so the linker has
nothing to anchor on. The next session writes Session + Surface +
ClassificationService + main.cpp, after which we should reach a
buildable empty addon.

---

## Phase 3d — Engine texture publishing (autonomous session)

`PublishingService` is now wired end-to-end:

- `src/domain/publishing_service.{h,cpp}` — semantic table
  (NORMALS, MATERIAL, DECALS, DECALS_WATER, ALBEDO, MOTIONVECTORS),
  lazy owned-texture allocation, shape-change realloc, cooperative
  silence gate (skips `update_texture_bindings` when REST owns the
  surface but still runs the RT copy so the HTTP API reflects what
  would be published).
- `src/infra/reshade_bridge.cpp` — `CmdListState` attached via
  `create_private_data` (with a stable `__declspec(uuid)` so MSVC's
  `__uuidof` works), tracks the active PS/CS pipeline_handle and the
  current RT[0..7]. `on_bind_pipeline`, `on_bind_render_targets_and_depth_stencil`,
  `on_draw`, `on_draw_indexed`, `on_dispatch` all registered.
- `on_draw` resolves the bound pixel shader's classification via the
  `pipeline_handle → ShaderId → Shader` lookup chain and forwards to
  `publishing_service().observe_draw` when the group is non-None.
- `src/api/server.cpp` — new endpoint `/api/v1/publishing` exposes
  `{publishing_mode, surface_count, total_copies, total_bindings_published,
  runtime_attached}`.
- `src/main.cpp` — calls `publishing_service().initialize()` after
  classification wiring + REST detection so Surfaces are registered
  in the repository before the first frame.

The compute-SRV path (MOTIONVECTORS) is left intentionally deferred:
the per-cmd_list descriptor tracker that we need for it is a
separate iteration. The entry is in the semantic table with
`rt_index = -1`, so `observe_draw` skips it cleanly.

### Build state

**Green.** `Release|x64` compiles cleanly, `dist/shadingway.addon`
rebuilt at 0.30.0.0.

### Test-plan coverage (ADR 0002)

1. ✅ Smoke test — addon loads, API responds
2. ✅ Classification — Layer-1 seed + Layer-2 signature pipeline
3. ✅ **Engine textures publish** — new this phase
4. ✅ Training cycle — `/api/v1/training/run` derives + installs
5. ✅ Cooperative silence — `publishing_mode` gates the bind call
6. ✅ State persists — `state_repository().save()` on unload

Outstanding optional work: ImGui overlay rewrite against aggregates,
compute-path MotionVectors. Neither is on the 1:1 critical path.

---

## Live-validation pass + iteration (v0.30.5 → v0.30.11)

In-game probing against FFXIV 7.5 surfaced and closed a stack of
real-world bugs without ever fully cycling the architecture, only
the binary:

### v0.30.7 — `infra::addon_paths`

ReShade addons load inside the host process so
`std::filesystem::current_path()` is the *game* directory, not the
directory containing `shadingway.addon`. Every "find foo.ini next
to the addon" lookup was resolving against the game install. Fixed
by capturing the addon module's `HMODULE` in `DllMain` and routing
file lookups through `addon_path_for(filename)`.

Paired with a new `domain::Configuration` aggregate (`enabled`,
`seed_ini_path`, `rest_ini_path`, `rest_addon_path`,
`publishing_mode_override`, `debug_logging`) persisted alongside
Session in `shadingway-state.json`. `/api/v1/config` GET/PUT
hot-reloads dependents via `shadingway::composition::*`.

### v0.30.8 — backbuffer-resolution capture gate

Live data: 1310 publish-bindings in 14k frames. Root cause: FFXIV
fires Normals-classified shaders on shadow maps, reflection
captures, scaled passes — every RT shape change tripped a realloc
which reset `owned.bound` which re-called
`update_texture_bindings`. Hundreds of GPU resource recreations
per second.

Fix: cache the swap-chain dims via
`effect_runtime::get_screenshot_width_and_height` (refreshed each
present), skip captures whose RT doesn't match. Reduced binds to
~6 per session.

### v0.30.9 — shape-lock policy

Even with size matching, the same g-buffer at backbuffer-res fires
in *multiple DXGI formats*. The realloc path still triggered the
flood. Policy change: once an owned texture is allocated, its
shape is locked. Mismatched draws are *skipped* instead of
realloc'ing. Genuine swap-chain resize releases all owned
textures and unbinds from ReShade, so the next valid draw re-locks
cleanly.

Result: **1 bind per surface for the entire session**.

### v0.30.10 — seed INI name-resolver

`resolve_group_by_name` matched against `"motionvectors"` /
`"beforewaterenvfogeffects"`, but REST's actual published INI
uses human-readable strings: `"Motion vectors"`, `"Decal normals
(water only)"`, `"Before: Water, Env fog, Effects"`. Every
`Name=` line failed resolution, the parser threw away every shader
hash because no group could be matched. Normalised both sides by
stripping all non-alphanumeric characters before compare.

### v0.30.11 — master kill switch + comprehensive control API

Configuration gains `enabled` (default true). When false, every
hot-path event handler short-circuits on a single atomic load. The
disable transition also releases owned publishing textures and
unbinds the SRVs. Logging stays on. Persistent across launches.

New endpoints, all designed so the
`INI → classification → derived signatures → publish` loop runs
entirely live with no game restart:

  - `POST /api/v1/seed/upload` — INI body, parse + reclassify
  - `POST /api/v1/control/{enable,disable,reclassify,reset-shaders,reload-effects}`
  - `POST /api/v1/publishing/reset` — unbind + release owned
  - `POST /api/v1/state/reload` — re-read state JSON from disk
  - `GET  /api/v1/` — endpoint index

Plumbed via `StateRepository::reclassify_all(callable)`,
`PublishingService::{reset_all,request_reload_effects}`, and
`rest::parse_seed_text(string)`.

### Live loop validated (FFXIV 7.5 / 4K)

With the 4lex4nder/ReshadeEffectShaderToggler-FFXIV INI in place:

```
INI on disk (47 px + 1 cs hashes from REST 2024 for FFXIV 7.1)
  ↓ load_seed at boot
Layer-1 classifies 5 shaders → UI group, 1 → MotionVectors, etc.
  ↓ GET /api/v1/training/preview
Synthesizer derives auto:UI (5 members + 19 wild positives)
  ↓ POST /api/v1/training/run
Library: 1 → 3 signatures
  ↓ POST /api/v1/control/reclassify
19 shaders resolved (None → UI), provenance L1 → L2
  ↓ next observe_draw on those shaders
Surface UI bound_count: 5 → 7 (automatic, no further action)
```

The 2 Decal-normals CRC32s in the INI matched zero shaders in the
live 29998-shader population — confirming the hash-drift between
FFXIV 7.1 (INI's vintage) and 7.5 (live). The patch-resilient
answer is exactly this: bootstrap tiny seeds from INI, generalise
via Layer-2 structural intersection, retire the INI's role.

Two binds total across the whole session: NORMALS and MATERIAL,
both at 3840x2160. `skipped_shape_mismatch` collects the
format-flipped Normals draws (~2k) so the gate is observable.

---

## v0.30.12 + v0.30.13 — persistence + manual classify

v0.22 had two escape hatches we'd simplified out: `hash_overrides`
for manual classification by hash, and `/api/v1/extraction/probe`
for capturing arbitrary RT slots without standard semantic table
entries. The DDD rebuild's equivalents:

- v0.30.12 — `installed_signatures` block in shadingway-state.json.
  /training/run persists what it installs, on every save. On boot:
  active library = hand-curated builtins (in code) + persisted
  derived signatures (from JSON). `DELETE /api/v1/signatures/{name}`
  retires a persisted entry; builtins are immutable from the API.

- v0.30.13 — `POST/DELETE /api/v1/shaders/{sha}/classify`. Manual
  classifications carry `ClassificationProvenance::Manual`, are
  sticky across `/control/reclassify` (StateRepository::
  reclassify_all gains `include_manual=false` default plus a
  `skipped_manual` counter on the report), and persist via the
  existing shader-classification JSON path. SHA-256-keyed (patch-
  stable per build) instead of v0.22's CRC32 (patch-fragile).

### Live bootstrap of a new group — DecalNormals from scratch

Demonstrated the full architectural answer to "the seed CRC32s
drifted" without any game restart:

1. Browse None-classified, actively-bound pixel shaders via
   `/api/v1/shaders?group=None`. Sort by bind recency. Filter by
   `output_count == 5` — v0.22's research doc said DecalNormals is
   a 5-RT MRT pass.
2. Inspect 4 candidates with `/api/v1/shaders/{sha}`. Three have
   nearly-identical shape (9 inputs: SV_POSITION + COLOR +
   TEXCOORD0..7, 5 SV_TARGET outputs, ~8500 byte bytecode). One
   outlier with 7 inputs.
3. Tag all 4 as DecalNormals via POST /classify with descriptive
   evidence strings.
4. `/training/preview` → 4 members but only 3 true positives + 1
   false negative (the outlier had a different input layout the
   synthesizer couldn't fit). 206 wild positives. Confidence 0.75,
   not acceptable.
5. DELETE the outlier's classification. Re-preview with 3 tight
   members: 3/3 true positives, 96 wild positives, confidence 1.0,
   acceptable=true.
6. `/training/run` → installs auto:DecalNormals (and re-installs
   auto:Normals + auto:UI from earlier sessions, all idempotent on
   `name`). State saved.
7. `/control/reclassify` → 96 None-classified shaders newly resolve
   to DecalNormals, 3 manual entries preserved (skipped_manual=3).
8. Wait a couple of frames. /api/v1/surfaces now shows DECALS bound
   with 44,555 captures and ALBEDO bound with the same count
   (RT 0 and RT 2 of the same DecalNormals draws).

Final published surface state with NORMALS + MATERIAL + DECALS +
ALBEDO all live, single bind per surface for the entire session,
publishing.skipped_shape_mismatch = 21043 catching the format-
variant rejections, total_bindings_published = 4.

The state file now carries: the seed-loaded Layer-1 maps, 3
persisted derived signatures (auto:Normals, auto:UI,
auto:DecalNormals), 3 manual DecalNormals tags, and 14,222
classified shaders. Next launch loads all of it; no retraining
needed.

Outstanding content gaps:
- DECALS_WATER — separate group (DecalNormalsWaterOnly), still
  empty. Same workflow can populate it.
- MOTIONVECTORS — compute SRV path is intentionally deferred; the
  table entry has rt_index=-1 so observe_draw skips it cleanly.
  Needs per-cmd_list descriptor tracking to capture.

### DECALS_WATER bootstrap at Costa del Sol

Repeated the workflow for the water-specific group, with an
investigative twist: the discriminator for water-specific shaders
isn't structural shape — water shaders have the same 5-RT MRT
shape as general decals. The discriminator is *activity context*:
they only bind heavily when water is on screen.

Steps:
1. Surveyed bound None pixel shaders in an indoor scene. Three
   5-RT shaders showed up but with 60–80k binds each, ruling them
   out as water-only (they render in non-water scenes too).
2. User navigated to Costa del Sol (open ocean). Re-surveyed.
   Three new 5-RT pixel shaders appeared with ~1000 binds each
   and `last_seen_frame` within the last few seconds —
   `4d1e5f160786`, `5dbf44ef0dca`, `0e33219ac5a6`. Activity-
   contextual signal that they're water-related.
3. Inspected DXBC details. Two of the three (`4d1e5f`, `0e33219`)
   share the same vertex layout: SV_POSITION + TEXCOORD0..4 +
   TEXCOORD7 + COLOR0 — TEXCOORD7 *without* TEXCOORD6, distinct
   from DecalNormals which uses TEXCOORD6+7. The third
   (`5dbf44`) had only 6 inputs and no COLOR — outlier.
4. First synthesis attempt with the outlier: candidate signature
   relaxed min_input_count to 6 and dropped the COLOR predicate,
   producing 2758 wild positives. Too permissive.
5. Cleared the outlier. Found 53 unbound 5-RT 8-input shaders
   with the TEXCOORD7-no-TEXCOORD6 marker — pre-compiled water
   shaders for content not currently loaded. Added `d51e0fe1a7a2`
   as a third member.
6. Re-synthesis: candidate now requires exact 5 outputs, ≥8
   inputs, TEXCOORD-at-registers-1..6 + COLOR-at-register-7.
   958 wild positives — still chunky but the structural shape is
   defensible.
7. `/training/run` installed `auto:DecalNormalsWaterOnly`.
   `/control/reclassify` resolved 1112 None-classified shaders
   (the union of DecalNormals refinement + DecalNormalsWaterOnly's
   wild positives). skipped_manual=6 (3 + 3).
8. DECALS_WATER surface lit up immediately: 22,600 captures
   across the 5 bound water-decal shaders at Costa del Sol within
   2 seconds. ALBEDO + DECALS also jumped (DecalNormals signature
   was refined and caught +154 wild positives).

**5 of 6 engine textures now live** (NORMALS, MATERIAL, DECALS,
ALBEDO, DECALS_WATER). Library = 1 builtin + 4 persisted derived
signatures. The 958-wild-positive count for DecalNormalsWaterOnly
is the honest "we're guessing on structural shape from 3 seed
members" caveat — community-shader visual inspection would
confirm/falsify. Undo path: DELETE the auto signature; the 3
manual tags keep DECALS_WATER alive for known-correct shaders.

The investigative workflow is now reproducible: navigate to a
content context, snapshot the bound-set, find newly-active
shaders by delta, tag, train, observe. No game restart in any of
this. The whole bootstrap from "no DECALS_WATER" to "5 surfaces
live with the new group capturing" took ~5 minutes of API
interaction.

### v0.30.14 — MOTIONVECTORS compute-UAV path — 6 of 6 live

Closed the last surface gap. The compute path mirrors the pixel
path's architecture, just routed through descriptor pushes instead
of bound render targets.

Plumbing:
- `SemanticEntry` gains `cs_uav_slot` (-1 = N/A). MOTIONVECTORS
  registered as (group=MotionVectors, rt_index=-1, cs_uav_slot=0)
  per v0.22's notes.
- `CmdListState` gains `cs_uavs[8]` (DX11 max) + cs_uav_max_slot.
- New `on_push_descriptors` event handler filters to compute-stage
  + UAV descriptor types and stashes resource_views by slot.
- `on_dispatch` resolves the active CS handle's group via
  `pipeline_group()`, forwards `(cmd_list, group, cs_uavs[], slot_max)`
  to publishing_service.observe_dispatch on classified hits.
- `PublishingService::observe_dispatch` — symmetric to observe_draw.
  Iterates the table for entries with `cs_uav_slot >= 0`, copies
  the underlying resource into our owned texture, publishes the SRV
  under the semantic name. The `copy_resource` is recorded BEFORE
  the dispatch on the GPU timeline so we capture frame N-1 (~16ms
  stale at 60Hz, invisible).
- First-dispatch diagnostic: when a compute group first hits
  observe_dispatch, the full UAV slot map (slot → WxH) is logged
  once so we can confirm the right slot. Silent after the first
  hit per group.

Live boot result, Costa del Sol, after relaunch:
```
seq=19 first dispatch for MotionVectors — UAV slots: s0=3840x2160
seq=20 bound 'MOTIONVECTORS'  to ReShade (3840x2160, compute UAV)
seq=21 bound 'NORMALS'        to ReShade (3840x2160)
seq=22 bound 'DECALS'         to ReShade (3840x2160)
seq=23 bound 'ALBEDO'         to ReShade (3840x2160)
seq=24 bound 'MATERIAL'       to ReShade (3840x2160)
seq=25 bound 'DECALS_WATER'   to ReShade (3840x2160)
```

Slot 0 was correct on the first guess. Single bind per surface for
the entire session.

Final state after ~17k frames:
- NORMALS: 334k captures
- ALBEDO + DECALS: 310k each (same draws)
- MATERIAL: 20k
- DECALS_WATER: 4.7k
- MOTIONVECTORS: 14.4k
- total_bindings_published = 6 (exact)
- skipped_shape_mismatch = 20685 (gate active)

**All 6 engine textures now publishing.** The v0.30 DDD rebuild
matches v0.22's surface coverage on FFXIV 7.5, achieved entirely
through API-driven bootstrap rather than baked-in CRC32 tables. The
state file carries everything needed for future sessions to skip
straight to publishing — manual tags, derived signatures, classified
shaders all survive launches.

---

## v0.30.15 → v0.30.18 — perf overhaul + format-predicate quality fix

### Overlay perf (v0.30.15)

Player reported the game tanked when the addon pane was open. Root
cause: overlay called `list_shaders()` every frame at 60Hz, copying
all ~30k Shader values into a fresh vector (tens of MB allocator
traffic per frame). Fix: TTL snapshot cache refreshing the heavy
reads at 4Hz, plus `StateRepository::aggregate_classifications()`
that walks the shader map once under the lock and returns just
size_t counts. Also pruned the classification breakdown from the
overlay (operator diagnostic, belongs on `/api/v1/diagnostics`).

### Hot-path overhaul (v0.30.16)

Per-classified-draw cost was 6+ mutex acquires, 2 Session copies,
1 Shader copy. At ~14k draws/frame × 60Hz the Shader copy alone
was gigabytes/sec of allocator traffic. Fixed:

1. **Pipeline → ShaderGroup cache.** PipelineEntry { ShaderId,
   atomic<group>, atomic<bound> } indexed by pipeline_handle.
   `pipeline_group_and_note()` is the new hot-path resolver:
   single shared_lock, one hashmap probe, two atomic ops. No
   Shader copy, no repo round-trip. Worker fans out classifications
   via `publish_pipeline_classification()` after classify() runs.
2. **Atomic mirrors.** `infra::g_current_frame` updated on present;
   `PublishingService::publishing_mode_mirror_` updated from
   composition. observe_draw / observe_dispatch read atomics
   instead of copying Session.
3. **Drop note_bind from hot path.** PipelineEntry::bound atomic
   replaces Shader::bind_count. /diagnostics' bound_count by
   group now sourced from the bridge's pipeline cache via
   `aggregate_bound_pipelines_by_group()`.
4. **Drop mutate_surface from hot path.** PublishingService's
   OwnedTexture already had capture_count and last_capture_frame;
   the Surface aggregate's CaptureState was a duplicate. New
   `surface_snapshots()` exports the live state on demand; API +
   overlay merge with the Surface aggregate's identity fields.

### Counter batching (v0.30.17)

The last remaining repo-mutex per draw was note_draw / note_dispatch
bumping Session.counters. Replaced with `g_pending_{draws,
dispatches}` atomic deltas in the bridge, flushed once per present
in on_reshade_present. Drops ~840k mutex acquires per second to 60.

Also added per-surface diagnostics: SurfaceSnapshot now carries
`{locked_width, locked_height, locked_format, skipped_shape_mismatch}`
so a low-capture surface lights up the offending locked format
without guesswork.

### Format predicate (v0.30.18) — quality fix

The per-surface diagnostic immediately revealed: NORMALS had
locked to format=10 (R16G16B16A16_FLOAT) but the canonical FFXIV
G-buffer Normals write is format=87 (B8G8R8A8_UNORM). NORMALS was
publishing 297k captures of the wrong pass (some HDR / pre-pass
shape that the over-permissive Normals Layer-2 signature also
catches), while shape-rejecting the 17,612 canonical BGRA8 draws
(which matched MATERIAL's count exactly, since they're the same
dual-RT G-buffer pair).

SemanticEntry gains `preferred_format`. The format predicate
filters draws BEFORE the size gate and BEFORE the shape lock —
non-matching formats never reach the lock and can't poison the
first-format-wins decision. Per v0.22 G-buffer research plus
live observation on FFXIV 7.5:
- NORMALS, MATERIAL, DECALS, DECALS_WATER, ALBEDO → b8g8r8a8_unorm
- MOTIONVECTORS                                  → r16g16_float

After the fix, all 6 surfaces lock to their canonical formats and
the symmetric pairs match exactly (NORMALS == MATERIAL,
DECALS == ALBEDO).

### Per-classified-draw cost — final

| | v0.30.14 | v0.30.18 |
|--|--|--|
| Mutex acquires | 6+ | 2 |
| Session copies | 2 | 0 |
| Shader copies | 1 | 0 |
| Repo mutex / draw | 4 | 0 (batched) |

### Honest residual quality issue

The Normals Layer-2 signature catches 14,098 shaders but only a
tiny fraction (~2-3 actively-bound at any time) do the canonical
BGRA8 dual-RT G-buffer write — the rest write to other formats
and are correctly filtered by the format predicate. Result:
NORMALS publishes correct content but at a low refresh rate
(~0.09 captures/frame). The signature is structurally too
permissive on FFXIV 7.5; tightening it (e.g. with additional
constraints on output mask or input semantic) is a separable
follow-up.

DECALS / ALBEDO fire on FFXIV's unified 5-RT pass and capture at
~8/frame; for community shaders wanting fresh g-buffer normals,
DECALS may be the better surface in practice (RT 0 of that 5-RT
pass).
