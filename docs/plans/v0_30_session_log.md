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
