// shadingway/src/api/server.cpp
//
// cpp-httplib loopback server, ~20 endpoints organised by aggregate.
// All responses application/json.

#include "pch.h"

#include "server.h"

#include "../domain/classification_service.h"
#include "../domain/publishing_service.h"
#include "../domain/session.h"
#include "../domain/shader.h"
#include "../domain/surface.h"
#include "../infra/logging.h"
#include "../infra/sha256.h"
#include "../infra/signature_evaluator.h"
#include "../infra/signature_synthesizer.h"
#include "../infra/state_repository.h"

#include <httplib.h>
#include <nlohmann/json.hpp>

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

nlohmann::json to_json(const domain::DxbcFeatures& f) {
    return {
        {"valid",         f.valid},
        {"bytecode_size", f.bytecode_size},
        {"input_count",   f.inputs.size()},
        {"output_count",  f.outputs.size()},
        {"has_rdef",      f.rdef.has_value()},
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
        send_json(res, to_json(*s));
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
            {"runtime_attached",         stats.runtime_attached},
        });
    });

    // ── Training ──
    svr.Get("/api/v1/training", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, to_json(infra::state_repository().session().training()));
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
        const auto sess = infra::state_repository().session();
        send_json(res, {
            {"shader_count",   infra::state_repository().shader_count()},
            {"surface_count",  infra::state_repository().list_surfaces().size()},
            {"presents",       sess.counters().presents},
            {"pipelines",      sess.counters().pipelines},
            {"frame_index",    sess.frame_index()},
            {"library_size",   domain::classification_service().signature_library().size()},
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
