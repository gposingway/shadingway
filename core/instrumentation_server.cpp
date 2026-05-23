// shadingway/core/instrumentation_server.cpp

#include "pch.h"
#include "instrumentation_server.h"

#include "../extraction/constant_extraction.h"
#include "../extraction/extraction_manager.h"
#include "../extraction/layout_discoverer.h"
#include "../extraction/rest_alias_registry.h"
#include "../extraction/rt_census.h"
#include "../extraction/srv_census.h"
#include "../extraction/ui_bypass.h"
#include "../ffxiv/group_signatures.h"
#include "../pipeline/constant_discovery.h"
#include "../pipeline/descriptor_tracking.h"
#include "../ffxiv/known_hashes.h"
#include "../ffxiv/seed_loader.h"
#include "../ffxiv/signature_registry.h"
#include "../ffxiv/signature_synthesizer.h"
#include "../integration/rest_detector.h"
#include "../pipeline/event_log.h"
#include "../pipeline/event_metrics.h"
#include "../pipeline/event_router.h"
#include "../pipeline/frame_stats.h"
#include "../pipeline/hash_overrides.h"
#include "../pipeline/dxbc.h"
#include "../pipeline/jobs.h"
#include "../pipeline/resolution_pipeline.h"
#include "../pipeline/sha256.h"
#include "../pipeline/shader_manager.h"
#include "../pipeline/shader_persister.h"
#include "../pipeline/shader_profile.h"
#include "../training/training_session.h"
#include "activity_controller.h"
#include "addon_state.h"
#include "app_info.h"
#include "boot_sequencer.h"
#include "discovery_cache.h"
#include "rendering_steady.h"
#include "training_controller.h"

#include <algorithm>
#include <set>
#include <tuple>
#include "live_state.h"
#include "logging.h"
#include "safe_call.h"
#include "settings.h"

#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <httplib.h>
#include <nlohmann/json.hpp>

namespace shadingway::core
{

    namespace
    {

        constexpr const char *kJsonMime = "application/json";

        // Mirrors <Version> in Shadingway.vcxproj. Surfaced via /build-info; bump
        // alongside the project version on each phase.
        constexpr const char *kAddonVersion = "0.22.1.0";

        // Compiler-stamped build timestamp. Lets clients verify "is this build what I
        // expect?" without trusting filesystem mtime. __DATE__/__TIME__ are populated
        // during compilation of this translation unit.
        constexpr const char *kBuildDate = __DATE__;
        constexpr const char *kBuildTime = __TIME__;

        // --- JSON builders ---

        nlohmann::json build_workers_doc()
        {
            nlohmann::json w;
            w["diagnostics"] = {
                {"running", true}, // No status accessor on WorkerThread yet; treat as
                {"dropped", 0},    // healthy. Real counters TODO.
            };
            w["instrumentation"] = {
                {"running", true},
                {"active_runtime", pipeline::event_router::has_active_runtime()},
            };
            return w;
        }

        nlohmann::json build_target_doc()
        {
            const auto t = get_target_info();
            return {
                {"detected", t.detected},
                {"exe_filename", t.exe_filename},
                {"exe_path", t.exe_path},
                {"file_version", t.file_version},
                {"product_version", t.product_version},
            };
        }

        nlohmann::json build_rest_doc()
        {
            const auto r = get_rest_info();
            return {
                {"detected", r.detected},
                {"addon_path", r.addon_path},
                {"ini_path", r.ini_path},
            };
        }

        // v0.20 — publishing state surface. Mirrors the effective-mode
        // resolution so /info consumers can answer "is Shadingway currently
        // emitting to ReShade or just observing?" without reimplementing the
        // gate logic. `reason` is the human-readable explanation for why
        // armed has its current value.
        nlohmann::json build_publishing_doc()
        {
            const auto settings = current_settings();
            const auto rest = get_rest_info();
            const bool armed = publishing_armed();
            const char *reason = "auto: standalone";
            if (settings.mode.force == ForcedMode::Cooperative)
                reason = "forced cooperative";
            else if (settings.mode.force == ForcedMode::Standalone)
                reason = "forced standalone";
            else if (rest.detected)
                reason = "auto: rest detected";
            return {
                {"armed", armed},
                {"reason", reason},
            };
        }

        nlohmann::json build_status_doc()
        {
            const auto settings = current_settings();
            nlohmann::json doc;
            doc["addon"] = {
                {"name", "Shadingway"},
                {"version", kAddonVersion},
            };
            doc["mode"] = {
                {"configured", to_string(settings.mode.force)},
                {"effective", resolve_effective_mode_string()},
            };
            doc["target"] = build_target_doc();
            doc["rest"] = build_rest_doc();
            doc["publishing"] = build_publishing_doc();
            doc["workers"] = build_workers_doc();
            doc["debug_mode"] = settings.logging.debug_mode;
            return doc;
        }

        nlohmann::json build_info_doc()
        {
            auto doc = build_status_doc();
            doc["build"] = {
                {"date", kBuildDate},
                {"time", kBuildTime},
            };
            const auto buffers = current_settings().extraction.enabled_buffers;
            doc["enabled_buffers"] = {
                {"motion_vectors", buffers.motion_vectors},
                {"normals", buffers.normals},
                {"decals", buffers.decals},
                {"decals_water", buffers.decals_water},
                {"material", buffers.material},
                {"albedo", buffers.albedo},
            };
            return doc;
        }

        nlohmann::json build_frame_stats_doc()
        {
            const auto s = pipeline::frame_stats().snapshot();
            nlohmann::json groups;
            for (std::size_t i = 1; i < static_cast<std::size_t>(ffxiv::GroupId::Count); ++i)
            {
                const auto g = static_cast<ffxiv::GroupId>(i);
                groups[ffxiv::group_name(g)] = {
                    {"total", s.group_hits_total[i]},
                    {"this_frame", s.group_hits_this_frame[i]},
                    {"description", ffxiv::group_description(g)},
                    {"target_phase", ffxiv::group_target_phase(g)},
                };
            }
            return {
                {"frame_index", s.frame_index},
                {"draws_this_frame", s.draws_this_frame},
                {"dispatches_this_frame", s.dispatches_this_frame},
                {"draws_total", s.draws_total},
                {"dispatches_total", s.dispatches_total},
                {"pipelines_created_total", s.pipelines_created_total},
                {"pipelines_destroyed_total", s.pipelines_destroyed_total},
                {"groups", groups},
            };
        }

        nlohmann::json build_hashes_doc()
        {
            nlohmann::json doc;
            nlohmann::json known_pixel = nlohmann::json::array();
            for (const auto &[hash, group] : ffxiv::known_pixel_hashes())
            {
                known_pixel.push_back({
                    {"hash", hash},
                    {"group", ffxiv::group_name(group)},
                    {"target_phase", ffxiv::group_target_phase(group)},
                });
            }
            nlohmann::json known_compute = nlohmann::json::array();
            for (const auto &[hash, group] : ffxiv::known_compute_hashes())
            {
                known_compute.push_back({
                    {"hash", hash},
                    {"group", ffxiv::group_name(group)},
                    {"target_phase", ffxiv::group_target_phase(group)},
                });
            }
            nlohmann::json overrides = nlohmann::json::array();
            for (const auto &e : pipeline::hash_overrides().all())
            {
                overrides.push_back({
                    {"hash", e.hash},
                    {"group", ffxiv::group_name(e.group)},
                    {"is_compute", e.is_compute},
                });
            }
            doc["known"] = {
                {"total_pixel", ffxiv::total_known_pixel_hashes()},
                {"total_compute", ffxiv::total_known_compute_hashes()},
                {"pixel", known_pixel},
                {"compute", known_compute},
            };
            doc["discovered"] = {
                {"tracked_pixel_pipelines", pipeline::pixel_shader_manager().tracked_pipeline_count()},
                {"tracked_compute_pipelines", pipeline::compute_shader_manager().tracked_pipeline_count()},
            };
            doc["overrides"] = overrides;
            return doc;
        }

        nlohmann::json build_recent_misses_doc()
        {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto &m : pipeline::frame_stats().recent_misses())
            {
                arr.push_back({
                    {"hash", m.hash},
                    {"frame_index", m.frame_index},
                    {"is_compute", m.is_compute},
                });
            }
            return arr;
        }

        nlohmann::json build_event_to_json(const pipeline::Event &ev)
        {
            nlohmann::json j;
            j["seq"] = ev.seq;
            j["timestamp_us"] = ev.timestamp_us;
            j["kind"] = pipeline::event_kind_name(ev.kind);
            switch (ev.kind)
            {
            case pipeline::EventKind::PipelineCreated:
            case pipeline::EventKind::PipelineDestroyed:
                j["hash"] = ev.hash;
                j["is_compute"] = ev.is_compute;
                break;
            case pipeline::EventKind::GroupHit:
                j["hash"] = ev.hash;
                j["group"] = ffxiv::group_name(ev.group);
                j["is_compute"] = ev.is_compute;
                j["frame_index"] = ev.frame_index;
                break;
            case pipeline::EventKind::GroupMiss:
                j["hash"] = ev.hash;
                j["is_compute"] = ev.is_compute;
                j["frame_index"] = ev.frame_index;
                break;
            case pipeline::EventKind::Present:
                j["frame_index"] = ev.frame_index;
                break;
            case pipeline::EventKind::Note:
                j["note"] = ev.note;
                break;
            default:
                break;
            }
            return j;
        }

        nlohmann::json build_events_doc(uint64_t since_seq, std::size_t limit)
        {
            const auto page = pipeline::event_log().read_since(since_seq, limit);
            nlohmann::json arr = nlohmann::json::array();
            for (const auto &ev : page.events)
                arr.push_back(build_event_to_json(ev));
            return {
                {"latest_seq", page.latest_seq},
                {"missed", page.missed},
                {"count", page.events.size()},
                {"events", arr},
            };
        }

        nlohmann::json build_log_doc(std::size_t limit)
        {
            const auto entries = logging::recent_logs(limit);
            nlohmann::json arr = nlohmann::json::array();
            for (const auto &e : entries)
            {
                const char *level_str = "info";
                switch (static_cast<reshade::log::level>(e.level))
                {
                case reshade::log::level::error:
                    level_str = "error";
                    break;
                case reshade::log::level::warning:
                    level_str = "warning";
                    break;
                case reshade::log::level::info:
                    level_str = "info";
                    break;
                case reshade::log::level::debug:
                    level_str = "debug";
                    break;
                }
                arr.push_back({
                    {"seq", e.seq},
                    {"timestamp_us", e.timestamp_us},
                    {"level", level_str},
                    {"message", e.message},
                });
            }
            return arr;
        }

        // --- Helpers ---

        void send_json(httplib::Response &res, const nlohmann::json &doc, int status = 200, int indent = 2)
        {
            res.status = status;
            res.set_content(doc.dump(indent), kJsonMime);
        }

        void send_error(httplib::Response &res, int status, const std::string &message)
        {
            nlohmann::json err;
            err["error"] = message;
            send_json(res, err, status);
        }

        ffxiv::GroupId parse_group_name(const std::string &name)
        {
            for (std::size_t i = 0; i < static_cast<std::size_t>(ffxiv::GroupId::Count); ++i)
            {
                const auto g = static_cast<ffxiv::GroupId>(i);
                if (name == ffxiv::group_name(g))
                    return g;
            }
            return ffxiv::GroupId::None;
        }

        nlohmann::json signature_element_to_json(const pipeline::DxbcSignatureElement &e)
        {
            return {
                {"semantic_name", e.semantic_name},
                {"semantic_index", e.semantic_index},
                {"register", e.register_index},
                {"mask", e.component_mask},
                {"rw_mask", e.component_rw_mask},
                {"component_type", pipeline::component_type_name(e.component_type)},
                {"system_value", e.system_value},
            };
        }

        nlohmann::json parsed_dxbc_to_json(const pipeline::ParsedDxbc &p)
        {
            nlohmann::json doc;
            doc["valid"] = p.valid;
            doc["has_input_signature"] = p.has_input_signature;
            doc["has_output_signature"] = p.has_output_signature;
            nlohmann::json inputs = nlohmann::json::array();
            for (const auto &e : p.inputs)
                inputs.push_back(signature_element_to_json(e));
            nlohmann::json outputs = nlohmann::json::array();
            for (const auto &e : p.outputs)
                outputs.push_back(signature_element_to_json(e));
            doc["inputs"] = inputs;
            doc["outputs"] = outputs;
            return doc;
        }

        nlohmann::json shader_profile_to_json(const pipeline::ShaderProfileSnapshot &s)
        {
            nlohmann::json doc;
            doc["pipeline_handle"] = s.pipeline_handle;
            doc["sha256"] = pipeline::to_hex(s.sha256);
            doc["crc32"] = s.crc32;
            doc["is_compute"] = s.is_compute;
            doc["bytecode_size"] = s.bytecode_size;
            doc["bytecode_captured"] = s.bytecode_captured;
            doc["hashed"] = s.hashed;
            doc["dxbc_parsed"] = s.dxbc_parsed;
            doc["signature_evaluated"] = s.signature_evaluated;
            doc["parsed_dxbc"] = parsed_dxbc_to_json(s.parsed_dxbc);
            doc["resolved_group"] = ffxiv::group_name(s.resolved_group);
            doc["first_seen_seq"] = s.first_seen_seq;
            doc["first_seen_timestamp_us"] = s.first_seen_timestamp_us;
            doc["bind_count"] = s.bind_count;
            return doc;
        }

        std::string format_timestamp_for_filename()
        {
            const auto now = std::chrono::system_clock::now();
            const auto t_c = std::chrono::system_clock::to_time_t(now);
            std::tm tm_buf;
            ::localtime_s(&tm_buf, &t_c);
            char buf[64];
            std::strftime(buf, sizeof(buf), "%Y%m%dT%H%M%S", &tm_buf);
            return buf;
        }

