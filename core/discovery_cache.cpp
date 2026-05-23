// shadingway/core/discovery_cache.cpp

#include "pch.h"
#include "discovery_cache.h"

#include "../extraction/layout_discoverer.h"
#include "../ffxiv/known_hashes.h"
#include "../pipeline/constant_discovery.h"
#include "../pipeline/hash_overrides.h"
#include "../pipeline/shader_profile.h"
#include "logging.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>

namespace shadingway::core
{

    namespace
    {

        constexpr const char *kCacheFilename = "shadingway-cache.json";

        std::filesystem::path cache_path()
        {
            return std::filesystem::absolute(kCacheFilename);
        }

        int64_t now_micros() noexcept
        {
            using namespace std::chrono;
            return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
        }

        // Map "Normals" → ffxiv::GroupId::Normals etc.
        ffxiv::GroupId group_id_from_name(std::string_view name)
        {
            for (int g = 0; g < static_cast<int>(ffxiv::GroupId::Count); ++g)
            {
                const auto gid = static_cast<ffxiv::GroupId>(g);
                if (name == ffxiv::group_name(gid))
                    return gid;
            }
            return ffxiv::GroupId::None;
        }

        std::string base_type_to_string(pipeline::CbVarBase b)
        {
            switch (b)
            {
            case pipeline::CbVarBase::Float:
                return "float";
            case pipeline::CbVarBase::Int:
                return "int";
            case pipeline::CbVarBase::UInt:
                return "uint";
            case pipeline::CbVarBase::Double:
                return "double";
            case pipeline::CbVarBase::Bool:
                return "bool";
            default:
                return "unknown";
            }
        }

        pipeline::CbVarBase base_type_from_string(std::string_view s)
        {
            if (s == "float")
                return pipeline::CbVarBase::Float;
            if (s == "int")
                return pipeline::CbVarBase::Int;
            if (s == "uint")
                return pipeline::CbVarBase::UInt;
            if (s == "double")
                return pipeline::CbVarBase::Double;
            if (s == "bool")
                return pipeline::CbVarBase::Bool;
            return pipeline::CbVarBase::Unknown;
        }

        // Module state - last-known status surfaced via the overlay / API.
        std::mutex g_status_mutex;
        CacheStatus g_status;

    } // namespace

