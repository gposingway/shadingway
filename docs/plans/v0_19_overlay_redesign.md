# v0.19 - Overlay redesign

> Status: spec, pending implementation. Decisions captured 2026-05-22 from a
> UX iteration against Listeningway's pane as a reference.

The current overlay grew organically out of the discovery process - most of
what's visible today was added the moment some signal needed surfacing, and
nothing was triaged after. The pane is so long it does not fit on a 4K screen
in one screenshot.

This plan replaces it with a redesigned layout that:

1. Targets two audiences explicitly - the drop-and-forget user and the
   tinkerer - and pushes the tinkerer's content behind collapsed sections.
2. Borrows Listeningway's visual signature (section headers + gear
   disclosure + pill toggles + tooltip-carried jargon) without forcing
   Shadingway's discrete-state data into Listeningway's continuous-value
   bars.
3. Establishes a single repeating row primitive - `indicator · label ·
value · action` - that every actionable row in the pane uses.

---

## Design principles

| #   | Principle                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  |
| --- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 1   | Meaningful information is king. Excess of information is irrelevant.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       |
| 2   | Call-to-actions provide clear intent. Action sequences are visually sequential - controls live next to their readouts.                                                                                                                                                                                                                                                                                                                                                                                                                                     |
| 3   | The default user (drop-the-addon-in-the-folder user) gets a pane they can read in three seconds without scrolling.                                                                                                                                                                                                                                                                                                                                                                                                                                         |
| 4   | The tinkerer's content stays accessible behind clearly-labeled collapsed sections.                                                                                                                                                                                                                                                                                                                                                                                                                                                                         |
| 5   | ENGINE is the only red/green control. Everything else is green-ON / gray-OFF.                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| 6   | Shadingway's data is mostly discrete (discovered/not, on/off, healthy/failing). Bars suggest amplitude; we don't have amplitude. Use lit indicators and numerical readouts instead.                                                                                                                                                                                                                                                                                                                                                                        |
| 7   | Tooltips carry jargon. The visual surface stays clean; technical terms appear on hover.                                                                                                                                                                                                                                                                                                                                                                                                                                                                    |
| 8   | Visual family resemblance to Listeningway via shared row primitives, not by transplanting bar widgets that don't fit Shadingway's data shape.                                                                                                                                                                                                                                                                                                                                                                                                              |
| 9   | **If not actionable, no action offered.** A control that doesn't do anything is worse than no control - it lies about capability and trains users to distrust the pane. This applies to placeholder gears ⚙ for "future settings", non-interactive pills, disabled buttons rendered with full styling, and buffer rows whose toggle would be a no-op (e.g. Albedo today). Status indicators (e.g. "OUT" on Integrations) are fine because they read as information; what's banned is _fake controls_. When real behavior lands, the control comes with it. |

## Why not tabs (Proposal C, considered and dropped)

