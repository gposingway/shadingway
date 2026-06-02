// shadingway/src/ui/overlay.cpp
//
// Layout philosophy ported from v0.22:
//   1. Status header        — version, target, activity, publishing mode, REST,
//                             instrumentation URL
//   2. Master toggle row    — addon enabled / disabled (prominent)
//   3. Buffers section      — one row per engine surface (status dot,
//                             label, capture count) with tooltips
//   4. Status / counters    — label : value pairs (fixed column)
//   5. Diagnostics          — collapsible details (seed, signatures, perf)
//
// The per-group classification breakdown lives on /api/v1/diagnostics
// where it belongs (operator diagnostic, not user-facing UX).
//
// Performance: a TTL-gated snapshot cache refreshes the heavyweight
// repository reads at ~4Hz instead of 60Hz. Without this, drawing the
// pane was hammering list_shaders() / list_surfaces() and copying tens
// of MB per frame. v0.30.14 → v0.30.15 measured a multi-fps drop with
// the addon pane open.

#include "pch.h"

#include "overlay.h"

#include "../composition.h"
#include "../domain/classification_service.h"
#include "../domain/configuration.h"
#include "../domain/publishing_service.h"
#include "../domain/session.h"
#include "../domain/shader.h"
#include "../domain/surface.h"
#include "../infra/state_repository.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

