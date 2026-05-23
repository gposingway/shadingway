# v0.21 — Shape-first aliases

> Status: spec, in implementation. Closes the loop on the philosophy doc's
> "discover by shape, name by shape" principle at the constants layer.

The v0.20 alias mechanism binds REST-targeted uniforms (`< source =
"mat_Proj" >`) to Shadingway-promoted constants by **name match** —
hand-curated candidate lists per REST surface name. That breaks when FFXIV
renames its RDEF variables. The fix, per
[PHILOSOPHY.md](../PHILOSOPHY.md), is to fall back from name to shape:
recognize "this 4×4 matrix is the projection matrix" by its **numerical
structure** rather than its RDEF label.

Per the user's directive: *"Learn the shape, commit it to memory, use it
to detect."* — three verbs that map 1:1 onto the system's components.

## Three components, three verbs

| Verb | Component | Lives in |
|---|---|---|
| **Learn** | Shape fingerprinter — observes a known-good matrix over N frames, captures its structural signature | `extraction/matrix_classifier.{h,cpp}` |
| **Commit** | Persistence — fingerprint stored in the alias file alongside the candidate names | `extraction/rest_alias_registry.{h,cpp}` extension |
| **Detect** | Matcher — for unbound aliases, scores every promoted matrix constant against the stored fingerprint, binds the best match above threshold | second-pass binder in `extraction/constant_extraction.cpp` |

## The fingerprint

For a 4×4 (or 4×3, 3×4) float matrix observed across N frames, the
fingerprint captures:

**Per-cell statistics:**
- `mean[i][j]` — average value across samples
- `stddev[i][j]` — variation across samples
- `stability[i][j]` — `1.0 - clamp(stddev / scale, 0, 1)`; cells with
  near-zero stddev are "structural" (`m[3][3] = 0` for projection)

**Structural tags** (derived from stability + mean):
- `bottom_row_homogeneous`: `m[3][*] ≈ (0,0,0,1)` (view matrix style)
- `perspective_divide_marker`: `|m[2][3]| ≈ 1` AND `m[3][3] ≈ 0` (projection style)
- `upper_3x3_orthonormal`: rows 0-2 sum-of-squares ≈ 1 (rotation matrices)
- `nonzero_translation_column`: `m[*][3]` has nonzero variance (camera-positioned matrices)

**Distance metric** — given two fingerprints, score = weighted sum over:
- agreement on structural tags
- closeness of stability vectors
- closeness of mean vectors at high-stability cells

Score lives in [0, 1]; threshold for auto-bind defaults to 0.85.

## The learning sources

Fingerprints don't appear by magic. Three ways an alias's `shape` field
gets populated, in priority order:

1. **REST observation (preferred when REST is present).** REST publishes
   `mat_Proj` etc. as ReShade uniforms with float content. Shadingway
   enumerates ReShade's uniforms, reads each REST-targeted uniform's
   current value via `get_uniform_value_float`, byte-compares against
   every promoted matrix-shaped constant. When a constant's captured
   bytes match REST's pushed value across multiple frames, the
   correspondence is recorded AND the fingerprint is learned from that
   constant's values. **This is the gold standard** — we observe ground
   truth via REST and commit the shape to memory for use after REST is
   uninstalled.
2. **Heuristic predicates (bootstrap when REST is absent).** Built-in
   classifiers detect canonical matrix roles by structural tags alone:
   "any 4×4 float matrix with `|m[2][3]| ≈ 1` and `m[3][3] ≈ 0` is the
   projection." Less accurate than learning from REST but works
   cold-start. Seeds the fingerprint for further refinement.
3. **Manual teach via API.** `POST
   /api/v1/extraction/aliases/{rest_name}/teach { "canonical_name":
   "g_PS_FooMatrix" }` marks a specific Shadingway-promoted constant as
   the ground truth for an alias. Useful for edge cases, new game
   versions, or when the heuristic predicates are ambiguous.

All three feed the same `shape` field on each `RestAlias`.

## The alias file schema, extended

```json
{
  "rest_name": "mat_Proj",
  "candidates": ["g_PS_ProjectionMatrix", "mat_Proj"],
  "transpose": false,
  "note": "...",
  "shape": {
    "schema_version": 1,
    "samples": 240,
    "learned_from": "rest_observation",
    "learned_at": "2026-05-23T01:14:22Z",
    "rows": 4, "cols": 4, "type": "float",
    "mean":    [[...16 floats...]],
    "stddev":  [[...16 floats...]],
    "stability": [[...16 floats...]],
    "tags": {
      "perspective_divide_marker": true,
      "bottom_row_homogeneous": false,
      "upper_3x3_orthonormal": false,
      "nonzero_translation_column": false
    }
  }
}
```

`shape` is optional. Absent → fall back to name-candidate matching only
(v0.20 behavior). Present → name matching is tried first; if no candidate
matches, shape detection runs over promoted catalog.

## The detection pass

Extends the existing `enumerate_uniform_variables` callback in
`constant_extraction.cpp`. New flow:

