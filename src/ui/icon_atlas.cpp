// ---------------------------------------------
// IconAtlas implementation. See icon_atlas.h.
//
// Same texture-creation flow as BankTexturePublisher: create_resource +
// create_resource_view, then upload via update_texture_region. Atlas is
// 384 x 24 RGBA8, ~36 KB on the GPU, uploaded once at init.
// ---------------------------------------------
#include "../pch.h"
#include "icon_atlas.h"
#include "../infra/logging.h"

#include <cstdarg>
#include <cstdio>
#include <string>

namespace shadingway::ui {

namespace {
// Tiny printf→std::string adapter so we can carry over Listeningway's
// printf-style log calls without changing the shadingway::logging API.
std::string fmt(const char* f, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof(buf), f, ap);
    va_end(ap);
    return std::string(buf);
}
}  // namespace

bool IconAtlas::init(reshade::api::effect_runtime* runtime) {
    if (!runtime) {
        shadingway::logging::error("icon_atlas: init called with null runtime");
        return false;
    }
    if (ready_ && runtime_ == runtime) return true;
    if (runtime_ != nullptr) destroy(runtime_);

    auto* device = runtime->get_device();
    if (!device) {
        shadingway::logging::error("icon_atlas: runtime has no device");
        return false;
    }

    using namespace reshade::api;

    resource_desc desc(
        static_cast<uint32_t>(icons_data::kAtlasW),
        static_cast<uint32_t>(icons_data::kAtlasH),
        1, 1,
        format::r8g8b8a8_unorm, 1,
        memory_heap::gpu_only,
        resource_usage::shader_resource);

    if (!device->create_resource(desc, nullptr, resource_usage::shader_resource, &tex_)) {
        shadingway::logging::error(fmt("icon_atlas: create_resource failed (%dx%d RGBA8)",
                                       icons_data::kAtlasW, icons_data::kAtlasH));
        return false;
    }
    resource_view_desc view_desc(format::r8g8b8a8_unorm);
    if (!device->create_resource_view(tex_, resource_usage::shader_resource,
                                        view_desc, &srv_)) {
        shadingway::logging::error("icon_atlas: create_resource_view failed");
        device->destroy_resource(tex_);
        tex_ = {};
        return false;
    }

    subresource_data sd{};
    // The atlas bytes are constexpr; ReShade's update_texture_region copies
    // out via memcpy so the const_cast is read-only-safe at runtime.
    sd.data        = const_cast<uint8_t*>(icons_data::kAtlasRGBA);
    sd.row_pitch   = static_cast<uint32_t>(icons_data::kAtlasW) * 4;  // RGBA
    sd.slice_pitch = sd.row_pitch * static_cast<uint32_t>(icons_data::kAtlasH);
    device->update_texture_region(sd, tex_, 0, nullptr);

    runtime_ = runtime;
    ready_   = true;
    shadingway::logging::info(fmt("icon_atlas: ready (tex=0x%llx srv=0x%llx, %dx%d)",
                                  static_cast<unsigned long long>(tex_.handle),
                                  static_cast<unsigned long long>(srv_.handle),
                                  icons_data::kAtlasW, icons_data::kAtlasH));
    return true;
}

void IconAtlas::destroy(reshade::api::effect_runtime* runtime) {
    if (!runtime || !ready_) return;
    auto* device = runtime->get_device();
    if (device) {
        if (srv_.handle) device->destroy_resource_view(srv_);
        if (tex_.handle) device->destroy_resource(tex_);
    }
    srv_     = {};
    tex_     = {};
    runtime_ = nullptr;
    ready_   = false;
}

void IconAtlas::render(icons_data::Icon i) const {
    // Render 1:1 with the atlas's native pixel size so the rasterised
    // strokes stay crisp. Atlas is baked at icons_data::kIconSize.
    const float h = static_cast<float>(icons_data::kIconSize);
    if (!ready_ || i < 0 || i >= icons_data::Count) {
        static bool s_logged = false;
        if (!s_logged) {
            shadingway::logging::warning(
                fmt("icon_atlas: render() falling back (ready=%d, icon=%d)",
                    static_cast<int>(ready_), static_cast<int>(i)));
            s_logged = true;
        }
        // Reserve space matching what the icon would have taken so the
        // surrounding layout stays consistent.
        ImGui::Dummy(ImVec2(h, h));
        return;
    }
    const ImVec2 size(h, h);
    const ImVec2 uv0(icons_data::kU0[i], icons_data::kV0);
    const ImVec2 uv1(icons_data::kU1[i], icons_data::kV1);
    const ImVec4 tint = ImGui::GetStyleColorVec4(ImGuiCol_Text);
    ImGui::Image(static_cast<ImTextureID>(srv_.handle), size, uv0, uv1, tint);
}

