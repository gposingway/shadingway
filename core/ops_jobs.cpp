// shadingway/core/ops_jobs.cpp

#include "pch.h"
#include "ops_jobs.h"

#include "../ffxiv/signature_registry.h"
#include "../pipeline/event_router.h"
#include "../pipeline/jobs.h"
#include "../pipeline/shader_persister.h"
#include "../pipeline/shader_profile.h"
#include "../training/training_session.h"
#include "logging.h"

#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <string>
#include <thread>

namespace shadingway::core
{

    namespace
    {

        using shadingway::jobs::Job;
        using shadingway::jobs::JobInfo;
        using shadingway::jobs::JobStatus;

        // Base for ops Jobs: runs work on a detached worker thread so the API/UI
        // caller never blocks. Each subclass overrides do_work() to execute its task
        // and set last_result on completion.
        class OpsJob : public Job
        {
        public:
            OpsJob(std::string id, std::string name, std::string description)
                : id_(std::move(id)), name_(std::move(name)), description_(std::move(description)) {}

            JobInfo info() const override
            {
                JobInfo i;
                i.id = id_;
                i.name = name_;
                i.description = description_;
                i.manual_only = true;

                const bool running = running_.load(std::memory_order_acquire);
                if (running)
                {
                    i.status = JobStatus::Running;
                }
                else if (failed_.load(std::memory_order_acquire))
                {
                    i.status = JobStatus::Failed;
                }
                else if (completed_once_.load(std::memory_order_acquire))
                {
                    i.status = JobStatus::Idle; // ready to run again
                }
                else
                {
                    i.status = JobStatus::Idle;
                }
                {
                    std::lock_guard lock(text_mutex_);
                    i.status_text = running ? running_text_ : idle_text_;
                    i.last_result = last_result_;
                }
                const auto gate = gate_reason();
                if (gate.has_value())
                {
                    i.actionable = false;
                    i.gate_reason = *gate;
                }
                else
                {
                    i.actionable = !running;
                }
                return i;
            }

            bool start() override
            {
                if (gate_reason().has_value())
                    return false;
                bool expected = false;
                if (!running_.compare_exchange_strong(expected, true))
                {
                    return false; // already running
                }
                failed_.store(false, std::memory_order_release);
                set_running_text("running...");
                std::thread([this]()
                            {
            try {
                do_work();
            } catch (const std::exception& e) {
                failed_.store(true, std::memory_order_release);
                set_last_result(std::string("exception: ") + e.what());
                ::shadingway::logging::error(
                    std::string("ops_jobs: ") + id_ + " threw: " + e.what());
            } catch (...) {
                failed_.store(true, std::memory_order_release);
                set_last_result("exception: unknown");
            }
            completed_once_.store(true, std::memory_order_release);
            running_.store(false, std::memory_order_release); })
                    .detach();
                return true;
            }

        protected:
            virtual void do_work() = 0;
            virtual std::optional<std::string> gate_reason() const { return std::nullopt; }

            void set_last_result(std::string s)
            {
                std::lock_guard lock(text_mutex_);
                last_result_ = std::move(s);
            }
            void set_running_text(std::string s)
            {
                std::lock_guard lock(text_mutex_);
                running_text_ = std::move(s);
            }
            void set_idle_text(std::string s)
            {
                std::lock_guard lock(text_mutex_);
                idle_text_ = std::move(s);
            }

        private:
            const std::string id_;
            const std::string name_;
            const std::string description_;
            std::atomic<bool> running_{false};
            std::atomic<bool> failed_{false};
            std::atomic<bool> completed_once_{false};

            mutable std::mutex text_mutex_;
            std::string running_text_;
            std::string idle_text_ = "ready";
            std::string last_result_;
        };

        // --- persist-dump ---

        class PersistDumpJob final : public OpsJob
        {
        public:
            PersistDumpJob() : OpsJob("persist-dump", "Dump shaders",
                                      "Persist the entire shader profile table (bytecode + manifest) to "
                                      "<game-folder>/shadingway-shaders/. Content-addressed; existing files "
                                      "are skipped.")
            {
            }

        protected:
            void do_work() override
            {
                set_running_text("dumping...");
                const auto stats = pipeline::shader_persister().dump_all();
                set_last_result(std::format(
                    "wrote {} shaders, skipped {} (existing) + {} (no bytecode) + {} (unhashed); {} KB",
                    stats.shaders_written,
                    stats.shaders_skipped_exists,
                    stats.shaders_skipped_no_bytecode,
                    stats.shaders_skipped_unhashed,
                    stats.bytes_written / 1024));
            }
        };

