// shadingway/src/infra/state_repository.h
//
// Single-file persistence layer + in-memory home for the three
// aggregates (Shader, Surface, Session). Replaces the seven JSON files
// + the multi-registry pattern of v0.22.
//
// On-disk artifact: shadingway-state.json. Atomic snapshot written on
// graceful shutdown and on demand; read on addon startup.
//
// Thread-safety: each aggregate's mutable methods take the
// repository's mutex briefly. Snapshot reads return value copies — no
// shared mutable references escape.

#pragma once

#include "../domain/configuration.h"
#include "../domain/session.h"
#include "../domain/shader.h"
#include "../domain/surface.h"
#include "signature_evaluator.h"

#include <array>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace shadingway::infra {

class StateRepository {
public:
    // ── Lifecycle ──

    // Load shadingway-state.json from the addon directory. If absent,
    // initialise empty. Idempotent; safe to re-call after a hot edit.
    void load();

    // Atomic write to disk.
    bool save() const;

    // Persistence file path (resolved at first access).
    std::filesystem::path file_path() const;

    // ── Configuration ──

    domain::Configuration configuration() const;
    void mutate_configuration(const std::function<void(domain::Configuration&)>& fn);

    // ── Session ──

    domain::Session session() const;
    void mutate_session(const std::function<void(domain::Session&)>& fn);

    // ── Shader repository ──

    // Upsert by ShaderId. Returns true if a new Shader was created.
    bool create_or_update_shader(const domain::ShaderId& id,
                                 const std::function<void(domain::Shader&)>& init);

    std::optional<domain::Shader> find_shader_by_sha(const pipeline::Sha256Digest& sha) const;
    std::optional<domain::Shader> find_shader_by_crc(uint32_t crc, bool is_compute) const;
    std::vector<domain::Shader>   list_shaders(std::optional<domain::ShaderGroup> filter = std::nullopt) const;

    std::size_t shader_count() const;
    void clear_shaders();

    // Aggregated classification counters. Walks the shader map ONCE
    // under the repository mutex and returns a tiny struct of counts —
    // intended for the in-game overlay's per-frame refresh where
    // list_shaders() (which copies every Shader) was eating frame time.
    // The bounds are static_cast<size_t>(ShaderGroup::Count); any
    // out-of-range group is silently dropped.
    struct ClassificationAggregate {
        std::size_t total                                             = 0;
        std::array<std::size_t, static_cast<std::size_t>(domain::ShaderGroup::Count)> total_per_group{};
        std::array<std::size_t, static_cast<std::size_t>(domain::ShaderGroup::Count)> bound_per_group{};
    };
    ClassificationAggregate aggregate_classifications() const;

    // Re-runs classification against every shader in the repository
    // using the supplied callable (typically
    // domain::classification_service().classify). Used by
    // /api/v1/control/reclassify and /api/v1/seed/upload to apply
    // seed/library changes to already-discovered shaders without
    // waiting for D3D to re-create pipelines.
    struct ReclassifyReport {
        std::size_t total              = 0;
        std::size_t changed_group      = 0;
        std::size_t changed_provenance = 0;
        std::size_t resolved_now       = 0;  // None → some group
        std::size_t resolved_before    = 0;  // some group → None
        std::size_t skipped_manual     = 0;  // preserved Manual entries
    };
    // `include_manual=true` overrides the Manual-preservation guard,
    // letting auto classification replace user-tagged shaders. Default
    // is false: manual tags are sticky until DELETEd, which is the
    // behaviour users want when iterating with /shaders/{sha}/classify.
    ReclassifyReport reclassify_all(
        const std::function<domain::Classification(
            const domain::ShaderId&, const domain::DxbcFeatures&)>& classifier,
        bool include_manual = false);

    // ── Persisted Layer-2 signatures ──
    //
    // The library of *derived* signatures that survives across sessions
    // — what /api/v1/training/run installs. Hand-curated builtins are
    // re-applied from code on each boot; only derived signatures live
    // here. The classification_service reads both at startup and on
    // hot-reload.
    std::vector<infra::GroupSignature> persisted_signatures() const;
    void add_persisted_signature(infra::GroupSignature sig);
    bool remove_persisted_signature(const std::string& name);
    void clear_persisted_signatures();

    // ── Surface repository ──

    domain::Surface& upsert_surface(const std::string& name, domain::SurfaceKind kind);
    std::optional<domain::Surface> find_surface(const std::string& name) const;
    std::vector<domain::Surface>   list_surfaces() const;
    void mutate_surface(const std::string& name,
                        const std::function<void(domain::Surface&)>& fn);

private:
    mutable std::mutex                            mutex_;
    domain::Configuration                         configuration_;
    domain::Session                               session_;
    std::unordered_map<std::string, domain::Shader>  shaders_;     // keyed by hex(sha256)
    std::unordered_map<std::string, domain::Surface> surfaces_;    // keyed by name
    std::vector<infra::GroupSignature>            persisted_signatures_;

    static std::string sha_key(const pipeline::Sha256Digest& sha);
};

// Process-wide repository. Single instance; constructed on first call.
StateRepository& state_repository();

} // namespace shadingway::infra
