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
//   │ ● Albedo           ALBEDO           co-located via Decals    │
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
#include "icon_atlas.h"

#include <shellapi.h> // ShellExecuteA - used by open_url() widget helper

#include "../core/activity_controller.h"
#include "../core/app_info.h"
#include "../core/boot_sequencer.h"
#include "../core/discovery_cache.h"
#include "../core/effect_signals.h"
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

namespace shadingway::ui
{

    namespace
    {

        constexpr const char *kAddonVersionString = "0.22.1.0";

        const ImVec4 kDimText = ImVec4(0.65f, 0.65f, 0.65f, 1.0f);
        const ImVec4 kAccent = ImVec4(0.55f, 0.80f, 1.00f, 1.0f);
        const ImVec4 kGreen = ImVec4(0.40f, 0.85f, 0.40f, 1.0f);
        const ImVec4 kAmber = ImVec4(1.00f, 0.80f, 0.30f, 1.0f);
        const ImVec4 kRed = ImVec4(1.00f, 0.40f, 0.40f, 1.0f);

        // Result strings persisted between overlay frames so "Test Fidelity" / "Save
        // Bundle" outputs remain visible after the click.
        std::string g_last_action_message;
        ImVec4 g_last_action_color = kAccent;

        // Captured at every on_overlay call so widgets nested deeper in the tree
        // can dispatch runtime->reload_effects() without re-plumbing the param.
        reshade::api::effect_runtime *g_overlay_runtime = nullptr;

        // GPU-backed Lucide icon atlas (chevrons, gear, info, etc). Lifecycle is
        // driven by init/destroy_effect_runtime; widget helpers below pull from
        // this through the g_icons frame-scoped pointer set at draw_overlay top.
        IconAtlas g_icon_atlas;
        const IconAtlas *g_icons = nullptr;

        // ─────────────────────────────────────────────────────────────────────────
        // Widget primitives ported from Listeningway's src/overlay/overlay.cpp
        // (overlay_style namespace + free helpers). These give the new pane its
        // signature look - section headers with gear, IN/OUT pill toggles,
        // right-aligned settings disclosure, tooltip helper, etc.
        // ─────────────────────────────────────────────────────────────────────────

        namespace overlay_style
        {
            constexpr float kBarHeightThin = 6.0f;
            constexpr float kSubGroupIndent = 6.0f;
            constexpr float kBarRounding = 0.0f;

            constexpr ImU32 kColorBg = IM_COL32(40, 40, 40, 128);
            constexpr ImU32 kColorOutline = IM_COL32(60, 60, 60, 128);

            constexpr ImU32 kColorIntegrationOn = IM_COL32(60, 160, 75, 255);
            constexpr ImU32 kColorIntegrationOnHover = IM_COL32(80, 190, 95, 255);
            constexpr ImU32 kColorIntegrationOnActive = IM_COL32(50, 140, 65, 255);

            // Master-switch palette - the ONLY red/green toggle in the new pane.
            // All other toggles use the integration-green / gray dichotomy above.
            constexpr ImU32 kColorMasterOff = IM_COL32(200, 60, 60, 255);
            constexpr ImU32 kColorMasterOffHover = IM_COL32(225, 80, 80, 255);
            constexpr ImU32 kColorMasterOffActive = IM_COL32(180, 50, 50, 255);
        } // namespace overlay_style

        // Lazy hover-tooltip helper. Call AFTER the widget whose hover should
        // trigger the tooltip.
        void tip(const char *text)
        {
            if (text && *text &&
                ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            {
                ImGui::SetTooltip("%s", text);
            }
        }

        // Open a URL in the user's default browser. Used by the REST endpoint
        // click handler.
        bool open_url(const char *url)
        {
            if (!url || !*url)
                return false;
            const HINSTANCE rc = ::ShellExecuteA(nullptr, "open", url, nullptr, nullptr,
                                                 SW_SHOWNORMAL);
            return reinterpret_cast<INT_PTR>(rc) > 32;
        }

        // Nudge the cursor down so an icon-sized button lines up vertically with
        // frame-height neighbours (pills, text rows). Apply just before rendering
        // trailing gear or chevron icons so they share an optical baseline.
        constexpr float kGearVerticalNudge = 3.0f;
        void nudge_gear_y()
        {
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + kGearVerticalNudge);
        }

        // Right-align cursor for a trailing widget of given pixel width.
        constexpr float kRightEdgePullBack = 7.0f;
        void cursor_flush_right_for(float widget_w)
        {
            const float right_x = ImGui::GetWindowSize().x - kRightEdgePullBack - widget_w;
            ImGui::SameLine();
            if (right_x > ImGui::GetCursorPosX())
                ImGui::SetCursorPosX(right_x);
        }

