// shadingway/extraction/rest_alias_registry.cpp

#include "pch.h"
#include "rest_alias_registry.h"

#include "../core/logging.h"

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

namespace shadingway::extraction {

namespace {

constexpr const char* kRegistryFilename = "shadingway-rest-aliases.json";

} // namespace

nlohmann::json RestAliasRegistry::shape_to_json(const ShapeFingerprint& fp) {
    if (!fp.has_data()) return nlohmann::json::object();
    nlohmann::json doc;
    doc["rows"]         = fp.rows;
    doc["cols"]         = fp.cols;
    doc["samples"]      = fp.samples;
    doc["learned_from"] = learn_source_name(fp.learned_from);
    doc["type"]         = "float";

    // Serialize as logical-dimension nested arrays (rows × cols) so the
    // file is human-readable. Cells beyond the logical region are
    // dropped from the JSON; on load we re-zero-fill.
    auto serialize_grid = [&](const std::array<float, kMaxMatrixCells>& src) {
        nlohmann::json arr = nlohmann::json::array();
        for (uint32_t r = 0; r < fp.rows; ++r) {
            nlohmann::json row = nlohmann::json::array();
            for (uint32_t c = 0; c < fp.cols; ++c) {
                row.push_back(src[r * kMaxMatrixCols + c]);
            }
            arr.push_back(row);
        }
        return arr;
    };
    doc["mean"]      = serialize_grid(fp.mean);
    doc["stddev"]    = serialize_grid(fp.stddev);
    doc["stability"] = serialize_grid(fp.stability);

    doc["tags"] = {
        {"bottom_row_homogeneous",   fp.tags.bottom_row_homogeneous},
        {"perspective_divide_mark",  fp.tags.perspective_divide_mark},
        {"upper_3x3_orthonormal",    fp.tags.upper_3x3_orthonormal},
        {"nonzero_translation_col",  fp.tags.nonzero_translation_col},
        {"diagonal_top_2x2",         fp.tags.diagonal_top_2x2},
    };
    return doc;
}

std::optional<ShapeFingerprint> RestAliasRegistry::shape_from_json(const nlohmann::json& j, std::string& error) {
    try {
        // Empty object is a valid "no shape learned" representation.
        if (j.is_null() || (j.is_object() && j.empty())) return std::nullopt;

        ShapeFingerprint fp{};
        if (j.contains("rows") && j["rows"].is_number_integer())
            fp.rows = j["rows"].get<uint32_t>();
        if (j.contains("cols") && j["cols"].is_number_integer())
            fp.cols = j["cols"].get<uint32_t>();
        if (j.contains("samples") && j["samples"].is_number_integer())
            fp.samples = j["samples"].get<uint64_t>();
        if (j.contains("learned_from") && j["learned_from"].is_string()) {
            const auto src = parse_learn_source(j["learned_from"].get<std::string>());
            if (src.has_value()) fp.learned_from = *src;
        }

        fp.rows = std::min<uint32_t>(fp.rows, kMaxMatrixRows);
        fp.cols = std::min<uint32_t>(fp.cols, kMaxMatrixCols);

        auto load_grid = [&](const char* key, std::array<float, kMaxMatrixCells>& dst) {
            if (!j.contains(key) || !j[key].is_array()) return;
            const auto& arr = j[key];
            for (std::size_t r = 0; r < arr.size() && r < kMaxMatrixRows; ++r) {
                if (!arr[r].is_array()) continue;
                const auto& row = arr[r];
                for (std::size_t c = 0; c < row.size() && c < kMaxMatrixCols; ++c) {
                    if (row[c].is_number()) {
                        dst[r * kMaxMatrixCols + c] = row[c].get<float>();
                    }
                }
            }
        };
        load_grid("mean", fp.mean);
        load_grid("stddev", fp.stddev);
        load_grid("stability", fp.stability);

        if (j.contains("tags") && j["tags"].is_object()) {
            const auto& tg = j["tags"];
            auto bget = [&](const char* k, bool& dst) {
                if (tg.contains(k) && tg[k].is_boolean()) dst = tg[k].get<bool>();
            };
            bget("bottom_row_homogeneous",   fp.tags.bottom_row_homogeneous);
            bget("perspective_divide_mark",  fp.tags.perspective_divide_mark);
            bget("upper_3x3_orthonormal",    fp.tags.upper_3x3_orthonormal);
            bget("nonzero_translation_col",  fp.tags.nonzero_translation_col);
            bget("diagonal_top_2x2",         fp.tags.diagonal_top_2x2);
        }

        if (fp.samples == 0) return std::nullopt; // not really "learned"
        return fp;
    } catch (const std::exception& e) {
        error = std::string("shape parse error: ") + e.what();
        return std::nullopt;
    }
}

nlohmann::json RestAliasRegistry::alias_to_json(const RestAlias& a) {
    nlohmann::json doc;
    doc["rest_name"]  = a.rest_name;
    doc["candidates"] = a.candidates;
    doc["transpose"]  = a.transpose;
    doc["note"]       = a.note;
    if (a.shape.has_data()) doc["shape"] = shape_to_json(a.shape);
    return doc;
}

std::optional<RestAlias> RestAliasRegistry::alias_from_json(const nlohmann::json& j, std::string& error) {
    try {
        RestAlias a;
        if (!j.contains("rest_name") || !j["rest_name"].is_string()) {
            error = "missing or non-string 'rest_name'";
            return std::nullopt;
        }
        a.rest_name = j["rest_name"].get<std::string>();
        if (a.rest_name.empty()) {
            error = "'rest_name' is empty";
            return std::nullopt;
        }
        if (j.contains("candidates") && j["candidates"].is_array()) {
            for (const auto& c : j["candidates"]) {
                if (c.is_string()) a.candidates.push_back(c.get<std::string>());
            }
        }
        if (j.contains("transpose") && j["transpose"].is_boolean()) {
            a.transpose = j["transpose"].get<bool>();
        }
        if (j.contains("note") && j["note"].is_string()) {
            a.note = j["note"].get<std::string>();
        }
        if (j.contains("shape")) {
            std::string serr;
            auto fp = shape_from_json(j["shape"], serr);
            if (fp.has_value()) a.shape = *fp;
            // Silently ignore shape parse errors — the candidates path
            // still works.
        }
        return a;
    } catch (const std::exception& e) {
        error = std::string("alias parse error: ") + e.what();
        return std::nullopt;
    }
}

std::filesystem::path RestAliasRegistry::file_path() const {
    return std::filesystem::absolute(kRegistryFilename);
}

void RestAliasRegistry::save_to_disk_unlocked() {
    try {
        nlohmann::json doc;
        doc["schema_version"] = 1;
        doc["note"] = "Maps REST-published uniform names (e.g. mat_Proj) to Shadingway promoted-constant canonical names. Populated per FFXIV build; safe to edit by hand or via /api/v1/extraction/aliases.";
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& a : aliases_) arr.push_back(alias_to_json(a));
        doc["aliases"] = arr;

        const auto path = file_path();
        const auto tmp  = std::filesystem::path(path).concat(".tmp");
        {
            std::ofstream out(tmp);
            out << doc.dump(2);
        }
        std::filesystem::rename(tmp, path);
    } catch (const std::exception& e) {
        logging::error(std::string("rest_alias_registry: save failed: ") + e.what());
    }
}

