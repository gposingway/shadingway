// shadingway/src/domain/publishing_service.cpp

#include "pch.h"

#include "publishing_service.h"

#include "../infra/logging.h"
#include "../infra/observe.h"
#include "../infra/reshade_bridge.h"
#include "../infra/state_repository.h"
#include "../infra/sha256.h"
#include "session.h"

#include <reshade.hpp>

namespace shadingway::domain {

namespace {

uint64_t fnv1a_hash_handle(uint64_t handle) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (int b = 0; b < 8; ++b) {
        h ^= static_cast<uint8_t>((handle >> (b * 8)) & 0xff);
        h *= 0x100000001b3ULL;
    }
    return h;
}

// Helper: hash a string for use as part of an observe dedup key.
uint64_t fnv1a_string(const std::string& s) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (char c : s) {
        h ^= static_cast<uint8_t>(c);
        h *= 0x100000001b3ULL;
    }
    return h;
}

// Build a dedup key for a publishing capture event. Collapses
// repeated (semantic, source_sha, decision) tuples within one frame.
uint64_t publishing_dedup_key(const std::string& semantic,
                               const ::shadingway::pipeline::Sha256Digest& sha,
                               uint64_t decision_tag) {
    uint64_t sha_prefix = 0;
    for (int i = 0; i < 8; ++i) sha_prefix = (sha_prefix << 8) | sha[i];
    return fnv1a_string(semantic) ^ sha_prefix ^ (decision_tag * 0x9E3779B97F4A7C15ULL);
}

} // namespace

// The semantic table — preserved from v0.22 with names + groups +
// rt_index mapping. Tighter scope this rebuild: only pixel-RT capture
// for now. MOTIONVECTORS (compute SRV) is deferred until we have a
// per-cmd_list descriptor tracker.
//
// For groups where the SAME shader writes to multiple RTs (Normals +
// Material both fire on the same pixel shader, at RT0 and RT1
// respectively), we register one Surface per RT slot. The on_draw
// handler observes each slot independently.
std::vector<PublishingService::SemanticEntry>
PublishingService::default_semantic_table() {
    using F = reshade::api::format;
    // Layout discovered live on FFXIV 7.5 via the v0.30.32 semantic-
    // override endpoint + visual probe. All pixel-path semantics
    // come from the DecalNormals 5-RT MRT pass:
    //
    //   (0, BGRA8) decal overlays      → DECALS
    //   (1, BGRA8) packed material     → MATERIAL
    //   (2, BGRA8) dynamic albedo      → ALBEDO
    //   (3, RGBA16F) detail mask       → (unmapped; emissive/highlight)
    //   (4, BGRA8) world-space normals → NORMALS
    //
    // The pre-7.5 hypothesis (NORMALS+MATERIAL from a SEPARATE dual-RT
    // "Normals group" pass) doesn't hold in current FFXIV — the Layer-2
    // "dual-RT pixel shader" signature catches HDR scene-color writers,
    // not g-buffer writers. The 5-RT DecalNormals pass IS the canonical
    // g-buffer write here. v0.22's research doc had the slot map right
    // (kept in repo at docs/research/albedo-mrt-mapping.md).
    return {
        // {name, group, rt_index, cs_uav_slot, preferred_format}
        {"NORMALS",       ShaderGroup::DecalNormals,           4, -1, F::b8g8r8a8_unorm},
        {"MATERIAL",      ShaderGroup::DecalNormals,           1, -1, F::b8g8r8a8_unorm},
        {"DECALS",        ShaderGroup::DecalNormals,           0, -1, F::b8g8r8a8_unorm},
        {"ALBEDO",        ShaderGroup::DecalNormals,           2, -1, F::b8g8r8a8_unorm},
        // DECALS_WATER — separable issue. The current
        // DecalNormalsWaterOnly classification (3 manual seeds + 958
        // auto-derived wild positives) doesn't reliably fire on
        // water-decal draws; surface goes stale when off-water and
        // shows wrong content on water. Worth re-bootstrapping the
        // group when we have time to find shaders that ONLY fire
        // with water in frame.
        {"DECALS_WATER",  ShaderGroup::DecalNormalsWaterOnly,  0, -1, F::b8g8r8a8_unorm},
        // MOTIONVECTORS — compute path. UAV slot 0 confirmed via the
        // first-dispatch diagnostic in v0.30.14. Format observed live
        // is R16G16_FLOAT.
        {"MOTIONVECTORS", ShaderGroup::MotionVectors,         -1,  0, F::r16g16_float},
    };
}

