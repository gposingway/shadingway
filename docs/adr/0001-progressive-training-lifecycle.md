# ADR 0001 — Progressive training lifecycle

> Status: **Accepted** (2026-05-23). Closes the feasibility phase of
> learnable-aspect handling (through v0.21) and opens the production
> phase: replace the moving parts with sturdy, rules-based mechanisms
> that run from rulesets defined as the result of self-run training
> cycles.

## Framing — feasibility complete, production phase begins

Everything in Shadingway up to and including v0.21 was **feasibility
work**. The goal was to prove the mechanisms work end-to-end:

- v0.6–v0.16 — proved DXBC signature matching can self-heal classification
  when shader hashes drift.
- v0.17 — proved cooperative coexistence with REST is workable without
  breaking either addon's pipeline.
- v0.18–v0.19 — proved the live HTTP API + signature hot-reload + job
  framework is a viable operations surface.
- v0.20 — proved per-aspect runtime gating ("publishing armed") cleanly
  separates capture from publishing; cooperative silence works.
- v0.21 — proved shape-fingerprint learning + REST-observation
  correlation + auto-binding by structure is feasible. The continuous
  learning loop runs without hot-path cost.

Each release shipped one moving part of a larger machine. Each was
hand-tuned, hand-curated, or hand-authored — appropriate for a
feasibility prototype, inappropriate for steady-state operation across
multiple game patches and multiple users.

This ADR closes that phase. The decision: now that we know the
mechanisms work, replace them with rules-based machinery whose rules
are themselves the output of self-run training cycles. The hand-written
signature becomes a *derived* signature. The hand-edited cache becomes
an *automatically maintained* trained set. The fragmented per-subsystem
persistence becomes a *unified rulebook*.

Production phase = "every moving part runs from a ruleset; every
ruleset is produced by a training cycle; every training cycle is
self-driven from the seed truth."

## Context

Shadingway identifies game-side resources through several learnable
aspects — shader-hash classification, texture-slot promotion, constant
discovery, REST-compat aliases, shape fingerprints. Each of these has
evolved independently across versions and today persists into its own
file with its own format and its own definition of "trained":

| Aspect today | Where it lives | Definition of trained |
|---|---|---|
| Shader hash → group | `known_hashes.cpp` (compile-time baked) | "We hand-copied from REST INI and rebuilt." |
| Layer 2 signatures | `group_signatures.cpp` + `shadingway-signatures.json` | "A developer hand-authored a predicate." |
| Layer 3 probes / promotions | `shadingway-cache.json` (discovery cache) | "We ran a probe at some point and recorded it." |
| REST-compat aliases | `shadingway-rest-aliases.json` | "Candidates are populated." |
| Shape fingerprints | inside the aliases file | "Samples ≥ N." |

Five different surfaces. Five different criteria. No common lifecycle.
The PHILOSOPHY.md doc has long described the intended pattern —
"everything has a signature, everything has a shape; discover the
shape and take note" — but the implementation stopped at *signature
matching* and never built the layer that *generates* signatures or
*validates* them against a known-good truth.

Two specific shortfalls trigger this decision now:

1. **Hashes are baked at compile time.** Every FFXIV patch requires a
   developer to fetch the latest REST INI, diff it into `known_hashes.cpp`,
   and rebuild. End users cannot update without us shipping a new
   binary. The seed of truth should be a portable file, not source code.
2. **Signatures are hand-written, not derived.** `make_builtin_signatures()`
   has exactly one entry (Normals + Material dual-RT) and the comment
   above it says "hand-curated from observed data." The captured profile
   tables already hold every input we'd need to derive signatures
   automatically — bytecode size, DXBC ISGN / OSGN / RDEF, SHA-256,
   bind counts — but no code consumes them for synthesis.

The cumulative effect: a portable claim like "Shadingway works on FFXIV
patch X" cannot be expressed today as a single artifact one user shares
with another. It's a binary build, plus three or four JSON files, plus
implicit developer knowledge of how they interact.

## Decision

Replace every hand-curated, hand-tuned, per-subsystem learnable artifact
with a **rules-based mechanism whose rules are produced by self-run
training cycles** and unified under a single **progressive training
lifecycle**.

The moving parts inventory after this decision:

| Moving part | Today (feasibility) | After (production) |
|---|---|---|
| Layer-1 shader hashes | `known_hashes.cpp` compile-time array | Runtime-loaded seed INI, ruleset derived from it |
| Layer-2 signatures | Hand-authored `builtin_signatures()` | **Derived** from seed + captured profiles via the synthesis kernel |
| Cache file | `shadingway-cache.json` (snapshot of runtime observations) | Persisted ruleset inside the trained set with provenance + confidence |
| Alias candidates | `shadingway-rest-aliases.json` curated lists | Derived from REST observation + shape correlation |
| Shape fingerprints | Continuous learning loop, free-floating in v0.21 | Subsumed as a kind under the trained set |
| Per-subsystem "trained" criterion | Different definition each | Uniform per-aspect arming rule |

