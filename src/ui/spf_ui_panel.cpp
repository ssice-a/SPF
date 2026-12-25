#include "ui/spf_ui_panel.h"

#include "imgui.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <unordered_set>

namespace spf {

namespace {

const char* PhysicsPhaseLabel(PhysicsPhase p) {
    switch (p) {
        case PhysicsPhase::Pre: return "PRE";
        case PhysicsPhase::Post: return "POST";
        case PhysicsPhase::Both: return "BOTH";
        case PhysicsPhase::Replace: return "REPLACE";
        case PhysicsPhase::Auto: return "AUTO";
    }
    return "AUTO";
}

const char* AnimModeLabel(AnimPlayMode m) {
    switch (m) {
        case AnimPlayMode::Full: return "Full";
        case AnimPlayMode::LayeredBone: return "Layered";
        case AnimPlayMode::Additive: return "Additive";
        case AnimPlayMode::MorphOnly: return "Morph";
    }
    return "Full";
}

ToggleUiStyle ResolveEffectiveToggleStyle(const ToggleGroupDecl& grp) {
    if (grp.ui_style != ToggleUiStyle::Auto) return grp.ui_style;
    return (grp.states.size() >= 3) ? ToggleUiStyle::Pills : ToggleUiStyle::Switch;
}

bool ContainsIgnoreCase(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return true;
    const std::string h = ToLowerAscii(haystack);
    const std::string n = ToLowerAscii(needle);
    return h.find(n) != std::string::npos;
}

// Always set an explicit wrap width inside ImGui tooltips!
// Without PushTextWrapPos, ImGui::TextWrapped() wraps at ContentRegionMax (0px on auto-resize tooltips),
// which breaks CJK text into 1-character vertical columns!
void ShowWrappedTooltip(const char* text, float scale) {
    if (!text || text[0] == '\0') return;
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(std::max(280.0f, 380.0f * scale));
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

bool IsHeroDelim(char c) {
    return c == '/' || c == '\\' || c == '_' || c == '-' || c == '.' || c == ' ' || c == ':';
}

bool MatchHeroToken(std::string_view low, std::string_view key) {
    if (key.empty() || low.size() < key.size()) return false;
    size_t pos = 0;
    while ((pos = low.find(key, pos)) != std::string_view::npos) {
        const bool left_ok = (pos == 0) || IsHeroDelim(low[pos - 1]);
        const size_t end = pos + key.size();
        bool right_ok = (end == low.size()) || IsHeroDelim(low[end]) ||
                        std::isdigit(static_cast<unsigned char>(low[end])) != 0;
        if (!right_ok) {
            const std::string_view tail = low.substr(end);
            static constexpr std::string_view kKnownSuffixes[] = {
                "default", "skin", "body", "hair", "head", "face", "equip", "costume", "dress", "weapon",
            };
            for (std::string_view suf : kKnownSuffixes) {
                if (tail.size() >= suf.size() && tail.substr(0, suf.size()) == suf &&
                    (tail.size() == suf.size() || IsHeroDelim(tail[suf.size()]) ||
                     std::isdigit(static_cast<unsigned char>(tail[suf.size()])) != 0)) {
                    right_ok = true;
                    break;
                }
            }
        }
        if (left_ok && right_ok) return true;
        pos += 1;
    }
    return false;
}

std::string LookupFriendlyZhCharacterName(
    std::string_view token,
    const GameProfileConfig* game_profile,
    bool english_only) {
    if (!game_profile || game_profile->character_names.empty() || token.empty()) return {};
    const std::string low = ToLowerAscii(token);
    for (const auto& [key, zh] : game_profile->character_names) {
        if (key.empty() || zh.empty()) continue;
        if (MatchHeroToken(low, key)) {
            std::string pretty_eng = key;
            pretty_eng[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(pretty_eng[0])));
            if (english_only) return pretty_eng;
            return zh + " · " + pretty_eng;
        }
    }
    return {};
}

const char* InnerTabName(SpfModInnerTab t) {
    switch (t) {
        case SpfModInnerTab::Appearance: return "appearance";
        case SpfModInnerTab::MaterialSlots: return "materials";
        case SpfModInnerTab::Parameters: return "parameters";
        case SpfModInnerTab::Animations: return "animations";
        case SpfModInnerTab::Hotkeys: return "hotkeys";
    }
    return "appearance";
}

SpfModInnerTab ParseInnerTabName(std::string_view s) {
    if (EqualsIgnoreCase(s, "materials")) return SpfModInnerTab::MaterialSlots;
    if (EqualsIgnoreCase(s, "parameters")) return SpfModInnerTab::Parameters;
    if (EqualsIgnoreCase(s, "animations")) return SpfModInnerTab::Animations;
    if (EqualsIgnoreCase(s, "hotkeys")) return SpfModInnerTab::Hotkeys;
    return SpfModInnerTab::Appearance;
}

// Draw a rounded glass pill/button with optional outline and centered text; returns true when clicked.
bool DrawGlassButton(
    const char* id,
    const char* label,
    const ImVec2& size,
    float rounding,
    ImU32 bg_idle,
    ImU32 bg_hover,
    ImU32 bg_active,
    ImU32 outline_col,
    ImU32 text_col,
    float outline_w = 1.0f) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, size);
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 pmax(pos.x + size.x, pos.y + size.y);
    const ImU32 fill = held ? bg_active : (hovered ? bg_hover : bg_idle);
    dl->AddRectFilled(pos, pmax, fill, rounding);
    if (outline_w > 0.0f && (outline_col >> 24) > 0) {
        dl->AddRect(pos, pmax, outline_col, rounding, 0, outline_w);
    }
    const ImVec2 ts = ImGui::CalcTextSize(label);
    dl->AddText(
        ImVec2(pos.x + (size.x - ts.x) * 0.5f, pos.y + (size.y - ts.y) * 0.5f),
        text_col, label);
    return clicked;
}

void DrawHotkeyPillAt(
    ImDrawList* dl,
    const ImVec2& pmin,
    const ImVec2& pmax,
    const std::string& text,
    float radius,
    const ModHubThemePalette& pal) {
    dl->AddRectFilled(pmin, pmax, ToCol32(pal.pill_dark_bg), radius);
    dl->AddRect(pmin, pmax, ToCol32(pal.pill_outline), radius, 0, 1.0f);
    const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
    dl->AddText(
        ImVec2(pmin.x + (pmax.x - pmin.x - ts.x) * 0.5f, pmin.y + (pmax.y - pmin.y - ts.y) * 0.5f),
        ToCol32(pal.text_secondary), text.c_str());
}

} // namespace

std::string FormatFriendlyCharacterName(
    std::string_view asset_path,
    std::string_view short_name,
    const GameProfileConfig* game_profile,
    bool english_only) {
    if (std::string alias = LookupFriendlyZhCharacterName(short_name, game_profile, english_only); !alias.empty()) return alias;
    if (std::string alias = LookupFriendlyZhCharacterName(asset_path, game_profile, english_only); !alias.empty()) return alias;
    // Update-proof runtime extraction from UE asset path (/Hero/<Code>/ or /Character(s)/<Code>/)
    // or mesh short name (SK_<Code>[Default]_...), requiring ZERO offline character dictionary!
    const std::string low_p = ToLowerAscii(asset_path);
    static constexpr std::string_view kDirMarkers[] = {"/hero/", "/characters/", "/character/"};
    for (std::string_view marker : kDirMarkers) {
        const size_t hpos = low_p.find(marker);
        if (hpos != std::string::npos && hpos + marker.size() < asset_path.size()) {
            const size_t start = hpos + marker.size();
            const size_t end = asset_path.find('/', start);
            const std::string seg(asset_path.substr(start, end == std::string::npos ? std::string::npos : end - start));
            if (!seg.empty() && !EqualsIgnoreCase(seg, "hero") && !EqualsIgnoreCase(seg, "default")) {
                return seg;
            }
        }
    }
    std::string nm(short_name);
    if (nm.size() > 4 && EqualsIgnoreCase(std::string_view(nm).substr(0, 4), "SKM_")) {
        nm = nm.substr(4);
    } else if (nm.size() > 3 && EqualsIgnoreCase(std::string_view(nm).substr(0, 3), "SK_")) {
        nm = nm.substr(3);
    }
    const size_t us = nm.find('_');
    if (us != std::string::npos && us >= 2) nm.resize(us);
    // Strip trailing variant suffixes like "Default" when a clean code name remains (e.g. "RosyDefault" -> "Rosy")
    static constexpr std::string_view kStripTails[] = {"default", "combat", "normal"};
    const std::string low_nm = ToLowerAscii(nm);
    for (std::string_view tail : kStripTails) {
        if (low_nm.size() >= tail.size() + 2u &&
            low_nm.compare(low_nm.size() - tail.size(), tail.size(), tail) == 0) {
            nm.resize(nm.size() - tail.size());
            break;
        }
    }
    return nm.empty() ? std::string(short_name) : nm;
}

void SpfModHubPanel::DrawIconAt(
    ImDrawList* dl,
    const ResolvedIconInfo* icon,
    const ImVec2& pos,
    float size,
    std::string_view fallback_tag,
    ImU32 tint_col) {
    const ImVec2 pmax(pos.x + size, pos.y + size);
    if (icon && icon->gpu.IsValid()) {
        dl->AddImage(
            static_cast<ImTextureID>(icon->gpu.texture_id),
            pos, pmax,
            ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
            tint_col);
    } else {
        dl->AddRectFilled(pos, pmax, IM_COL32(45, 45, 52, 160), 6.0f);
        dl->AddRect(pos, pmax, IM_COL32(255, 255, 255, 45), 6.0f);
        std::string tag(fallback_tag.substr(0, std::min<size_t>(fallback_tag.size(), 3)));
        if (tag.empty()) tag = "IC";
        const ImVec2 ts = ImGui::CalcTextSize(tag.c_str());
        dl->AddText(
            ImVec2(pos.x + (size - ts.x) * 0.5f, pos.y + (size - ts.y) * 0.5f),
            tint_col, tag.c_str());
    }
}

void SpfModHubPanel::GetStateColors(
    int active_state,
    ImVec4& out_bg,
    ImVec4& out_border,
    ImVec4& out_accent,
    ImVec4& out_badge_bg) const {
    // Exact 3-state color system from WBP_ToggleGroupRow::UpdateStateVisual
    if (active_state <= 0) {
        out_bg = palette_.state0_bg;
        out_border = palette_.state0_border;
        out_accent = palette_.state0_accent;
        out_badge_bg = palette_.state0_badge_bg;
    } else if (active_state == 1) {
        out_bg = palette_.state1_bg;
        out_border = palette_.state1_border;
        out_accent = palette_.state1_accent;
        out_badge_bg = palette_.state1_badge_bg;
    } else {
        out_bg = palette_.state2_bg;
        out_border = palette_.state2_border;
        out_accent = palette_.state2_accent;
        out_badge_bg = palette_.state2_badge_bg;
    }
}

void SpfModHubPanel::ApplyPanelMemory(const PanelPersistedMemory& mem) {
    light_theme_ = mem.light_theme;
    theme_dirty_ = true;
    only_live_chars_ = mem.only_live_chars;
    if (!mem.selected_mod_id.empty()) {
        selected_mod_id_ = mem.selected_mod_id;
    }
    inner_tab_ = ParseInnerTabName(mem.selected_inner_tab);
}

void SpfModHubPanel::CapturePanelMemory(PanelPersistedMemory& io_mem) const {
    io_mem.light_theme = light_theme_;
    io_mem.only_live_chars = only_live_chars_;
    io_mem.selected_mod_id = selected_mod_id_;
    io_mem.selected_inner_tab = InnerTabName(inner_tab_);
}

namespace {

const char* EntitySourceLabel(EntitySource src, std::string_view lang_code, const ExternalI18nData* ext_i18n) {
    switch (src) {
        case EntitySource::World: return TranslateUiText(lang_code, "世界", "World", ext_i18n);
        case EntitySource::Npc: return "NPC";
        case EntitySource::Cutscene: return TranslateUiText(lang_code, "剧情", "Cutscene", ext_i18n);
        case EntitySource::Ui: return "UI";
        default: return TranslateUiText(lang_code, "未知", "Unknown", ext_i18n);
    }
}

} // namespace

const std::string& SpfModHubPanel::ResolveModLabel(
    const std::string& primary,
    const LocalizedAlts* alts,
    bool* out_was_auto) const {
    if (out_was_auto) *out_was_auto = false;
    if (primary.empty() && (!alts || alts->empty())) return primary;
    // Fast-path 1: explicit Tier 1 alt for target language (zero allocations!)
    if (alts) {
        if (const std::string* exact = alts->Find(lang_code_); exact && !exact->empty()) {
            return *exact;
        }
    }
    const bool has_ext_overrides = (ext_i18n_ && !ext_i18n_->direct_overrides.empty());
    // Fast-path 2: primary text is already written in target language and no user override exists (zero allocs!)
    if (!has_ext_overrides && !primary.empty() && DetectTextScript(primary) == lang_code_) {
        return primary;
    }
    if (!auto_translate_mod_labels_ && (!alts || alts->empty())) {
        return primary;
    }
    // Compact cache key: avoid concatenating all alt strings on every frame (hash alts into 64-bit FNV-1a!)
    std::string key;
    if (!alts || alts->empty()) {
        if (auto it = mod_text_cache_.find(primary); it != mod_text_cache_.end()) {
            if (out_was_auto) *out_was_auto = it->second.was_auto;
            return it->second.text;
        }
        key = primary;
    } else {
        uint64_t h = 14695981039346656037ull;
        for (const auto& kv : alts->entries) {
            for (unsigned char c : kv.first) { h ^= c; h *= 1099511628211ull; }
            h ^= 0xFFu; h *= 1099511628211ull;
            for (unsigned char c : kv.second) { h ^= c; h *= 1099511628211ull; }
            h ^= 0xFEu; h *= 1099511628211ull;
        }
        char hbuf[20];
        std::snprintf(hbuf, sizeof(hbuf), "\x1F%016llx", static_cast<unsigned long long>(h));
        key.reserve(primary.size() + 17);
        key.append(primary);
        key.append(hbuf);
        if (auto it = mod_text_cache_.find(key); it != mod_text_cache_.end()) {
            if (out_was_auto) *out_was_auto = it->second.was_auto;
            return it->second.text;
        }
    }
    bool was_auto = false;
    std::string resolved = ResolveLocalizedModText(
        primary, alts, lang_code_, auto_translate_mod_labels_, ext_i18n_.get(), &was_auto);
    auto [ins_it, _] = mod_text_cache_.emplace(std::move(key), CachedModText{std::move(resolved), was_auto});
    if (out_was_auto) *out_was_auto = ins_it->second.was_auto;
    return ins_it->second.text;
}

const std::string& SpfModHubPanel::ResolveRawModLabel(
    const std::string& raw,
    bool* out_was_auto) const {
    return ResolveModLabel(raw, nullptr, out_was_auto);
}

void SpfModHubPanel::ClearOptimisticParamsForMod(const std::string& mod_id) {
    const std::string prefix = mod_id + "|";
    for (auto it = optimistic_params_.begin(); it != optimistic_params_.end(); ) {
        if (it->first.rfind(prefix, 0) == 0) it = optimistic_params_.erase(it);
        else ++it;
    }
}

void SpfModHubPanel::ClearSlotDynamicCaches(int slot_index) {
    const std::string prefix = std::to_string(slot_index) + "|";
    auto erase_prefix = [&](auto& map) {
        for (auto it = map.begin(); it != map.end(); ) {
            if (it->first.rfind(prefix, 0) == 0) it = map.erase(it);
            else ++it;
        }
    };
    erase_prefix(live_mat_dyn_scalars_);
    erase_prefix(live_mat_dyn_scalar_unit_range_);
    erase_prefix(live_mat_dyn_vectors_);
}

void SpfModHubPanel::Render(
    const SpfStateStore& store,
    SpfResourceManager& resources,
    const SpfInputRouter& input_router,
    GlobalConfig& config,
    const std::unordered_map<std::string, EntityCountSummary>& entity_counts,
    const ExprEvalContext& env_ctx,
    std::vector<UiPanelEvent>& out_events,
    const SpfPerfSnapshot* perf_snapshot,
    const std::vector<PhysicsComponentDiagnostic>* physics_diags,
    const LiveMaterialInspectorSnapshot* mat_inspector,
    const GameProfileConfig* game_profile,
    const ThirdPartyPakScanSnapshot* third_party_paks) {
    if (!open_) {
        dragging_opacity_slider_ = false;
        prev_dragging_opacity_slider_ = false;
        prev_dragging_scale_slider_ = false;
        return;
    }
    dragging_opacity_slider_ = false;
    active_store_gen_ = store.Generation();
    ext_i18n_ = GetExternalI18nSnapshot();
    lang_code_ = ResolveEffectiveLanguageCode(config.language);
    english_ = (lang_code_ != "zh" && lang_code_ != "zh-tw");
    auto_translate_mod_labels_ = config.auto_translate_mod_labels;
    const uint64_t ext_rev = ext_i18n_ ? ext_i18n_->revision : 0u;
    if (cached_tr_lang_ != lang_code_ || cached_tr_auto_ != auto_translate_mod_labels_ ||
        cached_tr_ext_rev_ != ext_rev || cached_tr_store_gen_ != active_store_gen_) {
        mod_text_cache_.clear();
        cached_tr_lang_ = lang_code_;
        cached_tr_auto_ = auto_translate_mod_labels_;
        cached_tr_ext_rev_ = ext_rev;
        cached_tr_store_gen_ = active_store_gen_;
    }

    // Reconcile optimistic slider cache: keep live dragged thumb locked to mouse while GameThread catches up!
    if (last_optimistic_gen_ != active_store_gen_) {
        optimistic_params_.clear();
        optimistic_slot_opacities_.clear();
        last_optimistic_gen_ = active_store_gen_;
    } else {
        const bool mouse_down = ImGui::IsMouseDown(ImGuiMouseButton_Left);
        auto reconcile_map = [&](auto& map) {
            for (auto it = map.begin(); it != map.end(); ) {
                if (!mouse_down) it->second.dragging = false;
                const bool acked = use_event_ack_
                    ? (acked_event_seq_ >= it->second.sent_seq)
                    : (snapshot_revision_ > it->second.sent_revision ||
                       (snapshot_revision_ == 0 && it->second.sent_revision == 0));
                if (!it->second.dragging && acked) {
                    it = map.erase(it);
                } else {
                    ++it;
                }
            }
        };
        reconcile_map(optimistic_params_);
        reconcile_map(optimistic_slot_opacities_);
    }

    // Flush any live hotkey recorded for Preset Cycle or an Existing Slot Group right on the UI frame.
    if (has_pending_captured_key_) {
        has_pending_captured_key_ = false;
        if (capture_target_ == ShortcutCaptureTarget::PresetCycleKey && !capture_asset_path_.empty()) {
            UiPanelEvent ev;
            ev.kind = UiPanelEvent::Kind::SetLivePresetCycleKey;
            ev.binding_id = capture_asset_path_;
            ev.new_key = pending_captured_key_;
            out_events.push_back(std::move(ev));
        } else if (capture_target_ == ShortcutCaptureTarget::ExistingSlotGroup &&
                   !capture_asset_path_.empty() && capture_group_index_ >= 0) {
            UiPanelEvent ev;
            ev.kind = UiPanelEvent::Kind::UpdateLiveSlotGroupKey;
            ev.binding_id = capture_asset_path_;
            ev.index = capture_group_index_;
            ev.new_key = pending_captured_key_;
            out_events.push_back(std::move(ev));
        }
        capture_target_ = ShortcutCaptureTarget::None;
        capture_group_index_ = -1;
    }

    if (nav_tab_ == SpfNavTab::MaterialEditor) {
        nav_tab_ = SpfNavTab::CharacterMods;
        inner_tab_ = SpfModInnerTab::MaterialSlots;
    }

    const float s = std::clamp(config.ui_scale, 0.75f, 1.50f);
    const bool scale_or_theme_dirty = theme_dirty_ || (std::fabs(last_applied_scale_ - s) > 1e-4f);
    const bool opacity_dirty = (std::fabs(last_applied_opacity_ - config.background_opacity) > 1e-4f);
    if (scale_or_theme_dirty) {
        palette_ = ModHubThemePalette::Make(light_theme_, config.background_opacity / 0.88f);
        ApplyModHubAcrylicTheme(palette_, s);
        theme_dirty_ = false;
        last_applied_scale_ = s;
        last_applied_opacity_ = config.background_opacity;
    } else if (opacity_dirty) {
        // Fast path during opacity slider drag: refresh palette alpha only without rebuilding ImGuiStyle!
        palette_ = ModHubThemePalette::Make(light_theme_, config.background_opacity / 0.88f);
        last_applied_opacity_ = config.background_opacity;
    }

    const ImGuiIO& io = ImGui::GetIO();
    if (standalone_window_mode_) {
        const float m = standalone_shadow_margin_;
        win_pos_ = ImVec2(m, m);
        win_size_ = ImVec2(
            std::max(360.0f, io.DisplaySize.x - 2.0f * m),
            std::max(280.0f, io.DisplaySize.y - 2.0f * m));
        dragging_window_ = false;
        resizing_window_ = false;
    } else {
        if (!win_initialized_) {
            const ImVec2 disp = io.DisplaySize;
            win_size_ = ImVec2(palette_.default_win_w * s, palette_.default_win_h * s);
            if (disp.x > win_size_.x + 40.0f && disp.y > win_size_.y + 40.0f) {
                win_pos_ = ImVec2((disp.x - win_size_.x) * 0.5f, (disp.y - win_size_.y) * 0.5f);
            } else {
                win_pos_ = ImVec2(48.0f, 48.0f);
            }
            win_initialized_ = true;
        }

        // Handle active header drag or bottom-right // corner resize
        if (dragging_window_) {
            if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                win_pos_.x = drag_start_origin_.x + (io.MousePos.x - drag_start_mouse_.x);
                win_pos_.y = drag_start_origin_.y + (io.MousePos.y - drag_start_mouse_.y);
                if (io.DisplaySize.x > 100.0f) {
                    win_pos_.x = std::clamp(win_pos_.x, -win_size_.x * 0.7f, io.DisplaySize.x - 80.0f);
                    win_pos_.y = std::clamp(win_pos_.y, 0.0f, io.DisplaySize.y - 60.0f);
                }
            } else {
                dragging_window_ = false;
            }
        }
        if (resizing_window_) {
            if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                win_size_.x = std::max(720.0f * s, drag_start_origin_.x + (io.MousePos.x - drag_start_mouse_.x));
                win_size_.y = std::max(440.0f * s, drag_start_origin_.y + (io.MousePos.y - drag_start_mouse_.y));
            } else {
                resizing_window_ = false;
            }
        }
    }

    ImGui::SetNextWindowPos(win_pos_, ImGuiCond_Always);
    ImGui::SetNextWindowSize(win_size_, ImGuiCond_Always);

    const ImGuiWindowFlags win_flags =
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse |
        ImGuiWindowFlags_NoBackground;

    if (!ImGui::Begin("##SPF_ModHub_Frameless", nullptr, win_flags)) {
        ImGui::End();
        return;
    }

    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();
    const ImVec2 wmax(wp.x + ws.x, wp.y + ws.y);
    ImDrawList* bg_dl = ImGui::GetWindowDrawList();

    const float rad = palette_.window_radius * s;
    const float hdr_h = palette_.header_height * s;
    const float nav_h = 38.0f * s;
    const bool show_footer = config.show_footer_bar;
    const float ftr_h = show_footer ? (palette_.footer_height * s) : 0.0f;
    const bool show_sidebar = (nav_tab_ != SpfNavTab::HotkeysOverview && nav_tab_ != SpfNavTab::Settings);
    const float rail_w = show_sidebar ? (palette_.rail_width * s) : 0.0f;
    const float nav_y0 = wp.y + hdr_h + 1.5f * s;
    const float body_y0 = nav_y0 + nav_h + 1.0f;
    const float body_y1 = show_footer ? (wmax.y - ftr_h - 1.0f * s) : (wmax.y - 1.5f);
    const float body_h = std::max(60.0f, body_y1 - body_y0);

    // 1) Outer soft frosted-glass shadow + WindowShell + layered regions (Header / TopNav / Sidebar / Content / Footer)
    // Draw outer shadow strictly as rounded border strokes outside WindowShell (instead of 3 full-window filled rects)
    // so CPU WARP skips ~2.5M wasted interior pixel blends per frame while keeping identical soft edge depth!
    for (int sh = 3; sh >= 1; --sh) {
        const float ring_w = 4.5f * s;
        const float exp = (static_cast<float>(sh) - 0.5f) * ring_w;
        bg_dl->AddRect(
            ImVec2(wp.x - exp, wp.y - exp + 2.0f * s),
            ImVec2(wmax.x + exp, wmax.y + exp + 4.0f * s),
            IM_COL32(0, 0, 0, 18 * (4 - sh)),
            rad + exp * 0.6f,
            0,
            ring_w + 1.0f);
    }

    // WindowShell base acrylic fill
    bg_dl->AddRectFilled(wp, wmax, ToCol32(palette_.window_shell_bg), rad);
    // Subtle vertical glass sheen gradient across shell
    bg_dl->AddRectFilledMultiColor(
        ImVec2(wp.x + 1.5f, wp.y + 1.5f),
        ImVec2(wmax.x - 1.5f, wp.y + hdr_h + 80.0f * s),
        IM_COL32(255, 255, 255, palette_.light_mode ? 24 : 11),
        IM_COL32(255, 255, 255, palette_.light_mode ? 24 : 11),
        IM_COL32(255, 255, 255, 0),
        IM_COL32(255, 255, 255, 0));

    // HeaderCard fill (top rounded corners only)
    bg_dl->AddRectFilled(
        ImVec2(wp.x + 1.5f, wp.y + 1.5f),
        ImVec2(wmax.x - 1.5f, wp.y + hdr_h),
        ToCol32(palette_.header_bg),
        rad - 1.5f,
        ImDrawFlags_RoundCornersTop);

    // HeaderGlowLine (brightens to 0.52 alpha while dragging, matching WBP_ModHub::BeginWindowDrag!)
    const ImVec4 glow_col = dragging_window_ ? UeColor(1.0f, 1.0f, 1.0f, 0.52f) : palette_.header_glow_line;
    bg_dl->AddRectFilled(
        ImVec2(wp.x + 1.5f, wp.y + hdr_h),
        ImVec2(wmax.x - 1.5f, nav_y0),
        ToCol32(glow_col));

    // Top Navigation Strip fill + bottom hairline
    bg_dl->AddRectFilled(
        ImVec2(wp.x + 1.5f, nav_y0),
        ImVec2(wmax.x - 1.5f, nav_y0 + nav_h),
        ToCol32(palette_.sidebar_bg));
    bg_dl->AddRectFilled(
        ImVec2(wp.x + 1.5f, nav_y0 + nav_h),
        ImVec2(wmax.x - 1.5f, body_y0),
        ToCol32(palette_.divider_line));

    // SidebarBg + 1px VertDiv + ContentBg
    if (show_sidebar) {
        bg_dl->AddRectFilled(
            ImVec2(wp.x + 1.5f, body_y0),
            ImVec2(wp.x + rail_w, body_y1),
            ToCol32(palette_.sidebar_bg));
        bg_dl->AddRectFilled(
            ImVec2(wp.x + rail_w, body_y0),
            ImVec2(wp.x + rail_w + 1.0f, body_y1),
            ToCol32(palette_.divider_line));
        bg_dl->AddRectFilled(
            ImVec2(wp.x + rail_w + 1.0f, body_y0),
            ImVec2(wmax.x - 1.5f, body_y1),
            ToCol32(palette_.content_bg));
    } else {
        bg_dl->AddRectFilled(
            ImVec2(wp.x + 1.5f, body_y0),
            ImVec2(wmax.x - 1.5f, body_y1),
            ToCol32(palette_.content_bg));
    }

    // FooterDiv + FooterBg (bottom rounded corners only when visible)
    if (show_footer) {
        const ImVec4 fdiv_col = resizing_window_ ? UeColor(1.0f, 1.0f, 1.0f, 0.52f) : palette_.divider_line;
        bg_dl->AddRectFilled(
            ImVec2(wp.x + 1.5f, body_y1),
            ImVec2(wmax.x - 1.5f, body_y1 + 1.0f),
            ToCol32(fdiv_col));
        bg_dl->AddRectFilled(
            ImVec2(wp.x + 1.5f, body_y1 + 1.0f),
            ImVec2(wmax.x - 1.5f, wmax.y - 1.5f),
            ToCol32(palette_.footer_bg),
            rad - 1.5f,
            ImDrawFlags_RoundCornersBottom);
    }

    // Ensure valid default selection for each top-level tab (validate ModKind too!)
    {
        const ModProgram* cur_char = selected_mod_id_.empty() ? nullptr : store.FindProgram(selected_mod_id_);
        if (!cur_char || cur_char->kind != ModKind::CharacterMod) {
            selected_mod_id_.clear();
            selected_live_mesh_comp_ = 0;
            for (const auto& p : store.Programs()) {
                if (p.kind == ModKind::CharacterMod) { selected_mod_id_ = p.mod_id; break; }
            }
        }
    }
    {
        const ModProgram* cur_logic = selected_physics_mod_id_.empty() ? nullptr : store.FindProgram(selected_physics_mod_id_);
        if (!cur_logic || cur_logic->kind != ModKind::LogicMod) {
            selected_physics_mod_id_.clear();
            for (const auto& p : store.Programs()) {
                if (p.kind == ModKind::LogicMod) {
                    selected_physics_mod_id_ = p.mod_id;
                    break;
                }
            }
        }
    }
    // Strictly mods-only scope: never enter unmanaged live-mesh mode.
    char_select_live_mesh_mode_ = false;

    // 2) Header Bar
    ImGui::SetCursorScreenPos(ImVec2(wp.x + 1.5f, wp.y + 1.5f));
    RenderHeaderBar(store, config, s, out_events);

    // 2.5) Consolidated 4-Tab Top Navigation Strip (角色 | 全局规则 | 快捷键 | 设置)
    ImGui::SetCursorScreenPos(ImVec2(wp.x + 1.5f, nav_y0));
    RenderTopNavStrip(store, physics_diags, mat_inspector, s, out_events);

    // 3) Left Sidebar (only when tab uses sidebar)
    if (show_sidebar) {
        ImGui::SetCursorScreenPos(ImVec2(wp.x + 1.5f, body_y0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * s, 12.0f * s));
        ImGui::BeginChild("##SPF_Sidebar", ImVec2(rail_w - 1.5f, body_h), ImGuiChildFlags_AlwaysUseWindowPadding);
        RenderSidebar(store, resources, entity_counts, physics_diags, mat_inspector, game_profile, s, out_events);
        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    // 4) Right Main Content Area (WBP_ModTabContent padding 20,16,20,16)
    const float content_x = show_sidebar ? (wp.x + rail_w + 1.0f) : (wp.x + 1.5f);
    const float content_w = show_sidebar ? (ws.x - rail_w - 2.5f) : (ws.x - 3.0f);
    ImGui::SetCursorScreenPos(ImVec2(content_x, body_y0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f * s, 16.0f * s));
    ImGui::BeginChild("##SPF_Content", ImVec2(content_w, body_h), ImGuiChildFlags_AlwaysUseWindowPadding);

    if (nav_tab_ == SpfNavTab::HotkeysOverview) {
        RenderHotkeysOverview(store, input_router, resources, s, out_events);
    } else if (nav_tab_ == SpfNavTab::Settings) {
        RenderSettingsTab(store, config, resources, resources, s, out_events, perf_snapshot, third_party_paks);
    } else if (nav_tab_ == SpfNavTab::GlobalPhysics) {
        const ModProgram* prog = store.FindProgram(selected_physics_mod_id_);
        const ModRuntimeState* st = store.FindState(selected_physics_mod_id_);
        if (!prog || !st) {
            RenderSectionHeader(L("全局规则", "Global Rules"), "fx", resources, s);
            ImGui::TextColored(palette_.text_muted, "%s",
                L("暂无全局规则 Mod。可将独立逻辑/物理/材质 mod.ini 放入 _SPF\\logic\\ 目录后按 F10 重载。",
                  "No global logic mods loaded. Place standalone logic/physics/material mod.ini files under _SPF\\logic\\ and press F10 to reload."));
        } else {
            EntityCountSummary empty_cnt;
            RenderModSubHeader(*prog, *st, resources, empty_cnt, config.show_entity_badges, s, out_events);
            SectionAppearanceState app_state;
            store.EvaluateAppearance(prog->mod_id, env_ctx, app_state);
            RenderPhysicsAndControls(*prog, *st, app_state, resources, env_ctx, s, out_events);
            if (physics_diags && !prog->physics_profiles.empty()) {
                ImGui::Dummy(ImVec2(0.0f, 8.0f * s));
                RenderPhysicsDiagnosticsCard(*physics_diags, game_profile, resources, s);
            }
        }
    } else if (char_select_live_mesh_mode_) {
        if (mat_inspector) {
            RenderLiveMaterialEditorView(*mat_inspector, game_profile, resources, s, out_events);
        } else {
            RenderSectionHeader(L("材质槽与透明度", "Material Slots & Opacity"), "fx", resources, s);
            ImGui::TextColored(palette_.text_muted, "%s",
                L("正在读取在场角色网格，可点击左侧「刷新」按钮。",
                  "Reading active scene meshes. Click 'Refresh' on the left sidebar."));
        }
    } else {
        const ModProgram* prog = store.FindProgram(selected_mod_id_);
        const ModRuntimeState* st = store.FindState(selected_mod_id_);
        if (!prog || !st || prog->kind != ModKind::CharacterMod) {
            ImGui::TextColored(palette_.text_muted, "%s",
                L("未加载角色 Mod。请将含 mod.ini 的角色 Mod 放入 AuroraMods 目录后按 F10 重载。",
                  "No character mods loaded. Place character mods with mod.ini under AuroraMods (or import third-party Paks in Settings) and press F10."));
        } else {
            const auto cit = entity_counts.find(prog->mod_id);
            const EntityCountSummary counts = (cit != entity_counts.end()) ? cit->second : EntityCountSummary{};
            RenderModSubHeader(*prog, *st, resources, counts, config.show_entity_badges, s, out_events);

            std::unordered_set<int> covered;
            for (const auto& g : prog->toggle_groups) covered.insert(g.param_index);
            for (const auto& m : prog->morph_bindings) covered.insert(m.param_index);
            bool has_public_params = false;
            for (size_t pi = 0; pi < prog->parameters.size(); ++pi) {
                if (prog->parameters[pi].is_public && covered.count(static_cast<int>(pi)) == 0) {
                    has_public_params = true;
                    break;
                }
            }
            bool has_public_actions = false;
            for (const auto& a : prog->actions) {
                if (a.is_public) { has_public_actions = true; break; }
            }

            bool has_overlay_widget = false;
            for (const auto& w : prog->ui_widgets) {
                if (w.mode == UiMountMode::Overlay) { has_overlay_widget = true; break; }
            }
            const bool has_appearance = !prog->toggle_groups.empty() || !prog->attachments.empty() || has_overlay_widget;
            const bool has_material_slots = true; // Integrated live slot visibility, opacity & preset studio!
            const bool has_params = !prog->morph_bindings.empty() || has_public_params || has_public_actions ||
                                    !prog->physics_layers.empty() || !prog->physics_profiles.empty() ||
                                    !prog->interacts.empty() || !prog->material_overrides.empty();
            const bool has_anims = !prog->animations.empty();
            const bool has_hotkeys = !prog->key_bindings.empty();

            auto tab_avail = [&](SpfModInnerTab t) {
                if (t == SpfModInnerTab::Appearance) return has_appearance;
                if (t == SpfModInnerTab::MaterialSlots) return has_material_slots;
                if (t == SpfModInnerTab::Parameters) return has_params;
                if (t == SpfModInnerTab::Animations) return has_anims;
                return has_hotkeys;
            };
            if (!tab_avail(inner_tab_)) {
                if (has_appearance) inner_tab_ = SpfModInnerTab::Appearance;
                else if (has_material_slots) inner_tab_ = SpfModInnerTab::MaterialSlots;
                else if (has_params) inner_tab_ = SpfModInnerTab::Parameters;
                else if (has_anims) inner_tab_ = SpfModInnerTab::Animations;
                else if (has_hotkeys) inner_tab_ = SpfModInnerTab::Hotkeys;
            }

            RenderModInnerTabBar(*prog, has_appearance, has_material_slots, has_params, has_anims, has_hotkeys, s, out_events);

            if (inner_tab_ == SpfModInnerTab::Appearance) {
                if (!prog->toggle_groups.empty()) {
                    RenderToggleGroups(*prog, *st, store, resources, s, out_events);
                }
                if (!prog->attachments.empty()) {
                    SectionAppearanceState app_state;
                    store.EvaluateAppearance(prog->mod_id, env_ctx, app_state);
                    RenderPhysicsAndControls(*prog, *st, app_state, resources, env_ctx, s, out_events);
                } else if (prog->toggle_groups.empty() && has_overlay_widget) {
                    ImGui::TextColored(palette_.text_secondary, "%s",
                        L("此 Mod 提供自定义 UE 蓝图浮窗，可点击上方「打开自定义浮窗」直接唤起。",
                          "This mod provides a custom UE Blueprint overlay. Click 'Open Custom UI' above to launch it."));
                }
            } else if (inner_tab_ == SpfModInnerTab::MaterialSlots) {
                if (mat_inspector) {
                    // Find live mesh(es) matching this CharacterMod so user can jump straight to its slots!
                    std::vector<const LiveMeshListEntry*> mod_meshes;
                    std::unordered_set<std::string> seen_assets;
                    for (const auto& m : mat_inspector->meshes) {
                        const bool hit = EqualsIgnoreCase(m.matched_mod_id, prog->mod_id) ||
                                         prog->MatchesExactMeshPath(NormalizeUePath(m.asset_path));
                        if (!hit) continue;
                        const std::string ak = ToLowerAscii(NormalizeUePath(m.asset_path));
                        if (seen_assets.insert(ak).second) mod_meshes.push_back(&m);
                    }
                    if (!mod_meshes.empty()) {
                        bool inspecting_match = false;
                        for (const auto* mm : mod_meshes) {
                            if (EqualsIgnoreCase(mat_inspector->inspected_asset_path, mm->asset_path)) {
                                inspecting_match = true;
                                break;
                            }
                        }
                        if (!inspecting_match && selected_live_mesh_comp_ != mod_meshes.front()->component) {
                            selected_live_mesh_comp_ = mod_meshes.front()->component;
                            UiPanelEvent ev;
                            ev.kind = UiPanelEvent::Kind::RefreshMaterialInspector;
                            ev.mod_id = prog->mod_id;
                            ev.sub_index = 1;
                            ev.comp_handle = mod_meshes.front()->component;
                            out_events.push_back(std::move(ev));
                        }
                        if (mod_meshes.size() > 1) {
                            for (size_t mi = 0; mi < mod_meshes.size(); ++mi) {
                                if (mi > 0) ImGui::SameLine(0.0f, 6.0f * s);
                                const bool sel_m = EqualsIgnoreCase(mat_inspector->inspected_asset_path, mod_meshes[mi]->asset_path);
                                const float mw = std::max(88.0f * s, ImGui::CalcTextSize(mod_meshes[mi]->short_name.c_str()).x + 18.0f * s);
                                ImGui::PushID(10500 + static_cast<int>(mi));
                                if (DrawGlassButton(
                                        "##ModMeshPick", mod_meshes[mi]->short_name.c_str(), ImVec2(mw, 24.0f * s), 6.0f * s,
                                        ToCol32(sel_m ? palette_.tab_selected_bg : palette_.pill_dark_bg),
                                        ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                                        ToCol32(sel_m ? palette_.tab_selected_border : palette_.pill_outline),
                                        ToCol32(sel_m ? palette_.text_primary : palette_.text_secondary))) {
                                    selected_live_mesh_comp_ = mod_meshes[mi]->component;
                                    UiPanelEvent ev;
                                    ev.kind = UiPanelEvent::Kind::RefreshMaterialInspector;
                                    ev.mod_id = prog->mod_id;
                                    ev.sub_index = 1;
                                    ev.comp_handle = mod_meshes[mi]->component;
                                    out_events.push_back(std::move(ev));
                                }
                                ImGui::PopID();
                            }
                            ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
                        }
                        RenderLiveMaterialEditorView(*mat_inspector, game_profile, resources, s, out_events);
                    } else {
                        RenderSectionHeader(L("材质槽与透明度", "Material Slots & Opacity"), "fx", resources, s);
                        ImGui::TextWrapped(
                            L("当前场景未检测到「%s」的在场网格。切换到该角色出场后，点击下方按钮读取实时材质槽。",
                              "No active mesh found for '%s' in the current scene. Switch to this character and click Refresh below."),
                            ResolveModLabel(prog->display_name, &prog->display_name_i18n).c_str());
                        ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
                        if (DrawGlassButton(
                                "##RefreshModSlotsEmpty",
                                L("刷新当前 Mod 材质槽", "Refresh Material Slots"),
                                ImVec2(168.0f * s, 26.0f * s), 6.0f * s,
                                ToCol32(palette_.state1_bg), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                                ToCol32(palette_.state1_border), ToCol32(palette_.text_primary))) {
                            UiPanelEvent ev;
                            ev.kind = UiPanelEvent::Kind::RefreshMaterialInspector;
                            ev.mod_id = prog->mod_id;
                            ev.sub_index = 1;
                            ev.comp_handle = 0;
                            out_events.push_back(std::move(ev));
                        }
                    }
                } else {
                    ImGui::TextColored(palette_.text_muted, "%s",
                        L("请点击左侧「刷新」以读取该角色的实时材质槽。",
                          "Click 'Refresh' on the left sidebar to inspect live material slots."));
                }
            } else if (inner_tab_ == SpfModInnerTab::Parameters) {
                if (!prog->morph_bindings.empty()) {
                    RenderMorphSliders(*prog, *st, resources, s, out_events);
                }
                SectionAppearanceState app_state;
                store.EvaluateAppearance(prog->mod_id, env_ctx, app_state);
                RenderPhysicsAndControls(*prog, *st, app_state, resources, env_ctx, s, out_events);
            } else if (inner_tab_ == SpfModInnerTab::Animations) {
                if (!prog->animations.empty()) {
                    RenderAnimations(*prog, store, resources, s, out_events);
                }
            } else if (inner_tab_ == SpfModInnerTab::Hotkeys) {
                RenderModHotkeysTab(*prog, store, resources, s);
            }
        }
    }

    ImGui::EndChild();
    ImGui::PopStyleVar();

    // 5) Footer Bar (or minimal bottom-right resize handle when Footer Bar is hidden)
    if (show_footer) {
        ImGui::SetCursorScreenPos(ImVec2(wp.x + 1.5f, body_y1 + 1.0f));
        RenderFooterBar(store, s);
    } else {
        const float grip_sz = 20.0f * s;
        const ImVec2 gpos(wmax.x - grip_sz - 3.0f * s, wmax.y - grip_sz - 3.0f * s);
        ImGui::SetCursorScreenPos(gpos);
        ImGui::InvisibleButton("##CornerResizeGrip", ImVec2(grip_sz, grip_sz));
        const bool ghov = ImGui::IsItemHovered();
        if (ghov || resizing_window_) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNWSE);
            const ImVec2 gts = ImGui::CalcTextSize("//");
            bg_dl->AddText(
                ImVec2(gpos.x + (grip_sz - gts.x) * 0.5f, gpos.y + (grip_sz - gts.y) * 0.5f),
                ToCol32(palette_.text_secondary), "//");
        }
        if (ImGui::IsItemActivated()) {
            if (standalone_window_mode_) {
                native_resize_requested_ = true;
            } else {
                resizing_window_ = true;
                drag_start_mouse_ = ImGui::GetIO().MousePos;
                drag_start_origin_ = win_size_;
            }
        }
    }

    // 6) Crisp 1.5px WindowBorder drawn last on top of all regions
    bg_dl->AddRect(wp, wmax, ToCol32(palette_.window_border_outline), rad, 0, 1.5f * s);

    RenderRebindPopup(out_events);
    ImGui::End();
}

