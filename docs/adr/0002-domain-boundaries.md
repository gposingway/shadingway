# ADR 0002 — Domain boundaries (DDD rebuild)

> Status: **Accepted** (2026-05-23). Authorises a clean break-and-rebuild
> of the codebase against a domain-driven design. Supersedes the
> incremental refactor implied by ADR 0001's Phase 3/4. No back-compat
> with the v0.22 HTTP API or persistence files — the work is unreleased
> and the only consumer is internal tooling.

## Why this exists

Two days of v0.22 work and one good in-game test surfaced an
uncomfortable truth: the project has been growing by *accretion*, not
by *design*. Every new capability got a new module, a new registry, a
new state machine, a new persistence file. The result reads like a
microservices architecture compressed into one DLL — all the
coordination overhead, none of the deployment benefits.

The inventory of the bloat is concrete:

- **Six state machines** for what is essentially one question
  ("discovering or steady?"):
  ActivityController, ResolutionController, BootSequencer,
  RenderingSteady, TrainingSession (v0.21), TrainingController (v0.22).
- **Seven persistence files** for one domain:
  `shadingway-cache.json`, `-signatures.json`, `-rest-aliases.json`,
  `-trained.json` (new), `-settings.json`, `-seed-hashes.ini` (planned),
  `shadingway.addon-state.json`.
- **Nine modules** manipulating one conceptual aggregate (the Shader):
  `shader_profile`, `shader_persister`, `shader_manager` (×2 — pixel
  and compute), `hash_overrides`, `known_hashes`, `seed_loader`,
  `signature_registry`, `signature_synthesizer`, `training_session`
  vs. `training_controller`.
- **93 HTTP endpoints** scattered across 17 categories. Library-API
  scale, not addon-API scale.

The v0.22 work was *correct* (Phase 1 + 2 + the morning bug fixes
demonstrate the philosophy works in production), but the
*architectural shape* is over-engineered for the actual domain. A
DDD-oriented rebuild gives us:

- Aggregates that correspond to domain concepts (not file
  organisation history)
- One state machine instead of six
- One persistence file instead of seven
- Roughly 30 HTTP endpoints organised by aggregate (instead of 93
  scattered ones)
- Maybe 15 source files instead of 40+
- Bugs that are harder to write because cross-module invariants are
  fewer

## Decision

**One bounded context** (FFXIV Shader Observation), **three
aggregates**, **four domain services**, **one persistence file**,
**one state machine**. Salvage the algorithm modules; rebuild
everything else.

### The three aggregates

#### `Shader` (aggregate root)

The unit of identification. Knows what it is, how it was classified,
and how it's been observed.

```
Shader
├── id: ShaderId { sha256, crc32, is_compute }
├── dxbc_features: DxbcFeatures { inputs[], outputs[], bytecode_size, parsed_rdef }
├── classification: Classification { group | None, provenance, confidence, evidence }
├── observation: ObservationStats { bind_count, first_seen_frame, last_seen_frame }
└── bytecode: Bytes (raw DXBC payload; not a VO, just bytes)
```

**Invariants:**
- `dxbc_features.bytecode_size > 0` ↔ bytecode is non-empty
- `classification.group != None` ↔ `classification.provenance != Unknown`
- A Shader can be re-classified, but its identity (SHA-256) is
  immutable

**Provenance** is a sum type: `Layer1Seed | Layer2Signature |
Layer3Probe | Manual | DerivedFromTraining`. Every classification
carries provenance — answers "how did we decide?"

#### `Surface` (aggregate root)

The unit of *publication* to ReShade. Engine textures + uniforms unify
under one concept: data Shadingway makes available to community
shaders.

```
Surface
├── id: SurfaceId { name: string, kind: TextureKind | UniformKind }
├── source: SourceBinding { group: ShaderGroup, slot, kind: RTSlot | SRVSlot | CbVariable }
├── publication: PublicationState { bound: bool, reshade_handle, last_bound_frame }
├── capture: CaptureState { last_capture_frame, copy_count, last_error }
└── learned_shape: optional<ShapeFingerprint>  -- uniforms only
```

**Invariants:**
- `publication.bound == true` ↔ `publication.reshade_handle != 0`
- `learned_shape.samples > 0` ↔ shape is non-trivial
- A Surface's `id` is its lifetime key; renaming creates a new Surface

