// shadingway/src/infra/reshade_bridge.h
//
// Translates ReShade events into aggregate mutations + runs background
// workers for the analysis pipeline (hashing, parsing). All ReShade-API
// coupling lives here. The domain doesn't know what ReShade is.
//
// Hot-path principles (kept from the v0.22 audit):
//   - No allocations or locks on the per-draw / per-dispatch paths.
//     Bind notes are atomic counter bumps.
//   - All heavy work (hash/parse/classify) deferred to background
//     workers, rate-limited so startup doesn't saturate the machine.
//   - No work is *skipped* — only deferred. (ADR 0002's load-bearing
//     principle.)

#pragma once

#include <reshade.hpp>

namespace shadingway::infra {

// Register all ReShade event handlers. Call from the composition root
// after the aggregates and services are wired up.
void register_reshade_events();

// Unregister handlers. Call from the composition root on addon detach.
void unregister_reshade_events();

// Start / stop the background workers (SHA + DXBC parsing). Called
// implicitly by register/unregister.
void start_background_workers();
void stop_background_workers();

// Master enable flag mirrored from Configuration.enabled. Read on
// every hot-path event handler (single atomic load — no lock). When
// false the handlers bail before doing meaningful work. Drives the
// addon's "make it inert" toggle for testing / perf isolation.
void set_addon_enabled(bool on);
bool addon_enabled();

} // namespace shadingway::infra
