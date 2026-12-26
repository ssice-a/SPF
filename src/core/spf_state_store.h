#pragma once

#include "core/spf_mod_program.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace spf {

struct RuntimeCommand {
    enum class Kind : uint8_t {
        PlayAnim = 0,
        PauseAnim,
        StopAnim,
        RunTransition,
        SectionsDirty,
        MorphsDirty,
        MaterialsDirty,
        PhysicsDirty,
        AttachmentsDirty,
        MpcDirty,
        AnimationsDirty,
        ToggleUiWidget,
    };

    Kind kind = Kind::SectionsDirty;
    std::string mod_id;
    std::string target_id; // anim_id / transition_id / group_id
    double duration_override = 0.0;
    EventSource source = EventSource::External;
    bool interaction_only = false;
    std::string scope_key; // Non-empty for per_role / per_instance scoped updates
};

struct NiagaraEvaluatedParams {
    std::unordered_map<std::string, float> scalars;
    std::unordered_map<std::string, std::array<float, 3>> vectors;
    std::unordered_map<std::string, std::array<float, 4>> colors;
    std::unordered_map<std::string, float> mat_scalars;
    std::unordered_map<std::string, std::array<float, 4>> mat_colors;
    bool has_ground_trace = false;
    std::array<float, 3> ground_trace_offset = {0.0f, 0.0f, 0.0f};
};

struct EvaluatedMpcOverride {
    std::string mod_id;
    std::string mpc_asset_path;
    int priority = 0;
    bool continuous = false;
    std::vector<std::pair<std::string, float>> scalars;
    std::vector<std::pair<std::string, std::array<float, 4>>> vectors;
};

struct GlobalMaterialRuleEvaluation {
    int slot_index = -1; // -1 = all slots
    std::vector<std::string> mesh_match_patterns;
    std::vector<std::string> material_match_patterns;
    std::vector<std::string> parent_match_patterns;
    std::string material_ue_path;
    bool has_opacity = false;
    float opacity = 1.0f;
    bool translucent_mode = true;
    std::string translucent_parent_path;
    std::string opacity_param_name = "Opacity Translucent Value";
    std::vector<std::pair<std::string, double>> scalars;
    std::vector<std::pair<std::string, std::array<float, 4>>> vectors;
    std::vector<std::pair<std::string, std::string>> textures;
};

struct GlobalAttachmentEvaluation {
    std::string mod_id;
    const AttachmentDecl* decl = nullptr;
    bool visible = true;
    float play_rate = 1.0f;
    NiagaraEvaluatedParams niagara_params;
};

struct SectionAppearanceState {
    std::unordered_map<int, bool> section_visible; // section_index -> visible (only managed sections!)
    std::vector<ScalarOverrideItem> mat_scalars;
    std::vector<VectorOverrideItem> mat_vectors;
    std::vector<MaterialAssetOverrideItem> mat_assets;
    std::vector<TextureOverrideItem> mat_textures;
    std::vector<MaterialOpacityOverrideItem> mat_opacities;
    std::unordered_map<std::string, double> morph_values;
    std::unordered_map<std::string, double> face_morph_values;
    std::unordered_map<std::string, double> hair_morph_values;
    std::unordered_map<std::string, double> anim_vars;
    std::unordered_map<std::string, double> face_anim_vars;
    std::unordered_map<std::string, double> hair_anim_vars;
    std::unordered_map<std::string, std::array<float, 3>> anim_vec_vars;
    std::unordered_map<std::string, std::array<float, 3>> face_anim_vec_vars;
    std::unordered_map<std::string, std::array<float, 3>> hair_anim_vec_vars;
    std::unordered_map<std::string, bool> physics_enabled;
    std::unordered_map<std::string, bool> attachment_visible;
    std::unordered_map<std::string, double> attachment_speed;
    std::unordered_map<std::string, NiagaraEvaluatedParams> attachment_niagara_params;

