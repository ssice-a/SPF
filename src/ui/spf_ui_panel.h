#pragma once

#include "assets/spf_resource_manager.h"
#include "core/spf_config.h"
#include "core/spf_i18n.h"
#include "core/spf_input_router.h"
#include "core/spf_state_store.h"
#include "ue/spf_ue_types.h"
#include "ui/spf_ui_theme.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace spf {

// Resolve a character display label using external game_profile.ini [CharacterNames] (zero C++ hardcoding!)
// with clean generic fallback from /Hero/<Name>/ or SK_<Name> when no profile entry matches.
std::string FormatFriendlyCharacterName(
    std::string_view asset_path,
    std::string_view short_name,
    const GameProfileConfig* game_profile = nullptr,
    bool english_only = false);

// Capture only the next key-down delivered to our own rebind dialog.
class ShortcutCapture {
public:
    void Start() { binding_ = {}; listening_ = true; }
    void Cancel() { listening_ = false; }
    bool Listening() const { return listening_; }
    const KeyBindingSpec& Binding() const { return binding_; }
    bool Press(uint32_t vk, uint8_t modifiers) {
        if (!listening_ || !vk || vk > 255) return false;
        if ((vk >= 0x10 && vk <= 0x12) || (vk >= 0xA0 && vk <= 0xA5) || vk == 0x5B || vk == 0x5C)
            return true; // Modifier only.
        listening_ = false;
        if (vk != 0x1B) binding_ = {vk, modifiers, FormatKeyBinding(vk, modifiers)};
        return true;
    }
private:
    bool listening_ = false;
    KeyBindingSpec binding_;
};

struct EntityCountSummary {
    int world_count = 0;
    int npc_count = 0;
    int cutscene_count = 0;
    int ui_count = 0;

    int Total() const { return world_count + npc_count + cutscene_count + ui_count; }
};

struct SpfPerfSnapshot {
    bool lifecycle_hooks_active = false;
    bool high_freq_active = false;
    bool mod_whitelist_active = false;
    uint64_t event_ticks = 0;
    uint64_t last_tick_us = 0;
    uint64_t avg_tick_us = 0;
    uint64_t max_tick_us = 0;
    uint64_t on_register_events = 0;
    uint64_t on_unregister_events = 0;
    uint64_t set_skinned_events = 0;
    uint64_t hook_fast_skips = 0;
    uint64_t wndproc_key_fast_skips = 0;
    uint64_t pe_hook_calls = 0;
    uint64_t pe_hits = 0;
    uint64_t pe_skips = 0;
    uint64_t bind_max_us = 0;
    uint64_t ctx_max_us = 0;
    uint64_t show_detour_max_us = 0;
    uint64_t ufunc_max_us = 0;
    uint64_t total_hook_us = 0;
    size_t tracked_meshes = 0;
    int32_t gobjects_count = 0;
    bool morph_compat_tripped = false;
    bool physics_bridge_tripped = false;
};

struct LiveMeshListEntry {
    UeComponentHandle component = 0;
    std::string asset_path;
    std::string short_name;
    EntitySource source = EntitySource::World;
    bool is_player_pawn = false;
    bool is_mod_managed = false;
    std::string matched_mod_id;
    std::string third_party_pak_name;
    int observed_preset_count = 0;
};

struct LiveMaterialInspectorSnapshot {
    uint64_t inspect_seq = 0; // Bumped on full refresh / restore / preset apply so UI scratch caches reset cleanly
    std::vector<LiveMeshListEntry> meshes;
    UeComponentHandle inspected_component = 0;
    std::string inspected_asset_path;
    std::string inspected_short_name;
    bool allow_section_toggle = true;
    std::vector<UeMaterialSlotInfo> slots;
    std::string third_party_pak_name;
    std::string author_wbp_path;
    bool has_saved_custom_profile = false;
    std::string saved_custom_mod_id;
    KeyBindingSpec preset_cycle_key;
    std::vector<CustomSlotPresetEntry> presets;
    std::vector<CustomSlotGroupEntry> slot_groups;
    std::string status_msg;
};

