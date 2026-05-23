// shadingway/src/composition.h
//
// Composition-root re-entry points. main.cpp wires these up at addon
// load; the HTTP API calls them when Configuration changes so the
// dependent state (seed maps, signature library, publishing mode,
// debug log gate) gets re-applied without an addon reload.

#pragma once

namespace shadingway::composition {

// Re-parse seed INI + reset Layer-2 library. Called at boot AND from
// /api/v1/config when a seed path changes.
void wire_classification_service();

// Re-evaluate Configuration.publishing_mode_override; falls back to
// REST detection when override == Auto. Idempotent.
void apply_publishing_mode();

// Apply Configuration.debug_logging to the logging gate. Idempotent.
void apply_debug_logging();

// Apply Configuration.enabled to the bridge's master flag. When the
// flag transitions true → false we also release every published
// surface so community shaders don't keep sampling a frozen SRV.
// Idempotent.
void apply_enabled();

// Apply Configuration.ui_bypass_enabled to UiBypassService. Drives
// whether ReShade's render_effects fires on the first UI draw of
// each frame so post-processing doesn't blur the HUD. Idempotent.
void apply_ui_bypass();

} // namespace shadingway::composition