bool IconAtlas::labeled_button(icons_data::Icon i, const char* label,
                                  float width, float height) const {
    // No atlas yet (first frame) or out-of-range icon: fall back to a
    // plain ImGui::Button so the call site still lays out and is clickable.
    if (!ready_ || i < 0 || i >= icons_data::Count || !label) {
        return ImGui::Button(label ? label : "##icon_btn_fb",
                              ImVec2(width, height));
    }

    // Step 1: render an invisible-label button so ImGui owns the frame,
    // hover/active states, click handling, and the layout cursor advance.
    char id[64];
    std::snprintf(id, sizeof(id), "##icon_btn_%d_%s",
                   static_cast<int>(i), label);
    const bool clicked = ImGui::Button(id, ImVec2(width, height));

    // Step 2: overlay icon + label centered inside the resulting button rect.
    const ImVec2 min  = ImGui::GetItemRectMin();
    const ImVec2 max  = ImGui::GetItemRectMax();
    const float  w_px = max.x - min.x;
    const float  h_px = max.y - min.y;

    const float    icon_h    = static_cast<float>(icons_data::kIconSize);
    const ImVec2   text_size = ImGui::CalcTextSize(label);
    const float    spacing   = ImGui::GetStyle().ItemInnerSpacing.x;
    const float    content_w = icon_h + spacing + text_size.x;
    const float    content_x = min.x + (w_px - content_w) * 0.5f;
    const float    icon_y    = min.y + (h_px - icon_h)    * 0.5f;
    const float    text_y    = min.y + (h_px - text_size.y) * 0.5f;

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 uv0(icons_data::kU0[i], icons_data::kV0);
    const ImVec2 uv1(icons_data::kU1[i], icons_data::kV1);
    const ImU32 text_col = ImGui::GetColorU32(ImGuiCol_Text);
    dl->AddImage(static_cast<ImTextureID>(srv_.handle),
                  ImVec2(content_x, icon_y),
                  ImVec2(content_x + icon_h, icon_y + icon_h),
                  uv0, uv1, text_col);
    dl->AddText(ImVec2(content_x + icon_h + spacing, text_y),
                 text_col, label);
    return clicked;
}

bool IconAtlas::button(icons_data::Icon i, const char* id_suffix) const {
    if (!ready_ || i < 0 || i >= icons_data::Count) {
        static bool s_logged = false;
        if (!s_logged) {
            shadingway::logging::warning(
                fmt("icon_atlas: button() falling back (ready=%d, icon=%d)",
                    static_cast<int>(ready_), static_cast<int>(i)));
            s_logged = true;
        }
        // Fall back to a labelless small button so the call site still
        // lays out and stays clickable while the atlas is bootstrapping.
        char id[32];
        std::snprintf(id, sizeof(id), "##icon_fb_%s", id_suffix ? id_suffix : "");
        return ImGui::SmallButton(id);
    }

    // Image content drawn at native atlas pixel size for crisp strokes.
    // ImageButton's frame_padding (~3 px each side from default style)
    // wraps it into a clickable square.
    const float h = static_cast<float>(icons_data::kIconSize);
    const ImVec2 size(h, h);
    const ImVec2 uv0(icons_data::kU0[i], icons_data::kV0);
    const ImVec2 uv1(icons_data::kU1[i], icons_data::kV1);
    const ImVec4 bg(0, 0, 0, 0);                                    // transparent
    const ImVec4 tint = ImGui::GetStyleColorVec4(ImGuiCol_Text);

    char id[64];
    std::snprintf(id, sizeof(id), "##icon_%d_%s", static_cast<int>(i),
                   id_suffix ? id_suffix : "");
    return ImGui::ImageButton(id,
                                static_cast<ImTextureID>(srv_.handle),
                                size, uv0, uv1, bg, tint);
}

}  // namespace shadingway::ui