// ─────────────────────────────────────────────────────────────────────
// Lifecycle
// ─────────────────────────────────────────────────────────────────────

void PublishingService::initialize() {
    table_ = default_semantic_table();
    // Register each semantic as a Surface in the repository so the
    // HTTP API can list them from day one.
    for (const auto& e : table_) {
        auto& surface = ::shadingway::infra::state_repository().upsert_surface(e.name);
        TextureSource src;
        src.source_group = e.source_group;
        src.slot         = e.rt_index;
        src.slot_kind    = (e.rt_index >= 0)
            ? TextureSource::SlotKind::RenderTarget
            : TextureSource::SlotKind::ShaderResourceView;
        surface.set_texture_source(src);
    }
}

void PublishingService::on_init_device(reshade::api::device* dev) {
    device_.store(dev, std::memory_order_release);
    ::shadingway::logging::info("publishing: device attached");
}

void PublishingService::on_destroy_device(reshade::api::device* /*dev*/) {
    std::lock_guard lock(mutex_);
    for (auto& [_, owned] : owned_) release_owned_unlocked(owned);
    owned_.clear();
    device_.store(nullptr, std::memory_order_release);
    ::shadingway::logging::info("publishing: device released");
}

void PublishingService::on_init_runtime(reshade::api::effect_runtime* rt) {
    runtime_.store(rt, std::memory_order_release);
    refresh_backbuffer_size();
    ::shadingway::logging::info("publishing: runtime attached");
}

void PublishingService::refresh_backbuffer_size() {
    auto* rt = runtime_.load(std::memory_order_acquire);
    if (rt == nullptr) return;
    uint32_t w = 0, h = 0;
    rt->get_screenshot_width_and_height(&w, &h);
    if (w == 0 || h == 0) return;

    // Cache back-buffer format AND the set of back-buffer resource
    // handles. UiBypassService gates on the handles (HDR-proof) and
    // uses format as a diagnostic.
    auto* dev = device_.load(std::memory_order_acquire);
    reshade::api::format bb_fmt = reshade::api::format::unknown;
    if (dev != nullptr) {
        const auto bb = rt->get_current_back_buffer();
        if (bb.handle != 0) {
            const auto desc = dev->get_resource_desc(bb);
            bb_fmt = desc.texture.format;
        }
    }
    backbuffer_format_.store(static_cast<uint32_t>(bb_fmt),
                              std::memory_order_release);

    // Enumerate all swap-chain back buffers (flip-discard usually has
    // 2-3) and cache their resource handles. The hot-path gate
    // checks membership against this set.
    const uint32_t count = std::min<uint32_t>(
        rt->get_back_buffer_count(),
        static_cast<uint32_t>(kMaxBackBuffers));
    for (uint32_t i = 0; i < count; ++i) {
        backbuffer_handles_[i].store(rt->get_back_buffer(i).handle,
                                      std::memory_order_release);
    }
    // Zero any unused slots so stale handles from a previous larger
    // swap chain don't pretend to be valid back buffers.
    for (uint32_t i = count; i < kMaxBackBuffers; ++i) {
        backbuffer_handles_[i].store(0, std::memory_order_release);
    }
    backbuffer_count_.store(count, std::memory_order_release);

    const uint32_t old_w = backbuffer_width_.load(std::memory_order_acquire);
    const uint32_t old_h = backbuffer_height_.load(std::memory_order_acquire);
    if (w == old_w && h == old_h) return;

    backbuffer_width_.store(w,  std::memory_order_release);
    backbuffer_height_.store(h, std::memory_order_release);

    // Genuine resize (including the first time we learn the size). All
    // owned textures are pinned to the OLD shape and were also bound
    // into ReShade as such — clear them so the next observe_draw at
    // the new resolution can re-allocate and re-bind cleanly. Also
    // unbind from ReShade so it doesn't keep sampling a stale SRV.
    if (old_w != 0 || old_h != 0) {
        std::lock_guard lock(mutex_);
        for (auto& [name, owned] : owned_) {
            if (owned.bound && rt != nullptr) {
                rt->update_texture_bindings(name.c_str(), {0}, {0});
            }
            release_owned_unlocked(owned);
        }
        ::shadingway::logging::info(
            "publishing: backbuffer resized " +
            std::to_string(old_w) + "x" + std::to_string(old_h) + " -> " +
            std::to_string(w)     + "x" + std::to_string(h) +
            "; cleared owned textures");
    }
}

