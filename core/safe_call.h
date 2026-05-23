// shadingway/core/safe_call.h
//
// Boundary defense for ReShade event handlers. Wraps every handler body
// in both a C++ try/catch AND a Windows SEH __try/__except. Records
// failures against a named module; after a configurable failure threshold
// in a configurable window, the module auto-disables - preventing
// repeat crashes while leaving healthy subsystems running.
//
// Design principle: NEVER crash the game. Any exception or native fault
// inside our code is caught at the ReShade-to-shadingway boundary,
// logged with full context, and the offending module is taken offline.
//
// v0.16.5 - feather-touch synchronization. The previous implementation
// took three `std::shared_lock<std::shared_mutex>` acquisitions on every
// safe_call invocation (is_enabled, boot_gate_open, note_invocation)
// plus three string-keyed `unordered_map` lookups. At ~80M events per
// session, that was 16-32 seconds of pure sync overhead. The new
// implementation uses `ModuleId` enum + fixed-size atomic arrays:
//   * is_enabled       → 1 relaxed atomic load (~2 ns)
//   * boot_gate_open   → 1 relaxed atomic load (~2 ns)
//   * note_invocation  → 1 relaxed atomic fetch_add (~3 ns)
// Total: ~7 ns of synchronization per event. No lock, no hash, no string.
//
// Usage:
//
//   void on_map_buffer_region(...) {
//       metrics::ScopedTimer _t(metrics::Category::MapBufferRegion);
//       if (!g_enabled.load(std::memory_order_acquire)) return;
//       core::safe_call(modules::kConstantExtraction, [&]() {
//           // ... handler body here ...
//       });
//   }
//
// Behavior on failure:
//   1. The exception is caught (C++ or SEH variant)
//   2. ModuleHealth records the failure (count, timestamp, message)
//   3. If failure count crosses threshold within window, module is
//      auto-disabled
//   4. Module's registered disable callback fires (if any) so the module
//      can release runtime resources (texture bindings, etc.)
//   5. Subsequent safe_call invocations for that module short-circuit
//      to no-op until manually re-enabled
//   6. Other modules continue to function

#pragma once

#include "module_id.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace shadingway::core
{

    class ModuleHealth
    {
    public:
        enum class Status : uint8_t
        {
            Healthy = 0,
            Degraded = 1,
            Disabled = 2,
        };

        // Failure threshold + window. Tunable defaults; conservative to avoid
        // false positives but quick to catch obviously broken modules.
        static constexpr int kFailureThreshold = 3;
        static constexpr int kFailureWindowSec = 60;

        struct ModuleInfo
        {
            std::string id; // snake_case (from module_id_string)
            std::string display_name;
            Status status = Status::Healthy;
            uint64_t invocation_count = 0;
            uint64_t failure_count = 0;
            uint64_t last_failure_micros = 0;
            std::string last_error;
            bool auto_disabled = false;
        };

        // Registers a module with an optional disable callback. Pre-allocates
        // the slot indexed by `id`. Cheap; called once per module at addon
        // init. Order of registration does not matter - slots are pre-sized.
        void register_module(ModuleId id, std::string display_name,
                             std::function<void()> on_auto_disable = {});

        // Hot-path fast path. One relaxed atomic load (~2 ns). No lock, no hash.
        bool is_enabled(ModuleId id) const noexcept
        {
            const auto idx = static_cast<std::size_t>(id);
            if (idx >= kModuleCount)
                return true;
            return enabled_[idx].load(std::memory_order_relaxed);
        }

        // Hot-path fast path. One relaxed atomic fetch_add (~3 ns).
        void note_invocation(ModuleId id) noexcept
        {
            const auto idx = static_cast<std::size_t>(id);
            if (idx >= kModuleCount)
                return;
            invocations_[idx].fetch_add(1, std::memory_order_relaxed);
        }

        // Cold path (failure recording). Takes cold_mutex_ briefly to update
        // the failure window + last_error; never blocks the hot path.
        void report_failure(ModuleId id, std::string_view error_msg) noexcept;

        // Manual: re-enable a disabled module. Resets failure window.
        void reenable(ModuleId id);
        // String-keyed alias used by HTTP API + overlay button handlers.
        void reenable(std::string_view id_str);

        // Manual: force-disable a module without invoking its callback (caller
        // is responsible for any cleanup).
        void force_disable(ModuleId id);
        void force_disable(std::string_view id_str);

        // Snapshot of all registered modules - for overlay / API.
        std::vector<ModuleInfo> snapshot() const;

    private:
        // Hot-path atomic arrays - one slot per ModuleId. Relaxed loads on
        // the hot path (microseconds-stale view is acceptable; the worst
        // outcome is one extra invocation of a freshly-disabled module).
        std::array<std::atomic<bool>, kModuleCount> enabled_{};
        std::array<std::atomic<bool>, kModuleCount> auto_disabled_{};
        std::array<std::atomic<uint64_t>, kModuleCount> invocations_{};
        std::array<std::atomic<uint64_t>, kModuleCount> failures_{};

        // Cold-path metadata - accessed only by register_module / report_failure /
        // snapshot. Lifetime tied to the singleton; mutated under cold_mutex_.
        struct ColdData
        {
            std::string display_name;
            std::function<void()> on_auto_disable;
            std::chrono::steady_clock::time_point first_failure_in_window{};
            int failures_in_window = 0;
            std::chrono::steady_clock::time_point last_failure_time{};
            std::string last_error;
            bool registered = false;
        };
        mutable std::mutex cold_mutex_;
        std::array<ColdData, kModuleCount> cold_;
    };

    ModuleHealth &module_health();

    // ─────────────────────────────────────────────────────────────────────
    // safe_call - the universal boundary-defense wrapper
    // ─────────────────────────────────────────────────────────────────────

    namespace detail
    {
        // SEH dispatch - runs `fn(arg)` under __try/__except.
        bool seh_dispatch(ModuleId module_id,
                          void (*fn)(void *),
                          void *arg) noexcept;

        // Convenience: format an SEH exception code into a short label.
        std::string format_seh_code(unsigned int code);

        // Boot-phase gate. Returns true iff the module's declared boot phase
        // has been reached. Implemented out-of-line in safe_call.cpp to avoid
        // a circular include between safe_call.h and boot_sequencer.h. One
        // relaxed atomic load (~2 ns).
        bool boot_gate_open(ModuleId module_id) noexcept;
    } // namespace detail

    template <typename F>
    bool safe_call(ModuleId module_id, F &&body) noexcept
    {
        auto &health = module_health();
        if (!health.is_enabled(module_id))
            return false;
        if (!detail::boot_gate_open(module_id))
            return false;
        health.note_invocation(module_id);

        bool clean = true;
        try
        {
            using F_t = std::decay_t<F>;
            auto thunk = +[](void *arg) noexcept(false)
            {
                (*static_cast<F_t *>(arg))();
            };
            if (!detail::seh_dispatch(module_id, thunk, std::addressof(body)))
            {
                clean = false;
            }
        }
        catch (const std::exception &e)
        {
            health.report_failure(module_id, e.what());
            clean = false;
        }
        catch (...)
        {
            health.report_failure(module_id, "unknown C++ exception");
            clean = false;
        }
        return clean;
    }

} // namespace shadingway::core