void SpfModHubPanel::RenderHeaderBar(
    const SpfStateStore& store,
    GlobalConfig& config,
    float s,
    std::vector<UiPanelEvent>& out_events) {
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetWindowSize().x - 3.0f;
    const float h = palette_.header_height * s - 1.5f;
    ImDrawList* dl = ImGui::GetWindowDrawList();

    const float pad_x = 12.0f * s;
    const float cy = p0.y + h * 0.5f;

    // Right controls dimensions (exact WBP_ModHub HeaderRow)
    const float close_w = 34.0f * s;
    const float btn_h = 34.0f * s;
    const float gap = 8.0f * s;

    std::string hint_str = (config.toggle_panel_key.IsBound() ? config.toggle_panel_key.display_name : "Ins") + " / ESC";
    const float hint_w = ImGui::CalcTextSize(hint_str.c_str()).x + 22.0f * s;

    const float z_btn_w = 30.0f * s;
    const float z_mid_w = 52.0f * s;
    const float z_btn_h = 28.0f * s;
    const float zoom_w = z_btn_w * 2.0f + z_mid_w + 12.0f * s;
    const float zoom_h = z_btn_h + 6.0f * s;

    const float theme_w = 58.0f * s;

    float rx = p0.x + w - pad_x;

    // [X] Close button (34x34, soft crimson outline)
    rx -= close_w;
    ImGui::SetCursorScreenPos(ImVec2(rx, cy - btn_h * 0.5f));
    if (DrawGlassButton(
            "##HdrClose", "X", ImVec2(close_w, btn_h), 8.0f * s,
            ToCol32(palette_.pill_dark_bg),
            ToCol32(palette_.close_hover_bg),
            ToCol32(UeColor(0.65f, 0.10f, 0.14f, 0.90f)),
            ToCol32(palette_.close_outline),
            ToCol32(UeColor(1.0f, 0.92f, 0.94f, 1.0f)), 1.0f)) {
        open_ = false;
    }

    // [F8 / ESC] HintPill
    rx -= (gap + hint_w);
    const ImVec2 hp_min(rx, cy - 14.0f * s);
    const ImVec2 hp_max(rx + hint_w, cy + 14.0f * s);
    DrawHotkeyPillAt(dl, hp_min, hp_max, hint_str, 7.0f * s, palette_);

    if (config.show_header_quick_controls) {
        // [- | 100% | +] ZoomGroupBorder
        rx -= (gap + zoom_w);
        const ImVec2 zg_min(rx, cy - zoom_h * 0.5f);
        const ImVec2 zg_max(rx + zoom_w, cy + zoom_h * 0.5f);
        dl->AddRectFilled(zg_min, zg_max, ToCol32(palette_.pill_dark_bg), 8.0f * s);
        dl->AddRect(zg_min, zg_max, ToCol32(palette_.pill_outline), 8.0f * s, 0, 1.0f);

        float zx = zg_min.x + 3.0f * s;
        const float zy = cy - z_btn_h * 0.5f;
        ImGui::SetCursorScreenPos(ImVec2(zx, zy));
        if (DrawGlassButton(
                "##HdrZoomDown", "-", ImVec2(z_btn_w, z_btn_h), 6.0f * s,
                IM_COL32(0, 0, 0, 0), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                0, ToCol32(palette_.text_primary), 0.0f)) {
            config.ui_scale = std::max(0.75f, config.ui_scale - 0.10f);
            theme_dirty_ = true;
            out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
        }
        zx += z_btn_w + 3.0f * s;
        char pct_buf[16];
        std::snprintf(pct_buf, sizeof(pct_buf), "%d%%", static_cast<int>(std::round(config.ui_scale * 100.0f)));
        ImGui::SetCursorScreenPos(ImVec2(zx, zy));
        if (DrawGlassButton(
                "##HdrZoomReset", pct_buf, ImVec2(z_mid_w, z_btn_h), 6.0f * s,
                IM_COL32(0, 0, 0, 0), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                0, ToCol32(palette_.text_primary), 0.0f)) {
            config.ui_scale = 1.0f;
            theme_dirty_ = true;
            out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
        }
        zx += z_mid_w + 3.0f * s;
        ImGui::SetCursorScreenPos(ImVec2(zx, zy));
        if (DrawGlassButton(
                "##HdrZoomUp", "+", ImVec2(z_btn_w, z_btn_h), 6.0f * s,
                IM_COL32(0, 0, 0, 0), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                0, ToCol32(palette_.text_primary), 0.0f)) {
            config.ui_scale = std::min(1.50f, config.ui_scale + 0.10f);
            theme_dirty_ = true;
            out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
        }

        // [深色 / 浅色] ThemeToggleBtn
        const char* hdr_theme_lbl = light_theme_ ? L("浅色", "Light") : L("深色", "Dark");
        const float dyn_theme_w = std::max(theme_w, ImGui::CalcTextSize(hdr_theme_lbl).x + 18.0f * s);
        rx -= (gap + dyn_theme_w);
        ImGui::SetCursorScreenPos(ImVec2(rx, cy - btn_h * 0.5f));
        if (DrawGlassButton(
                "##HdrThemeToggle", hdr_theme_lbl, ImVec2(dyn_theme_w, btn_h), 7.0f * s,
                ToCol32(palette_.pill_dark_bg), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(UeColor(1.0f, 1.0f, 1.0f, 0.18f)), ToCol32(palette_.text_primary), 1.0f)) {
            light_theme_ = !light_theme_;
            theme_dirty_ = true;
            out_events.push_back({UiPanelEvent::Kind::SavePanelMemory, {}, -1, 0, 0.0, {}, {}});
        }

        // [简中 / 繁中 / EN / 日本語 / 한국어 / RU] Language Cycle Button
        const std::string lang_tag = GetLanguageShortTag(lang_code_, ext_i18n_.get());
        const float lang_w = std::max(50.0f * s, ImGui::CalcTextSize(lang_tag.c_str()).x + 16.0f * s);
        rx -= (gap + lang_w);
        ImGui::SetCursorScreenPos(ImVec2(rx, cy - btn_h * 0.5f));
        if (DrawGlassButton(
                "##HdrLangToggle", lang_tag.c_str(), ImVec2(lang_w, btn_h), 7.0f * s,
                ToCol32(palette_.pill_dark_bg), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(UeColor(1.0f, 1.0f, 1.0f, 0.18f)), ToCol32(palette_.text_primary), 1.0f)) {
            const auto langs = ListAvailableLanguages(ext_i18n_.get());
            if (!langs.empty()) {
                size_t cur_i = 0;
                for (size_t i = 0; i < langs.size(); ++i) {
                    if (langs[i].code == lang_code_) { cur_i = i; break; }
                }
                const auto& next_l = langs[(cur_i + 1) % langs.size()];
                config.language = next_l.code;
                lang_code_ = next_l.code;
                english_ = (lang_code_ != "zh" && lang_code_ != "zh-tw");
                mod_text_cache_.clear();
                cached_tr_lang_ = lang_code_;
                out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
            }
        }
        if (ImGui::IsItemHovered()) {
            ShowWrappedTooltip(L("切换界面语言 (中文 / English，更多选项见设置)", "Switch UI language (中文 / English; see Settings for Auto)"), s);
        }
    }

    // Left drag area: :::  MOD HUB  SPF 面板  (also shows paused badge if F11 active)
    const float drag_w = std::max(120.0f * s, rx - gap - (p0.x + pad_x));
    const ImVec2 drag_pos(p0.x + pad_x, p0.y + 4.0f * s);
    const ImVec2 drag_sz(drag_w, h - 8.0f * s);
    ImGui::SetCursorScreenPos(drag_pos);
    ImGui::InvisibleButton("##HdrDragArea", drag_sz);
    if (ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    }
    if (ImGui::IsItemActivated()) {
        if (standalone_window_mode_) {
            native_drag_requested_ = true;
        } else {
            dragging_window_ = true;
            drag_start_mouse_ = ImGui::GetIO().MousePos;
            drag_start_origin_ = win_pos_;
        }
    }

    float tx = drag_pos.x + 2.0f * s;
    const char* grip = ":::";
    const ImVec2 grip_sz = ImGui::CalcTextSize(grip);
    dl->AddText(ImVec2(tx, cy - grip_sz.y * 0.5f), ToCol32(palette_.text_muted), grip);
    tx += grip_sz.x + 10.0f * s;

    const char* title = "MOD HUB";
    const ImVec2 title_sz = ImGui::CalcTextSize(title);
    // Slight bold double-draw for crisp 16px title weight
    dl->AddText(ImVec2(tx, cy - title_sz.y * 0.5f), ToCol32(palette_.text_primary), title);
    dl->AddText(ImVec2(tx + 0.6f, cy - title_sz.y * 0.5f), ToCol32(palette_.text_primary), title);
    tx += title_sz.x + 10.0f * s;

    const char* sub = store.IsGlobalPaused() ? L("已暂停 (F11)", "Paused (F11)") : L("SPF 面板", "SPF Panel");
    const ImVec2 sub_sz = ImGui::CalcTextSize(sub);
    dl->AddText(
        ImVec2(tx, cy - sub_sz.y * 0.5f + 1.0f * s),
        ToCol32(store.IsGlobalPaused() ? palette_.warn_amber : palette_.text_muted),
        sub);
    (void)out_events;
}

void SpfModHubPanel::RenderTopNavStrip(
    const SpfStateStore& store,
    const std::vector<PhysicsComponentDiagnostic>* physics_diags,
    const LiveMaterialInspectorSnapshot* /*mat_inspector*/,
    float s,
    std::vector<UiPanelEvent>& out_events) {
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetWindowSize().x - 3.0f;
    const float h = 38.0f * s;
    const float cy = p0.y + h * 0.5f;
    const float bh = 26.0f * s;
    const float gap = 6.0f * s;

    int active_phys_chars = 0;
    if (physics_diags) {
        for (const auto& d : *physics_diags) {
            if (d.overridden_node_count > 0) ++active_phys_chars;
        }
    }
    int char_mod_cnt = 0;
    int logic_mod_cnt = 0;
    for (const auto& p : store.Programs()) {
        if (p.kind == ModKind::CharacterMod) ++char_mod_cnt;
        else if (p.kind == ModKind::LogicMod) ++logic_mod_cnt;
    }

    char chars_lbl[64];
    if (char_mod_cnt > 0) {
        std::snprintf(chars_lbl, sizeof(chars_lbl), "%s (%d)", L("角色", "Characters"), char_mod_cnt);
    } else {
        std::snprintf(chars_lbl, sizeof(chars_lbl), "%s", L("角色", "Characters"));
    }
    char logic_lbl[64];
    if (active_phys_chars > 0) {
        std::snprintf(logic_lbl, sizeof(logic_lbl), "%s (%d)", L("全局规则", "Global Rules"), active_phys_chars);
    } else if (logic_mod_cnt > 0) {
        std::snprintf(logic_lbl, sizeof(logic_lbl), "%s (%d)", L("全局规则", "Global Rules"), logic_mod_cnt);
    } else {
        std::snprintf(logic_lbl, sizeof(logic_lbl), "%s", L("全局规则", "Global Rules"));
    }

    struct TopTabDef {
        const char* id;
        const char* label;
        SpfNavTab tab;
        bool active;
    };
    const TopTabDef tabs[] = {
        {"##TopNavChars",   chars_lbl,                   SpfNavTab::CharacterMods,   nav_tab_ == SpfNavTab::CharacterMods},
        {"##TopNavPhysics", logic_lbl,                   SpfNavTab::GlobalPhysics,   nav_tab_ == SpfNavTab::GlobalPhysics},
        {"##TopNavKeys",    L("快捷键", "Hotkeys"),      SpfNavTab::HotkeysOverview, nav_tab_ == SpfNavTab::HotkeysOverview},
        {"##TopNavSet",     L("设置", "Settings"),       SpfNavTab::Settings,        nav_tab_ == SpfNavTab::Settings},
    };

    float lx = p0.x + 12.0f * s;
    for (const auto& t : tabs) {
        const ImVec2 ts = ImGui::CalcTextSize(t.label);
        const float bw = std::max(76.0f * s, ts.x + 24.0f * s);
        ImGui::SetCursorScreenPos(ImVec2(lx, cy - bh * 0.5f));
        if (DrawGlassButton(
                t.id, t.label, ImVec2(bw, bh), 7.0f * s,
                ToCol32(t.active ? palette_.tab_selected_bg : palette_.tab_idle_bg),
                ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(t.active ? palette_.tab_selected_border : palette_.pill_outline),
                ToCol32(t.active ? palette_.text_primary : palette_.text_secondary))) {
            const SpfNavTab prev = nav_tab_;
            nav_tab_ = t.tab;
            if (t.tab == SpfNavTab::CharacterMods && prev != SpfNavTab::CharacterMods &&
                inner_tab_ == SpfModInnerTab::MaterialSlots) {
                UiPanelEvent ev;
                ev.kind = UiPanelEvent::Kind::RefreshMaterialInspector;
                ev.mod_id = selected_mod_id_;
                ev.sub_index = 1;
                ev.comp_handle = selected_live_mesh_comp_;
                out_events.push_back(std::move(ev));
            }
        }
        lx += bw + gap;
    }

    // Right side quick action pills: 重载 F10 | 暂停/恢复 F11
    const bool paused = store.IsGlobalPaused();
    const char* pause_lbl = paused ? L("恢复 (F11)", "Resume (F11)") : L("暂停 (F11)", "Pause (F11)");
    const char* reload_lbl = L("重载 (F10)", "Reload (F10)");
    const float pause_w = std::max(78.0f * s, ImGui::CalcTextSize(pause_lbl).x + 20.0f * s);
    const float reload_w = std::max(78.0f * s, ImGui::CalcTextSize(reload_lbl).x + 20.0f * s);
    float rx = p0.x + w - 12.0f * s - pause_w;
    if (rx > lx + 8.0f * s) {
        ImGui::SetCursorScreenPos(ImVec2(rx, cy - bh * 0.5f));
        if (DrawGlassButton(
                "##TopPause", pause_lbl, ImVec2(pause_w, bh), 7.0f * s,
                ToCol32(paused ? palette_.state2_bg : palette_.pill_dark_bg),
                ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(paused ? palette_.state2_border : palette_.pill_outline),
                ToCol32(paused ? palette_.state2_accent : palette_.text_secondary))) {
            out_events.push_back({UiPanelEvent::Kind::ToggleGlobalPause, {}, -1, 0, 0.0, {}, {}});
        }
        rx -= (gap + reload_w);
        if (rx > lx + 8.0f * s) {
            ImGui::SetCursorScreenPos(ImVec2(rx, cy - bh * 0.5f));
            if (DrawGlassButton(
                    "##TopReload", reload_lbl, ImVec2(reload_w, bh), 7.0f * s,
                    ToCol32(palette_.pill_dark_bg), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                    ToCol32(palette_.pill_outline), ToCol32(palette_.text_secondary))) {
                out_events.push_back({UiPanelEvent::Kind::ReloadControls, {}, -1, 0, 0.0, {}, {}});
            }
        }
    }
}

void SpfModHubPanel::RenderFooterBar(const SpfStateStore& store, float s) {
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetWindowSize().x - 3.0f;
    const float h = palette_.footer_height * s - 1.5f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float cy = p0.y + h * 0.5f;

    // 7x7 emerald FootDot (or amber when paused)
    const float dot_r = 3.5f * s;
    const ImVec2 dot_c(p0.x + 14.0f * s + dot_r, cy);
    dl->AddCircleFilled(
        dot_c, dot_r,
        ToCol32(store.IsGlobalPaused() ? palette_.warn_amber : palette_.scene_dot_green));

    const char* foot_txt = store.IsGlobalPaused()
        ? L("SPF 已暂停 (按 F11 恢复)  ·  拖动顶栏移动  ·  右下角调尺寸",
            "SPF Paused (F11 to resume)  ·  Drag header to move  ·  Drag // to resize")
        : L("拖动顶栏移动  ·  +/- 缩放  ·  右下角调尺寸",
            "Drag header to move  ·  +/- Zoom  ·  Drag // to resize");
    const ImVec2 fts = ImGui::CalcTextSize(foot_txt);
    dl->AddText(ImVec2(dot_c.x + dot_r + 8.0f * s, cy - fts.y * 0.5f), ToCol32(palette_.text_muted), foot_txt);

    // Bottom-right 32x26 // ResizeHandleBtn
    const float rw = 32.0f * s;
    const float rh = 24.0f * s;
    const ImVec2 rpos(p0.x + w - 8.0f * s - rw, cy - rh * 0.5f);
    ImGui::SetCursorScreenPos(rpos);
    ImGui::InvisibleButton("##FooterResizeGrip", ImVec2(rw, rh));
    const bool rhov = ImGui::IsItemHovered();
    if (rhov || resizing_window_) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNWSE);
    }
    if (ImGui::IsItemActivated()) {
        if (standalone_window_mode_) {
            native_resize_requested_ = true;
        } else {
            resizing_window_ = true;
            drag_start_mouse_ = ImGui::GetIO().MousePos;
            drag_start_origin_ = win_size_;
        }
    }
    dl->AddRectFilled(
        rpos, ImVec2(rpos.x + rw, rpos.y + rh),
        ToCol32(rhov || resizing_window_ ? palette_.tab_selected_bg : palette_.pill_dark_bg),
        6.0f * s);
    dl->AddRect(
        rpos, ImVec2(rpos.x + rw, rpos.y + rh),
        ToCol32(rhov || resizing_window_ ? palette_.tab_selected_border : palette_.pill_outline),
        6.0f * s, 0, 1.0f);
    const ImVec2 gts = ImGui::CalcTextSize("//");
    dl->AddText(
        ImVec2(rpos.x + (rw - gts.x) * 0.5f, rpos.y + (rh - gts.y) * 0.5f),
        ToCol32(palette_.text_secondary), "//");
}

