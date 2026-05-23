// shadingway/src/infra/reshade_bridge.cpp

#include "pch.h"

#include "reshade_bridge.h"

#include "../domain/classification_service.h"
#include "../domain/publishing_service.h"
#include "../domain/session.h"
#include "../domain/shader.h"
#include "dxbc.h"
#include "dxbc_rdef.h"
#include "logging.h"
#include "sha256.h"
#include "shader_hash.h"
#include "state_repository.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <queue>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <vector>

// NOTE: do NOT `using namespace reshade::api;` here — it shadows
// `shadingway::pipeline::*` with reshade's `pipeline` type, breaking
// calls to `pipeline::parse_dxbc` etc. Use qualified names below.

namespace shadingway::infra {

// Master enable flag. Default true so the addon behaves identically
// to v0.30.10 until someone flips it via /api/v1/config.
std::atomic<bool> g_addon_enabled{true};

void set_addon_enabled(bool on) { g_addon_enabled.store(on, std::memory_order_release); }
bool addon_enabled()            { return g_addon_enabled.load(std::memory_order_acquire); }

namespace {

// ─────────────────────────────────────────────────────────────────────
// pipeline_handle → ShaderId lookup
// ─────────────────────────────────────────────────────────────────────
//
// init_pipeline registers it; on_bind_pipeline / on_draw consult it
// to resolve "what shader is currently bound?" → "what's its
// classification?". The map is small (per pipeline) and only
// mutated at pipeline creation, so a single shared_mutex is fine.

std::shared_mutex                                       g_pipeline_id_mutex;
std::unordered_map<uint64_t, domain::ShaderId>          g_pipeline_to_id;

void register_pipeline_id(uint64_t pipeline_handle, const domain::ShaderId& id) {
    std::unique_lock lock(g_pipeline_id_mutex);
    g_pipeline_to_id[pipeline_handle] = id;
}

std::optional<domain::ShaderId> lookup_pipeline_id(uint64_t pipeline_handle) {
    std::shared_lock lock(g_pipeline_id_mutex);
    auto it = g_pipeline_to_id.find(pipeline_handle);
    if (it == g_pipeline_to_id.end()) return std::nullopt;
    return it->second;
}

// Resolve a pipeline_handle through to its classification group. Two
// hash-map lookups (pipeline_handle → ShaderId, ShaderId.sha → Shader).
// Acceptable for per-draw frequency at our shader counts. Returns
// ShaderGroup::None if either lookup misses.
domain::ShaderGroup pipeline_group(uint64_t pipeline_handle) {
    const auto id = lookup_pipeline_id(pipeline_handle);
    if (!id.has_value()) return domain::ShaderGroup::None;
    const auto shader = state_repository().find_shader_by_sha(id->sha256);
    if (!shader.has_value()) return domain::ShaderGroup::None;
    return shader->classification().group;
}

} // namespace

// ─────────────────────────────────────────────────────────────────────
// Per-cmd_list state
// ─────────────────────────────────────────────────────────────────────
//
// ReShade owns the command_list lifetime; we attach via private_data.
// CmdListState carries the running view of "what shader / RTs / SRVs
// are currently bound" — populated by bind_* events, consumed by
// on_draw / on_dispatch.
//
// ReShade's create_private_data / get_private_data / destroy_private_data
// use __uuidof(T) as the slot key, which requires a stable GUID on the
// type. We therefore live outside the anonymous namespace and carry
// __declspec(uuid(...)). The GUID is a random v4 — never reuse outside
// this file.

constexpr std::size_t kMaxRts  = 8;
constexpr std::size_t kMaxUavs = 8;   // DX11 caps compute UAVs at 8 (D3D11_PS_CS_UAV_REGISTER_COUNT)

struct __declspec(uuid("4e6c1f9b-3a2d-4d51-9b6d-2f7c0c6f4a91")) CmdListState {
    uint64_t   active_ps_handle      = 0;
    uint64_t   active_cs_handle      = 0;
    std::array<reshade::api::resource_view, kMaxRts>  render_targets{};
    uint32_t   render_target_count   = 0;
    // Compute-stage UAVs tracked from push_descriptors events. Used
    // by on_dispatch to forward to PublishingService for MOTIONVECTORS
    // and any future compute-path semantics. Persists across the
    // cmd_list lifetime; reset on reset_command_list.
    std::array<reshade::api::resource_view, kMaxUavs> cs_uavs{};
    uint32_t   cs_uav_max_slot       = 0;  // highest slot ever touched +1
};

namespace {

CmdListState* state_for(reshade::api::command_list* cmd_list) {
    return cmd_list->get_private_data<CmdListState>();
}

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
                       reshade::api::pipeline pipeline_handle) {
    if (!g_addon_enabled.load(std::memory_order_acquire)) return;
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

        // Register the pipeline_handle → ShaderId mapping now, so
        // bind_pipeline / draw events can resolve the active shader
        // even before the background worker has finished classifying.
        register_pipeline_id(pipeline_handle.handle, id);

        AnalysisJob job;
        job.id = id;
        job.bytecode.assign(bytes, bytes + sd->code_size);
        enqueue(std::move(job));

        ::shadingway::infra::state_repository().mutate_session(
            [](domain::Session& s) { s.note_pipeline(); });
    }
}

