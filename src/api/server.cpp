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
#include "../infra/dxbc.h"
#include "../infra/dxbc_rdef.h"
#include "../infra/logging.h"
#include "../infra/rest.h"
#include "../infra/sha256.h"
#include "../infra/signature_evaluator.h"
#include "../infra/signature_synthesizer.h"
#include "../infra/state_repository.h"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <array>
#include <atomic>
#include <memory>
#include <thread>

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
        {"seed_ini_path",            c.seed_ini_path()},
        {"rest_ini_path",            c.rest_ini_path()},
        {"rest_addon_path",          c.rest_addon_path()},
        {"publishing_mode_override", domain::publishing_mode_override_name(c.publishing_mode_override())},
        {"debug_logging",            c.debug_logging()},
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

nlohmann::json to_json(const domain::TrainingState& t) {
    return {
        {"lifecycle",          domain::training_lifecycle_name(t.lifecycle)},
        {"last_trained_at",    t.last_trained_at},
        {"achieved_by_aspect", t.achieved_by_aspect},
    };
}

nlohmann::json to_json(const domain::Session& s) {
    return {
        {"activity",        domain::activity_name(s.activity())},
        {"publishing_mode", domain::publishing_mode_name(s.publishing_mode())},
        {"target",          to_json(s.target())},
        {"training",        to_json(s.training())},
        {"counters",        to_json(s.counters())},
        {"frame_index",     s.frame_index()},
        {"last_demotion_reason", s.last_demotion_reason()},
    };
}