void SpfModHubPanel::RenderModTabButton(
    const ModProgram& prog,
    bool selected,
    bool in_scene,
    float s,
    int id_seed) {
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float btn_h = 48.0f * s;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + avail_w, p0.y + btn_h);

    ImGui::PushID(id_seed);
    const bool clicked = ImGui::InvisibleButton("##ModTabBtn", ImVec2(avail_w, btn_h));
    const bool hovered = ImGui::IsItemHovered();
    ImGui::PopID();

    if (clicked) {
        if (prog.kind == ModKind::LogicMod) {
            selected_physics_mod_id_ = prog.mod_id;
            nav_tab_ = SpfNavTab::GlobalPhysics;
        } else {
            selected_mod_id_ = prog.mod_id;
            char_select_live_mesh_mode_ = false;
            nav_tab_ = SpfNavTab::CharacterMods;
        }
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    // Outer 1px TabFrameBorder (radius 9) + inner fill (radius 8)
    const ImVec4 bg_col = selected ? palette_.tab_selected_bg : (hovered ? palette_.tab_hover_bg : palette_.tab_idle_bg);
    const ImVec4 bd_col = selected ? palette_.tab_selected_border : (hovered ? UeColor(1.0f, 1.0f, 1.0f, 0.20f) : palette_.tab_idle_border);
    const ImVec4 strip_col = selected ? palette_.tab_selected_strip : palette_.tab_idle_strip;

    dl->AddRectFilled(p0, p1, ToCol32(bg_col), 9.0f * s);
    dl->AddRect(p0, p1, ToCol32(bd_col), 9.0f * s, 0, 1.0f);

    // Left 3.5x26 ActiveStrip (exact WBP_ModTabButton::ActiveStripSize)
    const float sw = 3.5f * s;
    const float sh = 26.0f * s;
    const ImVec2 s0(p0.x + 8.0f * s, p0.y + (btn_h - sh) * 0.5f);
    dl->AddRectFilled(s0, ImVec2(s0.x + sw, s0.y + sh), ToCol32(strip_col), 2.0f * s);

    // Right 7x7 emerald SceneDot when active in scene
    float right_edge = p1.x - 10.0f * s;
    if (in_scene) {
        const float dr = 3.5f * s;
        dl->AddCircleFilled(ImVec2(right_edge - dr, p0.y + btn_h * 0.5f), dr, ToCol32(palette_.scene_dot_green));
        right_edge -= (dr * 2.0f + 8.0f * s);
    }

    // Centered-vertically TabLabel clipped cleanly before right edge
    bool was_auto_title = false;
    const std::string& disp_title = ResolveModLabel(prog.display_name, &prog.display_name_i18n, &was_auto_title);
    const float text_x = s0.x + sw + 10.0f * s;
    const ImVec2 ts = ImGui::CalcTextSize(disp_title.c_str());
    const ImVec2 clip_min(text_x, p0.y + 4.0f * s);
    const ImVec2 clip_max(std::max(text_x + 20.0f, right_edge), p1.y - 4.0f * s);
    dl->PushClipRect(clip_min, clip_max, true);
    dl->AddText(
        ImVec2(text_x, p0.y + (btn_h - ts.y) * 0.5f),
        ToCol32(selected ? palette_.text_primary : palette_.text_secondary),
        disp_title.c_str());
    dl->PopClipRect();
    if (hovered && was_auto_title) {
        char tip[256];
        std::snprintf(tip, sizeof(tip), L("原文: %s", "Original: %s"), prog.display_name.c_str());
        ShowWrappedTooltip(tip, s);
    }

    // 7px bottom spacing matching TabSpacingWrap
    ImGui::Dummy(ImVec2(0.0f, 1.0f * s));
}

void SpfModHubPanel::RenderSidebar(
    const SpfStateStore& store,
    SpfResourceManager& /*resources*/,
    const std::unordered_map<std::string, EntityCountSummary>& entity_counts,
    const std::vector<PhysicsComponentDiagnostic>* physics_diags,
    const LiveMaterialInspectorSnapshot* /*mat_inspector*/,
    const GameProfileConfig* /*game_profile*/,
    float s,
    std::vector<UiPanelEvent>& out_events) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float avail_w = ImGui::GetContentRegionAvail().x;
    int id_seed = 100;

    // ------------------------------------------------------------------------
    // Sidebar Mode B: Unified Global Rules Tab (Physics + Material + Dissolve + VFX INIs)
    // ------------------------------------------------------------------------
    if (nav_tab_ == SpfNavTab::GlobalPhysics) {
        ImGui::TextColored(palette_.text_muted, "%s", L("全局规则", "Global Rules"));
        const ImVec2 div_p = ImGui::GetCursorScreenPos();
        dl->AddRectFilled(
            ImVec2(div_p.x, div_p.y + 3.0f * s),
            ImVec2(div_p.x + avail_w, div_p.y + 4.0f * s),
            ToCol32(palette_.divider_line));
        ImGui::Dummy(ImVec2(0.0f, 8.0f * s));

        const float summary_h = store.HasPhysicsRules() ? 62.0f * s : 0.0f;
        const float scroll_h = std::max(72.0f * s, ImGui::GetContentRegionAvail().y - summary_h);
        ImGui::BeginChild("##SPF_PhysTabScroll", ImVec2(0.0f, scroll_h), false);
        int logic_cnt = 0;
        for (const auto& prog : store.Programs()) {
            if (prog.kind != ModKind::LogicMod) continue;
            ++logic_cnt;
            const bool sel = (selected_physics_mod_id_ == prog.mod_id);
            RenderModTabButton(prog, sel, !store.IsGlobalPaused(), s, id_seed++);
        }
        if (logic_cnt == 0) {
            ImGui::TextWrapped("%s", L("暂无全局规则 Mod。请将独立 mod.ini 放入 _SPF\\logic\\ 目录。",
                                       "No global logic mods found under _SPF\\logic\\."));
        }
        ImGui::EndChild();

        if (!store.HasPhysicsRules()) return;
        int live_chars = 0;
        int live_nodes = 0;
        if (physics_diags) {
            for (const auto& d : *physics_diags) {
                if (d.overridden_node_count > 0) {
                    ++live_chars;
                    live_nodes += d.overridden_node_count;
                }
            }
        }
        const ImVec2 sp0 = ImGui::GetCursorScreenPos();
        const ImVec2 sp1(sp0.x + avail_w, sp0.y + 48.0f * s);
        dl->AddRectFilled(sp0, sp1, ToCol32(palette_.row_card_bg), 8.0f * s);
        dl->AddRect(sp0, sp1, ToCol32(palette_.row_card_border), 8.0f * s, 0, 1.0f);
        char s1[64], s2[64];
        std::snprintf(s1, sizeof(s1), L("在场驱动角色: %d 个", "Active Characters: %d"), live_chars);
        std::snprintf(s2, sizeof(s2), L("原生物理节点: %d 个", "Native Physics Nodes: %d"), live_nodes);
        dl->AddText(ImVec2(sp0.x + 10.0f * s, sp0.y + 7.0f * s), ToCol32(palette_.text_primary), s1);
        dl->AddText(ImVec2(sp0.x + 10.0f * s, sp0.y + 26.0f * s), ToCol32(palette_.text_secondary), s2);
        return;
    }

    // ------------------------------------------------------------------------
    // Sidebar Mode A: Managed Character Mods Hub (strictly mods directory only!)
    // ------------------------------------------------------------------------
    const ImVec2 hdr_p0 = ImGui::GetCursorScreenPos();
    ImGui::TextColored(palette_.text_muted, "%s", L("角色 Mod", "Character Mods"));
    const char* rf_lbl = L("刷新", "Sync");
    const char* flt_lbl = only_live_chars_ ? L("仅在场*", "Live*") : L("仅在场", "Live");
    const float rfw = std::max(44.0f * s, ImGui::CalcTextSize(rf_lbl).x + 14.0f * s);
    const float flt_w = std::max(50.0f * s, ImGui::CalcTextSize(flt_lbl).x + 14.0f * s);
    const float flt_h = 20.0f * s;
    ImGui::SetCursorScreenPos(ImVec2(hdr_p0.x + avail_w - rfw, hdr_p0.y - 2.0f * s));
    if (DrawGlassButton(
            "##SideRefreshMeshes", rf_lbl, ImVec2(rfw, flt_h), 5.0f * s,
            ToCol32(palette_.state1_bg), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
            ToCol32(palette_.state1_border), ToCol32(palette_.text_primary))) {
        UiPanelEvent ev;
        ev.kind = UiPanelEvent::Kind::RefreshMaterialInspector;
        ev.mod_id = selected_mod_id_;
        ev.sub_index = 1;
        ev.comp_handle = 0; // Let host match active component for selected_mod_id_ instead of stale previous handle!
        out_events.push_back(std::move(ev));
    }
    ImGui::SetCursorScreenPos(ImVec2(hdr_p0.x + avail_w - rfw - 4.0f * s - flt_w, hdr_p0.y - 2.0f * s));
    if (DrawGlassButton(
            "##SideOnlyLive", flt_lbl, ImVec2(flt_w, flt_h), 5.0f * s,
            ToCol32(only_live_chars_ ? palette_.state1_bg : palette_.pill_dark_bg),
            ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
            ToCol32(only_live_chars_ ? palette_.state1_border : palette_.pill_outline),
            ToCol32(only_live_chars_ ? palette_.text_primary : palette_.text_secondary))) {
        only_live_chars_ = !only_live_chars_;
        out_events.push_back({UiPanelEvent::Kind::SavePanelMemory, {}, -1, 0, 0.0, {}, {}});
    }

    ImGui::SetCursorScreenPos(ImVec2(hdr_p0.x, hdr_p0.y + 22.0f * s));
    ImGui::SetNextItemWidth(avail_w);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * s, 4.0f * s));
    ImGui::InputTextWithHint("##ModSearch", L("搜角色 / Mod...", "Search mods..."), mod_search_buf_, sizeof(mod_search_buf_));
    ImGui::PopStyleVar();

    const ImVec2 div_p = ImGui::GetCursorScreenPos();
    dl->AddRectFilled(
        ImVec2(div_p.x, div_p.y + 3.0f * s),
        ImVec2(div_p.x + avail_w, div_p.y + 4.0f * s),
        ToCol32(palette_.divider_line));
    ImGui::Dummy(ImVec2(0.0f, 8.0f * s));

    const float scroll_h = std::max(72.0f * s, ImGui::GetContentRegionAvail().y - 4.0f * s);
    const std::string search_q = TrimCopy(mod_search_buf_);

    ImGui::BeginChild("##SPF_TabScrollBox", ImVec2(0.0f, scroll_h), false);
    const std::string prev_sel = selected_mod_id_;

    // 1) Character Mods (SPF author mod.ini + saved custom slot/preset INIs)
    int char_mod_cnt = 0;
    for (const auto& prog : store.Programs()) {
        if (prog.kind != ModKind::CharacterMod) continue;
        const auto cit = entity_counts.find(prog.mod_id);
        const bool in_scene = (cit != entity_counts.end() && cit->second.Total() > 0);
        if (only_live_chars_ && !in_scene) continue;
        if (!search_q.empty() &&
            !ContainsIgnoreCase(prog.display_name, search_q) &&
            !ContainsIgnoreCase(ResolveModLabel(prog.display_name, &prog.display_name_i18n), search_q) &&
            !ContainsIgnoreCase(prog.mod_id, search_q)) {
            continue;
        }
        ++char_mod_cnt;
        const bool selected = (selected_mod_id_ == prog.mod_id);
        RenderModTabButton(prog, selected, in_scene, s, id_seed++);
    }
    if (char_mod_cnt == 0) {
        ImGui::TextWrapped("%s", only_live_chars_
            ? L("当前场景暂无在场角色 Mod。", "No active character mods in the current scene.")
            : L("mods 目录下暂未发现角色 Mod。", "No character mods found in AuroraMods."));
    }

    if (selected_mod_id_ != prev_sel) {
        selected_live_mesh_comp_ = 0;
        out_events.push_back({UiPanelEvent::Kind::SavePanelMemory, {}, -1, 0, 0.0, {}, {}});
    }
    ImGui::EndChild();
}

void SpfModHubPanel::RenderSectionHeader(
    const char* title,
    const char* icon_key,
    SpfResourceManager& resources,
    float s) {
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float icon_sz = 18.0f * s;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    const ResolvedIconInfo* ic = resources.AcquireIcon(icon_key, "", active_store_gen_);
    const ImVec4 hdr_col = palette_.content_header_text;
    DrawIconAt(dl, ic, p0, icon_sz, icon_key, ToCol32(hdr_col));

    const ImVec2 ts = ImGui::CalcTextSize(title);
    dl->AddText(
        ImVec2(p0.x + icon_sz + 8.0f * s, p0.y + (icon_sz - ts.y) * 0.5f),
        ToCol32(hdr_col), title);

    // 6px bottom pad -> 1px full-width hairline (exact WBP_ModTabContent::ToggleHdrRow_Line)
    const float line_y = p0.y + icon_sz + 6.0f * s;
    dl->AddRectFilled(
        ImVec2(p0.x, line_y),
        ImVec2(p0.x + avail_w, line_y + 1.0f),
        ToCol32(palette_.section_line));

    ImGui::Dummy(ImVec2(avail_w, icon_sz + 16.0f * s));
}

void SpfModHubPanel::RenderModSubHeader(
    const ModProgram& prog,
    const ModRuntimeState& st,
    SpfResourceManager& resources,
    const EntityCountSummary& counts,
    bool show_entity_badges,
    float s,
    std::vector<UiPanelEvent>& out_events) {
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float row_h = 30.0f * s;
    ImDrawList* dl = ImGui::GetWindowDrawList();

    const ImVec4 title_col = palette_.light_mode ? ImVec4(0.10f, 0.105f, 0.14f, 1.0f) : palette_.text_primary;
    const ImVec4 meta_col = palette_.light_mode ? ImVec4(0.28f, 0.29f, 0.34f, 0.95f) : palette_.text_muted;

    // Left: Mod Name + subtle badge (Entity counts when enabled / Logic version)
    const std::string& disp_name = ResolveModLabel(prog.display_name, &prog.display_name_i18n);
    const ImVec2 nts = ImGui::CalcTextSize(disp_name.c_str());
    dl->AddText(ImVec2(p0.x, p0.y + (row_h - nts.y) * 0.5f), ToCol32(title_col), disp_name.c_str());
    dl->AddText(ImVec2(p0.x + 0.5f, p0.y + (row_h - nts.y) * 0.5f), ToCol32(title_col), disp_name.c_str());

    char meta[160] = {};
    if (prog.kind == ModKind::CharacterMod) {
        if (show_entity_badges) {
            std::snprintf(meta, sizeof(meta),
                          L("  主控×%d  NPC×%d  预览×%d", "  Player×%d  NPC×%d  UI×%d"),
                          counts.world_count, counts.npc_count, counts.ui_count);
        }
    } else {
        std::snprintf(meta, sizeof(meta),
                      L("  全局逻辑规则 · v%s", "  Global Logic Rule · v%s"), prog.version.c_str());
    }
    if (meta[0] != '\0') {
        const ImVec2 mts = ImGui::CalcTextSize(meta);
        dl->AddText(
            ImVec2(p0.x + nts.x + 6.0f * s, p0.y + (row_h - mts.y) * 0.5f),
            ToCol32(meta_col), meta);
    }

    // Right: Optional author/Pak native UE UMG panel launcher + Reset button
    const char* rst_lbl = L("重置", "Reset");
    const float rst_w = std::max(78.0f * s, ImGui::CalcTextSize(rst_lbl).x + 38.0f * s);
    const float rst_h = 26.0f * s;
    float right_x = p0.x + avail_w - rst_w;
    const ImVec2 rpos(right_x, p0.y + (row_h - rst_h) * 0.5f);
    ImGui::SetCursorScreenPos(rpos);
    const bool rst_clicked = ImGui::InvisibleButton("##ModSubReset", ImVec2(rst_w, rst_h));
    const bool rst_hov = ImGui::IsItemHovered();
    dl->AddRectFilled(
        rpos, ImVec2(rpos.x + rst_w, rpos.y + rst_h),
        ToCol32(rst_hov ? palette_.tab_hover_bg : palette_.pill_dark_bg), 6.0f * s);
    dl->AddRect(
        rpos, ImVec2(rpos.x + rst_w, rpos.y + rst_h),
        ToCol32(rst_hov ? palette_.tab_selected_border : palette_.pill_outline), 6.0f * s, 0, 1.0f);
    const ResolvedIconInfo* ric = resources.AcquireIcon("reset", prog.mod_dir, active_store_gen_);
    const float ic_s = 16.0f * s;
    if (ric && ric->gpu.IsValid()) {
        DrawIconAt(dl, ric, ImVec2(rpos.x + 9.0f * s, rpos.y + (rst_h - ic_s) * 0.5f), ic_s, "R",
                   ToCol32(palette_.icon_tint));
        const ImVec2 rts = ImGui::CalcTextSize(rst_lbl);
        dl->AddText(
            ImVec2(rpos.x + 9.0f * s + ic_s + 5.0f * s, rpos.y + (rst_h - rts.y) * 0.5f),
            ToCol32(palette_.text_primary), rst_lbl);
    } else {
        const ImVec2 rts = ImGui::CalcTextSize(rst_lbl);
        dl->AddText(
            ImVec2(rpos.x + (rst_w - rts.x) * 0.5f, rpos.y + (rst_h - rts.y) * 0.5f),
            ToCol32(palette_.text_primary), rst_lbl);
    }
    if (rst_clicked) {
        ClearOptimisticParamsForMod(prog.mod_id);
        UiPanelEvent ev{UiPanelEvent::Kind::ResetMod, prog.mod_id, -1, 0, 0.0, {}, {}};
        ev.sequence = NextEventSequence();
        out_events.push_back(std::move(ev));
    }

    const UiWidgetMountDecl* overlay_widget = nullptr;
    for (const auto& w : prog.ui_widgets) {
        if (w.mode == UiMountMode::Overlay) {
            overlay_widget = &w;
            break;
        }
    }
    if (overlay_widget) {
        const char* wbtn_lbl = L("打开自定义浮窗", "Open Custom UI");
        const float wbtn_w = std::max(114.0f * s, ImGui::CalcTextSize(wbtn_lbl).x + 20.0f * s);
        right_x -= (8.0f * s + wbtn_w);
        ImGui::SetCursorScreenPos(ImVec2(right_x, p0.y + (row_h - rst_h) * 0.5f));
        if (DrawGlassButton(
                "##ModNativePanel", wbtn_lbl, ImVec2(wbtn_w, rst_h), 6.0f * s,
                ToCol32(palette_.state1_bg), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(palette_.state1_border), ToCol32(palette_.text_primary))) {
            out_events.push_back({UiPanelEvent::Kind::ToggleNativeUmgWidget, prog.mod_id, 0, 0, 0.0,
                                  overlay_widget->id, {}});
        }
    }

    if (!prog.interacts.empty()) {
        const bool i_on = st.interact_enabled;
        const char* ibtn_lbl = i_on ? L("交互: 开", "Interact: ON") : L("交互: 关", "Interact: OFF");
        const float ibtn_w = std::max(88.0f * s, ImGui::CalcTextSize(ibtn_lbl).x + 18.0f * s);
        right_x -= (8.0f * s + ibtn_w);
        ImGui::SetCursorScreenPos(ImVec2(right_x, p0.y + (row_h - rst_h) * 0.5f));
        if (DrawGlassButton(
                "##ModInteractToggle", ibtn_lbl, ImVec2(ibtn_w, rst_h), 6.0f * s,
                ToCol32(i_on ? palette_.state1_bg : palette_.pill_dark_bg),
                ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(i_on ? palette_.state1_border : palette_.pill_outline),
                ToCol32(i_on ? palette_.text_primary : palette_.text_muted))) {
            out_events.push_back({UiPanelEvent::Kind::SetModInteractEnabled, prog.mod_id, 0, 0,
                                  i_on ? 0.0 : 1.0, {}, {}});
        }
        if (ImGui::IsItemHovered()) {
            ShowWrappedTooltip(i_on
                ? L("已启用此 Mod 的 3D 鼠标交互热区（点击关闭）", "3D mouse interaction zones enabled (click to disable)")
                : L("已关闭此 Mod 的 3D 鼠标交互热区（零命中开销，点击开启）", "3D mouse interaction zones disabled (zero overhead, click to enable)"),
                s);
        }
    }

    ImGui::SetCursorScreenPos(ImVec2(p0.x, p0.y + row_h + 8.0f * s));
    if (!st.last_error.empty()) {
        ImGui::TextColored(palette_.warn_amber, L("最近错误: %s", "Last Error: %s"), st.last_error.c_str());
        ImGui::Dummy(ImVec2(0.0f, 4.0f * s));
    }
}

void SpfModHubPanel::RenderModInnerTabBar(
    const ModProgram& prog,
    bool has_appearance,
    bool has_material_slots,
    bool has_params,
    bool has_anims,
    bool has_hotkeys,
    float s,
    std::vector<UiPanelEvent>& out_events) {
    struct TabItem {
        SpfModInnerTab tab;
        const char* label;
        bool visible;
    };
    const TabItem tabs[] = {
        {SpfModInnerTab::Appearance,    L("外观", "Appearance"),   has_appearance},
        {SpfModInnerTab::MaterialSlots, L("材质槽", "Materials"),  has_material_slots},
        {SpfModInnerTab::Parameters,    L("参数", "Parameters"),   has_params},
        {SpfModInnerTab::Animations,    L("动画", "Animations"),   has_anims},
        {SpfModInnerTab::Hotkeys,       L("按键", "Hotkeys"),      has_hotkeys},
    };
    int vis_count = 0;
    for (const auto& t : tabs) if (t.visible) ++vis_count;
    if (vis_count <= 1) return;

    const float tab_h = 28.0f * s;
    const float gap = 6.0f * s;
    bool first = true;
    for (const auto& t : tabs) {
        if (!t.visible) continue;
        if (!first) ImGui::SameLine(0.0f, gap);
        first = false;
        const bool sel = (inner_tab_ == t.tab);
        const float tw = std::max(64.0f * s, ImGui::CalcTextSize(t.label).x + 24.0f * s);
        ImGui::PushID(static_cast<int>(t.tab) + 9100);
        if (DrawGlassButton(
                "##InnerTab", t.label, ImVec2(tw, tab_h), 7.0f * s,
                ToCol32(sel ? palette_.tab_selected_bg : palette_.pill_dark_bg),
                ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(sel ? palette_.tab_selected_border : palette_.pill_outline),
                ToCol32(sel ? palette_.text_primary : palette_.text_secondary))) {
            inner_tab_ = t.tab;
            if (t.tab == SpfModInnerTab::MaterialSlots) {
                UiPanelEvent ev;
                ev.kind = UiPanelEvent::Kind::RefreshMaterialInspector;
                ev.mod_id = prog.mod_id;
                ev.sub_index = 1;
                ev.comp_handle = 0;
                out_events.push_back(std::move(ev));
            }
            out_events.push_back({UiPanelEvent::Kind::SavePanelMemory, {}, -1, 0, 0.0, {}, {}});
        }
        ImGui::PopID();
    }
    ImGui::Dummy(ImVec2(0.0f, 8.0f * s));
}

void SpfModHubPanel::RenderToggleGroups(
    const ModProgram& prog,
    const ModRuntimeState& st,
    const SpfStateStore& store,
    SpfResourceManager& resources,
    float s,
    std::vector<UiPanelEvent>& out_events) {
    RenderSectionHeader(L("服装与部件开关", "Outfit & Part Toggles"), "clothes", resources, s);

    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float card_w = palette_.card_width * s;
    const float gap = palette_.wrap_gap * s;
    const int cards_per_row = std::max(1, static_cast<int>((avail_w + gap) / (card_w + gap)));

    // 1) WrapBox of 176x200 Cards first (only for explicit ui.style=card)
    int card_col = 0;
    for (int gi = 0; gi < static_cast<int>(prog.toggle_groups.size()); ++gi) {
        const auto& grp = prog.toggle_groups[static_cast<size_t>(gi)];
        if (ResolveEffectiveToggleStyle(grp) != ToggleUiStyle::Card) continue;
        if (card_col > 0) ImGui::SameLine(0.0f, gap);

        const int active = (grp.param_index >= 0 &&
                            static_cast<size_t>(grp.param_index) < st.effective.size() &&
                            !grp.states.empty())
            ? std::clamp(static_cast<int>(std::round(st.effective[static_cast<size_t>(grp.param_index)])),
                         0, static_cast<int>(grp.states.size() - 1))
            : 0;
        const KeyBindingSpec eff_key = store.GetEffectiveKeyBinding(prog.mod_id, "group:" + grp.group_id, grp.hotkey);
        const ResolvedIconInfo* icon = resources.AcquireIcon(grp.icon, prog.mod_dir, store.Generation());

        RenderToggleCard(prog, grp, gi, active, eff_key, icon, s, out_events);

        ++card_col;
        if (card_col >= cards_per_row) {
            card_col = 0;
            ImGui::Dummy(ImVec2(0.0f, gap - 8.0f * s));
        }
    }
    if (card_col > 0) {
        ImGui::Dummy(ImVec2(0.0f, gap - 4.0f * s));
    }

    // 2) Full-width Switch (58px) & Pills (96px) rows (includes ui.style=auto zero-icon compact mode!)
    for (int gi = 0; gi < static_cast<int>(prog.toggle_groups.size()); ++gi) {
        const auto& grp = prog.toggle_groups[static_cast<size_t>(gi)];
        const ToggleUiStyle eff_style = ResolveEffectiveToggleStyle(grp);
        if (eff_style == ToggleUiStyle::Card) continue;

        const int active = (grp.param_index >= 0 &&
                            static_cast<size_t>(grp.param_index) < st.effective.size() &&
                            !grp.states.empty())
            ? std::clamp(static_cast<int>(std::round(st.effective[static_cast<size_t>(grp.param_index)])),
                         0, static_cast<int>(grp.states.size() - 1))
            : 0;
        const KeyBindingSpec eff_key = store.GetEffectiveKeyBinding(prog.mod_id, "group:" + grp.group_id, grp.hotkey);
        const ResolvedIconInfo* icon = resources.AcquireIcon(grp.icon, prog.mod_dir, store.Generation());

        if (eff_style == ToggleUiStyle::Switch) {
            RenderToggleSwitch(prog, grp, gi, active, eff_key, icon, avail_w, s, out_events);
        } else {
            RenderTogglePills(prog, grp, gi, active, eff_key, icon, avail_w, s, out_events);
        }
        ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
    }

    ImGui::Dummy(ImVec2(0.0f, 8.0f * s));
}