    bool load_discovery_cache(DiscoveryCache &out)
    {
        const auto path = cache_path();
        std::ifstream in(path);
        if (!in.is_open())
            return false;

        nlohmann::json j;
        try
        {
            in >> j;
        }
        catch (const std::exception &e)
        {
            logging::warning(std::string("discovery_cache: failed to parse ") +
                             path.string() + ": " + e.what());
            return false;
        }

        if (!j.is_object())
            return false;
        out.schema_version = j.value("schema_version", 1);
        // v0.16.18: bumped schema to 2 because the kSemanticTable rt_index
        // for DECALS and DECALS_WATER changed (both → 0). Cached layouts
        // from schema 1 may carry stale slot values that would defeat the
        // re-discovery on this version. We keep loading hashes + constants
        // from older schemas (those are exe-version-keyed and still valid),
        // but treat the discovered_layouts array as empty for schema < 2.
        constexpr int kCurrentLayoutSchema = 2;
        const bool layouts_compatible = out.schema_version >= kCurrentLayoutSchema;
        out.exe_version = j.value("exe_version", std::string{});
        out.exe_path = j.value("exe_path", std::string{});
        out.saved_at_micros = j.value("saved_at_micros", int64_t{0});
        out.session_count = j.value("session_count", uint64_t{0});

        auto load_hash_map = [](const nlohmann::json &src,
                                std::vector<std::pair<uint32_t, std::string>> &dst)
        {
            if (!src.is_object())
                return;
            for (auto it = src.begin(); it != src.end(); ++it)
            {
                try
                {
                    const uint64_t parsed = std::stoull(it.key());
                    if (!it.value().is_string())
                        continue;
                    dst.emplace_back(static_cast<uint32_t>(parsed), it.value().get<std::string>());
                }
                catch (...)
                {
                    // skip malformed key
                }
            }
        };
        if (j.contains("discovered_pixel"))
            load_hash_map(j["discovered_pixel"], out.discovered_pixel);
        if (j.contains("discovered_compute"))
            load_hash_map(j["discovered_compute"], out.discovered_compute);

        if (j.contains("promoted_constants") && j["promoted_constants"].is_array())
        {
            for (const auto &c : j["promoted_constants"])
            {
                if (!c.is_object())
                    continue;
                CachedConstant cc;
                cc.canonical_name = c.value("canonical_name", std::string{});
                cc.cb_slot = c.value("cb_slot", uint32_t{0});
                cc.offset_bytes = c.value("offset_bytes", uint32_t{0});
                cc.size_bytes = c.value("size_bytes", uint32_t{0});
                cc.rows = static_cast<uint16_t>(c.value("rows", 1u));
                cc.columns = static_cast<uint16_t>(c.value("columns", 1u));
                cc.base_type = c.value("base_type", std::string{"float"});
                if (cc.canonical_name.empty())
                    continue;
                out.promoted_constants.push_back(std::move(cc));
            }
        }
        if (layouts_compatible && j.contains("discovered_layouts") && j["discovered_layouts"].is_array())
        {
            for (const auto &l : j["discovered_layouts"])
            {
                if (!l.is_object())
                    continue;
                CachedLayout cl;
                cl.group_name = l.value("group_name", std::string{});
                cl.kind = l.value("kind", std::string{});
                cl.stage = l.value("stage", -1);
                cl.root_param = l.value("root_param", -1);
                cl.slot = l.value("slot", -1);
                cl.format = l.value("format", uint32_t{0});
                if (cl.group_name.empty() || cl.root_param < 0 || cl.slot < 0)
                    continue;
                out.discovered_layouts.push_back(std::move(cl));
            }
        }
        return true;
    }

    bool save_discovery_cache(const DiscoveryCache &cache)
    {
        nlohmann::json j;
        j["schema_version"] = cache.schema_version;
        j["exe_version"] = cache.exe_version;
        j["exe_path"] = cache.exe_path;
        j["saved_at_micros"] = cache.saved_at_micros;
        j["session_count"] = cache.session_count;

        nlohmann::json px = nlohmann::json::object();
        for (const auto &[h, g] : cache.discovered_pixel)
            px[std::to_string(h)] = g;
        nlohmann::json cm = nlohmann::json::object();
        for (const auto &[h, g] : cache.discovered_compute)
            cm[std::to_string(h)] = g;
        j["discovered_pixel"] = std::move(px);
        j["discovered_compute"] = std::move(cm);

        nlohmann::json pc = nlohmann::json::array();
        for (const auto &c : cache.promoted_constants)
        {
            pc.push_back({
                {"canonical_name", c.canonical_name},
                {"cb_slot", c.cb_slot},
                {"offset_bytes", c.offset_bytes},
                {"size_bytes", c.size_bytes},
                {"rows", c.rows},
                {"columns", c.columns},
                {"base_type", c.base_type},
            });
        }
        j["promoted_constants"] = std::move(pc);

        nlohmann::json layouts = nlohmann::json::array();
        for (const auto &l : cache.discovered_layouts)
        {
            layouts.push_back({
                {"group_name", l.group_name},
                {"kind", l.kind},
                {"stage", l.stage},
                {"root_param", l.root_param},
                {"slot", l.slot},
                {"format", l.format},
            });
        }
        j["discovered_layouts"] = std::move(layouts);

        const auto path = cache_path();
        // Write to .tmp first; rename for atomic replace.
        const auto tmp = path.string() + ".tmp";
        {
            std::ofstream out(tmp, std::ios::trunc);
            if (!out.is_open())
            {
                logging::warning("discovery_cache: failed to open temp file for write");
                return false;
            }
            try
            {
                out << j.dump(2);
            }
            catch (const std::exception &e)
            {
                logging::warning(std::string("discovery_cache: serialize failed: ") + e.what());
                return false;
            }
        }
        std::error_code ec;
        std::filesystem::rename(tmp, path, ec);
        if (ec)
        {
            // Fallback to copy + remove if rename failed (e.g., cross-device).
            std::filesystem::copy_file(tmp, path,
                                       std::filesystem::copy_options::overwrite_existing, ec);
            std::filesystem::remove(tmp, ec);
            if (ec)
            {
                logging::warning(std::string("discovery_cache: write rename/copy failed: ") + ec.message());
                return false;
            }
        }
        logging::info(std::string("discovery_cache: saved to ") + path.string());
        return true;
    }

