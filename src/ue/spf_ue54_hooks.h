#pragma once

#include "ue/spf_ue54_live_bridge.h"
#include "ue/spf_x64_detour.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace spf {

struct Ue54SymbolVerificationReport {
    bool gnames_valid = false;
    bool gobjects_valid = false;
    bool process_event_resolved = false;
    int32_t gobjects_count = 0;
    size_t discovered_target_cdos = 0;
    std::string detail;
};

struct Ue54DiscoveredCdos {
    void* skinned_mesh_cdo = nullptr;
    void* skeletal_mesh_cdo = nullptr;
    void* poseable_mesh_cdo = nullptr;
    void* bfl_spf_api_cdo = nullptr;
    void* button_cdo = nullptr;
    void* slider_cdo = nullptr;
    void* checkbox_cdo = nullptr;
    void* widget_bp_lib_cdo = nullptr;
    void* kismet_sys_lib_cdo = nullptr;
    void* kismet_mat_lib_cdo = nullptr;
    void* gameplay_statics_cdo = nullptr;
    void* user_widget_cdo = nullptr;
    void* widget_tree_cdo = nullptr;
    void* game_engine_cdo = nullptr;
    void* live_game_engine = nullptr;
    void* player_controller_cdo = nullptr;
    void* actor_comp_cdo = nullptr;
    void* scene_comp_cdo = nullptr;
    void* primitive_comp_cdo = nullptr;
    void* world_cdo = nullptr;
    std::vector<void*> skinned_subclass_cdos;

    // Auto-calibrated native UE 5.4 lifecycle vtable slot indices (UINT32_MAX = uncalibrated)
    uint32_t vtable_on_register = UINT32_MAX;
    uint32_t vtable_on_unregister = UINT32_MAX;
    uint32_t vtable_set_skinned_asset_and_update = UINT32_MAX;
    uint32_t vtable_set_skeletal_mesh = UINT32_MAX;

    // Auto-calibrated Blueprint VM parameter stepper (Strategy 1: FFrame::Step, Strategy 2: GNatives[256])
    UeFrameStepFn fframe_step_fn = nullptr;
    UeNativeFuncPtr* gnatives_table = nullptr;
};

// Self-verifying UE 5.4 symbol validator + precision lifecycle / UFunction / native C++ detour hooker:
//   1) Verifies GNames (FName(0) == "None") and GUObjectArray readability BEFORE activating live bridge
//   2) Sweeps GUObjectArray ONCE to locate target class CDOs & auto-resolve UObject::ProcessEvent from vtable
//   3) Hooks ONLY managed mesh lifecycle vtables, ShowMaterialSection/ShowAllMaterialSections C++ detours,
//      precision UFunction::Func entries, and on-demand BFL_SpfApi / custom UMG controls
class SpfUe54ClassVTableHooker {
public:
    SpfUe54ClassVTableHooker() = default;
    ~SpfUe54ClassVTableHooker();
    SpfUe54ClassVTableHooker(const SpfUe54ClassVTableHooker&) = delete;
    SpfUe54ClassVTableHooker& operator=(const SpfUe54ClassVTableHooker&) = delete;

    using MemoryReadableFn = bool (*)(const void* addr, size_t bytes);
    using VTablePatchFn = bool (*)(void** vtable, size_t index, void* replacement, void** out_orig);

    void SetCustomMemoryOps(MemoryReadableFn readable_fn, VTablePatchFn patch_fn) {
        readable_fn_ = readable_fn;
        patch_fn_ = patch_fn;
    }

    // Tier 2.5 (PE-keyed Disk Symbol Cache) -> Tier 3 (Zero-cold-.text .data/.bss Structural Scan)
    // -> Tier 4 (Verified Multi-Candidate AOB fallback in .text).
    // Auto-discovers GNames ("None"+"ByteProperty") and GUObjectArray (FChunkedFixedUObjectArray invariants)
    // with ZERO configured RVAs or AOBs, surviving minor/mid UE 5.4 game patches automatically!
    bool AutoDiscoverSymbolsInImage(
        SpfUe54LiveBridge& bridge,
        uintptr_t module_base,
        size_t image_size,
        const std::string& cache_file_path = {}) const;