struct ThirdPartyPakSummary {
    std::string folder_name;
    std::string mod_dir;
    std::string utoc_path;
    size_t mesh_count = 0;
    size_t abp_count = 0;
    size_t vfx_count = 0;
    std::string physics_abp_hint;
    std::string conflict_mods;
};

struct ThirdPartyPakScanSnapshot {
    bool scanned = false;
    std::vector<ThirdPartyPakSummary> paks;
    std::string status_msg;
};

struct UiPanelEvent {
    enum class Kind : uint8_t {
        CycleToggleGroup = 0,
        SetToggleGroupState,
        SetParameterValue,
        ExecuteAction,
        PlayAnim,
        StopAnim,
        ResetMod,
        ReloadControls,
        ToggleGlobalPause,
        SetKeyOverride,
        SaveGlobalConfig,
        ToggleNativeUmgWidget,
        SavePanelMemory,
        SetModInteractEnabled,
        RefreshMaterialInspector,
        SetLiveMaterialSlotOpacity,
        SetLiveMaterialSlotVisible,
        SetLiveMaterialSlotScalar,
        SetLiveMaterialSlotVector,
        RestoreLiveMaterialSlot,
        SaveLiveMaterialPresetIni,
        DeleteLiveMaterialPresetIni,
        CaptureLiveMeshPreset,
        ApplyLiveMeshPreset,
        DeleteLiveMeshPreset,
        SetLivePresetCycleKey,
        AddLiveSlotGroup,
        UpdateLiveSlotGroupKey,
        DeleteLiveSlotGroup,
        ExportDiagnosticsDump,
        ScanThirdPartyPaks,
        ImportThirdPartyPak,
    };

    Kind kind = Kind::CycleToggleGroup;
    std::string mod_id;
    int index = -1;       // group_index / param_index / action_index / anim_index / slot_id / preset_idx
    int sub_index = 0;    // target state_index / bool flag / bitflags
    double value = 0.0;
    std::string binding_id; // param_name / asset_path / binding_id
    KeyBindingSpec new_key;
    UeComponentHandle comp_handle = 0;
    std::array<float, 4> vec_value = {1.0f, 1.0f, 1.0f, 1.0f};
    std::vector<int> slots_payload; // Selected slot indices for AddLiveSlotGroup
    uint64_t sequence = 0;          // Monotonic UI-emitted sequence for race-free optimistic slider ack
};

enum class SpfNavTab : uint8_t {
    CharacterMods = 0,
    GlobalPhysics = 1,
    GlobalLogicMods = 1, // Unified Global Rules tab (physics + material + dissolve + vfx logic INIs)
    HotkeysOverview = 2,
    Settings = 3,
    MaterialEditor = 4,  // Legacy alias redirected cleanly into CharacterMods -> MaterialSlots
};

enum class SpfModInnerTab : uint8_t {
    Appearance = 0,
    MaterialSlots = 1,
    Parameters = 2,
    Animations = 3,
    Hotkeys = 4,
};

// 1:1 WBP_ModHub Faithful Frosted-Glass ImGui Panel:
//   - Frameless 14px rounded acrylic shell with custom HeaderCard (::: MOD HUB OVERLAY, DARK/LIGHT,
//     [- 100% +] zoom pills, Hotkey hint, Close X) and FooterBg (emerald dot + // resize grip)
//   - 236px INSTALLED MODS sidebar with 54px WBP_ModTabButton (3.5x26 active strip + 7x7 emerald dot)
//   - Exact WBP_ToggleGroupRow 3-style controls (176x200 card, 556x58 switch, 556x96 pills) & 3-state palette
//   - Exact WBP_MorphSliderRow custom pill-thumb slider + IC_Mod_Reset icon button
//   - Never mutates UE UObjects directly; emits UiPanelEvent commands for GameThread execution
class SpfModHubPanel {
public:
    bool IsOpen() const { return open_.load(std::memory_order_acquire); }
    void SetOpen(bool open) { open_.store(open, std::memory_order_release); }
    void ToggleOpen() {
        bool cur = open_.load(std::memory_order_acquire);
        open_.store(!cur, std::memory_order_release);
    }