void SpfModHubPanel::RenderToggleCard(
    const ModProgram& prog,
    const ToggleGroupDecl& grp,
    int group_idx,
    int active_state,
    const KeyBindingSpec& eff_key,
    const ResolvedIconInfo* icon,
    float s,
    std::vector<UiPanelEvent>& out_events) {
    const float w = palette_.card_width * s;
    const float h = palette_.card_height * s;

    ImGui::PushID(1000 + group_idx);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + w, p0.y + h);

    const bool clicked = ImGui::InvisibleButton("##CardBtn", ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();

    if (clicked) {
        out_events.push_back({UiPanelEvent::Kind::CycleToggleGroup, prog.mod_id, group_idx, 0, 0.0, {}, {}});
    }

    // Right-click menu for direct state selection or live rebinding
    bool grp_was_auto = false;
    const std::string& grp_lbl = ResolveModLabel(grp.label, &grp.label_i18n, &grp_was_auto);
    if (ImGui::BeginPopupContextItem("##CardCtx")) {
        ImGui::TextDisabled("%s", grp_lbl.c_str());
        ImGui::Separator();
        for (int si = 0; si < static_cast<int>(grp.states.size()); ++si) {
            const auto& st_d = grp.states[static_cast<size_t>(si)];
            const std::string& st_txt = ResolveModLabel(st_d.label, &st_d.label_i18n);
            if (ImGui::MenuItem(st_txt.c_str(), nullptr, si == active_state)) {
                out_events.push_back({UiPanelEvent::Kind::SetToggleGroupState, prog.mod_id, group_idx, si, 0.0, {}, {}});
            }
        }
        ImGui::Separator();
        if (ImGui::MenuItem(L("修改快捷键...", "Rebind Hotkey..."))) {
            rebind_open_ = true;
            rebind_mod_id_ = prog.mod_id;
            rebind_binding_id_ = "group:" + grp.group_id;
            rebind_label_ = grp_lbl;
            std::snprintf(rebind_key_buf_, sizeof(rebind_key_buf_), "%s", eff_key.display_name.c_str());
            rebind_alt_ = (eff_key.modifiers & kModAlt) != 0;
            rebind_ctrl_ = (eff_key.modifiers & kModCtrl) != 0;
            rebind_shift_ = (eff_key.modifiers & kModShift) != 0;
        }
        ImGui::EndPopup();
    }

    ImVec4 bg_col, border_col, accent_col, badge_bg;
    GetStateColors(active_state, bg_col, border_col, accent_col, badge_bg);
    if (hovered) {
        bg_col.x = std::min(1.0f, bg_col.x + 0.06f);
        bg_col.y = std::min(1.0f, bg_col.y + 0.06f);
        bg_col.z = std::min(1.0f, bg_col.z + 0.06f);
        border_col.w = std::min(1.0f, border_col.w + 0.16f);
    }
    if (held) {
        bg_col.w = std::min(1.0f, bg_col.w + 0.10f);
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    // Exact WBP_ToggleGroupRow::CardFrame (radius 12, 1.5px frame) + inner ToggleBtn (radius 10.5)
    dl->AddRectFilled(p0, p1, ToCol32(bg_col), 12.0f * s);
    dl->AddRect(p0, p1, ToCol32(border_col), 12.0f * s, 0, 1.5f * s);

    const float pad = 12.0f * s;

    // 1) CardTopRow: Left 8x8 StatusDot + Right HotkeyPill
    const float dot_r = 4.0f * s;
    const float top_cy = p0.y + pad + 9.0f * s;
    dl->AddCircleFilled(ImVec2(p0.x + pad + dot_r, top_cy), dot_r, ToCol32(accent_col));

    if (eff_key.IsBound()) {
        const ImVec2 kts = ImGui::CalcTextSize(eff_key.display_name.c_str());
        const float pw = kts.x + 14.0f * s;
        const float ph = 20.0f * s;
        DrawHotkeyPillAt(
            dl,
            ImVec2(p1.x - pad - pw, top_cy - ph * 0.5f),
            ImVec2(p1.x - pad, top_cy + ph * 0.5f),
            eff_key.display_name, 5.0f * s, palette_);
    }

    // 2) Centered IconImage (58x58 crisp white line icon)
    const float icon_sz = palette_.card_icon_size * s;
    const ImVec2 ic_pos(p0.x + (w - icon_sz) * 0.5f, p0.y + 38.0f * s);
    DrawIconAt(dl, icon, ic_pos, icon_sz, grp.icon, ToCol32(palette_.icon_tint));

    // 3) Centered GroupNameText (14px)
    const ImVec2 gts = ImGui::CalcTextSize(grp_lbl.c_str());
    dl->AddText(
        ImVec2(p0.x + (w - gts.x) * 0.5f, ic_pos.y + icon_sz + 10.0f * s),
        ToCol32(palette_.text_primary), grp_lbl.c_str());

    // 4) Centered StateBadgeBorder (rounded pill radius 6, padding 10,4)
    const std::string fallback_def = "Default";
    bool st_was_auto = false;
    const std::string& st_lbl = grp.states.empty()
        ? fallback_def
        : ResolveModLabel(grp.states[static_cast<size_t>(active_state)].label,
                          &grp.states[static_cast<size_t>(active_state)].label_i18n, &st_was_auto);
    const ImVec2 sts = ImGui::CalcTextSize(st_lbl.c_str());
    const float bw = std::clamp(sts.x + 22.0f * s, 60.0f * s, w - 24.0f * s);
    const float bh = 25.0f * s;
    const ImVec2 bmin(p0.x + (w - bw) * 0.5f, p1.y - 43.0f * s);
    const ImVec2 bmax(bmin.x + bw, bmin.y + bh);
    dl->AddRectFilled(bmin, bmax, ToCol32(badge_bg), 6.0f * s);
    dl->AddRect(bmin, bmax, ToCol32(palette_.pill_outline), 6.0f * s, 0, 1.0f);
    dl->AddText(
        ImVec2(bmin.x + (bw - sts.x) * 0.5f, bmin.y + (bh - sts.y) * 0.5f),
        ToCol32(palette_.text_primary), st_lbl.c_str());
    if (hovered && (grp_was_auto || st_was_auto)) {
        std::string orig = grp.label;
        if (!grp.states.empty()) orig += " · " + grp.states[static_cast<size_t>(active_state)].label;
        char tip[256];
        std::snprintf(tip, sizeof(tip), L("原文: %s", "Original: %s"), orig.c_str());
        ShowWrappedTooltip(tip, s);
    }

    // 5) Bottom centered AccentBarSize (54x3px, radius 1.5)
    const float bar_w = 54.0f * s;
    const float bar_h = 3.0f * s;
    const ImVec2 bar_min(p0.x + (w - bar_w) * 0.5f, p1.y - 10.0f * s);
    dl->AddRectFilled(bar_min, ImVec2(bar_min.x + bar_w, bar_min.y + bar_h), ToCol32(accent_col), 1.5f * s);

    ImGui::PopID();
}

void SpfModHubPanel::RenderToggleSwitch(
    const ModProgram& prog,
    const ToggleGroupDecl& grp,
    int group_idx,
    int active_state,
    const KeyBindingSpec& eff_key,
    const ResolvedIconInfo* icon,
    float avail_w,
    float s,
    std::vector<UiPanelEvent>& out_events) {
    // Exact WBP_ToggleGroupRow::SwitchSizeBox (full width x 58px, radius 10, 1.5px frame)
    const float h = palette_.switch_height * s;
    ImGui::PushID(1200 + group_idx);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + avail_w, p0.y + h);

    const bool clicked = ImGui::InvisibleButton("##SwitchRowBtn", ImVec2(avail_w, h));
    const bool hovered = ImGui::IsItemHovered();
    if (clicked) {
        out_events.push_back({UiPanelEvent::Kind::CycleToggleGroup, prog.mod_id, group_idx, 0, 0.0, {}, {}});
    }

    ImVec4 bg_col, border_col, accent_col, badge_bg;
    GetStateColors(active_state, bg_col, border_col, accent_col, badge_bg);
    if (hovered) {
        bg_col.x = std::min(1.0f, bg_col.x + 0.06f);
        bg_col.y = std::min(1.0f, bg_col.y + 0.06f);
        bg_col.z = std::min(1.0f, bg_col.z + 0.06f);
        border_col.w = std::min(1.0f, border_col.w + 0.16f);
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, p1, ToCol32(bg_col), 10.0f * s);
    dl->AddRect(p0, p1, ToCol32(border_col), 10.0f * s, 0, 1.5f * s);

    const float cy = p0.y + h * 0.5f;
    float x = p0.x + 16.0f * s;

    // 8x8 SwitchStatusDot
    const float dr = 4.0f * s;
    dl->AddCircleFilled(ImVec2(x + dr, cy), dr, ToCol32(accent_col));
    x += dr * 2.0f + 10.0f * s;

    // 24x24 SwitchIconImage (collapses cleanly to 0 px when zero-icon / no GPU texture!)
    if (icon && icon->gpu.IsValid()) {
        const float ic_sz = 24.0f * s;
        DrawIconAt(dl, icon, ImVec2(x, cy - ic_sz * 0.5f), ic_sz, grp.icon, ToCol32(palette_.icon_tint));
        x += ic_sz + 12.0f * s;
    }

    // SwitchGroupNameText
    bool grp_was_auto = false;
    const std::string& grp_lbl = ResolveModLabel(grp.label, &grp.label_i18n, &grp_was_auto);
    const ImVec2 gts = ImGui::CalcTextSize(grp_lbl.c_str());
    dl->AddText(ImVec2(x, cy - gts.y * 0.5f), ToCol32(palette_.text_primary), grp_lbl.c_str());

    // Right side: SwitchStateBadge (radius 7, pad 14,5) + SwitchHotkeyPill
    float rx = p1.x - 14.0f * s;
    const std::string fallback_def = "Default";
    bool st_was_auto = false;
    const std::string& st_lbl = grp.states.empty()
        ? fallback_def
        : ResolveModLabel(grp.states[static_cast<size_t>(active_state)].label,
                          &grp.states[static_cast<size_t>(active_state)].label_i18n, &st_was_auto);
    const ImVec2 sts = ImGui::CalcTextSize(st_lbl.c_str());
    const float bw = std::max(64.0f * s, sts.x + 28.0f * s);
    const float bh = 28.0f * s;
    rx -= bw;
    dl->AddRectFilled(ImVec2(rx, cy - bh * 0.5f), ImVec2(rx + bw, cy + bh * 0.5f), ToCol32(badge_bg), 7.0f * s);
    dl->AddRect(ImVec2(rx, cy - bh * 0.5f), ImVec2(rx + bw, cy + bh * 0.5f),
                ToCol32(UeColor(1.0f, 1.0f, 1.0f, 0.16f)), 7.0f * s, 0, 1.0f);
    dl->AddText(ImVec2(rx + (bw - sts.x) * 0.5f, cy - sts.y * 0.5f), ToCol32(palette_.text_primary), st_lbl.c_str());
    if (hovered && (grp_was_auto || st_was_auto)) {
        std::string orig = grp.label;
        if (!grp.states.empty()) orig += " · " + grp.states[static_cast<size_t>(active_state)].label;
        char tip[256];
        std::snprintf(tip, sizeof(tip), L("原文: %s", "Original: %s"), orig.c_str());
        ShowWrappedTooltip(tip, s);
    }

    if (eff_key.IsBound()) {
        const ImVec2 kts = ImGui::CalcTextSize(eff_key.display_name.c_str());
        const float kw = kts.x + 16.0f * s;
        const float kh = 22.0f * s;
        rx -= (10.0f * s + kw);
        DrawHotkeyPillAt(dl, ImVec2(rx, cy - kh * 0.5f), ImVec2(rx + kw, cy + kh * 0.5f),
                         eff_key.display_name, 5.0f * s, palette_);
    }

    ImGui::PopID();
}

void SpfModHubPanel::RenderTogglePills(
    const ModProgram& prog,
    const ToggleGroupDecl& grp,
    int group_idx,
    int active_state,
    const KeyBindingSpec& eff_key,
    const ResolvedIconInfo* icon,
    float avail_w,
    float s,
    std::vector<UiPanelEvent>& out_events) {
    // Exact WBP_ToggleGroupRow::PillsSizeBox (full width x 96px, radius 11/10, 1.5px frame)
    const float h = palette_.pills_height * s;
    ImGui::PushID(1400 + group_idx);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + avail_w, p0.y + h);

    ImVec4 st_bg, st_border, st_accent, st_badge;
    GetStateColors(active_state, st_bg, st_border, st_accent, st_badge);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, p1, ToCol32(palette_.state0_bg), 11.0f * s);
    dl->AddRect(p0, p1, ToCol32(active_state > 0 ? st_border : palette_.row_card_border), 11.0f * s, 0, 1.5f * s);

    // Top header row (padding 14,9)
    const float pad_x = 14.0f * s;
    const float hdr_cy = p0.y + 23.0f * s;
    float x = p0.x + pad_x;

    const float dr = 4.0f * s;
    dl->AddCircleFilled(ImVec2(x + dr, hdr_cy), dr, ToCol32(st_accent));
    x += dr * 2.0f + 8.0f * s;

    if (icon && icon->gpu.IsValid()) {
        const float ic_sz = 20.0f * s;
        DrawIconAt(dl, icon, ImVec2(x, hdr_cy - ic_sz * 0.5f), ic_sz, grp.icon, ToCol32(palette_.icon_tint));
        x += ic_sz + 10.0f * s;
    }

    const std::string& grp_lbl = ResolveModLabel(grp.label, &grp.label_i18n);
    const ImVec2 gts = ImGui::CalcTextSize(grp_lbl.c_str());
    dl->AddText(ImVec2(x, hdr_cy - gts.y * 0.5f), ToCol32(palette_.text_primary), grp_lbl.c_str());

    if (eff_key.IsBound()) {
        const ImVec2 kts = ImGui::CalcTextSize(eff_key.display_name.c_str());
        const float kw = kts.x + 16.0f * s;
        const float kh = 20.0f * s;
        DrawHotkeyPillAt(
            dl,
            ImVec2(p1.x - pad_x - kw, hdr_cy - kh * 0.5f),
            ImVec2(p1.x - pad_x, hdr_cy + kh * 0.5f),
            eff_key.display_name, 5.0f * s, palette_);
    }

    // Bottom equal-width pill buttons row (PillsBtnRow, 8px gap between buttons, radius 7)
    const int n = static_cast<int>(grp.states.size());
    if (n > 0) {
        const float btn_gap = 8.0f * s;
        const float inner_w = avail_w - pad_x * 2.0f;
        const float bw = (inner_w - btn_gap * static_cast<float>(n - 1)) / static_cast<float>(n);
        const float bh = 36.0f * s;
        const float by = p1.y - 10.0f * s - bh;

        for (int si = 0; si < n; ++si) {
            const float bx = p0.x + pad_x + static_cast<float>(si) * (bw + btn_gap);
            const bool is_cur = (si == active_state);
            ImGui::SetCursorScreenPos(ImVec2(bx, by));
            ImGui::PushID(si);
            const ImVec4 active_fill = (si >= 2) ? palette_.state2_bg : palette_.pill_btn_active_bg;
            const ImVec4 active_bd = (si >= 2) ? palette_.state2_border : UeColor(1.0f, 1.0f, 1.0f, 0.36f);
            bool pill_was_auto = false;
            const auto& st_decl = grp.states[static_cast<size_t>(si)];
            const std::string& pill_lbl = ResolveModLabel(st_decl.label, &st_decl.label_i18n, &pill_was_auto);
            if (DrawGlassButton(
                    "##PillBtn",
                    pill_lbl.c_str(),
                    ImVec2(bw, bh), 7.0f * s,
                    ToCol32(is_cur ? active_fill : palette_.pill_btn_idle_bg),
                    ToCol32(is_cur ? active_fill : palette_.pill_btn_hover_bg),
                    ToCol32(active_fill),
                    ToCol32(is_cur ? active_bd : UeColor(1.0f, 1.0f, 1.0f, 0.16f)),
                    ToCol32(palette_.text_primary), 1.0f)) {
                out_events.push_back({UiPanelEvent::Kind::SetToggleGroupState, prog.mod_id, group_idx, si, 0.0, {}, {}});
            }
            if (pill_was_auto && ImGui::IsItemHovered()) {
                char tip[256];
                std::snprintf(tip, sizeof(tip), L("原文: %s", "Original: %s"), st_decl.label.c_str());
                ShowWrappedTooltip(tip, s);
            }
            ImGui::PopID();
        }
    }

    ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y + 2.0f * s));
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
    ImGui::PopID();
}

bool SpfModHubPanel::DrawModHubSlider(
    const char* id,
    float* value,
    float min_v,
    float max_v,
    float width,
    float height,
    float s,
    bool* out_active,
    float step) {
    // Exact WBP_MorphSliderRow::MorphSlider: 7px rounded translucent white bar + 14x22 rounded pill thumb
    if (max_v < min_v) std::swap(min_v, max_v);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 sz(std::max(60.0f * s, width), height);
    ImGui::InvisibleButton(id, sz);
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();
    if (out_active) *out_active = active;
    if (hovered || active) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }

    const float thumb_w = (hovered || active ? 15.0f : 13.0f) * s;
    const float thumb_h = (hovered || active ? 23.0f : 21.0f) * s;
    const float track_h = 7.0f * s;
    // Fixed horizontal track inset prevents 1px track jitter when thumb grows on hover/drag.
    const float track_pad = 7.5f * s;
    const float track_x0 = p0.x + track_pad;
    const float track_x1 = p0.x + sz.x - track_pad;
    const float track_w = std::max(1.0f, track_x1 - track_x0);

    bool changed = false;
    const float span = max_v - min_v;
    if (active && span > 1e-6f) {
        const float mx = ImGui::GetIO().MousePos.x;
        const float t = std::clamp((mx - track_x0) / track_w, 0.0f, 1.0f);
        float nv = min_v + t * span;
        if (step > 0.0f) {
            nv = std::clamp(min_v + std::round((nv - min_v) / step) * step, min_v, max_v);
        }
        const float eps = std::max(1e-5f, span * 1e-5f);
        if (std::fabs(nv - *value) > eps) {
            *value = nv;
            changed = true;
        }
    }

    const float denom = std::max(1e-6f, span);
    const float norm = (span > 1e-6f) ? std::clamp((*value - min_v) / denom, 0.0f, 1.0f) : 0.0f;
    const float cy = p0.y + sz.y * 0.5f;
    const float tx = track_x0 + norm * track_w;

    ImDrawList* dl = ImGui::GetWindowDrawList();
    // Background track
    dl->AddRectFilled(
        ImVec2(track_x0, cy - track_h * 0.5f),
        ImVec2(track_x1, cy + track_h * 0.5f),
        ToCol32(hovered || active ? palette_.slider_track_hover : palette_.slider_track),
        3.5f * s);
    // Active filled segment
    if (norm > 0.002f) {
        dl->AddRectFilled(
            ImVec2(track_x0, cy - track_h * 0.5f),
            ImVec2(tx, cy + track_h * 0.5f),
            ToCol32(palette_.slider_fill),
            3.5f * s);
    }
    // Rounded vertical pill thumb (14x22)
    dl->AddRectFilled(
        ImVec2(tx - thumb_w * 0.5f, cy - thumb_h * 0.5f),
        ImVec2(tx + thumb_w * 0.5f, cy + thumb_h * 0.5f),
        ToCol32(palette_.slider_thumb),
        5.0f * s);
    dl->AddRect(
        ImVec2(tx - thumb_w * 0.5f, cy - thumb_h * 0.5f),
        ImVec2(tx + thumb_w * 0.5f, cy + thumb_h * 0.5f),
        IM_COL32(0, 0, 0, 80), 5.0f * s, 0, 1.0f);

    return changed;
}

void SpfModHubPanel::RenderMorphSliders(
    const ModProgram& prog,
    const ModRuntimeState& st,
    SpfResourceManager& resources,
    float s,
    std::vector<UiPanelEvent>& out_events) {
    RenderSectionHeader(L("形态键滑块", "Morph Target Sliders"), "morph", resources, s);

    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float row_h = 50.0f * s;
    ResolvedIconInfo reset_icon_copy;
    const ResolvedIconInfo* reset_icon = nullptr;
    if (const auto* ri = resources.AcquireIcon("reset", prog.mod_dir, active_store_gen_)) {
        reset_icon_copy = *ri;
        reset_icon = &reset_icon_copy;
    }

    for (size_t mi = 0; mi < prog.morph_bindings.size(); ++mi) {
        const auto& m = prog.morph_bindings[mi];
        if (m.param_index < 0 ||
            static_cast<size_t>(m.param_index) >= prog.parameters.size() ||
            static_cast<size_t>(m.param_index) >= st.configured.size() ||
            static_cast<size_t>(m.param_index) >= st.effective.size()) {
            continue;
        }
        const auto& pdecl = prog.parameters[static_cast<size_t>(m.param_index)];

        ImGui::PushID(2000 + static_cast<int>(mi));
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const ImVec2 p1(p0.x + avail_w, p0.y + row_h);
        ImDrawList* dl = ImGui::GetWindowDrawList();

        // Exact WBP_MorphSliderRow::RowOuterFrame (1px radius 9) + RowCard (radius 8, padding 14,10)
        dl->AddRectFilled(p0, p1, ToCol32(palette_.row_card_bg), 9.0f * s);
        dl->AddRect(p0, p1, ToCol32(palette_.row_card_border), 9.0f * s, 0, 1.0f);

        const float cy = p0.y + row_h * 0.5f;
        float x = p0.x + 14.0f * s;

        // 20x20 IconImage
        const float ic_sz = 20.0f * s;
        const ResolvedIconInfo* icon = resources.AcquireIcon(m.icon, prog.mod_dir, active_store_gen_);
        DrawIconAt(dl, icon, ImVec2(x, cy - ic_sz * 0.5f), ic_sz, m.icon, ToCol32(palette_.icon_tint));
        x += ic_sz + 10.0f * s;

        // MorphNameText (min width 118px)
        bool m_was_auto = false;
        const std::string& m_lbl = ResolveModLabel(m.label, &m.label_i18n, &m_was_auto);
        const float name_w = 118.0f * s;
        const ImVec2 nts = ImGui::CalcTextSize(m_lbl.c_str());
        dl->PushClipRect(ImVec2(x, p0.y + 4.0f * s), ImVec2(x + name_w, p1.y - 4.0f * s), true);
        dl->AddText(ImVec2(x, cy - nts.y * 0.5f), ToCol32(palette_.text_primary), m_lbl.c_str());
        dl->PopClipRect();
        x += name_w + 10.0f * s;

        // Right-side layout: ValueText (46px) + 10px + ResetBtn (30x30 with IC_Mod_Reset) + 14px pad
        const float rst_sz = 30.0f * s;
        const float val_w = 46.0f * s;
        const float slider_w = std::max(80.0f * s, (p1.x - 14.0f * s - rst_sz - 10.0f * s - val_w - 10.0f * s) - x);

        const std::string opt_key = prog.mod_id + "|" + std::to_string(m.param_index);
        float val = static_cast<float>(st.configured[static_cast<size_t>(m.param_index)]);
        if (auto oit = optimistic_params_.find(opt_key); oit != optimistic_params_.end()) {
            val = oit->second.value;
        }
        const float min_v = static_cast<float>(pdecl.has_min ? pdecl.min_value : 0.0);
        const float max_v = static_cast<float>(pdecl.has_max ? pdecl.max_value : 1.0);
        const float step = (pdecl.type == ParamType::Int) ? 1.0f : 0.0f;

        ImGui::SetCursorScreenPos(ImVec2(x, cy - 15.0f * s));
        bool slider_active = false;
        if (DrawModHubSlider("##MorphSlider", &val, min_v, max_v, slider_w, 30.0f * s, s, &slider_active, step)) {
            const uint64_t seq = NextEventSequence();
            optimistic_params_[opt_key] = {val, seq, snapshot_revision_, slider_active};
            UiPanelEvent ev{UiPanelEvent::Kind::SetParameterValue, prog.mod_id, m.param_index, 0, val, {}, {}};
            ev.sequence = seq;
            out_events.push_back(std::move(ev));
        } else if (auto oit = optimistic_params_.find(opt_key); oit != optimistic_params_.end()) {
            oit->second.dragging = slider_active;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(std::max(280.0f, 380.0f * s));
            ImGui::Text("%s (%s)", m_lbl.c_str(), pdecl.variable.c_str());
            if (m_was_auto) ImGui::TextDisabled(L("原文: %s", "Original: %s"), m.label.c_str());
            ImGui::TextDisabled(L("设定值: %.3f  |  生效值: %.3f", "Configured: %.3f  |  Effective: %.3f"),
                                st.configured[static_cast<size_t>(m.param_index)],
                                st.effective[static_cast<size_t>(m.param_index)]);
            ImGui::TextDisabled(L("形态键通道: %s  |  范围: [%.2f, %.2f]", "Morph Channel: %s  |  Range: [%.2f, %.2f]"),
                                m.channel.c_str(), min_v, max_v);
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }

        // ValueText right-aligned
        char vbuf[24];
        if (pdecl.type == ParamType::Int) {
            std::snprintf(vbuf, sizeof(vbuf), "%d", static_cast<int>(std::round(val)));
        } else {
            std::snprintf(vbuf, sizeof(vbuf), "%.2f", val);
        }
        const ImVec2 vts = ImGui::CalcTextSize(vbuf);
        const float val_x = x + slider_w + 10.0f * s;
        dl->AddText(
            ImVec2(val_x + val_w - vts.x, cy - vts.y * 0.5f),
            ToCol32(palette_.text_secondary), vbuf);

        // ResetBtn (30x30 rounded 6px with real IC_Mod_Reset icon!)
        const ImVec2 rpos(p1.x - 14.0f * s - rst_sz, cy - rst_sz * 0.5f);
        ImGui::SetCursorScreenPos(rpos);
        const bool rst_clicked = ImGui::InvisibleButton("##MorphResetBtn", ImVec2(rst_sz, rst_sz));
        const bool rst_hov = ImGui::IsItemHovered();
        dl->AddRectFilled(
            rpos, ImVec2(rpos.x + rst_sz, rpos.y + rst_sz),
            ToCol32(rst_hov ? palette_.tab_hover_bg : palette_.pill_dark_bg), 6.0f * s);
        dl->AddRect(
            rpos, ImVec2(rpos.x + rst_sz, rpos.y + rst_sz),
            ToCol32(rst_hov ? palette_.tab_selected_border : palette_.pill_outline), 6.0f * s, 0, 1.0f);
        const float ric_s = 16.0f * s;
        DrawIconAt(dl, reset_icon, ImVec2(rpos.x + (rst_sz - ric_s) * 0.5f, rpos.y + (rst_sz - ric_s) * 0.5f),
                   ric_s, "R", ToCol32(palette_.icon_tint));
        if (rst_clicked) {
            const uint64_t seq = NextEventSequence();
            const float def_v = static_cast<float>(pdecl.default_value);
            optimistic_params_[opt_key] = {def_v, seq, snapshot_revision_, false};
            UiPanelEvent ev{UiPanelEvent::Kind::SetParameterValue, prog.mod_id, m.param_index, 0,
                            pdecl.default_value, {}, {}};
            ev.sequence = seq;
            out_events.push_back(std::move(ev));
        }

        ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y + 8.0f * s));
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
        ImGui::PopID();
    }
    ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
}

void SpfModHubPanel::RenderAnimations(
    const ModProgram& prog,
    const SpfStateStore& store,
    SpfResourceManager& resources,
    float s,
    std::vector<UiPanelEvent>& out_events) {
    RenderSectionHeader(L("自定义动画", "Custom Animations"), "body", resources, s);

    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float row_h = 46.0f * s;

    for (int ai = 0; ai < static_cast<int>(prog.animations.size()); ++ai) {
        const auto& anim = prog.animations[static_cast<size_t>(ai)];
        const KeyBindingSpec eff_key = store.GetEffectiveKeyBinding(prog.mod_id, "anim:" + anim.id, anim.hotkey);

        ImGui::PushID(3000 + ai);
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const ImVec2 p1(p0.x + avail_w, p0.y + row_h);
        ImDrawList* dl = ImGui::GetWindowDrawList();

        dl->AddRectFilled(p0, p1, ToCol32(palette_.row_card_bg), 9.0f * s);
        dl->AddRect(p0, p1, ToCol32(palette_.row_card_border), 9.0f * s, 0, 1.0f);

        const float cy = p0.y + row_h * 0.5f;
        float x = p0.x + 14.0f * s;
        const bool is_playing = store.IsAnimationPlaying(prog.mod_id, ai);

        const std::string& anim_lbl = ResolveModLabel(anim.label, &anim.label_i18n);
        char lbl[192];
        if (anim.HasCurveTracks()) {
            std::snprintf(lbl, sizeof(lbl), L("%s  [曲线×%zu%s · %s]", "%s  [Curves×%zu%s · %s]"),
                          anim_lbl.c_str(), anim.tracks.size(),
                          anim.loop ? L(" · 循环", " · Loop") : "",
                          is_playing ? L("运行中", "Playing") : L("已停止", "Stopped"));
        } else {
            std::snprintf(lbl, sizeof(lbl), "%s  [%s%s]", anim_lbl.c_str(), AnimModeLabel(anim.mode),
                          anim.loop ? L(" · 循环", " · Loop") : "");
        }
        const ImVec2 lts = ImGui::CalcTextSize(lbl);
        dl->AddText(ImVec2(x, cy - lts.y * 0.5f), ToCol32(palette_.text_primary), lbl);

        // Right controls: HotkeyPill + Play + Stop
        const float btn_w = 58.0f * s;
        const float btn_h = 28.0f * s;
        float rx = p1.x - 12.0f * s - btn_w;

        ImGui::SetCursorScreenPos(ImVec2(rx, cy - btn_h * 0.5f));
        if (DrawGlassButton(
                "##AnimStop", L("停止", "Stop"), ImVec2(btn_w, btn_h), 7.0f * s,
                ToCol32(palette_.pill_btn_idle_bg), ToCol32(palette_.pill_btn_hover_bg),
                ToCol32(palette_.pill_btn_active_bg), ToCol32(UeColor(1.0f, 1.0f, 1.0f, 0.16f)),
                ToCol32(palette_.text_primary))) {
            out_events.push_back({UiPanelEvent::Kind::StopAnim, prog.mod_id, ai, 0, 0.0, {}, {}});
        }

        rx -= (6.0f * s + btn_w);
        ImGui::SetCursorScreenPos(ImVec2(rx, cy - btn_h * 0.5f));
        if (DrawGlassButton(
                "##AnimPlay", L("播放", "Play"), ImVec2(btn_w, btn_h), 7.0f * s,
                ToCol32(palette_.tab_selected_bg), ToCol32(palette_.pill_btn_active_bg),
                ToCol32(palette_.pill_btn_active_bg), ToCol32(palette_.tab_selected_border),
                ToCol32(palette_.text_primary))) {
            out_events.push_back({UiPanelEvent::Kind::PlayAnim, prog.mod_id, ai, 0, 0.0, {}, {}});
        }

        if (eff_key.IsBound()) {
            const ImVec2 kts = ImGui::CalcTextSize(eff_key.display_name.c_str());
            const float kw = kts.x + 14.0f * s;
            const float kh = 20.0f * s;
            rx -= (10.0f * s + kw);
            DrawHotkeyPillAt(dl, ImVec2(rx, cy - kh * 0.5f), ImVec2(rx + kw, cy + kh * 0.5f),
                             eff_key.display_name, 5.0f * s, palette_);
        }

        ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y + 8.0f * s));
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
        ImGui::PopID();
    }
    ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
}