Texture surfaces and Uniform surfaces share most of this shape. The
small difference (learned_shape only for uniforms) is a variant tag,
not a separate aggregate.

#### `Session` (aggregate root)

The runtime singleton. Holds the global state that doesn't belong to
any single Shader or Surface.

```
Session
├── activity: Activity { Bootstrapping | Discovering | Steady }
├── target: GameTarget { file_version, exe_path, exe_sha }
├── training: TrainingState { lifecycle, achieved_by_aspect, last_trained_at }
├── publishing: PublishingMode { Standalone | Cooperative | Disabled }
└── counters: Counters { presents, draws, dispatches, ... }
```

**Invariants:**
- `activity` transitions: `Bootstrapping → Discovering → Steady`.
  Demotion from Steady requires concrete cause (hit-rate drop or
  version mismatch).
- `publishing == Cooperative` ↔ REST detected at startup OR user
  override.
- `training.lifecycle == Validated` ↔ every armed aspect's
  `achieved >= threshold`.

### The four domain services

Stateless, hold the cross-aggregate logic that doesn't fit cleanly
inside one aggregate.

**`ClassificationService`** — given a Shader's identity + features,
produce a Classification.

```
Classification classify(Shader)
  // Pipeline:
  //   1. Layer 1 — hash table lookup (Seed)
  //   2. Layer 2 — signature evaluator (Signature)
  //   3. Layer 3 — only when explicitly probed (Probe)
  // Does NOT mutate the Shader. Caller commits the result.
```

**`TrainingService`** — derive signatures from observed Shaders;
update Session's TrainingState.

```
TrainingResult train(ShaderRepository, SessionState)
  // Walks Shaders by current classification group.
  // For each group: feature-intersect, cross-validate, emit Signature.
  // Acceptable signatures install via the ClassificationService's
  // signature library.
  // Returns per-aspect achievement; caller updates Session.
```

**`PublishingService`** — bind Surfaces to ReShade.

```
void publish(SurfaceRepository, SessionState, ReShadeBridge)
  // Iterates Surfaces in capture state.
  // Skips entirely if Session.publishing == Cooperative.
  // Calls bridge.update_texture_bindings / update_uniform_value.
```

**`ObservationFeed`** — translate ReShade events into aggregate
operations.

```
void on_pipeline_created(...)    -> ShaderRepository.create(...)
void on_bind_pipeline(...)        -> ShaderRepository.note_bind(...)
void on_draw(...)                 -> SurfaceRepository.capture(...)
void on_present(...)              -> SessionRepository.advance_frame(...)
```

This is where the current event_router collapses to. No more separate
boot sequencer, activity controller, rendering steady, etc.

### Persistence

**One file**: `shadingway-state.json`. Atomic snapshot of every
aggregate, written periodically (idle frames) and on graceful
shutdown.

```json
{
  "schema_version": 1,
  "session":  { ... },
  "shaders":  [ ... ],
  "surfaces": [ ... ]
}
```

No event sourcing — the snapshot is the source of truth. If we need a
diff between runs, we compare snapshots. Schema migrations are
additive (new fields ignored by old code; missing fields default).

The **seed INI** stays a separate file (`shadingway-rest-seed.ini`)
because it's user-droppable (REST INI verbatim format) and human-
edited.

The **trained-set artifact** (the one we may want to ship pre-baked
into the addon) is a subset of `shadingway-state.json` extracted on
demand via the API.

That's two files at runtime: state + seed.

### State machine — one, not six

```
Activity ::= Bootstrapping | Discovering | Steady

Transitions:
  Bootstrapping → Discovering : first present after device ready
  Discovering   → Steady      : hit rate stable for N consecutive frames
  Steady        → Discovering : hit rate drops below threshold OR
                                 version mismatch on a trained-set load
```

Three states. That's it. Boot phases (loader-lock, device-ready,
runtime-ready, etc.) are *event chronology*, not state — they're
edges, not nodes. Per-module health is a *per-module flag*, not
session state.

### HTTP API — organised by aggregate

