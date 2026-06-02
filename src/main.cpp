// shadingway/src/main.cpp
//
// Composition root. Replaces v0.22's dllmain.cpp.
//
// Responsibilities:
//   - ReShade addon registration (init/destroy lifecycle)
//   - Wire up the singletons: state_repository, classification_service
//   - Load any persisted state from disk
//   - Save state on graceful unload
//
// Event handlers will be added incrementally as the
// ObservationFeed / reshade_bridge land.

#include "pch.h"

#include "api/server.h"
#include "composition.h"
#include "domain/classification_service.h"
#include "domain/configuration.h"
#include "domain/publishing_service.h"
#include "domain/session.h"
#include "domain/ui_bypass_service.h"
#include "infra/addon_paths.h"
#include "infra/game_target.h"
#include "infra/logging.h"
#include "infra/reshade_bridge.h"
#include "infra/rest.h"
#include "infra/signature_evaluator.h"
#include "infra/state_repository.h"
#include "ui/overlay.h"

#include <Windows.h>

// ─────────────────────────────────────────────────────────────────────
// Addon metadata (ReShade requirement)
// ─────────────────────────────────────────────────────────────────────

extern "C" __declspec(dllexport) const char *NAME        = "Shadingway";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
    "FFXIV toolkit addon for ReShade — engine data exposure, HUD-aware "
    "effects rendering, patch-survival shader classification.";

// ─────────────────────────────────────────────────────────────────────
// Addon lifecycle
// ─────────────────────────────────────────────────────────────────────

namespace shadingway::composition {

// Forward decl: apply_publishing_mode calls apply_ui_bypass at the
// end so the cooperative-mode gate re-evaluates whenever the mode
// settles. Definition lives further down with the other apply_*
// helpers.
void apply_ui_bypass();

void wire_classification_service() {
    auto& cs = shadingway::domain::classification_service();

    // Active library = hand-curated builtins + persisted derived sigs.
    // Builtins are recompiled in; persisted sigs survive across runs
    // because they're the training output we want to keep.
    auto library = shadingway::infra::builtin_signatures();
    const auto persisted = shadingway::infra::state_repository().persisted_signatures();
    for (const auto& s : persisted) library.push_back(s);
    cs.set_signature_library(std::move(library));

    auto seed = shadingway::infra::load_seed();
    cs.set_seed_provenance(
        shadingway::infra::seed_source_name(seed.source),
        seed.source_path,
        seed.warnings,
        seed.attempted_paths);
    cs.set_seed_pixel(std::move(seed.pixel_hashes));
    cs.set_seed_compute(std::move(seed.compute_hashes));
    shadingway::logging::info(
        std::string("seed source: ") + cs.seed_source_name() +
        " (" + std::to_string(cs.seed_pixel_count()) + " pixel + " +
        std::to_string(cs.seed_compute_count()) + " compute hashes) + " +
        std::to_string(persisted.size()) + " persisted signature(s)");
}

void apply_publishing_mode() {
    using shadingway::domain::PublishingMode;
    using shadingway::domain::PublishingModeOverride;

    const auto override_mode =
        shadingway::infra::state_repository().configuration().publishing_mode_override();

    PublishingMode chosen = PublishingMode::Standalone;
    std::string reason;

    if (override_mode != PublishingModeOverride::Auto) {
        switch (override_mode) {
            case PublishingModeOverride::Disabled:    chosen = PublishingMode::Disabled;    break;
            case PublishingModeOverride::Standalone:  chosen = PublishingMode::Standalone;  break;
            case PublishingModeOverride::Cooperative: chosen = PublishingMode::Cooperative; break;
            default: break;
        }
        reason = std::string("config override = ") +
                 shadingway::domain::publishing_mode_override_name(override_mode);
    } else {
        const auto rest = shadingway::infra::detect_rest();
        if (rest.detected) {
            chosen = PublishingMode::Cooperative;
            reason = "REST detected at " + rest.addon_path.string();
        } else {
            chosen = PublishingMode::Standalone;
            reason = "REST not detected";
        }
    }

    shadingway::logging::info(
        std::string("publishing mode = ") +
        shadingway::domain::publishing_mode_name(chosen) + " (" + reason + ")");
    shadingway::infra::state_repository().mutate_session(
        [chosen](shadingway::domain::Session& s) { s.set_publishing_mode(chosen); });
    // Mirror to the publishing service's atomic so hot-path observers
    // don't need a Session copy under the repo mutex per draw.
    shadingway::domain::publishing_service().set_publishing_mode(chosen);
    // UI bypass shares the cooperative-mode discipline: when REST owns
    // publishing, REST also owns the render_effects-before-HUD trigger.
    // Re-apply now that the mode has been settled.
    apply_ui_bypass();
}

void apply_debug_logging() {
    shadingway::logging::set_debug_mode(
        shadingway::infra::state_repository().configuration().debug_logging());
}

void apply_ui_bypass() {
    // Both the user's intent (Configuration.ui_bypass_enabled) AND the
    // cooperative-mode discipline gate the service. When REST is
    // present we defer to REST's own bypass instead of competing for
    // the same render_effects call site.
    const auto cfg_on =
        shadingway::infra::state_repository().configuration().ui_bypass_enabled();
    const auto mode =
        shadingway::infra::state_repository().session().publishing_mode();
    const bool cooperative =
        (mode == shadingway::domain::PublishingMode::Cooperative);
    const bool effective = cfg_on && !cooperative;
    shadingway::domain::ui_bypass_service().set_enabled(effective);

    if (cfg_on && cooperative) {
        shadingway::logging::info(
            "ui_bypass: deferring to REST (cooperative publishing mode)");
    }
}

void apply_enabled() {
    const bool now =
        shadingway::infra::state_repository().configuration().enabled();
    const bool was = shadingway::infra::addon_enabled();
    if (now == was) return;
    shadingway::infra::set_addon_enabled(now);
    if (!now) {
        // Disabling: release every owned texture + unbind from ReShade
        // so nothing samples a frozen SRV. Captures stop immediately
        // because every event handler is gated on the same flag.
        const auto unbound = shadingway::domain::publishing_service().reset_all();
        shadingway::logging::info(
            std::string("addon DISABLED — released ") +
            std::to_string(unbound) + " surface binding(s)");
    } else {
        shadingway::logging::info("addon ENABLED");
    }
}

} // namespace shadingway::composition

