// shadingway/dllmain.cpp
//
// Phase 0 entry point. Responsibilities (kept deliberately thin):
//   - Register the addon and ReShade event handlers in DllMain.
//   - Lazy-start the DiagnosticsWorker on the first init_device event (cannot
//     spawn threads from DllMain due to the Windows loader lock).
//   - Route on_preset_change / on_technique_state_change events to the worker
//     via publish_snapshot() - no synchronous disk writes on the event thread.
//   - Stop the worker when the last device is destroyed, with a defensive
//     fallback in DLL_PROCESS_DETACH.
//
// All actual logic lives in core/, pipeline/, ui/. This file is the wiring.

#include "pch.h"

#include "core/activity_controller.h"
#include "core/addon_state.h"
#include "core/app_info.h"
#include "core/boot_sequencer.h"
#include "core/rendering_steady.h"
#include "core/diagnostics_worker.h"
#include "core/discovery_cache.h"
#include "core/instrumentation_server.h"
#include "core/logging.h"
#include "core/ops_jobs.h"
#include "core/safe_call.h"
#include "core/settings.h"
#include "core/training_controller.h"
#include "ffxiv/seed_loader.h"
#include "ffxiv/signature_registry.h"
#include "ffxiv/target_detector.h"
#include "extraction/constant_extraction.h"
#include "extraction/extraction_manager.h"
#include "extraction/rest_alias_registry.h"
#include "extraction/ui_bypass.h"
#include "integration/rest_detector.h"
#include "pipeline/descriptor_tracking.h"
#include "pipeline/event_router.h"
#include "pipeline/resolution_pipeline.h"
#include "ui/overlay.h"

#include <Windows.h>
#include <atomic>
#include <reshade.hpp>

using namespace shadingway;

namespace
{

    // Globals constructed at DLL load; threads are NOT started until the first
    // init_device event - see ensure_workers_started (cannot spawn threads from
    // DllMain due to the loader lock).
    core::DiagnosticsWorker *g_diagnostics = nullptr;
    core::InstrumentationServer *g_instrumentation = nullptr; // nullptr if disabled

    // Device refcount: when the last device goes away we stop the workers.
    std::atomic<int> g_device_refcount{0};

    // One-shot flag so we only start workers once, even if multiple devices init
    // concurrently.
    std::atomic<bool> g_workers_started{false};

    void ensure_workers_started()
    {
        bool expected = false;
        if (g_workers_started.compare_exchange_strong(expected, true))
        {
            if (g_diagnostics)
                g_diagnostics->start();
            if (g_instrumentation)
                g_instrumentation->start();
            // Stage workers (Hashing → DxbcParsing → SignatureMatching) and the
            // state-machine controller. Safe to spawn threads here - we're on the
            // ReShade event thread, not the DllMain loader-lock thread.
            pipeline::resolution_controller().initialize();
        }
    }

    void ensure_workers_stopped()
    {
        bool was_started = g_workers_started.exchange(false);
        if (was_started)
        {
            pipeline::resolution_controller().shutdown();
            if (g_instrumentation)
                g_instrumentation->stop();
            if (g_diagnostics)
                g_diagnostics->stop();
        }
    }

    // --- ReShade event handlers ---

    void on_init_device(reshade::api::device *device)
    {
        const auto prev = g_device_refcount.fetch_add(1, std::memory_order_acq_rel);
        if (prev > 0)
        {
            // Second+ init = a recreation. Mark the render loop as unsteady
            // until presents resume and we accumulate enough quiet frames.
            core::rendering_steady().note_device_recreated();
        }
        ensure_workers_started();
        core::boot_sequencer().note_device_ready();
        // Bootstrapping → Discovering on first device-init. No-op on subsequent
        // device events (the transition is idempotent).
        core::activity_controller().transition_to_discovering();
        pipeline::descriptor_tracking::descriptor_tracker().on_init_device(device);
        extraction::extraction_manager().on_init_device(device);
        extraction::constant_extraction().on_init_device(device);
        extraction::ui_bypass().on_init_device(device);
    }

