#pragma once

#include "assets/spf_resource_manager.h"
#include "ue/spf_ue54_abi.h"
#include "ue/spf_ue_runtime.h"
#include "ui/spf_ui_orchestrator.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace spf {

struct LiveBridgeContext {
    SpfStateStore& store;
    SpfUeRuntime& ue_runtime;
    SpfUiOrchestrator& ui_orchestrator;
    const GlobalConfig& config;
    std::recursive_mutex* runtime_mutex = nullptr; // Acquired ONLY on non-Ignored slow paths (0 ns on fast skip!)
};

// Concrete UE 5.4 Live Reflection Bridge implementing BOTH SPF engine seams:
//   1. IUeEngineBackend  — USkinnedMeshComponent sections, morphs, MIDs, attachments, Niagara, Montages,
//                          SetOverridePostProcessAnimBP, in-place KawaiiPhysics/AnimDynamics live override
//   2. IUeUmgBackend     — UUserWidget lifecycle, AddViewportWidgetContent (level-persistent!),
//                          WidgetTree zero-Blueprint bind.* wiring, and SpfShell*/SpfOn* callbacks
//
// Hardening guarantees:
//   - O(1) zero-allocation ProcessEvent hot-path filter (2048-slot direct-mapped FName index cache, <2 ns skip)
//   - GC-safe UeWeakObjectHandle caches validated via FUObjectArray SerialNumber + Garbage flags
//   - 4-tier symbol resolution: External Loader > explicit RVA > read-only AOB pattern > safe fallback
class SpfUe54LiveBridge : public IUeEngineBackend, public IUeUmgBackend {
public:
    void Configure(const Ue54OffsetsProfile& profile, const Ue54SymbolTable& symbols);
    bool LoadOffsetsAndBind(
        const std::string& offsets_ini_path,
        uintptr_t module_base,
        size_t image_size = 0,
        std::string* out_err = nullptr);

    Ue54ReflectionReader& Reflection() { return refl_; }
    const Ue54ReflectionReader& Reflection() const { return refl_; }
    bool IsReady() const { return is_ready_.load(std::memory_order_acquire); }
    void RefreshReadyFlag() noexcept {
        is_ready_.store(refl_.Symbols().HasCoreReflection(), std::memory_order_release);
    }