void PublishingService::on_destroy_runtime(reshade::api::effect_runtime* /*rt*/) {
    // Clear bindings on the runtime so it doesn't sample stale SRVs
    // after we go.
    auto* rt = runtime_.load(std::memory_order_acquire);
    if (rt != nullptr) {
        std::lock_guard lock(mutex_);
        for (auto& [name, owned] : owned_) {
            if (owned.bound) {
                rt->update_texture_bindings(name.c_str(), {0}, {0});
                owned.bound = false;
            }
        }
    }
    runtime_.store(nullptr, std::memory_order_release);
    ::shadingway::logging::info("publishing: runtime released");
}

// ─────────────────────────────────────────────────────────────────────
// Owned-texture lifecycle (caller holds mutex_)
// ─────────────────────────────────────────────────────────────────────

void PublishingService::release_owned_unlocked(OwnedTexture& owned) {
    auto* dev = device_.load(std::memory_order_acquire);
    if (dev == nullptr) {
        owned = {};
        return;
    }
    if (owned.srv.handle && owned.srv_srgb.handle &&
        owned.srv.handle != owned.srv_srgb.handle) {
        dev->destroy_resource_view(owned.srv_srgb);
    }
    if (owned.srv.handle)     dev->destroy_resource_view(owned.srv);
    if (owned.texture.handle) dev->destroy_resource(owned.texture);
    owned = {};
}

bool PublishingService::ensure_owned_unlocked(
    OwnedTexture& owned,
    uint32_t width, uint32_t height,
    reshade::api::format format) {

    auto* dev = device_.load(std::memory_order_acquire);
    if (dev == nullptr) return false;

    // Once allocated, the owned texture's shape is LOCKED. A draw whose
    // source RT has a different width/height/format is skipped — never
    // a realloc. Reallocating mid-session would invalidate the SRV
    // handle we already published to ReShade and force a rebind, which
    // is exactly the per-frame flood we saw in v0.30.7 (1310 binds in
    // 14k frames at constant 4K). The backbuffer-resize handler
    // (refresh_backbuffer_size) is responsible for clearing the lock
    // when the swap chain actually changes shape.
    if (owned.texture.handle != 0) {
        return owned.src_width  == width  &&
               owned.src_height == height &&
               owned.src_format == format;
    }

    // Allocate a new texture matching the source description.
    reshade::api::resource_desc desc(
        width, height, 1, 1, format, 1,
        reshade::api::memory_heap::gpu_only,
        reshade::api::resource_usage::shader_resource | reshade::api::resource_usage::copy_dest);

    if (!dev->create_resource(desc,
                              nullptr,
                              reshade::api::resource_usage::shader_resource,
                              &owned.texture)) {
        owned.last_error = "create_resource failed";
        owned.texture = {0};
        return false;
    }

    // Default-typed SRV
    reshade::api::resource_view_desc srv_desc(format);
    if (!dev->create_resource_view(owned.texture,
                                    reshade::api::resource_usage::shader_resource,
                                    srv_desc,
                                    &owned.srv)) {
        owned.last_error = "create_resource_view (typed) failed";
        dev->destroy_resource(owned.texture);
        owned = {};
        return false;
    }

    // sRGB-typed SRV (best-effort; fall back to the linear one if the
    // format has no sRGB variant).
    reshade::api::resource_view_desc srgb_desc(format);
    if (!dev->create_resource_view(owned.texture,
                                    reshade::api::resource_usage::shader_resource,
                                    srgb_desc,
                                    &owned.srv_srgb)) {
        owned.srv_srgb = owned.srv; // alias to the typed view
    }

    owned.src_width  = width;
    owned.src_height = height;
    owned.src_format = format;
    owned.bound      = false;
    owned.last_error.clear();
    return true;
}

