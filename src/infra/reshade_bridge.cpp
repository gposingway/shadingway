// shadingway/src/infra/reshade_bridge.cpp

#include "pch.h"

#include "reshade_bridge.h"

#include "../domain/classification_service.h"
#include "../domain/publishing_service.h"
#include "../domain/session.h"
#include "../domain/shader.h"
#include "../domain/ui_bypass_service.h"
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

// ─────────────────────────────────────────────────────────────────────
// pipeline_handle → classification cache (hot-path fast lookup)
// ─────────────────────────────────────────────────────────────────────
//
// Replaces the v0.30.0 design where every draw resolved its bound
// pipeline through TWO hashmap lookups (pipeline_handle → ShaderId,
// then state_repository().find_shader_by_sha → Shader COPY). The
// Shader copy was kilobytes per call at thousands of draws per
// frame — the biggest single allocator cost in the addon.
//
// The new design stores classification state directly per-pipeline:
// the worker thread pushes group changes here after classifying;
// on_draw reads through a single shared_lock + hashmap lookup, no
// repository round-trip. Entries are heap-allocated through
// unique_ptr so atomic members stay at a stable address across
// unordered_map rehashes.
//
// We also keep a reverse `sha_hex → pipeline_handle` multimap so
// when the worker classifies a shader it can update every pipeline
// that uses it (FFXIV creates 1-2 pipelines per shader bytecode).

struct PipelineEntry {
    domain::ShaderId       id;
    std::atomic<uint8_t>   group{0};   // ShaderGroup encoded as uint8_t
    std::atomic<bool>      bound{false};
};

std::shared_mutex                                              g_pipeline_mutex;
std::unordered_map<uint64_t, std::unique_ptr<PipelineEntry>>   g_pipelines;
std::unordered_multimap<std::string, uint64_t>                 g_sha_to_pipelines;

std::string sha_hex_key(const ::shadingway::pipeline::Sha256Digest& sha) {
    return ::shadingway::pipeline::to_hex(sha);
}

void register_pipeline(uint64_t handle, const domain::ShaderId& id) {
    std::unique_lock lock(g_pipeline_mutex);
    auto entry = std::make_unique<PipelineEntry>();
    entry->id = id;
    auto it = g_pipelines.find(handle);
    if (it != g_pipelines.end()) {
        // Pipeline handle reused (rare). Drop the old reverse entry.
        const auto old_key = sha_hex_key(it->second->id.sha256);
        auto range = g_sha_to_pipelines.equal_range(old_key);
        for (auto rit = range.first; rit != range.second; ) {
            if (rit->second == handle) rit = g_sha_to_pipelines.erase(rit);
            else ++rit;
        }
    }
    g_sha_to_pipelines.emplace(sha_hex_key(id.sha256), handle);
    g_pipelines[handle] = std::move(entry);
}

std::optional<domain::ShaderId> lookup_pipeline_id(uint64_t pipeline_handle) {
    std::shared_lock lock(g_pipeline_mutex);
    auto it = g_pipelines.find(pipeline_handle);
    if (it == g_pipelines.end()) return std::nullopt;
    return it->second->id;
}

// Hot-path resolver. Single shared_lock; returns the cached group
// AND sets the bound flag in one pass. Cost per draw: shared_lock
// acquire + one hashmap probe + one atomic load + one atomic store.
// No Shader copy, no Session copy.
domain::ShaderGroup pipeline_group_and_note(uint64_t pipeline_handle) {
    std::shared_lock lock(g_pipeline_mutex);
    auto it = g_pipelines.find(pipeline_handle);
    if (it == g_pipelines.end()) return domain::ShaderGroup::None;
    // Idempotent — already-true store is a no-op cache line trip.
    it->second->bound.store(true, std::memory_order_release);
    return static_cast<domain::ShaderGroup>(
        it->second->group.load(std::memory_order_acquire));
}

// Worker calls this once after classifying a shader: propagate the
// new group to every pipeline that maps to this ShaderId.
void publish_pipeline_classification(const domain::ShaderId& id,
                                      domain::ShaderGroup group) {
    std::shared_lock lock(g_pipeline_mutex);
    auto range = g_sha_to_pipelines.equal_range(sha_hex_key(id.sha256));
    const auto g_val = static_cast<uint8_t>(group);
    for (auto it = range.first; it != range.second; ++it) {
        auto pit = g_pipelines.find(it->second);
        if (pit != g_pipelines.end())
            pit->second->group.store(g_val, std::memory_order_release);
    }
}

