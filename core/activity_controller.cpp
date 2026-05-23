// shadingway/core/activity_controller.cpp

#include "pch.h"
#include "activity_controller.h"

#include "logging.h"

#include <algorithm>

namespace shadingway::core
{

    namespace
    {

        inline int64_t now_us() noexcept
        {
            using namespace std::chrono;
            return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
        }

    } // namespace

    const char *activity_level_name(ActivityLevel l) noexcept
    {
        switch (l)
        {
        case ActivityLevel::Bootstrapping:
            return "Bootstrapping";
        case ActivityLevel::Discovering:
            return "Discovering";
        case ActivityLevel::Settled:
            return "Settled";
        }
        return "Unknown";
    }

    void ActivityController::initialize() noexcept
    {
        init_time_ = std::chrono::steady_clock::now();
        level_entered_us_.store(now_us(), std::memory_order_release);
        level_.store(static_cast<uint8_t>(ActivityLevel::Bootstrapping),
                     std::memory_order_release);
        quiet_pipelines_frames_.store(0, std::memory_order_release);
        quiet_constants_frames_.store(0, std::memory_order_release);
        unknown_hashes_window_start_us_.store(0, std::memory_order_release);
        unknown_hashes_in_window_.store(0, std::memory_order_release);
        presents_total_.store(0, std::memory_order_release);
        presents_at_level_entry_.store(0, std::memory_order_release);
        promotions_to_settled_.store(0, std::memory_order_release);
        demotions_from_settled_.store(0, std::memory_order_release);
        cache_hit_.store(false, std::memory_order_release);
        logging::info("activity_controller initialized; level=Bootstrapping");
    }

    void ActivityController::set_cache_hit(bool hit) noexcept
    {
        cache_hit_.store(hit, std::memory_order_release);
        if (hit)
        {
            logging::info("activity_controller: cache_hit=true → fast-path validation");
        }
    }

    void ActivityController::transition_to_discovering() noexcept
    {
        auto cur = level_.load(std::memory_order_acquire);
        if (cur == static_cast<uint8_t>(ActivityLevel::Bootstrapping))
        {
            if (level_.compare_exchange_strong(
                    cur, static_cast<uint8_t>(ActivityLevel::Discovering),
                    std::memory_order_acq_rel))
            {
                level_entered_us_.store(now_us(), std::memory_order_release);
                presents_at_level_entry_.store(
                    presents_total_.load(std::memory_order_relaxed),
                    std::memory_order_release);
                logging::info("activity_controller: Bootstrapping → Discovering");
            }
        }
    }

    void ActivityController::note_new_pipeline_known() noexcept
    {
        // Reset the unknown-hash window - we just saw something familiar.
        // Not a strong signal on its own, but it means recent activity is
        // "still in distribution" of what we already know.
        if (is_settled())
        {
            unknown_hashes_in_window_.store(0, std::memory_order_relaxed);
        }
        else
        {
            quiet_pipelines_frames_.store(0, std::memory_order_relaxed);
        }
    }

    void ActivityController::note_new_pipeline_unknown() noexcept
    {
        if (is_settled())
        {
            // Auto-demote watchdog. If we see more than the threshold of unknown
            // hashes inside a kUnknownHashWindowSec window, demote back.
            const auto now = static_cast<uint64_t>(now_us());
            auto win_start = unknown_hashes_window_start_us_.load(std::memory_order_acquire);
            if (win_start == 0 ||
                (now - win_start) >
                    static_cast<uint64_t>(kUnknownHashWindowSec) * 1'000'000u)
            {
                unknown_hashes_window_start_us_.store(now, std::memory_order_release);
                unknown_hashes_in_window_.store(1, std::memory_order_release);
                return;
            }
            const auto n = unknown_hashes_in_window_.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (n >= static_cast<uint32_t>(kUnknownHashThreshold))
            {
                demote_from_settled("unknown_hash_threshold");
            }
            return;
        }
        if (is_discovering())
        {
            quiet_pipelines_frames_.store(0, std::memory_order_relaxed);
        }
    }

    void ActivityController::note_constant_promoted() noexcept
    {
        if (is_discovering())
        {
            quiet_constants_frames_.store(0, std::memory_order_relaxed);
        }
    }

    void ActivityController::on_present_tick() noexcept
    {
        presents_total_.fetch_add(1, std::memory_order_relaxed);

        const auto cur = level_.load(std::memory_order_relaxed);
        if (cur == static_cast<uint8_t>(ActivityLevel::Discovering))
        {
            quiet_pipelines_frames_.fetch_add(1, std::memory_order_relaxed);
            quiet_constants_frames_.fetch_add(1, std::memory_order_relaxed);
            const auto qp = quiet_pipelines_frames_.load(std::memory_order_relaxed);
            const auto qc = quiet_constants_frames_.load(std::memory_order_relaxed);
            // Cache-hit fast path: 0.5 s validation window. Cold start: 3 s.
            const bool hot = cache_hit_.load(std::memory_order_relaxed);
            const uint32_t qp_thresh = hot ? kQuietPipelinesFramesHot : kQuietPipelinesFrames;
            const uint32_t qc_thresh = hot ? kQuietConstantsFramesHot : kQuietConstantsFrames;
            if (qp >= qp_thresh && qc >= qc_thresh)
            {
                promote_to_settled();
            }
        }
    }