    void on_destroy_device(reshade::api::device *device)
    {
        extraction::ui_bypass().on_destroy_device(device);
        extraction::constant_extraction().on_destroy_device(device);
        extraction::extraction_manager().on_destroy_device(device);
        pipeline::descriptor_tracking::descriptor_tracker().on_destroy_device(device);
        core::boot_sequencer().note_device_destroyed();
        const int prev = g_device_refcount.fetch_sub(1, std::memory_order_acq_rel);
        if (prev == 1)
        {
            // Last device gone - stop workers. Subsequent device re-init (rare)
            // will restart them via g_workers_started's exchange().
            ensure_workers_stopped();
        }
    }

    void on_preset_change(reshade::api::effect_runtime *runtime, const char *path)
    {
        logging::info(std::string("on_preset_change: path=") + (path ? path : "(nullptr)"));
        core::set_current_preset_path(path ? path : "");
        if (g_diagnostics != nullptr)
        {
            core::publish_snapshot(runtime, g_diagnostics->queue());
        }
    }

    bool on_technique_state_change(reshade::api::effect_runtime *runtime,
                                   reshade::api::effect_technique /*technique*/,
                                   bool /*enabled*/)
    {
        if (g_diagnostics != nullptr)
        {
            core::publish_snapshot(runtime, g_diagnostics->queue());
        }
        return false;
    }

} // namespace

// --- DLL entry point ---

BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID /*lpReserved*/)
{
    switch (fdwReason)
    {
    case DLL_PROCESS_ATTACH:
    {
        if (!reshade::register_addon(hModule))
        {
            return FALSE;
        }

        // Load settings synchronously (single small JSON read; no threading).
        const auto settings = core::load_settings();
        core::set_initial_settings(settings);
        logging::set_debug_mode(settings.logging.debug_mode);

        // Register every safe_call-protected module BEFORE event handlers
        // start firing. Each module's disable callback releases its
        // runtime hooks when the failure policy auto-disables it. Order
        // doesn't matter for registration - only for the disable callbacks
        // (which fire one-at-a-time on demand).
        {
            using namespace core;
            auto &h = module_health();
            h.register_module(modules::kEventRouter, "Event Router");
            h.register_module(modules::kDescriptorTracking, "Descriptor Tracking");
            h.register_module(modules::kConstantExtraction, "Constant Extraction");
            h.register_module(modules::kConstantDiscovery, "Constant Discovery");
            h.register_module(modules::kRtCensus, "RT Census");
            h.register_module(modules::kSrvCensus, "SRV Census");
            h.register_module(modules::kExtractionManager, "Extraction (production)");
            h.register_module(modules::kProbe, "Extraction (probe)");
            h.register_module(modules::kUiBypass, "UI Bypass",
                              []()
                              { extraction::ui_bypass().set_enabled(false); });
            h.register_module(modules::kStateTracking, "State Tracking");
            h.register_module(modules::kResolutionPipeline, "Resolution Pipeline");
            h.register_module(modules::kSignatureMatching, "Signature Matching");
        }

        // Boot sequencer: declare each module's minimum required boot phase.
        // Modules whose phase requirement isn't met short-circuit at the
        // safe_call boundary - invisible no-op, no crashes from racing the
        // game's own startup. Most modules need only DeviceReady; UI Bypass
        // is the heavyweight that requires PipelinesStable (the game has
        // stopped streaming new shaders) because render_effects() touches
        // the back buffer + active pipeline state that only stabilises late.
        {
            using namespace core;
            auto &bs = boot_sequencer();
            bs.initialize();
            bs.register_required_phase(modules::kEventRouter, BootPhase::AddonLoaded);
            bs.register_required_phase(modules::kDescriptorTracking, BootPhase::DeviceReady);
            bs.register_required_phase(modules::kConstantExtraction, BootPhase::DeviceReady);
            bs.register_required_phase(modules::kConstantDiscovery, BootPhase::DeviceReady);
            bs.register_required_phase(modules::kRtCensus, BootPhase::DeviceReady);
            bs.register_required_phase(modules::kSrvCensus, BootPhase::DeviceReady);
            bs.register_required_phase(modules::kExtractionManager, BootPhase::RuntimeReady);
            bs.register_required_phase(modules::kProbe, BootPhase::RuntimeReady);
            bs.register_required_phase(modules::kUiBypass, BootPhase::PipelinesStable);
            bs.register_required_phase(modules::kStateTracking, BootPhase::DeviceReady);
            bs.register_required_phase(modules::kResolutionPipeline, BootPhase::AddonLoaded);
            bs.register_required_phase(modules::kSignatureMatching, BootPhase::DeviceReady);
        }

        // ActivityController: tool-level Bootstrapping → Discovering → Settled
        // gate. Modules consult activity_controller().is_settled() to short-
        // circuit their discovery/analysis machinery once the steady-state
        // hash set + extraction targets are confirmed.
        core::activity_controller().initialize();

        // RenderingSteady: sliding-window watchdog for transient render
        // discontinuities (pauses, alt-tab, runtime/device recreation,
        // pipeline surge). UI Bypass and any other code that risks SEH
        // during a render-loop transition consults is_steady() before
        // touching ReShade state.
        core::rendering_steady().initialize();

        // Run cheap, synchronous detectors here (Win32 file IO only, no thread
        // creation, no LoadLibrary) so /status and /info have real data
        // immediately. These are safe in DllMain loader-lock context.
        const auto target_info = ffxiv::detect_target();
        core::set_target_info(target_info);
        const auto rest_info = integration::detect_rest(hModule);
        core::set_rest_info(rest_info);

        // v0.22 — install the seed truth before anything else reads from the
        // Layer-1 maps. Precedence: shadingway-seed-hashes.ini > REST INI >
        // embedded compile-time arrays. The embedded fallback is a safety
        // net for first-launch when neither INI is present.
        {
            const auto seed = ffxiv::load_seed();
            logging::info(std::format(
                "DllMain: seed loaded from {} ({} pixel + {} compute hashes across {} groups)",
                ffxiv::seed_source_name(seed.source),
                seed.pixel_hashes_loaded,
                seed.compute_hashes_loaded,
                seed.groups_present));
            for (const auto& w : seed.warnings) {
                logging::warning(w);
            }
        }

        // v0.16.8: load the discovery cache. If the cache's exe_version
        // matches the live target's, replay all discovered (crc32 → group)
        // tuples into the runtime hash overrides and force-promote any
        // cached constants. Cold-start sessions on a known exe skip the
        // long Discovering window entirely. Pure file I/O - safe under the
        // loader lock.
        if (target_info.detected && !target_info.file_version.empty())
        {
            const bool cache_hit = core::apply_discovery_cache_if_matching(
                target_info.file_version);
            core::activity_controller().set_cache_hit(cache_hit);
            if (cache_hit)
            {
                logging::info("DllMain: discovery cache HIT - fast-path validation will start "
                              "after FirstPresent");
            }
        }

        // Register a callback so that once we reach Settled, we persist the
        // current state of discovered hashes + promoted constants. Next
        // launch on the same exe will load that cache and fast-path.
        core::activity_controller().on_enter_settled([target_info]()
                                                     {
            if (!target_info.detected || target_info.file_version.empty()) return;
            core::save_current_state_to_cache(target_info.file_version, target_info.exe_path); });
        // v0.16: in Cooperative mode (REST present), default UI bypass to
        // OFF. REST already does the bypass; we don't compete unless the
        // user explicitly opts in via the API.
        if (rest_info.detected)
        {
            extraction::ui_bypass().set_enabled(false);
            logging::info("DllMain: REST detected → ui_bypass defaulted to OFF (cooperative mode)");
        }

        // Initialize the signature registry: load shadingway-signatures.json
        // if present, else seed from built-in defaults and write the file.
        // This call is safe at loader-lock context - only filesystem I/O,
        // no thread creation.
        ffxiv::signature_registry().initialize();

        // v0.20 — initialize the REST-compat alias registry. Same lifecycle as
        // signature_registry: load shadingway-rest-aliases.json if present,
        // else seed an empty table and write the file. Aliases are consumed
        // during constant_extraction's effect-runtime resync to bind
        // REST-targeted .fx uniforms (`< source = "mat_Proj" >`) to the
        // matching Shadingway-promoted constant.
        extraction::rest_alias_registry().initialize();

        // v0.22 — Phase 3: initialize the unified TrainingController.
        // Loads shadingway-trained.json if present (consolidated artifact),
        // otherwise notes the legacy registries already loaded their own
        // files and the next training cycle will produce the unified file.
        // Lifecycle observability is exposed via /api/v1/training/lifecycle.
        core::training_controller().initialize();

        // Register the one-shot operational Jobs (persist-dump, re-resolve,
        // fidelity-test, bundle-export, reload-effects). They live in the
        // global JobRegistry; the overlay and the HTTP API both render them
        // through the same surface. No threads started here.
        core::register_ops_jobs();

        // Allocate (don't start) the diagnostics worker and, if opted in, the
        // instrumentation server. Threads start on first init_device event.
        g_diagnostics = new core::DiagnosticsWorker();
        if (settings.instrumentation.enabled)
        {
            g_instrumentation = new core::InstrumentationServer(settings.instrumentation);
            logging::info("DllMain: instrumentation server enabled (will start on first device init)");
        }

        reshade::register_event<reshade::addon_event::init_device>(on_init_device);
        reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
        reshade::register_event<reshade::addon_event::reshade_set_current_preset_path>(on_preset_change);
        reshade::register_event<reshade::addon_event::reshade_set_technique_state>(on_technique_state_change);

        // Phase 1: pipeline observation. All event handlers here are no-action
        // (we don't suppress draws, don't modify state) - purely observational.
        pipeline::event_router::register_events();

        ui::register_overlay();

        logging::info("DllMain: addon registered (Phase 1 - observation)");
        break;
    }

    case DLL_PROCESS_DETACH:
    {
        logging::info("DllMain: detach");

        ui::unregister_overlay();

        pipeline::event_router::unregister_events();

        reshade::unregister_event<reshade::addon_event::reshade_set_technique_state>(on_technique_state_change);
        reshade::unregister_event<reshade::addon_event::reshade_set_current_preset_path>(on_preset_change);
        reshade::unregister_event<reshade::addon_event::destroy_device>(on_destroy_device);
        reshade::unregister_event<reshade::addon_event::init_device>(on_init_device);

        // Defensive: ensure all workers are stopped even if destroy_device
        // never fired. Workers only do file I/O, queue waits, and the
        // httplib::Server::listen() loop, which we explicitly unblock via
        // svr.stop() in InstrumentationServer::on_stop_requested().
        ensure_workers_stopped();
        if (g_instrumentation != nullptr)
        {
            delete g_instrumentation;
            g_instrumentation = nullptr;
        }
        if (g_diagnostics != nullptr)
        {
            delete g_diagnostics;
            g_diagnostics = nullptr;
        }

        reshade::unregister_addon(hModule);
        break;
    }

    case DLL_THREAD_ATTACH:
    case DLL_THREAD_DETACH:
        break;
    }
    return TRUE;
}

// --- Required addon metadata exports ---

namespace
{
    const char *kAddonName = "Shadingway";
    const char *kAddonDescription = "FFXIV-specialized ReShade addon: exposes ReShade configuration to external tools, with engine-data extraction and self-healing shader-hash discovery layered in progressively.";
    const char *kAddonAuthor = "Leon Aquitaine";
} // namespace

extern "C"
{
    __declspec(dllexport) const char *NAME = kAddonName;
    __declspec(dllexport) const char *DESCRIPTION = kAddonDescription;
    __declspec(dllexport) const char *AUTHOR = kAddonAuthor;
}