    // Verify GNames & GUObjectArray safety, discover target CDOs, and auto-populate symbols.process_event if missing.
    Ue54SymbolVerificationReport VerifyAndDiscover(
        SpfUe54LiveBridge& bridge,
        Ue54DiscoveredCdos& out_cdos) const;

    // Hook calibrated native lifecycle slots (OnRegister / OnUnregister / SetSkinnedAssetAndUpdate / SetSkeletalMesh),
    // precision UFunction::Func slots, native ShowMaterialSection detours, and minimal on-demand ProcessEvent hooks.
    size_t InstallHooksForDiscoveredCdos(
        const Ue54DiscoveredCdos& cdos,
        SpfUe54LiveBridge* bridge,
        LiveBridgeContext* ctx);

    // Hosts with a GameThread scheduler can split optional work across events.
    void SetCalibrationWake(std::function<void()> cb) { calibration_wake_ = std::move(cb); }
    void SetLifecycleChangeCallback(std::function<void()> cb) {
        on_lifecycle_change_cb_ = std::move(cb);
    }
    void SetContextChangeCallback(std::function<void(bool in_cutscene)> cb) {
        on_context_change_cb_ = std::move(cb);
    }
    void SetUidWidgetMatchedCallback(std::function<void()> cb) {
        on_uid_widget_matched_cb_ = std::move(cb);
    }
    void SetGameThreadId(uint32_t tid) {
        game_thread_id_.store(tid, std::memory_order_release);
    }
    uint32_t GameThreadId() const {
        return game_thread_id_.load(std::memory_order_acquire);
    }

    // True ONLY when OnRegister + OnUnregister + SetSkinnedAssetAndUpdate are ALL hooked!
    bool HasFullLifecycleHooks() const {
        return has_full_lifecycle_hooks_.load(std::memory_order_acquire);
    }
    bool HasSetSkinnedAssetHook() const {
        return lifecycle_hooked_count_.load(std::memory_order_acquire) > 0 &&
               active_cdos_.vtable_set_skinned_asset_and_update != UINT32_MAX;
    }
    bool HasScriptStepHook() const {
        return active_cdos_.fframe_step_fn != nullptr || active_cdos_.gnatives_table != nullptr;
    }
    bool HasNativeShowMaterialSectionHook() const {
        return native_show_section_verified_.load(std::memory_order_acquire);
    }
    bool HasNativeShowAllSectionsHook() const {
        return native_show_all_verified_.load(std::memory_order_acquire);
    }
    bool HasPendingNativeDetourCalibration() const {
        return (!HasNativeShowMaterialSectionHook() && !native_show_section_failed_) ||
               (!HasNativeShowAllSectionsHook() && !native_show_all_failed_);
    }
    uint64_t NativeShowSectionGuardHits() const {
        return native_show_section_guard_hits_.load(std::memory_order_relaxed);
    }

    // Deferred re-calibration for demand-decrypted Shipping .text pages.
    bool TryLateCalibrateDeferredHooks(SpfUe54LiveBridge& bridge, LiveBridgeContext* ctx);
    // Disassembles decrypted execShowMaterialSection / execShowAllMaterialSections to inline-detour the
    // non-virtual C++ USkinnedMeshComponent::ShowMaterialSection & ShowAllMaterialSections directly.
    bool TryLateCalibrateNativeShowHooks(SpfUe54LiveBridge& bridge, LiveBridgeContext* ctx);