Tabs (Listeningway's "banks" metaphor scaled up to the whole pane) were the
strongest candidate during ideation - Overview / Buffers / Discovery /
Pipeline / Diag. They were dropped because:

- Most users never need anything past Overview. Scrolling past a handful of
  collapsed sections is cheaper than discovering tabs exist.
- Status (Steady, Settled) on the master row already carries the
  one-glance "is it OK?" answer that tabs were going to provide via the
  Overview tab.
- A single scrollable pane keeps a stable mental model - "everything is
  on one page if I scroll" - that tabs would fragment.

If the pane ever grows past ~3 collapsed sections at the bottom, revisit.

---

## Final layout

```
[Header - file / author / version / description / Target line]

ENGINE · Steady, Settled                                  [ ON ]   ← always visible
                                                         (green ON / red OFF - the only red/green control)

▼ Buffers
   ●  Motion vectors        974.5k         [ON]
   ●  Normals               359.9M         [ON]
   ●  Material                              [ON]
   ●  Decals                  4.4M         [ON]
   ●  Decals (water)          2.7M         [ON]
   ○  Albedo                                [ON]
   ●  UI bypass             388.9M         [ON]
                                  [ Show hashes ▾ ]   ⚙

▼ Discovery  (settled)
   Hit rate                 57 %
   Captured                 32,599 profiles  •  384 MB bytecode
   Session                  +23,051 newly discovered
   Cache                    HIT at startup  (replayed 9,299)
                                       [ Discover ]  [ Retrain ]   ⚙

▼ Integrations
   REST API                 127.0.0.1:48716       IN   OUT          ⚙

▼ Maintenance                                                       ⚙ ▾
   Dump shaders                    idle                       [Run]
   Re-resolve all shaders          idle                       [Run]
   Test fidelity                   idle                       [Run]
   Export bundle                   idle                       [Run]
   Reload ReShade effects          idle                       [Run]

▶ Status                                                            ▾   (collapsed)
▶ Diagnostics  (N modules healthy)                                  ▾   (collapsed)
▶ Performance  (76.5 µs total)                                      ▾   (collapsed)
```

### ENGINE master row variants

```
╔═══════════════════════════════════════════════════════════════╗
║  ENGINE · Steady, Settled                          [  ON  ]   ║   happy path
╚═══════════════════════════════════════════════════════════════╝

╔═══════════════════════════════════════════════════════════════╗
║  ENGINE · Surge, Discovering                       [  ON  ]   ║   transient (Surge amber, Discovering cyan)
╚═══════════════════════════════════════════════════════════════╝

╔═══════════════════════════════════════════════════════════════╗
║  ENGINE · Off                                      [ OFF  ]   ║   master off (red badge, red OFF button)
╚═══════════════════════════════════════════════════════════════╝
```

When ENGINE is OFF: header + master row only. No hint line, no collapsed
section headers, nothing.

---

## Per-section spec

### Header (`show_header_block`)

| Element        | Source                        | Notes            |
| -------------- | ----------------------------- | ---------------- |
| `File:`        | constant `"shadingway.addon"` | static           |
| `Author:`      | constant `"Leon Aquitaine"`   | static           |
| `Version:`     | `kAddonVersionString`         | already in code  |
| `Description:` | new constant                  | one-line tagline |
| `Target:` line | `core::get_target_info()`     | `exe (version)`  |

No buttons. No chevron. Mirrors Listeningway's identity block.

### ENGINE master row (`show_engine_master_row`)

```
ENGINE · <state1>, <state2>                                         [ ON ]
```

| Segment            | Source                                         | Color rule                                                                                      |
| ------------------ | ---------------------------------------------- | ----------------------------------------------------------------------------------------------- |
| `ENGINE` word      | static                                         | `kDimText`                                                                                      |
| `·` separator      | static                                         | `kDimText`                                                                                      |
| state1 (rendering) | `core::rendering_steady().snapshot().steady`   | **Steady** → green · **Surge** → amber                                                          |
| `,`                | static                                         | `kDimText`                                                                                      |
| state2 (activity)  | `core::activity_controller().snapshot().level` | **Settled** → green · **Discovering** → cyan · **Bootstrapping** → dim · **Retraining** → amber |
| `[ON/OFF]` button  | `pipeline::event_router::is_enabled()`         | **ON** → green · **OFF** → red                                                                  |

Tooltips:

| Term          | Hover text                                                                            |
| ------------- | ------------------------------------------------------------------------------------- |
| Steady        | "Frames are flowing normally. No long stalls have happened recently."                 |
| Surge         | "A long frame just happened - letting the engine settle before heavy work."           |
| Settled       | "The addon has seen all the shapes it expects. It's not actively learning right now." |
| Discovering   | "Actively learning shapes - new pipelines or constants are still appearing."          |
| Bootstrapping | "Just started - waiting for the first few frames."                                    |
| Retraining    | "You asked the addon to forget what it learned and observe again."                    |

When OFF: `ENGINE · Off` (red), `[ OFF ]` button red, nothing else in the
pane renders.

### ▼ Buffers (`show_buffers_section`)

Row primitive: `indicator · label · [count] · [toggle]`

| #   | Label          | Group                   | Co-loc via     | Toggle target                          |
| --- | -------------- | ----------------------- | -------------- | -------------------------------------- |
| 1   | Motion vectors | `MotionVectors`         | -              | extraction-per-semantic enable         |
| 2   | Normals        | `Normals`               | -              | extraction-per-semantic enable         |
| 3   | Material       | `Material`              | `Normals`      | extraction-per-semantic enable         |
| 4   | Decals         | `DecalNormals`          | -              | extraction-per-semantic enable         |
| 5   | Decals (water) | `DecalNormalsWaterOnly` | -              | extraction-per-semantic enable         |
| 6   | Albedo         | `None` (deferred)       | `DecalNormals` | extraction-per-semantic enable         |
| 7   | UI bypass      | `UI`                    | -              | `ui_bypass().set_enabled()` (existing) |

**Dot** (●/○) = observation only. Green when direct, accent-color when via
co-location (preserve current colour rule in `show_engine_buffers_panel`).
**Number** = hits-this-session; hidden entirely if zero (no `-` placeholder).
**Toggle** = green `[ON]` / gray `[OFF]`. Calls per-semantic enable.

**Two-axis state for the row:**

| Dot | Toggle | Means                                                      |
| --- | ------ | ---------------------------------------------------------- |
| ●   | ON     | Discovered, extraction enabled - happy row                 |
| ●   | OFF    | Discovered, user disabled extraction - intentional silence |
| ○   | ON     | User wants this, not yet observed - _Albedo today_         |
| ○   | OFF    | Off, absent, quiet                                         |

The dot stays a colored glyph; the toggle stays a pill button. Don't merge
them - they encode different things.

Tooltips (name column):

| Buffer         | Hover text                                                                                                                 |
| -------------- | -------------------------------------------------------------------------------------------------------------------------- |
| Motion vectors | "Per-pixel screen-space velocity. Used by reprojection-based effects (TAA, motion blur, accumulation)."                    |
| Normals        | "Per-pixel surface normals. Used by lighting, SSAO, and effects that need surface orientation."                            |
| Material       | "Per-pixel material properties (roughness/metallic). Sits on the same draw as Normals - that's why it shows 'co-located'." |
| Decals         | "Decal layer for the regular pass."                                                                                        |
| Decals (water) | "Decal layer for the water-only pass."                                                                                     |
| Albedo         | "Per-pixel base color. Research deferred - not yet discovered on FFXIV."                                                   |
| UI bypass      | "Lets ReShade run effects after the UI is drawn. Gated on engine steady state."                                            |

Tooltip (count column): "Hits this session - number of times a draw matching
this buffer's signature has been seen since the addon loaded."

Section footer: `[Show hashes ▾]` opens the raw hash list (the current
group-signature view, currently only reachable by clicking the
underlined `MOTIONVECTORS`/`NORMALS`/etc tokens). Right-aligned `⚙`
opens the section gear (placeholder for now).

### ▼ Discovery (`show_discovery_section`)

| Row      | Source                                                        | Format                                                                                  |
| -------- | ------------------------------------------------------------- | --------------------------------------------------------------------------------------- |
| Hit rate | `resolution_controller().snapshot().hit_rate_percent`         | `57 %` (≥50% green, ≥5% amber, else red)                                                |
| Captured | `shader_profiles().stats()`                                   | `32,599 profiles  •  384 MB bytecode`                                                   |
| Session  | `resolution_controller().snapshot().discoveries_this_session` | `+23,051 newly discovered`                                                              |
| Cache    | `core::discovery_cache_status()`                              | `HIT at startup (replayed 9,299)` / `MISS (exe-version mismatch)` / `no cache file yet` |

Buttons, right-aligned, single row:

```
                                       [ Discover ]  [ Retrain ]   ⚙
```

- `[ Discover ]` → `resolution_controller().force_mode(Discovering)`.
  Label flips to `[ Stop forcing ]` while a forced mode is active.
- `[ Retrain ]` → `activity_controller().request_retrain()`.
- `⚙` → placeholder (mode lock, manual hit-rate thresholds - deferred).

Tooltips:

- Discover → "Force the discovery pipeline back to active. Useful after
  a patch when shader hashes have moved."
- Retrain → "Discard the 'settled' state and re-observe pipelines and
  constants from scratch."

Storage-cap warning (`s.storage_cap_reached`) renders in red inline below
the Captured row.

### ▼ Integrations (`show_integrations_section`)

One row:

```
REST API     127.0.0.1:48716          IN   OUT          ⚙
```

| Element  | Source                                                            |
| -------- | ----------------------------------------------------------------- |
| Endpoint | hardcoded URL (current `show_status_header` value)                |
| IN pill  | green when an external client is sending commands                 |
| OUT pill | green when the server is bound (`core::get_rest_info().detected`) |
| `⚙`      | port / bind-host config (deferred)                                |

If no clients connected, dim sub-line: `─ no clients connected ─`.

Tooltip on URL: "Where external tools (overlays, controllers) connect to
query Shadingway's state."

### ▼ Maintenance (`show_maintenance_section`)

Pure `jobs::jobs().list()` mapping, one row per job:

```
Dump shaders                  idle                  [Run]
Re-resolve all shaders        idle                  [Run]
Test fidelity                 idle                  [Run]
Export bundle                 idle                  [Run]
Reload ReShade effects        idle                  [Run]
```

- Status column → `jobs::status_name()` colored per `job_status_color()`.
- `[Run]` disabled when `!i.actionable || i.status == Running`.
- Tooltips: `i.description` on the name, `i.gate_reason` on the disabled
  button (both already in current code).
- `g_last_action_message` toast renders at the bottom of this section.

### ▶ Status (`show_status_section`) - collapsed by default

Forensic detail behind the master row's badges. Flat layout (no nested
chevrons).

