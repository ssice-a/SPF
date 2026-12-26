#pragma once

#include "core/spf_types.h"

#include <array>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace spf {

// Update-resilient external game profile loaded from _SPF\game_profile.ini
// (+ optional _SPF\game_profile.user.ini overlay — zero C++ hardcoding!).
struct AntiFadeMpcRule {
    std::string asset_path;
    std::string param_name;
    float disable_value = 0.0f;
    float restore_value = 0.0f;
};

struct AntiFadeCvarRule {
    std::string name;
    std::string disable_value;
    std::string restore_value;
};

struct AntiFadeFieldRule {
    std::string system_class; // e.g. "NPCFlowManager"
    std::string config_prop;  // e.g. "NPCFlowConfig"
    std::string struct_prop;  // Optional nested UStruct property, e.g. "DPlayerCollisionData"
    std::string field_prop;   // Float property name, e.g. "CollisionFadeRadius"
    float target_value = 0.0f;
};

struct AntiFadeProfileConfig {
    std::string ignore_dither_system;
    std::string ignore_dither_func;
    int64_t ignore_dither_reason = 4; // ECameraIgnoreDitherReason::CameraDebugger = 4
    std::vector<AntiFadeFieldRule> field_rules;
    std::vector<AntiFadeCvarRule> cvars;
    std::vector<AntiFadeMpcRule> mpc_scalars;

    static AntiFadeProfileConfig Defaults();
};

struct HideUidWidgetRule {
    std::string widget_class;      // e.g. "UMG_Common_BottomPlayerInfo_C"
    std::string child_widget;      // Empty = hide the root UUserWidget itself
    uint8_t hidden_visibility = 1; // ESlateVisibility: 1=Collapsed, 2=Hidden
};

struct HideUidProfileConfig {
    std::vector<HideUidWidgetRule> widget_rules;

    static HideUidProfileConfig Defaults();
};

struct GameProfileConfig {
    int profile_version = 0;
    std::vector<std::pair<std::string, std::string>> character_names; // optional user alias: lower key -> display label
    std::vector<std::string> translucent_parents;
    std::string opacity_param;
    std::string opacity_masked_param;
    std::vector<std::pair<std::string, float>> translucent_reset_scalars; // e.g. ("Fresnel Rim Only", 0.0f)
    uint32_t morph_usage_bit_override = 0; // 0 = auto / default 0x20
    std::string dissolve_direct_parent;
    std::string dissolve_direct_progress;
    std::string dissolve_direct_edge_color;
    std::string dissolve_flowmap_parent;
    std::string dissolve_flowmap_progress;
    std::string dissolve_flowmap_edge_color;
    AntiFadeProfileConfig anti_fade = AntiFadeProfileConfig::Defaults();
    HideUidProfileConfig hide_uid = HideUidProfileConfig::Defaults();
};

struct GlobalConfig {
    KeyBindingSpec toggle_panel_key;        // Default: Insert (INS) — configurable in spf.ini
    KeyBindingSpec force_asi_panel_key;     // Default: Ctrl+Insert — always opens ASI layered panel
    KeyBindingSpec reload_controls_key;     // Default: F10 (non-swallowing by default for Aurora compatibility)
    KeyBindingSpec toggle_global_pause_key; // Default: F11

    std::string mods_dir;        // Empty / "auto" = auto-discover all manager folders under Content\Paks\; supports '|'-separated (or quoted ';'-separated) multi-paths
    std::string extra_mods_dirs; // Optional '|'-separated (or multiline / quoted ';') extra mod roots scanned in addition to auto-discovered roots
    std::string assets_dir = "SPF\\assets";
    std::string state_file = "SPF\\state.ini";
    std::string ue_offsets_file = "SPF\\ue54_offsets.ini";
    std::string game_profile_file = "SPF\\game_profile.ini";
    std::string log_file = "SPF\\spf.log";

