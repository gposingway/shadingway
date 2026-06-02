// shadingway/src/api/server.cpp
//
// cpp-httplib loopback server, ~20 endpoints organised by aggregate.
// All responses application/json.

#include "pch.h"

#include "server.h"

#include "../composition.h"
#include "../domain/classification_service.h"
#include "../domain/configuration.h"
#include "../domain/publishing_service.h"
#include "../domain/session.h"
#include "../domain/shader.h"
#include "../domain/surface.h"
#include "../domain/ui_bypass_service.h"
#include "query_engine.h"
#include "../infra/dxbc.h"
#include "../infra/dxbc_rdef.h"
#include "../infra/logging.h"
#include "../infra/observe.h"
#include "../infra/reshade_bridge.h"
#include "../infra/rest.h"
#include "../infra/sha256.h"
#include "../infra/signature_evaluator.h"
#include "../infra/signature_synthesizer.h"
#include "../infra/state_repository.h"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <memory>
#include <thread>
#include <unordered_set>

namespace shadingway::api {

namespace {

constexpr const char* kBindAddr = "127.0.0.1";
constexpr int         kPort     = 48756;
constexpr const char* kJsonMime = "application/json";

std::unique_ptr<httplib::Server>  g_server;
std::thread                       g_thread;
std::atomic<bool>                 g_running{false};

// ─────────────────────────────────────────────────────────────────────
// JSON serialisation helpers (one per aggregate / value object)
// ─────────────────────────────────────────────────────────────────────

nlohmann::json to_json(const domain::ShaderId& id) {
    return {
        {"sha256",     ::shadingway::pipeline::to_hex(id.sha256)},
        {"crc32",      id.crc32},
        {"is_compute", id.is_compute},
    };
}

nlohmann::json to_json(const domain::Classification& c) {
    return {
        {"group",      domain::group_name(c.group)},
        {"provenance", domain::provenance_name(c.provenance)},
        {"confidence", c.confidence},
        {"evidence",   c.evidence},
    };
}

nlohmann::json to_json(const domain::ObservationStats& o) {
    return {
        {"bind_count",       o.bind_count},
        {"first_seen_frame", o.first_seen_frame},
        {"last_seen_frame",  o.last_seen_frame},
    };
}

nlohmann::json to_json(const ::shadingway::pipeline::DxbcSignatureElement& e) {
    return {
        {"semantic_name",    e.semantic_name},
        {"semantic_index",   e.semantic_index},
        {"register_index",   e.register_index},
        {"component_mask",   e.component_mask},
        {"component_type",   ::shadingway::pipeline::component_type_name(e.component_type)},
        {"system_value",     e.system_value},
    };
}

nlohmann::json to_json(const ::shadingway::pipeline::CbVariable& v) {
    return {
        {"name",          v.name},
        {"offset_bytes",  v.start_offset_bytes},
        {"size_bytes",    v.size_bytes},
        {"class",         ::shadingway::pipeline::cb_var_class_name(v.var_class)},
        {"base_type",     ::shadingway::pipeline::cb_var_base_name(v.base_type)},
        {"rows",          v.rows},
        {"columns",       v.columns},
        {"element_count", v.element_count},
    };
}

nlohmann::json to_json(const ::shadingway::pipeline::CbDescriptor& cb) {
    nlohmann::json vars = nlohmann::json::array();
    for (const auto& v : cb.variables) vars.push_back(to_json(v));
    return {
        {"name",       cb.name},
        {"bind_point", cb.bind_point},
        {"size_bytes", cb.size_bytes},
        {"variables",  vars},
    };
}

nlohmann::json to_json(const ::shadingway::pipeline::ParsedRdef& r) {
    nlohmann::json cbs = nlohmann::json::array();
    for (const auto& cb : r.constant_buffers) cbs.push_back(to_json(cb));
    return {
        {"valid",            r.valid},
        {"major_version",    r.major_version},
        {"minor_version",    r.minor_version},
        {"constant_buffers", cbs},
    };
}

nlohmann::json to_json(const domain::DxbcFeatures& f) {
    return {
        {"valid",         f.valid},
        {"bytecode_size", f.bytecode_size},
        {"input_count",   f.inputs.size()},
        {"output_count",  f.outputs.size()},
        {"has_rdef",      f.rdef.has_value()},
    };
}

// Detailed view: includes the per-element signature arrays + full RDEF.
// Used by /api/v1/shaders/{sha} (single-shader endpoint only). The list
// endpoint stays terse via to_json().
nlohmann::json to_json_detailed(const domain::DxbcFeatures& f) {
    nlohmann::json inputs  = nlohmann::json::array();
    nlohmann::json outputs = nlohmann::json::array();
    for (const auto& e : f.inputs)  inputs.push_back(to_json(e));
    for (const auto& e : f.outputs) outputs.push_back(to_json(e));
    nlohmann::json doc = {
        {"valid",         f.valid},
        {"bytecode_size", f.bytecode_size},
        {"inputs",        inputs},
        {"outputs",       outputs},
    };
    if (f.rdef.has_value()) doc["rdef"] = to_json(*f.rdef);
    return doc;
}

nlohmann::json to_json(const infra::OutputPredicate& p) {
    return {
        {"semantic_name",   p.semantic_name},
        {"register_index",  p.register_index},
        {"component_mask",  p.component_mask},
        {"component_type",  ::shadingway::pipeline::component_type_name(p.component_type)},
        {"label",           p.label},
    };
}

nlohmann::json to_json(const infra::InputPredicate& p) {
    return {
        {"semantic_name",  p.semantic_name},
        {"register_index", p.register_index},
        {"label",          p.label},
    };
}

const char* shader_type_req_name(infra::ShaderTypeRequirement r) {
    switch (r) {
        case infra::ShaderTypeRequirement::Any:     return "any";
        case infra::ShaderTypeRequirement::Pixel:   return "pixel";
        case infra::ShaderTypeRequirement::Compute: return "compute";
    }
    return "unknown";
}

nlohmann::json to_json(const infra::GroupSignature& sig) {
    nlohmann::json req_outputs = nlohmann::json::array();
    nlohmann::json req_inputs  = nlohmann::json::array();
    for (const auto& p : sig.required_outputs) req_outputs.push_back(to_json(p));
    for (const auto& p : sig.required_inputs)  req_inputs.push_back(to_json(p));

    nlohmann::json doc = {
        {"name",        sig.name},
        {"group",       domain::group_name(sig.group)},
        {"rationale",   sig.rationale},
        {"shader_type", shader_type_req_name(sig.shader_type)},
        {"confidence",  sig.confidence},
        {"required_outputs", req_outputs},
        {"required_inputs",  req_inputs},
        {"min_bytecode_size", sig.min_bytecode_size},
        {"max_bytecode_size", sig.max_bytecode_size},
    };
    if (sig.exact_output_count.has_value()) doc["exact_output_count"] = *sig.exact_output_count;
    if (sig.min_output_count.has_value())   doc["min_output_count"]   = *sig.min_output_count;
    if (sig.max_output_count.has_value())   doc["max_output_count"]   = *sig.max_output_count;
    if (sig.min_input_count.has_value())    doc["min_input_count"]    = *sig.min_input_count;
    if (sig.max_input_count.has_value())    doc["max_input_count"]    = *sig.max_input_count;
    return doc;
}

nlohmann::json to_json(const infra::DerivationResult& r) {
    return {
        {"group",              domain::group_name(r.group)},
        {"members",            r.members},
        {"true_positives",     r.true_positives},
        {"false_negatives",    r.false_negatives},
        {"conflict_positives", r.conflict_positives},
        {"wild_positives",     r.wild_positives},
        {"confidence",         r.confidence},
        {"acceptable",         r.acceptable},
        {"notes",              r.notes},
        {"candidate",          to_json(r.candidate)},
    };
}

nlohmann::json to_json(const domain::Shader& s) {
    return {
        {"id",             to_json(s.id())},
        {"features",       to_json(s.features())},
        {"classification", to_json(s.classification())},
        {"observation",    to_json(s.observation())},
    };
}

nlohmann::json to_json(const domain::Configuration& c) {
    return {
        {"enabled",                  c.enabled()},
        {"seed_ini_path",            c.seed_ini_path()},
        {"rest_ini_path",            c.rest_ini_path()},
        {"rest_addon_path",          c.rest_addon_path()},
        {"publishing_mode_override", domain::publishing_mode_override_name(c.publishing_mode_override())},
        {"debug_logging",            c.debug_logging()},
        {"ui_bypass_enabled",        c.ui_bypass_enabled()},
    };
}

nlohmann::json to_json(const domain::Counters& c) {
    return {
        {"presents",   c.presents},
        {"draws",      c.draws},
        {"dispatches", c.dispatches},
        {"pipelines",  c.pipelines},
    };
}

nlohmann::json to_json(const domain::GameTarget& t) {
    return {
        {"exe_filename",    t.exe_filename},
        {"exe_path",        t.exe_path},
        {"file_version",    t.file_version},
        {"product_version", t.product_version},
    };
}

nlohmann::json to_json(const domain::Session& s) {
    return {
        {"activity",        domain::activity_name(s.activity())},
        {"publishing_mode", domain::publishing_mode_name(s.publishing_mode())},
        {"target",          to_json(s.target())},
        {"counters",        to_json(s.counters())},
        {"frame_index",     s.frame_index()},
        {"last_demotion_reason", s.last_demotion_reason()},
    };
}

// Two-arg form: enriches the Surface aggregate's static identity
// fields with the live capture/binding state from PublishingService's
// SurfaceSnapshot. Used by /api/v1/surfaces[/{name}] so we no longer
// pay a per-draw mutate_surface() under the repository mutex.
nlohmann::json to_json(const domain::Surface& s,
                       const domain::PublishingService::SurfaceSnapshot* snap) {
    nlohmann::json doc;
    doc["name"]  = s.name();
    // "kind" preserved for API back-compat — v0.30.35 dropped the
    // Uniform variant; texture is now the only published surface kind.
    doc["kind"]  = "texture";
    doc["bound"]              = snap ? snap->bound              : false;
    doc["capture_count"]      = snap ? snap->copy_count         : uint64_t{0};
    doc["last_capture_frame"] = snap ? snap->last_capture_frame : uint64_t{0};
    doc["last_error"]         = snap ? snap->last_error         : std::string{};
    return doc;
}

// Single-arg form for compatibility with callsites that don't have a
// PublishingService snapshot handy (e.g. /api/v1/state's surfaces
// dump). Returns zeroed live state.
nlohmann::json to_json(const domain::Surface& s) {
    return to_json(s, nullptr);
}

// ─────────────────────────────────────────────────────────────────────
// Response helpers
// ─────────────────────────────────────────────────────────────────────

void send_json(httplib::Response& res, const nlohmann::json& body, int status = 200) {
    res.status = status;
    res.set_content(body.dump(2), kJsonMime);
}

void send_error(httplib::Response& res, int status, const std::string& msg) {
    send_json(res, {{"error", msg}}, status);
}

// ─────────────────────────────────────────────────────────────────────
// Route registration
// ─────────────────────────────────────────────────────────────────────

void register_routes(httplib::Server& svr) {
    // CORS / preflight — loopback-only by construction, but the headers
    // make local-browser-based tools work.
    svr.set_default_headers({
        {"Access-Control-Allow-Origin",  "*"},
        {"Access-Control-Allow-Methods", "GET, POST, PUT, DELETE, PATCH"},
        {"Access-Control-Allow-Headers", "Content-Type"},
    });

    // ── Meta ──
    svr.Get("/api/v1/health", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, {{"ok", true}});
    });

