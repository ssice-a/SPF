#pragma once

#include "core/spf_config.h"
#include "core/spf_mod_program.h"
#include "core/spf_state_store.h"
#include "ue/spf_ue_types.h"
#include "ui/spf_ui_panel.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace spf {

// Opaque handle to a live UE 5.4 UUserWidget instance (ABI-isolated for clean offline testing).
using UeWidgetHandle = uintptr_t;

struct ShellModTabInfo {
    std::string mod_id;
    std::string display_name;
    ModKind kind = ModKind::CharacterMod;
    bool in_scene = false;
    bool has_custom_tab_widget = false;
    EntityCountSummary counts;
};

struct ShellToggleGroupSnapshot {
    std::string group_id;
    std::string label;
    std::string icon; // Logical UE path or builtin icon key
    ToggleUiStyle ui_style = ToggleUiStyle::Card;
    std::string hotkey_display;
    int active_state = 0;
    std::vector<std::string> state_labels;
};

struct ShellMorphSnapshot {
    std::string channel;
    std::string label;
    std::string icon;
    std::string variable;
    double value = 0.0;
    double min_value = 0.0;
    double max_value = 1.0;
    double default_value = 0.0;
};

struct ShellAnimSnapshot {
    std::string anim_id;
    std::string label;
    AnimPlayMode mode = AnimPlayMode::Full;
    bool loop = false;
    std::string hotkey_display;
};

struct ShellParamSnapshot {
    std::string variable;
    std::string label;
    ParamType type = ParamType::Float;
    double value = 0.0;
    double min_value = 0.0;
    double max_value = 1.0;
    double default_value = 0.0;
    bool is_derived = false;
};

struct ShellStandardModSnapshot {
    std::string mod_id;
    std::string display_name;
    ModKind kind = ModKind::CharacterMod;
    bool global_paused = false;
    EntityCountSummary counts;
    std::vector<ShellToggleGroupSnapshot> toggle_groups;
    std::vector<ShellMorphSnapshot> morphs;
    std::vector<ShellAnimSnapshot> animations;
    std::vector<ShellParamSnapshot> public_params;
};

// Clean UE 5.4 UMG / Slate Backend seam implemented by live SPF UE bridge (or mock in unit tests):
//   - Mounts author UMG widgets via UGameViewportClient::AddViewportWidgetContent (survives OpenLevel!)
//   - Supports custom Skins (mode=shell), custom Mod Pages (mode=tab_content), floating HUDs/Wheels (mode=overlay),
//     and optional 3D bone-mounted UWidgetComponents (mode=world_space)
//   - Provides zero-Blueprint WidgetTree control binding + optional SpfOn* Blueprint ProcessEvent pushes
class IUeUmgBackend {
public:
    virtual ~IUeUmgBackend() = default;

    // UUserWidget lifecycle (GameThread only)
    virtual UeWidgetHandle CreateUserWidget(const std::string& ue_class_path) = 0;
    virtual void DestroyUserWidget(UeWidgetHandle widget) = 0;
    virtual bool IsWidgetAlive(UeWidgetHandle widget) const { return widget != 0; }

    // Viewport / WorldSpace mounting
    virtual void MountViewportWidget(UeWidgetHandle widget, int z_order, UiInputMode input_mode) = 0;
    virtual void UnmountViewportWidget(UeWidgetHandle widget) = 0;
    virtual void MountWorldSpaceWidget(
        UeComponentHandle /*parent_comp*/,
        UeWidgetHandle /*widget*/,
        const std::string& /*mount_bone*/,
        const std::array<float, 9>& /*offset*/) {}
    virtual void UnmountWorldSpaceWidget(UeWidgetHandle /*widget*/) {}

    virtual void SetWidgetVisible(UeWidgetHandle widget, bool visible) = 0;
    // Returns true if the input/cursor mode change was applied (or no-op); returns false when
    // PlayerController is temporarily unavailable (e.g. map transition) so orchestrator retries later.
    virtual bool SetCursorAndInputMode(UiInputMode effective_mode) = 0;

    // Active Shell contract (implemented by WBP_ModHub or any author mode=shell replacement skin)
    virtual void CallShellSetVisible(UeWidgetHandle shell, bool visible) = 0;
    virtual void CallShellRefreshMods(
        UeWidgetHandle shell,
        const std::vector<ShellModTabInfo>& tabs,
        const std::string& selected_mod_id) = 0;
    // custom_tab_widget == 0 -> shell renders standard rows from CallShellSyncStandardModView;
    // custom_tab_widget != 0 -> shell embeds author's custom UUserWidget inside its right-hand slot!
    virtual void CallShellMountTabContent(
        UeWidgetHandle shell,
        const std::string& mod_id,
        UeWidgetHandle custom_tab_widget) = 0;
    virtual void CallShellSyncStandardModView(
        UeWidgetHandle shell,
        const ShellStandardModSnapshot& snapshot) = 0;