    // Start a bounded pass for meshes that predate lifecycle notifications.
    bool HasPendingDiscovery() const { return sweep_end_ > 0; }
    size_t RunInitialMeshBindOnce(
        SpfUe54LiveBridge& bridge,
        const Ue54DiscoveredCdos& cdos,
        SpfUeRuntime& runtime,
        const SpfStateStore& store,
        const ExprEvalContext& env_ctx,
        uint64_t now_ms = 0);

    bool HookObjectVTable(void* uobj, SpfUe54LiveBridge* bridge, LiveBridgeContext* ctx, bool is_mesh_fallback = false);
    void UnhookMeshMaterialProcessEventVTables();
    bool HookLifecycleVTable(void* uobj, const Ue54DiscoveredCdos& cdos, SpfUe54LiveBridge* bridge, LiveBridgeContext* ctx);
    // Automatically discovers & hooks any lazy-loaded BFL_SpfApi Blueprint Function Library CDO after UMG load.
    bool EnsureBflSpfApiHooked(SpfUe54LiveBridge& bridge);
    // Lazily hooks Button/Slider/CheckBox ProcessEvent ONLY when an author custom UMG widget is active.
    void EnsureUmgControlHooks(SpfUe54LiveBridge& bridge);
    void UninstallAll();

    // Each call consumes one slice. A forced pass restarts at slot 0. Continue until
    // HasPendingDiscovery() clears, then poll only when lifecycle coverage is incomplete.
    size_t TickLiveComponentDiscovery(
        SpfUe54LiveBridge& bridge,
        const Ue54DiscoveredCdos& cdos,
        SpfUeRuntime& runtime,
        const SpfStateStore& store,
        const ExprEvalContext& env_ctx,
        bool force_full_sweep = false,
        uint64_t now_ms = 0);

    // Refresh is_player_pawn flags across all currently tracked components when PlayerController::K2_GetPawn() changes.
    void RefreshPlayerPawnOwnership(SpfUe54LiveBridge& bridge, SpfUeRuntime& runtime);

    // Frame-0 lazy bind entry point invoked directly from OnPreProcessEvent / lifecycle hooks.
    bool TryBindSingleComponentOnDemand(
        void* obj,
        SpfUe54LiveBridge& bridge,
        const Ue54DiscoveredCdos& cdos,
        SpfUeRuntime& runtime,
        const SpfStateStore& store,
        const ExprEvalContext& env_ctx,
        uint64_t now_ms = 0);

    void ResetComponentDiscovery();
    // Non-destructive catch-up sweep (preserves tracked_comps_; binds already-spawned meshes when global rules widen).
    void ScheduleCatchUpSweep() {
        discovery_started_ = false;
        sweep_end_ = 0;
        asset_info_cache_.clear();
        asset_cache_generation_ = UINT64_MAX;
        InvalidateNegativeAssetCache();
    }
    // Rebuild lock-free positive short-name whitelist from loaded mods (zero-lock 20ns 1st-sight / 1.5ns repeat skip!).
    void RebuildModTargetWhitelist(const SpfStateStore& store, const SpfUeRuntime& runtime);
    // O(1) lock-free invalidation of negative asset rejection cache & FName verdict table.
    void InvalidateNegativeAssetCache() {
        neg_asset_epoch_.fetch_add(1, std::memory_order_release);
        whitelist_epoch_.fetch_add(1, std::memory_order_release);
    }

    struct LiveMeshComponentEntry {
        UeComponentHandle component = 0;
        std::string asset_path;
        std::string short_name;
        EntitySource source = EntitySource::World;
        bool is_player_pawn = false;
        bool is_mod_managed = false;
        int sort_priority = 0;
    };

    // Prune any GC-collected components from tracked_comps_ via GUObjectArray weak handles (0 syscalls!).
    size_t PruneDeadTrackedComponents(SpfUe54LiveBridge& bridge, SpfUeRuntime& runtime, bool in_ue_hook = false);