void SpfModHubPanel::RenderPhysicsAndControls(
    const ModProgram& prog,
    const ModRuntimeState& st,
    const SectionAppearanceState& app_state,
    SpfResourceManager& resources,
    const ExprEvalContext& /*env_ctx*/,
    float s,
    std::vector<UiPanelEvent>& out_events) {
    std::unordered_set<int> covered;
    for (const auto& g : prog.toggle_groups) covered.insert(g.param_index);
    for (const auto& m : prog.morph_bindings) covered.insert(m.param_index);

    bool has_public_params = false;
    for (size_t pi = 0; pi < prog.parameters.size(); ++pi) {
        if (prog.parameters[pi].is_public && covered.count(static_cast<int>(pi)) == 0) {
            has_public_params = true;
            break;
        }
    }
    bool has_public_actions = false;
    for (const auto& a : prog.actions) {
        if (a.is_public) { has_public_actions = true; break; }
    }

    const float avail_w = ImGui::GetContentRegionAvail().x;
    ImDrawList* dl = ImGui::GetWindowDrawList();

    // 1) Declarative public presets/actions (horizontal pill row) + public parameters
    if (has_public_params || has_public_actions) {
        RenderSectionHeader(L("参数与预设", "Parameters & Presets"), "fx", resources, s);
        ResolvedIconInfo reset_icon_copy;
        const ResolvedIconInfo* reset_icon = nullptr;
        if (const auto* ri = resources.AcquireIcon("reset", prog.mod_dir, active_store_gen_)) {
            reset_icon_copy = *ri;
            reset_icon = &reset_icon_copy;
        }

        if (has_public_actions) {
            float cur_x = 0.0f;
            const float gap = 8.0f * s;
            const float bh = 30.0f * s;
            for (size_t ai = 0; ai < prog.actions.size(); ++ai) {
                if (!prog.actions[ai].is_public) continue;
                bool act_was_auto = false;
                const std::string& act_lbl = ResolveModLabel(prog.actions[ai].label, &prog.actions[ai].label_i18n, &act_was_auto);
                const float bw = std::max(108.0f * s, ImGui::CalcTextSize(act_lbl.c_str()).x + 26.0f * s);
                if (cur_x > 0.0f && cur_x + bw <= avail_w) {
                    ImGui::SameLine(0.0f, gap);
                } else if (cur_x > 0.0f) {
                    cur_x = 0.0f;
                }
                ImGui::PushID(7000 + static_cast<int>(ai));
                if (DrawGlassButton(
                        "##PubAction", act_lbl.c_str(), ImVec2(bw, bh), 7.0f * s,
                        ToCol32(palette_.tab_selected_bg), ToCol32(palette_.pill_btn_active_bg),
                        ToCol32(palette_.pill_btn_active_bg), ToCol32(palette_.tab_selected_border),
                        ToCol32(palette_.text_primary))) {
                    ClearOptimisticParamsForMod(prog.mod_id);
                    UiPanelEvent ev{UiPanelEvent::Kind::ExecuteAction, prog.mod_id, static_cast<int>(ai), 0, 0.0, {}, {}};
                    ev.sequence = NextEventSequence();
                    out_events.push_back(std::move(ev));
                }
                if (act_was_auto && ImGui::IsItemHovered()) {
                    char tip[256];
                    std::snprintf(tip, sizeof(tip), L("原文: %s", "Original: %s"), prog.actions[ai].label.c_str());
                    ShowWrappedTooltip(tip, s);
                }
                ImGui::PopID();
                cur_x += bw + gap;
            }
            ImGui::Dummy(ImVec2(0.0f, 8.0f * s));
        }

        for (size_t pi = 0; pi < prog.parameters.size(); ++pi) {
            if (pi >= st.configured.size() || pi >= st.effective.size() || pi >= st.has_anim_sample.size()) {
                break;
            }
            const auto& p = prog.parameters[pi];
            if (!p.is_public || covered.count(static_cast<int>(pi)) > 0) continue;

            bool p_was_auto = false;
            const std::string& p_lbl = ResolveModLabel(p.label, &p.label_i18n, &p_was_auto);
            const std::string& p_desc = ResolveModLabel(p.description, &p.description_i18n);

            const float row_h = 48.0f * s;
            ImGui::PushID(6000 + static_cast<int>(pi));
            const ImVec2 p0 = ImGui::GetCursorScreenPos();
            const ImVec2 p1(p0.x + avail_w, p0.y + row_h);
            const float cy = p0.y + row_h * 0.5f;

            if (p.type == ParamType::Bool && !p.is_derived) {
                const bool on = std::fabs(st.configured[pi]) >= 1e-6;
                const bool clicked = ImGui::InvisibleButton("##ParamBoolRow", ImVec2(avail_w, row_h));
                const bool hovered = ImGui::IsItemHovered();
                ImVec4 bg = on ? palette_.state1_bg : palette_.row_card_bg;
                if (hovered) { bg.x = std::min(1.0f, bg.x + 0.05f); bg.y = std::min(1.0f, bg.y + 0.05f); bg.z = std::min(1.0f, bg.z + 0.05f); }
                dl->AddRectFilled(p0, p1, ToCol32(bg), 9.0f * s);
                dl->AddRect(p0, p1, ToCol32(on ? palette_.state1_border : palette_.row_card_border), 9.0f * s, 0, 1.2f);

                const float dr = 4.0f * s;
                dl->AddCircleFilled(ImVec2(p0.x + 14.0f * s + dr, cy), dr,
                                    ToCol32(on ? palette_.scene_dot_green : palette_.state0_accent));
                const char* btxt = on ? L("已启用", "Enabled") : L("已关闭", "Disabled");
                const ImVec2 bts = ImGui::CalcTextSize(btxt);
                const float bw = std::max(66.0f * s, bts.x + 20.0f * s);
                const float bh = 26.0f * s;
                const ImVec2 bp0(p1.x - 14.0f * s - bw, cy - bh * 0.5f);
                const ImVec2 lts = ImGui::CalcTextSize(p_lbl.c_str());
                dl->PushClipRect(ImVec2(p0.x + 32.0f * s, p0.y + 4.0f * s), ImVec2(bp0.x - 8.0f * s, p1.y - 4.0f * s), true);
                dl->AddText(ImVec2(p0.x + 32.0f * s, cy - lts.y * 0.5f), ToCol32(palette_.text_primary), p_lbl.c_str());
                dl->PopClipRect();

                dl->AddRectFilled(bp0, ImVec2(bp0.x + bw, bp0.y + bh),
                                  ToCol32(on ? palette_.state1_badge_bg : palette_.state0_badge_bg), 6.0f * s);
                dl->AddRect(bp0, ImVec2(bp0.x + bw, bp0.y + bh), ToCol32(palette_.pill_outline), 6.0f * s, 0, 1.0f);
                dl->AddText(ImVec2(bp0.x + (bw - bts.x) * 0.5f, cy - bts.y * 0.5f), ToCol32(palette_.text_primary), btxt);

                if (hovered && (!p_desc.empty() || p_was_auto)) {
                    ImGui::BeginTooltip();
                    ImGui::PushTextWrapPos(std::max(280.0f, 380.0f * s));
                    if (!p_desc.empty()) ImGui::TextUnformatted(p_desc.c_str());
                    if (p_was_auto) ImGui::TextDisabled(L("原文: %s", "Original: %s"), p.label.c_str());
                    ImGui::PopTextWrapPos();
                    ImGui::EndTooltip();
                }

                if (clicked) {
                    UiPanelEvent ev{UiPanelEvent::Kind::SetParameterValue, prog.mod_id,
                                    static_cast<int>(pi), 0, on ? 0.0 : 1.0, {}, {}};
                    ev.sequence = NextEventSequence();
                    out_events.push_back(std::move(ev));
                }
            } else if (!p.is_derived) {
                dl->AddRectFilled(p0, p1, ToCol32(palette_.row_card_bg), 9.0f * s);
                dl->AddRect(p0, p1, ToCol32(palette_.row_card_border), 9.0f * s, 0, 1.0f);

                float x = p0.x + 14.0f * s;
                const float name_w = 186.0f * s;
                const ImVec2 lts = ImGui::CalcTextSize(p_lbl.c_str());
                dl->PushClipRect(ImVec2(x, p0.y + 4.0f * s), ImVec2(x + name_w, p1.y - 4.0f * s), true);
                dl->AddText(ImVec2(x, cy - lts.y * 0.5f), ToCol32(palette_.text_primary), p_lbl.c_str());
                dl->PopClipRect();
                x += name_w + 8.0f * s;

                const float rst_sz = 28.0f * s;
                const float val_w = 48.0f * s;
                const float sw = std::max(80.0f * s, (p1.x - 14.0f * s - rst_sz - 10.0f * s - val_w - 10.0f * s) - x);
                const std::string opt_key = prog.mod_id + "|" + std::to_string(pi);
                float val = static_cast<float>(st.configured[pi]);
                if (auto oit = optimistic_params_.find(opt_key); oit != optimistic_params_.end()) {
                    val = oit->second.value;
                }
                const float vmin = static_cast<float>(p.has_ui_min ? p.ui_min : (p.has_min ? p.min_value : 0.0));
                const float vmax = static_cast<float>(p.has_ui_max ? p.ui_max : (p.has_max ? p.max_value : std::max(1.0, p.default_value)));
                const float step = (p.type == ParamType::Int) ? 1.0f : 0.0f;

                ImGui::SetCursorScreenPos(ImVec2(x, cy - 15.0f * s));
                bool slider_active = false;
                if (DrawModHubSlider("##ParamSlider", &val, vmin, vmax, sw, 30.0f * s, s, &slider_active, step)) {
                    const uint64_t seq = NextEventSequence();
                    optimistic_params_[opt_key] = {val, seq, snapshot_revision_, slider_active};
                    UiPanelEvent ev{UiPanelEvent::Kind::SetParameterValue, prog.mod_id,
                                    static_cast<int>(pi), 0, val, {}, {}};
                    ev.sequence = seq;
                    out_events.push_back(std::move(ev));
                } else if (auto oit = optimistic_params_.find(opt_key); oit != optimistic_params_.end()) {
                    oit->second.dragging = slider_active;
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::BeginTooltip();
                    ImGui::PushTextWrapPos(std::max(280.0f, 380.0f * s));
                    ImGui::Text("%s (%s)", p_lbl.c_str(), p.variable.c_str());
                    if (p_was_auto) ImGui::TextDisabled(L("原文: %s", "Original: %s"), p.label.c_str());
                    ImGui::TextDisabled(L("设定值: %.3f  |  生效值: %.3f", "Configured: %.3f  |  Effective: %.3f"),
                                        st.configured[pi], st.effective[pi]);
                    if (st.has_anim_sample[pi]) {
                        ImGui::TextColored(palette_.warn_amber, "%s",
                                           L("驱动源: 动画通道覆盖中 (拖动可接管)",
                                             "Source: Overridden by animation curve (drag to take control)"));
                    }
                    if (!p_desc.empty()) ImGui::TextUnformatted(p_desc.c_str());
                    ImGui::PopTextWrapPos();
                    ImGui::EndTooltip();
                }

                char vbuf[24];
                if (p.type == ParamType::Int) {
                    std::snprintf(vbuf, sizeof(vbuf), "%d", static_cast<int>(std::round(val)));
                } else {
                    std::snprintf(vbuf, sizeof(vbuf), "%.2f", val);
                }
                const ImVec2 vts = ImGui::CalcTextSize(vbuf);
                dl->AddText(ImVec2(x + sw + 10.0f * s + val_w - vts.x, cy - vts.y * 0.5f),
                            ToCol32(palette_.text_secondary), vbuf);

                const ImVec2 rpos(p1.x - 14.0f * s - rst_sz, cy - rst_sz * 0.5f);
                ImGui::SetCursorScreenPos(rpos);
                const bool rc = ImGui::InvisibleButton("##ParamReset", ImVec2(rst_sz, rst_sz));
                const bool rh = ImGui::IsItemHovered();
                dl->AddRectFilled(rpos, ImVec2(rpos.x + rst_sz, rpos.y + rst_sz),
                                  ToCol32(rh ? palette_.tab_hover_bg : palette_.pill_dark_bg), 6.0f * s);
                dl->AddRect(rpos, ImVec2(rpos.x + rst_sz, rpos.y + rst_sz), ToCol32(palette_.pill_outline), 6.0f * s);
                const float ric_s = 15.0f * s;
                DrawIconAt(dl, reset_icon, ImVec2(rpos.x + (rst_sz - ric_s) * 0.5f, rpos.y + (rst_sz - ric_s) * 0.5f),
                           ric_s, "R", ToCol32(palette_.icon_tint));
                if (rc) {
                    const uint64_t seq = NextEventSequence();
                    const float def_v = static_cast<float>(p.default_value);
                    optimistic_params_[opt_key] = {def_v, seq, snapshot_revision_, false};
                    UiPanelEvent ev{UiPanelEvent::Kind::SetParameterValue, prog.mod_id,
                                    static_cast<int>(pi), 0, p.default_value, {}, {}};
                    ev.sequence = seq;
                    out_events.push_back(std::move(ev));
                }
            } else {
                dl->AddRectFilled(p0, p1, ToCol32(palette_.row_card_bg), 9.0f * s);
                dl->AddRect(p0, p1, ToCol32(palette_.row_card_border), 9.0f * s, 0, 1.0f);
                char rbuf[128];
                std::snprintf(rbuf, sizeof(rbuf), "%s: %.3f (%s)", p_lbl.c_str(), st.effective[pi],
                              L("派生", "Derived"));
                const ImVec2 rts = ImGui::CalcTextSize(rbuf);
                dl->AddText(ImVec2(p0.x + 14.0f * s, cy - rts.y * 0.5f), ToCol32(palette_.text_secondary), rbuf);
            }

            ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y + 8.0f * s));
            ImGui::Dummy(ImVec2(0.0f, 0.0f));
            ImGui::PopID();
        }
        ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
    }

    // 2) Physics layers / MaterialOverrides / Native Physics Profiles / 3D Interact Zones / Attachments summary
    const bool has_extra = !prog.physics_layers.empty() || !prog.physics_profiles.empty() ||
                           !prog.interacts.empty() || !prog.attachments.empty() || !prog.material_overrides.empty();
    if (!has_extra) return;

    std::string detail_summary;
    auto add_part = [&](const char* name, size_t cnt) {
        if (cnt == 0) return;
        if (!detail_summary.empty()) detail_summary += " · ";
        detail_summary += name;
        detail_summary += "×" + std::to_string(cnt);
    };
    add_part(L("物理", "Physics"), prog.physics_layers.size() + prog.physics_profiles.size());
    add_part(L("材质", "Materials"), prog.material_overrides.size());
    add_part(L("挂件", "Attachments"), prog.attachments.size());
    add_part(L("交互", "Interact"), prog.interacts.size());

    const std::string drawer_lbl =
        std::string(show_rules_details_ ? L("▾ 收起绑定与规则详情 (", "▾ Hide Bindings & Rules (")
                                        : L("▸ 绑定与规则详情 (", "▸ Bindings & Rules (")) +
        detail_summary + ")";
    if (DrawGlassButton(
            "##ToggleRulesDetails", drawer_lbl.c_str(), ImVec2(avail_w, 26.0f * s), 6.0f * s,
            ToCol32(palette_.pill_dark_bg), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
            ToCol32(palette_.row_card_border), ToCol32(palette_.text_secondary))) {
        show_rules_details_ = !show_rules_details_;
    }
    if (!show_rules_details_) return;
    ImGui::Dummy(ImVec2(0.0f, 6.0f * s));

    auto draw_status_row = [&](int uid, const ResolvedIconInfo* ic, const char* ic_tag,
                               const std::string& left_txt, const std::string& badge_txt, bool active_flag) {
        const float rh = 42.0f * s;
        ImGui::PushID(uid);
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const ImVec2 p1(p0.x + avail_w, p0.y + rh);
        const float cy = p0.y + rh * 0.5f;

        dl->AddRectFilled(p0, p1, ToCol32(palette_.row_card_bg), 8.0f * s);
        dl->AddRect(p0, p1, ToCol32(active_flag ? palette_.row_card_border : palette_.tab_idle_border), 8.0f * s, 0, 1.0f);

        float x = p0.x + 14.0f * s;
        const float dr = 3.5f * s;
        dl->AddCircleFilled(ImVec2(x + dr, cy), dr,
                            ToCol32(active_flag ? palette_.scene_dot_green : palette_.state0_accent));
        x += dr * 2.0f + 10.0f * s;

        if (ic || (ic_tag && ic_tag[0] != '\0')) {
            const float isz = 18.0f * s;
            DrawIconAt(dl, ic, ImVec2(x, cy - isz * 0.5f), isz, ic_tag ? ic_tag : "FX", ToCol32(palette_.icon_tint));
            x += isz + 10.0f * s;
        }
        const ImVec2 lts = ImGui::CalcTextSize(left_txt.c_str());
        dl->AddText(ImVec2(x, cy - lts.y * 0.5f), ToCol32(palette_.text_primary), left_txt.c_str());

        const ImVec2 bts = ImGui::CalcTextSize(badge_txt.c_str());
        const float bw = bts.x + 18.0f * s;
        const float bh = 22.0f * s;
        const ImVec2 bp0(p1.x - 12.0f * s - bw, cy - bh * 0.5f);
        dl->AddRectFilled(bp0, ImVec2(bp0.x + bw, bp0.y + bh),
                          ToCol32(active_flag ? palette_.state1_badge_bg : palette_.state0_badge_bg), 6.0f * s);
        dl->AddRect(bp0, ImVec2(bp0.x + bw, bp0.y + bh), ToCol32(palette_.pill_outline), 6.0f * s, 0, 1.0f);
        dl->AddText(ImVec2(bp0.x + (bw - bts.x) * 0.5f, cy - bts.y * 0.5f),
                    ToCol32(palette_.text_secondary), badge_txt.c_str());

        ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y + 6.0f * s));
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
        ImGui::PopID();
    };

    for (size_t i = 0; i < prog.physics_layers.size(); ++i) {
        const auto& pl = prog.physics_layers[i];
        const auto it = app_state.physics_enabled.find(pl.id);
        const bool active = (it == app_state.physics_enabled.end()) ? true : it->second;
        draw_status_row(4000 + static_cast<int>(i), resources.AcquireIcon("fx", prog.mod_dir, active_store_gen_), "fx",
                        pl.id + "  [" + PhysicsPhaseLabel(pl.phase) + "]",
                        active ? L("AnimChain 激活", "AnimChain Active") : L("条件暂停", "Paused by Condition"), active);
    }
    for (size_t i = 0; i < prog.physics_profiles.size(); ++i) {
        const auto& pp = prog.physics_profiles[i];
        const char* bk = (pp.backend == PhysicsBackendKind::AnimDynamics)
                             ? "UE AnimDynamics"
                             : (pp.backend == PhysicsBackendKind::RigidBody ? "UE Chaos RBAN" : "UE KawaiiPhysics");
        draw_status_row(4500 + static_cast<int>(i), resources.AcquireIcon("chest", prog.mod_dir, active_store_gen_), "chest",
                        std::string(L("原生物理配置: ", "Native Physics Profile: ")) + pp.id, bk, true);
    }
    for (size_t i = 0; i < prog.interacts.size(); ++i) {
        const auto& ic = prog.interacts[i];
        char buf[128];
        std::snprintf(buf, sizeof(buf), L("3D 交互热区: %s  (骨骼 %s · 半径 %.1f)", "3D Interact Zone: %s  (Bone %s · Radius %.1f)"),
                      ic.id.c_str(), ic.bone.c_str(), ic.radius);
        char pbuf[32];
        std::snprintf(pbuf, sizeof(pbuf), "P%d", ic.priority);
        draw_status_row(4800 + static_cast<int>(i), resources.AcquireIcon("chest", prog.mod_dir, active_store_gen_), "chest",
                        buf, pbuf, true);
    }
    for (size_t i = 0; i < prog.attachments.size(); ++i) {
        const auto& at = prog.attachments[i];
        const auto it = app_state.attachment_visible.find(at.id);
        const bool vis = (it == app_state.attachment_visible.end()) ? true : it->second;
        const std::string& at_lbl = ResolveModLabel(at.label, &at.label_i18n);
        std::string desc = at_lbl + "  (" + L("挂点: ", "Bone: ") + (at.mount_bone.empty() ? "Root" : at.mount_bone) +
                           (!at.niagara_path.empty() ? " · Niagara" : "") +
                           (at.copy_pose ? " · CopyPose" : "") + ")";
        draw_status_row(5000 + static_cast<int>(i), resources.AcquireIcon(at.icon, prog.mod_dir, active_store_gen_), at.icon.c_str(),
                        desc, vis ? L("显示中", "Visible") : L("隐藏", "Hidden"), vis);
    }
    for (size_t i = 0; i < prog.material_overrides.size(); ++i) {
        const auto& mo = prog.material_overrides[i];
        char buf[192];
        std::snprintf(buf, sizeof(buf),
                      L("材质覆写: %s (%s · 标量×%zu 向量×%zu 贴图×%zu%s%s)",
                        "Material Override: %s (%s · Scalar×%zu Vector×%zu Tex×%zu%s%s)"),
                      mo.id.empty() ? mo.section_id.c_str() : mo.id.c_str(),
                      mo.all_slots ? L("全部匹配槽", "All Matching Slots") : ("Slot " + std::to_string(mo.slot_index)).c_str(),
                      mo.scalars.size(), mo.vectors.size(), mo.textures.size(),
                      mo.has_opacity ? L(" · 透明度", " · Opacity") : "",
                      mo.material_ue_path.empty() ? "" : L(" · 换材质", " · Swap Mat"));
        draw_status_row(5200 + static_cast<int>(i), resources.AcquireIcon("fx", prog.mod_dir, active_store_gen_), "fx",
                        buf, mo.scope == RuleScope::Global ? L("全局生效", "Global Scope") : L("角色生效", "Character Scope"), true);
    }
}

void SpfModHubPanel::RenderPhysicsDiagnosticsCard(
    const std::vector<PhysicsComponentDiagnostic>& diags,
    const GameProfileConfig* game_profile,
    SpfResourceManager& resources,
    float s) {
    RenderSectionHeader(L("实时物理状态", "Live Physics Status"), "fx", resources, s);
    const float avail_w = ImGui::GetContentRegionAvail().x;
    ImDrawList* dl = ImGui::GetWindowDrawList();

    if (diags.empty()) {
        ImGui::TextColored(palette_.text_muted, "%s",
            L("当前场景没有匹配此物理规则的骨骼。", "No active scene skeletons match this physics rule."));
        return;
    }

    int idx = 0;
    for (const auto& d : diags) {
        const float rh = 44.0f * s;
        ImGui::PushID(11000 + idx++);
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const ImVec2 p1(p0.x + avail_w, p0.y + rh);
        const float cy = p0.y + rh * 0.5f;
        const bool active = (d.overridden_node_count > 0);

        dl->AddRectFilled(p0, p1, ToCol32(palette_.row_card_bg), 8.0f * s);
        dl->AddRect(p0, p1, ToCol32(active ? palette_.state1_border : palette_.row_card_border), 8.0f * s, 0, 1.0f);
        dl->AddCircleFilled(ImVec2(p0.x + 15.0f * s, cy), 3.5f * s,
                            ToCol32(active ? palette_.scene_dot_green : palette_.warn_amber));

        std::string bones_str;
        for (size_t bi = 0; bi < d.matched_bones.size() && bi < 4; ++bi) {
            if (bi > 0) bones_str += ", ";
            bones_str += d.matched_bones[bi];
        }
        const std::string friendly_nm = FormatFriendlyCharacterName({}, d.short_name, game_profile, english_);
        char left[224];
        std::snprintf(left, sizeof(left), L("%s [%s]  ·  骨骼: %s", "%s [%s]  ·  Bones: %s"),
                      friendly_nm.c_str(), EntitySourceLabel(d.source, lang_code_, ext_i18n_.get()),
                      bones_str.empty() ? "-" : bones_str.c_str());
        char badge[64];
        if (d.unlocked_excluded_cdo) {
            std::snprintf(badge, sizeof(badge), L("已解锁 CDO · %d 节点", "CDO Unlocked · %d Nodes"), d.overridden_node_count);
        } else if (active) {
            std::snprintf(badge, sizeof(badge), L("Kawaii ×%d 生效", "Kawaii ×%d Active"), d.overridden_node_count);
        } else {
            std::snprintf(badge, sizeof(badge), "%s", L("无匹配的物理节点", "No Matching Physics Nodes"));
        }
        const ImVec2 bts = ImGui::CalcTextSize(badge);
        const float bw = bts.x + 18.0f * s;
        const float bh = 22.0f * s;
        const ImVec2 bp0(p1.x - 12.0f * s - bw, cy - bh * 0.5f);

        dl->PushClipRect(ImVec2(p0.x + 28.0f * s, p0.y + 4.0f * s), ImVec2(bp0.x - 8.0f * s, p1.y - 4.0f * s), true);
        const ImVec2 lts = ImGui::CalcTextSize(left);
        dl->AddText(ImVec2(p0.x + 28.0f * s, cy - lts.y * 0.5f), ToCol32(palette_.text_primary), left);
        dl->PopClipRect();

        dl->AddRectFilled(bp0, ImVec2(bp0.x + bw, bp0.y + bh),
                          ToCol32(active ? palette_.state1_badge_bg : palette_.state0_badge_bg), 6.0f * s);
        dl->AddRect(bp0, ImVec2(bp0.x + bw, bp0.y + bh), ToCol32(palette_.pill_outline), 6.0f * s, 0, 1.0f);
        dl->AddText(ImVec2(bp0.x + (bw - bts.x) * 0.5f, cy - bts.y * 0.5f), ToCol32(palette_.text_primary), badge);

        ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y + 6.0f * s));
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
        ImGui::PopID();
    }
}

