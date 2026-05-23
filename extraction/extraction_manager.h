// shadingway/extraction/extraction_manager.h
//
// Engine-data extraction entry point. Owns per-semantic owned textures +
// RTV/SRV pairs and orchestrates the "detect-classified-shader, copy
// source resource, expose to ReShade via update_texture_bindings" flow.
//
// Each shipped semantic (MOTIONVECTORS, NORMALS, MATERIAL, DECALS,
// DECALS_WATER, ALBEDO) is registered in kSemanticTable in the .cpp.
// Compute-stage semantics extract from a tracked SRV at (root_param,
// slot); pixel-stage semantics extract from a bound MRT slot at draw time.

#pragma once

#include "../ffxiv/known_hashes.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <reshade.hpp>
#include <string>
#include <vector>

namespace shadingway::pipeline
{
    struct CommandListState;
}

namespace shadingway::extraction
{

    // Number of static-semantic entries in kSemanticTable. Update in one place;
    // the array types below and the static_assert in the .cpp use this.
    inline constexpr std::size_t kSemanticCount = 6;

    struct SemanticState
    {
        std::string semantic_name; // e.g. "MOTIONVECTORS" (owned; survives copies)
        ffxiv::GroupId group = ffxiv::GroupId::None;
        int srv_slot = -1; // compute SRV slot, when applicable

        // Owned resource (allocated lazily on first successful capture).
        reshade::api::resource owned_texture{0};
        reshade::api::resource_view owned_srv{0};
        reshade::api::resource_view owned_srv_srgb{0};

        // Source descriptor (we re-allocate the owned texture when the source
        // changes shape/format - e.g., user resized the window).
        uint32_t source_width = 0;
        uint32_t source_height = 0;
        reshade::api::format source_format = reshade::api::format::unknown;

        // Stats.
        uint64_t copy_count = 0;
        uint64_t skip_format = 0; // copies skipped because of format/size mismatch we couldn't reconcile
        uint64_t last_copy_frame = 0;
        std::string last_error; // empty if no error

        // True once we've called runtime->update_texture_bindings() for this
        // semantic. Cleared by release_semantic so a recreated resource gets
        // re-bound. Avoids redundant per-dispatch binding calls.
        bool binding_active = false;

        // Effective (root_param, slot) for extraction. Initialized from
        // kSemanticTable at on_init_device; may be overridden by a promotion
        // from LayoutDiscoverer. This is the "primary key" - the
        // shape lookup runs in the background and rewrites these when it
        // promotes a new layout. See docs/PHILOSOPHY.md.
        int effective_root_param = -1;
        int effective_slot = -1;

        // Effective MRT slot for pixel-shader RT extraction (NORMALS /
        // MATERIAL / DECALS / DECALS_WATER / ALBEDO). Same shape-discovery
        // pattern as effective_root_param/slot, but the discovery scans the
        // current_render_targets[] array instead of descriptor tables.
        int effective_rt_index = -1;

        // v0.19 - Per-semantic user-controllable enable. AND-ed with the
        // ExtractionManager's runtime_active flag, so the master ENGINE
        // toggle still halts everything. Defaults to true; UI surfaces this
        // as a green [ON] / gray [OFF] pill in the Buffers section.
        bool enabled = true;
    };

    // Runtime-configurable probe for live RT/SRV discovery (e.g., the
    // albedo-extraction investigation).
    // Independent of the static kSemanticTable: the probe can target any
    // (group, location) pair across three extraction paths. Configured/cleared
    // via the HTTP API; visualized via the docs/probes/albedo_hunt.fx test
    // shader. Once a probe lands a successful copy, extraction_manager calls
    // runtime->update_texture_bindings(semantic_name, srv, srv_srgb) so ReShade
    // .fx shaders can sample it as `texture x : <semantic_name>;`.
    enum class ProbePath : uint8_t
    {
        PixelRTV = 0,   // capture current_rtvs[rt_index] during classified pixel-shader draws
        PixelSRV = 1,   // capture SRV bound at (pixel stage, srv_root_param, srv_slot) during classified pixel-shader draws
        ComputeSRV = 2, // capture SRV bound at (compute stage, srv_root_param, srv_slot) during classified compute dispatches
    };

    // Capture timing within a frame. Multi-RT G-buffer passes clear their
    // RTs at pass start, so the FIRST matching draw of the frame captures
    // cleared state (black). To see the post-write state of the MRT (where
    // environment albedo, etc. actually lands), capture the LAST matching draw
    // of the frame - the same copy slot is overwritten on every match; the
    // final write wins.
    enum class ProbeCaptureMode : uint8_t
    {
        First = 0, // capture once per frame on the first matching draw (default; cheap)
        Last = 1,  // capture on every matching draw; last copy of the frame wins (heavier)
    };

    const char *probe_capture_mode_name(ProbeCaptureMode m);
    std::optional<ProbeCaptureMode> parse_probe_capture_mode(const std::string &s);