```
Rendering   <state>
            consecutive_frames: 825,425 / 30   pauses: 25
            last frame delta: 8.59 ms (threshold 200 ms)
            last pause: long_frame_delta @ frame 337,491

Activity    <level>
            in level: 13.0 s   since init: 13.1 s
            presents: 1,174,677
            quiet pipelines: 30/180   quiet constants: 30/180
            unknown hashes: 0   promotions: 4   demotions: 3

Boot        <phase>
            since boot: 11.2 s   in phase: 11.2 s
            device: alive   runtime: alive
            (12 modules ready - see Diagnostics for the table)
```

No buttons. The Retrain action that used to sit in the Activity block now
lives in Discovery.

### ▶ Diagnostics (`show_diagnostics_section`) - collapsed by default

Header subtitle: `(N modules healthy)`.

Sub-blocks, each a nested `CollapsingHeader`:

| Sub-block             | Source                                                                      | Notes                                                 |
| --------------------- | --------------------------------------------------------------------------- | ----------------------------------------------------- |
| Extraction (Phase 2a) | `extraction_manager().snapshot()`                                           | per-semantic copies/skip/last_frame + probe           |
| Extraction layouts    | `layout_discoverer().snapshot()`                                            | 7-column table, unchanged                             |
| Module health         | `core::module_health().snapshot()`                                          | 5-column table, unchanged                             |
| Constants             | `constant_discovery().list_promoted()` + `constant_extraction().snapshot()` | 5-column table, unchanged                             |
| Census                | `rt_census` + `srv_census` + `descriptor_tracker`                           | three pairs of Enable/Reset toggles + tracker summary |
| Boot modules          | `boot_sequencer().snapshot().module_requirements`                           | 3-column table, unchanged                             |
| Training              | `training_session()`                                                        | existing widget, unchanged                            |

