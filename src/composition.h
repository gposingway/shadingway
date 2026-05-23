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

} // namespace shadingway::composition
