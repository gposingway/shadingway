// shadingway/ffxiv/signature_registry.cpp

#include "pch.h"
#include "signature_registry.h"

#include "../core/logging.h"

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

namespace shadingway::ffxiv {

namespace {

constexpr const char* kRegistryFilename = "shadingway-signatures.json";

const char* shader_type_to_string(ShaderTypeRequirement t) {
    switch (t) {
        case ShaderTypeRequirement::Pixel:   return "pixel";
        case ShaderTypeRequirement::Compute: return "compute";
        case ShaderTypeRequirement::Any:
        default:                              return "any";
    }
}

ShaderTypeRequirement string_to_shader_type(const std::string& s) {
    if (s == "pixel")   return ShaderTypeRequirement::Pixel;
    if (s == "compute") return ShaderTypeRequirement::Compute;
    return ShaderTypeRequirement::Any;
}

const char* component_type_to_string(pipeline::DxbcComponentType t) {
    return pipeline::component_type_name(t);
}

pipeline::DxbcComponentType string_to_component_type(const std::string& s) {
    if (s == "float") return pipeline::DxbcComponentType::Float32;
    if (s == "int")   return pipeline::DxbcComponentType::SInt32;
    if (s == "uint")  return pipeline::DxbcComponentType::UInt32;
    return pipeline::DxbcComponentType::Unknown;
}

GroupId string_to_group(const std::string& name) {
    for (std::size_t i = 0; i < static_cast<std::size_t>(GroupId::Count); ++i) {
        const auto g = static_cast<GroupId>(i);
        if (name == group_name(g)) return g;
    }
    return GroupId::None;
}

nlohmann::json output_predicate_to_json(const OutputPredicate& p) {
    nlohmann::json doc;
    doc["semantic_name"]  = p.semantic_name;
    doc["register"]       = p.register_index;
    doc["mask"]           = p.component_mask;
    doc["component_type"] = component_type_to_string(p.component_type);
    doc["label"]          = p.label;
    return doc;
}

OutputPredicate output_predicate_from_json(const nlohmann::json& j) {
    OutputPredicate p;
    if (j.contains("semantic_name")  && j["semantic_name"].is_string())   p.semantic_name   = j["semantic_name"].get<std::string>();
    if (j.contains("register")       && j["register"].is_number_integer()) p.register_index = j["register"].get<int>();
    if (j.contains("mask")           && j["mask"].is_number_integer())    p.component_mask  = j["mask"].get<int>();
    if (j.contains("component_type") && j["component_type"].is_string())   p.component_type  = string_to_component_type(j["component_type"].get<std::string>());
    if (j.contains("label")          && j["label"].is_string())            p.label           = j["label"].get<std::string>();
    return p;
}

nlohmann::json input_predicate_to_json(const InputPredicate& p) {
    return {
        {"semantic_name", p.semantic_name},
        {"register",      p.register_index},
        {"label",         p.label},
    };
}

InputPredicate input_predicate_from_json(const nlohmann::json& j) {
    InputPredicate p;
    if (j.contains("semantic_name") && j["semantic_name"].is_string())    p.semantic_name  = j["semantic_name"].get<std::string>();
    if (j.contains("register")      && j["register"].is_number_integer()) p.register_index = j["register"].get<int>();
    if (j.contains("label")         && j["label"].is_string())             p.label          = j["label"].get<std::string>();
    return p;
}

} // namespace

nlohmann::json SignatureRegistry::signature_to_json(const GroupSignature& s) {
    nlohmann::json doc;
    doc["name"]        = s.name;
    doc["group"]       = group_name(s.group);
    doc["rationale"]   = s.rationale;
    doc["confidence"]  = s.confidence;
    doc["shader_type"] = shader_type_to_string(s.shader_type);

    if (s.exact_output_count.has_value()) doc["exact_output_count"] = *s.exact_output_count;
    if (s.min_output_count.has_value())   doc["min_output_count"]   = *s.min_output_count;
    if (s.max_output_count.has_value())   doc["max_output_count"]   = *s.max_output_count;
    if (s.min_input_count.has_value())    doc["min_input_count"]    = *s.min_input_count;
    if (s.max_input_count.has_value())    doc["max_input_count"]    = *s.max_input_count;
    if (s.min_bytecode_size > 0)          doc["min_bytecode_size"]  = s.min_bytecode_size;
    if (s.max_bytecode_size > 0)          doc["max_bytecode_size"]  = s.max_bytecode_size;

    nlohmann::json outs = nlohmann::json::array();
    for (const auto& o : s.required_outputs) outs.push_back(output_predicate_to_json(o));
    doc["required_outputs"] = outs;

    nlohmann::json ins = nlohmann::json::array();
    for (const auto& i : s.required_inputs) ins.push_back(input_predicate_to_json(i));
    doc["required_inputs"] = ins;

    return doc;
}

std::optional<GroupSignature> SignatureRegistry::signature_from_json(const nlohmann::json& j, std::string& error) {
    try {
        GroupSignature s;
        if (!j.contains("name") || !j["name"].is_string()) {
            error = "missing or non-string 'name'";
            return std::nullopt;
        }
        s.name = j["name"].get<std::string>();

        if (!j.contains("group") || !j["group"].is_string()) {
            error = "missing or non-string 'group'";
            return std::nullopt;
        }
        s.group = string_to_group(j["group"].get<std::string>());
        if (s.group == GroupId::None) {
            error = "unknown group: " + j["group"].get<std::string>();
            return std::nullopt;
        }

        if (j.contains("rationale") && j["rationale"].is_string())  s.rationale  = j["rationale"].get<std::string>();
        if (j.contains("confidence") && j["confidence"].is_number_integer()) s.confidence = j["confidence"].get<int>();
        if (j.contains("shader_type") && j["shader_type"].is_string())
            s.shader_type = string_to_shader_type(j["shader_type"].get<std::string>());

        auto read_size_opt = [&](const char* key, std::optional<std::size_t>& target) {
            if (j.contains(key) && j[key].is_number_integer())
                target = j[key].get<std::size_t>();
        };
        read_size_opt("exact_output_count", s.exact_output_count);
        read_size_opt("min_output_count",   s.min_output_count);
        read_size_opt("max_output_count",   s.max_output_count);
        read_size_opt("min_input_count",    s.min_input_count);
        read_size_opt("max_input_count",    s.max_input_count);

        if (j.contains("min_bytecode_size") && j["min_bytecode_size"].is_number_integer())
            s.min_bytecode_size = j["min_bytecode_size"].get<std::size_t>();
        if (j.contains("max_bytecode_size") && j["max_bytecode_size"].is_number_integer())
            s.max_bytecode_size = j["max_bytecode_size"].get<std::size_t>();

        if (j.contains("required_outputs") && j["required_outputs"].is_array()) {
            for (const auto& e : j["required_outputs"]) {
                s.required_outputs.push_back(output_predicate_from_json(e));
            }
        }
        if (j.contains("required_inputs") && j["required_inputs"].is_array()) {
            for (const auto& e : j["required_inputs"]) {
                s.required_inputs.push_back(input_predicate_from_json(e));
            }
        }
        return s;
    } catch (const std::exception& e) {
        error = std::string("signature parse error: ") + e.what();
        return std::nullopt;
    }
}

std::filesystem::path SignatureRegistry::file_path() const {
    return std::filesystem::absolute(kRegistryFilename);
}

void SignatureRegistry::save_to_disk_unlocked() {
    try {
        nlohmann::json doc;
        doc["schema_version"] = 1;
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& s : sigs_) arr.push_back(signature_to_json(s));
        doc["signatures"] = arr;

        const auto path = file_path();
        const auto tmp  = std::filesystem::path(path).concat(".tmp");
        {
            std::ofstream out(tmp);
            out << doc.dump(2);
        }
        std::filesystem::rename(tmp, path);
    } catch (const std::exception& e) {
        logging::error(std::string("signature_registry: save failed: ") + e.what());
    }
}

