// shadingway/src/ui/overlay.cpp

#include "pch.h"

#include "overlay.h"

#include "../domain/classification_service.h"
#include "../domain/publishing_service.h"
#include "../domain/session.h"
#include "../domain/shader.h"
#include "../domain/surface.h"
#include "../infra/state_repository.h"

#include <array>
#include <cstdio>

namespace shadingway::ui {

namespace {

constexpr const char* kVersion = "0.30.4.0";

const ImVec4 kDim    = ImVec4(0.65f, 0.65f, 0.65f, 1.0f);
const ImVec4 kAccent = ImVec4(0.55f, 0.80f, 1.00f, 1.0f);
const ImVec4 kGreen  = ImVec4(0.40f, 0.85f, 0.40f, 1.0f);
const ImVec4 kAmber  = ImVec4(0.95f, 0.75f, 0.25f, 1.0f);
const ImVec4 kRed    = ImVec4(0.95f, 0.40f, 0.40f, 1.0f);

const ImVec4& mode_color(domain::PublishingMode m) {
    using domain::PublishingMode;
    switch (m) {
        case PublishingMode::Disabled:    return kDim;
        case PublishingMode::Cooperative: return kAmber;
        case PublishingMode::Standalone:  return kGreen;
    }
    return kDim;
}

const ImVec4& activity_color(domain::Activity a) {
    using domain::Activity;
    switch (a) {
        case Activity::Bootstrapping: return kAmber;
        case Activity::Discovering:   return kAccent;
        case Activity::Steady:        return kGreen;
    }
    return kDim;
}

void labeled(const char* label, const char* fmt, ...) {
    ImGui::TextColored(kDim, "%s", label);
    ImGui::SameLine();
    va_list ap;
    va_start(ap, fmt);
    ImGui::TextV(fmt, ap);
    va_end(ap);
}

void draw_session_panel() {
    const auto sess = infra::state_repository().session();

    ImGui::TextColored(kAccent, "Shadingway %s", kVersion);
    ImGui::Separator();

    labeled("Activity:", "");
    ImGui::SameLine();
    ImGui::TextColored(activity_color(sess.activity()),
        "%s", domain::activity_name(sess.activity()));

    labeled("Publishing:", "");
    ImGui::SameLine();
    ImGui::TextColored(mode_color(sess.publishing_mode()),
        "%s", domain::publishing_mode_name(sess.publishing_mode()));

    if (!sess.target().exe_filename.empty()) {
        labeled("Target:", "%s", sess.target().exe_filename.c_str());
    }

    const auto& c = sess.counters();
    ImGui::Text("Frame %llu | Presents %llu | Draws %llu | Dispatches %llu | Pipelines %llu",
        static_cast<unsigned long long>(sess.frame_index()),
        static_cast<unsigned long long>(c.presents),
        static_cast<unsigned long long>(c.draws),
        static_cast<unsigned long long>(c.dispatches),
        static_cast<unsigned long long>(c.pipelines));

    if (!sess.last_demotion_reason().empty()) {
        ImGui::TextColored(kAmber, "Last demotion: %s",
            sess.last_demotion_reason().c_str());
    }
}

void draw_classification_panel() {
    if (!ImGui::CollapsingHeader("Classification",
            ImGuiTreeNodeFlags_DefaultOpen)) return;

    const auto& cs   = domain::classification_service();
    const auto  shaders = infra::state_repository().list_shaders();

    labeled("Seed:", "%zu pixel / %zu compute",
        cs.seed_pixel_count(), cs.seed_compute_count());
    labeled("Signatures:", "%zu", cs.signature_library().size());
    labeled("Shaders captured:", "%zu", shaders.size());

    // Group breakdown.
    std::array<std::size_t, 16> by_group{};
    for (const auto& s : shaders) {
        const auto g = static_cast<std::size_t>(s.classification().group);
        if (g < by_group.size()) ++by_group[g];
    }

    using domain::ShaderGroup;
    constexpr std::array<ShaderGroup, 9> kInteresting = {
        ShaderGroup::MotionVectors,
        ShaderGroup::Normals,
        ShaderGroup::DecalNormals,
        ShaderGroup::DecalNormalsWaterOnly,
        ShaderGroup::Material,
        ShaderGroup::UI,
        ShaderGroup::UI_2,
        ShaderGroup::BeforeWaterEnvFogEffects,
        ShaderGroup::BeforeEffects,
    };
    for (auto g : kInteresting) {
        const auto idx = static_cast<std::size_t>(g);
        if (idx >= by_group.size()) continue;
        const auto count = by_group[idx];
        if (count == 0) {
            ImGui::TextColored(kDim, "  %-22s -", domain::group_name(g));
        } else {
            ImGui::Text("  %-22s %zu", domain::group_name(g), count);
        }
    }
}

void draw_publishing_panel() {
    if (!ImGui::CollapsingHeader("Publishing",
            ImGuiTreeNodeFlags_DefaultOpen)) return;

    const auto stats = domain::publishing_service().stats();
    labeled("Runtime attached:", "%s", stats.runtime_attached ? "yes" : "no");
    labeled("Surfaces registered:", "%zu", stats.surface_count);
    labeled("Captures:",  "%llu",
        static_cast<unsigned long long>(stats.total_copies));
    labeled("Bindings published:", "%llu",
        static_cast<unsigned long long>(stats.total_bindings_published));

    ImGui::Separator();

    const auto surfaces = infra::state_repository().list_surfaces();
    if (surfaces.empty()) {
        ImGui::TextColored(kDim, "  (no surfaces registered)");
        return;
    }
    for (const auto& s : surfaces) {
        const auto& pub = s.publication();
        const auto& cap = s.capture();
        const ImVec4& color = pub.bound ? kGreen
                            : cap.copy_count > 0 ? kAmber
                            : kDim;
        ImGui::TextColored(color, "  %c %s",
            pub.bound ? '\xE2' : ' ',  // crude bullet fallback
            s.name().c_str());
        ImGui::SameLine();
        ImGui::TextColored(kDim, "captures=%llu  frame=%llu",
            static_cast<unsigned long long>(cap.copy_count),
            static_cast<unsigned long long>(cap.last_capture_frame));
        if (!cap.last_error.empty()) {
            ImGui::SameLine();
            ImGui::TextColored(kRed, " err: %s", cap.last_error.c_str());
        }
    }
}

void draw_api_panel() {
    if (!ImGui::CollapsingHeader("HTTP API")) return;
    ImGui::TextColored(kDim, "  Loopback only:");
    ImGui::Text("  http://127.0.0.1:48756/api/v1/...");
    ImGui::TextColored(kDim,
        "  /session, /shaders, /surfaces, /publishing, /training, /diagnostics");
}

void on_overlay(reshade::api::effect_runtime* /*runtime*/) {
    draw_session_panel();
    ImGui::Spacing();
    draw_classification_panel();
    ImGui::Spacing();
    draw_publishing_panel();
    ImGui::Spacing();
    draw_api_panel();
}

} // namespace

void register_overlay() {
    reshade::register_overlay(nullptr, on_overlay);
}

void unregister_overlay() {
    reshade::unregister_overlay(nullptr, on_overlay);
}

} // namespace shadingway::ui