    // ── Session ──
    svr.Get("/api/v1/session", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, to_json(infra::state_repository().session()));
    });

    // ── Shaders ──
    //
    // Rich query surface — filter / sort / limit at read time so we
    // don't need a rebuild for every new investigation question. All
    // filters are AND-ed.
    //
    // Identity:
    //   ?sha_prefix=<hex>        case-insensitive prefix match on SHA256
    //   ?crc32=<uint>            exact CRC32 match
    //   ?is_compute=true|false   filter by shader stage
    //
    // Classification:
    //   ?group=<GroupName>       e.g. Normals, UI, DecalNormals, None
    //   ?provenance=a,b          csv: unknown | layer1_seed | layer2_signature |
    //                                  layer3_probe | manual | derived_from_training
    //
    // DXBC shape:
    //   ?output_count=N             exact
    //   ?output_count_min / _max=N  range
    //   ?input_count=N              exact
    //   ?input_count_min / _max=N   range
    //   ?bytecode_min / _max=N      bytes
    //   ?has_rdef=true|false
    //
    // Observation:
    //   ?last_seen_min=<frame>   only shaders seen at frame >= N
    //   ?last_seen_max=<frame>   shaders seen at frame <= N
    //
    // Result control:
    //   ?sort_by=<field>         bytecode|inputs|outputs|last_seen|first_seen|sha
    //                            default: last_seen
    //   ?sort_desc=true|false    default true (newest/largest first)
    //   ?limit=N                 default 50, max 1000
    //   ?mode=items|summary      summary returns aggregate counts only
    //
    // Examples that would have previously needed a rebuild:
    //   ?group=UI&output_count=1&input_count_min=10        — investigate over-permissive UI sig
    //   ?provenance=layer2_signature&group=UI              — wild positives from auto:UI
    //   ?sort_by=bytecode&sort_desc=false&limit=20         — the simplest shaders we have
    //   ?last_seen_min=20000&group=None                    — actively-rendering unclassified
    //   ?mode=summary                                       — group counts
    svr.Get("/api/v1/shaders", [](const httplib::Request& req, httplib::Response& res) {
        // ── Parse all filters ──
        std::optional<domain::ShaderGroup> group_filter;
        if (req.has_param("group")) {
            const auto g = domain::parse_group(req.get_param_value("group"));
            if (g.has_value()) group_filter = *g;
        }

        // Provenance is a small enum; CSV parse it.
        auto parse_provenance = [](const std::string& s)
            -> std::optional<domain::ClassificationProvenance> {
            using P = domain::ClassificationProvenance;
            if (s == "unknown")                return P::Unknown;
            if (s == "layer1_seed")            return P::Layer1Seed;
            if (s == "layer2_signature")       return P::Layer2Signature;
            if (s == "layer3_probe")           return P::Layer3Probe;
            if (s == "manual")                 return P::Manual;
            if (s == "derived_from_training")  return P::DerivedFromTraining;
            return std::nullopt;
        };
        std::vector<domain::ClassificationProvenance> provenance_in;
        if (req.has_param("provenance")) {
            const auto csv = req.get_param_value("provenance");
            std::size_t start = 0;
            while (start <= csv.size()) {
                auto end = csv.find(',', start);
                if (end == std::string::npos) end = csv.size();
                if (const auto p = parse_provenance(csv.substr(start, end - start)); p.has_value())
                    provenance_in.push_back(*p);
                if (end == csv.size()) break;
                start = end + 1;
            }
        }

        std::optional<bool> is_compute_filter;
        if (req.has_param("is_compute")) {
            const auto v = req.get_param_value("is_compute");
            is_compute_filter = (v == "true" || v == "1");
        }

        std::optional<bool> has_rdef_filter;
        if (req.has_param("has_rdef")) {
            const auto v = req.get_param_value("has_rdef");
            has_rdef_filter = (v == "true" || v == "1");
        }

        auto parse_uint = [&](const char* key, uint64_t& out) {
            if (!req.has_param(key)) return false;
            try { out = std::stoull(req.get_param_value(key)); return true; }
            catch (...) { return false; }
        };

        std::optional<uint32_t> crc32_filter;
        { uint64_t v = 0; if (parse_uint("crc32", v)) crc32_filter = static_cast<uint32_t>(v); }

        std::string sha_prefix;
        if (req.has_param("sha_prefix")) {
            sha_prefix = req.get_param_value("sha_prefix");
            for (auto& c : sha_prefix) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }

        std::optional<std::size_t> output_count_exact;
        std::size_t output_count_min = 0;
        std::size_t output_count_max = SIZE_MAX;
        std::optional<std::size_t> input_count_exact;
        std::size_t input_count_min  = 0;
        std::size_t input_count_max  = SIZE_MAX;
        std::size_t bytecode_min     = 0;
        std::size_t bytecode_max     = SIZE_MAX;
        uint64_t    last_seen_min    = 0;
        uint64_t    last_seen_max    = UINT64_MAX;
        {
            uint64_t v = 0;
            if (parse_uint("output_count",     v)) output_count_exact = static_cast<std::size_t>(v);
            if (parse_uint("output_count_min", v)) output_count_min   = static_cast<std::size_t>(v);
            if (parse_uint("output_count_max", v)) output_count_max   = static_cast<std::size_t>(v);
            if (parse_uint("input_count",      v)) input_count_exact  = static_cast<std::size_t>(v);
            if (parse_uint("input_count_min",  v)) input_count_min    = static_cast<std::size_t>(v);
            if (parse_uint("input_count_max",  v)) input_count_max    = static_cast<std::size_t>(v);
            if (parse_uint("bytecode_min",     v)) bytecode_min       = static_cast<std::size_t>(v);
            if (parse_uint("bytecode_max",     v)) bytecode_max       = static_cast<std::size_t>(v);
            if (parse_uint("last_seen_min",    v)) last_seen_min      = v;
            if (parse_uint("last_seen_max",    v)) last_seen_max      = v;
        }

        std::size_t limit = 50;
        { uint64_t v = 0; if (parse_uint("limit", v)) limit = static_cast<std::size_t>(v); }
        if (limit == 0)    limit = 50;
        if (limit > 1000)  limit = 1000;

        const std::string sort_by = req.has_param("sort_by")
            ? req.get_param_value("sort_by") : std::string("last_seen");
        const bool sort_desc = !req.has_param("sort_desc") ||
            req.get_param_value("sort_desc") != "false";

        const std::string mode = req.has_param("mode")
            ? req.get_param_value("mode") : std::string("items");

        // ── Apply filters ──
        auto items = infra::state_repository().list_shaders(group_filter);

        auto matches = [&](const domain::Shader& s) -> bool {
            const auto& id = s.id();
            const auto& c  = s.classification();
            const auto& f  = s.features();
            const auto& o  = s.observation();

            if (is_compute_filter.has_value() && id.is_compute != *is_compute_filter) return false;
            if (crc32_filter.has_value() && id.crc32 != *crc32_filter) return false;
            if (!provenance_in.empty()) {
                bool any = false;
                for (auto p : provenance_in) if (c.provenance == p) { any = true; break; }
                if (!any) return false;
            }
            if (output_count_exact.has_value() && f.outputs.size() != *output_count_exact) return false;
            if (f.outputs.size() < output_count_min || f.outputs.size() > output_count_max) return false;
            if (input_count_exact.has_value()  && f.inputs.size()  != *input_count_exact)  return false;
            if (f.inputs.size()  < input_count_min  || f.inputs.size()  > input_count_max)  return false;
            if (f.bytecode_size < bytecode_min || f.bytecode_size > bytecode_max) return false;
            if (has_rdef_filter.has_value() && f.rdef.has_value() != *has_rdef_filter) return false;
            if (o.last_seen_frame < last_seen_min || o.last_seen_frame > last_seen_max) return false;
            if (!sha_prefix.empty()) {
                const auto hex = ::shadingway::pipeline::to_hex(id.sha256);
                if (hex.compare(0, sha_prefix.size(), sha_prefix) != 0) return false;
            }
            return true;
        };

        std::vector<domain::Shader> filtered;
        filtered.reserve(items.size());
        for (auto& s : items) if (matches(s)) filtered.push_back(std::move(s));

        // ── Summary mode short-circuits the sort + per-item serialise ──
        if (mode == "summary") {
            // Tally by group, by provenance, by output_count.
            constexpr std::size_t kGroupCount = static_cast<std::size_t>(domain::ShaderGroup::Count);
            std::array<std::size_t, kGroupCount> by_group{};
            std::array<std::size_t, 16> by_provenance{};
            std::array<std::size_t, 16> by_output_count{};
            std::size_t compute_n = 0;
            for (const auto& s : filtered) {
                const auto gi = static_cast<std::size_t>(s.classification().group);
                if (gi < kGroupCount) ++by_group[gi];
                const auto pi = static_cast<std::size_t>(s.classification().provenance);
                if (pi < by_provenance.size()) ++by_provenance[pi];
                const auto oc = s.features().outputs.size();
                if (oc < by_output_count.size()) ++by_output_count[oc];
                if (s.id().is_compute) ++compute_n;
            }
            nlohmann::json group_obj = nlohmann::json::object();
            for (std::size_t i = 0; i < kGroupCount; ++i) if (by_group[i] > 0)
                group_obj[domain::group_name(static_cast<domain::ShaderGroup>(i))] = by_group[i];
            nlohmann::json prov_obj = nlohmann::json::object();
            for (std::size_t i = 0; i < by_provenance.size(); ++i) if (by_provenance[i] > 0)
                prov_obj[domain::provenance_name(static_cast<domain::ClassificationProvenance>(i))] = by_provenance[i];
            nlohmann::json out_obj = nlohmann::json::object();
            for (std::size_t i = 0; i < by_output_count.size(); ++i) if (by_output_count[i] > 0)
                out_obj[std::to_string(i)] = by_output_count[i];
            send_json(res, {
                {"total_matched", filtered.size()},
                {"compute_count", compute_n},
                {"pixel_count",   filtered.size() - compute_n},
                {"by_group",       group_obj},
                {"by_provenance",  prov_obj},
                {"by_output_count", out_obj},
            });
            return;
        }

        // ── Sort ──
        auto cmp = [&](const domain::Shader& a, const domain::Shader& b) {
            auto key = [&](const domain::Shader& s) -> uint64_t {
                if      (sort_by == "bytecode")    return s.features().bytecode_size;
                else if (sort_by == "inputs")      return s.features().inputs.size();
                else if (sort_by == "outputs")     return s.features().outputs.size();
                else if (sort_by == "first_seen")  return s.observation().first_seen_frame;
                else if (sort_by == "sha")         {
                    // First 8 bytes of SHA as uint64 — gives stable ordering
                    uint64_t v = 0;
                    for (int i = 0; i < 8; ++i) v = (v << 8) | s.id().sha256[i];
                    return v;
                }
                /* default: last_seen */               return s.observation().last_seen_frame;
            };
            const auto ka = key(a), kb = key(b);
            return sort_desc ? (ka > kb) : (ka < kb);
        };
        std::sort(filtered.begin(), filtered.end(), cmp);

        // ── Serialise (with limit) ──
        nlohmann::json arr = nlohmann::json::array();
        for (std::size_t i = 0; i < filtered.size() && i < limit; ++i)
            arr.push_back(to_json(filtered[i]));

        send_json(res, {
            {"count",         arr.size()},
            {"total_matched", filtered.size()},
            {"items",         arr},
        });
    });

    svr.Get(R"(/api/v1/shaders/([0-9a-fA-F]{64}))",
            [](const httplib::Request& req, httplib::Response& res) {
        ::shadingway::pipeline::Sha256Digest sha;
        if (!::shadingway::pipeline::from_hex(req.matches[1].str(), sha)) {
            send_error(res, 400, "invalid sha256 hex"); return;
        }
        const auto s = infra::state_repository().find_shader_by_sha(sha);
        if (!s.has_value()) { send_error(res, 404, "no shader with that sha"); return; }
        // Detailed view: include full DXBC element arrays + RDEF.
        nlohmann::json doc = to_json(*s);
        doc["features_detailed"] = to_json_detailed(s->features());
        send_json(res, doc);
    });

    // Manual classification. Tag a shader with a group name; sets
    // provenance=Manual which is sticky across /control/reclassify
    // until DELETEd. Use this to bootstrap groups whose Layer-1 seed
    // hashes have drifted (e.g. DecalNormals on FFXIV 7.5 with the
    // 2024 INI). Once you've tagged ≥3 shaders for a group,
    // /training/run can derive a structural signature from them.
    //
    // Body: {"group": "DecalNormals", "evidence": "manual: ..."}
    // Evidence is optional; defaults to "manual classification via API".
    // Persists to shadingway-state.json on the next save.
    svr.Post(R"(/api/v1/shaders/([0-9a-fA-F]{64})/classify)",
             [](const httplib::Request& req, httplib::Response& res) {
        ::shadingway::pipeline::Sha256Digest sha;
        if (!::shadingway::pipeline::from_hex(req.matches[1].str(), sha)) {
            send_error(res, 400, "invalid sha256 hex"); return;
        }
        nlohmann::json body;
        try { body = nlohmann::json::parse(req.body); }
        catch (const std::exception& e) {
            send_error(res, 400, std::string("invalid JSON: ") + e.what()); return;
        }
        if (!body.is_object() || !body.contains("group") || !body["group"].is_string()) {
            send_error(res, 400, "body must be {\"group\":\"<GroupName>\", \"evidence\"?:\"...\"}");
            return;
        }
        const auto group_opt = domain::parse_group(body["group"].get<std::string>());
        if (!group_opt.has_value()) {
            send_error(res, 400, "unknown group name; see ShaderGroup enum"); return;
        }
        const auto existing = infra::state_repository().find_shader_by_sha(sha);
        if (!existing.has_value()) { send_error(res, 404, "no shader with that sha"); return; }

        domain::Classification c;
        c.group       = *group_opt;
        c.provenance  = domain::ClassificationProvenance::Manual;
        c.confidence  = 1.0f;
        c.evidence    = body.value("evidence", std::string("manual classification via API"));

        domain::ShaderId id{};
        id.sha256     = sha;
        id.crc32      = existing->id().crc32;
        id.is_compute = existing->id().is_compute;

        infra::state_repository().create_or_update_shader(id,
            [&](domain::Shader& s) { s.set_classification(c); });
        infra::state_repository().save();

        const auto updated = infra::state_repository().find_shader_by_sha(sha);
        send_json(res, {
            {"shader",     to_json(*updated)},
            {"persisted",  true},
            {"note",       "Manual provenance — sticky across /control/reclassify"},
        });
    });

    // Clear a manual classification. Re-runs auto classification
    // (Layer-1 seed → Layer-2 signature) against the shader so it
    // falls back to whatever the current rules say. Useful when you
    // mistagged something or want to test whether a newly-derived
    // signature picks it up automatically.
    svr.Delete(R"(/api/v1/shaders/([0-9a-fA-F]{64})/classify)",
               [](const httplib::Request& req, httplib::Response& res) {
        ::shadingway::pipeline::Sha256Digest sha;
        if (!::shadingway::pipeline::from_hex(req.matches[1].str(), sha)) {
            send_error(res, 400, "invalid sha256 hex"); return;
        }
        const auto existing = infra::state_repository().find_shader_by_sha(sha);
        if (!existing.has_value()) { send_error(res, 404, "no shader with that sha"); return; }
        if (existing->classification().provenance != domain::ClassificationProvenance::Manual) {
            send_json(res, {
                {"shader",  to_json(*existing)},
                {"removed", false},
                {"note",    "shader is not manually classified; nothing to clear"},
            });
            return;
        }
        const auto& cs = domain::classification_service();
        const auto fresh = cs.classify(existing->id(), existing->features());

        domain::ShaderId id{};
        id.sha256     = sha;
        id.crc32      = existing->id().crc32;
        id.is_compute = existing->id().is_compute;
        infra::state_repository().create_or_update_shader(id,
            [&](domain::Shader& s) { s.set_classification(fresh); });
        infra::state_repository().save();

        const auto updated = infra::state_repository().find_shader_by_sha(sha);
        send_json(res, {
            {"shader",    to_json(*updated)},
            {"removed",   true},
            {"new_group", domain::group_name(fresh.group)},
        });
    });

    // ── Surfaces ──
    svr.Get("/api/v1/surfaces", [](const httplib::Request&, httplib::Response& res) {
        const auto items = infra::state_repository().list_surfaces();
        const auto snaps = domain::publishing_service().surface_snapshots();
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& s : items) {
            const auto it = snaps.find(s.name());
            arr.push_back(to_json(s, it != snaps.end() ? &it->second : nullptr));
        }
        send_json(res, {{"count", arr.size()}, {"items", arr}});
    });

    svr.Get(R"(/api/v1/surfaces/([^/]+))",
            [](const httplib::Request& req, httplib::Response& res) {
        const auto name = req.matches[1].str();
        const auto s = infra::state_repository().find_surface(name);
        if (!s.has_value()) { send_error(res, 404, "no surface with that name"); return; }
        const auto snaps = domain::publishing_service().surface_snapshots();
        const auto it = snaps.find(name);
        send_json(res, to_json(*s, it != snaps.end() ? &it->second : nullptr));
    });

    // Release all owned textures + unbind every published SRV from
    // ReShade. Next valid observe_draw re-allocates and re-publishes.
    // Useful when a surface is suspected stale (e.g. after a long
    // session, after resolution toggling, or to verify the publish
    // pipeline is doing what we think it is).
    svr.Post("/api/v1/publishing/reset",
             [](const httplib::Request&, httplib::Response& res) {
        const auto unbound = domain::publishing_service().reset_all();
        send_json(res, {{"unbound", unbound}});
    });

    // Live read of the semantic table. Shows what each surface is
    // currently configured to capture from (group + slot + format).
    svr.Get("/api/v1/publishing/semantic",
            [](const httplib::Request&, httplib::Response& res) {
        const auto items = domain::publishing_service().semantic_table();
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& e : items) {
            arr.push_back({
                {"name",             e.name},
                {"source_group",     e.source_group},
                {"rt_index",         e.rt_index},
                {"cs_uav_slot",      e.cs_uav_slot},
                {"preferred_format", e.preferred_format},
            });
        }
        send_json(res, {{"items", arr}});
    });

    // Live override of a semantic table entry. POST a partial JSON
    // body — only present fields are changed. Auto-resets the
    // surface so it re-locks on the next valid observe.
    //
    //   POST /api/v1/publishing/semantic
    //   {
    //     "name":             "NORMALS",
    //     "source_group":     "Normals",       // optional
    //     "rt_index":         4,               // optional (-1 = no pixel path)
    //     "cs_uav_slot":      -1,              // optional (-1 = no compute path)
    //     "preferred_format": 10               // optional (0 = any; DXGI numeric)
    //   }
    //
    // Designed for live debugging — change which RT slot or format
    // a surface captures from, hit the probe shader, see the result,
    // iterate. No rebuilds.
    svr.Post("/api/v1/publishing/semantic",
             [](const httplib::Request& req, httplib::Response& res) {
        nlohmann::json body;
        try { body = nlohmann::json::parse(req.body); }
        catch (const std::exception& e) {
            send_error(res, 400, std::string("invalid JSON: ") + e.what()); return;
        }
        if (!body.is_object() || !body.contains("name") || !body["name"].is_string()) {
            send_error(res, 400, "body must include {\"name\":\"<semantic>\"}"); return;
        }
        const auto name = body["name"].get<std::string>();

        domain::PublishingService::SemanticOverride ov;
        if (body.contains("source_group") && body["source_group"].is_string()) {
            const auto g = domain::parse_group(body["source_group"].get<std::string>());
            if (!g.has_value()) {
                send_error(res, 400, "unknown source_group"); return;
            }
            ov.source_group = *g;
        }
        if (body.contains("rt_index") && body["rt_index"].is_number_integer())
            ov.rt_index = body["rt_index"].get<int>();
        if (body.contains("cs_uav_slot") && body["cs_uav_slot"].is_number_integer())
            ov.cs_uav_slot = body["cs_uav_slot"].get<int>();
        if (body.contains("preferred_format") && body["preferred_format"].is_number_integer())
            ov.preferred_format =
                static_cast<reshade::api::format>(body["preferred_format"].get<uint32_t>());

        if (!domain::publishing_service().override_semantic(name, ov)) {
            send_error(res, 404, "no semantic with that name"); return;
        }
        const bool unbound = domain::publishing_service().reset_one(name);

        // Return the post-override view of this entry so caller sees
        // what's now in effect.
        const auto items = domain::publishing_service().semantic_table();
        nlohmann::json updated = nlohmann::json::object();
        for (const auto& e : items) if (e.name == name) {
            updated = {
                {"name",             e.name},
                {"source_group",     e.source_group},
                {"rt_index",         e.rt_index},
                {"cs_uav_slot",      e.cs_uav_slot},
                {"preferred_format", e.preferred_format},
            };
            break;
        }
        send_json(res, {
            {"updated",       updated},
            {"surface_reset", unbound},
            {"note",          "Surface re-locks on the next observe matching the new override."},
        });
    });

    // ── UI bypass ──
    // Reports whether render_effects is being fired before the first
    // UI draw of each frame (so post-processing doesn't blur the HUD).
    // GET is purely diagnostic; the on/off toggle lives on
    // Configuration.ui_bypass_enabled (PUT /api/v1/config). For
    // per-event detail use POST /api/v1/query with
    // source=ui_bypass_observations — the dedicated /observations
    // endpoint below was removed in favour of that.
    svr.Get("/api/v1/ui-bypass", [](const httplib::Request&, httplib::Response& res) {
        const auto s = domain::ui_bypass_service().stats();
        send_json(res, {
            {"enabled",              s.enabled},
            {"runtime_attached",     s.runtime_attached},
            {"triggers_total",       s.triggers_total},
            {"last_trigger_frame",   s.last_trigger_frame},
            {"last_target_width",    s.last_target_width},
            {"last_target_height",   s.last_target_height},
            {"last_target_format",   s.last_target_format},
            {"skipped_wrong_target", s.skipped_wrong_target},
            {"last_skipped_width",   s.last_skipped_width},
            {"last_skipped_height",  s.last_skipped_height},
            {"last_skipped_format",  s.last_skipped_format},
        });
    });

    // ── Publishing ──
    svr.Get("/api/v1/publishing", [](const httplib::Request&, httplib::Response& res) {
        const auto stats = domain::publishing_service().stats();
        const auto sess  = infra::state_repository().session();
        const auto snaps = domain::publishing_service().surface_snapshots();

        // Per-surface breakdown so a low copy_count / high
        // skipped_shape_mismatch lights up the offending surface
        // without guesswork. locked_format is the reshade::api::format
        // enum value of the first capture; suspicious mismatches show
        // up as a value that doesn't match what the canonical pass
        // outputs.
        nlohmann::json by_surface = nlohmann::json::array();
        for (const auto& [name, snap] : snaps) {
            by_surface.push_back({
                {"name",                   name},
                {"bound",                  snap.bound},
                {"copy_count",             snap.copy_count},
                {"last_capture_frame",     snap.last_capture_frame},
                {"skipped_shape_mismatch", snap.skipped_shape_mismatch},
                {"locked_width",           snap.locked_width},
                {"locked_height",          snap.locked_height},
                {"locked_format",          snap.locked_format},
                {"last_error",             snap.last_error},
            });
        }

        send_json(res, {
            {"publishing_mode",          domain::publishing_mode_name(sess.publishing_mode())},
            {"surface_count",            stats.surface_count},
            {"total_copies",             stats.total_copies},
            {"total_bindings_published", stats.total_bindings_published},
            {"skipped_size_mismatch",    stats.skipped_size_mismatch},
            {"skipped_shape_mismatch",   stats.skipped_shape_mismatch},
            {"backbuffer_width",         stats.backbuffer_width},
            {"backbuffer_height",        stats.backbuffer_height},
            {"backbuffer_format",        stats.backbuffer_format},
            {"runtime_attached",         stats.runtime_attached},
            {"by_surface",               by_surface},
        });
    });

    // ── Configuration ──
    // User-controllable knobs persisted in shadingway-state.json.
    svr.Get("/api/v1/config", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, to_json(infra::state_repository().configuration()));
    });

    // PUT-as-merge: only fields present in the body are touched. After
    // applying changes we re-run the dependents (seed loader, REST
    // detector, debug gate, publishing-mode gate) and persist.
    svr.Put("/api/v1/config", [](const httplib::Request& req, httplib::Response& res) {
        nlohmann::json body;
        try {
            body = nlohmann::json::parse(req.body);
        } catch (const std::exception& e) {
            send_error(res, 400, std::string("invalid JSON: ") + e.what());
            return;
        }
        if (!body.is_object()) {
            send_error(res, 400, "body must be a JSON object");
            return;
        }

        // Track which subsystems need re-application.
        bool seed_changed       = false;
        bool publishing_changed = false;
        bool debug_changed      = false;
        bool enabled_changed    = false;
        bool ui_bypass_changed  = false;

        infra::state_repository().mutate_configuration([&](domain::Configuration& c) {
            if (body.contains("enabled") && body["enabled"].is_boolean()) {
                const auto v = body["enabled"].get<bool>();
                if (v != c.enabled()) { c.set_enabled(v); enabled_changed = true; }
            }
            if (body.contains("seed_ini_path") && body["seed_ini_path"].is_string()) {
                const auto v = body["seed_ini_path"].get<std::string>();
                if (v != c.seed_ini_path()) { c.set_seed_ini_path(v); seed_changed = true; }
            }
            if (body.contains("rest_ini_path") && body["rest_ini_path"].is_string()) {
                const auto v = body["rest_ini_path"].get<std::string>();
                if (v != c.rest_ini_path()) {
                    c.set_rest_ini_path(v);
                    seed_changed = true;          // REST INI is also a seed fallback
                    publishing_changed = true;    // and used by REST detection
                }
            }
            if (body.contains("rest_addon_path") && body["rest_addon_path"].is_string()) {
                const auto v = body["rest_addon_path"].get<std::string>();
                if (v != c.rest_addon_path()) {
                    c.set_rest_addon_path(v);
                    publishing_changed = true;
                }
            }
            if (body.contains("publishing_mode_override") &&
                body["publishing_mode_override"].is_string()) {
                const auto o = domain::parse_publishing_mode_override(
                    body["publishing_mode_override"].get<std::string>());
                if (o != c.publishing_mode_override()) {
                    c.set_publishing_mode_override(o);
                    publishing_changed = true;
                }
            }
            if (body.contains("debug_logging") && body["debug_logging"].is_boolean()) {
                const auto v = body["debug_logging"].get<bool>();
                if (v != c.debug_logging()) { c.set_debug_logging(v); debug_changed = true; }
            }
            if (body.contains("ui_bypass_enabled") && body["ui_bypass_enabled"].is_boolean()) {
                const auto v = body["ui_bypass_enabled"].get<bool>();
                if (v != c.ui_bypass_enabled()) { c.set_ui_bypass_enabled(v); ui_bypass_changed = true; }
            }
        });

        if (debug_changed)      composition::apply_debug_logging();
        if (enabled_changed)    composition::apply_enabled();
        if (seed_changed)       composition::wire_classification_service();
        if (publishing_changed) composition::apply_publishing_mode();
        if (ui_bypass_changed)  composition::apply_ui_bypass();

        const bool persisted = infra::state_repository().save();

        send_json(res, {
            {"configuration",      to_json(infra::state_repository().configuration())},
            {"applied", {
                {"seed_reloaded",            seed_changed},
                {"publishing_re_evaluated",  publishing_changed},
                {"debug_toggled",            debug_changed},
                {"enabled_toggled",          enabled_changed},
                {"ui_bypass_toggled",        ui_bypass_changed},
            }},
            {"persisted",          persisted},
        });
    });

    // ── Signatures ──
    // List the Layer-2 signature library. Useful for inspecting which
    // hand-curated + derived signatures are currently installed.
    svr.Get("/api/v1/signatures", [](const httplib::Request&, httplib::Response& res) {
        const auto& lib       = domain::classification_service().signature_library();
        const auto  persisted = infra::state_repository().persisted_signatures();
        // Mark whether each library entry is persisted (i.e. derived
        // and stored in shadingway-state.json) or a hand-curated
        // builtin recompiled in from code.
        std::unordered_set<std::string> persisted_names;
        for (const auto& s : persisted) persisted_names.insert(s.name);

        nlohmann::json arr = nlohmann::json::array();
        for (const auto& sig : lib) {
            auto doc = to_json(sig);
            doc["persisted"] = persisted_names.count(sig.name) > 0;
            arr.push_back(std::move(doc));
        }
        send_json(res, {
            {"count",           arr.size()},
            {"persisted_count", persisted.size()},
            {"builtin_count",   lib.size() - persisted.size()},
            {"items",           arr},
        });
    });

    // Retire a persisted (derived) signature by name. Useful when a
    // training cycle installed something that turned out to be wrong.
    // Builtin signatures cannot be removed via the API — they're
    // recompiled into the addon. Triggers a save so the deletion
    // sticks across launches.
    svr.Delete(R"(/api/v1/signatures/([^/]+))",
               [](const httplib::Request& req, httplib::Response& res) {
        const auto name = req.matches[1].str();
        const bool removed = infra::state_repository().remove_persisted_signature(name);
        if (removed) {
            // Re-build the active library so classification stops
            // matching against the retired signature on next draw.
            composition::wire_classification_service();
            infra::state_repository().save();
        }
        send_json(res, {
            {"name",    name},
            {"removed", removed},
            {"note",    removed ? "active library rebuilt; save persisted"
                                : "no persisted signature with that name"},
        });
    });

    // Upload INI text in the request body. Parses, swaps the seed
    // maps in ClassificationService, and re-runs classification across
    // every already-known shader so the change applies immediately —
    // no file copy, no addon reload. Accept either Content-Type:
    // text/plain or application/octet-stream; the body IS the INI.
    svr.Post("/api/v1/seed/upload",
             [](const httplib::Request& req, httplib::Response& res) {
        if (req.body.empty()) {
            send_error(res, 400, "empty body; expected REST INI content");
            return;
        }

        auto seed = infra::parse_seed_text(req.body,
                                            infra::SeedLoadResult::Source::ShadingwayIni);
        const bool any = !seed.pixel_hashes.empty() || !seed.compute_hashes.empty();

        auto& cs = domain::classification_service();
        const std::size_t pixel_n   = seed.pixel_hashes.size();
        const std::size_t compute_n = seed.compute_hashes.size();
        cs.set_seed_provenance(
            std::string("uploaded:") + infra::seed_source_name(seed.source),
            std::filesystem::path{},
            seed.warnings,
            seed.attempted_paths);
        cs.set_seed_pixel(std::move(seed.pixel_hashes));
        cs.set_seed_compute(std::move(seed.compute_hashes));

        // Auto-reclassify so the upload actually changes something.
        // ?reclassify=false on the query string opts out.
        bool reclassify = true;
        if (req.has_param("reclassify") &&
            req.get_param_value("reclassify") == "false") reclassify = false;

        infra::StateRepository::ReclassifyReport rep{};
        if (reclassify) {
            rep = infra::state_repository().reclassify_all(
                [&](const domain::ShaderId& id, const domain::DxbcFeatures& f) {
                    return cs.classify(id, f);
                });
        }

        ::shadingway::logging::info(
            std::string("seed: uploaded ") +
            std::to_string(pixel_n) + " pixel + " +
            std::to_string(compute_n) + " compute hashes via API" +
            (reclassify ? "; reclassified " + std::to_string(rep.changed_group) +
                          " shaders" : ""));

        send_json(res, {
            {"loaded", {
                {"pixel_hashes",   pixel_n},
                {"compute_hashes", compute_n},
                {"warnings",       cs.seed_load_warnings()},
            }},
            {"reclassified", reclassify ? nlohmann::json{
                {"total",              rep.total},
                {"changed_group",      rep.changed_group},
                {"resolved_now",       rep.resolved_now},
                {"resolved_before",    rep.resolved_before},
            } : nlohmann::json(nullptr)},
            {"empty_seed", !any},
        });
    });

    // ── Seed ──
    // Layer-1 hash seed provenance: which file the hashes came from,
    // counts by stage, parse warnings, and every path the loader
    // tried (helpful when source_name is "none").
    svr.Get("/api/v1/seed", [](const httplib::Request&, httplib::Response& res) {
        const auto& cs = domain::classification_service();
        nlohmann::json attempted = nlohmann::json::array();
        for (const auto& p : cs.seed_attempted_paths()) attempted.push_back(p.string());
        send_json(res, {
            {"source_name",     cs.seed_source_name()},
            {"source_path",     cs.seed_source_path().string()},
            {"attempted_paths", attempted},
            {"pixel_hashes",    cs.seed_pixel_count()},
            {"compute_hashes",  cs.seed_compute_count()},
            {"warnings",        cs.seed_load_warnings()},
        });
    });

    // ── REST coexistence ──
    // Cached result of the boot-time REST detection.
    svr.Get("/api/v1/rest", [](const httplib::Request&, httplib::Response& res) {
        const auto& r = infra::cached_rest_presence();
        send_json(res, {
            {"detected",   r.detected},
            {"addon_path", r.addon_path.string()},
            {"ini_path",   r.ini_path.string()},
        });
    });

    // ── Training ──
    //
    // v0.30.35: the GET endpoint previously returned a TrainingState
    // struct that no production code ever wrote — lifecycle stayed
    // Initialized forever, achieved_by_aspect stayed empty. The struct
    // was deleted; this endpoint now reports the real training output:
    // the installed signatures.
    svr.Get("/api/v1/training", [](const httplib::Request&, httplib::Response& res) {
        const auto sigs = infra::state_repository().persisted_signatures();
        nlohmann::json names = nlohmann::json::array();
        for (const auto& s : sigs) names.push_back(s.name);
        send_json(res, {
            {"installed_signature_count", sigs.size()},
            {"installed_signature_names", names},
        });
    });

    // Read-only derivation: runs the synthesizer against the current
    // shader population and returns the candidate signatures + their
    // cross-validation metrics WITHOUT installing them. Use this to
    // preview what /training/run would do.
    svr.Get("/api/v1/training/preview", [](const httplib::Request&, httplib::Response& res) {
        const auto shaders = infra::state_repository().list_shaders();
        infra::DerivationConfig cfg;
        const auto results = infra::derive_signatures(shaders, cfg);

        nlohmann::json arr = nlohmann::json::array();
        std::size_t would_install = 0;
        for (const auto& r : results) {
            arr.push_back(to_json(r));
            if (r.acceptable) ++would_install;
        }
        send_json(res, {
            {"derived_count",  results.size()},
            {"would_install",  would_install},
            {"shader_count",   shaders.size()},
            {"results",        arr},
        });
    });

    svr.Post("/api/v1/training/run", [](const httplib::Request&, httplib::Response& res) {
        const auto shaders = infra::state_repository().list_shaders();
        infra::DerivationConfig cfg;
        const auto results = infra::derive_signatures(shaders, cfg);

        nlohmann::json arr = nlohmann::json::array();
        std::size_t installed = 0;
        for (const auto& r : results) {
            arr.push_back({
                {"group",              domain::group_name(r.group)},
                {"members",            r.members},
                {"true_positives",     r.true_positives},
                {"false_negatives",    r.false_negatives},
                {"conflict_positives", r.conflict_positives},
                {"wild_positives",     r.wild_positives},
                {"confidence",         r.confidence},
                {"acceptable",         r.acceptable},
                {"notes",              r.notes},
            });
            if (r.acceptable) {
                domain::classification_service().install_signature(r.candidate);
                infra::state_repository().add_persisted_signature(r.candidate);
                ++installed;
            }
        }
        // Atomic-write the state so the install survives a crash; no
        // wait-for-graceful-shutdown semantics here.
        if (installed > 0) infra::state_repository().save();

        send_json(res, {
            {"derived_count",        results.size()},
            {"installed",            installed},
            {"results",              arr},
            {"persisted",            installed > 0},
        });
    });

    // ── Control ──
    svr.Get("/api/v1/control", [](const httplib::Request&, httplib::Response& res) {
        const auto sess = infra::state_repository().session();
        send_json(res, {
            {"publishing_mode", domain::publishing_mode_name(sess.publishing_mode())},
            {"activity",        domain::activity_name(sess.activity())},
        });
    });

    // Convenience shortcuts for the master enable flag — avoids having
    // to PUT the full configuration just to flip a bool.
    svr.Post("/api/v1/control/enable", [](const httplib::Request&, httplib::Response& res) {
        infra::state_repository().mutate_configuration(
            [](domain::Configuration& c) { c.set_enabled(true); });
        composition::apply_enabled();
        infra::state_repository().save();
        send_json(res, {{"enabled", true}});
    });
    svr.Post("/api/v1/control/disable", [](const httplib::Request&, httplib::Response& res) {
        infra::state_repository().mutate_configuration(
            [](domain::Configuration& c) { c.set_enabled(false); });
        composition::apply_enabled();
        infra::state_repository().save();
        send_json(res, {{"enabled", false}});
    });

    // Re-run classification against every shader in the repository
    // using the CURRENT seed + signature library. Lets a /config or
    // /seed/upload change actually take effect on already-discovered
    // shaders without waiting for new init_pipeline events from D3D.
    svr.Post("/api/v1/control/reclassify",
             [](const httplib::Request&, httplib::Response& res) {
        const auto& cs = domain::classification_service();
        const auto rep = infra::state_repository().reclassify_all(
            [&](const domain::ShaderId& id, const domain::DxbcFeatures& f) {
                return cs.classify(id, f);
            });
        send_json(res, {
            {"total",              rep.total},
            {"changed_group",      rep.changed_group},
            {"changed_provenance", rep.changed_provenance},
            {"resolved_now",       rep.resolved_now},
            {"resolved_before",    rep.resolved_before},
            {"skipped_manual",     rep.skipped_manual},
        });
    });

    // Drop the shader repository. Next D3D init_pipeline events
    // repopulate it; for FFXIV that usually means a zone change is
    // required to see meaningful re-population (most shaders are
    // created at boot). Mostly a clean-slate diagnostic.
    svr.Post("/api/v1/control/reset-shaders",
             [](const httplib::Request&, httplib::Response& res) {
        const auto before = infra::state_repository().shader_count();
        infra::state_repository().clear_shaders();
        send_json(res, {{"cleared", before}});
    });

    svr.Post("/api/v1/control/reload-effects",
             [](const httplib::Request&, httplib::Response& res) {
        const bool queued = domain::publishing_service().request_reload_effects();
        send_json(res, {
            {"ok",       queued},
            {"note",     queued ? "queued; takes effect next frame"
                                : "no effect runtime attached"},
        });
    });

    // ── Diagnostics ──
    svr.Get("/api/v1/diagnostics", [](const httplib::Request&, httplib::Response& res) {
        const auto sess = infra::state_repository().session();

        // Single-pass aggregation under the repo mutex — no full Shader
        // copies. Replaces the v0.30.6 list_shaders() walk that was
        // O(N) shaders' worth of allocations on every diagnostic poll.
        const auto agg = infra::state_repository().aggregate_classifications();
        // bound_count moves to the bridge's per-pipeline `bound` flag
        // because we stopped maintaining Shader::bind_count on the hot
        // path (v0.30.16). Two-source merge keeps the diagnostic.
        const auto bound_by_group = infra::aggregate_bound_pipelines_by_group();
        constexpr std::size_t kGroupCount = static_cast<std::size_t>(domain::ShaderGroup::Count);
        nlohmann::json by_group = nlohmann::json::array();
        for (std::size_t i = 0; i < kGroupCount; ++i) {
            if (agg.total_per_group[i] == 0 && bound_by_group[i] == 0) continue;
            by_group.push_back({
                {"group",         domain::group_name(static_cast<domain::ShaderGroup>(i))},
                {"shader_count",  agg.total_per_group[i]},
                {"bound_count",   bound_by_group[i]},
            });
        }

        send_json(res, {
            {"shader_count",   agg.total},
            {"surface_count",  infra::state_repository().list_surfaces().size()},
            {"presents",       sess.counters().presents},
            {"draws",          sess.counters().draws},
            {"dispatches",     sess.counters().dispatches},
            {"pipelines",      sess.counters().pipelines},
            {"frame_index",    sess.frame_index()},
            {"library_size",   domain::classification_service().signature_library().size()},
            {"by_group",       by_group},
        });
    });

    // ── Logs ──
    // In-memory ring buffer (last 512 entries). The optional ?limit=
    // and ?since_seq= params let callers tail incrementally.
    svr.Get("/api/v1/logs", [](const httplib::Request& req, httplib::Response& res) {
        std::size_t limit = 128;
        if (req.has_param("limit")) {
            try { limit = std::stoul(req.get_param_value("limit")); } catch (...) {}
        }
        if (limit == 0)     limit = 128;
        if (limit > 512)    limit = 512;

        std::uint64_t since_seq = 0;
        if (req.has_param("since_seq")) {
            try { since_seq = std::stoull(req.get_param_value("since_seq")); } catch (...) {}
        }

        const auto entries = ::shadingway::logging::recent_logs(limit);
        nlohmann::json arr = nlohmann::json::array();
        std::uint64_t max_seq = since_seq;
        for (const auto& e : entries) {
            if (e.seq <= since_seq) continue;
            if (e.seq > max_seq) max_seq = e.seq;
            arr.push_back({
                {"seq",          e.seq},
                {"level",        e.level},
                {"timestamp_us", e.timestamp_us},
                {"message",      e.message},
            });
        }
        send_json(res, {
            {"count",   arr.size()},
            {"max_seq", max_seq},
            {"items",   arr},
        });
    });

    // ── Full state snapshot ──
    svr.Get("/api/v1/state", [](const httplib::Request&, httplib::Response& res) {
        const auto& repo = infra::state_repository();
        nlohmann::json shaders = nlohmann::json::array();
        for (const auto& s : repo.list_shaders()) shaders.push_back(to_json(s));
        nlohmann::json surfaces = nlohmann::json::array();
        for (const auto& s : repo.list_surfaces()) surfaces.push_back(to_json(s));
        send_json(res, {
            {"session",  to_json(repo.session())},
            {"shaders",  shaders},
            {"surfaces", surfaces},
        });
    });

    svr.Post("/api/v1/state/persist", [](const httplib::Request&, httplib::Response& res) {
        const bool ok = infra::state_repository().save();
        send_json(res, {{"ok", ok}, {"path", infra::state_repository().file_path().string()}});
    });

    // Re-read shadingway-state.json from disk and overwrite the in-
    // memory aggregates. Useful when you've hand-edited the state
    // file or want to roll back to the last persisted snapshot
    // without restarting the addon.
    svr.Post("/api/v1/state/reload", [](const httplib::Request&, httplib::Response& res) {
        infra::state_repository().load();
        // Configuration may have changed on disk — re-apply consumers.
        composition::apply_debug_logging();
        composition::apply_enabled();
        composition::apply_publishing_mode();
        send_json(res, {
            {"shader_count",  infra::state_repository().shader_count()},
            {"configuration", to_json(infra::state_repository().configuration())},
            {"path",          infra::state_repository().file_path().string()},
        });
    });

    // ── Generic query engine ──
    // Compose any filter / sort / aggregate question without an
    // addon rebuild. Full reference: docs/QUERY.md.
    //
    //   POST /api/v1/query   body: { source, where, sort, select,
    //                                limit, aggregate }
    //   GET  /api/v1/query   self-describing schema for every source
    svr.Get("/api/v1/query", [](const httplib::Request&, httplib::Response& res) {
        // Per-source field schemas. Kept in sync with the source
        // providers below; docs/QUERY.md has the deep reference.
        auto field = [](const char* name, const char* type, const char* desc) {
            return nlohmann::json{{"name", name}, {"type", type}, {"description", desc}};
        };
        nlohmann::json sources = nlohmann::json::array();

        sources.push_back({
            {"name",        "events"},
            {"description", "Generic event ring — every observe::emit() call from any subsystem "
                            "lands here. Filter on `category` to scope to a specific subsystem; "
                            "all other fields are subsystem-specific payload. Per-frame dedup at "
                            "emit time keeps high-frequency events (e.g. ~256 UI draws / frame) "
                            "from drowning cross-frame history."},
            {"fields", nlohmann::json::array({
                field("timestamp_us",  "uint64", "Microseconds since addon load (set by emit)"),
                field("frame",         "uint64", "Session-relative frame index (set by emit)"),
                field("category",      "string", "Subsystem name. Known: ui_bypass, publishing_capture. "
                                                 "Use `aggregate.group_by=category` to discover all live categories."),
                field("...",           "any",    "Payload fields vary by category. See docs/QUERY.md for known schemas."),
            })},
        });

        sources.push_back({
            {"name",        "shaders"},
            {"description", "Full shader repository — every pipeline the addon has captured."},
            {"fields", nlohmann::json::array({
                field("sha256",           "string", "SHA-256 hex"),
                field("crc32",            "uint32", "Legacy hash (matches REST INI entries)"),
                field("is_compute",       "bool",   "False = pixel shader"),
                field("group",            "enum",   "Normals | UI | DecalNormals | MotionVectors | None | ..."),
                field("provenance",       "enum",   "layer1_seed | layer2_signature | manual | derived_from_training | layer3_probe | unknown"),
                field("confidence",       "float",  "0.0–1.0"),
                field("evidence",         "string", "Classifier rationale (free-form)"),
                field("bytecode_size",    "uint64", "DXBC size in bytes"),
                field("input_count",      "uint64", "ISGN element count"),
                field("output_count",     "uint64", "OSGN element count"),
                field("has_rdef",         "bool",   "Constant-buffer reflection parsed cleanly"),
                field("bind_count",       "uint64", "Legacy — no longer maintained on the hot path"),
                field("first_seen_frame", "uint64", "Frame the addon first observed this pipeline binding"),
                field("last_seen_frame",  "uint64", "Most recent bind"),
            })},
        });

        sources.push_back({
            {"name",        "signatures"},
            {"description", "Active Layer-2 signature library (builtins + persisted from state file)."},
            {"fields", nlohmann::json::array({
                field("name",                  "string", "Signature identifier (auto:* for derived)"),
                field("group",                 "enum",   "ShaderGroup this classifies into"),
                field("persisted",             "bool",   "True = from state file; false = hand-curated builtin"),
                field("confidence",            "int",    "Tiebreaker priority when multiple signatures match"),
                field("min_bytecode_size",     "uint64", "Lower bound on bytecode length (0 = unbounded)"),
                field("max_bytecode_size",     "uint64", "Upper bound (0 = unbounded)"),
                field("required_output_count", "uint64", "Number of OSGN predicates"),
                field("required_input_count",  "uint64", "Number of ISGN predicates"),
                field("rationale",             "string", "Free-form description"),
            })},
        });

        sources.push_back({
            {"name",        "surfaces"},
            {"description", "Engine-texture publication state — one row per registered Surface."},
            {"fields", nlohmann::json::array({
                field("name",                   "string", "NORMALS | MATERIAL | DECALS | DECALS_WATER | ALBEDO | MOTIONVECTORS"),
                field("kind",                   "enum",   "texture"),
                field("bound",                  "bool",   "update_texture_bindings has been called"),
                field("copy_count",             "uint64", "Successful captures so far"),
                field("last_capture_frame",     "uint64", "Most recent capture"),
                field("locked_width",           "uint32", "First-capture-locked width"),
                field("locked_height",          "uint32", "First-capture-locked height"),
                field("locked_format",          "uint32", "First-capture-locked format (DXGI numeric)"),
                field("skipped_shape_mismatch", "uint64", "Source draws rejected for shape mismatch"),
                field("last_error",             "string", "Most recent capture error, if any"),
            })},
        });

        sources.push_back({
            {"name",        "logs"},
            {"description", "Most recent 512 log entries from the in-memory ring."},
            {"fields", nlohmann::json::array({
                field("seq",          "uint64", "Monotonic counter across session. Use for cursor pagination."),
                field("level",        "int",    "0=error 1=warning 2=info 3=debug"),
                field("timestamp_us", "uint64", "Microseconds since addon load"),
                field("message",      "string", "Log text"),
            })},
        });

        send_json(res, {
            {"docs",       "See docs/QUERY.md for the full reference + recipes."},
            {"predicates", {"eq","ne","lt","lte","gt","gte","in","prefix","contains","truthy","falsy"}},
            {"aggregates", {"count","sum:<field>","avg:<field>","min:<field>","max:<field>"}},
            {"sources",    sources},
            {"example", {
                {"source", "ui_bypass_observations"},
                {"where",  {{{"field","decision"},{"op","eq"},{"value","fired"}}}},
                {"sort",   {{{"field","frame"},{"dir","desc"}}}},
                {"select", {"frame","sha256","rt_format"}},
                {"limit",  10},
            }},
        });
    });
    svr.Post("/api/v1/query", [](const httplib::Request& req, httplib::Response& res) {
        nlohmann::json body;
        try { body = nlohmann::json::parse(req.body); }
        catch (const std::exception& e) {
            send_error(res, 400, std::string("invalid JSON: ") + e.what()); return;
        }
        const auto result = shadingway::api::query::execute(body);
        if (!result.ok) { send_error(res, result.http_status, result.error); return; }
        send_json(res, result.body);
    });

    // ── Index ──
    // Self-documenting list of every endpoint we expose. Useful as a
    // smoke test (curl / | jq '.endpoints | length') and as a TOC for
    // anyone exploring the API.
    svr.Get("/api/v1/", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, {
            {"version", "v1"},
            {"endpoints", nlohmann::json::array({
                "GET    /api/v1/",
                "GET    /api/v1/health",
                "GET    /api/v1/session",
                "GET    /api/v1/shaders  (rich query: group, provenance, is_compute, sha_prefix, crc32, "
                "output_count[_min/_max], input_count[_min/_max], bytecode_min/max, has_rdef, "
                "last_seen_min/max, sort_by, sort_desc, limit, mode=items|summary)",
                "GET    /api/v1/shaders/{sha256}",
                "POST   /api/v1/shaders/{sha256}/classify    (body: {\"group\":\"<Name>\",\"evidence\"?:\"...\"})",
                "DELETE /api/v1/shaders/{sha256}/classify    (clear manual, re-run auto)",
                "GET    /api/v1/surfaces",
                "GET    /api/v1/surfaces/{name}",
                "GET    /api/v1/config",
                "PUT    /api/v1/config              (merge JSON; hot-reloads dependents)",
                "GET    /api/v1/seed",
                "POST   /api/v1/seed/upload[?reclassify=true|false]  (body: INI text)",
                "GET    /api/v1/rest",
                "GET    /api/v1/signatures",
                "DELETE /api/v1/signatures/{name}    (retires a persisted/derived sig)",
                "GET    /api/v1/training",
                "GET    /api/v1/training/preview",
                "POST   /api/v1/training/run",
                "POST   /api/v1/publishing/reset",
                "GET    /api/v1/publishing",
                "GET    /api/v1/publishing/semantic    (current semantic table)",
                "POST   /api/v1/publishing/semantic    (live override: name + any of source_group/rt_index/cs_uav_slot/preferred_format)",
                "GET    /api/v1/ui-bypass    (toggle via PUT /api/v1/config ui_bypass_enabled; events via POST /api/v1/query source=ui_bypass_observations)",
                "GET    /api/v1/control",
                "POST   /api/v1/control/enable",
                "POST   /api/v1/control/disable",
                "POST   /api/v1/control/reclassify",
                "POST   /api/v1/control/reset-shaders",
                "POST   /api/v1/control/reload-effects",
                "GET    /api/v1/diagnostics",
                "GET    /api/v1/logs[?limit=&since_seq=]",
                "GET    /api/v1/state",
                "POST   /api/v1/state/persist",
                "POST   /api/v1/state/reload",
                "GET    /api/v1/query    (lists sources + supported predicates)",
                "POST   /api/v1/query    (generic compositional query — see GET for schema)",
            })},
        });
    });
}

} // namespace