        // Subdued "settings ⚙ / collapse ▴" disclosure. Right-anchored. Closed
        // state = gear; open state = chevron-up. Hover shows a faint tint.
        bool subtle_settings_toggle(bool &open, const char *id_suffix)
        {
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
            const float btn_w = static_cast<float>(icons_data::kIconSize);
            cursor_flush_right_for(btn_w);

            nudge_gear_y();
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1, 1, 1, 0.08f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1, 1, 1, 0.16f));
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            bool clicked = false;
            if (g_icons && g_icons->ready())
            {
                clicked = g_icons->button(open ? icons_data::ChevronUp
                                               : icons_data::Settings,
                                          id_suffix ? id_suffix : "settings");
            }
            else
            {
                const ImGuiDir dir = open ? ImGuiDir_Up : ImGuiDir_Right;
                char id[40];
                std::snprintf(id, sizeof(id), "##sd_%s",
                              id_suffix ? id_suffix : "settings");
                clicked = ImGui::ArrowButton(id, dir);
            }
            ImGui::PopStyleColor(4);
            ImGui::PopStyleVar();
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%s settings", open ? "Hide" : "Show");
            }
            if (clicked)
                open = !open;
            return open;
        }

        // Section header with a right-anchored ⚙ settings disclosure. Returns the
        // disclosure's open state, stored in ImGui's per-window state storage so
        // it survives across frames.
        //
        // `id` MUST be unique per section (used for ImGui state storage).
        bool section_header_with_settings(const char *title, const char *hint,
                                          const char *id)
        {
            ImGui::PushID(id);
            ImGui::Spacing();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(title);
            if (hint && hint[0])
            {
                ImGui::SameLine();
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("(%s)", hint);
            }
            ImGuiStorage *storage = ImGui::GetStateStorage();
            const ImGuiID state_key = ImGui::GetID("settings_open");
            bool open = storage->GetBool(state_key, false);
            subtle_settings_toggle(open, id);
            storage->SetBool(state_key, open);
            ImGui::Separator();
            ImGui::PopID();
            return open;
        }

        // Section header without a settings disclosure (Performance, Header, etc).
        void section_header_only(const char *title, const char *hint)
        {
            ImGui::Spacing();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(title);
            if (hint && hint[0])
            {
                ImGui::SameLine();
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("(%s)", hint);
            }
            ImGui::Separator();
        }

        // Dim sub-group label inside a section (e.g. "Rendering", "Activity",
        // "Boot" inside the Status section).
        void subgroup_label(const char *label)
        {
            ImGui::Spacing();
            ImGui::TextDisabled("%s", label);
        }

        // Pill toggle. `state == nullptr` reserves the column with empty space
        // (capability not applicable on this row). Returns true if the underlying
        // state changed this frame. Uses the integration-on green for ON; a
        // subdued gray panel for OFF.
        bool pill_toggle(const char *label, bool *state, const char *id_suffix)
        {
            const float w = ImGui::CalcTextSize("OUT").x + ImGui::GetStyle().FramePadding.x * 4.0f;
            const float h = ImGui::GetFrameHeight();
            if (state == nullptr)
            {
                ImGui::Dummy(ImVec2(w, h));
                return false;
            }
            char id[48];
            std::snprintf(id, sizeof(id), "%s##pill_%s_%s", label, label,
                          id_suffix ? id_suffix : "");
            bool changed = false;
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
            if (*state)
            {
                ImGui::PushStyleColor(ImGuiCol_Button, overlay_style::kColorIntegrationOn);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, overlay_style::kColorIntegrationOnHover);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, overlay_style::kColorIntegrationOnActive);
                ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(20, 20, 20, 255));
            }
            else
            {
                ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(70, 70, 70, 200));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(95, 95, 95, 220));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(60, 60, 60, 220));
                ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(200, 200, 200, 255));
            }
            if (ImGui::Button(id, ImVec2(w, h)))
            {
                *state = !*state;
                changed = true;
            }
            ImGui::PopStyleColor(4);
            ImGui::PopStyleVar();
            return changed;
        }

        // Master-switch toggle - red/green dichotomy, NOT the integration-green.
        // This is intentionally the only red/green control in the pane. Returns
        // true if the underlying state changed.
        bool master_toggle(bool *state, const char *id_suffix)
        {
            const float h = ImGui::GetFrameHeight();
            const float w = ImGui::CalcTextSize(" ON ").x + ImGui::GetStyle().FramePadding.x * 6.0f;
            char id[48];
            std::snprintf(id, sizeof(id), "%s##master_%s",
                          *state ? "ON" : "OFF",
                          id_suffix ? id_suffix : "engine");
            bool changed = false;
            if (*state)
            {
                ImGui::PushStyleColor(ImGuiCol_Button, overlay_style::kColorIntegrationOn);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, overlay_style::kColorIntegrationOnHover);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, overlay_style::kColorIntegrationOnActive);
                ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(20, 20, 20, 255));
            }
            else
            {
                ImGui::PushStyleColor(ImGuiCol_Button, overlay_style::kColorMasterOff);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, overlay_style::kColorMasterOffHover);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, overlay_style::kColorMasterOffActive);
                ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 255, 255, 255));
            }
            if (ImGui::Button(id, ImVec2(w, h)))
            {
                *state = !*state;
                changed = true;
            }
            ImGui::PopStyleColor(4);
            return changed;
        }

        // Compact a count to a 6-character right-justified string so columns align.
        //   < 100,000   →  "    1 "  ..  "99999 "    (5-digit integer + trailing space)
        //   < 1,000,000 →  "100.0k"  ..  "999.9k"
        //   < 1,000,000,000 → "  1.0M" .. "999.9M"
        //   >=        → "  1.0G"  ..  "999.9G"
        // Always 6 chars; safe to drop into "%s" formatters without further padding.
        std::string compact_count(uint64_t n)
        {
            char buf[16];
            if (n < 100000ULL)
            {
                std::snprintf(buf, sizeof(buf), "%5llu ", static_cast<unsigned long long>(n));
            }
            else if (n < 1000000ULL)
            {
                std::snprintf(buf, sizeof(buf), "%5.1fk", n / 1000.0);
            }
            else if (n < 1000000000ULL)
            {
                std::snprintf(buf, sizeof(buf), "%5.1fM", n / 1000000.0);
            }
            else
            {
                std::snprintf(buf, sizeof(buf), "%5.1fG", n / 1000000000.0);
            }
            return std::string(buf);
        }

        void status_dot(bool on, ImVec4 on_color = kGreen)
        {
            const ImVec4 col = on ? on_color : ImVec4(0.45f, 0.45f, 0.45f, 1.0f);
            ImGui::TextColored(col, on ? "[*]" : "[ ]");
        }

        void underlined_text(const char *text, ImVec4 color = kAccent)
        {
            const ImVec2 cursor = ImGui::GetCursorScreenPos();
            ImGui::TextColored(color, "%s", text);
            const ImVec2 size = ImGui::CalcTextSize(text);
            ImGui::GetWindowDrawList()->AddLine(
                ImVec2(cursor.x, cursor.y + size.y),
                ImVec2(cursor.x + size.x, cursor.y + size.y),
                ImGui::GetColorU32(color), 1.0f);
        }

        void show_status_header()
        {
            const auto target = core::get_target_info();
            const auto rest = core::get_rest_info();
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

        struct EngineBufferRow
        {
            const char *label;
            const char *semantic;           // ReShade texture-binding semantic (the .fx-side `texture x : SEMANTIC;` token)
            ffxiv::GroupId group;           // which captured group provides the data
            ffxiv::GroupId co_located_with; // non-None when this buffer is exposed via a sibling group's draw (multi-RT)
            const char *notes;              // shown when not yet exposed
        };

        void show_engine_buffers_panel()
        {
            static const EngineBufferRow rows[] = {
                {"Motion vectors", "MOTIONVECTORS", ffxiv::GroupId::MotionVectors, ffxiv::GroupId::None, "awaiting hit"},
                {"Normals", "NORMALS", ffxiv::GroupId::Normals, ffxiv::GroupId::None, "awaiting hit"},
                {"Material", "MATERIAL", ffxiv::GroupId::Material, ffxiv::GroupId::Normals, "awaiting hit"},
                {"Decals", "DECALS", ffxiv::GroupId::DecalNormals, ffxiv::GroupId::None, "awaiting hit"},
                {"Decals (water)", "DECALS_WATER", ffxiv::GroupId::DecalNormalsWaterOnly, ffxiv::GroupId::None, "awaiting hit"},
                {"UI bypass", "(timing hook)", ffxiv::GroupId::UI, ffxiv::GroupId::None, "no UI hash hit yet"},
                {"Albedo", "ALBEDO", ffxiv::GroupId::None, ffxiv::GroupId::DecalNormals, "awaiting hit"},
            };

            const auto fs = pipeline::frame_stats().snapshot();

            if (ImGui::BeginTable("engine_buffers", 4,
                                  ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp))
            {
                ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 24.0f);
                ImGui::TableSetupColumn("Buffer", ImGuiTableColumnFlags_WidthStretch, 0.30f);
                ImGui::TableSetupColumn("Semantic", ImGuiTableColumnFlags_WidthStretch, 0.35f);
                ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthStretch, 0.35f);

                for (const auto &r : rows)
                {
                    const bool tracked = r.group != ffxiv::GroupId::None;
                    const auto idx = static_cast<std::size_t>(r.group);
                    const uint64_t total = (tracked && idx < fs.group_hits_total.size())
                                               ? fs.group_hits_total[idx]
                                               : 0;
                    const bool direct_exposed = tracked && total > 0;

                    // Co-location: this buffer is delivered as a sibling RT of another
                    // group's draw (e.g., MATERIAL is RT1 of the dual-RT shader we
                    // classify as Normals - same draw, two outputs).
                    const auto colo_idx = static_cast<std::size_t>(r.co_located_with);
                    const uint64_t colo_total =
                        (r.co_located_with != ffxiv::GroupId::None && colo_idx < fs.group_hits_total.size())
                            ? fs.group_hits_total[colo_idx]
                            : 0;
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
                    if (direct_exposed)
                    {
                        ImGui::TextColored(kGreen, "discovered (%s hits)",
                                           compact_count(total).c_str());
                    }
                    else if (colo_exposed)
                    {
                        ImGui::TextColored(kAccent, "co-located via %s (%s hits)",
                                           ffxiv::group_name(r.co_located_with),
                                           compact_count(colo_total).c_str());
                    }
                    else
                    {
                        ImGui::TextColored(kDimText, "%s", r.notes);
                    }
                }
                ImGui::EndTable();
            }

            // Extraction status (Phase 2a): one line per semantic with copy stats.
            const auto ex = extraction::extraction_manager().snapshot();
            if (ex.semantic_count > 0)
            {
                ImGui::Spacing();
                ImGui::TextColored(kDimText, "Extraction (Phase 2a):  runtime=%s",
                                   ex.runtime_active ? "active" : "no");
                for (std::size_t i = 0; i < ex.semantic_count; ++i)
                {
                    const auto &s = ex.semantics[i];
                    if (s.copy_count == 0 && s.skip_format == 0 && s.last_error.empty())
                    {
                        // Idle and never errored - collapse to a single dim line.
                        continue;
                    }
                    const ImVec4 col = !s.last_error.empty() ? kRed
                                       : (s.copy_count > 0)  ? kGreen
                                                             : kDimText;
                    ImGui::TextColored(col,
                                       "  %-12s  copies=%s  skip=%s  src=%ux%u  last_frame=%llu  %s",
                                       s.semantic_name.c_str(),
                                       compact_count(s.copy_count).c_str(),
                                       compact_count(s.skip_format).c_str(),
                                       s.source_width, s.source_height,
                                       static_cast<unsigned long long>(s.last_copy_frame),
                                       s.last_error.empty() ? "" : s.last_error.c_str());
                }

                // Probe status - only render the line when the probe is configured.
                if (ex.probe.enabled)
                {
                    const auto &p = ex.probe;
                    const ImVec4 col = !p.state.last_error.empty() ? kRed
                                       : p.binding_active          ? kGreen
                                       : (p.state.copy_count > 0)  ? kAmber
                                                                   : kAccent;
                    // Path-specific slot label
                    int slot_display = -1;
                    switch (p.config.path)
                    {
                    case extraction::ProbePath::PixelRTV:
                        slot_display = p.config.rt_index;
                        break;
                    case extraction::ProbePath::PixelSRV:
                    case extraction::ProbePath::ComputeSRV:
                        slot_display = p.config.srv_slot;
                        break;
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
                auto &census = extraction::rt_census();
                const bool on = census.enabled();
                ImGui::TextColored(kDimText, "RT Census:");
                ImGui::SameLine();
                if (ImGui::SmallButton(on ? "Disable###rt_census_toggle" : "Enable###rt_census_toggle"))
                {
                    census.set_enabled(!on);
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Reset###rt_census_reset"))
                {
                    census.reset();
                }
                ImGui::SameLine();
                ImGui::TextColored(kDimText, "tracking %s RTs", compact_count(census.record_count()).c_str());
            }

            // SRV census toggle (v0.14 - for albedo SRV-side discovery).
            {
                auto &census = extraction::srv_census();
                const bool on = census.enabled();
                ImGui::TextColored(kDimText, "SRV Census:");
                ImGui::SameLine();
                if (ImGui::SmallButton(on ? "Disable###srv_census_toggle" : "Enable###srv_census_toggle"))
                {
                    census.set_enabled(!on);
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Reset###srv_census_reset"))
                {
                    census.reset();
                }
                ImGui::SameLine();
                ImGui::TextColored(kDimText, "tracking %s SRVs", compact_count(census.record_count()).c_str());
            }

            // Descriptor-tracker stats - confirms update_descriptor_tables /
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

            // UI Bypass (v0.16) - render_effects before UI.
            {
                const auto s = extraction::ui_bypass().snapshot();
                const ImVec4 col = !s.runtime_active ? kDimText
                                   : s.enabled       ? (s.triggers_total > 0 ? kGreen : kAmber)
                                                     : kDimText;
                ImGui::TextColored(col, "UI Bypass: %s",
                                   !s.runtime_active ? "no runtime" : s.enabled ? (s.triggers_total > 0 ? "active" : "armed (no UI hits yet)")
                                                                                : "disabled");
                ImGui::SameLine();
                if (ImGui::SmallButton(s.enabled ? "Disable###uib_toggle" : "Enable###uib_toggle"))
                {
                    extraction::ui_bypass().set_enabled(!s.enabled);
                }
                ImGui::SameLine();
                ImGui::TextColored(kDimText, "triggers=%s last_frame=%s",
                                   compact_count(s.triggers_total).c_str(),
                                   compact_count(s.last_trigger_frame).c_str());

                // ADDON_SHADINGWAY_PRESERVE_UI_ACTIVE is baked into compiled .fx
                // shaders. When the bypass toggle moves after the initial compile,
                // already-loaded effects still see the old value until they're
                // reloaded. Surface that with a one-click "Reload" button so the
                // user doesn't have to hunt for it.
                if (::shadingway::core::effect_signals().needs_reload())
                {
                    ImGui::TextColored(kAmber,
                                       "Reload ReShade effects to apply the ADDON_SHADINGWAY_PRESERVE_UI_ACTIVE change");
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Reload now###uib_reload_signals") &&
                        g_overlay_runtime != nullptr)
                    {
                        // nullptr = reload all effects, queued to next frame so it's
                        // safe to call from inside the overlay callback.
                        g_overlay_runtime->reload_effect_next_frame(nullptr);
                    }
                }
            }
        }

        // ─────────────────────────────────────────────────────────────────────────
        // Resolution pipeline panel
        // ─────────────────────────────────────────────────────────────────────────

        void show_resolution_pipeline_panel()
        {
            const auto s = pipeline::resolution_controller().snapshot();
            const char *mode = pipeline::mode_name(s.mode);

            ImVec4 mode_color = kDimText;
            if (s.mode == pipeline::ResolutionMode::Settled)
                mode_color = kGreen;
            else if (s.mode == pipeline::ResolutionMode::Discovering)
                mode_color = kAmber;
            else if (s.mode == pipeline::ResolutionMode::Settling)
                mode_color = kAccent;

            ImGui::TextColored(kDimText, "Mode: ");
            ImGui::SameLine(0, 0);
            ImGui::TextColored(mode_color, "%s", mode);
            ImGui::SameLine();
            ImGui::TextColored(kDimText, "   Hit rate: ");
            ImGui::SameLine(0, 0);
            ImVec4 hit_color = (s.hit_rate_percent >= 50)  ? kGreen
                               : (s.hit_rate_percent >= 5) ? kAmber
                                                           : kRed;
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
            if (ImGui::Button(forced.has_value() ? "Clear mode override" : "Force Discover"))
            {
                if (forced.has_value())
                {
                    pipeline::resolution_controller().force_mode(std::nullopt);
                }
                else
                {
                    pipeline::resolution_controller().force_mode(pipeline::ResolutionMode::Discovering);
                }
            }
            if (forced.has_value())
            {
                ImGui::SameLine();
                ImGui::TextColored(kAmber, "forced: %s",
                                   pipeline::mode_name(*forced));
            }
        }

        // ─────────────────────────────────────────────────────────────────────────
        // Jobs panel
        // ─────────────────────────────────────────────────────────────────────────

        ImVec4 job_status_color(jobs::JobStatus s)
        {
            switch (s)
            {
            case jobs::JobStatus::Running:
                return kGreen;
            case jobs::JobStatus::Throttled:
                return kAmber;
            case jobs::JobStatus::Disabled:
                return kDimText;
            case jobs::JobStatus::Completed:
                return kGreen;
            case jobs::JobStatus::Failed:
                return kRed;
            case jobs::JobStatus::Idle:
            default:
                return kAccent;
            }
        }

        void show_jobs_panel()
        {
            const auto infos = jobs::jobs().list();
            if (infos.empty())
            {
                ImGui::TextColored(kDimText, "No jobs registered.");
                return;
            }

            if (ImGui::BeginTable("jobs", 3, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp))
            {
                ImGui::TableSetupColumn("Job", ImGuiTableColumnFlags_WidthStretch, 0.30f);
                ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthStretch, 0.50f);
                ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 90.0f);

                for (const auto &i : infos)
                {
                    ImGui::TableNextRow();
                    ImGui::PushID(i.id.c_str());

                    ImGui::TableSetColumnIndex(0);
                    ImGui::Text("%s", i.name.c_str());
                    if (ImGui::IsItemHovered() && !i.description.empty())
                    {
                        ImGui::SetTooltip("%s", i.description.c_str());
                    }

                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextColored(job_status_color(i.status), "%s",
                                       jobs::status_name(i.status));
                    if (!i.status_text.empty())
                    {
                        ImGui::SameLine();
                        ImGui::TextColored(kDimText, "%s", i.status_text.c_str());
                    }
                    if (!i.last_result.empty())
                    {
                        ImGui::TextColored(kDimText, "%s", i.last_result.c_str());
                    }

                    ImGui::TableSetColumnIndex(2);
                    const bool can_start = i.actionable && i.status != jobs::JobStatus::Running;
                    if (!can_start)
                        ImGui::BeginDisabled();
                    if (ImGui::SmallButton(i.manual_only ? "Run" : "Start"))
                    {
                        if (!jobs::jobs().start(i.id))
                        {
                            g_last_action_message = std::string("Could not start ") + i.id;
                            g_last_action_color = kAmber;
                        }
                    }
                    if (!can_start)
                        ImGui::EndDisabled();
                    if (!i.actionable && i.gate_reason.has_value() && ImGui::IsItemHovered())
                    {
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

        void show_training_panel()
        {
            static training::Progress cached;
            static auto last_refresh = std::chrono::steady_clock::now();
            const auto now = std::chrono::steady_clock::now();
            const auto since_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      now - last_refresh)
                                      .count();
            if (since_ms > 500)
            {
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
            const bool can_start = (cached.state == training::SessionState::Idle ||
                                    cached.state == training::SessionState::Complete);
            const bool can_finish = (cached.state == training::SessionState::Active);

            if (!can_start)
                ImGui::BeginDisabled();
            if (ImGui::Button(cached.state == training::SessionState::Complete ? "Re-Start Training" : "Start Training"))
            {
                training::training_session().start();
                g_last_action_message = "Training started";
                g_last_action_color = kGreen;
            }
            if (!can_start)
                ImGui::EndDisabled();

            ImGui::SameLine();
            if (!can_finish)
                ImGui::BeginDisabled();
            if (ImGui::Button("Finish"))
            {
                training::training_session().finish();
                g_last_action_message = "Training finished";
                g_last_action_color = kGreen;
            }
            if (!can_finish)
                ImGui::EndDisabled();

            ImGui::SameLine();
            if (ImGui::SmallButton("Reset session"))
            {
                training::training_session().reset();
                g_last_action_message = "Session reset";
                g_last_action_color = kAccent;
            }

            if (ImGui::CollapsingHeader("Signatures detail"))
            {
                for (const auto &p : cached.per_signature)
                {
                    ImVec4 col = p.learned ? kGreen : kDimText;
                    ImGui::TextColored(col, "%s %s", p.learned ? "[OK]" : "[..]",
                                       p.signature_name.c_str());
                    ImGui::Indent();
                    ImGui::Text("group: %s    matches: %zu    bound: %zu",
                                ffxiv::group_name(p.group),
                                p.matching_count, p.actively_bound_count);
                    if (p.learned)
                    {
                        const auto sha_hex = pipeline::to_hex(p.exemplar_sha);
                        ImGui::Text("exemplar: %s (binds=%llu)",
                                    sha_hex.substr(0, 16).c_str(),
                                    static_cast<unsigned long long>(p.exemplar_bind_count));
                    }
                    ImGui::Unindent();
                }
            }
        }

        void show_live_frame_stats()
        {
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
            for (std::size_t i = 1; i < fs.group_hits_total.size(); ++i)
            {
                const auto g = static_cast<ffxiv::GroupId>(i);
                if (i >= static_cast<std::size_t>(ffxiv::GroupId::Count))
                    break;
                if (fs.group_hits_total[i] == 0 && fs.group_hits_this_frame[i] == 0)
                    continue;
                ImGui::Text("  %-28s %s / %s",
                            ffxiv::group_name(g),
                            compact_count(fs.group_hits_this_frame[i]).c_str(),
                            compact_count(fs.group_hits_total[i]).c_str());
            }
        }

        void show_capture_summary()
        {
            const auto s = pipeline::shader_profiles().stats();
            ImGui::TextColored(kDimText,
                               "Captured: %s profiles (%.1f MB bytecode)",
                               compact_count(s.profile_count).c_str(),
                               static_cast<double>(s.bytecode_bytes_stored) / (1024.0 * 1024.0));
            if (s.storage_cap_reached)
            {
                ImGui::TextColored(kRed, "WARNING: bytecode storage cap reached");
            }
        }

        // Helper: human-readable nanosecond formatter for the metrics panel.
        std::string fmt_ns(uint64_t ns)
        {
            char buf[24];
            if (ns < 1000ULL)
                std::snprintf(buf, sizeof(buf), "%4llu ns ", static_cast<unsigned long long>(ns));
            else if (ns < 1000000ULL)
                std::snprintf(buf, sizeof(buf), "%5.1f us", ns / 1000.0);
            else if (ns < 1000000000ULL)
                std::snprintf(buf, sizeof(buf), "%5.1f ms", ns / 1000000.0);
            else
                std::snprintf(buf, sizeof(buf), "%5.1f  s", ns / 1000000000.0);
            return std::string(buf);
        }

        void show_master_toggle_bar()
        {
            const bool enabled = pipeline::event_router::is_enabled();
            const ImVec4 col = enabled ? kGreen : kAmber;
            ImGui::TextColored(col, enabled ? "[ON]  Shadingway ACTIVE"
                                            : "[OFF] Shadingway BYPASSED  (all per-frame hot paths short-circuited)");
            ImGui::SameLine();
            if (ImGui::SmallButton(enabled ? "Disable###master_toggle" : "Enable###master_toggle"))
            {
                pipeline::event_router::set_enabled(!enabled);
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Reset metrics###reset_metrics"))
            {
                pipeline::metrics::reset_all();
            }
        }

        void show_event_metrics_panel()
        {
            if (ImGui::BeginTable("event_metrics", 4,
                                  ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp))
            {
                ImGui::TableSetupColumn("Handler", ImGuiTableColumnFlags_WidthStretch, 0.40f);
                ImGui::TableSetupColumn("Calls", ImGuiTableColumnFlags_WidthStretch, 0.20f);
                ImGui::TableSetupColumn("Total", ImGuiTableColumnFlags_WidthStretch, 0.20f);
                ImGui::TableSetupColumn("Mean", ImGuiTableColumnFlags_WidthStretch, 0.20f);
                ImGui::TableHeadersRow();

                // Aggregate total across all categories, for the "percentage of cost"
                // intuition. Skip on empty (avoid /0).
                uint64_t grand_total_ns = 0;
                for (std::size_t i = 0; i < pipeline::metrics::kCategoryCount; ++i)
                {
                    grand_total_ns += pipeline::metrics::snapshot(
                                          static_cast<pipeline::metrics::Category>(i))
                                          .total_ns;
                }

                for (std::size_t i = 0; i < pipeline::metrics::kCategoryCount; ++i)
                {
                    const auto c = static_cast<pipeline::metrics::Category>(i);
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

        // ─────────────────────────────────────────────────────────────────────────
        // v0.19 redesign - section skeletons
        //
        // These nine helpers form the new pane structure documented in
        // docs/plans/v0_19_overlay_redesign.md. Step 1 of the refactor wires them
        // up while delegating their bodies to the existing helpers so the pane
        // stays functional. Steps 2–7 progressively rewrite each helper's body.
        // ─────────────────────────────────────────────────────────────────────────

        // Listeningway-style identity block at the very top of the pane:
        //   File:         shadingway.addon
        //   Author:       Leon Aquitaine
        //   Version:      0.19.0.0
        //   Description:  <one-line tagline>
        //   Target  <exe (file_version)>
        void show_header_block()
        {
            const auto target = core::get_target_info();

            // Two-column read: dim label on the left, value on the right at a
            // fixed indent so the colons line up visually.
            constexpr float kLabelW = 90.0f;
            auto field = [&](const char *label, const char *fmt, ...)
            {
                ImGui::TextColored(kDimText, "%s", label);
                ImGui::SameLine(kLabelW);
                va_list ap;
                va_start(ap, fmt);
                ImGui::TextV(fmt, ap);
                va_end(ap);
            };

            field("File:", "shadingway.addon");
            field("Author:", "Leon Aquitaine");
            field("Version:", "%s", kAddonVersionString);
            field("Description:", "FFXIV-specialized ReShade addon \xE2\x80\x94 engine-data\n"
                                  "extraction and self-healing shader discovery.");

            ImGui::Spacing();
            ImGui::TextColored(kDimText, "Target");
            ImGui::SameLine(kLabelW);
            ImGui::Text("%s (%s)", target.exe_filename.c_str(),
                        target.file_version.c_str());
            ImGui::Separator();
        }

        // Render a colored badge with a layman-language tooltip on hover.
        void state_badge(const char *text, ImVec4 color, const char *tip_text)
        {
            ImGui::TextColored(color, "%s", text);
            tip(tip_text);
        }

        // ENGINE master row - the only red/green control in the pane.
        // Layout:  ENGINE · <state1>, <state2>                              [ ON ]
        // Returns the engine-enabled state. Caller uses it to decide whether to
        // render the rest of the pane (OFF → header + master row only).
        bool show_engine_master_row()
        {
            bool enabled = pipeline::event_router::is_enabled();

            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(kDimText, "ENGINE");

            if (enabled)
            {
                const auto rs = core::rendering_steady().snapshot();
                const auto as = core::activity_controller().snapshot();

                ImGui::SameLine();
                ImGui::TextColored(kDimText, "\xC2\xB7"); // middle dot

                // state1 - rendering steady badge.
                ImGui::SameLine();
                if (rs.steady)
                {
                    state_badge("Steady", kGreen,
                                "Frames are flowing normally. No long stalls have happened recently.");
                }
                else
                {
                    state_badge("Surge", kAmber,
                                "A long frame just happened - letting the engine settle before heavy work.");
                }

                ImGui::SameLine();
                ImGui::TextColored(kDimText, ",");

                // state2 - activity level badge.
                ImGui::SameLine();
                switch (as.level)
                {
                case core::ActivityLevel::Settled:
                    state_badge("Settled", kGreen,
                                "The addon has seen all the shapes it expects. It's not actively learning right now.");
                    break;
                case core::ActivityLevel::Discovering:
                    state_badge("Discovering", kAccent,
                                "Actively learning shapes - new pipelines or constants are still appearing.");
                    break;
                case core::ActivityLevel::Bootstrapping:
                    state_badge("Bootstrap", kDimText,
                                "Just started - waiting for the first few frames.");
                    break;
                default:
                    state_badge("?", kDimText, "Unknown activity level.");
                    break;
                }
            }
            else
            {
                ImGui::SameLine();
                ImGui::TextColored(kDimText, "\xC2\xB7"); // middle dot
                ImGui::SameLine();
                state_badge("Off", kRed,
                            "Engine is disabled. All per-frame hot paths are short-circuited.");
            }

            // Right-anchored ON/OFF toggle - the only red/green control in the pane.
            if (master_toggle(&enabled, "engine"))
            {
                pipeline::event_router::set_enabled(enabled);
            }
            tip(enabled
                    ? "Disable the engine. All extraction, discovery, and metric hot paths stop."
                    : "Enable the engine. Extraction and discovery resume on the next frame.");

            ImGui::Separator();
            return enabled;
        }

        // Small filled circle (exposed) / outlined circle (absent). Reserves a
        // fixed-width slot in the row so the label column lines up across rows.
        void buffer_indicator_dot(bool exposed, ImVec4 color)
        {
            const float h = ImGui::GetFrameHeight();
            const float r = 4.0f;
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const ImVec2 center(p.x + r + 2.0f, p.y + h * 0.5f);
            auto *dl = ImGui::GetWindowDrawList();
            if (exposed)
            {
                dl->AddCircleFilled(center, r, ImGui::ColorConvertFloat4ToU32(color));
            }
            else
            {
                dl->AddCircle(center, r, IM_COL32(120, 120, 120, 200), 0, 1.0f);
            }
            ImGui::Dummy(ImVec2((r + 2.0f) * 2.0f, h));
        }

        // Render one Buffers row: indicator dot · label · optional count · ON/OFF.
        // `count` of zero hides the count column entirely.
        // `toggle` mutates the user enable; nullptr renders no toggle.
        void buffer_row(bool exposed, ImVec4 dot_color, const char *label,
                        const char *label_tooltip,
                        uint64_t count, const char *count_tooltip,
                        bool *toggle, const char *toggle_id)
        {
            constexpr float kLabelColX = 30.0f;  // after the dot
            constexpr float kCountColX = 200.0f; // right-aligned end
            constexpr float kCountColW = 90.0f;

            ImGui::PushID(toggle_id);
            buffer_indicator_dot(exposed, dot_color);

            ImGui::SameLine(kLabelColX);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(label);
            if (label_tooltip && *label_tooltip)
                tip(label_tooltip);

            if (count > 0)
            {
                ImGui::SameLine(kCountColX);
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                ImGui::Text("%s", compact_count(count).c_str());
                ImGui::PopStyleColor();
                if (count_tooltip && *count_tooltip)
                    tip(count_tooltip);
            }

            if (toggle != nullptr)
            {
                // Right-anchored pill toggle.
                const float pill_w = ImGui::CalcTextSize("OUT").x + ImGui::GetStyle().FramePadding.x * 4.0f;
                cursor_flush_right_for(pill_w);
                pill_toggle(*toggle ? "ON " : "OFF", toggle, toggle_id);
            }
            ImGui::PopID();
        }

        void show_buffers_section()
        {
            if (!ImGui::CollapsingHeader("Buffers", ImGuiTreeNodeFlags_DefaultOpen))
                return;

            const auto fs = pipeline::frame_stats().snapshot();
            const auto uibs = extraction::ui_bypass().snapshot();
            auto &em = extraction::extraction_manager();

            struct BufRowSpec
            {
                const char *label;
                const char *label_tip;
                ffxiv::GroupId group;
                ffxiv::GroupId co_loc;
            };
            static constexpr BufRowSpec kRows[] = {
                {"Motion vectors", "Per-pixel screen-space velocity. Used by reprojection-based effects (TAA, motion blur, accumulation).", ffxiv::GroupId::MotionVectors, ffxiv::GroupId::None},
                {"Normals", "Per-pixel surface normals. Used by lighting, SSAO, and effects that need surface orientation.", ffxiv::GroupId::Normals, ffxiv::GroupId::None},
                {"Material", "Per-pixel material properties (roughness/metallic). Co-located with Normals \xE2\x80\x94 same draw, RT slot 1.", ffxiv::GroupId::Material, ffxiv::GroupId::Normals},
                {"Decals", "Decal layer for the regular pass.", ffxiv::GroupId::DecalNormals, ffxiv::GroupId::None},
                {"Decals (water)", "Decal layer for the water-only pass.", ffxiv::GroupId::DecalNormalsWaterOnly, ffxiv::GroupId::None},
                {"Albedo", "Per-pixel base color. Research deferred \xE2\x80\x94 not yet discovered on FFXIV.", ffxiv::GroupId::None, ffxiv::GroupId::DecalNormals},
            };

            constexpr const char *kCountTip =
                "Hits this session \xE2\x80\x94 draws matching this buffer's signature, "
                "cumulative since the addon loaded.";

            for (const auto &r : kRows)
            {
                const auto gidx = static_cast<std::size_t>(r.group);
                const uint64_t direct = (r.group != ffxiv::GroupId::None &&
                                         gidx < fs.group_hits_total.size())
                                            ? fs.group_hits_total[gidx]
                                            : 0;
                const auto coidx = static_cast<std::size_t>(r.co_loc);
                const uint64_t colo = (r.co_loc != ffxiv::GroupId::None &&
                                       coidx < fs.group_hits_total.size())
                                          ? fs.group_hits_total[coidx]
                                          : 0;
                const bool exposed = (direct > 0) || (colo > 0);
                const ImVec4 dot_col = (direct > 0) ? kGreen
                                       : (colo > 0) ? kAccent
                                                    : kDimText;
                const uint64_t shown_count = direct > 0 ? direct : colo;

                // Per-buffer toggle backed by ExtractionManager. For
                // GroupId::None rows (Albedo today) the lookup returns false and
                // the setter is a no-op; render as a disabled-looking pill.
                bool enabled = em.is_semantic_enabled(r.group);
                // Snapshot to detect a click; we set_semantic_enabled inside the
                // row handler so the ExtractionManager mutex isn't touched per-frame
                // unless the user actually flips the toggle.
                const bool was = enabled;
                buffer_row(exposed, dot_col, r.label, r.label_tip,
                           shown_count, kCountTip,
                           r.group == ffxiv::GroupId::None ? nullptr : &enabled,
                           r.label);
                if (enabled != was)
                {
                    em.set_semantic_enabled(r.group, enabled);
                }
            }

            // UI bypass - last row. Drives ui_bypass().set_enabled() instead of
            // the extraction_manager per-semantic toggle. The dot reflects "runtime
            // active AND triggers have fired" (the bypass observed the event), not
            // "the user enabled it".
            {
                const bool exposed = uibs.runtime_active &&
                                     uibs.enabled &&
                                     uibs.triggers_total > 0;
                const ImVec4 dot_col = exposed                                 ? kGreen
                                       : (uibs.runtime_active && uibs.enabled) ? kAmber
                                                                               : kDimText;
                bool uib_enabled = uibs.enabled;
                const bool was = uib_enabled;
                buffer_row(exposed, dot_col,
                           "UI bypass",
                           "Lets ReShade run effects after the UI is drawn. "
                           "Gated on engine steady state.",
                           uibs.triggers_total,
                           "Triggers this session \xE2\x80\x94 frames where the bypass "
                           "fired and ReShade ran post-UI.",
                           &uib_enabled, "ui_bypass");
                if (uib_enabled != was)
                {
                    extraction::ui_bypass().set_enabled(uib_enabled);
                }
            }
        }

        // Helper: render a label : value row in the Discovery / Status format -
        // dim label on the left, value on the right at a fixed column.
        void readout_row(const char *label, const char *fmt, ...)
        {
            constexpr float kValueColX = 130.0f;
            ImGui::TextColored(kDimText, "%s", label);
            ImGui::SameLine(kValueColX);
            va_list ap;
            va_start(ap, fmt);
            ImGui::TextV(fmt, ap);
            va_end(ap);
        }

        void show_discovery_section()
        {
            const auto s = pipeline::resolution_controller().snapshot();
            const auto cs_stats = pipeline::shader_profiles().stats();
            const auto cs = core::discovery_cache_status();
            const char *mode = pipeline::mode_name(s.mode);
            char hint[64];
            std::snprintf(hint, sizeof(hint), "%s", mode);

            if (!ImGui::CollapsingHeader("Discovery", ImGuiTreeNodeFlags_DefaultOpen))
                return;

            // Subtitle line - surfaces the mode without crowding the header chevron.
            ImGui::TextDisabled("(%s)", mode);

            // Hit rate (colored by quality).
            {
                ImVec4 hit_col = (s.hit_rate_percent >= 50)  ? kGreen
                                 : (s.hit_rate_percent >= 5) ? kAmber
                                                             : kRed;
                ImGui::TextColored(kDimText, "Hit rate");
                ImGui::SameLine(130.0f);
                ImGui::TextColored(hit_col, "%d %%", s.hit_rate_percent);
                tip("Fraction of newly-seen pipelines this session whose shader hashes "
                    "are already known. Higher is better; <5%% means the hash table is "
                    "drifting from this build.");
            }

            readout_row("Captured", "%s profiles  \xE2\x80\xA2  %.1f MB bytecode",
                        compact_count(cs_stats.profile_count).c_str(),
                        static_cast<double>(cs_stats.bytecode_bytes_stored) / (1024.0 * 1024.0));
            if (cs_stats.storage_cap_reached)
            {
                ImGui::SameLine();
                ImGui::TextColored(kRed, "(cap reached)");
            }

            readout_row("Session", "+%s newly discovered",
                        compact_count(s.discoveries_this_session).c_str());

            // Cache line - three exclusive states.
            ImGui::TextColored(kDimText, "Cache");
            ImGui::SameLine(130.0f);
            if (cs.hit_at_startup)
            {
                ImGui::TextColored(kGreen, "HIT at startup");
                ImGui::SameLine();
                ImGui::TextColored(kDimText,
                                   "(replayed %zu pixel + %zu compute, %zu constants)",
                                   cs.replayed_pixel, cs.replayed_compute, cs.replayed_constants);
            }
            else if (cs.present_on_disk)
            {
                ImGui::TextColored(kAmber, "MISS (exe-version mismatch)");
                ImGui::SameLine();
                ImGui::TextColored(kDimText, "disk_version=%s", cs.disk_exe_version.c_str());
            }
            else
            {
                ImGui::TextColored(kDimText, "no cache file present yet");
            }

            // Trailing actions: Discover + Retrain. Right-anchored as a cluster
            // so they read as the section's verbs.
            ImGui::Spacing();
            const auto forced = pipeline::resolution_controller().forced_mode();
            const char *discover_label = forced.has_value() ? "Stop forcing" : "Discover";
            const float btn_spacing = ImGui::GetStyle().ItemSpacing.x;
            const float discover_w = ImGui::CalcTextSize(discover_label).x +
                                     ImGui::GetStyle().FramePadding.x * 2.0f + 8.0f;
            const float retrain_w = ImGui::CalcTextSize("Retrain").x +
                                    ImGui::GetStyle().FramePadding.x * 2.0f + 8.0f;
            const float cluster_w = discover_w + btn_spacing + retrain_w;
            cursor_flush_right_for(cluster_w);

            if (ImGui::Button(discover_label))
            {
                if (forced.has_value())
                {
                    pipeline::resolution_controller().force_mode(std::nullopt);
                }
                else
                {
                    pipeline::resolution_controller().force_mode(
                        pipeline::ResolutionMode::Discovering);
                }
            }
            tip(forced.has_value()
                    ? "Release the forced Discovering mode and let the controller settle naturally."
                    : "Force the discovery pipeline back to active. Useful after a patch "
                      "when shader hashes have moved.");

            ImGui::SameLine();
            if (ImGui::Button("Retrain"))
            {
                core::activity_controller().request_retrain();
            }
            tip("Discard the 'settled' state and re-observe pipelines and constants "
                "from scratch.");
            // No per-section gear ⚙ until there are real settings to expose.
            // Standard: if not actionable, no action offered.
        }

        void show_integrations_section()
        {
            if (!ImGui::CollapsingHeader("Integrations", ImGuiTreeNodeFlags_DefaultOpen))
                return;

            // REST API row. URL on the left (clickable to open in a browser),
            // IN/OUT pills + gear right-anchored. Connection-state wiring beyond
            // "server is up" is deferred - IN reserved for future external-command
            // tracking, OUT shows whether the instrumentation server is bound.
            constexpr const char *kInstrumentationUrl = "http://127.0.0.1:48756";

            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(kDimText, "REST API");
            ImGui::SameLine(130.0f);
            // URL as a clickable link. Underlined, accent color.
            {
                const ImVec2 cursor = ImGui::GetCursorScreenPos();
                ImGui::TextColored(kAccent, "%s", kInstrumentationUrl);
                const ImVec2 size = ImGui::CalcTextSize(kInstrumentationUrl);
                ImGui::GetWindowDrawList()->AddLine(
                    ImVec2(cursor.x, cursor.y + size.y),
                    ImVec2(cursor.x + size.x, cursor.y + size.y),
                    ImGui::GetColorU32(kAccent), 1.0f);
                if (ImGui::IsItemClicked())
                    open_url(kInstrumentationUrl);
                tip("Click to open. External tools (overlays, controllers) connect "
                    "here to query Shadingway's state.");
            }

            // Right-anchored status indicator. OUT only - IN (external command
            // tracking) is not implemented, and no per-section gear settings
            // exist yet. Standard: if not actionable, no action offered. Both
            // get added back when there's actual behavior to attach.
            const char *out_text = "OUT";
            const float out_w = ImGui::CalcTextSize(out_text).x +
                                ImGui::GetStyle().FramePadding.x * 4.0f;
            cursor_flush_right_for(out_w);

            // Static badge - pill-shaped border, integration-green fill, but
            // unclickable. Signals "server is bound and listening."
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float h = ImGui::GetFrameHeight();
            const ImVec2 br(p.x + out_w, p.y + h);
            auto *dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(p, br, overlay_style::kColorIntegrationOn, 2.0f);
            const ImVec2 ts = ImGui::CalcTextSize(out_text);
            dl->AddText(ImVec2(p.x + (out_w - ts.x) * 0.5f,
                               p.y + (h - ts.y) * 0.5f),
                        IM_COL32(20, 20, 20, 255), out_text);
            ImGui::Dummy(ImVec2(out_w, h));
            tip("Instrumentation server is bound and accepting requests on the "
                "URL above.");

            // ─────────────────────────────────────────────────────────────
            // v0.20 — REST addon row. Surfaces who currently owns the
            // ReShade publishing surface (Shadingway or REST). When REST is
            // detected we go silent — captures still run for the HTTP API.
            // ─────────────────────────────────────────────────────────────
            ImGui::Spacing();
            const auto rest_info = ::shadingway::core::get_rest_info();
            const bool armed = ::shadingway::core::publishing_armed();

            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(kDimText, "REST addon");
            ImGui::SameLine(130.0f);
            if (rest_info.detected)
            {
                ImGui::TextColored(kAccent, "Detected");
                ImGui::SameLine();
                ImGui::TextColored(kDimText, armed
                                                 ? "— Shadingway publishing (forced)"
                                                 : "— Shadingway publishing silent");
                tip("REST is installed alongside Shadingway. When publishing "
                    "is silent, REST owns the ReShade surface (texture "
                    "bindings + uniforms). Shadingway still captures engine "
                    "data and exposes it via the HTTP API, just doesn't emit "
                    "to ReShade. Override via shadingway-settings.json → "
                    "mode.force.");
            }
            else
            {
                ImGui::TextColored(kDimText, "Not present");
                ImGui::SameLine();
                ImGui::TextColored(kAccent, "— Shadingway publishing");
                tip("No REST addon detected. Shadingway is the active "
                    "publisher to ReShade. Engine textures (NORMALS, "
                    "MOTIONVECTORS, etc.) and discovered constants bind under "
                    "the canonical and REST-compat alias names.");
            }
        }

        void show_maintenance_section()
        {
            if (!ImGui::CollapsingHeader("Maintenance", ImGuiTreeNodeFlags_DefaultOpen))
                return;

            // When ADDON_SHADINGWAY_PRESERVE_UI_ACTIVE has changed since the last
            // effect compile, surface a one-click reload button.
            // Originally inline next to the UI Bypass toggle in the old
            // engine-buffers panel; the new Buffers section drops it because the
            // banner concerns ALL loaded effects, not just the UI-bypass row.
            if (::shadingway::core::effect_signals().needs_reload())
            {
                ImGui::TextColored(kAmber,
                                   "ReShade effects need a reload to pick up the latest UI-bypass mode.");
                ImGui::SameLine();
                if (ImGui::SmallButton("Reload now###maint_reload_signals") &&
                    g_overlay_runtime != nullptr)
                {
                    g_overlay_runtime->reload_effect_next_frame(nullptr);
                }
                ImGui::Spacing();
            }

            const auto infos = jobs::jobs().list();
            if (infos.empty())
            {
                ImGui::TextColored(kDimText, "No jobs registered.");
                return;
            }

            constexpr float kLabelColX = 0.0f; // start at left edge
            constexpr float kStatusColX = 260.0f;

            for (const auto &i : infos)
            {
                ImGui::PushID(i.id.c_str());
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(i.name.c_str());
                if (!i.description.empty())
                    tip(i.description.c_str());

                ImGui::SameLine(kStatusColX);
                ImGui::TextColored(job_status_color(i.status), "%s",
                                   jobs::status_name(i.status));
                if (!i.status_text.empty())
                {
                    ImGui::SameLine();
                    ImGui::TextColored(kDimText, "%s", i.status_text.c_str());
                }

                // Right-anchored Run button.
                const float btn_w = ImGui::CalcTextSize(i.manual_only ? "Run" : "Start").x + ImGui::GetStyle().FramePadding.x * 4.0f;
                cursor_flush_right_for(btn_w);
                const bool can_start = i.actionable && i.status != jobs::JobStatus::Running;
                if (!can_start)
                    ImGui::BeginDisabled();
                if (ImGui::Button(i.manual_only ? "Run" : "Start"))
                {
                    if (!jobs::jobs().start(i.id))
                    {
                        g_last_action_message = std::string("Could not start ") + i.id;
                        g_last_action_color = kAmber;
                    }
                }
                if (!can_start)
                    ImGui::EndDisabled();
                if (!i.actionable && i.gate_reason.has_value())
                {
                    tip(i.gate_reason->c_str());
                }

                // Last-result line, dim, full-width on the next visual row.
                if (!i.last_result.empty())
                {
                    ImGui::TextColored(kDimText, "    %s", i.last_result.c_str());
                }
                ImGui::PopID();
            }

            // Action toast - visible until the next click re-writes the message.
            if (!g_last_action_message.empty())
            {
                ImGui::Spacing();
                ImGui::TextColored(g_last_action_color, "> %s",
                                   g_last_action_message.c_str());
            }
        }

        void show_status_section()
        {
            if (!ImGui::CollapsingHeader("Status"))
                return; // collapsed by default

            // Forensic detail behind the master row's badges. Flat layout - no
            // nested chevrons per design spec; subgroup labels delimit the three
            // groups (Rendering / Activity / Boot). The Retrain button and the
            // Discovery-cache content live in the Discovery section now.

            subgroup_label("Rendering");
            {
                const auto rs = core::rendering_steady().snapshot();
                ImGui::SameLine(80.0f);
                if (rs.steady)
                    ImGui::TextColored(kGreen, "Steady");
                else
                    ImGui::TextColored(kAmber, "Surge");
                ImGui::TextColored(kDimText,
                                   "    consecutive_frames=%llu/%d  pauses=%llu",
                                   static_cast<unsigned long long>(rs.consecutive_steady_frames),
                                   core::RenderingSteady::kRecoveryFramesRequired,
                                   static_cast<unsigned long long>(rs.pause_count_total));
                ImGui::TextColored(kDimText,
                                   "    last frame delta=%.2f ms (threshold %.0f ms)  pipelines_in_surge=%llu/%llu  frame=%llu",
                                   rs.last_frame_delta_ms,
                                   core::RenderingSteady::kPauseThresholdMs,
                                   static_cast<unsigned long long>(rs.pipelines_in_surge_window),
                                   static_cast<unsigned long long>(core::RenderingSteady::kPipelineSurgeThreshold),
                                   static_cast<unsigned long long>(rs.frame_index));
                if (!rs.last_pause_reason.empty())
                {
                    ImGui::TextColored(kDimText, "    last pause: %s (frame %llu)",
                                       rs.last_pause_reason.c_str(),
                                       static_cast<unsigned long long>(rs.last_pause_frame));
                }
            }

            subgroup_label("Activity");
            {
                const auto as = core::activity_controller().snapshot();
                ImVec4 col = kAccent;
                if (as.level == core::ActivityLevel::Bootstrapping)
                    col = kDimText;
                if (as.level == core::ActivityLevel::Discovering)
                    col = kAccent;
                if (as.level == core::ActivityLevel::Settled)
                    col = kGreen;
                ImGui::SameLine(80.0f);
                ImGui::TextColored(col, "%s", as.level_label);
                ImGui::TextColored(kDimText,
                                   "    in level=%llu ms  since init=%llu ms  presents=%llu",
                                   static_cast<unsigned long long>(as.ms_in_current_level),
                                   static_cast<unsigned long long>(as.ms_since_init),
                                   static_cast<unsigned long long>(as.presents_total));
                ImGui::TextColored(kDimText,
                                   "    quiet_pipelines=%llu/%d  quiet_constants=%llu/%d  unknown_hashes=%llu  promotions=%llu  demotions=%llu",
                                   static_cast<unsigned long long>(as.quiet_pipelines_frames),
                                   core::ActivityController::kQuietPipelinesFrames,
                                   static_cast<unsigned long long>(as.quiet_constants_frames),
                                   core::ActivityController::kQuietConstantsFrames,
                                   static_cast<unsigned long long>(as.unknown_hashes_in_window),
                                   static_cast<unsigned long long>(as.promotions_to_settled),
                                   static_cast<unsigned long long>(as.demotions_from_settled));
            }

            subgroup_label("Boot");
            {
                const auto bs = core::boot_sequencer().snapshot();
                ImVec4 phase_col = kGreen;
                if (bs.phase < core::BootPhase::FirstPresent)
                    phase_col = kAmber;
                if (bs.phase < core::BootPhase::DeviceReady)
                    phase_col = kDimText;
                ImGui::SameLine(80.0f);
                ImGui::TextColored(phase_col, "%s", bs.phase_label);
                ImGui::TextColored(kDimText,
                                   "    since boot=%llu ms  in phase=%llu ms  device=%s  runtime=%s",
                                   static_cast<unsigned long long>(bs.ms_since_addon_loaded),
                                   static_cast<unsigned long long>(bs.ms_in_current_phase),
                                   bs.device_alive ? "alive" : "down",
                                   bs.runtime_alive ? "alive" : "down");
                ImGui::TextColored(kDimText,
                                   "    presents=%llu  pipelines=%llu  quiet_frames=%u/%d  (modules table in Diagnostics)",
                                   static_cast<unsigned long long>(bs.presents_total),
                                   static_cast<unsigned long long>(bs.pipelines_seen_total),
                                   bs.quiet_present_frames,
                                   core::BootSequencer::kPipelinesStableQuietFrames);
            }
        }

        void show_diagnostics_section()
        {
            if (!ImGui::CollapsingHeader("Diagnostics"))
                return; // collapsed by default

            // Extraction status (Phase 2a) - per-semantic copy/skip stats + probe.
            // Migrated from the old show_engine_buffers_panel inline block.
            if (ImGui::CollapsingHeader("Extraction (per-semantic stats)"))
            {
                const auto ex = extraction::extraction_manager().snapshot();
                ImGui::TextColored(kDimText, "Runtime: %s",
                                   ex.runtime_active ? "active" : "no");
                for (std::size_t i = 0; i < ex.semantic_count; ++i)
                {
                    const auto &s = ex.semantics[i];
                    if (s.copy_count == 0 && s.skip_format == 0 && s.last_error.empty())
                    {
                        continue; // idle and never errored - skip noise
                    }
                    const ImVec4 col = !s.last_error.empty() ? kRed
                                       : (s.copy_count > 0)  ? kGreen
                                                             : kDimText;
                    ImGui::TextColored(col,
                                       "  %-12s  copies=%s  skip=%s  src=%ux%u  last_frame=%llu  %s",
                                       s.semantic_name.c_str(),
                                       compact_count(s.copy_count).c_str(),
                                       compact_count(s.skip_format).c_str(),
                                       s.source_width, s.source_height,
                                       static_cast<unsigned long long>(s.last_copy_frame),
                                       s.last_error.empty() ? "" : s.last_error.c_str());
                }
                if (ex.probe.enabled)
                {
                    const auto &p = ex.probe;
                    const ImVec4 col = !p.state.last_error.empty() ? kRed
                                       : p.binding_active          ? kGreen
                                       : (p.state.copy_count > 0)  ? kAmber
                                                                   : kAccent;
                    int slot_display = -1;
                    switch (p.config.path)
                    {
                    case extraction::ProbePath::PixelRTV:
                        slot_display = p.config.rt_index;
                        break;
                    case extraction::ProbePath::PixelSRV:
                    case extraction::ProbePath::ComputeSRV:
                        slot_display = p.config.srv_slot;
                        break;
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

            // Boot sequencer modules table - moved here from the old Status
            // section per spec ("Boot modules table → Diagnostics").
            if (ImGui::CollapsingHeader("Boot modules"))
            {
                const auto bs = core::boot_sequencer().snapshot();
                if (ImGui::BeginTable("boot_modules", 3,
                                      ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp))
                {
                    ImGui::TableSetupColumn("Module", ImGuiTableColumnFlags_WidthStretch, 0.40f);
                    ImGui::TableSetupColumn("Requires", ImGuiTableColumnFlags_WidthStretch, 0.30f);
                    ImGui::TableSetupColumn("Ready", ImGuiTableColumnFlags_WidthStretch, 0.30f);
                    ImGui::TableHeadersRow();
                    for (const auto &mr : bs.module_requirements)
                    {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::Text("%s", mr.id.c_str());
                        ImGui::TableSetColumnIndex(1);
                        ImGui::TextColored(kDimText, "%s", core::phase_name(mr.required));
                        ImGui::TableSetColumnIndex(2);
                        if (mr.ready)
                            ImGui::TextColored(kGreen, "ready");
                        else
                            ImGui::TextColored(kAmber, "waiting");
                    }
                    ImGui::EndTable();
                }
            }

            // Census - RT/SRV inventory tools + descriptor tracker stats.
            // Originally three separate inline blocks in show_engine_buffers_panel.
            if (ImGui::CollapsingHeader("Census (RT / SRV / Descriptor)"))
            {
                {
                    auto &census = extraction::rt_census();
                    const bool on = census.enabled();
                    ImGui::TextColored(kDimText, "RT Census:");
                    ImGui::SameLine();
                    if (ImGui::SmallButton(on ? "Disable###rt_census_toggle" : "Enable###rt_census_toggle"))
                    {
                        census.set_enabled(!on);
                    }
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Reset###rt_census_reset"))
                    {
                        census.reset();
                    }
                    ImGui::SameLine();
                    ImGui::TextColored(kDimText, "tracking %s RTs",
                                       compact_count(census.record_count()).c_str());
                }
                {
                    auto &census = extraction::srv_census();
                    const bool on = census.enabled();
                    ImGui::TextColored(kDimText, "SRV Census:");
                    ImGui::SameLine();
                    if (ImGui::SmallButton(on ? "Disable###srv_census_toggle" : "Enable###srv_census_toggle"))
                    {
                        census.set_enabled(!on);
                    }
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Reset###srv_census_reset"))
                    {
                        census.reset();
                    }
                    ImGui::SameLine();
                    ImGui::TextColored(kDimText, "tracking %s SRVs",
                                       compact_count(census.record_count()).c_str());
                }
                {
                    const auto s = pipeline::descriptor_tracking::descriptor_tracker().stats();
                    ImGui::TextColored(kDimText,
                                       "DescriptorTracker: tables=%s  slots=%s  updates=%s  copies=%s",
                                       compact_count(s.tracked_tables).c_str(),
                                       compact_count(s.tracked_slots).c_str(),
                                       compact_count(s.updates_total).c_str(),
                                       compact_count(s.copies_total).c_str());
                }
            }

            // Extraction layouts - moved here from the old on_overlay diagnostic dump.
            // Originally under "Extraction layouts (shape discovery)" inline collapsible.
            if (ImGui::CollapsingHeader("Extraction layouts (shape discovery)"))
            {
                ImGui::TextColored(kDimText,
                                   "Per-semantic descriptor layout. Hardcoded rows ship as initial guesses; "
                                   "promoted rows were learned by observation. See docs/PHILOSOPHY.md.");
                const auto snap = extraction::layout_discoverer().snapshot();
                if (ImGui::BeginTable("layouts", 7,
                                      ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp))
                {
                    ImGui::TableSetupColumn("Semantic", ImGuiTableColumnFlags_WidthStretch, 0.20f);
                    ImGui::TableSetupColumn("Kind", ImGuiTableColumnFlags_WidthStretch, 0.08f);
                    ImGui::TableSetupColumn("Stage", ImGuiTableColumnFlags_WidthStretch, 0.08f);
                    ImGui::TableSetupColumn("RP", ImGuiTableColumnFlags_WidthStretch, 0.05f);
                    ImGui::TableSetupColumn("Slot", ImGuiTableColumnFlags_WidthStretch, 0.07f);
                    ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthStretch, 0.20f);
                    ImGui::TableSetupColumn("Observations", ImGuiTableColumnFlags_WidthStretch, 0.32f);
                    ImGui::TableHeadersRow();
                    for (const auto &dl : snap.entries)
                    {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::Text("%s", ffxiv::group_name(dl.group));
                        ImGui::TableSetColumnIndex(1);
                        ImGui::TextColored(kDimText, "%s", extraction::layout_kind_name(dl.kind));
                        ImGui::TableSetColumnIndex(2);
                        ImGui::TextColored(kDimText, "%d", dl.stage);
                        ImGui::TableSetColumnIndex(3);
                        if (dl.promoted)
                            ImGui::TextColored(kGreen, "%d", dl.root_param);
                        else
                            ImGui::TextColored(kAmber, "%d?", dl.candidate_root_param);
                        ImGui::TableSetColumnIndex(4);
                        if (dl.promoted)
                            ImGui::TextColored(kGreen, "%d", dl.slot);
                        else
                            ImGui::TextColored(kAmber, "%d?", dl.candidate_slot);
                        ImGui::TableSetColumnIndex(5);
                        if (dl.promoted)
                            ImGui::TextColored(kGreen, "promoted");
                        else if (dl.observations == 0)
                            ImGui::TextColored(kDimText, "waiting for first dispatch");
                        else
                            ImGui::TextColored(kAmber, "%d/%d matches",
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
            if (ImGui::CollapsingHeader("Module Health (boundary defense)"))
            {
                const auto snap = core::module_health().snapshot();
                if (ImGui::BeginTable("module_health", 5,
                                      ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp))
                {
                    ImGui::TableSetupColumn("Module", ImGuiTableColumnFlags_WidthStretch, 0.25f);
                    ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthStretch, 0.12f);
                    ImGui::TableSetupColumn("Invocations", ImGuiTableColumnFlags_WidthStretch, 0.13f);
                    ImGui::TableSetupColumn("Failures", ImGuiTableColumnFlags_WidthStretch, 0.10f);
                    ImGui::TableSetupColumn("Last Error", ImGuiTableColumnFlags_WidthStretch, 0.40f);
                    ImGui::TableHeadersRow();
                    for (const auto &m : snap)
                    {
                        ImGui::TableNextRow();
                        ImGui::PushID(m.id.c_str());
                        ImGui::TableSetColumnIndex(0);
                        ImGui::Text("%s", m.display_name.c_str());
                        if (ImGui::IsItemHovered())
                            ImGui::SetTooltip("%s", m.id.c_str());
                        ImGui::TableSetColumnIndex(1);
                        const char *status_text = "healthy";
                        ImVec4 col = kGreen;
                        if (m.status == core::ModuleHealth::Status::Degraded)
                        {
                            status_text = "degraded";
                            col = kAmber;
                        }
                        if (m.status == core::ModuleHealth::Status::Disabled)
                        {
                            status_text = "DISABLED";
                            col = kRed;
                        }
                        ImGui::TextColored(col, "%s", status_text);
                        if (m.status == core::ModuleHealth::Status::Disabled)
                        {
                            ImGui::SameLine();
                            if (ImGui::SmallButton("Re-enable"))
                            {
                                core::module_health().reenable(m.id);
                            }
                        }
                        ImGui::TableSetColumnIndex(2);
                        ImGui::TextColored(kDimText, "%s", compact_count(m.invocation_count).c_str());
                        ImGui::TableSetColumnIndex(3);
                        ImGui::TextColored(m.failure_count > 0 ? kAmber : kDimText,
                                           "%s", compact_count(m.failure_count).c_str());
                        ImGui::TableSetColumnIndex(4);
                        if (!m.last_error.empty())
                        {
                            ImGui::TextColored(kRed, "%s", m.last_error.c_str());
                        }
                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
            }
            if (ImGui::CollapsingHeader("Constants (v0.15 - uniform exposure)"))
            {
                const auto promoted = pipeline::constant_discovery().list_promoted();
                const auto values = extraction::constant_extraction().snapshot();
                ImGui::Text("Promoted: %zu", promoted.size());
                if (promoted.empty())
                {
                    ImGui::TextColored(kDimText,
                                       "No constants promoted yet. Discovery requires Dxbc-parsed shaders "
                                       "in classified groups. Walk around in-game for a minute, then check back.");
                }
                else if (ImGui::BeginTable("constants", 5,
                                           ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp))
                {
                    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 0.30f);
                    ImGui::TableSetupColumn("Where", ImGuiTableColumnFlags_WidthStretch, 0.25f);
                    ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthStretch, 0.15f);
                    ImGui::TableSetupColumn("Captures", ImGuiTableColumnFlags_WidthStretch, 0.15f);
                    ImGui::TableSetupColumn("Bound", ImGuiTableColumnFlags_WidthStretch, 0.15f);
                    ImGui::TableHeadersRow();
                    // Cross-reference promoted descriptor with extraction-side slot
                    // for capture stats + bound-uniform count.
                    for (const auto &dc : promoted)
                    {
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
                        for (const auto &slot : values.slots)
                        {
                            if (slot.descriptor.canonical_name == dc.canonical_name)
                            {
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
            if (ImGui::CollapsingHeader("Training"))
            {
                show_training_panel();
            }
        }

        void show_performance_section()
        {
            if (!ImGui::CollapsingHeader("Performance"))
                return; // collapsed by default

            // Reset metrics - moved here from the old show_master_toggle_bar.
            // This is where the data being reset actually lives, so the action
            // sits with its content.
            if (ImGui::SmallButton("Reset metrics###reset_metrics"))
            {
                pipeline::metrics::reset_all();
            }
            tip("Zero all per-handler call counts and timings. Useful before "
                "isolating the cost of a specific scene or interaction.");

            if (ImGui::CollapsingHeader("Event metrics (per-handler cycles)"))
            {
                show_event_metrics_panel();
            }
            if (ImGui::CollapsingHeader("Live frame stats"))
            {
                show_live_frame_stats();
            }
        }

        // ─────────────────────────────────────────────────────────────────────────
        // Entry point - orchestrates the nine section helpers in new-layout order.
        // When ENGINE is OFF, only header + master row render (per design spec).
        // ─────────────────────────────────────────────────────────────────────────
        void on_overlay(reshade::api::effect_runtime *runtime)
        {
            g_overlay_runtime = runtime;
            g_icons = &g_icon_atlas; // make atlas available to widget helpers

            show_header_block();
            const bool engine_on = show_engine_master_row();
            if (!engine_on)
            {
                g_icons = nullptr;
                return;
            }

            show_buffers_section();
            show_discovery_section();
            show_integrations_section();
            show_maintenance_section();
            show_status_section();
            show_diagnostics_section();
            show_performance_section();

            g_icons = nullptr;
        }

    } // namespace

    void register_overlay()
    {
        // nullptr title → ReShade renders this callback inline inside the addon's
        // section of the Add-ons settings panel (not as a separate top-level
        // window). Matches the pattern Listeningway and other ReShade addons use.
        reshade::register_overlay(nullptr, on_overlay);
        shadingway::logging::info("ui: overlay registered (addon-settings pane)");
    }

    void unregister_overlay()
    {
        reshade::unregister_overlay(nullptr, on_overlay);
        shadingway::logging::info("ui: overlay unregistered");
    }

    // Runtime lifecycle - driven by pipeline::event_router. The icon atlas
    // needs a live device to create its texture, so init/destroy must run on
    // the render thread alongside ReShade's effect-runtime callbacks. The
    // IconAtlas instance lives in the anonymous namespace above; these are
    // just thin forwarders so event_router doesn't need to reach across it.
    void on_init_effect_runtime(reshade::api::effect_runtime *runtime)
    {
        g_icon_atlas.init(runtime);
    }

    void on_destroy_effect_runtime(reshade::api::effect_runtime *runtime)
    {
        g_icon_atlas.destroy(runtime);
    }

} // namespace shadingway::ui
