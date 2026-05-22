// shadingway/pipeline/hash_overrides.cpp

#include "pch.h"
#include "hash_overrides.h"

#include <vector>

namespace shadingway::pipeline {

void HashOverrides::set(uint32_t hash, ffxiv::GroupId group, bool is_compute) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    (is_compute ? compute_ : pixel_)[hash] = group;
}

void HashOverrides::clear(uint32_t hash, bool is_compute) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    (is_compute ? compute_ : pixel_).erase(hash);
}

void HashOverrides::clear_all() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    pixel_.clear();
    compute_.clear();
}

ffxiv::GroupId HashOverrides::resolve_pixel(uint32_t hash) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    const auto it = pixel_.find(hash);
    return (it == pixel_.end()) ? ffxiv::GroupId::None : it->second;
}

ffxiv::GroupId HashOverrides::resolve_compute(uint32_t hash) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    const auto it = compute_.find(hash);
    return (it == compute_.end()) ? ffxiv::GroupId::None : it->second;
}

std::vector<HashOverrides::Entry> HashOverrides::all() const {
    std::vector<Entry> out;
    std::shared_lock<std::shared_mutex> lock(mutex_);
    out.reserve(pixel_.size() + compute_.size());
    for (const auto& [hash, group] : pixel_)   out.push_back({hash, group, false});
    for (const auto& [hash, group] : compute_) out.push_back({hash, group, true});
    return out;
}

HashOverrides& hash_overrides() {
    static HashOverrides ho;
    return ho;
}

ffxiv::GroupId resolve_pixel(uint32_t hash) {
    if (auto g = hash_overrides().resolve_pixel(hash); g != ffxiv::GroupId::None) return g;
    return ffxiv::resolve_pixel_hash(hash);
}

ffxiv::GroupId resolve_compute(uint32_t hash) {
    if (auto g = hash_overrides().resolve_compute(hash); g != ffxiv::GroupId::None) return g;
    return ffxiv::resolve_compute_hash(hash);
}

} // namespace shadingway::pipeline
