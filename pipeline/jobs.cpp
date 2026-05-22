// shadingway/pipeline/jobs.cpp

#include "pch.h"
#include "jobs.h"

namespace shadingway::jobs {

const char* status_name(JobStatus s) {
    switch (s) {
        case JobStatus::Idle:      return "idle";
        case JobStatus::Running:   return "running";
        case JobStatus::Throttled: return "throttled";
        case JobStatus::Disabled:  return "disabled";
        case JobStatus::Completed: return "completed";
        case JobStatus::Failed:    return "failed";
    }
    return "unknown";
}

void JobRegistry::register_job(std::shared_ptr<Job> job) {
    if (!job) return;
    const auto id = job->info().id;
    std::unique_lock lock(mutex_);
    if (by_id_.contains(id)) return; // duplicate, ignore
    by_id_[id] = job;
    registration_order_.push_back(std::move(job));
}

std::vector<JobInfo> JobRegistry::list() const {
    std::shared_lock lock(mutex_);
    std::vector<JobInfo> out;
    out.reserve(registration_order_.size());
    for (const auto& j : registration_order_) {
        out.push_back(j->info());
    }
    return out;
}

std::shared_ptr<Job> JobRegistry::find(const std::string& id) const {
    std::shared_lock lock(mutex_);
    if (auto it = by_id_.find(id); it != by_id_.end()) return it->second;
    return nullptr;
}

bool JobRegistry::start(const std::string& id) {
    if (auto j = find(id)) return j->start();
    return false;
}

bool JobRegistry::stop(const std::string& id) {
    if (auto j = find(id)) { j->stop(); return true; }
    return false;
}

JobRegistry& jobs() {
    static JobRegistry r;
    return r;
}

} // namespace shadingway::jobs
