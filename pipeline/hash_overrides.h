// shadingway/pipeline/hash_overrides.h
//
// Runtime-mutable supplement to ffxiv::known_hashes. The instrumentation API
// can promote arbitrary hashes to a group at runtime (POST /api/v1/pipeline/
// promote-hash); we look those up here BEFORE consulting the static table,
// so a promotion always wins over a stale built-in. Used heavily during
// reverse-engineering sessions (Phase 6 albedo hunt etc).
//
// Implementation: a std::shared_mutex-protected map. Mutations rare; lookups
// hot. We hit it once per draw/dispatch only when the static table missed,
// so even an exclusive write doesn't measurably impact frame time.

#pragma once

#include "../ffxiv/known_hashes.h"

#include <cstdint>
#include <shared_mutex>
#include <unordered_map>

namespace shadingway::pipeline {

class HashOverrides {
public:
    void set(uint32_t hash, ffxiv::GroupId group, bool is_compute);
    void clear(uint32_t hash, bool is_compute);
    void clear_all();

    // Returns the override group if any, else GroupId::None. Hot-path safe.
    ffxiv::GroupId resolve_pixel(uint32_t hash) const;
    ffxiv::GroupId resolve_compute(uint32_t hash) const;

    // Diagnostics: snapshot of all current overrides.
    struct Entry { uint32_t hash; ffxiv::GroupId group; bool is_compute; };
    std::vector<Entry> all() const;

private:
    mutable std::shared_mutex mutex_;
    std::unordered_map<uint32_t, ffxiv::GroupId> pixel_;
    std::unordered_map<uint32_t, ffxiv::GroupId> compute_;
};

HashOverrides& hash_overrides();

// Combined resolution: overrides first, then static table.
ffxiv::GroupId resolve_pixel(uint32_t hash);
ffxiv::GroupId resolve_compute(uint32_t hash);

} // namespace shadingway::pipeline
