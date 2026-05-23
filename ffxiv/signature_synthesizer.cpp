// shadingway/ffxiv/signature_synthesizer.cpp

#include "pch.h"
#include "signature_synthesizer.h"

#include "seed_loader.h"
#include "signature_registry.h"
#include "../core/logging.h"
#include "../pipeline/shader_profile.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace shadingway::ffxiv {

namespace {

// Convert a hash list from the seed map to a vector of profile snapshots
// (skipping unresolved entries). The seed walk only returns hashes whose
// profile has parsed DXBC.
std::vector<pipeline::ShaderProfileSnapshot> gather_seed_profiles(
    const std::unordered_map<uint32_t, GroupId>& seed_map,
    GroupId target,
    bool is_compute_seed,
    bool require_bind_count) {

    std::vector<pipeline::ShaderProfileSnapshot> out;
    for (const auto& [hash, g] : seed_map) {
        if (g != target) continue;
        const auto p = pipeline::shader_profiles().find_by_crc(hash, is_compute_seed);
        if (!p.has_value()) continue;
        if (!p->dxbc_parsed || !p->parsed_dxbc.valid) continue;
        if (require_bind_count && p->bind_count == 0) continue;
        out.push_back(*p);
    }
    return out;
}

// Per-output-register consensus extraction. For each register index that
// every member writes to, decide the consensus semantic_name + component
// mask + component_type. Sentinels (-1, Unknown, "") used when consensus
// fails — the predicate stays in the signature but matches anything in
// that field.
struct OutputRegisterFeature {
    std::string                     semantic_name; // empty = no consensus
    int                             register_index = -1;
    int                             component_mask = -1;
    pipeline::DxbcComponentType     component_type = pipeline::DxbcComponentType::Unknown;
    std::size_t                     seen_in = 0; // member count
};

// Aggregate output features across members. The result is a map from
// register_index → feature consensus.
std::map<int, OutputRegisterFeature> aggregate_outputs(
    const std::vector<pipeline::ShaderProfileSnapshot>& members) {

    std::map<int, OutputRegisterFeature> per_reg;
    for (const auto& m : members) {
        for (const auto& o : m.parsed_dxbc.outputs) {
            auto& f = per_reg[static_cast<int>(o.register_index)];
            f.register_index = static_cast<int>(o.register_index);
            f.seen_in += 1;
            if (f.semantic_name.empty()) f.semantic_name = o.semantic_name;
            else if (f.semantic_name != o.semantic_name) f.semantic_name = ""; // disagreement
            // Component mask: bitwise-AND across members (the intersection
            // of "always written" components). If all members agree on
            // mask, we get that mask; if they differ, AND yields the
            // overlap.
            if (f.component_mask == -1) f.component_mask = o.component_mask;
            else                         f.component_mask &= o.component_mask;
            // Component type: agreement check
            if (f.component_type == pipeline::DxbcComponentType::Unknown)
                f.component_type = o.component_type;
            else if (f.component_type != o.component_type)
                f.component_type = pipeline::DxbcComponentType::Unknown;
        }
    }
    return per_reg;
}

// Same for inputs. Input matching is by semantic name only (we don't
// constrain register or mask — input layout varies more across shaders
// than outputs).
struct InputRegisterFeature {
    std::string                     semantic_name;
    int                             register_index = -1;
    std::size_t                     seen_in = 0;
};

std::map<int, InputRegisterFeature> aggregate_inputs(
    const std::vector<pipeline::ShaderProfileSnapshot>& members) {

    std::map<int, InputRegisterFeature> per_reg;
    for (const auto& m : members) {
        for (const auto& i : m.parsed_dxbc.inputs) {
            auto& f = per_reg[static_cast<int>(i.register_index)];
            f.register_index = static_cast<int>(i.register_index);
            f.seen_in += 1;
            if (f.semantic_name.empty()) f.semantic_name = i.semantic_name;
            else if (f.semantic_name != i.semantic_name) f.semantic_name = "";
        }
    }
    return per_reg;
}

GroupSignature derive_signature_for(
    GroupId target,
    const std::vector<pipeline::ShaderProfileSnapshot>& members,
    const DerivationConfig& cfg) {

    GroupSignature sig;
    sig.group = target;
    sig.name = std::string("auto:") + group_name(target);
    sig.rationale = std::format(
        "Auto-derived from {} seed members; predicates intersect what they have in common.",
        members.size());
    sig.confidence = 110; // slightly above hand-tuned default so derived wins ties

    // Shader type — unanimous among members?
    bool any_pixel = false;
    bool any_compute = false;
    for (const auto& m : members) {
        if (m.is_compute) any_compute = true;
        else              any_pixel   = true;
    }
    if (any_pixel && !any_compute)      sig.shader_type = ShaderTypeRequirement::Pixel;
    else if (any_compute && !any_pixel) sig.shader_type = ShaderTypeRequirement::Compute;
    else                                sig.shader_type = ShaderTypeRequirement::Any;

    // Output count: exact if all members agree, else min/max range
    std::vector<std::size_t> out_counts;
    out_counts.reserve(members.size());
    for (const auto& m : members) out_counts.push_back(m.parsed_dxbc.outputs.size());
    const auto [min_out_it, max_out_it] = std::minmax_element(out_counts.begin(), out_counts.end());
    if (*min_out_it == *max_out_it) {
        sig.exact_output_count = *min_out_it;
    } else {
        sig.min_output_count = *min_out_it;
        sig.max_output_count = *max_out_it;
    }

    // Input count: min only — over-tight max bound on inputs trips
    // future patches easily, and there's little gain from upper bounds.
    std::vector<std::size_t> in_counts;
    in_counts.reserve(members.size());
    for (const auto& m : members) in_counts.push_back(m.parsed_dxbc.inputs.size());
    if (!in_counts.empty()) {
        sig.min_input_count = *std::min_element(in_counts.begin(), in_counts.end());
    }

    // Bytecode size range with tolerance buffer.
    std::vector<std::size_t> sizes;
    sizes.reserve(members.size());
    for (const auto& m : members) sizes.push_back(m.bytecode_size);
    if (!sizes.empty()) {
        const auto [smin_it, smax_it] = std::minmax_element(sizes.begin(), sizes.end());
        const double tol = cfg.bytecode_size_tolerance;
        sig.min_bytecode_size = static_cast<std::size_t>(static_cast<double>(*smin_it) * (1.0 - tol));
        sig.max_bytecode_size = static_cast<std::size_t>(static_cast<double>(*smax_it) * (1.0 + tol));
    }

    // Output predicates — for every register present in ALL members,
    // emit an OutputPredicate. -1 / Unknown / "" sentinels for fields
    // without consensus.
    const auto out_features = aggregate_outputs(members);
    for (const auto& [reg, f] : out_features) {
        if (f.seen_in != members.size()) continue; // not every member writes here
        OutputPredicate p;
        p.register_index = reg;
        if (!f.semantic_name.empty()) p.semantic_name = f.semantic_name;
        // Use the AND-intersected mask; -1 means "any" (kept that way if
        // members disagreed on which components are written).
        if (f.component_mask != 0) p.component_mask = f.component_mask;
        p.component_type = f.component_type;
        p.label = std::format("RT{}", reg);
        sig.required_outputs.push_back(std::move(p));
    }

    // Input predicates — only emit for inputs present in ALL members
    // AND where the semantic name agrees. Inputs are noisier than
    // outputs; over-aggressive predicates here generate false negatives
    // when future shaders add/remove TEXCOORDs.
    const auto in_features = aggregate_inputs(members);
    for (const auto& [reg, f] : in_features) {
        if (f.seen_in != members.size()) continue;
        if (f.semantic_name.empty()) continue; // disagreement
        InputPredicate p;
        p.register_index = reg;
        p.semantic_name = f.semantic_name;
        p.label = std::format("Input register {}", reg);
        sig.required_inputs.push_back(std::move(p));
    }

    return sig;
}

// Map every seed hash to its group (pixel + compute combined) so we can
// classify cross-validation hits as conflict/wild/etc.
struct SeedIndex {
    std::unordered_map<uint32_t, GroupId> pixel;
    std::unordered_map<uint32_t, GroupId> compute;