    struct ProbeConfig
    {
        std::string semantic_name = "ALBEDO_PROBE";
        ffxiv::GroupId source_group = ffxiv::GroupId::None;
        ProbePath path = ProbePath::PixelRTV;
        ProbeCaptureMode capture_mode = ProbeCaptureMode::First;
        // For path == PixelRTV: rt_index identifies the MRT slot.
        int rt_index = -1;
        // For path == PixelSRV / ComputeSRV: (srv_root_param, srv_slot) identifies
        // the binding within the descriptor table.
        int srv_root_param = 0;
        int srv_slot = -1;
    };

    const char *probe_path_name(ProbePath p);
    std::optional<ProbePath> parse_probe_path(const std::string &s);

    class ExtractionManager
    {
    public:
        // Lifecycle.
        void on_init_device(reshade::api::device *device);
        void on_destroy_device(reshade::api::device *device);
        void on_init_effect_runtime(reshade::api::effect_runtime *runtime);
        void on_destroy_effect_runtime(reshade::api::effect_runtime *runtime);

        // Per-frame.
        void on_present(uint64_t frame_index);

        // Per-dispatch hot path. cmd_list must outlive the call. Returns true if
        // a copy was issued (for diagnostics; not actionable).
        bool on_dispatch(reshade::api::command_list *cmd_list);

        // Per-draw hot path. When the active pixel shader's hash resolves
        // to a configured group, the matching semantic captures
        // current_rtvs[rt_index] for RT-path semantics, and the probe (if
        // configured for PixelRTV) captures its own configured slot.
        bool on_draw(reshade::api::command_list *cmd_list);

        // Per-semantic user enable. AND-ed with runtime_active for hot-path
        // gating. set_semantic_enabled is a no-op when group does not match
        // any tracked semantic.
        void set_semantic_enabled(ffxiv::GroupId group, bool enabled);
        bool is_semantic_enabled(ffxiv::GroupId group) const;

        // Probe API.
        bool configure_probe(const ProbeConfig &cfg);
        void clear_probe();
        struct ProbeStatus
        {
            bool enabled = false;
            ProbeConfig config;
            SemanticState state;
            bool binding_active = false; // update_texture_bindings has been called
        };
        ProbeStatus probe_status() const;

        // Diagnostics snapshot for the API / overlay.
        struct Snapshot
        {
            bool device_active = false;
            bool runtime_active = false;
            uint64_t current_frame = 0;
            std::array<SemanticState, kSemanticCount> semantics{};
            std::size_t semantic_count = 0;
            ProbeStatus probe;
        };
        Snapshot snapshot() const;

        // MV-bindings diagnostic. Captures up to kMvDiagnosticCap one-shot
        // snapshots of "what is actually bound at compute stage during an
        // MV dispatch attempt" so we can debug why MOTIONVECTORS
        // extraction returns no SRV at the configured root_param/slot.
        struct BindingDescriptor
        {
            uint32_t root_param = 0;
            uint32_t slot = 0;
            reshade::api::descriptor_type type = reshade::api::descriptor_type::sampler;
            uint64_t table_id = 0;    // hash of raw handle (no ASLR leak)
            uint64_t view_id = 0;     // hash of raw view handle
            uint64_t resource_id = 0; // hash of underlying resource
            uint32_t format = 0;      // reshade::api::format as uint
            uint32_t width = 0;
            uint32_t height = 0;
        };
        struct MvDiagnosticEntry
        {
            uint64_t dispatch_seq = 0;
            uint64_t frame = 0;
            uint32_t cs_hash = 0;
            std::vector<BindingDescriptor> bindings; // every slot found at compute stage
        };
        struct MvDiagnostic
        {
            uint64_t total_attempts = 0;
            uint64_t total_captured = 0;
            std::vector<MvDiagnosticEntry> entries;
        };

        // Draw-side diagnostic, mirrors the MV one. For each non-MV group
        // classified at draw time, captures up to N snapshots of the full
        // MRT inventory (every non-null state->render_targets slot's
        // underlying resource format + dimensions). Used to identify which
        // MRT slot actually carries the canonical data the semantic name
        // promises (e.g. "is DECALS at slot 1 or somewhere else?"). Exposed
        // at /api/v1/diagnostics/draw-bindings.
        struct DrawRtBinding
        {
            uint32_t slot = 0;
            uint32_t format = 0;
            uint32_t width = 0;
            uint32_t height = 0;
            uint64_t resource_id = 0;
            uint64_t view_id = 0;
        };
        struct DrawDiagnosticEntry
        {
            uint64_t draw_seq = 0;
            uint64_t frame = 0;
            uint32_t ps_hash = 0;
            std::string group_name;
            std::vector<DrawRtBinding> rts;
        };
        struct DrawDiagnostic
        {
            uint64_t total_attempts = 0;
            uint64_t total_captured = 0;
            std::vector<DrawDiagnosticEntry> entries;
        };
        static constexpr std::size_t kDrawDiagnosticCapPerGroup = 5;
        DrawDiagnostic draw_diagnostic() const;
        void draw_diagnostic_reset();
        static constexpr std::size_t kMvDiagnosticCap = 5;
        MvDiagnostic mv_diagnostic() const;
        void mv_diagnostic_reset();