void SignatureRegistry::load_from_disk_unlocked() {
    const auto path = file_path();
    if (!std::filesystem::exists(path)) {
        logging::info("signature_registry: no JSON file found; seeding from built-in defaults");
        sigs_ = builtin_signatures(); // value copy
        save_to_disk_unlocked();
        return;
    }
    try {
        std::ifstream in(path);
        nlohmann::json doc;
        in >> doc;
        if (!doc.contains("signatures") || !doc["signatures"].is_array()) {
            logging::warning("signature_registry: file has no 'signatures' array; using defaults");
            sigs_ = builtin_signatures();
            return;
        }
        std::vector<GroupSignature> loaded;
        for (const auto& entry : doc["signatures"]) {
            std::string err;
            auto sig = signature_from_json(entry, err);
            if (sig.has_value()) loaded.push_back(std::move(*sig));
            else logging::warning("signature_registry: skipping invalid signature: " + err);
        }
        sigs_ = std::move(loaded);
        logging::info("signature_registry: loaded " + std::to_string(sigs_.size()) + " signatures from disk");
    } catch (const std::exception& e) {
        logging::error(std::string("signature_registry: load failed; using defaults: ") + e.what());
        sigs_ = builtin_signatures();
    }
}

void SignatureRegistry::initialize() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    load_from_disk_unlocked();
    initialized_ = true;
}

std::vector<GroupSignature> SignatureRegistry::all() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return sigs_; // value copy
}

std::optional<GroupSignature> SignatureRegistry::find(const std::string& name) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    for (const auto& s : sigs_) if (s.name == name) return s;
    return std::nullopt;
}

bool SignatureRegistry::add(const GroupSignature& sig) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (const auto& s : sigs_) if (s.name == sig.name) return false;
    sigs_.push_back(sig);
    save_to_disk_unlocked();
    return true;
}

bool SignatureRegistry::update(const std::string& existing_name, const GroupSignature& sig) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto& s : sigs_) {
        if (s.name == existing_name) {
            s = sig;
            save_to_disk_unlocked();
            return true;
        }
    }
    return false;
}

bool SignatureRegistry::remove(const std::string& name) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    const auto it = std::find_if(sigs_.begin(), sigs_.end(),
        [&](const GroupSignature& s) { return s.name == name; });
    if (it == sigs_.end()) return false;
    sigs_.erase(it);
    save_to_disk_unlocked();
    return true;
}

void SignatureRegistry::reset_to_defaults() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    sigs_ = builtin_signatures();
    save_to_disk_unlocked();
}

void SignatureRegistry::reload_from_disk() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    load_from_disk_unlocked();
}

SignatureRegistry& signature_registry() {
    static SignatureRegistry r;
    return r;
}

} // namespace shadingway::ffxiv
