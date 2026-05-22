// shadingway/ui/overlay.cpp
//
// Overlay layout (top to bottom):
//
//   ┌─ Status header ──────────────────────────────────────────────┐
//   │ Shadingway 0.11.0.0                                          │
//   │ Mode: standalone   Target: ffxiv_dx11.exe (1.0.0.0)          │
//   │ Instrumentation: http://127.0.0.1:48756                      │
//   │ REST present: no                                             │
//   └──────────────────────────────────────────────────────────────┘
//   ┌─ Engine buffers ─────────────────────────────────────────────┐
//   │ ● Motion vectors   MOTIONVECTORS    discovered (15340 hits)  │
//   │ ● Normals          NORMALS          discovered (459819 hits) │
//   │ ○ Decals           DECALS           awaiting hit             │
//   │ ○ Decals (water)   DECALS_WATER     awaiting hit             │
//   │ ○ Material         MATERIAL         awaiting hit             │
//   │ ○ Albedo           ALBEDO           research deferred        │
//   └──────────────────────────────────────────────────────────────┘
//   ┌─ Resolution pipeline ────────────────────────────────────────┐
//   │ Mode: discovering   Hit rate: 47%   Pending: H 230 D 12 M 5  │
//   │ Discoveries this session: 18                                 │
//   └──────────────────────────────────────────────────────────────┘
//   ┌─ Jobs ───────────────────────────────────────────────────────┐
//   │  [running stages render as live status bars with hit counts] │
//   │  [one-shot ops render as buttons; greyed when not actionable]│
//   └──────────────────────────────────────────────────────────────┘
//   ┌─ Training ────────────────────────────── (existing) ─────────┐
//   ┌─ Live frame stats ────────────────────── (collapsible) ──────┐
//
// The Engine-buffers panel uses group-hit counters as the "exposed" signal
// today; once extraction lands (Phase 2/3), the dot semantics swap to
// reflect actual texture-binding state (whether update_texture_bindings has
// been called for that semantic).

#include "pch.h"
#include "overlay.h"

#include "../core/activity_controller.h"
#include "../core/app_info.h"
#include "../core/boot_sequencer.h"
#include "../core/discovery_cache.h"
#include "../core/logging.h"
#include "../core/rendering_steady.h"
#include "../core/safe_call.h"
#include "../extraction/constant_extraction.h"
#include "../extraction/extraction_manager.h"
#include "../extraction/layout_discoverer.h"
#include "../extraction/rt_census.h"
#include "../extraction/srv_census.h"
#include "../extraction/ui_bypass.h"
#include "../ffxiv/group_signatures.h"
#include "../pipeline/constant_discovery.h"
#include "../pipeline/descriptor_tracking.h"
#include "../ffxiv/signature_registry.h"
#include "../pipeline/event_metrics.h"
#include "../pipeline/event_router.h"
#include "../pipeline/frame_stats.h"
#include "../pipeline/jobs.h"
#include "../pipeline/resolution_pipeline.h"
#include "../pipeline/shader_profile.h"
#include "../training/training_session.h"

#include <chrono>
#include <cstdio>