    // Evict any MID or UMG child handles whose UObject was garbage-collected or slot-recycled by UE.
    // Pass is_map_transition=false for routine periodic hygiene so live-world steady-state caches stay warm.
    size_t PurgeStaleCaches(bool is_map_transition = true);
    // Inject update-resilient external material defaults from _SPF\game_profile.ini (zero C++ hardcoding!)
    void SetMaterialDefaults(
        std::vector<std::string> translucent_parents,
        std::string opacity_param,
        std::string opacity_masked_param,
        std::vector<std::pair<std::string, float>> translucent_reset_scalars,
        std::vector<std::string> dissolve_parents,
        uint32_t morph_usage_bit_override = 0) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        profile_translucent_parents_ = std::move(translucent_parents);
        profile_opacity_param_ = std::move(opacity_param);
        profile_opacity_masked_param_ = std::move(opacity_masked_param);
        profile_translucent_reset_scalars_ = std::move(translucent_reset_scalars);
        profile_dissolve_parents_ = std::move(dissolve_parents);
        profile_morph_usage_bit_override_ = morph_usage_bit_override;
        for (auto& kv : saved_slot_materials_) {
            kv.second.translucent_parent_missing = false;
            kv.second.translucent_parent_failed_ms = 0;
            kv.second.translucent_parent_failed_path.clear();
        }
    }
    void SetAntiFadeProfile(const AntiFadeProfileConfig& prof);
    void SetHideUidProfile(const HideUidProfileConfig& prof);
    std::string BuildUpdateResilienceDiagnostics() const;

    // Clear negative asset-load cache (called on F10 hot-reload so newly mounted Pak assets resolve immediately).
    void ClearNegativeAssetCache();
    void SetPlayerControllerClass(const void* pc_class) { player_controller_class_ = pc_class; }
    void SetUserWidgetClass(const void* uw_class) { user_widget_class_ = uw_class; }
    void CacheLiveGameEngine(void* engine);
    void NotifyLivePlayerController(void* pc);
    void CacheWidgetLibrary(void* cdo) { cached_wbl_cdo_weak_ = refl_.MakeWeak(cdo); }
    void CacheKismetLibrary(void* cdo) { cached_ksl_cdo_weak_ = refl_.MakeWeak(cdo); }
    void CacheMaterialLibrary(void* cdo) { cached_kml_cdo_weak_ = refl_.MakeWeak(cdo); }
    void CacheGameplayStatics(void* cdo) { cached_gps_cdo_weak_ = refl_.MakeWeak(cdo); }
    void SetWorldClass(const void* world_class) { world_class_ = world_class; }
    void SetPrimitiveComponentClass(const void* prim_class) { primitive_component_class_ = prim_class; }
    // O(1) event-driven cleanup called directly from OnUnregister() — replaces 30s periodic cache sweeps!
    void EvictComponentCaches(UeComponentHandle comp);
    size_t TrackedCacheEntryCount() const;

    // Optional Frame-0 lazy bind callback invoked inside OnPreProcessEvent when an unbound USkinnedMeshComponent
    // calls ShowMaterialSection / SetMaterial / SetSkeletalMesh before the background slot sweep reaches it.
    void SetOnDemandBindCallback(std::function<bool(void* comp)> cb) {
        on_demand_bind_cb_ = std::move(cb);
    }

    // Throttled (~4 Hz) UE 5.4 native context query via PlayerController::K2_GetPawn() & GetViewTarget().
    // Returns live PlayerPawn* (100% deterministic World vs NPC identification) & CineCamera cutscene status.
    void QueryLiveGameContext(bool& out_in_cutscene, void*& out_player_pawn, bool force_refresh = false);
    void* GetCachedPlayerPawn() const;
    bool IsInCutsceneCached() const { return cached_in_cutscene_; }
    bool ConsumeMapContextChanged() {
        const bool v = map_context_changed_;
        map_context_changed_ = false;
        return v;
    }
    bool ConsumePlayerPawnChanged() {
        const bool v = player_pawn_changed_;
        player_pawn_changed_ = false;
        return v;
    }
    int32_t CachedNumLodsForComponent(UeComponentHandle comp);
    int32_t CurrentGObjectsCount() const;

    // Direct asset resolution helper (used internally & exposed for tests):
    // Weak cache -> negative cache -> StaticFind/LoadObject -> KismetSystemLibrary::LoadAsset_Blocking -> GUObjectArray.
    void* ResolveAssetPath(std::string_view ue_path, bool require_class = false) {
        return ResolveObjectByPath(ue_path, require_class);
    }

    // ------------------------------------------------------------------------
    // ProcessEvent Interception Entry Point (O(1) zero-alloc hot path!)
    // Returns true if the call was handled/consumed and original ProcessEvent should be skipped.
    // ------------------------------------------------------------------------
    bool OnPreProcessEvent(void* uobj, void* ufunc, void* params, LiveBridgeContext& ctx);
    void OnPostProcessEvent(void* uobj, void* ufunc, void* params, LiveBridgeContext& ctx);

    // Helpers used by UFunction::Func Blueprint VM hooks (zero recursion, thread-local!)
    bool HasInternalPeDepth() const;
    std::shared_ptr<const std::vector<ReflectedParamInfo>> GetCachedFuncParams(const void* ufunc) {
        return LookupCachedFuncParams(ufunc);
    }
    void InvokeOriginalProcessEventDirect(void* obj, void* ufunc, void* params);

    // Callback invoked on GameThread when CreateUserWidget instantiates a Blueprint widget (used to hook lazy-loaded BFL_SpfApi).
    void SetOnWidgetCreatedCallback(std::function<void()> cb) {
        on_widget_created_cb_ = std::move(cb);
    }
    // Callback invoked on GameThread after Way A/B UMG interaction mutates SpfStateStore (persists state & refreshes standalone panel).
    void SetOnUmgMutatedCallback(std::function<void()> cb) {
        on_umg_mutated_cb_ = std::move(cb);
    }

    // Lock-free O(1) 3-nanosecond fast filters for ProcessEvent & UFunction hooks (BEFORE FFrame::Step / mutex!):
    bool HasAnySavedSlotMaterialsFast() const {
        return saved_slot_mat_count_.load(std::memory_order_relaxed) > 0;
    }
    bool HasSavedSlotMaterialForCompFast(const void* comp) const {
        if (!comp || saved_slot_mat_count_.load(std::memory_order_relaxed) == 0) return false;
        const uintptr_t p = reinterpret_cast<uintptr_t>(comp);
        const size_t h0 = static_cast<size_t>(((p >> 4) ^ (p >> 17)) & 4095u);
        const size_t h1 = static_cast<size_t>((((p >> 7) * 2654435761ULL) >> 20) & 4095u);
        return (saved_slot_comps_bloom_[h0 >> 6].load(std::memory_order_relaxed) & (1ULL << (h0 & 63u))) != 0 &&
               (saved_slot_comps_bloom_[h1 >> 6].load(std::memory_order_relaxed) & (1ULL << (h1 & 63u))) != 0;
    }
    bool IsTrackedComponentFast(const void* comp) const {
        if (!comp) return false;
        const uintptr_t p = reinterpret_cast<uintptr_t>(comp);
        const size_t h0 = static_cast<size_t>(((p >> 4) ^ (p >> 17)) & 4095u);
        const size_t h1 = static_cast<size_t>((((p >> 7) * 2654435761ULL) >> 20) & 4095u);
        return (tracked_comps_bloom_[h0 >> 6].load(std::memory_order_relaxed) & (1ULL << (h0 & 63u))) != 0 &&
               (tracked_comps_bloom_[h1 >> 6].load(std::memory_order_relaxed) & (1ULL << (h1 & 63u))) != 0;
    }
    bool HasAnyBoundChildrenFast() const {
        return bound_child_count_.load(std::memory_order_relaxed) > 0;
    }
    bool HasAnyMorphCompatCompFast() const {
        return morph_compat_comp_count_.load(std::memory_order_relaxed) > 0;
    }
    bool HasMorphCompatForCompFast(const void* comp) const {
        if (!comp || morph_compat_comp_count_.load(std::memory_order_relaxed) == 0) return false;
        const uintptr_t p = reinterpret_cast<uintptr_t>(comp);
        const size_t h0 = static_cast<size_t>(((p >> 4) ^ (p >> 17)) & 4095u);
        const size_t h1 = static_cast<size_t>((((p >> 7) * 2654435761ULL) >> 20) & 4095u);
        return (morph_compat_comps_bloom_[h0 >> 6].load(std::memory_order_relaxed) & (1ULL << (h0 & 63u))) != 0 &&
               (morph_compat_comps_bloom_[h1 >> 6].load(std::memory_order_relaxed) & (1ULL << (h1 & 63u))) != 0;
    }
    bool HasAnySavedNeedInitPpabpFast() const {
        return saved_need_init_count_.load(std::memory_order_relaxed) > 0;
    }
    bool HasSavedNeedInitForCompFast(const void* comp) const {
        if (!comp || saved_need_init_count_.load(std::memory_order_acquire) == 0) return false;
        const uintptr_t p = reinterpret_cast<uintptr_t>(comp);
        const size_t h0 = static_cast<size_t>(((p >> 4) ^ (p >> 17)) & 4095u);
        const size_t h1 = static_cast<size_t>((((p >> 7) * 2654435761ULL) >> 20) & 4095u);
        return (saved_need_init_bloom_[h0 >> 6].load(std::memory_order_relaxed) & (1ULL << (h0 & 63u))) != 0 &&
               (saved_need_init_bloom_[h1 >> 6].load(std::memory_order_relaxed) & (1ULL << (h1 & 63u))) != 0;
    }
    // Ultra-fast pre-lock gate for HookedOnRegister / HookedSetSkinnedAssetAndUpdate / HookedSetSkeletalMesh:
    // skips 98%+ of components (need_init==true, follower meshes, meshes without baked PPABP) WITHOUT taking
    // runtime_mutex and WITHOUT string-allocating ClassifyEntitySourceFromOuter!
    bool PreHookNeedsWorkFast(void* comp_obj, void* incoming_mesh_asset) const;
    // Native-lifecycle Pre-Hook: runs BEFORE USkeletalMeshComponent::OnRegister / SetSkinnedAssetAndUpdate /
    // SetSkeletalMesh so UE's own single InitAnim pass instantiates PostProcessAnimInstance cleanly (zero
    // SetAnimationMode main-AnimInstance reset, zero T-Pose flash), AND immediately restores original false
    // when a pooled SceneNPCActor recycles onto an unmatched mesh or unregisters (zero pool pollution!).
    bool PreHookSyncNeedInitPpabp(
        void* comp_obj,
        void* incoming_mesh_asset,
        const SpfStateStore& store,
        const ExprEvalContext& env_ctx);
    void PreHookRestoreNeedInitPpabp(void* comp_obj);
    uint64_t BoneQueryCount() const { return bone_query_count_.load(std::memory_order_relaxed); }
    uint64_t PlayerControllerScanCount() const { return pc_full_scans_.load(std::memory_order_relaxed); }

    // Record a live MID -> (owning USkinnedMeshComponent, slot_index, optional parent material path) link.
    void RecordMidOwner(void* mid, void* owner_comp, int slot_index, const std::string& source_mat_path = {});

    // Direct reflected invocation helper for host features.
    bool InvokeObjectFunctionNoArgs(void* target_obj, std::string_view func_name) {
        return InvokeReflectedFunction(target_obj, func_name, nullptr);
    }

    // Single-Source-of-Truth coordination: when native C++ detours own ShowMaterialSection / ShowAllMaterialSections,
    // ProcessEvent fallback skips them to eliminate any duplicate handling even if invoked via C ABI.
    using DirectShowMaterialSectionFn =
        uintptr_t(__fastcall*)(void* comp, uintptr_t mat_id, uintptr_t sec_idx, uintptr_t b_show, uintptr_t lod_idx);
    void SetDirectNativeShowSectionFn(DirectShowMaterialSectionFn fn) {
        direct_show_section_fn_.store(fn, std::memory_order_release);
    }
    void SetNativeShowDetoursActive(bool show_section_active, bool show_all_active) {
        native_show_section_detour_active_.store(show_section_active, std::memory_order_release);
        native_show_all_detour_active_.store(show_all_active, std::memory_order_release);
    }

    // Passive third-party Pak author preset observer (zero hardcoding, O(1) cached asset path):
    // Records unique slot visibility combinations produced by external ShowMaterialSection / ShowAllMaterialSections calls.
    struct ObservedAuthorPreset {
        std::string label;
        std::vector<int> hidden_slots;
    };
    void ObserveExternalShowMaterialSection(
        void* comp, int slot_index, bool visible, int lod_index, uint64_t now_ms = 0);
    void ObserveExternalShowAllMaterialSections(
        void* comp, int lod_index, uint64_t now_ms = 0);
    std::vector<ObservedAuthorPreset> QueryObservedAuthorPresets(std::string_view asset_path);
    void ClearObservedAuthorPresets(std::string_view asset_path);

    // O(1) negative-cached Frame-0 lazy mesh bind helper (shared by ProcessEvent and native C++ detours).
    bool TryLazyBindUnboundMesh(void* uobj, LiveBridgeContext& ctx);

    // ------------------------------------------------------------------------
    // IUeEngineBackend
    // ------------------------------------------------------------------------
    void RegisterTrackedComponent(UeComponentHandle comp) override;
    void UnregisterTrackedComponent(UeComponentHandle comp) override;
    bool IsComponentAlive(UeComponentHandle comp) const override;
    UeComponentHandle ResolveSiblingMeshComponent(
        UeComponentHandle parent_comp, MeshComponentTarget target) override;
    bool HasLiveAnimInstance(UeComponentHandle comp) const override;
    void SetMaterialSectionVisible(UeComponentHandle comp, int lod, int section_index, bool visible) override;
    bool QueryMaterialSectionVisible(UeComponentHandle comp, int lod, int section_index, bool& out_visible) override;
    bool IsComponentOnScreen(UeComponentHandle comp, EntitySource source, bool& out_on_screen) override;
    ComponentVisibilityStatus QueryComponentVisibility(UeComponentHandle comp, EntitySource source) override;
    bool IsComponentHiddenFast(UeComponentHandle comp) const override;
    void ResetSlowAssetRecord() {
        std::lock_guard<std::mutex> lk(cache_mu_);
        last_slow_asset_path_.clear();
        last_slow_asset_us_ = 0;
    }
    void ConsumeSlowAssetRecord(std::string& out_path, uint64_t& out_us) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        out_path = std::move(last_slow_asset_path_);
        out_us = last_slow_asset_us_;
        last_slow_asset_path_.clear();
        last_slow_asset_us_ = 0;
    }
    void EnsureMorphTargetCompatible(UeComponentHandle comp) override {
        EnsureMorphTargetCompatibleOnComponent(comp);
    }
    void SetMorphTargetWeight(UeComponentHandle comp, const std::string& morph_name, float weight) override;
    void SetMaterialScalarParam(UeComponentHandle comp, int slot_index, const std::string& param_name, float value) override;
    void SetMaterialVectorParam(
        UeComponentHandle comp, int slot_index, const std::string& param_name,
        float r, float g, float b, float a) override;
    void SetMaterialAsset(UeComponentHandle comp, int slot_index, const std::string& material_ue_path) override;
    void SetMaterialTextureParam(
        UeComponentHandle comp, int slot_index,
        const std::string& param_name, const std::string& texture_ue_path) override;
    bool InspectComponentMaterials(
        UeComponentHandle comp,
        std::vector<UeMaterialSlotInfo>& out_slots) override;
    bool InspectComponentMaterialHeaders(
        UeComponentHandle comp,
        std::vector<UeMaterialSlotInfo>& out_slots) override;
    bool SetMaterialSlotOpacity(
        UeComponentHandle comp,
        int slot_index,
        float opacity,
        bool use_translucent_swap,
        const std::string& translucent_parent_path,
        const std::string& opacity_scalar_name) override;
    bool RestoreMaterialSlot(UeComponentHandle comp, int slot_index) override;
    bool BeginMaterialSlotDissolve(
        UeComponentHandle comp,
        int slot_index,
        const std::string& dissolve_parent_path,
        const std::string& progress_param,
        float initial_value,
        bool has_edge_color,
        const std::string& edge_color_param,
        const std::array<float, 4>& edge_color,
        bool reverse_direction) override;
    bool SetMpcScalarParam(
        const std::string& mpc_ue_path,
        const std::string& param_name,
        float value) override;
    bool SetMpcVectorParam(
        const std::string& mpc_ue_path,
        const std::string& param_name,
        float r, float g, float b, float a) override;
    bool ApplyNativeCameraAntiFade(bool disable_fade) override;
    void InvalidateAntiFadeMpcCache() override;
    bool ConsumeAntiFadeMpcNeedsReapply() override;
    void RestoreAntiFadeMemoryOnly();
    bool ApplyNativeHideUid(bool hide_uid, bool force_rescan = false) override;
    bool InspectWidgetTreeForHideUid(void* root_widget);
    bool IsHideUidActiveFast() const { return hide_uid_active_.load(std::memory_order_acquire); }
    bool IsNonUidWidgetClassFast(const void* widget) const noexcept;
    bool HasPendingHideUidSweep() const noexcept { return uid_sweep_pending_.load(std::memory_order_acquire); }
    void RestoreHideUidMemoryOnly();

    void SetAnimInstanceScalarProperty(
        UeComponentHandle comp, const std::string& prop_name, double value) override;
    void SetAnimInstanceVectorProperty(
        UeComponentHandle comp, const std::string& prop_name, float x, float y, float z) override;
    void SetAnimInstancePropsBatch(
        UeComponentHandle comp,
        const std::vector<AnimScalarWrite>& scalars,
        const std::vector<AnimVectorWrite>& vectors) override;

    UeComponentHandle SpawnAndAttachMesh(
        UeComponentHandle parent_comp,
        const std::string& mesh_ue_path,
        const std::string& mount_bone,
        bool copy_pose,
        const std::array<float, 9>& offset,
        const std::string& loop_anim_path,
        const std::string& ppabp_path) override;
    UeComponentHandle SpawnAndAttachStaticMesh(
        UeComponentHandle parent_comp,
        const std::string& static_mesh_ue_path,
        const std::string& mount_bone,
        const std::array<float, 9>& offset) override;
    void SetAttachmentVisible(UeComponentHandle child_comp, bool visible) override;
    void SetAttachmentPlayRate(UeComponentHandle child_comp, float rate) override;
    void DestroyAttachment(UeComponentHandle child_comp) override;

    UeComponentHandle SpawnAndAttachNiagara(
        UeComponentHandle parent_comp,
        const std::string& niagara_ue_path,
        const std::string& mount_bone,
        const std::array<float, 9>& offset) override;
    UeComponentHandle SpawnAndAttachNiagaraEx(
        UeComponentHandle parent_comp,
        const std::string& mod_id,
        const AttachmentDecl& decl) override;
    void SetNiagaraVisible(UeComponentHandle niagara_comp, bool visible) override;
    void SetNiagaraScalarParam(
        UeComponentHandle niagara_comp, const std::string& param_name, float value) override;
    void SetNiagaraVectorParam(
        UeComponentHandle niagara_comp, const std::string& param_name, float x, float y, float z) override;
    void SetNiagaraColorParam(
        UeComponentHandle niagara_comp, const std::string& param_name,
        float r, float g, float b, float a) override;
    void SetNiagaraMaterialParam(
        UeComponentHandle niagara_comp, const std::string& param_name, const std::string& material_ue_path) override;
    void SetNiagaraMidScalarParam(
        UeComponentHandle niagara_comp, const std::string& param_name, float value) override;
    void SetNiagaraMidColorParam(
        UeComponentHandle niagara_comp, const std::string& param_name,
        float r, float g, float b, float a) override;
    void ClearNiagaraTemplateCache(bool allow_ue_calls = true) override;
    void DestroyNiagara(UeComponentHandle niagara_comp) override;
    bool TraceNiagaraGround(
        UeComponentHandle parent_comp,
        UeComponentHandle niagara_comp,
        const std::array<float, 3>& local_offset,
        float max_dist,
        NiagaraGroundTraceResult& out_result) override;

    void PlayAnimationAsset(
        UeComponentHandle comp,
        const std::string& ue_asset_path,
        AnimPlayMode mode,
        bool loop,
        float rate) override;
    void StopAnimationAsset(UeComponentHandle comp, const std::string& ue_asset_path) override;
    void PlayCharacterAnimationAsset(
        UeComponentHandle comp,
        const std::string& ue_asset_path,
        AnimPlayMode mode,
        const std::string& slot_name,
        bool loop,
        float rate,
        float blend_in,
        float blend_out,
        PhysicsPhase phase = PhysicsPhase::Auto,
        const std::string& section_name = {}) override;
    void StopCharacterAnimationAsset(
        UeComponentHandle comp,
        const std::string& ue_asset_path,
        float blend_out) override;

    UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle comp, const std::string& ppabp_class_path) override;
    void DestroySecondaryAnimInstance(UeComponentHandle comp, UeAnimInstanceHandle inst) override;
    UeAnimInstanceHandle LinkPostProcessAnimGraphByTag(
        UeComponentHandle comp,
        const std::string& tag_name,
        const std::string& anim_bp_class_path) override;
    void UnlinkPostProcessAnimGraphByTag(UeComponentHandle comp, const std::string& tag_name) override;
    void ResetSecondaryDynamics(UeAnimInstanceHandle inst) override;
    void ResetAuthorDynamics(UeComponentHandle comp, UeAnimInstanceHandle) override {
        if (void* instance = GetPostProcessAnimInstancePtr(comp))
            ResetSecondaryDynamics(reinterpret_cast<UeAnimInstanceHandle>(instance));
    }
    void SetDisablePostProcessBlueprint(UeComponentHandle comp, bool disable) override;
    void RestoreDisablePostProcessBlueprint(UeComponentHandle comp) override;
    bool EnsurePostProcessAnimInitializedIfNotDisabled(UeComponentHandle comp) override;
    bool ReinitPostProcessAnimInstance(UeComponentHandle comp) override;
    void* GetPostProcessAnimInstancePtr(UeComponentHandle comp) const override;
    bool IsAuthorPpabpActiveOnComponent(UeComponentHandle comp, UeAnimInstanceHandle expected_cls) const override;

    std::vector<std::string> GetComponentBonePaths(UeComponentHandle comp) const override;
    bool ProjectBoneToScreen(
        UeComponentHandle comp,
        const std::string& bone_name,
        const Vec3f& local_offset,
        BoneScreenProjection& out_proj) override;
    bool ProjectBoneToScreenInSpace(
        UeComponentHandle comp,
        const std::string& bone_name,
        const Vec3f& local_offset,
        std::string_view drag_space,
        BoneScreenProjection& out_proj) override;
    bool ProjectBoneToScreenEx(
        UeComponentHandle comp,
        const std::string& bone_name,
        const Vec3f& local_offset,
        std::string_view drag_space,
        BoneProjectionMode mode,
        BoneScreenProjection& out_proj) override;
    bool DeprojectScreenToWorldRay(
        float screen_x,
        float screen_y,
        Vec3f& out_origin,
        Vec3f& out_dir) override;
    UeNativePhysicsNodeHandle FindExistingNativePhysicsNode(UeComponentHandle comp, const std::string& bone_name) override;
    std::vector<UeNativePhysicsNodeHandle> FindExistingNativePhysicsNodes(
        UeComponentHandle comp,
        const std::string& bone_name,
        const std::string& parent_bone_name = {},
        bool unlock_excluded_on_cdo = false,
        bool* out_unlocked_cdo = nullptr) override;
    std::vector<UeNativePhysicsNodeHandle> FindExistingNativePhysicsNodesByTag(
        UeComponentHandle comp,
        const std::vector<std::string>& tag_patterns) override;
    bool HasLivePostProcessAnimInstance(UeComponentHandle comp) const override;
    bool HasAnyNativePhysicsNodes(UeComponentHandle comp) const override;
    void RestoreUnlockedExcludedPhysicsBones() override;
    // Safe pure-memory CDO FName & Morph-compatibility restore (zero ProcessEvent calls — safe during DLL_PROCESS_DETACH!)
    void RestoreUnlockedExcludedPhysicsBonesMemoryOnly();
    void UnpinAllRootMaterialsMemoryOnly();
    bool IsMorphCompatTripped() const { return morph_compat_tripped_.load(std::memory_order_acquire); }
    bool IsPhysicsBridgeTripped() const { return physics_tripped_.load(std::memory_order_acquire); }
    void RestoreMorphTargetCompatMemoryOnly();
    void RestoreSavedNeedInitPpabpMemoryOnly();
    void OverrideNativePhysicsSettings(
        UeComponentHandle comp,
        UeNativePhysicsNodeHandle existing_node,
        const UeNativePhysicsSettings& settings) override;
    void RestoreNativePhysicsNode(UeComponentHandle comp, UeNativePhysicsNodeHandle existing_node) override;
    void ResetNativePhysicsNode(UeNativePhysicsNodeHandle node) override;

    // ------------------------------------------------------------------------
    // IUeUmgBackend
    // ------------------------------------------------------------------------
    UeWidgetHandle CreateUserWidget(const std::string& ue_class_path) override;
    bool IsWidgetAlive(UeWidgetHandle widget) const override;
    void DestroyUserWidget(UeWidgetHandle widget) override;
    void MountViewportWidget(UeWidgetHandle widget, int z_order, UiInputMode input_mode) override;
    void UnmountViewportWidget(UeWidgetHandle widget) override;
    void SetWidgetVisible(UeWidgetHandle widget, bool visible) override;
    bool SetCursorAndInputMode(UiInputMode effective_mode) override;

    void CallShellSetVisible(UeWidgetHandle shell, bool visible) override;
    void CallShellRefreshMods(
        UeWidgetHandle shell,
        const std::vector<ShellModTabInfo>& tabs,
        const std::string& selected_mod_id) override;
    void CallShellMountTabContent(
        UeWidgetHandle shell,
        const std::string& mod_id,
        UeWidgetHandle custom_tab_widget) override;
    void CallShellSyncStandardModView(
        UeWidgetHandle shell,
        const ShellStandardModSnapshot& snapshot) override;

    void CallWidgetOnInit(UeWidgetHandle widget, const std::string& mod_id) override;
    void CallWidgetOnParamChanged(UeWidgetHandle widget, const std::string& var_name, double value) override;
    void CallWidgetOnStateSync(
        UeWidgetHandle widget,
        const std::vector<std::string>& var_names,
        const std::vector<double>& values) override;
    void CallWidgetOnEntityCounts(UeWidgetHandle widget, const EntityCountSummary& counts) override;
    void CallWidgetOnThemeChanged(UeWidgetHandle widget, bool light_mode, float ui_scale) override;

    bool BindChildControl(UeWidgetHandle widget, const std::string& child_widget_name) override;
    void SyncChildControl(
        UeWidgetHandle widget,
        const std::string& child_widget_name,
        double numeric_value,
        const std::string& text_label) override;

    // Telemetry counters (verified in unit tests & logged to spf.log; atomic for lock-free UI/perf reads)
    uint64_t ProcessEventCallsIssued() const { return pe_calls_issued_.load(std::memory_order_relaxed); }
    uint64_t ProcessEventHookCalls() const { return pe_hook_calls_.load(std::memory_order_relaxed); }
    uint64_t ProcessEventHits() const { return pe_handled_hits_.load(std::memory_order_relaxed); }
    uint64_t BflApiCallsIntercepted() const { return bfl_calls_intercepted_.load(std::memory_order_relaxed); }
    uint64_t FastPathSkips() const { return fast_path_skips_.load(std::memory_order_relaxed); }
    uint64_t ColdClassifications() const { return cold_classifications_.load(std::memory_order_relaxed); }
    uint64_t StaleGcEvictions() const { return stale_gc_evictions_.load(std::memory_order_relaxed); }
    UiInputMode CurrentAppliedInputMode() const { return applied_input_mode_; }