// ─────────────────────────────────────────────────────────────────────
// Per-draw observation
// ─────────────────────────────────────────────────────────────────────

void PublishingService::observe_draw(reshade::api::command_list* cmd_list,
                                      ShaderGroup current_group,
                                      uint64_t source_pipeline_handle,
                                      const ::shadingway::pipeline::Sha256Digest& source_sha,
                                      const BoundRt* bound_rts,
                                      uint32_t bound_rt_count) {
    if (cmd_list == nullptr || bound_rt_count == 0) return;

    const auto mode = publishing_mode_mirror_.load(std::memory_order_acquire);
    if (mode == PublishingMode::Disabled) return;

#if SHADINGWAY_DIAG
    const uint64_t frame = ::shadingway::infra::current_frame();
    const std::string source_group_name = group_name(current_group);
#endif

    auto emit_capture = [&](const SemanticEntry& e,
                            const std::string& decision,
                            uint32_t rt_w, uint32_t rt_h, uint32_t rt_format) {
#if SHADINGWAY_DIAG
        const uint64_t decision_tag = fnv1a_string(decision);
        SW_OBSERVE_EMIT(frame, "publishing_capture",
            publishing_dedup_key(e.name, source_sha, decision_tag),
            (nlohmann::json{
                {"semantic",        e.name},
                {"source_group",    source_group_name},
                {"source_sha",      ::shadingway::pipeline::to_hex(source_sha)},
                {"source_pipeline", source_pipeline_handle},
                {"rt_slot",         e.rt_index},
                {"rt_width",        rt_w},
                {"rt_height",       rt_h},
                {"rt_format",       rt_format},
                {"decision",        decision},
            }));
#else
        (void)e; (void)decision;
        (void)rt_w; (void)rt_h; (void)rt_format;
#endif
    };

    // Locate entries whose group matches and rt_index is in range.
    // v0.30.37: the per-RTV resource-handle + descriptor lookup that
    // used to run here per matching entry per draw was moved upstream
    // to reshade_bridge::on_bind_render_targets — see BoundRt in
    // publishing_service.h. We now read invariant data straight off
    // the cache without going back to the device.
    for (const auto& e : table_) {
        if (e.source_group != current_group) continue;
        if (e.rt_index < 0) continue; // skip compute-path entries
        if (static_cast<uint32_t>(e.rt_index) >= bound_rt_count) continue;

        const auto& rt = bound_rts[e.rt_index];
        if (rt.view.handle == 0) { emit_capture(e, "skipped_null_view", 0, 0, 0); continue; }
        if (rt.resource.handle == 0) { emit_capture(e, "skipped_null_resource", 0, 0, 0); continue; }
        if (!rt.is_texture_2d) { emit_capture(e, "skipped_not_texture_2d", 0, 0, 0); continue; }

        const uint32_t rt_w = rt.width;
        const uint32_t rt_h = rt.height;
        const uint32_t rt_format = static_cast<uint32_t>(rt.format);

        // Format predicate. When a semantic entry pins a preferred
        // DXGI format, draws with any other format are filtered here
        // — before the size gate, before the shape lock. Stops the
        // first-format-wins lock from picking up a non-canonical
        // pass that happens to fire first.
        if (e.preferred_format != reshade::api::format::unknown &&
            rt.format != e.preferred_format) {
            skipped_shape_mismatch_.fetch_add(1, std::memory_order_relaxed);
            emit_capture(e, "skipped_format_mismatch", rt_w, rt_h, rt_format);
            continue;
        }

        // Backbuffer-resolution gate. FFXIV's "Normals group" also fires
        // on shadow maps, reflections, and downscaled passes; without
        // this gate those would constantly realloc our owned texture
        // and re-call update_texture_bindings. Only capture draws whose
        // RT matches the swap-chain resolution.
        const uint32_t bb_w = backbuffer_width_.load(std::memory_order_acquire);
        const uint32_t bb_h = backbuffer_height_.load(std::memory_order_acquire);
        if (bb_w != 0 && bb_h != 0 &&
            (rt_w != bb_w || rt_h != bb_h)) {
            skipped_size_mismatch_.fetch_add(1, std::memory_order_relaxed);
            emit_capture(e, "skipped_size_mismatch", rt_w, rt_h, rt_format);
            continue;
        }

        // Allocate/match owned texture under mutex_.
        std::lock_guard lock(mutex_);
        auto& owned = owned_[e.name];
        if (!ensure_owned_unlocked(owned, rt_w, rt_h, rt.format)) {
            // Already locked to a different shape (typically a
            // different DXGI format at the same resolution).
            skipped_shape_mismatch_.fetch_add(1, std::memory_order_relaxed);
            ++owned.skipped_shape_mismatch;
            emit_capture(e, "skipped_shape_locked", rt_w, rt_h, rt_format);
            continue;
        }

        // v0.30.39: DEFERRED CAPTURE. Don't call copy_resource here.
        // Just record the latest qualifying source for this frame.
        // flush_deferred_captures() (hooked at reshade_begin_effects)
        // performs ONE copy_resource per semantic per frame using the
        // most recently recorded source — last-wins semantics matching
        // v0.30.32+ visual qualification, but ~63× fewer GPU copies at
        // 4K in DecalNormals-heavy scenes (Limsa, towns, instances).
        owned.pending_source = rt.resource;
        owned.pending_frame  = ::shadingway::infra::current_frame();
        emit_capture(e, "pending_recorded", rt_w, rt_h, rt_format);
    }
}