```
GET    /api/v1/shaders[?group=X&limit=N]
GET    /api/v1/shaders/{id}
POST   /api/v1/shaders/{id}/classify  -- manual override
GET    /api/v1/shaders/{id}/match-details

GET    /api/v1/surfaces[?kind=X]
GET    /api/v1/surfaces/{name}
POST   /api/v1/surfaces/{name}/teach  -- assign shape from observation

GET    /api/v1/session
PATCH  /api/v1/session                -- publishing mode override

GET    /api/v1/training
POST   /api/v1/training/run           -- synchronous training cycle
POST   /api/v1/training/install       -- accept derived signatures
GET    /api/v1/training/{aspect}      -- per-aspect detail

GET    /api/v1/control
POST   /api/v1/control                -- enable / disable / reload-effects

GET    /api/v1/diagnostics            -- module health, frame stats
POST   /api/v1/diagnostics/reset

GET    /api/v1/state                  -- full snapshot for tooling
POST   /api/v1/state/persist          -- force write
```

~20 endpoints. Each one operates on an aggregate or invokes a service.

## What gets preserved literally

Algorithm modules — these are correct and load-bearing:

- `pipeline/dxbc.{h,cpp}` — DXBC parser (pure function over bytes)
- `pipeline/dxbc_rdef.{h,cpp}` — RDEF parser
- `pipeline/sha256.{h,cpp}` — SHA-256 of bytecode
- `pipeline/shader_hash.{h,cpp}` — CRC32 of bytecode
- `ffxiv/group_signatures.{h,cpp}` evaluator + predicate language
  (`GroupSignature`, `OutputPredicate`, `InputPredicate`)
- `ffxiv/signature_synthesizer.{h,cpp}` — feature-intersection
  derivation kernel (yesterday's work)
- `extraction/matrix_classifier.{h,cpp}` — shape fingerprinting
- REST INI parsing — fold into a small `rest_ini.{h,cpp}` utility
- The cpp-httplib server scaffolding
- The ReShade event hook signatures (handlers get rewritten)
- The ImGui overlay rendering primitives (data sources get rewired)
- Lucide icons + the build pipeline
- vcpkg + vcxproj scaffolding (the .vcxproj itself rewrites itself by
  enumerating new file paths)

## What gets deleted

Everything not on the preserve list. Specifically:

- All six state-machine classes (replaced by `Session.Activity`)
- All registry/cache modules (`signature_registry`, `hash_overrides`,
  `rest_alias_registry`, `known_hashes`, `seed_loader` as a class —
  the data folds into a Shader repository)
- Both training abstractions (`training_session`,
  `training_controller`) — replaced by the `TrainingService`
- `shader_profile` + `shader_persister` + `shader_manager` — folded
  into the Shader aggregate + its repository
- Most boundary-defense plumbing (`boot_sequencer`,
  `rendering_steady`) — replaced by simple module_health flags where
  needed
- Discovery cache JSON, training bundle, addon-state JSON — collapse
  into the single `shadingway-state.json`
- The current `dllmain.cpp` orchestration — rewritten as a thin
  composition root
- Most of the v0.22 work that I shipped in the last 24 hours that
  doesn't fit the new shape (the lifecycle predicates, the warmup-EMA
  observation pipeline, the auto-revalidation triggers) — the
  *concepts* survive; the *implementation* does not

## File layout (target)

```
src/
  domain/
    shader.{h,cpp}                  -- Shader aggregate
    surface.{h,cpp}                 -- Surface aggregate (texture + uniform)
    session.{h,cpp}                 -- Session aggregate
    classification_service.{h,cpp}
    training_service.{h,cpp}
    publishing_service.{h,cpp}
    observation_feed.{h,cpp}
  infra/
    dxbc.{h,cpp}                    -- PRESERVED
    dxbc_rdef.{h,cpp}               -- PRESERVED
    sha256.{h,cpp}                  -- PRESERVED
    shader_hash.{h,cpp}             -- PRESERVED
    matrix_classifier.{h,cpp}       -- PRESERVED
    signature_evaluator.{h,cpp}     -- PRESERVED (renamed from group_signatures)
    signature_synthesizer.{h,cpp}   -- PRESERVED
    rest_ini.{h,cpp}                -- new, small (parses REST INI format)
    state_repository.{h,cpp}        -- single-file persistence
    reshade_bridge.{h,cpp}          -- event hooks + update_* dispatchers
  api/
    server.{h,cpp}                  -- cpp-httplib wiring
    routes_shaders.{h,cpp}
    routes_surfaces.{h,cpp}
    routes_session.{h,cpp}
    routes_training.{h,cpp}
    routes_control.{h,cpp}
    routes_diagnostics.{h,cpp}
  ui/
    overlay.{h,cpp}                 -- rewritten to consume aggregates
    icon_atlas.{h,cpp}              -- PRESERVED
  main.cpp                          -- composition root (replaces dllmain.cpp)
```