namespace shadingway::ui {

namespace {

constexpr const char* kAddonVersionString = "0.17.0.0";

const ImVec4 kDimText    = ImVec4(0.65f, 0.65f, 0.65f, 1.0f);
const ImVec4 kAccent     = ImVec4(0.55f, 0.80f, 1.00f, 1.0f);
const ImVec4 kGreen      = ImVec4(0.40f, 0.85f, 0.40f, 1.0f);
const ImVec4 kAmber      = ImVec4(1.00f, 0.80f, 0.30f, 1.0f);
const ImVec4 kRed        = ImVec4(1.00f, 0.40f, 0.40f, 1.0f);

// Result strings persisted between overlay frames so "Test Fidelity" / "Save
// Bundle" outputs remain visible after the click.
std::string g_last_action_message;
ImVec4      g_last_action_color = kAccent;

// Compact a count to a 6-character right-justified string so columns align.
//   < 100,000   →  "    1 "  ..  "99999 "    (5-digit integer + trailing space)
//   < 1,000,000 →  "100.0k"  ..  "999.9k"
//   < 1,000,000,000 → "  1.0M" .. "999.9M"
//   >=        → "  1.0G"  ..  "999.9G"
// Always 6 chars; safe to drop into "%s" formatters without further padding.
std::string compact_count(uint64_t n) {
    char buf[16];
    if (n < 100000ULL) {
        std::snprintf(buf, sizeof(buf), "%5llu ", static_cast<unsigned long long>(n));
    } else if (n < 1000000ULL) {
        std::snprintf(buf, sizeof(buf), "%5.1fk", n / 1000.0);
    } else if (n < 1000000000ULL) {
        std::snprintf(buf, sizeof(buf), "%5.1fM", n / 1000000.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%5.1fG", n / 1000000000.0);
    }
    return std::string(buf);
}

void status_dot(bool on, ImVec4 on_color = kGreen) {
    const ImVec4 col = on ? on_color : ImVec4(0.45f, 0.45f, 0.45f, 1.0f);
    ImGui::TextColored(col, on ? "[*]" : "[ ]");
}

void underlined_text(const char* text, ImVec4 color = kAccent) {
    const ImVec2 cursor = ImGui::GetCursorScreenPos();
    ImGui::TextColored(color, "%s", text);
    const ImVec2 size = ImGui::CalcTextSize(text);
    ImGui::GetWindowDrawList()->AddLine(
        ImVec2(cursor.x, cursor.y + size.y),
        ImVec2(cursor.x + size.x, cursor.y + size.y),
        ImGui::GetColorU32(color), 1.0f);
}

void show_status_header() {
    const auto target = core::get_target_info();
    const auto rest   = core::get_rest_info();
    ImGui::Text("Shadingway %s", kAddonVersionString);
    ImGui::Text("Mode: %s    Target: %s (%s)",
                core::resolve_effective_mode_string(),
                target.exe_filename.c_str(),
                target.file_version.c_str());
    ImGui::TextColored(kDimText, "Instrumentation: ");
    ImGui::SameLine(0, 0);
    underlined_text("http://127.0.0.1:48756", kAccent);
    ImGui::Text("REST present: %s", rest.detected ? "yes" : "no");
}

// ─────────────────────────────────────────────────────────────────────────
// Engine buffers panel
// ─────────────────────────────────────────────────────────────────────────

struct EngineBufferRow {
    const char* label;
    const char* semantic;     // ReShade texture-binding semantic (the .fx-side `texture x : SEMANTIC;` token)
    ffxiv::GroupId group;     // which captured group provides the data
    ffxiv::GroupId co_located_with; // non-None when this buffer is exposed via a sibling group's draw (multi-RT)
    const char* notes;        // shown when not yet exposed
};

void show_engine_buffers_panel() {
    static const EngineBufferRow rows[] = {
        {"Motion vectors", "MOTIONVECTORS", ffxiv::GroupId::MotionVectors,         ffxiv::GroupId::None,    "awaiting hit"},
        {"Normals",        "NORMALS",       ffxiv::GroupId::Normals,               ffxiv::GroupId::None,    "awaiting hit"},
        {"Material",       "MATERIAL",      ffxiv::GroupId::Material,              ffxiv::GroupId::Normals, "awaiting hit"},
        {"Decals",         "DECALS",        ffxiv::GroupId::DecalNormals,          ffxiv::GroupId::None,    "awaiting hit"},
        {"Decals (water)", "DECALS_WATER",  ffxiv::GroupId::DecalNormalsWaterOnly, ffxiv::GroupId::None,    "awaiting hit"},
        {"UI bypass",      "(timing hook)", ffxiv::GroupId::UI,                    ffxiv::GroupId::None,    "no UI hash hit yet"},
        {"Albedo",         "ALBEDO",        ffxiv::GroupId::None,                  ffxiv::GroupId::None,    "research deferred"},
    };

    const auto fs = pipeline::frame_stats().snapshot();

    if (ImGui::BeginTable("engine_buffers", 4,
                          ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("",          ImGuiTableColumnFlags_WidthFixed,   24.0f);
        ImGui::TableSetupColumn("Buffer",    ImGuiTableColumnFlags_WidthStretch, 0.30f);
        ImGui::TableSetupColumn("Semantic",  ImGuiTableColumnFlags_WidthStretch, 0.35f);
        ImGui::TableSetupColumn("Status",    ImGuiTableColumnFlags_WidthStretch, 0.35f);

        for (const auto& r : rows) {
            const bool tracked = r.group != ffxiv::GroupId::None;
            const auto idx = static_cast<std::size_t>(r.group);
            const uint64_t total = (tracked && idx < fs.group_hits_total.size())
                ? fs.group_hits_total[idx] : 0;
            const bool direct_exposed = tracked && total > 0;

            // Co-location: this buffer is delivered as a sibling RT of another
            // group's draw (e.g., MATERIAL is RT1 of the dual-RT shader we
            // classify as Normals — same draw, two outputs).
            const auto colo_idx = static_cast<std::size_t>(r.co_located_with);
            const uint64_t colo_total =
                (r.co_located_with != ffxiv::GroupId::None && colo_idx < fs.group_hits_total.size())
                ? fs.group_hits_total[colo_idx] : 0;
            const bool colo_exposed = colo_total > 0;
            const bool exposed = direct_exposed || colo_exposed;

            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            status_dot(exposed, colo_exposed && !direct_exposed ? kAccent : kGreen);
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%s", r.label);
            ImGui::TableSetColumnIndex(2);
            underlined_text(r.semantic, exposed ? (colo_exposed && !direct_exposed ? kAccent : kGreen) : kDimText);
            ImGui::TableSetColumnIndex(3);
            if (direct_exposed) {
                ImGui::TextColored(kGreen, "discovered (%s hits)",
                                   compact_count(total).c_str());
            } else if (colo_exposed) {
                ImGui::TextColored(kAccent, "co-located via %s (%s hits)",
                                   ffxiv::group_name(r.co_located_with),
                                   compact_count(colo_total).c_str());
            } else {
                ImGui::TextColored(kDimText, "%s", r.notes);
            }
        }
        ImGui::EndTable();
    }

    // Extraction status (Phase 2a): one line per semantic with copy stats.
    const auto ex = extraction::extraction_manager().snapshot();
    if (ex.semantic_count > 0) {
        ImGui::Spacing();
        ImGui::TextColored(kDimText, "Extraction (Phase 2a):  runtime=%s",
                          ex.runtime_active ? "active" : "no");
        for (std::size_t i = 0; i < ex.semantic_count; ++i) {
            const auto& s = ex.semantics[i];
            if (s.copy_count == 0 && s.skip_format == 0 && s.last_error.empty()) {
                // Idle and never errored — collapse to a single dim line.
                continue;
            }
            const ImVec4 col = !s.last_error.empty() ? kRed
                              : (s.copy_count > 0)   ? kGreen
                              :                        kDimText;
            ImGui::TextColored(col,
                "  %-12s  copies=%s  skip=%s  src=%ux%u  last_frame=%llu  %s",
                s.semantic_name.c_str(),
                compact_count(s.copy_count).c_str(),
                compact_count(s.skip_format).c_str(),
                s.source_width, s.source_height,
                static_cast<unsigned long long>(s.last_copy_frame),
                s.last_error.empty() ? "" : s.last_error.c_str());
        }

        // Probe status — only render the line when the probe is configured.
        if (ex.probe.enabled) {
            const auto& p  = ex.probe;
            const ImVec4 col = !p.state.last_error.empty() ? kRed
                              : p.binding_active           ? kGreen
                              : (p.state.copy_count > 0)   ? kAmber
                              :                              kAccent;
            // Path-specific slot label
            int slot_display = -1;
            switch (p.config.path) {
                case extraction::ProbePath::PixelRTV:   slot_display = p.config.rt_index; break;
                case extraction::ProbePath::PixelSRV:
                case extraction::ProbePath::ComputeSRV: slot_display = p.config.srv_slot; break;
            }
            ImGui::TextColored(col,
                "  PROBE  %-14s  group=%s  %s[%d]  copies=%s  src=%ux%u  bound=%s  %s",
                p.config.semantic_name.c_str(),
                ffxiv::group_name(p.config.source_group),
                extraction::probe_path_name(p.config.path),
                slot_display,
                compact_count(p.state.copy_count).c_str(),
                p.state.source_width, p.state.source_height,
                p.binding_active ? "yes" : "no",
                p.state.last_error.empty() ? "" : p.state.last_error.c_str());
        }
    }

    // RT census toggle (Phase 6 / albedo hunt). Always shown; idle when off.
    {
        ImGui::Spacing();
        auto& census = extraction::rt_census();
        const bool on = census.enabled();
        ImGui::TextColored(kDimText, "RT Census:");
        ImGui::SameLine();
        if (ImGui::SmallButton(on ? "Disable###rt_census_toggle" : "Enable###rt_census_toggle")) {
            census.set_enabled(!on);
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Reset###rt_census_reset")) {
            census.reset();
        }
        ImGui::SameLine();
        ImGui::TextColored(kDimText, "tracking %s RTs", compact_count(census.record_count()).c_str());
    }

    // SRV census toggle (v0.14 — for albedo SRV-side discovery).
    {
        auto& census = extraction::srv_census();
        const bool on = census.enabled();
        ImGui::TextColored(kDimText, "SRV Census:");
        ImGui::SameLine();
        if (ImGui::SmallButton(on ? "Disable###srv_census_toggle" : "Enable###srv_census_toggle")) {
            census.set_enabled(!on);
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Reset###srv_census_reset")) {
            census.reset();
        }
        ImGui::SameLine();
        ImGui::TextColored(kDimText, "tracking %s SRVs", compact_count(census.record_count()).c_str());
    }

    // Descriptor-tracker stats — confirms update_descriptor_tables /
    // copy_descriptor_tables are firing (prerequisite for SRV extraction).
    {
        const auto s = pipeline::descriptor_tracking::descriptor_tracker().stats();
        ImGui::TextColored(kDimText,
            "DescriptorTracker: tables=%s  slots=%s  updates=%s  copies=%s",
            compact_count(s.tracked_tables).c_str(),
            compact_count(s.tracked_slots).c_str(),
            compact_count(s.updates_total).c_str(),
            compact_count(s.copies_total).c_str());
    }

    // UI Bypass (v0.16) — render_effects before UI.
    {
        const auto s = extraction::ui_bypass().snapshot();
        const ImVec4 col = !s.runtime_active ? kDimText
                          : s.enabled        ? (s.triggers_total > 0 ? kGreen : kAmber)
                          :                     kDimText;
        ImGui::TextColored(col, "UI Bypass: %s",
                          !s.runtime_active ? "no runtime" :
                          s.enabled         ? (s.triggers_total > 0 ? "active" : "armed (no UI hits yet)")
                                            : "disabled");
        ImGui::SameLine();
        if (ImGui::SmallButton(s.enabled ? "Disable###uib_toggle" : "Enable###uib_toggle")) {
            extraction::ui_bypass().set_enabled(!s.enabled);
        }
        ImGui::SameLine();
        ImGui::TextColored(kDimText, "triggers=%s last_frame=%s",
                          compact_count(s.triggers_total).c_str(),
                          compact_count(s.last_trigger_frame).c_str());
    }
}

// ─────────────────────────────────────────────────────────────────────────
// Resolution pipeline panel
// ─────────────────────────────────────────────────────────────────────────

void show_resolution_pipeline_panel() {
    const auto s = pipeline::resolution_controller().snapshot();
    const char* mode = pipeline::mode_name(s.mode);

    ImVec4 mode_color = kDimText;
    if (s.mode == pipeline::ResolutionMode::Settled)     mode_color = kGreen;
    else if (s.mode == pipeline::ResolutionMode::Discovering) mode_color = kAmber;
    else if (s.mode == pipeline::ResolutionMode::Settling)    mode_color = kAccent;

    ImGui::TextColored(kDimText, "Mode: ");
    ImGui::SameLine(0, 0);
    ImGui::TextColored(mode_color, "%s", mode);
    ImGui::SameLine();
    ImGui::TextColored(kDimText, "   Hit rate: ");
    ImGui::SameLine(0, 0);
    ImVec4 hit_color = (s.hit_rate_percent >= 50) ? kGreen
                     : (s.hit_rate_percent >= 5)  ? kAmber : kRed;
    ImGui::TextColored(hit_color, "%d%%", s.hit_rate_percent);

    ImGui::Text("Pending: hashing=%s  dxbc=%s  match=%s  evaluated=%s",
                compact_count(s.pending_hashing).c_str(),
                compact_count(s.pending_dxbc).c_str(),
                compact_count(s.pending_match).c_str(),
                compact_count(s.signature_evaluated).c_str());
    ImGui::Text("Discoveries this session: %s",
                compact_count(s.discoveries_this_session).c_str());

    // Manual override controls.
    const auto forced = pipeline::resolution_controller().forced_mode();
    if (ImGui::Button(forced.has_value() ? "Clear mode override" : "Force Discover")) {
        if (forced.has_value()) {
            pipeline::resolution_controller().force_mode(std::nullopt);
        } else {
            pipeline::resolution_controller().force_mode(pipeline::ResolutionMode::Discovering);
        }
    }
    if (forced.has_value()) {
        ImGui::SameLine();
        ImGui::TextColored(kAmber, "forced: %s",
                          pipeline::mode_name(*forced));
    }
}

// ─────────────────────────────────────────────────────────────────────────
// Jobs panel
// ─────────────────────────────────────────────────────────────────────────

ImVec4 job_status_color(jobs::JobStatus s) {
    switch (s) {
        case jobs::JobStatus::Running:   return kGreen;
        case jobs::JobStatus::Throttled: return kAmber;
        case jobs::JobStatus::Disabled:  return kDimText;
        case jobs::JobStatus::Completed: return kGreen;
        case jobs::JobStatus::Failed:    return kRed;
        case jobs::JobStatus::Idle:
        default:                         return kAccent;
    }
}

void show_jobs_panel() {
    const auto infos = jobs::jobs().list();
    if (infos.empty()) {
        ImGui::TextColored(kDimText, "No jobs registered.");
        return;
    }

    if (ImGui::BeginTable("jobs", 3, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Job",    ImGuiTableColumnFlags_WidthStretch, 0.30f);
        ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthStretch, 0.50f);
        ImGui::TableSetupColumn("",       ImGuiTableColumnFlags_WidthFixed,   90.0f);

        for (const auto& i : infos) {
            ImGui::TableNextRow();
            ImGui::PushID(i.id.c_str());

            ImGui::TableSetColumnIndex(0);
            ImGui::Text("%s", i.name.c_str());
            if (ImGui::IsItemHovered() && !i.description.empty()) {
                ImGui::SetTooltip("%s", i.description.c_str());
            }

            ImGui::TableSetColumnIndex(1);
            ImGui::TextColored(job_status_color(i.status), "%s",
                              jobs::status_name(i.status));
            if (!i.status_text.empty()) {
                ImGui::SameLine();
                ImGui::TextColored(kDimText, "%s", i.status_text.c_str());
            }
            if (!i.last_result.empty()) {
                ImGui::TextColored(kDimText, "%s", i.last_result.c_str());
            }

            ImGui::TableSetColumnIndex(2);
            const bool can_start = i.actionable && i.status != jobs::JobStatus::Running;
            if (!can_start) ImGui::BeginDisabled();
            if (ImGui::SmallButton(i.manual_only ? "Run" : "Start")) {
                if (!jobs::jobs().start(i.id)) {
                    g_last_action_message = std::string("Could not start ") + i.id;
                    g_last_action_color = kAmber;
                }
            }
            if (!can_start) ImGui::EndDisabled();
            if (!i.actionable && i.gate_reason.has_value() && ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", i.gate_reason->c_str());
            }

            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

// ─────────────────────────────────────────────────────────────────────────
// Training panel (existing)
// ─────────────────────────────────────────────────────────────────────────

void show_training_panel() {
    static training::Progress cached;
    static auto last_refresh = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const auto since_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - last_refresh).count();
    if (since_ms > 500) {
        cached = training::training_session().snapshot();
        last_refresh = now;
    }

    ImGui::Text("State: %s", training::state_name(cached.state));
    ImGui::Text("Progress: %zu / %zu signatures learned",
                cached.n_learned, cached.n_total);

    const float progress = cached.n_total > 0
        ? float(cached.n_learned) / float(cached.n_total)
        : 0.0f;
    ImGui::ProgressBar(progress, ImVec2(-1, 0));

    ImGui::Spacing();
    const bool can_start  = (cached.state == training::SessionState::Idle ||
                            cached.state == training::SessionState::Complete);
    const bool can_finish = (cached.state == training::SessionState::Active);

    if (!can_start) ImGui::BeginDisabled();
    if (ImGui::Button(cached.state == training::SessionState::Complete ? "Re-Start Training" : "Start Training")) {
        training::training_session().start();
        g_last_action_message = "Training started";
        g_last_action_color = kGreen;
    }
    if (!can_start) ImGui::EndDisabled();

    ImGui::SameLine();
    if (!can_finish) ImGui::BeginDisabled();
    if (ImGui::Button("Finish")) {
        training::training_session().finish();
        g_last_action_message = "Training finished";
        g_last_action_color = kGreen;
    }
    if (!can_finish) ImGui::EndDisabled();

    ImGui::SameLine();
    if (ImGui::SmallButton("Reset session")) {
        training::training_session().reset();
        g_last_action_message = "Session reset";
        g_last_action_color = kAccent;
    }

    if (ImGui::CollapsingHeader("Signatures detail")) {
        for (const auto& p : cached.per_signature) {
            ImVec4 col = p.learned ? kGreen : kDimText;
            ImGui::TextColored(col, "%s %s", p.learned ? "[OK]" : "[..]",
                              p.signature_name.c_str());
            ImGui::Indent();
            ImGui::Text("group: %s    matches: %zu    bound: %zu",
                       ffxiv::group_name(p.group),
                       p.matching_count, p.actively_bound_count);
            if (p.learned) {
                const auto sha_hex = pipeline::to_hex(p.exemplar_sha);
                ImGui::Text("exemplar: %s (binds=%llu)",
                           sha_hex.substr(0, 16).c_str(),
                           static_cast<unsigned long long>(p.exemplar_bind_count));
            }
            ImGui::Unindent();
        }
    }
}

void show_live_frame_stats() {
    const auto fs = pipeline::frame_stats().snapshot();
    ImGui::Text("Frame: %s", compact_count(fs.frame_index).c_str());
    ImGui::Text("This frame:  draws=%s  dispatches=%s",
                compact_count(fs.draws_this_frame).c_str(),
                compact_count(fs.dispatches_this_frame).c_str());
    ImGui::Text("Cumulative:  draws=%s  dispatches=%s  pipelines=%s",
                compact_count(fs.draws_total).c_str(),
                compact_count(fs.dispatches_total).c_str(),
                compact_count(fs.pipelines_created_total).c_str());
    ImGui::Spacing();
    ImGui::Text("Group hits (this frame / total):");
    for (std::size_t i = 1; i < fs.group_hits_total.size(); ++i) {
        const auto g = static_cast<ffxiv::GroupId>(i);
        if (i >= static_cast<std::size_t>(ffxiv::GroupId::Count)) break;
        if (fs.group_hits_total[i] == 0 && fs.group_hits_this_frame[i] == 0) continue;
        ImGui::Text("  %-28s %s / %s",
                   ffxiv::group_name(g),
                   compact_count(fs.group_hits_this_frame[i]).c_str(),
                   compact_count(fs.group_hits_total[i]).c_str());
    }
}

void show_capture_summary() {
    const auto s = pipeline::shader_profiles().stats();
    ImGui::TextColored(kDimText,
                       "Captured: %s profiles (%.1f MB bytecode)",
                       compact_count(s.profile_count).c_str(),
                       static_cast<double>(s.bytecode_bytes_stored) / (1024.0 * 1024.0));
    if (s.storage_cap_reached) {
        ImGui::TextColored(kRed, "WARNING: bytecode storage cap reached");
    }
}

// Helper: human-readable nanosecond formatter for the metrics panel.
std::string fmt_ns(uint64_t ns) {
    char buf[24];
    if      (ns < 1000ULL)              std::snprintf(buf, sizeof(buf), "%4llu ns ", static_cast<unsigned long long>(ns));
    else if (ns < 1000000ULL)           std::snprintf(buf, sizeof(buf), "%5.1f us", ns / 1000.0);
    else if (ns < 1000000000ULL)        std::snprintf(buf, sizeof(buf), "%5.1f ms", ns / 1000000.0);
    else                                std::snprintf(buf, sizeof(buf), "%5.1f  s", ns / 1000000000.0);
    return std::string(buf);
}

void show_master_toggle_bar() {
    const bool enabled = pipeline::event_router::is_enabled();
    const ImVec4 col = enabled ? kGreen : kAmber;
    ImGui::TextColored(col, enabled ? "[ON]  Shadingway ACTIVE"
                                    : "[OFF] Shadingway BYPASSED  (all per-frame hot paths short-circuited)");
    ImGui::SameLine();
    if (ImGui::SmallButton(enabled ? "Disable###master_toggle" : "Enable###master_toggle")) {
        pipeline::event_router::set_enabled(!enabled);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset metrics###reset_metrics")) {
        pipeline::metrics::reset_all();
    }
}

void show_event_metrics_panel() {
    if (ImGui::BeginTable("event_metrics", 4,
                          ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Handler",   ImGuiTableColumnFlags_WidthStretch, 0.40f);
        ImGui::TableSetupColumn("Calls",     ImGuiTableColumnFlags_WidthStretch, 0.20f);
        ImGui::TableSetupColumn("Total",     ImGuiTableColumnFlags_WidthStretch, 0.20f);
        ImGui::TableSetupColumn("Mean",      ImGuiTableColumnFlags_WidthStretch, 0.20f);
        ImGui::TableHeadersRow();

        // Aggregate total across all categories, for the "percentage of cost"
        // intuition. Skip on empty (avoid /0).
        uint64_t grand_total_ns = 0;
        for (std::size_t i = 0; i < pipeline::metrics::kCategoryCount; ++i) {
            grand_total_ns += pipeline::metrics::snapshot(
                static_cast<pipeline::metrics::Category>(i)).total_ns;
        }

        for (std::size_t i = 0; i < pipeline::metrics::kCategoryCount; ++i) {
            const auto c    = static_cast<pipeline::metrics::Category>(i);
            const auto snap = pipeline::metrics::snapshot(c);
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::Text("%s", pipeline::metrics::category_name(c));
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%s", compact_count(snap.calls).c_str());
            ImGui::TableSetColumnIndex(2);
            // Highlight the biggest spender per session.
            const bool is_dominant = grand_total_ns > 0 &&
                                     snap.total_ns > grand_total_ns / 3;
            ImGui::TextColored(is_dominant ? kAmber : kDimText,
                              "%s", fmt_ns(snap.total_ns).c_str());
            ImGui::TableSetColumnIndex(3);
            ImGui::TextColored(kDimText, "%s", fmt_ns(snap.mean_ns).c_str());
        }
        ImGui::EndTable();
    }
}

void on_overlay(reshade::api::effect_runtime* /*runtime*/) {
    show_master_toggle_bar();
    ImGui::Separator();
    show_status_header();
    ImGui::Separator();

    ImGui::TextColored(kAccent, "ENGINE BUFFERS");
    show_engine_buffers_panel();
    ImGui::Separator();

    ImGui::TextColored(kAccent, "RESOLUTION PIPELINE");
    show_resolution_pipeline_panel();
    show_capture_summary();
    ImGui::Separator();

    ImGui::TextColored(kAccent, "JOBS");
    show_jobs_panel();
    ImGui::Separator();

    if (!g_last_action_message.empty()) {
        ImGui::TextColored(g_last_action_color, "> %s", g_last_action_message.c_str());
        ImGui::Separator();
    }

    if (ImGui::CollapsingHeader("Rendering steady (pause watchdog)")) {
        const auto rs = core::rendering_steady().snapshot();
        ImGui::Text("State: ");
        ImGui::SameLine();
        if (rs.steady) ImGui::TextColored(kGreen, "STEADY");
        else           ImGui::TextColored(kAmber, "RECOVERING");
        ImGui::SameLine();
        ImGui::TextColored(kDimText,
            "  consecutive_frames=%llu/%d  pause_count_total=%llu",
            static_cast<unsigned long long>(rs.consecutive_steady_frames),
            core::RenderingSteady::kRecoveryFramesRequired,
            static_cast<unsigned long long>(rs.pause_count_total));
        ImGui::TextColored(kDimText,
            "last_frame_delta=%.2f ms (threshold %.0f ms)  pipelines_in_surge_window=%llu/%llu  frame=%llu",
            rs.last_frame_delta_ms,
            core::RenderingSteady::kPauseThresholdMs,
            static_cast<unsigned long long>(rs.pipelines_in_surge_window),
            static_cast<unsigned long long>(core::RenderingSteady::kPipelineSurgeThreshold),
            static_cast<unsigned long long>(rs.frame_index));
        if (!rs.last_pause_reason.empty()) {
            ImGui::TextColored(kDimText, "last pause: %s (frame %llu)",
                              rs.last_pause_reason.c_str(),
                              static_cast<unsigned long long>(rs.last_pause_frame));
        }
        ImGui::TextColored(kDimText,
            "UI Bypass gates on this. Goes false on long deltas, runtime/device "
            "recreation, or pipeline surges; recovers after %d consecutive normal frames.",
            core::RenderingSteady::kRecoveryFramesRequired);
    }
    if (ImGui::CollapsingHeader("Extraction layouts (shape discovery)")) {
        ImGui::TextColored(kDimText,
            "Per-semantic descriptor layout. Hardcoded rows ship as initial guesses; "
            "promoted rows were learned by observation. See docs/PHILOSOPHY.md.");
        const auto snap = extraction::layout_discoverer().snapshot();
        if (ImGui::BeginTable("layouts", 7,
                              ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Semantic",     ImGuiTableColumnFlags_WidthStretch, 0.20f);
            ImGui::TableSetupColumn("Kind",         ImGuiTableColumnFlags_WidthStretch, 0.08f);
            ImGui::TableSetupColumn("Stage",        ImGuiTableColumnFlags_WidthStretch, 0.08f);
            ImGui::TableSetupColumn("RP",           ImGuiTableColumnFlags_WidthStretch, 0.05f);
            ImGui::TableSetupColumn("Slot",         ImGuiTableColumnFlags_WidthStretch, 0.07f);
            ImGui::TableSetupColumn("Status",       ImGuiTableColumnFlags_WidthStretch, 0.20f);
            ImGui::TableSetupColumn("Observations", ImGuiTableColumnFlags_WidthStretch, 0.32f);
            ImGui::TableHeadersRow();
            for (const auto& dl : snap.entries) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::Text("%s", ffxiv::group_name(dl.group));
                ImGui::TableSetColumnIndex(1);
                ImGui::TextColored(kDimText, "%s", extraction::layout_kind_name(dl.kind));
                ImGui::TableSetColumnIndex(2);
                ImGui::TextColored(kDimText, "%d", dl.stage);
                ImGui::TableSetColumnIndex(3);
                if (dl.promoted) ImGui::TextColored(kGreen, "%d", dl.root_param);
                else             ImGui::TextColored(kAmber, "%d?", dl.candidate_root_param);
                ImGui::TableSetColumnIndex(4);
                if (dl.promoted) ImGui::TextColored(kGreen, "%d", dl.slot);
                else             ImGui::TextColored(kAmber, "%d?", dl.candidate_slot);
                ImGui::TableSetColumnIndex(5);
                if (dl.promoted) ImGui::TextColored(kGreen, "promoted");
                else if (dl.observations == 0) ImGui::TextColored(kDimText, "waiting for first dispatch");
                else             ImGui::TextColored(kAmber, "%d/%d matches",
                                                    dl.consecutive_matches,
                                                    extraction::LayoutDiscoverer::kPromotionThreshold);
                ImGui::TableSetColumnIndex(6);
                ImGui::TextColored(kDimText, "obs=%llu  last_frame=%llu  fmt=%u",
                                  static_cast<unsigned long long>(dl.observations),
                                  static_cast<unsigned long long>(dl.last_observed_frame),
                                  dl.format);
            }
            ImGui::EndTable();
        }
    }
    if (ImGui::CollapsingHeader("Activity (discovery gate)")) {
        const auto as = core::activity_controller().snapshot();
        const auto cs = core::discovery_cache_status();
        ImVec4 col = kAccent;
        if (as.level == core::ActivityLevel::Bootstrapping) col = kDimText;
        if (as.level == core::ActivityLevel::Discovering)   col = kAmber;
        if (as.level == core::ActivityLevel::Settled)       col = kGreen;
        ImGui::Text("Level: ");
        ImGui::SameLine();
        ImGui::TextColored(col, "%s", as.level_label);
        ImGui::SameLine();
        ImGui::TextColored(kDimText,
                           "  (in level: %llu ms,  since init: %llu ms)",
                           static_cast<unsigned long long>(as.ms_in_current_level),
                           static_cast<unsigned long long>(as.ms_since_init));
        ImGui::TextColored(kDimText,
            "presents=%llu  quiet_pipelines=%llu/%d  quiet_constants=%llu/%d  unknown_hashes=%llu  promotions=%llu  demotions=%llu",
            static_cast<unsigned long long>(as.presents_total),
            static_cast<unsigned long long>(as.quiet_pipelines_frames),
            core::ActivityController::kQuietPipelinesFrames,
            static_cast<unsigned long long>(as.quiet_constants_frames),
            core::ActivityController::kQuietConstantsFrames,
            static_cast<unsigned long long>(as.unknown_hashes_in_window),
            static_cast<unsigned long long>(as.promotions_to_settled),
            static_cast<unsigned long long>(as.demotions_from_settled));
        if (as.level == core::ActivityLevel::Settled) {
            if (ImGui::SmallButton("Retrain (back to Discovering)")) {
                core::activity_controller().request_retrain();
            }
            ImGui::SameLine();
            ImGui::TextColored(kDimText,
                "  | Analysis machinery short-circuited: shader profile capture, DXBC parsing, signature matching, descriptor heap mirror, constant aggregation.");
        } else if (as.level == core::ActivityLevel::Discovering) {
            if (ImGui::SmallButton("Reset quiet windows")) {
                core::activity_controller().request_retrain();
            }
            ImGui::SameLine();
            if (core::activity_controller().cache_hit()) {
                ImGui::TextColored(kDimText, "  | Fast-path validation (cache HIT — 0.5 s window).");
            } else {
                ImGui::TextColored(kDimText, "  | Cold-start discovery (3 s quiet window).");
            }
        }

        ImGui::Separator();
        ImGui::TextColored(kAccent, "Discovery cache");
        if (cs.hit_at_startup) {
            ImGui::TextColored(kGreen, "  HIT @ startup");
            ImGui::SameLine();
            ImGui::TextColored(kDimText,
                "(replayed %zu pixel + %zu compute hashes, %zu constants)",
                cs.replayed_pixel, cs.replayed_compute, cs.replayed_constants);
        } else if (cs.present_on_disk) {
            ImGui::TextColored(kAmber, "  MISS (exe-version mismatch)");
            ImGui::SameLine();
            ImGui::TextColored(kDimText, "disk_version=%s", cs.disk_exe_version.c_str());
        } else {
            ImGui::TextColored(kDimText, "  no cache file present yet");
        }
        if (cs.last_save_micros > 0) {
            ImGui::TextColored(kDimText,
                "  last save: %zu pixel, %zu compute, %zu constants (session #%llu)",
                cs.saved_pixel, cs.saved_compute, cs.saved_constants,
                static_cast<unsigned long long>(cs.disk_session_count));
        }
    }
    if (ImGui::CollapsingHeader("Boot Sequencer (phase gate)")) {
        const auto bs = core::boot_sequencer().snapshot();
        ImGui::Text("Current phase: ");
        ImGui::SameLine();
        ImVec4 phase_col = kGreen;
        if (bs.phase < core::BootPhase::FirstPresent)       phase_col = kAmber;
        if (bs.phase < core::BootPhase::DeviceReady)        phase_col = kDimText;
        ImGui::TextColored(phase_col, "%s", bs.phase_label);
        ImGui::SameLine();
        ImGui::TextColored(kDimText, "  (since boot: %llu ms,  in phase: %llu ms)",
                           static_cast<unsigned long long>(bs.ms_since_addon_loaded),
                           static_cast<unsigned long long>(bs.ms_in_current_phase));
        ImGui::TextColored(kDimText,
                           "presents=%llu  pipelines=%llu  quiet_frames=%u/%d  device=%s  runtime=%s",
                           static_cast<unsigned long long>(bs.presents_total),
                           static_cast<unsigned long long>(bs.pipelines_seen_total),
                           bs.quiet_present_frames,
                           core::BootSequencer::kPipelinesStableQuietFrames,
                           bs.device_alive ? "alive" : "down",
                           bs.runtime_alive ? "alive" : "down");

        if (ImGui::BeginTable("boot_modules", 3,
                              ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Module",   ImGuiTableColumnFlags_WidthStretch, 0.40f);
            ImGui::TableSetupColumn("Requires", ImGuiTableColumnFlags_WidthStretch, 0.30f);
            ImGui::TableSetupColumn("Ready",    ImGuiTableColumnFlags_WidthStretch, 0.30f);
            ImGui::TableHeadersRow();
            for (const auto& mr : bs.module_requirements) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::Text("%s", mr.id.c_str());
                ImGui::TableSetColumnIndex(1);
                ImGui::TextColored(kDimText, "%s", core::phase_name(mr.required));
                ImGui::TableSetColumnIndex(2);
                if (mr.ready) ImGui::TextColored(kGreen, "ready");
                else          ImGui::TextColored(kAmber, "waiting");
            }
            ImGui::EndTable();
        }
    }
    if (ImGui::CollapsingHeader("Module Health (boundary defense)")) {
        const auto snap = core::module_health().snapshot();
        if (ImGui::BeginTable("module_health", 5,
                              ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Module",     ImGuiTableColumnFlags_WidthStretch, 0.25f);
            ImGui::TableSetupColumn("Status",     ImGuiTableColumnFlags_WidthStretch, 0.12f);
            ImGui::TableSetupColumn("Invocations",ImGuiTableColumnFlags_WidthStretch, 0.13f);
            ImGui::TableSetupColumn("Failures",   ImGuiTableColumnFlags_WidthStretch, 0.10f);
            ImGui::TableSetupColumn("Last Error", ImGuiTableColumnFlags_WidthStretch, 0.40f);
            ImGui::TableHeadersRow();
            for (const auto& m : snap) {
                ImGui::TableNextRow();
                ImGui::PushID(m.id.c_str());
                ImGui::TableSetColumnIndex(0);
                ImGui::Text("%s", m.display_name.c_str());
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", m.id.c_str());
                ImGui::TableSetColumnIndex(1);
                const char* status_text = "healthy";
                ImVec4 col = kGreen;
                if (m.status == core::ModuleHealth::Status::Degraded) { status_text = "degraded"; col = kAmber; }
                if (m.status == core::ModuleHealth::Status::Disabled) { status_text = "DISABLED"; col = kRed; }
                ImGui::TextColored(col, "%s", status_text);
                if (m.status == core::ModuleHealth::Status::Disabled) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Re-enable")) {
                        core::module_health().reenable(m.id);
                    }
                }
                ImGui::TableSetColumnIndex(2);
                ImGui::TextColored(kDimText, "%s", compact_count(m.invocation_count).c_str());
                ImGui::TableSetColumnIndex(3);
                ImGui::TextColored(m.failure_count > 0 ? kAmber : kDimText,
                                  "%s", compact_count(m.failure_count).c_str());
                ImGui::TableSetColumnIndex(4);
                if (!m.last_error.empty()) {
                    ImGui::TextColored(kRed, "%s", m.last_error.c_str());
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
    }
    if (ImGui::CollapsingHeader("Constants (v0.15 — uniform exposure)")) {
        const auto promoted = pipeline::constant_discovery().list_promoted();
        const auto values   = extraction::constant_extraction().snapshot();
        ImGui::Text("Promoted: %zu", promoted.size());
        if (promoted.empty()) {
            ImGui::TextColored(kDimText,
                "No constants promoted yet. Discovery requires Dxbc-parsed shaders "
                "in classified groups. Walk around in-game for a minute, then check back.");
        } else if (ImGui::BeginTable("constants", 5,
                                     ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Name",     ImGuiTableColumnFlags_WidthStretch, 0.30f);
            ImGui::TableSetupColumn("Where",    ImGuiTableColumnFlags_WidthStretch, 0.25f);
            ImGui::TableSetupColumn("Type",     ImGuiTableColumnFlags_WidthStretch, 0.15f);
            ImGui::TableSetupColumn("Captures", ImGuiTableColumnFlags_WidthStretch, 0.15f);
            ImGui::TableSetupColumn("Bound",    ImGuiTableColumnFlags_WidthStretch, 0.15f);
            ImGui::TableHeadersRow();
            // Cross-reference promoted descriptor with extraction-side slot
            // for capture stats + bound-uniform count.
            for (const auto& dc : promoted) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::Text("%s", dc.canonical_name.c_str());
                ImGui::TableSetColumnIndex(1);
                ImGui::TextColored(kDimText, "cb%u@0x%x", dc.tuple.cb_slot, dc.tuple.offset_bytes);
                ImGui::TableSetColumnIndex(2);
                ImGui::TextColored(kDimText, "%dx%d %s",
                                  int(dc.tuple.rows), int(dc.tuple.columns),
                                  pipeline::cb_var_base_name(dc.tuple.base_type));
                // Find the matching extraction slot.
                uint64_t captures = 0;
                std::size_t bound = 0;
                for (const auto& slot : values.slots) {
                    if (slot.descriptor.canonical_name == dc.canonical_name) {
                        captures = slot.capture_count;
                        bound = slot.bound_uniforms.size();
                        break;
                    }
                }
                ImGui::TableSetColumnIndex(3);
                ImGui::TextColored(captures > 0 ? kGreen : kDimText, "%s",
                                  compact_count(captures).c_str());
                ImGui::TableSetColumnIndex(4);
                ImGui::TextColored(bound > 0 ? kGreen : kAmber, "%zu", bound);
            }
            ImGui::EndTable();
        }
    }
    if (ImGui::CollapsingHeader("Event metrics (per-handler cycles)")) {
        show_event_metrics_panel();
    }
    if (ImGui::CollapsingHeader("Training")) {
        show_training_panel();
    }
    if (ImGui::CollapsingHeader("Live frame stats")) {
        show_live_frame_stats();
    }
}

} // namespace

void register_overlay() {
    // nullptr title → ReShade renders this callback inline inside the addon's
    // section of the Add-ons settings panel (not as a separate top-level
    // window). Matches the pattern Listeningway and other ReShade addons use.
    reshade::register_overlay(nullptr, on_overlay);
    shadingway::logging::info("ui: overlay registered (addon-settings pane)");
}

void unregister_overlay() {
    reshade::unregister_overlay(nullptr, on_overlay);
    shadingway::logging::info("ui: overlay unregistered");
}

} // namespace shadingway::ui