        // --- re-resolve ---

        class ReResolveJob final : public OpsJob
        {
        public:
            ReResolveJob() : OpsJob("re-resolve", "Re-resolve all shaders",
                                    "Re-run static-table + signature matching against every captured "
                                    "profile. Updates the resolved_group field per profile. Use after "
                                    "editing signatures.")
            {
            }

        protected:
            void do_work() override
            {
                set_running_text("re-resolving...");
                const auto s = pipeline::shader_profiles().re_resolve_all(
                    /*dry_run=*/false, /*bypass_static=*/false);
                set_last_result(std::format(
                    "total={} • by_static={} • by_signature={} • unmatched={} • "
                    "gained={} • lost={} • changed={}",
                    s.total, s.resolved_by_static, s.resolved_by_signature,
                    s.still_unmatched, s.newly_matched, s.newly_unmatched, s.group_changed));
            }
        };

        // --- fidelity-test ---

        class FidelityTestJob final : public OpsJob
        {
        public:
            FidelityTestJob() : OpsJob("fidelity-test", "Test fidelity",
                                       "Dry-run re-resolve that bypasses the static table - answers \"can "
                                       "the signature library reproduce the static table's assignments?\" "
                                       "Does not mutate profiles.")
            {
            }

        protected:
            void do_work() override
            {
                set_running_text("testing fidelity...");
                const auto s = pipeline::shader_profiles().re_resolve_all(
                    /*dry_run=*/true, /*bypass_static=*/true);
                // Fidelity = fraction of by_static (prior) reproduced by signature.
                const std::size_t reference = s.resolved_by_static + s.still_unmatched + s.newly_matched + s.newly_unmatched;
                const double fidelity = reference > 0
                                            ? static_cast<double>(s.resolved_by_signature) / static_cast<double>(reference)
                                            : 0.0;
                set_last_result(std::format(
                    "fidelity={:.4f} • by_signature={} • still_unmatched={} • lost={} • gained={}",
                    fidelity, s.resolved_by_signature, s.still_unmatched,
                    s.newly_unmatched, s.newly_matched));
            }
        };

        // --- bundle-export ---

        class BundleExportJob final : public OpsJob
        {
        public:
            BundleExportJob() : OpsJob("bundle-export", "Export bundle",
                                       "Serialize the current trained signature library + provenance to "
                                       "<game-folder>/shadingway-bundle-<version>-<ts>.json. The export "
                                       "includes per-signature evidence (matching/active counts) from the "
                                       "training session.")
            {
            }

        protected:
            void do_work() override
            {
                set_running_text("exporting bundle...");
                const auto r = training::training_session().export_bundle(std::nullopt);
                if (r.ok)
                {
                    set_last_result(std::string("wrote ") + r.path);
                }
                else
                {
                    set_last_result(std::string("failed: ") + r.error);
                }
            }
        };

        // --- reload-effects ---
        //
        // Special-case: the work is a single non-blocking flag flip. No detached
        // thread needed. We still expose as a Job for the unified surface, but the
        // "running" lifetime is effectively zero.

        class ReloadEffectsJob final : public OpsJob
        {
        public:
            ReloadEffectsJob() : OpsJob("reload-effects", "Reload ReShade effects",
                                        "Schedules ReShade to reload all .fx effects on the next present. "
                                        "Useful after `update_texture_bindings` changes or new shaders being "
                                        "dropped into the effects folder.")
            {
                set_idle_text("ready (requires active runtime)");
            }

        protected:
            std::optional<std::string> gate_reason() const override
            {
                if (!pipeline::event_router::has_active_runtime())
                {
                    return "no active ReShade runtime (game still loading?)";
                }
                return std::nullopt;
            }

            void do_work() override
            {
                pipeline::event_router::request_reload_effects();
                set_last_result("scheduled for next reshade_present");
            }
        };

        std::once_flag g_register_once;

    } // namespace

    void register_ops_jobs()
    {
        std::call_once(g_register_once, []
                       {
        auto& registry = ::shadingway::jobs::jobs();
        registry.register_job(std::make_shared<PersistDumpJob>());
        registry.register_job(std::make_shared<ReResolveJob>());
        registry.register_job(std::make_shared<FidelityTestJob>());
        registry.register_job(std::make_shared<BundleExportJob>());
        registry.register_job(std::make_shared<ReloadEffectsJob>());
        ::shadingway::logging::info("ops_jobs: registered 5 one-shot jobs"); });
    }

} // namespace shadingway::core
