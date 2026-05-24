# `/api/v1/query` — Compositional Query Engine

The single most important debugging surface in Shadingway. Every queryable
piece of state (shader population, classification signatures, surface
publication, UI-bypass observations, log ring) is exposed as a flat
"source" of JSON records that you can filter / sort / project / aggregate
in one request.

This document is the deep reference. For a 30-second taste, run
`GET /api/v1/query` — the endpoint introspects itself.

---

## Philosophy

> "Avoid future rebuilds. Make it so everything can be categorized."

Every new debug question used to require a code change: a new filter
parameter, a new dedicated endpoint, a new schema. Then a build, then a
relaunch. Iteration cost was painful.

The query engine inverts this:

- Every subsystem registers as a **source** with a flat field schema.
- The engine handles `where` / `sort` / `select` / `limit` / `aggregate`
  generically — no source-specific logic.
- New debug questions are new **queries**, not new code.
- New observability surfaces are one `register_source()` call away — no
  engine changes, no rebuild.

What does NOT live in the query engine:

- Mutations. Use the dedicated endpoints
  (`POST /api/v1/shaders/{sha}/classify`, `PUT /api/v1/config`, etc.).
- Joins / relations. Sources are flat; correlate by cross-querying.
- Subscriptions / streams. Poll with cursors (`since_frame`, `since_seq`).

---

## Quick start

```bash
# What sources can I query?
curl http://127.0.0.1:48756/api/v1/query

# Most recent frames where the UI-bypass trigger fired:
curl -X POST http://127.0.0.1:48756/api/v1/query \
  -H 'Content-Type: application/json' \
  -d '{
    "source": "ui_bypass_observations",
    "where": [{"field":"decision","op":"eq","value":"fired"}],
    "sort":  [{"field":"frame","dir":"desc"}],
    "limit": 5
  }'

# How many shaders per group + provenance, just the ones being drawn:
curl -X POST http://127.0.0.1:48756/api/v1/query \
  -H 'Content-Type: application/json' \
  -d '{
    "source": "shaders",
    "where": [{"field":"bind_count","op":"gt","value":0}],
    "aggregate": {"group_by":"group","metric":"count"}
  }'
```

---

## Endpoints

| Method | Path | Behaviour |
|--------|------|-----------|
| `GET`  | `/api/v1/query` | Lists registered sources + supported operators + an example. Self-documenting. |
| `POST` | `/api/v1/query` | Executes a query. Body is JSON; see schema below. |

`POST` returns `400` on invalid JSON, `404` on unknown source. On success,
the response body is one of:

- **List form** (default): `{ source, count, total_matched, items }`
- **Aggregate form** (when `aggregate` is set): `{ source, total_matched, aggregate }`

---

## Query body schema

```json
{
  "source":    "<name>",
  "where":     [ <predicate>, ... ],
  "sort":      [ <sort_key>, ... ],
  "select":    [ "<field>", ... ],
  "limit":     <int>,
  "aggregate": { "group_by": "<field>", "metric": "<metric>" }
}
```

| Key | Type | Default | Notes |
|---|---|---|---|
| `source` | string | required | One of the registered source names. |
| `where` | array of predicates | `[]` | All predicates are AND-ed. |
| `sort` | array of sort keys | none | Multi-key stable sort. First key has highest priority. |
| `select` | array of strings | all fields | Field projection. Missing fields render as `null`. |
| `limit` | int | 100 (capped at 5000) | Ignored when `aggregate` is set. |
| `aggregate` | object | none | Short-circuits item listing; returns just the aggregation result. |

### Predicates

A predicate is an object with `field`, `op`, and `value`.

```json
{ "field": "rt_format", "op": "eq",     "value": 28 }
{ "field": "decision",  "op": "in",     "value": ["fired","skipped_wrong_target"] }
{ "field": "sha256",    "op": "prefix", "value": "57f06848" }
{ "field": "frame",     "op": "gte",    "value": 10000 }
{ "field": "evidence",  "op": "contains", "value": "manual" }
{ "field": "is_compute","op": "truthy" }
```

| `op` | Semantics |
|---|---|
| `eq` | Field equals value (JSON deep equality). |
| `ne` | Field not equal to value. |
| `lt`, `lte`, `gt`, `gte` | Three-way compare. Numbers numerically, strings lexicographically, booleans (`false < true`). Mixed-type = falsy. |
| `in` | `value` must be an array; field value must equal at least one element. |
| `prefix` | Both field and value must be strings; field starts with value. |
| `contains` | Both must be strings; value appears anywhere in field. |
| `truthy` | Field is non-zero / non-empty / true / non-null. `value` is ignored. |
| `falsy` | Inverse of `truthy`. |