void SpfModHubPanel::RenderLiveMaterialEditorView(
    const LiveMaterialInspectorSnapshot& snap,
    const GameProfileConfig* game_profile,
    SpfResourceManager& resources,
    float s,
    std::vector<UiPanelEvent>& out_events) {
    RenderSectionHeader(L("材质槽与透明度", "Material Slots & Opacity"), "fx", resources, s);
    const float avail_w = ImGui::GetContentRegionAvail().x;
    ImDrawList* dl = ImGui::GetWindowDrawList();

    if (snap.inspected_component == 0 || snap.slots.empty()) {
        ImGui::TextWrapped("%s", L("请在左侧选择已加载的在场角色 Mod，或点击「刷新」读取其实时材质槽。",
                                   "Select an active character mod on the left, or click 'Refresh' to read its live material slots."));
        ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
        if (DrawGlassButton(
                "##ScanAllEmpty", L("刷新已加载 Mod 材质槽", "Refresh Material Slots"), ImVec2(156.0f * s, 26.0f * s), 6.0f * s,
                ToCol32(palette_.pill_dark_bg), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(palette_.pill_outline), ToCol32(palette_.text_primary))) {
            UiPanelEvent ev;
            ev.kind = UiPanelEvent::Kind::RefreshMaterialInspector;
            ev.mod_id = selected_mod_id_;
            ev.sub_index = 1;
            ev.comp_handle = 0;
            out_events.push_back(std::move(ev));
        }
        return;
    }

    // Reset per-component editor scratch buffers when switching meshes OR after full snapshot refresh/restore/preset apply
    if (live_mat_batch_comp_ != snap.inspected_component || live_mat_batch_inspect_seq_ != snap.inspect_seq) {
        const bool comp_changed = (live_mat_batch_comp_ != snap.inspected_component);
        live_mat_batch_comp_ = snap.inspected_component;
        live_mat_batch_inspect_seq_ = snap.inspect_seq;
        if (comp_changed) {
            live_mat_slot_expanded_.clear();
            live_mat_slot_selected_.clear();
            live_mat_batch_opacity_ = 1.0f;
        }
        live_mat_slot_translucent_.clear();
        live_mat_dyn_scalars_.clear();
        live_mat_dyn_scalar_unit_range_.clear();
        live_mat_dyn_vectors_.clear();
        optimistic_slot_opacities_.clear();
    }

    // 1) Compact Top Header: Character Name + 3 Clean Actions (Save Preset / Save INI / Reset)
    const std::string char_friendly =
        FormatFriendlyCharacterName(snap.inspected_asset_path, snap.inspected_short_name, game_profile, english_);
    const float tbh = 26.0f * s;
    const float gap = 6.0f * s;
    if (!snap.third_party_pak_name.empty()) {
        ImGui::TextColored(palette_.text_primary, L("%s · %zu 槽", "%s · %zu Slots"), char_friendly.c_str(), snap.slots.size());
        ImGui::SameLine(0.0f, 8.0f * s);
        ImGui::TextColored(palette_.text_muted, "[Pak: %s]", snap.third_party_pak_name.c_str());
    } else {
        ImGui::TextColored(palette_.text_primary, L("%s · %zu 槽", "%s · %zu Slots"), char_friendly.c_str(), snap.slots.size());
    }
    if (!snap.status_msg.empty() &&
        snap.status_msg.find("已读取 ") != 0 &&
        snap.status_msg.find("Loaded ") != 0) {
        ImGui::TextColored(palette_.state1_accent, "%s", snap.status_msg.c_str());
    }
    ImGui::Dummy(ImVec2(0.0f, 4.0f * s));

    const char* cap_lbl = L("存为预设", "Save Preset");
    const float cap_w = std::max(76.0f * s, ImGui::CalcTextSize(cap_lbl).x + 18.0f * s);
    if (DrawGlassButton(
            "##QuickCapPreset", cap_lbl, ImVec2(cap_w, tbh), 6.0f * s,
            ToCol32(palette_.state1_bg), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
            ToCol32(palette_.state1_border), ToCol32(palette_.text_primary))) {
        UiPanelEvent ev;
        ev.kind = UiPanelEvent::Kind::CaptureLiveMeshPreset;
        ev.comp_handle = snap.inspected_component;
        ev.binding_id = snap.inspected_asset_path;
        ev.mod_id = preset_label_buf_;
        out_events.push_back(std::move(ev));
        preset_label_buf_[0] = '\0';
    }
    ImGui::SameLine(0.0f, gap);
    const char* save_lbl = snap.has_saved_custom_profile ? L("更新保存", "Update INI") : L("保存配置", "Save Config");
    const float save_w = std::max(82.0f * s, ImGui::CalcTextSize(save_lbl).x + 18.0f * s);
    if (DrawGlassButton(
            "##MatSaveIni", save_lbl,
            ImVec2(save_w, tbh), 6.0f * s,
            ToCol32(palette_.tab_selected_bg), ToCol32(palette_.pill_btn_active_bg),
            ToCol32(palette_.pill_btn_active_bg), ToCol32(palette_.tab_selected_border),
            ToCol32(palette_.text_primary))) {
        UiPanelEvent ev;
        ev.kind = UiPanelEvent::Kind::SaveLiveMaterialPresetIni;
        ev.comp_handle = snap.inspected_component;
        ev.binding_id = snap.inspected_asset_path;
        ev.mod_id = snap.inspected_short_name;
        out_events.push_back(std::move(ev));
    }
    ImGui::SameLine(0.0f, gap);
    const char* rst_all_lbl = L("全部还原", "Restore All");
    const float rst_all_w = std::max(74.0f * s, ImGui::CalcTextSize(rst_all_lbl).x + 18.0f * s);
    if (DrawGlassButton(
            "##MatRestoreAll", rst_all_lbl, ImVec2(rst_all_w, tbh), 6.0f * s,
            ToCol32(palette_.pill_dark_bg), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
            ToCol32(palette_.pill_outline), ToCol32(palette_.text_secondary))) {
        UiPanelEvent ev;
        ev.kind = UiPanelEvent::Kind::RestoreLiveMaterialSlot;
        ev.comp_handle = snap.inspected_component;
        ev.index = -1;
        ev.sub_index = live_mat_sync_same_asset_ ? 2 : 0;
        ev.binding_id = snap.inspected_asset_path;
        ev.sequence = NextEventSequence();
        out_events.push_back(std::move(ev));
        live_mat_batch_opacity_ = 1.0f;
        optimistic_slot_opacities_.clear();
        live_mat_dyn_scalars_.clear();
        live_mat_dyn_scalar_unit_range_.clear();
        live_mat_dyn_vectors_.clear();
    }
    ImGui::SameLine(0.0f, gap);
    const bool only_mod = (live_mat_slot_filter_ == 1);
    const char* mod_flt_lbl = only_mod ? L("仅已改*", "Edited*") : L("仅已改", "Edited");
    const float mod_flt_w = std::max(64.0f * s, ImGui::CalcTextSize(mod_flt_lbl).x + 16.0f * s);
    if (DrawGlassButton(
            "##SlOnlyMod", mod_flt_lbl, ImVec2(mod_flt_w, tbh), 6.0f * s,
            ToCol32(only_mod ? palette_.tab_selected_bg : palette_.pill_dark_bg),
            ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
            ToCol32(only_mod ? palette_.tab_selected_border : palette_.pill_outline),
            ToCol32(only_mod ? palette_.text_primary : palette_.text_secondary))) {
        live_mat_slot_filter_ = only_mod ? 0 : 1;
    }
    ImGui::SameLine(0.0f, gap);
    const float search_w = std::max(90.0f * s, ImGui::GetContentRegionAvail().x);
    ImGui::SetNextItemWidth(search_w);
    ImGui::InputTextWithHint("##SlSearch", L("搜槽名...", "Filter slots..."), live_mat_slot_search_buf_, sizeof(live_mat_slot_search_buf_));
    ImGui::Dummy(ImVec2(0.0f, 6.0f * s));

    // 2) Presets Strip (ONLY shown when presets exist — zero clutter when empty!)
    if (!snap.presets.empty()) {
        ImGui::TextColored(palette_.text_muted, "%s", L("预设:", "Presets:"));
        ImGui::SameLine(0.0f, 6.0f * s);
        float row_x = 40.0f * s;
        const float max_row_w = std::max(200.0f * s, avail_w - 8.0f * s);
        for (int pi = 0; pi < static_cast<int>(snap.presets.size()); ++pi) {
            const auto& pr = snap.presets[static_cast<size_t>(pi)];
            const std::string& pl = ResolveRawModLabel(pr.label);
            const float pw = std::max(60.0f * s, ImGui::CalcTextSize(pl.c_str()).x + 14.0f * s);
            const float del_w = 18.0f * s;
            const float tot_w = pw + del_w + 4.0f * s;
            if (pi > 0 && row_x + tot_w < max_row_w) {
                ImGui::SameLine(0.0f, 5.0f * s);
            } else if (pi > 0) {
                row_x = 0.0f;
            }
            ImGui::PushID(11100 + pi);
            if (DrawGlassButton(
                    "##ApplyPr", pl.c_str(), ImVec2(pw, 22.0f * s), 6.0f * s,
                    ToCol32(pr.from_author_capture ? palette_.state1_bg : palette_.pill_btn_idle_bg),
                    ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                    ToCol32(pr.from_author_capture ? palette_.state1_border : palette_.pill_outline),
                    ToCol32(palette_.text_primary))) {
                optimistic_slot_opacities_.clear();
                UiPanelEvent ev;
                ev.kind = UiPanelEvent::Kind::ApplyLiveMeshPreset;
                ev.comp_handle = snap.inspected_component;
                ev.binding_id = snap.inspected_asset_path;
                ev.index = pi;
                ev.sub_index = live_mat_sync_same_asset_ ? 2 : 0;
                ev.sequence = NextEventSequence();
                out_events.push_back(std::move(ev));
            }
            ImGui::SameLine(0.0f, 2.0f * s);
            if (DrawGlassButton(
                    "##DelPr", "×", ImVec2(del_w, 22.0f * s), 5.0f * s,
                    ToCol32(palette_.pill_dark_bg), ToCol32(palette_.close_hover_bg), ToCol32(palette_.state2_bg),
                    ToCol32(palette_.pill_outline), ToCol32(palette_.text_secondary))) {
                UiPanelEvent ev;
                ev.kind = UiPanelEvent::Kind::DeleteLiveMeshPreset;
                ev.binding_id = snap.inspected_asset_path;
                ev.index = pi;
                out_events.push_back(std::move(ev));
            }
            ImGui::PopID();
            row_x += tot_w + 5.0f * s;
        }
        ImGui::SameLine(0.0f, 8.0f * s);
        const bool rec_pr = (shortcut_capture_.Listening() && capture_target_ == ShortcutCaptureTarget::PresetCycleKey);
        const std::string pr_key_lbl = rec_pr
            ? std::string(L("按键...", "Press key..."))
            : (std::string(L("切换键:", "Cycle Key:")) +
               (snap.preset_cycle_key.IsBound() ? snap.preset_cycle_key.display_name : std::string(L("无", "None"))));
        const float prk_w = std::max(72.0f * s, ImGui::CalcTextSize(pr_key_lbl.c_str()).x + 14.0f * s);
        if (DrawGlassButton(
                "##RecPresetKey", pr_key_lbl.c_str(), ImVec2(prk_w, 22.0f * s), 6.0f * s,
                ToCol32(rec_pr ? palette_.state2_bg : palette_.pill_dark_bg),
                ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(rec_pr ? palette_.state2_border : palette_.pill_outline),
                ToCol32(rec_pr ? palette_.state2_accent : palette_.text_secondary))) {
            if (rec_pr) {
                shortcut_capture_.Cancel();
                capture_target_ = ShortcutCaptureTarget::None;
            } else {
                capture_target_ = ShortcutCaptureTarget::PresetCycleKey;
                capture_asset_path_ = snap.inspected_asset_path;
                shortcut_capture_.Start();
            }
        }
        ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
    }

    const std::string slot_q = TrimCopy(live_mat_slot_search_buf_);

    // 3) Clean Single-Row Slot Cards: [Show/Hide]  Slot N · Name  [OpacitySlider] 100%  [Reset]
    for (const auto& sl : snap.slots) {
        const uint64_t op_key =
            (static_cast<uint64_t>(snap.inspected_component) << 16) ^
            static_cast<uint64_t>(sl.slot_index & 0xFFFF);
        float op_val = sl.opacity;
        if (auto oit = optimistic_slot_opacities_.find(op_key); oit != optimistic_slot_opacities_.end()) {
            op_val = oit->second.value;
        }
        const bool is_modified = (!sl.visible || sl.has_spf_override || op_val < 0.999f);
        if (live_mat_slot_filter_ == 1 && !is_modified) continue;
        if (!slot_q.empty() &&
            !ContainsIgnoreCase(sl.slot_name, slot_q) &&
            !ContainsIgnoreCase(sl.material_name, slot_q)) {
            continue;
        }

        ImGui::PushID(12000 + sl.slot_index);
        bool& expanded = live_mat_slot_expanded_[sl.slot_index];
        auto trans_it = live_mat_slot_translucent_.find(sl.slot_index);
        if (trans_it == live_mat_slot_translucent_.end()) {
            live_mat_slot_translucent_[sl.slot_index] =
                sl.translucent_swapped || !EqualsIgnoreCase(sl.blend_mode, "Translucent");
            trans_it = live_mat_slot_translucent_.find(sl.slot_index);
        }
        bool& use_translucent = trans_it->second;

        const float row_h = 42.0f * s;
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const ImVec2 p1(p0.x + avail_w, p0.y + row_h);
        const float cy = p0.y + row_h * 0.5f;
        const float btn_h = 24.0f * s;

        dl->AddRectFilled(p0, p1, ToCol32(palette_.row_card_bg), 8.0f * s);
        dl->AddRect(p0, p1,
                    ToCol32(is_modified ? palette_.state1_border : palette_.row_card_border),
                    8.0f * s, 0, is_modified ? 1.25f : 1.0f);

        float lx = p0.x + 8.0f * s;
        if (live_mat_show_advanced_) {
            ImGui::SetCursorScreenPos(ImVec2(lx, cy - 10.0f * s));
            bool chk = live_mat_slot_selected_[sl.slot_index];
            if (ImGui::Checkbox("##SlSel", &chk)) {
                live_mat_slot_selected_[sl.slot_index] = chk;
            }
            lx += 24.0f * s;
        }

        const char* vis_lbl = sl.visible ? L("显示", "Show") : L("隐藏", "Hide");
        const float vis_w = std::max(44.0f * s, ImGui::CalcTextSize(vis_lbl).x + 14.0f * s);
        ImGui::SetCursorScreenPos(ImVec2(lx, cy - btn_h * 0.5f));
        if (DrawGlassButton(
                "##SlVis", vis_lbl, ImVec2(vis_w, btn_h), 6.0f * s,
                ToCol32(sl.visible ? palette_.state0_bg : palette_.state2_bg),
                ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(sl.visible ? palette_.pill_outline : palette_.state2_border),
                ToCol32(sl.visible ? palette_.text_primary : palette_.state2_accent))) {
            UiPanelEvent ev;
            ev.kind = UiPanelEvent::Kind::SetLiveMaterialSlotVisible;
            ev.comp_handle = snap.inspected_component;
            ev.index = sl.slot_index;
            ev.sub_index = (sl.visible ? 0 : 1) | (live_mat_sync_same_asset_ ? 2 : 0);
            ev.binding_id = snap.inspected_asset_path;
            out_events.push_back(std::move(ev));
        }
        lx += vis_w + 8.0f * s;

        // Right-side controls laid out right-to-left: [Reset] [Params(advanced)] [100%] [OpacitySlider]
        float rx = p1.x - 8.0f * s;
        if (is_modified) {
            const char* rst_lbl = L("还原", "Reset");
            const float rst_w = std::max(34.0f * s, ImGui::CalcTextSize(rst_lbl).x + 12.0f * s);
            rx -= rst_w;
            ImGui::SetCursorScreenPos(ImVec2(rx, cy - btn_h * 0.5f));
            if (DrawGlassButton(
                    "##SlRst", rst_lbl, ImVec2(rst_w, btn_h), 5.0f * s,
                    ToCol32(palette_.pill_dark_bg), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                    ToCol32(palette_.pill_outline), ToCol32(palette_.text_secondary))) {
                const uint64_t seq = NextEventSequence();
                optimistic_slot_opacities_[op_key] = {1.0f, seq, snapshot_revision_, false};
                ClearSlotDynamicCaches(sl.slot_index);
                UiPanelEvent ev;
                ev.kind = UiPanelEvent::Kind::RestoreLiveMaterialSlot;
                ev.comp_handle = snap.inspected_component;
                ev.index = sl.slot_index;
                ev.sub_index = live_mat_sync_same_asset_ ? 2 : 0;
                ev.binding_id = snap.inspected_asset_path;
                ev.sequence = seq;
                out_events.push_back(std::move(ev));
            }
            rx -= 5.0f * s;
        }
        if (live_mat_show_advanced_) {
            const char* exp_lbl = expanded ? L("收起", "Hide") : L("参数", "Params");
            const float exp_w = std::max(42.0f * s, ImGui::CalcTextSize(exp_lbl).x + 12.0f * s);
            rx -= exp_w;
            ImGui::SetCursorScreenPos(ImVec2(rx, cy - btn_h * 0.5f));
            if (DrawGlassButton(
                    "##SlExp", exp_lbl, ImVec2(exp_w, btn_h), 5.0f * s,
                    ToCol32(expanded ? palette_.tab_selected_bg : palette_.pill_dark_bg),
                    ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                    ToCol32(expanded ? palette_.tab_selected_border : palette_.pill_outline),
                    ToCol32(palette_.text_secondary))) {
                expanded = !expanded;
            }
            rx -= 6.0f * s;
        }

        const float pct_w = 36.0f * s;
        const float sw = std::clamp(avail_w * 0.24f, 88.0f * s, 150.0f * s);
        const float pct_x = rx - pct_w;
        const float slider_x = pct_x - 6.0f * s - sw;

        const float prev_op = op_val;
        bool op_active = false;
        ImGui::SetCursorScreenPos(ImVec2(slider_x, cy - 13.0f * s));
        if (DrawModHubSlider("##SlOp", &op_val, 0.0f, 1.0f, sw, 26.0f * s, s, &op_active)) {
            // Snap extreme endpoints so displaying "100%" always equals exact 1.0 (restoring opaque original material)
            if (op_val >= 0.995f) op_val = 1.0f;
            else if (op_val <= 0.005f) op_val = 0.0f;
            if (std::fabs(op_val - prev_op) > 1e-5f) {
                const uint64_t seq = NextEventSequence();
                optimistic_slot_opacities_[op_key] = {op_val, seq, snapshot_revision_, op_active};
                UiPanelEvent ev;
                ev.kind = UiPanelEvent::Kind::SetLiveMaterialSlotOpacity;
                ev.comp_handle = snap.inspected_component;
                ev.index = sl.slot_index;
                ev.sub_index = (use_translucent ? 1 : 0) | (live_mat_sync_same_asset_ ? 2 : 0);
                ev.value = op_val;
                ev.binding_id = snap.inspected_asset_path;
                ev.sequence = seq;
                out_events.push_back(std::move(ev));
            } else if (auto oit = optimistic_slot_opacities_.find(op_key); oit != optimistic_slot_opacities_.end()) {
                oit->second.dragging = op_active;
            }
        } else if (auto oit = optimistic_slot_opacities_.find(op_key); oit != optimistic_slot_opacities_.end()) {
            oit->second.dragging = op_active;
        }

        char pbuf[16];
        std::snprintf(pbuf, sizeof(pbuf), "%d%%", static_cast<int>(std::round(op_val * 100.0f)));
        const ImVec2 pts = ImGui::CalcTextSize(pbuf);
        dl->AddText(ImVec2(pct_x + pct_w - pts.x, cy - pts.y * 0.5f),
                    ToCol32(op_val < 0.999f ? palette_.state1_accent : palette_.text_secondary), pbuf);

        char title[180];
        std::snprintf(title, sizeof(title), "%d · %s", sl.slot_index,
                      sl.slot_name.empty() ? sl.material_name.c_str() : sl.slot_name.c_str());
        const ImVec2 tts = ImGui::CalcTextSize(title);
        const float title_max_x = std::max(lx + 40.0f * s, slider_x - 8.0f * s);
        dl->PushClipRect(ImVec2(lx, p0.y + 4.0f * s), ImVec2(title_max_x, p1.y - 4.0f * s), true);
        dl->AddText(ImVec2(lx, cy - tts.y * 0.5f),
                    ToCol32(sl.visible ? palette_.text_primary : palette_.text_muted), title);
        dl->PopClipRect();

        ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y + 5.0f * s));
        ImGui::Dummy(ImVec2(0.0f, 0.0f));

        // Advanced per-slot shader parameter drawer (only when Advanced is open & slot expanded)
        if (live_mat_show_advanced_ && expanded) {
            ImGui::Indent(12.0f * s);
            const float dw = std::max(180.0f * s, avail_w - 24.0f * s);
            ImGui::TextColored(palette_.text_muted, L("材质: %s (%s)", "Material: %s (%s)"),
                               sl.material_name.empty() ? "None" : sl.material_name.c_str(),
                               sl.blend_mode.c_str());
            ImGui::SameLine(0.0f, 10.0f * s);
            const char* mode_lbl = use_translucent
                ? L("模式: 真半透材质", "Mode: Translucent Swap")
                : L("模式: 原材质参数", "Mode: Native Param");
            const float mode_w = std::max(118.0f * s, ImGui::CalcTextSize(mode_lbl).x + 18.0f * s);
            if (DrawGlassButton(
                    "##SlOpMode", mode_lbl,
                    ImVec2(mode_w, 22.0f * s), 5.0f * s,
                    ToCol32(use_translucent ? palette_.state1_bg : palette_.pill_dark_bg),
                    ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                    ToCol32(use_translucent ? palette_.state1_border : palette_.pill_outline),
                    ToCol32(palette_.text_primary))) {
                use_translucent = !use_translucent;
                if (op_val < 0.999f) {
                    const uint64_t seq = NextEventSequence();
                    optimistic_slot_opacities_[op_key] = {op_val, seq, snapshot_revision_, false};
                    UiPanelEvent ev;
                    ev.kind = UiPanelEvent::Kind::SetLiveMaterialSlotOpacity;
                    ev.comp_handle = snap.inspected_component;
                    ev.index = sl.slot_index;
                    ev.sub_index = (use_translucent ? 1 : 0) | (live_mat_sync_same_asset_ ? 2 : 0);
                    ev.value = op_val;
                    ev.binding_id = snap.inspected_asset_path;
                    ev.sequence = seq;
                    out_events.push_back(std::move(ev));
                }
            }

            auto emit_scalar = [&](const std::string& pname, float val) {
                UiPanelEvent ev;
                ev.kind = UiPanelEvent::Kind::SetLiveMaterialSlotScalar;
                ev.comp_handle = snap.inspected_component;
                ev.index = sl.slot_index;
                ev.sub_index = live_mat_sync_same_asset_ ? 2 : 0;
                ev.value = val;
                ev.binding_id = pname;
                ev.mod_id = snap.inspected_asset_path;
                ev.sequence = NextEventSequence();
                out_events.push_back(std::move(ev));
            };

            if (!sl.scalars.empty()) {
                for (size_t si = 0; si < sl.scalars.size() && si < 20u; ++si) {
                    const auto& sc = sl.scalars[si];
                    const std::string dkey = std::to_string(sl.slot_index) + "|s|" + sc.name;
                    float& val = live_mat_dyn_scalars_.try_emplace(dkey, sc.value).first->second;
                    // Pin widget type on first sight so dragging across 1.0 never switches DragFloat -> SliderFloat mid-drag!
                    const bool unit_range = live_mat_dyn_scalar_unit_range_
                        .try_emplace(dkey, (sc.value >= 0.0f && sc.value <= 1.0f)).first->second;
                    ImGui::PushID(static_cast<int>(si));
                    ImGui::SetNextItemWidth(dw * 0.48f);
                    const bool changed = unit_range
                        ? ImGui::SliderFloat(sc.name.c_str(), &val, 0.0f, 1.0f, "%.3f")
                        : ImGui::DragFloat(sc.name.c_str(), &val, 0.02f, -100.0f, 100.0f, "%.3f");
                    if (changed) emit_scalar(sc.name, val);
                    ImGui::PopID();
                }
            }
            if (!sl.vectors.empty()) {
                for (size_t vi = 0; vi < sl.vectors.size() && vi < 10u; ++vi) {
                    const auto& vc = sl.vectors[vi];
                    const std::string dkey = std::to_string(sl.slot_index) + "|v|" + vc.name;
                    auto& rgba = live_mat_dyn_vectors_.try_emplace(dkey, vc.rgba).first->second;
                    ImGui::PushID(200 + static_cast<int>(vi));
                    ImGui::SetNextItemWidth(dw * 0.52f);
                    if (ImGui::ColorEdit4(vc.name.c_str(), rgba.data())) {
                        UiPanelEvent ev;
                        ev.kind = UiPanelEvent::Kind::SetLiveMaterialSlotVector;
                        ev.comp_handle = snap.inspected_component;
                        ev.index = sl.slot_index;
                        ev.sub_index = live_mat_sync_same_asset_ ? 2 : 0;
                        ev.binding_id = vc.name;
                        ev.mod_id = snap.inspected_asset_path;
                        ev.vec_value = rgba;
                        ev.sequence = NextEventSequence();
                        out_events.push_back(std::move(ev));
                    }
                    ImGui::PopID();
                }
            }
            ImGui::Unindent(12.0f * s);
            ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
        }

        ImGui::PopID();
    }

    // 4) Single Collapsed Advanced Drawer (CLOSED by default — keeps main panel effortless!)
    ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
    const char* adv_lbl = live_mat_show_advanced_
        ? L("▾ 收起高级设置 (自定义快捷键槽位组 / 底层参数)", "▾ Hide Advanced (Custom Hotkey Slot Groups / Shader Params)")
        : L("▸ 高级设置 (自定义快捷键槽位组 / 底层参数)", "▸ Advanced (Custom Hotkey Slot Groups / Shader Params)");
    if (DrawGlassButton(
            "##ToggleMatAdv", adv_lbl, ImVec2(avail_w, 26.0f * s), 6.0f * s,
            ToCol32(palette_.pill_dark_bg), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
            ToCol32(palette_.row_card_border), ToCol32(palette_.text_secondary))) {
        live_mat_show_advanced_ = !live_mat_show_advanced_;
    }

    if (live_mat_show_advanced_) {
        ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
        // Utility row: Sync All Instances + Remove Custom INI
        const char* sync_lbl = live_mat_sync_same_asset_
            ? L("同步全部同名实例: ON", "Sync All Matching Meshes: ON")
            : L("仅修改当前实例", "Current Instance Only");
        const float sync_w = std::max(148.0f * s, ImGui::CalcTextSize(sync_lbl).x + 18.0f * s);
        if (DrawGlassButton(
                "##MatSyncAll", sync_lbl,
                ImVec2(sync_w, 24.0f * s), 6.0f * s,
                ToCol32(live_mat_sync_same_asset_ ? palette_.state1_bg : palette_.pill_dark_bg),
                ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(live_mat_sync_same_asset_ ? palette_.state1_border : palette_.pill_outline),
                ToCol32(palette_.text_primary))) {
            live_mat_sync_same_asset_ = !live_mat_sync_same_asset_;
        }
        if (snap.has_saved_custom_profile) {
            ImGui::SameLine(0.0f, gap);
            const char* del_ini_lbl = L("删除已保存配置", "Delete Saved Config");
            const float del_ini_w = std::max(108.0f * s, ImGui::CalcTextSize(del_ini_lbl).x + 18.0f * s);
            if (DrawGlassButton(
                    "##MatDelIni", del_ini_lbl, ImVec2(del_ini_w, 24.0f * s), 6.0f * s,
                    ToCol32(palette_.state2_bg), ToCol32(palette_.close_hover_bg), ToCol32(palette_.state2_bg),
                    ToCol32(palette_.state2_border), ToCol32(palette_.state2_accent))) {
                UiPanelEvent ev;
                ev.kind = UiPanelEvent::Kind::DeleteLiveMaterialPresetIni;
                ev.binding_id = snap.inspected_asset_path;
                ev.mod_id = snap.inspected_short_name;
                out_events.push_back(std::move(ev));
            }
        }

        // Custom Slot Group Hotkey Builder (tick checkboxes on slots above)
        std::vector<int> checked_slots;
        for (const auto& sl : snap.slots) {
            auto sit = live_mat_slot_selected_.find(sl.slot_index);
            if (sit != live_mat_slot_selected_.end() && sit->second) checked_slots.push_back(sl.slot_index);
        }
        ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
        ImGui::TextColored(palette_.text_secondary, "%s",
            L("自定义槽位快捷键组 (先勾选上方槽位，保存配置后生效):",
              "Custom Hotkey Slot Groups (check slots above, then click Save Config):"));
        ImGui::SetNextItemWidth(std::min(130.0f * s, avail_w * 0.26f));
        ImGui::InputTextWithHint("##GrpNameIn", L("组名(如 外套)", "Group name (e.g. Coat)"), slot_grp_label_buf_, sizeof(slot_grp_label_buf_));
        ImGui::SameLine(0.0f, 6.0f * s);
        const char* gmode_lbl = slot_grp_toggle_opacity_ ? L("半透切换", "Opacity Toggle") : L("显隐切换", "Visibility");
        const float gmode_w = std::max(76.0f * s, ImGui::CalcTextSize(gmode_lbl).x + 16.0f * s);
        if (DrawGlassButton(
                "##GrpModeToggle", gmode_lbl,
                ImVec2(gmode_w, 24.0f * s), 6.0f * s,
                ToCol32(slot_grp_toggle_opacity_ ? palette_.state1_bg : palette_.pill_dark_bg),
                ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(slot_grp_toggle_opacity_ ? palette_.state1_border : palette_.pill_outline),
                ToCol32(palette_.text_primary))) {
            slot_grp_toggle_opacity_ = !slot_grp_toggle_opacity_;
        }
        ImGui::SameLine(0.0f, 6.0f * s);
        const bool rec_new = (shortcut_capture_.Listening() && capture_target_ == ShortcutCaptureTarget::NewSlotGroup);
        const std::string new_key_lbl = rec_new
            ? std::string(L("请按键...", "Press key..."))
            : (std::string(L("键:", "Key:")) +
               (slot_grp_hotkey_.IsBound() ? slot_grp_hotkey_.display_name : std::string(L("录键", "Record"))));
        const float nkw = std::max(72.0f * s, ImGui::CalcTextSize(new_key_lbl.c_str()).x + 14.0f * s);
        if (DrawGlassButton(
                "##RecNewGrpKey", new_key_lbl.c_str(), ImVec2(nkw, 24.0f * s), 6.0f * s,
                ToCol32(rec_new ? palette_.state2_bg : palette_.pill_dark_bg),
                ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(rec_new ? palette_.state2_border : palette_.pill_outline),
                ToCol32(rec_new ? palette_.state2_accent : palette_.text_primary))) {
            if (rec_new) {
                shortcut_capture_.Cancel();
                capture_target_ = ShortcutCaptureTarget::None;
            } else {
                capture_target_ = ShortcutCaptureTarget::NewSlotGroup;
                shortcut_capture_.Start();
            }
        }
        ImGui::SameLine(0.0f, 6.0f * s);
        ImGui::BeginDisabled(checked_slots.empty());
        const char* add_grp_lbl = L("+ 添加", "+ Add");
        const float add_grp_w = std::max(64.0f * s, ImGui::CalcTextSize(add_grp_lbl).x + 16.0f * s);
        if (DrawGlassButton(
                "##AddSlotGrpBtn", add_grp_lbl, ImVec2(add_grp_w, 24.0f * s), 6.0f * s,
                ToCol32(palette_.tab_selected_bg), ToCol32(palette_.pill_btn_active_bg),
                ToCol32(palette_.pill_btn_active_bg), ToCol32(palette_.tab_selected_border),
                ToCol32(palette_.text_primary))) {
            UiPanelEvent ev;
            ev.kind = UiPanelEvent::Kind::AddLiveSlotGroup;
            ev.binding_id = snap.inspected_asset_path;
            ev.mod_id = slot_grp_label_buf_;
            ev.slots_payload = checked_slots;
            ev.new_key = slot_grp_hotkey_;
            ev.sub_index = (slot_grp_toggle_opacity_ ? 1 : 0) | (slot_grp_translucent_ ? 2 : 0);
            ev.value = slot_grp_target_opacity_;
            out_events.push_back(std::move(ev));
            slot_grp_label_buf_[0] = '\0';
            slot_grp_hotkey_ = {};
        }
        ImGui::EndDisabled();

        if (slot_grp_toggle_opacity_) {
            ImGui::SetNextItemWidth(160.0f * s);
            ImGui::SliderFloat(L("目标透明度##GrpOp", "Target Opacity##GrpOp"), &slot_grp_target_opacity_, 0.0f, 1.0f, "%.2f");
        }

        for (int gi = 0; gi < static_cast<int>(snap.slot_groups.size()); ++gi) {
            const auto& g = snap.slot_groups[static_cast<size_t>(gi)];
            ImGui::PushID(11500 + gi);
            std::string sstr;
            for (size_t i = 0; i < g.slots.size(); ++i) {
                if (i > 0) sstr += ",";
                sstr += std::to_string(g.slots[i]);
            }
            const std::string& g_disp = ResolveRawModLabel(g.label);
            ImGui::TextColored(palette_.text_secondary, L("• %s [槽 %s]", "• %s [Slots %s]"), g_disp.c_str(), sstr.c_str());
            ImGui::SameLine(0.0f, 8.0f * s);
            const bool rec_ex = (shortcut_capture_.Listening() &&
                                 capture_target_ == ShortcutCaptureTarget::ExistingSlotGroup &&
                                 capture_group_index_ == gi);
            const std::string gkey = rec_ex ? std::string(L("请按键...", "Press key..."))
                                            : (g.hotkey.IsBound() ? g.hotkey.display_name : std::string(L("录键", "Record")));
            const float gkw = std::max(52.0f * s, ImGui::CalcTextSize(gkey.c_str()).x + 12.0f * s);
            if (DrawGlassButton(
                    "##RecExGrpKey", gkey.c_str(), ImVec2(gkw, 20.0f * s), 5.0f * s,
                    ToCol32(rec_ex ? palette_.state2_bg : palette_.pill_dark_bg),
                    ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                    ToCol32(rec_ex ? palette_.state2_border : palette_.pill_outline),
                    ToCol32(rec_ex ? palette_.state2_accent : palette_.text_primary))) {
                if (rec_ex) {
                    shortcut_capture_.Cancel();
                    capture_target_ = ShortcutCaptureTarget::None;
                } else {
                    capture_target_ = ShortcutCaptureTarget::ExistingSlotGroup;
                    capture_group_index_ = gi;
                    capture_asset_path_ = snap.inspected_asset_path;
                    shortcut_capture_.Start();
                }
            }
            ImGui::SameLine(0.0f, 4.0f * s);
            const char* del_g_lbl = L("删", "Del");
            const float del_g_w = std::max(26.0f * s, ImGui::CalcTextSize(del_g_lbl).x + 10.0f * s);
            if (DrawGlassButton(
                    "##DelExGrp", del_g_lbl, ImVec2(del_g_w, 20.0f * s), 5.0f * s,
                    ToCol32(palette_.pill_dark_bg), ToCol32(palette_.close_hover_bg), ToCol32(palette_.state2_bg),
                    ToCol32(palette_.pill_outline), ToCol32(palette_.text_secondary))) {
                UiPanelEvent ev;
                ev.kind = UiPanelEvent::Kind::DeleteLiveSlotGroup;
                ev.binding_id = snap.inspected_asset_path;
                ev.index = gi;
                out_events.push_back(std::move(ev));
            }
            ImGui::PopID();
        }
        ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
    }
}

void SpfModHubPanel::RenderModHotkeysTab(
    const ModProgram& prog,
    const SpfStateStore& store,
    SpfResourceManager& resources,
    float s) {
    RenderSectionHeader(L("本 Mod 快捷键", "Mod Hotkeys"), "accessory", resources, s);
    const float avail_w = ImGui::GetContentRegionAvail().x;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float rh = 44.0f * s;
    int row_id = 0;
    for (const auto& kb : prog.key_bindings) {
        const KeyBindingSpec eff = store.GetEffectiveKeyBinding(prog.mod_id, kb.section_id, kb.binding);
        ImGui::PushID(8600 + row_id++);
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const ImVec2 p1(p0.x + avail_w, p0.y + rh);
        const float cy = p0.y + rh * 0.5f;

        dl->AddRectFilled(p0, p1, ToCol32(palette_.row_card_bg), 8.0f * s);
        dl->AddRect(p0, p1, ToCol32(palette_.row_card_border), 8.0f * s, 0, 1.0f);

        std::string row_label = kb.section_id;
        if (kb.toggle_group_index >= 0 &&
            static_cast<size_t>(kb.toggle_group_index) < prog.toggle_groups.size()) {
            const auto& tg = prog.toggle_groups[static_cast<size_t>(kb.toggle_group_index)];
            row_label = ResolveModLabel(tg.label, &tg.label_i18n);
        } else if (kb.anim_index >= 0 &&
                   static_cast<size_t>(kb.anim_index) < prog.animations.size()) {
            const auto& an = prog.animations[static_cast<size_t>(kb.anim_index)];
            row_label = ResolveModLabel(an.label, &an.label_i18n);
        } else if (kb.ui_widget_index >= 0 &&
                   static_cast<size_t>(kb.ui_widget_index) < prog.ui_widgets.size()) {
            row_label = prog.ui_widgets[static_cast<size_t>(kb.ui_widget_index)].id;
        }
        const ImVec2 tts = ImGui::CalcTextSize(row_label.c_str());
        dl->AddText(ImVec2(p0.x + 14.0f * s, cy - tts.y * 0.5f), ToCol32(palette_.text_primary), row_label.c_str());

        const char* rb_lbl = L("改键", "Rebind");
        const float bw = std::max(56.0f * s, ImGui::CalcTextSize(rb_lbl).x + 18.0f * s);
        const float bh = 26.0f * s;
        float rx = p1.x - 12.0f * s - bw;
        ImGui::SetCursorScreenPos(ImVec2(rx, cy - bh * 0.5f));
        if (DrawGlassButton(
                "##ModHkRebind", rb_lbl, ImVec2(bw, bh), 6.0f * s,
                ToCol32(palette_.pill_btn_idle_bg), ToCol32(palette_.pill_btn_hover_bg),
                ToCol32(palette_.pill_btn_active_bg), ToCol32(palette_.pill_outline),
                ToCol32(palette_.text_primary))) {
            rebind_open_ = true;
            rebind_mod_id_ = prog.mod_id;
            rebind_binding_id_ = kb.section_id;
            rebind_label_ = ResolveModLabel(prog.display_name, &prog.display_name_i18n) + " · " + row_label;
            std::snprintf(rebind_key_buf_, sizeof(rebind_key_buf_), "%s", eff.display_name.c_str());
            rebind_alt_ = (eff.modifiers & kModAlt) != 0;
            rebind_ctrl_ = (eff.modifiers & kModCtrl) != 0;
            rebind_shift_ = (eff.modifiers & kModShift) != 0;
        }
        const std::string key_str = eff.IsBound() ? eff.display_name : std::string(L("未绑定", "Unbound"));
        const ImVec2 kts = ImGui::CalcTextSize(key_str.c_str());
        const float kw = std::max(54.0f * s, kts.x + 16.0f * s);
        const float kh = 22.0f * s;
        rx -= (10.0f * s + kw);
        DrawHotkeyPillAt(dl, ImVec2(rx, cy - kh * 0.5f), ImVec2(rx + kw, cy + kh * 0.5f),
                         key_str, 5.0f * s, palette_);

        ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y + 6.0f * s));
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
        ImGui::PopID();
    }
}