void RestAliasRegistry::load_from_disk_unlocked() {
    const auto path = file_path();
    if (!std::filesystem::exists(path)) {
        logging::info("rest_alias_registry: no JSON file found; seeding empty table");
        aliases_.clear();
        save_to_disk_unlocked();
        return;
    }
    try {
        std::ifstream in(path);
        nlohmann::json doc;
        in >> doc;
        if (!doc.contains("aliases") || !doc["aliases"].is_array()) {
            logging::warning("rest_alias_registry: file has no 'aliases' array; treating as empty");
            aliases_.clear();
            return;
        }
        std::vector<RestAlias> loaded;
        for (const auto& entry : doc["aliases"]) {
            std::string err;
            auto alias = alias_from_json(entry, err);
            if (alias.has_value()) loaded.push_back(std::move(*alias));
            else logging::warning("rest_alias_registry: skipping invalid alias: " + err);
        }
        aliases_ = std::move(loaded);
        logging::info("rest_alias_registry: loaded " + std::to_string(aliases_.size()) + " aliases from disk");
    } catch (const std::exception& e) {
        logging::error(std::string("rest_alias_registry: load failed; treating as empty: ") + e.what());
        aliases_.clear();
    }
}

void RestAliasRegistry::initialize() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    load_from_disk_unlocked();
    initialized_ = true;
}