namespace shadingway::ui {

namespace {

constexpr const char* kVersion = "0.30.39.0";

// Palette mirrors v0.22's overlay_style + tweaks. Master toggle uses
// red/green; everything else uses green/amber/dim for status.
const ImVec4 kDim    = ImVec4(0.65f, 0.65f, 0.65f, 1.0f);
const ImVec4 kAccent = ImVec4(0.55f, 0.80f, 1.00f, 1.0f);
const ImVec4 kGreen  = ImVec4(0.40f, 0.85f, 0.40f, 1.0f);
const ImVec4 kAmber  = ImVec4(0.95f, 0.75f, 0.25f, 1.0f);
const ImVec4 kRed    = ImVec4(0.95f, 0.40f, 0.40f, 1.0f);

constexpr float kValueColX = 160.0f;
constexpr auto  kCacheTTL  = std::chrono::milliseconds(250);

// ─────────────────────────────────────────────────────────────────────
// Snapshot cache
// ─────────────────────────────────────────────────────────────────────

struct OverlayCache {
    std::chrono::steady_clock::time_point  last_refresh{};
    domain::Session                        session;
    domain::Configuration                  config;
    domain::PublishingService::Stats       publishing{};
    std::vector<domain::Surface>           surfaces;
    std::unordered_map<std::string, domain::PublishingService::SurfaceSnapshot>
                                           surface_snaps;
    std::size_t                            library_size       = 0;
    std::size_t                            persisted_sig_count = 0;
};

OverlayCache g_cache;

void refresh_cache(bool force = false) {
    const auto now = std::chrono::steady_clock::now();
    if (!force && now - g_cache.last_refresh < kCacheTTL) return;
    g_cache.last_refresh = now;

    auto& repo = infra::state_repository();
    g_cache.session        = repo.session();
    g_cache.config         = repo.configuration();
    g_cache.publishing     = domain::publishing_service().stats();
    g_cache.surfaces       = repo.list_surfaces();          // ~6 entries
    g_cache.surface_snaps  = domain::publishing_service().surface_snapshots();

    const auto& cs = domain::classification_service();
    g_cache.library_size        = cs.signature_library().size();
    g_cache.persisted_sig_count = repo.persisted_signatures().size();
}

// ─────────────────────────────────────────────────────────────────────
// Widget primitives
// ─────────────────────────────────────────────────────────────────────

void tip(const char* text) {
    if (text && *text && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", text);
}

// Label : value row in the v0.22 status-readout style. Dim label on the
// left, value at the fixed column on the right.
void readout_row(const char* label, const char* fmt, ...) {
    ImGui::TextColored(kDim, "%s", label);
    ImGui::SameLine(kValueColX);
    va_list ap;
    va_start(ap, fmt);
    ImGui::TextV(fmt, ap);
    va_end(ap);
}

void readout_colored_row(const char* label, const ImVec4& color, const char* value) {
    ImGui::TextColored(kDim, "%s", label);
    ImGui::SameLine(kValueColX);
    ImGui::TextColored(color, "%s", value);
}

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

// Status dot — small filled circle in the requested color, on the
// SAME line as whatever follows. v0.30.39: drawn via ImDrawList
// instead of a U+2022 bullet glyph because ReShade's font config
// can replace the default ImGui font with one that lacks the
// codepoint (renders as `?` placeholder). Drawing a circle keeps
// the indicator font-independent.
void status_dot(const ImVec4& color) {
    const float line_height = ImGui::GetTextLineHeight();
    const float radius      = line_height * 0.28f;
    const ImVec2 cursor     = ImGui::GetCursorScreenPos();
    const ImVec2 center{cursor.x + radius, cursor.y + line_height * 0.5f};
    ImGui::GetWindowDrawList()->AddCircleFilled(
        center, radius, ImGui::GetColorU32(color));
    // Reserve layout space + nudge horizontal cursor past the dot.
    ImGui::Dummy(ImVec2(radius * 2.0f + 4.0f, line_height));
    ImGui::SameLine();
}

// ─────────────────────────────────────────────────────────────────────
// Sections
// ─────────────────────────────────────────────────────────────────────

void show_header_block() {
    ImGui::TextColored(kAccent, "Shadingway %s", kVersion);
    ImGui::SameLine();
    ImGui::TextColored(kDim, "  |  ");
    ImGui::SameLine();
    ImGui::TextColored(activity_color(g_cache.session.activity()),
        "%s", domain::activity_name(g_cache.session.activity()));
    ImGui::SameLine();
    ImGui::TextColored(kDim, "  |  ");
    ImGui::SameLine();
    ImGui::TextColored(mode_color(g_cache.session.publishing_mode()),
        "%s", domain::publishing_mode_name(g_cache.session.publishing_mode()));

    if (!g_cache.session.target().exe_filename.empty()) {
        readout_row("Target:", "%s",
            g_cache.session.target().exe_filename.c_str());
    }
    readout_row("Instrumentation:", "http://127.0.0.1:48756");
    tip("Loopback HTTP API. GET /api/v1/ for endpoint index.");
}

// Master toggle. The only red/green dichotomy in the pane. Reads
// Configuration.enabled; writes via composition::apply_enabled which
// also handles unbinding from ReShade on disable. Idempotent.
void show_master_toggle() {
    bool enabled = g_cache.config.enabled();
    const bool was = enabled;

    ImGui::PushStyleColor(ImGuiCol_CheckMark,
        enabled ? kGreen : kRed);
    ImGui::Checkbox("##engine", &enabled);
    ImGui::PopStyleColor();

    ImGui::SameLine();
    if (enabled) {
        ImGui::TextColored(kGreen, "ENGINE ON");
    } else {
        ImGui::TextColored(kRed, "ENGINE OFF");
    }
    tip("Master kill switch. When off, every hot-path event handler "
        "short-circuits on a single atomic load and the addon goes "
        "inert. Logging stays on. Persists across launches.");

    if (enabled != was) {
        infra::state_repository().mutate_configuration(
            [enabled](domain::Configuration& c) { c.set_enabled(enabled); });
        composition::apply_enabled();
        infra::state_repository().save();
        refresh_cache(/*force=*/true);
    }
}

// One row per engine surface. v0.22-style: status dot + label + count.
struct BufferRowSpec {
    const char* name;          // semantic name as stored
    const char* label;         // display label
    const char* tip;
};

constexpr BufferRowSpec kBufferRows[] = {
    {"MOTIONVECTORS", "Motion vectors",
     "Per-pixel screen-space velocity. Used by reprojection-based effects "
     "(TAA, motion blur, accumulation). Captured from compute UAV."},
    {"NORMALS", "Normals",
     "Per-pixel surface normals. Used by lighting, SSAO, surface-orientation "
     "effects. Captured from RT 0 of the Normals/G-buffer pass."},
    {"MATERIAL", "Material",
     "Per-pixel material properties (roughness/metallic). Co-located with "
     "Normals — same draw, RT slot 1."},
    {"DECALS", "Decals",
     "Decal layer for the regular pass. Captured from RT 0 of the "
     "DecalNormals pass."},
    {"DECALS_WATER", "Decals (water)",
     "Decal layer for the water-only pass."},
    {"ALBEDO", "Albedo",
     "Per-pixel base color (dynamic objects only — characters, foliage, "
     "props). Static environment albedo is not in any G-buffer slot. "
     "Captured from RT 2 of the DecalNormals pass."},
};

void show_buffers_section() {
    if (!ImGui::CollapsingHeader("Buffers", ImGuiTreeNodeFlags_DefaultOpen))
        return;

    // Live capture/binding state comes from PublishingService's
    // SurfaceSnapshot map. As of v0.30.38, Surface aggregate carries
    // only identity (name, texture_source) — all live state lives
    // on OwnedTexture inside PublishingService.
    for (const auto& row : kBufferRows) {
        const auto it = g_cache.surface_snaps.find(row.name);
        const bool surf_registered = it != g_cache.surface_snaps.end();
        const bool bound    = surf_registered && it->second.bound;
        const std::uint64_t copies = surf_registered ? it->second.copy_count : 0;
        const bool captured = copies > 0;

        const ImVec4& dot = bound    ? kGreen
                          : captured ? kAmber
                                     : kDim;

        ImGui::PushID(row.name);
        status_dot(dot);
        ImGui::Text("%-18s", row.label);
        tip(row.tip);
        ImGui::SameLine(kValueColX);
        if (copies > 0) {
            ImGui::Text("%llu captures", static_cast<unsigned long long>(copies));
        } else {
            ImGui::TextColored(kDim, "%s", surf_registered ? "awaiting hit" : "n/a");
        }
        ImGui::PopID();
    }
}

void show_status_section() {
    if (!ImGui::CollapsingHeader("Status", ImGuiTreeNodeFlags_DefaultOpen))
        return;
    const auto& c = g_cache.session.counters();
    readout_row("Frame:",     "%llu", static_cast<unsigned long long>(g_cache.session.frame_index()));
    readout_row("Presents:",  "%llu", static_cast<unsigned long long>(c.presents));
    readout_row("Draws:",     "%llu", static_cast<unsigned long long>(c.draws));
    readout_row("Dispatches:","%llu", static_cast<unsigned long long>(c.dispatches));
    readout_row("Pipelines:", "%llu", static_cast<unsigned long long>(c.pipelines));

    if (g_cache.publishing.backbuffer_width > 0) {
        readout_row("Backbuffer:", "%ux%u",
            g_cache.publishing.backbuffer_width,
            g_cache.publishing.backbuffer_height);
    }
    if (!g_cache.session.last_demotion_reason().empty()) {
        readout_colored_row("Last demotion:", kAmber,
            g_cache.session.last_demotion_reason().c_str());
    }
}

void show_diagnostics_section() {
    if (!ImGui::CollapsingHeader("Diagnostics")) return;

    readout_row("Runtime:",  "%s",
        g_cache.publishing.runtime_attached ? "attached" : "detached");
    readout_row("Signatures:", "%zu (%zu persisted)",
        g_cache.library_size, g_cache.persisted_sig_count);
    readout_row("Total captures:",   "%llu",
        static_cast<unsigned long long>(g_cache.publishing.total_copies));
    readout_row("Bindings published:","%llu",
        static_cast<unsigned long long>(g_cache.publishing.total_bindings_published));
    readout_row("Skipped (size):",   "%llu",
        static_cast<unsigned long long>(g_cache.publishing.skipped_size_mismatch));
    tip("Captures rejected because the source RT didn't match the "
        "backbuffer dimensions. Lower is better.");
    readout_row("Skipped (shape):",  "%llu",
        static_cast<unsigned long long>(g_cache.publishing.skipped_shape_mismatch));
    tip("Captures rejected because the source shape doesn't match the "
        "locked owned-texture shape. Format-flipped draws end up here.");

    ImGui::Spacing();
    ImGui::TextColored(kDim,
        "Per-group classification breakdown on GET /api/v1/diagnostics");
}

// ─────────────────────────────────────────────────────────────────────
// Entry point
// ─────────────────────────────────────────────────────────────────────

void on_overlay(reshade::api::effect_runtime* /*runtime*/) {
    refresh_cache();

    show_header_block();
    ImGui::Spacing();
    show_master_toggle();

    // When the engine is OFF, hide the rest of the panels (matches v0.22
    // spec: header + master row only). The counters are also frozen
    // since the bridge handlers short-circuit.
    if (!g_cache.config.enabled()) return;

    ImGui::Spacing();
    show_buffers_section();
    ImGui::Spacing();
    show_status_section();
    ImGui::Spacing();
    show_diagnostics_section();
}

} // namespace

void register_overlay() {
    reshade::register_overlay(nullptr, on_overlay);
}

void unregister_overlay() {
    reshade::unregister_overlay(nullptr, on_overlay);
}

} // namespace shadingway::ui
