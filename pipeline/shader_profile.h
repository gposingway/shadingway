// shadingway/pipeline/shader_profile.h
//
// Process-wide table of per-shader profiles. **Lazy mode** since the
// resolution-pipeline refactor:
//
//   At init_pipeline (synchronous, render thread), we capture only the
//   lightweight identifiers - bytecode copy, CRC32, is_compute, first-seen
//   sequence. SHA-256 / DXBC parse / signature match are NOT computed at
//   capture time. They are populated lazily by the pipeline stage jobs
//   (Hashing → DxbcParsing → SignatureMatching) running in the background,
//   rate-limited by FrameBudget tokens granted on reshade_present.
//
// Keying: profile is keyed by `pipeline_handle`. SHA-256 dedup is best-
// effort once the Hashing stage has run (handles with identical bytecode
// resolve to the same SHA-256 string; the API can group them).
//
// The `analyzed_*` atomic flags tell each stage which shaders are still
// pending its work, and let readers safely test the validity of the lazy
// fields (sha256, parsed_dxbc) before consuming them.

#pragma once

#include "../ffxiv/known_hashes.h"
#include "dxbc.h"
#include "dxbc_rdef.h"
#include "sha256.h"

#include <atomic>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace shadingway::pipeline
{

    struct ShaderProfile
    {
        uint64_t pipeline_handle = 0;
        uint32_t crc32 = 0;
        bool is_compute = false;
        std::vector<uint8_t> bytecode; // copied at capture; persists for analysis
        uint64_t first_seen_seq = 0;
        uint64_t first_seen_timestamp_us = 0;

        // Initially set by the static CRC32 lookup at capture time; may be
        // updated by Stage 4 (signature matcher) once signatures are evaluated.
        std::atomic<int> resolved_group_value{static_cast<int>(ffxiv::GroupId::None)};

        // Lazy fields. Valid only when the corresponding analyzed_* flag is set.
        Sha256Digest sha256{};
        ParsedDxbc parsed_dxbc{};
        ParsedRdef parsed_rdef{}; // v0.15 - populated alongside parsed_dxbc by the Dxbc stage worker

        // Per-stage completion flags. Set by the stage worker once it finishes
        // its slice of work for this profile. Stages downstream check these.
        std::atomic<bool> hashed{false};
        std::atomic<bool> dxbc_parsed{false};
        std::atomic<bool> signature_evaluated{false};

        // Runtime stats.
        std::atomic<uint64_t> bind_count{0};

        ffxiv::GroupId resolved_group() const
        {
            return static_cast<ffxiv::GroupId>(resolved_group_value.load(std::memory_order_relaxed));
        }
        void set_resolved_group(ffxiv::GroupId g)
        {
            resolved_group_value.store(static_cast<int>(g), std::memory_order_relaxed);
        }

        ShaderProfile() = default;
        ShaderProfile(const ShaderProfile &) = delete;
        ShaderProfile &operator=(const ShaderProfile &) = delete;
    };

    // Plain-data snapshot for cross-thread consumption (JSON serialization etc).
    struct ShaderProfileSnapshot
    {
        uint64_t pipeline_handle = 0;
        Sha256Digest sha256{}; // zero until hashed
        uint32_t crc32 = 0;
        bool is_compute = false;
        std::size_t bytecode_size = 0;
        bool bytecode_captured = false;
        bool hashed = false;
        bool dxbc_parsed = false;
        bool signature_evaluated = false;
        ParsedDxbc parsed_dxbc{};
        ParsedRdef parsed_rdef{}; // v0.15 - valid when dxbc_parsed is true
        ffxiv::GroupId resolved_group = ffxiv::GroupId::None;
        uint64_t first_seen_seq = 0;
        uint64_t first_seen_timestamp_us = 0;
        uint64_t bind_count = 0;
    };

    class ShaderProfileTable
    {
    public:
        // Soft cap on total bytecode memory stored. Lazy mode means most profiles
        // still carry full bytecode (needed by downstream stages), so the cap
        // value still applies as before.
        static constexpr uint64_t kBytecodeStorageCap = 1024ULL * 1024ULL * 1024ULL; // 1 GB

        // Stage 1: lightweight capture from event_router::on_init_pipeline.
        // Stores bytecode + CRC32; tries static known_hashes for an immediate
        // group assignment; does NOT compute SHA-256 / parse DXBC / match
        // signatures. Returns true if a NEW profile was created (caller can
        // enqueue to the Hashing stage when this returns true and no static
        // match was found).
        struct CaptureResult
        {
            bool created = false;            // new profile (not a duplicate handle)
            bool resolved_by_static = false; // CRC32 hit the static table
            ffxiv::GroupId resolved_group = ffxiv::GroupId::None;
        };
        CaptureResult on_pipeline_created(uint64_t pipeline_handle,
                                          const uint8_t *code, std::size_t code_size,
                                          bool is_compute, uint32_t crc32,
                                          uint64_t first_seen_seq);

        // v0.16.7: feather-touch capture used in Settled state. Skips bytecode
        // memcpy + SHA/DXBC/signature feeds + first_seen_seq tracking. ONLY
        // does CRC32 → known_hashes static lookup and stashes a minimal profile
        // (handle, hash, group) so bind_pipeline can resolve. ~5-10× cheaper
        // than the full capture path.
        CaptureResult on_pipeline_created_lite(uint64_t pipeline_handle,
                                               bool is_compute, uint32_t crc32);

        void on_pipeline_destroyed(uint64_t pipeline_handle);

        // Bind/draw observation.
        void note_bind(uint64_t pipeline_handle);
        void note_draw_or_dispatch_for_handle(uint64_t pipeline_handle);

        // Override the resolved_group for a profile (used by Stage 4 to record
        // a signature match).
        void set_resolved_group_for_handle(uint64_t pipeline_handle, ffxiv::GroupId group);

        // Stage-by-stage: mutate the lazy fields under shared lock (safe because
        // each field has its own atomic flag).
        void set_sha256(uint64_t pipeline_handle, const Sha256Digest &sha);
        // v0.15: stores both ParsedDxbc (ISGN/OSGN) AND ParsedRdef (resource
        // definitions). One mutation, one flag flip - RDEF is part of the same
        // DXBC walk so it lands here.
        void set_parsed_dxbc(uint64_t pipeline_handle, ParsedDxbc parsed, ParsedRdef rdef);
        void mark_signature_evaluated(uint64_t pipeline_handle);

        // --- Read API ---

        std::optional<ShaderProfileSnapshot> find_by_handle(uint64_t pipeline_handle) const;
        std::optional<ShaderProfileSnapshot> find_by_crc(uint32_t crc32, bool is_compute) const;
        std::optional<ShaderProfileSnapshot> find_by_sha(const Sha256Digest &sha) const;
        std::vector<ShaderProfileSnapshot> find_by_sha_prefix(const std::string &hex_prefix, std::size_t limit) const;

        std::vector<ShaderProfileSnapshot> list(std::optional<ffxiv::GroupId> group_filter,
                                                std::size_t limit,
                                                std::size_t offset) const;

        // Returns up to `limit` profiles that still need the given stage:
        //  - need_hashing:    !hashed
        //  - need_dxbc_parse: hashed && !dxbc_parsed
        //  - need_match:      dxbc_parsed && !signature_evaluated
        std::vector<uint64_t> handles_needing_hashing(std::size_t limit) const;
        std::vector<uint64_t> handles_needing_dxbc_parse(std::size_t limit) const;
        std::vector<uint64_t> handles_needing_match(std::size_t limit) const;

        // Direct access to bytecode (copy). Empty if handle unknown.
        std::vector<uint8_t> bytecode_for_handle(uint64_t pipeline_handle) const;
        std::vector<uint8_t> bytecode_for_sha(const Sha256Digest &sha) const;

        // Direct read of the parsed DXBC + sha (used by Stage 4's match).
        std::optional<ShaderProfileSnapshot> for_match(uint64_t pipeline_handle) const;

        struct Stats
        {
            std::size_t profile_count = 0; // total profiles in table
            std::size_t pending_hashing = 0;
            std::size_t pending_dxbc_parse = 0;
            std::size_t pending_match = 0;
            std::size_t signature_evaluated = 0; // fully analyzed
            uint64_t bytecode_bytes_stored = 0;
            uint64_t bytecode_storage_cap = kBytecodeStorageCap;
            bool storage_cap_reached = false;
        };
        Stats stats() const;

        // Drop everything (used by tests / reset). Not for production hot path.
        void clear();

        // Re-classification pass - for each profile, re-run static + signature
        // resolution. Used by the legacy "re-resolve" job. Returns counts.
        // Behavior preserves the rich diff stats from the v0.9 fidelity-test
        // mode (dry_run / bypass_static flags).
        struct ResolutionDelta
        {
            Sha256Digest sha;
            uint64_t pipeline_handle;
            uint32_t crc32;
            bool is_compute;
            int prior_group;
            int next_group;
        };
        struct ReResolveStats
        {
            std::size_t total = 0;
            std::size_t resolved_by_static = 0;
            std::size_t resolved_by_signature = 0;
            std::size_t still_unmatched = 0;
            std::size_t newly_matched = 0;
            std::size_t newly_unmatched = 0;
            std::size_t group_changed = 0;
            bool dry_run = false;
            bool bypass_static = false;
            std::array<std::size_t, 32> group_prior_count{};
            std::array<std::size_t, 32> group_next_count{};
            std::vector<ResolutionDelta> sample_lost;
            std::vector<ResolutionDelta> sample_gained;
            std::vector<ResolutionDelta> sample_changed;
            static constexpr std::size_t kSampleCap = 50;
        };
        ReResolveStats re_resolve_all(bool dry_run = false, bool bypass_static = false);

    private:
        static ShaderProfileSnapshot to_snapshot(const ShaderProfile &p);

        mutable std::shared_mutex mutex_;
        std::unordered_map<uint64_t, std::unique_ptr<ShaderProfile>> by_handle_;
        std::atomic<uint64_t> bytecode_bytes_stored_{0};

        // Running counters for stats(). Maintained as profiles transition
        // through Hashing → DxbcParsing → SignatureMatching so stats() can read
        // four atomics instead of iterating every profile each call. With 32K+
        // profiles this turns an O(N) scan into O(1).
        std::atomic<std::size_t> pending_hashing_{0};
        std::atomic<std::size_t> pending_dxbc_parse_{0};
        std::atomic<std::size_t> pending_match_{0};
        std::atomic<std::size_t> signature_evaluated_{0};
    };

    // Process-wide singleton.
    ShaderProfileTable &shader_profiles();

} // namespace shadingway::pipeline