        void cors_for_loopback(httplib::Response &res)
        {
            res.set_header("Access-Control-Allow-Origin", "*");
            res.set_header("Access-Control-Allow-Methods", "GET, PUT, POST, DELETE, OPTIONS");
            res.set_header("Access-Control-Allow-Headers", "Content-Type");
        }

    } // namespace

    // --- Pimpl ---

    class InstrumentationServerImpl
    {
    public:
        httplib::Server svr;
    };

    // --- Public class ---

    InstrumentationServer::InstrumentationServer(InstrumentationSettings settings)
        : WorkerThread("instrumentation"), settings_(std::move(settings)), impl_(std::make_unique<InstrumentationServerImpl>())
    {

        auto &svr = impl_->svr;

        svr.set_post_routing_handler([](const httplib::Request &, httplib::Response &res)
                                     { cors_for_loopback(res); });

        svr.Options(R"(/api/v1/.*)", [](const httplib::Request &, httplib::Response &res)
                    {
        cors_for_loopback(res);
        res.status = 204; });

        // ----- Baseline (status / state / settings) -----

        svr.Get("/api/v1/health", [](const httplib::Request &, httplib::Response &res)
                { send_json(res, {{"ok", true}}); });

        svr.Get("/api/v1/build-info", [](const httplib::Request &, httplib::Response &res)
                { send_json(res, {
                                     {"version", kAddonVersion},
                                     {"build_date", kBuildDate},
                                     {"build_time", kBuildTime},
                                 }); });

        svr.Get("/api/v1/status", [](const httplib::Request &, httplib::Response &res)
                { send_json(res, build_status_doc()); });

        svr.Get("/api/v1/info", [](const httplib::Request &, httplib::Response &res)
                { send_json(res, build_info_doc()); });

        svr.Get("/api/v1/state", [](const httplib::Request &, httplib::Response &res)
                {
        auto snapshot = get_live_addon_state();
        if (!snapshot) {
            send_error(res, 503, "no snapshot available yet (waiting for first preset or technique event)");
            return;
        }
        res.set_content(snapshot_to_json_string(*snapshot, 2), kJsonMime); });

        svr.Get("/api/v1/settings", [](const httplib::Request &, httplib::Response &res)
                { send_json(res, core::settings_to_json(current_settings())); });

        // Settings mutators share this logic. `replace_mode == true` does a full
        // replace (PUT) - missing fields fall back to struct defaults.
        // `replace_mode == false` does an RFC 7396 merge-patch (PATCH / POST) -
        // sender supplies only the fields they want to change.
        auto handle_settings_mutation = [](bool replace_mode,
                                           const httplib::Request &req,
                                           httplib::Response &res)
        {
            nlohmann::json body;
            try
            {
                body = nlohmann::json::parse(req.body);
            }
            catch (const std::exception &e)
            {
                send_error(res, 400, std::string("invalid JSON body: ") + e.what());
                return;
            }

            nlohmann::json effective;
            if (replace_mode)
            {
                effective = body;
            }
            else
            {
                // Start from the current on-disk shape and merge the caller's
                // partial document on top (deep merge for objects; null removes;
                // arrays/scalars replace). nlohmann::json::merge_patch implements
                // RFC 7396 directly.
                effective = core::settings_to_json(current_settings());
                effective.merge_patch(body);
            }

            Settings updated;
            std::string parse_error;
            if (!core::settings_from_json(effective, updated, parse_error))
            {
                send_error(res, 400, parse_error);
                return;
            }

            // Mutating instrumentation.* over HTTP would race with the request
            // handler currently servicing the request. Force-preserve the running
            // server's settings so a misconfigured update can't tear down the API.
            // Change instrumentation by editing shadingway-settings.json and
            // restarting the game, or via /api/v1/control once we wire that.
            updated.instrumentation = current_settings().instrumentation;

            if (!apply_settings(updated))
            {
                send_error(res, 500, "settings updated in memory but failed to persist to disk");
                return;
            }
            send_json(res, core::settings_to_json(current_settings()));
        };

        svr.Put("/api/v1/settings", [handle_settings_mutation](const httplib::Request &req, httplib::Response &res)
                { handle_settings_mutation(true, req, res); });

        // RFC 7396 partial merge. The conventional REST verb for partial updates.
        svr.Patch("/api/v1/settings", [handle_settings_mutation](const httplib::Request &req, httplib::Response &res)
                  { handle_settings_mutation(false, req, res); });

        // Alias of PATCH for clients/tools that don't easily issue PATCH. Same
        // RFC 7396 merge-patch semantics - send only the fields you want changed.
        svr.Post("/api/v1/settings", [handle_settings_mutation](const httplib::Request &req, httplib::Response &res)
                 { handle_settings_mutation(false, req, res); });

        // ----- Logs -----

        svr.Get("/api/v1/log/recent", [](const httplib::Request &req, httplib::Response &res)
                {
        std::size_t limit = 128;
        if (req.has_param("limit")) {
            try { limit = static_cast<std::size_t>(std::stoul(req.get_param_value("limit"))); }
            catch (...) {}
        }
        if (limit > 512) limit = 512;
        send_json(res, build_log_doc(limit)); });

        // ----- Pipeline observability -----

        svr.Get("/api/v1/pipeline/hashes", [](const httplib::Request &, httplib::Response &res)
                { send_json(res, build_hashes_doc()); });

        // v0.22 — seed-status endpoint. Reports where the Layer-1 hash table
        // was loaded from (embedded, shadingway INI, or REST INI) and how
        // many hashes per group. Diagnostic for the new file-based seed.
        svr.Get("/api/v1/pipeline/seed-status", [](const httplib::Request &, httplib::Response &res) {
            const auto s = ffxiv::current_seed_stats();
            nlohmann::json per_group = nlohmann::json::array();
            for (const auto& [gid, count] : s.per_group_count) {
                per_group.push_back({
                    {"group", ffxiv::group_name(static_cast<ffxiv::GroupId>(gid))},
                    {"count", count},
                });
            }
            send_json(res, {
                {"source",                ffxiv::seed_source_name(s.source)},
                {"source_path",           s.source_path.string()},
                {"pixel_hashes_loaded",   s.pixel_hashes_loaded},
                {"compute_hashes_loaded", s.compute_hashes_loaded},
                {"groups_present",        s.groups_present},
                {"per_group",             per_group},
                {"warnings",              s.warnings},
                {"loaded_at_iso",         s.loaded_at_iso},
            });
        });

        // POST /api/v1/pipeline/seed-status/reload — re-read the seed
        // INI from disk and re-install the maps. Hot-reloadable; the
        // hash overrides table and any signature-derived promotions
        // survive (they live in separate state).
        svr.Post("/api/v1/pipeline/seed-status/reload", [](const httplib::Request &, httplib::Response &res) {
            const auto s = ffxiv::load_seed();
            send_json(res, {
                {"ok", true},
                {"source", ffxiv::seed_source_name(s.source)},
                {"pixel_hashes_loaded",   s.pixel_hashes_loaded},
                {"compute_hashes_loaded", s.compute_hashes_loaded},
                {"warnings", s.warnings},
            });
        });

        svr.Get("/api/v1/pipeline/frame-stats", [](const httplib::Request &, httplib::Response &res)
                { send_json(res, build_frame_stats_doc()); });

        svr.Get("/api/v1/pipeline/recent-misses", [](const httplib::Request &, httplib::Response &res)
                { send_json(res, build_recent_misses_doc()); });

        svr.Post("/api/v1/pipeline/clear-stats", [](const httplib::Request &, httplib::Response &res)
                 {
        pipeline::frame_stats().clear();
        logging::info("instrumentation: frame stats cleared via API");
        send_json(res, {{"ok", true}}); });

        // POST /api/v1/pipeline/promote-hash
        // Body: { "hash": <uint32>, "group": "Normals", "is_compute": false }
        svr.Post("/api/v1/pipeline/promote-hash", [](const httplib::Request &req, httplib::Response &res)
                 {
        nlohmann::json body;
        try { body = nlohmann::json::parse(req.body); }
        catch (const std::exception& e) {
            send_error(res, 400, std::string("invalid JSON body: ") + e.what());
            return;
        }
        if (!body.contains("hash") || !body["hash"].is_number_integer()) {
            send_error(res, 400, "missing or non-integer 'hash'");
            return;
        }
        if (!body.contains("group") || !body["group"].is_string()) {
            send_error(res, 400, "missing or non-string 'group'");
            return;
        }
        const uint32_t hash = body["hash"].get<uint32_t>();
        const auto group_name_str = body["group"].get<std::string>();
        const auto group = parse_group_name(group_name_str);
        if (group == ffxiv::GroupId::None) {
            send_error(res, 400, std::string("unknown group name: ") + group_name_str);
            return;
        }
        const bool is_compute = body.contains("is_compute") && body["is_compute"].is_boolean()
                                ? body["is_compute"].get<bool>()
                                : false;
        pipeline::hash_overrides().set(hash, group, is_compute);
        logging::info(std::format("instrumentation: promoted hash {} -> {} ({})",
                                  hash, group_name_str, is_compute ? "compute" : "pixel"));
        send_json(res, {
            {"ok", true},
            {"hash", hash},
            {"group", group_name_str},
            {"is_compute", is_compute},
        }); });

        // DELETE /api/v1/pipeline/promote-hash?hash=<n>&is_compute=<bool>
        svr.Delete("/api/v1/pipeline/promote-hash", [](const httplib::Request &req, httplib::Response &res)
                   {
        if (!req.has_param("hash")) { send_error(res, 400, "missing 'hash' query param"); return; }
        uint32_t hash = 0;
        try { hash = static_cast<uint32_t>(std::stoul(req.get_param_value("hash"))); }
        catch (...) { send_error(res, 400, "invalid 'hash' value"); return; }
        const bool is_compute = req.has_param("is_compute") &&
                                req.get_param_value("is_compute") == "true";
        pipeline::hash_overrides().clear(hash, is_compute);
        send_json(res, {{"ok", true}}); });

        // ----- Event stream (polling) -----

        svr.Get("/api/v1/events/recent", [](const httplib::Request &req, httplib::Response &res)
                {
        uint64_t since = 0;
        std::size_t limit = 256;
        if (req.has_param("since")) {
            try { since = static_cast<uint64_t>(std::stoull(req.get_param_value("since"))); }
            catch (...) {}
        }
        if (req.has_param("limit")) {
            try { limit = static_cast<std::size_t>(std::stoul(req.get_param_value("limit"))); }
            catch (...) {}
        }
        if (limit > 1024) limit = 1024;
        send_json(res, build_events_doc(since, limit)); });

        // ----- Master kill-switch + control -----

        // POST /api/v1/control/reload-effects
        // GET /api/v1/control/enabled - current master toggle state
        svr.Get("/api/v1/control/enabled", [](const httplib::Request &, httplib::Response &res)
                { send_json(res, {{"enabled", pipeline::event_router::is_enabled()}}); });

        // POST /api/v1/control/enabled
        // Body: {"enabled": true|false}
        // Master kill-switch for the entire event-router hot path. When false,
        // every per-draw / per-dispatch / per-bind / per-present handler returns
        // immediately at the top. Use this to measure shadingway's FPS overhead
        // (toggle on/off while watching the in-game framerate counter), or as
        // an emergency bypass.
        svr.Post("/api/v1/control/enabled",
                 [](const httplib::Request &req, httplib::Response &res)
                 {
                     bool enabled = true;
                     try
                     {
                         auto j = nlohmann::json::parse(req.body);
                         if (j.contains("enabled"))
                             enabled = j["enabled"].get<bool>();
                     }
                     catch (const std::exception &e)
                     {
                         send_error(res, 400, std::string("invalid body: ") + e.what());
                         return;
                     }
                     pipeline::event_router::set_enabled(enabled);
                     send_json(res, {{"ok", true}, {"enabled", enabled}});
                 });

        // GET /api/v1/diagnostics/event-metrics
        // Per-category cycle accounting. Each handler reports calls,
        // total_ns, and mean_ns. Diff the totals between "enabled=true" and
        // "enabled=false" samples to isolate the per-handler work cost.
        svr.Get("/api/v1/diagnostics/event-metrics",
                [](const httplib::Request &, httplib::Response &res)
                {
                    nlohmann::json doc;
                    doc["enabled"] = pipeline::event_router::is_enabled();
                    nlohmann::json arr = nlohmann::json::array();
                    for (std::size_t i = 0; i < pipeline::metrics::kCategoryCount; ++i)
                    {
                        const auto c = static_cast<pipeline::metrics::Category>(i);
                        const auto snap = pipeline::metrics::snapshot(c);
                        arr.push_back({
                            {"category", pipeline::metrics::category_name(c)},
                            {"calls", snap.calls},
                            {"total_ns", snap.total_ns},
                            {"mean_ns", snap.mean_ns},
                        });
                    }
                    doc["categories"] = arr;
                    send_json(res, doc);
                });

        // POST /api/v1/diagnostics/event-metrics/reset - zero all counters.
        svr.Post("/api/v1/diagnostics/event-metrics/reset",
                 [](const httplib::Request &, httplib::Response &res)
                 {
                     pipeline::metrics::reset_all();
                     send_json(res, {{"ok", true}});
                 });

        svr.Post("/api/v1/control/reload-effects", [](const httplib::Request &, httplib::Response &res)
                 {
        if (!pipeline::event_router::has_active_runtime()) {
            send_error(res, 503, "no active ReShade runtime (game still loading?)");
            return;
        }
        pipeline::event_router::request_reload_effects();
        send_json(res, {{"ok", true}, {"note", "scheduled for next reshade_present"}}); });

        // ----- Shader profile table -----

        // GET /api/v1/shaders/stats - table stats (count, storage bytes, cap,
        // per-stage backlog under lazy resolution mode).
        svr.Get("/api/v1/shaders/stats", [](const httplib::Request &, httplib::Response &res)
                {
        const auto s = pipeline::shader_profiles().stats();
        send_json(res, {
            {"profile_count",         s.profile_count},
            {"pending_hashing",       s.pending_hashing},
            {"pending_dxbc_parse",    s.pending_dxbc_parse},
            {"pending_match",         s.pending_match},
            {"signature_evaluated",   s.signature_evaluated},
            {"bytecode_bytes_stored", s.bytecode_bytes_stored},
            {"bytecode_storage_cap",  s.bytecode_storage_cap},
            {"storage_cap_reached",   s.storage_cap_reached},
        }); });

        // GET /api/v1/shaders?group=X&limit=N&offset=M&min_binds=K&sort=FIELD&dir=asc|desc
        //   group filter:
        //     omitted      → all shaders
        //     "None"       → only unmatched (no resolved group)
        //     "<GroupName>" → only that group (e.g., "Normals", "MotionVectors")
        //   min_binds: drop profiles whose bind_count is below this threshold.
        //     Useful for narrowing the haystack to "shaders actually used in the
        //     current scene." Default 0 (no filter).
        //   sort: bind_count | bytecode_size | first_seen_seq. Default: bind_count.
        //   dir: asc | desc. Default desc for counts/sizes, asc for first_seen_seq.
        svr.Get("/api/v1/shaders", [](const httplib::Request &req, httplib::Response &res)
                {
        std::optional<ffxiv::GroupId> filter;
        if (req.has_param("group")) {
            const auto name = req.get_param_value("group");
            if (name == "None") filter = ffxiv::GroupId::None;
            else {
                const auto g = parse_group_name(name);
                if (g != ffxiv::GroupId::None) filter = g;
            }
        }
        std::size_t limit = 50;
        std::size_t offset = 0;
        uint64_t    min_binds = 0;
        std::string sort_field = "bind_count";
        std::string dir;
        if (req.has_param("limit"))     { try { limit  = static_cast<std::size_t>(std::stoul(req.get_param_value("limit")));  } catch (...) {} }
        if (req.has_param("offset"))    { try { offset = static_cast<std::size_t>(std::stoul(req.get_param_value("offset"))); } catch (...) {} }
        if (req.has_param("min_binds")) { try { min_binds = std::stoull(req.get_param_value("min_binds")); } catch (...) {} }
        if (req.has_param("sort"))      { sort_field = req.get_param_value("sort"); }
        if (req.has_param("dir"))       { dir        = req.get_param_value("dir"); }
        if (limit > 1000) limit = 1000;

        // Pull a large window from the table (limit+offset before filtering is
        // a lower bound; we need more to account for filter drops + sort).
        // Sorting and filtering at the API layer is fine - entire table is at
        // most ~30K entries.
        auto items = pipeline::shader_profiles().list(filter, 100000, 0);

        if (min_binds > 0) {
            items.erase(std::remove_if(items.begin(), items.end(),
                [&](const pipeline::ShaderProfileSnapshot& s) { return s.bind_count < min_binds; }),
                items.end());
        }

        // Sort. Default direction depends on the field.
        bool ascending = (sort_field == "first_seen_seq");
        if (dir == "asc")  ascending = true;
        if (dir == "desc") ascending = false;

        auto cmp = [&](const pipeline::ShaderProfileSnapshot& a,
                      const pipeline::ShaderProfileSnapshot& b) {
            uint64_t av = 0, bv = 0;
            if      (sort_field == "bytecode_size")          { av = a.bytecode_size;          bv = b.bytecode_size; }
            else if (sort_field == "first_seen_seq")         { av = a.first_seen_seq;         bv = b.first_seen_seq; }
            else /* default: bind_count */                   { av = a.bind_count;             bv = b.bind_count; }
            return ascending ? (av < bv) : (av > bv);
        };
        std::sort(items.begin(), items.end(), cmp);

        // Apply offset + limit AFTER sorting.
        const std::size_t total = items.size();
        if (offset >= total) items.clear();
        else {
            items.erase(items.begin(), items.begin() + offset);
            if (items.size() > limit) items.resize(limit);
        }

        nlohmann::json arr = nlohmann::json::array();
        for (const auto& it : items) arr.push_back(shader_profile_to_json(it));
        send_json(res, {
            {"count",         items.size()},
            {"total_matched", total},
            {"limit",         limit},
            {"offset",        offset},
            {"sort",          sort_field},
            {"dir",           ascending ? "asc" : "desc"},
            {"min_binds",     min_binds},
            {"items",         arr},
        }); });

        // GET /api/v1/shaders/by-crc/{crc}?is_compute=true|false
        svr.Get(R"(/api/v1/shaders/by-crc/(\d+))", [](const httplib::Request &req, httplib::Response &res)
                {
        uint32_t crc = 0;
        try { crc = static_cast<uint32_t>(std::stoul(req.matches[1])); }
        catch (...) { send_error(res, 400, "invalid crc"); return; }
        const bool is_compute = req.has_param("is_compute") &&
                                req.get_param_value("is_compute") == "true";
        const auto found = pipeline::shader_profiles().find_by_crc(crc, is_compute);
        if (!found) { send_error(res, 404, "no profile with that crc"); return; }
        send_json(res, shader_profile_to_json(*found)); });

        // GET /api/v1/shaders/by-sha/{hex_or_prefix}
        //   Full 64-char hex → exact match. Shorter → prefix match (up to 32 hits).
        svr.Get(R"(/api/v1/shaders/by-sha/([0-9a-fA-F]+))",
                [](const httplib::Request &req, httplib::Response &res)
                {
                    const std::string hex = req.matches[1];
                    if (hex.size() == 64)
                    {
                        pipeline::Sha256Digest sha;
                        if (!pipeline::from_hex(hex, sha))
                        {
                            send_error(res, 400, "invalid sha256 hex");
                            return;
                        }
                        const auto found = pipeline::shader_profiles().find_by_sha(sha);
                        if (!found)
                        {
                            send_error(res, 404, "no profile with that sha");
                            return;
                        }
                        send_json(res, shader_profile_to_json(*found));
                    }
                    else
                    {
                        const auto items = pipeline::shader_profiles().find_by_sha_prefix(hex, 32);
                        nlohmann::json arr = nlohmann::json::array();
                        for (const auto &it : items)
                            arr.push_back(shader_profile_to_json(it));
                        send_json(res, {
                                           {"prefix", hex},
                                           {"count", items.size()},
                                           {"items", arr},
                                       });
                    }
                });

        // GET /api/v1/shaders/{sha_hex}/bytecode - raw DXBC bytes
        svr.Get(R"(/api/v1/shaders/([0-9a-fA-F]{64})/bytecode)",
                [](const httplib::Request &req, httplib::Response &res)
                {
                    pipeline::Sha256Digest sha;
                    if (!pipeline::from_hex(req.matches[1], sha))
                    {
                        send_error(res, 400, "invalid sha256 hex");
                        return;
                    }
                    const auto bytes = pipeline::shader_profiles().bytecode_for_sha(sha);
                    if (bytes.empty())
                    {
                        send_error(res, 404, "no bytecode (unknown sha, or storage cap reached at capture time)");
                        return;
                    }
                    res.set_content(std::string(bytes.begin(), bytes.end()), "application/octet-stream");
                    res.set_header("Content-Disposition",
                                   std::string("attachment; filename=\"") + pipeline::to_hex(sha) + ".dxbc\"");
                });

        // ----- Signature-based group resolver -----

        // GET /api/v1/signatures - all signatures from the live registry.
        svr.Get("/api/v1/signatures", [](const httplib::Request &, httplib::Response &res)
                {
        const auto sigs = ffxiv::signature_registry().all();
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& sig : sigs) {
            arr.push_back(ffxiv::SignatureRegistry::signature_to_json(sig));
        }
        send_json(res, {
            {"count",      arr.size()},
            {"file_path",  ffxiv::signature_registry().file_path().string()},
            {"signatures", arr},
        }); });

        // GET /api/v1/signatures/{name} - fetch one (URL-encoded name).
        svr.Get(R"(/api/v1/signatures/(.+))", [](const httplib::Request &req, httplib::Response &res)
                {
        // Skip lifecycle endpoints which also start with /api/v1/signatures/
        const auto sub = std::string(req.matches[1]);
        if (sub == "reload" || sub == "reset-defaults" || sub == "re-resolve" || sub == "preview") {
            // These are POST-only; if someone hits them with GET we return 405.
            res.status = 405;
            send_error(res, 405, "use POST for this endpoint");
            return;
        }
        const auto found = ffxiv::signature_registry().find(sub);
        if (!found) { send_error(res, 404, "no signature with that name"); return; }
        send_json(res, ffxiv::SignatureRegistry::signature_to_json(*found)); });

        // POST /api/v1/signatures - add a new signature. Body: signature JSON.
        svr.Post("/api/v1/signatures", [](const httplib::Request &req, httplib::Response &res)
                 {
        nlohmann::json body;
        try { body = nlohmann::json::parse(req.body); }
        catch (const std::exception& e) {
            send_error(res, 400, std::string("invalid JSON body: ") + e.what()); return;
        }
        std::string err;
        auto sig = ffxiv::SignatureRegistry::signature_from_json(body, err);
        if (!sig) { send_error(res, 400, err); return; }
        if (!ffxiv::signature_registry().add(*sig)) {
            send_error(res, 409, "signature with that name already exists; use PUT to replace");
            return;
        }
        logging::info("instrumentation: signature added: " + sig->name);
        send_json(res, ffxiv::SignatureRegistry::signature_to_json(*sig), 201); });

        // PUT /api/v1/signatures/{name} - replace an existing signature.
        svr.Put(R"(/api/v1/signatures/(.+))", [](const httplib::Request &req, httplib::Response &res)
                {
        const std::string existing_name = req.matches[1];
        nlohmann::json body;
        try { body = nlohmann::json::parse(req.body); }
        catch (const std::exception& e) {
            send_error(res, 400, std::string("invalid JSON body: ") + e.what()); return;
        }
        std::string err;
        auto sig = ffxiv::SignatureRegistry::signature_from_json(body, err);
        if (!sig) { send_error(res, 400, err); return; }
        if (!ffxiv::signature_registry().update(existing_name, *sig)) {
            send_error(res, 404, "no signature with that name; use POST to add");
            return;
        }
        logging::info("instrumentation: signature updated: " + existing_name);
        send_json(res, ffxiv::SignatureRegistry::signature_to_json(*sig)); });

        // DELETE /api/v1/signatures/{name}
        svr.Delete(R"(/api/v1/signatures/(.+))", [](const httplib::Request &req, httplib::Response &res)
                   {
        const std::string name = req.matches[1];
        if (!ffxiv::signature_registry().remove(name)) {
            send_error(res, 404, "no signature with that name");
            return;
        }
        logging::info("instrumentation: signature removed: " + name);
        send_json(res, {{"ok", true}, {"removed", name}}); });

        // POST /api/v1/signatures/reload - re-read from shadingway-signatures.json.
        svr.Post("/api/v1/signatures/reload", [](const httplib::Request &, httplib::Response &res)
                 {
        ffxiv::signature_registry().reload_from_disk();
        send_json(res, {{"ok", true}, {"count", ffxiv::signature_registry().all().size()}}); });

        // POST /api/v1/signatures/reset-defaults - restore built-in defaults.
        svr.Post("/api/v1/signatures/reset-defaults", [](const httplib::Request &, httplib::Response &res)
                 {
        ffxiv::signature_registry().reset_to_defaults();
        send_json(res, {{"ok", true}, {"count", ffxiv::signature_registry().all().size()}}); });

        // v0.21.2 — Phase 2: signature derivation kernel.
        //
        // POST /api/v1/signatures/derive
        //   Body (all optional):
        //     {
        //       "min_members": 3,           // min seed members to derive
        //       "sample_cap": 5,            // diagnostic sample size
        //       "bytecode_tolerance": 0.20, // ± buffer on size bounds
        //       "acceptance_threshold": 0.95,
        //       "require_bind_count": false,
        //       "persist": false            // install acceptable results
        //     }
        //
        //   Returns per-group derivation report. When persist=true,
        //   acceptable signatures are added to (or replaced in) the
        //   live registry under names like "auto:Normals".
        svr.Post("/api/v1/signatures/derive", [](const httplib::Request &req, httplib::Response &res) {
            ffxiv::DerivationConfig cfg;
            bool persist = false;
            if (!req.body.empty()) {
                try {
                    auto j = nlohmann::json::parse(req.body);
                    if (j.contains("min_members") && j["min_members"].is_number_integer())
                        cfg.min_members_for_derivation = j["min_members"].get<std::size_t>();
                    if (j.contains("sample_cap") && j["sample_cap"].is_number_integer())
                        cfg.sample_cap = j["sample_cap"].get<std::size_t>();
                    if (j.contains("bytecode_tolerance") && j["bytecode_tolerance"].is_number())
                        cfg.bytecode_size_tolerance = j["bytecode_tolerance"].get<float>();
                    if (j.contains("acceptance_threshold") && j["acceptance_threshold"].is_number())
                        cfg.acceptance_threshold = j["acceptance_threshold"].get<float>();
                    if (j.contains("require_bind_count") && j["require_bind_count"].is_boolean())
                        cfg.require_bind_count = j["require_bind_count"].get<bool>();
                    if (j.contains("persist") && j["persist"].is_boolean())
                        persist = j["persist"].get<bool>();
                } catch (const std::exception& e) {
                    send_error(res, 400, std::string("invalid body: ") + e.what()); return;
                }
            }

            const auto results = ffxiv::derive_signatures(cfg);

            auto sample_to_json = [](const ffxiv::DerivationSampleShader& s) {
                return nlohmann::json{
                    {"sha256",        s.sha256},
                    {"crc32",         s.crc32},
                    {"is_compute",    s.is_compute},
                    {"bytecode_size", s.bytecode_size},
                    {"actual_group",  s.actual_group},
                };
            };

            nlohmann::json arr = nlohmann::json::array();
            for (const auto& r : results) {
                nlohmann::json fn = nlohmann::json::array();
                for (const auto& s : r.false_negative_samples)    fn.push_back(sample_to_json(s));
                nlohmann::json cp = nlohmann::json::array();
                for (const auto& s : r.conflict_positive_samples) cp.push_back(sample_to_json(s));
                nlohmann::json wp = nlohmann::json::array();
                for (const auto& s : r.wild_positive_samples)     wp.push_back(sample_to_json(s));

                arr.push_back({
                    {"group",                ffxiv::group_name(r.group)},
                    {"seed_members",         r.seed_members},
                    {"seed_members_parsed",  r.seed_members_parsed},
                    {"true_positives",       r.true_positives},
                    {"false_negatives",      r.false_negatives},
                    {"conflict_positives",   r.conflict_positives},
                    {"wild_positives",       r.wild_positives},
                    {"confidence",           r.confidence},
                    {"acceptable",           r.acceptable},
                    {"notes",                r.notes},
                    {"candidate_signature",  ffxiv::SignatureRegistry::signature_to_json(r.candidate)},
                    {"false_negative_samples",    fn},
                    {"conflict_positive_samples", cp},
                    {"wild_positive_samples",     wp},
                });
            }

            std::size_t installed = 0;
            if (persist) installed = ffxiv::install_derived(results);

            send_json(res, {
                {"derived_count", results.size()},
                {"installed",     installed},
                {"persisted",     persist},
                {"results",       arr},
            });
        });

        // POST /api/v1/signatures/re-resolve - apply the current signature library
        // against every captured profile.
        //   ?dry_run=true       → don't mutate state; just report what would happen.
        //   ?bypass_static=true → skip the static CRC32 table; signatures-only.
        //   ?samples=N          → include up to N example shader deltas (default 20).
        // The combination `dry_run=true&bypass_static=true` is the FIDELITY TEST:
        // measure how much of the current classification signatures alone recover.
        svr.Post("/api/v1/signatures/re-resolve", [](const httplib::Request &req, httplib::Response &res)
                 {
        const bool dry_run       = req.has_param("dry_run")       && req.get_param_value("dry_run")       == "true";
        const bool bypass_static = req.has_param("bypass_static") && req.get_param_value("bypass_static") == "true";
        std::size_t sample_cap   = 20;
        if (req.has_param("samples")) {
            try { sample_cap = static_cast<std::size_t>(std::stoul(req.get_param_value("samples"))); }
            catch (...) {}
        }
        if (sample_cap > 50) sample_cap = 50;

        const auto stats = pipeline::shader_profiles().re_resolve_all(dry_run, bypass_static);

        // Per-group breakdown: for each known group, show prior count vs next count.
        // The diff is the headline "fidelity" number per group.
        nlohmann::json groups = nlohmann::json::object();
        for (std::size_t i = 1; i < static_cast<std::size_t>(ffxiv::GroupId::Count); ++i) {
            const auto g = static_cast<ffxiv::GroupId>(i);
            const std::size_t prior = (i < stats.group_prior_count.size()) ? stats.group_prior_count[i] : 0;
            const std::size_t next  = (i < stats.group_next_count.size())  ? stats.group_next_count[i]  : 0;
            if (prior == 0 && next == 0) continue;
            groups[ffxiv::group_name(g)] = {
                {"prior", prior},
                {"next",  next},
                {"diff",  static_cast<long long>(next) - static_cast<long long>(prior)},
            };
        }

        auto delta_to_json = [&](const pipeline::ShaderProfileTable::ResolutionDelta& d) {
            return nlohmann::json{
                {"sha256",      pipeline::to_hex(d.sha)},
                {"crc32",       d.crc32},
                {"is_compute",  d.is_compute},
                {"prior_group", ffxiv::group_name(static_cast<ffxiv::GroupId>(d.prior_group))},
                {"next_group",  ffxiv::group_name(static_cast<ffxiv::GroupId>(d.next_group))},
            };
        };

        auto trim = [&](const std::vector<pipeline::ShaderProfileTable::ResolutionDelta>& v) {
            nlohmann::json arr = nlohmann::json::array();
            for (std::size_t i = 0; i < v.size() && i < sample_cap; ++i)
                arr.push_back(delta_to_json(v[i]));
            return arr;
        };

        // Fidelity score: fraction of previously-resolved profiles that remain
        // resolved (regardless of whether the group is the same - capturing
        // strict-equal would be `total_resolved - group_changed - newly_unmatched`).
        const std::size_t prior_resolved = stats.total - (stats.total
            - stats.newly_matched - stats.newly_unmatched - stats.group_changed
            - (stats.resolved_by_static + stats.resolved_by_signature));
        // Easier: total profiles minus those that became unmatched.
        const std::size_t still_resolved_after = (stats.resolved_by_static + stats.resolved_by_signature);
        double fidelity_score = 0.0;
        if (prior_resolved > 0) {
            // (prior_resolved - newly_unmatched - group_changed) / prior_resolved
            // = fraction of profiles whose prior group was preserved
            const std::size_t preserved = (prior_resolved >= stats.newly_unmatched + stats.group_changed)
                ? (prior_resolved - stats.newly_unmatched - stats.group_changed) : 0;
            fidelity_score = static_cast<double>(preserved) / static_cast<double>(prior_resolved);
        }

        send_json(res, {
            {"mode", {
                {"dry_run",       dry_run},
                {"bypass_static", bypass_static},
            }},
            {"total",                 stats.total},
            {"resolved_by_static",    stats.resolved_by_static},
            {"resolved_by_signature", stats.resolved_by_signature},
            {"still_unmatched",       stats.still_unmatched},
            {"newly_matched",         stats.newly_matched},
            {"newly_unmatched",       stats.newly_unmatched},
            {"group_changed",         stats.group_changed},
            {"fidelity_score",        fidelity_score},
            {"groups",                groups},
            {"sample_lost",           trim(stats.sample_lost)},
            {"sample_gained",         trim(stats.sample_gained)},
            {"sample_changed",        trim(stats.sample_changed)},
        }); });

        // POST /api/v1/signatures/preview - submit a candidate signature, get
        // back the match count + first few examples WITHOUT committing it. The
        // core tuning tool: iterate freely against captured profiles before
        // saving.
        svr.Post("/api/v1/signatures/preview", [](const httplib::Request &req, httplib::Response &res)
                 {
        nlohmann::json body;
        try { body = nlohmann::json::parse(req.body); }
        catch (const std::exception& e) {
            send_error(res, 400, std::string("invalid JSON body: ") + e.what()); return;
        }
        std::string err;
        auto sig = ffxiv::SignatureRegistry::signature_from_json(body, err);
        if (!sig) { send_error(res, 400, err); return; }

        std::size_t example_cap = 5;
        if (req.has_param("examples")) {
            try { example_cap = static_cast<std::size_t>(std::stoul(req.get_param_value("examples"))); }
            catch (...) {}
        }
        if (example_cap > 50) example_cap = 50;

        // Walk every profile and test against the candidate signature.
        std::size_t total_match = 0;
        std::size_t total_skipped = 0;
        nlohmann::json matches    = nlohmann::json::array();
        nlohmann::json near_misses = nlohmann::json::array(); // sigs that failed by 1 predicate

        // Pull all profiles via the existing list() helper.
        constexpr std::size_t kPageSize = 4096;
        std::size_t offset = 0;
        while (true) {
            auto page = pipeline::shader_profiles().list(std::nullopt, kPageSize, offset);
            if (page.empty()) break;
            for (const auto& snap : page) {
                const auto attempt = ffxiv::evaluate_signature(snap, *sig);
                if (attempt.matched) {
                    ++total_match;
                    if (matches.size() < example_cap) {
                        matches.push_back({
                            {"sha256",       pipeline::to_hex(snap.sha256)},
                            {"crc32",        snap.crc32},
                            {"bytecode_size",snap.bytecode_size},
                            {"bind_count",   snap.bind_count},
                            {"prior_group",  ffxiv::group_name(snap.resolved_group)},
                        });
                    }
                } else if (attempt.failed_predicates.size() == 1 &&
                          near_misses.size() < example_cap) {
                    near_misses.push_back({
                        {"sha256",            pipeline::to_hex(snap.sha256)},
                        {"crc32",             snap.crc32},
                        {"bytecode_size",     snap.bytecode_size},
                        {"bind_count",        snap.bind_count},
                        {"failed_predicate",  attempt.failed_predicates[0]},
                        {"passed_predicates", attempt.passed_predicates},
                    });
                }
            }
            if (page.size() < kPageSize) break;
            offset += kPageSize;
        }

        send_json(res, {
            {"candidate_name",  sig->name},
            {"candidate_group", ffxiv::group_name(sig->group)},
            {"would_match",     total_match},
            {"examples",        matches},
            {"near_misses",     near_misses},
        }); });

        // GET /api/v1/shaders/{sha_hex}/match-details - explain how this shader
        // scored against EVERY registered signature. Powers iterative tuning of
        // the signature library.
        svr.Get(R"(/api/v1/shaders/([0-9a-fA-F]{64})/match-details)",
                [](const httplib::Request &req, httplib::Response &res)
                {
                    pipeline::Sha256Digest sha;
                    if (!pipeline::from_hex(req.matches[1], sha))
                    {
                        send_error(res, 400, "invalid sha256 hex");
                        return;
                    }
                    const auto profile = pipeline::shader_profiles().find_by_sha(sha);
                    if (!profile)
                    {
                        send_error(res, 404, "no profile with that sha");
                        return;
                    }
                    const auto attempts = ffxiv::match_all(*profile);
                    nlohmann::json arr = nlohmann::json::array();
                    for (const auto &a : attempts)
                    {
                        arr.push_back({
                            {"signature_name", a.signature_name},
                            {"group", ffxiv::group_name(a.group)},
                            {"matched", a.matched},
                            {"confidence_if_matched", a.confidence_if_matched},
                            {"passed_predicates", a.passed_predicates},
                            {"failed_predicates", a.failed_predicates},
                        });
                    }
                    send_json(res, {
                                       {"sha256", pipeline::to_hex(profile->sha256)},
                                       {"crc32", profile->crc32},
                                       {"resolved", ffxiv::group_name(profile->resolved_group)},
                                       {"attempts", arr},
                                   });
                });

        // ----- Training mode (guided signature learning) -----

        // GET /api/v1/training/status?refresh=true
        svr.Get("/api/v1/training/status", [](const httplib::Request &req, httplib::Response &res)
                {
        const bool force = req.has_param("refresh") && req.get_param_value("refresh") == "true";
        const auto p = training::training_session().snapshot(force);
        nlohmann::json per_sig = nlohmann::json::array();
        for (const auto& s : p.per_signature) {
            nlohmann::json entry;
            entry["signature_name"]       = s.signature_name;
            entry["group"]                = ffxiv::group_name(s.group);
            entry["learned"]              = s.learned;
            entry["matching_count"]       = s.matching_count;
            entry["actively_bound_count"] = s.actively_bound_count;
            entry["exemplar_bind_count"]  = s.exemplar_bind_count;
            entry["learned_at_us"]        = s.learned_at_us;
            if (s.learned) entry["exemplar_sha256"] = pipeline::to_hex(s.exemplar_sha);
            per_sig.push_back(std::move(entry));
        }
        send_json(res, {
            {"state",             training::state_name(p.state)},
            {"n_learned",         p.n_learned},
            {"n_total",           p.n_total},
            {"started_at_us",     p.started_at_us},
            {"finished_at_us",    p.finished_at_us},
            {"last_refreshed_us", p.last_refreshed_us},
            {"per_signature",     per_sig},
        }); });

        // POST /api/v1/training/start
        svr.Post("/api/v1/training/start", [](const httplib::Request &, httplib::Response &res)
                 {
        training::training_session().start();
        const auto p = training::training_session().snapshot(true);
        send_json(res, {{"state", training::state_name(p.state)}, {"n_total", p.n_total}}); });

        // POST /api/v1/training/finish
        svr.Post("/api/v1/training/finish", [](const httplib::Request &, httplib::Response &res)
                 {
        training::training_session().finish();
        const auto p = training::training_session().snapshot(true);
        send_json(res, {
            {"state",     training::state_name(p.state)},
            {"n_learned", p.n_learned},
            {"n_total",   p.n_total},
        }); });

        // POST /api/v1/training/reset
        svr.Post("/api/v1/training/reset", [](const httplib::Request &, httplib::Response &res)
                 {
        training::training_session().reset();
        send_json(res, {{"state", training::state_name(training::SessionState::Idle)}}); });

        // ── v0.22 Phase 3: unified training lifecycle endpoints ───────

        // GET /api/v1/training/lifecycle
        //   The full ADR 0001 lifecycle picture: per-aspect status board
        //   (kind, target, achieved, threshold, live_hit_rate, armed,
        //   warming_up, learn_source) plus aggregate lifecycle state.
        svr.Get("/api/v1/training/lifecycle", [](const httplib::Request &, httplib::Response &res) {
            const auto aspects = core::training_controller().snapshot_aspects();
            nlohmann::json arr = nlohmann::json::array();
            for (const auto &a : aspects) {
                arr.push_back({
                    {"kind",           core::aspect_kind_name(a.kind)},
                    {"target",         a.target},
                    {"achieved",       a.achieved},
                    {"threshold",      a.threshold},
                    {"live_hit_rate",  a.live_hit_rate},
                    {"armed",          a.armed},
                    {"warming_up",     a.warming_up},
                    {"learn_source",   a.learn_source},
                    {"last_observation_frame", a.last_observation_frame},
                });
            }
            const auto life = core::training_controller().lifecycle();
            send_json(res, {
                {"lifecycle",          core::lifecycle_name(life)},
                {"fraction_validated", core::training_controller().fraction_validated()},
                {"aspect_count",       aspects.size()},
                {"aspects",            arr},
                {"trained_file_path",  core::training_controller().trained_file_path().string()},
            });
        });

        // POST /api/v1/training/train
        //   Runs a full training cycle synchronously: derives
        //   signatures, snapshots every kind's current achievement,
        //   writes the unified shadingway-trained.json file. Atomic;
        //   safe to repeat. ~300ms on a steady-state session.
        svr.Post("/api/v1/training/train", [](const httplib::Request &, httplib::Response &res) {
            const auto r = core::training_controller().run_training_cycle();
            send_json(res, {
                {"ok", r.error.empty()},
                {"aspects_recorded",     r.aspects_recorded},
                {"signatures_derived",   r.signatures_derived},
                {"signatures_installed", r.signatures_installed},
                {"saved_to_path",        r.saved_to_path},
                {"achieved_by_aspect",   r.achieved_by_aspect},
                {"error",                r.error},
            });
        });

        // v0.22 Phase 4: revalidation triggers ──────────────────────────

        // GET /api/v1/training/revalidation
        //   Reports whether a revalidation is currently scheduled or
        //   running. Auto-triggers happen on game-version mismatch at
        //   addon load AND on seed INI mtime change.
        svr.Get("/api/v1/training/revalidation",
                [](const httplib::Request &, httplib::Response &res) {
            const auto s = core::training_controller().revalidation_status();
            send_json(res, {
                {"needs_revalidation",        s.needs_revalidation},
                {"reason",                    s.reason},
                {"trained_against_version",   s.trained_against_version},
                {"live_target_version",       s.live_target_version},
                {"background_cycle_running",  s.background_cycle_running},
                {"background_cycle_frame_started",  s.background_cycle_frame_started},
                {"background_cycle_frame_finished", s.background_cycle_frame_finished},
            });
        });

        // POST /api/v1/training/revalidate
        //   Manually trigger an asynchronous training cycle. Returns
        //   409 if a background cycle is already running.
        svr.Post("/api/v1/training/revalidate",
                 [](const httplib::Request &, httplib::Response &res) {
            const bool ok = core::training_controller().trigger_background_training();
            if (!ok) {
                send_error(res, 409, "a background training cycle is already running");
                return;
            }
            send_json(res, {
                {"ok", true},
                {"note", "training cycle scheduled in background; poll /api/v1/training/revalidation"},
            });
        });

        // POST /api/v1/training/bundle  (body: optional {"path": "..."})
        svr.Post("/api/v1/training/bundle", [](const httplib::Request &req, httplib::Response &res)
                 {
        std::optional<std::filesystem::path> dest;
        if (!req.body.empty()) {
            try {
                auto j = nlohmann::json::parse(req.body);
                if (j.contains("path") && j["path"].is_string()) {
                    dest = std::filesystem::path(j["path"].get<std::string>());
                }
            } catch (...) {}
        }
        const auto result = training::training_session().export_bundle(dest);
        if (!result.ok) {
            send_error(res, 500, result.error);
            return;
        }
        send_json(res, {{"ok", true}, {"path", result.path}}); });

        // ----- Shader persistence -----

        // POST /api/v1/persistence/dump-all - flush every in-memory profile (and
        // its bytecode, if captured) to disk. Content-addressed; safe to re-run
        // across sessions - existing files are skipped.
        svr.Post("/api/v1/persistence/dump-all", [](const httplib::Request &, httplib::Response &res)
                 {
        const auto stats = pipeline::shader_persister().dump_all();
        nlohmann::json doc;
        doc["root_directory"]              = stats.root_directory;
        doc["shaders_written"]             = stats.shaders_written;
        doc["shaders_skipped_exists"]      = stats.shaders_skipped_exists;
        doc["shaders_skipped_no_bytecode"] = stats.shaders_skipped_no_bytecode;
        doc["bytes_written"]               = stats.bytes_written;
        doc["errors"]                      = stats.errors;
        send_json(res, doc); });

        // GET /api/v1/persistence/status - where dumps will land and whether the
        // root directory currently exists.
        svr.Get("/api/v1/persistence/status", [](const httplib::Request &, httplib::Response &res)
                {
        const auto root = pipeline::shader_persister().root_directory();
        send_json(res, {
            {"root_directory", root.string()},
            {"root_exists",    std::filesystem::exists(root)},
        }); });

        // ----- Engine-data extraction status -----

        // GET /api/v1/extraction/status
        // Per-semantic snapshot of the extraction subsystem. For each semantic
        // (MOTIONVECTORS, NORMALS, etc.) reports the FFXIV group it maps to, the
        // SRV slot (for compute-SRV extraction) or RT index (for MRT extraction),
        // the owned-texture descriptor (width/height/format), the copy count, and
        // the last error if any.
        svr.Get("/api/v1/extraction/status", [](const httplib::Request &, httplib::Response &res)
                {
        const auto snap = extraction::extraction_manager().snapshot();
        nlohmann::json doc;
        doc["device_active"] = snap.device_active;
        doc["current_frame"] = snap.current_frame;
        nlohmann::json arr = nlohmann::json::array();
        for (std::size_t i = 0; i < snap.semantic_count; ++i) {
            const auto& s = snap.semantics[i];
            nlohmann::json entry;
            entry["semantic"]          = s.semantic_name;
            entry["group"]             = ffxiv::group_name(s.group);
            entry["srv_slot"]          = s.srv_slot;
            entry["allocated"]         = s.owned_texture.handle != 0;
            entry["source_width"]      = s.source_width;
            entry["source_height"]     = s.source_height;
            entry["source_format"]     = static_cast<uint32_t>(s.source_format);
            entry["copy_count"]        = s.copy_count;
            entry["skip_format"]       = s.skip_format;
            entry["last_copy_frame"]   = s.last_copy_frame;
            entry["last_error"]        = s.last_error;
            arr.push_back(std::move(entry));
        }
        doc["semantics"] = arr;
        send_json(res, doc); });

        // ----- RT census (unknown-buffer discovery) -----

        // GET /api/v1/diagnostics/rt-census
        // Returns the accumulated per-RT bind statistics. Each record shows the
        // resource (as a session-stable opaque id, not the raw D3D pointer),
        // format, dimensions, and bind counts both total and per MRT slot.
        // Useful for spotting candidate buffers - e.g., "this R10G10B10A2
        // 1920x1080 resource is bound to slot 2 47K times" is a strong albedo
        // candidate.
        //
        // Note: `resource_id` is a stable hash of the underlying pointer for the
        // duration of this device session. It is NOT the raw pointer (we don't
        // leak ASLR-relevant addresses in the API), but it is consistent so
        // callers can correlate records across multiple polls.
        svr.Get("/api/v1/diagnostics/rt-census", [](const httplib::Request &, httplib::Response &res)
                {
        const auto& census = extraction::rt_census();
        const auto records = census.snapshot();
        nlohmann::json doc;
        doc["enabled"] = census.enabled();
        doc["record_count"] = records.size();
        doc["capacity_reached"] = census.capacity_reached();
        doc["max_records"] = static_cast<uint64_t>(extraction::RTCensus::kMaxRecords);
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& r : records) {
            nlohmann::json entry;
            // FNV-1a 64-bit hash of the raw handle. Stable per session,
            // reveals nothing about the process address layout.
            uint64_t h = 0xcbf29ce484222325ULL;
            for (int b = 0; b < 8; ++b) {
                h ^= static_cast<uint8_t>((r.resource_handle >> (b * 8)) & 0xff);
                h *= 0x100000001b3ULL;
            }
            entry["resource_id"]     = h;
            entry["format"]          = static_cast<uint32_t>(r.format);
            entry["width"]           = r.width;
            entry["height"]          = r.height;
            entry["total_binds"]     = r.total_binds;
            nlohmann::json by_idx = nlohmann::json::array();
            for (auto v : r.binds_by_index) by_idx.push_back(v);
            entry["binds_by_index"]  = by_idx;
            entry["first_seen_frame"] = r.first_seen_frame;
            entry["last_seen_frame"]  = r.last_seen_frame;
            arr.push_back(std::move(entry));
        }
        doc["records"] = arr;
        send_json(res, doc); });

        // POST /api/v1/diagnostics/rt-census/enable
        // Body: {"enabled": true} or {"enabled": false}
        svr.Post("/api/v1/diagnostics/rt-census/enable",
                 [](const httplib::Request &req, httplib::Response &res)
                 {
                     bool on = true;
                     if (!req.body.empty())
                     {
                         try
                         {
                             auto j = nlohmann::json::parse(req.body);
                             if (j.contains("enabled"))
                                 on = j["enabled"].get<bool>();
                         }
                         catch (const std::exception &e)
                         {
                             send_error(res, 400, std::string("invalid body: ") + e.what());
                             return;
                         }
                     }
                     extraction::rt_census().set_enabled(on);
                     send_json(res, {{"ok", true}, {"enabled", on}});
                 });

        // POST /api/v1/diagnostics/rt-census/reset
        svr.Post("/api/v1/diagnostics/rt-census/reset",
                 [](const httplib::Request &, httplib::Response &res)
                 {
                     extraction::rt_census().reset();
                     send_json(res, {{"ok", true}});
                 });

        // ----- v0.14: SRV census (mirror of rt-census for SRV bindings) -----

        svr.Get("/api/v1/diagnostics/srv-census", [](const httplib::Request &, httplib::Response &res)
                {
        const auto& census = extraction::srv_census();
        const auto records = census.snapshot();
        nlohmann::json doc;
        doc["enabled"]          = census.enabled();
        doc["record_count"]     = records.size();
        doc["capacity_reached"] = census.capacity_reached();
        doc["max_records"]      = static_cast<uint64_t>(extraction::SRVCensus::kMaxRecords);
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& r : records) {
            nlohmann::json entry;
            // FNV-1a hash of raw handle - stable per session, no ASLR leak.
            uint64_t h = 0xcbf29ce484222325ULL;
            for (int b = 0; b < 8; ++b) {
                h ^= static_cast<uint8_t>((r.resource_handle >> (b * 8)) & 0xff);
                h *= 0x100000001b3ULL;
            }
            entry["resource_id"]     = h;
            entry["format"]          = static_cast<uint32_t>(r.format);
            entry["width"]           = r.width;
            entry["height"]          = r.height;
            entry["total_binds"]     = r.total_binds;
            nlohmann::json by_group = nlohmann::json::array();
            for (std::size_t i = 0; i < r.binds_by_group.size(); ++i) {
                if (r.binds_by_group[i] == 0) continue;
                by_group.push_back({
                    {"group", ffxiv::group_name(static_cast<ffxiv::GroupId>(i))},
                    {"count", r.binds_by_group[i]},
                });
            }
            entry["binds_by_group"] = by_group;
            nlohmann::json by_stage = nlohmann::json::array();
            for (std::size_t i = 0; i < r.binds_by_stage.size(); ++i) {
                if (r.binds_by_stage[i] == 0) continue;
                by_stage.push_back({
                    {"stage", pipeline::descriptor_tracking::stage_index_name(i)},
                    {"count", r.binds_by_stage[i]},
                });
            }
            entry["binds_by_stage"] = by_stage;
            entry["first_seen_frame"] = r.first_seen_frame;
            entry["last_seen_frame"]  = r.last_seen_frame;
            arr.push_back(std::move(entry));
        }
        doc["records"] = arr;
        send_json(res, doc); });

        svr.Post("/api/v1/diagnostics/srv-census/enable",
                 [](const httplib::Request &req, httplib::Response &res)
                 {
                     bool on = true;
                     if (!req.body.empty())
                     {
                         try
                         {
                             auto j = nlohmann::json::parse(req.body);
                             if (j.contains("enabled"))
                                 on = j["enabled"].get<bool>();
                         }
                         catch (const std::exception &e)
                         {
                             send_error(res, 400, std::string("invalid body: ") + e.what());
                             return;
                         }
                     }
                     extraction::srv_census().set_enabled(on);
                     send_json(res, {{"ok", true}, {"enabled", on}});
                 });

        svr.Post("/api/v1/diagnostics/srv-census/reset",
                 [](const httplib::Request &, httplib::Response &res)
                 {
                     extraction::srv_census().reset();
                     send_json(res, {{"ok", true}});
                 });

        // ----- Module health (boundary-defense status) -----

        // GET /api/v1/activity - tool-level discovery state machine.
        svr.Get("/api/v1/activity",
                [](const httplib::Request &, httplib::Response &res)
                {
                    const auto a = core::activity_controller().snapshot();
                    send_json(res, {
                                       {"level", a.level_label},
                                       {"ms_in_current_level", a.ms_in_current_level},
                                       {"ms_since_init", a.ms_since_init},
                                       {"presents_total", a.presents_total},
                                       {"presents_at_level_entry", a.presents_at_level_entry},
                                       {"quiet_pipelines_frames", a.quiet_pipelines_frames},
                                       {"quiet_pipelines_threshold", core::ActivityController::kQuietPipelinesFrames},
                                       {"quiet_constants_frames", a.quiet_constants_frames},
                                       {"quiet_constants_threshold", core::ActivityController::kQuietConstantsFrames},
                                       {"unknown_hashes_in_window", a.unknown_hashes_in_window},
                                       {"unknown_hashes_threshold", core::ActivityController::kUnknownHashThreshold},
                                       {"unknown_hashes_window_sec", core::ActivityController::kUnknownHashWindowSec},
                                       {"promotions_to_settled", a.promotions_to_settled},
                                       {"demotions_from_settled", a.demotions_from_settled},
                                   });
                });

        // POST /api/v1/activity/retrain - explicit demote to Discovering (resets
        // the quiet-window counters so promotion has to be re-earned).
        svr.Post("/api/v1/activity/retrain",
                 [](const httplib::Request &, httplib::Response &res)
                 {
                     core::activity_controller().request_retrain();
                     send_json(res, {{"ok", true}, {"level", activity_level_name(core::activity_controller().level())}});
                 });

        // GET /api/v1/diagnostics/rendering-steady - sliding-window watchdog
        // state. Goes false on long frame deltas, runtime/device recreation,
        // and pipeline-creation surges. Consumers (UI Bypass) gate on
        // is_steady() to avoid SEH during render-loop transitions.
        svr.Get("/api/v1/diagnostics/rendering-steady",
                [](const httplib::Request &, httplib::Response &res)
                {
                    const auto s = core::rendering_steady().snapshot();
                    send_json(res, {
                                       {"steady", s.steady},
                                       {"consecutive_steady_frames", s.consecutive_steady_frames},
                                       {"recovery_frames_required", core::RenderingSteady::kRecoveryFramesRequired},
                                       {"pause_count_total", s.pause_count_total},
                                       {"last_pause_frame", s.last_pause_frame},
                                       {"last_pause_reason", s.last_pause_reason},
                                       {"last_frame_delta_ms", s.last_frame_delta_ms},
                                       {"pause_threshold_ms", core::RenderingSteady::kPauseThresholdMs},
                                       {"pipelines_in_surge_window", s.pipelines_in_surge_window},
                                       {"surge_window_start_frame", s.surge_window_start_frame},
                                       {"surge_threshold", core::RenderingSteady::kPipelineSurgeThreshold},
                                       {"surge_window_presents", core::RenderingSteady::kPipelineSurgeWindowPresents},
                                       {"frame_index", s.frame_index},
                                   });
                });

        // GET /api/v1/extraction/layouts - current discovery state per semantic.
        // Per the "everything has a signature, everything has a shape" mantra:
        // primary keys live in this map, shapes (hints) live in code; promotion
        // is automatic across matching observations.
        svr.Get("/api/v1/extraction/layouts",
                [](const httplib::Request &, httplib::Response &res)
                {
                    const auto snap = extraction::layout_discoverer().snapshot();
                    nlohmann::json arr = nlohmann::json::array();
                    for (const auto &dl : snap.entries)
                    {
                        arr.push_back({
                            {"group_name", ffxiv::group_name(dl.group)},
                            {"kind", extraction::layout_kind_name(dl.kind)},
                            {"stage", dl.stage},
                            {"root_param", dl.root_param},
                            {"slot", dl.slot},
                            {"format", dl.format},
                            {"promoted", dl.promoted},
                            {"observations", dl.observations},
                            {"first_observed_frame", dl.first_observed_frame},
                            {"last_observed_frame", dl.last_observed_frame},
                            {"candidate_root_param", dl.candidate_root_param},
                            {"candidate_slot", dl.candidate_slot},
                            {"candidate_format", dl.candidate_format},
                            {"consecutive_matches", dl.consecutive_matches},
                        });
                    }
                    send_json(res, {
                                       {"layouts", arr},
                                       {"promotion_threshold", extraction::LayoutDiscoverer::kPromotionThreshold},
                                   });
                });

        // GET /api/v1/activity/cache - discovery-cache status.
        svr.Get("/api/v1/activity/cache",
                [](const httplib::Request &, httplib::Response &res)
                {
                    const auto c = core::discovery_cache_status();
                    send_json(res, {
                                       {"hit_at_startup", c.hit_at_startup},
                                       {"present_on_disk", c.present_on_disk},
                                       {"disk_exe_version", c.disk_exe_version},
                                       {"disk_saved_at_micros", c.disk_saved_at_micros},
                                       {"disk_session_count", c.disk_session_count},
                                       {"replayed_pixel", c.replayed_pixel},
                                       {"replayed_compute", c.replayed_compute},
                                       {"replayed_constants", c.replayed_constants},
                                       {"last_save_micros", c.last_save_micros},
                                       {"saved_pixel", c.saved_pixel},
                                       {"saved_compute", c.saved_compute},
                                       {"saved_constants", c.saved_constants},
                                   });
                });

        // GET /api/v1/diagnostics/boot-phase
        // Current boot phase + per-module requirement readiness. Use this to
        // explain why a particular module is currently a no-op (e.g. UI Bypass
        // is `waiting` until PipelinesStable). Real-world signals, not timers.
        svr.Get("/api/v1/diagnostics/boot-phase",
                [](const httplib::Request &, httplib::Response &res)
                {
                    const auto bs = core::boot_sequencer().snapshot();
                    nlohmann::json mods = nlohmann::json::array();
                    for (const auto &mr : bs.module_requirements)
                    {
                        mods.push_back({
                            {"id", mr.id},
                            {"requires", core::phase_name(mr.required)},
                            {"ready", mr.ready},
                        });
                    }
                    send_json(res, {
                                       {"phase", bs.phase_label},
                                       {"presents_total", bs.presents_total},
                                       {"pipelines_seen_total", bs.pipelines_seen_total},
                                       {"quiet_present_frames", bs.quiet_present_frames},
                                       {"quiet_threshold_frames", core::BootSequencer::kPipelinesStableQuietFrames},
                                       {"device_alive", bs.device_alive},
                                       {"runtime_alive", bs.runtime_alive},
                                       {"ms_in_current_phase", bs.ms_in_current_phase},
                                       {"ms_since_addon_loaded", bs.ms_since_addon_loaded},
                                       {"modules", mods},
                                   });
                });

        // GET /api/v1/diagnostics/module-health
        // Per-module status: Healthy / Degraded / Disabled. Each module is a
        // logical subsystem with its own safe_call wrapper at the event-handler
        // boundary. If a module crosses the failure threshold within the window
        // it auto-disables, and its disable callback (if any) fires to release
        // runtime resources.
        svr.Get("/api/v1/diagnostics/module-health",
                [](const httplib::Request &, httplib::Response &res)
                {
                    const auto snap = core::module_health().snapshot();
                    nlohmann::json arr = nlohmann::json::array();
                    for (const auto &m : snap)
                    {
                        const char *status = "healthy";
                        if (m.status == core::ModuleHealth::Status::Degraded)
                            status = "degraded";
                        if (m.status == core::ModuleHealth::Status::Disabled)
                            status = "disabled";
                        arr.push_back({
                            {"id", m.id},
                            {"display_name", m.display_name},
                            {"status", status},
                            {"invocation_count", m.invocation_count},
                            {"failure_count", m.failure_count},
                            {"last_failure_micros", m.last_failure_micros},
                            {"last_error", m.last_error},
                            {"auto_disabled", m.auto_disabled},
                        });
                    }
                    send_json(res, {
                                       {"modules", arr},
                                       {"failure_threshold", core::ModuleHealth::kFailureThreshold},
                                       {"failure_window_sec", core::ModuleHealth::kFailureWindowSec},
                                   });
                });

        // POST /api/v1/diagnostics/module-health/{id}/reenable
        svr.Post(R"(/api/v1/diagnostics/module-health/([a-zA-Z0-9_-]+)/reenable)",
                 [](const httplib::Request &req, httplib::Response &res)
                 {
                     const auto id = req.matches[1].str();
                     core::module_health().reenable(id);
                     send_json(res, {{"ok", true}, {"id", id}});
                 });

        // POST /api/v1/diagnostics/module-health/{id}/disable
        svr.Post(R"(/api/v1/diagnostics/module-health/([a-zA-Z0-9_-]+)/disable)",
                 [](const httplib::Request &req, httplib::Response &res)
                 {
                     const auto id = req.matches[1].str();
                     core::module_health().force_disable(id);
                     send_json(res, {{"ok", true}, {"id", id}});
                 });

        // GET /api/v1/diagnostics/descriptor-tracker - device-global descriptor
        // heap statistics. Confirms that update_descriptor_tables /
        // copy_descriptor_tables are actually firing (the prerequisite for the
        // MOTIONVECTORS extraction to work).
        svr.Get("/api/v1/diagnostics/descriptor-tracker",
                [](const httplib::Request &, httplib::Response &res)
                {
                    const auto s = pipeline::descriptor_tracking::descriptor_tracker().stats();
                    send_json(res, {
                                       {"tracked_tables", s.tracked_tables},
                                       {"tracked_slots", s.tracked_slots},
                                       {"updates_total", s.updates_total},
                                       {"copies_total", s.copies_total},
                                   });
                });

        // GET /api/v1/diagnostics/mv-bindings - one-shot inventory of what is
        // bound at compute stage when MOTIONVECTORS dispatch fails to find its
        // configured SRV. Up to 5 snapshots accumulated; reset via POST .../reset.
        // Use this to find the actual (root_param, slot) where FFXIV's MV
        // compute reads its inputs from.
        svr.Get("/api/v1/diagnostics/mv-bindings",
                [](const httplib::Request &, httplib::Response &res)
                {
                    const auto d = extraction::extraction_manager().mv_diagnostic();
                    nlohmann::json arr = nlohmann::json::array();
                    // FNV-1a hash for ID stabilization (no raw pointer leak).
                    auto hash64 = [](uint64_t v)
                    {
                        uint64_t h = 0xcbf29ce484222325ULL;
                        for (int b = 0; b < 8; ++b)
                        {
                            h ^= static_cast<uint8_t>((v >> (b * 8)) & 0xff);
                            h *= 0x100000001b3ULL;
                        }
                        return h;
                    };
                    const char *type_names[] = {
                        "sampler", "sampler_with_resource_view", "texture_srv", "texture_uav",
                        "buffer_srv", "buffer_uav", "constant_buffer"};
                    for (const auto &e : d.entries)
                    {
                        nlohmann::json je;
                        je["dispatch_seq"] = e.dispatch_seq;
                        je["frame"] = e.frame;
                        je["cs_hash"] = e.cs_hash;
                        nlohmann::json binds = nlohmann::json::array();
                        for (const auto &b : e.bindings)
                        {
                            const auto type_idx = static_cast<uint32_t>(b.type);
                            const char *type_str = (type_idx < std::size(type_names))
                                                       ? type_names[type_idx]
                                                       : "unknown";
                            binds.push_back({
                                {"root_param", b.root_param},
                                {"slot", b.slot},
                                {"type", type_str},
                                {"table_id", hash64(b.table_id)},
                                {"view_id", hash64(b.view_id)},
                                {"resource_id", hash64(b.resource_id)},
                                {"format", b.format},
                                {"width", b.width},
                                {"height", b.height},
                            });
                        }
                        je["bindings"] = binds;
                        arr.push_back(std::move(je));
                    }
                    send_json(res, {
                                       {"total_attempts", d.total_attempts},
                                       {"total_captured", d.total_captured},
                                       {"entries", arr},
                                   });
                });

        svr.Post("/api/v1/diagnostics/mv-bindings/reset",
                 [](const httplib::Request &, httplib::Response &res)
                 {
                     extraction::extraction_manager().mv_diagnostic_reset();
                     send_json(res, {{"ok", true}});
                 });

        // GET /api/v1/diagnostics/draw-bindings - per-group MRT inventory
        // captured during the first N matched draws of each pixel-shader
        // group. Use to identify the actual MRT slot of each canonical
        // engine buffer (NORMALS/MATERIAL/DECALS/DECALS_WATER) and re-tune
        // hints if the discovery promoted to a stale slot.
        svr.Get("/api/v1/diagnostics/draw-bindings",
                [](const httplib::Request &, httplib::Response &res)
                {
                    const auto d = extraction::extraction_manager().draw_diagnostic();
                    nlohmann::json arr = nlohmann::json::array();
                    for (const auto &e : d.entries)
                    {
                        nlohmann::json rts = nlohmann::json::array();
                        for (const auto &b : e.rts)
                        {
                            rts.push_back({
                                {"slot", b.slot},
                                {"format", b.format},
                                {"width", b.width},
                                {"height", b.height},
                                {"resource_id", b.resource_id},
                                {"view_id", b.view_id},
                            });
                        }
                        arr.push_back({
                            {"draw_seq", e.draw_seq},
                            {"frame", e.frame},
                            {"ps_hash", e.ps_hash},
                            {"group_name", e.group_name},
                            {"rts", rts},
                        });
                    }
                    send_json(res, {
                                       {"entries", arr},
                                       {"total_attempts", d.total_attempts},
                                       {"total_captured", d.total_captured},
                                       {"cap_per_group", extraction::ExtractionManager::kDrawDiagnosticCapPerGroup},
                                   });
                });

        svr.Post("/api/v1/diagnostics/draw-bindings/reset",
                 [](const httplib::Request &, httplib::Response &res)
                 {
                     extraction::extraction_manager().draw_diagnostic_reset();
                     send_json(res, {{"ok", true}});
                 });

        // ----- v0.15: constant discovery + extraction -----

        // GET /api/v1/constants/discovered - list promoted (actively exposed)
        // constants with their tuple identity and promotion evidence.
        svr.Get("/api/v1/constants/discovered",
                [](const httplib::Request &, httplib::Response &res)
                {
                    const auto promoted = pipeline::constant_discovery().list_promoted();
                    nlohmann::json arr = nlohmann::json::array();
                    for (const auto &dc : promoted)
                    {
                        nlohmann::json e;
                        e["canonical_name"] = dc.canonical_name;
                        e["cb_slot"] = dc.tuple.cb_slot;
                        e["offset_bytes"] = dc.tuple.offset_bytes;
                        e["size_bytes"] = dc.tuple.size_bytes;
                        e["var_class"] = pipeline::cb_var_class_name(dc.tuple.var_class);
                        e["base_type"] = pipeline::cb_var_base_name(dc.tuple.base_type);
                        e["rows"] = dc.tuple.rows;
                        e["columns"] = dc.tuple.columns;
                        e["best_group_share"] = dc.best_group_share;
                        e["first_promoted_frame"] = dc.first_promoted_frame;
                        nlohmann::json gc = nlohmann::json::array();
                        for (const auto &[g, c] : dc.group_read_counts)
                        {
                            gc.push_back({{"group", ffxiv::group_name(g)}, {"count", c}});
                        }
                        e["group_read_counts"] = gc;
                        arr.push_back(std::move(e));
                    }
                    send_json(res, {{"promoted", arr}});
                });

        // GET /api/v1/constants/frequency - full frequency table (every observed
        // tuple, sorted by total_count desc). For exploration / debugging.
        svr.Get("/api/v1/constants/frequency",
                [](const httplib::Request &, httplib::Response &res)
                {
                    const auto freq = pipeline::constant_discovery().list_frequency_table();
                    nlohmann::json arr = nlohmann::json::array();
                    for (const auto &fe : freq)
                    {
                        nlohmann::json e;
                        e["most_common_name"] = fe.most_common_name;
                        e["cb_slot"] = fe.tuple.cb_slot;
                        e["offset_bytes"] = fe.tuple.offset_bytes;
                        e["size_bytes"] = fe.tuple.size_bytes;
                        e["var_class"] = pipeline::cb_var_class_name(fe.tuple.var_class);
                        e["base_type"] = pipeline::cb_var_base_name(fe.tuple.base_type);
                        e["rows"] = fe.tuple.rows;
                        e["columns"] = fe.tuple.columns;
                        e["total_count"] = fe.total_count;
                        nlohmann::json gc = nlohmann::json::array();
                        for (const auto &[g, c] : fe.group_counts)
                        {
                            gc.push_back({{"group", ffxiv::group_name(g)}, {"count", c}});
                        }
                        e["group_counts"] = gc;
                        arr.push_back(std::move(e));
                    }
                    send_json(res, {{"frequency", arr}});
                });

        // GET /api/v1/constants/values - current captured byte data for promoted
        // constants. Interpreted as float arrays where applicable.
        svr.Get("/api/v1/constants/values",
                [](const httplib::Request &, httplib::Response &res)
                {
                    const auto snap = extraction::constant_extraction().snapshot();
                    nlohmann::json arr = nlohmann::json::array();
                    for (const auto &slot : snap.slots)
                    {
                        nlohmann::json e;
                        e["canonical_name"] = slot.descriptor.canonical_name;
                        e["capture_count"] = slot.capture_count;
                        e["torn_reads"] = slot.torn_reads;
                        e["bound_uniform_count"] = slot.bound_uniforms.size();
                        // Decode bytes by type.
                        if (!slot.latest_value.empty())
                        {
                            const auto &t = slot.descriptor.tuple;
                            const std::size_t elem_count = std::max<std::size_t>(1u, std::size_t(t.rows) * std::size_t(t.columns));
                            nlohmann::json vals = nlohmann::json::array();
                            if (t.base_type == pipeline::CbVarBase::Float &&
                                slot.latest_value.size() >= elem_count * 4)
                            {
                                const auto *p = reinterpret_cast<const float *>(slot.latest_value.data());
                                for (std::size_t i = 0; i < elem_count; ++i)
                                    vals.push_back(p[i]);
                            }
                            else if ((t.base_type == pipeline::CbVarBase::Int ||
                                      t.base_type == pipeline::CbVarBase::UInt) &&
                                     slot.latest_value.size() >= elem_count * 4)
                            {
                                const auto *p = reinterpret_cast<const int32_t *>(slot.latest_value.data());
                                for (std::size_t i = 0; i < elem_count; ++i)
                                    vals.push_back(p[i]);
                            }
                            e["values"] = vals;
                        }
                        arr.push_back(std::move(e));
                    }
                    send_json(res, {{"slots", arr},
                                    {"mapped_resources_tracked", snap.mapped_resources_tracked},
                                    {"interesting_handles_count", snap.interesting_handles_count},
                                    {"unmap_publishes_total", snap.unmap_publishes_total},
                                    {"torn_reads_total", snap.torn_reads_total}});
                });

        // POST /api/v1/constants/promote - force-promote a tuple even if it
        // doesn't cross thresholds. Body: { "cb_slot": N, "offset": M,
        // "size": K, "rows": R, "columns": C, "base_type": "float|int|uint",
        // "label": "g_View" }
        svr.Post("/api/v1/constants/promote",
                 [](const httplib::Request &req, httplib::Response &res)
                 {
                     pipeline::ConstantTuple t;
                     std::string label;
                     try
                     {
                         auto j = nlohmann::json::parse(req.body);
                         t.cb_slot = j.value("cb_slot", 0u);
                         t.offset_bytes = j.value("offset", 0u);
                         t.size_bytes = j.value("size", 0u);
                         t.rows = static_cast<uint16_t>(j.value("rows", 1u));
                         t.columns = static_cast<uint16_t>(j.value("columns", 1u));
                         const std::string bt = j.value("base_type", "float");
                         if (bt == "float")
                             t.base_type = pipeline::CbVarBase::Float;
                         else if (bt == "int")
                             t.base_type = pipeline::CbVarBase::Int;
                         else if (bt == "uint")
                             t.base_type = pipeline::CbVarBase::UInt;
                         else if (bt == "bool")
                             t.base_type = pipeline::CbVarBase::Bool;
                         else if (bt == "double")
                             t.base_type = pipeline::CbVarBase::Double;
                         else
                             t.base_type = pipeline::CbVarBase::Unknown;
                         if (t.rows > 1 || t.columns > 1)
                             t.var_class = pipeline::CbVarClass::Matrix;
                         else
                             t.var_class = pipeline::CbVarClass::Scalar;
                         label = j.value("label", "");
                     }
                     catch (const std::exception &e)
                     {
                         send_error(res, 400, std::string("invalid body: ") + e.what());
                         return;
                     }
                     if (label.empty())
                     {
                         send_error(res, 400, "label required");
                         return;
                     }
                     if (!pipeline::constant_discovery().force_promote(t, label))
                     {
                         send_error(res, 409, "promotion rejected (already promoted or capacity reached)");
                         return;
                     }
                     extraction::constant_extraction().resync_tracked_constants();
                     send_json(res, {{"ok", true}});
                 });

        // POST /api/v1/constants/demote - body: { "name": "g_View" }
        svr.Post("/api/v1/constants/demote",
                 [](const httplib::Request &req, httplib::Response &res)
                 {
                     std::string name;
                     try
                     {
                         auto j = nlohmann::json::parse(req.body);
                         name = j.value("name", "");
                     }
                     catch (const std::exception &e)
                     {
                         send_error(res, 400, std::string("invalid body: ") + e.what());
                         return;
                     }
                     if (!pipeline::constant_discovery().demote(name))
                     {
                         send_error(res, 404, "no such promoted constant");
                         return;
                     }
                     extraction::constant_extraction().resync_tracked_constants();
                     send_json(res, {{"ok", true}});
                 });

        // ----- v0.16: UI bypass -----

        svr.Get("/api/v1/extraction/ui-bypass", [](const httplib::Request &, httplib::Response &res)
                {
        const auto s = extraction::ui_bypass().snapshot();
        send_json(res, {
            {"enabled",            s.enabled},
            {"runtime_active",     s.runtime_active},
            {"triggers_total",     s.triggers_total},
            {"last_trigger_frame", s.last_trigger_frame},
            {"current_frame",      s.current_frame},
            {"last_error",         s.last_error},
        }); });

        svr.Post("/api/v1/extraction/ui-bypass/enable",
                 [](const httplib::Request &req, httplib::Response &res)
                 {
                     bool on = true;
                     if (!req.body.empty())
                     {
                         try
                         {
                             auto j = nlohmann::json::parse(req.body);
                             if (j.contains("enabled"))
                                 on = j["enabled"].get<bool>();
                         }
                         catch (const std::exception &e)
                         {
                             send_error(res, 400, std::string("invalid body: ") + e.what());
                             return;
                         }
                     }
                     extraction::ui_bypass().set_enabled(on);
                     send_json(res, {{"ok", true}, {"enabled", on}});
                 });

        // Configurable bypass trigger (group set, event kind, target RTV).
        // GET returns current config; POST sets any subset (omitted fields preserved).
        //
        // Body shape:
        //   {
        //     "trigger_groups": ["UI", "UI_2", ...],   // group names from ffxiv::GroupId
        //     "trigger_event":  "draw" | "bind_render_target",
        //     "target":         "back_buffer" | "current_rtv_slot_0"
        //   }
        svr.Get("/api/v1/extraction/ui-bypass/config",
                [](const httplib::Request &, httplib::Response &res)
                {
                    const auto s = extraction::ui_bypass().snapshot();
                    nlohmann::json groups = nlohmann::json::array();
                    for (int g = 1; g < static_cast<int>(ffxiv::GroupId::Count); ++g)
                    {
                        if (s.trigger_groups_mask & (1u << g))
                        {
                            groups.push_back(ffxiv::group_name(static_cast<ffxiv::GroupId>(g)));
                        }
                    }
                    nlohmann::json all_groups = nlohmann::json::array();
                    for (int g = 1; g < static_cast<int>(ffxiv::GroupId::Count); ++g)
                    {
                        all_groups.push_back(ffxiv::group_name(static_cast<ffxiv::GroupId>(g)));
                    }
                    send_json(res, {
                                       {"trigger_groups", groups},
                                       {"trigger_event", extraction::bypass_trigger_event_name(s.trigger_event)},
                                       {"target", extraction::bypass_target_name(s.target)},
                                       {"trigger_groups_mask", s.trigger_groups_mask},
                                       {"available_groups", all_groups},
                                       {"available_trigger_events", nlohmann::json::array({"draw", "bind_render_target"})},
                                       {"available_targets", nlohmann::json::array({"back_buffer", "current_rtv_slot_0"})},
                                   });
                });
        svr.Post("/api/v1/extraction/ui-bypass/config",
                 [](const httplib::Request &req, httplib::Response &res)
                 {
                     nlohmann::json j;
                     try
                     {
                         if (!req.body.empty())
                             j = nlohmann::json::parse(req.body);
                     }
                     catch (const std::exception &e)
                     {
                         send_error(res, 400, std::string("invalid body: ") + e.what());
                         return;
                     }
                     if (j.contains("trigger_groups") && j["trigger_groups"].is_array())
                     {
                         uint32_t mask = 0;
                         for (const auto &g : j["trigger_groups"])
                         {
                             if (!g.is_string())
                                 continue;
                             const std::string name = g.get<std::string>();
                             for (int gi = 1; gi < static_cast<int>(ffxiv::GroupId::Count); ++gi)
                             {
                                 if (name == ffxiv::group_name(static_cast<ffxiv::GroupId>(gi)))
                                 {
                                     mask |= (1u << gi);
                                     break;
                                 }
                             }
                         }
                         extraction::ui_bypass().set_trigger_groups_bitmask(mask);
                     }
                     if (j.contains("trigger_event") && j["trigger_event"].is_string())
                     {
                         extraction::ui_bypass().set_trigger_event(
                             extraction::parse_bypass_trigger_event(j["trigger_event"].get<std::string>()));
                     }
                     if (j.contains("target") && j["target"].is_string())
                     {
                         extraction::ui_bypass().set_target(
                             extraction::parse_bypass_target(j["target"].get<std::string>()));
                     }
                     // Echo back the resulting config for confirmation.
                     const auto s = extraction::ui_bypass().snapshot();
                     nlohmann::json groups = nlohmann::json::array();
                     for (int g = 1; g < static_cast<int>(ffxiv::GroupId::Count); ++g)
                     {
                         if (s.trigger_groups_mask & (1u << g))
                         {
                             groups.push_back(ffxiv::group_name(static_cast<ffxiv::GroupId>(g)));
                         }
                     }
                     send_json(res, {
                                        {"ok", true},
                                        {"trigger_groups", groups},
                                        {"trigger_event", extraction::bypass_trigger_event_name(s.trigger_event)},
                                        {"target", extraction::bypass_target_name(s.target)},
                                    });
                 });

        // ----- Probe configuration (point a probe semantic at any RT) -----

        // GET /api/v1/extraction/probe - current probe configuration + status
        svr.Get("/api/v1/extraction/probe", [](const httplib::Request &, httplib::Response &res)
                {
        const auto p = extraction::extraction_manager().probe_status();
        nlohmann::json doc;
        doc["enabled"]         = p.enabled;
        doc["semantic_name"]   = p.config.semantic_name;
        doc["source_group"]    = ffxiv::group_name(p.config.source_group);
        doc["path"]            = extraction::probe_path_name(p.config.path);
        doc["rt_index"]        = p.config.rt_index;
        doc["srv_root_param"]  = p.config.srv_root_param;
        doc["srv_slot"]        = p.config.srv_slot;
        doc["capture_mode"]    = extraction::probe_capture_mode_name(p.config.capture_mode);
        doc["binding_active"]  = p.binding_active;
        doc["copy_count"]      = p.state.copy_count;
        doc["skip_format"]     = p.state.skip_format;
        doc["last_copy_frame"] = p.state.last_copy_frame;
        doc["source_width"]    = p.state.source_width;
        doc["source_height"]   = p.state.source_height;
        doc["source_format"]   = static_cast<uint32_t>(p.state.source_format);
        doc["last_error"]      = p.state.last_error;
        send_json(res, doc); });

        // POST /api/v1/extraction/probe
        // Body: {
        //   "semantic_name":   "ALBEDO_PROBE",
        //   "source_group":    "Normals",
        //   "path":            "pixel_rtv" | "pixel_srv" | "compute_srv",
        //   "rt_index":        0..7  (required when path=pixel_rtv)
        //   "srv_root_param":  0..15 (required when path=pixel_srv|compute_srv; default 0)
        //   "srv_slot":        0..127 (required when path=pixel_srv|compute_srv)
        // }
        svr.Post("/api/v1/extraction/probe",
                 [](const httplib::Request &req, httplib::Response &res)
                 {
                     extraction::ProbeConfig cfg;
                     try
                     {
                         auto j = nlohmann::json::parse(req.body);
                         if (j.contains("semantic_name") && !j["semantic_name"].is_null())
                             cfg.semantic_name = j["semantic_name"].get<std::string>();
                         if (j.contains("source_group") && !j["source_group"].is_null())
                             cfg.source_group = parse_group_name(j["source_group"].get<std::string>());
                         if (j.contains("path") && !j["path"].is_null())
                         {
                             const auto p = extraction::parse_probe_path(j["path"].get<std::string>());
                             if (!p)
                             {
                                 send_error(res, 400,
                                            "invalid path: expected 'pixel_rtv', 'pixel_srv', or 'compute_srv'");
                                 return;
                             }
                             cfg.path = *p;
                         }
                         if (j.contains("rt_index") && !j["rt_index"].is_null())
                             cfg.rt_index = j["rt_index"].get<int>();
                         if (j.contains("srv_root_param") && !j["srv_root_param"].is_null())
                             cfg.srv_root_param = j["srv_root_param"].get<int>();
                         if (j.contains("srv_slot") && !j["srv_slot"].is_null())
                             cfg.srv_slot = j["srv_slot"].get<int>();
                         if (j.contains("capture_mode") && !j["capture_mode"].is_null())
                         {
                             const auto m = extraction::parse_probe_capture_mode(j["capture_mode"].get<std::string>());
                             if (!m)
                             {
                                 send_error(res, 400,
                                            "invalid capture_mode: expected 'first' or 'last'");
                                 return;
                             }
                             cfg.capture_mode = *m;
                         }
                         // Legacy aliases for v0.13 callers that don't yet send the new keys.
                         if (cfg.path == extraction::ProbePath::PixelRTV && cfg.rt_index < 0 && j.contains("slot") && !j["slot"].is_null())
                         {
                             cfg.rt_index = j["slot"].get<int>();
                         }
                         if (cfg.path != extraction::ProbePath::PixelRTV && cfg.srv_slot < 0 && j.contains("slot") && !j["slot"].is_null())
                         {
                             cfg.srv_slot = j["slot"].get<int>();
                         }
                     }
                     catch (const std::exception &e)
                     {
                         send_error(res, 400, std::string("invalid body: ") + e.what());
                         return;
                     }
                     if (!extraction::extraction_manager().configure_probe(cfg))
                     {
                         send_error(res, 400,
                                    "probe config rejected: require non-empty semantic_name "
                                    "(<=128 chars, no collision with static semantic), a known "
                                    "source_group, and a valid slot for the chosen path "
                                    "(rt_index 0..7 for pixel_rtv; srv_slot 0..127 for *_srv).");
                         return;
                     }
                     send_json(res, {{"ok", true}});
                 });

        // DELETE /api/v1/extraction/probe - clear the probe
        svr.Delete("/api/v1/extraction/probe", [](const httplib::Request &, httplib::Response &res)
                   {
        extraction::extraction_manager().clear_probe();
        send_json(res, {{"ok", true}}); });

        // ─────────────────────────────────────────────────────────────────
        // REST-compat alias registry (v0.20)
        //
        // GET    /api/v1/extraction/aliases            — list all aliases
        // POST   /api/v1/extraction/aliases            — add a new alias
        // PUT    /api/v1/extraction/aliases/{name}     — replace an existing alias
        // DELETE /api/v1/extraction/aliases/{name}     — remove an alias
        // POST   /api/v1/extraction/aliases/reload     — re-read from disk
        // POST   /api/v1/extraction/aliases/reset      — clear all aliases
        //
        // After any mutation, the alias second-pass needs an effect-runtime
        // resync to bind newly-aliased uniforms. The user runs the existing
        // /api/v1/jobs/reload-effects job or simply reloads ReShade effects.
        // ─────────────────────────────────────────────────────────────────

        svr.Get("/api/v1/extraction/aliases", [](const httplib::Request &, httplib::Response &res)
                {
        const auto aliases = extraction::rest_alias_registry().all();
        nlohmann::json arr = nlohmann::json::array();
        for (const auto &a : aliases) arr.push_back(extraction::RestAliasRegistry::alias_to_json(a));
        send_json(res, {
            {"count",     aliases.size()},
            {"aliases",   arr},
            {"file_path", extraction::rest_alias_registry().file_path().string()},
        }); });

        svr.Post("/api/v1/extraction/aliases", [](const httplib::Request &req, httplib::Response &res)
                 {
        nlohmann::json body;
        try { body = nlohmann::json::parse(req.body); }
        catch (const std::exception& e) {
            send_error(res, 400, std::string("invalid JSON body: ") + e.what()); return;
        }
        std::string err;
        auto alias = extraction::RestAliasRegistry::alias_from_json(body, err);
        if (!alias) { send_error(res, 400, err); return; }
        if (!extraction::rest_alias_registry().add(*alias)) {
            send_error(res, 409, "alias with that rest_name already exists; use PUT to replace");
            return;
        }
        logging::info("instrumentation: rest alias added: " + alias->rest_name);
        send_json(res, extraction::RestAliasRegistry::alias_to_json(*alias)); });

        svr.Put(R"(/api/v1/extraction/aliases/(.+))", [](const httplib::Request &req, httplib::Response &res)
                {
        const std::string existing_name = req.matches[1];
        nlohmann::json body;
        try { body = nlohmann::json::parse(req.body); }
        catch (const std::exception& e) {
            send_error(res, 400, std::string("invalid JSON body: ") + e.what()); return;
        }
        std::string err;
        auto alias = extraction::RestAliasRegistry::alias_from_json(body, err);
        if (!alias) { send_error(res, 400, err); return; }
        if (!extraction::rest_alias_registry().update(existing_name, *alias)) {
            send_error(res, 404, "no alias with that rest_name; use POST to add");
            return;
        }
        logging::info("instrumentation: rest alias updated: " + existing_name);
        send_json(res, extraction::RestAliasRegistry::alias_to_json(*alias)); });

        svr.Delete(R"(/api/v1/extraction/aliases/(.+))", [](const httplib::Request &req, httplib::Response &res)
                   {
        const std::string name = req.matches[1];
        if (!extraction::rest_alias_registry().remove(name)) {
            send_error(res, 404, "no alias with that rest_name");
            return;
        }
        logging::info("instrumentation: rest alias removed: " + name);
        send_json(res, {{"ok", true}, {"removed", name}}); });

        svr.Post("/api/v1/extraction/aliases/reload", [](const httplib::Request &, httplib::Response &res)
                 {
        extraction::rest_alias_registry().reload_from_disk();
        send_json(res, {{"ok", true}, {"count", extraction::rest_alias_registry().all().size()}}); });

        svr.Post("/api/v1/extraction/aliases/reset", [](const httplib::Request &, httplib::Response &res)
                 {
        extraction::rest_alias_registry().reset_to_empty();
        send_json(res, {{"ok", true}, {"count", 0}}); });

        // ─────────────────────────────────────────────────────────────────
        // v0.21 — shape inspection / teach / candidates
        // ─────────────────────────────────────────────────────────────────

        // GET /api/v1/extraction/aliases/{name}/shape — full fingerprint
        svr.Get(R"(/api/v1/extraction/aliases/(.+)/shape)",
                [](const httplib::Request &req, httplib::Response &res) {
        const std::string name = req.matches[1];
        auto alias = extraction::rest_alias_registry().find(name);
        if (!alias.has_value()) { send_error(res, 404, "no alias with that rest_name"); return; }
        if (!alias->shape.has_data()) {
            send_json(res, {{"rest_name", name}, {"shape_present", false}});
            return;
        }
        send_json(res, {
            {"rest_name", name},
            {"shape_present", true},
            {"shape", extraction::RestAliasRegistry::shape_to_json(alias->shape)},
        }); });

        // DELETE /api/v1/extraction/aliases/{name}/shape — clear, force re-learn
        svr.Delete(R"(/api/v1/extraction/aliases/(.+)/shape)",
                   [](const httplib::Request &req, httplib::Response &res) {
        const std::string name = req.matches[1];
        if (!extraction::rest_alias_registry().clear_shape(name)) {
            send_error(res, 404, "no alias with that rest_name");
            return;
        }
        logging::info("instrumentation: shape cleared for '" + name + "'");
        send_json(res, {{"ok", true}, {"rest_name", name}}); });

        // POST /api/v1/extraction/aliases/{name}/teach — body: {"canonical_name": "..."}
        svr.Post(R"(/api/v1/extraction/aliases/(.+)/teach)",
                 [](const httplib::Request &req, httplib::Response &res) {
        const std::string name = req.matches[1];
        nlohmann::json body;
        try { body = nlohmann::json::parse(req.body); }
        catch (const std::exception& e) {
            send_error(res, 400, std::string("invalid JSON body: ") + e.what()); return;
        }
        if (!body.contains("canonical_name") || !body["canonical_name"].is_string()) {
            send_error(res, 400, "body must contain string 'canonical_name'"); return;
        }
        const std::string canonical = body["canonical_name"].get<std::string>();
        const bool ok = extraction::constant_extraction().teach_alias(name, canonical);
        if (!ok) {
            send_error(res, 409, "could not teach — canonical_name not in catalog, not matrix-shaped, or not enough samples yet (try again in a few seconds)");
            return;
        }
        send_json(res, {
            {"ok", true},
            {"rest_name", name},
            {"canonical_name", canonical},
        }); });

        // GET /api/v1/extraction/aliases/{name}/shape-candidates — ranked
        svr.Get(R"(/api/v1/extraction/aliases/(.+)/shape-candidates)",
                [](const httplib::Request &req, httplib::Response &res) {
        const std::string name = req.matches[1];
        const auto cands = extraction::constant_extraction().shape_candidates_for(name);
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& c : cands) {
            arr.push_back({{"canonical_name", c.canonical_name}, {"score", c.score}});
        }
        send_json(res, {{"rest_name", name}, {"candidates", arr}}); });

        // GET /api/v1/extraction/aliases/shape-candidates — all aliases, top 3 each
        svr.Get("/api/v1/extraction/aliases/shape-candidates",
                [](const httplib::Request &, httplib::Response &res) {
        const auto aliases = extraction::rest_alias_registry().all();
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& a : aliases) {
            const auto cands = extraction::constant_extraction().shape_candidates_for(a.rest_name);
            nlohmann::json top = nlohmann::json::array();
            for (std::size_t i = 0; i < cands.size() && i < 3; ++i) {
                top.push_back({{"canonical_name", cands[i].canonical_name}, {"score", cands[i].score}});
            }
            arr.push_back({
                {"rest_name", a.rest_name},
                {"has_learned_shape", a.shape.has_data()},
                {"shape_samples", a.shape.samples},
                {"learned_from", extraction::learn_source_name(a.shape.learned_from)},
                {"top_candidates", top},
            });
        }
        send_json(res, {{"aliases", arr}}); });

        // GET /api/v1/extraction/probe/candidates - derived from
        // /api/v1/diagnostics/draw-bindings. Filters and ranks (group,
        // mrt_slot, format) tuples for likely-ALBEDO shapes:
        //   * format ∈ {BGRA8 (87), RGBA8 (28), RGBA16F (10)}
        //   * dimensions match swap-chain or 1/2 of swap-chain
        //   * group NOT in {Normals, MotionVectors, UI, UI_2} (already extracted
        //     or known not-albedo)
        //   * slot NOT in the canonical extraction slot for that group
        //     (e.g., DecalNormals slot 0 is already DECALS)
        // Output is sorted by "albedo-likeliness" heuristic - full-res BGRA8
        // in a Before* group ranks highest. Use as a starting menu; if
        // nothing here works we'll need to capture unclassified bindings too.
        svr.Get("/api/v1/extraction/probe/candidates",
                [](const httplib::Request &, httplib::Response &res)
                {
                    const auto d = extraction::extraction_manager().draw_diagnostic();
                    struct Candidate
                    {
                        std::string group_name;
                        uint32_t mrt_slot;
                        uint32_t format;
                        uint32_t width;
                        uint32_t height;
                        std::string rationale;
                        int priority; // higher = try first
                    };
                    std::vector<Candidate> out;
                    // Map of group → MRT slot we already extract.
                    auto already_extracted_slot = [](std::string_view g) -> int
                    {
                        if (g == "Normals")
                            return 0; // NORMALS
                        if (g == "MotionVectors")
                            return -1; // UAV, not RT
                        if (g == "DecalNormals")
                            return 0; // DECALS
                        if (g == "DecalNormalsWaterOnly")
                            return 0; // DECALS_WATER
                        return -2;    // not extracted yet
                    };
                    // Dedup by (group, slot, format) - diagnostic may have multiple
                    // captures of the same shape.
                    std::set<std::tuple<std::string, uint32_t, uint32_t>> seen;
                    for (const auto &e : d.entries)
                    {
                        for (const auto &rt : e.rts)
                        {
                            auto key = std::make_tuple(e.group_name, rt.slot, rt.format);
                            if (!seen.insert(key).second)
                                continue;
                            // Filter: skip the already-extracted slot for this group
                            const int taken_slot = already_extracted_slot(e.group_name);
                            if (static_cast<int>(rt.slot) == taken_slot)
                                continue;
                            // Filter: skip groups whose output we already know.
                            if (e.group_name == "UI" || e.group_name == "UI_2")
                                continue;
                            // Filter: keep RGBA8/BGRA8/RGBA16F formats only (typical albedo).
                            if (rt.format != 28 && rt.format != 87 && rt.format != 10)
                                continue;

                            Candidate c;
                            c.group_name = e.group_name;
                            c.mrt_slot = rt.slot;
                            c.format = rt.format;
                            c.width = rt.width;
                            c.height = rt.height;

                            // Heuristic ranking - "before" passes that have additional
                            // MRTs are the most likely G-buffer-fill candidates.
                            int prio = 0;
                            if (e.group_name == "BeforeEffects")
                                prio += 50;
                            if (e.group_name == "BeforeWaterEnvFogEffects")
                                prio += 30;
                            if (e.group_name == "DecalNormals")
                                prio += 40; // 5-RT MRT seen here
                            if (e.group_name == "DecalNormalsWaterOnly")
                                prio += 35;
                            if (rt.format == 87 || rt.format == 28)
                                prio += 10; // 8-bit RGBA = typical albedo
                            if (rt.width == 3840)
                                prio += 5; // screen res > sub-res
                            c.priority = prio;

                            std::string fmt = (rt.format == 10)   ? "RGBA16F"
                                              : (rt.format == 28) ? "RGBA8"
                                              : (rt.format == 87) ? "BGRA8"
                                                                  : "?";
                            c.rationale = std::format("{} slot {} ({}, {}x{}) - extra MRT of {} pass",
                                                      e.group_name, rt.slot, fmt, rt.width, rt.height,
                                                      e.group_name);
                            out.push_back(std::move(c));
                        }
                    }
                    std::sort(out.begin(), out.end(),
                              [](const auto &a, const auto &b)
                              { return a.priority > b.priority; });

                    nlohmann::json arr = nlohmann::json::array();
                    for (const auto &c : out)
                    {
                        arr.push_back({
                            {"group_name", c.group_name},
                            {"mrt_slot", c.mrt_slot},
                            {"format", c.format},
                            {"width", c.width},
                            {"height", c.height},
                            {"priority", c.priority},
                            {"rationale", c.rationale},
                            // Ready-to-POST body for /api/v1/extraction/probe
                            {"probe_body", {
                                               {"semantic_name", "ALBEDO_PROBE"},
                                               {"source_group", c.group_name},
                                               {"path", "pixel_rtv"},
                                               {"rt_index", c.mrt_slot},
                                           }},
                        });
                    }
                    send_json(res, {
                                       {"candidates", arr},
                                       {"diagnostic_hint", "POST any candidate's probe_body to /api/v1/extraction/probe; switch shader View mode to 'Probe (RGB)' to inspect."},
                                   });
                });

        // ----- Unified Job control surface -----

        // GET /api/v1/jobs
        // Returns the entire registry as an array, ordered by registration time.
        // Each entry exposes id, name, description, status, status_text,
        // actionable, gate_reason, manual_only, last_result. Pipeline stages
        // (hashing, dxbc-parsing, signature-matching) and one-shot ops
        // (persist-dump, re-resolve, fidelity-test, bundle-export, reload-effects)
        // share this surface.
        svr.Get("/api/v1/jobs", [](const httplib::Request &, httplib::Response &res)
                {
        const auto infos = ::shadingway::jobs::jobs().list();
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& i : infos) {
            nlohmann::json entry;
            entry["id"]          = i.id;
            entry["name"]        = i.name;
            entry["description"] = i.description;
            entry["status"]      = ::shadingway::jobs::status_name(i.status);
            entry["status_text"] = i.status_text;
            entry["actionable"]  = i.actionable;
            entry["manual_only"] = i.manual_only;
            entry["last_result"] = i.last_result;
            if (i.progress_pct.has_value()) entry["progress_pct"] = *i.progress_pct;
            if (i.gate_reason.has_value())  entry["gate_reason"]  = *i.gate_reason;
            arr.push_back(std::move(entry));
        }

        // Bonus: include the resolution-controller snapshot at the top level
        // so a single GET gives the full pipeline state.
        const auto rstats = pipeline::resolution_controller().snapshot();
        nlohmann::json resolution;
        resolution["mode"]                     = pipeline::mode_name(rstats.mode);
        resolution["hit_rate_percent"]         = rstats.hit_rate_percent;
        resolution["window_samples"]           = rstats.window_samples;
        resolution["total_hits"]               = rstats.total_hits;
        resolution["total_misses"]             = rstats.total_misses;
        resolution["pending_hashing"]          = rstats.pending_hashing;
        resolution["pending_dxbc"]             = rstats.pending_dxbc;
        resolution["pending_match"]            = rstats.pending_match;
        resolution["signature_evaluated"]      = rstats.signature_evaluated;
        resolution["discoveries_this_session"] = rstats.discoveries_this_session;

        send_json(res, {{"resolution", resolution}, {"jobs", arr}}); });

        // POST /api/v1/jobs/{id}/start
        // Body is ignored. Returns 404 if id unknown, 409 if not actionable
        // (status_text/gate_reason in body explains why), 202 if accepted.
        svr.Post(R"(/api/v1/jobs/([a-zA-Z0-9_-]+)/start)",
                 [](const httplib::Request &req, httplib::Response &res)
                 {
                     const auto id = req.matches[1].str();
                     const auto job = ::shadingway::jobs::jobs().find(id);
                     if (!job)
                     {
                         send_error(res, 404, std::string("unknown job: ") + id);
                         return;
                     }
                     if (job->start())
                     {
                         res.status = 202;
                         send_json(res, {{"ok", true}, {"id", id}});
                     }
                     else
                     {
                         const auto i = job->info();
                         res.status = 409;
                         nlohmann::json doc;
                         doc["ok"] = false;
                         doc["id"] = id;
                         doc["status"] = ::shadingway::jobs::status_name(i.status);
                         doc["actionable"] = i.actionable;
                         doc["status_text"] = i.status_text;
                         if (i.gate_reason.has_value())
                             doc["gate_reason"] = *i.gate_reason;
                         res.set_content(doc.dump(2), kJsonMime);
                     }
                 });

        // POST /api/v1/jobs/{id}/stop
        // Stops a continuous job (stage workers). No-op for one-shot ops.
        svr.Post(R"(/api/v1/jobs/([a-zA-Z0-9_-]+)/stop)",
                 [](const httplib::Request &req, httplib::Response &res)
                 {
                     const auto id = req.matches[1].str();
                     const auto job = ::shadingway::jobs::jobs().find(id);
                     if (!job)
                     {
                         send_error(res, 404, std::string("unknown job: ") + id);
                         return;
                     }
                     job->stop();
                     send_json(res, {{"ok", true}, {"id", id}});
                 });

        // ----- Resolution-controller mode override (forced mode) -----

        // POST /api/v1/resolution/force-mode
        // Body: {"mode": "layer1_only"|"settling"|"discovering"|"settled"|null}
        // null (or empty body) clears the override and returns to auto policy.
        svr.Post("/api/v1/resolution/force-mode",
                 [](const httplib::Request &req, httplib::Response &res)
                 {
                     std::optional<pipeline::ResolutionMode> forced;
                     if (!req.body.empty())
                     {
                         try
                         {
                             auto j = nlohmann::json::parse(req.body);
                             if (j.contains("mode") && !j["mode"].is_null())
                             {
                                 const auto name = j["mode"].get<std::string>();
                                 if (name == "layer1_only")
                                     forced = pipeline::ResolutionMode::Layer1Only;
                                 else if (name == "settling")
                                     forced = pipeline::ResolutionMode::Settling;
                                 else if (name == "discovering")
                                     forced = pipeline::ResolutionMode::Discovering;
                                 else if (name == "settled")
                                     forced = pipeline::ResolutionMode::Settled;
                                 else
                                 {
                                     send_error(res, 400, std::string("unknown mode: ") + name);
                                     return;
                                 }
                             }
                         }
                         catch (const std::exception &e)
                         {
                             send_error(res, 400, std::string("invalid body: ") + e.what());
                             return;
                         }
                     }
                     pipeline::resolution_controller().force_mode(forced);
                     send_json(res, {
                                        {"ok", true},
                                        {"forced", forced.has_value() ? pipeline::mode_name(*forced) : nullptr},
                                    });
                 });

        // POST /api/v1/dump/state
        // Writes a timestamped state dump in the addon directory; returns its path.
        svr.Post("/api/v1/dump/state", [](const httplib::Request &, httplib::Response &res)
                 {
        try {
            const auto filename = std::format("shadingway-dump-{}.json", format_timestamp_for_filename());
            const auto path = std::filesystem::absolute(filename);
            nlohmann::json doc;
            doc["info"]          = build_info_doc();
            doc["frame_stats"]   = build_frame_stats_doc();
            doc["hashes"]        = build_hashes_doc();
            doc["recent_misses"] = build_recent_misses_doc();
            doc["recent_events"] = build_events_doc(0, 1024);
            doc["recent_logs"]   = build_log_doc(256);
            doc["settings"]      = core::settings_to_json(current_settings());
            auto snapshot = get_live_addon_state();
            if (snapshot) {
                doc["addon_state"] = nlohmann::json::parse(snapshot_to_json_string(*snapshot, 0));
            }
            std::ofstream out(path);
            out << doc.dump(2);
            logging::info(std::format("instrumentation: state dumped to {}", path.string()));
            send_json(res, {
                {"ok", true},
                {"path", path.string()},
            });
        } catch (const std::exception& e) {
            send_error(res, 500, std::string("failed to write dump: ") + e.what());
        } });
    }

    InstrumentationServer::~InstrumentationServer()
    {
        if (running())
        {
            stop();
        }
    }

    void InstrumentationServer::run_loop()
    {
        const std::string host = settings_.bind_loopback_only ? "127.0.0.1" : "0.0.0.0";
        if (!settings_.bind_loopback_only)
        {
            logging::warning("instrumentation: bind_loopback_only=false - server is reachable from the LAN. "
                             "This is not recommended; verify your firewall and network trust before continuing.");
        }

        logging::info(std::format("instrumentation: listening on http://{}:{}", host, settings_.port));

        if (!impl_->svr.listen(host.c_str(), settings_.port))
        {
            logging::error(std::format(
                "instrumentation: failed to bind {}:{} (port likely already in use). "
                "Pick another port in shadingway-settings.json -> instrumentation.port",
                host, settings_.port));
        }

        logging::info("instrumentation: listener stopped");
    }

    void InstrumentationServer::on_stop_requested()
    {
        if (impl_)
        {
            impl_->svr.stop();
        }
    }

} // namespace shadingway::core
