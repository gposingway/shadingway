// shadingway/ffxiv/signature_registry.h
//
// Mutable, persistent registry of GroupSignatures. Built-in defaults seed it
// on first launch (writing shadingway-signatures.json so the user has a
// fully-fleshed file to edit). Subsequent launches load whatever's on disk.
// The instrumentation API can add/update/remove signatures live; every
// mutation is persisted immediately.
//
// This is the layer that decouples signature tuning from rebuild cycles:
// once the addon is up, all matcher refinement happens via PUT/POST against
// the registry and `re-resolve` against the captured profile table.

#pragma once

#include "group_signatures.h"

#include <filesystem>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <shared_mutex>
#include <string>
#include <vector>

namespace shadingway::ffxiv {

class SignatureRegistry {
public:
    // Lazy initialization. First call:
    //  - if shadingway-signatures.json exists → load it (replaces any previous in-memory state)
    //  - else → seed from built-in defaults AND write the file
    // Safe to call multiple times; subsequent calls re-read from disk.
    void initialize();

    // Thread-safe snapshot of all signatures (for matcher + GET endpoints).
    std::vector<GroupSignature> all() const;

    // Lookup by name (signature.name field).
    std::optional<GroupSignature> find(const std::string& name) const;

    // Mutators. All persist immediately on success.
    bool add(const GroupSignature& sig);                                 // false if name collides
    bool update(const std::string& existing_name, const GroupSignature& sig);  // false if not found
    bool remove(const std::string& name);                                // false if not found
    void reset_to_defaults();
    void reload_from_disk();

    // The resolved path of the on-disk JSON.
    std::filesystem::path file_path() const;

    // --- JSON I/O (also exposed for the preview endpoint) ---
    static nlohmann::json signature_to_json(const GroupSignature& sig);

    // Returns nullopt on parse error; populates `error` with a human message.
    static std::optional<GroupSignature> signature_from_json(const nlohmann::json& doc, std::string& error);

private:
    mutable std::shared_mutex mutex_;
    std::vector<GroupSignature> sigs_;
    bool initialized_ = false;

    void save_to_disk_unlocked();
    void load_from_disk_unlocked();
};

SignatureRegistry& signature_registry();

} // namespace shadingway::ffxiv