// ─────────────────────────────────────────────────────────────────────
// Stats
// ─────────────────────────────────────────────────────────────────────

void PublishingService::observe_dispatch(reshade::api::command_list* cmd_list,
                                          ShaderGroup current_group,
                                          uint64_t source_pipeline_handle,
                                          const ::shadingway::pipeline::Sha256Digest& source_sha,
                                          const reshade::api::resource_view* uavs,
                                          uint32_t uav_count) {
    if (cmd_list == nullptr || uav_count == 0) return;
    auto* dev = device_.load(std::memory_order_acquire);
    if (dev == nullptr) return;

    const auto mode = publishing_mode_mirror_.load(std::memory_order_acquire);
    if (mode == PublishingMode::Disabled) return;

    // First-hit diagnostic: when a compute group's dispatch first
    // fires through here, log the full UAV slot map so we can confirm
    // which slot carries the meaningful texture. v0.30.37: the whole
    // block is purely diagnostic — gated behind SHADINGWAY_DIAG so
    // Release stops taking PublishingService::mutex_ on every
    // classified dispatch just to test set::count on an already-
    // logged group.
#if SHADINGWAY_DIAG
    {
        std::lock_guard lock(mutex_);
        if (!dispatch_logged_groups_.count(current_group)) {
            dispatch_logged_groups_.insert(current_group);
            std::string msg = "publishing: first dispatch for ";
            msg += group_name(current_group);
            msg += " — UAV slots:";
            for (uint32_t i = 0; i < uav_count; ++i) {
                if (uavs[i].handle == 0) continue;
                const auto src = dev->get_resource_from_view(uavs[i]);
                if (src.handle == 0) { msg += " s" + std::to_string(i) + "=<no-res>"; continue; }
                const auto desc = dev->get_resource_desc(src);
                msg += " s" + std::to_string(i) + "=" +
                       std::to_string(desc.texture.width) + "x" +
                       std::to_string(desc.texture.height);
            }
            ::shadingway::logging::info(msg);
        }
    }
#endif

#if SHADINGWAY_DIAG
    const uint64_t cs_frame = ::shadingway::infra::current_frame();
    const std::string cs_group_name = group_name(current_group);
#endif
    auto emit_dispatch = [&](const SemanticEntry& e, const std::string& decision,
                             uint32_t rt_w, uint32_t rt_h, uint32_t rt_format) {
#if SHADINGWAY_DIAG
        const uint64_t decision_tag = fnv1a_string(decision);
        SW_OBSERVE_EMIT(cs_frame, "publishing_capture",
            publishing_dedup_key(e.name, source_sha, decision_tag),
            (nlohmann::json{
                {"semantic",        e.name},
                {"source_group",    cs_group_name},
                {"source_sha",      ::shadingway::pipeline::to_hex(source_sha)},
                {"source_pipeline", source_pipeline_handle},
                {"cs_uav_slot",     e.cs_uav_slot},
                {"rt_width",        rt_w},
                {"rt_height",       rt_h},
                {"rt_format",       rt_format},
                {"decision",        decision},
            }));
#else
        (void)e; (void)decision;
        (void)rt_w; (void)rt_h; (void)rt_format;
#endif
    };

    for (const auto& e : table_) {
        if (e.source_group != current_group) continue;
        if (e.cs_uav_slot < 0) continue;
        if (static_cast<uint32_t>(e.cs_uav_slot) >= uav_count) continue;

        const auto uav = uavs[e.cs_uav_slot];
        if (uav.handle == 0) { emit_dispatch(e, "skipped_null_view", 0, 0, 0); continue; }
        const auto src_res = dev->get_resource_from_view(uav);
        if (src_res.handle == 0) { emit_dispatch(e, "skipped_null_resource", 0, 0, 0); continue; }

        const auto src_desc = dev->get_resource_desc(src_res);
        if (src_desc.type != reshade::api::resource_type::texture_2d) {
            emit_dispatch(e, "skipped_not_texture_2d", 0, 0, 0); continue;
        }
        const uint32_t rt_w      = src_desc.texture.width;
        const uint32_t rt_h      = src_desc.texture.height;
        const uint32_t rt_format = static_cast<uint32_t>(src_desc.texture.format);

        // Format predicate (same logic as the pixel-RT path).
        if (e.preferred_format != reshade::api::format::unknown &&
            src_desc.texture.format != e.preferred_format) {
            skipped_shape_mismatch_.fetch_add(1, std::memory_order_relaxed);
            emit_dispatch(e, "skipped_format_mismatch", rt_w, rt_h, rt_format);
            continue;
        }

        std::lock_guard lock(mutex_);
        auto& owned = owned_[e.name];
        if (!ensure_owned_unlocked(owned, rt_w, rt_h, src_desc.texture.format)) {
            skipped_shape_mismatch_.fetch_add(1, std::memory_order_relaxed);
            ++owned.skipped_shape_mismatch;
            emit_dispatch(e, "skipped_shape_locked", rt_w, rt_h, rt_format);
            continue;
        }

        // Record copy BEFORE the dispatch is recorded — on GPU this
        // executes before the dispatch overwrites the UAV, so we
        // capture the PREVIOUS frame's compute output. One frame stale
        // (~16ms at 60Hz, invisible for visualisation).
        cmd_list->copy_resource(src_res, owned.texture);
        ++owned.copy_count;
        owned.last_capture_frame = ::shadingway::infra::current_frame();
        copies_total_.fetch_add(1, std::memory_order_relaxed);
        emit_dispatch(e, "captured", rt_w, rt_h, rt_format);

        if (mode == PublishingMode::Cooperative) continue;

        if (!owned.bound) {
            auto* rt = runtime_.load(std::memory_order_acquire);
            if (rt != nullptr) {
                rt->update_texture_bindings(e.name.c_str(), owned.srv, owned.srv_srgb);
                owned.bound = true;
                bindings_published_.fetch_add(1, std::memory_order_relaxed);
                ::shadingway::logging::info(
                    std::string("publishing: bound '") + e.name + "' to ReShade (" +
                    std::to_string(owned.src_width) + "x" + std::to_string(owned.src_height) +
                    ", compute UAV)");
            }
        }
    }
}