Roughly 25 files in `src/`. The current `shadingway/` directory has
~75 .cpp + .h files. **Two-thirds reduction.**

## Migration approach

**Massively aggressive break-and-rebuild**, per user direction:

1. **New branch**: `v0.30-ddd-rebuild`. Skip the v0.22.x → v0.30
   number jump signals "different shape, not an iteration."
2. **Day 1**: scaffold the new `src/` directory; preserve the
   algorithm modules verbatim. Wire up the new vcxproj. Skeleton
   `main.cpp` that loads ReShade and exits clean.
3. **Day 2**: `Shader` aggregate + `ShaderRepository` + minimal
   `ObservationFeed`. Game launches, captures shaders, classifies via
   Layer 1.
4. **Day 3**: `ClassificationService` with Layer 2 signature evaluation.
   `Session` aggregate. State persistence.
5. **Day 4**: `Surface` aggregate + `PublishingService`. Engine
   textures + uniforms publish to ReShade.
6. **Day 5**: `TrainingService` with the synthesizer wired in. HTTP
   API for all aggregates.
7. **Day 6**: ImGui overlay rewritten to consume aggregates. UI bypass.
8. **Day 7**: REST alias compatibility. Cooperative-silence mode.
9. **Day 8**: shape fingerprinting. Polish + smoke tests.

After v0.30 is stable, **delete `v0.22-training-lifecycle` branch
entirely** and merge `v0.30-ddd-rebuild` into `main`. The v0.22 work
exists only in git history as a record of the feasibility-to-production
detour.

## Test plan

Without the old HTTP API as a contract, the validation is:

- **Smoke test**: addon loads cleanly into FFXIV, the game starts, no
  crashes.
- **Classification works**: at least the hand-written Normals
  signature still classifies thousands of shaders in Limsa.
- **Engine textures publish**: a community shader (e.g.
  FFXIV_XeGTAO) loaded in ReShade gets `NORMALS` /
  `MOTIONVECTORS` / etc. bound when Shadingway runs alone.
- **Training cycle**: `POST /api/v1/training/run` produces an
  acceptable Normals signature from live observations.
- **Cooperative silence**: when REST is also installed, Shadingway
  publishes nothing; capture pipeline still runs (visible in the
  state endpoint).
- **State persists**: addon writes `shadingway-state.json` on
  graceful unload; next launch reads it.

## What's explicitly out of scope for v0.30

- Auto-revalidation triggers (file-version mismatch, seed-INI mtime).
  Add later if needed; not in the MVP.
- The 5-RT G-buffer pattern investigation (FFXIV 7.5's renderer
  change). Domain-modelling it can wait until the architecture is
  stable.
- A formal event-sourced persistence layer. Snapshot file is good
  enough.
- Multiple bounded contexts. We're one domain; don't pre-optimise.

## What this ADR is committing to

1. **A clean break.** No back-compat with v0.22 API, persistence, or
   subsystem names.
2. **A DDD shape**: aggregates → services → repositories →
   composition root, in that dependency direction.
3. **Algorithm preservation**: the work that earned its place stays.
   The orchestration goes.
4. **A target of ~25 source files** for the rebuild, down from ~75.
5. **A target of ~20 HTTP endpoints**, down from 93.
6. **A target of one state machine, one persistence file**, down from
   six and seven respectively.
7. **No premature abstractions**: bounded contexts, event sourcing,
   pub/sub, dependency injection containers — none of it. One DLL,
   composition root, value semantics, no shared mutable state outside
   aggregate boundaries.

The success criterion is *not* "v0.30 has all v0.22's features." It's
"v0.30 has all v0.22's features that earned their place, in a shape
that's a third the size and visibly simpler to reason about."