    // Standalone layered Win32 window mode (EFF-style zero-DX12-hook offscreen D3D11 panel):
    // fills the window canvas minus shadow_margin and delegates drag/resize to native Win32 WM_NCLBUTTONDOWN.
    void SetStandaloneWindowMode(bool enabled, float shadow_margin = 16.0f) {
        standalone_window_mode_ = enabled;
        standalone_shadow_margin_ = shadow_margin;
    }
    bool IsStandaloneWindowMode() const { return standalone_window_mode_; }
    bool ConsumeNativeDragRequest() {
        const bool v = native_drag_requested_;
        native_drag_requested_ = false;
        return v;
    }
    bool ConsumeNativeResizeRequest() {
        const bool v = native_resize_requested_;
        native_resize_requested_ = false;
        return v;
    }

    bool IsLightTheme() const { return light_theme_; }
    void SetLightTheme(bool light) {
        light_theme_ = light;
        theme_dirty_ = true;
    }

    bool CaptureShortcut(uint32_t vk, uint8_t modifiers);
    void CancelShortcutCapture() {
        shortcut_capture_.Cancel();
        capture_target_ = ShortcutCaptureTarget::None;
    }
    bool IsRebindModalOpen() const {
        return shortcut_capture_.Listening() || capture_target_ != ShortcutCaptureTarget::None;
    }
    void SetActiveNavTab(SpfNavTab tab) {
        if (tab == SpfNavTab::MaterialEditor) {
            nav_tab_ = SpfNavTab::CharacterMods;
            inner_tab_ = SpfModInnerTab::MaterialSlots;
            return;
        }
        nav_tab_ = tab;
    }
    void SelectMod(const std::string& mod_id) {
        selected_mod_id_ = mod_id;
        char_select_live_mesh_mode_ = false;
    }
    const std::string& SelectedModId() const { return selected_mod_id_; }
    SpfNavTab ActiveNavTab() const { return nav_tab_; }
    SpfModInnerTab ActiveInnerTab() const { return inner_tab_; }

    void ApplyPanelMemory(const PanelPersistedMemory& mem);
    void CapturePanelMemory(PanelPersistedMemory& io_mem) const;
    void SetSnapshotRevision(uint64_t rev) { snapshot_revision_ = rev; }
    void SetAckedEventSequence(uint64_t seq) {
        acked_event_seq_ = seq;
        use_event_ack_ = true;
    }
    bool IsDraggingOpacitySlider() const { return dragging_opacity_slider_; }
    bool IsEnglish() const { return english_; }
    const std::string& EffectiveLanguageCode() const { return lang_code_; }

    // Render one ImGui frame; pushes user interactions into out_events.
    void Render(
        const SpfStateStore& store,
        SpfResourceManager& resources,
        const SpfInputRouter& input_router,
        GlobalConfig& config,
        const std::unordered_map<std::string, EntityCountSummary>& entity_counts,
        const ExprEvalContext& env_ctx,
        std::vector<UiPanelEvent>& out_events,
        const SpfPerfSnapshot* perf_snapshot = nullptr,
        const std::vector<PhysicsComponentDiagnostic>* physics_diags = nullptr,
        const LiveMaterialInspectorSnapshot* mat_inspector = nullptr,
        const GameProfileConfig* game_profile = nullptr,
        const ThirdPartyPakScanSnapshot* third_party_paks = nullptr);

private:
    void RenderHeaderBar(
        const SpfStateStore& store,
        GlobalConfig& config,
        float s,
        std::vector<UiPanelEvent>& out_events);

