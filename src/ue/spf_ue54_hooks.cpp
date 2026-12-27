#include "ue/spf_ue54_bridge_internal.h"
#include "ue/spf_ue54_hooks_internal.h"

#include "core/spf_log.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>

namespace spf {

using namespace ue54_hooks_internal;

namespace {

std::atomic<SpfUe54ClassVTableHooker*> g_active_vtable_hooker{nullptr};
// Static lock-free passthrough fallbacks used ONLY if a sibling plugin (EFF/UE4SS) chained on top of SPF's
// hook and SPF's SpfUe54ClassVTableHooker instance was subsequently destroyed: prevents both UAF and dropped UE calls!
std::array<std::atomic<UeNativeFuncPtr>, 32> g_retained_ufunc_origs{};
std::atomic<uintptr_t(__fastcall*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t)> g_retained_show_section_orig{nullptr};
std::atomic<uintptr_t(__fastcall*)(void*, uintptr_t)> g_retained_show_all_orig{nullptr};
thread_local int g_lifecycle_hook_depth = 0;
thread_local int g_in_pe_hook_depth = 0;
thread_local int g_ufunc_exec_depth = 0;
thread_local int g_in_internal_show_section_depth = 0;

void LogHookExceptionThrottled(const char* hook_name, const char* what_msg) noexcept {
    static std::atomic<uint64_t> s_last_err_ms{0};
    const uint64_t now_ms = GetTickCount64();
    uint64_t prev = s_last_err_ms.load(std::memory_order_relaxed);
    if (now_ms >= prev + 3000u && s_last_err_ms.compare_exchange_strong(prev, now_ms)) {
        if (what_msg) {
            SpfLogger::Instance().Log(
                LogLevel::Error, "UE54",
                "Caught C++ exception in %s (contained safely): %s", hook_name, what_msg);
        } else {
            SpfLogger::Instance().Log(
                LogLevel::Error, "UE54",
                "Caught unknown C++ exception in %s (contained safely)", hook_name);
        }
    }
}

struct NativeShowSectionProbe {
    bool hit = false;
    void* comp = nullptr;
    int32_t mat_id = 0;
    int32_t sec_idx = 0;
    bool b_show = false;
    int32_t lod_idx = 0;
};
struct NativeShowAllProbe {
    bool hit = false;
    void* comp = nullptr;
    int32_t lod_idx = 0;
};
thread_local NativeShowSectionProbe* g_verify_show_section_probe = nullptr;
thread_local NativeShowAllProbe* g_verify_show_all_probe = nullptr;

inline void UpdateAtomicMax(std::atomic<uint64_t>& dst, uint64_t val) {
    uint64_t prev = dst.load(std::memory_order_relaxed);
    while (val > prev && !dst.compare_exchange_weak(prev, val, std::memory_order_relaxed)) {}
}

struct ScopedInFlightHook {
    std::atomic<uint32_t>& counter;
    explicit ScopedInFlightHook(std::atomic<uint32_t>& c) noexcept : counter(c) {
        counter.fetch_add(1u, std::memory_order_acq_rel);
    }
    ~ScopedInFlightHook() noexcept { counter.fetch_sub(1u, std::memory_order_acq_rel); }
};

struct ScopedTlsDepth {
    int& depth;
    explicit ScopedTlsDepth(int& d) noexcept : depth(d) { ++depth; }
    ~ScopedTlsDepth() noexcept { --depth; }
};

// Nanosecond-resolution hook timer (eliminates <1us truncation blind spots & never leaks on early return).
struct ScopedHookNsTimer {
    std::atomic<uint64_t>& total_ns;
    std::atomic<uint64_t>* max_us = nullptr;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    bool stopped = false;

    ScopedHookNsTimer(std::atomic<uint64_t>& ns_acc, std::atomic<uint64_t>* max_acc = nullptr) noexcept
        : total_ns(ns_acc), max_us(max_acc) {}
    uint64_t StopAndGetUs() noexcept {
        if (stopped) return 0;
        stopped = true;
        const auto dt_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - t0).count();
        if (dt_ns > 0) {
            total_ns.fetch_add(static_cast<uint64_t>(dt_ns), std::memory_order_relaxed);
            const uint64_t us = static_cast<uint64_t>(dt_ns) / 1000ULL;
            if (max_us && us > 0) UpdateAtomicMax(*max_us, us);
            return us;
        }
        return 0;
    }
    ~ScopedHookNsTimer() noexcept { StopAndGetUs(); }
};

} // namespace

bool SpfUe54ClassVTableHooker::IsOnGameThreadFast() const noexcept {
    const uint32_t gtid = game_thread_id_.load(std::memory_order_relaxed);
    return gtid == 0u || static_cast<uint32_t>(GetCurrentThreadId()) == gtid;
}

void __fastcall SpfUe54ClassVTableHooker::HookedClassProcessEvent(void* uobj, void* ufunc, void* params) {
    SpfUe54ClassVTableHooker* self = g_active_vtable_hooker.load(std::memory_order_acquire);
    if (!self || !uobj) return;
    ScopedInFlightHook hook_guard(self->in_flight_hooks_);

    void** vt = ReadField<void**>(uobj, self->bridge_ ? self->bridge_->Reflection().Profile().uobj_vtable : 0);
    UeProcessEventFn orig = nullptr;
    bool slot_retired = false;
    const size_t n = self->hooked_count_.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i) {
        if (self->slots_[i].vtable == vt) {
            orig = self->slots_[i].original_pe;
            slot_retired = self->slots_[i].retired;
            break;
        }
    }
    if (!orig && self->bridge_) {
        orig = self->bridge_->Reflection().Symbols().process_event;
    }
    if (slot_retired || self->detaching_.load(std::memory_order_acquire) || !self->IsOnGameThreadFast()) {
        if (orig) orig(uobj, ufunc, params);
        return;
    }

    bool short_circuit = false;
    if (self->bridge_ && self->ctx_) {
        ScopedHookNsTimer timer(self->total_hook_ns_);
        try {
            short_circuit = self->bridge_->OnPreProcessEvent(uobj, ufunc, params, *self->ctx_);
        } catch (const std::exception& e) {
            LogHookExceptionThrottled("HookedClassProcessEvent::Pre", e.what());
            short_circuit = false;
        } catch (...) {
            LogHookExceptionThrottled("HookedClassProcessEvent::Pre", nullptr);
            short_circuit = false;
        }
    }
    if (!short_circuit && orig) {
        ScopedTlsDepth pe_guard(g_in_pe_hook_depth);
        orig(uobj, ufunc, params);
    }
    if (!short_circuit && self->bridge_ && self->ctx_) {
        ScopedHookNsTimer timer(self->total_hook_ns_);
        try {
            self->bridge_->OnPostProcessEvent(uobj, ufunc, params, *self->ctx_);
        } catch (const std::exception& e) {
            LogHookExceptionThrottled("HookedClassProcessEvent::Post", e.what());
        } catch (...) {
            LogHookExceptionThrottled("HookedClassProcessEvent::Post", nullptr);
        }
    }
}

thread_local int g_prehook_ppabp_depth = 0;