    void Clear() {
        if (!section_visible.empty()) section_visible.clear();
        if (!mat_scalars.empty()) mat_scalars.clear();
        if (!mat_vectors.empty()) mat_vectors.clear();
        if (!mat_assets.empty()) mat_assets.clear();
        if (!mat_textures.empty()) mat_textures.clear();
        if (!mat_opacities.empty()) mat_opacities.clear();
        if (!morph_values.empty()) morph_values.clear();
        if (!face_morph_values.empty()) face_morph_values.clear();
        if (!hair_morph_values.empty()) hair_morph_values.clear();
        if (!anim_vars.empty()) anim_vars.clear();
        if (!face_anim_vars.empty()) face_anim_vars.clear();
        if (!hair_anim_vars.empty()) hair_anim_vars.clear();
        if (!anim_vec_vars.empty()) anim_vec_vars.clear();
        if (!face_anim_vec_vars.empty()) face_anim_vec_vars.clear();
        if (!hair_anim_vec_vars.empty()) hair_anim_vec_vars.clear();
        if (!physics_enabled.empty()) physics_enabled.clear();
        if (!attachment_visible.empty()) attachment_visible.clear();
        if (!attachment_speed.empty()) attachment_speed.clear();
        if (!attachment_niagara_params.empty()) attachment_niagara_params.clear();
    }
};

struct ResolvedNativePhysicsRule {
    std::string mod_id;
    std::string rule_id;
    std::string profile_id;
    int priority = 0;
    PhysicsBackendKind backend = PhysicsBackendKind::KawaiiPhysics;
    PhysicsPhase phase = PhysicsPhase::Post;
    std::vector<std::string> bone_match_patterns;
    std::vector<std::string> kawaii_tag_patterns;
    double damping = 0.2;
    double stiffness = 0.25;
    double world_damping = 0.75;
    double world_damping_rot = 0.75;
    double preview_world_damping = 0.45;
    double limit_angle = 14.0;
    double radius = 3.0;
    double alpha = 1.0;
    double gravity_z = 0.0;
    double dummy_bone_length = -1.0; // <0 = preserve original
    double wind_scale = 1.0;
    bool enable_wind = false;
    double teleport_distance = 300.0;
    bool has_alpha = false;
    bool override_alpha = false;
    bool has_gravity_z = false;
    bool has_dummy_bone_length = false;
    bool has_wind_scale = false;
    bool has_enable_wind = false;
    bool has_teleport_distance = false;
    bool unlock_excluded = false;
    bool allow_when_disabled = false;
    bool chain = false;
    int chain_depth = 0;
    bool reset_on_teleport = true;
};

struct StampSlot {
    std::array<float, 4> xyzw = {0.0f, 0.0f, 0.0f, 0.0f};
    bool active = false;
};

struct StampBufferRuntimeState {
    std::vector<StampSlot> slots;
    size_t write_cursor = 0;

    int ActiveCount() const {
        int c = 0;
        for (const auto& s : slots) {
            if (s.active) ++c;
        }
        return c;
    }
    void Clear() {
        for (auto& s : slots) {
            s.xyzw = {0.0f, 0.0f, 0.0f, 0.0f};
            s.active = false;
        }
        write_cursor = 0;
    }
};

struct ScopedParamState {
    std::vector<double> configured;
    std::vector<double> effective;
    std::vector<uint8_t> has_override; // 1 = explicitly overridden in this scope; 0 = inherit shared base
};

struct ModRuntimeState {
    std::string mod_id;
    std::vector<double> configured;       // User/hotkey/panel/persisted base values
    std::vector<double> effective;        // Configured + anim sample + spring + derived formulas
    std::vector<double> anim_overrides;   // Active animation channel sample values
    std::vector<uint8_t> has_anim_sample; // Per-param flag
    std::vector<AnimPlaybackState> anim_states;
    std::vector<ImplicitSpring1D> spring_states;
    std::vector<InteractRuntimeState> interact_states;
    std::vector<StampBufferRuntimeState> stamp_buffers;
    std::unordered_map<std::string, ScopedParamState> instance_overrides; // scope_key -> per-role/per-instance overrides
    bool interact_enabled = true;
    bool spring_input_dirty = false;

    // Live user keybind overrides (key: binding_id e.g. "group:outer" or "key:KeyStyle")
    std::unordered_map<std::string, KeyBindingSpec> key_overrides;

    std::string last_error;
    bool dirty = true;
};

struct PersistedModState {
    bool has_interact_enabled = false;
    bool interact_enabled = true;
    std::unordered_map<std::string, double> params; // variable ($name) -> value
    std::unordered_map<std::string, KeyBindingSpec> key_overrides;
    std::unordered_map<std::string, std::vector<std::array<float, 4>>> stamp_buffers; // lower(buf_id) -> active xyzw list
};

