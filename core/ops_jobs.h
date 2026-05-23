// shadingway/core/ops_jobs.h
//
// Registers the one-shot operational Jobs with the global JobRegistry:
//
//   persist-dump        Dump the entire shader profile table to
//                       <game-folder>/shadingway-shaders/ as a content-
//                       addressed archive of {manifest, bytecode}.
//   re-resolve          Re-run the static + signature resolution against
//                       every profile in the table; updates the resolved_group
//                       per profile. Use after editing signatures.
//   fidelity-test       Dry-run re-resolve that bypasses the static table -
//                       answers "can signatures alone reproduce the static
//                       table's assignments?" Reports detailed diff stats.
//   bundle-export       Serialize the current trained signature library +
//                       provenance to <game-folder>/shadingway-bundle-*.json.
//   reload-effects      Schedule ReShade's effect-reload on the next present
//                       (e.g., after `update_texture_bindings` changes).
//
// These are all `manual_only` Jobs - they do not auto-run; either the user
// clicks a button or an API client POSTs /api/v1/jobs/{id}/start.

#pragma once

namespace shadingway::core
{

    // Idempotent. Safe to call from any thread; protected by an internal once-flag.
    // Intended to be called once at addon initialization (from dllmain).
    void register_ops_jobs();

} // namespace shadingway::core