```
For each runtime uniform with a non-shadingway source annotation:
  1. Try name match: source == any candidate in any alias → bind, done.
  2. Try shape match: source == alias.rest_name AND alias.shape exists:
     a. For each promoted matrix-shaped constant in the catalog:
        score = compare_fingerprint(alias.shape, constant.current_fingerprint)
     b. Best score >= 0.85 → bind. Persist canonical_name to alias's
        candidates list so next session it's a fast name match.
     c. Otherwise → log "no shape match for {rest_name}; promoted catalog
        is {N} matrices, top score {S}".
  3. Neither → leave unbound (existing behavior).
```

## Continuous learning loop

A background pass runs every K=60 frames (~1Hz):

```
For each promoted matrix-shaped constant:
  - Append current bytes to a ring buffer (last M=240 samples ≈ 4 seconds).
  - Recompute fingerprint from ring buffer.

For each alias with shape.learned_from == "rest_observation":
  - Re-enumerate runtime uniforms; if REST is still publishing the alias
    name, read current value, byte-match to a promoted constant, update
    fingerprint from that constant.

For each alias still missing a shape:
  - If REST is publishing the corresponding uniform: learn from that.
  - Else: run heuristic predicates against every promoted matrix; if
    confidence > heuristic threshold, seed the shape.
```

The K=60 frame cadence is cold-path — runs on `on_present` after the hot
uniform-push loop, behind the `publishing_armed()` check (or independent
of it, since learning is valuable in cooperative mode too — see below).

## Cooperative mode: learning while silent

Critical design point: when REST is present and publishing, Shadingway's
own publishing is silent (v0.20). But the **learning loop still runs** —
it's the perfect moment to observe REST's ground-truth publishes and
commit the shapes to memory. The user's intent: *"Shadingway is just
providing the other value: real-time data for external consumers"*
applies here, with the addition that "external consumers" includes
**future Shadingway-only sessions** that need to identify the same
matrices without REST around.

So learning runs regardless of `publishing_armed()`. It's a property of
the capture pipeline, not the publishing surface.

## API surface

Extending `/api/v1/extraction/aliases/*`:

| Endpoint | Verb | Effect |
|---|---|---|
| `/api/v1/extraction/aliases` | GET (extended) | Each alias's response now includes `shape_present: bool` and `shape_samples: N` |
| `/api/v1/extraction/aliases/{name}/shape` | GET | Returns the full fingerprint (mean/stddev/tags) for inspection |
| `/api/v1/extraction/aliases/{name}/shape` | DELETE | Clears the learned shape, forcing re-learning |
| `/api/v1/extraction/aliases/{name}/teach` | POST | Body: `{"canonical_name": "..."}`. Hard-binds the alias to that constant AND triggers immediate fingerprint capture from its current value. |
| `/api/v1/extraction/aliases/shape-candidates` | GET | For each alias with a shape: top 3 promoted constants ranked by score. Diagnostic. |

## Phasing

1. **Phase 1 — fingerprint infrastructure.** `matrix_classifier.{h,cpp}`,
   sample buffer, fingerprint computation, distance metric. Standalone
   diagnostic only; no binding behavior changes. ~250 LOC.
2. **Phase 2 — heuristic predicates + manual teach.** Built-in role
   classifiers for the 6 REST matrix surfaces. `teach` API endpoint.
   Detection pass wired into resync (cold-start path works). ~150 LOC.
3. **Phase 3 — REST observation learning.** Enumerate runtime uniforms,
   read REST's pushed values, byte-correlate with promoted constants,
   commit shapes. ~150 LOC.
4. **Phase 4 — persistence + continuous loop.** Extend JSON schema, add
   the K-frame learning pass, migrate v0.20 alias files cleanly. ~150
   LOC.

All four phases ship as v0.21.0. Total estimate: ~700 LOC + docs.

## Out of scope

- Cross-matrix constraints (`mat_Proj * mat_ProjInv ≈ I`). Doable as a
  later refinement; not needed for the user-perceptible feature.
- Non-matrix shape detection (scalar constants, vec4 arrays). REST's
  surface that's worth aliasing is matrix-only. Future expansion if
  community shaders start binding non-matrix REST conventions.
- Per-game shape libraries shipped pre-populated. Once we have learned
  shapes for FFXIV's current build, those can be checked into
  `dist/shadingway-rest-aliases.json` and future installs benefit
  immediately. That's a data update, not code.

## Test plan

| # | Scenario | Verification |
|---|---|---|
| 1 | Shadingway + REST, fresh install with empty shape fields | After ~30s of gameplay, `/api/v1/extraction/aliases` shows `shape_present: true` for all 6 aliases learned via REST observation. |
| 2 | Same as 1, then uninstall REST and restart | All 6 aliases still bind on first effect-runtime resync, scoring 1.0 against their stored fingerprints. |
| 3 | Shadingway alone, no REST ever installed, no prior learning | Heuristic predicates identify projection / view / view-proj on cold start. Some aliases (e.g., distinguishing view-inverse from view) may need a manual `teach` call. |
| 4 | FFXIV patches and renames `g_PS_ViewProjectionInverseMatrix` to `g_PS_CameraInvVP` | Shadingway promotes the new name. Detection pass scores 1.0 against the stored fingerprint for `mat_ViewProjInv`. Auto-binds. Appends `g_PS_CameraInvVP` to the alias's candidate list for future sessions. **No user intervention.** |
| 5 | DELETE the shape for `mat_Proj`, observe re-learning | After clearing, the API reports `shape_present: false`. After ~30s gameplay, shape is re-learned from REST observation (or heuristic if standalone). |