// Per-group breakdown of pipelines marked bound — used by
// /api/v1/diagnostics' by_group block to keep the bound_count signal
// after we stopped maintaining Shader::bind_count on the hot path.
std::array<std::size_t, static_cast<std::size_t>(domain::ShaderGroup::Count)>
aggregate_bound_pipelines_by_group() {
    std::array<std::size_t, static_cast<std::size_t>(domain::ShaderGroup::Count)> out{};
    std::shared_lock lock(g_pipeline_mutex);
    for (const auto& [_, entry] : g_pipelines) {
        if (!entry->bound.load(std::memory_order_acquire)) continue;
        const auto g = entry->group.load(std::memory_order_acquire);
        if (g < out.size()) ++out[g];
    }
    return out;
}

// ─────────────────────────────────────────────────────────────────────
// Per-frame counter (atomic mirror of Session.frame_index)
// ─────────────────────────────────────────────────────────────────────
//
// Read on every classified draw / dispatch (publishing path) where
// previously we copied the whole Session struct under the repo mutex
// just to grab the frame index. Set in on_reshade_present after the
// session counter increments.

std::atomic<uint64_t> g_current_frame{0};

uint64_t current_frame() { return g_current_frame.load(std::memory_order_acquire); }

// ─────────────────────────────────────────────────────────────────────
// Per-frame counter batching
// ─────────────────────────────────────────────────────────────────────
//
// on_draw / on_dispatch used to acquire the repository mutex per
// event just to bump Session.counters.{draws,dispatches}. With ~14k
// classified draws/frame at 60Hz that was 800k+ uncontested-but-
// still-not-free lock acquisitions per second.
//
// The hot path now does a single relaxed atomic increment. The
// on_reshade_present handler flushes the accumulated counts into
// Session under the repo mutex ONCE per frame.

std::atomic<uint64_t> g_pending_draws{0};
std::atomic<uint64_t> g_pending_dispatches{0};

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
    // Render targets with pre-resolved descriptors. Populated at
    // on_bind_render_targets time (which fires only when bindings
    // change); consumed per draw by PublishingService::observe_draw
    // and UiBypassService::trigger_pre_draw. v0.30.37: replaces the
    // raw resource_view array — the get_resource_from_view + desc
    // virtual calls used to run per-draw, now they run per-bind.
    std::array<::shadingway::domain::BoundRt, kMaxRts> bound_rts{};
    uint32_t   bound_rt_count         = 0;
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

        // Commit to repository. v0.30.36: preserve Manual provenance
        // across re-runs — a user override persisted via
        // PUT /api/v1/shaders/{sha}/group must survive worker
        // re-classification (and survive the cache miss path that
        // brought us here on a cleared-cache boot). Features are
        // always refreshed; only the classification verdict is
        // conditional.
        domain::ShaderGroup committed_group = classification.group;
        state_repository().create_or_update_shader(job.id, [&](domain::Shader& s) {
            s.set_features(features);
            if (s.classification().provenance ==
                domain::ClassificationProvenance::Manual) {
                committed_group = s.classification().group;
            } else {
                s.set_classification(classification);
            }
            // Don't keep the raw bytecode by default — drop unless we
            // need it for re-parse. For now we drop; future training
            // cycles can re-request if needed (the state file persists
            // features, not bytes).
        });

        // Push the group out to the per-pipeline cache so observe_draw
        // sees the classification without a repository round-trip.
        publish_pipeline_classification(job.id, committed_group);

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

        // Register the pipeline_handle → PipelineEntry mapping now, so
        // bind_pipeline / draw events can resolve the active shader
        // even before the background worker has finished classifying.
        // Group is set lazily by publish_pipeline_classification once
        // the worker completes (initially defaults to None/0).
        register_pipeline(pipeline_handle.handle, id);

        // ── Cache fast-path (v0.30.36) ────────────────────────────────
        //
        // If the persisted shader table already knows this SHA AND
        // the prior classification yielded a non-None group, publish
        // the cached group straight into PipelineEntry and skip the
        // worker entirely — no DXBC parse, no RDEF parse, no
        // classification pass, no bytecode copy into AnalysisJob.
        //
        // Cache validity is enforced upstream: main.cpp's
        // on_addon_load drops shaders_ when the game exe's
        // FileVersion changes, so a non-empty hit here is presumed
        // structurally identical to last launch.
        //
        // None-classified shaders are NOT cached — re-classified
        // every launch so newly-installed Layer-2 signatures
        // (from /training/run) can promote them.
        if (const auto cached =
                ::shadingway::infra::state_repository().find_shader_by_sha(id.sha256);
            cached.has_value() &&
            cached->classification().group != domain::ShaderGroup::None) {
            publish_pipeline_classification(id, cached->classification().group);
        } else {
            AnalysisJob job;
            job.id = id;
            job.bytecode.assign(bytes, bytes + sd->code_size);
            enqueue(std::move(job));
        }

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
    auto* dev = cmd_list->get_device();

    const uint32_t n = std::min<uint32_t>(count, static_cast<uint32_t>(kMaxRts));
    // v0.30.37: resolve each RT's underlying resource handle + descriptor
    // ONCE here at bind time. observe_draw / trigger_pre_draw used to do
    // the same dev->get_resource_from_view + get_resource_desc round
    // trip per matching semantic entry per draw — virtual ReShade calls
    // on data invariant for the RTV's lifetime.
    for (uint32_t i = 0; i < n; ++i) {
        auto& slot = state->bound_rts[i];
        slot = ::shadingway::domain::BoundRt{};
        slot.view = rtvs[i];
        if (rtvs[i].handle == 0 || dev == nullptr) continue;
        slot.resource = dev->get_resource_from_view(rtvs[i]);
        if (slot.resource.handle == 0) continue;
        const auto desc = dev->get_resource_desc(slot.resource);
        slot.is_texture_2d = (desc.type == reshade::api::resource_type::texture_2d);
        if (slot.is_texture_2d) {
            slot.width  = desc.texture.width;
            slot.height = desc.texture.height;
            slot.format = desc.texture.format;
        }
    }
    for (uint32_t i = n; i < kMaxRts; ++i) {
        state->bound_rts[i] = ::shadingway::domain::BoundRt{};
    }
    state->bound_rt_count = n;
}

