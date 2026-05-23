// shadingway/core/logging.cpp

#include "../pch.h"
#include "logging.h"

#include <array>
#include <atomic>
#include <chrono>
#include <mutex>

namespace shadingway::logging {

namespace {

std::atomic<bool> g_debug_mode{false};

// In-memory ring of recent log lines.
constexpr std::size_t kRingCapacity = 512;
std::mutex g_ring_mutex;
std::array<LogEntry, kRingCapacity> g_ring{};
std::size_t g_ring_head = 0;
std::size_t g_ring_size = 0;
std::atomic<uint64_t> g_next_seq{1};
const auto g_start_time = std::chrono::steady_clock::now();

uint64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - g_start_time).count();
}

void push_ring(int level, const std::string& msg) {
    LogEntry entry;
    entry.seq = g_next_seq.fetch_add(1, std::memory_order_relaxed);
    entry.level = level;
    entry.timestamp_us = now_us();
    entry.message = msg;

    std::lock_guard<std::mutex> lock(g_ring_mutex);
    g_ring[g_ring_head] = std::move(entry);
    g_ring_head = (g_ring_head + 1) % kRingCapacity;
    if (g_ring_size < kRingCapacity) ++g_ring_size;
}

} // namespace

void set_debug_mode(bool enabled) { g_debug_mode.store(enabled, std::memory_order_relaxed); }
bool debug_mode_enabled() { return g_debug_mode.load(std::memory_order_relaxed); }

void message(reshade::log::level level, const std::string& msg) {
    reshade::log::message(level, msg.c_str());
    push_ring(static_cast<int>(level), msg);
}

void debug(const std::string& msg) {
    if (debug_mode_enabled())
        message(reshade::log::level::debug, msg);
}

void info(const std::string& msg)    { message(reshade::log::level::info, msg); }
void warning(const std::string& msg) { message(reshade::log::level::warning, msg); }
void error(const std::string& msg)   { message(reshade::log::level::error, msg); }

std::vector<LogEntry> recent_logs(std::size_t limit) {
    std::vector<LogEntry> out;
    std::lock_guard<std::mutex> lock(g_ring_mutex);
    if (g_ring_size == 0) return out;

    const std::size_t start = (g_ring_size < kRingCapacity) ? 0 : g_ring_head;
    const std::size_t to_take = std::min(limit, g_ring_size);
    const std::size_t skip = g_ring_size - to_take;
    out.reserve(to_take);
    for (std::size_t i = skip; i < g_ring_size; ++i) {
        const std::size_t idx = (start + i) % kRingCapacity;
        out.push_back(g_ring[idx]);
    }
    return out;
}

} // namespace shadingway::logging
