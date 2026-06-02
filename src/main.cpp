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
    // v0.30.39: surface the seed fingerprint to ClassificationService
    // BEFORE moving the maps out of `seed` — used by the cache-validity
    // gate at boot to detect "new seed INI" → "drop cached shaders".
    cs.set_seed_fingerprint(std::move(seed.fingerprint));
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

    // Read the running game exe target info up-front. file_version is
    // one signal feeding the composite cache-validity gate below; the
    // other two (seed_ini_hash, library_hash) need wire_classification_
    // service to run first, so the gate itself lives further down.
    {
        const auto host_target =
            shadingway::infra::read_host_game_target();
        shadingway::infra::state_repository().mutate_session(
            [&host_target](shadingway::domain::Session& s) {
                s.set_target(host_target);
            });
    }

    // Sync the master enable flag to its persisted value so a session
    // that ended disabled stays disabled across launches.
    shadingway::composition::apply_enabled();

    shadingway::composition::wire_classification_service();

    // ── Composite cache-validity gate (v0.30.39) ──
    //
    // v0.30.36's file_version-only gate was structurally a no-op
    // against FFXIV (the host exe has no meaningful PE FileVersion;
    // it ships as "1.0.0.0" forever). We now compare three signals:
    //
    //   file_version  — host PE FileVersion (works on games that
    //                   actually populate it; quiet on FFXIV)
    //   seed_ini_hash — SHA-256 of the seed table that classification
    //                   loaded this boot (modders typically ship new
    //                   seeds alongside content patches)
    //   library_hash  — SHA-256 of the active Layer-2 signature library
    //                   (changes when builtins evolve OR when prior
    //                   training_run installed a new signature)
    //
    // If ANY non-empty persisted signal differs from its current
    // observation, the persisted shader cache is presumed stale and
    // is dropped — on_init_pipeline then re-analyzes everything as
    // shaders arrive. When a signal is empty in `current` (e.g. no
    // seed INI on disk for one boot) we carry the persisted value
    // forward so a transient absence doesn't destroy a working
    // invalidation key.
    {
        const auto& cs = shadingway::domain::classification_service();
        shadingway::infra::StateRepository::CacheKeys current{
            shadingway::infra::state_repository().session().target().file_version,
            cs.seed_fingerprint(),
            cs.library_fingerprint(),
        };
        const auto persisted =
            shadingway::infra::state_repository().cache_keys();

        // Carry-forward: empty current signals don't get to clobber
        // non-empty persisted ones.
        if (current.file_version.empty())  current.file_version  = persisted.file_version;
        if (current.seed_ini_hash.empty()) current.seed_ini_hash = persisted.seed_ini_hash;
        if (current.library_hash.empty())  current.library_hash  = persisted.library_hash;

        const bool fv_changed   = !persisted.file_version.empty()  &&
                                  persisted.file_version  != current.file_version;
        const bool seed_changed = !persisted.seed_ini_hash.empty() &&
                                  persisted.seed_ini_hash != current.seed_ini_hash;
        const bool lib_changed  = !persisted.library_hash.empty()  &&
                                  persisted.library_hash  != current.library_hash;

        if (fv_changed || seed_changed || lib_changed) {
            std::string reasons;
            if (fv_changed)   reasons += "file_version ";
            if (seed_changed) reasons += "seed_ini ";
            if (lib_changed)  reasons += "library ";
            shadingway::logging::info(
                "cache invalidated (" + reasons + "changed) — dropping " +
                std::to_string(shadingway::infra::state_repository().shader_count()) +
                " cached shader classification(s)");
            shadingway::infra::state_repository().clear_shaders();
        } else if (!current.file_version.empty() || !current.seed_ini_hash.empty() ||
                   !current.library_hash.empty()) {
            shadingway::logging::info(
                "cache validity intact — " +
                std::to_string(shadingway::infra::state_repository().shader_count()) +
                " cached shader classification(s) available");
        }

        // Persist current keys so the next boot has the values to
        // compare against. mutate_cache_keys takes the repo mutex.
        shadingway::infra::state_repository().mutate_cache_keys(
            [&current](shadingway::infra::StateRepository::CacheKeys& k) {
                k = current;
            });
    }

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