### ▶ Performance (`show_performance_section`) - collapsed by default

Header subtitle: `(76.5 µs total)` from summing `metrics::snapshot(...)`
across categories.

| Sub-block        | Source                                                           |
| ---------------- | ---------------------------------------------------------------- |
| Event metrics    | `pipeline::metrics::snapshot(...)` per category - 4-column table |
| Live frame stats | `frame_stats().snapshot()` - counters + group-hit list           |

`[Reset metrics]` button (currently in `show_master_toggle_bar`) moves
here - this is what it actually resets.

---

## `overlay.cpp` block → new layout mapping

Source: `ui/overlay.cpp` at the v0.18 baseline.

| Current block                           | Lines   | New home                                                                                                                  |
| --------------------------------------- | ------- | ------------------------------------------------------------------------------------------------------------------------- |
| `show_master_toggle_bar()`              | 578–591 | **ENGINE master row** (rebuilt - adds Steady/Settled badges, drops `Reset metrics` → moves to Performance)                |
| `show_status_header()`                  | 123–135 | **Header block**; instrumentation URL moves to **Integrations**; `REST present` row removed (its truth is the OUT pill)   |
| `show_engine_buffers_panel` table       | 162–206 | **Buffers section** rows 1–6 (drop Semantic column - lives in tooltips & "Show hashes" expander)                          |
| Extraction Phase 2a detail              | 209–258 | **Diagnostics → Extraction** sub-block                                                                                    |
| RT/SRV Census + DescriptorTracker       | 261–305 | **Diagnostics → Census** sub-block (combined)                                                                             |
| UI Bypass row + reload-effects nudge    | 308–342 | **Buffers section** row 7; reload-effects banner moves into **Maintenance** if `effect_signals().needs_reload()`          |
| `show_resolution_pipeline_panel()`      | 349–390 | **Discovery section** (Hit rate, `[Force Discover]` → `[Discover]`); Pending detail moves to **Diagnostics → Extraction** |
| `show_capture_summary()`                | 557–566 | **Discovery section** "Captured" row                                                                                      |
| `show_jobs_panel()`                     | 408–459 | **Maintenance section** (logic unchanged, presentation matches row primitive)                                             |
| `g_last_action_message` toast           | 651–654 | bottom of **Maintenance section**                                                                                         |
| `Rendering steady` collapsible          | 656–684 | **ENGINE** state1 badge + **Status → Rendering** detail                                                                   |
| `Extraction layouts` collapsible        | 685–728 | **Diagnostics → Extraction layouts** sub-block                                                                            |
| `Activity (discovery gate)` collapsible | 729–793 | **ENGINE** state2 badge + **Status → Activity** detail; `Retrain` button moves to **Discovery**                           |
| Discovery cache (inside Activity)       | 774–793 | **Discovery section** "Cache" row                                                                                         |
| `Boot Sequencer` collapsible            | 795–834 | **Status → Boot** detail + **Diagnostics → Boot modules**                                                                 |
| `Module Health` collapsible             | 835–876 | **Diagnostics → Module health** sub-block                                                                                 |
| `Constants` collapsible                 | 877–923 | **Diagnostics → Constants** sub-block                                                                                     |
| `Event metrics` collapsible             | 924–926 | **Performance → Event metrics** sub-block                                                                                 |
| `Training` collapsible                  | 927–929 | **Diagnostics → Training** sub-block                                                                                      |
| `Live frame stats` collapsible          | 930–932 | **Performance → Live frame stats** sub-block                                                                              |

