// shadingway/src/domain/publishing_service.h
//
// Per ADR 0002: the service that captures engine-data from FFXIV's
// render pipeline and binds the captured textures to ReShade so
// community shaders can sample them as `texture x : NORMALS;` etc.
//
// Architecture: one Surface per published semantic (NORMALS,
// MOTIONVECTORS, DECALS, ...) lives in the state_repository. Each
// Surface carries its TextureSource (group + slot + kind) describing
// which game shader's output we want to capture. The service:
//
//   1. on_init_device:      builds the semantic table; nothing else.
//   2. on_init_runtime:     remembers the runtime handle.
//   3. observe_draw:        on each classified pixel-shader draw, checks
//                            which Surfaces target this group; copies the
//                            relevant RT to the Surface's owned texture;
//                            calls update_texture_bindings on first
//                            successful copy.
//   4. on_destroy_runtime:  drops the handle.
//   5. on_destroy_device:   releases owned textures.
//
// Cooperative silence (per ADR 0002 §"Cooperative silence"): when
// Session.publishing_mode == Cooperative, observe_draw skips the
// update_texture_bindings call. Captures still run so the HTTP API
// reflects what would be published.

#pragma once

#include "session.h"
#include "shader.h"
#include "surface.h"

#include <reshade.hpp>

#include <atomic>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace shadingway::domain {

// A render-target binding with its underlying resource descriptor
// pre-resolved at bind time. Replaces the per-draw
//   dev->get_resource_from_view(rtv) + dev->get_resource_desc(res)
// virtuals that v0.30.36 was paying on every classified draw.
//
// reshade_bridge populates one of these per bound RTV inside
// on_bind_render_targets (which fires only when the binding
// changes), and observe_draw / trigger_pre_draw consume the cached
// fields without going back to the device.
struct BoundRt {
    reshade::api::resource_view view{};
    reshade::api::resource      resource{};
    uint32_t                    width         = 0;
    uint32_t                    height        = 0;
    reshade::api::format        format        = reshade::api::format::unknown;
    bool                        is_texture_2d = false;
};

class PublishingService {
public:
    // ── Lifecycle ────────────────────────────────────────────────────

    // Build the semantic table + register Surfaces in the repository.
    // Called once at addon load.
    void initialize();

    void on_init_device(reshade::api::device* dev);
    void on_destroy_device(reshade::api::device* dev);
    void on_init_runtime(reshade::api::effect_runtime* rt);
    void on_destroy_runtime(reshade::api::effect_runtime* rt);

    // ── Hot path ─────────────────────────────────────────────────────

    // Called from reshade_bridge::on_draw for every draw that the
    // ClassificationService can classify. `bound_rts` carries the
    // currently-bound render targets WITH their underlying resource
    // descriptors pre-resolved (see BoundRt above) — populated by
    // bind_render_targets event, cached on CmdListState.
    //
    // No-ops cheaply when:
    //   - publishing_mode == Disabled
    //   - no Surface targets this group
    //   - runtime not yet attached
    void observe_draw(reshade::api::command_list* cmd_list,
                      ShaderGroup current_group,
                      uint64_t source_pipeline_handle,
                      const ::shadingway::pipeline::Sha256Digest& source_sha,
                      const BoundRt* bound_rts,
                      uint32_t bound_rt_count);

    // Compute-path capture. Called from reshade_bridge::on_dispatch
    // for every dispatch the ClassificationService can classify. The
    // UAV array is the per-cmd_list compute-stage UAV binding snapshot
    // maintained by the bridge via push_descriptors. Iterates the
    // semantic table for entries whose `cs_uav_slot >= 0`, copies the
    // bound UAV's underlying resource, and publishes the SRV. The copy
    // is recorded BEFORE the dispatch on the GPU timeline, so we
    // capture frame N-1's data (invisible at 60Hz).
    void observe_dispatch(reshade::api::command_list* cmd_list,
                          ShaderGroup current_group,
                          uint64_t source_pipeline_handle,
                          const ::shadingway::pipeline::Sha256Digest& source_sha,
                          const reshade::api::resource_view* uavs,
                          uint32_t uav_count);