namespace {

// Source providers for the generic /api/v1/query engine. Each yields
// a flat vector of JSON records that the engine can filter/sort/
// aggregate over. Add a new entry here to make new state queryable.
void register_query_sources() {
    using namespace shadingway::api::query;

    // ── Generic events ring ── (every observe::emit ends up here)
    // Subsumes the old ui_bypass_observations source. Filter by
    // `category` for a specific subsystem; payload fields differ per
    // category.
    register_source("events", [] {
        return ::shadingway::observe::snapshot();
    });

    // ── Shaders ── (full repo, flat schema)
    register_source("shaders", [] {
        auto shaders = infra::state_repository().list_shaders();
        std::vector<nlohmann::json> out;
        out.reserve(shaders.size());
        for (const auto& s : shaders) {
            out.push_back({
                {"sha256",            ::shadingway::pipeline::to_hex(s.id().sha256)},
                {"crc32",             s.id().crc32},
                {"is_compute",        s.id().is_compute},
                {"group",             domain::group_name(s.classification().group)},
                {"provenance",        domain::provenance_name(s.classification().provenance)},
                {"confidence",        s.classification().confidence},
                {"evidence",          s.classification().evidence},
                {"bytecode_size",     s.features().bytecode_size},
                {"input_count",       s.features().inputs.size()},
                {"output_count",      s.features().outputs.size()},
                {"has_rdef",          s.features().rdef.has_value()},
                {"bind_count",        s.observation().bind_count},
                {"first_seen_frame",  s.observation().first_seen_frame},
                {"last_seen_frame",   s.observation().last_seen_frame},
            });
        }
        return out;
    });

    // ── Signatures ── (Layer-2 library)
    register_source("signatures", [] {
        const auto& lib = domain::classification_service().signature_library();
        const auto persisted = infra::state_repository().persisted_signatures();
        std::unordered_set<std::string> persisted_names;
        for (const auto& s : persisted) persisted_names.insert(s.name);

        std::vector<nlohmann::json> out;
        out.reserve(lib.size());
        for (const auto& sig : lib) {
            out.push_back({
                {"name",                  sig.name},
                {"group",                 domain::group_name(sig.group)},
                {"persisted",             persisted_names.count(sig.name) > 0},
                {"confidence",            sig.confidence},
                {"min_bytecode_size",     sig.min_bytecode_size},
                {"max_bytecode_size",     sig.max_bytecode_size},
                {"required_output_count", sig.required_outputs.size()},
                {"required_input_count",  sig.required_inputs.size()},
                {"rationale",             sig.rationale},
            });
        }
        return out;
    });

    // ── Surfaces ── (merge Surface aggregate with live publishing snapshots)
    register_source("surfaces", [] {
        const auto items = infra::state_repository().list_surfaces();
        const auto snaps = domain::publishing_service().surface_snapshots();
        std::vector<nlohmann::json> out;
        out.reserve(items.size());
        for (const auto& s : items) {
            const auto it = snaps.find(s.name());
            const bool have = it != snaps.end();
            out.push_back({
                {"name",                s.name()},
                {"kind",                "texture"},
                {"bound",               have ? it->second.bound : false},
                {"copy_count",          have ? it->second.copy_count : uint64_t{0}},
                {"last_capture_frame",  have ? it->second.last_capture_frame : uint64_t{0}},
                {"locked_width",        have ? it->second.locked_width : uint32_t{0}},
                {"locked_height",       have ? it->second.locked_height : uint32_t{0}},
                {"locked_format",       have ? it->second.locked_format : uint32_t{0}},
                {"skipped_shape_mismatch", have ? it->second.skipped_shape_mismatch : uint64_t{0}},
                {"last_error",          have ? it->second.last_error : std::string{}},
            });
        }
        return out;
    });

    // ── Logs ── (ring buffer)
    register_source("logs", [] {
        auto entries = ::shadingway::logging::recent_logs(512);
        std::vector<nlohmann::json> out;
        out.reserve(entries.size());
        for (const auto& e : entries) {
            out.push_back({
                {"seq",          e.seq},
                {"level",        e.level},
                {"timestamp_us", e.timestamp_us},
                {"message",      e.message},
            });
        }
        return out;
    });
}

} // namespace

void start() {
    if (g_running.exchange(true, std::memory_order_acq_rel)) return;
    register_query_sources();
    g_server = std::make_unique<httplib::Server>();
    register_routes(*g_server);
    g_thread = std::thread([] {
        ::shadingway::logging::info(
            std::string("api: listening on http://") + kBindAddr + ":" + std::to_string(kPort));
        if (!g_server->listen(kBindAddr, kPort)) {
            ::shadingway::logging::error("api: listen failed (port in use?)");
        }
    });
}

void stop() {
    if (!g_running.exchange(false, std::memory_order_acq_rel)) return;
    if (g_server) g_server->stop();
    if (g_thread.joinable()) g_thread.join();
    g_server.reset();
}

} // namespace shadingway::api