Nothing is deleted outright. Every counter and control keeps a home - the
shift is _which level of disclosure_ it sits behind.

---

## Code & assets borrowed from Listeningway

Listeningway's overlay is battle-tested across many ReShade releases and
audio configurations; it solved most of the visual-identity problems we
want to replicate. We lift the assets and primitives wholesale and adapt
where Shadingway's data shape diverges.

### Direct imports (drop in, namespace-rename only)

| Listeningway path                | Shadingway destination  | Purpose                                                                                                              |
| -------------------------------- | ----------------------- | -------------------------------------------------------------------------------------------------------------------- |
| `third_party/lucide/`            | `third_party/lucide/`   | Source SVGs for the icon atlas. ISC licence carries over - keep `LICENSE` and `ATTRIBUTION.md`.                      |
| `tools/bake_icons.py`            | `tools/bake_icons.py`   | Python script that rasterises the SVGs into the RGBA atlas. Re-run when icons change.                                |
| `src/overlay/icons_data.h`       | `ui/icons_data.h`       | Baked icon atlas - 448×14 RGBA8 bytes + per-icon UV table. _This is the "compiled font/icon" asset._                 |
| `src/overlay/icon_atlas.{h,cpp}` | `ui/icon_atlas.{h,cpp}` | RAII atlas loader, `render()` / `button()` / `labeled_button()` helpers. Namespace `lw::overlay` → `shadingway::ui`. |

Lifecycle: hook `init_effect_runtime` to call `IconAtlas::init(runtime)`
and `destroy_effect_runtime` to call `IconAtlas::destroy(runtime)`. The
atlas survives the addon's lifetime; the underlying GPU texture is
tied to the ReShade runtime. Same pattern as Listeningway already
proves works across runtime recreation.

### Widget primitives - port + namespace rename

From `src/overlay/overlay.cpp` (Listeningway) lines noted; destination is
a new `ui/widgets.{h,cpp}` (or inlined into `overlay.cpp` if the helpers
stay short). Namespace `lw::overlay` → `shadingway::ui`.