namespace {

void on_addon_load() {
    shadingway::logging::info("Shadingway v0.30 — DDD rebuild starting");

    // Load persisted state (configuration + session + shaders).
    shadingway::infra::state_repository().load();

    // Apply Configuration.debug_logging now so subsequent boot logs honour it.
    shadingway::composition::apply_debug_logging();

    // ── Game-version cache validity (v0.30.36) ──
    //
    // Read the running game exe's PE FileVersion; compare against the
    // persisted GameTarget.file_version. If they differ AND the
    // persisted side is non-empty, the cached shaders_ table was
    // built against a different game build and is presumed stale —
    // drop it so on_init_pipeline classifies fresh. If they match,
    // the cache is authoritative: on_init_pipeline will short-circuit
    // the worker for every persisted shader on launch.
    //
    // Empty persisted file_version (first-ever launch or v0.30.35-
    // and-earlier state file) is treated as "no signal, keep what's
    // there" — re-classification still runs, but at least we avoid a
    // gratuitous wipe on the upgrade boot.
    {
        const auto host_target =
            shadingway::infra::read_host_game_target();
        const auto persisted_version =
            shadingway::infra::state_repository().session().target().file_version;

        if (!persisted_version.empty() &&
            !host_target.file_version.empty() &&
            persisted_version != host_target.file_version) {
            shadingway::logging::info(
                "game version changed (" + persisted_version + " → " +
                host_target.file_version + ") — dropping " +
                std::to_string(shadingway::infra::state_repository().shader_count()) +
                " cached shader classification(s)");
            shadingway::infra::state_repository().clear_shaders();
        } else if (!host_target.file_version.empty()) {
            shadingway::logging::info(
                "game version " + host_target.file_version +
                " — " + std::to_string(shadingway::infra::state_repository().shader_count()) +
                " cached shader classification(s) available");
        }

        shadingway::infra::state_repository().mutate_session(
            [&host_target](shadingway::domain::Session& s) {
                s.set_target(host_target);
            });
    }

    // Sync the master enable flag to its persisted value so a session
    // that ended disabled stays disabled across launches.
    shadingway::composition::apply_enabled();

    shadingway::composition::wire_classification_service();
    shadingway::composition::apply_publishing_mode();
    shadingway::composition::apply_ui_bypass();

    // Build the semantic surface table + register Surfaces in the
    // repository so the HTTP API can list them from day one.
    shadingway::domain::publishing_service().initialize();

    shadingway::logging::info(
        "Shadingway: classification service seeded with " +
        std::to_string(shadingway::domain::classification_service().signature_library().size()) +
        " signature(s) and " +
        std::to_string(shadingway::domain::classification_service().seed_pixel_count() +
                       shadingway::domain::classification_service().seed_compute_count()) +
        " seed hash(es)");

    // Hook the ReShade event surface. The bridge starts background
    // workers as a side effect of registration.
    shadingway::infra::register_reshade_events();

    // In-game overlay (minimal — session + counters + publishing).
    shadingway::ui::register_overlay();

    // Start the HTTP introspection / control server (loopback).
    shadingway::api::start();
}

void on_addon_unload() {
    shadingway::logging::info("Shadingway: saving state and unloading");
    shadingway::api::stop();
    shadingway::ui::unregister_overlay();
    shadingway::infra::unregister_reshade_events();
    shadingway::infra::state_repository().save();
}

} // namespace

// ─────────────────────────────────────────────────────────────────────
// DllMain
// ─────────────────────────────────────────────────────────────────────

BOOL WINAPI DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    switch (reason) {
    case DLL_PROCESS_ATTACH:
        // Resolve the addon directory BEFORE anything else — every
        // file lookup (seed INI, state JSON, REST scan) depends on it.
        shadingway::infra::set_addon_module(hModule);
        if (!reshade::register_addon(hModule))
            return FALSE;
        on_addon_load();
        break;

    case DLL_PROCESS_DETACH:
        on_addon_unload();
        reshade::unregister_addon(hModule);
        break;
    }
    return TRUE;
}