void SpfModHubPanel::RenderHotkeysOverview(
    const SpfStateStore& store,
    const SpfInputRouter& input_router,
    SpfResourceManager& resources,
    float s,
    std::vector<UiPanelEvent>& /*out_events*/) {
    RenderSectionHeader(L("快捷键总览", "Hotkeys Overview"), "accessory", resources, s);

    const float avail_w = ImGui::GetContentRegionAvail().x;
    ImDrawList* dl = ImGui::GetWindowDrawList();

    if (cached_conflicts_rev_ != snapshot_revision_ || cached_conflicts_gen_ != store.Generation()) {
        cached_conflicts_ = input_router.FindConflicts(store);
        cached_conflict_by_key_.clear();
        for (const auto& c : cached_conflicts_) {
            const std::string ckey = ToLowerAscii(c.mod_id + "|" + c.binding_id);
            if (cached_conflict_by_key_.find(ckey) == cached_conflict_by_key_.end()) {
                cached_conflict_by_key_[ckey] = c.conflicts_with;
            }
        }
        cached_conflicts_rev_ = snapshot_revision_;
        cached_conflicts_gen_ = store.Generation();
    }
    const auto& conflicts = cached_conflicts_;
    const auto& conflict_by_key = cached_conflict_by_key_;
    if (!conflicts.empty()) {
        ImGui::TextColored(
            palette_.warn_amber,
            L("检测到 %zu 处与全局保留键或同 Mod 重复绑键（不同 Mod 共用键位属正常，点击右侧「改键」可调整）:",
              "Detected %zu conflict(s) with global reserved keys or duplicate bindings within a mod (shared keys across different mods are normal):"),
            conflicts.size());
        const size_t show_n = std::min<size_t>(conflicts.size(), 4u);
        for (size_t ci = 0; ci < show_n; ++ci) {
            const auto& c = conflicts[ci];
            ImGui::TextColored(palette_.text_secondary, "  • [%s] %s/%s <-> %s",
                               c.binding.display_name.c_str(), c.mod_id.c_str(),
                               c.label.c_str(), c.conflicts_with.c_str());
        }
        if (conflicts.size() > show_n) {
            ImGui::TextColored(palette_.text_muted,
                               L("  ... 其余 %zu 处请查看下方高亮行或导出诊断快照",
                                 "  ... %zu more highlighted below or in diagnostics dump"),
                               conflicts.size() - show_n);
        }
        ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
    }

    int row_id = 0;
    const float rh = 44.0f * s;
    for (const auto& prog : store.Programs()) {
        for (const auto& kb : prog.key_bindings) {
            const KeyBindingSpec eff = store.GetEffectiveKeyBinding(prog.mod_id, kb.section_id, kb.binding);
            const auto cit = conflict_by_key.find(ToLowerAscii(prog.mod_id + "|" + kb.section_id));
            const bool has_conflict = (cit != conflict_by_key.end());
            ImGui::PushID(8000 + row_id++);
            const ImVec2 p0 = ImGui::GetCursorScreenPos();
            const ImVec2 p1(p0.x + avail_w, p0.y + rh);
            const float cy = p0.y + rh * 0.5f;

            dl->AddRectFilled(p0, p1, ToCol32(has_conflict ? palette_.state2_bg : palette_.row_card_bg), 8.0f * s);
            dl->AddRect(p0, p1, ToCol32(has_conflict ? palette_.warn_amber : palette_.row_card_border), 8.0f * s, 0,
                        has_conflict ? 1.4f : 1.0f);

            std::string row_label = kb.section_id;
            if (kb.toggle_group_index >= 0 &&
                static_cast<size_t>(kb.toggle_group_index) < prog.toggle_groups.size()) {
                const auto& tg = prog.toggle_groups[static_cast<size_t>(kb.toggle_group_index)];
                row_label = ResolveModLabel(tg.label, &tg.label_i18n);
            } else if (kb.anim_index >= 0 &&
                       static_cast<size_t>(kb.anim_index) < prog.animations.size()) {
                const auto& an = prog.animations[static_cast<size_t>(kb.anim_index)];
                row_label = ResolveModLabel(an.label, &an.label_i18n);
            } else if (kb.ui_widget_index >= 0 &&
                       static_cast<size_t>(kb.ui_widget_index) < prog.ui_widgets.size()) {
                row_label = prog.ui_widgets[static_cast<size_t>(kb.ui_widget_index)].id;
            }
            const std::string& mod_disp = ResolveModLabel(prog.display_name, &prog.display_name_i18n);
            std::string title = mod_disp + "  ·  " + row_label;
            if (has_conflict) title += std::string(L("  [冲突: ", "  [Conflict: ")) + cit->second + "]";
            const ImVec2 tts = ImGui::CalcTextSize(title.c_str());
            dl->AddText(ImVec2(p0.x + 14.0f * s, cy - tts.y * 0.5f),
                        ToCol32(has_conflict ? palette_.warn_amber : palette_.text_primary), title.c_str());

            const char* rb_lbl = L("改键", "Rebind");
            const float bw = std::max(56.0f * s, ImGui::CalcTextSize(rb_lbl).x + 18.0f * s);
            const float bh = 26.0f * s;
            float rx = p1.x - 12.0f * s - bw;
            ImGui::SetCursorScreenPos(ImVec2(rx, cy - bh * 0.5f));
            if (DrawGlassButton(
                    "##HkRebind", rb_lbl, ImVec2(bw, bh), 6.0f * s,
                    ToCol32(palette_.pill_btn_idle_bg), ToCol32(palette_.pill_btn_hover_bg),
                    ToCol32(palette_.pill_btn_active_bg), ToCol32(palette_.pill_outline),
                    ToCol32(palette_.text_primary))) {
                rebind_open_ = true;
                rebind_mod_id_ = prog.mod_id;
                rebind_binding_id_ = kb.section_id;
                rebind_label_ = mod_disp + "  ·  " + row_label;
                std::snprintf(rebind_key_buf_, sizeof(rebind_key_buf_), "%s", eff.display_name.c_str());
                rebind_alt_ = (eff.modifiers & kModAlt) != 0;
                rebind_ctrl_ = (eff.modifiers & kModCtrl) != 0;
                rebind_shift_ = (eff.modifiers & kModShift) != 0;
            }

            const std::string key_str = eff.IsBound() ? eff.display_name : std::string(L("未绑定", "Unbound"));
            const ImVec2 kts = ImGui::CalcTextSize(key_str.c_str());
            const float kw = std::max(54.0f * s, kts.x + 16.0f * s);
            const float kh = 22.0f * s;
            rx -= (10.0f * s + kw);
            DrawHotkeyPillAt(dl, ImVec2(rx, cy - kh * 0.5f), ImVec2(rx + kw, cy + kh * 0.5f),
                             key_str, 5.0f * s, palette_);

            ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y + 6.0f * s));
            ImGui::Dummy(ImVec2(0.0f, 0.0f));
            ImGui::PopID();
        }
    }
    if (row_id == 0) {
        ImGui::TextColored(palette_.text_muted, "%s",
            L("当前已加载的 Mod 暂无绑定快捷键。", "No hotkeys bound by currently loaded mods."));
    }
}