struct PanelPersistedMemory {
    bool has_geometry = false;
    int pos_x = 120;
    int pos_y = 80;
    int width = 952;
    int height = 632;
    bool light_theme = false;
    bool only_live_chars = false;
    std::string selected_mod_id;
    std::string selected_inner_tab = "appearance";
};

struct ReloadReport {
    uint64_t generation = 0;
    int loaded_mods = 0;
    int preserved_mods = 0;
    int failed_mods = 0;
    std::vector<std::string> errors;
    std::vector<std::string> warnings;
};

class SpfStateStore {
public:
    uint64_t Generation() const { return generation_.load(std::memory_order_acquire); }
    bool IsGlobalPaused() const { return global_paused_; }
    void SetGlobalPaused(bool paused);

    // Publish a brand-new set of candidate programs (F10 generation semantics):
    //   - Invalid candidate programs keep the previous valid program intact (rollback per mod)
    //   - Valid programs migrate compatible configured values by variable name ($var)
    //     respecting (old_default, current_val, new_default) and reload=preserve|reset
    ReloadReport PublishGeneration(std::vector<ModProgram> candidates);

    // Transactional parameter mutation (used by hotkeys, ImGui panel, and rules).
    // Validates type, hard min/max, readonly/derived status, then atomically commits,
    // propagates sync.<channel>, and triggers parameter.changed / section.visibility.changed rules.
    bool SetParameterValue(
        const std::string& mod_id,
        int param_index,
        double value,
        EventSource source,
        const ExprEvalContext& env_ctx,
        std::vector<RuntimeCommand>& out_cmds,
        std::string* out_error = nullptr);

    // Per-role / per-instance scoped parameter override (when [Mod] instance_scope=per_role|per_instance).
    // Empty scope_key falls back to shared SetParameterValue.
    bool SetScopedParameterValue(
        const std::string& mod_id,
        const std::string& scope_key,
        int param_index,
        double value,
        EventSource source,
        const ExprEvalContext& env_ctx,
        std::vector<RuntimeCommand>& out_cmds,
        std::string* out_error = nullptr);
    void ClearScopedOverrides(const std::string& mod_id, const std::string& scope_key = {});

    bool CycleToggleGroup(
        const std::string& mod_id,
        int group_index,
        EventSource source,
        const ExprEvalContext& env_ctx,
        std::vector<RuntimeCommand>& out_cmds,
        std::string* out_error = nullptr);

    bool SetToggleGroupState(
        const std::string& mod_id,
        int group_index,
        int state_index,
        EventSource source,
        const ExprEvalContext& env_ctx,
        std::vector<RuntimeCommand>& out_cmds,
        std::string* out_error = nullptr);

    // Execute a compiled Action transactionally into scratch state; commits only if 100% succeeds.
    bool ExecuteAction(
        const std::string& mod_id,
        int action_index,
        EventSource source,
        const ExprEvalContext& env_ctx,
        std::vector<RuntimeCommand>& out_cmds,
        std::string* out_error = nullptr);

    // Execute a compiled Rule's inline Action block transactionally (supports full if/elseif/else/let/transition/call/play).
    bool ExecuteRuleAction(
        const std::string& mod_id,
        const ActionDecl& inline_action,
        EventSource source,
        const ExprEvalContext& env_ctx,
        std::vector<RuntimeCommand>& out_cmds,
        std::string* out_error = nullptr);

    // ModHub Reset button: resets all writable parameters of a mod back to author defaults.
    bool ResetModToDefaults(
        const std::string& mod_id,
        EventSource source,
        const ExprEvalContext& env_ctx,
        std::vector<RuntimeCommand>& out_cmds);

    // Live hotkey rebinding (stored in state.json without modifying author mod.ini).
    bool SetKeyOverride(
        const std::string& mod_id,
        const std::string& binding_id,
        const KeyBindingSpec& binding);
    KeyBindingSpec GetEffectiveKeyBinding(
        const std::string& mod_id,
        const std::string& binding_id,
        const KeyBindingSpec& author_default) const;

    // Animation sample injection (updates effective value without clobbering configured base!).
    void SetAnimChannelSample(const std::string& mod_id, int param_index, double value);
    void ClearAnimChannelSample(const std::string& mod_id, int param_index);