    private:
        void release_semantic(SemanticState &s);
        bool ensure_owned_resource(SemanticState &s,
                                   uint32_t width, uint32_t height,
                                   reshade::api::format fmt);
        // Try to bind probe.state to ReShade as the probe semantic. No-op if
        // runtime is null or already-active for the current (texture, srv) tuple.
        void maybe_bind_probe_to_runtime();

        // Shared probe-capture path used by both on_draw (pixel-shader event) and
        // on_dispatch (compute-shader event). Resolves the source resource from
        // the configured ProbePath (PixelRTV via current_rtvs, PixelSRV /
        // ComputeSRV via the descriptor_tracker), then copies into the probe's
        // owned texture. Caller has already done the group-match check.
        //
        // `for_dispatch` true means the probe must be configured as ComputeSRV;
        // false means PixelRTV or PixelSRV.
        bool run_probe_capture(reshade::api::command_list *cmd_list,
                               reshade::api::device *dev,
                               pipeline::CommandListState *state,
                               ffxiv::GroupId resolved_group,
                               bool for_dispatch);

        // Static-semantic RT extraction. For pixel-shader groups whose
        // kSemanticTable row has rt_index >= 0 and srv_stage == 4, copies
        // the MRT slot's underlying resource into the matching
        // owned texture and binds via update_texture_bindings. LayoutDiscoverer
        // observes the same MRT array in parallel and can override
        // effective_rt_index when its promotion fires.
        bool extract_static_rt_semantics(reshade::api::command_list *cmd_list,
                                         reshade::api::device *dev,
                                         pipeline::CommandListState *state,
                                         ffxiv::GroupId resolved_group);

        // Drain any deferred resource destructions queued by `release_semantic`.
        // Called from on_present once per frame, after the prior frame's effect
        // pass has retired its texture-binding references. Defending against the
        // "shape changed mid-frame; old SRV destroyed; prior in-flight draws
        // still sample it" GPU use-after-free.
        void drain_pending_releases();

        // Pending releases collected during on_dispatch/on_draw when a source RT
        // changes shape/format. Each entry is freed via the corresponding
        // destroy_resource{,_view} on a later on_present.
        struct PendingRelease
        {
            reshade::api::resource texture{0};
            reshade::api::resource_view srv{0};
            reshade::api::resource_view srv_srgb{0};
            uint64_t enqueued_frame = 0;
        };

        mutable std::mutex mutex_;
        // device_ is read on the render thread (on_dispatch, on_draw) outside
        // the lock for the early-out null check. Make it atomic to avoid the
        // data race against on_destroy_device's writes.
        std::atomic<reshade::api::device *> device_{nullptr};
        reshade::api::effect_runtime *runtime_ = nullptr;
        std::atomic<uint64_t> frame_index_{0};
        std::array<SemanticState, kSemanticCount> semantics_{};
        std::vector<PendingRelease> pending_releases_;

        // Probe. `probe_enabled_` is atomic so the render-thread hot path in
        // on_draw can short-circuit without grabbing `mutex_`.
        std::atomic<bool> probe_enabled_{false};
        ProbeConfig probe_config_;
        SemanticState probe_state_;
        bool probe_binding_active_ = false;

        // MV diagnostic storage. Mutations under mutex_; counts are atomic
        // for lock-free fast-path reads.
        std::atomic<uint64_t> mv_diag_total_attempts_{0};
        std::atomic<uint64_t> mv_diag_total_captured_{0};
        std::atomic<uint64_t> mv_diag_seq_{0};
        std::vector<MvDiagnosticEntry> mv_diag_entries_;

        // Draw-side diagnostic, per-group capped at kDrawDiagnosticCapPerGroup.
        // Captures the FIRST N MRT inventories observed for each classified
        // pixel-shader group so the actual
        // layout (which MRT slot has which format) can be inspected after
        // the fact via the HTTP API.
        std::atomic<uint64_t> draw_diag_total_attempts_{0};
        std::atomic<uint64_t> draw_diag_total_captured_{0};
        std::atomic<uint64_t> draw_diag_seq_{0};
        std::vector<DrawDiagnosticEntry> draw_diag_entries_;
        // Per-group capture counter so we cap captures evenly across groups
        // (not "first 5 of whatever fires first").
        std::array<uint32_t, static_cast<std::size_t>(ffxiv::GroupId::Count)>
            draw_diag_per_group_count_{};
    };

    ExtractionManager &extraction_manager();

} // namespace shadingway::extraction
