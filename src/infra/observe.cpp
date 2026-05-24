// shadingway/src/infra/observe.cpp

#include "pch.h"

#include "observe.h"

#include <array>
#include <chrono>
#include <mutex>
#include <unordered_set>

namespace shadingway::observe {

namespace {

constexpr std::size_t kCapacity = 8192;

std::mutex                                            g_mutex;
std::array<nlohmann::json, kCapacity>                 g_ring{};
std::size_t                                           g_head  = 0;
std::size_t                                           g_count = 0;

// Per-frame dedup keys. Cleared on frame boundary so a new frame
// gets a clean slate.
std::unordered_set<uint64_t>                          g_dedup_keys;
uint64_t                                              g_dedup_frame = 0;

const auto                                            g_start_time =
    std::chrono::steady_clock::now();

uint64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - g_start_time).count();
}

} // namespace

void emit(uint64_t frame, std::string category, uint64_t dedup_key,
          nlohmann::json payload) {
    std::lock_guard lock(g_mutex);

    if (frame != g_dedup_frame) {
        g_dedup_keys.clear();
        g_dedup_frame = frame;
    }
    if (dedup_key != 0) {
        if (!g_dedup_keys.insert(dedup_key).second) return;
    }

    // Lift metadata into the JSON record so the query engine can
    // filter on category/frame/timestamp as if they were payload
    // fields.
    if (!payload.is_object()) payload = nlohmann::json::object();
    payload["timestamp_us"] = now_us();
    payload["frame"]        = frame;
    payload["category"]     = std::move(category);

    g_ring[g_head] = std::move(payload);
    g_head = (g_head + 1) % kCapacity;
    if (g_count < kCapacity) ++g_count;
}

std::vector<nlohmann::json> snapshot() {
    std::vector<nlohmann::json> out;
    std::lock_guard lock(g_mutex);
    out.reserve(g_count);
    const std::size_t start = (g_count < kCapacity) ? 0 : g_head;
    for (std::size_t i = 0; i < g_count; ++i) {
        out.push_back(g_ring[(start + i) % kCapacity]);
    }
    return out;
}

} // namespace shadingway::observe
