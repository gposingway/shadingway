// shadingway/pipeline/shader_profile.cpp

#include "pch.h"
#include "shader_profile.h"

#include "../ffxiv/group_signatures.h"
#include "../ffxiv/signature_registry.h"
#include "hash_overrides.h"

#include <algorithm>
#include <chrono>

namespace shadingway::pipeline
{

    namespace
    {
        const auto kStartTime = std::chrono::steady_clock::now();
        uint64_t now_microseconds()
        {
            return std::chrono::duration_cast<std::chrono::microseconds>(
                       std::chrono::steady_clock::now() - kStartTime)
                .count();
        }
    } // namespace

    ShaderProfileSnapshot ShaderProfileTable::to_snapshot(const ShaderProfile &p)
    {
        ShaderProfileSnapshot s;
        s.pipeline_handle = p.pipeline_handle;
        s.crc32 = p.crc32;
        s.is_compute = p.is_compute;
        s.bytecode_size = p.bytecode.size();
        s.bytecode_captured = !p.bytecode.empty();
        s.hashed = p.hashed.load(std::memory_order_acquire);
        s.dxbc_parsed = p.dxbc_parsed.load(std::memory_order_acquire);
        s.signature_evaluated = p.signature_evaluated.load(std::memory_order_acquire);
        s.sha256 = s.hashed ? p.sha256 : Sha256Digest{};
        s.parsed_dxbc = s.dxbc_parsed ? p.parsed_dxbc : ParsedDxbc{};
        s.parsed_rdef = s.dxbc_parsed ? p.parsed_rdef : ParsedRdef{};
        s.resolved_group = p.resolved_group();
        s.first_seen_seq = p.first_seen_seq;
        s.first_seen_timestamp_us = p.first_seen_timestamp_us;
        s.bind_count = p.bind_count.load(std::memory_order_relaxed);
        return s;
    }

    ShaderProfileTable::CaptureResult ShaderProfileTable::on_pipeline_created(
        uint64_t pipeline_handle,
        const uint8_t *code, std::size_t code_size,
        bool is_compute, uint32_t crc32,
        uint64_t first_seen_seq)
    {

        CaptureResult result;
        if (code == nullptr || code_size == 0)
            return result;

        std::unique_lock lock(mutex_);

        // De-dup on handle (FFXIV occasionally registers a handle twice).
        if (by_handle_.contains(pipeline_handle))
        {
            const auto &existing = *by_handle_[pipeline_handle];
            result.created = false;
            result.resolved_group = existing.resolved_group();
            return result;
        }

        auto profile = std::make_unique<ShaderProfile>();
        profile->pipeline_handle = pipeline_handle;
        profile->crc32 = crc32;
        profile->is_compute = is_compute;
        profile->first_seen_seq = first_seen_seq;
        profile->first_seen_timestamp_us = now_microseconds();

        // Bytecode capture, gated by the soft storage cap. If the cap is hit
        // we skip the memcpy and the shader will never be analyzable later.
        const uint64_t current_bytes = bytecode_bytes_stored_.load(std::memory_order_relaxed);
        if (current_bytes + code_size <= kBytecodeStorageCap)
        {
            profile->bytecode.assign(code, code + code_size);
            bytecode_bytes_stored_.fetch_add(code_size, std::memory_order_relaxed);
        }

        // Static CRC32 lookup — the fast Layer-1 path. If we know this hash,
        // group resolution is settled immediately. v0.22.3: the profile
        // STILL flows through hashing + parsing so signature derivation has
        // training data. Only the matcher stage short-circuits via
        // signature_evaluated (set below); hashing and parsing run for all
        // profiles with bytecode.
        const ffxiv::GroupId static_group = is_compute
                                                ? ffxiv::resolve_compute_hash(crc32)
                                                : ffxiv::resolve_pixel_hash(crc32);
        profile->set_resolved_group(static_group);

        if (static_group != ffxiv::GroupId::None)
        {
            result.resolved_by_static = true;
            result.resolved_group = static_group;
            // Trump card for the matcher: we know the answer; don't re-match.
            // But we still want SHA + DXBC parse done so derivation can learn
            // from these profiles.
            profile->signature_evaluated.store(true, std::memory_order_release);
            signature_evaluated_.fetch_add(1, std::memory_order_relaxed);
        }

        // Every profile with bytecode enters the hashing pipeline. The
        // background-worker rate limit (FrameBudget) keeps this from
        // saturating the machine on startup. We do NOT short-circuit
        // hashing/parsing for Layer-1 hits — the work eventually completes,
        // just behind the bytecode-needing-analysis backlog.
        if (!profile->bytecode.empty())
        {
            pending_hashing_.fetch_add(1, std::memory_order_relaxed);
        }

        result.created = true;
        by_handle_.emplace(pipeline_handle, std::move(profile));
        return result;
    }

