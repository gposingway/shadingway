# v0.17 — UI Bypass + Dalamud coexistence

## Why this exists

Today (v0.16.16) the UI Bypass module is **degraded** with 3 historical
`SEH: ACCESS_VIOLATION (0xC0000005)` faults out of ~73 million
invocations. The boundary-defense (`safe_call`) caught them; the game
never crashed; but bypass is currently set to OFF and the auto-disable
fired once. No new faults have appeared since `BootSequencer` reached
`PipelinesStable`, which we added explicitly to gate UI Bypass against
startup races.

Empirically:

- The 3 faults happened during the FFXIV boot sequence.
- They coincide (the user observed) with Dalamud loading its addons.
- Once the game is steady-state, UI Bypass runs cleanly.

This plan covers two distinct concerns:

1. **Coexist with Dalamud** so the addon-load race goes away cleanly.
2. **Bring UI Bypass up to REST's pattern** — continuous state capture
   + apply after `render_effects()` — so the eventual call is robust
   even if Dalamud (or anything else) shifts state mid-frame.

The order matters. (1) is small and likely fixes the SEH faults
without (2). (2) is the bigger structural move that makes the bypass
robust against arbitrary co-existing addons.

## (1) Dalamud detection + boot phase

Modelled on `integration/rest_detector.{h,cpp}`. Add:

```
integration/dalamud_detector.{h,cpp}
   detect_dalamud() — scans for Dalamud's presence in the process
       * loaded module (`Dalamud.dll`, `Dalamud.Boot.dll`)
       * registered window class names (`ImGuiOverlay`, etc.)
       * IPC named pipes if Dalamud exposes any
   DalamudInfo { detected, version (if obtainable), module_path }
```

Run from `dllmain.cpp` at addon load (same loader-lock-safe pattern
as `rest_detector`). Expose via `/api/v1/info` under `dalamud`:

```json
"dalamud": { "detected": true, "version": "...", "module_path": "..." }
```

Wire a new `BootPhase::DalamudReady`:

```cpp
enum class BootPhase : uint8_t {
    AddonLoaded       = 0,
    DeviceReady       = 1,
    RuntimeReady      = 2,
    FirstPresent      = 3,
    ResolutionSettled = 4,
    PipelinesStable   = 5,
    DalamudReady      = 6,   // NEW
};
```

Promotion criteria: if Dalamud was detected at startup, wait until
`DalamudReady` before opening the UI Bypass gate. The "Dalamud is now
ready" signal is the cheapest of:

- An IPC handshake (if Dalamud exposes one — investigate)
- A heartbeat of `init_pipeline` quietness — if Dalamud's
  `ImGuiOverlay` shader pipeline has been created AND the pipeline
  cache has been quiet for `kPipelinesStableQuietFrames` AFTER that
  observation
- Worst case: N seconds after `PipelinesStable` (timer, but only as
  fallback)

Module requirement update in `dllmain.cpp`:

```cpp
// Was: bs.register_required_phase(modules::kUiBypass, BootPhase::PipelinesStable);
bs.register_required_phase(modules::kUiBypass, BootPhase::DalamudReady);
```

When Dalamud is NOT detected, `DalamudReady` is satisfied trivially
upon entering `PipelinesStable` (no Dalamud to wait for).

**Expected outcome:** the 3 SEH faults stop appearing. UI Bypass can
default to ON.

## (2) Continuous state capture (REST pattern)

REST's `RenderingEffectManager::RenderEffects` ends with:

```cpp
if (rendered) {
    cmd_list->get_private_data<state_tracking>().apply(cmd_list);
}
```

There's no `state_tracking.capture(cmd_list)` immediately before
`render_effects()`. REST relies on the `state_tracking` private-data
struct being continuously updated by per-event hooks: every
`bind_render_targets`, `bind_pipeline`, `bind_viewports`,
`bind_pipeline_states`, `push_descriptors` is mirrored into the
private data. When the bypass fires, the state is already there.

Our current `ui_bypass.cpp`:

```cpp
auto snap = pipeline::state_tracking::capture(cl);
rt->render_effects(cl, {0}, {0});
pipeline::state_tracking::apply(cl, snap);
```

The `capture()` call reads the per-cmd_list state THE MOMENT THE
BYPASS FIRES. If the per-event hooks haven't filled all fields by
then (race, or a state field we don't track), `capture()` returns
an incomplete snapshot and `apply()` restores stale state — the
game's subsequent draws break and we may see an SEH.

The refactor:

- Continuously update the snapshot via per-event hooks. Most of this
  is ALREADY done in `command_list_state.h` (current_pipeline,
  viewports, scissors, blend_constant, sample_mask, etc.).
- Drop the immediate-`capture()` call.
- `state_tracking::apply()` reads the current cmd_list state directly
  and re-binds it.

Files to touch:

- `pipeline/state_tracking.{h,cpp}` — verify it captures every field
  REST does. Compare against `REST/src/StateTracking.cpp:30-180`.
  Notable additions we may be missing:
  - Stencil refs (front/back)
  - Depth-bias (3 fields)
  - Topology
  - Bound vertex/index buffers (REST tracks these)
- `extraction/ui_bypass.cpp` — drop `capture()` call; just call
  `render_effects()` + `apply()`.

## Risk assessment

| Concern | Mitigation |
|---|---|
| `render_effects()` itself can SEH (ReShade bug, GPU TDR, etc.) | `safe_call(kUiBypass, ...)` already wraps the whole thing |
| `apply()` writes to invalid state if cmd_list got reset mid-frame | Continuous tracking means even a reset cmd_list has fresh state |
| Dalamud detection false-positives (some other module named Dalamud*) | Version check + module-path check together |
| Dalamud detection false-negatives | If not detected, `DalamudReady` falls back to `PipelinesStable` + safety delay |

## Verification plan

1. **Phase A — Dalamud detection only.** Ship without (2). UI Bypass
   stays off-by-default but the new `DalamudReady` phase exists. Verify
   `/api/v1/info` shows `dalamud.detected`. Verify boot sequencer
   panel shows the new phase. Don't enable UI Bypass yet.
2. **Phase B — Enable UI Bypass after `DalamudReady`.** Toggle ON in
   the overlay. Verify no new SEH faults in module health for ~10 min
   of normal play.
3. **Phase C — Visual verification.** Enable a strong ReShade effect
   (e.g. ReShade's CRT.fx). Open the FFXIV menu. The world behind the
   menu should be CRT-affected; the menu itself should NOT be. This is
   the load-bearing user-facing outcome.
4. **Phase D — Continuous state capture (the bigger refactor).** Only
   if Phase B/C surfaces NEW SEH faults that the boundary-defense
   reveals. Otherwise (2) is YAGNI.

## When to do which

- **v0.17.0** = Phase A (Dalamud detection) + Phase B + Phase C.
  Likely sufficient if the user's hypothesis is right.
- **v0.17.1+** = Phase D if needed.

## Out of scope

- The `state_tracking` module's resource tracker (REST has one;
  we don't). Only needed if we ever extract via probe.
- Format-specific render_effects (RTV + sRGB variant). Our current
  `runtime->render_effects(cmd_list, {0}, {0})` lets ReShade pick.
- DX9/DX12/Vulkan. FFXIV is DX11 only.

## Anti-goals

- Don't rewrite `state_tracking.cpp` unless Phase D demands it.
- Don't change UI Bypass default to ON in cooperative mode (REST owns
  the bypass there).
- Don't add a "wait N seconds after Dalamud detection" timer if a
  better signal exists. Real-world signal > timer.