    // Enumerate live SkinnedMeshComponents for Material Editor (mods_only=true uses tracked_comps_ only;
    // mods_only=false returns tracked_comps_ + lifecycle-captured character meshes in O(1), and only scans
    // GUObjectArray when allow_full_gobjects_scan=true!).
    std::vector<LiveMeshComponentEntry> CollectLiveMeshEntries(
        const SpfUe54LiveBridge& bridge,
        const SpfUeRuntime& runtime,
        bool mods_only = true,
        bool allow_full_gobjects_scan = true) const;
    bool IsLiveMeshInstance(const SpfUe54LiveBridge& bridge, UeComponentHandle comp,
                            std::string_view normalized_asset_path) const;
    std::vector<UeComponentHandle> FindLiveComponentsByAsset(
        const SpfUe54LiveBridge& bridge,
        std::string_view normalized_asset_path) const;

    size_t HookedVTableCount() const {
        const size_t n = hooked_count_.load(std::memory_order_acquire);
        size_t active = 0;
        for (size_t i = 0; i < n; ++i) {
            if (slots_[i].vtable && !slots_[i].retired) ++active;
        }
        return active;
    }
    size_t LifecycleHookedVTableCount() const { return lifecycle_hooked_count_.load(std::memory_order_acquire); }
    size_t HookedUFuncExecCount() const { return ufunc_hooked_count_.load(std::memory_order_acquire); }
    uint64_t OnRegisterEvents() const { return on_register_events_.load(std::memory_order_relaxed); }
    uint64_t OnUnregisterEvents() const { return on_unregister_events_.load(std::memory_order_relaxed); }
    uint64_t SetSkinnedAssetEvents() const { return set_skinned_events_.load(std::memory_order_relaxed); }
    uint64_t OnRegisterFastSkips() const { return on_register_fast_skips_.load(std::memory_order_relaxed); }
    uint64_t OnUnregisterFastSkips() const { return on_unregister_fast_skips_.load(std::memory_order_relaxed); }
    uint64_t SetSkinnedFastSkips() const { return set_skinned_fast_skips_.load(std::memory_order_relaxed); }
    uint64_t ShowSectionFastSkips() const { return show_section_fast_skips_.load(std::memory_order_relaxed); }
    uint64_t ShowAllFastSkips() const { return show_all_fast_skips_.load(std::memory_order_relaxed); }
    uint64_t PreHookFastSkips() const { return prehook_fast_skips_.load(std::memory_order_relaxed); }
    uint64_t UFuncExecHits() const { return ufunc_exec_hits_.load(std::memory_order_relaxed); }
    uint64_t UFuncFastSkips() const { return ufunc_fast_skips_.load(std::memory_order_relaxed); }
    uint64_t ContextNotifyHits() const { return context_notify_hits_.load(std::memory_order_relaxed); }
    uint64_t BindHookMaxUs() const { return bind_hook_max_us_.load(std::memory_order_relaxed); }
    uint64_t ContextNotifyMaxUs() const { return ctx_notify_max_us_.load(std::memory_order_relaxed); }
    uint64_t ShowDetourMaxUs() const { return show_detour_max_us_.load(std::memory_order_relaxed); }
    uint64_t UFuncExecMaxUs() const { return ufunc_exec_max_us_.load(std::memory_order_relaxed); }
    uint64_t TotalHookUs() const { return total_hook_ns_.load(std::memory_order_relaxed) / 1000ULL; }
    uint64_t TotalHookNs() const { return total_hook_ns_.load(std::memory_order_relaxed); }
    bool IsModWhitelistActive() const { return mod_whitelist_active_.load(std::memory_order_acquire) != 0; }
    bool IsTrackedComponentFast(const void* comp) const;
    bool IsAnimPpWatchedFast(const void* comp) const;
    bool IsRejectedAssetLockFree(const void* asset) const;
    bool ShouldFastSkipAssetLockFree(const void* asset) const;
    bool ShouldFastSkipPreHookAssetLockFree(const void* asset) const;
    uint64_t AssetCacheHits() const { return asset_cache_hits_; }
    size_t TrackedLiveComponentCount() const { return tracked_comps_count_.load(std::memory_order_relaxed); }

private:
    using OnRegisterFn = void(__fastcall*)(void* self);
    using OnUnregisterFn = void(__fastcall*)(void* self);
    using SetSkinnedAssetFn = void(__fastcall*)(void* self, void* new_mesh, bool b_reinit_pose);
    using ShowMaterialSectionCppFn = uintptr_t(__fastcall*)(void* self, uintptr_t raw_material_id, uintptr_t raw_section_index, uintptr_t raw_b_show, uintptr_t raw_lod_index);
    using ShowAllMaterialSectionsCppFn = uintptr_t(__fastcall*)(void* self, uintptr_t raw_lod_index);