Common envelope below.

### One file at runtime

A single `shadingway-trained.json` containing every learnable aspect.
Replaces and consolidates the current fragmented persistence:

- Shader hash signatures (group classification)
- Texture-slot promotions (semantic → render-target binding)
- Constant tuples (canonical name → CB layout)
- REST-compat aliases (REST name → candidate canonical + shape)
- Shape fingerprints (matrix role → numerical signature)

Each aspect lives in the file as a uniform envelope:

```json
{
  "kind":       "shader_hash" | "texture_slot" | "constant_tuple" | "rest_alias" | "shape_fingerprint",
  "target":     "<the named thing>",
  "polarity":   "include" | "exclude",
  "predicate":  { /* kind-specific */ },
  "evidence":   { /* observed counts, exemplars, provenance */ },
  "confidence": 0.0 – 1.0
}
```

Negative signatures (`polarity: exclude`) are first-class — no separate
subsystem for "known-not" rules.

### Two integers of versioning

- **Major** — the FFXIV file version the set was validated against.
  Mismatch with the running game triggers revalidation but does not
  refuse load.
- **Minor** — bumped on each enrichment (new REST INI ingested,
  signatures derived for previously-missed hashes, etc.). Schema
  additions are minor; old code reading newer data ignores unknown
  fields.

A "version change is breaking" only at the major axis. Within a major,
the set evolves.

### File > embed > seed INI

Resolution order at addon startup, first hit wins:

1. **External file** — `shadingway-trained.json` in the addon directory.
   Highest precedence. User downloads or revalidation writes here.
2. **Embedded set** — the maintainer can ship a JSON-derived
   bundle baked into the addon binary as a fallback default.
3. **Seed INI** — `ReshadeEffectShaderToggler.ini` (REST's own format,
   parsed directly) placed in the addon directory. The bootstrap path
   when nothing else exists; provides Layer-1 hashes only, signatures
   come from runtime derivation.

If none of the three are present: **INITIALIZED** state. The addon runs
but no aspect is armed. Drop a REST INI in the folder → OPERATIONAL.

### Per-aspect arming, emergent VALIDATED

There is no single "set is ready" gate. Each aspect (a `(kind, target)`
pair) has its own armed state, computed from:

- **achieved** — recovery rate observed during the last training pass
  against seed truth. Persisted in the trained file.
- **threshold** — derived per-aspect as `max(2 × achieved − 100%, 50%)`.
  Achieved ≥ 75% → threshold tracks achievement minus margin.
  Achieved < 50% → aspect doesn't arm at all; needs more training.
- **armed** — true iff achieved ≥ threshold AND smoothed live hit rate
  hasn't dropped below threshold for N consecutive frames past warmup.

A set is **VALIDATED** iff every aspect is armed. This is a predicate
over the current state, not a stored flag. The set transitions in and
out of VALIDATED naturally as aspects arm or disarm. The UI surfaces a
per-aspect status board — the set-wide label is a derived summary.

Partially-validated sets are usable. ALBEDO disarmed while Normals and
MotionVectors remain armed means Normals and MV are published; ALBEDO
isn't. The user sees what's working *right now*.

### Warmup grace

Cold-start hit rate is 0% by definition. Without warmup, every aspect
disarms immediately at addon load. Resolution: each aspect begins with
`hit_rate = achieved` (from the trained set) and uses live observations
only after K frames of operation. Live hit rate then becomes the
smoothed signal driving arm/disarm.

### Continuous enrichment via REST INI updates

When a newer REST INI is dropped into the folder, the addon detects the
change (mtime / content hash), diffs against the current trained set,
and:

- **Matched hashes** (in the new INI AND in our trained set OR caught by
  existing signatures) — no-op.
- **Missed hashes** (in the new INI, not caught by existing signatures)
  — run signature derivation on the missed hash's captured profile,
  add new signatures or refine existing ones, persist. Minor version
  bump.
- **Contradicted hashes** (REST classifies hash 0xDEAD as A; our trained
  set classifies it as B). **Seed wins.** Re-derive: the contradicted
  hash becomes evidence for its true group; the existing signature
  that misclassified it is tightened. Log the contradiction. No user
  intervention.

Enrichment is additive — no deletions, only refinements and additions.

### Two triggers for revalidation

Both run; the same revalidation code path:

- **By file version** — addon load compares
  `trained_set.trained_against.ffxiv_file_version` to the live
  `target_info.file_version`. Mismatch schedules revalidation.
- **By hit rate drift** — per-aspect, if smoothed hit rate falls below
  threshold for N consecutive frames past warmup, the aspect disarms
  and a revalidation pass is scheduled for that aspect only.

User actions required: **zero**. Revalidation is automatic on detection.
If revalidation fails to reach a usable confidence, the affected
aspect stays disarmed and the UI surfaces "update available" (download
or one-click pull, deferred to a later release). Pipeline never breaks
the user's session; it just disarms what isn't working.