private:
    enum class PeFastTag : uint8_t {
        Unknown = 0,
        Ignored = 1,
        BflSpfApi = 2,
        ShowMaterialSection = 3,
        ShowAllMaterialSections = 4,
        ChildOnClicked = 5,
        ChildOnValueChanged = 6,
        ChildOnCheckStateChanged = 7,
        SetMaterial = 8,
        SetMaterialByName = 9,
        CreateDynamicMaterialInstance = 10,
        SetDisablePostProcessBlueprint = 11,
        SetOverridePostProcessAnimBP = 12,
        SetAnimInstanceClass = 13,
    };

    // Single packed 64-bit atomic slot: [bits 39..8 = uint32_t(name_index)] | [bits 7..0 = PeFastTag].
    // Zero torn reads/writes even if UE ParallelEvaluateAnimation / AsyncLoadingThread enters concurrently!
    static constexpr uint64_t PackFastFnSlot(int32_t name_index, PeFastTag tag) noexcept {
        return (static_cast<uint64_t>(static_cast<uint32_t>(name_index)) << 8) | static_cast<uint64_t>(tag);
    }

    struct BoundChildEntry {
        UeWidgetHandle parent_widget = 0;
        std::string child_name;
        UeWeakObjectHandle child_weak;
    };

    struct MidOwnerEntry {
        UeWeakObjectHandle comp_weak;
        UeWeakObjectHandle mid_weak;
        int slot_index = 0;
        std::string source_mat_path;
    };

    struct MidCacheEntry {
        UeWeakObjectHandle comp_weak;
        UeWeakObjectHandle mid_weak;
    };

    struct MorphCompatReadyEntry {
        UeWeakObjectHandle comp_weak;
        UeWeakObjectHandle key_weak;
    };

    struct NiagaraCompUsageEntry {
        UeWeakObjectHandle comp_weak;
        UeWeakObjectHandle sys_weak;
        UeWeakObjectHandle mid_weak;
    };

    struct CachedPhysNodeStructLayout {
        UeWeakObjectHandle struct_weak;
        uint32_t ps_off = UINT32_MAX;
        uint32_t off_damping = UINT32_MAX;
        uint32_t off_world_damping_loc = UINT32_MAX;
        uint32_t off_world_damping_rot = UINT32_MAX;
        uint32_t off_stiffness = UINT32_MAX;
        uint32_t off_radius = UINT32_MAX;
        uint32_t off_limit_angle = UINT32_MAX;
        bool limit_angle_in_settings = true;
        uint32_t off_alpha = UINT32_MAX;
        uint32_t off_alpha_input_type = UINT32_MAX;
        uint32_t off_alpha_scale = UINT32_MAX;
        uint32_t off_alpha_bias = UINT32_MAX;
        uint32_t off_update_in_game = UINT32_MAX;
        uint8_t update_in_game_boff = 0;
        uint8_t update_in_game_bmask = 0;
        uint8_t update_in_game_fmask = 0;
        uint32_t off_gravity = UINT32_MAX;
        bool gravity_is_double = false;
        uint32_t off_dummy_bone_length = UINT32_MAX;
        uint32_t off_wind_scale = UINT32_MAX;
        uint32_t off_enable_wind = UINT32_MAX;
        uint8_t enable_wind_boff = 0;
        uint8_t enable_wind_bmask = 0;
        uint8_t enable_wind_fmask = 0;
        uint32_t off_teleport_distance = UINT32_MAX;
    };

    struct CachedUFunction {
        UeWeakObjectHandle ufunc_weak;
        void* ufunc = nullptr;
        uint16_t parms_size = 0;
        std::vector<ReflectedParamInfo> params;
    };

    struct CachedClassFuncs {
        UeWeakObjectHandle cls_weak;
        std::vector<std::pair<std::string, std::shared_ptr<const CachedUFunction>>> entries;
    };

    struct CachedUFuncParams {
        UeWeakObjectHandle ufunc_weak;
        std::shared_ptr<const std::vector<ReflectedParamInfo>> params;
    };

    enum class AnimPropKind : uint8_t {
        NotFound = 0,
        Float,
        Double,
        Bool,
        Int,
        StructVec3D,
        StructVec3F,
    };

    struct CachedAnimProp {
        uint32_t offset = 0;
        int32_t elem_size = 0;
        AnimPropKind kind = AnimPropKind::NotFound;
        uint8_t bool_byte_offset = 0;
        uint8_t bool_byte_mask = 0;
        uint8_t bool_field_mask = 0;
    };

    struct CachedClassAnimProps {
        UeWeakObjectHandle cls_weak;
        std::unordered_map<uint64_t, CachedAnimProp> by_hash; // 1-pass full FNV-1a lower hash index
    };

    struct CachedCompAnimInstances {
        UeWeakObjectHandle comp_weak;
        UeWeakObjectHandle main_weak;
        UeWeakObjectHandle pp_weak;
        bool has_main = false;
        bool has_pp = false;
        bool diag_logged = false;
        bool matched_logged = false;
    };

    struct AnimInstPair {
        void* ptrs[2]{nullptr, nullptr};
        int count = 0;
        bool diag_logged = false;
        bool matched_logged = false;
    };

    PeFastTag ClassifyFunctionFast(const void* uobj, const void* ufunc);
    void ResetFastCaches();
    int32_t GetComponentNumLods(void* comp);
    std::shared_ptr<const CachedUFunction> LookupCachedFunction(const void* uclass, std::string_view func_name);
    std::shared_ptr<const std::vector<ReflectedParamInfo>> LookupCachedFuncParams(const void* ufunc);
    std::shared_ptr<const CachedClassAnimProps> GetOrBuildAnimClassProps(const void* uclass);
    CachedAnimProp LookupCachedAnimProp(const void* uclass, std::string_view prop_name);
    void InvalidateComponentAnimCache(UeComponentHandle comp);
    void* FindKismetSystemLibraryCdo();
    void* FindKismetMaterialLibraryCdo();
    void* FindWidgetBlueprintLibraryCdo();
    void* FindGameplayStaticsCdo();
    void RememberMpcParameterFNames(void* mpc_obj);
    bool ExecuteConsoleCommand(const std::string& cmd);
    void EnsureAntiFadeProfileCompiled();
    void DiscoverSpGameSystemsFast(std::vector<void*>& out_systems);
    bool ApplyPrimitiveDitherByCameraOption(bool disable_fade, uint32_t& io_patched_count);
    void EnsureHideUidProfileCompiled();
    bool MatchHideUidClassGroup(const void* uclass, int32_t& out_group_idx, bool& out_is_user_widget);
    bool ReadWidgetVisibilityFast(void* widget, uint8_t& out_vis);
    bool WriteWidgetVisibilityViaUe(void* widget, uint8_t vis);
    void* ResolveChildWidgetPtrSafe(void* parent_widget, const std::string& child_name) const;
    bool SuppressSingleUidTarget(void* target_widget, uint8_t target_vis, const char* log_label, size_t group_idx);
    bool SuppressMatchingRootWidget(void* root_widget, size_t group_idx);
    void* CreateClonedMidFromParent(
        UeComponentHandle comp,
        int slot_index,
        void* orig_mat,
        void* target_parent_mat,
        const std::unordered_set<std::string>& skip_scalars,
        const std::vector<UeMaterialScalarParam>& orig_scalars,
        const std::vector<UeMaterialVectorParam>& orig_vectors,
        const std::vector<std::pair<std::string, void*>>& orig_tex_ptrs);
    void TrackCompSavedSlotKeyLocked(UeComponentHandle comp, uint64_t key);
    void TrackCompMidKeyLocked(UeComponentHandle comp, uint64_t key);
    void TrackCompMidPtrLocked(UeComponentHandle comp, void* mid_ptr);
    void TrackCompMontageKeyLocked(UeComponentHandle comp, const std::string& mkey);
    void* ResolveLiveWorldFast() const;
    void* ResolveLiveGameInstanceFast(void* world) const;
    void* ResolvePlayerControllerFromWorldFast(void* world) const;
    UeWidgetHandle CreateWidgetForPlayer(void* uclass, void* world, void* owning_pc);
    bool ReadWritePlayerShowMouseCursor(void* pc, bool write, bool new_val, bool& out_cur);
    void* LoadAssetViaKismet(std::string_view ue_path, bool require_class, bool* out_load_invoked = nullptr);
    void* ResolveChildWidgetPtr(UeWidgetHandle parent_widget, const std::string& child_name) const;
    void* GetOrCreateMid(UeComponentHandle comp, int slot_index);
    std::string ResolveMidParentMaterialPath(void* mid);
    int ResolveMaterialSlotIndexByName(void* comp, UeFName slot_name);
    void CacheObservedAssetPtr(const std::string& ue_path, void* obj);
    bool InvokeReflectedFunction(
        void* target_obj,
        std::string_view func_name,
        const std::function<void(void* params_buf, const std::vector<ReflectedParamInfo>& params)>& fill_fn,
        const std::function<void(const void* params_buf, const std::vector<ReflectedParamInfo>& params)>& read_fn = nullptr);

    Ue54ReflectionReader refl_;
    std::atomic<bool> native_show_section_detour_active_{false};
    std::atomic<bool> native_show_all_detour_active_{false};
    std::atomic<uint64_t> pe_calls_issued_{0};
    std::atomic<uint64_t> pe_hook_calls_{0};
    std::atomic<uint64_t> pe_handled_hits_{0};
    std::atomic<uint64_t> bfl_calls_intercepted_{0};
    std::atomic<uint64_t> fast_path_skips_{0};
    std::atomic<uint64_t> cold_classifications_{0};
    std::atomic<uint64_t> stale_gc_evictions_{0};
    std::atomic<uint32_t> morph_compat_faults_{0};
    std::atomic<bool> morph_compat_tripped_{false};
    std::atomic<uint32_t> physics_faults_{0};
    std::atomic<bool> physics_tripped_{false};
    UiInputMode applied_input_mode_ = UiInputMode::None;

    // O(1) direct-mapped ProcessEvent function-name classifier (single-word atomic, zero alloc, zero lock)
    static constexpr size_t kFastCacheSize = 2048;
    std::array<std::atomic<uint64_t>, kFastCacheSize> pe_fast_cache_{};
    std::array<std::atomic<uint64_t>, 64> tracked_comps_bloom_{}; // Lock-free 4096-bit mirror of component_weaks_
    void RebuildTrackedCompsBloomLocked();
    std::array<std::atomic<uint64_t>, 64> saved_slot_comps_bloom_{}; // Lock-free 4096-bit mirror of saved_slot_materials_ owners
    void AddSavedSlotCompBloomLocked(const void* comp_ptr);
    void RebuildSavedSlotCompsBloomLocked();
    std::array<std::atomic<uint64_t>, 64> morph_compat_comps_bloom_{}; // Lock-free 4096-bit mirror of morph_compat_ready_comps_
    void AddMorphCompatBloomLocked(UeComponentHandle comp);
    void RebuildMorphCompatBloomLocked();
    void AddSavedNeedInitBloomLocked(UeComponentHandle comp);
    void RebuildSavedNeedInitBloomLocked();
    std::atomic<uint32_t> saved_slot_mat_count_{0};
    std::atomic<uint32_t> bound_child_count_{0};
    mutable std::atomic<uint64_t> bone_query_count_{0};

    struct CachedAnimPhysicsNodeDesc {
        uint32_t node_off = 0;
        const void* inner_struct = nullptr;
        bool is_kawaii = false;
        uint32_t rb_off = UINT32_MAX;
        uint32_t rb_bn_off = 0;
        bool rb_has_bn = false;
        uint32_t arb_off = UINT32_MAX;
        int32_t arb_esz = 0;
        uint32_t arb_rb_off = 0;
        uint32_t arb_rb_bn_off = 0;
        bool arb_rb_has_bn = false;
        uint32_t excl_off = UINT32_MAX;
        int32_t excl_esz = 0;
        uint32_t excl_bn_off = 0;
        uint32_t tag_off = UINT32_MAX;
        uint32_t tag_name_off = 0;
        bool tag_has_name = false;
    };
    struct CachedAnimClassPhysics {
        UeWeakObjectHandle cls_weak;
        std::vector<CachedAnimPhysicsNodeDesc> nodes;
        std::vector<uint32_t> linked_graph_target_offsets; // FAnimNode_LinkedAnimGraph::TargetInstance offsets
    };
    struct CachedAnimClassCdo {
        UeWeakObjectHandle cls_weak;
        UeWeakObjectHandle cdo_weak;
        bool resolved = false;
    };
    std::vector<CachedAnimPhysicsNodeDesc> GetOrBuildAnimClassPhysicsNodes(
        const void* anim_cls,
        std::vector<uint32_t>* out_linked_target_offsets = nullptr) const;
    std::vector<void*> CollectPostProcessAndLinkedAnimInstances(UeComponentHandle comp) const;
    void* ResolveClassDefaultObjectFast(const void* uclass) const;
    UeNativePhysicsNodeHandle RegisterNativePhysicsBackup(
        UeComponentHandle owner_comp, void* anim_inst, uint8_t* node_ptr, const void* inner_struct);
    void RestoreCdoExcludedBonesOnlyLocked();
    bool TryReadRefSkeletonBonePaths(void* mesh_asset, std::vector<std::string>& out) const;

    struct SavedNativePhysicsBackup {
        UeComponentHandle owner_comp = 0;
        UeWeakObjectHandle anim_inst_weak;
        void* node_ptr = nullptr;
        void* settings_ptr = nullptr;
        uint32_t off_damping = UINT32_MAX;
        uint32_t off_world_damping_loc = UINT32_MAX;
        uint32_t off_world_damping_rot = UINT32_MAX;
        uint32_t off_stiffness = UINT32_MAX;
        uint32_t off_radius = UINT32_MAX;
        uint32_t off_limit_angle = UINT32_MAX;
        bool limit_angle_in_settings = true;
        uint32_t off_alpha = UINT32_MAX;
        uint32_t off_alpha_input_type = UINT32_MAX;
        uint32_t off_alpha_scale = UINT32_MAX;
        uint32_t off_alpha_bias = UINT32_MAX;
        uint32_t off_update_in_game = UINT32_MAX;
        uint8_t update_in_game_boff = 0;
        uint8_t update_in_game_bmask = 1u;
        uint8_t update_in_game_fmask = 0xFFu;
        uint32_t off_gravity = UINT32_MAX;
        bool gravity_is_double = true;
        uint32_t off_dummy_bone_length = UINT32_MAX;
        uint32_t off_wind_scale = UINT32_MAX;
        uint32_t off_enable_wind = UINT32_MAX;
        uint8_t enable_wind_boff = 0;
        uint8_t enable_wind_bmask = 1u;
        uint8_t enable_wind_fmask = 0xFFu;
        uint32_t off_teleport_distance = UINT32_MAX;
        float orig_damping = 0.0f;
        float orig_world_damping_loc = 0.0f;
        float orig_world_damping_rot = 0.0f;
        float orig_stiffness = 0.0f;
        float orig_radius = 0.0f;
        float orig_limit_angle = 0.0f;
        float orig_alpha = 1.0f;
        uint8_t orig_alpha_input_type = 0;
        float orig_alpha_scale = 1.0f;
        float orig_alpha_bias = 0.0f;
        bool orig_update_in_game = true;
        double orig_gravity_z = 0.0;
        float orig_dummy_bone_length = 0.0f;
        float orig_wind_scale = 1.0f;
        bool orig_enable_wind = false;
        float orig_teleport_distance = 300.0f;
        bool has_backup = false;
    };

    struct UnlockedExcludedBoneBackup {
        UeWeakObjectHandle cdo_weak;
        uint32_t node_off = 0;
        uint32_t excl_arr_off = 0;
        int32_t elem_index = -1;
        int32_t excl_elem_size = 0;
        uint32_t excl_bn_off = 0;
        UeFName orig_fname{};
    };

    struct SavedSlotMaterialRecord {
        UeWeakObjectHandle comp_weak;
        UeWeakObjectHandle orig_mat_weak;
        UeWeakObjectHandle translucent_mid_weak;
        std::string orig_mat_name;
        std::string orig_mat_path;
        std::string orig_parent_path;
        bool orig_mat_pinned = false;
        bool orig_blend_known = false;
        bool orig_is_translucent = false;
        bool translucent_parent_missing = false;
        uint64_t translucent_parent_failed_ms = 0;
        std::string translucent_parent_failed_path;
        bool translucent_swapped = false;
        bool has_applied_opacity = false;
        float last_opacity = 1.0f;
        std::string cached_translucent_op_param;
        std::string cached_in_place_op_param;
        std::vector<std::pair<std::string, float>> active_scalars;
        std::vector<std::pair<std::string, std::array<float, 4>>> active_vectors;
        std::vector<std::pair<std::string, std::string>> active_textures;
    };

    struct SavedOverridePpabp {
        UeWeakObjectHandle comp_weak;
        UeWeakObjectHandle orig_override_cls_weak;
    };

    struct SavedDisablePpabp {
        UeWeakObjectHandle comp_weak;
        bool orig_disabled = false;
    };

    struct SavedNeedInitPpabp {
        UeWeakObjectHandle comp_weak;
        bool orig_need_init = true;
    };

    void* GetMaterialSlotObject(void* comp_obj, int slot_index);
    void CollectMaterialInstanceParamsChain(
        void* mat_obj,
        std::string& out_parent_path,
        std::string& out_blend_mode,
        std::vector<UeMaterialScalarParam>* out_scalars,
        std::vector<UeMaterialVectorParam>* out_vectors,
        std::vector<UeMaterialTextureParam>* out_textures,
        std::vector<std::pair<std::string, void*>>* out_texture_ptrs = nullptr);
    void EnsureOriginalSlotMaterialSaved(UeComponentHandle comp, int slot_index, void* cur_mat);
    void EnsureMorphTargetCompatibleOnComponent(UeComponentHandle comp, bool force_recheck_mats = false);
    void EnsureMorphTargetCompatibleOnSingleMat(UeComponentHandle comp, void* mat_obj);

    void* GetMainAnimInstance(UeComponentHandle comp);
    void* GetPostProcessAnimInstance(UeComponentHandle comp);
    AnimInstPair CollectComponentAnimInstancesFast(UeComponentHandle comp);
    void PlayChildSingleNodeAnimation(void* child_comp, const std::string& ue_asset_path, bool loop, float rate);
    void* ResolveObjectByPath(std::string_view ue_path, bool require_class = false);
    void* FindPrimaryPlayerController();
    void ApplyRelativeTransformOffset(void* scene_comp, const std::array<float, 9>& offset);
    void TryAutoDiscoverNiagaraCoreSymbols();
    struct ResolvedNiagaraTemplate {
        void* system = nullptr;
        void* mid = nullptr;
        std::string fallback_mat_param;
    };
    ResolvedNiagaraTemplate ResolveOrBuildNiagaraTemplate(
        void* owner_actor, const std::string& mod_id, const AttachmentDecl& decl);
    void* CreateAndConfigureNiagaraMid(
        void* owner_actor, void* fallback_parent_mat, const AttachmentDecl& decl);
    void SetNiagaraVariableMaterialPtr(void* niagara_comp_obj, const std::string& param_name, void* mat_obj);
    void UnpinNiagaraTemplateCacheLocked();

    struct CachedBoolBit {
        uint8_t byte_off = 0;
        uint8_t byte_mask = 1u;
        uint8_t field_mask = 0xFFu;
    };
    struct MiParamArrayLayout {
        bool valid = false;
        uint32_t arr_off = 0;
        int32_t elem_size = 0;
        uint32_t pi_off = UINT32_MAX;
        uint32_t pi_name_off = 0;
        bool pi_has_name = false;
        uint32_t val_off = 0;
    };
    struct CachedMiClassLayout {
        UeWeakObjectHandle cls_weak;
        uint32_t bpo_off = UINT32_MAX;
        uint32_t bpo_size = 0;
        const void* bpo_ov_field = nullptr;
        uint32_t bpo_ov_off = 0;
        uint32_t bpo_bm_off = UINT32_MAX;
        uint32_t bpo_usage_flags_off = UINT32_MAX;
        uint32_t bpo_ov_usage_off = UINT32_MAX;
        int32_t bpo_ov_usage_esz = 0;
        bool bpo_ov_usage_is_bool = false;
        CachedBoolBit bpo_ov_usage_bool{};
        uint32_t ov_ssp_off = UINT32_MAX;
        uint32_t scalar_arr_off = UINT32_MAX;
        uint32_t static_params_off = UINT32_MAX;
        uint32_t class_props_size = 0;
        uint32_t used_with_morph_off = UINT32_MAX;
        CachedBoolBit used_with_morph_bool{};
        uint32_t used_with_skel_off = UINT32_MAX;
        CachedBoolBit used_with_skel_bool{};
        uint32_t used_with_static_off = UINT32_MAX;
        CachedBoolBit used_with_static_bool{};
        uint32_t usage_warn_off = UINT32_MAX;
        uint32_t direct_bm_off = UINT32_MAX;
        uint32_t parent_off = UINT32_MAX;
        MiParamArrayLayout scalars;
        MiParamArrayLayout vectors;
        MiParamArrayLayout textures;
    };
    struct CachedSkelMeshLayout {
        UeWeakObjectHandle cls_weak;
        uint32_t lod_arr_off = UINT32_MAX;
        int32_t lod_elem_size = 0;
        uint32_t lod_scu_off = UINT32_MAX;
        uint32_t mats_arr_off = UINT32_MAX;
        int32_t mats_elem_size = 0;
        uint32_t mats_iface_off = UINT32_MAX;
        uint32_t mats_sname_off = UINT32_MAX;
        uint32_t morph_arr_off = UINT32_MAX;
        int32_t morph_elem_size = 0;
        uint32_t ppabp_prop_off = UINT32_MAX;
    };
    struct CachedCompScuLayout {
        UeWeakObjectHandle cls_weak;
        uint32_t scu_arr_off = UINT32_MAX;
        uint32_t override_mats_arr_off = UINT32_MAX;
        uint32_t disable_morph_off = UINT32_MAX;
        CachedBoolBit disable_morph_bool{};
    };
    struct CachedCompAnimLayout {
        UeWeakObjectHandle cls_weak;
        uint32_t pp_inst_off = UINT32_MAX;
        uint32_t main_inst_off = UINT32_MAX;
        uint32_t anim_mode_off = UINT32_MAX;
        uint32_t leader_pose_off = UINT32_MAX;
        uint32_t anim_class_off = UINT32_MAX;
        uint32_t linked_instances_off = UINT32_MAX;
        uint32_t disable_pp_off = UINT32_MAX;
        CachedBoolBit disable_pp_bool{};
        uint32_t need_init_pp_off = UINT32_MAX;
        CachedBoolBit need_init_pp_bool{};
    };
    struct CachedMeshMorphFNames {
        UeWeakObjectHandle mesh_weak;
        bool reflected_ok = false;
        int32_t total_morphs = 0;
        std::unordered_map<uint64_t, UeFName> by_hash;
        std::vector<std::string> sample_names;
    };
    struct CachedMeshBoneFNames {
        UeWeakObjectHandle mesh_weak;
        std::unordered_map<std::string, UeFName> by_low_name;
    };
    struct CompCacheIndex {
        std::vector<uint64_t> saved_slot_keys;
        std::vector<uint64_t> mid_keys;
        std::vector<void*> mid_ptrs;
        std::vector<std::string> montage_keys;
        std::vector<UeNativePhysicsNodeHandle> phys_handles;
    };
    bool GetOrBuildMiClassLayout(const void* mat_obj, CachedMiClassLayout& out_layout);
    bool PinMaterialRootLocked(void* mat_obj);
    void UnpinMaterialRootLocked(const UeWeakObjectHandle& mat_weak, bool was_pinned);
    void RemoveMidPtrTrackingLocked(UeComponentHandle comp, void* mid_ptr);
    bool HasLiveMorphCompatLocked(UeComponentHandle comp, const void* comp_obj) const;
    void EvictLruNiagaraTemplatesIfNeededLocked(size_t max_entries, const std::string& exempt_key = {});
    CachedSkelMeshLayout GetOrBuildSkelMeshLayout(const void* mesh_asset) const;
    CachedCompScuLayout GetOrBuildCompMorphLayout(const void* comp_obj);
    CachedCompAnimLayout GetOrBuildCompAnimLayout(const void* comp_obj) const;
    UeFName ResolveMorphTargetFName(
        void* mesh_asset,
        const std::string& morph_name,
        int32_t* out_mesh_morphs = nullptr,
        bool* out_found_on_mesh = nullptr,
        bool* out_reflected_ok = nullptr);
    UeFName ResolveBoneFName(void* comp_obj, const std::string& bone_name);
    bool IsObjectClassOrDerivedFrom(const void* obj, const void* expected_cls) const;
    std::vector<std::string> GetAssetBonePathsPureMemory(void* mesh_asset) const;
    bool TryLateUnlockAndInitPpabp(
        UeComponentHandle comp,
        const char* caller_tag,
        bool require_need_init_flag_flip,
        bool* out_reinit_invoked = nullptr,
        int* out_need_init_before = nullptr,
        int* out_need_init_after = nullptr);

    mutable std::mutex cache_mu_;
    std::atomic<bool> is_ready_{false};
    std::unordered_map<UeComponentHandle, UeWeakObjectHandle> component_weaks_; // GUObjectArray weak registry (0-deref UAF protection!)
    std::unordered_map<UeWidgetHandle, UeWeakObjectHandle> widget_weaks_;       // GC-safe UUserWidget weak registry
    std::unordered_map<uint64_t, MidCacheEntry> mid_cache_; // key = (comp << 16) ^ slot (validates BOTH comp & mid!)
    std::unordered_map<void*, MidOwnerEntry> mid_owner_map_;     // mid_ptr -> (comp_weak, mid_weak, slot_index)
    mutable std::unordered_map<std::string, UeWeakObjectHandle> asset_ptr_cache_; // "o:/c:" + low ue_path -> UObject weak
    std::unordered_map<std::string, uint64_t> failed_asset_cache_; // TTL negative cache (5s retry + F10 clear)
    std::unordered_map<UeComponentHandle, CompCacheIndex> comp_cache_index_; // O(1) reverse-index for EvictComponentCaches
    std::unordered_map<const void*, CachedMiClassLayout> mi_layout_cache_;   // O(1) per-UClass MI reflection cache
    mutable std::unordered_map<const void*, CachedSkelMeshLayout> skel_mesh_layout_cache_; // O(1) per-UClass USkeletalMesh LODInfo/Materials cache
    std::unordered_map<const void*, CachedCompScuLayout> comp_scu_layout_cache_;   // O(1) per-UClass USkinnedMeshComponent SkinCacheUsage cache
    mutable std::unordered_map<const void*, CachedCompAnimLayout> comp_anim_layout_cache_; // O(1) per-UClass USkeletalMeshComponent AnimInstance/Mode cache
    std::unordered_map<const void*, CachedClassFuncs> func_cache_;
    std::unordered_map<const void*, CachedUFuncParams> ufunc_params_cache_;
    std::unordered_map<const void*, std::shared_ptr<const CachedClassAnimProps>> anim_prop_cache_;
    std::unordered_map<UeComponentHandle, CachedCompAnimInstances> comp_anim_cache_;
    std::unordered_map<void*, BoundChildEntry> child_ptr_to_binding_;
    std::unordered_map<UeWidgetHandle, std::unordered_map<std::string, UeWeakObjectHandle>> widget_child_cache_;
    struct SavedMorphMaterialBitBackup {
        UeWeakObjectHandle mat_weak;
        uint32_t prop_off = 0;
        uint8_t byte_off = 0;
        uint8_t byte_mask = 0;
        uint8_t field_mask = 0;
        bool orig_bit = false;
    };

    struct SavedMorphMaterialU32Backup {
        UeWeakObjectHandle mat_weak;
        uint32_t field_off = 0;
        uint32_t orig_val = 0;
    };

    struct SavedLodSkinCacheBackup {
        UeWeakObjectHandle mesh_weak;
        uint32_t lod_arr_off = 0;
        int32_t lod_elem_size = 0;
        uint32_t scu_off = 0;
        int32_t lod_index = 0;
        uint8_t orig_usage = 0;
    };

    struct SavedCompSkinCacheBackup {
        UeWeakObjectHandle comp_weak;
        uint32_t scu_arr_off = 0;
        int32_t lod_index = 0;
        uint8_t orig_usage = 0;
    };

    std::unordered_map<UeNativePhysicsNodeHandle, SavedNativePhysicsBackup> native_phys_backups_;
    std::unordered_map<const void*, CachedPhysNodeStructLayout> phys_node_struct_layout_cache_;
    std::vector<UnlockedExcludedBoneBackup> unlocked_excluded_bones_;
    std::unordered_map<UeComponentHandle, MorphCompatReadyEntry> morph_compat_ready_comps_;
    std::unordered_map<void*, UeWeakObjectHandle> morph_compat_patched_mats_;
    std::atomic<uint32_t> morph_compat_comp_count_{0};
    uint32_t mi_cached_usage_flags_off_ = UINT32_MAX;
    uint32_t mi_cached_usage_flags_window_ = 0;
    bool mi_cached_usage_flags_probed_ = false;
    bool mi_cached_usage_diag_logged_ = false;
    uint32_t mat_cached_usage_flags_off_ = UINT32_MAX;
    bool mat_cached_usage_flags_probed_ = false;
    std::unordered_map<void*, CachedMeshMorphFNames> mesh_morph_fnames_cache_;
    mutable std::unordered_map<void*, CachedMeshBoneFNames> mesh_bone_fnames_cache_;
    std::unordered_map<UeComponentHandle, UeWeakObjectHandle> morph_diag_logged_comps_;
    std::unordered_set<std::string> morph_missing_logged_keys_;
    std::unordered_map<UeComponentHandle, UeWeakObjectHandle> anim_var_diag_logged_comps_;
    std::unordered_map<UeComponentHandle, UeWeakObjectHandle> anim_var_matched_logged_comps_;
    std::vector<SavedMorphMaterialBitBackup> morph_mat_bit_backups_;
    std::vector<SavedMorphMaterialU32Backup> morph_mat_u32_backups_;
    std::vector<SavedLodSkinCacheBackup> morph_lod_scu_backups_;
    std::vector<SavedCompSkinCacheBackup> morph_comp_scu_backups_;
    std::unordered_map<uint64_t, SavedSlotMaterialRecord> saved_slot_materials_; // key = (comp << 16) ^ slot
    struct ActiveMontageRecord {
        UeWeakObjectHandle montage;
        UeWeakObjectHandle anim_inst;
        bool loop = false;
        std::string section_name;
    };
    std::unordered_map<std::string, ActiveMontageRecord> active_montages_; // "<comp>|<low_asset_path>" -> UAnimMontage + owning UAnimInstance
    struct CachedSiblingComp {
        UeWeakObjectHandle parent_weak{};
        UeWeakObjectHandle sibling_weak{};
        uint64_t negative_expire_ms = 0; // Non-zero when negatively cached (no Face/Hair sibling on this Actor)
    };
    std::unordered_map<uint64_t, CachedSiblingComp> sibling_comp_cache_; // key = (parent_comp << 2) | uint8_t(target)
    std::unordered_map<UeComponentHandle, SavedDisablePpabp> saved_disable_ppabp_;
    std::unordered_map<UeComponentHandle, SavedNeedInitPpabp> saved_need_init_pp_;
    std::atomic<uint32_t> saved_need_init_count_{0};
    std::array<std::atomic<uint64_t>, 64> saved_need_init_bloom_{}; // Lock-free 4096-bit 2-hash bloom
    std::unordered_map<UeComponentHandle, UeWeakObjectHandle> need_init_reinit_attempted_;
    std::unordered_map<UeComponentHandle, UeWeakObjectHandle> prehook_need_init_logged_;
    struct CachedPreHookBoneMatch {
        UeWeakObjectHandle asset_weak;
        uint64_t store_gen = 0;
        uint64_t rules_hash = 0;
        bool matched = false;
    };
    std::unordered_map<void*, CachedPreHookBoneMatch> prehook_bone_match_cache_;
    std::unordered_map<UeComponentHandle, SavedOverridePpabp> saved_override_ppabp_;
    std::unordered_map<UeComponentHandle, SavedOverridePpabp> author_override_baselines_;
    std::unordered_map<UeComponentHandle, UeWeakObjectHandle> adopted_author_ppabp_;
    struct CachedBonePaths {
        UeWeakObjectHandle asset_weak;
        std::vector<std::string> bones;
    };
    struct CachedAssetNumLods {
        UeWeakObjectHandle asset_weak;
        int32_t num_lods = 1;
    };
    struct CachedUnboundNeg {
        UeWeakObjectHandle comp_weak;
        UeWeakObjectHandle asset_weak;
    };
    mutable std::unordered_map<void*, CachedBonePaths> bone_paths_cache_;
    struct CachedRefSkelLayout {
        UeWeakObjectHandle cls_weak;
        uint32_t final_info_arr_off = UINT32_MAX;
        uint32_t elem_stride = 12u;
    };
    mutable std::unordered_map<const void*, CachedRefSkelLayout> ref_skel_layout_cache_;
    std::unordered_map<void*, CachedAssetNumLods> asset_num_lods_cache_;
    std::unordered_map<void*, CachedUnboundNeg> pe_unbound_neg_cache_; // comp -> last unmatched SkinnedAsset* (GC-weak!)
    mutable std::unordered_map<const void*, CachedAnimClassPhysics> anim_class_phys_cache_;
    mutable std::unordered_map<const void*, CachedAnimClassCdo> anim_cdo_cache_;
    const void* player_controller_class_ = nullptr;
    const void* world_class_ = nullptr;
    const void* primitive_component_class_ = nullptr;
    const void* user_widget_class_ = nullptr;
    UeWeakObjectHandle cached_pc_weak_{};
    UeWeakObjectHandle cached_engine_weak_{};
    UeWeakObjectHandle cached_ksl_cdo_weak_{};
    UeWeakObjectHandle cached_kml_cdo_weak_{};
    UeWeakObjectHandle cached_wbl_cdo_weak_{};
    UeWeakObjectHandle cached_gps_cdo_weak_{};
    UeWeakObjectHandle cached_player_pawn_weak_{};
    mutable uint32_t off_engine_game_viewport_ = UINT32_MAX;
    mutable uint32_t off_engine_game_instance_ = UINT32_MAX;
    mutable uint32_t off_viewport_world_ = UINT32_MAX;
    mutable uint32_t off_viewport_game_instance_ = UINT32_MAX;
    mutable uint32_t off_world_game_instance_ = UINT32_MAX;
    mutable uint32_t off_gi_local_players_ = UINT32_MAX;
    mutable uint32_t off_lp_player_controller_ = UINT32_MAX;
    mutable uint32_t off_pc_player_ = UINT32_MAX;
    mutable uint32_t off_lp_viewport_client_ = UINT32_MAX;
    mutable bool pc_fast_props_probed_ = false;
    mutable uint32_t off_pc_pawn_ = UINT32_MAX;
    mutable uint32_t off_pc_camera_mgr_ = UINT32_MAX;
    mutable bool cam_vt_prop_probed_ = false;
    mutable uint32_t off_cam_view_target_ = UINT32_MAX;
    struct PinnedRootEntry {
        UeWeakObjectHandle weak;
        uint32_t ref_count = 0;
        bool was_already_root = false;
    };
    struct CutsceneCamClassEntry {
        UeWeakObjectHandle cls_weak;
        bool is_cutscene = false;
    };
    std::unordered_map<void*, PinnedRootEntry> pinned_root_materials_;
    std::unordered_map<const void*, CutsceneCamClassEntry> cutscene_cam_class_cache_;
    std::atomic<DirectShowMaterialSectionFn> direct_show_section_fn_{nullptr};
    mutable std::atomic<uint64_t> pc_full_scans_{0};
    bool pc_cursor_prop_probed_ = false;
    uint32_t pc_cursor_prop_off_ = UINT32_MAX;
    uint8_t pc_cursor_byte_offset_ = 0;
    uint8_t pc_cursor_byte_mask_ = 0;
    uint8_t pc_cursor_field_mask_ = 0;
    bool cursor_forced_by_spf_ = false;
    bool prev_pc_show_cursor_ = false;
    UeWeakObjectHandle last_observed_pc_weak_{};
    UeWeakObjectHandle last_observed_pawn_weak_{};
    bool last_observed_cutscene_ = false;
    bool has_logged_context_ = false;
    bool map_context_changed_ = false;
    bool player_pawn_changed_ = false;
    mutable bool comp_vis_props_probed_ = false;
    mutable uint32_t off_scene_comp_visible_ = UINT32_MAX;
    mutable uint8_t scene_comp_visible_boff_ = 0;
    mutable uint8_t scene_comp_visible_bmask_ = 0;
    mutable uint8_t scene_comp_visible_fmask_ = 0;
    mutable uint32_t off_scene_comp_hidden_in_game_ = UINT32_MAX;
    mutable uint8_t scene_comp_hig_boff_ = 0;
    mutable uint8_t scene_comp_hig_bmask_ = 0;
    mutable uint8_t scene_comp_hig_fmask_ = 0;
    mutable bool actor_hidden_prop_probed_ = false;
    mutable uint32_t off_actor_hidden_ = UINT32_MAX;
    mutable uint8_t actor_hidden_boff_ = 0;
    mutable uint8_t actor_hidden_bmask_ = 0;
    mutable uint8_t actor_hidden_fmask_ = 0;
    mutable UeWeakObjectHandle actor_hidden_owner_cls_weak_{};
    std::string last_slow_asset_path_;
    uint64_t last_slow_asset_us_ = 0;
    uint64_t last_context_query_tick_ms_ = 0;
    uint64_t last_pc_scan_tick_ms_ = 0;
    bool cached_in_cutscene_ = false;
    uint32_t mid_parent_prop_offset_ = UINT32_MAX;
    bool mid_parent_prop_probed_ = false;
    struct ObservedExternalMeshState {
        std::unordered_map<int, bool> cur_slot_vis;
        std::vector<ObservedAuthorPreset> presets;
        uint64_t last_event_ms = 0;
        bool dirty = false;
    };
    struct CachedMeshAssetPath {
        UeWeakObjectHandle asset_weak;
        std::string low_norm_path;
        std::string norm_path;
        std::string short_name;
    };
    void FlushObservedExternalPresetLocked(ObservedExternalMeshState& st);
    bool ResolveAssetPathInfoFast(
        void* mesh_asset,
        std::string* out_norm,
        std::string* out_short,
        std::string* out_low);
    std::string ResolveMeshAssetLowPathFast(void* comp);

    struct CachedParentOpacityParam {
        UeWeakObjectHandle mat_weak;
        std::string preferred_key;
        std::string resolved_param;
    };
    std::unordered_map<void*, CachedParentOpacityParam> parent_opacity_param_cache_;
    std::unordered_map<std::string, float> mpc_scalar_cache_;
    std::unordered_map<std::string, std::array<float, 4>> mpc_vector_cache_;
    std::unordered_map<void*, UeWeakObjectHandle> mpc_fnames_warmed_;
    struct AntiFadeFloatBackup {
        UeWeakObjectHandle obj_weak;
        uint32_t offset = 0;
        float orig_value = 0.0f;
        float target_value = 0.0f;
    };
    struct CompiledAntiFadeGroup {
        size_t sys_idx = SIZE_MAX;
        std::string config_prop;
        uint32_t cached_cfg_prop_off = UINT32_MAX;
        std::vector<size_t> rule_indices;
    };
    struct AntiFadeDitherOptBackup {
        UeWeakObjectHandle comp_weak;
        uint32_t offset = 0;
        uint8_t orig_opt = 0;
    };
    AntiFadeProfileConfig anti_fade_profile_ = AntiFadeProfileConfig::Defaults();
    bool anti_fade_profile_compiled_ = false;
    size_t anti_fade_ignore_dither_sys_idx_ = SIZE_MAX;
    std::vector<std::string> anti_fade_system_names_;
    std::vector<UeWeakObjectHandle> cached_sp_systems_;
    std::vector<UeWeakObjectHandle> cached_sp_system_classes_;
    UeWeakObjectHandle cached_gsm_class_weak_{};
    bool anti_fade_sys_classes_probed_ = false;
    uint64_t last_antifade_gobj_scan_ms_ = 0;
    uint64_t antifade_gobj_backoff_ms_ = 5000u;
    bool anti_fade_empty_diag_logged_ = false;
    bool anti_fade_mpc_needs_reapply_ = false;
    std::vector<CompiledAntiFadeGroup> anti_fade_groups_;
    std::vector<AntiFadeFloatBackup> anti_fade_float_backups_;
    std::unordered_map<void*, UeWeakObjectHandle> anti_fade_patched_configs_;
    std::vector<AntiFadeDitherOptBackup> anti_fade_dither_opt_backups_;
    std::unordered_map<void*, UeWeakObjectHandle> anti_fade_dither_opt_patched_;
    UeWeakObjectHandle cached_gsm_weak_{};
    uint64_t cached_gsm_map_sig_ = 0;
    uint64_t cached_gsm_collected_sig_ = 0;
    bool cached_gsm_sig_valid_ = false;
    uint32_t off_gi_gsm_ = UINT32_MAX;
    uint32_t off_pc_gsm_ = UINT32_MAX;
    uint32_t off_gsm_map_ = UINT32_MAX;
    uint32_t off_gsm_collected_map_ = UINT32_MAX;
    uint32_t off_actor_root_comp_ = UINT32_MAX;
    uint32_t off_scene_attach_children_ = UINT32_MAX;
    uint32_t off_prim_dither_opt_ = UINT32_MAX;
    bool sp_camera_ignore_dither_applied_ = false;
    int anti_fade_cvar_state_ = 0; // 0=inactive/restored, 1=applied in current world, 2=applied before map transition (needs re-apply or restore)
    uint32_t anti_fade_diag_mask_ = 0;

    struct CompiledHideUidChildRule {
        std::string child_widget;
        uint8_t target_vis = 1;
        struct CachedClsOff {
            UeWeakObjectHandle cls_weak{};
            uint32_t prop_off = UINT32_MAX;
        };
        std::unordered_map<const void*, CachedClsOff> cached_prop_off_by_cls;
    };
    struct CompiledHideUidGroup {
        std::string widget_class;
        std::string widget_class_lower;
        UeWeakObjectHandle cached_cls_weak{};
        std::vector<CompiledHideUidChildRule> children;
    };
    struct HiddenUidWidgetBackup {
        UeWeakObjectHandle widget_weak{};
        uint8_t orig_vis = 0;
        uint8_t target_vis = 1;
        bool suppressed = true; // false = initially Collapsed/Hidden matched widget watched for late Blueprint reveal
        size_t group_idx = 0;
        std::string diag_label;
    };
    struct CachedUidClassVerdict {
        UeWeakObjectHandle cls_weak{};
        int32_t group_idx = -1;
        bool is_user_widget = false;
        uint8_t tree_verdict = 0; // 0=unknown, 1=known_no_uid_in_static_tree, 2=contains_uid_in_tree
    };
    HideUidProfileConfig hide_uid_profile_ = HideUidProfileConfig::Defaults();
    bool hide_uid_profile_compiled_ = false;
    std::atomic<bool> hide_uid_active_{false};
    std::vector<CompiledHideUidGroup> hide_uid_groups_;
    std::vector<HiddenUidWidgetBackup> hidden_uid_targets_;
    std::unordered_map<const void*, CachedUidClassVerdict> uid_class_verdicts_;
    static constexpr size_t kUidFastSkipCacheSize = 1024u;
    mutable std::array<std::atomic<uint64_t>, kUidFastSkipCacheSize> uid_non_uid_cls_cache_{};
    std::atomic<uint32_t> uid_verdict_epoch_{1u};
    std::atomic<bool> uid_sweep_pending_{false};
    void RecordNonUidWidgetClassFast(const void* uclass) noexcept;
    void InvalidateNonUidWidgetClassCache() noexcept {
        uid_verdict_epoch_.fetch_add(1u, std::memory_order_release);
    }
    uint32_t off_uwidget_visibility_ = UINT32_MAX;
    bool uwidget_vis_probed_ = false;
    int32_t uid_gobj_watermark_ = 0;
    uint64_t hide_uid_diag_logged_mask_ = 0;

    struct Scheme2BindingBackup {
        UeWeakObjectHandle rp_weak{};
        uint32_t field_off = 0;
        UeFName orig_fname{};
    };
    struct NiagaraTemplateCacheEntry {
        UeWeakObjectHandle pkg_weak{};
        UeWeakObjectHandle sys_weak{};
        UeWeakObjectHandle mid_weak{};
        bool pkg_was_root = false;
        bool sys_was_root = false;
        bool mid_was_root = false;
        bool used_scheme2_fallback = false;
        std::string fallback_mat_param;
        std::vector<Scheme2BindingBackup> scheme2_backups;
        uint64_t last_use_seq = 0;
    };
    void RestoreAndUnpinNiagaraTemplateLocked(NiagaraTemplateCacheEntry& entry);
    std::unordered_map<std::string, NiagaraTemplateCacheEntry> niagara_template_cache_;
    std::unordered_map<UeComponentHandle, NiagaraCompUsageEntry> niagara_comp_usage_map_;
    uint64_t niagara_clone_epoch_ = 1;
    uint64_t niagara_template_lru_seq_ = 0;
    bool niagara_core_syms_probed_ = false;

    std::unordered_map<void*, CachedMeshAssetPath> obs_mesh_path_cache_;
    std::unordered_map<std::string, ObservedExternalMeshState> observed_external_presets_;
    std::vector<std::string> profile_translucent_parents_;
    std::string profile_opacity_param_;
    std::string profile_opacity_masked_param_;
    std::vector<std::pair<std::string, float>> profile_translucent_reset_scalars_;
    std::vector<std::string> profile_dissolve_parents_;
    uint32_t profile_morph_usage_bit_override_ = 0;
    std::function<bool(void* comp)> on_demand_bind_cb_;
    std::function<void()> on_widget_created_cb_;
    std::function<void()> on_umg_mutated_cb_;
};

} // namespace spf