    struct HookedVTableSlot {
        void** vtable = nullptr;
        size_t index = 0;
        UeProcessEventFn original_pe = nullptr;
        bool is_mesh_fallback = false;
        bool retired = false;
        bool chained_by_downstream = false;
    };

    struct LifecycleVTableSlot {
        void** vtable = nullptr;
        uint32_t on_register_idx = UINT32_MAX;
        uint32_t on_unregister_idx = UINT32_MAX;
        uint32_t set_skinned_idx = UINT32_MAX;
        uint32_t set_skeletal_idx = UINT32_MAX;
        OnRegisterFn orig_on_register = nullptr;
        OnUnregisterFn orig_on_unregister = nullptr;
        SetSkinnedAssetFn orig_set_skinned = nullptr;
        SetSkinnedAssetFn orig_set_skeletal = nullptr;
    };

    enum class UFuncHookKind : uint8_t {
        GenericBpStep = 0,
        ShowSectionTag = 1,
        ShowAllTag = 2,
        BflApiShortCircuit = 3,
        ContextNotify = 4,
        MeshMatObserve = 5,
        AnimPpObserve = 6,
        ContextNotifyView = 7,
        WidgetCreateNotify = 8,
        WidgetViewportNotify = 9,
    };

    struct HookedUFuncSlot {
        void* ufunc = nullptr;
        UeWeakObjectHandle ufunc_weak{};
        UeNativeFuncPtr orig_func = nullptr;
        UeNativeFuncPtr trampoline_fn = nullptr;
        uint32_t orig_flags = 0;
        bool modified_flags = false;
        UFuncHookKind kind = UFuncHookKind::GenericBpStep;
    };

    struct TrackedLiveComp {
        UeWeakObjectHandle comp_weak;
        void* last_skinned_asset = nullptr;
        std::string last_mesh_path;
        std::string short_name;
        uint64_t bound_time_ms = 0;
        bool needs_anim_pp_observe = false;
        bool has_registered = false;
    };

    struct CachedAssetInfo {
        UeWeakObjectHandle asset_weak;
        std::string full_path;
        std::string lower_path;
        std::string short_name;
        bool matches_mod = false;
        bool matches_global_target = false;
    };

    using ComponentMap = std::unordered_map<UeComponentHandle, TrackedLiveComp>;

    bool InspectCandidateComponent(
        void* obj,
        void** vt_skinned,
        void** vt_skeletal,
        void** vt_poseable,
        const Ue54DiscoveredCdos& cdos,
        SpfUe54LiveBridge& bridge,
        SpfUeRuntime& runtime,
        const SpfStateStore& store,
        const ExprEvalContext& env_ctx,
        uint64_t now_ms = 0);

    void RunPreHookNeedInitPpabp(void* uobj, void* incoming_mesh);
    void HandleLifecycleMeshBind(void* obj, bool force_reapply, bool allow_recent_debounce = false);
    void HandleLifecycleMeshUnbind(void* obj);