    // Parallel curve animation runner (zero skeletal AnimBP takeover; supports unlimited loops + live speed_variable!).
    bool AnyActiveCurveAnimation(
        const std::unordered_set<std::string>* active_bound_mods = nullptr,
        const ExprEvalContext* env_ctx = nullptr) const;
    bool SetAnimationPlaying(
        const std::string& mod_id,
        const std::string& anim_id,
        bool playing,
        bool reset_time = false,
        std::vector<RuntimeCommand>* out_dirty_cmds = nullptr,
        EventSource source = EventSource::External);
    bool IsAnimationPlaying(const std::string& mod_id, int anim_index) const;
    void StepCurveAnimations(double dt, const ExprEvalContext& env_ctx, std::vector<RuntimeCommand>& out_cmds);

    // Evaluate Section/Morph/Material/Physics/Attachment state for a mod against current env.
    // Pass domain_mask (e.g. kDomMorphs on 60Hz spring/drag ticks) to skip unrelated domains completely!
    bool EvaluateAppearance(
        const std::string& mod_id,
        const ExprEvalContext& env_ctx,
        SectionAppearanceState& out_state,
        bool include_interaction = true,
        uint32_t domain_mask = kDomAll,
        std::string_view scope_key = {}) const;
    void ResetInteraction(const std::string& mod_id, const ExprEvalContext& env);

    // Per-mod interaction toggle (author default via [Mod] interact_enabled=, player override persisted in state.ini)
    bool IsModInteractEnabled(const std::string& mod_id) const;
    bool SetModInteractEnabled(const std::string& mod_id, bool enabled);

    // Zero-idle-cost check: true ONLY if at least one loaded mod uses mouse.* or [Interact*] AND is enabled.
    bool AnyPointerConsumer() const;
    // True ONLY if at least one [Spring*] or [Interact*] is currently oscillating/dragging (0 Hz when settled!).
    bool AnyActiveSpringOrInteract(
        const std::unordered_set<std::string>* active_bound_mods = nullptr) const;

    // Step all 1D [Spring*] scalar signal filters and 3D [Interact*] spring states by dt seconds.
    // Returns true if any spring/interact value changed and should flush dirty appearance commands.
    bool StepSpringsAndInteracts(double dt, const ExprEvalContext& env_ctx, std::vector<RuntimeCommand>* out_cmds = nullptr);

    // Fire discrete interact.press / interact.drag / interact.release rules for a handle.
    bool DispatchInteractEvent(
        const std::string& mod_id,
        const std::string& interact_id,
        RuleEventKind event_kind,
        const ExprEvalContext& env_ctx,
        std::vector<RuntimeCommand>& out_cmds);

    // Mutable access to interact state for runtime pointer hit-testing/drag updates.
    InteractRuntimeState* FindMutableInteractState(const std::string& mod_id, const std::string& interact_id);

    // Evaluate all currently active UE-native [PhysicsProfile*] global/local rules sorted by priority.
    std::vector<ResolvedNativePhysicsRule> EvaluateActiveNativePhysicsRules(
        const ExprEvalContext& env_ctx,
        const std::string& filter_mod_id = {}) const;

    // Evaluate global [MaterialOverride*] rules (scope=global) into io_state.
    void EvaluateGlobalMaterialOverrides(
        const ExprEvalContext& env_ctx,
        const std::string& filter_mod_id,
        SectionAppearanceState& io_state) const;

    // Evaluate pattern-aware global [MaterialOverride*] rules (mesh/material/slot matching + opacity).
    std::vector<GlobalMaterialRuleEvaluation> EvaluateGlobalMaterialRules(
        const ExprEvalContext& env_ctx,
        const std::string& filter_mod_id = {}) const;
    std::vector<GlobalMaterialRuleEvaluation> EvaluateGlobalMaterialRulesForMods(
        const ExprEvalContext& env_ctx,
        const std::vector<std::string>& exclude_mod_ids) const;

    // Evaluate all currently active [MPC*] global GPU parameter collection overrides.
    std::vector<EvaluatedMpcOverride> EvaluateActiveMpcOverrides(
        const ExprEvalContext& env_ctx,
        bool continuous_only = false) const;
    bool HasMpcOverrides() const { return !mpc_programs_.empty(); }
    bool HasContinuousMpcOverrides() const { return has_continuous_mpc_; }
    bool HasActiveContinuousMpcOverrides(const ExprEvalContext& env_ctx) const;

