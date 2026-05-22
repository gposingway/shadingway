// shadingway/core/display_info.h
//
// Display resolution / aspect ratio / screen-type classification. Extracted
// verbatim from the original dllmain.cpp; the behavior (heuristic mapping of
// pixel counts to marketing labels) is preserved bit-for-bit.

#pragma once

#include <cstdint>
#include <reshade.hpp>
#include <string>

namespace shadingway::core {

struct DisplayInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    float aspect_ratio = 0.0f;
    std::string screen_type = "unknown";
};

// Reads the current screenshot dimensions from the runtime and computes
// aspect ratio + screen-type. Safe to call only on the event thread that owns
// the runtime; the returned struct is fully self-contained and can then be
// passed to other threads.
DisplayInfo get_display_info(reshade::api::effect_runtime* runtime);

// Heuristic: pixel-count → marketing label. Pure function, no side effects.
std::string determine_screen_type(uint32_t width, uint32_t height);

} // namespace shadingway::core