    std::string theme = "modhub_acrylic";
    std::string language = "auto";          // "auto" (OS UI language) | "zh" | "zh-tw" | "en" | "ja" | "ko" | "ru" | custom i18n code
    bool auto_translate_mod_labels = true;  // Offline bidirectional glossary auto-translation for single-language mod.ini labels
    std::string ui_frontend = "asi";        // "asi" (default safe layered panel) | "umg_shell" | "auto"
    std::string active_shell;               // Optional preferred UMG shell mod_id
    float ui_scale = 1.0f;
    float background_opacity = 0.88f;
    std::string font_path = "C:\\Windows\\Fonts\\msyh.ttc";
    float font_size = 16.0f;
    bool sync_ui_preview_with_world = true;
    bool show_entity_badges = true;
    bool show_header_quick_controls = true;
    bool show_footer_bar = true;

    std::string hotkey_conflict_policy = "all_active"; // "all_active" (default: all on-screen mods) | "world_first"
    bool material_mods_only = true;
    bool auto_hot_reload = true;
    bool swallow_reload_key = false;
    bool enable_zero_flicker_guard = true;
    bool reset_physics_on_teleport = true;
    bool disable_camera_fade = true;
    bool hide_uid = true;
    std::string log_level = "info";

    static GlobalConfig Defaults();
};

// Resolves effective UI language: "en" -> true, "zh" -> false, "auto"/empty -> Windows UI language
// (Chinese for LANG_CHINESE, English for all other locales).
bool ResolveIsEnglishLanguage(std::string_view lang_cfg);

// Structured editable draft for a character mesh's custom slot visibility, opacity, presets & hotkey groups.
// Serializes cleanly to standard SPF mod.ini v1 (_SPF\custom\<slug>\mod.ini) and round-trips back losslessly.
struct CustomSlotOpacitySpec {
    int slot_index = 0;
    float opacity = 1.0f;
    bool translucent_mode = true;
};

struct CustomSlotPresetEntry {
    std::string label;
    std::vector<int> hidden_slots;
    std::vector<CustomSlotOpacitySpec> opacities;
    bool from_author_capture = false;
};

struct CustomSlotGroupEntry {
    std::string id;
    std::string label;
    std::vector<int> slots;
    KeyBindingSpec hotkey;
    bool toggle_opacity = false;   // false: show/hide toggle; true: default <-> target_opacity toggle
    float target_opacity = 0.35f;
    bool translucent_mode = true;
};

struct CustomSlotMaterialEdit {
    bool has_opacity = false;
    float opacity = 1.0f;
    bool translucent_mode = true;
    std::unordered_map<std::string, float> scalars;
    std::unordered_map<std::string, std::array<float, 4>> vectors;
};

struct CustomPhysicsLayerSpec {
    std::string ppabp_path;
    bool allow_when_disabled = false;
};

struct CustomMeshProfileDraft {
    std::string mod_id;
    std::string display_name;
    std::string display_name_en;
    std::string author;
    std::string asset_path;
    std::string short_name;
    std::vector<std::string> extra_asset_paths;
    std::string author_wbp_path;
    std::vector<CustomPhysicsLayerSpec> physics_layers;
    KeyBindingSpec preset_cycle_key;
    std::vector<CustomSlotPresetEntry> presets;
    std::vector<CustomSlotGroupEntry> slot_groups;
    std::unordered_map<int, bool> baseline_visibility;
    std::unordered_map<int, CustomSlotMaterialEdit> baseline_material;

    bool IsEmpty() const {
        return presets.empty() && slot_groups.empty() && baseline_visibility.empty() && baseline_material.empty();
    }
};

std::string SerializeCustomMeshProfileIni(
    const CustomMeshProfileDraft& draft,
    const std::string& default_translucent_parent = {},
    const std::string& default_opacity_param = {});
bool LoadCustomMeshProfileFromIni(const std::string& ini_path, CustomMeshProfileDraft& out_draft);

bool LoadGlobalConfig(const std::string& ini_path, GlobalConfig& out_cfg, std::string* out_error = nullptr);
bool SaveGlobalConfig(const std::string& ini_path, const GlobalConfig& cfg, std::string* out_error = nullptr);
bool LoadGameProfileConfig(const std::string& ini_path, GameProfileConfig& out_profile, std::string* out_error = nullptr);
bool LoadGameProfileWithUserOverlay(
    const std::string& base_ini_path,
    GameProfileConfig& out_profile,
    std::string* out_error = nullptr,
    bool* out_loaded_user = nullptr);
std::string ComputeUserGameProfilePath(const std::string& base_ini_path);

} // namespace spf
