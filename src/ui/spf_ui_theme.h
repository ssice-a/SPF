#pragma once

#include "imgui.h"

#include <algorithm>
#include <cmath>

namespace spf {

// Exact IEC 61966-2-1 linear -> sRGB conversion matching UE5 Slate FLinearColor::ToFColor(true).
inline float UeLinearToSrgb(float v) {
    v = std::clamp(v, 0.0f, 1.0f);
    return (v <= 0.0031308f) ? (12.92f * v) : (1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
}

inline ImVec4 UeColor(float r, float g, float b, float a) {
    return ImVec4(UeLinearToSrgb(r), UeLinearToSrgb(g), UeLinearToSrgb(b), std::clamp(a, 0.0f, 1.0f));
}

inline ImU32 ToCol32(const ImVec4& c, float alpha_mul = 1.0f) {
    ImVec4 out = c;
    out.w = std::clamp(out.w * alpha_mul, 0.0f, 1.0f);
    return ImGui::ColorConvertFloat4ToU32(out);
}

// 1:1 faithful visual tokens extracted from original WBP_ModHub / WBP_ModTabButton /
// WBP_ModTabContent / WBP_ToggleGroupRow / WBP_MorphSliderRow / WBP_AnimEntryRow.
struct ModHubThemePalette {
    bool light_mode = false;

    // Window shell & chrome layers (ApplyAcrylicTheme — smoked obsidian glass tuned for DX12 sRGB)
    ImVec4 window_border_outline = ImVec4(1.00f, 1.00f, 1.00f, 0.28f);
    ImVec4 window_shell_bg       = ImVec4(0.085f, 0.088f, 0.102f, 0.80f);
    ImVec4 header_bg             = ImVec4(0.055f, 0.058f, 0.070f, 0.86f);
    ImVec4 header_glow_line      = ImVec4(1.00f, 1.00f, 1.00f, 0.14f);
    ImVec4 sidebar_bg            = ImVec4(0.048f, 0.050f, 0.062f, 0.72f);
    ImVec4 content_bg            = ImVec4(0.030f, 0.032f, 0.040f, 0.24f);
    ImVec4 footer_bg             = ImVec4(0.055f, 0.058f, 0.070f, 0.86f);
    ImVec4 divider_line          = ImVec4(1.00f, 1.00f, 1.00f, 0.12f);
    ImVec4 section_line          = ImVec4(1.00f, 1.00f, 1.00f, 0.14f);

    // Header pill controls & buttons
    ImVec4 pill_dark_bg          = ImVec4(0.030f, 0.032f, 0.040f, 0.62f);
    ImVec4 pill_outline          = ImVec4(1.00f, 1.00f, 1.00f, 0.15f);
    ImVec4 close_outline         = ImVec4(1.00f, 0.62f, 0.66f, 0.38f);
    ImVec4 close_hover_bg        = ImVec4(0.55f, 0.12f, 0.16f, 0.82f);

    // Sidebar tab buttons (WBP_ModTabButton::SetTabSelected)
    ImVec4 tab_selected_bg       = ImVec4(0.28f, 0.29f, 0.33f, 0.78f);
    ImVec4 tab_selected_border   = ImVec4(1.00f, 1.00f, 1.00f, 0.38f);
    ImVec4 tab_selected_strip    = ImVec4(0.98f, 0.98f, 1.00f, 1.00f);
    ImVec4 tab_idle_bg           = ImVec4(0.11f, 0.115f, 0.13f, 0.56f);
    ImVec4 tab_idle_border       = ImVec4(1.00f, 1.00f, 1.00f, 0.09f);
    ImVec4 tab_idle_strip        = ImVec4(1.00f, 1.00f, 1.00f, 0.16f);
    ImVec4 tab_hover_bg          = ImVec4(0.19f, 0.20f, 0.23f, 0.72f);

    // ToggleGroup 3-state monochrome/silver/champagne-gold palette (WBP_ToggleGroupRow::UpdateStateVisual)
    // State 0 (Default / Neutral Deep Obsidian Glass)
    ImVec4 state0_bg             = ImVec4(0.12f, 0.125f, 0.14f, 0.72f);
    ImVec4 state0_border         = ImVec4(1.00f, 1.00f, 1.00f, 0.13f);
    ImVec4 state0_accent         = ImVec4(0.66f, 0.67f, 0.72f, 0.82f);
    ImVec4 state0_badge_bg       = ImVec4(1.00f, 1.00f, 1.00f, 0.09f);

    // State 1 (Modified / Frosted Silver-White Highlight)
    ImVec4 state1_bg             = ImVec4(0.30f, 0.31f, 0.35f, 0.80f);
    ImVec4 state1_border         = ImVec4(1.00f, 1.00f, 1.00f, 0.46f);
    ImVec4 state1_accent         = ImVec4(0.98f, 0.98f, 1.00f, 1.00f);
    ImVec4 state1_badge_bg       = ImVec4(1.00f, 1.00f, 1.00f, 0.20f);

    // State >= 2 (Special Alt / Champagne Warm Gold Highlight)
    ImVec4 state2_bg             = ImVec4(0.34f, 0.27f, 0.17f, 0.82f);
    ImVec4 state2_border         = ImVec4(0.97f, 0.84f, 0.56f, 0.62f);
    ImVec4 state2_accent         = ImVec4(0.99f, 0.87f, 0.58f, 1.00f);
    ImVec4 state2_badge_bg       = ImVec4(0.94f, 0.78f, 0.46f, 0.25f);

    // Pills widget inner buttons
    ImVec4 pill_btn_active_bg    = ImVec4(0.38f, 0.39f, 0.44f, 0.88f);
    ImVec4 pill_btn_idle_bg      = ImVec4(0.10f, 0.105f, 0.12f, 0.66f);
    ImVec4 pill_btn_hover_bg     = ImVec4(0.22f, 0.23f, 0.26f, 0.78f);

    // Morph slider & anim rows (WBP_MorphSliderRow)
    ImVec4 row_card_bg           = ImVec4(0.11f, 0.115f, 0.13f, 0.72f);
    ImVec4 row_card_border       = ImVec4(1.00f, 1.00f, 1.00f, 0.14f);
    ImVec4 slider_track          = ImVec4(1.00f, 1.00f, 1.00f, 0.22f);
    ImVec4 slider_track_hover    = ImVec4(1.00f, 1.00f, 1.00f, 0.42f);
    ImVec4 slider_fill           = ImVec4(0.96f, 0.96f, 0.99f, 0.86f);
    ImVec4 slider_thumb          = ImVec4(0.98f, 0.98f, 1.00f, 1.00f);

    // Typography & status accents
    ImVec4 text_primary          = ImVec4(0.97f, 0.97f, 0.99f, 1.00f);
    ImVec4 text_secondary        = ImVec4(0.86f, 0.86f, 0.90f, 0.96f); // Always crisp light for dark glass surfaces
    ImVec4 text_muted            = ImVec4(0.68f, 0.69f, 0.74f, 0.92f);
    ImVec4 content_header_text   = ImVec4(0.88f, 0.88f, 0.92f, 0.96f); // Adapts to dark ink in LIGHT theme!
    ImVec4 icon_tint             = ImVec4(0.96f, 0.96f, 0.98f, 0.98f);
    ImVec4 scene_dot_green       = ImVec4(0.36f, 0.92f, 0.70f, 0.98f);
    ImVec4 warn_amber            = ImVec4(0.98f, 0.85f, 0.56f, 1.00f);
    ImVec4 danger_red            = ImVec4(1.00f, 0.48f, 0.52f, 1.00f);

    // Exact WBP_ModHub dimensions (at 100% scale)
    float default_win_w          = 920.0f;
    float default_win_h          = 680.0f;
    float header_height          = 54.0f;
    float footer_height          = 38.0f;
    float rail_width             = 236.0f;
    float window_radius          = 14.0f;
    float card_width             = 176.0f;
    float card_height            = 200.0f;
    float card_icon_size         = 58.0f;
    float switch_height          = 58.0f;
    float pills_height           = 96.0f;
    float wrap_gap               = 14.0f;

    static ModHubThemePalette Make(bool light, float opacity_mult = 1.0f) {
        ModHubThemePalette p;
        p.light_mode = light;
        const float op = std::clamp(opacity_mult, 0.45f, 1.15f);
        if (light) {
            // Original WBP_ModHub ApplyAcrylicTheme Light branch: frosted light silver glass + dark smoked chrome
            p.window_shell_bg       = ImVec4(0.86f, 0.87f, 0.90f, std::min(0.96f, 0.84f * op));
            p.window_border_outline = ImVec4(1.00f, 1.00f, 1.00f, 0.65f);
            p.header_bg             = ImVec4(0.14f, 0.145f, 0.17f, 0.88f);
            p.sidebar_bg            = ImVec4(0.22f, 0.23f, 0.26f, 0.76f);
            p.content_bg            = ImVec4(0.95f, 0.95f, 0.98f, 0.26f);
            p.footer_bg             = ImVec4(0.14f, 0.145f, 0.17f, 0.88f);
            p.tab_idle_bg           = ImVec4(0.16f, 0.165f, 0.19f, 0.72f);
            p.tab_selected_bg       = ImVec4(0.32f, 0.33f, 0.38f, 0.86f);
            p.state0_bg             = ImVec4(0.20f, 0.21f, 0.24f, 0.84f);
            p.state1_bg             = ImVec4(0.34f, 0.35f, 0.40f, 0.90f);
            p.state2_bg             = ImVec4(0.42f, 0.34f, 0.22f, 0.90f);
            p.row_card_bg           = ImVec4(0.18f, 0.19f, 0.22f, 0.84f);
            p.pill_btn_idle_bg      = ImVec4(0.14f, 0.145f, 0.17f, 0.78f);
            p.pill_btn_active_bg    = ImVec4(0.42f, 0.43f, 0.48f, 0.92f);
            p.content_header_text   = ImVec4(0.14f, 0.145f, 0.18f, 0.95f);
            p.section_line          = ImVec4(0.10f, 0.10f, 0.14f, 0.22f);
            p.text_muted            = ImVec4(0.76f, 0.77f, 0.82f, 0.94f);
        } else {
            p.window_shell_bg.w = std::clamp(0.80f * op, 0.42f, 0.96f);
            p.header_bg.w       = std::clamp(0.86f * op, 0.48f, 0.96f);
            p.sidebar_bg.w      = std::clamp(0.72f * op, 0.40f, 0.94f);
            p.footer_bg.w       = std::clamp(0.86f * op, 0.48f, 0.96f);
        }
        return p;
    }
};

inline void ApplyModHubAcrylicTheme(const ModHubThemePalette& p, float scale = 1.0f) {
    ImGuiStyle& style = ImGui::GetStyle();
    style = ImGuiStyle();
    ImGui::StyleColorsDark(&style);

    style.WindowRounding = p.window_radius;
    style.ChildRounding = 0.0f;
    style.FrameRounding = 7.0f;
    style.PopupRounding = 10.0f;
    style.ScrollbarRounding = 6.0f;
    style.GrabRounding = 6.0f;
    style.WindowBorderSize = 0.0f; // We draw crisp custom 1.5px WindowBorder with specular rim
    style.ChildBorderSize = 0.0f;
    style.FrameBorderSize = 1.0f;
    style.WindowPadding = ImVec2(0.0f, 0.0f); // Frameless chrome fills edge-to-edge
    style.FramePadding = ImVec2(10.0f, 5.0f);
    style.ItemSpacing = ImVec2(8.0f, 8.0f);
    style.ScrollbarSize = 8.0f;

    ImVec4* c = style.Colors;
    c[ImGuiCol_WindowBg]            = ImVec4(0.0f, 0.0f, 0.0f, 0.0f); // Custom rounded shell painted in DrawList
    c[ImGuiCol_ChildBg]             = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_PopupBg]             = UeColor(0.025f, 0.025f, 0.030f, 0.96f);
    c[ImGuiCol_Border]              = p.pill_outline;
    c[ImGuiCol_FrameBg]             = p.pill_dark_bg;
    c[ImGuiCol_FrameBgHovered]      = p.tab_hover_bg;
    c[ImGuiCol_FrameBgActive]       = p.tab_selected_bg;
    c[ImGuiCol_Button]              = p.pill_btn_idle_bg;
    c[ImGuiCol_ButtonHovered]       = p.pill_btn_hover_bg;
    c[ImGuiCol_ButtonActive]        = p.pill_btn_active_bg;
    c[ImGuiCol_Header]              = p.tab_selected_bg;
    c[ImGuiCol_HeaderHovered]       = p.tab_hover_bg;
    c[ImGuiCol_HeaderActive]        = p.pill_btn_active_bg;
    c[ImGuiCol_SliderGrab]          = p.slider_thumb;
    c[ImGuiCol_SliderGrabActive]    = UeColor(1.0f, 1.0f, 1.0f, 1.0f);
    c[ImGuiCol_CheckMark]           = p.state2_accent;
    c[ImGuiCol_Text]                = p.text_primary;
    c[ImGuiCol_TextDisabled]        = p.text_muted;
    c[ImGuiCol_Separator]           = p.divider_line;
    c[ImGuiCol_ScrollbarBg]         = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_ScrollbarGrab]       = UeColor(1.0f, 1.0f, 1.0f, 0.18f);
    c[ImGuiCol_ScrollbarGrabHovered]= UeColor(1.0f, 1.0f, 1.0f, 0.34f);
    c[ImGuiCol_ScrollbarGrabActive] = UeColor(1.0f, 1.0f, 1.0f, 0.50f);

    if (scale != 1.0f) {
        style.ScaleAllSizes(scale);
    }
}

} // namespace spf
