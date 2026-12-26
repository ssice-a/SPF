#pragma once

#include "core/spf_config.h"
#include "core/spf_state_store.h"
#include "core/spf_transition.h"
#include "ue/spf_ue_anim_chain.h"
#include "ue/spf_ue_types.h"

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace spf {

// UE 5.4 Lightweight Runtime Adapter + SkinnedMeshCompositor (3-Layer Arbitrator):
//   - Zero global Actor/NPC scanning: driven strictly by USkinnedMeshComponent registration callbacks
//   - Frame-0 appearance & attachment sync for Player / NPC / Cutscene / Dealer / UI Preview / UPoseableMeshComponent
//   - Layer 0: ModHub ToggleGroup managed sections & MID scalars (zero-flicker guard)
//   - Layer 1: Global logic rules (scope=global, e.g., all-character native KawaiiPhysics/AnimDynamics)
//   - Layer 2: Active [Transition*] dissolve progress runner (show=begin / hide=end + rapid reversal)
//   - Coordinates SpfUeAnimChain for author PPABP chaining + UE-native physics node injection
class SpfUeRuntime {
public:
    void SetBackend(IUeEngineBackend* backend);
    void SetGlobalConfig(const GlobalConfig& cfg) { cfg_ = cfg; }
    const GlobalConfig& Config() const { return cfg_; }
    void SetAntiFadeProfile(const AntiFadeProfileConfig& prof) {
        if (camera_fade_disabled_applied_) {
            ApplyCameraAntiFade(false);
        }
        anti_fade_profile_ = prof;
    }
    void SetHideUidProfile(const HideUidProfileConfig& prof) {
        if (hide_uid_applied_) {
            ApplyHideUid(false);
        }
        hide_uid_profile_ = prof;
    }
    SpfUeAnimChain& AnimChain() { return anim_chain_; }
    const SpfUeAnimChain& AnimChain() const { return anim_chain_; }
    const SpfTransitionRunner& Transitions() const { return transitions_; }

    // Called from USkinnedMeshComponent::SetSkinnedAssetAndUpdate / OnRegister hook.
    // Matches logical mesh path against store (or global native physics rules) and applies on Frame 0!
    bool OnComponentMeshBound(
        UeComponentHandle comp,
        std::string_view mesh_ue_path,
        std::string_view short_name,
        EntitySource source,
        bool is_poseable_mesh,
        bool has_game_ppabp,
        const SpfStateStore& store,
        const ExprEvalContext& env_ctx,
        bool is_player_pawn = false,
        uint64_t now_ms = 0,
        std::string_view actor_name = {},
        int32_t ue_obj_index = -1,
        int32_t ue_obj_serial = 0);
    bool MaterialModsOnly() const { return cfg_.material_mods_only; }

    // Called from USkinnedMeshComponent::OnUnregister / EndPlay hook.
    // Set in_ue_lifecycle_hook=true inside OnUnregister/SetSkinnedAssetAndUpdate hooks to avoid re-entrant UE ProcessEvent!
    void OnComponentUnregistered(UeComponentHandle comp, bool in_ue_lifecycle_hook = false);

    // Zero-flicker guard called BEFORE game's USkinnedMeshComponent::ShowMaterialSection executes.
    // Returns false if SPF overrides/blocks the game's write on a mod-managed section (returns desired visibility in io_visible).
    bool FilterGameShowMaterialSection(
        UeComponentHandle comp,
        int section_index,
        bool& io_visible) const;

    // Update Layer-0 composited visibility when the user edits a slot directly from the live Material Slots panel
    // so the zero-flicker guard stays synchronized with the panel toggle instead of fighting it back.
    void OverrideLiveSectionVisibility(UeComponentHandle comp, int section_index, bool visible);

    // Called AFTER game calls ShowAllMaterialSections (e.g., combat-end reset): immediately re-applies managed sections in 0 frames!
    void OnGameShowAllMaterialSections(
        UeComponentHandle comp,
        const SpfStateStore& store,
        const ExprEvalContext& env_ctx);

    // Called AFTER game calls SetSkeletalMesh / SetSkeletalMeshAsset / SetSkinnedAssetAndUpdate:
    // UE 5.4 wipes LODInfo.HiddenMaterials inside AllocateTransformData(), so immediately re-apply managed sections!
    void OnGameSkeletalMeshReset(
        UeComponentHandle comp,
        const SpfStateStore& store,
        const ExprEvalContext& env_ctx);

    // Event-driven PPABP lifecycle handler: called when SetOverridePostProcessAnimBP / SetAnimInstanceClass /
    // SetDisablePostProcessBlueprint runs on a component so recreated KawaiiPhysics nodes are re-applied immediately!
    void OnPostProcessAnimChanged(
        UeComponentHandle comp,
        const SpfStateStore& store,
        const ExprEvalContext& env_ctx);

    // True when an active physics rule or [PhysicsLayer] requires PostProcessAnimBlueprint to stay enabled.
    bool ShouldKeepPostProcessAnimEnabled(UeComponentHandle comp) const;

    // Remove any components whose UObject was GC-collected (e.g. during LoadMap / Red Vine Gambit).
    size_t PruneDeadComponents();

    // Bounded 1-shot post-bind catchup for components whose PostProcessAnimInstance was created after OnRegister
    // or replaced by C++ InitAnim(). Zero steady-state polling!
    size_t VerifyAndHealLatePhysics(
        const SpfStateStore& store,
        const ExprEvalContext& env_ctx);

    bool HasPendingPhysicsRetry() const { return !pending_author_layers_.empty() || anim_chain_.HasPendingPhysicsRetry(); }

    // Lightweight GameThread drift verifier: probes 1 hidden section per tracked component via
    // USkinnedMeshComponent::IsMaterialSectionShown and instantly heals any silent UE C++ LODInfo wipe
    // (map switches, PostLoad->OnRegister race, mode transitions like Red Vine Gambit, AllocateTransformData).
    size_t VerifyAndHealSectionVisibility(
        const SpfStateStore& store,
        const ExprEvalContext& env_ctx,
        uint64_t now_ms);

    // Update live player-pawn ownership flags for currently tracked components (called when K2_GetPawn changes).
    void UpdateComponentPlayerPawnFlag(UeComponentHandle comp, bool is_player_pawn);

    // Apply dirty state / runtime commands produced by hotkeys, panel, or F10 reload across all active components.
    // Pass skip_hidden_continuous=true for 60Hz curve/spring/interact ticks so hidden pooled actors sleep at 0 CPU
    // and catch up seamlessly on their first visible tick.
    void ApplyCommands(
        const std::vector<RuntimeCommand>& cmds,
        const SpfStateStore& store,
        const ExprEvalContext& env_ctx,
        bool skip_hidden_continuous = false);

    void ResetTickPerfBreakdown() { tick_perf_ = {}; }
    const RuntimeTickPerfBreakdown& TickPerfBreakdown() const { return tick_perf_; }
    void CollectComponentVisibilitySummary(
        size_t& out_visible, size_t& out_hidden, size_t& out_niagara_paused) const;

    // Per-frame compositor tick: steps Layer-2 [Transition*] dissolve progress & updates MID scalars/visibility.
    void StepFrame(double dt);
    bool HasAnyActiveTransition() const { return transitions_.ActiveCount() > 0; }
    bool HasActiveNiagaraGroundTraces() const { return active_ground_trace_count_ > 0; }
    uint32_t MinGroundTraceIntervalMs() const { return min_ground_trace_interval_ms_; }
    void StepNiagaraGroundTraces(double dt);
    bool HasDeferredLifecycleCleanups() const {
        return !pending_destroy_attachments_.empty() || !pending_ppabp_restores_.empty() ||
               !pending_sibling_anim_stops_.empty() || !pending_sibling_zero_resets_.empty();
    }
    void DrainDeferredLifecycleCleanups();

    // Global UE MaterialParameterCollection ([MPC*]) synchronization & built-in Camera Near-Fade toggle.
    void SyncMpcOverrides(
        const SpfStateStore& store,
        const ExprEvalContext& env_ctx,
        bool continuous_only = false);
    void ApplyCameraAntiFade(bool disable_fade, bool force_reassert = false);
    void ReassertCameraAntiFade();
    void ApplyHideUid(bool hide_uid, bool force_rescan = true);
    void ReassertHideUid(bool force_rescan = false);

    // Evaluates live [Interact*] 3D bone zones against current MouseInputSnapshot using ProjectBoneToScreen.
    // Returns button capture bitmask (bit0=LMB, bit1=RMB, bit2=MMB) for WndProc click-through protection.
    uint8_t TickPointerInteracts(
        const MouseInputSnapshot& mouse,
        bool allow_capture,
        SpfStateStore& store,
        const ExprEvalContext& env_ctx,
        std::vector<RuntimeCommand>& out_cmds);

    // Re-sync all live components (e.g. after F10 generation publish, F11 pause toggle, or cutscene transition).
    void ResyncAllComponents(const SpfStateStore& store, const ExprEvalContext& env_ctx, bool cutscene_only = false);
    // O(1) cached set of mod_ids currently bound to at least one live component (0 heap allocs per tick!).
    const std::unordered_set<std::string>& BoundModIdsFast() const;

    std::unordered_map<std::string, EntityCountSummary> CollectEntityCounts() const;
    uint64_t EntityCountRevision() const { return entity_count_revision_; }
    std::unordered_set<std::string> CollectActiveModIds() const;
    // Collect ONLY mods that currently have at least one component visibly rendered ON-SCREEN.
    // out_preferred_world prioritizes the controlled PlayerPawn (or on-screen World entity).
    // Returns true if the backend supports live on-screen queries; false falls back to CollectActiveModIds().
    bool CollectOnScreenActiveModIds(
        std::unordered_set<std::string>& out_on_screen_mods,
        std::unordered_set<std::string>& out_preferred_world_mods,
        std::vector<std::string>* out_off_screen_mods = nullptr) const;
    size_t RegisteredComponentCount() const { return components_.size(); }
    const std::unordered_map<UeComponentHandle, UeRegisteredComponent>& RegisteredComponents() const {
        return components_;
    }
    // True ONLY when comp is managed by a CharacterMod (preserves third-party pure-Pak mirroring even when Global Rules are active!).
    bool IsComponentManaged(UeComponentHandle comp) const {
        const auto it = components_.find(comp);
        return it != components_.end() && !it->second.matched_mod_id.empty();
    }
    bool IsComponentTracked(UeComponentHandle comp) const { return components_.count(comp) > 0; }
    std::vector<PhysicsComponentDiagnostic> CollectPhysicsDiagnostics() const {
        return anim_chain_.CollectDiagnostics(components_);
    }
    bool IsPointerDragging() const { return active_drag_comp_ != 0; }
    bool NeedsPointerRelease() const { return !active_drag_mod_.empty() && !active_drag_comp_; }
    bool HasBoundPointerConsumer(const SpfStateStore& store) const;
    bool AllBoundPointersRequireCursor(const SpfStateStore& store) const;
    uint64_t TotalSectionHeals() const { return total_section_heals_; }
    void DestroyAllNiagaraAttachments();

private:
    struct PendingTransitionSpec {
        const TransitionDecl* decl = nullptr;
        double duration = 0.5;
    };

    enum ComponentDirtyBits : uint32_t {
        kDirtyNone        = 0u,
        kDirtySections    = 1u << 0,
        kDirtyMorphs      = 1u << 1,
        kDirtyAnimVars    = 1u << 2,
        kDirtyMaterials   = 1u << 3,
        kDirtyAttachments = 1u << 4,
        kDirtyPhysics     = 1u << 5,
        kDirtyAnimations  = 1u << 6,
        kDirtyAll         = 0x7Fu,
    };

    void ApplyComponentState(
        UeRegisteredComponent& reg,
        const ModProgram& prog,
        const SpfStateStore& store,
        const ExprEvalContext& env_ctx,
        const PendingTransitionSpec* pending_transition = nullptr,
        uint32_t dirty_mask = kDirtyAll,
        bool force_apply = false,
        bool allow_live_reinit = true);

    void ApplyGlobalMaterialRulesToComponent(
        const UeRegisteredComponent& reg,
        const std::vector<GlobalMaterialRuleEvaluation>& rules);
    void RestoreGlobalMaterialSlotsForComponent(UeComponentHandle comp);
    void RecompositeMaterialSlot(
        const UeRegisteredComponent& reg,
        int slot_index,
        const std::vector<GlobalMaterialRuleEvaluation>* global_rules_override = nullptr);
    bool ComputeCompositedSectionVisibility(
        const UeRegisteredComponent& reg,
        int section_index,
        bool& out_visible) const;

    void SyncAttachments(
        const UeRegisteredComponent& reg,
        const ModProgram& prog,
        const SectionAppearanceState& app_state,
        const SectionAppearanceState* prev_state = nullptr);
    void SyncGlobalAttachmentsForComponent(
        const UeRegisteredComponent& reg,
        const std::vector<GlobalAttachmentEvaluation>& evals);

    void DestroyAllAttachments(UeComponentHandle comp);
    UeComponentHandle ResolveTargetMeshComp(
        UeComponentHandle body_comp,
        MeshComponentTarget target,
        bool require_anim_instance) const;
    void RecountActiveGroundTraces();
    void RunSingleGroundTrace(UeComponentHandle parent_comp, UeAttachmentRuntimeRecord& rec, bool force_push);

    struct DeferredDestroyAttachment {
        UeComponentHandle child = 0;
        bool is_niagara = false;
    };
    struct DeferredPpabpRestore {
        UeComponentHandle comp = 0;
        UeAnimInstanceHandle anim_inst = 0;
    };
    struct DeferredSiblingAnimStop {
        UeComponentHandle target_comp = 0;
        std::string path;
        float blend_out = 0.2f;
    };
    struct DeferredSiblingZeroReset {
        UeComponentHandle target_comp = 0;
        std::vector<std::string> morph_names;
        std::vector<std::string> scalar_var_names;
        std::vector<std::string> vec_var_names;
    };
    struct SiblingTargetHandles {
        UeComponentHandle face_morph_comp = 0;
        UeComponentHandle hair_morph_comp = 0;
        UeComponentHandle face_anim_comp = 0;
        UeComponentHandle hair_anim_comp = 0;
    };
    std::vector<DeferredDestroyAttachment> pending_destroy_attachments_;
    std::vector<DeferredPpabpRestore> pending_ppabp_restores_;
    std::vector<DeferredSiblingAnimStop> pending_sibling_anim_stops_;
    std::vector<DeferredSiblingZeroReset> pending_sibling_zero_resets_;
    std::unordered_map<UeComponentHandle, SiblingTargetHandles> last_sibling_targets_;
    size_t active_ground_trace_count_ = 0;
    uint32_t min_ground_trace_interval_ms_ = 50u;
    size_t ground_trace_cursor_ = 0;
    uint64_t last_hover_test_ms_ = 0;
    mutable std::unordered_set<std::string> bound_mod_ids_cache_;
    mutable uint64_t bound_mod_ids_rev_ = 0;

    IUeEngineBackend* backend_ = nullptr;
    GlobalConfig cfg_ = GlobalConfig::Defaults();
    AntiFadeProfileConfig anti_fade_profile_ = AntiFadeProfileConfig::Defaults();
    HideUidProfileConfig hide_uid_profile_ = HideUidProfileConfig::Defaults();
    SpfUeAnimChain anim_chain_;
    SpfTransitionRunner transitions_;

    struct SectionVerifyState {
        uint64_t last_probe_ms = 0;
        size_t probe_cursor = 0;
        uint32_t consecutive_drifts = 0;
        bool logged_backoff = false;
    };

    std::unordered_set<UeComponentHandle> pending_author_layers_;
    std::unordered_map<UeComponentHandle, UeRegisteredComponent> components_;
    std::unordered_map<UeComponentHandle, std::unordered_map<std::string, SectionAppearanceState>> last_applied_by_mod_;
    std::unordered_map<UeComponentHandle, std::unordered_map<int, bool>> composited_sections_;
    std::unordered_map<UeComponentHandle, std::vector<UeAttachmentRuntimeRecord>> attachments_;
    std::unordered_map<UeComponentHandle, NiagaraEvaluatedParams> global_niagara_param_cache_;
    std::unordered_map<UeComponentHandle, SectionVerifyState> section_verify_state_;
    struct CachedMaterialHeaders {
        std::string mesh_ue_path;
        std::vector<UeMaterialSlotInfo> slots;
    };
    std::unordered_map<UeComponentHandle, std::unordered_set<int>> global_mat_modified_slots_;
    std::unordered_map<UeComponentHandle, std::vector<GlobalMaterialRuleEvaluation>> last_global_mat_rules_;
    std::unordered_map<UeComponentHandle, CachedMaterialHeaders> cached_mat_headers_;
    uint64_t total_section_heals_ = 0;
    uint64_t entity_count_revision_ = 1;
    RuntimeTickPerfBreakdown tick_perf_{};
    bool camera_fade_disabled_applied_ = false;
    bool hide_uid_applied_ = false;

    struct OwnedAnimation {
        std::string mod_id;
        std::string id;
        std::string path;
        std::string slot_name;
        std::string section_name;
        UeComponentHandle target_comp = 0; // Body or resolved sibling Face/Hair component
        float blend_out = 0.2f;
        float last_rate = -1.0f;
    };
    std::unordered_map<UeComponentHandle, std::vector<OwnedAnimation>> owned_animations_;
    // A mod may have several instances but only one mouse. Ownership survives
    // button-up through rebound. Zero quarantines a destroyed/reused handle.
    std::unordered_map<std::string, UeComponentHandle> interaction_owners_;
    uint64_t interaction_generation_ = 0;
    // Active 3D drag state for [Interact*] handles
    std::string active_drag_mod_;
    std::string active_drag_id_;
    UeComponentHandle active_drag_comp_ = 0;
    float drag_start_screen_x_ = 0.0f;
    float drag_start_screen_y_ = 0.0f;
    Vec3f drag_start_world_pos_{};
    float drag_px_per_cm_ = 4.0f;
    bool drag_has_basis_ = false;
    Vec2f drag_basis_x_{};
    Vec2f drag_basis_y_{};
    Vec2f drag_basis_z_{};
    Vec3f drag_world_axis_x_{1.0f, 0.0f, 0.0f};
    Vec3f drag_world_axis_y_{0.0f, 1.0f, 0.0f};
    Vec3f drag_world_axis_z_{0.0f, 0.0f, 1.0f};
    Vec3f drag_limb_axis_{0.0f, 0.0f, -1.0f}; // Unit vector along bone->bone_b in drag_space
    bool drag_has_comp_frame_ = false;
    Vec3f drag_comp_origin_{};
    Vec3f drag_comp_axis_x_{1.0f, 0.0f, 0.0f};
    Vec3f drag_comp_axis_y_{0.0f, 1.0f, 0.0f};
    Vec3f drag_comp_axis_z_{0.0f, 0.0f, 1.0f};
    bool drag_has_bone_frame_ = false;
    Vec3f drag_bone_origin_{};
    Vec3f drag_bone_axis_x_{1.0f, 0.0f, 0.0f};
    Vec3f drag_bone_axis_y_{0.0f, 1.0f, 0.0f};
    Vec3f drag_bone_axis_z_{0.0f, 0.0f, 1.0f};
    bool prev_lmb_ = false;
    bool prev_rmb_ = false;
    bool prev_mmb_ = false;

    // Reusable hot-path scratch buffers (zero steady-state heap allocs on 60Hz ticks!)
    SectionAppearanceState eval_scratch_app_;
    bool eval_scratch_in_use_ = false; // Re-entrancy guard (e.g., SpawnAndAttachMesh -> synchronous OnRegister)
    std::vector<IUeEngineBackend::AnimScalarWrite> anim_scalar_batch_scratch_;
    std::vector<IUeEngineBackend::AnimVectorWrite> anim_vec_batch_scratch_;
    std::unordered_map<UeComponentHandle, uint8_t> interact_vis_cache_scratch_;
};

} // namespace spf
