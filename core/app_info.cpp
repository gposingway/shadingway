// shadingway/core/app_info.cpp

#include "pch.h"
#include "app_info.h"

#include "settings.h"

#include <mutex>

namespace shadingway::core {

namespace {

std::mutex g_mutex;
ffxiv::TargetInfo g_target;
integration::RestInfo g_rest;

} // namespace

void set_target_info(const ffxiv::TargetInfo& info) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_target = info;
}

void set_rest_info(const integration::RestInfo& info) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_rest = info;
}

ffxiv::TargetInfo get_target_info() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_target;
}

integration::RestInfo get_rest_info() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_rest;
}

const char* resolve_effective_mode_string() {
    const auto s = current_settings();
    switch (s.mode.force) {
        case ForcedMode::Cooperative: return "cooperative";
        case ForcedMode::Standalone:  return "standalone";
        case ForcedMode::Auto:
        default:
            return get_rest_info().detected ? "cooperative" : "standalone";
    }
}

bool publishing_armed() {
    const auto s = current_settings();
    switch (s.mode.force) {
        case ForcedMode::Cooperative: return false;
        case ForcedMode::Standalone:  return true;
        case ForcedMode::Auto:
        default:
            return !get_rest_info().detected;
    }
}

} // namespace shadingway::core