    static EntitySource ClassifyEntitySourceFromOuter(
        const Ue54ReflectionReader& refl,
        const void* comp,
        const void* player_pawn = nullptr);
    uint8_t ClassifyMeshComponentKind(
        const Ue54ReflectionReader& refl,
        const void* obj,
        void** vt_skinned,
        void** vt_skeletal,
        void** vt_poseable,
        bool auto_hook_new_vtable) const;
    bool HookUFunctionExec(void* ufunc, bool force_native_flag, UFuncHookKind kind);
    void UnhookUFunctionExecByKind(UFuncHookKind kind);
    size_t HookBflSpfApiUFunctions(void* bfl_cdo, SpfUe54LiveBridge& bridge);
    void CallStepFrame(void* stack, void* stack_obj, void* dest) const;
    static void DispatchHookedUFunctionExec(size_t slot_idx, void* context, void* stack, void* result);
    template <size_t SlotIdx>
    static void __fastcall HookedUFunctionExecSlot(void* context, void* stack, void* result) {
        DispatchHookedUFunctionExec(SlotIdx, context, stack, result);
    }

    void CalibrateBlueprintVm(const Ue54ReflectionReader& refl, Ue54DiscoveredCdos& cdos,
                               const std::vector<void*>& candidates) const;
    static bool DefaultIsReadable(const void* addr, size_t bytes);
    static bool DefaultPatchVTable(void** vtable, size_t index, void* replacement, void** out_orig);
    static void __fastcall HookedClassProcessEvent(void* uobj, void* ufunc, void* params);
    static void __fastcall HookedOnRegister(void* uobj);
    static void __fastcall HookedOnUnregister(void* uobj);
    static void __fastcall HookedSetSkinnedAssetAndUpdate(void* uobj, void* new_mesh, bool b_reinit_pose);
    static void __fastcall HookedSetSkeletalMesh(void* uobj, void* new_mesh, bool b_reinit_pose);
    static uintptr_t __fastcall DetourShowMaterialSection(void* comp, uintptr_t raw_material_id, uintptr_t raw_section_index, uintptr_t raw_b_show, uintptr_t raw_lod_index);
    static uintptr_t __fastcall DetourShowAllMaterialSections(void* comp, uintptr_t raw_lod_index);
    const void* GetOriginalUFuncExecPtr(const void* ufunc, const Ue54ReflectionReader& refl) const;

    bool IsReadable(const void* addr, size_t bytes) const {
        return readable_fn_ ? readable_fn_(addr, bytes) : DefaultIsReadable(addr, bytes);
    }
    // Zero-syscall hot-path pointer sanity check for GameThread-guaranteed live FUObjectArray entries
    bool IsFastHotPtr(const void* addr, size_t bytes) const {
        if (readable_fn_) return readable_fn_(addr, bytes);
        const uintptr_t p = reinterpret_cast<uintptr_t>(addr);
        return p >= 0x10000ULL && p <= 0x00007FFFFFFFFFFFULL && (p & 7u) == 0;
    }
    bool PatchSlot(void** vtable, size_t index, void* replacement, void** out_orig) const {
        return patch_fn_ ? patch_fn_(vtable, index, replacement, out_orig)
                         : DefaultPatchVTable(vtable, index, replacement, out_orig);
    }