    GroupId resolve(uint32_t crc32, bool is_compute) const {
        const auto& m = is_compute ? compute : pixel;
        const auto it = m.find(crc32);
        return (it == m.end()) ? GroupId::None : it->second;
    }
};

void cross_validate(DerivationResult& r,
                    const std::vector<pipeline::ShaderProfileSnapshot>& members,
                    const SeedIndex& seed,
                    const DerivationConfig& cfg) {

    // Indexed members by crc32 + is_compute for fast "is this a member"
    // checks.
    std::unordered_set<uint64_t> member_keys; // (is_compute << 32) | crc32
    auto member_key = [](uint32_t crc, bool is_compute) {
        return (static_cast<uint64_t>(is_compute ? 1u : 0u) << 32) | crc;
    };
    member_keys.reserve(members.size() * 2);
    for (const auto& m : members) member_keys.insert(member_key(m.crc32, m.is_compute));

    auto make_sample = [](const pipeline::ShaderProfileSnapshot& p) {
        DerivationSampleShader s;
        s.sha256        = pipeline::to_hex(p.sha256);
        s.crc32         = p.crc32;
        s.is_compute    = p.is_compute;
        s.bytecode_size = p.bytecode_size;
        s.actual_group  = group_name(p.resolved_group);
        return s;
    };

    // Walk the full profile table.
    constexpr std::size_t kPageSize = 4096;
    std::size_t offset = 0;
    while (true) {
        const auto page = pipeline::shader_profiles().list(std::nullopt, kPageSize, offset);
        if (page.empty()) break;
        for (const auto& snap : page) {
            if (!snap.dxbc_parsed || !snap.parsed_dxbc.valid) continue;

            const auto attempt = evaluate_signature(snap, r.candidate);
            const bool is_member = member_keys.count(member_key(snap.crc32, snap.is_compute)) > 0;
            const auto seed_group = seed.resolve(snap.crc32, snap.is_compute);

            if (is_member) {
                if (attempt.matched) ++r.true_positives;
                else {
                    ++r.false_negatives;
                    if (r.false_negative_samples.size() < cfg.sample_cap)
                        r.false_negative_samples.push_back(make_sample(snap));
                }
                continue;
            }

            if (!attempt.matched) continue;

            // Matched, not a member. Classify by seed membership.
            if (seed_group != GroupId::None && seed_group != r.group) {
                ++r.conflict_positives;
                if (r.conflict_positive_samples.size() < cfg.sample_cap)
                    r.conflict_positive_samples.push_back(make_sample(snap));
            } else {
                ++r.wild_positives;
                if (r.wild_positive_samples.size() < cfg.sample_cap)
                    r.wild_positive_samples.push_back(make_sample(snap));
            }
        }
        if (page.size() < kPageSize) break;
        offset += kPageSize;
    }

    // Compute confidence.
    //
    //   base       = true_positives / seed_members_parsed
    //   conflict   = conflict_positives count — pure cost, no mitigation
    //
    // We treat each conflict as costing 0.02 confidence (50 conflicts
    // brings any signature below 0.0). Misses are absorbed into the base
    // rate. Wild positives are NOT penalized — they may be true
    // generalizations.
    const float base = r.seed_members_parsed > 0
        ? static_cast<float>(r.true_positives) / static_cast<float>(r.seed_members_parsed)
        : 0.0f;
    const float conflict_penalty = static_cast<float>(r.conflict_positives) * 0.02f;
    r.confidence = std::clamp(base - conflict_penalty, 0.0f, 1.0f);

    r.acceptable = (r.confidence >= cfg.acceptance_threshold)
                && (r.conflict_positives == 0)
                && (r.true_positives == r.seed_members_parsed);
}

} // namespace