| Helper                                                 | Listeningway location | Used in Shadingway for                                                                    |
| ------------------------------------------------------ | --------------------- | ----------------------------------------------------------------------------------------- |
| `overlay_style` constants                              | 51–65                 | Border/background/integration-green colour palette                                        |
| `compute_columns()`                                    | 79–94                 | Establish label/value column widths once per frame                                        |
| `tip(text)`                                            | 96–100                | Tooltip helper - every hover-explain in the new layout                                    |
| `label_left(label)`                                    | 111–119               | Left-aligned label column (Status, Discovery rows)                                        |
| `info_row(label, fmt, ...)`                            | 219–224               | Read-only `label: value` rows (Status forensic detail)                                    |
| `section_header_with_settings(title, hint, id)`        | 334–355               | Every `▼ Section (hint)` with a gear icon (Buffers, Discovery, Integrations, Maintenance) |
| `section_header_only(title, hint)`                     | 359–369               | Headers without per-section settings (Performance)                                        |
| `subgroup_label(label)`                                | 396–399               | Dim "Rendering / Activity / Boot" labels inside Status                                    |
| `subtle_settings_toggle(open)`                         | 297–329               | The `⚙` gear icon button itself                                                           |
| `pill_toggle(label, state, id)`                        | 434–~480              | The `[ON]` / `[OFF]` toggles on Buffer rows and the IN/OUT pills on Integrations          |
| `connector_row(...)`                                   | 550–~596              | Template for the Integrations REST row                                                    |
| `open_url(url)`                                        | 273–278               | Click handler on the REST endpoint URL                                                    |
| `cursor_to_right_for(w)` / `cursor_flush_right_for(w)` | 248–268               | Right-alignment for trailing buttons (Discover/Retrain, Run, ⚙)                           |
| `nudge_gear_y()`                                       | 286–288               | Optical alignment of the gear icon with frame-height neighbours                           |
| `TightRowSpacing` (RAII)                               | 233–244               | Tighter row metrics inside Diagnostics & Performance tables                               |
| `segmented_row(...)`                                   | 375–393               | Reserved (future: "view: counts / rates / coverage" toggle on Buffers)                    |

### Adapted patterns (structure only)

| Pattern                                            | How Listeningway does it                                         | Shadingway adaptation                                                               |
| -------------------------------------------------- | ---------------------------------------------------------------- | ----------------------------------------------------------------------------------- |
| `static void section_*(snapshot, settings, dirty)` | One function per section, takes the snapshot it renders          | Same pattern; we already do roughly this. Migrate one-by-one.                       |
| `draw_overlay(runtime)` orchestrator               | Computes columns, sets `g_icons`, dispatches to each `section_*` | Drop-in replacement for current `on_overlay`.                                       |
| Window-resource (`.rc`) metadata                   | `assets/listeningway.rc` carries `VS_VERSION_INFO`               | Already present in shadingway via project file; keep current setup. No port needed. |

### Not borrowed

| Listeningway code                             | Why we skip                                                                                                |
| --------------------------------------------- | ---------------------------------------------------------------------------------------------------------- |
| `meter_row` / `center_meter_row`              | These are the percent bars. Shadingway has no continuous-value data. Bars suggest amplitude we don't have. |
| Spectrum/Spatial renderers                    | Audio-specific.                                                                                            |
| `bank_*` rendering                            | Tabs metaphor; rejected in favour of single scrollable pane (see "Why not tabs" above).                    |
| `slider_row` / `slider_int_row` / `combo_row` | We have no per-knob controls in the new layout. Add later only if a section genuinely needs one.           |
| OSC/MIDI/OpenRGB integration UI               | Different problem domain.                                                                                  |

---

## Supporting modules - minimum new surface

For the per-buffer extraction toggles to do anything real, the extraction
manager needs a pair of accessors it doesn't expose today:

```cpp
namespace shadingway::extraction {
    // Per-semantic enable, AND-ed with the existing global runtime_active.
    // Disabling a semantic should not invalidate already-discovered hashes;
    // it only suspends the copy-out path for that group.
    void set_semantic_enabled(ffxiv::GroupId, bool);
    bool is_semantic_enabled(ffxiv::GroupId);
}
```

Default state: all semantics enabled. Persistence (across sessions) is
out of scope for v0.19 - flipping a toggle is session-local. Revisit
once settings persistence lands.

Everything else (`activity_controller`, `rendering_steady`,
`resolution_controller`, `jobs`, `discovery_cache_status`, the census
toggles, `ui_bypass`) already exposes what the new layout needs.

---

## Build wiring

