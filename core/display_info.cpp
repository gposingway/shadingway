// shadingway/core/display_info.cpp

#include "pch.h"
#include "display_info.h"

#include "logging.h"

#include <format>

namespace shadingway::core {

std::string determine_screen_type(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) return "unknown";

    const uint64_t total_pixels = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);

    if (total_pixels >= 33177600) return "8k";       // 7680x4320
    if (total_pixels >=  8294400) return "4k";       // 3840x2160
    if (total_pixels >=  3686400) return "2k";       // 2560x1440
    if (total_pixels >=  2073600) return "1080p";    // 1920x1080
    if (total_pixels >=   921600) return "720p";     // 1280x720
    if (total_pixels >=   480000) return "480p";     // 800x600
    return "low-res";
}

DisplayInfo get_display_info(reshade::api::effect_runtime* runtime) {
    DisplayInfo info;
    if (runtime == nullptr) {
        logging::warning("display_info: runtime is nullptr; returning defaults");
        return info;
    }

    uint32_t width = 0, height = 0;
    runtime->get_screenshot_width_and_height(&width, &height);

    info.width = width;
    info.height = height;
    if (height > 0) {
        info.aspect_ratio = static_cast<float>(width) / static_cast<float>(height);
    }
    info.screen_type = determine_screen_type(width, height);

    logging::debug(std::format(
        "display_info: {}x{} ratio={:.3f} type={}",
        width, height, info.aspect_ratio, info.screen_type));
    return info;
}

} // namespace shadingway::core