Missing fields evaluate as `null`; predicates other than `falsy` against
`null` always fail.

### Sort keys

```json
{ "field": "frame", "dir": "desc" }
{ "field": "bind_count" }            // dir defaults to "asc"
```

`dir`: `"asc"` (default) or `"desc"`. Sort is stable; secondary keys
order ties.

### Aggregates

| Metric | Semantics |
|---|---|
| `count` | Number of records in the group. |
| `sum:<field>` | Sum of numeric `<field>`. Non-numeric values contribute zero. |
| `avg:<field>` | Arithmetic mean. |
| `min:<field>`, `max:<field>` | Numeric extreme. Returns `null` if the group is empty. |

Without `group_by`, the aggregate is computed over the entire filtered
set and returned as `{ metric, value }`. With `group_by`, the response is
an array of `{ <group_by_field>, metric, value }` rows — one per
distinct value of the group field.

---

## Registered sources

Each source is a flat JSON record set. Every field below can appear in
`where` / `sort` / `select` / `aggregate.group_by`.

### `events` — generic observation ring

Single ring (8192 entries) where every `observe::emit()` call from any
subsystem lands. Per-frame dedup at emit time collapses repeated events
within a frame (the caller picks the dedup granularity via a key hash).
Filter on `category` to scope.

| Field | Type | Notes |
|---|---|---|
| `timestamp_us` | uint64 | Microseconds since addon load. Set by `emit`. |
| `frame` | uint64 | Session-relative frame index. Set by `emit`. |
| `category` | string | Subsystem identifier (see below). |
| _payload_ | varies | Each category has its own field set (lifted to top-level keys). |

**Known categories + their payload schemas:**

#### `ui_bypass` — every classified UI draw the bypass service sees

Dedup: `(sha256, decision)` per frame.

| Field | Type | Notes |
|---|---|---|
| `pipeline_handle` | uint64 | ReShade pipeline handle. |
| `sha256` | string | Bound PS SHA-256. |
| `rt_width`, `rt_height` | uint32 | Bound RT 0 dimensions. |
| `rt_format` | uint32 | DXGI format value. |
| `decision` | string | `fired` \| `skipped_wrong_target` \| `skipped_already_fired` \| `skipped_no_target` \| `skipped_disabled` |

#### `publishing_capture` — every capture decision per (semantic, source shader)

Emitted by `PublishingService::observe_draw` and `observe_dispatch`
for each table entry the classified group matches. Dedup:
`(semantic, source_sha, decision)` per frame.

| Field | Type | Notes |
|---|---|---|
| `semantic` | string | `NORMALS`, `MATERIAL`, `DECALS`, `DECALS_WATER`, `ALBEDO`, `MOTIONVECTORS` |
| `source_group` | string | ShaderGroup of the draw the capture was triggered from. |
| `source_sha` | string | Pixel/compute shader SHA-256 that triggered the candidate capture. |
| `source_pipeline` | uint64 | Pipeline handle. |
| `rt_slot` (pixel) / `cs_uav_slot` (compute) | int | Slot the table entry pointed at (the OTHER field is absent). |
| `rt_width`, `rt_height` | uint32 | Bound source dimensions. |
| `rt_format` | uint32 | Source format (DXGI numeric). |
| `decision` | string | `captured` \| `skipped_size_mismatch` \| `skipped_format_mismatch` \| `skipped_shape_locked` \| `skipped_null_view` \| `skipped_null_resource` \| `skipped_not_texture_2d` |

**Recipes:**

```jsonc
// What's getting captured into NORMALS right now? Which source shaders?
{
  "source": "events",
  "where":  [{"field":"category","op":"eq","value":"publishing_capture"},
             {"field":"semantic","op":"eq","value":"NORMALS"},
             {"field":"decision","op":"eq","value":"captured"}],
  "sort":   [{"field":"frame","dir":"desc"}],
  "limit":  20
}

// Distinct source SHAs that ever fed each surface — find the canonical one
{
  "source": "events",
  "where":  [{"field":"category","op":"eq","value":"publishing_capture"},
             {"field":"decision","op":"eq","value":"captured"}],
  "aggregate": {"group_by":"semantic","metric":"count"}
}

// Per-surface format distribution — spot non-canonical first-locks
{
  "source": "events",
  "where":  [{"field":"category","op":"eq","value":"publishing_capture"},
             {"field":"semantic","op":"eq","value":"DECALS_WATER"},
             {"field":"decision","op":"eq","value":"captured"}],
  "aggregate": {"group_by":"source_sha","metric":"count"}
}

// What categories are emitting? (discovery)
{
  "source": "events",
  "aggregate": {"group_by":"category","metric":"count"}
}
```

