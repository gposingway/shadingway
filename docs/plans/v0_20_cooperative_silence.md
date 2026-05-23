# v0.20 — Cooperative silence + REST-compat aliases

> Status: spec, pending implementation. Decisions captured 2026-05-22 from
> conversation about why FFXIV_XeGTAO and other REST-targeted .fx files don't
> bind their uniforms under Shadingway-only installs.

When both REST and Shadingway are installed, both addons currently publish
the same engine textures to ReShade's binding table — see
[extraction_manager.cpp:803,1081,1263,1296,1328](../../extraction/extraction_manager.cpp)
for the Shadingway side, and
[REST/src/RenderingBindingManager.cpp:54,136,211](../../../_forks/ref-shadingway/REST/src/RenderingBindingManager.cpp)
for the REST side. Today's cooperative mode disables only UI bypass
([dllmain.cpp:264-271](../../dllmain.cpp)); extraction keeps running and
double-writes the same `NORMALS` / `MOTIONVECTORS` / etc. slot.

Separately, Shadingway namespaces every uniform behind a `shadingway:`
prefix ([constant_extraction.cpp:34](../../extraction/constant_extraction.cpp)),
which means REST-authored .fx files that source uniforms as
`< source = "mat_Proj" >` (the convention established by REST's
`ConstantCopyFFXIV`) cannot bind to anything Shadingway publishes — they
silently get zero matrices when REST is absent.

This plan unifies two related decisions:

1. **Cooperative silence** — when REST is detected, Shadingway disarms
   *all* publishing to the ReShade surface. Captures still run; the HTTP
   API and overlay still report. REST is the sole publisher; Shadingway
   becomes a pure observability layer for external consumers.
2. **REST-compat aliases** — when REST is absent, Shadingway additionally
   publishes promoted constants under the unprefixed names REST
   established, so existing REST-targeted .fx files (FFXIV_XeGTAO,
   ReBlur, FFXIV_Crashpad-consumers) work unmodified.

The two are paired because they answer the same question — *who owns the
ReShade surface?* — from opposite ends.

## Why this exists

Three concrete pain points today:

- **Double-writes when both addons present.** The last writer wins each
  frame; the binding flickers between REST's SRV and Shadingway's owned
  texture depending on which event fires later. Diagnosable as occasional
  black frames in shaders that sample the disputed slot.
