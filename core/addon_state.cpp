// shadingway/core/addon_state.cpp

#include "pch.h"
#include "addon_state.h"

#include "display_info.h"
#include "logging.h"
#include "preset_info.h"

#include <Windows.h>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <vector>

namespace shadingway::core {

namespace {

constexpr const char* kStateFilename = "shadingway.addon-state.json";

std::mutex g_preset_path_mutex;
std::string g_current_preset_path;

// Preprocessor definitions we surface in debug mode. List preserved verbatim
// from the original dllmain.cpp.
const std::vector<std::string>& definition_names() {
    static const std::vector<std::string> names = {
        "RESHADE_DEPTH_LINEARIZATION_FAR_PLANE",
        "RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN",
        "RESHADE_DEPTH_INPUT_IS_REVERSED",
        "RESHADE_DEPTH_INPUT_IS_LOGARITHMIC",
        "_Copyright_Texture_Source",
        "MXAO_SMOOTHNORMALS",
    };
    return names;
}

const std::vector<std::string>& static_property_names() {
    static const std::vector<std::string> names = {
        "__VENDOR__",
        "__DEVICE__",
        "__RENDERER__",
        "__APPLICATION__",
        "RESHADE_VERSION",
        "RESHADE_API_VERSION",
    };
    return names;
}

std::map<std::string, std::string> fetch_preprocessor_data(
    reshade::api::effect_runtime* runtime,
    const std::vector<std::string>& names) {
    std::map<std::string, std::string> data_map;
    if (runtime == nullptr) return data_map;

    char value_buffer[256];
    for (const auto& name : names) {
        size_t value_size = sizeof(value_buffer) - 1;
        const bool ok = runtime->get_preprocessor_definition(name.c_str(), value_buffer, &value_size);
        data_map[name] = ok ? value_buffer : "not_found";
    }
    return data_map;
}

} // namespace

void set_current_preset_path(std::string path) {
    std::lock_guard<std::mutex> lock(g_preset_path_mutex);
    g_current_preset_path = std::move(path);
}

std::string get_current_preset_path() {
    std::lock_guard<std::mutex> lock(g_preset_path_mutex);
    return g_current_preset_path;
}

bool publish_snapshot(reshade::api::effect_runtime* runtime,
                      DiagnosticsQueue<AddonStateSnapshot>& queue) {
    AddonStateSnapshot snapshot;
    snapshot.process_id = static_cast<uint32_t>(GetCurrentProcessId());

    const auto preset = parse_preset_info(get_current_preset_path());
    snapshot.preset_path = preset.path;
    snapshot.preset_name = preset.name;
    snapshot.preset_collection = preset.collection;

    // Behavior preserved verbatim from original dllmain.cpp: effects_enabled
    // is never mutated (latent issue). Phase 1 may wire reshade_set_effects_state.
    snapshot.effects_enabled = true;

    const auto display = get_display_info(runtime);
    snapshot.display_width = display.width;
    snapshot.display_height = display.height;
    snapshot.display_aspect_ratio = display.aspect_ratio;
    snapshot.display_screen_type = display.screen_type;

    if (logging::debug_mode_enabled()) {
        snapshot.include_definitions = true;
        snapshot.definitions = fetch_preprocessor_data(runtime, definition_names());
        snapshot.static_properties = fetch_preprocessor_data(runtime, static_property_names());
    }

    return queue.try_push(std::move(snapshot));
}

namespace {

nlohmann::json snapshot_to_json_doc(const AddonStateSnapshot& s) {
    nlohmann::json out;
    out["pid"] = s.process_id;

    nlohmann::json preset;
    preset["path"]       = s.preset_path;
    preset["name"]       = s.preset_name;
    preset["collection"] = s.preset_collection;
    out["preset"] = preset;

    out["effects"] = { {"enabled", s.effects_enabled} };

    nlohmann::json display;
    display["width"]  = s.display_width;
    display["height"] = s.display_height;
    display["aspect_ratio"] = std::round(s.display_aspect_ratio * 1000.0f) / 1000.0f;
    display["screen_type"]  = s.display_screen_type;
    out["display"] = display;

    if (s.include_definitions) {
        nlohmann::json defs;
        for (const auto& [k, v] : s.definitions) defs[k] = v;
        out["definitions"] = defs;

        nlohmann::json props;
        for (const auto& [k, v] : s.static_properties) props[k] = v;
        out["static_properties"] = props;
    }

    return out;
}

} // namespace

std::string snapshot_to_json_string(const AddonStateSnapshot& s, int indent) {
    return snapshot_to_json_doc(s).dump(indent);
}

bool write_snapshot_to_disk(const AddonStateSnapshot& s) {
    const auto doc = snapshot_to_json_doc(s);

    try {
        const auto path = std::filesystem::absolute(kStateFilename);
        const auto tmp  = std::filesystem::path(path).concat(".tmp");
        {
            std::ofstream file(tmp);
            file << doc.dump(4);
        }
        std::filesystem::rename(tmp, path);
        logging::debug(std::format("addon_state: wrote {}", path.string()));
        return true;
    } catch (const std::exception& e) {
        logging::error(std::string("addon_state: failed to write state file: ") + e.what());
        return false;
    }
}

} // namespace shadingway::core
