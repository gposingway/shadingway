// shadingway/pipeline/resolution_pipeline.h
//
// Resolution pipeline orchestrator. Owns the three background stage workers
// (Hashing, DxbcParsing, SignatureMatching) and the state machine that
// decides when they're allowed to do work.
//
// Mode transitions:
//   Layer1Only ─(any init_pipeline events seen)→ Settling
//   Settling   ─(after kSettleFrames present events)→
//       if hit_rate >= kSettledHitRatePct → Settled
//       else                              → Discovering
//   Discovering ─(no more handles needing analysis)→ Settled
//   Settled    ─(hit rate drops below kDiscoverHitRatePct)→ Discovering
//
// In Discovering mode the controller calls FrameBudget::grant() once per
// reshade_present, refilling the Hashing stage's token bucket to 5. The
// Hashing worker thread blocks on the budget; it can therefore process at
// most ~5 shaders per frame. The Dxbc and Matching stages have no budget
// (their work is much faster) but their inputs are gated by Hashing's pace.

#pragma once

#include "frame_budget.h"
#include "jobs.h"

#include <atomic>
#include <memory>
#include <optional>

namespace shadingway::pipeline
{

    enum class ResolutionMode : uint8_t
    {
        Layer1Only,  // start state; CRC32-only; no discovery
        Settling,    // observing, not yet decided
        Discovering, // background analysis active (5 / present)
        Settled,     // analysis caught up; hit rate good
    };

    const char *mode_name(ResolutionMode m);

    struct ResolutionStats
    {
        ResolutionMode mode = ResolutionMode::Layer1Only;
        int hit_rate_percent = 0; // rolling window
        std::size_t window_samples = 0;
        uint64_t total_hits = 0;
        uint64_t total_misses = 0;
        std::size_t pending_hashing = 0;
        std::size_t pending_dxbc = 0;
        std::size_t pending_match = 0;
        std::size_t signature_evaluated = 0;
        std::size_t discoveries_this_session = 0; // signature matches that found a new group
    };

    class ResolutionController
    {
    public:
        // Settle window (in present events) before first state decision.
        static constexpr int kSettleFrames = 600;
        // Discovery triggered when hit rate falls below this AND signatures exist
        // to try.
        static constexpr int kDiscoverHitRatePct = 5;
        // Settled threshold once Discovering completes.
        static constexpr int kSettledHitRatePct = 50;
        // Hashing tokens granted per present in Discovering mode.
        static constexpr int kHashingPerFrame = 5;

        void initialize();
        void shutdown();

        // event_router::on_init_pipeline calls this AFTER capture stored the
        // profile. If the shader was static-resolved (CRC32 hit known_hashes),
        // the controller doesn't need to enqueue further work - it just records
        // the static-hit signal.
        void note_capture(bool resolved_by_static);

        // event_router::on_reshade_present: state-machine tick, budget grant.
        void on_present();

        // Bind-time observations: feed the hit-rate rolling window.
        void note_bind_resolved();   // a bind that resolved to a known group
        void note_bind_unresolved(); // a bind whose hash was unknown

        // Status.
        ResolutionMode mode() const;
        ResolutionStats snapshot() const;

        // Manual control: forces a mode override that lasts until cleared.
        // Used by the Training mode UI / API to keep Discovery active even when
        // the auto policy would Settle.
        void force_mode(std::optional<ResolutionMode> forced);
        std::optional<ResolutionMode> forced_mode() const;

        // Stage job accessors (for JobRegistry registration).
        std::shared_ptr<jobs::Job> hashing_job() const;
        std::shared_ptr<jobs::Job> dxbc_job() const;
        std::shared_ptr<jobs::Job> matching_job() const;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

    ResolutionController &resolution_controller();

} // namespace shadingway::pipeline