- **No drop-in replacement story.** A Shadingway-only install (which the
  project's coexistence philosophy claims to support) cannot drive
  FFXIV_XeGTAO. The textures bind, but the matrices don't — output is
  garbage.
- **No clear value statement for cooperative mode.** Right now "REST is
  here, defer to REST" reads like "Shadingway is redundant." It isn't —
  Shadingway's shape-based discovery, HTTP introspection, and signature
  hot-reload have value independent of who publishes. We should be
  explicit that those keep working in cooperative mode and they're the
  reason to install Shadingway alongside REST.

## Design principles

| # | Principle |
|---|---|
| 1 | When REST is the publisher, Shadingway emits **nothing** to the ReShade surface. No texture bindings. No uniform pushes. Not even probes. |
| 2 | The capture pipeline (resource copies, seqlock surface writes, constant_surface publishes) **keeps running** in both modes. It's what feeds the HTTP API. |
| 3 | A Shadingway-only install must be a drop-in for the FFXIV+REST baseline. Existing community shaders authored against REST's surface conventions work unmodified. |
| 4 | Aliases are explicit, not generic. We don't blast every promoted constant under every plausible name; we maintain a curated REST-compat table. The next compat target (GShade, future custom) gets its own table. |
| 5 | The mode is observable. Overlay and `/api/v1/info` clearly state which mode is active, what's being published, and (in cooperative mode) what would be published if Shadingway were standalone. |
| 6 | The mode can be overridden. An advanced-user setting forces publishing even when REST is detected (for A/B testing, for users who want to disable REST's bindings mid-session, etc.). Default OFF. |

## (1) Cooperative silence

### Where the gate lives

A single accessor — `core::publishing_armed()` — returns `false` when:

- `core::rest_info().detected == true`, AND
- the override setting `cooperative.force_publish` is `false` (default).

Returns `true` otherwise.

Stored once at addon load (REST detection is binary, file-based, cached
for the session per [rest_detector.h:6-8](../../integration/rest_detector.h)).
Reads are atomic; no hot-path lock.

### Call sites to gate

**Textures.** Every `runtime->update_texture_bindings()` call in Shadingway:

```
extraction/extraction_manager.cpp
  :803    extract_static_rt_semantics → bind owned RT
  :1081   run_probe_capture → bind probe SRV
  :1263   on_init_effect_runtime → empty binding for unowned semantics
  :1296   release_semantic → clear binding on shape change
  :1328   maybe_bind_probe_to_runtime → publish probe
```

Each becomes `if (publishing_armed()) runtime->update_texture_bindings(...)`.

The `binding_active` bookkeeping flag stays true-as-if-bound when silenced,
so we don't repeatedly attempt no-op binds.

**Uniforms.** In [constant_extraction.cpp](../../extraction/constant_extraction.cpp),
`on_present()` drains the seqlock surfaces and pushes captured bytes to
ReShade uniforms. Wrap the per-entry push loop in `if (publishing_armed())`.
The surface read still happens — HTTP `/api/v1/constants` keeps working.

**Effect signals.** [core/effect_signals.h](../../core/effect_signals.h)
publishes preprocessor definitions like `ADDON_SHADINGWAY_PRESERVE_UI_ACTIVE`.
These are pure metadata, not surface writes — they stay enabled in both
modes. ReShade's auto-published `ADDON_SHADINGWAY` is also unaffected.

### What still runs in cooperative mode

- All discovery (Layer 1 / 2 / 3, RDEF parsing, signature matching).
- All capture (resource copies into owned textures, seqlock surface
  writes for constants).
- All diagnostics (event log, frame_stats, HTTP introspection).
- All ops jobs (persist-dump, re-resolve, fidelity-test, bundle-export,
  reload-effects).
- The overlay, with mode banner clarifying the silent state.

### What stops

- Every `update_texture_bindings()` call.
- Every uniform push.
- UI bypass (already off in coop mode today; unchanged).
- Probe binding to ReShade — the probe still captures into its owned
  texture, and `/api/v1/extraction/probe` returns the captured snapshot,
  but it's not published as a ReShade texture binding.

## (2) REST-compat aliases (standalone mode only)

### The shape of the alias table

Constants that REST publishes under fixed names need to be discoverable
under those same names by .fx files that bind via `< source = "mat_Proj" >`.
Shadingway's discovered constants are surfaced under whatever name the
RDEF chunk holds, which is the **game's internal variable name**, not the
REST-chosen public name.

The alias table maps `(rest_public_name) → (one or more candidate
Shadingway canonical names)`. Hand-curated, lives in
`shadingway-rest-aliases.json`, hot-reloadable like
`shadingway-signatures.json`:

```json
{
  "version": 1,
  "aliases": [
    {
      "rest_name": "mat_Proj",
      "candidates": ["g_CameraParameter.m_ProjectionMatrix", "mat_Proj"],
      "transpose": false
    },
    {
      "rest_name": "mat_View",
      "candidates": ["g_CameraParameter.m_ViewMatrix"],
      "transpose": false
    }
    // ... mat_ProjInv, mat_ViewProj, mat_ViewProjInv, mat_ViewInv
  ]
}
```

On every effect-runtime resync, after the existing
`enumerate_uniform_variables` pass that binds `shadingway:`-prefixed
uniforms, run a second pass: for each runtime uniform whose `source`
annotation matches an `rest_name` in the table, look up the first
candidate whose canonical name is in the promoted constants list and
attach the uniform binding to that entry. Same `bound_uniforms` vector
the prefixed pass appends to; same publish loop in `on_present`.

If the override setting `cooperative.force_publish = true`, this pass
also runs in cooperative mode — accepting that REST and Shadingway will
collide.

### Open design question — bootstrapping the candidate names

Shadingway's RDEF parser reads whatever variable names the game's shader
bytecode actually carries. We need a one-time exercise to discover what
those names are in FFXIV's current build, populate
`shadingway-rest-aliases.json`, and ship it as a default. This is
investigative work that happens once per FFXIV major release, not part
of the v0.20 implementation itself.

Two ways to source the candidate list:

- **Manual** — dump the constant catalog via the HTTP API
  (`/api/v1/constants/list`), match by structural shape (3x4 or 4x4
  float matrix at appropriate CB slot, with sane viewspace/clipspace
  characteristics from the matrix discovery heuristics), confirm
  empirically by binding a probe-only .fx and observing geometry math.
- **Automated** — add a `constant_discovery` heuristic that classifies
  matrices by their effect on screen-space test points and produces an
  inferred public name. This is over-scope for v0.20; defer.

For v0.20 the alias file ships **empty** and the feature lights up the
moment someone hand-populates it. The infrastructure lands; the data is
a follow-up commit per game release.

### Why not just rename Shadingway's discovered constants to `mat_Proj`?

Because the canonical name is the **shape's signature** — see
[docs/PHILOSOPHY.md](../PHILOSOPHY.md). The RDEF name is what discovery
found. Aliases are an external naming convention. Conflating them
breaks the "discover the shape, name by shape" invariant; aliases are
the right level to express compatibility.

## (3) Overlay + API surfacing

### Overlay copy

Single new line under the Integrations section
([v0_19 layout](v0_19_overlay_redesign.md)):

```
▼ Integrations
   REST API                 127.0.0.1:48716       IN   OUT          ⚙
   REST addon               Detected — Shadingway publishing silent  ⚙
```

When REST is absent:

```
   REST addon               Not present — Shadingway publishing       ⚙
```

The gear opens a popover with the `cooperative.force_publish` override
and a count of "would publish N textures, M uniforms" (Shadingway's
internal capture state, regardless of whether it's actually emitting).

### `/api/v1/info` shape

Adds a `publishing` block:

```json
{
  "rest": { "detected": true, "addon_path": "...", "ini_path": "..." },
  "publishing": {
    "armed": false,
    "reason": "rest_detected",
    "override_force": false,
    "textures_silenced": ["NORMALS", "MOTIONVECTORS", "DECALS", "DECALS_WATER", "MATERIAL", "ALBEDO"],
    "uniforms_silenced": 14
  }
}
```

### `/api/v1/extraction/aliases` (new)

GET — return the loaded alias table.
POST — reload from `shadingway-rest-aliases.json` (parallels
`/api/v1/signatures/reload`).

## (4) Migration story

### Before this lands

| Setup | What happens |
|---|---|
| REST only | REST publishes. FFXIV_XeGTAO works. |
| REST + Shadingway | Both publish to same slot; last-writer-wins. Subtle flicker. |
| Shadingway only | Textures publish under correct names. Uniforms publish only under `shadingway:` prefix. FFXIV_XeGTAO's `mat_Proj` source annotation doesn't bind → garbage AO. |

### After this lands

| Setup | What happens |
|---|---|
| REST only | Unchanged. REST publishes. |
| REST + Shadingway | REST publishes alone. Shadingway is purely observability — HTTP API, signature discovery, diagnostics. **No surface collisions.** |
| Shadingway only | Textures publish as before. Uniforms publish under `shadingway:` prefix **and** under the curated REST-compat unprefixed names. FFXIV_XeGTAO works unmodified. |
| Shadingway only + `cooperative.force_publish` | Same as default standalone. (The setting has no effect outside cooperative mode.) |
| REST + Shadingway + `cooperative.force_publish` | Both publish (back to current behavior). For advanced users testing in parallel. |

### Documentation updates

- [docs/STATE.md](../STATE.md) — clarify "Coexists with REST in
  cooperative mode" sentence to describe the silent-publishing rule.
- [docs/TUTORIAL.md](../TUTORIAL.md) — add a section on standalone-mode
  AO with FFXIV_XeGTAO as the worked example.
- [README.md](../../README.md) — coexistence section pointer.

## Test plan

| # | Scenario | Verification |
|---|---|---|
| 1 | Shadingway + REST, FFXIV_XeGTAO loaded | Shader runs cleanly. `/api/v1/info` reports `publishing.armed == false`. Frame profiler shows no `update_texture_bindings` calls from Shadingway. |
| 2 | Shadingway alone (REST removed), FFXIV_XeGTAO loaded, alias file populated for current build | Shader produces correct AO output. `/api/v1/info` reports `publishing.armed == true`. Matrices visibly non-zero in shader output. |
| 3 | Shadingway alone, FFXIV_XeGTAO loaded, alias file **empty** | Textures sample correctly (engine normals visible in probe). Uniforms zero → AO output garbage. This is the documented "alias data not yet populated for this build" state. |
| 4 | Shadingway + REST + `cooperative.force_publish = true` | Both addons publish. Subtle flicker may be visible (acceptable; advanced override). |
| 5 | HTTP `/api/v1/extraction/aliases` reload after editing alias JSON | New aliases bind without restart, parallel to signature reload. |
| 6 | Capture pipeline still feeds HTTP API in cooperative mode | `/api/v1/extraction/snapshot` shows non-zero copy counts even though `publishing.armed == false`. |

## Out of scope for v0.20

- Auto-populating the alias table from constant discovery. Deferred to a
  later "constant naming heuristics" investigation.
- Hot-toggle of REST presence mid-session. Detection stays startup-only.
- GShade-compatibility alias table. The infrastructure supports
  additional alias files but the GShade variant is its own ticket.
- Probe publishing in cooperative mode. The probe captures into its
  owned texture but doesn't publish to ReShade. Future revisit if users
  ask for "publish my custom probe binding even in cooperative mode."

## Phasing

1. **Phase 1 — silence.** Land the `publishing_armed()` gate across every
   surface-emitting call site. Cooperative mode becomes silent. Standalone
   behavior unchanged. HTTP API exposes the publishing state.
2. **Phase 2 — alias infrastructure.** Add the alias JSON loader, the
   second-pass uniform binder, the `/api/v1/extraction/aliases` endpoint.
   Ship an empty alias file.
3. **Phase 3 — alias data for current FFXIV build.** One-shot exercise:
   identify the `mat_Proj` / `mat_View` / etc. equivalents in the
   discovered constant catalog, populate
   `shadingway-rest-aliases.json`, verify FFXIV_XeGTAO in standalone.
4. **Phase 4 — docs + overlay.** STATE.md, TUTORIAL.md, overlay copy.

Phase 1 alone is shippable as a stable v0.20.0 — it fixes the
double-write problem and makes cooperative mode honest. Phases 2-4 land
as v0.20.x dot releases.
