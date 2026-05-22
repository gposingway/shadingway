// shadingway/core/settings.cpp

#include "pch.h"
#include "settings.h"

#include "logging.h"

#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>

namespace shadingway::core {

namespace {

constexpr const char* kSettingsFilename = "shadingway-settings.json";
constexpr int kCurrentSchemaVersion = 1;

std::mutex g_settings_mutex;
Settings g_current_settings;

std::filesystem::path settings_path() {
    return std::filesystem::absolute(kSettingsFilename);
}

ForcedMode parse_forced_mode(const std::string& value) {
    if (value == "cooperative") return ForcedMode::Cooperative;
    if (value == "standalone")  return ForcedMode::Standalone;
    return ForcedMode::Auto; // "auto" or anything else
}

// --- JSON shape <-> Settings ---

nlohmann::json mode_to_json(const ModeSettings& m) {
    nlohmann::json out;
    // Auto serializes as null; Cooperative/Standalone as strings.
    if (m.force == ForcedMode::Auto) out["force"] = nullptr;
    else                              out["force"] = to_string(m.force);
    return out;
}

void mode_from_json(const nlohmann::json& j, ModeSettings& m) {
    if (!j.is_object()) return;
    if (j.contains("force")) {
        const auto& v = j["force"];
        if (v.is_null())          m.force = ForcedMode::Auto;
        else if (v.is_string())   m.force = parse_forced_mode(v.get<std::string>());
    }
}

nlohmann::json logging_to_json(const LoggingSettings& l) {
    return { {"debug_mode", l.debug_mode} };
}

void logging_from_json(const nlohmann::json& j, LoggingSettings& l) {
    if (!j.is_object()) return;
    if (j.contains("debug_mode") && j["debug_mode"].is_boolean())
        l.debug_mode = j["debug_mode"].get<bool>();
}

nlohmann::json instrumentation_to_json(const InstrumentationSettings& i) {
    return {
        {"enabled",            i.enabled},
        {"port",               i.port},
        {"bind_loopback_only", i.bind_loopback_only},
    };
}

void instrumentation_from_json(const nlohmann::json& j, InstrumentationSettings& i) {
    if (!j.is_object()) return;
    if (j.contains("enabled") && j["enabled"].is_boolean())
        i.enabled = j["enabled"].get<bool>();
    if (j.contains("port") && j["port"].is_number_integer())
        i.port = j["port"].get<int>();
    if (j.contains("bind_loopback_only") && j["bind_loopback_only"].is_boolean())
        i.bind_loopback_only = j["bind_loopback_only"].get<bool>();
}

nlohmann::json enabled_buffers_to_json(const EnabledBuffers& b) {
    return {
        {"motion_vectors", b.motion_vectors},
        {"normals",        b.normals},
        {"decals",         b.decals},
        {"decals_water",   b.decals_water},
        {"material",       b.material},
        {"albedo",         b.albedo},
    };
}

void enabled_buffers_from_json(const nlohmann::json& j, EnabledBuffers& b) {
    if (!j.is_object()) return;
    auto read = [&](const char* key, bool& target) {
        if (j.contains(key) && j[key].is_boolean()) target = j[key].get<bool>();
    };
    read("motion_vectors", b.motion_vectors);
    read("normals",        b.normals);
    read("decals",         b.decals);
    read("decals_water",   b.decals_water);
    read("material",       b.material);
    read("albedo",         b.albedo);
}

nlohmann::json extraction_to_json(const ExtractionSettings& e) {
    return { {"enabled_buffers", enabled_buffers_to_json(e.enabled_buffers)} };
}

void extraction_from_json(const nlohmann::json& j, ExtractionSettings& e) {
    if (!j.is_object()) return;
    if (j.contains("enabled_buffers"))
        enabled_buffers_from_json(j["enabled_buffers"], e.enabled_buffers);
}

nlohmann::json heuristics_to_json(const HeuristicsSettings& h) {
    return { {"probing_budget_per_frame", h.probing_budget_per_frame} };
}

void heuristics_from_json(const nlohmann::json& j, HeuristicsSettings& h) {
    if (!j.is_object()) return;
    if (j.contains("probing_budget_per_frame") && j["probing_budget_per_frame"].is_number_integer())
        h.probing_budget_per_frame = j["probing_budget_per_frame"].get<int>();
}

// Atomic write helper.
bool write_settings_file(const Settings& s) {
    try {
        const auto path = settings_path();
        const auto tmp  = std::filesystem::path(path).concat(".tmp");
        const auto doc  = settings_to_json(s);
        {
            std::ofstream out(tmp);
            out << doc.dump(2);
        }
        std::filesystem::rename(tmp, path);
        return true;
    } catch (const std::exception& e) {
        logging::error(std::string("settings: failed to write shadingway-settings.json: ") + e.what());
        return false;
    }
}

} // namespace

// --- Public API ---

const char* to_string(ForcedMode mode) {
    switch (mode) {
        case ForcedMode::Cooperative: return "cooperative";
        case ForcedMode::Standalone:  return "standalone";
        case ForcedMode::Auto:
        default:                      return "auto";
    }
}

nlohmann::json settings_to_json(const Settings& s) {
    nlohmann::json out;
    out["schema_version"]  = kCurrentSchemaVersion;
    out["mode"]            = mode_to_json(s.mode);
    out["logging"]         = logging_to_json(s.logging);
    out["instrumentation"] = instrumentation_to_json(s.instrumentation);
    out["extraction"]      = extraction_to_json(s.extraction);
    out["heuristics"]      = heuristics_to_json(s.heuristics);
    return out;
}

bool settings_from_json(const nlohmann::json& j, Settings& out, std::string& error) {
    try {
        Settings s; // start from defaults
        if (j.contains("schema_version") && j["schema_version"].is_number_integer())
            s.schema_version = j["schema_version"].get<int>();
        if (j.contains("mode"))            mode_from_json(j["mode"], s.mode);
        if (j.contains("logging"))         logging_from_json(j["logging"], s.logging);
        if (j.contains("instrumentation")) instrumentation_from_json(j["instrumentation"], s.instrumentation);
        if (j.contains("extraction"))      extraction_from_json(j["extraction"], s.extraction);
        if (j.contains("heuristics"))      heuristics_from_json(j["heuristics"], s.heuristics);
        out = s;
        return true;
    } catch (const std::exception& e) {
        error = std::string("settings parse error: ") + e.what();
        return false;
    }
}

Settings load_settings() {
    Settings s;
    const auto path = settings_path();

    if (!std::filesystem::exists(path)) {
        // First launch: write defaults so the user has a fully-fleshed file
        // they can edit. Then return the defaults.
        logging::info("settings: shadingway-settings.json not present; writing defaults");
        write_settings_file(s);
        return s;
    }

    try {
        std::ifstream in(path);
        nlohmann::json j;
        in >> j;
        std::string err;
        if (!settings_from_json(j, s, err)) {
            logging::warning(std::format("settings: parse error ({}); using defaults", err));
            s = Settings{};
        }
    } catch (const std::exception& e) {
        logging::warning(std::format(
            "settings: failed to read shadingway-settings.json ({}); using defaults", e.what()));
        s = Settings{};
    }

    // Normalize: re-write the file with the parsed-then-defaulted state. This
    // (a) fills any missing sections, (b) drops unrecognized fields, (c) keeps
    // the on-disk schema_version current. User edits to recognized fields are
    // preserved because they round-tripped through s.
    write_settings_file(s);

    return s;
}

bool save_settings(const Settings& s) {
    return write_settings_file(s);
}

Settings current_settings() {
    std::lock_guard<std::mutex> lock(g_settings_mutex);
    return g_current_settings;
}

void set_initial_settings(const Settings& s) {
    std::lock_guard<std::mutex> lock(g_settings_mutex);
    g_current_settings = s;
}

bool apply_settings(const Settings& s) {
    {
        std::lock_guard<std::mutex> lock(g_settings_mutex);
        g_current_settings = s;
    }
    logging::set_debug_mode(s.logging.debug_mode);
    return save_settings(s);
}

} // namespace shadingway::core
