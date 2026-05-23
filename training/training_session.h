// shadingway/training/training_session.h
//
// User-driven "training mode": the workflow for confirming that every signature
// in the registry actually fires against a real, actively-bound shader in the
// current FFXIV build. The user starts a session, exercises the game (switch
// classes, change zones, open menus, etc.) until every signature has been
// "learned" - defined as ≥1 captured shader matching the predicates AND with
// bind_count ≥ 1. When all signatures are learned, the user finishes and can
// export a "trained bundle" - a shareable JSON snapshot containing:
//
//   - The signature registry contents
//   - Per-signature evidence: exemplar SHA-256s + bind counts at the moment
//     of learning
//   - The FFXIV exe version this was trained against
//   - The shadingway version and capture timestamp
//
// Other users with the same FFXIV version drop the bundle in their game folder
// and load it via the API; they inherit the trained signature library plus
// validation context.

#pragma once

#include "../ffxiv/known_hashes.h"
#include "../pipeline/sha256.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

namespace shadingway::training
{

    enum class SessionState : uint8_t
    {
        Idle,     // never started or reset
        Active,   // training in progress
        Complete, // all signatures learned OR user finished manually
    };

    const char *state_name(SessionState s);

    struct PerSignatureProgress
    {
        std::string signature_name;
        ffxiv::GroupId group = ffxiv::GroupId::None;
        bool learned = false;
        std::size_t matching_count = 0;        // total captured shaders matching this signature
        std::size_t actively_bound_count = 0;  // subset of matching shaders with bind_count >= 1
        pipeline::Sha256Digest exemplar_sha{}; // the shader that "proved" learning (first match with bind_count >= 1)
        uint64_t exemplar_bind_count = 0;
        uint64_t learned_at_us = 0; // when learned_count first hit ≥1
    };

    struct Progress
    {
        SessionState state = SessionState::Idle;
        std::size_t n_learned = 0;
        std::size_t n_total = 0;
        uint64_t started_at_us = 0;
        uint64_t finished_at_us = 0;
        uint64_t last_refreshed_us = 0;
        std::vector<PerSignatureProgress> per_signature;
    };

    class TrainingSession
    {
    public:
        // State transitions. Idempotent: calling start() in Active is a no-op,
        // calling finish() in Idle/Complete is a no-op, etc.
        void start();
        void finish();
        void reset(); // back to Idle, clears all learned state

        // Returns the current snapshot. Forces an internal refresh if the cache
        // is older than kRefreshIntervalMs (default 500ms). Callers can request
        // a force_refresh to get a guaranteed-fresh result.
        Progress snapshot(bool force_refresh = false);

        // Writes a trained bundle to the given path (or auto-named in CWD if
        // nullopt). Returns the absolute path written on success, empty string +
        // error on failure.
        struct ExportResult
        {
            bool ok = false;
            std::string path;
            std::string error;
        };
        ExportResult export_bundle(const std::optional<std::filesystem::path> &dest);

    private:
        static constexpr int kRefreshIntervalMs = 500;

        mutable std::shared_mutex mutex_;
        SessionState state_ = SessionState::Idle;
        uint64_t started_at_us_ = 0;
        uint64_t finished_at_us_ = 0;
        uint64_t last_refreshed_us_ = 0;
        std::vector<PerSignatureProgress> per_signature_;

        // Background refresh thread: while training is Active, refreshes the
        // per-signature progress every ~500ms off the render thread.
        // Heavy signature evaluations against 30K+ captured profiles must NEVER
        // run on the overlay callback path - that's a sure stutter.
        std::thread refresh_thread_;
        std::atomic<bool> refresh_stop_{false};

        void start_background_refresh();
        void stop_background_refresh();

        void refresh_unlocked();
        void auto_complete_if_done_unlocked();
        static uint64_t now_microseconds();
    };

    TrainingSession &training_session();

} // namespace shadingway::training
