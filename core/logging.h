// shadingway/core/logging.h
// Thin wrappers over reshade::log::message with level-tagged helpers and a
// debug-mode gate. Extracted from the original monolithic dllmain.cpp; behavior
// is unchanged (each call still routes synchronously to ReShade's log).

#pragma once

#include <reshade.hpp>
#include <string>
#include <vector>

namespace shadingway::logging {

// Set by the addon at startup from the user's shadingway-settings.json. When
// false, debug() is a no-op.
void set_debug_mode(bool enabled);
bool debug_mode_enabled();

void message(reshade::log::level level, const std::string& msg);
void debug(const std::string& msg);
void info(const std::string& msg);
void warning(const std::string& msg);
void error(const std::string& msg);

// In-memory ring buffer for the instrumentation API's /api/v1/log/recent.
// Captures everything that goes through this module so an external tool can
// fetch logs without alt-tabbing to ReShade's log file.
struct LogEntry {
    uint64_t seq = 0;                  // monotonic across the session
    int      level = 0;                // matches reshade::log::level enum
    uint64_t timestamp_us = 0;
    std::string message;
};

std::vector<LogEntry> recent_logs(std::size_t limit = 128);

} // namespace shadingway::logging