    // Refresh cached backbuffer dimensions from the runtime. Cheap
    // (single virtual call). Called once per present from reshade_bridge.
    void refresh_backbuffer_size();

    // v0.30.39: flush all pending captures recorded during this frame's
    // observe_draw events. Hooked at reshade_begin_effects so the
    // copies land BEFORE ReShade samples our SRVs for effect rendering.
    // Issues exactly ONE copy_resource per semantic that recorded a
    // pending source this frame, validates the source resource is
    // still alive and shape-matches, and publishes the binding on
    // first successful flush. cmd_list comes from the event payload.
    //
    // NOTE: FFXIV is DX11-only — copy_resource has implicit barriers
    // and tolerates source resources in render_target or shader_resource
    // states. If Shadingway is ever ported to DX12/Vulkan, wrap with
    // explicit barrier(...) transitions for both source (→copy_source
    // → restore) and dest (→copy_dest → shader_resource).
    void flush_deferred_captures(reshade::api::command_list* cmd_list,
                                  uint64_t flushing_frame);

    // Read accessors for the cached swap-chain state. Dimensions and
    // format stay around as informational diagnostics; the load-
    // bearing gate for UiBypassService is is_back_buffer(handle) —
    // resource-handle equality is HDR-proof (format/dims can collide
    // between back buffer and HDR intermediates that happen to use
    // the same RGBA16F shape).
    uint32_t backbuffer_width()  const { return backbuffer_width_.load(std::memory_order_acquire); }
    uint32_t backbuffer_height() const { return backbuffer_height_.load(std::memory_order_acquire); }
    reshade::api::format backbuffer_format() const {
        return static_cast<reshade::api::format>(
            backbuffer_format_.load(std::memory_order_acquire));
    }

    // True iff `handle` matches any of the swap chain's back-buffer
    // resource handles cached at the most recent present. Cost: up to
    // kMaxBackBuffers atomic loads (typically 2-3 — DXGI flip-discard
    // double/triple buffering). Lock-free.
    bool is_back_buffer(uint64_t handle) const;

    // Set the cached publishing-mode mirror. Called from
    // composition::apply_publishing_mode whenever the session-level
    // publishing mode changes. observe_draw/observe_dispatch read this
    // atomic on every classified event instead of copying the Session
    // struct under the repository mutex.
    void set_publishing_mode(PublishingMode mode);

    // Release every owned texture and unbind all SRVs from ReShade.
    // Next valid observe_draw re-allocates and re-publishes. Used by
    // /api/v1/publishing/reset to recover from a stale surface state.
    // Returns the number of surfaces that were unbound.
    std::size_t reset_all();

    // Same as reset_all but for a single semantic. Used after a live
    // override of the semantic table so the surface re-locks against
    // the new target on the next valid observe. Returns false if the
    // semantic name doesn't exist.
    bool reset_one(const std::string& semantic_name);

    // Live override of a semantic table entry. Any non-nullopt field
    // replaces the corresponding field on the matching entry. Returns
    // false if no entry matches `semantic_name`. The caller is
    // expected to also call reset_one(semantic_name) so the surface
    // re-locks against the new target on the next valid observe.
    //
    // Powers POST /api/v1/publishing/semantic — live tuning of which
    // group / RT slot / format each surface captures from, with no
    // rebuild. Bring an in-game probe up, twiddle the override, watch
    // the texture change.
    struct SemanticOverride {
        std::optional<ShaderGroup>           source_group;
        std::optional<int>                   rt_index;          // -1 = clear (don't use pixel path)
        std::optional<int>                   cs_uav_slot;       // -1 = clear (don't use compute path)
        std::optional<reshade::api::format>  preferred_format;  // unknown = clear (any format ok)
    };
    bool override_semantic(const std::string& semantic_name,
                           const SemanticOverride& ov);

