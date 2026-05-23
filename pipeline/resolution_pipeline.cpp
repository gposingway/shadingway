// shadingway/pipeline/resolution_pipeline.cpp

#include "pch.h"
#include "resolution_pipeline.h"

#include "../core/logging.h"
#include "../ffxiv/group_signatures.h"
#include "../ffxiv/signature_registry.h"
#include "../extraction/constant_extraction.h"
#include "constant_discovery.h"
#include "dxbc.h"
#include "dxbc_rdef.h"
#include "hash_overrides.h"
#include "sha256.h"
#include "shader_profile.h"

#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <string>
#include <thread>

namespace shadingway::pipeline
{

    const char *mode_name(ResolutionMode m)
    {
        switch (m)
        {
        case ResolutionMode::Layer1Only:
            return "layer1_only";
        case ResolutionMode::Settling:
            return "settling";
        case ResolutionMode::Discovering:
            return "discovering";
        case ResolutionMode::Settled:
            return "settled";
        }
        return "unknown";
    }

    namespace
    {

        // ─────────────────────────────────────────────────────────────────────
        // Stage worker base class
        // ─────────────────────────────────────────────────────────────────────

        class StageJob : public jobs::Job
        {
        public:
            StageJob(std::string id, std::string name, std::string description)
                : id_(std::move(id)), name_(std::move(name)), description_(std::move(description)) {}

            void launch()
            {
                if (worker_.joinable())
                    return;
                stop_requested_.store(false, std::memory_order_release);
                worker_ = std::thread([this]()
                                      { run_loop(); });
            }

            void join()
            {
                stop_requested_.store(true, std::memory_order_release);
                on_stop_signal();
                if (worker_.joinable())
                    worker_.join();
            }

            jobs::JobInfo info() const override
            {
                jobs::JobInfo i;
                i.id = id_;
                i.name = name_;
                i.description = description_;
                i.status = running_.load(std::memory_order_acquire)
                               ? (throttled_.load(std::memory_order_acquire) ? jobs::JobStatus::Throttled : jobs::JobStatus::Running)
                               : jobs::JobStatus::Idle;
                i.status_text = current_status_text();
                i.actionable = is_actionable();
                i.last_result = last_result_snapshot();
                return i;
            }

            bool start() override
            {
                // Stage jobs auto-run as part of the pipeline; manual start triggers
                // the controller to force Discovering mode (via subclass override
                // if desired). Default: no-op + report not-actionable if already
                // running.
                return manual_start();
            }

            void stop() override { manual_stop(); }

        protected:
            virtual void run_loop() = 0;
            virtual std::string current_status_text() const = 0;
            virtual bool is_actionable() const = 0;
            virtual void on_stop_signal() {}
            virtual bool manual_start() { return false; }
            virtual void manual_stop() {}

            bool stop_requested() const { return stop_requested_.load(std::memory_order_acquire); }

            void set_running(bool r) { running_.store(r, std::memory_order_release); }
            void set_throttled(bool t) { throttled_.store(t, std::memory_order_release); }

            void set_last_result(std::string r)
            {
                std::lock_guard lock(result_mutex_);
                last_result_ = std::move(r);
            }
            std::string last_result_snapshot() const
            {
                std::lock_guard lock(result_mutex_);
                return last_result_;
            }

            const std::string id_;
            const std::string name_;
            const std::string description_;
            std::thread worker_;
            std::atomic<bool> stop_requested_{false};
            std::atomic<bool> running_{false};
            std::atomic<bool> throttled_{false};
            mutable std::mutex result_mutex_;
            std::string last_result_;
        };

        // ─────────────────────────────────────────────────────────────────────
        // Hashing - Stage 2 (rate-limited)
        // ─────────────────────────────────────────────────────────────────────

        class HashingStageJob final : public StageJob
        {
        public:
            HashingStageJob(FrameBudget *budget, std::atomic<bool> *gate_enabled)
                : StageJob("hashing", "Compute SHA-256",
                           "Stage 2: SHA-256 of every unanalyzed shader's bytecode. "
                           "Rate-limited to 5 per frame (feathertouch)."),
                  budget_(budget), gate_enabled_(gate_enabled)
            {
            }

