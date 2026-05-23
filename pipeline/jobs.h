// shadingway/pipeline/jobs.h
//
// Unified Job framework. Every triggerable action in shadingway - be it a
// continuous pipeline stage (Hashing, DXBC parsing, signature matching) or
// a one-shot operation (persist-dump, fidelity-test, bundle-export) - is
// modeled as a Job with the same lifecycle interface.
//
// The same JobRegistry is consulted by:
//   * the in-game overlay (renders each job as a button + status indicator)
//   * the HTTP API (/api/v1/jobs/{id}/start, etc.)
//   * the ResolutionController (policy layer: starts/stops jobs based on mode)
//
// Each job declares whether it is currently `actionable` - gated by data
// preconditions (e.g., "no shaders pending hashing", "no active runtime"
// for reload-effects). Non-actionable jobs render as a disabled button with
// the `gate_reason` shown as tooltip.

#pragma once

#include <atomic>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace shadingway::jobs
{

    enum class JobStatus : uint8_t
    {
        Idle,      // not running, ready to start
        Running,   // actively processing
        Throttled, // running but rate-limited externally (e.g., frame budget exhausted)
        Disabled,  // can't run; gate preconditions not met
        Completed, // last invocation finished cleanly (transient - flips to Idle after first observation)
        Failed,    // last invocation errored (last_result has details)
    };

    const char *status_name(JobStatus s);

    struct JobInfo
    {
        std::string id;          // stable identifier (e.g. "hashing", "persist-dump")
        std::string name;        // human-readable button label
        std::string description; // tooltip / help text
        JobStatus status = JobStatus::Idle;
        std::string status_text;                // free-form ("5/present, 230 pending", "stopped by user", etc.)
        std::optional<float> progress_pct;      // 0..1 if measurable
        bool actionable = true;                 // false → button greyed out
        std::optional<std::string> gate_reason; // shown on hover when !actionable
        bool manual_only = false;               // true → ResolutionController never auto-starts this
        std::string last_result;                // result text from the most recent run
    };

    class Job
    {
    public:
        virtual ~Job() = default;
        virtual JobInfo info() const = 0;

        // Returns true if the start request was accepted. False if not actionable.
        virtual bool start() = 0;

        // Default: no-op. Override for stoppable continuous jobs.
        virtual void stop() {}
    };

    class JobRegistry
    {
    public:
        void register_job(std::shared_ptr<Job> job);

        // Snapshot of all jobs' current state. Ordered by registration order.
        std::vector<JobInfo> list() const;

        // Look up by id. Returns nullptr if not found.
        std::shared_ptr<Job> find(const std::string &id) const;

        // Convenience: start/stop by id. Returns false if id not found or not
        // actionable (for start); always returns true for stop on a known id.
        bool start(const std::string &id);
        bool stop(const std::string &id);

    private:
        mutable std::shared_mutex mutex_;
        std::vector<std::shared_ptr<Job>> registration_order_;
        std::unordered_map<std::string, std::shared_ptr<Job>> by_id_;
    };

    JobRegistry &jobs();

} // namespace shadingway::jobs