    // Evaluate all global-scope [Attach*] rules (e.g. type=effect Niagara VFX mods).
    std::vector<GlobalAttachmentEvaluation> EvaluateGlobalAttachments(
        const ExprEvalContext& env_ctx) const;
    bool HasGlobalAttachments() const { return !attachment_programs_.empty(); }

    // Inject external game_profile.ini material defaults (overridable by loaded MaterialOverride INIs).
    void SetMaterialDefaults(std::string translucent_parent, std::string opacity_param) {
        default_translucent_parent_ = std::move(translucent_parent);
        default_opacity_param_ = std::move(opacity_param);
    }
    // Lookup INI-configured translucent parent material / opacity param defaults (zero C++ hardcoding).
    void GetMaterialInspectorDefaults(
        std::string& out_translucent_parent,
        std::string& out_opacity_param) const;

    // Lookup a compiled [Transition*] declaration across loaded mods (used by SkinnedMeshCompositor).
    const TransitionDecl* FindTransition(const std::string& mod_id, const std::string& transition_id) const;

    // Persistence (SPF/state.ini with atomic write + legacy state.json one-time read compatibility)
    bool LoadPersistedState(const std::string& path, std::string* out_error = nullptr);
    std::string SerializePersistedState() const;
    bool SavePersistedState(const std::string& path, std::string* out_error = nullptr) const;
    const PanelPersistedMemory& PanelMemory() const { return panel_memory_; }
    void SetPanelMemory(const PanelPersistedMemory& mem) { panel_memory_ = mem; }

    const ModProgram* FindProgram(const std::string& mod_id) const;
    const ModRuntimeState* FindState(const std::string& mod_id) const;
    const std::vector<ModProgram>& Programs() const { return programs_; }
    const std::vector<ModRuntimeState>& States() const { return states_; }
    const std::vector<std::string>& LastReloadErrors() const { return last_reload_errors_; }
    const std::vector<std::string>& LastReloadWarnings() const { return last_reload_warnings_; }

    // Lookup all character mods matching a UE SkeletalMesh logical path (exact path priority, short_name fallback).
    std::vector<const ModProgram*> MatchMesh(
        std::string_view normalized_ue_path,
        std::string_view short_name = {}) const;

    // O(1) check whether any loaded mod declares global-scope physics or material rules.
    bool HasAnyGlobalRules() const { return has_global_rules_; }
    // One UI-thread reader. Caller holds the runtime lock only during this copy.
    // Compiled programs and indexes are immutable within a generation.
    void CopyPanelStateTo(SpfStateStore& view) const {
        if (view.Generation() != Generation()) {
            view.programs_ = programs_;
            view.mod_id_to_index_ = mod_id_to_index_;
            view.physics_programs_ = physics_programs_;
            view.dynamic_programs_ = dynamic_programs_;
            view.curve_programs_ = curve_programs_;
            view.material_programs_ = material_programs_;
            view.attachment_programs_ = attachment_programs_;
            view.mpc_programs_ = mpc_programs_;
            view.mesh_paths_ = mesh_paths_;
            view.mesh_names_ = mesh_names_;
            view.has_continuous_mpc_ = has_continuous_mpc_;
            view.has_global_rules_ = has_global_rules_;
            view.has_global_physics_rules_ = has_global_physics_rules_;
            view.has_author_physics_layers_ = has_author_physics_layers_;
            view.generation_.store(Generation(), std::memory_order_release);
        }
        view.states_ = states_;
        view.key_consumers_ = key_consumers_;
        view.has_pointer_consumer_ = has_pointer_consumer_;
        view.default_translucent_parent_ = default_translucent_parent_;
        view.default_opacity_param_ = default_opacity_param_;
        view.global_paused_ = global_paused_;
        view.last_reload_errors_ = last_reload_errors_;
        view.last_reload_warnings_ = last_reload_warnings_;
    }
    bool HasGlobalMaterialRules() const { return !material_programs_.empty(); }
    bool HasPhysicsRules() const { return !physics_programs_.empty(); }
    bool HasGlobalPhysicsRules() const { return has_global_physics_rules_; }
    bool HasAuthorPhysicsLayers() const { return has_author_physics_layers_; }