    // Optional standard callbacks pushed to any author custom UUserWidget (if UFunction exists)
    virtual void CallWidgetOnInit(UeWidgetHandle widget, const std::string& mod_id) = 0;
    virtual void CallWidgetOnParamChanged(UeWidgetHandle widget, const std::string& var_name, double value) = 0;
    virtual void CallWidgetOnStateSync(
        UeWidgetHandle widget,
        const std::vector<std::string>& var_names,
        const std::vector<double>& values) = 0;
    virtual void CallWidgetOnEntityCounts(UeWidgetHandle widget, const EntityCountSummary& counts) = 0;
    virtual void CallWidgetOnThemeChanged(UeWidgetHandle /*widget*/, bool /*light_mode*/, float /*ui_scale*/) {}

    // Zero-Blueprint child control auto-wiring (scans author UUserWidget::WidgetTree by FName)
    virtual bool BindChildControl(UeWidgetHandle widget, const std::string& child_widget_name) = 0;
    virtual void SyncChildControl(
        UeWidgetHandle widget,
        const std::string& child_widget_name,
        double numeric_value,
        const std::string& text_label) = 0;
};

// SPF UI Orchestrator (ASI as pure scheduler/host/data-bus for author-defined UE UMG assets):
//   - Arbitrates active UMG Shell (config.active_shell -> highest priority -> fallback to ImGui)
//   - Mounts per-mod custom tab_content UMG pages or feeds standard rows to Shell
//   - Manages independent overlay HUDs / wheels with multi-layer input priority arbitration
//   - Processes BOTH zero-Blueprint bind.* control events AND BFL_SpfApi Blueprint calls transactionally
class SpfUiOrchestrator {
public:
    void SetUmgBackend(IUeUmgBackend* backend) { umg_ = backend; }
    IUeUmgBackend* UmgBackend() const { return umg_; }

    // True when an author/default UE UMG Shell is live & mounted; false signals host to use ImGui fallback!
    bool IsUsingNativeUmgShell() const {
        return active_shell_widget_ != 0 && umg_ != nullptr && umg_->IsWidgetAlive(active_shell_widget_);
    }
    // Prune any UUserWidgets destroyed by UE on LoadMap/OpenLevel and re-mount persistent Shell/Overlays.
    size_t PruneDeadWidgets();
    void OnMapTransition(
        const SpfStateStore& store,
        const GlobalConfig& config,
        const std::unordered_map<std::string, EntityCountSummary>& counts,
        const ExprEvalContext& env_ctx);
    bool IsShellOpen() const { return shell_open_; }
    const std::string& ActiveShellModId() const { return active_shell_mod_id_; }
    UeWidgetHandle ActiveShellWidget() const { return active_shell_widget_; }
    const std::string& SelectedModId() const { return selected_mod_id_; }
    UiInputMode EffectiveInputMode() const { return effective_input_mode_; }

    // Reconcile all mounted UMG Shells, TabContent pages, and Overlays after Startup or F10 reload.
    void OnGenerationPublished(
        const SpfStateStore& store,
        const GlobalConfig& config,
        const std::unordered_map<std::string, EntityCountSummary>& counts,
        const ExprEvalContext& env_ctx);

    // Open / Close / Toggle the active Shell (F8 / ESC).
    void SetShellOpen(
        bool open,
        const SpfStateStore& store,
        const std::unordered_map<std::string, EntityCountSummary>& counts,
        const ExprEvalContext& env_ctx);
    void ToggleShellOpen(
        const SpfStateStore& store,
        const std::unordered_map<std::string, EntityCountSummary>& counts,
        const ExprEvalContext& env_ctx) {
        SetShellOpen(!shell_open_, store, counts, env_ctx);
    }

    // Select a mod tab in the Shell: mounts custom tab_content UMG or syncs standard view.
    void SelectMod(
        const std::string& mod_id,
        const SpfStateStore& store,
        const std::unordered_map<std::string, EntityCountSummary>& counts,
        const ExprEvalContext& env_ctx,
        bool refresh_tabs = true);

    // Toggle an independent mode=overlay widget (e.g. from hotkey or BFL_SpfApi).
    bool ToggleOverlay(
        const std::string& mod_id,
        const std::string& widget_id,
        const SpfStateStore& store,
        const ExprEvalContext& env_ctx);

