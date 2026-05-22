// shadingway/extraction/extraction_manager.cpp

#include "pch.h"
#include "extraction_manager.h"

#include "layout_discoverer.h"

#include "../core/logging.h"
#include "../pipeline/command_list_state.h"
#include "../pipeline/descriptor_tracking.h"
#include "../pipeline/hash_overrides.h"
#include "../pipeline/shader_profile.h"

#include <atomic>
#include <format>
#include <mutex>

namespace shadingway::extraction {

namespace {

// Per-semantic registration. v0.14: SRV extraction now goes through the
// descriptor_tracker — `srv_stage` selects the shader stage (0..5), and
// `srv_root_param` + `srv_slot` together identify the binding inside the
// stage's bound descriptor table.
//
// Phase 2a populates MOTIONVECTORS only; the other entries are placeholders
// so the API surface and overlay show the intent (Phase 2b/3 will flip
// `enabled=true` once verified).
struct SemanticConfig {
    const char*     name;
    ffxiv::GroupId  group;
    int             srv_stage;       // 0=vertex, 4=pixel, 5=compute; -1 = N/A
    int             srv_root_param;  // root parameter index within layout; 0 by default for DX11
    int             srv_slot;        // binding within the descriptor table
    int             rt_index;        // pixel-shader RT index for MRT extraction; -1 = N/A
    bool            enabled;         // true once we've validated the extraction path
};

constexpr SemanticConfig kSemanticTable[] = {
    // MOTIONVECTORS: compute stage (5), root_param 3, slot 0.
    //
    // Field-validated via /api/v1/diagnostics/mv-bindings against live FFXIV
    // 1.0.0.0 at 4K: hash 1281990654's compute reads depth (R24G8) at rp1.0
    // and an RGBA16F at rp1.1, writes the motion-vector RG16F texture to a
    // UAV at rp3.0 (3840×2160). REST-FFXIV's INI documents slot=3 SRV
    // which is outdated for this build — we look at the UAV output instead.
    //
    // Note: the copy happens BEFORE the dispatch in the cmd_list, so we
    // actually capture frame N-1's MV (the contents the UAV held when the
    // dispatch began). For visualization that's invisible (16 ms stale).
    { "MOTIONVECTORS", ffxiv::GroupId::MotionVectors,          5, 3, 0, -1, true  },
    // v0.16.15 — RT-side extraction. The pixel-shader path takes the bound
    // RT array at on_draw time and copies the MRT slot configured here.
    // LayoutDiscoverer can override rt_index via observe_render_targets.
    { "NORMALS",       ffxiv::GroupId::Normals,                4, 0, -1, 0, true  },
    { "MATERIAL",      ffxiv::GroupId::Normals,                4, 0, -1, 1, true  },
    // Cross-checked v0.16.18 against REST-FFXIV/ReshadeEffectShaderToggler.ini
    // groups 3 and 9: both decal pixel shaders write their canonical
    // normals output to MRT slot 0 of their OWN pixel-shader group (each
    // group's pixel shader is what distinguishes ordinary-decal from
    // water-decal). Prior v0.16.15-17 had slot 1 and 2 here from a
    // misreading of REST's INI — discovery promoted those to BGRA8 color
    // buffers (which happened to be co-bound at slots 1/2) instead of the
    // RGBA16 normals data we wanted.
    { "DECALS",        ffxiv::GroupId::DecalNormals,           4, 0, -1, 0, true  },
    { "DECALS_WATER",  ffxiv::GroupId::DecalNormalsWaterOnly,  4, 0, -1, 0, true  },
    { "ALBEDO",        ffxiv::GroupId::None,                  -1, 0, -1, -1, false },// Phase 6 (research)
};
static_assert(std::size(kSemanticTable) == kSemanticCount,
              "kSemanticTable size must match kSemanticCount in extraction_manager.h");

// Max length for user-configured probe semantic names. ReShade semantics
// are conventionally short (8-20 chars); a 128-char cap is generous and
// blocks pathological inputs from local processes (or browser CSRF).
constexpr std::size_t kMaxSemanticNameLength = 128;

bool name_collides_with_static_semantic(const std::string& name) {
    for (const auto& c : kSemanticTable) {
        if (name == c.name) return true;
    }
    return false;
}

} // namespace

const char* probe_path_name(ProbePath p) {
    switch (p) {
        case ProbePath::PixelRTV:   return "pixel_rtv";
        case ProbePath::PixelSRV:   return "pixel_srv";
        case ProbePath::ComputeSRV: return "compute_srv";
    }
    return "?";
}

std::optional<ProbePath> parse_probe_path(const std::string& s) {
    if (s == "pixel_rtv"  || s == "pixel"   || s == "pixel-rtv")  return ProbePath::PixelRTV;
    if (s == "pixel_srv"  || s == "pixel-srv")                    return ProbePath::PixelSRV;
    if (s == "compute_srv"|| s == "compute" || s == "compute-srv")return ProbePath::ComputeSRV;
    return std::nullopt;
}

void ExtractionManager::on_init_device(reshade::api::device* device) {
    std::lock_guard lock(mutex_);
    device_.store(device, std::memory_order_release);
    for (std::size_t i = 0; i < std::size(kSemanticTable); ++i) {
        const auto& c = kSemanticTable[i];
        semantics_[i] = {};
        semantics_[i].semantic_name = c.name;
        semantics_[i].group         = c.group;
        semantics_[i].srv_slot      = c.srv_slot;
        // v0.16.12: initialize effective (rp, slot) from the hardcoded
        // table. LayoutDiscoverer may overwrite these if it promotes a
        // different shape from observation.
        semantics_[i].effective_root_param = c.srv_root_param;
        semantics_[i].effective_slot       = c.srv_slot;
        semantics_[i].effective_rt_index   = c.rt_index;
    }

    // v0.16.12+: register shape hints with the layout discoverer. These are
    // the COMPILE-TIME description of what each semantic LOOKS LIKE;
    // discovery finds where it currently LIVES at runtime.
    {
        LayoutHint h{};
        h.group = ffxiv::GroupId::MotionVectors;
        h.kind  = LayoutKind::UnorderedAccessView;
        h.stage = 5;
        h.acceptable_formats[0] = reshade::api::format::r16g16_float;
        h.acceptable_formats[1] = reshade::api::format::r16g16_unorm;
        h.screen_resolution = true;
        layout_discoverer().register_hint(h);
    }
    {
        // NORMALS: G-buffer normals RT — typically R16G16B16A16 (FLOAT or UNORM),
        // first MRT slot of the Normals pixel-shader group.
        LayoutHint h{};
        h.group = ffxiv::GroupId::Normals;
        h.kind  = LayoutKind::RenderTarget;
        h.stage = 4;
        h.acceptable_formats[0] = reshade::api::format::r16g16b16a16_float;
        h.acceptable_formats[1] = reshade::api::format::r16g16b16a16_unorm;
        h.acceptable_formats[2] = reshade::api::format::r8g8b8a8_unorm;
        h.screen_resolution = true;
        h.preferred_mrt_slot = 0;
        layout_discoverer().register_hint(h);
    }
    // MATERIAL shares the Normals pixel-shader group (co-located dual-RT).
    // We don't register a discovery hint for it because the discoverer keys
    // on group — it'd collide with NORMALS. We trust the hardcoded rt_index=1.
    {
        // DECALS: own pixel-shader group (DecalNormals). RT slot 0 per
        // REST-FFXIV INI Group3. Same RGBA16-family normals format as
        // Group1 NORMALS.
        LayoutHint h{};
        h.group = ffxiv::GroupId::DecalNormals;
        h.kind  = LayoutKind::RenderTarget;
        h.stage = 4;
        h.acceptable_formats[0] = reshade::api::format::r16g16b16a16_float;
        h.acceptable_formats[1] = reshade::api::format::r16g16b16a16_unorm;
        h.acceptable_formats[2] = reshade::api::format::r8g8b8a8_unorm;
        h.screen_resolution = true;
        h.preferred_mrt_slot = 0;
        layout_discoverer().register_hint(h);
    }
    {
        // DECALS_WATER: own group (DecalNormalsWaterOnly). RT slot 0 per
        // REST-FFXIV INI Group9.
        LayoutHint h{};
        h.group = ffxiv::GroupId::DecalNormalsWaterOnly;
        h.kind  = LayoutKind::RenderTarget;
        h.stage = 4;
        h.acceptable_formats[0] = reshade::api::format::r16g16b16a16_float;
        h.acceptable_formats[1] = reshade::api::format::r16g16b16a16_unorm;
        h.acceptable_formats[2] = reshade::api::format::r8g8b8a8_unorm;
        h.screen_resolution = true;
        h.preferred_mrt_slot = 0;
        layout_discoverer().register_hint(h);
    }

    ::shadingway::logging::info("extraction: device initialized; layout hints registered");
}

void ExtractionManager::on_destroy_device(reshade::api::device* device) {
    std::lock_guard lock(mutex_);
    auto* current = device_.load(std::memory_order_acquire);
    if (device != current) return; // shouldn't happen, but be defensive
    for (auto& s : semantics_) {
        release_semantic(s);
    }
    if (probe_enabled_.load(std::memory_order_acquire)) {
        release_semantic(probe_state_);
        probe_binding_active_ = false;
    }
    // Drain any pending releases that didn't get a chance via on_present.
    drain_pending_releases();
    device_.store(nullptr, std::memory_order_release);
    ::shadingway::logging::info("extraction: device destroyed; owned resources released");
}

void ExtractionManager::on_init_effect_runtime(reshade::api::effect_runtime* runtime) {
    std::lock_guard lock(mutex_);
    runtime_ = runtime;
    // If a probe was configured before the runtime arrived AND already has
    // an owned texture, bind it now.
    if (probe_enabled_.load(std::memory_order_acquire) && probe_state_.owned_srv.handle != 0) {
        maybe_bind_probe_to_runtime();
    }
}

void ExtractionManager::on_destroy_effect_runtime(reshade::api::effect_runtime* runtime) {
    std::lock_guard lock(mutex_);
    if (runtime != runtime_) return;
    // Clearing the binding before the runtime is destroyed isn't strictly
    // required (ReShade tears down its own bindings), but it keeps our
    // bookkeeping honest.
    probe_binding_active_ = false;
    runtime_ = nullptr;
}

void ExtractionManager::release_semantic(SemanticState& s) {
    auto* dev = device_.load(std::memory_order_acquire);
    if (dev == nullptr) {
        // No device — zero the bookkeeping and abandon (the resources are
        // owned by a now-destroyed device, so the driver has already
        // released them).
        s.owned_texture  = { 0 };
        s.owned_srv      = { 0 };
        s.owned_srv_srgb = { 0 };
        s.source_width = s.source_height = 0;
        s.source_format = reshade::api::format::unknown;
        s.binding_active = false;
        return;
    }
    // Queue destruction for the next on_present. The GPU may still be using
    // these handles for in-flight commands; destroying immediately would
    // be a GPU use-after-free if anything in the prior frame's effect pass
    // is still sampling them. The pending list is drained at frame boundary.
    if (s.owned_texture.handle != 0 || s.owned_srv.handle != 0 || s.owned_srv_srgb.handle != 0) {
        PendingRelease p;
        p.texture        = s.owned_texture;
        p.srv            = s.owned_srv;
        // Only queue srv_srgb if it's actually a distinct handle (not aliased
        // to srv) to avoid a double-destroy.
        p.srv_srgb       = (s.owned_srv_srgb.handle != s.owned_srv.handle) ? s.owned_srv_srgb : reshade::api::resource_view{ 0 };
        p.enqueued_frame = frame_index_.load(std::memory_order_relaxed);
        pending_releases_.push_back(p);
    }
    s.owned_texture  = { 0 };
    s.owned_srv      = { 0 };
    s.owned_srv_srgb = { 0 };
    s.source_width = s.source_height = 0;
    s.source_format = reshade::api::format::unknown;
    // v0.16.10: a freshly-released semantic needs to re-call
    // update_texture_bindings the next time we have a valid copy.
    s.binding_active = false;
}

bool ExtractionManager::ensure_owned_resource(SemanticState& s,
                                              uint32_t width, uint32_t height,
                                              reshade::api::format fmt) {
    auto* dev = device_.load(std::memory_order_acquire);
    if (dev == nullptr) {
        s.last_error = "no active device";
        return false;
    }

    // Already matches? Done.
    if (s.owned_texture.handle != 0 &&
        s.source_width == width &&
        s.source_height == height &&
        s.source_format == fmt) {
        return true;
    }

    // Shape changed — queue old for deferred release, allocate new. The
    // deferred release defends against in-flight GPU work still sampling
    // the old SRV; drain_pending_releases() retires the queue at the next
    // frame boundary.
    if (s.owned_texture.handle != 0) {
        release_semantic(s);
    }

    using namespace reshade::api;
    resource_desc desc(
        width, height, 1, 1, fmt, 1,
        memory_heap::gpu_only,
        resource_usage::copy_dest | resource_usage::shader_resource);

    resource new_tex{ 0 };
    if (!dev->create_resource(desc, nullptr, resource_usage::copy_dest, &new_tex)) {
        s.last_error = std::format("create_resource failed (w={},h={},fmt={})",
                                  width, height, static_cast<uint32_t>(fmt));
        return false;
    }
    s.owned_texture = new_tex;

    resource_view_desc view_desc(fmt);
    resource_view srv{ 0 };
    if (!dev->create_resource_view(new_tex, resource_usage::shader_resource, view_desc, &srv)) {
        s.last_error = "create_resource_view(shader_resource) failed";
        dev->destroy_resource(new_tex);
        s.owned_texture = { 0 };
        return false;
    }
    s.owned_srv = srv;

    // sRGB view: optional. Try to create a typed-sRGB view; if the source
    // format has no sRGB twin (most G-buffer formats), fall back to aliasing
    // the linear view so .fx shaders requesting the sRGB binding still
    // receive valid data. The alias is tracked via handle equality so
    // release_semantic doesn't double-destroy.
    const format srgb_fmt = format_to_default_typed(fmt, 1); // variant=1 → sRGB if available
    resource_view srv_srgb{ 0 };
    if (srgb_fmt != fmt && srgb_fmt != format::unknown) {
        resource_view_desc srgb_desc(srgb_fmt);
        if (!dev->create_resource_view(new_tex, resource_usage::shader_resource, srgb_desc, &srv_srgb)) {
            srv_srgb = srv; // aliasing fallback
        }
    } else {
        srv_srgb = srv;
    }
    s.owned_srv_srgb = srv_srgb;

    s.source_width  = width;
    s.source_height = height;
    s.source_format = fmt;
    s.last_error.clear();
    return true;
}

void ExtractionManager::on_present(uint64_t frame_index) {
    frame_index_.store(frame_index, std::memory_order_release);
    // Drain pending GPU resource releases queued by prior shape-change
    // events. By the time on_present fires, the previous frame's effect
    // pass has retired its texture-binding samples, so destroying the
    // old SRVs now is safe.
    std::lock_guard lock(mutex_);
    drain_pending_releases();
}

void ExtractionManager::drain_pending_releases() {
    // Caller holds mutex_.
    auto* dev = device_.load(std::memory_order_acquire);
    if (dev == nullptr) {
        pending_releases_.clear();
        return;
    }
    for (auto& p : pending_releases_) {
        if (p.srv_srgb.handle != 0) dev->destroy_resource_view(p.srv_srgb);
        if (p.srv.handle != 0)      dev->destroy_resource_view(p.srv);
        if (p.texture.handle != 0)  dev->destroy_resource(p.texture);
    }
    pending_releases_.clear();
}

bool ExtractionManager::on_dispatch(reshade::api::command_list* cmd_list) {
    if (cmd_list == nullptr) return false;
    auto* dev = device_.load(std::memory_order_acquire);
    if (dev == nullptr) return false;

    auto* state = cmd_list->get_private_data<pipeline::CommandListState>();
    if (state == nullptr) return false;
    if (state->active_cs_hash == pipeline::kUnknownHash) return false;

    // O(1) resolution via known_hashes + hash_overrides. The signature
    // matcher updates hash_overrides whenever it promotes a hash to a group,
    // so this path is functionally equivalent to consulting the
    // shader_profile table's resolved_group — but does not pay the O(N)
    // linear scan of find_by_crc().
    const auto resolved = pipeline::resolve_compute(state->active_cs_hash);
    if (resolved == ffxiv::GroupId::None) return false;

    // v0.16.12: shape-based layout discovery. If we don't yet have a
    // promoted layout for this group, scan the compute stage's bindings
    // and feed them to the discoverer. Once promoted, copy the discovered
    // (rp, slot) into the semantic's effective_* fields so the rest of
    // this method picks them up. This runs at most ~30 times per session
    // per semantic (the promotion threshold), then stops.
    if (!layout_discoverer().get(resolved).has_value()) {
        std::vector<ObservedBinding> inv;
        inv.reserve(32);
        constexpr int kComputeStage = 5;
        for (uint32_t rp = 0; rp < pipeline::kMaxRootParams; ++rp) {
            const auto t = state->bound_tables[kComputeStage][rp];
            if (t.handle == 0) continue;
            for (std::size_t slot = 0; slot < 16; ++slot) {
                const auto* d = pipeline::descriptor_tracking::descriptor_tracker()
                                    .lookup(t, slot);
                if (d == nullptr) break;
                if (d->view.handle == 0) continue;
                ObservedBinding b;
                b.root_param = rp;
                b.slot       = static_cast<uint32_t>(slot);
                b.type       = d->type;
                const auto rh = dev->get_resource_from_view(d->view);
                if (rh.handle != 0) {
                    const auto rd = dev->get_resource_desc(rh);
                    if (rd.type == reshade::api::resource_type::texture_2d) {
                        b.format = rd.texture.format;
                        b.width  = rd.texture.width;
                        b.height = rd.texture.height;
                    }
                }
                inv.push_back(b);
            }
        }
        layout_discoverer().observe(resolved, inv, 0, 0,
                                    frame_index_.load(std::memory_order_relaxed));
        // If observation crossed the promotion threshold this call, copy
        // the new (rp, slot) into the matching semantic's effective_*.
        if (auto promoted = layout_discoverer().get(resolved); promoted.has_value()) {
            std::lock_guard lock(mutex_);
            for (std::size_t i = 0; i < std::size(kSemanticTable); ++i) {
                if (kSemanticTable[i].group != resolved) continue;
                semantics_[i].effective_root_param = promoted->root_param;
                semantics_[i].effective_slot       = promoted->slot;
                // Force-rebind on next successful copy in case the SRV
                // address changes when we look up a different slot.
                semantics_[i].binding_active = false;
            }
        }
    }

    // Collect copy work under the lock, issue copy_resource OUTSIDE the lock.
    // ReShade GPU APIs called while holding our mutex risk:
    //   - reentrance deadlocks (if ReShade ever calls back synchronously)
    //   - HTTP-thread starvation (HTTP handlers also acquire mutex_)
    struct CopyItem {
        reshade::api::resource src;
        reshade::api::resource dst;
    };
    std::array<CopyItem, kSemanticCount> work{};
    std::size_t work_count = 0;

    // v0.16.10: also record which semantic-table indices need to be bound
    // to ReShade via update_texture_bindings (post-copy). Binding happens
    // outside the lock alongside the GPU copy calls.
    struct BindItem {
        std::size_t                  semantic_index;
        std::string                  semantic_name;
        reshade::api::resource_view  srv;
        reshade::api::resource_view  srv_srgb;
    };
    std::array<BindItem, kSemanticCount> binds{};
    std::size_t bind_count = 0;
    reshade::api::effect_runtime* rt_snapshot = nullptr;

    {
        std::lock_guard lock(mutex_);
        rt_snapshot = runtime_;
        for (std::size_t i = 0; i < std::size(kSemanticTable); ++i) {
            const auto& cfg = kSemanticTable[i];
            if (!cfg.enabled) continue;
            if (cfg.group != resolved) continue;
            if (cfg.srv_stage < 0 || cfg.srv_slot < 0) continue;

            auto& s = semantics_[i];

            // v0.14 path: resolve the SRV via the descriptor_tracker.
            //   1. cmd_list's bound_tables[stage][root_param] gives the
            //      descriptor_table handle currently bound at that stage.
            //   2. descriptor_tracker().lookup(table, slot) returns the
            //      DescriptorData whose `view` field is the SRV we want.
            const std::size_t stage_idx = static_cast<std::size_t>(cfg.srv_stage);
            if (stage_idx >= state->bound_tables.size()) continue;
            // v0.16.12: effective_* is the live lookup key — initialized
            // from kSemanticTable, optionally overwritten by a layout
            // discovery promotion. Future patches that move the source
            // around update effective_* without any code change here.
            const int eff_rp   = s.effective_root_param;
            const int eff_slot = s.effective_slot;
            if (eff_rp < 0 || eff_slot < 0) continue;
            if (static_cast<std::size_t>(eff_rp) >= state->bound_tables[stage_idx].size()) continue;

            auto table = state->bound_tables[stage_idx][eff_rp];
            const bool is_mv_attempt = (cfg.group == ffxiv::GroupId::MotionVectors);
            if (is_mv_attempt) {
                mv_diag_total_attempts_.fetch_add(1, std::memory_order_relaxed);
            }
            // v0.16.10 fallback: if the effective root_param has no table
            // bound (race or stale promotion), scan all root_params for
            // any populated descriptor at the same slot.
            if (table.handle == 0) {
                for (uint32_t rp = 0; rp < pipeline::kMaxRootParams; ++rp) {
                    if (rp == static_cast<uint32_t>(eff_rp)) continue;
                    const auto t = state->bound_tables[stage_idx][rp];
                    if (t.handle == 0) continue;
                    const auto* d = pipeline::descriptor_tracking::descriptor_tracker()
                                        .lookup(t, static_cast<std::size_t>(eff_slot));
                    if (d != nullptr && d->view.handle != 0) {
                        table = t;
                        break;
                    }
                }
            }
            if (table.handle == 0) {
                s.last_error = std::format(
                    "no descriptor table bound at {} stage (scanned all root_params for slot {})",
                    pipeline::descriptor_tracking::stage_index_name(stage_idx), eff_slot);
                // For MV attempts, capture a one-shot inventory of what
                // IS bound across all root_params + slots at the compute
                // stage — so we can find where the SRV actually lives.
                if (is_mv_attempt && mv_diag_entries_.size() < kMvDiagnosticCap) {
                    MvDiagnosticEntry entry;
                    entry.dispatch_seq = mv_diag_seq_.fetch_add(1, std::memory_order_relaxed);
                    entry.frame        = frame_index_.load(std::memory_order_relaxed);
                    entry.cs_hash      = state->active_cs_hash;
                    for (uint32_t rp = 0; rp < pipeline::kMaxRootParams; ++rp) {
                        const auto t = state->bound_tables[stage_idx][rp];
                        if (t.handle == 0) continue;
                        // Probe slots 0..15 (covers typical FFXIV bind widths)
                        for (std::size_t slot = 0; slot < 16; ++slot) {
                            const auto* d = pipeline::descriptor_tracking::descriptor_tracker()
                                                .lookup(t, slot);
                            if (d == nullptr) break;
                            if (d->view.handle == 0 && d->sampler.handle == 0 && d->buffer.buffer.handle == 0) continue;
                            BindingDescriptor bd;
                            bd.root_param = rp;
                            bd.slot       = static_cast<uint32_t>(slot);
                            bd.type       = d->type;
                            bd.table_id   = t.handle;
                            bd.view_id    = d->view.handle;
                            if (d->view.handle != 0) {
                                const auto rh = dev->get_resource_from_view(d->view);
                                bd.resource_id = rh.handle;
                                if (rh.handle != 0) {
                                    const auto rd = dev->get_resource_desc(rh);
                                    if (rd.type == reshade::api::resource_type::texture_2d) {
                                        bd.format = static_cast<uint32_t>(rd.texture.format);
                                        bd.width  = rd.texture.width;
                                        bd.height = rd.texture.height;
                                    }
                                }
                            }
                            entry.bindings.push_back(std::move(bd));
                        }
                    }
                    mv_diag_entries_.push_back(std::move(entry));
                    mv_diag_total_captured_.fetch_add(1, std::memory_order_relaxed);
                }
                continue;
            }
            const auto* desc = pipeline::descriptor_tracking::descriptor_tracker().lookup(
                table, static_cast<std::size_t>(eff_slot));
            if (desc == nullptr || desc->view.handle == 0) {
                s.last_error = std::format(
                    "no SRV at {} stage root_param {} slot {} (table tracked but slot empty)",
                    pipeline::descriptor_tracking::stage_index_name(stage_idx),
                    eff_rp, eff_slot);
                // Same diagnostic for the "table bound but slot empty" case.
                if (is_mv_attempt && mv_diag_entries_.size() < kMvDiagnosticCap) {
                    MvDiagnosticEntry entry;
                    entry.dispatch_seq = mv_diag_seq_.fetch_add(1, std::memory_order_relaxed);
                    entry.frame        = frame_index_.load(std::memory_order_relaxed);
                    entry.cs_hash      = state->active_cs_hash;
                    for (uint32_t rp = 0; rp < pipeline::kMaxRootParams; ++rp) {
                        const auto t = state->bound_tables[stage_idx][rp];
                        if (t.handle == 0) continue;
                        for (std::size_t slot = 0; slot < 16; ++slot) {
                            const auto* d = pipeline::descriptor_tracking::descriptor_tracker()
                                                .lookup(t, slot);
                            if (d == nullptr) break;
                            if (d->view.handle == 0 && d->sampler.handle == 0 && d->buffer.buffer.handle == 0) continue;
                            BindingDescriptor bd;
                            bd.root_param = rp;
                            bd.slot       = static_cast<uint32_t>(slot);
                            bd.type       = d->type;
                            bd.table_id   = t.handle;
                            bd.view_id    = d->view.handle;
                            if (d->view.handle != 0) {
                                const auto rh = dev->get_resource_from_view(d->view);
                                bd.resource_id = rh.handle;
                                if (rh.handle != 0) {
                                    const auto rd = dev->get_resource_desc(rh);
                                    if (rd.type == reshade::api::resource_type::texture_2d) {
                                        bd.format = static_cast<uint32_t>(rd.texture.format);
                                        bd.width  = rd.texture.width;
                                        bd.height = rd.texture.height;
                                    }
                                }
                            }
                            entry.bindings.push_back(std::move(bd));
                        }
                    }
                    mv_diag_entries_.push_back(std::move(entry));
                    mv_diag_total_captured_.fetch_add(1, std::memory_order_relaxed);
                }
                continue;
            }
            const auto src_resource = dev->get_resource_from_view(desc->view);
            if (src_resource.handle == 0) {
                s.last_error = "get_resource_from_view returned null";
                continue;
            }
            const auto src_desc = dev->get_resource_desc(src_resource);
            if (src_desc.type != reshade::api::resource_type::texture_2d) {
                s.last_error = "source resource is not a 2D texture";
                continue;
            }
            const uint32_t w   = src_desc.texture.width;
            const uint32_t h   = src_desc.texture.height;
            const auto     fmt = src_desc.texture.format;
            if (w == 0 || h == 0 || fmt == reshade::api::format::unknown) {
                s.last_error = "source resource has invalid descriptor";
                continue;
            }
            if (!ensure_owned_resource(s, w, h, fmt)) {
                ++s.skip_format;
                continue;
            }
            work[work_count++] = { src_resource, s.owned_texture };
            ++s.copy_count;
            s.last_copy_frame = frame_index_.load(std::memory_order_relaxed);
            s.last_error.clear();

            // Queue an update_texture_bindings call if this semantic isn't
            // yet bound. After the first successful copy of a fresh owned
            // resource, ReShade needs to know which SRV represents the
            // semantic. Bind once per resource lifecycle; release_semantic
            // clears the flag if we recreate.
            if (!s.binding_active && runtime_ != nullptr) {
                binds[bind_count++] = BindItem{
                    i, s.semantic_name, s.owned_srv, s.owned_srv_srgb
                };
                s.binding_active = true;
            }
        }
    }

    // GPU calls outside the lock.
    for (std::size_t i = 0; i < work_count; ++i) {
        cmd_list->copy_resource(work[i].src, work[i].dst);
    }

    // v0.16.10: expose freshly-copied semantics to ReShade. update_texture_
    // bindings is a stash inside ReShade; calling it from the cmd_list thread
    // (post-copy) is safe and matches REST's pattern. We only call it for
    // semantics whose first copy just happened — subsequent dispatches reuse
    // the same SRV handle and don't need rebinding.
    if (bind_count > 0 && rt_snapshot != nullptr) {
        for (std::size_t i = 0; i < bind_count; ++i) {
            rt_snapshot->update_texture_bindings(
                binds[i].semantic_name.c_str(),
                binds[i].srv,
                binds[i].srv_srgb);
            ::shadingway::logging::info(std::format(
                "extraction: bound '{}' to ReShade (srv=0x{:x}, srgb=0x{:x})",
                binds[i].semantic_name,
                static_cast<unsigned long long>(binds[i].srv.handle),
                static_cast<unsigned long long>(binds[i].srv_srgb.handle)));
        }
    }

    // Probe — if configured for ComputeSRV path, run the same capture flow
    // as the static-table semantics but using the probe's own slot config.
    if (probe_enabled_.load(std::memory_order_acquire)) {
        run_probe_capture(cmd_list, dev, state, resolved, /*for_dispatch=*/true);
    }
    return work_count > 0;
}

bool ExtractionManager::on_draw(reshade::api::command_list* cmd_list) {
    if (cmd_list == nullptr) return false;
    auto* dev = device_.load(std::memory_order_acquire);
    if (dev == nullptr) return false;

    auto* state = cmd_list->get_private_data<pipeline::CommandListState>();
    if (state == nullptr) return false;
    if (state->active_ps_hash == pipeline::kUnknownHash) return false;

    const auto resolved = pipeline::resolve_pixel(state->active_ps_hash);
    if (resolved == ffxiv::GroupId::None) return false;

    bool did_work = false;

    // v0.16.15: static-semantic RT extraction. For each enabled semantic
    // whose group matches AND has rt_index >= 0, the source is the
    // currently-bound MRT slot in state->render_targets[]. We feed a
    // shape observation to LayoutDiscoverer in parallel — promotions
    // overwrite effective_rt_index if the live MRT layout differs from
    // the hardcoded guess.
    did_work |= extract_static_rt_semantics(cmd_list, dev, state, resolved);

    // Lock-free fast path for the probe: most draws bypass the probe entirely.
    if (probe_enabled_.load(std::memory_order_acquire)) {
        did_work |= run_probe_capture(cmd_list, dev, state, resolved, /*for_dispatch=*/false);
    }
    return did_work;
}

bool ExtractionManager::extract_static_rt_semantics(
        reshade::api::command_list* cmd_list,
        reshade::api::device* dev,
        pipeline::CommandListState* state,
        ffxiv::GroupId resolved) {
    // v0.16.17 — draw-side diagnostic capture. Mirrors mv_diagnostic_.
    // For the first kDrawDiagnosticCapPerGroup matched draws of each
    // group, snapshot the full MRT inventory so we can inspect via
    // /api/v1/diagnostics/draw-bindings what's actually bound where.
    // This is how we identify, for example, that "DecalNormals slot=1"
    // is actually a BGRA8 color buffer rather than the canonical
    // decal-normals RGBA16 the semantic name promises.
    draw_diag_total_attempts_.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard lock(mutex_);
        const auto gidx = static_cast<std::size_t>(resolved);
        if (gidx < draw_diag_per_group_count_.size() &&
            draw_diag_per_group_count_[gidx] < kDrawDiagnosticCapPerGroup) {
            DrawDiagnosticEntry entry;
            entry.draw_seq   = draw_diag_seq_.fetch_add(1, std::memory_order_relaxed);
            entry.frame      = frame_index_.load(std::memory_order_relaxed);
            entry.ps_hash    = state->active_ps_hash;
            entry.group_name = ffxiv::group_name(resolved);
            for (uint32_t i = 0; i < state->render_target_count &&
                                  i < state->render_targets.size(); ++i) {
                const auto rtv = state->render_targets[i];
                if (rtv.handle == 0) continue;
                const auto rh = dev->get_resource_from_view(rtv);
                if (rh.handle == 0) continue;
                const auto rd = dev->get_resource_desc(rh);
                if (rd.type != reshade::api::resource_type::texture_2d) continue;
                DrawRtBinding b;
                b.slot        = i;
                b.format      = static_cast<uint32_t>(rd.texture.format);
                b.width       = rd.texture.width;
                b.height      = rd.texture.height;
                // FNV-1a on the raw handles for a stable, ASLR-independent
                // identifier in the API output.
                auto h64 = [](uint64_t v) {
                    uint64_t h = 0xcbf29ce484222325ULL;
                    for (int s = 0; s < 8; ++s) { h ^= (v >> (s * 8)) & 0xff; h *= 0x100000001b3ULL; }
                    return h;
                };
                b.resource_id = h64(rh.handle);
                b.view_id     = h64(rtv.handle);
                entry.rts.push_back(b);
            }
            draw_diag_entries_.push_back(std::move(entry));
            ++draw_diag_per_group_count_[gidx];
            draw_diag_total_captured_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // v0.16.15 shape-discovery observation. Only runs while the discoverer
    // has an unpromoted RT hint for this group (post-promotion the call is
    // a quick early-exit inside the discoverer).
    if (!layout_discoverer().get(resolved).has_value()) {
        std::vector<LayoutDiscoverer::ObservedRenderTarget> inv;
        inv.reserve(8);
        for (uint32_t i = 0; i < state->render_target_count && i < state->render_targets.size(); ++i) {
            const auto rtv = state->render_targets[i];
            if (rtv.handle == 0) continue;
            const auto rh = dev->get_resource_from_view(rtv);
            if (rh.handle == 0) continue;
            const auto rd = dev->get_resource_desc(rh);
            if (rd.type != reshade::api::resource_type::texture_2d) continue;
            LayoutDiscoverer::ObservedRenderTarget rt;
            rt.mrt_slot = i;
            rt.format   = rd.texture.format;
            rt.width    = rd.texture.width;
            rt.height   = rd.texture.height;
            inv.push_back(rt);
        }
        layout_discoverer().observe_render_targets(resolved, inv, 0, 0,
                                                   frame_index_.load(std::memory_order_relaxed));
        // If observation just promoted, copy the discovered MRT slot into
        // the matching semantic's effective_rt_index. Co-located semantics
        // (e.g., MATERIAL shares the Normals group but lives at MRT slot 1,
        // not 0) are protected by the rt_index == promoted->slot guard —
        // discovery only overrides the semantic whose hardcoded position
        // matches the shape's preferred slot. Full per-semantic discovery
        // (so MATERIAL's slot could ALSO be re-learned independently) is a
        // future refactor; for now MATERIAL trusts the hardcoded value.
        if (auto promoted = layout_discoverer().get(resolved); promoted.has_value() &&
            promoted->kind == LayoutKind::RenderTarget) {
            std::lock_guard lock(mutex_);
            for (std::size_t i = 0; i < std::size(kSemanticTable); ++i) {
                if (kSemanticTable[i].group != resolved) continue;
                if (kSemanticTable[i].rt_index < 0)      continue;
                if (kSemanticTable[i].rt_index != promoted->slot) continue;
                semantics_[i].effective_rt_index = promoted->slot;
                semantics_[i].binding_active     = false;
            }
        }
    }

    // Same collect-then-issue pattern as on_dispatch — GPU calls outside
    // the mutex, ReShade calls without the mutex held.
    struct CopyItem { reshade::api::resource src; reshade::api::resource dst; };
    std::array<CopyItem, kSemanticCount> work{};
    std::size_t work_count = 0;
    struct BindItem {
        std::string                  semantic_name;
        reshade::api::resource_view  srv;
        reshade::api::resource_view  srv_srgb;
    };
    std::array<BindItem, kSemanticCount> binds{};
    std::size_t bind_count = 0;
    reshade::api::effect_runtime* rt_snapshot = nullptr;

    {
        std::lock_guard lock(mutex_);
        rt_snapshot = runtime_;
        for (std::size_t i = 0; i < std::size(kSemanticTable); ++i) {
            const auto& cfg = kSemanticTable[i];
            if (!cfg.enabled) continue;
            if (cfg.group != resolved) continue;
            if (cfg.srv_stage != 4) continue;        // pixel stage only
            if (cfg.rt_index < 0) continue;          // RT-path only

            auto& s = semantics_[i];

            // v0.16.16 per-semantic per-frame throttle. The Normals pixel
            // shader fires on EVERY world-object draw — hundreds of times
            // per frame in dense scenes. Each was issuing a 4K RGBA16
            // copy_resource → catastrophic GPU bottleneck (~120 ms/frame
            // measured in Limsa). One copy per frame is all any ReShade
            // consumer needs; the source RT contents don't change between
            // the per-draw rebinds of the same pixel shader within a frame.
            const auto cur_frame = frame_index_.load(std::memory_order_relaxed);
            if (s.last_copy_frame == cur_frame) continue;

            const int eff_rt = s.effective_rt_index;
            if (eff_rt < 0 || eff_rt >= static_cast<int>(state->render_targets.size())) continue;

            const auto rtv = state->render_targets[eff_rt];
            if (rtv.handle == 0) {
                s.last_error = std::format(
                    "no RT bound at MRT slot {}", eff_rt);
                continue;
            }
            const auto src_resource = dev->get_resource_from_view(rtv);
            if (src_resource.handle == 0) { s.last_error = "get_resource_from_view returned null"; continue; }
            const auto src_desc = dev->get_resource_desc(src_resource);
            if (src_desc.type != reshade::api::resource_type::texture_2d) {
                s.last_error = "RT is not a 2D texture";
                continue;
            }
            const uint32_t w = src_desc.texture.width;
            const uint32_t h = src_desc.texture.height;
            const auto     f = src_desc.texture.format;
            if (w == 0 || h == 0 || f == reshade::api::format::unknown) {
                s.last_error = "RT has invalid descriptor";
                continue;
            }
            if (!ensure_owned_resource(s, w, h, f)) { ++s.skip_format; continue; }
            work[work_count++] = { src_resource, s.owned_texture };
            ++s.copy_count;
            s.last_copy_frame = frame_index_.load(std::memory_order_relaxed);
            s.last_error.clear();
            if (!s.binding_active && runtime_ != nullptr) {
                binds[bind_count++] = BindItem{ s.semantic_name, s.owned_srv, s.owned_srv_srgb };
                s.binding_active = true;
            }
        }
    }

    for (std::size_t i = 0; i < work_count; ++i) {
        cmd_list->copy_resource(work[i].src, work[i].dst);
    }
    if (bind_count > 0 && rt_snapshot != nullptr) {
        for (std::size_t i = 0; i < bind_count; ++i) {
            rt_snapshot->update_texture_bindings(
                binds[i].semantic_name.c_str(),
                binds[i].srv,
                binds[i].srv_srgb);
            ::shadingway::logging::info(std::format(
                "extraction: bound '{}' to ReShade (srv=0x{:x}, srgb=0x{:x})",
                binds[i].semantic_name,
                static_cast<unsigned long long>(binds[i].srv.handle),
                static_cast<unsigned long long>(binds[i].srv_srgb.handle)));
        }
    }
    return work_count > 0;
}

bool ExtractionManager::run_probe_capture(reshade::api::command_list* cmd_list,
                                          reshade::api::device* dev,
                                          pipeline::CommandListState* state,
                                          ffxiv::GroupId resolved_group,
                                          bool for_dispatch) {
    reshade::api::resource copy_src{ 0 };
    reshade::api::resource copy_dst{ 0 };

    {
        std::lock_guard lock(mutex_);
        if (!probe_enabled_.load(std::memory_order_acquire)) return false;
        if (probe_config_.source_group != resolved_group) return false;

        // Path/event-kind compatibility check.
        const auto path = probe_config_.path;
        const bool is_pixel_path   = (path == ProbePath::PixelRTV || path == ProbePath::PixelSRV);
        const bool is_compute_path = (path == ProbePath::ComputeSRV);
        if (for_dispatch != is_compute_path)  return false;  // event mismatch
        if (!for_dispatch && !is_pixel_path)  return false;

        // Throttle: one copy per frame per probe.
        const uint64_t this_frame = frame_index_.load(std::memory_order_acquire);
        if (probe_state_.last_copy_frame == this_frame) return false;

        // Resolve the source resource based on the configured path.
        reshade::api::resource_view src_view{ 0 };
        if (path == ProbePath::PixelRTV) {
            const int slot = probe_config_.rt_index;
            if (slot < 0 || static_cast<uint32_t>(slot) >= state->render_targets.size()) return false;
            src_view = state->render_targets[slot];
            if (src_view.handle == 0) {
                probe_state_.last_error = std::format("RT slot {} is null at draw", slot);
                return false;
            }
        } else {
            // PixelSRV (stage=pixel=4) or ComputeSRV (stage=compute=5)
            const std::size_t stage_idx = (path == ProbePath::PixelSRV) ? 4 : 5;
            const int root  = probe_config_.srv_root_param;
            const int slot  = probe_config_.srv_slot;
            if (root < 0 || static_cast<std::size_t>(root) >= state->bound_tables[stage_idx].size()) return false;
            if (slot < 0) return false;
            const auto table = state->bound_tables[stage_idx][root];
            if (table.handle == 0) {
                probe_state_.last_error = std::format(
                    "no descriptor table bound at {} stage root_param {}",
                    pipeline::descriptor_tracking::stage_index_name(stage_idx), root);
                return false;
            }
            const auto* desc = pipeline::descriptor_tracking::descriptor_tracker().lookup(
                table, static_cast<std::size_t>(slot));
            if (desc == nullptr || desc->view.handle == 0) {
                probe_state_.last_error = std::format(
                    "no SRV at {} stage root_param {} slot {}",
                    pipeline::descriptor_tracking::stage_index_name(stage_idx), root, slot);
                return false;
            }
            src_view = desc->view;
        }

        const auto src_resource = dev->get_resource_from_view(src_view);
        if (src_resource.handle == 0) {
            probe_state_.last_error = "get_resource_from_view returned null";
            return false;
        }
        const auto src_desc = dev->get_resource_desc(src_resource);
        if (src_desc.type != reshade::api::resource_type::texture_2d) {
            probe_state_.last_error = "probe source is not a 2D texture";
            return false;
        }
        const uint32_t w = src_desc.texture.width;
        const uint32_t h = src_desc.texture.height;
        const auto     fmt = src_desc.texture.format;
        if (w == 0 || h == 0 || fmt == reshade::api::format::unknown) {
            probe_state_.last_error = "probe source has invalid descriptor";
            return false;
        }
        const bool resource_changed = !(probe_state_.owned_texture.handle != 0 &&
                                        probe_state_.source_width == w &&
                                        probe_state_.source_height == h &&
                                        probe_state_.source_format == fmt);
        if (!ensure_owned_resource(probe_state_, w, h, fmt)) {
            ++probe_state_.skip_format;
            return false;
        }
        if (resource_changed) {
            probe_binding_active_ = false; // re-bind next frame; SRV handle changed
        }
        copy_src = src_resource;
        copy_dst = probe_state_.owned_texture;
        ++probe_state_.copy_count;
        probe_state_.last_copy_frame = this_frame;
        probe_state_.last_error.clear();
        maybe_bind_probe_to_runtime();
    }

    cmd_list->copy_resource(copy_src, copy_dst);
    return true;
}

bool ExtractionManager::configure_probe(const ProbeConfig& cfg) {
    // Validate before touching state. Validation outside the lock is OK —
    // it reads only `cfg` (caller-owned input).
    if (cfg.source_group == ffxiv::GroupId::None) return false;
    if (cfg.semantic_name.empty()) return false;
    if (cfg.semantic_name.size() > kMaxSemanticNameLength) return false;
    if (name_collides_with_static_semantic(cfg.semantic_name)) return false;

    // Path-specific slot validation.
    switch (cfg.path) {
        case ProbePath::PixelRTV:
            if (cfg.rt_index < 0 || cfg.rt_index > 7) return false;
            break;
        case ProbePath::PixelSRV:
        case ProbePath::ComputeSRV:
            if (cfg.srv_slot < 0 || cfg.srv_slot > 127) return false;
            if (cfg.srv_root_param < 0 ||
                static_cast<std::size_t>(cfg.srv_root_param) >= pipeline::kMaxRootParams) return false;
            break;
        default:
            return false;
    }

    std::lock_guard lock(mutex_);
    // If a probe was already bound under a different semantic name, tell
    // ReShade to drop that binding BEFORE we overwrite probe_config_.
    // Failing to do this could leave ReShade holding a pointer into a
    // moved-from std::string. (Defensive: we don't know whether ReShade
    // copies the name internally.)
    if (probe_enabled_.load(std::memory_order_acquire) &&
        runtime_ != nullptr && probe_binding_active_) {
        runtime_->update_texture_bindings(
            probe_config_.semantic_name.c_str(), { 0 }, { 0 });
    }
    // Queue any owned resource for deferred release.
    release_semantic(probe_state_);
    probe_binding_active_ = false;

    probe_config_ = cfg;
    probe_state_  = {};
    // Note: probe_state_.semantic_name stays empty; probe_config_.semantic_name
    // is the canonical display name.
    probe_state_.group    = cfg.source_group;
    probe_state_.srv_slot = (cfg.path == ProbePath::PixelRTV) ? -1 : cfg.srv_slot;
    probe_enabled_.store(true, std::memory_order_release);

    ::shadingway::logging::info(std::format(
        "extraction: probe configured semantic={} group={} path={} rt_idx={} root={} slot={}",
        cfg.semantic_name,
        ffxiv::group_name(cfg.source_group),
        probe_path_name(cfg.path),
        cfg.rt_index, cfg.srv_root_param, cfg.srv_slot));
    return true;
}

void ExtractionManager::clear_probe() {
    std::lock_guard lock(mutex_);
    if (!probe_enabled_.load(std::memory_order_acquire)) return;
    // Tell ReShade to drop the binding so the .fx shader doesn't keep
    // sampling a stale texture after we destroy it.
    if (runtime_ != nullptr && probe_binding_active_) {
        runtime_->update_texture_bindings(
            probe_config_.semantic_name.c_str(),
            { 0 }, { 0 });
    }
    release_semantic(probe_state_);
    probe_enabled_.store(false, std::memory_order_release);
    probe_binding_active_ = false;
    probe_config_ = {};
    ::shadingway::logging::info("extraction: probe cleared");
}

ExtractionManager::ProbeStatus ExtractionManager::probe_status() const {
    std::lock_guard lock(mutex_);
    ProbeStatus s;
    s.enabled        = probe_enabled_.load(std::memory_order_acquire);
    s.config         = probe_config_;
    s.state          = probe_state_;
    s.binding_active = probe_binding_active_;
    return s;
}

void ExtractionManager::maybe_bind_probe_to_runtime() {
    // Caller holds mutex_.
    if (probe_binding_active_) return;
    if (runtime_ == nullptr) return;
    if (probe_state_.owned_srv.handle == 0) return;

    runtime_->update_texture_bindings(
        probe_config_.semantic_name.c_str(),
        probe_state_.owned_srv,
        probe_state_.owned_srv_srgb);
    probe_binding_active_ = true;
    ::shadingway::logging::info(std::format(
        "extraction: probe bound to ReShade semantic {} (src={}x{} fmt={})",
        probe_config_.semantic_name,
        probe_state_.source_width, probe_state_.source_height,
        static_cast<uint32_t>(probe_state_.source_format)));
}

ExtractionManager::Snapshot ExtractionManager::snapshot() const {
    Snapshot snap;
    std::lock_guard lock(mutex_);
    snap.device_active  = (device_.load(std::memory_order_acquire) != nullptr);
    snap.runtime_active = (runtime_ != nullptr);
    snap.current_frame  = frame_index_.load(std::memory_order_relaxed);
    snap.semantic_count = std::size(kSemanticTable);
    for (std::size_t i = 0; i < std::size(kSemanticTable); ++i) {
        snap.semantics[i] = semantics_[i];
    }
    snap.probe.enabled        = probe_enabled_.load(std::memory_order_acquire);
    snap.probe.config         = probe_config_;
    snap.probe.state          = probe_state_;
    snap.probe.binding_active = probe_binding_active_;
    return snap;
}

ExtractionManager::MvDiagnostic ExtractionManager::mv_diagnostic() const {
    MvDiagnostic out;
    out.total_attempts = mv_diag_total_attempts_.load(std::memory_order_relaxed);
    out.total_captured = mv_diag_total_captured_.load(std::memory_order_relaxed);
    std::lock_guard lock(mutex_);
    out.entries = mv_diag_entries_;
    return out;
}

void ExtractionManager::mv_diagnostic_reset() {
    std::lock_guard lock(mutex_);
    mv_diag_entries_.clear();
    mv_diag_total_attempts_.store(0, std::memory_order_relaxed);
    mv_diag_total_captured_.store(0, std::memory_order_relaxed);
    mv_diag_seq_.store(0, std::memory_order_relaxed);
}

ExtractionManager::DrawDiagnostic ExtractionManager::draw_diagnostic() const {
    DrawDiagnostic out;
    out.total_attempts = draw_diag_total_attempts_.load(std::memory_order_relaxed);
    out.total_captured = draw_diag_total_captured_.load(std::memory_order_relaxed);
    std::lock_guard lock(mutex_);
    out.entries = draw_diag_entries_;
    return out;
}

void ExtractionManager::draw_diagnostic_reset() {
    std::lock_guard lock(mutex_);
    draw_diag_entries_.clear();
    draw_diag_per_group_count_.fill(0);
    draw_diag_total_attempts_.store(0, std::memory_order_relaxed);
    draw_diag_total_captured_.store(0, std::memory_order_relaxed);
    draw_diag_seq_.store(0, std::memory_order_relaxed);
}

ExtractionManager& extraction_manager() {
    static ExtractionManager m;
    return m;
}

} // namespace shadingway::extraction