    void RenderTopNavStrip(
        const SpfStateStore& store,
        const std::vector<PhysicsComponentDiagnostic>* physics_diags,
        const LiveMaterialInspectorSnapshot* mat_inspector,
        float s,
        std::vector<UiPanelEvent>& out_events);

    void RenderFooterBar(
        const SpfStateStore& store,
        float s);

    void RenderSidebar(
        const SpfStateStore& store,
        SpfResourceManager& resources,
        const std::unordered_map<std::string, EntityCountSummary>& entity_counts,
        const std::vector<PhysicsComponentDiagnostic>* physics_diags,
        const LiveMaterialInspectorSnapshot* mat_inspector,
        const GameProfileConfig* game_profile,
        float s,
        std::vector<UiPanelEvent>& out_events);

    void RenderPhysicsDiagnosticsCard(
        const std::vector<PhysicsComponentDiagnostic>& diags,
        const GameProfileConfig* game_profile,
        SpfResourceManager& resources,
        float s);

    void RenderLiveMaterialEditorView(
        const LiveMaterialInspectorSnapshot& snap,
        const GameProfileConfig* game_profile,
        SpfResourceManager& resources,
        float s,
        std::vector<UiPanelEvent>& out_events);

    void RenderModInnerTabBar(
        const ModProgram& prog,
        bool has_appearance,
        bool has_material_slots,
        bool has_params,
        bool has_anims,
        bool has_hotkeys,
        float s,
        std::vector<UiPanelEvent>& out_events);

    void RenderModHotkeysTab(
        const ModProgram& prog,
        const SpfStateStore& store,
        SpfResourceManager& resources,
        float s);

    void RenderModTabButton(
        const ModProgram& prog,
        bool selected,
        bool in_scene,
        float s,
        int id_seed);

    void RenderSectionHeader(
        const char* title,
        const char* icon_key,
        SpfResourceManager& resources,
        float s);

    void RenderModSubHeader(
        const ModProgram& prog,
        const ModRuntimeState& st,
        SpfResourceManager& resources,
        const EntityCountSummary& counts,
        bool show_entity_badges,
        float s,
        std::vector<UiPanelEvent>& out_events);

    void RenderToggleGroups(
        const ModProgram& prog,
        const ModRuntimeState& st,
        const SpfStateStore& store,
        SpfResourceManager& resources,
        float s,
        std::vector<UiPanelEvent>& out_events);

    void RenderToggleCard(
        const ModProgram& prog,
        const ToggleGroupDecl& grp,
        int group_idx,
        int active_state,
        const KeyBindingSpec& eff_key,
        const ResolvedIconInfo* icon,
        float s,
        std::vector<UiPanelEvent>& out_events);

    void RenderToggleSwitch(
        const ModProgram& prog,
        const ToggleGroupDecl& grp,
        int group_idx,
        int active_state,
        const KeyBindingSpec& eff_key,
        const ResolvedIconInfo* icon,
        float avail_w,
        float s,
        std::vector<UiPanelEvent>& out_events);

    void RenderTogglePills(
        const ModProgram& prog,
        const ToggleGroupDecl& grp,
        int group_idx,
        int active_state,
        const KeyBindingSpec& eff_key,
        const ResolvedIconInfo* icon,
        float avail_w,
        float s,
        std::vector<UiPanelEvent>& out_events);

    void RenderMorphSliders(
        const ModProgram& prog,
        const ModRuntimeState& st,
        SpfResourceManager& resources,
        float s,
        std::vector<UiPanelEvent>& out_events);

    void RenderAnimations(
        const ModProgram& prog,
        const SpfStateStore& store,
        SpfResourceManager& resources,
        float s,
        std::vector<UiPanelEvent>& out_events);

    void RenderPhysicsAndControls(
        const ModProgram& prog,
        const ModRuntimeState& st,
        const SectionAppearanceState& app_state,
        SpfResourceManager& resources,
        const ExprEvalContext& env_ctx,
        float s,
        std::vector<UiPanelEvent>& out_events);

