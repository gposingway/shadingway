// shadingway/training/training_session.cpp

#include "pch.h"
#include "training_session.h"

#include "../core/app_info.h"
#include "../core/logging.h"
#include "../ffxiv/group_signatures.h"
#include "../ffxiv/signature_registry.h"
#include "../pipeline/shader_profile.h"

#include <chrono>
#include <ctime>
#include <fstream>
#include <nlohmann/json.hpp>

namespace shadingway::training
{

    namespace
    {

        const auto kStartTime = std::chrono::steady_clock::now();

        std::string iso_utc_now()
        {
            const auto now = std::chrono::system_clock::now();
            const auto t_c = std::chrono::system_clock::to_time_t(now);
            std::tm tm_buf;
            ::gmtime_s(&tm_buf, &t_c);
            char buf[32];
            std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_buf);
            return buf;
        }

        std::string timestamp_for_filename()
        {
            const auto now = std::chrono::system_clock::now();
            const auto t_c = std::chrono::system_clock::to_time_t(now);
            std::tm tm_buf;
            ::localtime_s(&tm_buf, &t_c);
            char buf[32];
            std::strftime(buf, sizeof(buf), "%Y%m%dT%H%M%S", &tm_buf);
            return buf;
        }

        std::string sanitize_for_filename(const std::string &s)
        {
            std::string out;
            out.reserve(s.size());
            for (char c : s)
            {
                if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                    (c >= 'a' && c <= 'z') || c == '.' || c == '-' || c == '_')
                {
                    out.push_back(c);
                }
            }
            return out.empty() ? "unknown" : out;
        }

    } // namespace

    const char *state_name(SessionState s)
    {
        switch (s)
        {
        case SessionState::Idle:
            return "idle";
        case SessionState::Active:
            return "active";
        case SessionState::Complete:
            return "complete";
        }
        return "unknown";
    }

    uint64_t TrainingSession::now_microseconds()
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now() - kStartTime)
            .count();
    }

    void TrainingSession::start_background_refresh()
    {
        if (refresh_thread_.joinable())
            return; // already running
        refresh_stop_.store(false, std::memory_order_release);
        refresh_thread_ = std::thread([this]()
                                      {
        logging::info("training: background refresh started");
        while (!refresh_stop_.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(kRefreshIntervalMs));
            if (refresh_stop_.load(std::memory_order_acquire)) break;

            // Only do the heavy work while Active. Once Complete or Idle the
            // worker idles in the sleep until stopped.
            {
                std::shared_lock<std::shared_mutex> rlock(mutex_);
                if (state_ != SessionState::Active) continue;
            }
            std::unique_lock<std::shared_mutex> wlock(mutex_);
            if (state_ != SessionState::Active) continue;
            refresh_unlocked();
        }
        logging::info("training: background refresh stopped"); });
    }

    void TrainingSession::stop_background_refresh()
    {
        refresh_stop_.store(true, std::memory_order_release);
        if (refresh_thread_.joinable())
        {
            refresh_thread_.join();
        }
    }

    void TrainingSession::start()
    {
        {
            std::unique_lock<std::shared_mutex> lock(mutex_);
            if (state_ == SessionState::Active)
                return;
            state_ = SessionState::Active;
            started_at_us_ = now_microseconds();
            finished_at_us_ = 0;
            per_signature_.clear();
            last_refreshed_us_ = 0;
            logging::info("training: session started");
        }
        // Background refresh thread does the per-frame heavy work off the
        // render thread.
        start_background_refresh();
    }

    void TrainingSession::finish()
    {
        {
            std::unique_lock<std::shared_mutex> lock(mutex_);
            if (state_ != SessionState::Active)
                return;
            refresh_unlocked();
            state_ = SessionState::Complete;
            finished_at_us_ = now_microseconds();
            logging::info("training: session finished by user");
        }
        stop_background_refresh();
    }

    void TrainingSession::reset()
    {
        stop_background_refresh();
        std::unique_lock<std::shared_mutex> lock(mutex_);
        state_ = SessionState::Idle;
        started_at_us_ = 0;
        finished_at_us_ = 0;
        per_signature_.clear();
        last_refreshed_us_ = 0;
        logging::info("training: session reset");
    }

    void TrainingSession::auto_complete_if_done_unlocked()
    {
        if (state_ != SessionState::Active)
            return;
        if (per_signature_.empty())
            return;
        for (const auto &p : per_signature_)
        {
            if (!p.learned)
                return;
        }
        state_ = SessionState::Complete;
        finished_at_us_ = now_microseconds();
        logging::info("training: auto-completed (all signatures learned)");
    }

    void TrainingSession::refresh_unlocked()
    {
        last_refreshed_us_ = now_microseconds();

        // Pull the current signature library and the captured profile table.
        const auto sigs = ffxiv::signature_registry().all();

        // Carry forward existing per-signature state so we preserve the
        // "first learned at" timestamp across refreshes. Build a name-keyed
        // lookup of the prior state.
        std::unordered_map<std::string, PerSignatureProgress> prior;
        for (auto &p : per_signature_)
        {
            prior.emplace(p.signature_name, std::move(p));
        }
        per_signature_.clear();
        per_signature_.reserve(sigs.size());

        // Walk all profiles once and bucket matches by signature.
        auto &table = pipeline::shader_profiles();

        for (const auto &sig : sigs)
        {
            PerSignatureProgress p;
            p.signature_name = sig.name;
            p.group = sig.group;

            // Pull every profile that matches this signature.
            // We page to avoid huge single allocations.
            constexpr std::size_t kPageSize = 4096;
            std::size_t offset = 0;
            bool found_exemplar = false;
            while (true)
            {
                auto page = table.list(std::nullopt, kPageSize, offset);
                if (page.empty())
                    break;
                for (const auto &snap : page)
                {
                    // Lazy mode: signatures cannot evaluate against unparsed
                    // shaders (parsed_dxbc.{inputs,outputs} are empty until the
                    // DxbcParsing stage has processed the profile).
                    if (!snap.dxbc_parsed)
                        continue;
                    const auto attempt = ffxiv::evaluate_signature(snap, sig);
                    if (!attempt.matched)
                        continue;
                    ++p.matching_count;
                    if (snap.bind_count >= 1)
                    {
                        ++p.actively_bound_count;
                        // First active match becomes the exemplar - but if a prior
                        // exemplar exists and is still active in the table, prefer
                        // keeping it (continuity). Exemplar SHA is only meaningful
                        // once Hashing has run.
                        if (!found_exemplar && snap.hashed)
                        {
                            p.exemplar_sha = snap.sha256;
                            p.exemplar_bind_count = snap.bind_count;
                            found_exemplar = true;
                        }
                    }
                }
                if (page.size() < kPageSize)
                    break;
                offset += kPageSize;
            }

            p.learned = (p.actively_bound_count >= 1);

            // Preserve first-learned-at timestamp if we previously knew about it.
            if (auto it = prior.find(sig.name); it != prior.end())
            {
                if (it->second.learned_at_us > 0 && p.learned)
                {
                    p.learned_at_us = it->second.learned_at_us;
                }
            }
            if (p.learned && p.learned_at_us == 0)
            {
                p.learned_at_us = now_microseconds();
            }
            per_signature_.push_back(std::move(p));
        }

        auto_complete_if_done_unlocked();
    }

    Progress TrainingSession::snapshot(bool force_refresh)
    {
        // force_refresh: caller (typically off-render-thread, e.g., HTTP API
        // handler) explicitly wants fresh data and accepts the cost.
        // !force_refresh: return cached snapshot only. Heavy refresh work is
        // exclusively the responsibility of the background refresh thread -
        // we NEVER do it on a caller's thread here, because the overlay's
        // 60fps callback is one of the callers.
        if (force_refresh)
        {
            std::unique_lock<std::shared_mutex> wlock(mutex_);
            refresh_unlocked();
        }
        std::shared_lock<std::shared_mutex> rlock(mutex_);
        Progress out;
        out.state = state_;
        out.n_total = per_signature_.size();
        out.started_at_us = started_at_us_;
        out.finished_at_us = finished_at_us_;
        out.last_refreshed_us = last_refreshed_us_;
        out.per_signature = per_signature_;
        for (const auto &p : per_signature_)
            if (p.learned)
                ++out.n_learned;
        return out;
    }

    TrainingSession::ExportResult TrainingSession::export_bundle(
        const std::optional<std::filesystem::path> &dest)
    {
        ExportResult result;
        // Force a refresh so the exported state matches what's on disk.
        auto progress = snapshot(true);
        const auto sigs = ffxiv::signature_registry().all();

        nlohmann::json doc;
        doc["schema_version"] = 1;
        doc["bundle_type"] = "shadingway-trained-signatures";

        nlohmann::json trained_against;
        const auto target = core::get_target_info();
        trained_against["ffxiv_exe_filename"] = target.exe_filename;
        trained_against["ffxiv_file_version"] = target.file_version;
        trained_against["ffxiv_product_version"] = target.product_version;
        trained_against["shadingway_version"] = "0.16.2.0"; // synced with project version at export time
        trained_against["captured_at_iso"] = iso_utc_now();
        doc["trained_against"] = trained_against;

        nlohmann::json sigs_arr = nlohmann::json::array();
        for (const auto &s : sigs)
        {
            sigs_arr.push_back(ffxiv::SignatureRegistry::signature_to_json(s));
        }
        doc["signatures"] = sigs_arr;

        nlohmann::json validation;
        validation["session_state"] = state_name(progress.state);
        validation["n_learned"] = progress.n_learned;
        validation["n_total"] = progress.n_total;

        nlohmann::json evidence = nlohmann::json::array();
        for (const auto &p : progress.per_signature)
        {
            nlohmann::json entry;
            entry["signature_name"] = p.signature_name;
            entry["group"] = ffxiv::group_name(p.group);
            entry["learned"] = p.learned;
            entry["matching_count"] = p.matching_count;
            entry["actively_bound_count"] = p.actively_bound_count;
            entry["exemplar_bind_count"] = p.exemplar_bind_count;
            if (p.learned)
            {
                entry["exemplar_sha256"] = pipeline::to_hex(p.exemplar_sha);
            }
            evidence.push_back(std::move(entry));
        }
        validation["per_signature"] = evidence;
        doc["validation"] = validation;

        // Resolve destination path. If the caller supplied one, enforce that it
        // stays within the addon's working directory - preventing local processes
        // (or browser-CSRF on the loopback API) from writing JSON to arbitrary
        // locations like startup folders. Containment check is best-effort: if
        // canonicalization fails (path doesn't yet exist), we fall back to
        // comparing absolute paths lexicographically.
        std::filesystem::path path;
        const auto addon_root = std::filesystem::absolute(".").lexically_normal();
        if (dest.has_value())
        {
            path = std::filesystem::absolute(*dest).lexically_normal();
            std::error_code ec;
            const auto root_canon = std::filesystem::weakly_canonical(addon_root, ec);
            const auto dest_canon = std::filesystem::weakly_canonical(path, ec);
            const auto &root_used = ec ? addon_root : root_canon;
            const auto &dest_used = ec ? path : dest_canon;
            const auto root_str = root_used.string();
            const auto dest_str = dest_used.string();
            if (dest_str.size() < root_str.size() ||
                dest_str.compare(0, root_str.size(), root_str) != 0)
            {
                result.ok = false;
                result.error = "bundle export rejected: destination path is outside the addon directory";
                logging::warning("training: bundle export rejected (path outside addon root): " + dest_str);
                return result;
            }
        }
        else
        {
            const auto fv = sanitize_for_filename(target.file_version.empty() ? "unknown" : target.file_version);
            const auto fn = std::string("shadingway-bundle-") + fv + "-" + timestamp_for_filename() + ".json";
            path = std::filesystem::absolute(fn);
        }

        try
        {
            const auto tmp = std::filesystem::path(path).concat(".tmp");
            {
                std::ofstream out(tmp);
                out << doc.dump(2);
            }
            std::filesystem::rename(tmp, path);
            result.ok = true;
            result.path = path.string();
            logging::info("training: bundle exported to " + result.path);
        }
        catch (const std::exception &e)
        {
            result.ok = false;
            result.error = std::string("bundle export failed: ") + e.what();
            logging::error(result.error);
        }
        return result;
    }

    TrainingSession &training_session()
    {
        static TrainingSession s;
        return s;
    }

} // namespace shadingway::training