    // One byte per Win32 key, modifier combination and edge. Rebuilt only on publish or rebind.
    static constexpr uint8_t kLogicKey = 1;
    static constexpr uint8_t kCharacterKey = 2;
    uint8_t KeyConsumers(uint32_t vk, bool pressed, uint8_t modifiers) const {
        if (vk >= 256 || modifiers >= 8) return 0;
        return key_consumers_[vk][modifiers + (pressed ? 0 : 8)];
    }
    bool HasAnyKeyConsumerForVk(uint32_t vk) const {
        if (vk >= 256) return false;
        for (uint8_t m : key_consumers_[vk]) {
            if (m != 0) return true;
        }
        return false;
    }

private:
    void RebuildKeyIndex();
    int FindProgramIndex(const std::string& mod_id) const;
    bool RecomputeEffective(int idx, const ExprEvalContext& env_ctx, std::string* out_error, bool sample_springs = true);
    bool RecomputeEffectiveIncremental(
        int idx,
        const std::vector<int>& changed_vars,
        const ExprEvalContext& env_ctx,
        std::string* out_error,
        bool sample_springs = true);
    void EmitDirtyCommandsFromMask(
        const ModProgram& prog,
        uint32_t dom_mask,
        const std::string& target_id,
        EventSource source,
        bool interaction_only,
        std::vector<RuntimeCommand>& out_cmds,
        std::string_view scope_key = {}) const;
    void RecomputeScopedEffective(int idx, const std::string& scope_key, const ExprEvalContext& env_ctx);
    void SyncSharedChangeIntoScopes(int idx, const ExprEvalContext& env_ctx);
    bool ValidateAndCoerce(const ParameterDecl& decl, double raw_val, double& out_val, std::string* out_error) const;
    struct PendingStampOp {
        int buffer_index = -1;
        std::array<float, 4> xyzw = {0.0f, 0.0f, 0.0f, 0.0f};
    };
    struct PendingActionEffects {
        std::vector<PendingStampOp> stamps;
        std::vector<int> clear_stamp_buffers; // -1 = all
        std::vector<int> reset_springs;       // -1 = all
    };
    void ApplyPendingActionEffects(
        int mod_idx,
        const PendingActionEffects& effects,
        uint32_t& io_dom_mask);
    void RefreshPointerConsumerFlag();

    bool ExecuteActionInstructions(
        int mod_idx,
        const ActionDecl& action,
        std::vector<double>& scratch_configured,
        const ExprEvalContext& env_ctx,
        std::vector<RuntimeCommand>& pending_cmds,
        PendingActionEffects& pending_effects,
        uint32_t& io_steps,
        int call_depth,
        std::string* out_error,
        std::vector<double>* shared_eval_vars = nullptr) const;
    void DispatchRulesAfterCommit(
        int source_mod_idx,
        const std::vector<int>& changed_params,
        bool sections_changed,
        EventSource source,
        const ExprEvalContext& env_ctx,
        std::vector<RuntimeCommand>& out_cmds,
        int depth = 0);
    void PropagateSyncChannel(
        int source_mod_idx,
        int source_param_idx,
        double new_val,
        EventSource source,
        const ExprEvalContext& env_ctx,
        std::vector<RuntimeCommand>& out_cmds,
        int depth = 0);

    std::atomic<uint64_t> generation_{0};
    bool global_paused_ = false;
    bool has_global_rules_ = false;
    bool has_global_physics_rules_ = false;
    bool has_author_physics_layers_ = false;
    bool has_pointer_consumer_ = false;
    std::vector<size_t> dynamic_programs_;
    std::vector<size_t> curve_programs_;
    std::array<std::array<uint8_t, 16>, 256> key_consumers_{};
    std::vector<size_t> physics_programs_;
    std::vector<size_t> material_programs_;
    std::vector<size_t> attachment_programs_;
    std::vector<size_t> mpc_programs_;
    bool has_continuous_mpc_ = false;
    using MeshIndex = std::unordered_map<std::string, std::vector<size_t>>;
    MeshIndex mesh_paths_, mesh_names_;
    std::vector<ModProgram> programs_;
    std::vector<ModRuntimeState> states_;
    std::unordered_map<std::string, int> mod_id_to_index_;
    std::unordered_map<std::string, PersistedModState> persisted_;
    std::string default_translucent_parent_;
    std::string default_opacity_param_;
    PanelPersistedMemory panel_memory_;
    std::vector<std::string> last_reload_errors_;
    std::vector<std::string> last_reload_warnings_;
};

} // namespace spf
