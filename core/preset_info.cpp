// shadingway/core/preset_info.cpp

#include "pch.h"
#include "preset_info.h"

#include "logging.h"

#include <format>
#include <sstream>

namespace shadingway::core {

PresetInfo parse_preset_info(std::string_view current_preset_path) {
    PresetInfo info;
    info.path = std::string(current_preset_path);

    if (current_preset_path.empty()) {
        logging::warning("preset_info: current_preset_path is empty");
        return info;
    }

    // Filename → preset name (strip the .ini extension).
    const size_t last_slash = current_preset_path.find_last_of("\\/");
    const std::string_view filename =
        (last_slash == std::string_view::npos)
            ? current_preset_path
            : current_preset_path.substr(last_slash + 1);
    const size_t ini_ext = filename.rfind(".ini");
    info.name = (ini_ext != std::string_view::npos)
        ? std::string(filename.substr(0, ini_ext))
        : std::string(filename);

    // Collection = first path segment under "reshade-presets/".
    const size_t collection_anchor = current_preset_path.find("reshade-presets");
    if (collection_anchor != std::string_view::npos) {
        const size_t collection_start = collection_anchor + std::string_view("reshade-presets").length();
        if (collection_start < current_preset_path.length()) {
            std::string collection_path(current_preset_path.substr(collection_start));
            if (collection_path.starts_with("\\") || collection_path.starts_with("/"))
                collection_path = collection_path.substr(1);

            std::stringstream ss(collection_path);
            std::string segment;
            if (std::getline(ss, segment, '\\') || std::getline(ss, segment, '/'))
                info.collection = segment;
            else
                info.collection = collection_path;
        }
    }

    logging::debug(std::format(
        "preset_info: path={} name={} collection={}",
        info.path, info.name, info.collection));
    return info;
}

} // namespace shadingway::core
