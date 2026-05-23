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

#include "../domain/shader.h"

#include <reshade.hpp>

#include <array>
#include <cstddef>

namespace shadingway::infra {

// Push the classification result for the given ShaderId out to every
// pipeline that maps to it. Called from the background analysis
// worker after classify(); makes the cached group visible to the
// hot-path observe_draw on the next bind. No-op if the ShaderId
// hasn't been registered yet (rare race; next on_init_pipeline
// resolves it).
void publish_pipeline_classification(const domain::ShaderId& id,
                                      domain::ShaderGroup group);

// Per-group breakdown of pipelines whose `bound` flag is set. Used
// by /api/v1/diagnostics now that we no longer maintain
// Shader::bind_count on the hot path.
std::array<std::size_t, static_cast<std::size_t>(domain::ShaderGroup::Count)>
aggregate_bound_pipelines_by_group();

// Atomic mirror of Session.frame_index updated every present. Read
// by hot-path publishing observers to avoid copying the Session
// struct under the repository mutex per draw. Returns 0 until the
// first present completes.
uint64_t current_frame();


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
