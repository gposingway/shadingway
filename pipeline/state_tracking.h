// shadingway/pipeline/state_tracking.h
//
// Snapshot + restore for cmd_list state. The capture/apply pair brackets
// `runtime->render_effects()` calls so the game's subsequent draws don't
// inherit whatever state ReShade left behind.
//
// REST's StateTracking is the model - ported 1:1 in spirit, adapted to our
// CommandListState shape. Conservative on what we omit (DX9-only, push
// constants, stream-out, tessellation) but otherwise faithful.

#pragma once

#include "command_list_state.h"

#include <reshade.hpp>

namespace shadingway::pipeline::state_tracking
{

    // Opaque snapshot blob. Currently a value copy of CommandListState; typed
    // separately to keep the snapshot/apply API stable across future
    // CommandListState refactors.
    struct StateSnapshot
    {
        CommandListState state;
    };

    // Capture the current cmd_list's tracked state. O(1) (value copy).
    StateSnapshot capture(reshade::api::command_list *cmd_list);

    // Apply a snapshot back to the cmd_list. Issues ReShade API calls to
    // re-bind every tracked piece of state in the documented restore order:
    //
    //   1. pipeline                 (must come first)
    //   2. render targets + DSV
    //   3. viewports
    //   4. scissors
    //   5. descriptor tables per stage
    //   6. dynamic state (blend, sample mask, stencil ref, depth bias)
    //   7. primitive topology
    //
    // ORDER MATTERS. Pipeline first because state objects can have different
    // semantics depending on which pipeline is bound. Descriptor tables before
    // dynamic state because some drivers reset dynamic state on table re-bind.
    void apply(reshade::api::command_list *cmd_list, const StateSnapshot &snap);

} // namespace shadingway::pipeline::state_tracking