std::vector<DerivationResult> derive_signatures(const DerivationConfig& cfg) {
    SeedIndex idx;
    idx.pixel   = known_pixel_hashes();    // value copy (cheap; few hundred entries)
    idx.compute = known_compute_hashes();

    // Set of groups present in either seed map.
    std::unordered_set<int> groups_with_seed;
    for (const auto& [_, g] : idx.pixel)   groups_with_seed.insert(static_cast<int>(g));
    for (const auto& [_, g] : idx.compute) groups_with_seed.insert(static_cast<int>(g));

    std::vector<DerivationResult> out;
    out.reserve(groups_with_seed.size());

    for (int g_int : groups_with_seed) {
        const auto g = static_cast<GroupId>(g_int);
        if (g == GroupId::None) continue;

        // Members live in either map (pixel groups can't have compute
        // members and vice versa under the current seed format; we pull
        // from whichever map has them).
        auto members = gather_seed_profiles(idx.pixel, g, /*is_compute_seed=*/false,
                                            cfg.require_bind_count);
        bool seed_is_compute = false;
        if (members.empty()) {
            members = gather_seed_profiles(idx.compute, g, true, cfg.require_bind_count);
            seed_is_compute = true;
        }

        // Count seed members (regardless of parse status) for stat
        // reporting.
        std::size_t seed_count = 0;
        for (const auto& [_, gg] : (seed_is_compute ? idx.compute : idx.pixel))
            if (gg == g) ++seed_count;

        DerivationResult r;
        r.group                 = g;
        r.seed_members          = seed_count;
        r.seed_members_parsed   = members.size();

        if (members.size() < cfg.min_members_for_derivation) {
            r.candidate.group = g;
            r.candidate.name  = std::string("auto:") + group_name(g);
            r.notes = std::format(
                "Skipped: only {} parsed member profiles (need >= {}).",
                members.size(), cfg.min_members_for_derivation);
            out.push_back(std::move(r));
            continue;
        }

        r.candidate = derive_signature_for(g, members, cfg);
        cross_validate(r, members, idx, cfg);

        r.notes = std::format(
            "true_pos={} miss={} conflict={} wild={} confidence={:.2f}{}",
            r.true_positives, r.false_negatives, r.conflict_positives, r.wild_positives,
            r.confidence, r.acceptable ? " [acceptable]" : " [needs review]");

        out.push_back(std::move(r));
    }

    return out;
}

std::size_t install_derived(const std::vector<DerivationResult>& results) {
    std::size_t installed = 0;
    for (const auto& r : results) {
        if (!r.acceptable) continue;
        // Replace if a signature with the same name already exists.
        const auto existing = signature_registry().find(r.candidate.name);
        bool ok = false;
        if (existing.has_value()) {
            ok = signature_registry().update(r.candidate.name, r.candidate);
        } else {
            ok = signature_registry().add(r.candidate);
        }
        if (ok) ++installed;
    }
    if (installed > 0) {
        ::shadingway::logging::info(std::format(
            "signature_synthesizer: installed {} derived signature(s)", installed));
    }
    return installed;
}

} // namespace shadingway::ffxiv