void SpfUe54ClassVTableHooker::RunPreHookNeedInitPpabp(void* uobj, void* incoming_mesh) {
    if (g_lifecycle_hook_depth > 0 || g_prehook_ppabp_depth > 0 || !bridge_ || !ctx_ || !uobj) return;
    if (detaching_.load(std::memory_order_acquire) || !IsOnGameThreadFast()) return;
    // Ultra-fast lock-free reject (~4 ns): if this component has NO saved override to restore,
    // immediately skip null assets and any USkinnedAsset* confirmed unmodded in our ABA-safe negative cache!
    // Eliminates 99.9% of city crowd NPCs BEFORE cache_mu_, runtime_mutex_, or Outer string allocations!
    if (!bridge_->HasSavedNeedInitForCompFast(uobj)) {
        if (!incoming_mesh || ShouldFastSkipPreHookAssetLockFree(incoming_mesh)) {
            prehook_fast_skips_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    // Secondary pre-lock gate: skips meshes without baked PPABP, need_init==true, or follower meshes.
    if (!bridge_->PreHookNeedsWorkFast(uobj, incoming_mesh)) {
        prehook_fast_skips_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    ScopedHookNsTimer timer(total_hook_ns_, &bind_hook_max_us_);
    ScopedTlsDepth prehook_guard(g_prehook_ppabp_depth);
    {
        std::unique_lock<std::recursive_mutex> rt_lock;
        if (ctx_->runtime_mutex) rt_lock = std::unique_lock<std::recursive_mutex>(*ctx_->runtime_mutex);
        if (bridge_->HasAnySavedNeedInitPpabpFast() ||
            ctx_->store.HasAuthorPhysicsLayers() || ctx_->store.HasPhysicsRules()) {
            ExprEvalContext env;
            env.game_in_cutscene = bridge_->IsInCutsceneCached();
            const EntitySource src = ClassifyEntitySourceFromOuter(
                bridge_->Reflection(), uobj, bridge_->GetCachedPlayerPawn());
            env.target_source = EntitySourceToString(src);
            bridge_->PreHookSyncNeedInitPpabp(uobj, incoming_mesh, ctx_->store, env);
        }
    }
}

void __fastcall SpfUe54ClassVTableHooker::HookedOnRegister(void* uobj) {
    SpfUe54ClassVTableHooker* self = g_active_vtable_hooker.load(std::memory_order_acquire);
    if (!self || !uobj) return;
    ScopedInFlightHook hook_guard(self->in_flight_hooks_);
    void** vt = ReadField<void**>(uobj, self->bridge_ ? self->bridge_->Reflection().Profile().uobj_vtable : 0);
    OnRegisterFn orig = nullptr;
    const size_t n = self->lifecycle_hooked_count_.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i) {
        if (self->lifecycle_slots_[i].vtable == vt) {
            orig = self->lifecycle_slots_[i].orig_on_register;
            break;
        }
    }
    if (self->detaching_.load(std::memory_order_acquire) || !self->IsOnGameThreadFast() ||
        (self->bridge_ && self->bridge_->HasInternalPeDepth())) {
        if (orig) orig(uobj);
        return;
    }
    // Pre-Hook: prepare bNeedInitPostProcessAnimInstance BEFORE UE's own OnRegister -> InitAnim(true)!
    try {
        if (self->bridge_) {
            const auto& prof = self->bridge_->Reflection().Profile();
            if (prof.skinned_mesh_asset != 0 && self->IsFastHotPtr(uobj, prof.skinned_mesh_asset + sizeof(void*))) {
                void* pre_asset = ReadField<void*>(uobj, prof.skinned_mesh_asset);
                self->RunPreHookNeedInitPpabp(uobj, pre_asset);
            }
        }
    } catch (const std::exception& e) {
        LogHookExceptionThrottled("HookedOnRegister::Pre", e.what());
    } catch (...) {
        LogHookExceptionThrottled("HookedOnRegister::Pre", nullptr);
    }
    if (orig) orig(uobj);

    if (g_lifecycle_hook_depth > 0 || !self->bridge_ || !self->ctx_ ||
        self->bridge_->HasInternalPeDepth() || self->detaching_.load(std::memory_order_acquire)) return;
    try {
        const auto& prof = self->bridge_->Reflection().Profile();
        if (prof.skinned_mesh_asset == 0) return;
        // Zero-lock fast skip for components without an assigned SkinnedAsset yet
        if (!self->IsFastHotPtr(uobj, prof.skinned_mesh_asset + sizeof(void*))) return;
        void* cur_asset = ReadField<void*>(uobj, prof.skinned_mesh_asset);
        if (!self->logged_first_on_register_.exchange(true, std::memory_order_relaxed)) {
            SpfLogger::Instance().Log(
                LogLevel::Info, "UE54",
                "First HookedOnRegister hit: comp=0x%p asset=0x%p", uobj, cur_asset);
        }
        if (!cur_asset) return;
        // Lock-free ~1.5-18ns fast-skip for 99.9% of unmodded combat/UI/NPC/weapon/hair meshes BEFORE runtime_mutex!
        if (!self->IsTrackedComponentFast(uobj) && self->ShouldFastSkipAssetLockFree(cur_asset)) {
            self->on_register_fast_skips_.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        self->on_register_events_.fetch_add(1, std::memory_order_relaxed);
        ScopedHookNsTimer timer(self->total_hook_ns_, &self->bind_hook_max_us_);
        ScopedTlsDepth lc_guard(g_lifecycle_hook_depth);
        {
            std::unique_lock<std::recursive_mutex> rt_lock;
            if (self->ctx_->runtime_mutex) rt_lock = std::unique_lock<std::recursive_mutex>(*self->ctx_->runtime_mutex);
            self->HandleLifecycleMeshBind(uobj, true, true);
        }
    } catch (const std::exception& e) {
        LogHookExceptionThrottled("HookedOnRegister::Post", e.what());
    } catch (...) {
        LogHookExceptionThrottled("HookedOnRegister::Post", nullptr);
    }
}

void __fastcall SpfUe54ClassVTableHooker::HookedOnUnregister(void* uobj) {
    SpfUe54ClassVTableHooker* self = g_active_vtable_hooker.load(std::memory_order_acquire);
    if (!self || !uobj) return;
    ScopedInFlightHook hook_guard(self->in_flight_hooks_);
    void** vt = ReadField<void**>(uobj, self->bridge_ ? self->bridge_->Reflection().Profile().uobj_vtable : 0);
    OnUnregisterFn orig = nullptr;
    const size_t n = self->lifecycle_hooked_count_.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i) {
        if (self->lifecycle_slots_[i].vtable == vt) {
            orig = self->lifecycle_slots_[i].orig_on_unregister;
            break;
        }
    }

    if (g_lifecycle_hook_depth == 0 && self->bridge_ && self->ctx_ &&
        !self->bridge_->HasInternalPeDepth() &&
        !self->detaching_.load(std::memory_order_acquire) && self->IsOnGameThreadFast()) {
        try {
            // Lock-free ~3ns fast-skip for 99.9% of unregistering non-tracked city meshes BEFORE runtime_mutex!
            if (!self->IsTrackedComponentFast(uobj) &&
                !self->bridge_->IsTrackedComponentFast(uobj) &&
                !self->bridge_->HasSavedNeedInitForCompFast(uobj) &&
                !self->bridge_->HasSavedSlotMaterialForCompFast(uobj)) {
                self->on_unregister_fast_skips_.fetch_add(1, std::memory_order_relaxed);
            } else {
                self->on_unregister_events_.fetch_add(1, std::memory_order_relaxed);
                ScopedHookNsTimer timer(self->total_hook_ns_, &self->bind_hook_max_us_);
                ScopedTlsDepth lc_guard(g_lifecycle_hook_depth);
                {
                    std::unique_lock<std::recursive_mutex> rt_lock;
                    if (self->ctx_->runtime_mutex) rt_lock = std::unique_lock<std::recursive_mutex>(*self->ctx_->runtime_mutex);
                    self->HandleLifecycleMeshUnbind(uobj);
                }
            }
        } catch (const std::exception& e) {
            LogHookExceptionThrottled("HookedOnUnregister", e.what());
        } catch (...) {
            LogHookExceptionThrottled("HookedOnUnregister", nullptr);
        }
    }

    if (orig) orig(uobj);
}

thread_local uint64_t g_lifecycle_bind_seq = 0;

void __fastcall SpfUe54ClassVTableHooker::HookedSetSkinnedAssetAndUpdate(void* uobj, void* new_mesh, bool b_reinit_pose) {
    SpfUe54ClassVTableHooker* self = g_active_vtable_hooker.load(std::memory_order_acquire);
    if (!self || !uobj) return;
    ScopedInFlightHook hook_guard(self->in_flight_hooks_);
    void** vt = ReadField<void**>(uobj, self->bridge_ ? self->bridge_->Reflection().Profile().uobj_vtable : 0);
    SetSkinnedAssetFn orig = nullptr;
    const size_t n = self->lifecycle_hooked_count_.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i) {
        if (self->lifecycle_slots_[i].vtable == vt) {
            orig = self->lifecycle_slots_[i].orig_set_skinned;
            break;
        }
    }
    if (self->detaching_.load(std::memory_order_acquire) || !self->IsOnGameThreadFast() ||
        (self->bridge_ && self->bridge_->HasInternalPeDepth())) {
        if (orig) orig(uobj, new_mesh, b_reinit_pose);
        return;
    }
    // Pre-Hook: unlock bNeedInitPostProcessAnimInstance for matched meshes (or restore false on pool recycle!)
    // BEFORE orig(...) invokes UE's single native InitAnim pass!
    try {
        self->RunPreHookNeedInitPpabp(uobj, new_mesh);
    } catch (const std::exception& e) {
        LogHookExceptionThrottled("HookedSetSkinnedAssetAndUpdate::Pre", e.what());
    } catch (...) {
        LogHookExceptionThrottled("HookedSetSkinnedAssetAndUpdate::Pre", nullptr);
    }
    if (orig) orig(uobj, new_mesh, b_reinit_pose);

    if (g_lifecycle_hook_depth > 0 || !self->bridge_ || !self->ctx_ ||
        self->bridge_->HasInternalPeDepth() || self->detaching_.load(std::memory_order_acquire)) return;
    try {
        if (!self->logged_first_set_skinned_.exchange(true, std::memory_order_relaxed)) {
            SpfLogger::Instance().Log(
                LogLevel::Info, "UE54",
                "First HookedSetSkinnedAssetAndUpdate hit: comp=0x%p new_mesh=0x%p", uobj, new_mesh);
        }
        ++g_lifecycle_bind_seq;
        // Lock-free ~4ns fast-skip for unmodded meshes & non-tracked null pool returns BEFORE runtime_mutex!
        if (!new_mesh) {
            if (!self->IsTrackedComponentFast(uobj) &&
                !self->bridge_->IsTrackedComponentFast(uobj) &&
                !self->bridge_->HasSavedNeedInitForCompFast(uobj)) {
                self->set_skinned_fast_skips_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        } else if (!self->IsTrackedComponentFast(uobj) && self->ShouldFastSkipAssetLockFree(new_mesh)) {
            self->set_skinned_fast_skips_.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        self->set_skinned_events_.fetch_add(1, std::memory_order_relaxed);
        ScopedHookNsTimer timer(self->total_hook_ns_, &self->bind_hook_max_us_);
        ScopedTlsDepth lc_guard(g_lifecycle_hook_depth);
        {
            std::unique_lock<std::recursive_mutex> rt_lock;
            if (self->ctx_->runtime_mutex) rt_lock = std::unique_lock<std::recursive_mutex>(*self->ctx_->runtime_mutex);
            if (!new_mesh) {
                self->HandleLifecycleMeshUnbind(uobj);
            } else {
                self->HandleLifecycleMeshBind(uobj, true, false);
            }
        }
    } catch (const std::exception& e) {
        LogHookExceptionThrottled("HookedSetSkinnedAssetAndUpdate::Post", e.what());
    } catch (...) {
        LogHookExceptionThrottled("HookedSetSkinnedAssetAndUpdate::Post", nullptr);
    }
}

void __fastcall SpfUe54ClassVTableHooker::HookedSetSkeletalMesh(void* uobj, void* new_mesh, bool b_reinit_pose) {
    SpfUe54ClassVTableHooker* self = g_active_vtable_hooker.load(std::memory_order_acquire);
    if (!self || !uobj) return;
    ScopedInFlightHook hook_guard(self->in_flight_hooks_);

    void** vt = ReadField<void**>(uobj, self->bridge_ ? self->bridge_->Reflection().Profile().uobj_vtable : 0);
    SetSkinnedAssetFn orig = nullptr;
    const size_t n = self->lifecycle_hooked_count_.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i) {
        if (self->lifecycle_slots_[i].vtable == vt) {
            orig = self->lifecycle_slots_[i].orig_set_skeletal;
            break;
        }
    }
    if (self->detaching_.load(std::memory_order_acquire) || !self->IsOnGameThreadFast() ||
        (self->bridge_ && self->bridge_->HasInternalPeDepth())) {
        if (orig) orig(uobj, new_mesh, b_reinit_pose);
        return;
    }
    try {
        self->RunPreHookNeedInitPpabp(uobj, new_mesh);
    } catch (const std::exception& e) {
        LogHookExceptionThrottled("HookedSetSkeletalMesh::Pre", e.what());
    } catch (...) {
        LogHookExceptionThrottled("HookedSetSkeletalMesh::Pre", nullptr);
    }
    const uint64_t seq_before = g_lifecycle_bind_seq;
    if (orig) orig(uobj, new_mesh, b_reinit_pose);

    // If UE's SetSkeletalMesh already forwarded to SetSkinnedAssetAndUpdate (hooked above), skip the duplicate bind!
    if (g_lifecycle_bind_seq != seq_before) return;
    if (g_lifecycle_hook_depth > 0 || !self->bridge_ || !self->ctx_ ||
        self->bridge_->HasInternalPeDepth() || self->detaching_.load(std::memory_order_acquire)) return;
    try {
        if (!self->logged_first_set_skeletal_.exchange(true, std::memory_order_relaxed)) {
            SpfLogger::Instance().Log(
                LogLevel::Info, "UE54",
                "First HookedSetSkeletalMesh hit: comp=0x%p new_mesh=0x%p", uobj, new_mesh);
        }
        ++g_lifecycle_bind_seq;
        // Lock-free ~4ns fast-skip for unmodded meshes & non-tracked null pool returns BEFORE runtime_mutex!
        if (!new_mesh) {
            if (!self->IsTrackedComponentFast(uobj) &&
                !self->bridge_->IsTrackedComponentFast(uobj) &&
                !self->bridge_->HasSavedNeedInitForCompFast(uobj)) {
                self->set_skinned_fast_skips_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        } else if (!self->IsTrackedComponentFast(uobj) && self->ShouldFastSkipAssetLockFree(new_mesh)) {
            self->set_skinned_fast_skips_.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        self->set_skinned_events_.fetch_add(1, std::memory_order_relaxed);
        ScopedHookNsTimer timer(self->total_hook_ns_, &self->bind_hook_max_us_);
        ScopedTlsDepth lc_guard(g_lifecycle_hook_depth);
        {
            std::unique_lock<std::recursive_mutex> rt_lock;
            if (self->ctx_->runtime_mutex) rt_lock = std::unique_lock<std::recursive_mutex>(*self->ctx_->runtime_mutex);
            if (!new_mesh) {
                self->HandleLifecycleMeshUnbind(uobj);
            } else {
                self->HandleLifecycleMeshBind(uobj, true, false);
            }
        }
    } catch (const std::exception& e) {
        LogHookExceptionThrottled("HookedSetSkeletalMesh::Post", e.what());
    } catch (...) {
        LogHookExceptionThrottled("HookedSetSkeletalMesh::Post", nullptr);
    }
}

void SpfUe54ClassVTableHooker::HandleLifecycleMeshBind(void* obj, bool force_reapply, bool allow_recent_debounce) {
    if (!obj || !bridge_ || !ctx_) return;
    const auto& prof = bridge_->Reflection().Profile();
    if (prof.skinned_mesh_asset == 0) return;

    const auto& refl = bridge_->Reflection();
    const uint64_t now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());

    void* cur_asset = nullptr;
    if (IsFastHotPtr(obj, prof.skinned_mesh_asset + sizeof(void*))) {
        cur_asset = ReadField<void*>(obj, prof.skinned_mesh_asset);
    }

    const UeComponentHandle ch = reinterpret_cast<UeComponentHandle>(obj);
    void* prev_tracked_asset = nullptr;
    if (auto it0 = tracked_comps_.find(ch); it0 != tracked_comps_.end()) {
        prev_tracked_asset = it0->second.last_skinned_asset;
    }
    // Pooled PlotActor / SPPresentalRole components reuse the exact same UObject* across different
    // characters: evict stale per-component material/MID/anim caches whenever the SkinnedAsset swaps!
    if (cur_asset != nullptr && prev_tracked_asset != nullptr && prev_tracked_asset != cur_asset) {
        bridge_->EvictComponentCaches(ch);
    }
    if (force_reapply) {
        // Debounce duplicate OnRegister within <50ms for the exact same component & asset ONLY if this
        // component has ALREADY completed an OnRegister() before (so SetSkeletalMesh -> first OnRegister
        // on a newly spawned/unregistered component is never dropped, while OnRegister -> SetSkinnedAsset
        // -> redundant OnRegister(<50ms) still debounces!).
        constexpr uint64_t kDuplicateBindDebounceMs = 50u;
        if (auto it = tracked_comps_.find(ch); it != tracked_comps_.end()) {
            const bool just_bound_same =
                allow_recent_debounce &&
                it->second.has_registered &&
                cur_asset != nullptr &&
                it->second.last_skinned_asset == cur_asset &&
                refl.ResolveWeak(it->second.comp_weak) == obj &&
                it->second.bound_time_ms != 0 &&
                now_ms >= it->second.bound_time_ms &&
                (now_ms - it->second.bound_time_ms) < kDuplicateBindDebounceMs;
            if (just_bound_same) return;
            it->second.last_skinned_asset = nullptr; // Force Frame-0 re-apply after OnRegister / SetSkinnedAssetAndUpdate!
        }
    }

    const auto hook_t0 = std::chrono::steady_clock::now();
    ExprEvalContext env;
    env.game_in_cutscene = bridge_->IsInCutsceneCached();
    const size_t prev_tracked = tracked_comps_.size();
    const bool bound = TryBindSingleComponentOnDemand(
        obj, *bridge_, active_cdos_, ctx_->ue_runtime, ctx_->store, env, now_ms);
    void* after_tracked_asset = nullptr;
    if (auto it1 = tracked_comps_.find(ch); it1 != tracked_comps_.end()) {
        after_tracked_asset = it1->second.last_skinned_asset;
        if (allow_recent_debounce) {
            it1->second.has_registered = true;
        }
    }
    // IMPORTANT: Check ONLY whether THIS component changed (NEVER global HasPendingPhysicsRetry()!),
    // otherwise unrelated props/weapons/VFX firing OnRegister would re-arm the 50ms timer infinitely!
    const bool global_tracked_changed = (tracked_comps_.size() != prev_tracked) ||
                                        (after_tracked_asset != prev_tracked_asset);
    if (bound || global_tracked_changed) {
        // Registration can run in the middle of a scene transition. The host
        // already schedules one post-bind check when either guard is pending.
        if (!calibration_wake_ && HasPendingNativeDetourCalibration()) {
            TryLateCalibrateNativeShowHooks(*bridge_, ctx_);
        }
        // If a Cutscene/Scenario mesh just appeared, refresh live cutscene context on-demand (0 Hz idle polling!)
        if (on_context_change_cb_ &&
            ClassifyEntitySourceFromOuter(refl, obj, bridge_->GetCachedPlayerPawn()) == EntitySource::Cutscene) {
            bool in_cut = false;
            void* pawn = nullptr;
            bridge_->QueryLiveGameContext(in_cut, pawn, false);
            on_context_change_cb_(in_cut);
        }
        if (on_lifecycle_change_cb_) {
            on_lifecycle_change_cb_();
        }
    }
    const auto hook_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - hook_t0).count();
    if (hook_us >= 2000) {
        static std::atomic<uint64_t> s_last_hook_warn_ms{0};
        uint64_t prev_ms = s_last_hook_warn_ms.load(std::memory_order_relaxed);
        if (now_ms >= prev_ms + 3000u && s_last_hook_warn_ms.compare_exchange_strong(prev_ms, now_ms)) {
            SpfLogger::Instance().Log(
                LogLevel::Warn, "PERF",
                "Slow UE lifecycle bind hook: %lldus (comp=0x%p tracked=%zu)",
                static_cast<long long>(hook_us), obj, tracked_comps_.size());
        }
    }
}

void SpfUe54ClassVTableHooker::HandleLifecycleMeshUnbind(void* obj) {
    if (!obj || !bridge_ || !ctx_) return;
    // Restore original bNeedInitPostProcessAnimInstance before UE OnUnregister / pool return (zero pool pollution!).
    bridge_->PreHookRestoreNeedInitPpabp(obj);
    const UeComponentHandle ch = reinterpret_cast<UeComponentHandle>(obj);
    bool removed = false;
    if (tracked_comps_.erase(ch) > 0) {
        // Inside UE OnUnregister / SetSkinnedAssetAndUpdate(nullptr): pass in_ue_lifecycle_hook=true
        // so we NEVER call re-entrant UE ProcessEvent (SetDisablePostProcessBlueprint / InitAnim) mid-teardown!
        RebuildTrackedBloom();
        ctx_->ue_runtime.OnComponentUnregistered(ch, true);
        bridge_->EvictComponentCaches(ch);
        removed = true;
    } else if (ctx_->ue_runtime.IsComponentTracked(ch)) {
        ctx_->ue_runtime.OnComponentUnregistered(ch, true);
        bridge_->EvictComponentCaches(ch);
        removed = true;
    }
    if (inspector_snapshot_comps_.erase(ch) > 0 && !removed) {
        bridge_->EvictComponentCaches(ch);
    }
    if (removed && on_lifecycle_change_cb_) {
        on_lifecycle_change_cb_();
    }
}

bool SpfUe54ClassVTableHooker::HookObjectVTable(
    void* uobj,
    SpfUe54LiveBridge* bridge,
    LiveBridgeContext* ctx,
    bool is_mesh_fallback) {
    std::lock_guard<std::mutex> plk(patch_mu_);
    if (detaching_.load(std::memory_order_acquire)) return false;
    if (!uobj || !bridge || !ctx) return false;
    const auto& prof = bridge->Reflection().Profile();
    if (!IsReadable(uobj, prof.uobj_vtable + sizeof(void*))) return false;
    void** vt = ReadField<void**>(uobj, prof.uobj_vtable);
    if (!vt || !IsReadable(&vt[prof.vtable_process_event], sizeof(void*))) return false;

    const size_t cur_n = hooked_count_.load(std::memory_order_acquire);
    for (size_t i = 0; i < cur_n; ++i) {
        if (slots_[i].vtable == vt) {
            if (!slots_[i].retired) return true; // Already actively hooked!
            if (slots_[i].chained_by_downstream) {
                // HookedClassProcessEvent is still chained underneath a sibling plugin's vtable hook:
                // reactivate in-place WITHOUT calling PatchSlot (prevents infinite recursion!).
                slots_[i].is_mesh_fallback = is_mesh_fallback;
                slots_[i].retired = false;
                return true;
            }
            void* pre_orig = vt[prof.vtable_process_event];
            if (pre_orig == reinterpret_cast<void*>(&HookedClassProcessEvent)) {
                slots_[i].retired = false;
                slots_[i].is_mesh_fallback = is_mesh_fallback;
                return true;
            }
            slots_[i].original_pe = reinterpret_cast<UeProcessEventFn>(pre_orig);
            slots_[i].is_mesh_fallback = is_mesh_fallback;
            slots_[i].retired = false;
            std::atomic_thread_fence(std::memory_order_release);
            if (!PatchSlot(vt, prof.vtable_process_event, reinterpret_cast<void*>(&HookedClassProcessEvent), nullptr)) {
                slots_[i].retired = true;
                return false;
            }
            return true;
        }
    }
    if (cur_n >= kMaxHookedVTables) return false;

    bridge_ = bridge;
    ctx_ = ctx;
    g_active_vtable_hooker.store(this, std::memory_order_release);

    // Publish slot metadata & original pointer BEFORE patching the live vtable so a concurrent
    // GameThread ProcessEvent call NEVER observes orig == nullptr!
    void* pre_orig = vt[prof.vtable_process_event];
    if (pre_orig == reinterpret_cast<void*>(&HookedClassProcessEvent)) return true;
    slots_[cur_n] = {vt, prof.vtable_process_event, reinterpret_cast<UeProcessEventFn>(pre_orig), is_mesh_fallback, false, false};
    hooked_count_.store(cur_n + 1, std::memory_order_release);

    void* orig = nullptr;
    if (!PatchSlot(vt, prof.vtable_process_event, reinterpret_cast<void*>(&HookedClassProcessEvent), &orig)) {
        slots_[cur_n].vtable = nullptr;
        slots_[cur_n].is_mesh_fallback = false;
        return false;
    }
    if (orig && orig != pre_orig && orig != reinterpret_cast<void*>(&HookedClassProcessEvent)) {
        slots_[cur_n].original_pe = reinterpret_cast<UeProcessEventFn>(orig);
    }
    return true;
}

void SpfUe54ClassVTableHooker::UnhookMeshMaterialProcessEventVTables() {
    // NEVER compact slots_[] in place while lock-free HookedClassProcessEvent readers traverse it:
    // restore original vtable entries ONLY when SPF is still the top-most hook (preserves sibling plugins
    // like EFF/UE4SS that chained on top of SPF); retired=true makes HookedClassProcessEvent a pure passthrough!
    const size_t n = hooked_count_.load(std::memory_order_acquire);
    size_t removed = 0;
    size_t remaining = 0;
    for (size_t i = 0; i < n; ++i) {
        if (slots_[i].is_mesh_fallback && !slots_[i].retired && slots_[i].vtable && slots_[i].original_pe) {
            slots_[i].is_mesh_fallback = false;
            slots_[i].retired = true;
            if (IsReadable(&slots_[i].vtable[slots_[i].index], sizeof(void*)) &&
                slots_[i].vtable[slots_[i].index] == reinterpret_cast<void*>(&HookedClassProcessEvent)) {
                PatchSlot(slots_[i].vtable, slots_[i].index, reinterpret_cast<void*>(slots_[i].original_pe), nullptr);
                slots_[i].chained_by_downstream = false;
            } else {
                slots_[i].chained_by_downstream = true;
            }
            ++removed;
        } else if (!slots_[i].retired && slots_[i].vtable && slots_[i].original_pe) {
            ++remaining;
        }
    }
    if (removed > 0) {
        SpfLogger::Instance().Log(
            LogLevel::Info, "UE54",
            "Retired %zu temporary mesh ProcessEvent vtable hooks (native C++ detour + UFunction::Func active; remaining PE hooks=%zu)",
            removed, remaining);
    }
}

void SpfUe54ClassVTableHooker::EnsureUmgControlHooks(SpfUe54LiveBridge& bridge) {
    if (umg_controls_hooked_ || !ctx_) return;
    void* umg_cdos[] = {active_cdos_.button_cdo, active_cdos_.slider_cdo, active_cdos_.checkbox_cdo};
    for (void* cdo : umg_cdos) {
        if (cdo) HookObjectVTable(cdo, &bridge, ctx_, false);
    }
    umg_controls_hooked_ = true;
}

bool SpfUe54ClassVTableHooker::HookLifecycleVTable(
    void* uobj,
    const Ue54DiscoveredCdos& cdos,
    SpfUe54LiveBridge* bridge,
    LiveBridgeContext* ctx) {
    std::lock_guard<std::mutex> plk(patch_mu_);
    if (detaching_.load(std::memory_order_acquire)) return false;
    if (!uobj || !bridge || !ctx) return false;
    if (cdos.vtable_on_register == UINT32_MAX &&
        cdos.vtable_on_unregister == UINT32_MAX &&
        cdos.vtable_set_skinned_asset_and_update == UINT32_MAX) {
        return false;
    }
    const auto& prof = bridge->Reflection().Profile();
    if (!IsReadable(uobj, prof.uobj_vtable + sizeof(void*))) return false;
    void** vt = ReadField<void**>(uobj, prof.uobj_vtable);
    if (!vt) return false;

    const size_t cur_n = lifecycle_hooked_count_.load(std::memory_order_acquire);
    for (size_t i = 0; i < cur_n; ++i) {
        if (lifecycle_slots_[i].vtable == vt) return true; // Already hooked!
    }
    if (cur_n >= kMaxLifecycleVTables) return false;

    bridge_ = bridge;
    ctx_ = ctx;
    g_active_vtable_hooker.store(this, std::memory_order_release);

    LifecycleVTableSlot entry{};
    entry.vtable = vt;
    bool has_candidate = false;

    // Pre-populate original function pointers and publish slot BEFORE patching live vtable entries,
    // guaranteeing GameThread NEVER drops UE OnRegister/OnUnregister/SetSkinnedAsset calls!
    if (cdos.vtable_on_register != UINT32_MAX && IsReadable(&vt[cdos.vtable_on_register], sizeof(void*))) {
        entry.on_register_idx = cdos.vtable_on_register;
        entry.orig_on_register = reinterpret_cast<OnRegisterFn>(vt[cdos.vtable_on_register]);
        has_candidate = true;
    }
    if (cdos.vtable_on_unregister != UINT32_MAX && IsReadable(&vt[cdos.vtable_on_unregister], sizeof(void*))) {
        entry.on_unregister_idx = cdos.vtable_on_unregister;
        entry.orig_on_unregister = reinterpret_cast<OnUnregisterFn>(vt[cdos.vtable_on_unregister]);
        has_candidate = true;
    }
    if (cdos.vtable_set_skinned_asset_and_update != UINT32_MAX &&
        IsReadable(&vt[cdos.vtable_set_skinned_asset_and_update], sizeof(void*))) {
        entry.set_skinned_idx = cdos.vtable_set_skinned_asset_and_update;
        entry.orig_set_skinned = reinterpret_cast<SetSkinnedAssetFn>(vt[cdos.vtable_set_skinned_asset_and_update]);
        has_candidate = true;
    }
    if (cdos.vtable_set_skeletal_mesh != UINT32_MAX &&
        cdos.vtable_set_skeletal_mesh != cdos.vtable_set_skinned_asset_and_update &&
        IsReadable(&vt[cdos.vtable_set_skeletal_mesh], sizeof(void*))) {
        entry.set_skeletal_idx = cdos.vtable_set_skeletal_mesh;
        entry.orig_set_skeletal = reinterpret_cast<SetSkinnedAssetFn>(vt[cdos.vtable_set_skeletal_mesh]);
        has_candidate = true;
    }
    if (!has_candidate) return false;

    lifecycle_slots_[cur_n] = entry;
    lifecycle_hooked_count_.store(cur_n + 1, std::memory_order_release);

    bool any_patched = false;
    if (entry.on_register_idx != UINT32_MAX) {
        void* orig = nullptr;
        if (PatchSlot(vt, entry.on_register_idx, reinterpret_cast<void*>(&HookedOnRegister), &orig)) {
            any_patched = true;
        } else {
            lifecycle_slots_[cur_n].on_register_idx = UINT32_MAX;
            lifecycle_slots_[cur_n].orig_on_register = nullptr;
        }
    }
    if (entry.on_unregister_idx != UINT32_MAX) {
        void* orig = nullptr;
        if (PatchSlot(vt, entry.on_unregister_idx, reinterpret_cast<void*>(&HookedOnUnregister), &orig)) {
            any_patched = true;
        } else {
            lifecycle_slots_[cur_n].on_unregister_idx = UINT32_MAX;
            lifecycle_slots_[cur_n].orig_on_unregister = nullptr;
        }
    }
    if (entry.set_skinned_idx != UINT32_MAX) {
        void* orig = nullptr;
        if (PatchSlot(vt, entry.set_skinned_idx, reinterpret_cast<void*>(&HookedSetSkinnedAssetAndUpdate), &orig)) {
            any_patched = true;
        } else {
            lifecycle_slots_[cur_n].set_skinned_idx = UINT32_MAX;
            lifecycle_slots_[cur_n].orig_set_skinned = nullptr;
        }
    }
    if (entry.set_skeletal_idx != UINT32_MAX) {
        void* orig = nullptr;
        if (PatchSlot(vt, entry.set_skeletal_idx, reinterpret_cast<void*>(&HookedSetSkeletalMesh), &orig)) {
            any_patched = true;
        } else {
            lifecycle_slots_[cur_n].set_skeletal_idx = UINT32_MAX;
            lifecycle_slots_[cur_n].orig_set_skeletal = nullptr;
        }
    }
    if (!any_patched) {
        lifecycle_slots_[cur_n].vtable = nullptr;
        return false;
    }
    RefreshFullLifecycleFlag();
    return true;
}

void SpfUe54ClassVTableHooker::CallStepFrame(void* stack, void* stack_obj, void* dest) const {
    if (active_cdos_.fframe_step_fn) {
        active_cdos_.fframe_step_fn(stack, stack_obj, dest);
        return;
    }
    if (active_cdos_.gnatives_table) {
        auto** code_slot = reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(stack) + 0x20);
        const uint8_t op = *(*code_slot)++;
        active_cdos_.gnatives_table[op](stack_obj, stack, dest);
    }
}

void SpfUe54ClassVTableHooker::DispatchHookedUFunctionExec(
    size_t slot_idx,
    void* context,
    void* stack,
    void* result) {
    SpfUe54ClassVTableHooker* self = g_active_vtable_hooker.load(std::memory_order_acquire);
    if (!self || slot_idx >= self->ufunc_hooked_count_.load(std::memory_order_acquire)) {
        if (slot_idx < g_retained_ufunc_origs.size()) {
            if (auto orig = g_retained_ufunc_origs[slot_idx].load(std::memory_order_acquire)) {
                orig(context, stack, result);
            }
        }
        return;
    }
    ScopedInFlightHook hook_guard(self->in_flight_hooks_);
    const auto& slot = self->ufunc_slots_[slot_idx];
    if (!slot.ufunc || self->detaching_.load(std::memory_order_acquire) || !self->IsOnGameThreadFast()) {
        if (slot.orig_func) slot.orig_func(context, stack, result);
        return;
    }

    // Pure event-driven UMG widget creation/mount notification for Frame-0 Hide UID (0 polling, 0 FFrame::Step!)
    // Lock-free 1ns fast-skip when Hide UID is OFF, plus lock-free UClass* pre-filter BEFORE runtime_mutex!
    if (slot.kind == UFuncHookKind::WidgetCreateNotify || slot.kind == UFuncHookKind::WidgetViewportNotify) {
        if (slot.orig_func) {
            slot.orig_func(context, stack, result);
        }
        if (!self->bridge_ || !self->ctx_ || !self->bridge_->IsHideUidActiveFast() ||
            g_ufunc_exec_depth > 0 || self->bridge_->HasInternalPeDepth()) {
            return;
        }
        try {
            void* target_widget = nullptr;
            if (slot.kind == UFuncHookKind::WidgetCreateNotify) {
                if (result && self->IsFastHotPtr(result, sizeof(void*))) {
                    target_widget = *reinterpret_cast<void* const*>(result);
                }
            } else {
                target_widget = context;
            }
            // NEVER trigger a full GUObjectArray sweep inside Create() when result is null or widget creation failed!
            if (!target_widget || !self->IsFastHotPtr(target_widget, sizeof(void*))) {
                return;
            }
            // Lock-free ~3ns fast-skip for non-UID widget classes already verified to have no UID sub-widgets!
            if (self->bridge_->IsNonUidWidgetClassFast(target_widget)) {
                self->ufunc_fast_skips_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            ScopedHookNsTimer timer(self->total_hook_ns_, &self->ufunc_exec_max_us_);
            {
                ScopedTlsDepth uf_guard(g_ufunc_exec_depth);
                std::unique_lock<std::recursive_mutex> rt_lock;
                if (self->ctx_->runtime_mutex) rt_lock = std::unique_lock<std::recursive_mutex>(*self->ctx_->runtime_mutex);
                const bool matched = self->bridge_->InspectWidgetTreeForHideUid(target_widget);
                if (matched && self->on_uid_widget_matched_cb_) {
                    self->on_uid_widget_matched_cb_();
                }
            }
            const uint64_t uid_us = timer.StopAndGetUs();
            if (uid_us >= 2000u) {
                const uint64_t cur_ms = GetTickCount64();
                static std::atomic<uint64_t> s_last_uid_warn_ms{0};
                uint64_t prev_ms = s_last_uid_warn_ms.load(std::memory_order_relaxed);
                if (cur_ms >= prev_ms + 3000u && s_last_uid_warn_ms.compare_exchange_strong(prev_ms, cur_ms)) {
                    SpfLogger::Instance().Log(
                        LogLevel::Warn, "PERF",
                        "Slow UE WidgetNotify hook: %lluus (kind=%u)",
                        static_cast<unsigned long long>(uid_us), static_cast<unsigned>(slot.kind));
                }
            }
        } catch (const std::exception& e) {
            LogHookExceptionThrottled("DispatchHookedUFunctionExec::WidgetNotify", e.what());
        } catch (...) {
            LogHookExceptionThrottled("DispatchHookedUFunctionExec::WidgetNotify", nullptr);
        }
        return;
    }

    // Pure event-driven PlayerController camera/pawn transition notification (0 polling, 0 FFrame::Step!)
    if (slot.kind == UFuncHookKind::ContextNotify || slot.kind == UFuncHookKind::ContextNotifyView) {
        if (slot.orig_func) {
            slot.orig_func(context, stack, result);
        }
        if (!self->bridge_ || !self->ctx_ || g_ufunc_exec_depth > 0 || self->bridge_->HasInternalPeDepth()) {
            return;
        }
        try {
            const uint64_t cur_ms = GetTickCount64();
            ScopedHookNsTimer timer(self->total_hook_ns_, &self->ctx_notify_max_us_);
            {
                ScopedTlsDepth uf_guard(g_ufunc_exec_depth);
                std::unique_lock<std::recursive_mutex> rt_lock;
                if (self->ctx_->runtime_mutex) rt_lock = std::unique_lock<std::recursive_mutex>(*self->ctx_->runtime_mutex);
                self->context_notify_hits_.fetch_add(1, std::memory_order_relaxed);
                bool in_cut = false;
                void* pawn = nullptr;
                // Only prune tracked_comps_ on PC/map change (ABA-safe weak handle comparison!).
                if (context && self->bridge_->Reflection().ResolveWeak(self->last_ctx_pruned_pc_weak_) != context) {
                    self->last_ctx_pruned_pc_weak_ = self->bridge_->Reflection().MakeWeak(context);
                    self->PruneDeadTrackedComponents(*self->bridge_, self->ctx_->ue_runtime, true);
                }
                // context IS the live APlayerController* firing ClientRestart/AcknowledgePossession/ClientSetViewTarget:
                // feed it directly so QueryLiveGameContext resolves in O(1) (~10ns) with ZERO 488k GUObjectArray scan!
                self->bridge_->NotifyLivePlayerController(context);
                self->bridge_->QueryLiveGameContext(in_cut, pawn, true);
                const bool pawn_changed = self->bridge_->ConsumePlayerPawnChanged();
                if (pawn_changed) {
                    self->RefreshPlayerPawnOwnership(*self->bridge_, self->ctx_->ue_runtime);
                }
                if (self->on_context_change_cb_) {
                    self->on_context_change_cb_(in_cut);
                }
                if (pawn_changed && self->on_lifecycle_change_cb_) {
                    self->on_lifecycle_change_cb_();
                }
            }
            const uint64_t ctx_us = timer.StopAndGetUs();
            if (ctx_us >= 2000u) {
                static std::atomic<uint64_t> s_last_ctx_warn_ms{0};
                uint64_t prev_ms = s_last_ctx_warn_ms.load(std::memory_order_relaxed);
                if (cur_ms >= prev_ms + 3000u && s_last_ctx_warn_ms.compare_exchange_strong(prev_ms, cur_ms)) {
                    SpfLogger::Instance().Log(
                        LogLevel::Warn, "PERF",
                        "Slow UE ContextNotify hook: %lluus (tracked=%zu)",
                        static_cast<unsigned long long>(ctx_us), self->tracked_comps_.size());
                }
            }
        } catch (const std::exception& e) {
            LogHookExceptionThrottled("DispatchHookedUFunctionExec::ContextNotify", e.what());
        } catch (...) {
            LogHookExceptionThrottled("DispatchHookedUFunctionExec::ContextNotify", nullptr);
        }
        return;
    }

    // Fast Single-Source-of-Truth path: when the underlying native C++ detour is verified active,
    // UE's own exec* unpacks Stack and enters our C++ Detour directly with 0 extra overhead!
    const bool routed_to_native_detour =
        (slot.kind == UFuncHookKind::ShowSectionTag && self->HasNativeShowMaterialSectionHook()) ||
        (slot.kind == UFuncHookKind::ShowAllTag && self->HasNativeShowAllSectionsHook());
    if (routed_to_native_detour) {
        if (slot.orig_func) {
            slot.orig_func(context, stack, result);
        }
        return;
    }

    // Lock-free ~2ns fast-skip for non-tracked components AND tracked mods without [PhysicsLayer*]/[AnimVar*]
    // BEFORE FFrame::Step, cache_mu_, or runtime_mutex_!
    if (slot.kind == UFuncHookKind::AnimPpObserve) {
        const bool hooker_tracked = self->IsTrackedComponentFast(context);
        const bool needs_observe =
            self->IsAnimPpWatchedFast(context) ||
            (!hooker_tracked && self->bridge_ && self->bridge_->IsTrackedComponentFast(context));
        if (!self->bridge_ || !self->ctx_ || !needs_observe) {
            if (slot.orig_func) slot.orig_func(context, stack, result);
            self->ufunc_fast_skips_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    } else if (slot.kind == UFuncHookKind::MeshMatObserve) {
        if (!self->bridge_ || !self->ctx_ ||
            (!self->bridge_->HasSavedSlotMaterialForCompFast(context) &&
             !self->bridge_->HasMorphCompatForCompFast(context))) {
            if (slot.orig_func) slot.orig_func(context, stack, result);
            self->ufunc_fast_skips_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }

    const bool is_bfl_api = (slot.kind == UFuncHookKind::BflApiShortCircuit);
    // FFrame layout (UE 5.4 Win64): FOutputDevice(0x10) + Node(0x10) + Object(0x18) + Code(0x20) + Locals(0x28)
    uint8_t* code = stack ? ReadField<uint8_t*>(stack, 0x20) : nullptr;
    void* locals = stack ? ReadField<void*>(stack, 0x28) : nullptr;

    // Path A: ProcessEvent call (Code == nullptr)
    if (!code) {
        if (!self->bridge_ || !self->ctx_ || g_in_pe_hook_depth > 0 || self->bridge_->HasInternalPeDepth()) {
            if (slot.orig_func && !is_bfl_api) slot.orig_func(context, stack, result);
            return;
        }
        self->ufunc_exec_hits_.fetch_add(1, std::memory_order_relaxed);
        bool sc = false;
        uint64_t spf_us = 0;
        {
            ScopedHookNsTimer timer(self->total_hook_ns_, &self->ufunc_exec_max_us_);
            try {
                sc = self->bridge_->OnPreProcessEvent(context, slot.ufunc, locals, *self->ctx_);
            } catch (const std::exception& e) {
                LogHookExceptionThrottled("DispatchHookedUFunctionExec::PathA::Pre", e.what());
                sc = false;
            } catch (...) {
                LogHookExceptionThrottled("DispatchHookedUFunctionExec::PathA::Pre", nullptr);
                sc = false;
            }
            spf_us += timer.StopAndGetUs();
        }
        if (!sc && !is_bfl_api && slot.orig_func) {
            {
                ScopedTlsDepth pe_guard(g_in_pe_hook_depth);
                slot.orig_func(context, stack, result);
            }
            ScopedHookNsTimer post_timer(self->total_hook_ns_, &self->ufunc_exec_max_us_);
            try {
                self->bridge_->OnPostProcessEvent(context, slot.ufunc, locals, *self->ctx_);
            } catch (const std::exception& e) {
                LogHookExceptionThrottled("DispatchHookedUFunctionExec::PathA::Post", e.what());
            } catch (...) {
                LogHookExceptionThrottled("DispatchHookedUFunctionExec::PathA::Post", nullptr);
            }
            spf_us += post_timer.StopAndGetUs();
        }
        if (spf_us >= 2000u) {
            const uint64_t cur_ms = GetTickCount64();
            static std::atomic<uint64_t> s_last_ufa_warn_ms{0};
            uint64_t prev_ms = s_last_ufa_warn_ms.load(std::memory_order_relaxed);
            if (cur_ms >= prev_ms + 3000u && s_last_ufa_warn_ms.compare_exchange_strong(prev_ms, cur_ms)) {
                SpfLogger::Instance().Log(
                    LogLevel::Warn, "PERF",
                    "Slow UE UFunction::Func hook (PathA): %lluus (kind=%u)",
                    static_cast<unsigned long long>(spf_us), static_cast<unsigned>(slot.kind));
            }
        }
        return;
    }

    // Path B: Blueprint VM EX_FinalFunction / EX_VirtualFunction call (Code != nullptr — bypasses ProcessEvent!)
    if (!self->bridge_ || !self->ctx_ || !self->HasScriptStepHook()) {
        if (slot.orig_func && !is_bfl_api) slot.orig_func(context, stack, result);
        return;
    }

    const bool reentrant_call = (g_ufunc_exec_depth > 0);
    if (reentrant_call && !is_bfl_api) {
        if (slot.orig_func) slot.orig_func(context, stack, result);
        return;
    }

    uint64_t spf_us = 0;
    std::shared_ptr<const std::vector<ReflectedParamInfo>> params_ptr;
    uint32_t buf_size = 0;
    const ReflectedParamInfo* ret_param = nullptr;
    {
        ScopedHookNsTimer prep_timer(self->total_hook_ns_, &self->ufunc_exec_max_us_);
        try {
            params_ptr = self->bridge_->GetCachedFuncParams(slot.ufunc);
            if (params_ptr) {
                buf_size = self->bridge_->Reflection().GetFunctionParmsSize(slot.ufunc);
                for (const auto& p : *params_ptr) {
                    if (p.is_return_param) ret_param = &p;
                    const uint32_t end = p.offset + static_cast<uint32_t>(std::max(1, p.element_size));
                    if (end > buf_size) buf_size = end;
                }
            }
        } catch (const std::exception& e) {
            LogHookExceptionThrottled("DispatchHookedUFunctionExec::PathB::Prep", e.what());
            params_ptr.reset();
        } catch (...) {
            LogHookExceptionThrottled("DispatchHookedUFunctionExec::PathB::Prep", nullptr);
            params_ptr.reset();
        }
        spf_us += prep_timer.StopAndGetUs();
    }
    if (!params_ptr || buf_size > 4096u) {
        if (slot.orig_func && !is_bfl_api) slot.orig_func(context, stack, result);
        return;
    }
    const auto& params = *params_ptr;

    self->ufunc_exec_hits_.fetch_add(1, std::memory_order_relaxed);
    {
        ScopedTlsDepth uf_guard(g_ufunc_exec_depth);

        alignas(16) uint8_t stack_buf[256]{};
        std::vector<uint8_t> heap_buf;
        uint8_t* params_buf = stack_buf;
        size_t params_buf_cap = sizeof(stack_buf);
        if (buf_size > sizeof(stack_buf)) {
            heap_buf.assign(buf_size, 0u);
            params_buf = heap_buf.data();
            params_buf_cap = heap_buf.size();
        }

        void* stack_obj = ReadField<void*>(stack, 0x18); // FFrame::Object
        for (const auto& p : params) {
            if (p.is_return_param) continue;
            if (p.is_bool) {
                // UE 5.4 P_GET_UBOOL steps into a 4-byte uint32 temporary (EX_True/EX_False writes 4 bytes!)
                uint32_t b32 = 0;
                self->CallStepFrame(stack, stack_obj, &b32);
                Ue54ReflectionReader::WriteBoolParam(params_buf, p, b32 != 0);
            } else {
                self->CallStepFrame(stack, stack_obj, params_buf + p.offset);
            }
        }
        // P_FINISH: ALWAYS consume EX_EndFunctionParms opcode byte (critical for Blueprint VM integrity!)
        auto** code_slot = reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(stack) + 0x20);
        if (*code_slot) ++(*code_slot);

        // Ensure any heap-allocated FString::Data stepped by FFrame::Step is released cleanly on exit.
        const auto free_stepped_fstrings = [&]() {
            auto fmem_realloc = self->bridge_->Reflection().Symbols().fmemory_realloc;
            if (!fmem_realloc) return;
            for (const auto& p : params) {
                if (p.is_return_param) continue;
                if (p.kind == ReflectedParamKind::String && p.offset + 16u <= params_buf_cap) {
                    void* sdata = nullptr;
                    std::memcpy(&sdata, params_buf + p.offset, sizeof(sdata));
                    if (sdata) {
                        fmem_realloc(sdata, 0, 0);
                        std::memset(params_buf + p.offset, 0, 16u);
                    }
                }
            }
        };

        if (!reentrant_call) {
            bool short_circuit = false;
            {
                ScopedHookNsTimer pre_timer(self->total_hook_ns_, &self->ufunc_exec_max_us_);
                try {
                    short_circuit = self->bridge_->OnPreProcessEvent(context, slot.ufunc, params_buf, *self->ctx_);
                } catch (const std::exception& e) {
                    LogHookExceptionThrottled("DispatchHookedUFunctionExec::PathB::Pre", e.what());
                    short_circuit = false;
                } catch (...) {
                    LogHookExceptionThrottled("DispatchHookedUFunctionExec::PathB::Pre", nullptr);
                    short_circuit = false;
                }
                spf_us += pre_timer.StopAndGetUs();
            }
            if (!short_circuit && !is_bfl_api) {
                // Keep UE engine execution OUTSIDE SPF hook timer!
                self->bridge_->InvokeOriginalProcessEventDirect(context, slot.ufunc, params_buf);
                ScopedHookNsTimer post_timer(self->total_hook_ns_, &self->ufunc_exec_max_us_);
                try {
                    self->bridge_->OnPostProcessEvent(context, slot.ufunc, params_buf, *self->ctx_);
                } catch (const std::exception& e) {
                    LogHookExceptionThrottled("DispatchHookedUFunctionExec::PathB::Post", e.what());
                } catch (...) {
                    LogHookExceptionThrottled("DispatchHookedUFunctionExec::PathB::Post", nullptr);
                }
                spf_us += post_timer.StopAndGetUs();
            }
            if (result && ret_param && ret_param->element_size > 0 &&
                ret_param->offset + static_cast<uint32_t>(ret_param->element_size) <= params_buf_cap) {
                std::memcpy(result, params_buf + ret_param->offset, static_cast<size_t>(ret_param->element_size));
            }
        }
        free_stepped_fstrings();
    }
    if (spf_us >= 2000u) {
        const uint64_t cur_ms = GetTickCount64();
        static std::atomic<uint64_t> s_last_uf_warn_ms{0};
        uint64_t prev_ms = s_last_uf_warn_ms.load(std::memory_order_relaxed);
        if (cur_ms >= prev_ms + 3000u && s_last_uf_warn_ms.compare_exchange_strong(prev_ms, cur_ms)) {
            SpfLogger::Instance().Log(
                LogLevel::Warn, "PERF",
                "Slow UE UFunction::Func hook (PathB): %lluus (kind=%u)",
                static_cast<unsigned long long>(spf_us), static_cast<unsigned>(slot.kind));
        }
    }
}

bool SpfUe54ClassVTableHooker::HookUFunctionExec(void* ufunc, bool force_native_flag, UFuncHookKind kind) {
    std::lock_guard<std::mutex> plk(patch_mu_);
    if (detaching_.load(std::memory_order_acquire)) return false;
    if (!ufunc || !bridge_) return false;
    const auto& prof = bridge_->Reflection().Profile();
    if (!IsReadable(ufunc, prof.ufunc_native_ptr + sizeof(void*))) return false;

    const size_t cur_n = ufunc_hooked_count_.load(std::memory_order_acquire);
    for (size_t i = 0; i < cur_n; ++i) {
        if (ufunc_slots_[i].ufunc == ufunc) return true;
    }
    if (cur_n >= kMaxHookedUFuncs) return false;

    static constexpr std::array<UeNativeFuncPtr, kMaxHookedUFuncs> kTrampolines = {
        &HookedUFunctionExecSlot<0>,  &HookedUFunctionExecSlot<1>,  &HookedUFunctionExecSlot<2>,  &HookedUFunctionExecSlot<3>,
        &HookedUFunctionExecSlot<4>,  &HookedUFunctionExecSlot<5>,  &HookedUFunctionExecSlot<6>,  &HookedUFunctionExecSlot<7>,
        &HookedUFunctionExecSlot<8>,  &HookedUFunctionExecSlot<9>,  &HookedUFunctionExecSlot<10>, &HookedUFunctionExecSlot<11>,
        &HookedUFunctionExecSlot<12>, &HookedUFunctionExecSlot<13>, &HookedUFunctionExecSlot<14>, &HookedUFunctionExecSlot<15>,
        &HookedUFunctionExecSlot<16>, &HookedUFunctionExecSlot<17>, &HookedUFunctionExecSlot<18>, &HookedUFunctionExecSlot<19>,
        &HookedUFunctionExecSlot<20>, &HookedUFunctionExecSlot<21>, &HookedUFunctionExecSlot<22>, &HookedUFunctionExecSlot<23>,
        &HookedUFunctionExecSlot<24>, &HookedUFunctionExecSlot<25>, &HookedUFunctionExecSlot<26>, &HookedUFunctionExecSlot<27>,
        &HookedUFunctionExecSlot<28>, &HookedUFunctionExecSlot<29>, &HookedUFunctionExecSlot<30>, &HookedUFunctionExecSlot<31>,
    };

    HookedUFuncSlot entry{};
    entry.ufunc = ufunc;
    entry.ufunc_weak = bridge_->Reflection().MakeWeak(ufunc);
    entry.kind = kind;
    entry.orig_flags = ReadField<uint32_t>(ufunc, prof.ufunc_flags);
    entry.orig_func = ReadField<UeNativeFuncPtr>(ufunc, prof.ufunc_native_ptr);
    entry.trampoline_fn = kTrampolines[cur_n];
    if (force_native_flag && (entry.orig_flags & 0x00000400u) == 0) {
        auto* flags_ptr = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(ufunc) + prof.ufunc_flags);
        *flags_ptr = entry.orig_flags | 0x00000400u; // FUNC_Native so Blueprint VM dispatches directly to UFunction::Func!
        entry.modified_flags = true;
    }

    // Publish slot metadata BEFORE swapping UFunction::Func pointer so concurrent callers always see valid entry!
    ufunc_slots_[cur_n] = entry;
    g_retained_ufunc_origs[cur_n].store(entry.orig_func, std::memory_order_release);
    ufunc_hooked_count_.store(cur_n + 1, std::memory_order_release);
    auto* func_slot = reinterpret_cast<void* volatile*>(static_cast<uint8_t*>(ufunc) + prof.ufunc_native_ptr);
    InterlockedExchangePointer(func_slot, reinterpret_cast<void*>(kTrampolines[cur_n]));
    return true;
}

void SpfUe54ClassVTableHooker::UnhookUFunctionExecByKind(UFuncHookKind kind) {
    if (!bridge_) return;
    const auto& prof = bridge_->Reflection().Profile();
    const size_t un = ufunc_hooked_count_.load(std::memory_order_acquire);
    size_t retired = 0;
    for (size_t i = 0; i < un; ++i) {
        auto& us = ufunc_slots_[i];
        if (us.ufunc && us.kind == kind) {
            bool restored_slot = false;
            if (us.orig_func && us.trampoline_fn) {
                auto* func_slot = reinterpret_cast<void* volatile*>(
                    static_cast<uint8_t*>(us.ufunc) + prof.ufunc_native_ptr);
                // Only swap back when SPF's trampoline is still top-most (preserves UE4SS/sibling plugin chains!).
                restored_slot = (InterlockedCompareExchangePointer(
                                     func_slot,
                                     reinterpret_cast<void*>(us.orig_func),
                                     reinterpret_cast<void*>(us.trampoline_fn)) ==
                                 reinterpret_cast<void*>(us.trampoline_fn));
            }
            if (restored_slot && us.modified_flags) {
                auto* flags_ptr = reinterpret_cast<uint32_t*>(
                    static_cast<uint8_t*>(us.ufunc) + prof.ufunc_flags);
                *flags_ptr = us.orig_flags;
            }
            us.ufunc = nullptr; // Keep orig_func intact so any in-flight or chained caller forwards safely!
            ++retired;
        }
    }
    if (retired > 0) {
        SpfLogger::Instance().Log(
            LogLevel::Info, "UE54",
            "Retired %zu redundant UFunction::Func wrapper(s) (kind=%u; native C++ detour active)",
            retired, static_cast<unsigned>(kind));
    }
}

size_t SpfUe54ClassVTableHooker::HookBflSpfApiUFunctions(void* bfl_cdo, SpfUe54LiveBridge& bridge) {
    if (!bfl_cdo || !HasScriptStepHook()) return 0;
    const auto& refl = bridge.Reflection();
    const auto& prof = refl.Profile();
    const void* cls = refl.GetObjectClass(bfl_cdo);
    if (!cls || !IsReadable(cls, prof.ustruct_children + sizeof(void*))) return 0;

    constexpr uint32_t kUFieldNextOffset = 0x28;
    size_t hooked = 0;
    void* child = ReadField<void*>(cls, prof.ustruct_children);
    for (int guard = 0; child && guard < 256; ++guard) {
        if (!IsReadable(child, prof.ufunc_native_ptr + sizeof(void*))) break;
        const std::string fn = refl.GetObjectName(child);
        if (fn.size() >= 3 && (fn[0] == 'S' || fn[0] == 's') && (fn[1] == 'p' || fn[1] == 'P') && (fn[2] == 'f' || fn[2] == 'F')) {
            if (HookUFunctionExec(child, true, UFuncHookKind::BflApiShortCircuit)) ++hooked;
        }
        child = ReadField<void*>(child, kUFieldNextOffset);
    }
    return hooked;
}

size_t SpfUe54ClassVTableHooker::InstallHooksForDiscoveredCdos(
    const Ue54DiscoveredCdos& cdos,
    SpfUe54LiveBridge* bridge,
    LiveBridgeContext* ctx) {
    active_cdos_ = cdos;
    if (bridge) bridge_ = bridge;
    if (ctx) {
        ctx_ = ctx;
        RebuildModTargetWhitelist(ctx->store, ctx->ue_runtime);
    }
    detaching_.store(false, std::memory_order_release);
    g_active_vtable_hooker.store(this, std::memory_order_release);
    const size_t before_pe = HookedVTableCount();

    // Layer 1: Mesh Lifecycle VTable hooks (OnRegister / OnUnregister / SetSkinnedAssetAndUpdate / SetSkeletalMesh).
    // Lives in .rdata vtables — safe even before Shipping .text pages decrypt, 0 high-frequency ProcessEvent overhead!
    void* base_mesh_cdos[] = {cdos.skinned_mesh_cdo, cdos.skeletal_mesh_cdo, cdos.poseable_mesh_cdo};
    for (void* cdo : base_mesh_cdos) {
        if (cdo) HookLifecycleVTable(cdo, cdos, bridge, ctx);
    }
    for (void* sub_cdo : cdos.skinned_subclass_cdos) {
        if (sub_cdo) HookLifecycleVTable(sub_cdo, cdos, bridge, ctx);
    }

    // Layer 2: Precision UFunction::Func hooks (ZERO unrelated ProcessEvent traffic!):
    //   - ShowMaterialSection / ShowAllMaterialSections ALWAYS get lightweight scope taggers (no FFrame::Step needed!)
    //   - Material/Morph/MID observers & BFL_SpfApi use FFrame::Step when calibrated
    if (bridge) {
        const auto& refl = bridge->Reflection();
        void* sk_cdo = cdos.skinned_mesh_cdo ? cdos.skinned_mesh_cdo : cdos.skeletal_mesh_cdo;
        if (sk_cdo) {
            if (!HasNativeShowMaterialSectionHook()) {
                if (void* ufn = refl.FindFunction(sk_cdo, "ShowMaterialSection", false)) {
                    HookUFunctionExec(ufn, false, UFuncHookKind::ShowSectionTag);
                }
            }
            if (!HasNativeShowAllSectionsHook()) {
                if (void* ufn = refl.FindFunction(sk_cdo, "ShowAllMaterialSections", false)) {
                    HookUFunctionExec(ufn, false, UFuncHookKind::ShowAllTag);
                }
            }
        }
        if (cdos.player_controller_cdo) {
            const char* pc_view_fns[] = {
                "ClientSetViewTarget",
                "SetViewTargetWithBlend",
            };
            for (const char* fn : pc_view_fns) {
                if (void* ufn = refl.FindFunction(cdos.player_controller_cdo, fn, false)) {
                    HookUFunctionExec(ufn, false, UFuncHookKind::ContextNotifyView);
                }
            }
            const char* pc_ctx_fns[] = {
                "ClientRestart",
                "AcknowledgePossession",
            };
            for (const char* fn : pc_ctx_fns) {
                if (void* ufn = refl.FindFunction(cdos.player_controller_cdo, fn, false)) {
                    HookUFunctionExec(ufn, false, UFuncHookKind::ContextNotify);
                }
            }
        }
        if (cdos.user_widget_cdo) {
            bridge->SetUserWidgetClass(refl.GetObjectClass(cdos.user_widget_cdo));
            const char* uw_vp_fns[] = {
                "AddToViewport",
                "AddToPlayerScreen",
            };
            for (const char* fn : uw_vp_fns) {
                if (void* ufn = refl.FindFunction(cdos.user_widget_cdo, fn, false)) {
                    HookUFunctionExec(ufn, false, UFuncHookKind::WidgetViewportNotify);
                }
            }
        }
        if (cdos.widget_bp_lib_cdo) {
            if (void* ufn = refl.FindFunction(cdos.widget_bp_lib_cdo, "Create", false)) {
                HookUFunctionExec(ufn, false, UFuncHookKind::WidgetCreateNotify);
            }
        }
        if (HasScriptStepHook()) {
            if (sk_cdo) {
                const char* sk_fns[] = {
                    "SetMaterial",
                    "SetMaterialByName",
                    "CreateDynamicMaterialInstance",
                };
                for (const char* fn : sk_fns) {
                    if (void* ufn = refl.FindFunction(sk_cdo, fn, false)) {
                        HookUFunctionExec(ufn, false, UFuncHookKind::MeshMatObserve);
                    }
                }
            }
            if (void* anim_cdo = cdos.skeletal_mesh_cdo ? cdos.skeletal_mesh_cdo : sk_cdo) {
                const char* anim_pp_fns[] = {
                    "SetDisablePostProcessBlueprint",
                    "SetOverridePostProcessAnimBP",
                    "SetAnimInstanceClass",
                };
                for (const char* fn : anim_pp_fns) {
                    if (void* ufn = refl.FindFunction(anim_cdo, fn, false)) {
                        HookUFunctionExec(ufn, false, UFuncHookKind::AnimPpObserve);
                    }
                }
            }
            if (cdos.bfl_spf_api_cdo) {
                HookBflSpfApiUFunctions(cdos.bfl_spf_api_cdo, *bridge);
            }
        }
    }

    // Layer 3: Native C++ inline detour on ShowMaterialSection & ShowAllMaterialSections (Single Source of Truth!)
    if (bridge && ctx) {
        if (calibration_wake_) calibration_wake_();
        else TryLateCalibrateNativeShowHooks(*bridge, ctx);
    }

    // Layer 4: Minimal on-demand ProcessEvent VTable hooks:
    //   - UMG Button/Slider/CheckBox ONLY when an author custom [UIWidget*] is loaded (0 hooks in normal gameplay!)
    //   - BFL_SpfApi when present (0 overhead in normal gameplay)
    //   - Mesh ProcessEvent fallback ONLY if BOTH Native C++ Detour AND Blueprint VM UFunction::Func are unavailable!
    if (cdos.bfl_spf_api_cdo) {
        HookObjectVTable(cdos.bfl_spf_api_cdo, bridge, ctx, false);
        bfl_spf_api_hooked_ = true;
    } else {
        bfl_spf_api_hooked_ = false;
    }
    bool has_custom_umg = false;
    if (ctx) {
        for (const auto& p : ctx->store.Programs()) {
            if (!p.ui_widgets.empty()) {
                has_custom_umg = true;
                break;
            }
        }
    }
    if (has_custom_umg && bridge) {
        EnsureUmgControlHooks(*bridge);
    }
    // Avoid hooking ProcessEvent on all 11 mesh vtables during heavy world load when OnRegister lifecycle
    // + ShowSectionTag UFunction::Func are already active! (Preserves pure-PE fallback when lifecycle hooks are absent.)
    bool has_ufunc_show_tag = false;
    {
        const size_t un = ufunc_hooked_count_.load(std::memory_order_acquire);
        for (size_t i = 0; i < un; ++i) {
            if (ufunc_slots_[i].ufunc && ufunc_slots_[i].kind == UFuncHookKind::ShowSectionTag) {
                has_ufunc_show_tag = true;
                break;
            }
        }
    }
    const bool need_mesh_pe_fallback =
        !HasNativeShowMaterialSectionHook() && !HasScriptStepHook() &&
        !(lifecycle_hooked_count_.load(std::memory_order_acquire) > 0 && has_ufunc_show_tag);
    if (need_mesh_pe_fallback) {
        void* mesh_fallback[] = {
            cdos.skinned_mesh_cdo,
            cdos.skeletal_mesh_cdo,
            cdos.poseable_mesh_cdo,
        };
        for (void* cdo : mesh_fallback) {
            if (cdo) HookObjectVTable(cdo, bridge, ctx, true);
        }
        for (void* sub_cdo : cdos.skinned_subclass_cdos) {
            if (sub_cdo) HookObjectVTable(sub_cdo, bridge, ctx, true);
        }
    }

    const size_t after_pe = HookedVTableCount();
    SpfLogger::Instance().Log(
        LogLevel::Info, "UE54",
        "Installed hooks: Lifecycle=%zu mesh vtables, UFunction::Func=%zu, NativeCppDetour=(show=%d show_all=%d), ProcessEvent=%zu vtables (bp_vm=%d zero_polling=%d)",
        lifecycle_hooked_count_.load(std::memory_order_acquire),
        ufunc_hooked_count_.load(std::memory_order_acquire),
        HasNativeShowMaterialSectionHook() ? 1 : 0,
        HasNativeShowAllSectionsHook() ? 1 : 0,
        after_pe,
        HasScriptStepHook() ? 1 : 0,
        HasFullLifecycleHooks() ? 1 : 0);
    return (after_pe >= before_pe) ? (after_pe - before_pe) : after_pe;
}

const void* SpfUe54ClassVTableHooker::GetOriginalUFuncExecPtr(
    const void* ufunc,
    const Ue54ReflectionReader& refl) const {
    if (!ufunc) return nullptr;
    const size_t un = ufunc_hooked_count_.load(std::memory_order_acquire);
    for (size_t i = 0; i < un; ++i) {
        if (ufunc_slots_[i].ufunc == ufunc && ufunc_slots_[i].orig_func) {
            return reinterpret_cast<const void*>(ufunc_slots_[i].orig_func);
        }
    }
    const auto& prof = refl.Profile();
    if (!IsReadable(ufunc, prof.ufunc_native_ptr + sizeof(void*))) return nullptr;
    return ReadField<const void*>(ufunc, prof.ufunc_native_ptr);
}

uintptr_t __fastcall SpfUe54ClassVTableHooker::DetourShowMaterialSection(
    void* comp,
    uintptr_t raw_material_id,
    uintptr_t raw_section_index,
    uintptr_t raw_b_show,
    uintptr_t raw_lod_index) {
    SpfUe54ClassVTableHooker* self = g_active_vtable_hooker.load(std::memory_order_acquire);
    if (!self) {
        if (auto orig = g_retained_show_section_orig.load(std::memory_order_acquire)) {
            return orig(comp, raw_material_id, raw_section_index, raw_b_show, raw_lod_index);
        }
        return 0;
    }
    ScopedInFlightHook hook_guard(self->in_flight_hooks_);
    const auto orig_fn = self->orig_native_show_section_.load(std::memory_order_acquire);
    if (!orig_fn) return 0;

    const int32_t material_id = static_cast<int32_t>(raw_material_id & 0xFFFFFFFFu);
    const int32_t section_index = static_cast<int32_t>(raw_section_index & 0xFFFFFFFFu);
    bool b_show = (raw_b_show & 0xFFu) != 0;
    const int32_t lod_index = static_cast<int32_t>(raw_lod_index & 0xFFFFFFFFu);

    if (g_verify_show_section_probe != nullptr) {
        g_verify_show_section_probe->hit = true;
        g_verify_show_section_probe->comp = comp;
        g_verify_show_section_probe->mat_id = material_id;
        g_verify_show_section_probe->sec_idx = section_index;
        g_verify_show_section_probe->b_show = b_show;
        g_verify_show_section_probe->lod_idx = lod_index;
        // 100% lossless 64-bit arg + RAX passthrough during verification probe!
        return orig_fn(comp, raw_material_id, raw_section_index, raw_b_show, raw_lod_index);
    }

    // Bypass guard until verified, when detaching/off-GameThread, and on SPF's own internal calls only.
    if (!self->native_show_section_verified_.load(std::memory_order_acquire) ||
        self->detaching_.load(std::memory_order_acquire) || !self->IsOnGameThreadFast() ||
        !comp || material_id < 0 || !self->bridge_ || !self->ctx_ ||
        g_in_internal_show_section_depth > 0 || self->bridge_->HasInternalPeDepth()) {
        return orig_fn(comp, raw_material_id, raw_section_index, raw_b_show, raw_lod_index);
    }

    bool overridden = false;
    try {
        // Lock-free ~1.5-18ns fast-skip for 99.9% of unmanaged combat/UI/NPC/enemy/prop ShowMaterialSection calls!
        // Even in Mode-2 (global material/physics rules active), FilterGameShowMaterialSection ONLY guards per-mod
        // section targets, so non-mod NPCs skip lock-free via ShouldFastSkipNonModSectionAssetLockFree!
        if (!self->IsTrackedComponentFast(comp) && !self->bridge_->IsTrackedComponentFast(comp)) {
            const auto& prof = self->bridge_->Reflection().Profile();
            if (prof.skinned_mesh_asset != 0 && self->IsFastHotPtr(comp, prof.skinned_mesh_asset + sizeof(void*))) {
                void* cur_asset = ReadField<void*>(comp, prof.skinned_mesh_asset);
                if (!cur_asset || self->ShouldFastSkipNonModSectionAssetLockFree(cur_asset)) {
                    self->show_section_fast_skips_.fetch_add(1, std::memory_order_relaxed);
                    return orig_fn(comp, raw_material_id, raw_section_index, raw_b_show, raw_lod_index);
                }
            }
        }

        // Single Source of Truth for BOTH Blueprint callers and direct native C++ callers
        // (e.g. Silver Palace SPAvatarPart_SkeletalMesh in Formation / Cutscenes)!
        ScopedHookNsTimer timer(self->total_hook_ns_, &self->show_detour_max_us_);
        {
            std::unique_lock<std::recursive_mutex> rt_lock;
            if (self->ctx_->runtime_mutex) {
                rt_lock = std::unique_lock<std::recursive_mutex>(*self->ctx_->runtime_mutex);
            }
            const UeComponentHandle ch = reinterpret_cast<UeComponentHandle>(comp);
            bool managed = self->ctx_->ue_runtime.IsComponentManaged(ch);
            if (!managed && g_lifecycle_hook_depth == 0) {
                managed = self->bridge_->TryLazyBindUnboundMesh(comp, *self->ctx_);
            }
            if (managed && !self->ctx_->store.IsGlobalPaused()) {
                const bool orig_show = b_show;
                if (self->ctx_->config.enable_zero_flicker_guard &&
                    !self->ctx_->ue_runtime.FilterGameShowMaterialSection(ch, material_id, b_show)) {
                    overridden = true;
                    self->native_show_section_guard_hits_.fetch_add(1, std::memory_order_relaxed);
                    if (!self->logged_first_native_guard_managed_.exchange(true, std::memory_order_relaxed)) {
                        SpfLogger::Instance().Log(
                            LogLevel::Info, "UE54",
                            "ShowMaterialSection detour guarded managed mesh: comp=0x%llX slot=%d (game=%d -> mod=%d)",
                            static_cast<unsigned long long>(ch), material_id,
                            orig_show ? 1 : 0, b_show ? 1 : 0);
                    }
                }
            }
        }
        const uint64_t show_us = timer.StopAndGetUs();
        if (show_us >= 2000u) {
            const uint64_t cur_ms = GetTickCount64();
            static std::atomic<uint64_t> s_last_show_warn_ms{0};
            uint64_t prev_ms = s_last_show_warn_ms.load(std::memory_order_relaxed);
            if (cur_ms >= prev_ms + 3000u && s_last_show_warn_ms.compare_exchange_strong(prev_ms, cur_ms)) {
                SpfLogger::Instance().Log(
                    LogLevel::Warn, "PERF",
                    "Slow UE ShowMaterialSection detour: %lluus (comp=0x%p slot=%d)",
                    static_cast<unsigned long long>(show_us), comp, material_id);
            }
        }
    } catch (const std::exception& e) {
        LogHookExceptionThrottled("DetourShowMaterialSection", e.what());
        overridden = false;
    } catch (...) {
        LogHookExceptionThrottled("DetourShowMaterialSection", nullptr);
        overridden = false;
    }

    ScopedTlsDepth show_guard(g_in_internal_show_section_depth);
    return orig_fn(
        comp, raw_material_id, raw_section_index,
        overridden ? static_cast<uintptr_t>(b_show ? 1u : 0u) : raw_b_show,
        raw_lod_index);
}

uintptr_t __fastcall SpfUe54ClassVTableHooker::DetourShowAllMaterialSections(
    void* comp,
    uintptr_t raw_lod_index) {
    SpfUe54ClassVTableHooker* self = g_active_vtable_hooker.load(std::memory_order_acquire);
    if (!self) {
        if (auto orig = g_retained_show_all_orig.load(std::memory_order_acquire)) {
            return orig(comp, raw_lod_index);
        }
        return 0;
    }
    ScopedInFlightHook hook_guard(self->in_flight_hooks_);
    const auto orig_fn = self->orig_native_show_all_.load(std::memory_order_acquire);
    if (!orig_fn) return 0;

    const int32_t lod_index = static_cast<int32_t>(raw_lod_index & 0xFFFFFFFFu);
    if (g_verify_show_all_probe != nullptr) {
        g_verify_show_all_probe->hit = true;
        g_verify_show_all_probe->comp = comp;
        g_verify_show_all_probe->lod_idx = lod_index;
        return orig_fn(comp, raw_lod_index);
    }

    uintptr_t ret = 0;
    {
        ScopedTlsDepth show_guard(g_in_internal_show_section_depth);
        ret = orig_fn(comp, raw_lod_index);
    }

    // Single Source of Truth for BOTH Blueprint & direct C++ ShowAllMaterialSections (only skips internal SPF calls!).
    if (!self->native_show_all_verified_.load(std::memory_order_acquire) ||
        self->detaching_.load(std::memory_order_acquire) || !self->IsOnGameThreadFast() ||
        !comp || !self->bridge_ || !self->ctx_ ||
        g_in_internal_show_section_depth > 0 || self->bridge_->HasInternalPeDepth()) {
        return ret;
    }

    try {
        // Lock-free ~3ns fast-skip for all non-tracked components BEFORE runtime_mutex!
        if (!self->IsTrackedComponentFast(comp) && !self->bridge_->IsTrackedComponentFast(comp)) {
            self->show_all_fast_skips_.fetch_add(1, std::memory_order_relaxed);
            return ret;
        }

        ScopedHookNsTimer timer(self->total_hook_ns_, &self->show_detour_max_us_);
        {
            std::unique_lock<std::recursive_mutex> rt_lock;
            if (self->ctx_->runtime_mutex) {
                rt_lock = std::unique_lock<std::recursive_mutex>(*self->ctx_->runtime_mutex);
            }
            const UeComponentHandle ch = reinterpret_cast<UeComponentHandle>(comp);
            if (self->ctx_->ue_runtime.IsComponentManaged(ch) && !self->ctx_->store.IsGlobalPaused()) {
                if (self->ctx_->config.enable_zero_flicker_guard) {
                    ExprEvalContext env;
                    env.game_in_cutscene = self->bridge_->IsInCutsceneCached();
                    self->ctx_->ue_runtime.OnGameShowAllMaterialSections(ch, self->ctx_->store, env);
                }
            }
        }
        const uint64_t show_all_us = timer.StopAndGetUs();
        if (show_all_us >= 2000u) {
            const uint64_t cur_ms = GetTickCount64();
            static std::atomic<uint64_t> s_last_sa_warn_ms{0};
            uint64_t prev_ms = s_last_sa_warn_ms.load(std::memory_order_relaxed);
            if (cur_ms >= prev_ms + 3000u && s_last_sa_warn_ms.compare_exchange_strong(prev_ms, cur_ms)) {
                SpfLogger::Instance().Log(
                    LogLevel::Warn, "PERF",
                    "Slow UE ShowAllMaterialSections detour: %lluus (comp=0x%p)",
                    static_cast<unsigned long long>(show_all_us), comp);
            }
        }
    } catch (const std::exception& e) {
        LogHookExceptionThrottled("DetourShowAllMaterialSections", e.what());
    } catch (...) {
        LogHookExceptionThrottled("DetourShowAllMaterialSections", nullptr);
    }
    return ret;
}

bool SpfUe54ClassVTableHooker::TryLateCalibrateNativeShowHooks(
    SpfUe54LiveBridge& bridge,
    LiveBridgeContext* ctx) {
    if (!ctx) return false;
    if ((native_show_section_detour_.IsInstalled() || native_show_section_failed_) &&
        (native_show_all_detour_.IsInstalled() || native_show_all_failed_)) {
        return false;
    }

    const uint64_t now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    if (last_native_calib_ms_ != 0 && (now_ms - last_native_calib_ms_) < 500u) {
        return false;
    }
    last_native_calib_ms_ = now_ms;

    void* sk_cdo = active_cdos_.skinned_mesh_cdo ? active_cdos_.skinned_mesh_cdo : active_cdos_.skeletal_mesh_cdo;
    if (!sk_cdo) return false;

    const auto& refl = bridge.Reflection();
    const auto& syms = refl.Symbols();
    const uintptr_t step_addr = reinterpret_cast<uintptr_t>(active_cdos_.fframe_step_fn);
    auto readable_cb = [](const void* p, size_t n) { return DefaultIsReadable(p, n); };
    auto exec_cb = [](const void* p) { return IsExecutableCodePtr(p); };

    bool installed_any = false;

    auto stage_start = std::chrono::steady_clock::now();
    auto log_slow_stage = [&](const char* stage) {
        const auto stop = std::chrono::steady_clock::now();
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(stop - stage_start).count();
        if (us >= 1000) {
            SpfLogger::Instance().Log(LogLevel::Info, "PERF", "Calibration %s: %lldus", stage, static_cast<long long>(us));
        }
        stage_start = stop;
    };
    // 1) Native C++ USkinnedMeshComponent::ShowMaterialSection
    if (!native_show_section_detour_.IsInstalled() && !native_show_section_failed_) {
        void* ufn = refl.FindFunction(sk_cdo, "ShowMaterialSection", false);
        const void* raw_exec = GetOriginalUFuncExecPtr(ufn, refl);
        if (raw_exec && DefaultIsReadable(raw_exec, 32)) {
            const auto resolved = ResolveNativeCalleeFromUeExecThunk(
                raw_exec, step_addr, syms.module_base, syms.image_size, readable_cb, exec_cb);
            for (uintptr_t h : resolved.repeated_helper_addrs) {
                if (std::find(discovered_exec_helpers_.begin(), discovered_exec_helpers_.end(), h) ==
                    discovered_exec_helpers_.end()) {
                    discovered_exec_helpers_.push_back(h);
                }
            }
            if (resolved.callee_addr != 0) {
                bridge_ = &bridge;
                ctx_ = ctx;
                g_active_vtable_hooker.store(this, std::memory_order_release);
                void* tramp = nullptr;
                std::string err;
                if (native_show_section_detour_.Install(
                        reinterpret_cast<void*>(resolved.callee_addr),
                        reinterpret_cast<void*>(&DetourShowMaterialSection),
                        &tramp, &err)) {
                    const auto orig_ptr = reinterpret_cast<ShowMaterialSectionCppFn>(tramp);
                    orig_native_show_section_.store(orig_ptr, std::memory_order_release);
                    g_retained_show_section_orig.store(orig_ptr, std::memory_order_release);

                    // Side-effect-free live round-trip self-verification on sk_cdo (GetSkinnedAsset()==nullptr -> pure no-op in UE 5.4!)
                    void* probe_comp = sk_cdo;
                    bool probe_show = true;

                    NativeShowSectionProbe probe{};
                    g_verify_show_section_probe = &probe;
                    bridge.SetMaterialSectionVisible(
                        reinterpret_cast<UeComponentHandle>(probe_comp), 0, 0, probe_show);
                    g_verify_show_section_probe = nullptr;

                    const bool exact_ok = probe.hit && probe.comp == probe_comp &&
                                          probe.mat_id == 0 && probe.sec_idx == -1 &&
                                          probe.b_show == probe_show && probe.lod_idx >= 0 && probe.lod_idx < 8;
                    if (exact_ok) {
                        native_show_section_verified_.store(true, std::memory_order_release);
                        installed_any = true;
                        bridge.SetDirectNativeShowSectionFn(orig_ptr);
                        bridge.SetNativeShowDetoursActive(true, HasNativeShowAllSectionsHook());
                        // Retire redundant UFunction::Func wrapper + temporary mesh ProcessEvent fallback hooks immediately!
                        UnhookUFunctionExecByKind(UFuncHookKind::ShowSectionTag);
                        UnhookMeshMaterialProcessEventVTables();
                        SpfLogger::Instance().Log(
                            LogLevel::Info, "UE54",
                            "Installed & VERIFIED native C++ detour: ShowMaterialSection=0x%llX (RVA=0x%llX %s)",
                            static_cast<unsigned long long>(resolved.callee_addr),
                            static_cast<unsigned long long>(
                                (syms.module_base && resolved.callee_addr >= syms.module_base)
                                    ? (resolved.callee_addr - syms.module_base)
                                    : 0ULL),
                            resolved.diag.c_str());
                    } else {
                        native_show_section_detour_.UnpatchTarget();
                        for (int w = 0; w < 50 && in_flight_hooks_.load(std::memory_order_acquire) > 0; ++w) Sleep(1);
                        if (in_flight_hooks_.load(std::memory_order_acquire) == 0) {
                            orig_native_show_section_.store(nullptr, std::memory_order_release);
                            Sleep(2);
                            native_show_section_detour_.ReleaseTrampoline();
                        } else {
                            native_show_section_detour_.DetachAndLeak();
                        }
                        native_show_section_failed_ = true;
                        SpfLogger::Instance().Log(
                            LogLevel::Warn, "UE54",
                            "Native C++ ShowMaterialSection detour failed round-trip verify (hit=%d mat=%d sec=%d show=%d lod=%d %s); reverted cleanly",
                            probe.hit ? 1 : 0, probe.mat_id, probe.sec_idx, probe.b_show ? 1 : 0, probe.lod_idx,
                            resolved.diag.c_str());
                    }
                } else {
                    native_show_section_failed_ = true;
                    SpfLogger::Instance().Log(
                        LogLevel::Warn, "UE54",
                        "Failed to install native C++ ShowMaterialSection detour at 0x%llX: %s (%s)",
                        static_cast<unsigned long long>(resolved.callee_addr), err.c_str(), resolved.diag.c_str());
                }
            } else {
                native_show_section_failed_ = true;
                SpfLogger::Instance().Log(
                    LogLevel::Warn, "UE54",
                    "Could not resolve native C++ callee from execShowMaterialSection (%s bytes=[%s])",
                    resolved.diag.c_str(),
                    FormatHexBytes(static_cast<const uint8_t*>(raw_exec), 48).c_str());
            }
        }
    }

    log_slow_stage("section");
    if (installed_any && calibration_wake_ && !HasNativeShowAllSectionsHook() && !native_show_all_failed_) {
        // This is a different operation, not a failed attempt. Do not delay
        // it for the 500ms retry throttle or require another mesh to spawn.
        last_native_calib_ms_ = 0;
        calibration_wake_();
        return true;
    }
    // 2) Native C++ USkinnedMeshComponent::ShowAllMaterialSections (cross-excluding StepExplicitProperty helpers!)
    if (!native_show_all_detour_.IsInstalled() && !native_show_all_failed_) {
        void* ufn = refl.FindFunction(sk_cdo, "ShowAllMaterialSections", false);
        const void* raw_exec = GetOriginalUFuncExecPtr(ufn, refl);
        if (raw_exec && DefaultIsReadable(raw_exec, 32)) {
            const auto resolved = ResolveNativeCalleeFromUeExecThunk(
                raw_exec, step_addr, syms.module_base, syms.image_size, readable_cb, exec_cb,
                discovered_exec_helpers_);
            if (resolved.callee_addr != 0 &&
                resolved.callee_addr != reinterpret_cast<uintptr_t>(native_show_section_detour_.Target())) {
                bridge_ = &bridge;
                ctx_ = ctx;
                g_active_vtable_hooker.store(this, std::memory_order_release);
                void* tramp = nullptr;
                std::string err;
                if (native_show_all_detour_.Install(
                        reinterpret_cast<void*>(resolved.callee_addr),
                        reinterpret_cast<void*>(&DetourShowAllMaterialSections),
                        &tramp, &err)) {
                    const auto orig_all_ptr = reinterpret_cast<ShowAllMaterialSectionsCppFn>(tramp);
                    orig_native_show_all_.store(orig_all_ptr, std::memory_order_release);
                    g_retained_show_all_orig.store(orig_all_ptr, std::memory_order_release);

                    // Side-effect-free live round-trip self-verification on sk_cdo (LODInfo empty -> pure no-op!)
                    alignas(16) uint8_t params[32]{};
                    NativeShowAllProbe probe_all{};
                    g_verify_show_all_probe = &probe_all;
                    bridge.InvokeOriginalProcessEventDirect(sk_cdo, ufn, params);
                    g_verify_show_all_probe = nullptr;

                    if (probe_all.hit && probe_all.comp == sk_cdo && probe_all.lod_idx == 0) {
                        native_show_all_verified_.store(true, std::memory_order_release);
                        installed_any = true;
                        bridge.SetNativeShowDetoursActive(HasNativeShowMaterialSectionHook(), true);
                        UnhookUFunctionExecByKind(UFuncHookKind::ShowAllTag);
                        SpfLogger::Instance().Log(
                            LogLevel::Info, "UE54",
                            "Installed & VERIFIED native C++ detour: ShowAllMaterialSections=0x%llX (RVA=0x%llX %s)",
                            static_cast<unsigned long long>(resolved.callee_addr),
                            static_cast<unsigned long long>(
                                (syms.module_base && resolved.callee_addr >= syms.module_base)
                                    ? (resolved.callee_addr - syms.module_base)
                                    : 0ULL),
                            resolved.diag.c_str());
                    } else {
                        native_show_all_detour_.UnpatchTarget();
                        for (int w = 0; w < 50 && in_flight_hooks_.load(std::memory_order_acquire) > 0; ++w) Sleep(1);
                        if (in_flight_hooks_.load(std::memory_order_acquire) == 0) {
                            orig_native_show_all_.store(nullptr, std::memory_order_release);
                            Sleep(2);
                            native_show_all_detour_.ReleaseTrampoline();
                        } else {
                            native_show_all_detour_.DetachAndLeak();
                        }
                        native_show_all_failed_ = true;
                        SpfLogger::Instance().Log(
                            LogLevel::Warn, "UE54",
                            "Native C++ ShowAllMaterialSections detour failed round-trip verify (hit=%d lod=%d %s); reverted cleanly",
                            probe_all.hit ? 1 : 0, probe_all.lod_idx, resolved.diag.c_str());
                    }
                } else {
                    native_show_all_failed_ = true;
                    SpfLogger::Instance().Log(
                        LogLevel::Warn, "UE54",
                        "Failed to install native C++ ShowAllMaterialSections detour at 0x%llX: %s",
                        static_cast<unsigned long long>(resolved.callee_addr), err.c_str());
                }
            } else {
                native_show_all_failed_ = true;
                SpfLogger::Instance().Log(
                    LogLevel::Warn, "UE54",
                    "Could not resolve native C++ callee from execShowAllMaterialSections (%s bytes=[%s])",
                    resolved.diag.c_str(),
                    FormatHexBytes(static_cast<const uint8_t*>(raw_exec), 48).c_str());
            }
        } else if (!ufn || !raw_exec) {
            // Only mark permanently failed when the UFunction itself does not exist; if raw_exec is merely
            // on an un-decrypted page (!DefaultIsReadable), retry cleanly on the next tick!
            native_show_all_failed_ = true;
        }
    }

    log_slow_stage("all_sections");
    return installed_any;
}

bool SpfUe54ClassVTableHooker::TryLateCalibrateDeferredHooks(
    SpfUe54LiveBridge& bridge,
    LiveBridgeContext* ctx) {
    if (!ctx) return false;
    const bool need_set_skinned = (active_cdos_.vtable_set_skinned_asset_and_update == UINT32_MAX);
    const bool need_set_skeletal = (active_cdos_.vtable_set_skeletal_mesh == UINT32_MAX &&
                                    active_cdos_.vtable_set_skinned_asset_and_update != UINT32_MAX);
    if (!need_set_skinned && !need_set_skeletal && HasFullLifecycleHooks() && HasScriptStepHook()) return false;

    const uint64_t now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    if (last_late_calib_ms_ != 0 && (now_ms - last_late_calib_ms_) < 3000u) return false;
    last_late_calib_ms_ = now_ms;

    // Ultra-fast (<0.05 ms, ZERO GUObjectArray scan!) direct decode of execSetSkinnedAssetAndUpdate
    // once demand-decrypted Shipping .text pages become readable after entering the world!
    const auto& refl = bridge.Reflection();
    const auto& prof = refl.Profile();
    bool upgraded = false;

    if ((need_set_skinned || need_set_skeletal) &&
        active_cdos_.skinned_mesh_cdo && active_cdos_.skeletal_mesh_cdo) {
        void** vt_skinned = ReadField<void**>(active_cdos_.skinned_mesh_cdo, prof.uobj_vtable);
        void** vt_skeletal = ReadField<void**>(active_cdos_.skeletal_mesh_cdo, prof.uobj_vtable);
        if (vt_skinned && vt_skeletal && vt_skinned != vt_skeletal) {
            auto default_read = [](const void* p, size_t n) { return DefaultIsReadable(p, n); };
            auto is_empty_ret = [](const void* fn) -> bool {
                const auto* p = static_cast<const uint8_t*>(fn);
                if (!p || !DefaultIsReadable(p, 4)) return true;
                return p[0] == 0xC3 || (p[0] == 0xF3 && p[1] == 0xC3);
            };
            auto valid_slot = [&](uint32_t idx) -> bool {
                if (idx < 60u || idx > 520u) return false;
                if (!DefaultIsReadable(&vt_skinned[idx], sizeof(void*)) || !DefaultIsReadable(&vt_skeletal[idx], sizeof(void*))) return false;
                const void* f1 = vt_skinned[idx];
                const void* f2 = vt_skeletal[idx];
                return f1 && f2 && f1 != f2 && DefaultIsReadable(f1, 4) && DefaultIsReadable(f2, 4) &&
                       !is_empty_ret(f1) && !is_empty_ret(f2);
            };
            uint32_t s_idx = active_cdos_.vtable_set_skinned_asset_and_update;
            if (s_idx == UINT32_MAX) {
                s_idx = DecodeVCallSlotFromUFunc(
                    refl, active_cdos_.skinned_mesh_cdo, "SetSkinnedAssetAndUpdate", 60u, 520u, valid_slot, default_read);
                if (s_idx == UINT32_MAX) {
                    s_idx = DecodeVCallSlotFromUFunc(
                        refl, active_cdos_.skeletal_mesh_cdo, "SetSkinnedAssetAndUpdate", 60u, 520u, valid_slot, default_read);
                }
            }
            const bool newly_found_skinned = (need_set_skinned && s_idx != UINT32_MAX);
            uint32_t sk_idx = active_cdos_.vtable_set_skeletal_mesh;
            if (s_idx != UINT32_MAX && sk_idx == UINT32_MAX) {
                sk_idx = DecodeSetSkeletalMeshSlot(
                    refl, active_cdos_.skeletal_mesh_cdo, vt_skinned, vt_skeletal, s_idx, valid_slot, default_read);
                if (sk_idx == s_idx) sk_idx = UINT32_MAX;
            }
            const bool newly_found_skeletal = (active_cdos_.vtable_set_skeletal_mesh == UINT32_MAX && sk_idx != UINT32_MAX);
            if (newly_found_skinned || newly_found_skeletal) {
                std::lock_guard<std::mutex> plk(patch_mu_);
                if (detaching_.load(std::memory_order_acquire)) return false;
                if (newly_found_skinned) active_cdos_.vtable_set_skinned_asset_and_update = s_idx;
                if (newly_found_skeletal) active_cdos_.vtable_set_skeletal_mesh = sk_idx;

                const size_t n = lifecycle_hooked_count_.load(std::memory_order_acquire);
                size_t patched_skinned = 0;
                size_t patched_skeletal = 0;
                for (size_t i = 0; i < n; ++i) {
                    auto& sl = lifecycle_slots_[i];
                    if (!sl.vtable) continue;
                    if (sl.set_skinned_idx == UINT32_MAX && DefaultIsReadable(&sl.vtable[s_idx], sizeof(void*))) {
                        sl.orig_set_skinned = reinterpret_cast<SetSkinnedAssetFn>(sl.vtable[s_idx]);
                        sl.set_skinned_idx = s_idx;
                        std::atomic_thread_fence(std::memory_order_release);
                        void* orig = nullptr;
                        if (PatchSlot(sl.vtable, s_idx, reinterpret_cast<void*>(&HookedSetSkinnedAssetAndUpdate), &orig)) {
                            ++patched_skinned;
                        } else {
                            sl.set_skinned_idx = UINT32_MAX;
                            sl.orig_set_skinned = nullptr;
                        }
                    }
                    if (sk_idx != UINT32_MAX && sl.set_skeletal_idx == UINT32_MAX &&
                        DefaultIsReadable(&sl.vtable[sk_idx], sizeof(void*))) {
                        sl.orig_set_skeletal = reinterpret_cast<SetSkinnedAssetFn>(sl.vtable[sk_idx]);
                        sl.set_skeletal_idx = sk_idx;
                        std::atomic_thread_fence(std::memory_order_release);
                        void* orig = nullptr;
                        if (PatchSlot(sl.vtable, sk_idx, reinterpret_cast<void*>(&HookedSetSkeletalMesh), &orig)) {
                            ++patched_skeletal;
                        } else {
                            sl.set_skeletal_idx = UINT32_MAX;
                            sl.orig_set_skeletal = nullptr;
                        }
                    }
                }
                RefreshFullLifecycleFlag();
                SpfLogger::Instance().Log(
                    LogLevel::Info, "UE54",
                    "Late-calibrated SetSkinnedAssetAndUpdate=vtable[%u](%zu) SetSkeletalMesh=vtable[%d](%zu) (zero-polling=%d)",
                    s_idx, patched_skinned,
                    sk_idx == UINT32_MAX ? -1 : static_cast<int>(sk_idx), patched_skeletal,
                    HasFullLifecycleHooks() ? 1 : 0);
                upgraded = true;
            }
        }
    }
    if (!HasScriptStepHook() && active_cdos_.skinned_mesh_cdo) {
        void* ufn = refl.FindFunction(active_cdos_.skinned_mesh_cdo, "ShowMaterialSection", false);
        // Only the VM step is missing. Repeating VerifyAndDiscover here walks all
        // UObjects and probes class layouts again under the GameThread lock.
        const void* raw_fn = ufn ? GetOriginalUFuncExecPtr(ufn, refl) : nullptr;
        if (raw_fn && DefaultIsReadable(raw_fn, 64)) {
            CalibrateBlueprintVm(refl, active_cdos_, active_cdos_.skinned_subclass_cdos);
            if (HasScriptStepHook()) {
                InstallHooksForDiscoveredCdos(active_cdos_, &bridge, ctx);
                UnhookMeshMaterialProcessEventVTables();
                upgraded = true;
            }
        }
    }
    if (HasPendingNativeDetourCalibration()) {
        if (calibration_wake_) calibration_wake_();
        else if (TryLateCalibrateNativeShowHooks(bridge, ctx)) upgraded = true;
    }
    return upgraded;
}

bool SpfUe54ClassVTableHooker::EnsureBflSpfApiHooked(SpfUe54LiveBridge& bridge) {
    if (bfl_spf_api_hooked_) return true;
    if (!ctx_) return false;
    const auto& refl = bridge.Reflection();
    const auto& prof = refl.Profile();
    const auto& syms = refl.Symbols();

    auto try_hook_bfl = [&](void* obj) -> bool {
        if (!obj || !refl.IsObjectAlive(obj)) return false;
        if (HookObjectVTable(obj, &bridge, ctx_)) {
            active_cdos_.bfl_spf_api_cdo = obj;
            const size_t bfl_ufns = HookBflSpfApiUFunctions(obj, bridge);
            bfl_spf_api_hooked_ = true;
            SpfLogger::Instance().Log(
                LogLevel::Info, "UE54",
                "Auto-hooked lazy-loaded BFL_SpfApi CDO: %s (0x%p ufunc_hooks=%zu)",
                refl.GetObjectName(obj).c_str(), obj, bfl_ufns);
            return true;
        }
        return false;
    };

    // Tier 1: O(1) StaticFindObject fast lookup at canonical SPF Blueprint Function Library path (0 GUObjectArray scan!)
    if (syms.static_find_object) {
        if (void* direct = syms.static_find_object(
                nullptr, reinterpret_cast<void*>(-1),
                L"/Game/SPF/Core/BFL_SpfApi.Default__BFL_SpfApi_C", false)) {
            if (try_hook_bfl(direct)) return true;
        }
    }

    if (!syms.gobjects || !syms.gnames || prof.gobjects_chunk_size == 0) return false;
    if (!IsReadable(syms.gobjects, prof.gobjects_num_elements + 4)) return false;

    const int32_t num_elems = std::min<int32_t>(
        ReadField<int32_t>(syms.gobjects, prof.gobjects_num_elements), 2'000'000);
    const int32_t num_chunks = ReadField<int32_t>(syms.gobjects, prof.gobjects_num_chunks);
    if (num_elems <= 0 || num_elems == last_bfl_scan_gobjects_count_) return false;
    const auto* chunks = ReadField<const uint8_t* const*>(syms.gobjects, prof.gobjects_objects_ptr);
    if (!chunks) return false;
    last_bfl_scan_gobjects_count_ = num_elems;

    size_t newly_hooked = 0;
    constexpr uint32_t kDeadObjFlags = 0x00008000u | 0x00010000u | 0x40000000u;
    for (int32_t i = 0; i < num_elems; ++i) {
        const uint32_t cidx = static_cast<uint32_t>(i) / prof.gobjects_chunk_size;
        if (num_chunks > 0 && cidx >= static_cast<uint32_t>(num_chunks)) break;
        const uint8_t* chunk = chunks[cidx];
        if (!chunk) continue;
        const uint8_t* item = chunk + static_cast<size_t>(static_cast<uint32_t>(i) % prof.gobjects_chunk_size) * prof.fuobject_item_size;
        void* obj = ReadField<void*>(item, prof.fuobject_item_object);
        const uint32_t flags = ReadField<uint32_t>(item, prof.fuobject_item_flags);
        if (!obj || (flags & prof.garbage_flags_mask) != 0) continue;
        if (!IsFastHotPtr(obj, prof.uobj_outer + 8)) continue;
        const uint32_t uflags = ReadField<uint32_t>(obj, prof.uobj_flags);
        if ((uflags & kDeadObjFlags) != 0) continue;
        // Pre-filter on RF_ClassDefaultObject (0x10) in real UE processes BEFORE touching GNames (~99.5% instant skip!)
        if (syms.module_base != 0 && (uflags & 0x00000010u) == 0) continue;
        const std::string name = refl.GetObjectName(obj);
        if (name.size() < 19 || std::memcmp(name.data(), "Default__", 9) != 0) continue;
        if (name.find("BFL_SpfApi") == std::string::npos) continue;
        if (try_hook_bfl(obj)) {
            ++newly_hooked;
        }
    }
    return newly_hooked > 0;
}

SpfUe54ClassVTableHooker::~SpfUe54ClassVTableHooker() {
    UninstallAll();
    // Never leave g_active_vtable_hooker dangling to a destroyed instance; any retained downstream hooks
    // continue forwarding via the static lock-free passthrough tables!
    SpfUe54ClassVTableHooker* exp = this;
    g_active_vtable_hooker.compare_exchange_strong(exp, nullptr, std::memory_order_acq_rel);
}

void SpfUe54ClassVTableHooker::UninstallAll() {
    // 1) Signal detaching & unpatch ALL live entrypoints under patch_mu_ FIRST while trampolines stay valid!
    //    Caller MUST NOT hold runtime_mutex_ here so in-flight GameThread hooks finish cleanly without AB-BA stall.
    //    Multi-plugin safety: only overwrite a vtable / UFunction::Func / inline prologue slot when SPF is still
    //    the top-most hook; if a sibling plugin (EFF/UE4SS) chained on top of SPF, keep our entry as a pure
    //    passthrough so their hook chain is never orphaned or crashed!
    size_t un = 0;
    size_t ln = 0;
    size_t n = 0;
    bool sec_unpatched = true;
    bool all_unpatched = true;
    bool any_retained_by_other_plugin = false;
    {
        std::lock_guard<std::mutex> plk(patch_mu_);
        detaching_.store(true, std::memory_order_release);
        has_full_lifecycle_hooks_.store(false, std::memory_order_release);
        native_show_section_verified_.store(false, std::memory_order_release);
        native_show_all_verified_.store(false, std::memory_order_release);
        sec_unpatched = native_show_section_detour_.UnpatchTarget();
        all_unpatched = native_show_all_detour_.UnpatchTarget();
        if (!sec_unpatched || !all_unpatched) any_retained_by_other_plugin = true;
        native_show_section_failed_ = false;
        native_show_all_failed_ = false;
        if (bridge_) {
            bridge_->SetDirectNativeShowSectionFn(nullptr);
            bridge_->SetNativeShowDetoursActive(false, false);
        }
        discovered_exec_helpers_.clear();

        un = ufunc_hooked_count_.load(std::memory_order_acquire);
        const uint32_t ufunc_native_off = bridge_ ? bridge_->Reflection().Profile().ufunc_native_ptr : 0xD8u;
        const uint32_t ufunc_flags_off = bridge_ ? bridge_->Reflection().Profile().ufunc_flags : 0xB0u;
        for (size_t i = 0; i < un; ++i) {
            auto& us = ufunc_slots_[i];
            if (us.ufunc) {
                const bool alive = !bridge_ || us.ufunc_weak.object_index < 0 ||
                                   (bridge_->Reflection().ResolveWeak(us.ufunc_weak) == us.ufunc);
                if (alive) {
                    bool restored_slot = true;
                    ue54_internal::InvokeWithSeh([&]() {
                        if (us.orig_func && us.trampoline_fn) {
                            auto* func_slot = reinterpret_cast<void* volatile*>(
                                static_cast<uint8_t*>(us.ufunc) + ufunc_native_off);
                            restored_slot = (InterlockedCompareExchangePointer(
                                                 func_slot,
                                                 reinterpret_cast<void*>(us.orig_func),
                                                 reinterpret_cast<void*>(us.trampoline_fn)) ==
                                             reinterpret_cast<void*>(us.trampoline_fn));
                        }
                        if (restored_slot && us.modified_flags) {
                            auto* flags_ptr = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(us.ufunc) + ufunc_flags_off);
                            *flags_ptr = us.orig_flags;
                        }
                    });
                    if (!restored_slot) {
                        any_retained_by_other_plugin = true;
                    }
                }
                us.ufunc = nullptr;
            }
        }
        auto safe_unpatch_vtable_slot = [&](void** vt, size_t idx, void* expected_hook, void* orig_fn) -> bool {
            if (!vt || idx == UINT32_MAX || !orig_fn) return true;
            if (!IsReadable(&vt[idx], sizeof(void*))) return true;
            if (vt[idx] == expected_hook) {
                PatchSlot(vt, idx, orig_fn, nullptr);
                return true;
            }
            if (vt[idx] != orig_fn) {
                // Another plugin chained on top of SPF's vtable hook — preserve their chain!
                any_retained_by_other_plugin = true;
                return false;
            }
            return true;
        };
        ln = lifecycle_hooked_count_.load(std::memory_order_acquire);
        for (size_t i = 0; i < ln; ++i) {
            auto& ls = lifecycle_slots_[i];
            if (ls.vtable) {
                safe_unpatch_vtable_slot(
                    ls.vtable, ls.on_register_idx,
                    reinterpret_cast<void*>(&HookedOnRegister),
                    reinterpret_cast<void*>(ls.orig_on_register));
                safe_unpatch_vtable_slot(
                    ls.vtable, ls.on_unregister_idx,
                    reinterpret_cast<void*>(&HookedOnUnregister),
                    reinterpret_cast<void*>(ls.orig_on_unregister));
                safe_unpatch_vtable_slot(
                    ls.vtable, ls.set_skinned_idx,
                    reinterpret_cast<void*>(&HookedSetSkinnedAssetAndUpdate),
                    reinterpret_cast<void*>(ls.orig_set_skinned));
                safe_unpatch_vtable_slot(
                    ls.vtable, ls.set_skeletal_idx,
                    reinterpret_cast<void*>(&HookedSetSkeletalMesh),
                    reinterpret_cast<void*>(ls.orig_set_skeletal));
            }
        }
        n = hooked_count_.load(std::memory_order_acquire);
        for (size_t i = 0; i < n; ++i) {
            if (!slots_[i].retired && slots_[i].vtable && slots_[i].original_pe) {
                const bool unpatched = safe_unpatch_vtable_slot(
                    slots_[i].vtable, slots_[i].index,
                    reinterpret_cast<void*>(&HookedClassProcessEvent),
                    reinterpret_cast<void*>(slots_[i].original_pe));
                slots_[i].chained_by_downstream = !unpatched;
                slots_[i].retired = true;
            }
        }
    }

    // 2) Drain ALL concurrent callers still inside hook trampolines BEFORE freeing executable trampolines!
    for (int wait = 0; wait < 200 && in_flight_hooks_.load(std::memory_order_acquire) > 0; ++wait) {
        Sleep(1);
    }
    const bool drained = (in_flight_hooks_.load(std::memory_order_acquire) == 0);

    // 3) Free trampoline slabs & clear slot tables ONLY when drained AND no downstream plugin sits on our hooks!
    if (drained && !any_retained_by_other_plugin) {
        Sleep(10); // Post-unpatch grace period so any thread exiting relay/trampoline finishes cleanly.
        orig_native_show_section_.store(nullptr, std::memory_order_release);
        orig_native_show_all_.store(nullptr, std::memory_order_release);
        g_retained_show_section_orig.store(nullptr, std::memory_order_release);
        g_retained_show_all_orig.store(nullptr, std::memory_order_release);
        native_show_section_detour_.ReleaseTrampoline();
        native_show_all_detour_.ReleaseTrampoline();
        ufunc_hooked_count_.store(0, std::memory_order_release);
        for (size_t i = 0; i < un; ++i) {
            ufunc_slots_[i] = {};
            if (i < g_retained_ufunc_origs.size()) {
                g_retained_ufunc_origs[i].store(nullptr, std::memory_order_release);
            }
        }
        lifecycle_hooked_count_.store(0, std::memory_order_release);
        for (size_t i = 0; i < ln; ++i) lifecycle_slots_[i] = {};
        hooked_count_.store(0, std::memory_order_release);
        for (size_t i = 0; i < n; ++i) slots_[i] = {};
        SpfUe54ClassVTableHooker* exp = this;
        g_active_vtable_hooker.compare_exchange_strong(exp, nullptr, std::memory_order_acq_rel);
        bridge_ = nullptr;
        ctx_ = nullptr;
    } else {
        // Keep detaching_=true and preserve retained orig pointers + trampolines as transparent passthroughs
        // so sibling plugins (EFF/UE4SS) chained above SPF never crash or lose UE calls!
        if (!drained || !sec_unpatched) {
            native_show_section_detour_.DetachAndLeak();
        } else {
            orig_native_show_section_.store(nullptr, std::memory_order_release);
            native_show_section_detour_.ReleaseTrampoline();
        }
        if (!drained || !all_unpatched) {
            native_show_all_detour_.DetachAndLeak();
        } else {
            orig_native_show_all_.store(nullptr, std::memory_order_release);
            native_show_all_detour_.ReleaseTrampoline();
        }
        SpfLogger::Instance().Log(
            LogLevel::Info, "UE54",
            "UninstallAll preserved hook passthrough chain (in_flight=%u downstream_plugin_chained=%d)",
            in_flight_hooks_.load(std::memory_order_acquire),
            any_retained_by_other_plugin ? 1 : 0);
    }
    active_cdos_ = {};
    last_late_calib_ms_ = 0;
    last_native_calib_ms_ = 0;
    last_ctx_pruned_pc_weak_ = {};
    bfl_spf_api_hooked_ = false;
    last_bfl_scan_gobjects_count_ = -1;
    umg_controls_hooked_ = false;
    vtable_class_cache_.clear();
    ResetComponentDiscovery();
}

size_t SpfUe54ClassVTableHooker::RunInitialMeshBindOnce(
    SpfUe54LiveBridge& bridge,
    const Ue54DiscoveredCdos& cdos,
    SpfUeRuntime& runtime,
    const SpfStateStore& store,
    const ExprEvalContext& env_ctx,
    uint64_t now_ms) {
    if (discovery_started_ && !HasPendingDiscovery()) return 0;
    return TickLiveComponentDiscovery(bridge, cdos, runtime, store, env_ctx, false, now_ms);
}

bool SpfUe54ClassVTableHooker::IsTrackedComponentFast(const void* comp) const {
    if (!comp) return false;
    const uintptr_t p = reinterpret_cast<uintptr_t>(comp);
    const size_t h0 = static_cast<size_t>(((p >> 4) ^ (p >> 17)) & 4095u);
    const size_t h1 = static_cast<size_t>((((p >> 7) * 2654435761ULL) >> 20) & 4095u);
    return (tracked_bloom_[h0 >> 6].load(std::memory_order_relaxed) & (1ULL << (h0 & 63u))) != 0 &&
           (tracked_bloom_[h1 >> 6].load(std::memory_order_relaxed) & (1ULL << (h1 & 63u))) != 0;
}

bool SpfUe54ClassVTableHooker::IsAnimPpWatchedFast(const void* comp) const {
    if (!comp || anim_pp_watched_count_.load(std::memory_order_relaxed) == 0u) return false;
    const uintptr_t p = reinterpret_cast<uintptr_t>(comp);
    const size_t h0 = static_cast<size_t>(((p >> 4) ^ (p >> 17)) & 4095u);
    const size_t h1 = static_cast<size_t>((((p >> 7) * 2654435761ULL) >> 20) & 4095u);
    return (anim_pp_bloom_[h0 >> 6].load(std::memory_order_relaxed) & (1ULL << (h0 & 63u))) != 0 &&
           (anim_pp_bloom_[h1 >> 6].load(std::memory_order_relaxed) & (1ULL << (h1 & 63u))) != 0;
}

void SpfUe54ClassVTableHooker::RebuildTrackedBloom() {
    uint64_t tmp[64]{};
    uint64_t anim_tmp[64]{};
    uint32_t anim_cnt = 0;
    auto mark_pair = [](uint64_t (&arr)[64], uintptr_t p) {
        const size_t h0 = static_cast<size_t>(((p >> 4) ^ (p >> 17)) & 4095u);
        const size_t h1 = static_cast<size_t>((((p >> 7) * 2654435761ULL) >> 20) & 4095u);
        arr[h0 >> 6] |= (1ULL << (h0 & 63u));
        arr[h1 >> 6] |= (1ULL << (h1 & 63u));
    };
    for (const auto& [ch, rec] : tracked_comps_) {
        mark_pair(tmp, static_cast<uintptr_t>(ch));
        if (rec.needs_anim_pp_observe) {
            mark_pair(anim_tmp, static_cast<uintptr_t>(ch));
            ++anim_cnt;
        }
    }
    for (size_t i = 0; i < 64u; ++i) {
        tracked_bloom_[i].store(tmp[i], std::memory_order_release);
        anim_pp_bloom_[i].store(anim_tmp[i], std::memory_order_release);
    }
    anim_pp_watched_count_.store(anim_cnt, std::memory_order_release);
    tracked_comps_count_.store(tracked_comps_.size(), std::memory_order_release);
}

void SpfUe54ClassVTableHooker::RebuildModTargetWhitelist(const SpfStateStore& store, const SpfUeRuntime& runtime) {
    const bool has_global_mats = store.HasGlobalMaterialRules() && !runtime.MaterialModsOnly();
    const bool has_global_attach = store.HasGlobalAttachments();
    // Only GLOBAL-scope physics rules require Mode 2; mod-scoped physics stays in ultra-fast Mode 1!
    const bool has_global_phys = store.HasGlobalPhysicsRules();
    const uint64_t cur_gen = store.Generation();
    const uint8_t cur_flags = static_cast<uint8_t>(
        (has_global_mats ? 1u : 0u) |
        (has_global_attach ? 2u : 0u) |
        (has_global_phys ? 4u : 0u));
    if (whitelist_store_gen_.load(std::memory_order_acquire) == cur_gen &&
        whitelist_flags_cache_.load(std::memory_order_acquire) == cur_flags) {
        return; // Whitelist inputs unchanged: O(1) no-op (prevents slider-drag cache thrashing & log spam!)
    }

    // Temporarily disable whitelist while mutating open-addressed tables (wait-free linearizability).
    mod_whitelist_active_.store(0u, std::memory_order_release);
    physics_whitelist_active_.store(0u, std::memory_order_release);
    whitelist_epoch_.fetch_add(1ULL, std::memory_order_acq_rel);

    std::array<uint64_t, kWhitelistTableSize> mod_tbl{};
    std::array<uint64_t, kPhysicsWhitelistTableSize> phys_tbl{};
    uint32_t mod_count = 0;
    uint32_t phys_count = 0;
    bool has_wildcard = false;
    bool has_phys_wildcard = false;

    auto insert_hash = [](auto& tbl, uint32_t& count, uint64_t h) {
        if (h == 0ULL) h = 1ULL;
        const size_t mask = tbl.size() - 1u;
        size_t idx = static_cast<size_t>(h) & mask;
        for (size_t step = 0; step < tbl.size(); ++step) {
            const uint64_t cur = tbl[idx];
            if (cur == h) return;
            if (cur == 0ULL) {
                tbl[idx] = h;
                ++count;
                return;
            }
            idx = (idx + 1u) & mask;
        }
    };

    auto add_target_token = [&](std::string_view tok, bool has_phys) {
        const std::string t = TrimCopy(tok);
        if (t.empty()) return;
        if (t.find('*') != std::string::npos || t.find('?') != std::string::npos) {
            has_wildcard = true;
            if (has_phys) has_phys_wildcard = true;
            return;
        }
        const uint64_t h = Ue54ReflectionReader::HashShortNameLowerFnv1a(t);
        insert_hash(mod_tbl, mod_count, h);
        if (has_phys) insert_hash(phys_tbl, phys_count, h);
    };

    for (const auto& prog : store.Programs()) {
        if (!prog.valid) continue;
        const bool has_phys = !prog.physics_layers.empty();
        for (const auto& nm : prog.target_mesh_names) {
            add_target_token(nm, has_phys);
        }
        for (const auto& raw_path : prog.target_mesh_paths) {
            const std::string norm = NormalizeUePath(raw_path);
            if (norm.empty()) continue;
            if (norm.find('*') != std::string::npos || norm.find('?') != std::string::npos) {
                has_wildcard = true;
                if (has_phys) has_phys_wildcard = true;
                continue;
            }
            const size_t slash = norm.rfind('/');
            const std::string_view tail =
                (slash != std::string::npos) ? std::string_view(norm).substr(slash + 1u) : std::string_view(norm);
            const size_t dot = tail.rfind('.');
            if (dot != std::string_view::npos) {
                add_target_token(tail.substr(dot + 1u), has_phys);
                add_target_token(tail.substr(0u, dot), has_phys);
            } else {
                add_target_token(tail, has_phys);
            }
        }
    }

    for (size_t i = 0; i < kWhitelistTableSize; ++i) {
        mod_whitelist_hashes_[i].store(mod_tbl[i], std::memory_order_relaxed);
    }
    for (size_t i = 0; i < kPhysicsWhitelistTableSize; ++i) {
        physics_whitelist_hashes_[i].store(phys_tbl[i], std::memory_order_relaxed);
    }
    for (auto& slot : fname_verdict_cache_) {
        slot.store(0ULL, std::memory_order_relaxed);
    }

    const bool global_rules_bind_all = has_global_phys || has_global_mats || has_global_attach;

    // Detect if global rules are exclusively body-only physics (allows Mode 2 to also fast-reject crowd hair/head/acc!).
    bool body_only_global = has_global_phys && !has_global_mats && !has_global_attach;
    if (body_only_global) {
        static constexpr const char* kNonBodyRuleToks[] = {
            "hair", "pigtail", "bang", "ponytail", "hat", "head", "ear", "tail",
            "ribbon", "skirt", "cloth", "cape", "acc", "shoe", "glove",
        };
        for (const auto& prog : store.Programs()) {
            if (!prog.valid) continue;
            for (const auto& r : prog.rules) {
                if (r.simulate_profile_index < 0 || r.scope != RuleScope::Global) continue;
                if (!r.kawaii_tag_patterns.empty()) {
                    body_only_global = false;
                    break;
                }
                for (const auto& pat : r.bone_match_patterns) {
                    if (pat.empty() || pat[0] == '!') continue;
                    if (pat == "*" || pat == "**") {
                        body_only_global = false;
                        break;
                    }
                    const std::string low_p = ToLowerAscii(pat);
                    for (const char* tok : kNonBodyRuleToks) {
                        if (low_p.find(tok) != std::string::npos) {
                            body_only_global = false;
                            break;
                        }
                    }
                    if (!body_only_global) break;
                }
                if (!body_only_global) break;
            }
            if (!body_only_global) break;
        }
    }

    // Non-collapsing 3-mode whitelist:
    //   Mode 1: strict mod-only positive whitelist (up to 2048 targets)
    //   Mode 2: global rules active -> NEVER collapses! Still fast-passes mod targets & fast-rejects weapons/props/VFX!
    const uint8_t mod_wl_mode =
        (!has_wildcard && mod_count <= 2048u) ? (global_rules_bind_all ? 2u : 1u) : 0u;
    const bool enable_phys_wl = !has_global_phys && !has_phys_wildcard && phys_count <= 512u;

    physics_whitelist_count_.store(phys_count, std::memory_order_relaxed);
    global_body_only_filter_.store(body_only_global ? 1u : 0u, std::memory_order_release);
    whitelist_store_gen_.store(cur_gen, std::memory_order_release);
    whitelist_flags_cache_.store(cur_flags, std::memory_order_release);
    whitelist_epoch_.fetch_add(1ULL, std::memory_order_acq_rel);
    neg_asset_epoch_.fetch_add(1ULL, std::memory_order_release);
    physics_whitelist_active_.store(enable_phys_wl ? 1u : 0u, std::memory_order_release);
    mod_whitelist_active_.store(mod_wl_mode, std::memory_order_release);

    SpfLogger::Instance().Log(
        LogLevel::Info, "UE54",
        "Mod target whitelist rebuilt: mode=%u targets=%u physics_active=%d physics_targets=%u (global_rules=%d body_only=%d)",
        static_cast<unsigned>(mod_wl_mode), mod_count, enable_phys_wl ? 1 : 0, phys_count,
        global_rules_bind_all ? 1 : 0, body_only_global ? 1 : 0);
}

bool SpfUe54ClassVTableHooker::IsNonCharacterShortNameFast(std::string_view low, bool reject_non_body_parts) {
    if (low.empty()) return false;
    auto starts = [&](std::string_view p) { return low.size() >= p.size() && low.substr(0, p.size()) == p; };
    auto has = [&](std::string_view s) { return low.find(s) != std::string_view::npos; };
    if (starts("wp_") || starts("sm_") || starts("fx_") || starts("vfx_") ||
        starts("prop_") || starts("env_") || starts("door_") ||
        has("sk_wp_") || has("weapon") || has("niagara") || has("foliage") ||
        has("projectile") || has("bullet") || has("decal")) {
        return true;
    }
    if (reject_non_body_parts && !has("body") && !has("torso")) {
        static constexpr std::string_view kNonBody[] = {
            "hair", "head", "face", "hat", "shoe", "equip", "glove", "bag", "glass", "acc_", "_acc"
        };
        for (std::string_view tok : kNonBody) {
            if (has(tok)) return true;
        }
    }
    return false;
}

bool SpfUe54ClassVTableHooker::ProbeModWhitelistHashLockFree(uint64_t h) const {
    if (h == 0ULL) h = 1ULL;
    const size_t mask = kWhitelistTableSize - 1u;
    size_t idx = static_cast<size_t>(h) & mask;
    for (size_t step = 0; step < kWhitelistTableSize; ++step) {
        const uint64_t cur = mod_whitelist_hashes_[idx].load(std::memory_order_relaxed);
        if (cur == 0ULL) return false;
        if (cur == h) return true;
        idx = (idx + 1u) & mask;
    }
    return false;
}

bool SpfUe54ClassVTableHooker::ProbePhysicsWhitelistHashLockFree(uint64_t h) const {
    if (h == 0ULL) h = 1ULL;
    const size_t mask = kPhysicsWhitelistTableSize - 1u;
    size_t idx = static_cast<size_t>(h) & mask;
    for (size_t step = 0; step < kPhysicsWhitelistTableSize; ++step) {
        const uint64_t cur = physics_whitelist_hashes_[idx].load(std::memory_order_relaxed);
        if (cur == 0ULL) return false;
        if (cur == h) return true;
        idx = (idx + 1u) & mask;
    }
    return false;
}

bool SpfUe54ClassVTableHooker::ShouldFastSkipNonModSectionAssetLockFree(const void* asset) const {
    if (!asset || !bridge_) return false;
    const uint64_t ep = whitelist_epoch_.load(std::memory_order_acquire);
    const uint8_t wl_mode = mod_whitelist_active_.load(std::memory_order_acquire);
    if (wl_mode == 1u) {
        return ShouldFastSkipAssetLockFree(asset);
    }
    if (wl_mode == 2u) {
        if (ctx_ && ctx_->store.Generation() != whitelist_store_gen_.load(std::memory_order_acquire)) {
            return false;
        }
        const auto& refl = bridge_->Reflection();
        const auto& prof = refl.Profile();
        if (!IsFastHotPtr(asset, prof.uobj_name + sizeof(UeFName))) return false;
        const UeFName live_fn = ReadField<UeFName>(asset, prof.uobj_name);
        if (live_fn.comparison_index <= 0) return false;
        uint64_t h = 0;
        if (!refl.HashFNameLowerZeroAlloc(live_fn, h)) return false;
        const bool in_mod_wl = ProbeModWhitelistHashLockFree(h);
        if (whitelist_epoch_.load(std::memory_order_acquire) != ep) return false;
        return !in_mod_wl;
    }
    return ShouldFastSkipAssetLockFree(asset);
}

bool SpfUe54ClassVTableHooker::ShouldFastSkipAssetLockFree(const void* asset) const {
    if (!asset || !bridge_) return false;
    const uint64_t ep = whitelist_epoch_.load(std::memory_order_acquire);
    const uint8_t wl_mode = mod_whitelist_active_.load(std::memory_order_acquire);
    if (wl_mode != 0u) {
        if (ctx_ && ctx_->store.Generation() != whitelist_store_gen_.load(std::memory_order_acquire)) {
            return false; // Store generation updated without whitelist rebuild yet -> safe slow path!
        }
        const auto& refl = bridge_->Reflection();
        const auto& prof = refl.Profile();
        if (!IsFastHotPtr(asset, prof.uobj_name + sizeof(UeFName))) return false;
        const UeFName live_fn = ReadField<UeFName>(asset, prof.uobj_name);
        if (live_fn.comparison_index <= 0) return false;

        auto eval_allowed = [&](const UeFName& fn, bool& out_allowed) -> bool {
            if (wl_mode == 1u) {
                uint64_t h = 0;
                if (!refl.HashFNameLowerZeroAlloc(fn, h)) return false;
                out_allowed = ProbeModWhitelistHashLockFree(h);
                return true;
            }
            // Mode 2 (non-collapsing global rules): pass modded targets immediately, reject weapons/props/VFX
            // (and non-body parts when global physics is body-only) in ~18ns without mutex or heap alloc!
            char low_buf[160];
            size_t low_len = 0;
            uint64_t h = 0;
            if (!refl.ReadFNameAsciiLowerZeroAlloc(fn, low_buf, sizeof(low_buf), low_len, h)) return false;
            if (ProbeModWhitelistHashLockFree(h)) {
                out_allowed = true;
                return true;
            }
            const bool body_only = global_body_only_filter_.load(std::memory_order_relaxed) != 0u;
            const bool fast_non_char = IsNonCharacterShortNameFast(std::string_view(low_buf, low_len), body_only);
            out_allowed = !fast_non_char;
            return true;
        };

        // L1 1.5ns direct-mapped FName::ComparisonIndex verdict cache (only for number == 0 assets, 99.99% of UE meshes!)
        const uint64_t ep_tag = ep & 0x3FFFFFFFULL;
        const uint32_t cidx = static_cast<uint32_t>(live_fn.comparison_index);
        if (live_fn.number == 0) {
            const size_t vidx = static_cast<size_t>((cidx ^ (cidx >> 11)) & (kFNameVerdictCacheSize - 1u));
            const uint64_t packed = fname_verdict_cache_[vidx].load(std::memory_order_relaxed);
            if ((packed & (1ULL << 63)) != 0ULL &&
                static_cast<uint32_t>(packed & 0xFFFFFFFFULL) == cidx &&
                ((packed >> 32) & 0x3FFFFFFFULL) == ep_tag) {
                const bool allowed = (packed & (1ULL << 62)) != 0ULL;
                if (whitelist_epoch_.load(std::memory_order_acquire) != ep) return false;
                if (!allowed) return true;
                return (wl_mode == 2u) ? IsRejectedAssetLockFree(asset) : false;
            }
            bool allowed = true;
            if (!eval_allowed(live_fn, allowed)) return IsRejectedAssetLockFree(asset);
            if (whitelist_epoch_.load(std::memory_order_acquire) != ep) return false;
            const uint64_t new_packed =
                (1ULL << 63) |
                (allowed ? (1ULL << 62) : 0ULL) |
                (ep_tag << 32) |
                static_cast<uint64_t>(cidx);
            fname_verdict_cache_[vidx].store(new_packed, std::memory_order_relaxed);
            if (!allowed) return true;
            return (wl_mode == 2u) ? IsRejectedAssetLockFree(asset) : false;
        }
        // Non-zero FName::number (rare duplicated asset): evaluate directly without verdict cache aliasing!
        bool allowed = true;
        if (!eval_allowed(live_fn, allowed)) return IsRejectedAssetLockFree(asset);
        if (whitelist_epoch_.load(std::memory_order_acquire) != ep) return false;
        if (!allowed) return true;
        return (wl_mode == 2u) ? IsRejectedAssetLockFree(asset) : false;
    }
    return IsRejectedAssetLockFree(asset);
}

bool SpfUe54ClassVTableHooker::ShouldFastSkipPreHookAssetLockFree(const void* asset) const {
    if (!asset || !bridge_) return false;
    const uint64_t ep = whitelist_epoch_.load(std::memory_order_acquire);
    if (physics_whitelist_active_.load(std::memory_order_acquire) != 0u) {
        if (ctx_ && ctx_->store.Generation() != whitelist_store_gen_.load(std::memory_order_acquire)) {
            return false;
        }
        if (physics_whitelist_count_.load(std::memory_order_relaxed) == 0u) {
            return whitelist_epoch_.load(std::memory_order_acquire) == ep;
        }
        // First reject all non-mod meshes via L1 fname_verdict_cache_ (~1.5 ns)!
        if (ShouldFastSkipAssetLockFree(asset)) return true;
        // Asset is a modded mesh (e.g. Alf/Munin/Ashley/Rosy): only meshes with [PhysicsLayer*] need PreHook!
        const auto& refl = bridge_->Reflection();
        const auto& prof = refl.Profile();
        if (!IsFastHotPtr(asset, prof.uobj_name + sizeof(UeFName))) return false;
        const UeFName live_fn = ReadField<UeFName>(asset, prof.uobj_name);
        uint64_t h = 0;
        if (!refl.HashFNameLowerZeroAlloc(live_fn, h)) return false;
        const bool in_phys = ProbePhysicsWhitelistHashLockFree(h);
        if (whitelist_epoch_.load(std::memory_order_acquire) != ep) return false;
        return !in_phys;
    }
    if (mod_whitelist_active_.load(std::memory_order_acquire) == 2u &&
        global_body_only_filter_.load(std::memory_order_acquire) != 0u) {
        // Mode-2 global body-only physics: reuse L1 name-based fast-skip for crowd hair/weapons/props!
        return ShouldFastSkipAssetLockFree(asset);
    }
    return IsRejectedAssetLockFree(asset);
}

bool SpfUe54ClassVTableHooker::IsRejectedAssetLockFree(const void* asset) const {
    if (!asset || !bridge_) return false;
    const auto& prof = bridge_->Reflection().Profile();
    if (!IsFastHotPtr(asset, prof.uobj_name + sizeof(UeFName))) return false;
    const uintptr_t p = reinterpret_cast<uintptr_t>(asset);
    const size_t idx = static_cast<size_t>(((p >> 5) ^ (p >> 16)) & (kNegAssetCacheSize - 1u));
    const auto& slot = neg_asset_cache_[idx];
    const uint64_t s1 = slot.seq.load(std::memory_order_acquire);
    if ((s1 & 1ULL) != 0ULL) return false;
    const uintptr_t sp = slot.asset_ptr;
    const uint64_t ep = slot.epoch;
    const int32_t fc = slot.fname_comp_idx;
    const int32_t fn = slot.fname_number;
    std::atomic_thread_fence(std::memory_order_acquire);
    if (slot.seq.load(std::memory_order_relaxed) != s1) return false;
    if (sp != p || ep != neg_asset_epoch_.load(std::memory_order_relaxed)) return false;
    // ABA-safe live FName verification: if UE GC reused this address for a different USkeletalMesh, FName differs!
    const UeFName live_fn = ReadField<UeFName>(asset, prof.uobj_name);
    return live_fn.comparison_index == fc && live_fn.number == fn;
}

void SpfUe54ClassVTableHooker::RecordNegativeAssetLocked(const void* asset, const Ue54ReflectionReader& refl) {
    if (!asset) return;
    const auto& prof = refl.Profile();
    if (!IsFastHotPtr(asset, prof.uobj_name + sizeof(UeFName))) return;
    const UeFName live_fn = ReadField<UeFName>(asset, prof.uobj_name);
    const uintptr_t p = reinterpret_cast<uintptr_t>(asset);
    const size_t idx = static_cast<size_t>(((p >> 5) ^ (p >> 16)) & (kNegAssetCacheSize - 1u));
    auto& slot = neg_asset_cache_[idx];
    const uint64_t s = slot.seq.load(std::memory_order_relaxed);
    slot.seq.store(s + 1ULL, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    slot.asset_ptr = p;
    slot.epoch = neg_asset_epoch_.load(std::memory_order_relaxed);
    slot.fname_comp_idx = live_fn.comparison_index;
    slot.fname_number = live_fn.number;
    slot.seq.store(s + 2ULL, std::memory_order_release);
}

void SpfUe54ClassVTableHooker::ResetComponentDiscovery() {
    discovery_started_ = false;
    sweep_end_ = 0;
    last_num_elements_ = 0;
    rotating_cursor_ = 0;
    skinned_mesh_class_ = nullptr;
    poseable_mesh_class_ = nullptr;
    // Preserve vtable_class_cache_ across F10 reloads (C++ vtables never change for process lifetime).
    asset_info_cache_.clear();
    asset_cache_generation_ = UINT64_MAX;
    tracked_comps_.clear();
    inspector_snapshot_comps_.clear();
    last_ctx_pruned_pc_weak_ = {};
    InvalidateNegativeAssetCache();
    for (auto& w : tracked_bloom_) w.store(0ULL, std::memory_order_release);
    for (auto& w : anim_pp_bloom_) w.store(0ULL, std::memory_order_release);
    anim_pp_watched_count_.store(0u, std::memory_order_release);
    tracked_comps_count_.store(0u, std::memory_order_release);
}

void SpfUe54ClassVTableHooker::RefreshPlayerPawnOwnership(SpfUe54LiveBridge& bridge, SpfUeRuntime& runtime) {
    const auto& refl = bridge.Reflection();
    void* player_pawn = bridge.GetCachedPlayerPawn();
    for (const auto& [ch, rec] : tracked_comps_) {
        void* alive = refl.ResolveWeak(rec.comp_weak);
        if (!alive) continue;
        const void* outer = refl.GetObjectOuter(alive);
        const bool is_pawn = (player_pawn != nullptr && outer == player_pawn);
        runtime.UpdateComponentPlayerPawnFlag(ch, is_pawn);
    }
}

EntitySource SpfUe54ClassVTableHooker::ClassifyEntitySourceFromOuter(
    const Ue54ReflectionReader& refl,
    const void* comp,
    const void* player_pawn) {
    const void* outer = refl.GetObjectOuter(comp);
    if (!outer) return EntitySource::World;
    // 100% deterministic UE native ownership check via PlayerController::K2_GetPawn()!
    if (player_pawn && outer == player_pawn) {
        return EntitySource::World;
    }
    const std::string outer_name = ToLowerAscii(refl.GetObjectName(outer));
    const std::string outer_cls = ToLowerAscii(refl.GetClassName(outer));
    auto has_any = [&](std::initializer_list<const char*> toks) {
        for (const char* t : toks) {
            if (outer_name.find(t) != std::string::npos || outer_cls.find(t) != std::string::npos) return true;
        }
        return false;
    };
    if (has_any({"presental", "teamshow", "roleshow", "charshow", "preview", "lobby", "roleview", "ui_", "showcase", "wardrobe", "gacha"})) {
        return EntitySource::Ui;
    }
    if (has_any({"plot", "cutscene", "sequence", "cine", "interacting", "dealer", "scenario"})) {
        return EntitySource::Cutscene;
    }
    if (has_any({"npc"})) {
        return EntitySource::Npc;
    }
    return EntitySource::World;
}

uint8_t SpfUe54ClassVTableHooker::ClassifyMeshComponentKind(
    const Ue54ReflectionReader& refl,
    const void* obj,
    void** vt_skinned,
    void** vt_skeletal,
    void** vt_poseable,
    bool auto_hook_new_vtable) const {
    const auto& prof = refl.Profile();
    void** vt = ReadField<void**>(obj, prof.uobj_vtable);
    if (!vt) return 0;

    if (vt_poseable != nullptr && vt == vt_poseable) return 2;
    if ((vt_skeletal != nullptr && vt == vt_skeletal) || (vt_skinned != nullptr && vt == vt_skinned)) return 1;

    if (auto it = vtable_class_cache_.find(vt); it != vtable_class_cache_.end()) {
        return it->second;
    }

    uint8_t mesh_kind = 0;
    if (IsReadable(obj, prof.uobj_class + sizeof(void*))) {
        const void* cls = refl.GetObjectClass(obj);
        for (int depth = 0; cls && depth < 32; ++depth) {
            if (!IsReadable(cls, prof.ustruct_super + sizeof(void*))) break;
            if (poseable_mesh_class_ && cls == poseable_mesh_class_) { mesh_kind = 2; break; }
            if (skinned_mesh_class_ && cls == skinned_mesh_class_) { mesh_kind = 1; break; }
            const std::string cname = refl.GetObjectName(cls);
            if (EqualsIgnoreCase(cname, "PoseableMeshComponent")) { mesh_kind = 2; break; }
            if (EqualsIgnoreCase(cname, "SkinnedMeshComponent") ||
                EqualsIgnoreCase(cname, "SkeletalMeshComponent")) {
                mesh_kind = 1;
                break;
            }
            cls = ReadField<const void*>(cls, prof.ustruct_super);
        }
    }
    vtable_class_cache_[vt] = mesh_kind;
    if (mesh_kind != 0 && auto_hook_new_vtable && bridge_ != nullptr && ctx_ != nullptr) {
        auto* mut_this = const_cast<SpfUe54ClassVTableHooker*>(this);
        void* mut_obj = const_cast<void*>(obj);
        mut_this->HookLifecycleVTable(mut_obj, active_cdos_, bridge_, ctx_);
        // Only attach fallback ProcessEvent hook on newly seen subclass if BOTH C++ detour & UFunction::Func are absent!
        if (!HasNativeShowMaterialSectionHook() && !HasScriptStepHook()) {
            mut_this->HookObjectVTable(mut_obj, bridge_, ctx_, true);
        }
    }
    return mesh_kind;
}

static bool IsNonCharacterMesh(std::string_view path, std::string_view name) {
    return (path.find("/weapon/") != std::string::npos ||
            path.find("/prop/") != std::string::npos ||
            path.find("/scene/") != std::string::npos ||
            path.find("/vfx/") != std::string::npos ||
            name.rfind("wp_", 0) == 0 ||
            name.find("sk_wp_") != std::string::npos);
}

bool SpfUe54ClassVTableHooker::InspectCandidateComponent(
    void* obj,
    void** vt_skinned,
    void** vt_skeletal,
    void** vt_poseable,
    const Ue54DiscoveredCdos& cdos,
    SpfUe54LiveBridge& bridge,
    SpfUeRuntime& runtime,
    const SpfStateStore& store,
    const ExprEvalContext& env_ctx,
    uint64_t now_ms) {
    if (!obj || obj == cdos.skinned_mesh_cdo || obj == cdos.skeletal_mesh_cdo || obj == cdos.poseable_mesh_cdo) {
        return false;
    }
    const auto& refl = bridge.Reflection();
    const auto& prof = refl.Profile();
    if (prof.skinned_mesh_asset == 0) return false;
    if (!IsFastHotPtr(obj, prof.uobj_class + sizeof(void*))) return false;

    const uint8_t mesh_kind = ClassifyMeshComponentKind(refl, obj, vt_skinned, vt_skeletal, vt_poseable, true);
    if (mesh_kind == 0) return false;

    // Zero-syscall fast path on GameThread-guaranteed live UObjects; skip CDO / Archetype templates!
    if (!IsFastHotPtr(obj, prof.skinned_mesh_asset + sizeof(void*))) return false;
    constexpr uint32_t kSkipObjectFlags = 0x00000010u | 0x00000020u; // RF_ClassDefaultObject | RF_ArchetypeObject
    const uint32_t obj_flags = ReadField<uint32_t>(obj, prof.uobj_flags);
    if ((obj_flags & kSkipObjectFlags) != 0) return false;

    void* asset = ReadField<void*>(obj, prof.skinned_mesh_asset);
    if (!asset || !IsFastHotPtr(asset, prof.uobj_outer + 8) || !refl.IsObjectAlive(asset)) return false;

    const UeComponentHandle ch = reinterpret_cast<UeComponentHandle>(obj);
    if (auto it = tracked_comps_.find(ch); it != tracked_comps_.end()) {
        if (it->second.last_skinned_asset == asset && refl.ResolveWeak(it->second.comp_weak) == obj) {
            return false; // Already bound with the exact same SkinnedAsset!
        }
        if (it->second.last_skinned_asset != nullptr && it->second.last_skinned_asset != asset) {
            bridge.EvictComponentCaches(ch);
        }
    }

    // Auto-invalidate O(1) USkinnedAsset* cache whenever mod generation changes (F10 reload).
    const uint64_t cur_gen = store.Generation();
    if (asset_cache_generation_ != cur_gen) {
        asset_info_cache_.clear();
        asset_cache_generation_ = cur_gen;
        if (whitelist_store_gen_.load(std::memory_order_relaxed) != cur_gen) {
            RebuildModTargetWhitelist(store, runtime);
        }
    }

    // O(1) GC-safe USkinnedAsset* lookup: skips outer-chain FName walks + MatchMesh on repeated unmodded meshes (~5 ns)!
    CachedAssetInfo* cached_info = nullptr;
    if (auto ait = asset_info_cache_.find(asset); ait != asset_info_cache_.end()) {
        if (refl.ResolveWeak(ait->second.asset_weak) == asset) {
            cached_info = &ait->second;
            ++asset_cache_hits_;
        } else {
            asset_info_cache_.erase(ait);
        }
    }
    if (!cached_info) {
        const std::string fp = NormalizeUePath(refl.GetFullObjectPath(asset));
        const std::string sn = refl.GetObjectName(asset);
        if (fp.empty() && sn.empty()) return false;
        if (asset_info_cache_.size() >= 4096) asset_info_cache_.clear();
        CachedAssetInfo ci;
        ci.asset_weak = refl.MakeWeak(asset);
        ci.full_path = fp;
        ci.lower_path = ToLowerAscii(fp);
        ci.short_name = sn;
        const auto matches = store.MatchMesh(fp, sn);
        ci.matches_mod = !matches.empty();
        // Only bind character skeletal meshes for global physics/material rules:
        // prevents 400+ open-world doors/trees/weapons/props from bloating tracked_comps_ & stalling GameThread!
        const std::string low_sn = ToLowerAscii(sn);
        const bool is_prop_or_weapon = IsNonCharacterMesh(ci.lower_path, low_sn);
        const bool is_hero = (ci.lower_path.find("/hero/") != std::string::npos);
        const bool is_non_body_part =
            (low_sn.find("body") == std::string::npos &&
             low_sn.find("torso") == std::string::npos &&
             (low_sn.find("hair") != std::string::npos ||
              low_sn.find("head") != std::string::npos ||
              low_sn.find("face") != std::string::npos ||
              low_sn.find("hat") != std::string::npos ||
              low_sn.find("shoe") != std::string::npos ||
              low_sn.find("equip") != std::string::npos ||
              low_sn.find("glove") != std::string::npos ||
              low_sn.find("bag") != std::string::npos ||
              low_sn.find("glass") != std::string::npos ||
              low_sn.find("acc_") != std::string::npos ||
              low_sn.find("_acc") != std::string::npos));
        // Keep all playable /hero/ meshes (for Material Editor) + character bodies;
        // exclude city crowd NPC hair/head/face/hat/shoes/equip from global tracking.
        ci.matches_global_target =
            !is_prop_or_weapon &&
            (is_hero ||
             (!is_non_body_part &&
              (ci.lower_path.find("/charres/") != std::string::npos ||
               ci.lower_path.find("/npc/") != std::string::npos ||
               low_sn.find("body") != std::string::npos)));
        cached_info = &(asset_info_cache_[asset] = std::move(ci));
    }

    const std::string& full_path = cached_info->full_path;
    const std::string& short_name = cached_info->short_name;

    const bool managed = cached_info->matches_mod;
    const bool global_candidate = cached_info->matches_global_target &&
        (store.HasGlobalPhysicsRules() || store.HasGlobalAttachments() ||
         (store.HasGlobalMaterialRules() && !runtime.MaterialModsOnly()));
    if (managed || global_candidate) {
        void* player_pawn = bridge.GetCachedPlayerPawn();
        const void* outer = refl.GetObjectOuter(obj);
        const bool is_pawn = (player_pawn != nullptr && outer == player_pawn);
        const EntitySource src = ClassifyEntitySourceFromOuter(refl, obj, player_pawn);
        const bool is_poseable = (mesh_kind == 2);
        const std::string outer_name = outer ? refl.GetObjectName(outer) : std::string{};
        const UeWeakObjectHandle comp_weak = refl.MakeWeak(obj);
        const bool bound = runtime.OnComponentMeshBound(
            ch, full_path, short_name, src, is_poseable, false, store, env_ctx, is_pawn, now_ms,
            outer_name, comp_weak.object_index, comp_weak.serial_number);
        if (bound) {
            inspector_snapshot_comps_.erase(ch);
            bool needs_anim_pp = store.HasGlobalPhysicsRules();
            if (!needs_anim_pp && managed) {
                const auto mprogs = store.MatchMesh(full_path, short_name);
                for (const auto* mp : mprogs) {
                    if (mp && (!mp->physics_layers.empty() || !mp->anim_vars.empty() || !mp->physics_profiles.empty())) {
                        needs_anim_pp = true;
                        break;
                    }
                }
            }
            const auto prev_it = tracked_comps_.find(ch);
            const bool prev_existed = (prev_it != tracked_comps_.end());
            const bool prev_needs_anim_pp = prev_existed && prev_it->second.needs_anim_pp_observe;
            const bool prev_has_registered = prev_existed && prev_it->second.has_registered;
            tracked_comps_[ch] = {comp_weak, asset, full_path, short_name, now_ms, needs_anim_pp, prev_has_registered};
            if (prev_existed && prev_needs_anim_pp != needs_anim_pp) {
                RebuildTrackedBloom();
            } else if (!prev_existed) {
                // Insertion only sets bits. Rebuild on removal or flag change because components may share bits.
                const size_t h0 = static_cast<size_t>(((ch >> 4) ^ (ch >> 17)) & 4095u);
                const size_t h1 = static_cast<size_t>((((ch >> 7) * 2654435761ULL) >> 20) & 4095u);
                tracked_bloom_[h0 >> 6].fetch_or(1ULL << (h0 & 63u), std::memory_order_release);
                tracked_bloom_[h1 >> 6].fetch_or(1ULL << (h1 & 63u), std::memory_order_release);
                if (needs_anim_pp) {
                    anim_pp_bloom_[h0 >> 6].fetch_or(1ULL << (h0 & 63u), std::memory_order_release);
                    anim_pp_bloom_[h1 >> 6].fetch_or(1ULL << (h1 & 63u), std::memory_order_release);
                    anim_pp_watched_count_.fetch_add(1u, std::memory_order_release);
                }
                tracked_comps_count_.store(tracked_comps_.size(), std::memory_order_release);
            }
            if (managed) {
                const std::string outer_cls = outer ? refl.GetClassName(outer) : "none";
                const int32_t lods = bridge.CachedNumLodsForComponent(ch);
                SpfLogger::Instance().Log(
                    LogLevel::Info, "UE54",
                    "Bound live mesh comp=0x%llX asset=%s outer=%s(%s) source=%d is_pawn=%d lods=%d (total_tracked=%zu)",
                    static_cast<unsigned long long>(ch), full_path.c_str(),
                    outer_name.empty() ? "none" : outer_name.c_str(), outer_cls.c_str(),
                    static_cast<int>(src), is_pawn ? 1 : 0, lods, tracked_comps_.size());
                return true;
            }
        } else if (!managed) {
            RecordNegativeAssetLocked(asset, refl);
        }
    } else {
        if (tracked_comps_.erase(ch) > 0) {
            RebuildTrackedBloom();
            runtime.OnComponentUnregistered(ch, true);
            bridge.EvictComponentCaches(ch);
        }
        // Record unmodded asset in lock-free negative cache so every future OnRegister, SetSkeletalMesh,
        // ShowMaterialSection, and PreHook on this mesh skips in ~4 ns with ZERO locks & ZERO inspector bloat!
        RecordNegativeAssetLocked(asset, refl);
    }

    return false;
}

bool SpfUe54ClassVTableHooker::TryBindSingleComponentOnDemand(
    void* obj,
    SpfUe54LiveBridge& bridge,
    const Ue54DiscoveredCdos& cdos,
    SpfUeRuntime& runtime,
    const SpfStateStore& store,
    const ExprEvalContext& env_ctx,
    uint64_t now_ms) {
    if (!obj) return false;
    const auto& refl = bridge.Reflection();
    const auto& prof = refl.Profile();
    if (prof.skinned_mesh_asset == 0) return false;

    void** vt_skinned = cdos.skinned_mesh_cdo ? ReadField<void**>(cdos.skinned_mesh_cdo, prof.uobj_vtable) : nullptr;
    void** vt_skeletal = cdos.skeletal_mesh_cdo ? ReadField<void**>(cdos.skeletal_mesh_cdo, prof.uobj_vtable) : nullptr;
    void** vt_poseable = cdos.poseable_mesh_cdo ? ReadField<void**>(cdos.poseable_mesh_cdo, prof.uobj_vtable) : nullptr;
    if (!vt_skinned && !vt_skeletal && !vt_poseable) return false;

    if (!skinned_mesh_class_ && cdos.skinned_mesh_cdo) {
        skinned_mesh_class_ = refl.GetObjectClass(cdos.skinned_mesh_cdo);
    }
    if (!poseable_mesh_class_ && cdos.poseable_mesh_cdo) {
        poseable_mesh_class_ = refl.GetObjectClass(cdos.poseable_mesh_cdo);
    }
    return InspectCandidateComponent(
        obj, vt_skinned, vt_skeletal, vt_poseable, cdos, bridge, runtime, store, env_ctx, now_ms);
}

size_t SpfUe54ClassVTableHooker::TickLiveComponentDiscovery(
    SpfUe54LiveBridge& bridge,
    const Ue54DiscoveredCdos& cdos,
    SpfUeRuntime& runtime,
    const SpfStateStore& store,
    const ExprEvalContext& env_ctx,
    bool force_full_sweep,
    uint64_t now_ms) {
    const auto& refl = bridge.Reflection();
    const auto& prof = refl.Profile();
    const auto& syms = refl.Symbols();
    if (!syms.gobjects || !syms.gnames || prof.skinned_mesh_asset == 0 || prof.gobjects_chunk_size == 0) {
        sweep_end_ = 0;
        return 0;
    }

    // 1) Validate existing tracked components (0 VirtualQuery syscalls: FUObjectArray weak check is GameThread-safe!)
    size_t newly_bound = 0;
    bool dropped_component = false;
    void** vt_skinned = cdos.skinned_mesh_cdo ? ReadField<void**>(cdos.skinned_mesh_cdo, prof.uobj_vtable) : nullptr;
    void** vt_skeletal = cdos.skeletal_mesh_cdo ? ReadField<void**>(cdos.skeletal_mesh_cdo, prof.uobj_vtable) : nullptr;
    void** vt_poseable = cdos.poseable_mesh_cdo ? ReadField<void**>(cdos.poseable_mesh_cdo, prof.uobj_vtable) : nullptr;
    if (!vt_skinned && !vt_skeletal && !vt_poseable) {
        sweep_end_ = 0;
        return 0;
    }

    if (!skinned_mesh_class_ && cdos.skinned_mesh_cdo) {
        skinned_mesh_class_ = refl.GetObjectClass(cdos.skinned_mesh_cdo);
    }
    if (!poseable_mesh_class_ && cdos.poseable_mesh_cdo) {
        poseable_mesh_class_ = refl.GetObjectClass(cdos.poseable_mesh_cdo);
    }

    // Validate existing bindings once at the start of a pass, not on each continuation.
    if (!HasPendingDiscovery() || force_full_sweep) {
        std::vector<void*> changed;
        bool tracked_bloom_dirty = false;
        for (auto it = tracked_comps_.begin(); it != tracked_comps_.end(); ) {
            void* alive = refl.ResolveWeak(it->second.comp_weak);
            if (!alive || !IsFastHotPtr(alive, prof.skinned_mesh_asset + sizeof(void*))) {
                const UeComponentHandle dead_ch = it->first;
                it = tracked_comps_.erase(it);
                tracked_bloom_dirty = true;
                runtime.OnComponentUnregistered(dead_ch, true);
                bridge.EvictComponentCaches(dead_ch);
                dropped_component = true;
                continue;
            }
            void* cur_asset = ReadField<void*>(alive, prof.skinned_mesh_asset);
            if (cur_asset != it->second.last_skinned_asset) {
                if (!cur_asset) {
                    const UeComponentHandle dead_ch = it->first;
                    it = tracked_comps_.erase(it);
                    tracked_bloom_dirty = true;
                    runtime.OnComponentUnregistered(dead_ch, true);
                    bridge.EvictComponentCaches(dead_ch);
                    dropped_component = true;
                    continue;
                }
                changed.push_back(alive);
            }
            ++it;
        }
        if (tracked_bloom_dirty) RebuildTrackedBloom();

        for (void* obj : changed) {
            if (InspectCandidateComponent(obj, vt_skinned, vt_skeletal, vt_poseable, cdos, bridge,
                                          runtime, store, env_ctx, now_ms)) ++newly_bound;
        }
    }

    // A map change can add hundreds of thousands of slots at once. Bound both
    // appended ranges and recycled slots, including the final lifecycle catch-up.
    if (!IsFastHotPtr(syms.gobjects, prof.gobjects_num_elements + 4)) {
        sweep_end_ = 0;
        return newly_bound;
    }
    const int32_t num_elems = std::min<int32_t>(
        ReadField<int32_t>(syms.gobjects, prof.gobjects_num_elements), 2'000'000);
    const auto* chunks = ReadField<const uint8_t* const*>(syms.gobjects, prof.gobjects_objects_ptr);
    if (num_elems <= 0 || !chunks) {
        sweep_end_ = 0;
        return newly_bound;
    }

    constexpr int32_t kSlotsPerTick = 16384;
    const bool restart = !discovery_started_ || force_full_sweep || dropped_component;
    if (restart) {
        discovery_started_ = true;
        rotating_cursor_ = 0;
        last_num_elements_ = num_elems;
        sweep_end_ = num_elems;
    }
    last_num_elements_ = std::min(last_num_elements_, num_elems);
    sweep_end_ = std::min(sweep_end_, num_elems);

    int32_t budget = kSlotsPerTick;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(1000);
    // Most objects in a chunk are unrelated to meshes. Cache only confirmed
    // negative vtables within this slice. Hash collisions merely require another lookup.
    std::array<void**, 128> non_mesh{};
    auto scan_range = [&](int32_t& cursor, int32_t end) {
        while (cursor < end && budget > 0) {
            const auto idx = static_cast<uint32_t>(cursor);
            const uint32_t offset = idx % prof.gobjects_chunk_size;
            const uint8_t* chunk = chunks[idx / prof.gobjects_chunk_size];
            const int32_t batch = std::min({end - cursor, budget, 256,
                static_cast<int32_t>(prof.gobjects_chunk_size - offset)});
            if (batch <= 0) break;
            budget -= batch;
            if (!chunk) {
                cursor += batch;
                continue;
            }
            const uint8_t* item = chunk + static_cast<size_t>(offset) * prof.fuobject_item_size;
            const int32_t stop = cursor + batch;
            while (cursor < stop) {
                void* obj = ReadField<void*>(item, prof.fuobject_item_object);
                const uint32_t flags = ReadField<uint32_t>(item, prof.fuobject_item_flags);
                item += prof.fuobject_item_size;
                ++cursor;
                if (!obj || (flags & prof.garbage_flags_mask) ||
                    !IsFastHotPtr(obj, prof.uobj_class + sizeof(void*))) continue;
                void** vt = ReadField<void**>(obj, prof.uobj_vtable);
                if (!vt) continue;
                auto& rejected = non_mesh[(reinterpret_cast<uintptr_t>(vt) >> 4) & (non_mesh.size() - 1)];
                if (rejected == vt) continue;
                if (vt != vt_skinned && vt != vt_skeletal && vt != vt_poseable &&
                    !ClassifyMeshComponentKind(refl, obj, vt_skinned, vt_skeletal, vt_poseable, true)) {
                    rejected = vt;
                    continue;
                }
                // Lock-free ~1.5ns positive-whitelist pre-filter BEFORE InspectCandidateComponent!
                // Eliminates 99.9% of non-mod meshes inside the 385k world-load catch-up sweep!
                if (!IsTrackedComponentFast(obj) &&
                    IsFastHotPtr(obj, prof.skinned_mesh_asset + sizeof(void*))) {
                    void* pre_asset = ReadField<void*>(obj, prof.skinned_mesh_asset);
                    if (!pre_asset || ShouldFastSkipAssetLockFree(pre_asset)) continue;
                }
                if (InspectCandidateComponent(obj, vt_skinned, vt_skeletal, vt_poseable, cdos,
                                              bridge, runtime, store, env_ctx, now_ms)) {
                    ++newly_bound;
                }
                // A single Blueprint or material bind may be expensive. Yield before binding another.
                if (std::chrono::steady_clock::now() >= deadline) {
                    budget = 0;
                    return;
                }
            }
            if (std::chrono::steady_clock::now() >= deadline) budget = 0;
        }
    };

    if (HasPendingDiscovery()) {
        // Finish the snapshot even when new objects keep arriving. Newly spawned
        // components are also handled synchronously by lifecycle notifications.
        scan_range(rotating_cursor_, sweep_end_);
        if (rotating_cursor_ >= sweep_end_) {
            rotating_cursor_ = 0;
            sweep_end_ = 0;
        }
    } else {
        const int32_t previous_end = last_num_elements_;
        scan_range(last_num_elements_, num_elems);
        if (last_num_elements_ < num_elems) {
            rotating_cursor_ = last_num_elements_;
            last_num_elements_ = num_elems;
            sweep_end_ = num_elems;
        } else if (previous_end > 0) {
            if (rotating_cursor_ >= previous_end) rotating_cursor_ = 0;
            scan_range(rotating_cursor_, previous_end);
            if (rotating_cursor_ >= previous_end) rotating_cursor_ = 0;
        }
    }
    return newly_bound;
}

size_t SpfUe54ClassVTableHooker::PruneDeadTrackedComponents(
    SpfUe54LiveBridge& bridge,
    SpfUeRuntime& runtime,
    bool in_ue_hook) {
    const auto& refl = bridge.Reflection();
    size_t pruned = 0;
    bool tracked_pruned = false;
    for (auto it = tracked_comps_.begin(); it != tracked_comps_.end(); ) {
        if (!refl.ResolveWeak(it->second.comp_weak)) {
            const UeComponentHandle ch = it->first;
            it = tracked_comps_.erase(it);
            tracked_pruned = true;
            runtime.OnComponentUnregistered(ch, in_ue_hook);
            bridge.EvictComponentCaches(ch);
            ++pruned;
        } else {
            ++it;
        }
    }
    for (auto it = inspector_snapshot_comps_.begin(); it != inspector_snapshot_comps_.end(); ) {
        if (!refl.ResolveWeak(it->second.comp_weak)) {
            const UeComponentHandle ch = it->first;
            it = inspector_snapshot_comps_.erase(it);
            bridge.EvictComponentCaches(ch);
        } else {
            ++it;
        }
    }
    if (tracked_pruned) RebuildTrackedBloom();
    return pruned;
}

std::vector<SpfUe54ClassVTableHooker::LiveMeshComponentEntry>
SpfUe54ClassVTableHooker::CollectLiveMeshEntries(
    const SpfUe54LiveBridge& bridge,
    const SpfUeRuntime& runtime,
    bool mods_only,
    bool allow_full_gobjects_scan) const {
    std::vector<LiveMeshComponentEntry> out;
    const auto& refl = bridge.Reflection();
    const auto& prof = refl.Profile();
    const auto& syms = refl.Symbols();
    void* player_pawn = bridge.GetCachedPlayerPawn();
    std::unordered_set<UeComponentHandle> seen;

    auto rank_entry = [](const LiveMeshComponentEntry& e) -> int {
        if (e.is_player_pawn) return 0;
        const std::string low = ToLowerAscii(e.asset_path);
        const bool is_hero = (low.find("/hero/") != std::string::npos);
        const bool is_char = (low.find("charres") != std::string::npos || low.find("body") != std::string::npos);
        if (is_hero && e.source == EntitySource::World) return 1;
        if (is_hero && e.source == EntitySource::Ui) return 2;
        if (is_hero) return 3;
        if (is_char && e.source == EntitySource::World) return 4;
        if (is_char) return 5;
        return 6;
    };
    auto add_entry = [&](UeComponentHandle ch, void* alive, const std::string& asset_path,
                         const std::string& short_name, bool managed) {
        if (!seen.insert(ch).second) return;
        const void* outer = refl.GetObjectOuter(alive);
        LiveMeshComponentEntry e;
        e.component = ch;
        e.asset_path = asset_path;
        e.short_name = short_name;
        e.is_player_pawn = (player_pawn != nullptr && outer == player_pawn);
        e.source = ClassifyEntitySourceFromOuter(refl, alive, player_pawn);
        e.is_mod_managed = managed;
        e.sort_priority = rank_entry(e);
        out.push_back(std::move(e));
    };

    for (const auto& [ch, rec] : tracked_comps_) {
        const bool managed = runtime.IsComponentManaged(ch);
        if (mods_only && !managed) continue;
        void* alive = refl.ResolveWeak(rec.comp_weak);
        if (!alive) continue;
        add_entry(ch, alive, rec.last_mesh_path, rec.short_name, managed);
    }

    if (!mods_only) {
        for (const auto& [ch, rec] : inspector_snapshot_comps_) {
            void* alive = refl.ResolveWeak(rec.comp_weak);
            if (!alive || !IsFastHotPtr(alive, prof.skinned_mesh_asset + sizeof(void*))) continue;
            if (ReadField<void*>(alive, prof.skinned_mesh_asset) != rec.last_skinned_asset) continue;
            add_entry(ch, alive, rec.last_mesh_path, rec.short_name, false);
        }
    }

    // On explicit user click of "Scan All Scene Meshes", take a one-shot on-demand snapshot
    // of live non-tracked SkinnedMeshComponents without paying any steady-state tracking cost during gameplay!
    if (!mods_only && allow_full_gobjects_scan && syms.gobjects && syms.gnames &&
        prof.skinned_mesh_asset != 0 && prof.gobjects_chunk_size > 0 &&
        IsFastHotPtr(syms.gobjects, prof.gobjects_num_elements + 4)) {
        inspector_snapshot_comps_.clear();
        void** vt_skinned = active_cdos_.skinned_mesh_cdo ? ReadField<void**>(active_cdos_.skinned_mesh_cdo, prof.uobj_vtable) : nullptr;
        void** vt_skeletal = active_cdos_.skeletal_mesh_cdo ? ReadField<void**>(active_cdos_.skeletal_mesh_cdo, prof.uobj_vtable) : nullptr;
        void** vt_poseable = active_cdos_.poseable_mesh_cdo ? ReadField<void**>(active_cdos_.poseable_mesh_cdo, prof.uobj_vtable) : nullptr;
        const int32_t num_elems = std::min<int32_t>(
            ReadField<int32_t>(syms.gobjects, prof.gobjects_num_elements), 2'000'000);
        const auto* chunks = ReadField<const uint8_t* const*>(syms.gobjects, prof.gobjects_objects_ptr);
        constexpr uint32_t kSkipObjectFlags = 0x00000010u | 0x00000020u;
        std::array<void**, 128> non_mesh{};
        if (chunks && num_elems > 0) {
            for (int32_t i = 0; i < num_elems; ++i) {
                const uint8_t* chunk = chunks[static_cast<uint32_t>(i) / prof.gobjects_chunk_size];
                if (!chunk) continue;
                const uint8_t* item = chunk + static_cast<size_t>(static_cast<uint32_t>(i) % prof.gobjects_chunk_size) * prof.fuobject_item_size;
                void* obj = ReadField<void*>(item, prof.fuobject_item_object);
                const uint32_t flags = ReadField<uint32_t>(item, prof.fuobject_item_flags);
                if (!obj || (flags & prof.garbage_flags_mask) != 0) continue;
                if (!IsFastHotPtr(obj, prof.skinned_mesh_asset + sizeof(void*))) continue;
                const UeComponentHandle ch = reinterpret_cast<UeComponentHandle>(obj);
                if (seen.count(ch) != 0) continue;
                void** vt = ReadField<void**>(obj, prof.uobj_vtable);
                if (!vt) continue;
                auto& rej = non_mesh[(reinterpret_cast<uintptr_t>(vt) >> 4) & (non_mesh.size() - 1)];
                if (rej == vt) continue;
                if (vt != vt_skinned && vt != vt_skeletal && vt != vt_poseable &&
                    !ClassifyMeshComponentKind(refl, obj, vt_skinned, vt_skeletal, vt_poseable, false)) {
                    rej = vt;
                    continue;
                }
                if ((ReadField<uint32_t>(obj, prof.uobj_flags) & kSkipObjectFlags) != 0) continue;
                void* asset = ReadField<void*>(obj, prof.skinned_mesh_asset);
                if (!asset || !IsFastHotPtr(asset, prof.uobj_outer + 8) || !refl.IsObjectAlive(asset)) continue;
                const std::string fp = NormalizeUePath(refl.GetFullObjectPath(asset));
                const std::string sn = refl.GetObjectName(asset);
                if (fp.empty() && sn.empty()) continue;
                inspector_snapshot_comps_[ch] = {refl.MakeWeak(obj), asset, fp, sn, 0, false};
                add_entry(ch, obj, fp, sn, false);
            }
        }
    }

    std::sort(out.begin(), out.end(), [&](const LiveMeshComponentEntry& a, const LiveMeshComponentEntry& b) {
        if (a.sort_priority != b.sort_priority) return a.sort_priority < b.sort_priority;
        if (a.short_name != b.short_name) return a.short_name < b.short_name;
        return a.component < b.component;
    });
    return out;
}

bool SpfUe54ClassVTableHooker::IsLiveMeshInstance(
    const SpfUe54LiveBridge& bridge, UeComponentHandle comp, std::string_view normalized_asset_path) const {
    const auto& refl = bridge.Reflection();
    auto matches = [&](const ComponentMap& entries) {
        auto it = entries.find(comp);
        if (it == entries.end() || !EqualsIgnoreCase(it->second.last_mesh_path, normalized_asset_path)) return false;
        const auto* obj = refl.ResolveWeak(it->second.comp_weak);
        return obj && ReadField<void*>(obj, refl.Profile().skinned_mesh_asset) == it->second.last_skinned_asset;
    };
    return matches(tracked_comps_) || matches(inspector_snapshot_comps_);
}

std::vector<UeComponentHandle> SpfUe54ClassVTableHooker::FindLiveComponentsByAsset(
    const SpfUe54LiveBridge& bridge,
    std::string_view normalized_asset_path) const {
    std::vector<UeComponentHandle> out;
    if (normalized_asset_path.empty()) return out;
    const std::string target = ToLowerAscii(NormalizeUePath(normalized_asset_path));
    const auto& refl = bridge.Reflection();
    std::unordered_set<UeComponentHandle> seen;
    auto scan = [&](const ComponentMap& mp) {
        for (const auto& [ch, rec] : mp) {
            if (!EqualsIgnoreCase(rec.last_mesh_path, target) || !seen.insert(ch).second) continue;
            const auto* obj = refl.ResolveWeak(rec.comp_weak);
            if (obj && ReadField<void*>(obj, refl.Profile().skinned_mesh_asset) == rec.last_skinned_asset)
                out.push_back(ch);
        }
    };
    scan(tracked_comps_);
    scan(inspector_snapshot_comps_);
    return out;
}


} // namespace spf