    void ActivityController::promote_to_settled() noexcept
    {
        auto expected = static_cast<uint8_t>(ActivityLevel::Discovering);
        if (level_.compare_exchange_strong(
                expected, static_cast<uint8_t>(ActivityLevel::Settled),
                std::memory_order_acq_rel))
        {
            level_entered_us_.store(now_us(), std::memory_order_release);
            presents_at_level_entry_.store(
                presents_total_.load(std::memory_order_relaxed),
                std::memory_order_release);
            promotions_to_settled_.fetch_add(1, std::memory_order_relaxed);
            unknown_hashes_in_window_.store(0, std::memory_order_release);
            unknown_hashes_window_start_us_.store(0, std::memory_order_release);
            logging::info(
                "activity_controller: Discovering → Settled (analysis machinery may now shut down)");
            fire_callbacks(/*entering_settled=*/true);
        }
    }

    void ActivityController::demote_from_settled(const char *reason) noexcept
    {
        auto expected = static_cast<uint8_t>(ActivityLevel::Settled);
        if (level_.compare_exchange_strong(
                expected, static_cast<uint8_t>(ActivityLevel::Discovering),
                std::memory_order_acq_rel))
        {
            level_entered_us_.store(now_us(), std::memory_order_release);
            presents_at_level_entry_.store(
                presents_total_.load(std::memory_order_relaxed),
                std::memory_order_release);
            demotions_from_settled_.fetch_add(1, std::memory_order_relaxed);
            quiet_pipelines_frames_.store(0, std::memory_order_release);
            quiet_constants_frames_.store(0, std::memory_order_release);
            logging::warning(
                std::string("activity_controller: Settled → Discovering (reason: ") +
                (reason ? reason : "unknown") + ")");
            fire_callbacks(/*entering_settled=*/false);
        }
    }

    void ActivityController::request_retrain() noexcept
    {
        const auto cur = level_.load(std::memory_order_acquire);
        if (cur == static_cast<uint8_t>(ActivityLevel::Settled))
        {
            demote_from_settled("user_retrain");
        }
        else if (cur == static_cast<uint8_t>(ActivityLevel::Discovering))
        {
            // Already discovering - reset the quiet windows so promotion has to
            // be re-earned. Useful as a "try again" if a user thinks the
            // promotion was premature.
            quiet_pipelines_frames_.store(0, std::memory_order_release);
            quiet_constants_frames_.store(0, std::memory_order_release);
            logging::info("activity_controller: retrain requested (already Discovering - quiet windows reset)");
        }
    }

    void ActivityController::on_enter_settled(std::function<void()> cb)
    {
        if (!cb)
            return;
        std::lock_guard lock(cb_mutex_);
        on_enter_settled_cbs_.push_back(std::move(cb));
    }

    void ActivityController::on_exit_settled(std::function<void()> cb)
    {
        if (!cb)
            return;
        std::lock_guard lock(cb_mutex_);
        on_exit_settled_cbs_.push_back(std::move(cb));
    }

    void ActivityController::fire_callbacks(bool entering_settled) noexcept
    {
        std::vector<std::function<void()>> snapshot;
        {
            std::lock_guard lock(cb_mutex_);
            snapshot = entering_settled ? on_enter_settled_cbs_ : on_exit_settled_cbs_;
        }
        for (auto &cb : snapshot)
        {
            try
            {
                cb();
            }
            catch (const std::exception &ex)
            {
                logging::error(std::string("activity_controller: callback threw: ") + ex.what());
            }
            catch (...)
            {
                // ignored
            }
        }
    }

    ActivityController::Snapshot ActivityController::snapshot() const
    {
        Snapshot s{};
        s.level = level();
        s.level_label = activity_level_name(s.level);
        s.presents_total = presents_total_.load(std::memory_order_relaxed);
        s.presents_at_level_entry = presents_at_level_entry_.load(std::memory_order_relaxed);
        s.quiet_pipelines_frames = quiet_pipelines_frames_.load(std::memory_order_relaxed);
        s.quiet_constants_frames = quiet_constants_frames_.load(std::memory_order_relaxed);
        s.unknown_hashes_in_window = unknown_hashes_in_window_.load(std::memory_order_relaxed);
        s.promotions_to_settled = promotions_to_settled_.load(std::memory_order_relaxed);
        s.demotions_from_settled = demotions_from_settled_.load(std::memory_order_relaxed);

        const auto entered_us = level_entered_us_.load(std::memory_order_relaxed);
        const auto cur_us = now_us();
        s.ms_in_current_level = (cur_us > entered_us)
                                    ? static_cast<uint64_t>((cur_us - entered_us) / 1000)
                                    : 0;
        const auto since_init_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                       std::chrono::steady_clock::now() - init_time_)
                                       .count();
        s.ms_since_init = static_cast<uint64_t>(since_init_us / 1000);
        return s;
    }

    ActivityController &activity_controller()
    {
        static ActivityController a;
        return a;
    }

} // namespace shadingway::core
