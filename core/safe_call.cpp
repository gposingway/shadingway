// shadingway/core/safe_call.cpp

#include "pch.h"
#include "safe_call.h"

#include "boot_sequencer.h"
#include "logging.h"

#include <Windows.h>
#include <format>

namespace shadingway::core
{

    void ModuleHealth::register_module(ModuleId id, std::string display_name,
                                       std::function<void()> on_auto_disable)
    {
        const auto idx = static_cast<std::size_t>(id);
        if (idx >= kModuleCount)
            return;
        {
            std::lock_guard lock(cold_mutex_);
            auto &cd = cold_[idx];
            cd.display_name = std::move(display_name);
            cd.on_auto_disable = std::move(on_auto_disable);
            cd.registered = true;
        }
        enabled_[idx].store(true, std::memory_order_release);
        auto_disabled_[idx].store(false, std::memory_order_release);
        ::shadingway::logging::info(
            std::string("module_health: registered '") + module_id_string(id) + "'");
    }

    void ModuleHealth::report_failure(ModuleId id, std::string_view error_msg) noexcept
    {
        const auto idx = static_cast<std::size_t>(id);
        if (idx >= kModuleCount)
        {
            ::shadingway::logging::warning(
                std::string("module_health: failure from unknown ModuleId index ") +
                std::to_string(idx) + ": " + std::string(error_msg));
            return;
        }
        failures_[idx].fetch_add(1, std::memory_order_relaxed);

        bool should_disable = false;
        bool was_registered = false;
        std::function<void()> disable_cb;
        {
            std::lock_guard lock(cold_mutex_);
            auto &cd = cold_[idx];
            was_registered = cd.registered;
            const auto now = std::chrono::steady_clock::now();
            cd.last_failure_time = now;
            cd.last_error.assign(error_msg.data(), error_msg.size());
            if (cd.failures_in_window == 0 ||
                std::chrono::duration_cast<std::chrono::seconds>(now - cd.first_failure_in_window).count() > kFailureWindowSec)
            {
                cd.first_failure_in_window = now;
                cd.failures_in_window = 1;
            }
            else
            {
                ++cd.failures_in_window;
            }
            if (cd.failures_in_window >= kFailureThreshold &&
                enabled_[idx].load(std::memory_order_acquire))
            {
                should_disable = true;
                disable_cb = cd.on_auto_disable; // snapshot for invocation outside the lock
            }
        }

        if (!was_registered)
        {
            ::shadingway::logging::warning(
                std::string("module_health: unregistered failure from '") +
                module_id_string(id) + "': " + std::string(error_msg));
            return;
        }

        ::shadingway::logging::warning(
            std::string("module_health: failure in '") + module_id_string(id) + "': " +
            std::string(error_msg));

        if (should_disable)
        {
            enabled_[idx].store(false, std::memory_order_release);
            auto_disabled_[idx].store(true, std::memory_order_release);
            ::shadingway::logging::error(
                std::string("module_health: AUTO-DISABLED '") + module_id_string(id) +
                "' after " + std::to_string(kFailureThreshold) +
                " failures within " + std::to_string(kFailureWindowSec) + "s");
            if (disable_cb)
            {
                try
                {
                    disable_cb();
                }
                catch (const std::exception &ex)
                {
                    ::shadingway::logging::error(
                        std::string("module_health: on_auto_disable callback for '") +
                        module_id_string(id) + "' threw: " + ex.what());
                }
                catch (...)
                {
                    // ignored - last-resort barrier
                }
            }
        }
    }

    void ModuleHealth::reenable(ModuleId id)
    {
        const auto idx = static_cast<std::size_t>(id);
        if (idx >= kModuleCount)
            return;
        {
            std::lock_guard lock(cold_mutex_);
            cold_[idx].failures_in_window = 0;
        }
        enabled_[idx].store(true, std::memory_order_release);
        auto_disabled_[idx].store(false, std::memory_order_release);
        ::shadingway::logging::info(
            std::string("module_health: re-enabled '") + module_id_string(id) + "'");
    }

    void ModuleHealth::reenable(std::string_view id_str)
    {
        const auto id = module_id_from_string(id_str);
        if (id == ModuleId::_Count)
            return;
        reenable(id);
    }

    void ModuleHealth::force_disable(ModuleId id)
    {
        const auto idx = static_cast<std::size_t>(id);
        if (idx >= kModuleCount)
            return;
        enabled_[idx].store(false, std::memory_order_release);
        auto_disabled_[idx].store(false, std::memory_order_release);
        ::shadingway::logging::info(
            std::string("module_health: force-disabled '") + module_id_string(id) + "'");
    }

    void ModuleHealth::force_disable(std::string_view id_str)
    {
        const auto id = module_id_from_string(id_str);
        if (id == ModuleId::_Count)
            return;
        force_disable(id);
    }