    // Returns a copy of the current semantic table (for the API GET).
    struct SemanticEntryView {
        std::string  name;
        std::string  source_group;
        int          rt_index;
        int          cs_uav_slot;
        uint32_t     preferred_format;  // 0 = unknown / any
    };
    std::vector<SemanticEntryView> semantic_table() const;

    // Ask ReShade to recompile every effect on the next frame. Cheap
    // borrow of our cached runtime handle for /api/v1/control/
    // reload-effects so we don't need a separate runtime registry.
    // Returns false if no runtime is attached.
    bool request_reload_effects();

    // ── Diagnostics ──────────────────────────────────────────────────

    struct Stats {
        std::size_t surface_count            = 0;
        uint64_t    total_copies             = 0;
        uint64_t    total_bindings_published = 0;
        uint64_t    skipped_size_mismatch    = 0;
        uint64_t    skipped_shape_mismatch   = 0;
        uint32_t    backbuffer_width         = 0;
        uint32_t    backbuffer_height        = 0;
        uint32_t    backbuffer_format        = 0;
        bool        runtime_attached         = false;
    };
    Stats stats() const;

    // Per-surface live state snapshot. Walks owned_ under the lock
    // and copies just the counters + binding info — the data that
    // used to be maintained on the Surface aggregate via per-draw
    // mutate_surface(). Called by the API/overlay at their refresh
    // rate (not per draw) to merge with the Surface aggregate's
    // immutable identity fields (name, texture_source). Replaces
    // the per-classified-draw repo-mutex acquisition from v0.30.14.
    struct SurfaceSnapshot {
        bool        bound                = false;
        uint64_t    copy_count           = 0;
        uint64_t    last_capture_frame   = 0;
        uint64_t    reshade_resource_id  = 0;  // hashed handle
        uint64_t    skipped_shape_mismatch = 0;
        // Locked shape — what the surface's first capture pinned us
        // to. Subsequent draws with a different (w,h,format) hit
        // skipped_shape_mismatch instead of reallocating. If a
        // surface's capture count is suspiciously low, this tells
        // you whether the lock landed on a useful format or not.
        uint32_t    locked_width         = 0;
        uint32_t    locked_height        = 0;
        uint32_t    locked_format        = 0;  // reshade::api::format as uint32_t
        std::string last_error;
    };
    std::unordered_map<std::string, SurfaceSnapshot> surface_snapshots() const;

private:
    // The semantic table: one entry per published Surface.
    //
    // Each entry has exactly one source: either a pixel-shader render
    // target slot (`rt_index >= 0`) OR a compute-shader UAV slot
    // (`cs_uav_slot >= 0`). The other field stays at -1.
    //
    // `preferred_format` filters by DXGI format BEFORE the shape lock:
    // if set (!= format::unknown), observe_draw/observe_dispatch skips
    // any source RT/UAV whose format doesn't match. Without this, an
    // over-permissive Layer-2 signature could lock the owned texture
    // to a non-canonical format on its first hit — exactly what
    // happened to NORMALS in v0.30.16 when a depth-prepass-style
    // RGBA16F draw landed first instead of the canonical BGRA8
    // G-buffer write. The lock then rejected every "real" draw.
    struct SemanticEntry {
        std::string             name;             // "NORMALS", "MATERIAL", etc.
        ShaderGroup             source_group;
        int                     rt_index;          // pixel-RT capture (-1 = N/A)
        int                     cs_uav_slot;       // compute-UAV capture (-1 = N/A)
        reshade::api::format    preferred_format = reshade::api::format::unknown;
    };

    static std::vector<SemanticEntry> default_semantic_table();

