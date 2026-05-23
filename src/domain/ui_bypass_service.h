// shadingway/src/domain/ui_bypass_service.h
//
// Without this, ReShade's post-processing pipeline runs at the END of
// the frame on the back buffer — which already has the FFXIV HUD/UI
// drawn on top. DoF blurs the HUD; bloom bleeds menus; color grading
// affects on-screen text. The fix: call `runtime->render_effects()`
// ONCE per frame at the moment the first UI shader is about to draw.
// ReShade's effects then process the pre-UI image; the UI draws on
// top, untouched.
//
// Field-validated knobs from v0.22:
//   - Trigger on the UI group (NOT UI_2 — too late in the frame).
//   - Fire BEFORE the draw is recorded on the cmd_list.
//   - Target the UI shader's OWN render target slot 0, NOT the back
//     buffer. FFXIV's subsequent composition lifts our work onto the
//     back buffer naturally.
//   - Resolution gate: only fire when RT 0 is at backbuffer res, so
//     render_effects doesn't latch to a tiny offscreen UI element.
//
// Observability — per-frame digest model. Every UI-classified draw
// updates an accumulator for its frame; the FIRST draw of each frame
// records the trigger context (sha, rt dims/format, decision) and
// subsequent draws just bump per-decision tallies. On a frame
// boundary the digest is flushed into a 1024-entry ring buffer
// (~17 seconds of history at 60Hz). The query surface
// (/api/v1/ui-bypass/observations) supports filtering by decision,
// frame range, format, etc. so we can debug without rebuilding the
// addon.
//
// Cooperative-mode discipline: when REST is detected, default OFF —
// REST owns the bypass; we don't compete. Configuration.ui_bypass_enabled
// is the single source of truth; composition::apply_ui_bypass wires it
// to the atomic flag here and ANDs with the publishing-mode gate.

#pragma once

#include "../infra/sha256.h"
#include "shader.h"

#include <reshade.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace shadingway::domain {

class UiBypassService {
public:
    void on_init_runtime(reshade::api::effect_runtime* rt);
    void on_destroy_runtime(reshade::api::effect_runtime* rt);

    void set_enabled(bool on) { enabled_.store(on, std::memory_order_release); }
    bool enabled() const      { return enabled_.load(std::memory_order_acquire); }

    // Called from reshade_bridge::on_draw on every classified UI draw
    // BEFORE the draw is recorded onto the cmd_list. Decides whether
    // to fire render_effects + updates the per-frame digest.
    void trigger_pre_draw(reshade::api::command_list* cmd_list,
                          ShaderGroup group,
                          uint64_t ps_handle,
                          const ::shadingway::pipeline::Sha256Digest& sha,
                          const reshade::api::resource_view* render_targets,
                          uint32_t render_target_count,
                          uint64_t current_frame);

    enum class Decision : uint8_t {
        Fired               = 0,
        SkippedWrongTarget  = 1,  // RT 0 not at backbuffer resolution
        SkippedAlreadyFired = 2,  // gate already fired this frame
        SkippedNoTarget     = 3,  // RT 0 was null
        SkippedDisabled     = 4,  // service or runtime not ready
    };
    static const char* decision_name(Decision d);

    // One entry per frame that had at least one UI-classified draw.
    // Captures the trigger context for the FIRST UI draw + per-decision
    // tallies for the frame. This is the unit the observation ring
    // stores and the unit the API returns.
    struct FrameDigest {
        uint64_t                              frame                = 0;
        // First UI-classified draw observed this frame:
        uint64_t                              first_pipeline_handle = 0;
        ::shadingway::pipeline::Sha256Digest  first_sha{};
        uint32_t                              first_rt_width        = 0;
        uint32_t                              first_rt_height       = 0;
        uint32_t                              first_rt_format       = 0;
        Decision                              first_decision        = Decision::SkippedDisabled;
        // Per-frame decision tallies:
        uint32_t                              total                 = 0;
        uint32_t                              fired                 = 0;
        uint32_t                              wrong_target          = 0;
        uint32_t                              already_fired         = 0;
        uint32_t                              no_target             = 0;
        uint32_t                              disabled              = 0;
    };

    struct Stats {
        bool        enabled              = false;
        bool        runtime_attached     = false;
        uint64_t    triggers_total       = 0;
        uint64_t    last_trigger_frame   = 0;
        uint32_t    last_target_width    = 0;
        uint32_t    last_target_height   = 0;
        uint64_t    skipped_wrong_target = 0;
        uint32_t    last_skipped_width   = 0;
        uint32_t    last_skipped_height  = 0;
    };
    Stats stats() const;

    // Query parameters for the observation endpoint — filtered at read
    // time so different debugging questions don't require rebuilding
    // the capture path. All filters are AND-ed.
    struct DigestQuery {
        std::size_t      limit            = 64;
        // Inclusive bounds on the frame field. 0 = no lower bound,
        // UINT64_MAX = no upper bound.
        uint64_t         since_frame      = 0;
        uint64_t         until_frame      = UINT64_MAX;
        // If set (non-empty), only frames whose first_decision is in
        // the set are returned. Empty = all decisions.
        std::vector<Decision> first_decision_in;
        // If set (non-zero), only frames whose first_rt_format equals
        // this value are returned.
        uint32_t         format_filter    = 0;
    };
    std::vector<FrameDigest> query_digests(const DigestQuery& q) const;

private:
    static constexpr std::size_t kRingCapacity = 1024;  // ~17 s at 60 Hz

    void flush_digest_unlocked();  // moves working_digest_ → ring_

    std::atomic<bool>                                enabled_{false};
    std::atomic<reshade::api::effect_runtime*>       runtime_{nullptr};
    std::atomic<uint64_t>                            last_trigger_frame_{0};
    std::atomic<uint64_t>                            triggers_total_{0};
    std::atomic<uint64_t>                            last_target_wh_{0};
    std::atomic<uint64_t>                            skipped_wrong_target_{0};
    std::atomic<uint64_t>                            last_skipped_wh_{0};

    // Per-frame digest accumulator + ring. Both guarded by ring_mutex_.
    // working_digest_ is mutated on the render thread on every UI draw;
    // when current_frame != working_digest_.frame we push the old one
    // into the ring and reset.
    mutable std::mutex                               ring_mutex_;
    FrameDigest                                      working_digest_{};
    bool                                             working_digest_valid_ = false;
    std::array<FrameDigest, kRingCapacity>           ring_{};
    std::size_t                                      ring_head_  = 0;
    std::size_t                                      ring_count_ = 0;
};

UiBypassService& ui_bypass_service();

} // namespace shadingway::domain
