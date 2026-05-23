// shadingway/ui/overlay.h
//
// ReShade overlay registration. Phase 0 registers an empty callback so the
// "Shadingway" tab appears in the ReShade UI without dragging in ImGui yet.
// Phase 1+ wires ImGui in to render diagnostics + buffer toggles + the REST
// definition-update button.

#pragma once

#include <reshade.hpp>

namespace shadingway::ui {

void register_overlay();
void unregister_overlay();

// Runtime lifecycle hooks for overlay-owned GPU resources (icon atlas).
// Called by pipeline::event_router::on_(init|destroy)_effect_runtime.
void on_init_effect_runtime(reshade::api::effect_runtime* runtime);
void on_destroy_effect_runtime(reshade::api::effect_runtime* runtime);

} // namespace shadingway::ui
