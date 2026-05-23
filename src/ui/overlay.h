// shadingway/src/ui/overlay.h
//
// Minimal in-game ImGui overlay. Surfaces the essential domain state
// — session activity, publishing mode, counters, shader/surface
// breakdown — so the user can sanity-check what the addon is doing
// without leaving the game.
//
// The full v0.22 overlay (~2000 lines, training-cycle controls, job
// histograms, signature inspector, &c.) is intentionally not ported:
// the HTTP API already exposes every aggregate. Bring widgets back
// here only when they need to be operated in-game.

#pragma once

namespace shadingway::ui {

void register_overlay();
void unregister_overlay();

} // namespace shadingway::ui