std::vector<RestAlias> RestAliasRegistry::all() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return aliases_;
}

std::optional<RestAlias> RestAliasRegistry::find(const std::string& rest_name) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    for (const auto& a : aliases_) {
        if (a.rest_name == rest_name) return a;
    }
    return std::nullopt;
}

bool RestAliasRegistry::add(const RestAlias& alias) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (const auto& existing : aliases_) {
        if (existing.rest_name == alias.rest_name) return false;
    }
    aliases_.push_back(alias);
    save_to_disk_unlocked();
    return true;
}

bool RestAliasRegistry::update(const std::string& existing_name, const RestAlias& alias) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto& existing : aliases_) {
        if (existing.rest_name == existing_name) {
            existing = alias;
            save_to_disk_unlocked();
            return true;
        }
    }
    return false;
}

bool RestAliasRegistry::remove(const std::string& rest_name) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto it = aliases_.begin(); it != aliases_.end(); ++it) {
        if (it->rest_name == rest_name) {
            aliases_.erase(it);
            save_to_disk_unlocked();
            return true;
        }
    }
    return false;
}

void RestAliasRegistry::reset_to_empty() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    aliases_.clear();
    save_to_disk_unlocked();
}

void RestAliasRegistry::reload_from_disk() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    load_from_disk_unlocked();
}

bool RestAliasRegistry::upsert_shape(const std::string& rest_name, const ShapeFingerprint& fp) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto& a : aliases_) {
        if (a.rest_name == rest_name) {
            a.shape = fp;
            save_to_disk_unlocked();
            return true;
        }
    }
    // Auto-create the alias entry. This is the path used by REST
    // observation when learning a shape under a new rest_name that's
    // never been written to the alias file before.
    RestAlias n;
    n.rest_name = rest_name;
    n.shape     = fp;
    n.note      = "Auto-created via shape learning.";
    aliases_.push_back(std::move(n));
    save_to_disk_unlocked();
    return true;
}

bool RestAliasRegistry::clear_shape(const std::string& rest_name) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto& a : aliases_) {
        if (a.rest_name == rest_name) {
            a.shape = ShapeFingerprint{};
            save_to_disk_unlocked();
            return true;
        }
    }
    return false;
}

bool RestAliasRegistry::promote_candidate(const std::string& rest_name, const std::string& canonical_name) {
    if (canonical_name.empty()) return false;
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto& a : aliases_) {
        if (a.rest_name != rest_name) continue;
        if (!a.candidates.empty() && a.candidates.front() == canonical_name) return false;
        // Move-to-front if already in the list; else insert.
        auto it = std::find(a.candidates.begin(), a.candidates.end(), canonical_name);
        if (it != a.candidates.end()) a.candidates.erase(it);
        a.candidates.insert(a.candidates.begin(), canonical_name);
        save_to_disk_unlocked();
        return true;
    }
    return false;
}

RestAliasRegistry& rest_alias_registry() {
    static RestAliasRegistry instance;
    return instance;
}

} // namespace shadingway::extraction
