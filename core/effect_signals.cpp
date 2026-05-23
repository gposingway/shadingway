// shadingway/core/effect_signals.cpp

#include "pch.h"
#include "effect_signals.h"

#include "logging.h"

namespace shadingway::core
{

    EffectSignals &effect_signals()
    {
        static EffectSignals instance;
        return instance;
    }

    void EffectSignals::on_init_effect_runtime(reshade::api::effect_runtime *runtime)
    {
        runtime_.store(runtime, std::memory_order_release);
        publish_all();
        // Initial publish lands BEFORE the first effect compile - no reload
        // needed since the .fx files compile against these defs natively.
        needs_reload_.store(false, std::memory_order_release);
        ::shadingway::logging::info("effect_signals: published ADDON_SHADINGWAY_* preprocessor definitions");
    }

    void EffectSignals::on_destroy_effect_runtime(reshade::api::effect_runtime *runtime)
    {
        auto *expected = runtime;
        runtime_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    }

    void EffectSignals::on_effects_reloaded(reshade::api::effect_runtime *runtime)
    {
        // The reload re-compiled every effect with the current definitions, so
        // any "stale" state we had is now resolved. Clear the flag and stop.
        //
        // v0.18.5 - DO NOT call publish_all() here. set_preprocessor_definition
        // marks effects dirty inside ReShade, which queues ANOTHER reload - and
        // that next reload re-enters this handler, creating an infinite loop.
        // ReShade persists preprocessor definitions across reloads on its own,
        // so the defensive re-publish was both unnecessary AND harmful.
        auto *current = runtime_.load(std::memory_order_acquire);
        if (current == nullptr)
        {
            runtime_.store(runtime, std::memory_order_release);
        }
        needs_reload_.store(false, std::memory_order_release);
    }

    void EffectSignals::set_preserve_ui_active(bool active)
    {
        if (preserve_ui_active_.exchange(active, std::memory_order_acq_rel) == active)
        {
            return;
        }
        auto *rt = runtime_.load(std::memory_order_acquire);
        if (rt == nullptr)
            return;
        publish_one(rt, "ADDON_SHADINGWAY_PRESERVE_UI_ACTIVE", active ? "1" : "0");
        // Value changed after init - compiled effects are stale until reload.
        needs_reload_.store(true, std::memory_order_release);
    }

    void EffectSignals::set_active(bool active)
    {
        if (active_.exchange(active, std::memory_order_acq_rel) == active)
        {
            return;
        }
        auto *rt = runtime_.load(std::memory_order_acquire);
        if (rt == nullptr)
            return;
        publish_one(rt, "ADDON_SHADINGWAY_ACTIVE", active ? "1" : "0");
        needs_reload_.store(true, std::memory_order_release);
    }

    void EffectSignals::publish_all()
    {
        auto *rt = runtime_.load(std::memory_order_acquire);
        if (rt == nullptr)
            return;
        // ADDON_SHADINGWAY (the presence symbol) is published by ReShade itself
        // based on our exported addon NAME - no need to set it here.
        publish_one(rt, "ADDON_SHADINGWAY_ACTIVE",
                    active_.load(std::memory_order_acquire) ? "1" : "0");
        publish_one(rt, "ADDON_SHADINGWAY_PRESERVE_UI_ACTIVE",
                    preserve_ui_active_.load(std::memory_order_acquire) ? "1" : "0");
    }

    void EffectSignals::publish_one(reshade::api::effect_runtime *rt,
                                    const char *name, const char *value)
    {
        rt->set_preprocessor_definition(name, value);
    }

} // namespace shadingway::core