    bool apply_discovery_cache_if_matching(const std::string &live_exe_version)
    {
        DiscoveryCache c;
        const bool loaded = load_discovery_cache(c);

        {
            std::lock_guard lock(g_status_mutex);
            g_status.present_on_disk = loaded;
            g_status.disk_exe_version = c.exe_version;
            g_status.disk_saved_at_micros = c.saved_at_micros;
            g_status.disk_session_count = c.session_count;
            g_status.hit_at_startup = false;
            g_status.replayed_pixel = 0;
            g_status.replayed_compute = 0;
            g_status.replayed_constants = 0;
        }

        if (!loaded)
        {
            logging::info("discovery_cache: no cache file present; cold-start discovery");
            return false;
        }
        if (c.exe_version != live_exe_version)
        {
            logging::info(std::string("discovery_cache: exe version mismatch (cache='") +
                          c.exe_version + "', live='" + live_exe_version + "'); ignoring cache");
            return false;
        }

        // Replay hash overrides.
        auto &ho = pipeline::hash_overrides();
        std::size_t px_applied = 0;
        for (const auto &[h, name] : c.discovered_pixel)
        {
            const auto gid = group_id_from_name(name);
            if (gid == ffxiv::GroupId::None)
                continue;
            ho.set(h, gid, /*is_compute=*/false);
            ++px_applied;
        }
        std::size_t cm_applied = 0;
        for (const auto &[h, name] : c.discovered_compute)
        {
            const auto gid = group_id_from_name(name);
            if (gid == ffxiv::GroupId::None)
                continue;
            ho.set(h, gid, /*is_compute=*/true);
            ++cm_applied;
        }

        // Force-promote constants.
        auto &cd = pipeline::constant_discovery();
        std::size_t ct_applied = 0;
        for (const auto &cc : c.promoted_constants)
        {
            pipeline::ConstantTuple t;
            t.cb_slot = cc.cb_slot;
            t.offset_bytes = cc.offset_bytes;
            t.size_bytes = cc.size_bytes;
            t.rows = cc.rows;
            t.columns = cc.columns;
            t.base_type = base_type_from_string(cc.base_type);
            if (cd.force_promote(t, cc.canonical_name))
                ++ct_applied;
        }

        // v0.16.12: seed promoted layouts from cache.
        auto &ld = extraction::layout_discoverer();
        std::size_t lt_applied = 0;
        for (const auto &cl : c.discovered_layouts)
        {
            const auto gid = group_id_from_name(cl.group_name);
            if (gid == ffxiv::GroupId::None)
                continue;
            extraction::DiscoveredLayout dl;
            dl.group = gid;
            dl.kind = extraction::layout_kind_from_string(cl.kind);
            dl.stage = cl.stage;
            dl.root_param = cl.root_param;
            dl.slot = cl.slot;
            dl.format = cl.format;
            dl.promoted = true;
            ld.seed_promoted(dl);
            ++lt_applied;
        }

        logging::info(std::format(
            "discovery_cache: HIT - applied {} pixel hashes, {} compute hashes, {} constants, {} layouts",
            px_applied, cm_applied, ct_applied, lt_applied));

        {
            std::lock_guard lock(g_status_mutex);
            g_status.hit_at_startup = true;
            g_status.replayed_pixel = px_applied;
            g_status.replayed_compute = cm_applied;
            g_status.replayed_constants = ct_applied;
            g_status.replayed_layouts = lt_applied;
        }
        return true;
    }