nlohmann::json to_json(const domain::Surface& s) {
    nlohmann::json doc;
    doc["name"]  = s.name();
    doc["kind"]  = domain::surface_kind_name(s.kind());
    doc["bound"] = s.publication().bound;
    doc["capture_count"]      = s.capture().copy_count;
    doc["last_capture_frame"] = s.capture().last_capture_frame;
    doc["last_error"]         = s.capture().last_error;
    doc["has_learned_shape"]  = s.learned_shape().has_value();
    if (s.rest_alias().has_value()) {
        doc["rest_alias"] = {
            {"rest_name", s.rest_alias()->rest_name},
            {"candidates", s.rest_alias()->candidate_canonicals},
            {"learn_source", s.rest_alias()->learn_source},
        };
    }
    return doc;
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
    svr.Get("/api/v1/shaders", [](const httplib::Request& req, httplib::Response& res) {
        std::optional<domain::ShaderGroup> filter;
        if (req.has_param("group")) {
            const auto g = domain::parse_group(req.get_param_value("group"));
            if (g.has_value()) filter = *g;
        }
        std::size_t limit = 50;
        if (req.has_param("limit")) {
            try { limit = std::stoul(req.get_param_value("limit")); } catch (...) {}
        }
        if (limit > 1000) limit = 1000;

        const auto items = infra::state_repository().list_shaders(filter);
        nlohmann::json arr = nlohmann::json::array();
        for (std::size_t i = 0; i < items.size() && i < limit; ++i)
            arr.push_back(to_json(items[i]));

        send_json(res, {
            {"count",         arr.size()},
            {"total_matched", items.size()},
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

    // ── Surfaces ──
    svr.Get("/api/v1/surfaces", [](const httplib::Request&, httplib::Response& res) {
        const auto items = infra::state_repository().list_surfaces();
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& s : items) arr.push_back(to_json(s));
        send_json(res, {{"count", arr.size()}, {"items", arr}});
    });

    svr.Get(R"(/api/v1/surfaces/([^/]+))",
            [](const httplib::Request& req, httplib::Response& res) {
        const auto name = req.matches[1].str();
        const auto s = infra::state_repository().find_surface(name);
        if (!s.has_value()) { send_error(res, 404, "no surface with that name"); return; }
        send_json(res, to_json(*s));
    });

    // ── Publishing ──
    svr.Get("/api/v1/publishing", [](const httplib::Request&, httplib::Response& res) {
        const auto stats = domain::publishing_service().stats();
        const auto sess  = infra::state_repository().session();
        send_json(res, {
            {"publishing_mode",          domain::publishing_mode_name(sess.publishing_mode())},
            {"surface_count",            stats.surface_count},
            {"total_copies",             stats.total_copies},
            {"total_bindings_published", stats.total_bindings_published},
            {"skipped_size_mismatch",    stats.skipped_size_mismatch},
            {"skipped_shape_mismatch",   stats.skipped_shape_mismatch},
            {"backbuffer_width",         stats.backbuffer_width},
            {"backbuffer_height",        stats.backbuffer_height},
            {"runtime_attached",         stats.runtime_attached},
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
        bool seed_changed     = false;
        bool publishing_changed = false;
        bool debug_changed    = false;

        infra::state_repository().mutate_configuration([&](domain::Configuration& c) {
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
        });

        if (debug_changed)      composition::apply_debug_logging();
        if (seed_changed)       composition::wire_classification_service();
        if (publishing_changed) composition::apply_publishing_mode();

        const bool persisted = infra::state_repository().save();

        send_json(res, {
            {"configuration",      to_json(infra::state_repository().configuration())},
            {"applied", {
                {"seed_reloaded",          seed_changed},
                {"publishing_re_evaluated", publishing_changed},
                {"debug_toggled",          debug_changed},
            }},
            {"persisted",          persisted},
        });
    });

    // ── Signatures ──
    // List the Layer-2 signature library. Useful for inspecting which
    // hand-curated + derived signatures are currently installed.
    svr.Get("/api/v1/signatures", [](const httplib::Request&, httplib::Response& res) {
        const auto& lib = domain::classification_service().signature_library();
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& sig : lib) arr.push_back(to_json(sig));
        send_json(res, {{"count", arr.size()}, {"items", arr}});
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
    svr.Get("/api/v1/training", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, to_json(infra::state_repository().session().training()));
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
                ++installed;
            }
        }
        send_json(res, {
            {"derived_count",        results.size()},
            {"installed",            installed},
            {"results",              arr},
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

    svr.Post("/api/v1/control/reload-effects",
             [](const httplib::Request&, httplib::Response& res) {
        // ReShade-side reload routing lands when reshade_bridge gains
        // a runtime handle. Placeholder for now so the endpoint exists.
        send_json(res, {{"ok", true}, {"note", "deferred — runtime handle wiring pending"}});
    });

    // ── Diagnostics ──
    svr.Get("/api/v1/diagnostics", [](const httplib::Request&, httplib::Response& res) {
        const auto sess    = infra::state_repository().session();
        const auto shaders = infra::state_repository().list_shaders();

        // Per-group breakdown: count + how many have at least one bind.
        // Cap at ShaderGroup::Count so anyone extending the enum doesn't
        // overflow the array silently.
        constexpr std::size_t kGroupCount = static_cast<std::size_t>(domain::ShaderGroup::Count);
        std::array<std::size_t, kGroupCount> total_per_group{};
        std::array<std::size_t, kGroupCount> bound_per_group{};
        for (const auto& s : shaders) {
            const auto g = static_cast<std::size_t>(s.classification().group);
            if (g >= kGroupCount) continue;
            ++total_per_group[g];
            if (s.observation().bind_count > 0) ++bound_per_group[g];
        }
        nlohmann::json by_group = nlohmann::json::array();
        for (std::size_t i = 0; i < kGroupCount; ++i) {
            if (total_per_group[i] == 0) continue;
            by_group.push_back({
                {"group",         domain::group_name(static_cast<domain::ShaderGroup>(i))},
                {"shader_count",  total_per_group[i]},
                {"bound_count",   bound_per_group[i]},
            });
        }

        send_json(res, {
            {"shader_count",   infra::state_repository().shader_count()},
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
}

} // namespace

void start() {
    if (g_running.exchange(true, std::memory_order_acq_rel)) return;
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
