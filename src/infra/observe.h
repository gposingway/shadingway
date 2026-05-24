// shadingway/src/infra/observe.h
//
// Generic event-emission layer. ONE ring, ONE query source, ANY
// subsystem. Replaces the pattern of "each subsystem owns its own
// observation ring + dedicated query source" with a single
// JSON-payload event stream that the query engine filters by
// `category` + arbitrary payload fields.
//
// Why this exists: every debug session was producing a new ring +
// source + endpoint. The query engine (v0.30.27) reduced the
// "filter at read" cost but capture-side instrumentation still
// required code + rebuild + relaunch for each new question. This
// layer makes instrumentation a one-liner:
//
//   SW_OBSERVE_EMIT(current_frame, "publishing_capture", dedup_key,
//       (nlohmann::json{{"semantic","DECALS"}, {"sha","abc..."}}));
//
// Per-frame dedup is opaque — caller passes any uint64_t key; events
// with the same key within one frame collapse to one entry. Pass 0
// to disable dedup.
//
// Stored as `events` source for /api/v1/query. The category field
// goes top-level (alongside frame/timestamp_us) so queries filter
// with the same predicate syntax as other sources.
//
// ─────────────────────────────────────────────────────────────────────
// Diagnostic gating (v0.30.34)
// ─────────────────────────────────────────────────────────────────────
// All per-draw emit() calls go through the SW_OBSERVE_EMIT macro,
// which compiles to ((void)0) when SHADINGWAY_DIAG is 0. The whole
// payload expression — including nlohmann::json construction,
// to_hex() conversions, std::string copies — is dropped from the
// release binary, eliminating the per-draw heap-allocation storm
// that was costing ~55fps in FFXIV's busy scenes.
//
// Release build: SHADINGWAY_DIAG=0 (production fast path)
// Debug build:   SHADINGWAY_DIAG=1 (full observation ring)

#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <vector>

#ifndef SHADINGWAY_DIAG
#define SHADINGWAY_DIAG 0
#endif

#if SHADINGWAY_DIAG
  #define SW_OBSERVE_EMIT(frame, category, dedup_key, payload_expr) \
      ::shadingway::observe::emit((frame), (category), (dedup_key), \
                                   (payload_expr))
#else
  #define SW_OBSERVE_EMIT(frame, category, dedup_key, payload_expr) \
      ((void)0)
#endif

namespace shadingway::observe {

// Record an event. Payload is merged with metadata (timestamp,
// frame, category) — pass any keys you want; queries can filter on
// any of them.
//
// `dedup_key` semantics:
//   - 0 (default behaviour: no dedup) — every call records an entry
//   - non-zero — events with the same key in the same frame collapse
//     to one ring entry. Caller decides what counts as "the same"
//     event (typically hash of category + identity fields like SHA
//     or surface name + decision).
void emit(uint64_t frame, std::string category, uint64_t dedup_key,
          nlohmann::json payload);

// Convenience overload — no dedup.
inline void emit(uint64_t frame, std::string category, nlohmann::json payload) {
    emit(frame, std::move(category), 0, std::move(payload));
}

// Snapshot of the entire ring (oldest-first). Used by the query
// engine source provider. Each event renders as a flat JSON object
// with at least: timestamp_us, frame, category, plus all payload
// fields lifted to top-level keys.
std::vector<nlohmann::json> snapshot();

} // namespace shadingway::observe
