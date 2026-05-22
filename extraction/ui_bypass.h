// shadingway/extraction/ui_bypass.h
//
// Calls `runtime->render_effects(cmd_list, {0}, {0})` ONCE per frame, right
// before the first UI-group draw. That places ReShade's post-processing
// in the frame BEFORE the HUD/UI draws — so the world is affected by
// effects (DOF, color grading, etc.) but the UI on top stays crisp.
//
// Wrapped in state_tracking::capture / apply so the game's subsequent
// draws don't inherit ReShade's internal state.
//
// Cooperative mode (REST present): default to disabled. REST owns the
// bypass; we don't compete.

#pragma once

#include "../ffxiv/known_hashes.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <reshade.hpp>
#include <string>

namespace shadingway::extraction {

class UiBypass {
public:
    void on_init_device(reshade::api::device* dev);
    void on_destroy_device(reshade::api::device* dev);
    void on_init_effect_runtime(reshade::api::effect_runtime* rt);
    void on_destroy_effect_runtime(reshade::api::effect_runtime* rt);

    void set_enabled(bool on);
    bool enabled() const;

    // Hooked from on_draw — checks if active_ps's group is UI/UI_2 and
    // if so, calls render_effects + state restore for the first UI draw
    // of the frame.
    void note_draw_with_classified_group(reshade::api::command_list* cl,
                                         ffxiv::GroupId group);

    void on_present(uint64_t frame_index);

    struct Snapshot {
        bool       enabled = false;
        uint64_t   triggers_total = 0;
        uint64_t   last_trigger_frame = 0;
        uint64_t   current_frame = 0;
        bool       runtime_active = false;
        std::string last_error;
    };
    Snapshot snapshot() const;

private:
    mutable std::mutex                            mutex_;
    std::atomic<bool>                             enabled_{true};
    std::atomic<reshade::api::effect_runtime*>    runtime_{nullptr};
    std::atomic<uint64_t>                         frame_index_{0};
    std::atomic<uint64_t>                         triggers_total_{0};
    uint64_t                                      last_trigger_frame_ = 0;
    std::string                                   last_error_;
};

UiBypass& ui_bypass();

} // namespace shadingway::extraction