    // Owned-texture state per semantic. Allocated lazily on first
    // successful capture; re-allocated when source shape changes.
    struct OwnedTexture {
        reshade::api::resource      texture     {0};
        reshade::api::resource_view srv         {0};
        reshade::api::resource_view srv_srgb    {0};
        uint32_t                    src_width   = 0;
        uint32_t                    src_height  = 0;
        reshade::api::format        src_format  = reshade::api::format::unknown;
        bool                        bound       = false; // update_texture_bindings called
        uint64_t                    copy_count  = 0;
        uint64_t                    last_capture_frame = 0;
        // Per-surface tally of source draws skipped because the source
        // RT's (w,h,format) didn't match the locked owned-texture
        // shape. Surfaced via SurfaceSnapshot so we can spot a surface
        // that locked itself to a non-canonical format on first hit.
        uint64_t                    skipped_shape_mismatch = 0;
        std::string                 last_error;
        // v0.30.39: deferred capture — observe_draw RECORDS the latest
        // qualifying source resource for this frame instead of calling
        // copy_resource immediately. flush_deferred_captures() (hooked
        // at reshade_begin_effects) does ONE copy_resource per semantic
        // per frame using the most recently recorded source. Drops GPU
        // bandwidth from ~252 copies/frame to ~4 at 4K (FFXIV's
        // DecalNormals 5-RT pass fires ~63 times/frame). Last-wins
        // matches v0.30.32+ visual qualification which ran under the
        // every-draw-overwrites regime.
        reshade::api::resource      pending_source {0};
        uint64_t                    pending_frame  = 0;
    };

    // Ensure owned-texture matches source shape; allocate/realloc as
    // needed. Returns true on success. Caller holds mutex_.
    bool ensure_owned_unlocked(OwnedTexture& owned,
                                uint32_t width, uint32_t height,
                                reshade::api::format format);
    void release_owned_unlocked(OwnedTexture& owned);

    mutable std::mutex                              mutex_;
    std::atomic<reshade::api::device*>              device_  {nullptr};
    std::atomic<reshade::api::effect_runtime*>      runtime_ {nullptr};

    std::vector<SemanticEntry>                      table_;
    std::unordered_map<std::string, OwnedTexture>   owned_;       // by semantic name
    std::atomic<uint64_t>                           copies_total_      {0};
    std::atomic<uint64_t>                           bindings_published_{0};

    // Backbuffer resolution gate. Many Normals-group draws hit RTs of
    // wildly different sizes (shadow maps, reflection captures, scaled
    // passes…). Without gating we ping-pong the owned texture every
    // frame and re-call update_texture_bindings hundreds of times per
    // second. Capturing ONLY draws that match the swap-chain resolution
    // gives community shaders the screen-resolution buffer they expect.
    // Refreshed on present (cheap query). 0 = not yet known → skip
    // gating until we do.
    std::atomic<uint32_t>                           backbuffer_width_  {0};
    std::atomic<uint32_t>                           backbuffer_height_ {0};
    // reshade::api::format encoded as uint32_t so atomic works
    // cleanly. Cached alongside dimensions; refreshed once per
    // present. format::unknown == 0.
    std::atomic<uint32_t>                           backbuffer_format_ {0};

    // Swap chain back-buffer resource handles. DXGI flip-discard
    // typically uses 2-3 buffers; 4 covers triple buffering plus
    // headroom. Refreshed once per present alongside dims/format.
    static constexpr std::size_t                    kMaxBackBuffers = 4;
    std::atomic<uint64_t>                           backbuffer_handles_[kMaxBackBuffers]{};
    std::atomic<uint32_t>                           backbuffer_count_  {0};
    std::atomic<uint64_t>                           skipped_size_mismatch_  {0};
    std::atomic<uint64_t>                           skipped_shape_mismatch_ {0};

    // Atomic mirror of Session.publishing_mode. Set from composition::
    // apply_publishing_mode whenever the session-level mode changes.
    // observe_draw/observe_dispatch consult this on every classified
    // event to skip work in Disabled mode and gate update_texture_
    // bindings in Cooperative mode — replaces the per-draw Session
    // copy under the repository mutex.
    std::atomic<PublishingMode>                     publishing_mode_mirror_{PublishingMode::Disabled};

    // Per-group first-dispatch diagnostic log gate. Once a compute
    // group has been seen at observe_dispatch, we log its full UAV
    // slot map once and never again.
    std::set<ShaderGroup>                           dispatch_logged_groups_;
};

PublishingService& publishing_service();

} // namespace shadingway::domain
