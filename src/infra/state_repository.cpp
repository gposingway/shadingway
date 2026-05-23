#include "pch.h"
// shadingway/src/infra/state_repository.cpp

#include "state_repository.h"

#include "logging.h"
#include "sha256.h"

#include <filesystem>
#include <fstream>

namespace shadingway::infra {

namespace {
constexpr const char* kStateFilename = "shadingway-state.json";
} // namespace

std::string StateRepository::sha_key(const pipeline::Sha256Digest& sha) {
    return pipeline::to_hex(sha);
}

std::filesystem::path StateRepository::file_path() const {
    return std::filesystem::absolute(kStateFilename);
}

// ── Lifecycle ──

void StateRepository::load() {
    // v0.30 phase 2: stub. The persistence schema lands in a later
    // commit once the aggregates are stable. For now we initialise
    // empty and the next save() round-trips a baseline file.
    std::lock_guard lock(mutex_);
    session_  = domain::Session{};
    shaders_.clear();
    surfaces_.clear();
    ::shadingway::logging::info("state_repository: load — empty initialisation (persistence stub)");
}

bool StateRepository::save() const {
    // v0.30 phase 2: stub. Atomic JSON write lands once the aggregate
    // serialisation surface is settled.
    std::lock_guard lock(mutex_);
    (void)file_path();
    return true;
}

// ── Session ──

domain::Session StateRepository::session() const {
    std::lock_guard lock(mutex_);
    return session_;
}

void StateRepository::mutate_session(const std::function<void(domain::Session&)>& fn) {
    std::lock_guard lock(mutex_);
    fn(session_);
}

// ── Shaders ──

bool StateRepository::create_or_update_shader(
    const domain::ShaderId& id,
    const std::function<void(domain::Shader&)>& init) {
    std::lock_guard lock(mutex_);
    const auto key = sha_key(id.sha256);
    auto it = shaders_.find(key);
    if (it == shaders_.end()) {
        auto [inserted_it, _] = shaders_.emplace(key, domain::Shader(id));
        init(inserted_it->second);
        return true;
    }
    init(it->second);
    return false;
}

std::optional<domain::Shader> StateRepository::find_shader_by_sha(
    const pipeline::Sha256Digest& sha) const {
    std::lock_guard lock(mutex_);
    const auto it = shaders_.find(sha_key(sha));
    if (it == shaders_.end()) return std::nullopt;
    return it->second;
}

std::optional<domain::Shader> StateRepository::find_shader_by_crc(
    uint32_t crc, bool is_compute) const {
    std::lock_guard lock(mutex_);
    for (const auto& [_, s] : shaders_) {
        if (s.id().crc32 == crc && s.id().is_compute == is_compute)
            return s;
    }
    return std::nullopt;
}

std::vector<domain::Shader> StateRepository::list_shaders(
    std::optional<domain::ShaderGroup> filter) const {
    std::lock_guard lock(mutex_);
    std::vector<domain::Shader> out;
    out.reserve(shaders_.size());
    for (const auto& [_, s] : shaders_) {
        if (filter.has_value() && s.classification().group != *filter) continue;
        out.push_back(s);
    }
    return out;
}

std::size_t StateRepository::shader_count() const {
    std::lock_guard lock(mutex_);
    return shaders_.size();
}

void StateRepository::clear_shaders() {
    std::lock_guard lock(mutex_);
    shaders_.clear();
}

// ── Surfaces ──

domain::Surface& StateRepository::upsert_surface(
    const std::string& name, domain::SurfaceKind kind) {
    std::lock_guard lock(mutex_);
    auto it = surfaces_.find(name);
    if (it == surfaces_.end()) {
        auto [inserted, _] = surfaces_.emplace(name, domain::Surface(name, kind));
        return inserted->second;
    }
    return it->second;
}

std::optional<domain::Surface> StateRepository::find_surface(const std::string& name) const {
    std::lock_guard lock(mutex_);
    const auto it = surfaces_.find(name);
    if (it == surfaces_.end()) return std::nullopt;
    return it->second;
}

std::vector<domain::Surface> StateRepository::list_surfaces() const {
    std::lock_guard lock(mutex_);
    std::vector<domain::Surface> out;
    out.reserve(surfaces_.size());
    for (const auto& [_, s] : surfaces_) out.push_back(s);
    return out;
}

void StateRepository::mutate_surface(
    const std::string& name,
    const std::function<void(domain::Surface&)>& fn) {
    std::lock_guard lock(mutex_);
    auto it = surfaces_.find(name);
    if (it == surfaces_.end()) return;
    fn(it->second);
}

// ── singleton ──

StateRepository& state_repository() {
    static StateRepository instance;
    return instance;
}

} // namespace shadingway::infra
