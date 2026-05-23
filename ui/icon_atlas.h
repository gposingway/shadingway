// ---------------------------------------------
// IconAtlas - addon-owned GPU texture holding the Lucide icon strip.
//
// Mirrors BankTexturePublisher's pattern at smaller scale: on
// init_effect_runtime, creates one R8G8B8A8 texture (384 x 24, ~36 KB),
// uploads kAtlasRGBA from icons_data.h, creates an SRV, and binds it
// via update_texture_bindings("listeningway_icons", ...).
//
// Render-side helpers wrap ImGui::Image / ImGui::ImageButton with the
// per-icon UV coordinates from icons_data.h. Default tint is
// ImGuiCol_Text so the icons theme correctly with the rest of the UI.
// ---------------------------------------------
#pragma once

#include <reshade.hpp>

#include "icons_data.h"

namespace shadingway::ui {

class IconAtlas {
public:
    IconAtlas() = default;
    ~IconAtlas() { /* runtime-side cleanup is handled via destroy(); ~IconAtlas
                       runs on shutdown after destroy() has already cleared the
                       device-bound resources. */ }

    /// Allocate the atlas texture + SRV and upload the embedded RGBA bytes.
    /// Called from a ReShade init_effect_runtime hook so it lands on the
    /// render thread with a valid device. Idempotent: if already initialized
    /// for this runtime, returns true without re-creating.
    bool init(reshade::api::effect_runtime* runtime);

    /// Free the GPU resources. Called from destroy_effect_runtime.
    void destroy(reshade::api::effect_runtime* runtime);

    /// True once init() has succeeded for the current runtime.
    bool ready() const { return ready_; }

    /// Render an icon at the cursor as a square image whose side is
    /// ImGui::GetFrameHeight(). Tint defaults to ImGuiCol_Text.
    void render(icons_data::Icon i) const;

    /// Square clickable button with the icon. Returns true on click.
    /// `id_suffix` is appended to the ImGui ID so multiple call sites
    /// using the same icon don't collide.
    bool button(icons_data::Icon i, const char* id_suffix = "") const;

    /// ImGui::Button-equivalent with a leading icon: same frame and
    /// click behavior, but the visible content is `[icon] label` centered
    /// inside the button rect. Width/height follow ImGui::Button(label,
    /// ImVec2(width, height)) conventions (width=-1 fills available
    /// horizontal space; height=0 auto-sizes). Falls back to a plain
    /// ImGui::Button(label) when the atlas isn't ready.
    bool labeled_button(icons_data::Icon i, const char* label,
                          float width = 0.0f, float height = 0.0f) const;

private:
    reshade::api::effect_runtime* runtime_ = nullptr;
    reshade::api::resource        tex_     {};
    reshade::api::resource_view   srv_     {};
    bool                          ready_   = false;
};

}  // namespace shadingway::ui