// ── Hot path: per-draw / per-dispatch ──

bool on_draw(reshade::api::command_list* cmd_list,
             uint32_t /*vertex_count*/, uint32_t /*instance_count*/,
             uint32_t /*first_vertex*/, uint32_t /*first_instance*/) {
    if (!g_addon_enabled.load(std::memory_order_acquire)) return false;
    auto* state = state_for(cmd_list);
    if (state == nullptr || state->active_ps_handle == 0) return false;

    // Single fast lookup: returns the classification group AND sets
    // the bound flag in the pipeline cache. Replaces the v0.30.14
    // double-lookup + Shader copy + Session copy + mutate_shader.
    const auto group = pipeline_group_and_note(state->active_ps_handle);
    if (group == domain::ShaderGroup::None) return false;

    // Relaxed atomic increment — flushed to Session.counters once per
    // present in on_reshade_present. Replaces the per-draw repo
    // mutex acquire.
    g_pending_draws.fetch_add(1, std::memory_order_relaxed);

    // v0.30.37: source SHA is consumed ONLY by observation events
    // gated behind SHADINGWAY_DIAG. In Release, skip the second
    // shared_lock + hashmap probe + 40-byte ShaderId copy that used
    // to feed it — the services receive a zero digest and don't
    // touch it.
    ::shadingway::pipeline::Sha256Digest sha{};
#if SHADINGWAY_DIAG
    if (const auto id = lookup_pipeline_id(state->active_ps_handle); id.has_value()) {
        sha = id->sha256;
    }
#endif

    // UI bypass: when a UI-classified shader is about to draw, the
    // service decides whether to fire render_effects on its bound
    // RT 0 (gated to once per frame on the back buffer).
    if (group == domain::ShaderGroup::UI) {
        ::shadingway::domain::ui_bypass_service().trigger_pre_draw(
            cmd_list, group,
            state->active_ps_handle,
            sha,
            state->bound_rts.data(),
            state->bound_rt_count,
            current_frame());
    }

    ::shadingway::domain::publishing_service().observe_draw(
        cmd_list, group,
        state->active_ps_handle,
        sha,
        state->bound_rts.data(),
        state->bound_rt_count);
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

    const auto group = pipeline_group_and_note(state->active_cs_handle);

    // Relaxed atomic increment — flushed to Session.counters once per
    // present.
    g_pending_dispatches.fetch_add(1, std::memory_order_relaxed);

    if (group != domain::ShaderGroup::None) {
        // SHA gated behind SHADINGWAY_DIAG — see on_draw for rationale.
        ::shadingway::pipeline::Sha256Digest sha{};
#if SHADINGWAY_DIAG
        if (const auto id = lookup_pipeline_id(state->active_cs_handle); id.has_value()) {
            sha = id->sha256;
        }
#endif
        ::shadingway::domain::publishing_service().observe_dispatch(
            cmd_list, group,
            state->active_cs_handle,
            sha,
            state->cs_uavs.data(),
            state->cs_uav_max_slot);
    }
    return false;
}