| Item                    | Action                                                                                                                     |
| ----------------------- | -------------------------------------------------------------------------------------------------------------------------- |
| `third_party/lucide/`   | Create directory; copy from Listeningway. License file goes with it.                                                       |
| `tools/bake_icons.py`   | Copy from Listeningway. Document the regen step in this file.                                                              |
| `ui/icons_data.h`       | Copy from Listeningway. Treat as a build artifact even though it ships pre-baked.                                          |
| `ui/icon_atlas.{h,cpp}` | Copy; change `lw::overlay` → `shadingway::ui`. Add to `Shadingway.vcxproj` + `.filters`.                                   |
| `ui/widgets.{h,cpp}`    | Port the widget primitives table above. Add to project.                                                                    |
| `ui/overlay.cpp`        | Refactor per implementation sequence below.                                                                                |
| Init/destroy hooks      | `IconAtlas` needs `init_effect_runtime` + `destroy_effect_runtime` callbacks wired alongside the existing addon lifecycle. |

Re-baking icons (rare): `python tools/bake_icons.py`. Output is checked
in. The script reads SVGs from `third_party/lucide/icons/` and writes
`ui/icons_data.h`.

---

## Implementation sequence

Each step compiles and runs; the pane stays functional after every step.

1. **Skeleton.** Add empty `show_engine_master_row`, `show_buffers_section`,
   `show_discovery_section`, `show_integrations_section`,
   `show_maintenance_section`, `show_status_section`,
   `show_diagnostics_section`, `show_performance_section`. Rewire
   `on_overlay` to call them in the new order. Old helpers stay alive but
   stop being called.

2. **Asset import + widget primitives.** Land
   `third_party/lucide/` + `tools/bake_icons.py` + `ui/icons_data.h` +
   `ui/icon_atlas.{h,cpp}` + `ui/widgets.{h,cpp}` (or inlined helpers).
   Wire `IconAtlas::init`/`destroy` to runtime lifecycle. Verify the
   gear icon renders in a smoke test.

3. **Header + ENGINE master row.** Port `show_master_toggle_bar` +
   `show_status_header` into the new layout. Add Steady/Settled badges
   wired to `rendering_steady` + `activity_controller`. Add tooltips.
   This unlocks the visual signature.

4. **Buffers section.** Rewrite the row primitive. Add the
   `extraction_manager::set_semantic_enabled` API. Wire toggles. Carry
   over the dot-colour logic (direct green vs co-located accent) from
   the current panel.

5. **Discovery, Integrations, Maintenance.** Straight migrations.
   `resolution_pipeline_panel` + `capture_summary` + REST status row +
   `jobs_panel` → their respective new sections.

6. **Status + Diagnostics + Performance.** Move every remaining
   `CollapsingHeader` into one of the three trailing accordions.
   `Reset metrics` button moves to Performance. `Retrain` button moves
   from Activity into Discovery.

7. **OFF-state polish + tooltip pass.** Confirm the early-return path
   renders only the header + master row when the engine is off. Add
   every hover string in one commit so the language stays consistent.

After each step, smoke-test in FFXIV: launch, observe pane for a minute,
toggle ENGINE off/on, walk around to trigger Discovering→Settled. The
old helpers can be deleted once their content has migrated.

---

## Open questions (deferred)

- **Per-buffer toggle persistence.** Today the toggle is session-local.
  When settings persistence lands, decide whether per-semantic enable
  should round-trip or stay session-only.
- **Section gear contents.** The `⚙` on each section is reserved space.
  Concrete content (e.g. "lock hit-rate at X%" on Discovery, "rebind
  REST port" on Integrations) is out of scope here.
- **"Show hashes ▾" expander.** Today the hash-table content is reached
  by clicking the underlined semantic tokens. The expander needs a new
  view that lists the captured hashes per group. Layout TBD.

---

## References

- Listeningway overlay: `F:\Replica\NAS\Files\repo\github\gposingway\Listeningway\src\overlay\overlay.cpp`
- Listeningway icon atlas: `F:\Replica\NAS\Files\repo\github\gposingway\Listeningway\src\overlay\icon_atlas.{h,cpp}`
- Lucide icons: `F:\Replica\NAS\Files\repo\github\gposingway\Listeningway\third_party\lucide/`
- Current Shadingway overlay: `ui/overlay.cpp` at v0.18.0 baseline
- Project philosophy: `docs/PHILOSOPHY.md` ("everything has a signature, everything has a shape")
