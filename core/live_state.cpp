// shadingway/core/live_state.cpp

#include "pch.h"
#include "live_state.h"

#include <atomic>

namespace shadingway::core {

namespace {

// std::atomic<std::shared_ptr<T>> is C++20 and supported by MSVC's STL. It
// gives us lock-free atomic load/store semantics for ownership swaps; readers
// never block, writers never block readers.
std::atomic<std::shared_ptr<const AddonStateSnapshot>> g_live_addon_state{nullptr};

} // namespace

void set_live_addon_state(std::shared_ptr<const AddonStateSnapshot> snapshot) {
    g_live_addon_state.store(std::move(snapshot), std::memory_order_release);
}

std::shared_ptr<const AddonStateSnapshot> get_live_addon_state() {
    return g_live_addon_state.load(std::memory_order_acquire);
}

} // namespace shadingway::core
