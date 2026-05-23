// shadingway/extraction/rest_alias_registry.h
//
// REST-compat alias table. Maps unprefixed names that REST publishes
// (e.g. "mat_Proj", "mat_View") to candidate canonical names in
// Shadingway's promoted constant catalog (e.g. "g_CameraParameter.
// m_ProjectionMatrix"). On every effect-runtime resync, after the
// `shadingway:`-prefixed uniform pass, a second pass walks the runtime's
// uniforms with annotations like `< source = "mat_Proj" >` and binds them
// to the matching promoted constant — but only when Shadingway is the
// active publisher (REST absent / forced standalone).
//
// File: `shadingway-rest-aliases.json` next to the addon DLL. Shipped
// empty in v0.20.0; populated per FFXIV build by the
// /api/v1/extraction/aliases endpoint and persisted on every mutation.
//
// Why a separate file instead of folding into shadingway-settings.json:
//   - Same lifecycle as shadingway-signatures.json (hot-reloadable, large,
//     edited by hand or by the HTTP API, may grow per game build).
//   - Settings are user preferences; aliases are reverse-engineered
//     mappings — different audience, different cadence.

#pragma once

#include "matrix_classifier.h"

#include <filesystem>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <shared_mutex>
#include <string>
#include <vector>

namespace shadingway::extraction {

// One alias entry. Identity is determined in priority order:
//   1. NAME — first `candidate` that matches a promoted constant
//   2. SHAPE — `shape` fingerprint scored against every matrix-shaped
//              promoted constant; best score above threshold wins
//   3. HEURISTIC — built-in role classifier (only when shape is absent)
//
// When SHAPE detection binds successfully, the discovered canonical_name
// is appended to the candidates list and persisted; the next session is
// a fast name match. This is the "name by shape" promotion path.
struct RestAlias {
    std::string              rest_name;    // unprefixed name as REST publishes it (e.g. "mat_Proj")
    std::vector<std::string> candidates;   // Shadingway canonical names, in priority order
    bool                     transpose = false; // reserved for future use
    std::string              note;         // free-form per-entry comment, persisted

    // v0.21 — learned shape fingerprint. Absent (samples == 0) until
    // observed via REST publish, learned heuristically, or assigned via
    // /teach. When present, drives shape-based detection in the resync
    // pass and survives renderer renames.
    ShapeFingerprint         shape{};
};

class RestAliasRegistry {
public:
    // Lazy initialization. First call:
    //  - if shadingway-rest-aliases.json exists → load it
    //  - else → seed with an empty table AND write the file
    // Safe to call multiple times; subsequent calls re-read from disk.
    void initialize();

    // Thread-safe snapshot.
    std::vector<RestAlias> all() const;

    // Lookup by REST-published name.
    std::optional<RestAlias> find(const std::string& rest_name) const;

    // Mutators. All persist immediately on success.
    bool add(const RestAlias& alias);                                  // false on name collision
    bool update(const std::string& existing_name, const RestAlias& a); // false if not found
    bool remove(const std::string& rest_name);                         // false if not found
    void reset_to_empty();
    void reload_from_disk();

    // v0.21 — shape mutators.
    //
    // upsert_shape: replace the fingerprint for an alias. Creates the
    // alias entry if it doesn't exist. Persists immediately.
    bool upsert_shape(const std::string& rest_name, const ShapeFingerprint& fp);

    // clear_shape: drop the learned fingerprint, leaving candidates
    // alone. Returns false if no alias has that rest_name.
    bool clear_shape(const std::string& rest_name);

    // promote_candidate: append a discovered canonical name to the head
    // of an alias's candidate list (becomes the new highest-priority
    // match). Used after shape detection successfully binds an unknown
    // constant — next session it's a fast name match.
    // Returns false if no alias has that rest_name OR the candidate is
    // already first in the list (no-op).
    bool promote_candidate(const std::string& rest_name, const std::string& canonical_name);

    std::filesystem::path file_path() const;

    // JSON I/O for the HTTP layer.
    static nlohmann::json alias_to_json(const RestAlias& a);
    static std::optional<RestAlias> alias_from_json(const nlohmann::json& doc, std::string& error);

    // Shape sub-document, exposed for /api/v1/extraction/aliases/{name}/shape.
    static nlohmann::json shape_to_json(const ShapeFingerprint& fp);
    static std::optional<ShapeFingerprint> shape_from_json(const nlohmann::json& doc, std::string& error);

private:
    mutable std::shared_mutex mutex_;
    std::vector<RestAlias>    aliases_;
    bool                      initialized_ = false;

    void save_to_disk_unlocked();
    void load_from_disk_unlocked();
};

RestAliasRegistry& rest_alias_registry();

} // namespace shadingway::extraction