// ── Command-list state lifecycle ──

void on_init_command_list(reshade::api::command_list* cmd_list) {
    cmd_list->create_private_data<CmdListState>();
}

void on_destroy_command_list(reshade::api::command_list* cmd_list) {
    cmd_list->destroy_private_data<CmdListState>();
}

void on_reset_command_list(reshade::api::command_list* cmd_list) {
    auto* state = state_for(cmd_list);
    if (state == nullptr) return;
    *state = CmdListState{};
}

// ── State observation ──

void on_bind_pipeline(reshade::api::command_list* cmd_list,
                      reshade::api::pipeline_stage stages,
                      reshade::api::pipeline pipeline_handle) {
    if (!g_addon_enabled.load(std::memory_order_acquire)) return;
    auto* state = state_for(cmd_list);
    if (state == nullptr) return;
    using reshade::api::pipeline_stage;
    if (static_cast<uint32_t>(stages) & static_cast<uint32_t>(pipeline_stage::pixel_shader)) {
        state->active_ps_handle = pipeline_handle.handle;
    }
    if (static_cast<uint32_t>(stages) & static_cast<uint32_t>(pipeline_stage::compute_shader)) {
        state->active_cs_handle = pipeline_handle.handle;
    }
}

// Compute-stage UAVs land here via push_descriptors. ReShade fans
// out the host's CSSetUnorderedAccessViews / OMSetRenderTargetsAndUAVs
// through the pipeline-layout abstraction; we filter to compute stage
// + UAV descriptor type and stash the bound views by slot. The
// per-cmd_list snapshot is what observe_dispatch consults to figure
// out which UAV carries MotionVectors output.
void on_push_descriptors(reshade::api::command_list* cmd_list,
                          reshade::api::shader_stage stages,
                          reshade::api::pipeline_layout /*layout*/,
                          uint32_t /*layout_param*/,
                          const reshade::api::descriptor_table_update& update) {
    if (!g_addon_enabled.load(std::memory_order_acquire)) return;
    auto* state = state_for(cmd_list);
    if (state == nullptr) return;

    using ST = reshade::api::shader_stage;
    if ((static_cast<uint32_t>(stages) & static_cast<uint32_t>(ST::compute)) == 0) return;

    using DT = reshade::api::descriptor_type;
    if (update.type != DT::unordered_access_view &&
        update.type != DT::texture_unordered_access_view &&
        update.type != DT::buffer_unordered_access_view) return;

    const auto* views = static_cast<const reshade::api::resource_view*>(update.descriptors);
    for (uint32_t i = 0; i < update.count; ++i) {
        const uint32_t slot = update.binding + i;
        if (slot >= kMaxUavs) continue;
        state->cs_uavs[slot] = views[i];
        if (slot + 1 > state->cs_uav_max_slot) state->cs_uav_max_slot = slot + 1;
    }
}

void on_bind_render_targets(reshade::api::command_list* cmd_list,
                             uint32_t count,
                             const reshade::api::resource_view* rtvs,
                             reshade::api::resource_view /*dsv*/) {
    if (!g_addon_enabled.load(std::memory_order_acquire)) return;
    auto* state = state_for(cmd_list);
    if (state == nullptr) return;
    const uint32_t n = std::min<uint32_t>(count, static_cast<uint32_t>(kMaxRts));
    for (uint32_t i = 0; i < n; ++i) state->render_targets[i] = rtvs[i];
    for (uint32_t i = n; i < kMaxRts; ++i) state->render_targets[i] = reshade::api::resource_view{0};
    state->render_target_count = n;
}

// ── Hot path: per-draw / per-dispatch ──

bool on_draw(reshade::api::command_list* cmd_list,
             uint32_t /*vertex_count*/, uint32_t /*instance_count*/,
             uint32_t /*first_vertex*/, uint32_t /*first_instance*/) {
    if (!g_addon_enabled.load(std::memory_order_acquire)) return false;
    auto* state = state_for(cmd_list);
    if (state == nullptr || state->active_ps_handle == 0) return false;

    // Note the bind. Cheap — direct repository call. (At extreme draw
    // counts this becomes the hot path; can be deferred to a per-frame
    // batched update if measured.)
    const auto id = lookup_pipeline_id(state->active_ps_handle);
    if (id.has_value()) {
        const uint64_t frame =
            ::shadingway::infra::state_repository().session().frame_index();
        ::shadingway::infra::state_repository().create_or_update_shader(*id,
            [frame](domain::Shader& s) { s.note_bind(frame); });
    }

    // Classification lookup + publishing observation.
    const auto group = pipeline_group(state->active_ps_handle);
    if (group != domain::ShaderGroup::None) {
        ::shadingway::infra::state_repository().mutate_session(
            [](domain::Session& s) { s.note_draw(); });
        ::shadingway::domain::publishing_service().observe_draw(
            cmd_list, group,
            state->render_targets.data(),
            state->render_target_count);
    }
    return false; // do not suppress the draw
}

