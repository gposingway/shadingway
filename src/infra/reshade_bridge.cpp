// shadingway/src/infra/reshade_bridge.cpp

#include "pch.h"

#include "reshade_bridge.h"

#include "../domain/classification_service.h"
#include "../domain/session.h"
#include "../domain/shader.h"
#include "dxbc.h"
#include "dxbc_rdef.h"
#include "logging.h"
#include "sha256.h"
#include "shader_hash.h"
#include "state_repository.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

// NOTE: do NOT `using namespace reshade::api;` here — it shadows
// `shadingway::pipeline::*` with reshade's `pipeline` type, breaking
// calls to `pipeline::parse_dxbc` etc. Use qualified names below.

namespace shadingway::infra {

namespace {

// ─────────────────────────────────────────────────────────────────────
// Worker queue
// ─────────────────────────────────────────────────────────────────────
//
// A single background thread drains a queue of newly-created shaders,
// runs SHA-256 + DXBC parse + classification, then commits the result
// to the state repository. One thread is enough for the throughput
// (~thousands of shaders during boot, then idle).
//
// Per the v0.22 audit's "skip work bad, batch work fine" principle:
// every shader gets queued. The worker rate-limits itself by yielding
// between items so the game thread isn't competing for CPU.

struct AnalysisJob {
    domain::ShaderId       id;
    std::vector<uint8_t>   bytecode;
};

std::mutex                  g_queue_mutex;
std::condition_variable     g_queue_cv;
std::queue<AnalysisJob>     g_queue;
std::atomic<bool>           g_worker_run{false};
std::thread                 g_worker_thread;

void worker_loop() {
    ::shadingway::logging::info("reshade_bridge: background worker started");
    while (g_worker_run.load(std::memory_order_acquire)) {
        AnalysisJob job;
        {
            std::unique_lock<std::mutex> lock(g_queue_mutex);
            g_queue_cv.wait_for(lock, std::chrono::milliseconds(100),
                [] { return !g_queue.empty() || !g_worker_run.load(std::memory_order_acquire); });
            if (!g_worker_run.load(std::memory_order_acquire)) break;
            if (g_queue.empty()) continue;
            job = std::move(g_queue.front());
            g_queue.pop();
        }

        // Parse DXBC (ISGN/OSGN) + RDEF (constant buffer reflection).
        auto parsed = ::shadingway::pipeline::parse_dxbc(job.bytecode.data(), job.bytecode.size());
        auto rdef   = ::shadingway::pipeline::parse_rdef(job.bytecode.data(), job.bytecode.size());

        domain::DxbcFeatures features;
        features.valid         = parsed.valid;
        features.bytecode_size = job.bytecode.size();
        features.inputs        = std::move(parsed.inputs);
        features.outputs       = std::move(parsed.outputs);
        if (rdef.valid) features.rdef = std::move(rdef);

        // Classify.
        const auto classification =
            ::shadingway::domain::classification_service().classify(job.id, features);

        // Commit to repository.
        state_repository().create_or_update_shader(job.id, [&](domain::Shader& s) {
            s.set_features(features);
            s.set_classification(classification);
            // Don't keep the raw bytecode by default — drop unless we
            // need it for re-parse. For now we drop; future training
            // cycles can re-request if needed (the state file persists
            // features, not bytes).
        });

        // Light rate-limit: yield between items so we don't burn through
        // every freshly-captured shader in a single tight loop. ~1ms is
        // enough to keep the render thread breathing room.
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ::shadingway::logging::info("reshade_bridge: background worker stopped");
}

void enqueue(AnalysisJob job) {
    {
        std::lock_guard<std::mutex> lock(g_queue_mutex);
        g_queue.push(std::move(job));
    }
    g_queue_cv.notify_one();
}

// ─────────────────────────────────────────────────────────────────────
// Event handlers
// ─────────────────────────────────────────────────────────────────────

// init_pipeline: capture every D3D11 shader the game creates. We extract
// the bytecode + CRC32 synchronously (cheap), then queue the heavy
// analysis for the background worker.
void on_init_pipeline(reshade::api::device* /*dev*/,
                       reshade::api::pipeline_layout /*layout*/,
                       uint32_t subobject_count,
                       const reshade::api::pipeline_subobject* subobjects,
                       reshade::api::pipeline /*pipeline_handle*/) {
    for (uint32_t i = 0; i < subobject_count; ++i) {
        const auto& sub = subobjects[i];
        const bool is_pixel   = (sub.type == reshade::api::pipeline_subobject_type::pixel_shader);
        const bool is_compute = (sub.type == reshade::api::pipeline_subobject_type::compute_shader);
        if (!is_pixel && !is_compute) continue;

        const auto* sd = static_cast<const reshade::api::shader_desc*>(sub.data);
        if (sd == nullptr || sd->code == nullptr || sd->code_size == 0) continue;

        const auto* bytes = static_cast<const uint8_t*>(sd->code);

        domain::ShaderId id;
        id.crc32      = ::shadingway::pipeline::compute_crc32(bytes, sd->code_size);
        id.is_compute = is_compute;
        id.sha256     = ::shadingway::pipeline::sha256(bytes, sd->code_size);

        AnalysisJob job;
        job.id = id;
        job.bytecode.assign(bytes, bytes + sd->code_size);
        enqueue(std::move(job));

        ::shadingway::infra::state_repository().mutate_session(
            [](domain::Session& s) { s.note_pipeline(); });
    }
}

// reshade_present: per-frame tick. Drives Session.activity transitions
// + counters.
void on_reshade_present(reshade::api::effect_runtime* /*runtime*/) {
    state_repository().mutate_session([](domain::Session& s) {
        s.note_present();
        // Bootstrapping → Discovering on first present.
        if (s.activity() == domain::Activity::Bootstrapping)
            s.promote_to_discovering();
    });
}

// init_device: log + populate target info. The actual target detection
// requires Win32 calls we'll add later when we re-introduce target
// resolution.
void on_init_device(reshade::api::device* /*dev*/) {
    ::shadingway::logging::info("reshade_bridge: device init");
}

void on_destroy_device(reshade::api::device* /*dev*/) {
    ::shadingway::logging::info("reshade_bridge: device destroy");
}

void on_init_runtime(reshade::api::effect_runtime* /*runtime*/) {
    ::shadingway::logging::info("reshade_bridge: effect runtime init");
}

void on_destroy_runtime(reshade::api::effect_runtime* /*runtime*/) {
    ::shadingway::logging::info("reshade_bridge: effect runtime destroy");
}

} // namespace

// ─────────────────────────────────────────────────────────────────────
// Public API
// ─────────────────────────────────────────────────────────────────────

void start_background_workers() {
    if (g_worker_run.exchange(true, std::memory_order_acq_rel)) return;
    g_worker_thread = std::thread(worker_loop);
}

void stop_background_workers() {
    if (!g_worker_run.exchange(false, std::memory_order_acq_rel)) return;
    g_queue_cv.notify_all();
    if (g_worker_thread.joinable()) g_worker_thread.join();
    // Drain any leftover work to release memory.
    std::lock_guard<std::mutex> lock(g_queue_mutex);
    while (!g_queue.empty()) g_queue.pop();
}

void register_reshade_events() {
    reshade::register_event<reshade::addon_event::init_device>(on_init_device);
    reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
    reshade::register_event<reshade::addon_event::init_effect_runtime>(on_init_runtime);
    reshade::register_event<reshade::addon_event::destroy_effect_runtime>(on_destroy_runtime);
    reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
    reshade::register_event<reshade::addon_event::reshade_present>(on_reshade_present);
    start_background_workers();
    ::shadingway::logging::info("reshade_bridge: events registered");
}

void unregister_reshade_events() {
    stop_background_workers();
    reshade::unregister_event<reshade::addon_event::init_device>(on_init_device);
    reshade::unregister_event<reshade::addon_event::destroy_device>(on_destroy_device);
    reshade::unregister_event<reshade::addon_event::init_effect_runtime>(on_init_runtime);
    reshade::unregister_event<reshade::addon_event::destroy_effect_runtime>(on_destroy_runtime);
    reshade::unregister_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
    reshade::unregister_event<reshade::addon_event::reshade_present>(on_reshade_present);
    ::shadingway::logging::info("reshade_bridge: events unregistered");
}

} // namespace shadingway::infra