    ShaderProfileTable::CaptureResult ShaderProfileTable::on_pipeline_created_lite(
        uint64_t pipeline_handle, bool is_compute, uint32_t crc32)
    {

        CaptureResult result;

        std::unique_lock lock(mutex_);

        if (by_handle_.contains(pipeline_handle))
        {
            const auto &existing = *by_handle_[pipeline_handle];
            result.created = false;
            result.resolved_group = existing.resolved_group();
            // resolved_by_static heuristic: existing profile resolved via cache
            // means we already knew it. Treat as "known" for activity tracking.
            result.resolved_by_static = (existing.resolved_group() != ffxiv::GroupId::None);
            return result;
        }

        // Settled-mode capture: minimal profile, no bytecode storage, no SHA/DXBC
        // feed. Just enough state that bind_pipeline → group resolution works.
        auto profile = std::make_unique<ShaderProfile>();
        profile->pipeline_handle = pipeline_handle;
        profile->crc32 = crc32;
        profile->is_compute = is_compute;
        profile->first_seen_timestamp_us = now_microseconds();

        const ffxiv::GroupId static_group = is_compute
                                                ? ffxiv::resolve_compute_hash(crc32)
                                                : ffxiv::resolve_pixel_hash(crc32);
        profile->set_resolved_group(static_group);

        // Mark fully evaluated so the worker stages don't pick this up. In
        // Settled mode the workers should be idle anyway, but this guards
        // against any leftover queued analysis.
        profile->signature_evaluated.store(true, std::memory_order_release);
        if (static_group != ffxiv::GroupId::None)
        {
            result.resolved_by_static = true;
            result.resolved_group = static_group;
            signature_evaluated_.fetch_add(1, std::memory_order_relaxed);
        }

        result.created = true;
        by_handle_.emplace(pipeline_handle, std::move(profile));
        return result;
    }

    void ShaderProfileTable::on_pipeline_destroyed(uint64_t pipeline_handle)
    {
        // Keep profile alive for training-data continuity; only the GAME's
        // handle goes away. The bytecode and analysis results persist for
        // the session.
        std::unique_lock lock(mutex_);
        // No-op: leave the profile. Caller may still want to look it up by
        // SHA-256 / CRC32 / other handles sharing the same bytecode.
        (void)pipeline_handle;
    }

