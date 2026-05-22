// shadingway/core/boot_sequencer.cpp

#include "pch.h"
#include "boot_sequencer.h"

#include "logging.h"

#include <algorithm>
#include <string>

namespace shadingway::core {

namespace {

inline int64_t now_us() noexcept {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

} // namespace

const char* phase_name(BootPhase p) noexcept {
    switch (p) {
        case BootPhase::AddonLoaded:       return "AddonLoaded";
        case BootPhase::DeviceReady:       return "DeviceReady";
        case BootPhase::RuntimeReady:      return "RuntimeReady";
        case BootPhase::FirstPresent:      return "FirstPresent";
        case BootPhase::ResolutionSettled: return "ResolutionSettled";
        case BootPhase::PipelinesStable:   return "PipelinesStable";
    }
    return "Unknown";
}

void BootSequencer::initialize() noexcept {
    boot_start_ = std::chrono::steady_clock::now();
    phase_.store(static_cast<uint8_t>(BootPhase::AddonLoaded), std::memory_order_release);
    phase_entered_us_.store(now_us(), std::memory_order_release);
    pipelines_seen_total_.store(0, std::memory_order_release);
    presents_total_.store(0, std::memory_order_release);
    quiet_frames_.store(0, std::memory_order_release);
    device_alive_.store(false, std::memory_order_release);
    runtime_alive_.store(false, std::memory_order_release);
    resolution_settled_signaled_.store(false, std::memory_order_release);
    for (auto& a : required_phase_) a.store(0, std::memory_order_release);
    {
        std::lock_guard lock(cold_mutex_);
        for (auto& r : registered_) r = false;
    }
    logging::info("boot_sequencer initialized; phase=AddonLoaded");
}

void BootSequencer::promote_to(BootPhase p) noexcept {
    auto cur = phase_.load(std::memory_order_acquire);
    while (cur < static_cast<uint8_t>(p)) {
        if (phase_.compare_exchange_weak(cur, static_cast<uint8_t>(p),
                                         std::memory_order_acq_rel)) {
            phase_entered_us_.store(now_us(), std::memory_order_release);
            logging::info(std::string("boot_sequencer phase advanced to ") + phase_name(p));
            return;
        }
    }
}

void BootSequencer::note_device_ready() noexcept {
    device_alive_.store(true, std::memory_order_release);
    promote_to(BootPhase::DeviceReady);
}

void BootSequencer::note_runtime_ready() noexcept {
    runtime_alive_.store(true, std::memory_order_release);
    promote_to(BootPhase::RuntimeReady);
}

void BootSequencer::note_first_present() noexcept {
    promote_to(BootPhase::FirstPresent);
}

void BootSequencer::note_resolution_settled() noexcept {
    bool expected = false;
    if (resolution_settled_signaled_.compare_exchange_strong(expected, true,
                                                              std::memory_order_acq_rel)) {
        promote_to(BootPhase::ResolutionSettled);
    }
}

void BootSequencer::note_pipeline_created() noexcept {
    pipelines_seen_total_.fetch_add(1, std::memory_order_relaxed);
    quiet_frames_.store(0, std::memory_order_release);
}

void BootSequencer::on_present_tick() noexcept {
    presents_total_.fetch_add(1, std::memory_order_relaxed);

    if (phase_.load(std::memory_order_acquire) < static_cast<uint8_t>(BootPhase::FirstPresent)) {
        promote_to(BootPhase::FirstPresent);
    }

    if (phase_.load(std::memory_order_acquire) >= static_cast<uint8_t>(BootPhase::ResolutionSettled)) {
        const auto q = quiet_frames_.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (q >= static_cast<uint32_t>(kPipelinesStableQuietFrames)) {
            promote_to(BootPhase::PipelinesStable);
        }
    }
}

void BootSequencer::note_device_destroyed() noexcept {
    device_alive_.store(false, std::memory_order_release);
}

void BootSequencer::note_runtime_destroyed() noexcept {
    runtime_alive_.store(false, std::memory_order_release);
}

BootPhase BootSequencer::current_phase() const noexcept {
    return static_cast<BootPhase>(phase_.load(std::memory_order_acquire));
}

bool BootSequencer::is_at_least(BootPhase p) const noexcept {
    return phase_.load(std::memory_order_acquire) >= static_cast<uint8_t>(p);
}

void BootSequencer::register_required_phase(ModuleId id, BootPhase required) noexcept {
    const auto idx = static_cast<std::size_t>(id);
    if (idx >= kModuleCount) return;
    required_phase_[idx].store(static_cast<uint8_t>(required), std::memory_order_release);
    std::lock_guard lock(cold_mutex_);
    registered_[idx] = true;
}

BootPhase BootSequencer::required_phase(ModuleId id) const noexcept {
    const auto idx = static_cast<std::size_t>(id);
    if (idx >= kModuleCount) return BootPhase::AddonLoaded;
    return static_cast<BootPhase>(required_phase_[idx].load(std::memory_order_relaxed));
}

BootSequencer::Snapshot BootSequencer::snapshot() const {
    Snapshot s;
    s.phase                  = current_phase();
    s.phase_label            = phase_name(s.phase);
    s.pipelines_seen_total   = pipelines_seen_total_.load(std::memory_order_relaxed);
    s.quiet_present_frames   = quiet_frames_.load(std::memory_order_relaxed);
    s.device_alive           = device_alive_.load(std::memory_order_relaxed);
    s.runtime_alive          = runtime_alive_.load(std::memory_order_relaxed);
    s.presents_total         = presents_total_.load(std::memory_order_relaxed);

    const auto entered_us = phase_entered_us_.load(std::memory_order_relaxed);
    const auto cur_us     = now_us();
    s.ms_in_current_phase = (cur_us > entered_us) ? static_cast<uint64_t>((cur_us - entered_us) / 1000) : 0;

    const auto since_boot_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - boot_start_).count();
    s.ms_since_addon_loaded = static_cast<uint64_t>(since_boot_us / 1000);

    {
        std::lock_guard lock(cold_mutex_);
        s.module_requirements.reserve(kModuleCount);
        for (std::size_t i = 0; i < kModuleCount; ++i) {
            if (!registered_[i]) continue;
            const auto req = static_cast<BootPhase>(required_phase_[i].load(std::memory_order_relaxed));
            const bool ready = phase_.load(std::memory_order_relaxed) >= static_cast<uint8_t>(req);
            s.module_requirements.push_back({
                module_id_string(static_cast<ModuleId>(i)), req, ready,
            });
        }
    }
    std::sort(s.module_requirements.begin(), s.module_requirements.end(),
              [](const auto& a, const auto& b) { return a.id < b.id; });
    return s;
}

BootSequencer& boot_sequencer() {
    static BootSequencer s;
    return s;
}

} // namespace shadingway::core
