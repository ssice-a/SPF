#pragma once

#include "core/spf_types.h"

#include <array>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace spf {

// Update-resilient external game profile loaded from _SPF\game_profile.ini (zero C++ hardcoding!).
struct GameProfileConfig {
    std::vector<std::pair<std::string, std::string>> character_names; // lower key -> display_zh
    std::vector<std::string> translucent_parents;
    std::string opacity_param;
    std::string opacity_masked_param;
    std::vector<std::pair<std::string, float>> translucent_reset_scalars; // e.g. ("Fresnel Rim Only", 0.0f)
    std::string dissolve_direct_parent;
    std::string dissolve_flowmap_parent;
};

struct GlobalConfig {
    KeyBindingSpec toggle_panel_key;        // Default: Insert (INS) — configurable in spf.ini
    KeyBindingSpec force_asi_panel_key;     // Default: Ctrl+Insert — always opens ASI layered panel
    KeyBindingSpec reload_controls_key;     // Default: F10 (non-swallowing by default for Aurora compatibility)
    KeyBindingSpec toggle_global_pause_key; // Default: F11

    std::string mods_dir;
    std::string assets_dir = "SPF\\assets";
    std::string state_file = "SPF\\state.ini";
    std::string ue_offsets_file = "SPF\\ue54_offsets.ini";
    std::string game_profile_file = "SPF\\game_profile.ini";
    std::string log_file = "SPF\\spf.log";

    std::string theme = "modhub_acrylic";
    std::string language = "zh";            // "zh" (Chinese) | "en" (English)
    std::string ui_frontend = "asi";        // "asi" (default safe layered panel) | "umg_shell" | "auto"
    std::string active_shell;               // Optional preferred UMG shell mod_id
    float ui_scale = 1.0f;
    float background_opacity = 0.88f;
    std::string font_path = "C:\\Windows\\Fonts\\msyh.ttc";
    float font_size = 16.0f;
    bool sync_ui_preview_with_world = true;
    bool show_entity_badges = true;

    std::string hotkey_conflict_policy = "all_active"; // "all_active" (default: all on-screen mods) | "world_first"
    bool material_mods_only = true;
    bool auto_hot_reload = true;
    bool swallow_reload_key = false;
    bool enable_zero_flicker_guard = true;
    bool reset_physics_on_teleport = true;
    bool disable_camera_fade = false;
    std::string log_level = "info";

    static GlobalConfig Defaults();
};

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

} // namespace spf
