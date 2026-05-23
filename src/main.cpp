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
#include "domain/classification_service.h"
#include "domain/session.h"
#include "infra/logging.h"
#include "infra/reshade_bridge.h"
#include "infra/signature_evaluator.h"
#include "infra/state_repository.h"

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

namespace {

void wire_classification_service_defaults() {
    auto& cs = shadingway::domain::classification_service();
    // Seed library starts with the hand-written Normals signature; the
    // INI-based hash seed gets loaded later once the seed-INI parser
    // lands (currently part of the deleted ffxiv/seed_loader; will be
    // re-introduced as a small utility in infra/).
    cs.set_signature_library(shadingway::infra::builtin_signatures());
}

void on_addon_load() {
    shadingway::logging::info("Shadingway v0.30 — DDD rebuild starting");

    // Load persisted state (empty stub for v0.30 phase 2).
    shadingway::infra::state_repository().load();

    // Mark the session as bootstrapping → discovering happens on first
    // present.
    shadingway::infra::state_repository().mutate_session(
        [](shadingway::domain::Session&) {
            // Session starts in Bootstrapping by default; nothing to set.
        });

    wire_classification_service_defaults();

    shadingway::logging::info(
        "Shadingway: classification service seeded with " +
        std::to_string(shadingway::domain::classification_service().signature_library().size()) +
        " built-in signature(s)");

    // Hook the ReShade event surface. The bridge starts background
    // workers as a side effect of registration.
    shadingway::infra::register_reshade_events();

    // Start the HTTP introspection / control server (loopback).
    shadingway::api::start();
}

void on_addon_unload() {
    shadingway::logging::info("Shadingway: saving state and unloading");
    shadingway::api::stop();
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
