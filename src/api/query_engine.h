// shadingway/src/api/query_engine.h
//
// Generic, composable query interface over the addon's introspectable
// state. The motivation: every debug session was producing a new
// "I need this filter" patch with rebuild + relaunch. Instead, model
// every queryable surface (observations, shaders, signatures,
// surfaces, logs) as a "source" of JSON records and answer arbitrary
// where/sort/select/limit/aggregate questions at read time.
//
// Roughly GraphQL in spirit but JSON-shaped and flat (no joins / no
// nested relations). Query body:
//
//   POST /api/v1/query
//   {
//     "source":  "ui_bypass_observations",
//     "where":   [{"field":"decision","op":"eq","value":"fired"},
//                 {"field":"rt_format","op":"in","value":[28, 87]}],
//     "sort":    [{"field":"frame","dir":"desc"}],
//     "select":  ["frame","sha256","rt_format"],
//     "limit":   20
//   }
//
//   POST /api/v1/query
//   {
//     "source":    "shaders",
//     "where":     [{"field":"group","op":"eq","value":"UI"},
//                   {"field":"output_count","op":"gte","value":1}],
//     "aggregate": {"group_by":"output_count","metric":"count"}
//   }
//
// Supported predicate ops: eq, ne, lt, lte, gt, gte, in, prefix.
// Supported aggregate metrics: count, sum:<field>, avg:<field>,
//                              min:<field>, max:<field>.
//
// Adding a new queryable surface = registering a new source function
// that yields `vector<json>`. No engine changes needed.

#pragma once

#include <nlohmann/json.hpp>

#include <functional>
#include <string>
#include <vector>

namespace shadingway::api::query {

// Source provider: yields a flat vector of JSON records for the named
// "table". Each record is a JSON object whose keys are the field
// names usable by where/sort/select.
using SourceProvider = std::function<std::vector<nlohmann::json>()>;

void register_source(std::string name, SourceProvider provider);

// Result envelope is always: {count, items} OR
// {count, items, aggregate: {...}} when ?aggregate is in the query.
// Errors come back as 4xx with {error: "..."} via the caller.
struct ExecuteResult {
    bool             ok = true;
    int              http_status = 200;
    std::string      error;
    nlohmann::json   body;
};

// Parse + execute a query body. The caller (server.cpp) handles HTTP
// glue; this function is HTTP-agnostic for testability.
ExecuteResult execute(const nlohmann::json& body);

// Enumerates registered source names. Used by the /api/v1/query GET
// handler to advertise what's queryable.
std::vector<std::string> registered_sources();

} // namespace shadingway::api::query
