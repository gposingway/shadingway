// shadingway/core/preset_info.h
//
// Parses the current ReShade preset path into {path, name, collection} for
// JSON output. The "collection" segment is the directory immediately under
// reshade-presets/, matching the gposingway convention. Extracted from the
// original dllmain.cpp; behavior is unchanged.

#pragma once

#include <string>
#include <string_view>

namespace shadingway::core {

struct PresetInfo {
    std::string path;
    std::string name = "(unknown)";
    std::string collection = "(unknown)";
};

// Builds a PresetInfo from the current preset path. Empty path → returns
// defaults with warning.
PresetInfo parse_preset_info(std::string_view current_preset_path);

} // namespace shadingway::core