            std::string current_status_text() const override
            {
                const auto &s = shader_profiles().stats();
                return std::format("{} pending • {} processed this session",
                                   s.pending_hashing, processed_total_.load(std::memory_order_relaxed));
            }
            bool is_actionable() const override
            {
                return shader_profiles().stats().pending_hashing > 0;
            }

        protected:
            void run_loop() override
            {
                set_running(true);
                while (!stop_requested())
                {
                    if (!gate_enabled_->load(std::memory_order_acquire))
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                        continue;
                    }
                    set_throttled(true);
                    if (!budget_->acquire_for(std::chrono::milliseconds(200)))
                    {
                        continue; // timeout or closed; loop and re-check stop
                    }
                    set_throttled(false);

                    // Got a token - process one shader.
                    auto handles = shader_profiles().handles_needing_hashing(1);
                    if (handles.empty())
                    {
                        // No work: don't waste the token next iteration.
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                        continue;
                    }
                    const auto h = handles[0];
                    const auto bytes = shader_profiles().bytecode_for_handle(h);
                    if (bytes.empty())
                        continue;
                    const auto sha = sha256(bytes.data(), bytes.size());
                    shader_profiles().set_sha256(h, sha);
                    processed_total_.fetch_add(1, std::memory_order_relaxed);
                }
                set_running(false);
            }

            void on_stop_signal() override { budget_->close(); }

        private:
            FrameBudget *budget_;
            std::atomic<bool> *gate_enabled_;
            std::atomic<uint64_t> processed_total_{0};
        };

        // ─────────────────────────────────────────────────────────────────────
        // DXBC parsing - Stage 3 (fast, no budget)
        // ─────────────────────────────────────────────────────────────────────

        class DxbcStageJob final : public StageJob
        {
        public:
            explicit DxbcStageJob(std::atomic<bool> *gate_enabled)
                : StageJob("dxbc-parsing", "Parse DXBC signatures",
                           "Stage 3: extract ISGN/OSGN from each hashed shader. Fast; runs as input becomes available."),
                  gate_enabled_(gate_enabled) {}

            std::string current_status_text() const override
            {
                const auto &s = shader_profiles().stats();
                return std::format("{} pending • {} processed this session",
                                   s.pending_dxbc_parse, processed_total_.load(std::memory_order_relaxed));
            }
            bool is_actionable() const override
            {
                return shader_profiles().stats().pending_dxbc_parse > 0;
            }

