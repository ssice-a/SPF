#pragma once

#include "core/spf_mod_program.h"
#include "core/spf_state_store.h"
#include "ue/spf_ue_types.h"
#include "ui/spf_ui_panel.h"

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace spf {

// Shared zero-allocation bone glob matcher & non-body mesh filter (single source of truth for AnimChain + Pre-Hook).
bool MatchBonePatternList(std::string_view bpath, const std::vector<std::string>& patterns);
bool IsNonBodyPartMeshShortName(std::string_view short_name);

// UE 5.4 AnimChain Bridge:
//   - Mounts / toggles author UE PPABP assets via SetOverridePostProcessAnimBP ([PhysicsLayer])
//   - Reflects & hot-tunes existing SP_PABP / PPABP KawaiiPhysics & AnimDynamics nodes in-place ([PhysicsProfile*]),
//     restoring exact original parameters on F11 / F10 reload (ZERO custom cloth solver code!)
//   - Respects allow_when_disabled policy when game sets bDisablePostProcessBlueprint = true
//   - Triggers ResetDynamics(ETeleportType::ResetPhysics) on teleport / cutscene cut / hidden->visible
class SpfUeAnimChain {
public:
    struct ChainSlot {
        std::string owner_mod_id;
        std::string layer_id;
        std::string ppabp_path;
        std::string link_tag; // Empty = primary OverridePostProcessAnimBP; non-empty = LinkAnimGraphByTag addon slot
        int priority = 0;
        PhysicsPhase phase = PhysicsPhase::Post;
        bool allow_when_disabled = true;
        bool reset_on_teleport = true;
        bool enabled = true;
        UeAnimInstanceHandle anim_instance = 0;
    };

    struct NativePhysicsBinding {
        std::string mod_id;
        std::string rule_id;
        std::string profile_id;
        PhysicsPhase phase = PhysicsPhase::Post;
        bool reset_on_teleport = true;
        std::vector<std::string> bone_names;
        UeNativePhysicsSettings settings;
        UeNativePhysicsNodeHandle node_handle = 0;
    };

    void SetBackend(IUeEngineBackend* backend) { backend_ = backend; }

    // Synchronize author secondary PPABP primary + tagged LinkAnimGraphByTag addon slots for one mod on a component,
    // then re-arbitrate across ALL mods registered on that component (so Mod B without [Physics*] never wipes Mod A!).
    // Returns true if the primary PPABP or any addon link changed (requiring AnimVar / anim re-sync).
    bool SyncComponentLayers(
        const UeRegisteredComponent& reg,
        const ModProgram& prog,
        const SectionAppearanceState& app_state);

    // Prune declared layers belonging to mods that are no longer matched to comp and re-arbitrate survivors.
    void PruneUnmatchedModLayers(const UeRegisteredComponent& reg);

    // Synchronize UE-native [PhysicsProfile*] in-place overrides on existing SP_PABP / author PPABP physics nodes.
    // Selects preview_world_damping automatically when reg.source == EntitySource::Ui.
    // Set allow_live_reinit=false when invoked from inside UE lifecycle hooks (OnRegister / SetSkinnedAssetAndUpdate)
    // so SetDisablePostProcessBlueprint / ReinitPostProcessAnimInstance are deferred to the next clean GameThread tick!
    void SyncNativePhysicsRules(
        const UeRegisteredComponent& reg,
        const std::vector<ResolvedNativePhysicsRule>& rules,
        bool allow_live_reinit = true);

    // Restore all overridden UE-native physics nodes on a component (used on F11 pause / unregister).
    // Set allow_ue_calls=false when invoked from inside UE's OnUnregister/SetSkinnedAssetAndUpdate teardown hook
    // to avoid re-entrant UE ProcessEvent (SetDisablePostProcessBlueprint / InitAnim) during actor/world destruction!
    void ClearNativePhysics(UeComponentHandle comp, bool allow_ue_calls = true);

    void RemoveComponent(
        UeComponentHandle comp,
        bool allow_ue_calls = true,
        std::vector<UeAnimInstanceHandle>* out_deferred_primary_insts = nullptr);
    bool HasPrimaryAuthorLayer(UeComponentHandle comp) const;
    void ResetNonMatchingPhysicsCache() { non_matching_physics_comps_.clear(); }

    // Reset physics velocity on teleport / cutscene camera cut / visibility reveal.
    void NotifyTeleportOrReveal(UeComponentHandle comp);

    const std::vector<NativePhysicsBinding>* FindNativePhysicsBindings(UeComponentHandle comp) const;
    std::vector<PhysicsComponentDiagnostic> CollectDiagnostics(
        const std::unordered_map<UeComponentHandle, UeRegisteredComponent>& components) const;
    bool ShouldForceEnablePpabp(UeComponentHandle comp) const;
    bool HasActiveAuthorLayers() const { return !chains_.empty(); }
    bool HasPendingPhysicsRetry() const {
        return !pending_physics_retry_.empty() || !pending_cdo_reinit_comps_.empty() ||
               !pending_force_ppabp_comps_.empty() || !pending_author_layer_retry_.empty();
    }
    void ClearPendingPhysicsRetries(UeComponentHandle comp) {
        pending_physics_retry_.erase(comp);
        pending_cdo_reinit_comps_.erase(comp);
        pending_force_ppabp_comps_.erase(comp);
        physics_retry_counts_.erase(comp);
        if (backend_) last_ppabp_ptr_[comp] = backend_->GetPostProcessAnimInstancePtr(comp);
    }
    bool NeedsLatePhysicsResync(UeComponentHandle comp) const;
    std::vector<UeComponentHandle> ConsumeCdoUnlockedComponents();
    bool HasAnyLiveUnlockRule() const { return !live_unlock_comps_.empty(); }
    size_t TrackedComponentCount() const { return chains_.size(); }
    size_t TrackedNativePhysicsCount() const { return native_physics_.size(); }

private:
    struct DesiredLayer {
        std::string owner_mod_id;
        std::string layer_id;
        std::string ppabp_path;
        std::string link_tag;
        int priority = 0;
        PhysicsPhase phase = PhysicsPhase::Post;
        bool allow_when_disabled = false;
        bool reset_on_teleport = true;
    };
    struct CompDiagCache {
        std::vector<std::string> matched_bones;
        bool unlocked_excluded_cdo = false;
        bool has_ppabp = false;
    };
    bool ReconcileComponentLayers(const UeRegisteredComponent& reg);
    IUeEngineBackend* backend_ = nullptr;
    std::unordered_map<UeComponentHandle, std::unordered_map<std::string, std::vector<DesiredLayer>>> desired_layers_by_mod_;
    std::unordered_map<UeComponentHandle, std::vector<ChainSlot>> chains_;
    std::unordered_map<UeComponentHandle, std::vector<NativePhysicsBinding>> native_physics_;
    std::unordered_map<UeComponentHandle, CompDiagCache> diag_cache_;
    std::unordered_map<UeComponentHandle, void*> last_ppabp_ptr_;
    std::unordered_set<UeComponentHandle> forced_ppabp_comps_;
    std::unordered_set<UeComponentHandle> pending_physics_retry_;
    std::unordered_set<UeComponentHandle> pending_author_layer_retry_;
    std::unordered_set<UeComponentHandle> pending_cdo_reinit_comps_;
    std::unordered_set<UeComponentHandle> pending_force_ppabp_comps_;
    std::unordered_set<UeComponentHandle> non_matching_physics_comps_;
    std::unordered_map<UeComponentHandle, int> physics_retry_counts_;
    std::unordered_map<UeComponentHandle, int> author_layer_retry_counts_;
    std::unordered_set<UeComponentHandle> cdo_unlocked_comps_;
    std::unordered_set<UeComponentHandle> live_unlock_comps_;
    std::unordered_set<UeComponentHandle> logged_physics_comps_;
};

} // namespace spf