    void RenderHotkeysOverview(
        const SpfStateStore& store,
        const SpfInputRouter& input_router,
        SpfResourceManager& resources,
        float s,
        std::vector<UiPanelEvent>& out_events);

    void RenderSettingsTab(
        const SpfStateStore& store,
        GlobalConfig& config,
        const SpfResourceManager& resources,
        SpfResourceManager& res_mut,
        float s,
        std::vector<UiPanelEvent>& out_events,
        const SpfPerfSnapshot* perf_snapshot = nullptr,
        const ThirdPartyPakScanSnapshot* third_party_paks = nullptr);

    void RenderRebindPopup(std::vector<UiPanelEvent>& out_events);

    bool DrawModHubSlider(
        const char* id,
        float* value,
        float min_v,
        float max_v,
        float width,
        float height,
        float s,
        bool* out_active = nullptr,
        float step = 0.0f);

    uint64_t NextEventSequence() { return ++emitted_event_seq_; }
    void ClearOptimisticParamsForMod(const std::string& mod_id);
    void ClearSlotDynamicCaches(int slot_index);

    const char* L(const char* zh, const char* en) const {
        return TranslateUiText(lang_code_, zh, en, ext_i18n_.get());
    }
    const std::string& ResolveModLabel(
        const std::string& primary,
        const LocalizedAlts* alts,
        bool* out_was_auto = nullptr) const;
    const std::string& ResolveRawModLabel(
        const std::string& raw,
        bool* out_was_auto = nullptr) const;

    static void DrawIconAt(
        ImDrawList* dl,
        const ResolvedIconInfo* icon,
        const ImVec2& pos,
        float size,
        std::string_view fallback_tag,
        ImU32 tint_col);

    void GetStateColors(
        int active_state,
        ImVec4& out_bg,
        ImVec4& out_border,
        ImVec4& out_accent,
        ImVec4& out_badge_bg) const;

    std::atomic<bool> open_{false};
    uint64_t active_store_gen_ = 0;
    bool light_theme_ = false;
    bool english_ = false;
    std::string lang_code_ = "zh";
    bool auto_translate_mod_labels_ = true;
    std::shared_ptr<const ExternalI18nData> ext_i18n_;
    std::string cached_tr_lang_;
    bool cached_tr_auto_ = true;
    uint64_t cached_tr_ext_rev_ = 0;
    uint64_t cached_tr_store_gen_ = 0;
    struct CachedModText {
        std::string text;
        bool was_auto = false;
    };
    mutable std::unordered_map<std::string, CachedModText> mod_text_cache_;
    bool theme_dirty_ = true;
    float last_applied_scale_ = 1.0f;
    float last_applied_opacity_ = 0.88f;
    struct OptimisticSliderValue {
        float value = 0.0f;
        uint64_t sent_seq = 0;
        uint64_t sent_revision = 0;
        bool dragging = false;
    };
    uint64_t snapshot_revision_ = 0;
    uint64_t emitted_event_seq_ = 0;
    uint64_t acked_event_seq_ = 0;
    bool use_event_ack_ = false;
    bool dragging_opacity_slider_ = false;
    bool prev_dragging_opacity_slider_ = false;
    bool prev_dragging_scale_slider_ = false;
    float pending_ui_scale_ = 0.0f;
    uint64_t last_optimistic_gen_ = 0;
    std::unordered_map<std::string, OptimisticSliderValue> optimistic_params_;
    std::unordered_map<uint64_t, OptimisticSliderValue> optimistic_slot_opacities_;