> **Future:** any new subsystem that wants instrumentation calls
> `observe::emit(frame, "my_category", dedup_key, {payload})` — no
> need to register a source, declare a schema, or add an endpoint.
> The query engine picks it up automatically; the only required doc
> update is adding the category's payload schema to this file.

### `shaders` — full shader repository

Every shader the addon has captured, with classification + observation
state.

| Field | Type | Notes |
|---|---|---|
| `sha256` | string | Lowercase hex. |
| `crc32` | uint32 | Pre-SHA legacy identifier; matches REST INI entries. |
| `is_compute` | bool | False = pixel. |
| `group` | string | `Normals`, `UI`, `DecalNormals`, `MotionVectors`, `None`, ... |
| `provenance` | string | How the classification was set: `layer1_seed`, `layer2_signature`, `manual`, `derived_from_training`, `layer3_probe`, `unknown`. |
| `confidence` | float | 0.0–1.0. |
| `evidence` | string | Free-form classifier rationale. |
| `bytecode_size` | uint64 | DXBC size in bytes. |
| `input_count` | uint64 | ISGN element count. |
| `output_count` | uint64 | OSGN element count. |
| `has_rdef` | bool | RDEF (constant-buffer reflection) parsed cleanly. |
| `bind_count` | uint64 | Legacy field (no longer maintained on the hot path; will be 0). |
| `first_seen_frame` | uint64 | Frame the addon first observed this pipeline being bound. |
| `last_seen_frame` | uint64 | Most recent bind. |

**Recipes:**

```jsonc
// Auto-derived UI signature's catchment — useful to spot over-permissive sigs
{
  "source": "shaders",
  "where":  [{"field":"group","op":"eq","value":"UI"},
             {"field":"provenance","op":"eq","value":"layer2_signature"}],
  "aggregate": {"group_by":"output_count","metric":"count"}
}

// The biggest 10 pixel shaders we've seen — usually material shaders
{
  "source": "shaders",
  "where":  [{"field":"is_compute","op":"eq","value":false}],
  "sort":   [{"field":"bytecode_size","dir":"desc"}],
  "select": ["sha256","group","input_count","output_count","bytecode_size"],
  "limit":  10
}

// Manual classifications — what have we hand-tagged?
{
  "source": "shaders",
  "where":  [{"field":"provenance","op":"eq","value":"manual"}],
  "select": ["sha256","group","evidence"]
}
```

### `signatures` — Layer-2 signature library

The active classification signature library. Builtins (recompiled into
the addon) + persisted (loaded from `shadingway-state.json`).

| Field | Type | Notes |
|---|---|---|
| `name` | string | Signature identifier. Builtins have human names; derived ones look like `auto:UI`. |
| `group` | string | ShaderGroup this signature classifies into. |
| `persisted` | bool | True = loaded from state file; false = hand-curated builtin. |
| `confidence` | int | Tiebreaker priority when multiple signatures match. |
| `min_bytecode_size`, `max_bytecode_size` | uint64 | Bytecode-length window (0 = unbounded). |
| `required_output_count` | uint64 | Count of OSGN predicates. |
| `required_input_count` | uint64 | Count of ISGN predicates. |
| `rationale` | string | Free-form description. |

**Recipes:**

```jsonc
// What signatures are persisted (will survive next launch)?
{
  "source": "signatures",
  "where":  [{"field":"persisted","op":"eq","value":true}],
  "select": ["name","group","confidence"]
}
```

### `surfaces` — engine-texture publication state

One row per `Surface` registered with the publishing service. Joins the
domain Surface aggregate's identity fields with the live publishing
snapshot.

| Field | Type | Notes |
|---|---|---|
| `name` | string | `NORMALS`, `MATERIAL`, `DECALS`, `DECALS_WATER`, `ALBEDO`, `MOTIONVECTORS`. |
| `kind` | string | `texture` (only kind currently used). |
| `bound` | bool | Has `runtime->update_texture_bindings` been called? |
| `copy_count` | uint64 | Successful captures so far. |
| `last_capture_frame` | uint64 | Most recent capture. |
| `locked_width`, `locked_height`, `locked_format` | uint32 | The shape this surface's owned texture was pinned to on first capture. Subsequent draws at any other shape go to `skipped_shape_mismatch`. |
| `skipped_shape_mismatch` | uint64 | Per-surface count of source draws rejected for shape mismatch. |
| `last_error` | string | Most recent capture error, if any. |

