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