    void ShaderProfileTable::note_bind(uint64_t pipeline_handle)
    {
        std::shared_lock lock(mutex_);
        if (auto it = by_handle_.find(pipeline_handle); it != by_handle_.end())
        {
            it->second->bind_count.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void ShaderProfileTable::note_draw_or_dispatch_for_handle(uint64_t pipeline_handle)
    {
        // currently aliased to bind notes; kept as a separate method for future
        // when we want a finer-grained counter
        note_bind(pipeline_handle);
    }

    void ShaderProfileTable::set_resolved_group_for_handle(uint64_t pipeline_handle, ffxiv::GroupId group)
    {
        std::shared_lock lock(mutex_);
        if (auto it = by_handle_.find(pipeline_handle); it != by_handle_.end())
        {
            it->second->set_resolved_group(group);
        }
    }

    void ShaderProfileTable::set_sha256(uint64_t pipeline_handle, const Sha256Digest &sha)
    {
        std::shared_lock lock(mutex_);
        if (auto it = by_handle_.find(pipeline_handle); it != by_handle_.end())
        {
            it->second->sha256 = sha;
            // Stage 2 → Stage 3 transition. Only count the move if this is the
            // first time hashed flips true (defensive against double-calls).
            const bool prev = it->second->hashed.exchange(true, std::memory_order_acq_rel);
            if (!prev)
            {
                pending_hashing_.fetch_sub(1, std::memory_order_relaxed);
                pending_dxbc_parse_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    void ShaderProfileTable::set_parsed_dxbc(uint64_t pipeline_handle, ParsedDxbc parsed, ParsedRdef rdef)
    {
        std::shared_lock lock(mutex_);
        if (auto it = by_handle_.find(pipeline_handle); it != by_handle_.end())
        {
            it->second->parsed_dxbc = std::move(parsed);
            it->second->parsed_rdef = std::move(rdef);
            // Stage 3 → Stage 4 transition.
            const bool prev = it->second->dxbc_parsed.exchange(true, std::memory_order_acq_rel);
            if (!prev)
            {
                pending_dxbc_parse_.fetch_sub(1, std::memory_order_relaxed);
                // v0.22.3: only enter pending_match if the matcher will
                // actually run. Layer-1-resolved profiles have
                // signature_evaluated=true already (set at capture) and
                // are skipped by handles_needing_match. Without this
                // guard, pending_match_ leaks one count per Layer-1
                // profile that gets parsed.
                if (!it->second->signature_evaluated.load(std::memory_order_acquire)) {
                    pending_match_.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }

    void ShaderProfileTable::mark_signature_evaluated(uint64_t pipeline_handle)
    {
        std::shared_lock lock(mutex_);
        if (auto it = by_handle_.find(pipeline_handle); it != by_handle_.end())
        {
            // Stage 4 → Done transition.
            const bool prev = it->second->signature_evaluated.exchange(true, std::memory_order_acq_rel);
            if (!prev)
            {
                pending_match_.fetch_sub(1, std::memory_order_relaxed);
                signature_evaluated_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    std::optional<ShaderProfileSnapshot> ShaderProfileTable::find_by_handle(uint64_t handle) const
    {
        std::shared_lock lock(mutex_);
        if (auto it = by_handle_.find(handle); it != by_handle_.end())
        {
            return to_snapshot(*it->second);
        }
        return std::nullopt;
    }

    std::optional<ShaderProfileSnapshot> ShaderProfileTable::find_by_crc(uint32_t crc, bool is_compute) const
    {
        std::shared_lock lock(mutex_);
        for (const auto &[h, p] : by_handle_)
        {
            if (p->crc32 == crc && p->is_compute == is_compute)
            {
                return to_snapshot(*p);
            }
        }
        return std::nullopt;
    }

    std::optional<ShaderProfileSnapshot> ShaderProfileTable::find_by_sha(const Sha256Digest &sha) const
    {
        std::shared_lock lock(mutex_);
        for (const auto &[h, p] : by_handle_)
        {
            if (p->hashed.load(std::memory_order_acquire) && p->sha256 == sha)
            {
                return to_snapshot(*p);
            }
        }
        return std::nullopt;
    }

    std::vector<ShaderProfileSnapshot> ShaderProfileTable::find_by_sha_prefix(
        const std::string &hex_prefix, std::size_t limit) const
    {
        std::vector<ShaderProfileSnapshot> out;
        if (hex_prefix.empty())
            return out;
        std::string prefix_lower = hex_prefix;
        std::transform(prefix_lower.begin(), prefix_lower.end(), prefix_lower.begin(),
                       [](unsigned char c)
                       { return static_cast<char>(::tolower(c)); });

        std::shared_lock lock(mutex_);
        for (const auto &[h, p] : by_handle_)
        {
            if (out.size() >= limit)
                break;
            if (!p->hashed.load(std::memory_order_acquire))
                continue;
            const auto hex = to_hex(p->sha256);
            if (hex.compare(0, prefix_lower.size(), prefix_lower) == 0)
            {
                out.push_back(to_snapshot(*p));
            }
        }
        return out;
    }

    std::vector<ShaderProfileSnapshot> ShaderProfileTable::list(
        std::optional<ffxiv::GroupId> group_filter,
        std::size_t limit, std::size_t offset) const
    {
        std::vector<ShaderProfileSnapshot> out;
        std::shared_lock lock(mutex_);
        std::size_t skipped = 0;
        for (const auto &[h, p] : by_handle_)
        {
            if (group_filter.has_value() && p->resolved_group() != *group_filter)
                continue;
            if (skipped < offset)
            {
                ++skipped;
                continue;
            }
            if (out.size() >= limit)
                break;
            out.push_back(to_snapshot(*p));
        }
        return out;
    }

    std::vector<uint64_t> ShaderProfileTable::handles_needing_hashing(std::size_t limit) const
    {
        std::vector<uint64_t> out;
        std::shared_lock lock(mutex_);
        for (const auto &[h, p] : by_handle_)
        {
            if (out.size() >= limit)
                break;
            // v0.22.3: removed signature_evaluated short-circuit (see
            // handles_needing_dxbc_parse for rationale). Layer-1 resolved
            // profiles still need to be hashed so SHA-256 lookups work and
            // so DXBC parsing has its prerequisite.
            if (p->hashed.load(std::memory_order_acquire))
                continue;
            if (p->bytecode.empty())
                continue; // can't hash without bytecode
            out.push_back(h);
        }
        return out;
    }

    std::vector<uint64_t> ShaderProfileTable::handles_needing_dxbc_parse(std::size_t limit) const
    {
        std::vector<uint64_t> out;
        std::shared_lock lock(mutex_);
        for (const auto &[h, p] : by_handle_)
        {
            if (out.size() >= limit)
                break;
            // v0.22.3: removed `signature_evaluated` short-circuit. The prior
            // optimization skipped DXBC parsing for Layer-1 hash-matched
            // profiles to save CPU. But Phase 2 signature derivation needs
            // parsed DXBC as training data — without parsing the Layer-1
            // profiles, derivation has zero members for groups whose seed
            // CRCs still match (UI, MotionVectors, etc.). The matching
            // stage still skips on signature_evaluated, so this only adds
            // parse work, not re-matching.
            if (!p->hashed.load(std::memory_order_acquire))
                continue;
            if (p->dxbc_parsed.load(std::memory_order_acquire))
                continue;
            if (p->bytecode.empty())
                continue;
            out.push_back(h);
        }
        return out;
    }

    std::vector<uint64_t> ShaderProfileTable::handles_needing_match(std::size_t limit) const
    {
        std::vector<uint64_t> out;
        std::shared_lock lock(mutex_);
        for (const auto &[h, p] : by_handle_)
        {
            if (out.size() >= limit)
                break;
            if (p->signature_evaluated.load(std::memory_order_acquire))
                continue;
            if (!p->dxbc_parsed.load(std::memory_order_acquire))
                continue;
            out.push_back(h);
        }
        return out;
    }

    std::vector<uint8_t> ShaderProfileTable::bytecode_for_handle(uint64_t handle) const
    {
        std::shared_lock lock(mutex_);
        if (auto it = by_handle_.find(handle); it != by_handle_.end())
        {
            return it->second->bytecode;
        }
        return {};
    }

    std::vector<uint8_t> ShaderProfileTable::bytecode_for_sha(const Sha256Digest &sha) const
    {
        std::shared_lock lock(mutex_);
        for (const auto &[h, p] : by_handle_)
        {
            if (p->hashed.load(std::memory_order_acquire) && p->sha256 == sha)
            {
                return p->bytecode;
            }
        }
        return {};
    }

    std::optional<ShaderProfileSnapshot> ShaderProfileTable::for_match(uint64_t pipeline_handle) const
    {
        return find_by_handle(pipeline_handle);
    }

    ShaderProfileTable::Stats ShaderProfileTable::stats() const
    {
        // O(1) - read the running atomic counters maintained at each profile
        // state transition. The profile_count read takes a shared lock to be
        // race-free with on_pipeline_created, but it is cheap relative to the
        // O(N) iteration this replaced (32K+ entries / call before).
        Stats s;
        {
            std::shared_lock lock(mutex_);
            s.profile_count = by_handle_.size();
        }
        s.pending_hashing = pending_hashing_.load(std::memory_order_acquire);
        s.pending_dxbc_parse = pending_dxbc_parse_.load(std::memory_order_acquire);
        s.pending_match = pending_match_.load(std::memory_order_acquire);
        s.signature_evaluated = signature_evaluated_.load(std::memory_order_acquire);
        s.bytecode_bytes_stored = bytecode_bytes_stored_.load(std::memory_order_relaxed);
        s.bytecode_storage_cap = kBytecodeStorageCap;
        s.storage_cap_reached = s.bytecode_bytes_stored >= kBytecodeStorageCap;
        return s;
    }

    void ShaderProfileTable::clear()
    {
        std::unique_lock lock(mutex_);
        by_handle_.clear();
        bytecode_bytes_stored_.store(0, std::memory_order_relaxed);
        pending_hashing_.store(0, std::memory_order_relaxed);
        pending_dxbc_parse_.store(0, std::memory_order_relaxed);
        pending_match_.store(0, std::memory_order_relaxed);
        signature_evaluated_.store(0, std::memory_order_relaxed);
    }

    ShaderProfileTable::ReResolveStats ShaderProfileTable::re_resolve_all(bool dry_run, bool bypass_static)
    {
        ReResolveStats stats;
        stats.dry_run = dry_run;
        stats.bypass_static = bypass_static;

        std::vector<uint64_t> all_handles;
        {
            std::shared_lock lock(mutex_);
            all_handles.reserve(by_handle_.size());
            for (const auto &[h, p] : by_handle_)
                all_handles.push_back(h);
        }

        if (!dry_run)
        {
            hash_overrides().clear_all();
        }

        stats.total = all_handles.size();
        for (auto handle : all_handles)
        {
            bool is_compute = false;
            uint32_t crc32 = 0;
            ffxiv::GroupId prev = ffxiv::GroupId::None;
            ShaderProfileSnapshot snap;
            Sha256Digest sha{};
            {
                std::shared_lock lock(mutex_);
                auto it = by_handle_.find(handle);
                if (it == by_handle_.end())
                    continue;
                const auto &p = *it->second;
                is_compute = p.is_compute;
                crc32 = p.crc32;
                prev = p.resolved_group();
                snap = to_snapshot(p);
                sha = p.sha256;
            }

            ffxiv::GroupId next = ffxiv::GroupId::None;
            bool resolved_by_static = false;
            if (!bypass_static)
            {
                next = is_compute ? ffxiv::resolve_compute_hash(crc32)
                                  : ffxiv::resolve_pixel_hash(crc32);
                resolved_by_static = (next != ffxiv::GroupId::None);
            }

            bool resolved_by_signature = false;
            if (next == ffxiv::GroupId::None && snap.dxbc_parsed)
            {
                if (auto match = ffxiv::match_best(snap))
                {
                    next = match->group;
                    resolved_by_signature = true;
                }
            }

            if (!dry_run)
            {
                if (next != prev)
                {
                    std::unique_lock wlock(mutex_);
                    if (auto it = by_handle_.find(handle); it != by_handle_.end())
                    {
                        it->second->set_resolved_group(next);
                    }
                }
                if (resolved_by_signature)
                {
                    hash_overrides().set(crc32, next, is_compute);
                }
            }

            if (resolved_by_static)
                ++stats.resolved_by_static;
            if (resolved_by_signature)
                ++stats.resolved_by_signature;
            if (next == ffxiv::GroupId::None)
                ++stats.still_unmatched;

            const auto prev_idx = static_cast<std::size_t>(prev);
            const auto next_idx = static_cast<std::size_t>(next);
            if (prev_idx < stats.group_prior_count.size())
                ++stats.group_prior_count[prev_idx];
            if (next_idx < stats.group_next_count.size())
                ++stats.group_next_count[next_idx];

            const bool was_resolved = (prev != ffxiv::GroupId::None);
            const bool is_resolved = (next != ffxiv::GroupId::None);
            ResolutionDelta d;
            d.sha = sha;
            d.pipeline_handle = handle;
            d.crc32 = crc32;
            d.is_compute = is_compute;
            d.prior_group = static_cast<int>(prev);
            d.next_group = static_cast<int>(next);

            if (!was_resolved && is_resolved)
            {
                ++stats.newly_matched;
                if (stats.sample_gained.size() < ReResolveStats::kSampleCap)
                    stats.sample_gained.push_back(d);
            }
            else if (was_resolved && !is_resolved)
            {
                ++stats.newly_unmatched;
                if (stats.sample_lost.size() < ReResolveStats::kSampleCap)
                    stats.sample_lost.push_back(d);
            }
            else if (was_resolved && is_resolved && prev != next)
            {
                ++stats.group_changed;
                if (stats.sample_changed.size() < ReResolveStats::kSampleCap)
                    stats.sample_changed.push_back(d);
            }
        }
        return stats;
    }

    ShaderProfileTable &shader_profiles()
    {
        static ShaderProfileTable t;
        return t;
    }

} // namespace shadingway::pipeline
