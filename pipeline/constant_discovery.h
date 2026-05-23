// shadingway/pipeline/constant_discovery.h
//
// Statistical aggregator for shader constant-buffer layouts. Reads RDEF from
// every classified profile, tallies (cb_slot, offset, size, type) tuples by
// group, and promotes the highest-share tuples to DiscoveredConstant entries
// once they exceed configurable thresholds.
//
// The promoted entries are what gets exposed to ReShade .fx shaders via
// extraction/constant_extraction.cpp's runtime capture + uniform-value push.
//
// Self-healing: a future FFXIV patch that shifts shader CRC32 hashes will
// re-discover the same tuples (HLSL source structure is stable across
// rebuilds) - no manual update required.

#pragma once

#include "../ffxiv/known_hashes.h"
#include "dxbc_rdef.h"
#include "shader_profile.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace shadingway::pipeline
{

    // A specific byte region within a CB, identified by its structural signature.
    // Same (cb_slot, offset, size, var_class, base_type, rows, columns) →
    // same tuple_key across all shaders that reference it.
    struct ConstantTuple
    {
        uint32_t cb_slot = 0;
        uint32_t offset_bytes = 0;
        uint32_t size_bytes = 0;
        CbVarClass var_class = CbVarClass::Scalar;
        CbVarBase base_type = CbVarBase::Unknown;
        uint16_t rows = 0;
        uint16_t columns = 0;

        bool operator==(const ConstantTuple &other) const = default;
    };

    struct ConstantTupleHash
    {
        std::size_t operator()(const ConstantTuple &t) const noexcept
        {
            // FNV-1a over the seven fields packed into a single byte sequence.
            std::size_t h = 0xcbf29ce484222325ULL;
            auto mix = [&](uint64_t v)
            {
                for (int i = 0; i < 8; ++i)
                {
                    h ^= static_cast<uint8_t>((v >> (i * 8)) & 0xff);
                    h *= 0x100000001b3ULL;
                }
            };
            mix(t.cb_slot);
            mix(t.offset_bytes);
            mix(t.size_bytes);
            mix(static_cast<uint64_t>(t.var_class) | (static_cast<uint64_t>(t.base_type) << 8));
            mix((static_cast<uint64_t>(t.rows) << 16) | t.columns);
            return h;
        }
    };

    // A constant that has crossed the promotion thresholds - actively exposed
    // to ReShade as a uniform.
    struct DiscoveredConstant
    {
        std::string canonical_name; // user-facing label (from RDEF name if present, else anonymous)
        ConstantTuple tuple;
        // Promotion evidence
        std::map<ffxiv::GroupId, uint64_t> group_read_counts;
        uint64_t first_promoted_frame = 0;
        double best_group_share = 0.0;
    };

    // Per-tuple aggregated frequency data for the diagnostics view.
    struct FrequencyEntry
    {
        ConstantTuple tuple;
        std::string most_common_name;
        std::map<ffxiv::GroupId, uint64_t> group_counts;
        uint64_t total_count = 0;
    };

    class ConstantDiscovery
    {
    public:
        // Promotion thresholds. Configurable via API in future; defaults are
        // conservative.
        static constexpr double kPromotionThresholdShare = 0.50;  // 50% of a group's shaders must read the tuple
        static constexpr uint64_t kPromotionThresholdReads = 100; // and at least 100 absolute reads
        static constexpr std::size_t kMaxPromoted = 64;           // cap for safety

        // Called after the Dxbc stage finishes parsing each profile's RDEF.
        // Pulls the profile's group + parsed_rdef and tallies its tuples.
        // Cheap: O(number of variables in the shader's CBs).
        void note_profile(const ShaderProfileSnapshot &snap);

        // Triggers the promotion sweep. Walks the frequency table, promotes
        // tuples that cross thresholds. Idempotent - re-running it doesn't
        // duplicate promotions.
        //
        // Returns count of newly promoted entries.
        std::size_t run_promotion_sweep(uint64_t current_frame);

        // User-supplied label for an anonymous tuple (RDEF stripped in release
        // builds). Stored alongside the tuple; promotion uses this label as
        // canonical_name if present.
        bool set_label(const ConstantTuple &tuple, std::string label);

        // Force-promote a tuple even without crossing thresholds. Useful for
        // edge cases where promotion criteria don't trigger but the user knows
        // the tuple is correct.
        bool force_promote(const ConstantTuple &tuple, std::string canonical_name);

        // Manually unpromote a tuple.
        bool demote(const std::string &canonical_name);

        // Snapshots.
        std::vector<DiscoveredConstant> list_promoted() const;
        std::vector<FrequencyEntry> list_frequency_table() const;

        // Reset everything (for clear()/clean-slate).
        void clear();

    private:
        mutable std::mutex mutex_;

        // Frequency table: per tuple, per group, count of reads + the most-common
        // name observed. Names from RDEF are stable per shader, but we count
        // distinct names too so we can canonical-select the most-frequent one.
        struct InternalEntry
        {
            std::map<ffxiv::GroupId, uint64_t> group_counts;
            std::map<std::string, uint64_t> name_counts;
            uint64_t total_count = 0;
        };
        std::unordered_map<ConstantTuple, InternalEntry, ConstantTupleHash> table_;

        // Promoted constants by canonical name.
        std::unordered_map<std::string, DiscoveredConstant> promoted_;

        // User-supplied labels for anonymous tuples (RDEF strings stripped).
        std::unordered_map<ConstantTuple, std::string, ConstantTupleHash> labels_;

        // Group totals - for share calculation. Number of distinct profiles per
        // group that have been note_profile'd.
        std::map<ffxiv::GroupId, uint64_t> group_profile_counts_;

        // Helper: produce the canonical name for a tuple. RDEF name > user label
        // > anonymous deterministic key.
        std::string canonical_name_for(const ConstantTuple &tuple,
                                       const InternalEntry &entry) const;

        static std::string anonymous_key(const ConstantTuple &t);
    };

    ConstantDiscovery &constant_discovery();

} // namespace shadingway::pipeline