    static constexpr size_t kMaxHookedVTables = 96;
    static constexpr size_t kMaxLifecycleVTables = 64;
    static constexpr size_t kMaxHookedUFuncs = 32;
    std::array<HookedVTableSlot, kMaxHookedVTables> slots_{};
    std::atomic<size_t> hooked_count_{0};
    std::array<LifecycleVTableSlot, kMaxLifecycleVTables> lifecycle_slots_{};
    std::atomic<size_t> lifecycle_hooked_count_{0};
    std::array<HookedUFuncSlot, kMaxHookedUFuncs> ufunc_slots_{};
    std::atomic<size_t> ufunc_hooked_count_{0};
    std::atomic<uint64_t> on_register_events_{0};
    std::atomic<uint64_t> on_unregister_events_{0};
    std::atomic<uint64_t> set_skinned_events_{0};
    std::atomic<uint64_t> on_register_fast_skips_{0};
    std::atomic<uint64_t> on_unregister_fast_skips_{0};
    std::atomic<uint64_t> set_skinned_fast_skips_{0};
    std::atomic<uint64_t> show_section_fast_skips_{0};
    std::atomic<uint64_t> show_all_fast_skips_{0};
    std::atomic<uint64_t> prehook_fast_skips_{0};
    std::atomic<uint64_t> ufunc_exec_hits_{0};
    std::atomic<uint64_t> ufunc_fast_skips_{0};
    std::atomic<uint64_t> context_notify_hits_{0};
    std::atomic<uint64_t> bind_hook_max_us_{0};
    std::atomic<uint64_t> ctx_notify_max_us_{0};
    std::atomic<uint64_t> show_detour_max_us_{0};
    std::atomic<uint64_t> ufunc_exec_max_us_{0};
    std::atomic<uint64_t> total_hook_ns_{0};
    std::atomic<uint32_t> game_thread_id_{0};
    std::atomic<bool> detaching_{false};
    mutable std::mutex patch_mu_;
    std::atomic<bool> has_full_lifecycle_hooks_{false};
    UeWeakObjectHandle last_ctx_pruned_pc_weak_{};
    bool IsOnGameThreadFast() const noexcept;
    void RefreshFullLifecycleFlag() noexcept {
        const bool full = lifecycle_hooked_count_.load(std::memory_order_acquire) > 0 &&
                          active_cdos_.vtable_on_register != UINT32_MAX &&
                          active_cdos_.vtable_on_unregister != UINT32_MAX &&
                          active_cdos_.vtable_set_skinned_asset_and_update != UINT32_MAX;
        has_full_lifecycle_hooks_.store(full, std::memory_order_release);
    }

    Ue54DiscoveredCdos active_cdos_{};
    std::function<void()> on_lifecycle_change_cb_;
    std::function<void(bool in_cutscene)> on_context_change_cb_;
    std::function<void()> on_uid_widget_matched_cb_;
    SpfUe54LiveBridge* bridge_ = nullptr;
    LiveBridgeContext* ctx_ = nullptr;
    std::function<void()> calibration_wake_;
    MemoryReadableFn readable_fn_ = nullptr;
    VTablePatchFn patch_fn_ = nullptr;

    bool discovery_started_ = false;
    int32_t sweep_end_ = 0;
    bool bfl_spf_api_hooked_ = false;
    int32_t last_bfl_scan_gobjects_count_ = -1;
    int32_t last_num_elements_ = 0;
    int32_t rotating_cursor_ = 0;
    bool umg_controls_hooked_ = false;
    void* skinned_mesh_class_ = nullptr;
    void* poseable_mesh_class_ = nullptr;
    mutable std::unordered_map<void**, uint8_t> vtable_class_cache_;
    std::unordered_map<const void*, CachedAssetInfo> asset_info_cache_;
    uint64_t asset_cache_generation_ = UINT64_MAX;
    uint64_t asset_cache_hits_ = 0;
    uint64_t last_late_calib_ms_ = 0;
    uint64_t last_native_calib_ms_ = 0;
    X64Detour native_show_section_detour_;
    X64Detour native_show_all_detour_;
    std::atomic<ShowMaterialSectionCppFn> orig_native_show_section_{nullptr};
    std::atomic<ShowAllMaterialSectionsCppFn> orig_native_show_all_{nullptr};
    bool native_show_section_failed_ = false;
    bool native_show_all_failed_ = false;
    std::atomic<bool> native_show_section_verified_{false};
    std::atomic<bool> native_show_all_verified_{false};
    std::vector<uintptr_t> discovered_exec_helpers_;
    std::atomic<uint64_t> native_show_section_guard_hits_{0};
    std::atomic<bool> logged_first_native_guard_managed_{false};
    std::atomic<bool> logged_first_on_register_{false};
    std::atomic<bool> logged_first_set_skinned_{false};
    std::atomic<bool> logged_first_set_skeletal_{false};
    ComponentMap tracked_comps_;
    std::atomic<size_t> tracked_comps_count_{0};
    std::atomic<uint32_t> in_flight_hooks_{0};
    mutable ComponentMap inspector_snapshot_comps_; // Populated ONLY when Material Editor explicitly lists all meshes
    std::array<std::atomic<uint64_t>, 64> tracked_bloom_{}; // Lock-free 4096-bit bloom of tracked_comps_
    std::array<std::atomic<uint64_t>, 64> anim_pp_bloom_{}; // Lock-free 4096-bit bloom of comps needing AnimPpObserve
    std::atomic<uint32_t> anim_pp_watched_count_{0};
    void RebuildTrackedBloom();