// ─────────────────────────────────────────────────────────────────────
// Deferred capture flush (v0.30.39)
// ─────────────────────────────────────────────────────────────────────
//
// Hooked at reshade_begin_effects — fires once per frame, right before
// ReShade renders post-FX. At this point every observe_draw for the
// frame has run and recorded the latest qualifying source into
// owned.pending_source. We issue ONE copy_resource per semantic that
// has a fresh pending source, then publish the binding on first
// success. Net: 4 copies/frame instead of ~252 at 4K (FFXIV's
// DecalNormals 5-RT pass fires ~63 times/frame).
//
// Frame ordering invariant: current_frame() is bumped in
// on_reshade_present which fires AFTER reshade_begin_effects. So at
// flush time, current_frame() == the frame whose draws we're flushing
// == pending_frame. The caller passes that frame in explicitly for
// the gate.
void PublishingService::flush_deferred_captures(
    reshade::api::command_list* cmd_list, uint64_t flushing_frame) {
    if (cmd_list == nullptr) return;
    auto* dev = device_.load(std::memory_order_acquire);
    if (dev == nullptr) return;

    const auto mode = publishing_mode_mirror_.load(std::memory_order_acquire);
    if (mode == PublishingMode::Disabled) return;

    auto* runtime = runtime_.load(std::memory_order_acquire);
    std::lock_guard lock(mutex_);

    for (auto& [name, owned] : owned_) {
        // Gate 1: must have a pending source from THIS frame. Stale
        // pending sources (e.g. from a frame where the group fired
        // but this one didn't) are skipped cleanly.
        if (owned.pending_frame != flushing_frame) continue;
        if (owned.pending_source.handle == 0) continue;

        // Gate 2: defensive resource validity check. If the engine
        // reaped/aliased the source handle between observe and flush
        // (zone-load, swap-chain resize, alt-tab), copy_resource against
        // a freed resource is undefined behaviour. ONE virtual call per
        // semantic per frame — ~0.5µs total budget at present-time on
        // the path that just clawed back gigabytes of bandwidth.
        const auto src_desc = dev->get_resource_desc(owned.pending_source);
        if (src_desc.type != reshade::api::resource_type::texture_2d ||
            src_desc.texture.width  != owned.src_width  ||
            src_desc.texture.height != owned.src_height ||
            src_desc.texture.format != owned.src_format) {
            // Stale or aliased source — clear and skip this frame.
            // OwnedTexture retains last frame's content; harmless.
            owned.pending_source = {0};
            continue;
        }

        // Copy. last-wins of the frame.
        cmd_list->copy_resource(owned.pending_source, owned.texture);
        ++owned.copy_count;
        owned.last_capture_frame = flushing_frame;
        copies_total_.fetch_add(1, std::memory_order_relaxed);
        // Mark consumed so a hypothetical second flush in the same
        // frame is a no-op.
        owned.pending_source = {0};

        // Publishing gate: skip the bind call when REST owns the
        // surface.
        if (mode == PublishingMode::Cooperative) continue;

        // First-bind: publish the SRV under the semantic name. Moved
        // from observe_draw — the canonical "first successful capture"
        // moment is now first successful flush.
        if (!owned.bound && runtime != nullptr) {
            runtime->update_texture_bindings(name.c_str(), owned.srv, owned.srv_srgb);
            owned.bound = true;
            bindings_published_.fetch_add(1, std::memory_order_relaxed);
            const bool first_for_surface = (owned.copy_count == 1);
            const std::string msg =
                std::string("publishing: bound '") + name + "' to ReShade (" +
                std::to_string(owned.src_width) + "x" +
                std::to_string(owned.src_height) + ")";
            if (first_for_surface) ::shadingway::logging::info(msg);
            else                   ::shadingway::logging::debug(msg);
        }
    }
}