**Recipes:**

```jsonc
// Which surfaces have actually published?
{
  "source": "surfaces",
  "where":  [{"field":"bound","op":"eq","value":true}],
  "select": ["name","copy_count","locked_format"]
}

// Surfaces with excessive shape mismatches (probably wrong format predicate)
{
  "source": "surfaces",
  "where":  [{"field":"skipped_shape_mismatch","op":"gt","value":10000}],
  "select": ["name","skipped_shape_mismatch","locked_format","copy_count"]
}
```

### `logs` — recent log ring

The last 512 log entries (info / warning / error). Useful for confirming
a specific event happened, or chronological sequencing.

| Field | Type | Notes |
|---|---|---|
| `seq` | uint64 | Monotonic counter across the session. Use as a cursor for `since_*`. |
| `level` | int | ReShade log level (0=error, 1=warning, 2=info, 3=debug). |
| `timestamp_us` | uint64 | Microseconds since addon load. |
| `message` | string | Log text. |

**Recipes:**

```jsonc
// Errors + warnings only
{
  "source": "logs",
  "where":  [{"field":"level","op":"lt","value":2}],
  "sort":   [{"field":"seq","dir":"desc"}],
  "limit":  20
}

// Did publishing bind anything since boot?
{
  "source": "logs",
  "where":  [{"field":"message","op":"prefix","value":"publishing: bound"}],
  "sort":   [{"field":"seq","dir":"asc"}]
}
```

---

## Worked example: how the UI-bypass bug was diagnosed

Effects disappeared in some FFXIV scenes when DoF was enabled. With the
query engine in place, the diagnosis ran entirely against a live binary
— no addon rebuilds between hypothesis and verification:

```jsonc
// 1. Which formats are we firing on?
{
  "source": "ui_bypass_observations",
  "where":  [{"field":"decision","op":"eq","value":"fired"}],
  "aggregate": {"group_by":"rt_format","metric":"count"}
}
// → 100% of fires on rt_format=10 (R16G16B16A16_FLOAT, HDR intermediate)
//   But publishing.backbuffer_format=28 (R8G8B8A8_UNORM, the real backbuffer)

// 2. Are there ALSO UI draws on the real backbuffer format? (skipped_already_fired
//    means we missed them because the gate already triggered)
{
  "source": "ui_bypass_observations",
  "where":  [{"field":"decision","op":"eq","value":"skipped_already_fired"}],
  "aggregate": {"group_by":"rt_format","metric":"count"}
}
// → 100% of skipped_already_fired on rt_format=28. Five distinct UI shaders
//   waiting downstream, all bypassed.

// 3. → Fix: gate the trigger on backbuffer resource handle (eventually
//   handle-match for HDR-proofing in v0.30.29).
```

The bug went from "spinning the camera around makes effects disappear"
to a one-line gate change in about 15 minutes of API interaction.

---

## Adding a new source

The whole point of this engine: future debug surfaces shouldn't need
engine changes.

```cpp
// In src/api/server.cpp's register_query_sources():
shadingway::api::query::register_source("my_source", [] {
    std::vector<nlohmann::json> records;
    // Walk your in-memory state; build flat records.
    for (const auto& thing : your_collection()) {
        records.push_back({
            {"id",         thing.id},
            {"is_active",  thing.active},
            {"score",      thing.score},
            {"created_at", thing.created_at},
        });
    }
    return records;
});
```

That's it. The engine handles every `where` / `sort` / `aggregate` /
`select` your callers throw at it. Update this doc with the new source's
field schema.

**Conventions:**

- Field names are `lower_snake_case` and stable. Renames break clients.
- Use ints for enums where the underlying type is small (ShaderGroup,
  Decision, format) so they sort/compare numerically. Use strings for
  enums when the symbolic form is more useful (provenance, decision,
  group name).
- Avoid nested objects in records — keep the schema flat for predicate
  simplicity. Lift nested fields up with prefixed names if you need them
  (`first_rt_format`, not `first.rt_format`).
- Record sets should be reasonably sized (up to ~tens of thousands).
  Bigger collections need their own ad-hoc endpoint with push-down
  predicates.