    // Non-collapsing Lock-free Positive Mod Short-Name Whitelist + FName::ComparisonIndex verdict cache:
    //   - Mode 1 (strict mod-only): rejects ANY non-mod mesh in ~18ns 1st-sight / ~1.5ns repeat (up to 2048 targets!)
    //   - Mode 2 (global rules active): NEVER collapses! Still fast-passes mod targets and fast-rejects
    //     non-character props/weapons/VFX (and non-body crowd parts when global physics is body-only) in ~1.5ns!
    static constexpr size_t kWhitelistTableSize = 4096;
    static constexpr size_t kPhysicsWhitelistTableSize = 1024;
    static constexpr size_t kFNameVerdictCacheSize = 2048;
    std::atomic<uint8_t> mod_whitelist_active_{0}; // 0=off, 1=strict mod-only, 2=mod + global non-prop filter
    std::atomic<uint8_t> global_body_only_filter_{0};
    std::atomic<uint8_t> physics_whitelist_active_{0};
    std::atomic<uint32_t> physics_whitelist_count_{0};
    std::atomic<uint64_t> whitelist_epoch_{1};
    std::atomic<uint64_t> whitelist_store_gen_{UINT64_MAX};
    std::atomic<uint8_t> whitelist_flags_cache_{0xFFu};
    std::array<std::atomic<uint64_t>, kWhitelistTableSize> mod_whitelist_hashes_{};
    std::array<std::atomic<uint64_t>, kPhysicsWhitelistTableSize> physics_whitelist_hashes_{};
    mutable std::array<std::atomic<uint64_t>, kFNameVerdictCacheSize> fname_verdict_cache_{};
    bool ProbeModWhitelistHashLockFree(uint64_t h) const;
    bool ProbePhysicsWhitelistHashLockFree(uint64_t h) const;
    bool ShouldFastSkipNonModSectionAssetLockFree(const void* asset) const;
    static bool IsNonCharacterShortNameFast(std::string_view low_name, bool reject_non_body_parts);

    // Lock-free 2048-slot ABA-safe negative USkinnedAsset* rejection cache (~4 ns fallback when global rules are ON).
    // Verifies pointer + epoch + live UObject::NamePrivate FName so UE GC address reuse can NEVER alias a modded mesh!
    static constexpr size_t kNegAssetCacheSize = 2048;
    struct NegAssetCacheSlot {
        std::atomic<uint64_t> seq{0};
        uintptr_t asset_ptr = 0;
        uint64_t epoch = 0;
        int32_t fname_comp_idx = 0;
        int32_t fname_number = 0;
    };
    mutable std::array<NegAssetCacheSlot, kNegAssetCacheSize> neg_asset_cache_{};
    std::atomic<uint64_t> neg_asset_epoch_{1};
    void RecordNegativeAssetLocked(const void* asset, const Ue54ReflectionReader& refl);
};

} // namespace spf