        protected:
            void run_loop() override
            {
                set_running(true);
                while (!stop_requested())
                {
                    if (!gate_enabled_->load(std::memory_order_acquire))
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                        continue;
                    }
                    auto handles = shader_profiles().handles_needing_dxbc_parse(16);
                    if (handles.empty())
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                        continue;
                    }
                    for (auto h : handles)
                    {
                        if (stop_requested())
                            break;
                        const auto bytes = shader_profiles().bytecode_for_handle(h);
                        if (bytes.empty())
                            continue;
                        auto parsed = parse_dxbc(bytes.data(), bytes.size());
                        auto rdef = parse_rdef(bytes.data(), bytes.size());
                        shader_profiles().set_parsed_dxbc(h, std::move(parsed), std::move(rdef));
                        processed_total_.fetch_add(1, std::memory_order_relaxed);

                        // v0.22.3: feed Layer-1 (resolved-by-static)
                        // profiles into constant_discovery here, since
                        // the match stage will skip them on
                        // signature_evaluated=true. Non-Layer-1
                        // profiles still get fed by the match stage
                        // after match_best runs. Without this, Layer-1
                        // shaders' RDEF data is never seen by the
                        // constant aggregator and they don't
                        // contribute to constant promotion.
                        if (auto snap = shader_profiles().find_by_handle(h);
                            snap && snap->signature_evaluated && snap->parsed_dxbc.valid) {
                            constant_discovery().note_profile(*snap);
                        }
                    }
                }
                set_running(false);
            }

        private:
            std::atomic<bool> *gate_enabled_;
            std::atomic<uint64_t> processed_total_{0};
        };

        // ─────────────────────────────────────────────────────────────────────
        // Signature matching - Stage 4
        // ─────────────────────────────────────────────────────────────────────

        class MatchingStageJob final : public StageJob
        {
        public:
            MatchingStageJob(std::atomic<bool> *gate_enabled,
                             std::atomic<uint64_t> *discoveries_counter)
                : StageJob("signature-matching", "Run signature matcher",
                           "Stage 4: match parsed shaders against the structural signature registry; assign group on hit."),
                  gate_enabled_(gate_enabled), discoveries_counter_(discoveries_counter) {}

            std::string current_status_text() const override
            {
                const auto &s = shader_profiles().stats();
                return std::format("{} pending • {} processed • {} matches this session",
                                   s.pending_match,
                                   processed_total_.load(std::memory_order_relaxed),
                                   matched_total_.load(std::memory_order_relaxed));
            }
            bool is_actionable() const override
            {
                return shader_profiles().stats().pending_match > 0;
            }

        protected:
            void run_loop() override
            {
                set_running(true);
                while (!stop_requested())
                {
                    if (!gate_enabled_->load(std::memory_order_acquire))
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                        continue;
                    }
                    auto handles = shader_profiles().handles_needing_match(16);
                    if (handles.empty())
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                        continue;
                    }
                    for (auto h : handles)
                    {
                        if (stop_requested())
                            break;
                        auto snap = shader_profiles().for_match(h);
                        if (!snap)
                            continue;
                        processed_total_.fetch_add(1, std::memory_order_relaxed);
                        if (auto m = ffxiv::match_best(*snap))
                        {
                            if (m->group != snap->resolved_group)
                            {
                                shader_profiles().set_resolved_group_for_handle(h, m->group);
                                hash_overrides().set(snap->crc32, m->group, snap->is_compute);
                                matched_total_.fetch_add(1, std::memory_order_relaxed);
                                discoveries_counter_->fetch_add(1, std::memory_order_relaxed);
                                // Update the snapshot's resolved_group so the
                                // subsequent constant_discovery.note_profile() sees
                                // the freshly-assigned group rather than None.
                                snap->resolved_group = m->group;
                            }
                        }
                        // v0.15: feed parsed RDEF into the constant discovery
                        // aggregator. Skipped for profiles without a group (no
                        // useful signal).
                        constant_discovery().note_profile(*snap);
                        shader_profiles().mark_signature_evaluated(h);
                    }
                    // v0.15: After each batch, run a promotion sweep + resync the
                    // extraction subsystem. Sweeps are cheap (walk frequency table,
                    // a few thousand entries max). resync is idempotent. Newly
                    // promoted constants will be bound to runtime uniforms on the
                    // next on_reload_effects call (or on the next runtime init).
                    if (constant_discovery().run_promotion_sweep(0) > 0)
                    {
                        extraction::constant_extraction().resync_tracked_constants();
                    }
                }
                set_running(false);
            }

        private:
            std::atomic<bool> *gate_enabled_;
            std::atomic<uint64_t> *discoveries_counter_;
            std::atomic<uint64_t> processed_total_{0};
            std::atomic<uint64_t> matched_total_{0};
        };

    } // namespace

    // ─────────────────────────────────────────────────────────────────────
    // ResolutionController::Impl
    // ─────────────────────────────────────────────────────────────────────

    struct ResolutionController::Impl
    {
        FrameBudget budget{ResolutionController::kHashingPerFrame};
        std::atomic<bool> stage_enabled{false}; // gates all three stages

        std::atomic<int> mode_value{static_cast<int>(ResolutionMode::Layer1Only)};
        std::optional<ResolutionMode> forced;
        mutable std::mutex forced_mutex;

        std::atomic<int> present_count_since_init{0};
        std::atomic<uint64_t> bind_hits{0};
        std::atomic<uint64_t> bind_misses{0};
        // Rolling-window approximation: reset counters periodically and track
        // last_hit_rate_pct.
        std::atomic<int> last_hit_rate_pct{0};
        std::atomic<int> last_window_resets{0};

        std::atomic<uint64_t> discoveries_this_session{0};

        std::shared_ptr<HashingStageJob> hashing;
        std::shared_ptr<DxbcStageJob> dxbc;
        std::shared_ptr<MatchingStageJob> matching;

        void set_mode(ResolutionMode m)
        {
            mode_value.store(static_cast<int>(m), std::memory_order_release);
        }
        ResolutionMode get_mode() const
        {
            return static_cast<ResolutionMode>(mode_value.load(std::memory_order_acquire));
        }
    };

    void ResolutionController::initialize()
    {
        if (impl_)
            return;
        impl_ = std::make_unique<Impl>();
        impl_->stage_enabled.store(false, std::memory_order_release);

        impl_->hashing = std::make_shared<HashingStageJob>(&impl_->budget, &impl_->stage_enabled);
        impl_->dxbc = std::make_shared<DxbcStageJob>(&impl_->stage_enabled);
        impl_->matching = std::make_shared<MatchingStageJob>(&impl_->stage_enabled,
                                                             &impl_->discoveries_this_session);

        jobs::jobs().register_job(impl_->hashing);
        jobs::jobs().register_job(impl_->dxbc);
        jobs::jobs().register_job(impl_->matching);

        impl_->hashing->launch();
        impl_->dxbc->launch();
        impl_->matching->launch();

        ::shadingway::logging::info("resolution_controller: initialized (Layer1Only mode)");
    }

    void ResolutionController::shutdown()
    {
        if (!impl_)
            return;
        if (impl_->hashing)
            impl_->hashing->join();
        if (impl_->dxbc)
            impl_->dxbc->join();
        if (impl_->matching)
            impl_->matching->join();
        impl_.reset();
    }

    void ResolutionController::note_capture(bool resolved_by_static)
    {
        if (!impl_)
            return;
        if (resolved_by_static)
        {
            impl_->bind_hits.fetch_add(1, std::memory_order_relaxed);
        }
        else
        {
            // Tracked implicitly by table.pending_hashing growing.
        }
        // First capture transitions Layer1Only → Settling.
        if (impl_->get_mode() == ResolutionMode::Layer1Only)
        {
            impl_->set_mode(ResolutionMode::Settling);
        }
    }

    void ResolutionController::on_present()
    {
        if (!impl_)
            return;
        const int presents = impl_->present_count_since_init.fetch_add(1, std::memory_order_acq_rel) + 1;

        // 1) Roll the hit-rate window BEFORE the state-machine check fires, so the
        //    Settling→{Settled, Discovering} decision at present #kSettleFrames
        //    sees a real measurement (not the default 0%).
        if (presents % kSettleFrames == 0)
        {
            const uint64_t h = impl_->bind_hits.exchange(0, std::memory_order_acq_rel);
            const uint64_t mi = impl_->bind_misses.exchange(0, std::memory_order_acq_rel);
            const uint64_t total = h + mi;
            const int rate = total == 0 ? 0 : static_cast<int>((100 * h) / total);
            impl_->last_hit_rate_pct.store(rate, std::memory_order_relaxed);
            impl_->last_window_resets.fetch_add(1, std::memory_order_relaxed);
        }

        // 2) State machine. Decisions are HIT-RATE-based (per spec), not
        //    pending-shader-count based - we only start a Discovery excursion when
        //    the static table is failing us.
        {
            std::lock_guard lock(impl_->forced_mutex);
            if (impl_->forced.has_value())
            {
                impl_->set_mode(*impl_->forced);
            }
            else
            {
                const auto m = impl_->get_mode();
                const int rate = impl_->last_hit_rate_pct.load(std::memory_order_relaxed);

                if (m == ResolutionMode::Settling && presents >= kSettleFrames)
                {
                    // End of settle window - decide based on measured hit rate.
                    // High hit rate ⇒ static table is good, stay Settled (no work).
                    // Low  hit rate ⇒ start featherlight Discovery.
                    if (rate >= kSettledHitRatePct)
                    {
                        impl_->set_mode(ResolutionMode::Settled);
                    }
                    else if (rate < kDiscoverHitRatePct)
                    {
                        impl_->set_mode(ResolutionMode::Discovering);
                    }
                    else
                    {
                        // In-between: stay Settling another window.
                    }
                }
                else if (m == ResolutionMode::Discovering)
                {
                    // Exit Discovering when either:
                    //   (a) hit rate has recovered above the settled threshold, OR
                    //   (b) we've exhausted everything we can analyze (no pending).
                    const auto stats = shader_profiles().stats();
                    const bool nothing_left =
                        stats.pending_hashing == 0 &&
                        stats.pending_dxbc_parse == 0 &&
                        stats.pending_match == 0;
                    if (rate >= kSettledHitRatePct || nothing_left)
                    {
                        impl_->set_mode(ResolutionMode::Settled);
                    }
                }
                else if (m == ResolutionMode::Settled)
                {
                    // Re-enter Discovery only when hit rate drops sharply (e.g.,
                    // an FFXIV patch invalidated the static table). New pipelines
                    // from a new zone don't trigger this - they only matter if
                    // the resulting binds start missing.
                    if (rate > 0 && rate < kDiscoverHitRatePct)
                    {
                        impl_->set_mode(ResolutionMode::Discovering);
                    }
                }
            }
        }

        // 3) Stage gate + budget grant based on current mode.
        const auto m = impl_->get_mode();
        const bool should_enable = (m == ResolutionMode::Discovering);
        impl_->stage_enabled.store(should_enable, std::memory_order_release);

        if (should_enable)
        {
            impl_->budget.open();
            impl_->budget.grant();
        }
        // When not Discovering, the gate_enabled flag (above) makes the stage
        // workers sleep - no need to close the budget every present.
    }

    void ResolutionController::note_bind_resolved()
    {
        if (!impl_)
            return;
        impl_->bind_hits.fetch_add(1, std::memory_order_relaxed);
    }

    void ResolutionController::note_bind_unresolved()
    {
        if (!impl_)
            return;
        impl_->bind_misses.fetch_add(1, std::memory_order_relaxed);
    }

    ResolutionMode ResolutionController::mode() const
    {
        if (!impl_)
            return ResolutionMode::Layer1Only;
        return impl_->get_mode();
    }

    ResolutionStats ResolutionController::snapshot() const
    {
        ResolutionStats s;
        if (!impl_)
            return s;
        s.mode = impl_->get_mode();
        s.hit_rate_percent = impl_->last_hit_rate_pct.load(std::memory_order_relaxed);
        const auto profile_stats = shader_profiles().stats();
        s.pending_hashing = profile_stats.pending_hashing;
        s.pending_dxbc = profile_stats.pending_dxbc_parse;
        s.pending_match = profile_stats.pending_match;
        s.signature_evaluated = profile_stats.signature_evaluated;
        s.window_samples = impl_->last_window_resets.load(std::memory_order_relaxed);
        s.total_hits = impl_->bind_hits.load(std::memory_order_relaxed);
        s.total_misses = impl_->bind_misses.load(std::memory_order_relaxed);
        s.discoveries_this_session = impl_->discoveries_this_session.load(std::memory_order_relaxed);
        return s;
    }

    void ResolutionController::force_mode(std::optional<ResolutionMode> forced)
    {
        if (!impl_)
            return;
        std::lock_guard lock(impl_->forced_mutex);
        impl_->forced = forced;
    }

    std::optional<ResolutionMode> ResolutionController::forced_mode() const
    {
        if (!impl_)
            return std::nullopt;
        std::lock_guard lock(impl_->forced_mutex);
        return impl_->forced;
    }

    std::shared_ptr<jobs::Job> ResolutionController::hashing_job() const { return impl_ ? impl_->hashing : nullptr; }
    std::shared_ptr<jobs::Job> ResolutionController::dxbc_job() const { return impl_ ? impl_->dxbc : nullptr; }
    std::shared_ptr<jobs::Job> ResolutionController::matching_job() const { return impl_ ? impl_->matching : nullptr; }

    ResolutionController &resolution_controller()
    {
        static ResolutionController c;
        return c;
    }

} // namespace shadingway::pipeline