void SpfModHubPanel::RenderSettingsTab(
    const SpfStateStore& store,
    GlobalConfig& config,
    const SpfResourceManager& resources,
    SpfResourceManager& res_mut,
    float s,
    std::vector<UiPanelEvent>& out_events,
    const SpfPerfSnapshot* perf_snapshot,
    const ThirdPartyPakScanSnapshot* third_party_paks) {
    const float avail_w = ImGui::GetContentRegionAvail().x;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec4 muted_col = palette_.light_mode ? UeColor(0.20f, 0.20f, 0.24f, 0.90f) : palette_.text_muted;

    auto draw_setting_toggle_box = [&](const char* btn_id, const char* label, const char* badge_on,
                                       const char* badge_off, bool active, const char* tooltip_txt,
                                       const ImVec2& p0, float box_w, float rh) -> bool {
        const ImVec2 p1(p0.x + box_w, p0.y + rh);
        const float cy = p0.y + rh * 0.5f;
        ImGui::SetCursorScreenPos(p0);
        const bool clicked = ImGui::InvisibleButton(btn_id, ImVec2(box_w, rh));
        const bool hov = ImGui::IsItemHovered();
        ImVec4 bg = active ? palette_.state1_bg : palette_.row_card_bg;
        if (hov) {
            bg.x = std::min(1.0f, bg.x + 0.05f);
            bg.y = std::min(1.0f, bg.y + 0.05f);
            bg.z = std::min(1.0f, bg.z + 0.05f);
        }
        dl->AddRectFilled(p0, p1, ToCol32(bg), 8.0f * s);
        dl->AddRect(p0, p1, ToCol32(active ? palette_.state1_border : palette_.row_card_border), 8.0f * s, 0, 1.1f);
        const float dr = 4.0f * s;
        dl->AddCircleFilled(ImVec2(p0.x + 14.0f * s + dr, cy), dr,
                            ToCol32(active ? palette_.scene_dot_green : palette_.state0_accent));
        const char* btxt = active ? badge_on : badge_off;
        const ImVec2 bts = ImGui::CalcTextSize(btxt);
        const float bw = std::max(64.0f * s, bts.x + 18.0f * s);
        const float bh = 24.0f * s;
        const ImVec2 bp0(p1.x - 12.0f * s - bw, cy - bh * 0.5f);
        const ImVec2 lts = ImGui::CalcTextSize(label);
        const float text_x = p0.x + 30.0f * s;
        dl->PushClipRect(ImVec2(text_x, p0.y + 4.0f * s), ImVec2(std::max(text_x + 24.0f * s, bp0.x - 8.0f * s), p1.y - 4.0f * s), true);
        dl->AddText(ImVec2(text_x, cy - lts.y * 0.5f), ToCol32(palette_.text_primary), label);
        dl->PopClipRect();
        dl->AddRectFilled(bp0, ImVec2(bp0.x + bw, bp0.y + bh),
                          ToCol32(active ? palette_.state1_badge_bg : palette_.state0_badge_bg), 6.0f * s);
        dl->AddRect(bp0, ImVec2(bp0.x + bw, bp0.y + bh), ToCol32(palette_.pill_outline), 6.0f * s, 0, 1.0f);
        dl->AddText(ImVec2(bp0.x + (bw - bts.x) * 0.5f, cy - bts.y * 0.5f), ToCol32(palette_.text_primary), btxt);
        if (hov && tooltip_txt && tooltip_txt[0] != '\0') {
            ShowWrappedTooltip(tooltip_txt, s);
        }
        return clicked;
    };

    auto draw_setting_toggle = [&](const char* btn_id, const char* label, const char* badge_on,
                                   const char* badge_off, bool active, const char* tooltip_txt) -> bool {
        const float rh = 42.0f * s;
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const bool clicked = draw_setting_toggle_box(btn_id, label, badge_on, badge_off, active, tooltip_txt, p0, avail_w, rh);
        ImGui::SetCursorScreenPos(ImVec2(p0.x, p0.y + rh + 7.0f * s));
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
        return clicked;
    };

    // ========================================================================
    // Section 1: 外观与面板 / Panel & Appearance
    // ========================================================================
    RenderSectionHeader(L("外观与面板", "Panel & Appearance"), "morph", res_mut, s);

    // 1.1) UI Language Selector Card (Auto + 6 Built-in + Discovered External _SPF\i18n\ui.*.ini)
    {
        const auto langs = ListAvailableLanguages(ext_i18n_.get());
        const std::string cur_cfg_lang = NormalizeLangCode(config.language);
        const ImVec2 card_p0 = ImGui::GetCursorScreenPos();
        const float pad_x = 14.0f * s;
        const float pad_y = 10.0f * s;
        const float pill_h = 26.0f * s;
        const float pill_gap = 6.0f * s;
        const float inner_w = std::max(120.0f * s, avail_w - pad_x * 2.0f);

        struct LangPillItem {
            std::string code;
            std::string label;
            float w = 0.0f;
            float x = 0.0f;
            float y = 0.0f;
        };
        std::vector<LangPillItem> items;
        items.reserve(langs.size() + 1);
        const std::string auto_lbl = std::string(L("自动", "Auto")) + " (" + GetLanguageShortTag(lang_code_, ext_i18n_.get()) + ")";
        items.push_back({"auto", auto_lbl, 0.0f, 0.0f, 0.0f});
        for (const auto& opt : langs) {
            items.push_back({opt.code, opt.native_name, 0.0f, 0.0f, 0.0f});
        }

        float cur_x = 0.0f;
        float cur_y = 0.0f;
        for (auto& it : items) {
            it.w = std::max(58.0f * s, ImGui::CalcTextSize(it.label.c_str()).x + 18.0f * s);
            if (cur_x > 0.0f && cur_x + it.w > inner_w) {
                cur_x = 0.0f;
                cur_y += pill_h + pill_gap;
            }
            it.x = cur_x;
            it.y = cur_y;
            cur_x += it.w + pill_gap;
        }
        const float title_h = ImGui::GetTextLineHeight();
        const float pills_y0 = card_p0.y + pad_y + title_h + 8.0f * s;
        const float card_h = (pills_y0 - card_p0.y) + cur_y + pill_h + pad_y;
        const ImVec2 card_p1(card_p0.x + avail_w, card_p0.y + card_h);

        dl->AddRectFilled(card_p0, card_p1, ToCol32(palette_.row_card_bg), 8.0f * s);
        dl->AddRect(card_p0, card_p1, ToCol32(palette_.row_card_border), 8.0f * s, 0, 1.0f);

        const char* lang_title = L("界面语言", "UI Language");
        dl->AddText(ImVec2(card_p0.x + pad_x, card_p0.y + pad_y), ToCol32(palette_.text_primary), lang_title);
        ImGui::SetCursorScreenPos(ImVec2(card_p0.x + pad_x, card_p0.y + pad_y));
        ImGui::InvisibleButton("##SetLangTitleHover", ImVec2(std::min(220.0f * s, inner_w), title_h));
        if (ImGui::IsItemHovered()) {
            ShowWrappedTooltip(
                L("自动跟随系统显示语言（内置 简中 / 繁中 / EN / 日本語 / 한국어 / Русский）。\n将外部语言文件放入 _SPF\\i18n\\ui.<lang>.ini 即可零插件自动扩展新语言。",
                  "Follow Windows display language automatically (built-in: ZH / ZH-TW / EN / JA / KO / RU).\nCustom packs in _SPF\\i18n\\ui.<lang>.ini are detected automatically."),
                s);
        }

        for (size_t i = 0; i < items.size(); ++i) {
            const auto& it = items[i];
            const bool active = (cur_cfg_lang == it.code);
            ImGui::SetCursorScreenPos(ImVec2(card_p0.x + pad_x + it.x, pills_y0 + it.y));
            ImGui::PushID(14100 + static_cast<int>(i));
            if (DrawGlassButton(
                    "##LangPill", it.label.c_str(), ImVec2(it.w, pill_h), 6.0f * s,
                    ToCol32(active ? palette_.state1_bg : palette_.pill_dark_bg),
                    ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                    ToCol32(active ? palette_.state1_border : palette_.pill_outline),
                    ToCol32(active ? palette_.text_primary : palette_.text_secondary))) {
                config.language = it.code;
                lang_code_ = ResolveEffectiveLanguageCode(config.language);
                english_ = (lang_code_ != "zh" && lang_code_ != "zh-tw");
                mod_text_cache_.clear();
                cached_tr_lang_ = lang_code_;
                out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
            }
            ImGui::PopID();
        }
        ImGui::SetCursorScreenPos(ImVec2(card_p0.x, card_p1.y + 7.0f * s));
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
    }

    // 1.2) Panel Theme 2-Pill Row (Dark Frosted / Light Frosted)
    {
        const float rh = 44.0f * s;
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const ImVec2 p1(p0.x + avail_w, p0.y + rh);
        const float cy = p0.y + rh * 0.5f;
        dl->AddRectFilled(p0, p1, ToCol32(palette_.row_card_bg), 8.0f * s);
        dl->AddRect(p0, p1, ToCol32(palette_.row_card_border), 8.0f * s, 0, 1.0f);

        const char* dark_lbl = L("深色磨砂", "Dark Frosted");
        const char* light_lbl = L("浅色磨砂", "Light Frosted");
        const float ph = 26.0f * s;
        const float lw = std::max(84.0f * s, ImGui::CalcTextSize(light_lbl).x + 20.0f * s);
        const float dw = std::max(84.0f * s, ImGui::CalcTextSize(dark_lbl).x + 20.0f * s);
        const float lx = p1.x - 12.0f * s - lw;
        const float dx = lx - 6.0f * s - dw;

        const char* title = L("面板主题", "Panel Theme");
        const ImVec2 tts = ImGui::CalcTextSize(title);
        dl->PushClipRect(ImVec2(p0.x + 14.0f * s, p0.y + 4.0f * s), ImVec2(std::max(p0.x + 60.0f * s, dx - 10.0f * s), p1.y - 4.0f * s), true);
        dl->AddText(ImVec2(p0.x + 14.0f * s, cy - tts.y * 0.5f), ToCol32(palette_.text_primary), title);
        dl->PopClipRect();

        ImGui::SetCursorScreenPos(ImVec2(dx, cy - ph * 0.5f));
        if (DrawGlassButton(
                "##SetThemeDark", dark_lbl, ImVec2(dw, ph), 6.0f * s,
                ToCol32(!light_theme_ ? palette_.state1_bg : palette_.pill_dark_bg),
                ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(!light_theme_ ? palette_.state1_border : palette_.pill_outline),
                ToCol32(!light_theme_ ? palette_.text_primary : palette_.text_secondary))) {
            if (light_theme_) {
                light_theme_ = false;
                theme_dirty_ = true;
                out_events.push_back({UiPanelEvent::Kind::SavePanelMemory, {}, -1, 0, 0.0, {}, {}});
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(lx, cy - ph * 0.5f));
        if (DrawGlassButton(
                "##SetThemeLight", light_lbl, ImVec2(lw, ph), 6.0f * s,
                ToCol32(light_theme_ ? palette_.state1_bg : palette_.pill_dark_bg),
                ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(light_theme_ ? palette_.state1_border : palette_.pill_outline),
                ToCol32(light_theme_ ? palette_.text_primary : palette_.text_secondary))) {
            if (!light_theme_) {
                light_theme_ = true;
                theme_dirty_ = true;
                out_events.push_back({UiPanelEvent::Kind::SavePanelMemory, {}, -1, 0, 0.0, {}, {}});
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y + 7.0f * s));
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
    }

    const float slider_label_w = std::clamp(avail_w * 0.27f, 168.0f * s, 236.0f * s);

    // 1.3) Panel Scale Slider Row (75% - 150%, 5% step + [100%] reset)
    {
        const float rh = 44.0f * s;
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const ImVec2 p1(p0.x + avail_w, p0.y + rh);
        const float cy = p0.y + rh * 0.5f;
        dl->AddRectFilled(p0, p1, ToCol32(palette_.row_card_bg), 8.0f * s);
        dl->AddRect(p0, p1, ToCol32(palette_.row_card_border), 8.0f * s, 0, 1.0f);
        const char* lbl = L("面板缩放", "Panel Scale");
        const ImVec2 lts = ImGui::CalcTextSize(lbl);
        const float sx = p0.x + slider_label_w;
        dl->PushClipRect(ImVec2(p0.x + 14.0f * s, p0.y + 4.0f * s), ImVec2(sx - 8.0f * s, p1.y - 4.0f * s), true);
        dl->AddText(ImVec2(p0.x + 14.0f * s, cy - lts.y * 0.5f), ToCol32(palette_.text_primary), lbl);
        dl->PopClipRect();

        const float rst_w = 50.0f * s;
        const float pct_w = 46.0f * s;
        const float sw = std::max(80.0f * s, (p1.x - 14.0f * s - rst_w - 8.0f * s - pct_w - 8.0f * s) - sx);
        ImGui::SetCursorScreenPos(ImVec2(sx, cy - 15.0f * s));
        // Buffer ui_scale while dragging so the slider track doesn't rescale & oscillate under the cursor!
        float edit_scale = prev_dragging_scale_slider_ && pending_ui_scale_ > 0.0f
                               ? pending_ui_scale_
                               : config.ui_scale;
        bool scale_active = false;
        DrawModHubSlider("##SetScale", &edit_scale, 0.75f, 1.50f, sw, 30.0f * s, s, &scale_active, 0.05f);
        if (scale_active) {
            pending_ui_scale_ = edit_scale;
        } else if (prev_dragging_scale_slider_) {
            config.ui_scale = (pending_ui_scale_ > 0.0f) ? pending_ui_scale_ : edit_scale;
            pending_ui_scale_ = 0.0f;
            theme_dirty_ = true;
            out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
        } else if (std::fabs(edit_scale - config.ui_scale) > 1e-4f) {
            // Single click on slider track without dragging
            config.ui_scale = edit_scale;
            theme_dirty_ = true;
            out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
        }
        prev_dragging_scale_slider_ = scale_active;

        char sbuf[16];
        std::snprintf(sbuf, sizeof(sbuf), "%d%%", static_cast<int>(std::round(edit_scale * 100.0f)));
        const ImVec2 sts = ImGui::CalcTextSize(sbuf);
        const float pct_x = p1.x - 14.0f * s - rst_w - 8.0f * s - sts.x;
        dl->AddText(ImVec2(pct_x, cy - sts.y * 0.5f), ToCol32(palette_.text_secondary), sbuf);

        ImGui::SetCursorScreenPos(ImVec2(p1.x - 14.0f * s - rst_w, cy - 12.0f * s));
        if (DrawGlassButton(
                "##SetScaleReset", "100%", ImVec2(rst_w, 24.0f * s), 6.0f * s,
                ToCol32(palette_.pill_dark_bg), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(palette_.pill_outline), ToCol32(palette_.text_secondary))) {
            config.ui_scale = 1.0f;
            pending_ui_scale_ = 0.0f;
            prev_dragging_scale_slider_ = false;
            theme_dirty_ = true;
            out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
        }
        ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y + 7.0f * s));
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
    }

    // 1.4) Acrylic Opacity Slider Row (zero-style-rebuild palette alpha fast path!)
    {
        const float rh = 44.0f * s;
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const ImVec2 p1(p0.x + avail_w, p0.y + rh);
        const float cy = p0.y + rh * 0.5f;
        dl->AddRectFilled(p0, p1, ToCol32(palette_.row_card_bg), 8.0f * s);
        dl->AddRect(p0, p1, ToCol32(palette_.row_card_border), 8.0f * s, 0, 1.0f);
        const char* lbl = L("面板磨砂透明度", "Panel Acrylic Opacity");
        const ImVec2 lts = ImGui::CalcTextSize(lbl);
        const float sx = p0.x + slider_label_w;
        dl->PushClipRect(ImVec2(p0.x + 14.0f * s, p0.y + 4.0f * s), ImVec2(sx - 8.0f * s, p1.y - 4.0f * s), true);
        dl->AddText(ImVec2(p0.x + 14.0f * s, cy - lts.y * 0.5f), ToCol32(palette_.text_primary), lbl);
        dl->PopClipRect();
        const float sw = std::max(100.0f * s, (p1.x - 14.0f * s - 52.0f * s) - sx);
        ImGui::SetCursorScreenPos(ImVec2(sx, cy - 15.0f * s));
        bool opacity_active = false;
        DrawModHubSlider("##SetOpacity", &config.background_opacity, 0.35f, 1.0f, sw, 30.0f * s, s, &opacity_active);
        dragging_opacity_slider_ = opacity_active;
        if (prev_dragging_opacity_slider_ && !opacity_active) {
            out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
        }
        prev_dragging_opacity_slider_ = opacity_active;
        char obuf[16];
        std::snprintf(obuf, sizeof(obuf), "%d%%", static_cast<int>(std::round(config.background_opacity * 100.0f)));
        const ImVec2 ots = ImGui::CalcTextSize(obuf);
        dl->AddText(ImVec2(p1.x - 14.0f * s - ots.x, cy - ots.y * 0.5f), ToCol32(palette_.text_secondary), obuf);
        ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y + 7.0f * s));
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
    }

    // 1.5) Offline Single-Language Mod Auto-Translation Toggle (Plan A)
    if (draw_setting_toggle(
            "##ToggleAutoTrMod",
            L("自动翻译单语 Mod 标签", "Auto-Translate Single-Language Mod Labels"),
            L("已启用", "Enabled"), L("仅原文", "Original Only"),
            config.auto_translate_mod_labels,
            L("离线双向词库，零联网自动互译常见服装、部件、形态键与状态标签（未完整匹配的专有名词保留原文）。\n可在 _SPF\\glossary.user.ini 追加自定义词条，或在 _SPF\\i18n\\<mod_id>.<lang>.ini 放置单 Mod 翻译文件。",
              "Offline bidirectional glossary translates common outfit/part/morph/state names across all 6 languages with zero network traffic.\nUnrecognized proper names stay untouched. Extend terms in _SPF\\glossary.user.ini or add per-mod packs in _SPF\\i18n\\<mod_id>.<lang>.ini."))) {
        config.auto_translate_mod_labels = !config.auto_translate_mod_labels;
        auto_translate_mod_labels_ = config.auto_translate_mod_labels;
        mod_text_cache_.clear();
        out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
    }

    // 1.6) Basic Panel Content Toggles (2x2 compact grid when wide, auto-stacked when narrow)
    {
        struct PanelElementToggle {
            const char* id;
            const char* label;
            const char* badge_on;
            const char* badge_off;
            bool value;
            const char* tip;
            int action_id;
        };
        const PanelElementToggle elems[4] = {
            {"##ToggleEntBadges", L("在场实体角标", "Entity Count Badges"), L("显示", "Shown"), L("隐藏", "Hidden"),
             config.show_entity_badges,
             L("在角色 Mod 标题旁显示当前在场的主控 / NPC / 预览实例数量。",
               "Show live Player / NPC / UI preview counts next to the selected character mod name."), 0},
            {"##ToggleHdrQuick", L("顶栏快捷按钮", "Header Quick Controls"), L("显示", "Shown"), L("隐藏", "Hidden"),
             config.show_header_quick_controls,
             L("在顶栏显示语言、主题与缩放快捷按钮；关闭后顶栏更简洁，相关选项仍可在设置中调整。",
               "Show language, theme, and zoom quick buttons in the top header bar (hide for a cleaner minimal title bar)."), 1},
            {"##ToggleFooterBar", L("底部提示栏", "Footer Hint Bar"), L("显示", "Shown"), L("隐藏", "Hidden"),
             config.show_footer_bar,
             L("显示底部状态与拖动/缩放提示栏；隐藏后内容区更大，仍可拖动右下角调整窗口大小。",
               "Show the bottom status & drag/resize hint bar (you can still resize from the bottom-right corner when hidden)."), 2},
            {"##ToggleOnlyLive", L("角色栏仅显示在场", "Active Characters Only"), L("已启用", "Enabled"), L("已关闭", "Disabled"),
             only_live_chars_,
             L("角色 Mod 侧栏默认只显示当前场景中已出场的角色（与侧栏「仅在场」按钮同步）。",
               "Filter the Character Mods sidebar to show only characters currently present in the scene."), 3},
        };
        const bool two_col = (avail_w >= 540.0f * s);
        const float col_gap = 8.0f * s;
        const float cell_w = two_col ? (avail_w - col_gap) * 0.5f : avail_w;
        const float cell_h = 40.0f * s;
        const ImVec2 base_p = ImGui::GetCursorScreenPos();
        for (int i = 0; i < 4; ++i) {
            const int row = two_col ? (i / 2) : i;
            const int col = two_col ? (i % 2) : 0;
            const ImVec2 pos(base_p.x + static_cast<float>(col) * (cell_w + col_gap),
                             base_p.y + static_cast<float>(row) * (cell_h + 7.0f * s));
            if (draw_setting_toggle_box(elems[i].id, elems[i].label, elems[i].badge_on, elems[i].badge_off,
                                        elems[i].value, elems[i].tip, pos, cell_w, cell_h)) {
                if (elems[i].action_id == 0) {
                    config.show_entity_badges = !config.show_entity_badges;
                    out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
                } else if (elems[i].action_id == 1) {
                    config.show_header_quick_controls = !config.show_header_quick_controls;
                    out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
                } else if (elems[i].action_id == 2) {
                    config.show_footer_bar = !config.show_footer_bar;
                    out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
                } else {
                    only_live_chars_ = !only_live_chars_;
                    out_events.push_back({UiPanelEvent::Kind::SavePanelMemory, {}, -1, 0, 0.0, {}, {}});
                }
            }
        }
        const int rows = two_col ? 2 : 4;
        ImGui::SetCursorScreenPos(ImVec2(base_p.x, base_p.y + static_cast<float>(rows) * (cell_h + 7.0f * s)));
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
    }

    // ========================================================================
    // Section 2: 内置功能 / Built-in Features
    // ========================================================================
    ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
    RenderSectionHeader(L("内置功能", "Built-in Features"), "fx", res_mut, s);

    if (draw_setting_toggle(
            "##ToggleCamAntiFade",
            L("镜头近距防虚化", "Disable Close-Camera & Proximity Fade"),
            L("已启用", "Enabled"), L("已关闭", "Disabled"),
            config.disable_camera_fade,
            L("默认开启：内置关闭主控角色近镜头虚化、NPC/路人贴近镜头虚化，以及角色互相靠太近时的虚化（零每帧轮询，关闭后自动还原原版数值）。",
              "On by default: prevents close-camera fade on characters/NPCs/passersby and character-to-character proximity fade (zero per-frame polling, cleanly restores vanilla values when disabled)."))) {
        config.disable_camera_fade = !config.disable_camera_fade;
        out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
    }

    if (draw_setting_toggle(
            "##ToggleHideUid",
            L("隐藏游戏 UID", "Hide Game UID"),
            L("已隐藏", "Hidden"), L("显示中", "Visible"),
            config.hide_uid,
            L("隐藏画面可见 UID（左下角常驻 UID、个人资料页 UID、拍照分享 UID），保留网络延迟显示。\n零每帧轮询，关闭后无损恢复原版显示；不受 F11 暂停影响，防止切回原版模型时泄露 UID。\n如需追加隐藏测试提示等控件，可在 game_profile.user.ini 的 [HideUid] 中添加 widget.add.0=...。",
              "Hides visible in-game UID widgets (bottom HUD UID, Profile UID, Photo Mode Share UID) while preserving the network ping indicator.\nZero per-frame polling; cleanly restores original visibility when disabled; stays active during F11 pause.\nAdd custom rules in game_profile.user.ini under [HideUid] via widget.add.0=..."))) {
        config.hide_uid = !config.hide_uid;
        out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
    }

    if (draw_setting_toggle(
            "##ToggleSyncUiPreview",
            L("编队与菜单预览同步换装", "Sync Outfits in Team & Menu Previews"),
            L("已同步", "Synced"), L("仅场景", "World Only"),
            config.sync_ui_preview_with_world,
            L("开启后，在角色菜单、编队与预览界面中也会同步显示当前的服装开关与材质状态。",
              "When enabled, character menus, party screens, and 3D UI previews mirror your active outfit & material states."))) {
        config.sync_ui_preview_with_world = !config.sync_ui_preview_with_world;
        out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
    }

    if (draw_setting_toggle(
            "##ToggleGlobalMatScope",
            L("全局材质规则对原版角色生效", "Apply Global Material Rules to Vanilla Characters"),
            L("全部角色", "All Chars"), L("仅Mod角色", "Mods Only"),
            !config.material_mods_only,
            L("默认关闭：全局材质规则仅作用于已装 SPF 角色 Mod 的网格，保持严格正向白名单零额外开销。\n开启后：同步作用于所有原版无 Mod 角色与头/发网格（仍会自动跳过武器、场景与特效）。",
              "Off by default: global material rules only affect managed SPF character mods (strict zero-overhead whitelist).\nWhen enabled: also applies to vanilla characters while skipping weapons, props, and VFX."))) {
        config.material_mods_only = !config.material_mods_only;
        out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
    }

    // ========================================================================
    // Section 3: 快捷键与热重载 / Hotkeys & Hot-Reload
    // ========================================================================
    ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
    RenderSectionHeader(L("快捷键与热重载", "Hotkeys & Hot-Reload"), "accessory", res_mut, s);

    // 3.1) Multi-Character Hotkey Policy 2-Pill Row
    {
        const float rh = 44.0f * s;
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const ImVec2 p1(p0.x + avail_w, p0.y + rh);
        const float cy = p0.y + rh * 0.5f;
        dl->AddRectFilled(p0, p1, ToCol32(palette_.row_card_bg), 8.0f * s);
        dl->AddRect(p0, p1, ToCol32(palette_.row_card_border), 8.0f * s, 0, 1.0f);

        const bool world_first = EqualsIgnoreCase(config.hotkey_conflict_policy, "world_first");
        const char* all_lbl = L("全部在场", "All Active");
        const char* wf_lbl = L("仅主控优先", "Player First");
        const float ph = 26.0f * s;
        const float wfw = std::max(84.0f * s, ImGui::CalcTextSize(wf_lbl).x + 20.0f * s);
        const float allw = std::max(84.0f * s, ImGui::CalcTextSize(all_lbl).x + 20.0f * s);
        const float wfx = p1.x - 12.0f * s - wfw;
        const float allx = wfx - 6.0f * s - allw;

        const char* title = L("多角色同场按键策略", "Multi-Character Hotkey Policy");
        const ImVec2 tts = ImGui::CalcTextSize(title);
        dl->PushClipRect(ImVec2(p0.x + 14.0f * s, p0.y + 4.0f * s), ImVec2(std::max(p0.x + 60.0f * s, allx - 10.0f * s), p1.y - 4.0f * s), true);
        dl->AddText(ImVec2(p0.x + 14.0f * s, cy - tts.y * 0.5f), ToCol32(palette_.text_primary), title);
        dl->PopClipRect();

        ImGui::SetCursorScreenPos(ImVec2(p0.x + 14.0f * s, p0.y + 4.0f * s));
        ImGui::InvisibleButton("##SetHkPolicyTip", ImVec2(std::max(40.0f * s, allx - p0.x - 24.0f * s), rh - 8.0f * s));
        if (ImGui::IsItemHovered()) {
            ShowWrappedTooltip(
                L("当画面中同时存在多个共用同一快捷键的角色时：\n• 全部在场：屏幕内全部匹配角色同时响应。\n• 仅主控优先：仅优先触发当前主控角色。",
                  "Controls what happens when multiple on-screen characters share the same hotkey:\n• All Active: triggers every active matching mod.\n• Player First: prioritizes the currently controlled player character in World."),
                s);
        }

        ImGui::SetCursorScreenPos(ImVec2(allx, cy - ph * 0.5f));
        if (DrawGlassButton(
                "##SetHkAllActive", all_lbl, ImVec2(allw, ph), 6.0f * s,
                ToCol32(!world_first ? palette_.state1_bg : palette_.pill_dark_bg),
                ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(!world_first ? palette_.state1_border : palette_.pill_outline),
                ToCol32(!world_first ? palette_.text_primary : palette_.text_secondary))) {
            if (world_first) {
                config.hotkey_conflict_policy = "all_active";
                out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(wfx, cy - ph * 0.5f));
        if (DrawGlassButton(
                "##SetHkWorldFirst", wf_lbl, ImVec2(wfw, ph), 6.0f * s,
                ToCol32(world_first ? palette_.state1_bg : palette_.pill_dark_bg),
                ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(world_first ? palette_.state1_border : palette_.pill_outline),
                ToCol32(world_first ? palette_.text_primary : palette_.text_secondary))) {
            if (!world_first) {
                config.hotkey_conflict_policy = "world_first";
                out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y + 7.0f * s));
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
    }

    // 3.2) Auto Hot-Reload Toggle Row
    if (draw_setting_toggle(
            "##ToggleAutoHotReload",
            L("文件改动自动热重载", "Auto Hot-Reload on File Change"),
            L("已启用", "Enabled"), L("仅手动 F10", "Manual (F10)"),
            config.auto_hot_reload,
            L("自动监听 AuroraMods、_SPF\\logic 与 spf.ini 的文件变更，300ms 防抖后自动热重载；关闭后仅按 F10 手动重载。",
              "Automatically watches AuroraMods, _SPF\\logic, and spf.ini for edits and hot-reloads after a 300ms debounce."))) {
        config.auto_hot_reload = !config.auto_hot_reload;
        out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
    }

    // 3.3) Compact Global Keys Hint + Save Settings Button
    {
        char hk_buf[224];
        std::snprintf(
            hk_buf, sizeof(hk_buf),
            L("全局键: 面板 %s  ·  重载 %s  ·  暂停 %s  ·  强制窗口 %s",
              "Global Keys: Panel %s  ·  Reload %s  ·  Pause %s  ·  Force ASI %s"),
            config.toggle_panel_key.IsBound() ? config.toggle_panel_key.display_name.c_str() : "Ins",
            config.reload_controls_key.IsBound() ? config.reload_controls_key.display_name.c_str() : "F10",
            config.toggle_global_pause_key.IsBound() ? config.toggle_global_pause_key.display_name.c_str() : "F11",
            config.force_asi_panel_key.IsBound() ? config.force_asi_panel_key.display_name.c_str() : "Ctrl+Ins");
        ImGui::TextColored(muted_col, "%s", hk_buf);
        ImGui::Dummy(ImVec2(0.0f, 4.0f * s));
    }

    const char* save_cfg_lbl = L("保存当前设置 (spf.ini)", "Save Settings (spf.ini)");
    const float save_cfg_w = std::max(174.0f * s, ImGui::CalcTextSize(save_cfg_lbl).x + 24.0f * s);
    if (DrawGlassButton(
            "##SaveGlobalCfg", save_cfg_lbl, ImVec2(save_cfg_w, 30.0f * s), 7.0f * s,
            ToCol32(palette_.tab_selected_bg), ToCol32(palette_.pill_btn_active_bg),
            ToCol32(palette_.pill_btn_active_bg), ToCol32(palette_.tab_selected_border),
            ToCol32(palette_.text_primary))) {
        out_events.push_back({UiPanelEvent::Kind::SaveGlobalConfig, {}, -1, 0, 0.0, {}, {}});
    }

    // ========================================================================
    // Section 4: 扩展工具与诊断 / Tools & Diagnostics
    // ========================================================================
    ImGui::Dummy(ImVec2(0.0f, 10.0f * s));
    RenderSectionHeader(L("扩展工具与诊断", "Tools & Diagnostics"), "clothes", res_mut, s);

    if (third_party_paks) {
        const bool scan_updated =
            third_party_paks->scanned &&
            (!prev_pak_scanned_ || third_party_paks->paks.size() != prev_pak_count_ ||
             third_party_paks->status_msg != prev_pak_status_);
        if (scan_updated) {
            if (!third_party_paks->paks.empty() || !third_party_paks->status_msg.empty()) {
                show_third_party_import_ = true;
            }
            // Prune stale entries from import_unlock_ppabp_ so removed/imported Paks never accumulate!
            if (!import_unlock_ppabp_.empty()) {
                std::unordered_set<std::string> live_keys;
                for (const auto& pk : third_party_paks->paks) {
                    live_keys.insert(!pk.mod_dir.empty() ? pk.mod_dir : pk.utoc_path);
                }
                for (auto it = import_unlock_ppabp_.begin(); it != import_unlock_ppabp_.end(); ) {
                    if (live_keys.count(it->first) == 0) it = import_unlock_ppabp_.erase(it);
                    else ++it;
                }
            }
        }
        prev_pak_scanned_ = third_party_paks->scanned;
        prev_pak_count_ = third_party_paks->paks.size();
        prev_pak_status_ = third_party_paks->status_msg;
    }

    const char* pak_drawer_lbl = show_third_party_import_
        ? L("▾ 收起第三方 Pak 导入", "▾ Hide Third-Party Pak Import")
        : L("▸ 第三方 Pak 导入（为无 mod.ini 的角色 Pak 一键生成清单）",
            "▸ Third-Party Pak Import (Generate mod.ini for Pak-only Mods)");
    if (DrawGlassButton(
            "##TogglePakImport", pak_drawer_lbl, ImVec2(avail_w, 26.0f * s), 6.0f * s,
            ToCol32(palette_.pill_dark_bg), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
            ToCol32(palette_.row_card_border), ToCol32(palette_.text_secondary))) {
        show_third_party_import_ = !show_third_party_import_;
    }

    if (show_third_party_import_) {
        ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
        ImGui::TextColored(muted_col, "%s",
                           L("为无 mod.ini 的第三方角色 Pak 一键生成清单，导入后即可在「角色 → 材质槽」配置显隐、透明度与快捷键。",
                             "Generate a manifest for third-party character Paks without mod.ini, then configure visibility, opacity & hotkeys under Characters -> Materials."));
        ImGui::Dummy(ImVec2(0.0f, 5.0f * s));

        const char* scan_lbl = L("扫描第三方 Pak", "Scan Third-Party Paks");
        const float scan_w = std::max(128.0f * s, ImGui::CalcTextSize(scan_lbl).x + 22.0f * s);
        if (DrawGlassButton(
                "##ScanThirdPartyPaks", scan_lbl, ImVec2(scan_w, 28.0f * s), 7.0f * s,
                ToCol32(palette_.state1_bg), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                ToCol32(palette_.state1_border), ToCol32(palette_.text_primary))) {
            out_events.push_back({UiPanelEvent::Kind::ScanThirdPartyPaks, {}, -1, 0, 0.0, {}, {}});
        }
        if (third_party_paks && !third_party_paks->status_msg.empty()) {
            ImGui::SameLine(0.0f, 10.0f * s);
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(palette_.text_secondary, "%s", third_party_paks->status_msg.c_str());
        }

        if (third_party_paks && !third_party_paks->paks.empty()) {
            ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
            for (size_t pi = 0; pi < third_party_paks->paks.size(); ++pi) {
                const auto& pak = third_party_paks->paks[pi];
                const std::string target_key = !pak.mod_dir.empty() ? pak.mod_dir : pak.utoc_path;
                bool& unlock_ppabp = import_unlock_ppabp_[target_key];

                const float rh = 44.0f * s;
                ImGui::PushID(13500 + static_cast<int>(pi));
                const ImVec2 p0 = ImGui::GetCursorScreenPos();
                const ImVec2 p1(p0.x + avail_w, p0.y + rh);
                const float cy = p0.y + rh * 0.5f;
                const bool has_conflict = !pak.conflict_mods.empty();

                dl->AddRectFilled(p0, p1, ToCol32(palette_.row_card_bg), 8.0f * s);
                dl->AddRect(p0, p1,
                            ToCol32(has_conflict ? palette_.warn_amber : palette_.row_card_border),
                            8.0f * s, 0, has_conflict ? 1.2f : 1.0f);

                const char* imp_lbl = L("导入", "Import");
                const float imp_w = std::max(56.0f * s, ImGui::CalcTextSize(imp_lbl).x + 16.0f * s);
                const float bh = 25.0f * s;
                float rx = p1.x - 10.0f * s - imp_w;
                ImGui::SetCursorScreenPos(ImVec2(rx, cy - bh * 0.5f));
                if (DrawGlassButton(
                        "##ImpPakBtn", imp_lbl, ImVec2(imp_w, bh), 6.0f * s,
                        ToCol32(palette_.tab_selected_bg), ToCol32(palette_.pill_btn_active_bg),
                        ToCol32(palette_.pill_btn_active_bg), ToCol32(palette_.tab_selected_border),
                        ToCol32(palette_.text_primary))) {
                    UiPanelEvent ev;
                    ev.kind = UiPanelEvent::Kind::ImportThirdPartyPak;
                    ev.binding_id = target_key;
                    ev.sub_index = (pak.abp_count > 0 && unlock_ppabp) ? 1 : 0;
                    out_events.push_back(std::move(ev));
                }

                if (pak.abp_count > 0) {
                    const char* plbl = unlock_ppabp ? L("解锁物理*", "Unlock Phys*") : L("解锁物理", "Unlock Phys");
                    const float pw = std::max(72.0f * s, ImGui::CalcTextSize(plbl).x + 14.0f * s);
                    rx -= (6.0f * s + pw);
                    ImGui::SetCursorScreenPos(ImVec2(rx, cy - bh * 0.5f));
                    if (DrawGlassButton(
                            "##ImpUnlockPhys", plbl, ImVec2(pw, bh), 6.0f * s,
                            ToCol32(unlock_ppabp ? palette_.state1_bg : palette_.pill_dark_bg),
                            ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
                            ToCol32(unlock_ppabp ? palette_.state1_border : palette_.pill_outline),
                            ToCol32(unlock_ppabp ? palette_.text_primary : palette_.text_secondary))) {
                        unlock_ppabp = !unlock_ppabp;
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::BeginTooltip();
                        ImGui::PushTextWrapPos(std::max(280.0f, 380.0f * s));
                        ImGui::Text(
                            L("检测到后处理动画蓝图 (%s)。勾选后将在导入时生成 [PhysicsLayer0]，使该物理在剧情与编队界面同样生效。",
                              "Detected PostProcess AnimBP (%s). Enable to emit [PhysicsLayer0] so physics also runs in cutscenes & party menus."),
                            pak.physics_abp_hint.empty() ? "ABP" : pak.physics_abp_hint.c_str());
                        ImGui::PopTextWrapPos();
                        ImGui::EndTooltip();
                    }
                }

                std::string info_line = pak.folder_name + L("  ·  网格×", "  ·  Meshes×") + std::to_string(pak.mesh_count);
                if (pak.abp_count > 0) info_line += std::string(L(" · 物理×", " · Physics×")) + std::to_string(pak.abp_count);
                if (has_conflict) info_line += std::string(L("  [共用网格: ", "  [Shared Mesh: ")) + pak.conflict_mods + "]";
                const ImVec2 its = ImGui::CalcTextSize(info_line.c_str());
                dl->PushClipRect(ImVec2(p0.x + 12.0f * s, p0.y + 4.0f * s), ImVec2(rx - 8.0f * s, p1.y - 4.0f * s), true);
                dl->AddText(ImVec2(p0.x + 12.0f * s, cy - its.y * 0.5f),
                            ToCol32(has_conflict ? palette_.warn_amber : palette_.text_primary),
                            info_line.c_str());
                dl->PopClipRect();

                ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y + 6.0f * s));
                ImGui::Dummy(ImVec2(0.0f, 0.0f));
                ImGui::PopID();
            }
        }
    }

    // Important alerts stay visible; developer telemetry & diagnostics fold cleanly by default
    ImGui::Dummy(ImVec2(0.0f, 8.0f * s));
    if (perf_snapshot && (perf_snapshot->morph_compat_tripped || perf_snapshot->physics_bridge_tripped)) {
        ImGui::TextColored(
            palette_.warn_amber,
            L("熔断保护已触发: %s%s（游戏版本偏移可能变化，请导出诊断快照并检查 ue54_offsets.ini）",
              "Circuit Breaker Tripped: %s%s(game offsets may have changed; export diagnostics dump & check ue54_offsets.ini)"),
            perf_snapshot->morph_compat_tripped ? L("[MorphCompat 熔断] ", "[MorphCompat Tripped] ") : "",
            perf_snapshot->physics_bridge_tripped ? L("[PhysicsBridge 熔断]", "[PhysicsBridge Tripped]") : "");
        ImGui::Dummy(ImVec2(0.0f, 4.0f * s));
    }
    if (!store.LastReloadErrors().empty() || !store.LastReloadWarnings().empty()) {
        ImGui::TextColored(
            palette_.warn_amber,
            L("最近一次加载诊断: %zu 项错误 / %zu 项警告", "Last Reload Diagnostics: %zu Error(s) / %zu Warning(s)"),
            store.LastReloadErrors().size(), store.LastReloadWarnings().size());
        const size_t max_err = std::min<size_t>(store.LastReloadErrors().size(), 3u);
        for (size_t i = 0; i < max_err; ++i) {
            ImGui::TextColored(palette_.state2_accent, "  [ERR] %s", store.LastReloadErrors()[i].c_str());
        }
        const size_t max_warn = std::min<size_t>(store.LastReloadWarnings().size(), 3u);
        for (size_t i = 0; i < max_warn; ++i) {
            ImGui::TextColored(palette_.text_secondary, "  [WARN] %s", store.LastReloadWarnings()[i].c_str());
        }
        ImGui::Dummy(ImVec2(0.0f, 4.0f * s));
    }

    const char* diag_lbl = show_perf_diagnostics_
        ? L("▾ 收起运行状态与诊断", "▾ Hide Runtime Status & Diagnostics")
        : L("▸ 运行状态与诊断 (性能统计 / 图标缓存 / 导出快照)", "▸ Runtime Status & Diagnostics (Perf / Icon Cache / Dump)");
    if (DrawGlassButton(
            "##TogglePerfDiag", diag_lbl, ImVec2(avail_w, 26.0f * s), 6.0f * s,
            ToCol32(palette_.pill_dark_bg), ToCol32(palette_.tab_hover_bg), ToCol32(palette_.tab_selected_bg),
            ToCol32(palette_.row_card_border), ToCol32(palette_.text_secondary))) {
        show_perf_diagnostics_ = !show_perf_diagnostics_;
    }

    if (show_perf_diagnostics_) {
        ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
        if (perf_snapshot) {
            const float ch = 117.0f * s;
            const ImVec2 cp0 = ImGui::GetCursorScreenPos();
            const ImVec2 cp1(cp0.x + avail_w, cp0.y + ch);
            dl->AddRectFilled(cp0, cp1, ToCol32(palette_.row_card_bg), 8.0f * s);
            dl->AddRect(cp0, cp1, ToCol32(palette_.row_card_border), 8.0f * s, 0, 1.0f);
            char line1[256];
            char line2[256];
            char line3[256];
            char line4[256];
            char line5[256];
            std::snprintf(
                line1, sizeof(line1),
                L("运行模式: %s  |  已绑定 Mod 网格: %zu  |  GUObjectArray: %d",
                  "Mode: %s  |  Tracked Mod Meshes: %zu  |  GUObjectArray: %d"),
                perf_snapshot->lifecycle_hooks_active
                    ? L("原生生命周期零轮询 (Event-Driven)", "Native Lifecycle (Event-Driven)")
                    : L("兼容回退模式", "Compat Fallback"),
                perf_snapshot->tracked_meshes,
                perf_snapshot->gobjects_count);
            std::snprintf(
                line2, sizeof(line2),
                L("生命周期事件: OnReg=%llu  OnUnreg=%llu  SetMesh=%llu  |  PE 命中/跳过: %llu / %llu",
                  "Lifecycle Events: OnReg=%llu  OnUnreg=%llu  SetMesh=%llu  |  PE Hit/Skip: %llu / %llu"),
                static_cast<unsigned long long>(perf_snapshot->on_register_events),
                static_cast<unsigned long long>(perf_snapshot->on_unregister_events),
                static_cast<unsigned long long>(perf_snapshot->set_skinned_events),
                static_cast<unsigned long long>(perf_snapshot->pe_hits),
                static_cast<unsigned long long>(perf_snapshot->pe_skips));
            std::snprintf(
                line3, sizeof(line3),
                L("无锁快速跳过: 非 Mod 网格 Hook=%llu 次 (正向白名单=%s)  |  非快捷键 WndProc=%llu 次",
                  "Lock-Free Skips: Non-Mod Hook=%llu (Whitelist=%s)  |  Unbound WndProc=%llu"),
                static_cast<unsigned long long>(perf_snapshot->hook_fast_skips),
                perf_snapshot->mod_whitelist_active ? "ON" : "OFF",
                static_cast<unsigned long long>(perf_snapshot->wndproc_key_fast_skips));
            std::snprintf(
                line4, sizeof(line4),
                L("GameThread 事件耗时: 最近 %lluus  均值 %lluus  峰值 %lluus  (总事件 %llu 次, 高频=%s)",
                  "GameThread Event Time: Last %lluus  Avg %lluus  Max %lluus  (Events=%llu, HiFreq=%s)"),
                static_cast<unsigned long long>(perf_snapshot->last_tick_us),
                static_cast<unsigned long long>(perf_snapshot->avg_tick_us),
                static_cast<unsigned long long>(perf_snapshot->max_tick_us),
                static_cast<unsigned long long>(perf_snapshot->event_ticks),
                perf_snapshot->high_freq_active ? "ON" : "IDLE(0Hz)");
            std::snprintf(
                line5, sizeof(line5),
                L("钩子单次峰值: Bind=%lluus  Ctx=%lluus  ShowDetour=%lluus  UFunc=%lluus",
                  "Hook Max Latency: Bind=%lluus  Ctx=%lluus  ShowDetour=%lluus  UFunc=%lluus"),
                static_cast<unsigned long long>(perf_snapshot->bind_max_us),
                static_cast<unsigned long long>(perf_snapshot->ctx_max_us),
                static_cast<unsigned long long>(perf_snapshot->show_detour_max_us),
                static_cast<unsigned long long>(perf_snapshot->ufunc_max_us));
            dl->AddText(ImVec2(cp0.x + 14.0f * s, cp0.y + 9.0f * s), ToCol32(palette_.text_primary), line1);
            dl->AddText(ImVec2(cp0.x + 14.0f * s, cp0.y + 30.0f * s), ToCol32(muted_col), line2);
            dl->AddText(ImVec2(cp0.x + 14.0f * s, cp0.y + 51.0f * s), ToCol32(muted_col), line3);
            dl->AddText(ImVec2(cp0.x + 14.0f * s, cp0.y + 72.0f * s), ToCol32(muted_col), line4);
            dl->AddText(ImVec2(cp0.x + 14.0f * s, cp0.y + 93.0f * s), ToCol32(muted_col), line5);
            ImGui::SetCursorScreenPos(ImVec2(cp0.x, cp1.y + 8.0f * s));
            ImGui::Dummy(ImVec2(0.0f, 0.0f));
        }

        ImGui::TextColored(muted_col,
                           L("外部图标缓存: 缓存 %zu 项  |  已上传 GPU %zu 张  |  显存 %.2f / %.0f MB (LRU)",
                             "External Icon Cache: %zu Cached  |  %zu GPU Uploaded  |  VRAM %.2f / %.0f MB (LRU)"),
                           resources.CachedCount(), resources.UploadedGpuCount(),
                           static_cast<double>(resources.TotalGpuBytes()) / (1024.0 * 1024.0),
                           static_cast<double>(resources.MaxGpuBytes()) / (1024.0 * 1024.0));
        ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
        const char* dump_lbl = L("导出诊断快照 (diagnostics_dump.txt)", "Export Diagnostics (diagnostics_dump.txt)");
        const float dump_w = std::max(246.0f * s, ImGui::CalcTextSize(dump_lbl).x + 24.0f * s);
        if (DrawGlassButton(
                "##ExportDiagDump", dump_lbl, ImVec2(dump_w, 30.0f * s), 7.0f * s,
                ToCol32(palette_.pill_dark_bg), ToCol32(palette_.tab_hover_bg),
                ToCol32(palette_.tab_selected_bg), ToCol32(palette_.pill_outline),
                ToCol32(palette_.text_primary))) {
            out_events.push_back({UiPanelEvent::Kind::ExportDiagnosticsDump, {}, -1, 0, 0.0, {}, {}});
        }
    }
}

bool SpfModHubPanel::CaptureShortcut(uint32_t vk, uint8_t modifiers) {
    if (!IsOpen() || !shortcut_capture_.Press(vk, modifiers)) return false;
    const auto& spec = shortcut_capture_.Binding();
    if (capture_target_ == ShortcutCaptureTarget::NewSlotGroup) {
        if (spec.IsBound()) slot_grp_hotkey_ = spec;
        capture_target_ = ShortcutCaptureTarget::None;
        return true;
    }
    if (capture_target_ == ShortcutCaptureTarget::PresetCycleKey ||
        capture_target_ == ShortcutCaptureTarget::ExistingSlotGroup) {
        if (spec.IsBound()) {
            pending_captured_key_ = spec;
            has_pending_captured_key_ = true;
        } else {
            capture_target_ = ShortcutCaptureTarget::None;
            capture_group_index_ = -1;
        }
        return true;
    }
    if (spec.IsBound()) {
        const auto name = FormatKeyBinding(spec.vk, kModNone);
        std::snprintf(rebind_key_buf_, sizeof(rebind_key_buf_), "%s", name.c_str());
        rebind_alt_ = (spec.modifiers & kModAlt) != 0;
        rebind_ctrl_ = (spec.modifiers & kModCtrl) != 0;
        rebind_shift_ = (spec.modifiers & kModShift) != 0;
    }
    return true;
}

void SpfModHubPanel::RenderRebindPopup(std::vector<UiPanelEvent>& out_events) {
    if (rebind_open_) {
        shortcut_capture_.Cancel();
        capture_target_ = ShortcutCaptureTarget::RebindModal;
        const auto current = ParseKeyBinding(rebind_key_buf_);
        const auto name = current.IsBound() ? FormatKeyBinding(current.vk, kModNone) : "None";
        std::snprintf(rebind_key_buf_, sizeof(rebind_key_buf_), "%s", name.c_str());
        ImGui::OpenPopup("SPF_Rebind_Modal");
        rebind_open_ = false;
    }
    if (ImGui::BeginPopupModal("SPF_Rebind_Modal", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text(L("修改快捷键: %s", "Rebind Hotkey: %s"), rebind_label_.c_str());
        if (ImGui::Button(shortcut_capture_.Listening()
                              ? L("请按组合键，Esc 取消录入", "Press a key combo, Esc to cancel")
                              : L("按键录入", "Record Key"))) {
            capture_target_ = ShortcutCaptureTarget::RebindModal;
            shortcut_capture_.Start();
        }
        ImGui::SameLine();
        if (ImGui::Button(L("清空按键", "Clear"))) {
            shortcut_capture_.Cancel();
            std::snprintf(rebind_key_buf_, sizeof(rebind_key_buf_), "None");
            rebind_alt_ = rebind_ctrl_ = rebind_shift_ = false;
        }
        ImGui::BeginDisabled(shortcut_capture_.Listening());
        ImGui::InputText(L("按键名 (如 NumPad1 / F7 / None)", "Key Name (e.g. NumPad1 / F7 / None)"),
                         rebind_key_buf_, sizeof(rebind_key_buf_));
        ImGui::Checkbox("Alt", &rebind_alt_);
        ImGui::SameLine();
        ImGui::Checkbox("Ctrl", &rebind_ctrl_);
        ImGui::SameLine();
        ImGui::Checkbox("Shift", &rebind_shift_);

        const auto key = TrimCopy(rebind_key_buf_);
        const bool valid = ParseKeyBinding(key).IsBound() || EqualsIgnoreCase(key, "none");
        if (!valid) ImGui::TextUnformatted(L("未识别此按键，请重新录入。", "Unrecognized key name; please record again."));
        ImGui::BeginDisabled(!valid);
        if (ImGui::Button(L("确认保存", "Save"))) {
            uint8_t mod = kModNone;
            if (rebind_alt_) mod |= kModAlt;
            if (rebind_ctrl_) mod |= kModCtrl;
            if (rebind_shift_) mod |= kModShift;
            KeyBindingSpec spec = ParseKeyBinding(rebind_key_buf_);
            if (spec.IsBound()) {
                spec.modifiers |= mod;
                spec.display_name = FormatKeyBinding(spec.vk, spec.modifiers);
            }
            out_events.push_back({UiPanelEvent::Kind::SetKeyOverride, rebind_mod_id_, -1, 0, 0.0,
                                  rebind_binding_id_, spec});
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button(L("取消", "Cancel"))) {
            shortcut_capture_.Cancel();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

} // namespace spf