    bool save_current_state_to_cache(const std::string &live_exe_version,
                                     const std::string &live_exe_path)
    {
        // Gather: all profiles whose resolved_group != None.
        DiscoveryCache c;
        c.schema_version = 2; // v0.16.18 - DECALS/DECALS_WATER rt_index correction
        c.exe_version = live_exe_version;
        c.exe_path = live_exe_path;
        c.saved_at_micros = now_micros();
        {
            std::lock_guard lock(g_status_mutex);
            c.session_count = g_status.disk_session_count + 1;
        }

        // Enumerate shader profiles. The list() API takes a group filter; we
        // iterate every concrete group and harvest their profiles.
        for (int g = 1; g < static_cast<int>(ffxiv::GroupId::Count); ++g)
        {
            const auto gid = static_cast<ffxiv::GroupId>(g);
            const char *gname = ffxiv::group_name(gid);
            if (!gname || gname[0] == '\0')
                continue;
            const auto profiles = pipeline::shader_profiles().list(
                std::optional<ffxiv::GroupId>{gid}, /*limit=*/100000, /*offset=*/0);
            for (const auto &p : profiles)
            {
                if (p.resolved_group != gid)
                    continue;
                // Skip hashes that are already in the STATIC table - no need to
                // persist them; they're baked into the binary.
                const auto static_match = p.is_compute
                                              ? ffxiv::resolve_compute_hash(p.crc32)
                                              : ffxiv::resolve_pixel_hash(p.crc32);
                if (static_match == gid)
                    continue;
                if (p.is_compute)
                    c.discovered_compute.emplace_back(p.crc32, gname);
                else
                    c.discovered_pixel.emplace_back(p.crc32, gname);
            }
        }

        // Promoted constants.
        const auto promoted = pipeline::constant_discovery().list_promoted();
        for (const auto &dc : promoted)
        {
            CachedConstant cc;
            cc.canonical_name = dc.canonical_name;
            cc.cb_slot = dc.tuple.cb_slot;
            cc.offset_bytes = dc.tuple.offset_bytes;
            cc.size_bytes = dc.tuple.size_bytes;
            cc.rows = dc.tuple.rows;
            cc.columns = dc.tuple.columns;
            cc.base_type = base_type_to_string(dc.tuple.base_type);
            c.promoted_constants.push_back(std::move(cc));
        }

        // v0.16.12: discovered layouts.
        const auto ld_snap = extraction::layout_discoverer().snapshot();
        for (const auto &dl : ld_snap.entries)
        {
            if (!dl.promoted)
                continue;
            CachedLayout cl;
            cl.group_name = ffxiv::group_name(dl.group);
            cl.kind = extraction::layout_kind_name(dl.kind);
            cl.stage = dl.stage;
            cl.root_param = dl.root_param;
            cl.slot = dl.slot;
            cl.format = dl.format;
            c.discovered_layouts.push_back(std::move(cl));
        }

        const bool ok = save_discovery_cache(c);
        if (ok)
        {
            std::lock_guard lock(g_status_mutex);
            g_status.last_save_micros = c.saved_at_micros;
            g_status.disk_saved_at_micros = c.saved_at_micros;
            g_status.disk_exe_version = c.exe_version;
            g_status.disk_session_count = c.session_count;
            g_status.present_on_disk = true;
            g_status.saved_pixel = c.discovered_pixel.size();
            g_status.saved_compute = c.discovered_compute.size();
            g_status.saved_constants = c.promoted_constants.size();
            g_status.saved_layouts = c.discovered_layouts.size();
        }
        return ok;
    }

    bool cache_was_hit_at_startup()
    {
        std::lock_guard lock(g_status_mutex);
        return g_status.hit_at_startup;
    }

    CacheStatus discovery_cache_status()
    {
        std::lock_guard lock(g_status_mutex);
        return g_status;
    }

} // namespace shadingway::core
