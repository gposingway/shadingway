// shadingway/pipeline/constant_discovery.cpp

#include "pch.h"
#include "constant_discovery.h"

#include "../core/activity_controller.h"
#include "../core/logging.h"

#include <algorithm>
#include <format>

namespace shadingway::pipeline
{

    void ConstantDiscovery::note_profile(const ShaderProfileSnapshot &snap)
    {
        // v0.16.7 short-circuit: in Settled, no new constants will be promoted
        // - we already have what we need. Drop the work + lock entirely.
        if (::shadingway::core::activity_controller().is_settled())
            return;

        if (!snap.dxbc_parsed)
            return; // RDEF arrives with DXBC parse
        if (snap.resolved_group == ffxiv::GroupId::None)
            return;
        if (snap.parsed_rdef.constant_buffers.empty())
            return;

        std::lock_guard lock(mutex_);
        ++group_profile_counts_[snap.resolved_group];

        for (const auto &cb : snap.parsed_rdef.constant_buffers)
        {
            for (const auto &v : cb.variables)
            {
                // Skip variables with unrecognized types - discovery only useful
                // for known numeric primitives.
                if (v.base_type == CbVarBase::Unknown)
                    continue;
                if (v.var_class == CbVarClass::StructOpaque)
                    continue;

                ConstantTuple key{};
                key.cb_slot = cb.bind_point;
                key.offset_bytes = v.start_offset_bytes;
                key.size_bytes = v.size_bytes;
                key.var_class = v.var_class;
                key.base_type = v.base_type;
                key.rows = v.rows;
                key.columns = v.columns;

                auto &e = table_[key];
                ++e.group_counts[snap.resolved_group];
                ++e.total_count;
                if (!v.name.empty())
                    ++e.name_counts[v.name];
            }
        }
    }

    std::string ConstantDiscovery::canonical_name_for(const ConstantTuple &tuple,
                                                      const InternalEntry &entry) const
    {
        // 1. Most-common RDEF name wins.
        if (!entry.name_counts.empty())
        {
            auto best = entry.name_counts.begin();
            for (auto it = std::next(best); it != entry.name_counts.end(); ++it)
            {
                if (it->second > best->second)
                    best = it;
            }
            return best->first;
        }
        // 2. User-supplied label for this anonymous tuple.
        if (auto it = labels_.find(tuple); it != labels_.end())
            return it->second;
        // 3. Deterministic anonymous key.
        return anonymous_key(tuple);
    }

    std::string ConstantDiscovery::anonymous_key(const ConstantTuple &t)
    {
        return std::format("cb{}_off{:x}_{}x{}{}",
                           t.cb_slot, t.offset_bytes,
                           static_cast<int>(t.rows), static_cast<int>(t.columns),
                           cb_var_base_name(t.base_type));
    }

    std::size_t ConstantDiscovery::run_promotion_sweep(uint64_t current_frame)
    {
        std::lock_guard lock(mutex_);
        std::size_t promoted_now = 0;

        for (const auto &[tuple, entry] : table_)
        {
            if (promoted_.size() >= kMaxPromoted)
                break;

            // Compute best group-share.
            double best_share = 0.0;
            for (const auto &[group, count] : entry.group_counts)
            {
                auto total_it = group_profile_counts_.find(group);
                if (total_it == group_profile_counts_.end() || total_it->second == 0)
                    continue;
                const double share = double(count) / double(total_it->second);
                if (share > best_share)
                    best_share = share;
            }

            if (best_share < kPromotionThresholdShare)
                continue;
            if (entry.total_count < kPromotionThresholdReads)
                continue;

            const auto name = canonical_name_for(tuple, entry);
            if (promoted_.contains(name))
                continue;

            DiscoveredConstant dc;
            dc.canonical_name = name;
            dc.tuple = tuple;
            dc.group_read_counts = entry.group_counts;
            dc.first_promoted_frame = current_frame;
            dc.best_group_share = best_share;
            promoted_.emplace(name, std::move(dc));
            ++promoted_now;

            ::shadingway::logging::info(std::format(
                "constant_discovery: promoted '{}' (cb={} off={} {}x{} {} share={:.2f} reads={})",
                name, tuple.cb_slot, tuple.offset_bytes,
                tuple.rows, tuple.columns,
                cb_var_base_name(tuple.base_type),
                best_share, entry.total_count));

            // Tell the activity controller a constant was just promoted - this
            // resets its quiet-constants window so promotion to Settled has to
            // wait at least kQuietConstantsFrames further frames.
            ::shadingway::core::activity_controller().note_constant_promoted();
        }
        return promoted_now;
    }

    bool ConstantDiscovery::set_label(const ConstantTuple &tuple, std::string label)
    {
        if (label.empty())
            return false;
        std::lock_guard lock(mutex_);
        labels_[tuple] = std::move(label);
        return true;
    }

    bool ConstantDiscovery::force_promote(const ConstantTuple &tuple, std::string canonical_name)
    {
        if (canonical_name.empty())
            return false;
        std::lock_guard lock(mutex_);
        if (promoted_.size() >= kMaxPromoted)
            return false;
        if (promoted_.contains(canonical_name))
            return false;
        DiscoveredConstant dc;
        dc.canonical_name = canonical_name;
        dc.tuple = tuple;
        auto it = table_.find(tuple);
        if (it != table_.end())
        {
            dc.group_read_counts = it->second.group_counts;
            dc.best_group_share = 1.0; // force = certain
        }
        promoted_.emplace(std::move(canonical_name), std::move(dc));
        return true;
    }

    bool ConstantDiscovery::demote(const std::string &canonical_name)
    {
        std::lock_guard lock(mutex_);
        return promoted_.erase(canonical_name) > 0;
    }

    std::vector<DiscoveredConstant> ConstantDiscovery::list_promoted() const
    {
        std::lock_guard lock(mutex_);
        std::vector<DiscoveredConstant> out;
        out.reserve(promoted_.size());
        for (const auto &[n, dc] : promoted_)
            out.push_back(dc);
        return out;
    }

    std::vector<FrequencyEntry> ConstantDiscovery::list_frequency_table() const
    {
        std::lock_guard lock(mutex_);
        std::vector<FrequencyEntry> out;
        out.reserve(table_.size());
        for (const auto &[tuple, entry] : table_)
        {
            FrequencyEntry fe;
            fe.tuple = tuple;
            fe.total_count = entry.total_count;
            fe.most_common_name = canonical_name_for(tuple, entry);
            fe.group_counts = entry.group_counts;
            out.push_back(std::move(fe));
        }
        std::sort(out.begin(), out.end(), [](const FrequencyEntry &a, const FrequencyEntry &b)
                  { return a.total_count > b.total_count; });
        return out;
    }

    void ConstantDiscovery::clear()
    {
        std::lock_guard lock(mutex_);
        table_.clear();
        promoted_.clear();
        labels_.clear();
        group_profile_counts_.clear();
    }

    ConstantDiscovery &constant_discovery()
    {
        static ConstantDiscovery d;
        return d;
    }

} // namespace shadingway::pipeline