bool on_draw_indexed(reshade::api::command_list* cmd_list,
                     uint32_t /*index_count*/, uint32_t /*instance_count*/,
                     uint32_t /*first_index*/, int32_t /*vertex_offset*/,
                     uint32_t /*first_instance*/) {
    return on_draw(cmd_list, 0, 0, 0, 0);
}

bool on_dispatch(reshade::api::command_list* cmd_list,
                  uint32_t /*x*/, uint32_t /*y*/, uint32_t /*z*/) {
    if (!g_addon_enabled.load(std::memory_order_acquire)) return false;
    auto* state = state_for(cmd_list);
    if (state == nullptr || state->active_cs_handle == 0) return false;

    const auto id = lookup_pipeline_id(state->active_cs_handle);
    if (id.has_value()) {
        const uint64_t frame =
            ::shadingway::infra::state_repository().session().frame_index();
        ::shadingway::infra::state_repository().create_or_update_shader(*id,
            [frame](domain::Shader& s) { s.note_bind(frame); });
    }

    const auto group = pipeline_group(state->active_cs_handle);
    if (group != domain::ShaderGroup::None) {
        ::shadingway::infra::state_repository().mutate_session(
            [](domain::Session& s) { s.note_dispatch(); });
        ::shadingway::domain::publishing_service().observe_dispatch(
            cmd_list, group,
            state->cs_uavs.data(),
            state->cs_uav_max_slot);
    } else {
        ::shadingway::infra::state_repository().mutate_session(
            [](domain::Session& s) { s.note_dispatch(); });
    }
    return false;
}

// reshade_present: per-frame tick. Drives Session.activity transitions
// + counters; refreshes the cached backbuffer size for the publishing
// resolution gate.
void on_reshade_present(reshade::api::effect_runtime* /*runtime*/) {
    if (!g_addon_enabled.load(std::memory_order_acquire)) return;
    state_repository().mutate_session([](domain::Session& s) {
        s.note_present();
        // Bootstrapping → Discovering on first present.
        if (s.activity() == domain::Activity::Bootstrapping)
            s.promote_to_discovering();
    });
    ::shadingway::domain::publishing_service().refresh_backbuffer_size();
}

// init_device: log + populate target info. The actual target detection
// requires Win32 calls we'll add later when we re-introduce target
// resolution.
void on_init_device(reshade::api::device* dev) {
    ::shadingway::logging::info("reshade_bridge: device init");
    ::shadingway::domain::publishing_service().on_init_device(dev);
}

void on_destroy_device(reshade::api::device* dev) {
    ::shadingway::domain::publishing_service().on_destroy_device(dev);
    ::shadingway::logging::info("reshade_bridge: device destroy");
}

void on_init_runtime(reshade::api::effect_runtime* runtime) {
    ::shadingway::logging::info("reshade_bridge: effect runtime init");
    ::shadingway::domain::publishing_service().on_init_runtime(runtime);
}

void on_destroy_runtime(reshade::api::effect_runtime* runtime) {
    ::shadingway::domain::publishing_service().on_destroy_runtime(runtime);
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

    // Per-command-list state machine
    reshade::register_event<reshade::addon_event::init_command_list>(on_init_command_list);
    reshade::register_event<reshade::addon_event::destroy_command_list>(on_destroy_command_list);
    reshade::register_event<reshade::addon_event::reset_command_list>(on_reset_command_list);
    reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
    reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_render_targets);
    reshade::register_event<reshade::addon_event::push_descriptors>(on_push_descriptors);

    // Hot path: per-draw / per-dispatch
    reshade::register_event<reshade::addon_event::draw>(on_draw);
    reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
    reshade::register_event<reshade::addon_event::dispatch>(on_dispatch);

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

    reshade::unregister_event<reshade::addon_event::init_command_list>(on_init_command_list);
    reshade::unregister_event<reshade::addon_event::destroy_command_list>(on_destroy_command_list);
    reshade::unregister_event<reshade::addon_event::reset_command_list>(on_reset_command_list);
    reshade::unregister_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
    reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_render_targets);
    reshade::unregister_event<reshade::addon_event::push_descriptors>(on_push_descriptors);

    reshade::unregister_event<reshade::addon_event::draw>(on_draw);
    reshade::unregister_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
    reshade::unregister_event<reshade::addon_event::dispatch>(on_dispatch);

    ::shadingway::logging::info("reshade_bridge: events unregistered");
}

} // namespace shadingway::infra
