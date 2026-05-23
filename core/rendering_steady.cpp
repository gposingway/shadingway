// shadingway/core/rendering_steady.cpp

#include "pch.h"
#include "rendering_steady.h"

#include "logging.h"

#include <format>

namespace shadingway::core
{

    void RenderingSteady::initialize() noexcept
    {
        steady_.store(false, std::memory_order_release);
        consecutive_frames_.store(0, std::memory_order_release);
        pause_count_total_.store(0, std::memory_order_release);
        last_pause_frame_.store(0, std::memory_order_release);
        frame_index_.store(0, std::memory_order_release);
        pipelines_in_window_.store(0, std::memory_order_release);
        surge_window_start_frame_.store(0, std::memory_order_release);
        std::lock_guard lock(cold_mutex_);
        last_present_time_ = {};
        last_pause_reason_.clear();
        last_frame_delta_ms_ = 0.0;
        logging::info("rendering_steady initialized; steady=false until first heartbeat");
    }

    void RenderingSteady::note_pause(const char *reason) noexcept
    {
        const bool was_steady = steady_.exchange(false, std::memory_order_acq_rel);
        consecutive_frames_.store(0, std::memory_order_release);
        pause_count_total_.fetch_add(1, std::memory_order_relaxed);
        last_pause_frame_.store(frame_index_.load(std::memory_order_relaxed),
                                std::memory_order_release);
        {
            std::lock_guard lock(cold_mutex_);
            last_pause_reason_ = reason ? reason : "?";
        }
        if (was_steady)
        {
            logging::warning(std::string("rendering_steady: FALSE (") +
                             (reason ? reason : "?") + ")");
        }
    }

    void RenderingSteady::on_present_tick() noexcept
    {
        const auto cur_frame = frame_index_.fetch_add(1, std::memory_order_relaxed) + 1;
        const auto now = std::chrono::steady_clock::now();

        // Compute frame delta. First call has no prior timestamp - establishes
        // the baseline and exits without advancing recovery.
        double delta_ms = 0.0;
        bool first = false;
        {
            std::lock_guard lock(cold_mutex_);
            if (last_present_time_.time_since_epoch().count() == 0)
            {
                first = true;
            }
            else
            {
                delta_ms = std::chrono::duration<double, std::milli>(
                               now - last_present_time_)
                               .count();
                last_frame_delta_ms_ = delta_ms;
            }
            last_present_time_ = now;
        }
        if (first)
            return;

        if (delta_ms > kPauseThresholdMs)
        {
            note_pause("long_frame_delta");
            return;
        }

        // Pipeline-surge detector. Roll the window every kPipelineSurgeWindowPresents
        // presents and only count surges within a window.
        const auto win_start = surge_window_start_frame_.load(std::memory_order_relaxed);
        if (cur_frame - win_start >= kPipelineSurgeWindowPresents)
        {
            surge_window_start_frame_.store(cur_frame, std::memory_order_relaxed);
            pipelines_in_window_.store(0, std::memory_order_relaxed);
        }
        else
        {
            const auto surge = pipelines_in_window_.load(std::memory_order_relaxed);
            if (surge > kPipelineSurgeThreshold)
            {
                note_pause("pipeline_surge");
                // Reset the surge window so we don't keep firing pause every
                // frame within the same surge.
                surge_window_start_frame_.store(cur_frame, std::memory_order_relaxed);
                pipelines_in_window_.store(0, std::memory_order_relaxed);
                return;
            }
        }

        // Normal-tempo frame. Advance the recovery counter; promote to steady
        // once we've accumulated the required consecutive normal frames.
        const auto cf = consecutive_frames_.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (cf >= static_cast<uint64_t>(kRecoveryFramesRequired))
        {
            bool expected = false;
            if (steady_.compare_exchange_strong(expected, true,
                                                std::memory_order_acq_rel))
            {
                logging::info(std::format(
                    "rendering_steady: TRUE (after {} consecutive normal frames; "
                    "pauses_total={})",
                    cf, pause_count_total_.load(std::memory_order_relaxed)));
            }
        }
    }

    void RenderingSteady::note_runtime_recreated() noexcept
    {
        note_pause("runtime_recreated");
    }

    void RenderingSteady::note_device_recreated() noexcept
    {
        note_pause("device_recreated");
    }

    void RenderingSteady::note_pipeline_created() noexcept
    {
        pipelines_in_window_.fetch_add(1, std::memory_order_relaxed);
    }

    RenderingSteady::Snapshot RenderingSteady::snapshot() const
    {
        Snapshot s{};
        s.steady = steady_.load(std::memory_order_relaxed);
        s.consecutive_steady_frames = consecutive_frames_.load(std::memory_order_relaxed);
        s.pause_count_total = pause_count_total_.load(std::memory_order_relaxed);
        s.last_pause_frame = last_pause_frame_.load(std::memory_order_relaxed);
        s.pipelines_in_surge_window = pipelines_in_window_.load(std::memory_order_relaxed);
        s.surge_window_start_frame = surge_window_start_frame_.load(std::memory_order_relaxed);
        s.frame_index = frame_index_.load(std::memory_order_relaxed);
        std::lock_guard lock(cold_mutex_);
        s.last_pause_reason = last_pause_reason_;
        s.last_frame_delta_ms = last_frame_delta_ms_;
        return s;
    }

    RenderingSteady &rendering_steady()
    {
        static RenderingSteady r;
        return r;
    }

} // namespace shadingway::core