    std::vector<ModuleHealth::ModuleInfo> ModuleHealth::snapshot() const
    {
        std::vector<ModuleInfo> out;
        out.reserve(kModuleCount);
        std::lock_guard lock(cold_mutex_);
        for (std::size_t i = 0; i < kModuleCount; ++i)
        {
            const auto &cd = cold_[i];
            if (!cd.registered)
                continue;
            ModuleInfo m;
            m.id = module_id_string(static_cast<ModuleId>(i));
            m.display_name = cd.display_name;
            m.invocation_count = invocations_[i].load(std::memory_order_relaxed);
            m.failure_count = failures_[i].load(std::memory_order_relaxed);
            m.auto_disabled = auto_disabled_[i].load(std::memory_order_acquire);
            const bool enabled = enabled_[i].load(std::memory_order_acquire);
            if (!enabled)
                m.status = Status::Disabled;
            else if (m.failure_count)
                m.status = Status::Degraded;
            else
                m.status = Status::Healthy;
            m.last_error = cd.last_error;
            if (cd.last_failure_time.time_since_epoch().count() > 0)
            {
                m.last_failure_micros =
                    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                              cd.last_failure_time.time_since_epoch())
                                              .count());
            }
            out.push_back(std::move(m));
        }
        return out;
    }

    ModuleHealth &module_health()
    {
        static ModuleHealth h;
        return h;
    }

    // ─────────────────────────────────────────────────────────────────────
    // detail::seh_dispatch + boot_gate_open
    // ─────────────────────────────────────────────────────────────────────

    namespace detail
    {

        static int seh_filter_record(ModuleId module_id, unsigned int code) noexcept
        {
            const auto label = format_seh_code(code);
            module_health().report_failure(module_id, std::string("SEH: ") + label);
            return EXCEPTION_EXECUTE_HANDLER;
        }

        bool seh_dispatch(ModuleId module_id, void (*fn)(void *), void *arg) noexcept
        {
            // No local C++ objects with destructors in THIS function - MSVC
            // restricts mixing object unwinding with __try/__except.
            __try
            {
                fn(arg);
                return true;
            }
            __except (seh_filter_record(module_id, GetExceptionCode()))
            {
                return false;
            }
        }

        bool boot_gate_open(ModuleId module_id) noexcept
        {
            return ::shadingway::core::boot_sequencer().module_ready(module_id);
        }

        std::string format_seh_code(unsigned int code)
        {
            switch (code)
            {
            case EXCEPTION_ACCESS_VIOLATION:
                return "ACCESS_VIOLATION (0xC0000005)";
            case EXCEPTION_DATATYPE_MISALIGNMENT:
                return "DATATYPE_MISALIGNMENT";
            case EXCEPTION_BREAKPOINT:
                return "BREAKPOINT";
            case EXCEPTION_SINGLE_STEP:
                return "SINGLE_STEP";
            case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
                return "ARRAY_BOUNDS_EXCEEDED";
            case EXCEPTION_FLT_DENORMAL_OPERAND:
                return "FLT_DENORMAL_OPERAND";
            case EXCEPTION_FLT_DIVIDE_BY_ZERO:
                return "FLT_DIVIDE_BY_ZERO";
            case EXCEPTION_FLT_INEXACT_RESULT:
                return "FLT_INEXACT_RESULT";
            case EXCEPTION_FLT_INVALID_OPERATION:
                return "FLT_INVALID_OPERATION";
            case EXCEPTION_FLT_OVERFLOW:
                return "FLT_OVERFLOW";
            case EXCEPTION_FLT_STACK_CHECK:
                return "FLT_STACK_CHECK";
            case EXCEPTION_FLT_UNDERFLOW:
                return "FLT_UNDERFLOW";
            case EXCEPTION_INT_DIVIDE_BY_ZERO:
                return "INT_DIVIDE_BY_ZERO";
            case EXCEPTION_INT_OVERFLOW:
                return "INT_OVERFLOW";
            case EXCEPTION_PRIV_INSTRUCTION:
                return "PRIV_INSTRUCTION";
            case EXCEPTION_IN_PAGE_ERROR:
                return "IN_PAGE_ERROR";
            case EXCEPTION_ILLEGAL_INSTRUCTION:
                return "ILLEGAL_INSTRUCTION";
            case EXCEPTION_NONCONTINUABLE_EXCEPTION:
                return "NONCONTINUABLE";
            case EXCEPTION_STACK_OVERFLOW:
                return "STACK_OVERFLOW";
            case EXCEPTION_INVALID_DISPOSITION:
                return "INVALID_DISPOSITION";
            case EXCEPTION_GUARD_PAGE:
                return "GUARD_PAGE";
            case EXCEPTION_INVALID_HANDLE:
                return "INVALID_HANDLE";
            default:
                return std::format("SEH_0x{:08X}", code);
            }
        }

    } // namespace detail

} // namespace shadingway::core