void PublishingService::set_publishing_mode(PublishingMode mode) {
    publishing_mode_mirror_.store(mode, std::memory_order_release);
}

bool PublishingService::request_reload_effects() {
    auto* rt = runtime_.load(std::memory_order_acquire);
    if (rt == nullptr) return false;
    rt->reload_effect_next_frame(nullptr);
    return true;
}

bool PublishingService::reset_one(const std::string& semantic_name) {
    auto* rt = runtime_.load(std::memory_order_acquire);
    std::lock_guard lock(mutex_);
    auto it = owned_.find(semantic_name);
    if (it == owned_.end()) return false;
    if (it->second.bound && rt != nullptr) {
        rt->update_texture_bindings(semantic_name.c_str(), {0}, {0});
    }
    release_owned_unlocked(it->second);
    // v0.30.38: Surface aggregate no longer carries PublicationState
    // — the API/overlay read live state from SurfaceSnapshot, which
    // walks owned_ directly. Releasing the OwnedTexture above is the
    // entire reset.
    return true;
}

bool PublishingService::override_semantic(const std::string& semantic_name,
                                          const SemanticOverride& ov) {
    std::lock_guard lock(mutex_);
    for (auto& e : table_) {
        if (e.name != semantic_name) continue;
        if (ov.source_group)     e.source_group     = *ov.source_group;
        if (ov.rt_index)         e.rt_index         = *ov.rt_index;
        if (ov.cs_uav_slot)      e.cs_uav_slot      = *ov.cs_uav_slot;
        if (ov.preferred_format) e.preferred_format = *ov.preferred_format;
        return true;
    }
    return false;
}