### Signature derivation kernel

The missing piece. A new module that:

1. Walks `(seed hash → declared group)` pairs from the seed INI plus
   the addon's captured shader profile table.
2. For each group, intersects feature vectors across all member
   profiles (input semantics, output count + masks, bytecode size
   range, RDEF presence, etc.).
3. Emits a `GroupSignature` whose predicates encode the intersection,
   with confidence proportional to coverage.
4. Cross-validates: runs each emitted signature against the full seed
   set. Members must match; non-members must not.
5. Refines on conflict — relaxes too-strict predicates, tightens
   too-loose ones, splits signatures when a group has multi-modal
   shapes.

The achieved score per group is the cross-validation pass rate. That
becomes the persisted `achieved` value in the trained set.

## Consequences

### Positive

- A single file (or one user-drop INI) reproduces Shadingway's
  classification behavior on any machine. Portable, shareable.
- New FFXIV patches require zero developer involvement in the common
  case — a community-published REST INI triggers automatic enrichment;
  out-of-the-box revalidation does the rest.
- The "VALIDATED" claim becomes observable and quantitative. No more
  developer knowledge required to interpret addon state.
- Cooperative silence (v0.20) and shape-first detection (v0.21) become
  natural sub-flows under this lifecycle rather than parallel features.
- Negative signatures unify "known-not" cases that today have no
  representation.

### Negative

- The trained set format becomes a load-bearing schema. Schema
  additions are additive (minor bumps), but careless changes could
  fragment compatibility. Schema versioning policy must be enforced
  at write time.
- Signature derivation is a substantial new module (~400 LOC). The
  cross-validation logic has interesting edge cases — multi-modal
  groups, sparse RDEF data, predicate overlap. First implementations
  will produce sub-optimal signatures that hand-tuning beats; expect
  iteration.
- The "discovery cache" file (`shadingway-cache.json`) and the rest
  alias / signature files are subsumed. Migration must be lossless —
  every value the existing files hold needs a representation in the
  new schema, or the upgrade is destructive.
- Per-aspect threshold derivation (`2 × achieved − 100%`) is novel;
  field operation may reveal it's too tight or too loose for specific
  aspect kinds. Tuneable per-kind override may be required.

### Neutral

- Existing PHILOSOPHY.md framing ("signature → shape → discoverer,
  promote back to fast path") is preserved verbatim. This ADR is the
  *implementation discipline* matching what was already the philosophy.
- v0.20 cooperative silence and v0.21 shape-first aliases ship
  unchanged through this transition — they become aspect kinds under
  the new umbrella but their runtime semantics don't change. The
  feasibility work isn't thrown away; it's the foundation the
  rules-based machinery is built on top of.
- "Self-run training cycle" is a property of the implementation, not
  a user-facing feature. The user never sees training happening; they
  see aspects coming online as they "feel right." The training cycle
  is what makes that happen reliably across game patches without
  developer intervention.

## Phasing

Implementation as v0.22 minor releases under the architectural commit.

1. **Phase 1 — Runtime seed-INI loader.** Replace `known_hashes.cpp`
   compile-time arrays with a parser reading
   `shadingway-seed-hashes.ini` (REST's INI format directly) at
   addon-start. Embedded default ships alongside for first-launch
   convenience. Smallest, isolated, validates the seed loading path.
2. **Phase 2 — Signature derivation kernel.** Given seed hashes + their
   captured profiles, emit structural signatures. Cross-validate
   against seed. Persist to a JSON form. This is the missing learning
   layer the philosophy doc has always described.
3. **Phase 3 — Unified `TrainingController` + consolidated trained
   set.** Merge cache + signatures + aliases + shapes into a single
   `shadingway-trained.json`. Add per-aspect arm/disarm with derived
   thresholds. Add the `INITIALIZED → OPERATIONAL → TRAINING → VALIDATED`
   lifecycle states (as derived predicates, not stored flags). Expose
   via HTTP API and overlay.
4. **Phase 4 — Enrichment + revalidation triggers.** Detect REST INI
   changes (mtime), diff against trained set, derive signatures for
   gaps, persist with minor bump. Wire file-version-mismatch and
   hit-rate-drift triggers into automatic revalidation.

Each phase is shippable independently; consumers see incremental
improvement without flag-day migrations.

## References

- [PHILOSOPHY.md](../PHILOSOPHY.md) — the signature-vs-shape principle
  this ADR makes load-bearing.
- [STATE.md](../STATE.md) — the architecture this ADR refactors.
- [docs/plans/v0_20_cooperative_silence.md](../plans/v0_20_cooperative_silence.md) —
  the cooperative-silence work that becomes a sub-flow under this
  lifecycle.
- [docs/plans/v0_21_shape_first_alias.md](../plans/v0_21_shape_first_alias.md) —
  the shape-first alias work that becomes the shape-fingerprint aspect
  kind under this lifecycle.