    // Frameless window position, size, and custom header drag / corner resize state
    bool standalone_window_mode_ = false;
    float standalone_shadow_margin_ = 16.0f;
    bool native_drag_requested_ = false;
    bool native_resize_requested_ = false;
    bool win_initialized_ = false;
    ImVec2 win_pos_ = ImVec2(80.0f, 64.0f);
    ImVec2 win_size_ = ImVec2(920.0f, 600.0f);
    bool dragging_window_ = false;
    bool resizing_window_ = false;
    ImVec2 drag_start_mouse_ = ImVec2(0.0f, 0.0f);
    ImVec2 drag_start_origin_ = ImVec2(0.0f, 0.0f);

    SpfNavTab nav_tab_ = SpfNavTab::CharacterMods;
    SpfModInnerTab inner_tab_ = SpfModInnerTab::Appearance;
    std::string selected_mod_id_;
    std::string selected_physics_mod_id_;
    bool char_select_live_mesh_mode_ = false; // true = standalone live mesh/third-party Pak selected in unified Character sidebar
    UeComponentHandle selected_live_mesh_comp_ = 0;
    bool live_mat_sync_same_asset_ = true;
    bool live_mat_show_advanced_ = false;
    int live_mat_slot_filter_ = 0;            // 0 = all slots, 1 = modified/hidden, 2 = checked for group
    float live_mat_batch_opacity_ = 1.0f;
    UeComponentHandle live_mat_batch_comp_ = 0;
    uint64_t live_mat_batch_inspect_seq_ = 0;
    std::unordered_map<int, bool> live_mat_slot_expanded_;
    std::unordered_map<int, bool> live_mat_slot_translucent_;
    std::unordered_map<int, bool> live_mat_slot_selected_;
    std::unordered_map<std::string, float> live_mat_dyn_scalars_;
    std::unordered_map<std::string, bool> live_mat_dyn_scalar_unit_range_;
    std::unordered_map<std::string, std::array<float, 4>> live_mat_dyn_vectors_;
    char live_mat_slot_search_buf_[96] = {};
    char custom_mat_param_name_[64] = {};
    float custom_mat_param_val_ = 0.0f;
    // Inline custom slot group & preset builder state (zero hardcoded presets!)
    char slot_grp_label_buf_[64] = {};
    bool slot_grp_toggle_opacity_ = false;
    float slot_grp_target_opacity_ = 0.35f;
    bool slot_grp_translucent_ = true;
    KeyBindingSpec slot_grp_hotkey_{};
    char preset_label_buf_[64] = {};
    bool only_live_chars_ = false;
    bool show_rules_details_ = false;
    bool show_third_party_import_ = false;
    bool prev_pak_scanned_ = false;
    size_t prev_pak_count_ = 0;
    std::string prev_pak_status_;
    bool show_perf_diagnostics_ = false;
    std::unordered_map<std::string, bool> import_unlock_ppabp_;
    uint64_t cached_conflicts_rev_ = UINT64_MAX;
    uint64_t cached_conflicts_gen_ = UINT64_MAX;
    std::vector<KeyConflictInfo> cached_conflicts_;
    std::unordered_map<std::string, std::string> cached_conflict_by_key_;
    char mod_search_buf_[128] = {};
    ModHubThemePalette palette_;

    // Live hotkey recording & rebind state (shared by Rebind modal, Preset cycle key, and Slot Groups!)
    enum class ShortcutCaptureTarget : uint8_t {
        None = 0,
        RebindModal,
        NewSlotGroup,
        ExistingSlotGroup,
        PresetCycleKey,
    };
    ShortcutCapture shortcut_capture_;
    ShortcutCaptureTarget capture_target_ = ShortcutCaptureTarget::None;
    int capture_group_index_ = -1;
    std::string capture_asset_path_;
    KeyBindingSpec pending_captured_key_{};
    bool has_pending_captured_key_ = false;
    bool rebind_open_ = false;
    std::string rebind_mod_id_;
    std::string rebind_binding_id_;
    std::string rebind_label_;
    char rebind_key_buf_[64] = {};
    bool rebind_alt_ = false;
    bool rebind_ctrl_ = false;
    bool rebind_shift_ = false;
};

} // namespace spf