std::vector<PublishingService::SemanticEntryView>
PublishingService::semantic_table() const {
    std::vector<SemanticEntryView> out;
    std::lock_guard lock(mutex_);
    out.reserve(table_.size());
    for (const auto& e : table_) {
        out.push_back({
            e.name,
            group_name(e.source_group),
            e.rt_index,
            e.cs_uav_slot,
            static_cast<uint32_t>(e.preferred_format),
        });
    }
    return out;
}

bool PublishingService::is_back_buffer(uint64_t handle) const {
    if (handle == 0) return false;
    const uint32_t count = backbuffer_count_.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < count; ++i) {
        if (backbuffer_handles_[i].load(std::memory_order_acquire) == handle)
            return true;
    }
    return false;
}

std::size_t PublishingService::reset_all() {
    auto* rt = runtime_.load(std::memory_order_acquire);
    std::lock_guard lock(mutex_);
    std::size_t unbound = 0;
    for (auto& [name, owned] : owned_) {
        if (owned.bound && rt != nullptr) {
            rt->update_texture_bindings(name.c_str(), {0}, {0});
            ++unbound;
        }
        release_owned_unlocked(owned);
    }
    // v0.30.38: no Surface state to mirror — OwnedTexture is the only
    // live truth, SurfaceSnapshot is the read model.
    return unbound;
}

PublishingService::Stats PublishingService::stats() const {
    Stats s;
    s.surface_count            = table_.size();
    s.total_copies             = copies_total_.load(std::memory_order_acquire);
    s.total_bindings_published = bindings_published_.load(std::memory_order_acquire);
    s.skipped_size_mismatch    = skipped_size_mismatch_.load(std::memory_order_acquire);
    s.skipped_shape_mismatch   = skipped_shape_mismatch_.load(std::memory_order_acquire);
    s.backbuffer_width         = backbuffer_width_.load(std::memory_order_acquire);
    s.backbuffer_height        = backbuffer_height_.load(std::memory_order_acquire);
    s.backbuffer_format        = backbuffer_format_.load(std::memory_order_acquire);
    s.runtime_attached         = runtime_.load(std::memory_order_acquire) != nullptr;
    return s;
}

std::unordered_map<std::string, PublishingService::SurfaceSnapshot>
PublishingService::surface_snapshots() const {
    std::unordered_map<std::string, SurfaceSnapshot> out;
    std::lock_guard lock(mutex_);
    out.reserve(owned_.size());
    for (const auto& [name, owned] : owned_) {
        SurfaceSnapshot s;
        s.bound                = owned.bound;
        s.copy_count           = owned.copy_count;
        s.last_capture_frame   = owned.last_capture_frame;
        s.reshade_resource_id  = owned.texture.handle == 0
            ? 0
            : fnv1a_hash_handle(owned.texture.handle);
        s.skipped_shape_mismatch = owned.skipped_shape_mismatch;
        s.locked_width         = owned.src_width;
        s.locked_height        = owned.src_height;
        s.locked_format        = static_cast<uint32_t>(owned.src_format);
        s.last_error           = owned.last_error;
        out.emplace(name, std::move(s));
    }
    return out;
}

PublishingService& publishing_service() {
    static PublishingService instance;
    return instance;
}

} // namespace shadingway::domain