// ─────────────────────────────────────────────────────────────────────
// Activity heuristic state (v0.30.39)
// ─────────────────────────────────────────────────────────────────────
//
// These describe the pipeline-counter delta history that drives
// promote_to_steady / demote_to_discovering. They are mutated EXCLUSIVELY
// inside the mutate_session lambda in on_reshade_present, which holds
// state_repository().mutex_. The Session::counters().pipelines value
// they consume is written from on_init_pipeline via mutate_session
// (potentially on a non-render thread during async shader compile),
// serialized through the same mutex. Do NOT read these outside the
// mutex without first wrapping them in std::atomic.
//
// g_last_pipeline_growth uses std::optional as a sentinel: nullopt
// means "no real pipeline activity yet observed", so a cache-warm
// boot (where init_pipeline events fire BEFORE the first present
// brings pipelines_delta=0) can't satisfy the promotion window on
// frame 1.
std::optional<std::chrono::steady_clock::time_point> g_last_pipeline_growth;
uint64_t g_prev_pipeline_count = 0;

constexpr std::chrono::seconds kSteadyPromotionWindow{3};
constexpr uint64_t            kDemotionPipelineThreshold = 32;

// reshade_present: per-frame tick. Drives Session.activity transitions
// + counters; refreshes the cached backbuffer size for the publishing
// resolution gate.
void on_reshade_present(reshade::api::effect_runtime* /*runtime*/) {
    if (!g_addon_enabled.load(std::memory_order_acquire)) return;

    // Drain the per-frame atomic deltas in one mutate_session call so
    // Session.counters stays accurate without paying a repo-mutex
    // acquire per classified draw / dispatch.
    const auto draws_delta =
        g_pending_draws.exchange(0, std::memory_order_relaxed);
    const auto dispatches_delta =
        g_pending_dispatches.exchange(0, std::memory_order_relaxed);

    const auto now = std::chrono::steady_clock::now();
    uint64_t frame_after = 0;
    state_repository().mutate_session(
        [draws_delta, dispatches_delta, now, &frame_after](domain::Session& s) {
            if (draws_delta || dispatches_delta)
                s.add_counters(draws_delta, dispatches_delta);
            s.note_present();
            frame_after = s.frame_index();

            // Bootstrapping → Discovering on first present.
            if (s.activity() == domain::Activity::Bootstrapping)
                s.promote_to_discovering();

            // Activity heuristic (v0.30.39): treat sustained zero
            // pipeline-counter growth as "classification settled".
            //
            //   delta>0  → mark growth NOW, demote if it's a big burst
            //              (zone change → re-enter Discovering).
            //   delta==0 → if we've seen growth before AND the window
            //              has elapsed, promote to Steady.
            const uint64_t pipelines = s.counters().pipelines;
            const uint64_t delta = pipelines - g_prev_pipeline_count;
            g_prev_pipeline_count = pipelines;

            if (delta > 0) {
                g_last_pipeline_growth = now;
                if (s.activity() == domain::Activity::Steady &&
                    delta >= kDemotionPipelineThreshold) {
                    s.demote_to_discovering(
                        std::to_string(delta) + " new pipelines");
                }
            } else if (s.activity() == domain::Activity::Discovering &&
                       g_last_pipeline_growth.has_value() &&
                       (now - *g_last_pipeline_growth) >= kSteadyPromotionWindow) {
                s.promote_to_steady();
            }
        });
    g_current_frame.store(frame_after, std::memory_order_release);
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
    ::shadingway::domain::ui_bypass_service().on_init_runtime(runtime);
}

void on_destroy_runtime(reshade::api::effect_runtime* runtime) {
    ::shadingway::domain::ui_bypass_service().on_destroy_runtime(runtime);
    ::shadingway::domain::publishing_service().on_destroy_runtime(runtime);
    ::shadingway::logging::info("reshade_bridge: effect runtime destroy");
}

// v0.30.39: deferred-capture flush. reshade_begin_effects fires once
// per frame right before ReShade samples our SRVs to render effects —
// the only correct landing site for copy_resource so this frame's
// content is what gets sampled. current_frame() here is still N (the
// frame whose draws were just submitted); on_reshade_present, which
// bumps the counter to N+1, fires AFTER us.
void on_reshade_begin_effects(reshade::api::effect_runtime* /*runtime*/,
                               reshade::api::command_list* cmd_list,
                               reshade::api::resource_view /*rtv*/,
                               reshade::api::resource_view /*rtv_srgb*/) {
    if (!g_addon_enabled.load(std::memory_order_acquire)) return;
    ::shadingway::domain::publishing_service().flush_deferred_captures(
        cmd_list, g_current_frame.load(std::memory_order_acquire));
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
    reshade::register_event<reshade::addon_event::reshade_begin_effects>(on_reshade_begin_effects);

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
    reshade::unregister_event<reshade::addon_event::reshade_begin_effects>(on_reshade_begin_effects);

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