    // Per-frame tick: evaluates visible=<expr> on overlays and arbitrates cursor/input priority.
    void TickDynamicVisibility(const SpfStateStore& store, const ExprEvalContext& env_ctx);
    bool HasAnyActiveOverlay() const {
        for (const auto& [_, inst] : instances_) {
            if (inst.mode == UiMountMode::Overlay && inst.handle != 0) return true;
        }
        return false;
    }

    // Push updated variable/group/entity state to all mounted UMG widgets & active Shell.
    void NotifyStateChanged(
        const std::string& mod_id,
        const SpfStateStore& store,
        const std::unordered_map<std::string, EntityCountSummary>& counts,
        const ExprEvalContext& env_ctx);

    void OnGlobalPauseChanged(bool paused, const SpfStateStore& store, const ExprEvalContext& env_ctx);

    // Way A (Zero-Blueprint): called by UE UMG backend when an auto-bound child control fires.
    bool OnBoundControlTriggered(
        UeWidgetHandle widget,
        const std::string& child_widget_name,
        bool has_numeric_value,
        double numeric_value,
        SpfStateStore& store,
        const std::unordered_map<std::string, EntityCountSummary>& counts,
        const ExprEvalContext& env_ctx,
        std::vector<RuntimeCommand>& out_cmds);

    // Way B (BFL_SpfApi): called by UE ProcessEvent hook when an author UMG Blueprint calls BFL_SpfApi::Spf*.
    bool OnBlueprintApiCall(
        std::string_view api_name,
        const std::string& mod_id,
        const std::string& arg1,
        const std::string& arg2,
        double numeric_value,
        SpfStateStore& store,
        const std::unordered_map<std::string, EntityCountSummary>& counts,
        const ExprEvalContext& env_ctx,
        std::vector<RuntimeCommand>& out_cmds);

    void Shutdown(bool allow_ue_calls = true);

    size_t MountedWidgetCount() const { return instances_.size(); }
    UeWidgetHandle FindMountedWidget(const std::string& mod_id, const std::string& widget_id) const;

private:
    struct MountedWidgetInstance {
        std::string key; // lowercase "mod_id::widget_id"
        std::string mod_id;
        std::string widget_id;
        std::string class_path;
        UiMountMode mode = UiMountMode::TabContent;
        UiInputMode input_mode = UiInputMode::None;
        int z_order = 99990;
        bool visible = false;
        bool user_toggled_open = false;
        bool has_user_toggle = false;
        bool mounted_to_viewport = false;
        UeWidgetHandle handle = 0;
        std::vector<double> last_pushed_effective;
    };

    static std::string MakeWidgetKey(const std::string& mod_id, const std::string& widget_id);
    static ShellStandardModSnapshot BuildStandardSnapshot(
        const ModProgram& prog,
        const ModRuntimeState& st,
        const SpfStateStore& store,
        const EntityCountSummary& counts);

    const UiWidgetMountDecl* FindDecl(const SpfStateStore& store, const std::string& mod_id, const std::string& widget_id) const;
    MountedWidgetInstance* EnsureWidgetCreated(
        const ModProgram& prog,
        const UiWidgetMountDecl& decl,
        const SpfStateStore& store,
        const std::unordered_map<std::string, EntityCountSummary>& counts,
        bool* out_newly_created = nullptr);
    void PushFullWidgetSync(
        MountedWidgetInstance& inst,
        const ModProgram& prog,
        const UiWidgetMountDecl& decl,
        const ModRuntimeState& st,
        const std::unordered_map<std::string, EntityCountSummary>& counts);
    void RefreshShellTabList(
        const SpfStateStore& store,
        const std::unordered_map<std::string, EntityCountSummary>& counts);
    void RecomputeEffectiveInputMode();
    void DestroyWidgetInstance(MountedWidgetInstance& inst);

    IUeUmgBackend* umg_ = nullptr;
    bool shell_open_ = false;
    std::string active_shell_mod_id_;
    std::string active_shell_widget_id_;
    UeWidgetHandle active_shell_widget_ = 0;
    std::string selected_mod_id_;
    UiInputMode effective_input_mode_ = UiInputMode::None;
    UeWidgetHandle active_bound_widget_ = 0;
    std::string active_bound_child_;

    std::unordered_map<std::string, MountedWidgetInstance> instances_;
    std::unordered_map<UeWidgetHandle, std::string> handle_to_key_;
};

} // namespace spf
