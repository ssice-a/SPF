#include "ue/spf_ue54_bridge_internal.h"

#include "core/spf_log.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace spf {

namespace ue54_internal {
thread_local int g_tls_internal_pe_depth = 0;
} // namespace ue54_internal

using namespace ue54_internal;

// ============================================================================
// 3. SpfUe54LiveBridge
// ============================================================================

void SpfUe54LiveBridge::FlushObservedExternalPresetLocked(ObservedExternalMeshState& st) {
    if (!st.dirty) return;
    st.dirty = false;
    std::vector<int> hidden;
    for (const auto& [slot, vis] : st.cur_slot_vis) {
        if (!vis) hidden.push_back(slot);
    }
    std::sort(hidden.begin(), hidden.end());
    for (const auto& existing : st.presets) {
        if (existing.hidden_slots == hidden) return;
    }
    if (st.presets.size() >= 16u) return;

    ObservedAuthorPreset preset;
    preset.hidden_slots = std::move(hidden);
    if (preset.hidden_slots.empty()) {
        preset.label = "全部显示";
    } else {
        int non_empty_num = 1;
        for (const auto& ex : st.presets) {
            if (!ex.hidden_slots.empty()) ++non_empty_num;
        }
        std::string slots_str;
        for (size_t i = 0; i < preset.hidden_slots.size(); ++i) {
            if (i > 0) slots_str += ",";
            slots_str += std::to_string(preset.hidden_slots[i]);
        }
        preset.label = "作者预设 " + std::to_string(non_empty_num) + " (隐藏 " + slots_str + ")";
    }
    st.presets.push_back(std::move(preset));
}

bool SpfUe54LiveBridge::ResolveAssetPathInfoFast(
    void* mesh_asset,
    std::string* out_norm,
    std::string* out_short,
    std::string* out_low) {
    if (!mesh_asset || !IsFastUserPtr(mesh_asset) || !refl_.IsObjectAlive(mesh_asset)) return false;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = obs_mesh_path_cache_.find(mesh_asset); it != obs_mesh_path_cache_.end()) {
            if (refl_.ResolveWeak(it->second.asset_weak) == mesh_asset) {
                if (out_norm) *out_norm = it->second.norm_path;
                if (out_short) *out_short = it->second.short_name;
                if (out_low) *out_low = it->second.low_norm_path;
                return !it->second.norm_path.empty();
            }
            obs_mesh_path_cache_.erase(it);
        }
    }
    const std::string norm = NormalizeUePath(refl_.GetFullObjectPath(mesh_asset));
    if (norm.empty()) return false;
    const std::string short_name = refl_.GetObjectName(mesh_asset);
    const std::string low_path = ToLowerAscii(norm);
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (obs_mesh_path_cache_.size() >= 512u) EvictHalfMap(obs_mesh_path_cache_);
        obs_mesh_path_cache_[mesh_asset] = {refl_.MakeWeak(mesh_asset), low_path, norm, short_name};
    }
    if (out_norm) *out_norm = norm;
    if (out_short) *out_short = short_name;
    if (out_low) *out_low = low_path;
    return true;
}

std::string SpfUe54LiveBridge::ResolveMeshAssetLowPathFast(void* comp) {
    if (!comp || !IsFastUserPtr(comp)) return {};
    const auto& prof = refl_.Profile();
    if (prof.skinned_mesh_asset == 0) return {};
    void* mesh_asset = ReadAt<void*>(comp, prof.skinned_mesh_asset);
    std::string low_path;
    return ResolveAssetPathInfoFast(mesh_asset, nullptr, nullptr, &low_path) ? low_path : std::string{};
}

void SpfUe54LiveBridge::ObserveExternalShowMaterialSection(
    void* comp, int slot_index, bool visible, int lod_index, uint64_t now_ms) {
    if (!comp || slot_index < 0 || slot_index >= 64 || lod_index > 0) return;
    const std::string low_path = ResolveMeshAssetLowPathFast(comp);
    if (low_path.empty()) return;
    const uint64_t ts = (now_ms != 0) ? now_ms : NowSteadyMs();
    std::lock_guard<std::mutex> lk(cache_mu_);
    if (observed_external_presets_.size() >= 64u &&
        observed_external_presets_.find(low_path) == observed_external_presets_.end()) {
        // LRU eviction of oldest mesh path so long sessions never freeze external preset observation at 64 meshes!
        auto oldest = observed_external_presets_.begin();
        for (auto it = observed_external_presets_.begin(); it != observed_external_presets_.end(); ++it) {
            if (it->second.last_event_ms < oldest->second.last_event_ms) oldest = it;
        }
        if (oldest != observed_external_presets_.end()) {
            observed_external_presets_.erase(oldest);
        }
    }
    auto& st = observed_external_presets_[low_path];
    if (st.dirty && ts >= st.last_event_ms && (ts - st.last_event_ms) >= 120u) {
        FlushObservedExternalPresetLocked(st);
    }
    st.cur_slot_vis[slot_index] = visible;
    st.last_event_ms = ts;
    st.dirty = true;
}

void SpfUe54LiveBridge::ObserveExternalShowAllMaterialSections(
    void* comp, int lod_index, uint64_t now_ms) {
    if (!comp || lod_index > 0) return;
    const std::string low_path = ResolveMeshAssetLowPathFast(comp);
    if (low_path.empty()) return;
    const uint64_t ts = (now_ms != 0) ? now_ms : NowSteadyMs();
    std::lock_guard<std::mutex> lk(cache_mu_);
    auto it = observed_external_presets_.find(low_path);
    if (it == observed_external_presets_.end()) return;
    auto& st = it->second;
    if (st.dirty && ts >= st.last_event_ms && (ts - st.last_event_ms) >= 120u) {
        FlushObservedExternalPresetLocked(st);
    }
    for (auto& [_, v] : st.cur_slot_vis) v = true;
    st.last_event_ms = ts;
    st.dirty = true;
}

std::vector<SpfUe54LiveBridge::ObservedAuthorPreset> SpfUe54LiveBridge::QueryObservedAuthorPresets(
    std::string_view asset_path) {
    const std::string low_path = ToLowerAscii(NormalizeUePath(asset_path));
    if (low_path.empty()) return {};
    std::lock_guard<std::mutex> lk(cache_mu_);
    auto it = observed_external_presets_.find(low_path);
    if (it == observed_external_presets_.end()) return {};
    FlushObservedExternalPresetLocked(it->second);
    return it->second.presets;
}

void SpfUe54LiveBridge::ClearObservedAuthorPresets(std::string_view asset_path) {
    const std::string low_path = ToLowerAscii(NormalizeUePath(asset_path));
    if (low_path.empty()) return;
    std::lock_guard<std::mutex> lk(cache_mu_);
    observed_external_presets_.erase(low_path);
}

bool SpfUe54LiveBridge::HasInternalPeDepth() const {
    return g_tls_internal_pe_depth > 0;
}

void SpfUe54LiveBridge::ResetFastCaches() {
    for (auto& slot : pe_fast_cache_) {
        slot.store(0u, std::memory_order_relaxed);
    }
    std::lock_guard<std::mutex> lk(cache_mu_);
    RebuildTrackedCompsBloomLocked();
    RebuildSavedSlotCompsBloomLocked();
    widget_weaks_.clear();
    func_cache_.clear();
    ufunc_params_cache_.clear();
    anim_prop_cache_.clear();
    comp_anim_cache_.clear();
    comp_cache_index_.clear();
    mi_layout_cache_.clear();
    skel_mesh_layout_cache_.clear();
    comp_scu_layout_cache_.clear();
    comp_anim_layout_cache_.clear();
    obs_mesh_path_cache_.clear();
    failed_asset_cache_.clear();
    bone_paths_cache_.clear();
    ref_skel_layout_cache_.clear();
    asset_num_lods_cache_.clear();
    pe_unbound_neg_cache_.clear();
    anim_class_phys_cache_.clear();
    anim_cdo_cache_.clear();
    morph_compat_ready_comps_.clear();
    morph_compat_patched_mats_.clear();
    RebuildMorphCompatBloomLocked();
    mi_cached_usage_flags_off_ = UINT32_MAX;
    mi_cached_usage_flags_window_ = 0;
    mi_cached_usage_flags_probed_ = false;
    mi_cached_usage_diag_logged_ = false;
    mat_cached_usage_flags_off_ = UINT32_MAX;
    mat_cached_usage_flags_probed_ = false;
    mesh_morph_fnames_cache_.clear();
    mesh_bone_fnames_cache_.clear();
    morph_diag_logged_comps_.clear();
    morph_missing_logged_keys_.clear();
    anim_var_diag_logged_comps_.clear();
    anim_var_matched_logged_comps_.clear();
    sibling_comp_cache_.clear();
    need_init_reinit_attempted_.clear();
    prehook_need_init_logged_.clear();
    prehook_bone_match_cache_.clear();
    RebuildSavedNeedInitBloomLocked();
    adopted_author_ppabp_.clear();
    morph_mat_bit_backups_.clear();
    morph_mat_u32_backups_.clear();
    morph_lod_scu_backups_.clear();
    morph_comp_scu_backups_.clear();
    bound_child_count_.store(static_cast<uint32_t>(child_ptr_to_binding_.size()), std::memory_order_relaxed);
    saved_slot_mat_count_.store(static_cast<uint32_t>(saved_slot_materials_.size()), std::memory_order_relaxed);
    RebuildSavedSlotCompsBloomLocked();
    cached_ksl_cdo_weak_ = {};
    cached_kml_cdo_weak_ = {};
    cached_wbl_cdo_weak_ = {};
    cached_gps_cdo_weak_ = {};
    cached_player_pawn_weak_ = {};
    cached_pc_weak_ = {};
    cached_engine_weak_ = {};
    off_engine_game_viewport_ = UINT32_MAX;
    off_engine_game_instance_ = UINT32_MAX;
    off_viewport_world_ = UINT32_MAX;
    off_viewport_game_instance_ = UINT32_MAX;
    off_world_game_instance_ = UINT32_MAX;
    off_gi_local_players_ = UINT32_MAX;
    off_lp_player_controller_ = UINT32_MAX;
    off_pc_player_ = UINT32_MAX;
    off_lp_viewport_client_ = UINT32_MAX;
    pc_fast_props_probed_ = false;
    off_pc_pawn_ = UINT32_MAX;
    off_pc_camera_mgr_ = UINT32_MAX;
    cam_vt_prop_probed_ = false;
    off_cam_view_target_ = UINT32_MAX;
    cutscene_cam_class_cache_.clear();
    parent_opacity_param_cache_.clear();
    mpc_scalar_cache_.clear();
    mpc_vector_cache_.clear();
    mpc_fnames_warmed_.clear();
    anti_fade_float_backups_.clear();
    anti_fade_patched_configs_.clear();
    anti_fade_dither_opt_backups_.clear();
    anti_fade_dither_opt_patched_.clear();
    cached_sp_system_classes_.clear();
    cached_gsm_class_weak_ = {};
    anti_fade_sys_classes_probed_ = false;
    anti_fade_empty_diag_logged_ = false;
    anti_fade_mpc_needs_reapply_ = false;
    cached_gsm_weak_ = {};
    cached_gsm_map_sig_ = 0;
    cached_gsm_collected_sig_ = 0;
    cached_gsm_sig_valid_ = false;
    for (auto& w : cached_sp_systems_) w = {};
    for (auto& g : anti_fade_groups_) g.cached_cfg_prop_off = UINT32_MAX;
    off_gi_gsm_ = UINT32_MAX;
    off_pc_gsm_ = UINT32_MAX;
    off_gsm_map_ = UINT32_MAX;
    off_gsm_collected_map_ = UINT32_MAX;
    off_actor_root_comp_ = UINT32_MAX;
    off_scene_attach_children_ = UINT32_MAX;
    off_prim_dither_opt_ = UINT32_MAX;
    last_antifade_gobj_scan_ms_ = 0;
    antifade_gobj_backoff_ms_ = 5000u;
    sp_camera_ignore_dither_applied_ = false;
    anti_fade_cvar_state_ = 0;
    anti_fade_diag_mask_ = 0;
    hide_uid_active_.store(false, std::memory_order_release);
    hide_uid_profile_compiled_ = false;
    hide_uid_groups_.clear();
    hidden_uid_targets_.clear();
    uid_class_verdicts_.clear();
    off_uwidget_visibility_ = UINT32_MAX;
    uwidget_vis_probed_ = false;
    uid_gobj_watermark_ = 0;
    hide_uid_diag_logged_mask_ = 0;
    UnpinNiagaraTemplateCacheLocked();
    niagara_comp_usage_map_.clear();
    niagara_core_syms_probed_ = false;
    pc_cursor_prop_probed_ = false;
    pc_cursor_prop_off_ = UINT32_MAX;
    cursor_forced_by_spf_ = false;
    prev_pc_show_cursor_ = false;
    mid_parent_prop_probed_ = false;
    mid_parent_prop_offset_ = UINT32_MAX;
    last_observed_pc_weak_ = {};
    last_observed_pawn_weak_ = {};
    last_observed_cutscene_ = false;
    comp_vis_props_probed_ = false;
    off_scene_comp_visible_ = UINT32_MAX;
    off_scene_comp_hidden_in_game_ = UINT32_MAX;
    actor_hidden_prop_probed_ = false;
    off_actor_hidden_ = UINT32_MAX;
    actor_hidden_owner_cls_weak_ = {};
    phys_node_struct_layout_cache_.clear();
    InvalidateNonUidWidgetClassCache();
    uid_sweep_pending_.store(false, std::memory_order_release);
    has_logged_context_ = false;
    map_context_changed_ = false;
    player_pawn_changed_ = false;
    last_context_query_tick_ms_ = 0;
    last_pc_scan_tick_ms_ = 0;
    cached_in_cutscene_ = false;
}

void SpfUe54LiveBridge::ClearNegativeAssetCache() {
    std::lock_guard<std::mutex> lk(cache_mu_);
    failed_asset_cache_.clear();
    pe_unbound_neg_cache_.clear();
    for (auto& kv : saved_slot_materials_) {
        kv.second.translucent_parent_missing = false;
        kv.second.translucent_parent_failed_ms = 0;
        kv.second.translucent_parent_failed_path.clear();
    }
}

void SpfUe54LiveBridge::TrackCompSavedSlotKeyLocked(UeComponentHandle comp, uint64_t key) {
    if (comp == 0) return;
    auto& v = comp_cache_index_[comp].saved_slot_keys;
    if (std::find(v.begin(), v.end(), key) == v.end()) v.push_back(key);
}

void SpfUe54LiveBridge::TrackCompMidKeyLocked(UeComponentHandle comp, uint64_t key) {
    if (comp == 0) return;
    auto& v = comp_cache_index_[comp].mid_keys;
    if (std::find(v.begin(), v.end(), key) == v.end()) v.push_back(key);
}

void SpfUe54LiveBridge::TrackCompMidPtrLocked(UeComponentHandle comp, void* mid_ptr) {
    if (comp == 0 || !mid_ptr) return;
    auto& v = comp_cache_index_[comp].mid_ptrs;
    if (std::find(v.begin(), v.end(), mid_ptr) == v.end()) v.push_back(mid_ptr);
}

void SpfUe54LiveBridge::TrackCompMontageKeyLocked(UeComponentHandle comp, const std::string& mkey) {
    if (comp == 0 || mkey.empty()) return;
    auto& v = comp_cache_index_[comp].montage_keys;
    if (std::find(v.begin(), v.end(), mkey) == v.end()) v.push_back(mkey);
}

size_t SpfUe54LiveBridge::TrackedCacheEntryCount() const {
    std::lock_guard<std::mutex> lk(cache_mu_);
    return component_weaks_.size() + mid_cache_.size() + mid_owner_map_.size() +
           saved_slot_materials_.size() + active_montages_.size() + sibling_comp_cache_.size() + comp_anim_cache_.size() +
           comp_cache_index_.size() + pe_unbound_neg_cache_.size() + morph_compat_ready_comps_.size() +
           morph_mat_u32_backups_.size() + morph_mat_bit_backups_.size() +
           morph_lod_scu_backups_.size() + morph_comp_scu_backups_.size() +
           native_phys_backups_.size() + asset_num_lods_cache_.size() +
           anti_fade_dither_opt_backups_.size() + hidden_uid_targets_.size() +
           niagara_template_cache_.size() + niagara_comp_usage_map_.size() +
           pinned_root_materials_.size() + saved_disable_ppabp_.size() +
           saved_need_init_pp_.size() + saved_override_ppabp_.size() +
           author_override_baselines_.size();
}

void SpfUe54LiveBridge::EvictComponentCaches(UeComponentHandle comp) {
    if (comp == 0) return;
    void* ptr = reinterpret_cast<void*>(comp);
    std::lock_guard<std::mutex> lk(cache_mu_);
    if (component_weaks_.erase(comp) > 0) {
        RebuildTrackedCompsBloomLocked();
    }
    comp_anim_cache_.erase(comp);
    sibling_comp_cache_.erase((static_cast<uint64_t>(comp) << 2) | static_cast<uint64_t>(MeshComponentTarget::Face));
    sibling_comp_cache_.erase((static_cast<uint64_t>(comp) << 2) | static_cast<uint64_t>(MeshComponentTarget::Hair));
    pe_unbound_neg_cache_.erase(ptr);
    if (morph_compat_ready_comps_.erase(comp) > 0) {
        RebuildMorphCompatBloomLocked();
    }
    morph_diag_logged_comps_.erase(comp);
    anim_var_diag_logged_comps_.erase(comp);
    anim_var_matched_logged_comps_.erase(comp);
    need_init_reinit_attempted_.erase(comp);
    prehook_need_init_logged_.erase(comp);
    // Preserve saved_need_init_pp_ and PPABP override baselines across live mesh swaps on pooled components
    // so deferred cleanup / PreHookSyncNeedInitPpabp can cleanly restore original PPABP state on the new mesh!
    const bool comp_still_alive = refl_.IsObjectAlive(ptr);
    if (!comp_still_alive) {
        saved_disable_ppabp_.erase(comp);
        if (saved_need_init_pp_.erase(comp) > 0) {
            RebuildSavedNeedInitBloomLocked();
        }
        saved_override_ppabp_.erase(comp);
        author_override_baselines_.erase(comp);
    }
    adopted_author_ppabp_.erase(comp);
    niagara_comp_usage_map_.erase(comp);

    // O(1) reverse-indexed eviction: erases ONLY this component's exact slot/MID/montage keys!
    bool saved_slot_changed = false;
    if (auto idx_it = comp_cache_index_.find(comp); idx_it != comp_cache_index_.end()) {
        const auto& idx = idx_it->second;
        for (uint64_t key : idx.saved_slot_keys) {
            if (auto sit = saved_slot_materials_.find(key); sit != saved_slot_materials_.end()) {
                UnpinMaterialRootLocked(sit->second.orig_mat_weak, sit->second.orig_mat_pinned);
                saved_slot_materials_.erase(sit);
                saved_slot_changed = true;
            }
        }
        for (uint64_t key : idx.mid_keys) {
            if (mid_cache_.erase(key) > 0) ++stale_gc_evictions_;
        }
        for (void* mptr : idx.mid_ptrs) {
            if (mid_owner_map_.erase(mptr) > 0) ++stale_gc_evictions_;
        }
        for (const auto& mk : idx.montage_keys) {
            if (active_montages_.erase(mk) > 0) ++stale_gc_evictions_;
        }
        for (UeNativePhysicsNodeHandle ph : idx.phys_handles) {
            native_phys_backups_.erase(ph);
        }
        comp_cache_index_.erase(idx_it);
    }
    if (saved_slot_changed) {
        saved_slot_mat_count_.store(static_cast<uint32_t>(saved_slot_materials_.size()), std::memory_order_relaxed);
        RebuildSavedSlotCompsBloomLocked();
    }
}

bool SpfUe54LiveBridge::PinMaterialRootLocked(void* mat_obj) {
    if (!mat_obj) return false;
    const UeWeakObjectHandle weak = refl_.MakeWeak(mat_obj);
    auto it = pinned_root_materials_.find(mat_obj);
    if (it != pinned_root_materials_.end()) {
        if (SameWeakIdentityOrPromoted(it->second.weak, weak) &&
            refl_.ResolveWeak(it->second.weak) == mat_obj) {
            // Upgrade lazily allocated FUObjectItem::SerialNumber (0 -> N) in-place without dropping ref_count!
            if (it->second.weak.serial_number == 0 && weak.serial_number != 0) {
                it->second.weak.serial_number = weak.serial_number;
            }
            ++it->second.ref_count;
            return true;
        }
        pinned_root_materials_.erase(it);
    }
    bool was_already_root = false;
    if (!refl_.TryPinObjectRootSet(mat_obj, was_already_root)) return false;
    PinnedRootEntry entry;
    entry.weak = weak;
    entry.ref_count = 1u;
    entry.was_already_root = was_already_root;
    pinned_root_materials_[mat_obj] = entry;
    return true;
}

void SpfUe54LiveBridge::UnpinMaterialRootLocked(const UeWeakObjectHandle& mat_weak, bool was_pinned) {
    if (!was_pinned || !mat_weak.expected_ptr) return;
    auto it = pinned_root_materials_.find(mat_weak.expected_ptr);
    if (it == pinned_root_materials_.end()) return;
    // Strict weak identity match allowing lazy SerialNumber 0 -> N promotion prevents ABA unpinning while
    // never leaking pins when UE allocates a SerialNumber between Pin() and Unpin()!
    if (!SameWeakIdentityOrPromoted(it->second.weak, mat_weak)) {
        return;
    }
    if (it->second.weak.serial_number == 0 && mat_weak.serial_number != 0) {
        it->second.weak.serial_number = mat_weak.serial_number;
    }
    if (refl_.ResolveWeak(it->second.weak) != mat_weak.expected_ptr) {
        pinned_root_materials_.erase(it);
        return;
    }
    if (it->second.ref_count > 1u) {
        --it->second.ref_count;
        return;
    }
    if (!it->second.was_already_root) {
        refl_.TryUnpinObjectRootSet(it->second.weak);
    }
    pinned_root_materials_.erase(it);
}

void SpfUe54LiveBridge::RemoveMidPtrTrackingLocked(UeComponentHandle comp, void* mid_ptr) {
    if (!mid_ptr) return;
    mid_owner_map_.erase(mid_ptr);
    if (comp != 0) {
        if (auto idx_it = comp_cache_index_.find(comp); idx_it != comp_cache_index_.end()) {
            auto& v = idx_it->second.mid_ptrs;
            v.erase(std::remove(v.begin(), v.end(), mid_ptr), v.end());
        }
    }
}

bool SpfUe54LiveBridge::HasLiveMorphCompatLocked(UeComponentHandle comp, const void* comp_obj) const {
    if (comp == 0 || !comp_obj) return false;
    auto it = morph_compat_ready_comps_.find(comp);
    if (it == morph_compat_ready_comps_.end()) return false;
    return refl_.ResolveWeak(it->second.comp_weak) == comp_obj;
}

void SpfUe54LiveBridge::EvictLruNiagaraTemplatesIfNeededLocked(size_t max_entries, const std::string& exempt_key) {
    if (niagara_template_cache_.size() <= max_entries) return;
    // Collect ALL UNiagaraSystem* AND MID* currently referenced by live spawned UNiagaraComponents
    // (including null-MID Scheme 1 clones!) so we never unpin an in-use template or newly inserted exempt entry!
    std::unordered_set<void*> active_systems;
    std::unordered_set<void*> active_mids;
    for (auto it = niagara_comp_usage_map_.begin(); it != niagara_comp_usage_map_.end(); ) {
        void* c = refl_.ResolveWeak(it->second.comp_weak);
        if (!c) {
            it = niagara_comp_usage_map_.erase(it);
            continue;
        }
        void* s = it->second.sys_weak.IsSet() ? refl_.ResolveWeak(it->second.sys_weak) : nullptr;
        void* m = it->second.mid_weak.IsSet() ? refl_.ResolveWeak(it->second.mid_weak) : nullptr;
        if (s) active_systems.insert(s);
        if (m) active_mids.insert(m);
        ++it;
    }
    while (niagara_template_cache_.size() > max_entries) {
        auto victim = niagara_template_cache_.end();
        for (auto it = niagara_template_cache_.begin(); it != niagara_template_cache_.end(); ++it) {
            if (!exempt_key.empty() && it->first == exempt_key) continue;
            void* s = it->second.sys_weak.IsSet() ? refl_.ResolveWeak(it->second.sys_weak) : nullptr;
            void* m = it->second.mid_weak.IsSet() ? refl_.ResolveWeak(it->second.mid_weak) : nullptr;
            if ((s && active_systems.count(s) > 0) || (m && active_mids.count(m) > 0)) continue;
            if (victim == niagara_template_cache_.end() ||
                it->second.last_use_seq < victim->second.last_use_seq) {
                victim = it;
            }
        }
        if (victim == niagara_template_cache_.end()) break;
        RestoreAndUnpinNiagaraTemplateLocked(victim->second);
        niagara_template_cache_.erase(victim);
        ++stale_gc_evictions_;
    }
}

void SpfUe54LiveBridge::UnpinAllRootMaterialsMemoryOnly() {
    std::lock_guard<std::mutex> lk(cache_mu_);
    for (const auto& kv : pinned_root_materials_) {
        if (!kv.second.was_already_root) {
            refl_.TryUnpinObjectRootSet(kv.second.weak);
        }
    }
    pinned_root_materials_.clear();
}

void SpfUe54LiveBridge::Configure(const Ue54OffsetsProfile& profile, const Ue54SymbolTable& symbols) {
    refl_.Configure(profile, symbols);
    RefreshReadyFlag();
    ResetFastCaches();
}

bool SpfUe54LiveBridge::LoadOffsetsAndBind(
    const std::string& offsets_ini_path,
    uintptr_t module_base,
    size_t image_size,
    std::string* out_err) {
    Ue54OffsetsProfile prof;
    const bool loaded = LoadUe54OffsetsProfile(offsets_ini_path, prof, out_err);
    refl_.Configure(prof, refl_.Symbols());
    refl_.ResolveSymbolsFromModuleImage(module_base, image_size);
    RefreshReadyFlag();
    ResetFastCaches();
    SpfLogger::Instance().Log(
        LogLevel::Info, "UE54",
        "Offsets profile=%s (loaded=%d) module=0x%llX image_size=%zu ready=%d",
        prof.game_profile.c_str(), loaded ? 1 : 0,
        static_cast<unsigned long long>(module_base), image_size, IsReady() ? 1 : 0);
    return loaded;
}

size_t SpfUe54LiveBridge::PurgeStaleCaches(bool is_map_transition) {
    size_t evicted = 0;
    std::lock_guard<std::mutex> lk(cache_mu_);
    for (auto it = mid_cache_.begin(); it != mid_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.comp_weak) || !refl_.ResolveWeak(it->second.mid_weak)) {
            it = mid_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = mid_owner_map_.begin(); it != mid_owner_map_.end(); ) {
        const bool mid_ok = it->second.mid_weak.IsSet()
                                ? (refl_.ResolveWeak(it->second.mid_weak) == it->first)
                                : refl_.IsObjectAlive(it->first);
        if (!mid_ok || !refl_.ResolveWeak(it->second.comp_weak)) {
            it = mid_owner_map_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = asset_ptr_cache_.begin(); it != asset_ptr_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second)) {
            it = asset_ptr_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = child_ptr_to_binding_.begin(); it != child_ptr_to_binding_.end(); ) {
        if (!refl_.ResolveWeak(it->second.child_weak)) {
            it = child_ptr_to_binding_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    bound_child_count_.store(static_cast<uint32_t>(child_ptr_to_binding_.size()), std::memory_order_relaxed);
    for (auto it = widget_weaks_.begin(); it != widget_weaks_.end(); ) {
        if (!refl_.ResolveWeak(it->second)) {
            it = widget_weaks_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = func_cache_.begin(); it != func_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.cls_weak)) {
            it = func_cache_.erase(it);
            ++evicted;
        } else {
            auto& entries = it->second.entries;
            entries.erase(
                std::remove_if(entries.begin(), entries.end(), [&](const auto& kv) {
                    if (kv.second && kv.second->ufunc && !refl_.ResolveWeak(kv.second->ufunc_weak)) {
                        ++evicted;
                        return true;
                    }
                    return false;
                }),
                entries.end());
            ++it;
        }
    }
    for (auto it = ufunc_params_cache_.begin(); it != ufunc_params_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.ufunc_weak)) {
            it = ufunc_params_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = anim_prop_cache_.begin(); it != anim_prop_cache_.end(); ) {
        if (!it->second || !refl_.ResolveWeak(it->second->cls_weak)) {
            it = anim_prop_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = mi_layout_cache_.begin(); it != mi_layout_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.cls_weak)) {
            it = mi_layout_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = skel_mesh_layout_cache_.begin(); it != skel_mesh_layout_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.cls_weak)) {
            it = skel_mesh_layout_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = comp_scu_layout_cache_.begin(); it != comp_scu_layout_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.cls_weak)) {
            it = comp_scu_layout_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = comp_anim_layout_cache_.begin(); it != comp_anim_layout_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.cls_weak)) {
            it = comp_anim_layout_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto wit = widget_child_cache_.begin(); wit != widget_child_cache_.end(); ) {
        for (auto cit = wit->second.begin(); cit != wit->second.end(); ) {
            if (!refl_.ResolveWeak(cit->second)) {
                cit = wit->second.erase(cit);
                ++evicted;
            } else {
                ++cit;
            }
        }
        if (wit->second.empty()) wit = widget_child_cache_.erase(wit);
        else ++wit;
    }
    for (auto it = native_phys_backups_.begin(); it != native_phys_backups_.end(); ) {
        if (!refl_.ResolveWeak(it->second.anim_inst_weak)) {
            it = native_phys_backups_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = active_montages_.begin(); it != active_montages_.end(); ) {
        if (!refl_.ResolveWeak(it->second.montage) || !refl_.ResolveWeak(it->second.anim_inst)) {
            it = active_montages_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    const uint64_t purge_now_ms = GetTickCount64();
    for (auto it = sibling_comp_cache_.begin(); it != sibling_comp_cache_.end(); ) {
        const bool parent_ok = refl_.ResolveWeak(it->second.parent_weak) != nullptr;
        const bool is_neg = (it->second.negative_expire_ms != 0);
        const bool entry_ok = parent_ok &&
            (is_neg ? (purge_now_ms < it->second.negative_expire_ms)
                    : (refl_.ResolveWeak(it->second.sibling_weak) != nullptr));
        if (!entry_ok) {
            it = sibling_comp_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    bool tracked_weaks_changed = false;
    for (auto it = component_weaks_.begin(); it != component_weaks_.end(); ) {
        if (!refl_.ResolveWeak(it->second)) {
            it = component_weaks_.erase(it);
            tracked_weaks_changed = true;
            ++evicted;
        } else {
            ++it;
        }
    }
    if (tracked_weaks_changed) RebuildTrackedCompsBloomLocked();
    for (auto it = saved_disable_ppabp_.begin(); it != saved_disable_ppabp_.end(); ) {
        if (!refl_.ResolveWeak(it->second.comp_weak)) {
            it = saved_disable_ppabp_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = saved_need_init_pp_.begin(); it != saved_need_init_pp_.end(); ) {
        if (!refl_.ResolveWeak(it->second.comp_weak)) {
            it = saved_need_init_pp_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    RebuildSavedNeedInitBloomLocked();
    for (auto it = need_init_reinit_attempted_.begin(); it != need_init_reinit_attempted_.end(); ) {
        if (!refl_.ResolveWeak(it->second)) {
            it = need_init_reinit_attempted_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = obs_mesh_path_cache_.begin(); it != obs_mesh_path_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.asset_weak)) {
            it = obs_mesh_path_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = prehook_bone_match_cache_.begin(); it != prehook_bone_match_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.asset_weak)) {
            it = prehook_bone_match_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = author_override_baselines_.begin(); it != author_override_baselines_.end();) {
        if (!refl_.ResolveWeak(it->second.comp_weak)) it = author_override_baselines_.erase(it);
        else ++it;
    }
    for (auto it = saved_override_ppabp_.begin(); it != saved_override_ppabp_.end(); ) {
        if (!refl_.ResolveWeak(it->second.comp_weak)) {
            it = saved_override_ppabp_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = saved_slot_materials_.begin(); it != saved_slot_materials_.end(); ) {
        if (!refl_.ResolveWeak(it->second.comp_weak)) {
            UnpinMaterialRootLocked(it->second.orig_mat_weak, it->second.orig_mat_pinned);
            it = saved_slot_materials_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = pinned_root_materials_.begin(); it != pinned_root_materials_.end(); ) {
        if (!refl_.ResolveWeak(it->second.weak)) {
            it = pinned_root_materials_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    saved_slot_mat_count_.store(static_cast<uint32_t>(saved_slot_materials_.size()), std::memory_order_relaxed);
    RebuildSavedSlotCompsBloomLocked();
    for (auto it = anim_class_phys_cache_.begin(); it != anim_class_phys_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.cls_weak)) {
            it = anim_class_phys_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = ref_skel_layout_cache_.begin(); it != ref_skel_layout_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.cls_weak)) {
            it = ref_skel_layout_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = anim_cdo_cache_.begin(); it != anim_cdo_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.cls_weak)) {
            it = anim_cdo_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = comp_anim_cache_.begin(); it != comp_anim_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.comp_weak)) {
            it = comp_anim_cache_.erase(it);
            ++evicted;
        } else {
            if (it->second.has_main && !refl_.ResolveWeak(it->second.main_weak)) {
                it->second.main_weak = {};
                it->second.has_main = false;
            }
            if (it->second.has_pp && !refl_.ResolveWeak(it->second.pp_weak)) {
                it->second.pp_weak = {};
                it->second.has_pp = false;
            }
            ++it;
        }
    }
    bool pc_died = false;
    if (cached_pc_weak_.expected_ptr && !refl_.ResolveWeak(cached_pc_weak_)) {
        cached_pc_weak_ = {};
        pc_died = true;
        ++evicted;
    }
    const bool world_changed = is_map_transition || pc_died;
    // Only flush live-world steady-state caches (MPC diff-cache, CVar state, AntiFade scan backoff,
    // NonUid widget fast-skip, parent opacity param cache) on real map transitions / PC teardown,
    // NOT during routine 90s mid-world periodic hygiene!
    if (world_changed) {
        mpc_scalar_cache_.clear();
        mpc_vector_cache_.clear();
        if (anti_fade_cvar_state_ == 1) anti_fade_cvar_state_ = 2;
    }
    for (auto it = mpc_fnames_warmed_.begin(); it != mpc_fnames_warmed_.end(); ) {
        if (!refl_.ResolveWeak(it->second)) {
            it = mpc_fnames_warmed_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    anti_fade_float_backups_.erase(
        std::remove_if(anti_fade_float_backups_.begin(), anti_fade_float_backups_.end(),
                       [&](const AntiFadeFloatBackup& b) { return !refl_.ResolveWeak(b.obj_weak); }),
        anti_fade_float_backups_.end());
    for (auto it = anti_fade_patched_configs_.begin(); it != anti_fade_patched_configs_.end(); ) {
        if (!refl_.ResolveWeak(it->second)) {
            it = anti_fade_patched_configs_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    anti_fade_dither_opt_backups_.erase(
        std::remove_if(anti_fade_dither_opt_backups_.begin(), anti_fade_dither_opt_backups_.end(),
                       [&](const AntiFadeDitherOptBackup& b) { return !refl_.ResolveWeak(b.comp_weak); }),
        anti_fade_dither_opt_backups_.end());
    for (auto it = anti_fade_dither_opt_patched_.begin(); it != anti_fade_dither_opt_patched_.end(); ) {
        if (!refl_.ResolveWeak(it->second)) {
            it = anti_fade_dither_opt_patched_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    if (cached_gsm_class_weak_.expected_ptr && !refl_.ResolveWeak(cached_gsm_class_weak_)) {
        cached_gsm_class_weak_ = {};
        anti_fade_sys_classes_probed_ = false;
        ++evicted;
    }
    if (actor_hidden_owner_cls_weak_.expected_ptr && !refl_.ResolveWeak(actor_hidden_owner_cls_weak_)) {
        actor_hidden_owner_cls_weak_ = {};
        actor_hidden_prop_probed_ = false;
        off_actor_hidden_ = UINT32_MAX;
        ++evicted;
    }
    for (auto& cw : cached_sp_system_classes_) {
        if (cw.expected_ptr && !refl_.ResolveWeak(cw)) {
            cw = {};
            anti_fade_sys_classes_probed_ = false;
            ++evicted;
        }
    }
    if (world_changed) {
        last_antifade_gobj_scan_ms_ = 0;
        antifade_gobj_backoff_ms_ = 5000u;
        anti_fade_empty_diag_logged_ = false;
    }
    if (cached_gps_cdo_weak_.expected_ptr && !refl_.ResolveWeak(cached_gps_cdo_weak_)) {
        cached_gps_cdo_weak_ = {};
        ++evicted;
    }
    if (cached_gsm_weak_.expected_ptr && !refl_.ResolveWeak(cached_gsm_weak_)) {
        cached_gsm_weak_ = {};
        cached_gsm_map_sig_ = 0;
        cached_gsm_collected_sig_ = 0;
        cached_gsm_sig_valid_ = false;
        ++evicted;
    }
    bool any_sp_sys_evicted = false;
    for (auto& w : cached_sp_systems_) {
        if (w.expected_ptr && !refl_.ResolveWeak(w)) {
            w = {};
            any_sp_sys_evicted = true;
            ++evicted;
        }
    }
    if (any_sp_sys_evicted) {
        // Force DiscoverSpGameSystemsFast to re-scan GameSystemManager's TMap even if the new world
        // populates identical sparse bitmasks (same TMap signature, new SPCameraGameSystem* pointer!).
        cached_gsm_map_sig_ = 0;
        cached_gsm_collected_sig_ = 0;
        cached_gsm_sig_valid_ = false;
    }
    const size_t uid_before = hidden_uid_targets_.size();
    hidden_uid_targets_.erase(
        std::remove_if(hidden_uid_targets_.begin(), hidden_uid_targets_.end(),
                       [&](const HiddenUidWidgetBackup& b) { return !refl_.ResolveWeak(b.widget_weak); }),
        hidden_uid_targets_.end());
    evicted += (uid_before - hidden_uid_targets_.size());
    for (auto it = uid_class_verdicts_.begin(); it != uid_class_verdicts_.end(); ) {
        if (!refl_.ResolveWeak(it->second.cls_weak)) {
            it = uid_class_verdicts_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto& g : hide_uid_groups_) {
        if (g.cached_cls_weak.expected_ptr && !refl_.ResolveWeak(g.cached_cls_weak)) {
            g.cached_cls_weak = {};
            ++evicted;
        }
        for (auto& cr : g.children) {
            for (auto cit = cr.cached_prop_off_by_cls.begin(); cit != cr.cached_prop_off_by_cls.end(); ) {
                if (!refl_.ResolveWeak(cit->second.cls_weak)) {
                    cit = cr.cached_prop_off_by_cls.erase(cit);
                    ++evicted;
                } else {
                    ++cit;
                }
            }
        }
    }
    const int32_t cur_gobj_total = CurrentGObjectsCount();
    if (cur_gobj_total < uid_gobj_watermark_) {
        // Clamp watermark to current tail instead of resetting to 0 (prevents repeated full 600k GC-shrink sweeps!)
        uid_gobj_watermark_ = std::max<int32_t>(0, cur_gobj_total);
    }
    if (world_changed) {
        InvalidateNonUidWidgetClassCache();
    }
    for (auto it = niagara_comp_usage_map_.begin(); it != niagara_comp_usage_map_.end(); ) {
        if (!refl_.ResolveWeak(it->second.comp_weak)) {
            it = niagara_comp_usage_map_.erase(it);
            ++evicted;
        } else {
            if (it->second.mid_weak.IsSet() && !refl_.ResolveWeak(it->second.mid_weak)) {
                it->second.mid_weak = {};
            }
            if (it->second.sys_weak.IsSet() && !refl_.ResolveWeak(it->second.sys_weak)) {
                it->second.sys_weak = {};
            }
            ++it;
        }
    }
    for (auto it = niagara_template_cache_.begin(); it != niagara_template_cache_.end(); ) {
        const bool sys_dead = it->second.sys_weak.IsSet() && !refl_.ResolveWeak(it->second.sys_weak);
        const bool mid_dead = it->second.mid_weak.IsSet() && !refl_.ResolveWeak(it->second.mid_weak);
        if (sys_dead || mid_dead) {
            RestoreAndUnpinNiagaraTemplateLocked(it->second);
            it = niagara_template_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    EvictLruNiagaraTemplatesIfNeededLocked(32u);
    if (cached_engine_weak_.expected_ptr && !refl_.ResolveWeak(cached_engine_weak_)) {
        cached_engine_weak_ = {};
        ++evicted;
    }
    if (cached_ksl_cdo_weak_.expected_ptr && !refl_.ResolveWeak(cached_ksl_cdo_weak_)) {
        cached_ksl_cdo_weak_ = {};
        ++evicted;
    }
    if (cached_kml_cdo_weak_.expected_ptr && !refl_.ResolveWeak(cached_kml_cdo_weak_)) {
        cached_kml_cdo_weak_ = {};
        ++evicted;
    }
    if (cached_wbl_cdo_weak_.expected_ptr && !refl_.ResolveWeak(cached_wbl_cdo_weak_)) {
        cached_wbl_cdo_weak_ = {};
        ++evicted;
    }
    for (auto it = cutscene_cam_class_cache_.begin(); it != cutscene_cam_class_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.cls_weak)) {
            it = cutscene_cam_class_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    if (world_changed) {
        parent_opacity_param_cache_.clear();
    } else {
        for (auto it = parent_opacity_param_cache_.begin(); it != parent_opacity_param_cache_.end(); ) {
            if (!refl_.ResolveWeak(it->second.mat_weak)) {
                it = parent_opacity_param_cache_.erase(it);
                ++evicted;
            } else {
                ++it;
            }
        }
    }
    auto prune_vec = [&](auto& vec, auto&& pred) {
        const size_t before = vec.size();
        vec.erase(std::remove_if(vec.begin(), vec.end(), pred), vec.end());
        evicted += (before - vec.size());
    };
    prune_vec(morph_mat_bit_backups_, [&](const SavedMorphMaterialBitBackup& b) { return !refl_.ResolveWeak(b.mat_weak); });
    prune_vec(morph_mat_u32_backups_, [&](const SavedMorphMaterialU32Backup& b) { return !refl_.ResolveWeak(b.mat_weak); });
    prune_vec(morph_lod_scu_backups_, [&](const SavedLodSkinCacheBackup& b) { return !refl_.ResolveWeak(b.mesh_weak); });
    prune_vec(morph_comp_scu_backups_, [&](const SavedCompSkinCacheBackup& b) { return !refl_.ResolveWeak(b.comp_weak); });
    prune_vec(unlocked_excluded_bones_, [&](const UnlockedExcludedBoneBackup& b) { return !refl_.ResolveWeak(b.cdo_weak); });
    for (auto it = comp_cache_index_.begin(); it != comp_cache_index_.end(); ) {
        // Prune dead inner keys even on live pooled actors so reverse-index vectors stay bounded over 6h+ sessions!
        auto& idx = it->second;
        idx.saved_slot_keys.erase(
            std::remove_if(idx.saved_slot_keys.begin(), idx.saved_slot_keys.end(),
                           [&](uint64_t k) { return saved_slot_materials_.count(k) == 0; }),
            idx.saved_slot_keys.end());
        idx.mid_keys.erase(
            std::remove_if(idx.mid_keys.begin(), idx.mid_keys.end(),
                           [&](uint64_t k) { return mid_cache_.count(k) == 0; }),
            idx.mid_keys.end());
        idx.mid_ptrs.erase(
            std::remove_if(idx.mid_ptrs.begin(), idx.mid_ptrs.end(),
                           [&](void* mp) { return mid_owner_map_.count(mp) == 0; }),
            idx.mid_ptrs.end());
        idx.montage_keys.erase(
            std::remove_if(idx.montage_keys.begin(), idx.montage_keys.end(),
                           [&](const std::string& mk) { return active_montages_.count(mk) == 0; }),
            idx.montage_keys.end());
        idx.phys_handles.erase(
            std::remove_if(idx.phys_handles.begin(), idx.phys_handles.end(),
                           [&](UeNativePhysicsNodeHandle ph) { return native_phys_backups_.count(ph) == 0; }),
            idx.phys_handles.end());
        if (component_weaks_.count(it->first) == 0 &&
            idx.saved_slot_keys.empty() && idx.mid_keys.empty() && idx.mid_ptrs.empty() &&
            idx.montage_keys.empty() && idx.phys_handles.empty()) {
            it = comp_cache_index_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    if (world_changed) {
        evicted += failed_asset_cache_.size();
        failed_asset_cache_.clear();
    } else {
        const uint64_t now_ms = NowSteadyMs();
        for (auto it = failed_asset_cache_.begin(); it != failed_asset_cache_.end(); ) {
            if (now_ms >= it->second && (now_ms - it->second) >= kFailedAssetTtlMs) {
                it = failed_asset_cache_.erase(it);
                ++evicted;
            } else {
                ++it;
            }
        }
    }
    if (cached_player_pawn_weak_.expected_ptr && !refl_.ResolveWeak(cached_player_pawn_weak_)) {
        cached_player_pawn_weak_ = {};
        ++evicted;
    }
    if (!pe_unbound_neg_cache_.empty()) {
        for (auto it = pe_unbound_neg_cache_.begin(); it != pe_unbound_neg_cache_.end(); ) {
            if (!refl_.ResolveWeak(it->second.comp_weak) || !refl_.ResolveWeak(it->second.asset_weak)) {
                it = pe_unbound_neg_cache_.erase(it);
                ++evicted;
            } else {
                ++it;
            }
        }
    }
    if (!asset_num_lods_cache_.empty()) {
        for (auto it = asset_num_lods_cache_.begin(); it != asset_num_lods_cache_.end(); ) {
            if (!refl_.ResolveWeak(it->second.asset_weak)) {
                it = asset_num_lods_cache_.erase(it);
                ++evicted;
            } else {
                ++it;
            }
        }
    }
    if (!bone_paths_cache_.empty()) {
        for (auto it = bone_paths_cache_.begin(); it != bone_paths_cache_.end(); ) {
            if (!refl_.ResolveWeak(it->second.asset_weak)) {
                it = bone_paths_cache_.erase(it);
                ++evicted;
            } else {
                ++it;
            }
        }
    }
    bool morph_compat_pruned = false;
    for (auto it = morph_compat_ready_comps_.begin(); it != morph_compat_ready_comps_.end(); ) {
        if (!refl_.ResolveWeak(it->second.comp_weak) || !refl_.ResolveWeak(it->second.key_weak)) {
            it = morph_compat_ready_comps_.erase(it);
            morph_compat_pruned = true;
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = phys_node_struct_layout_cache_.begin(); it != phys_node_struct_layout_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.struct_weak)) {
            it = phys_node_struct_layout_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    if (morph_compat_pruned) {
        RebuildMorphCompatBloomLocked();
    } else {
        morph_compat_comp_count_.store(static_cast<uint32_t>(morph_compat_ready_comps_.size()), std::memory_order_relaxed);
    }
    for (auto it = morph_compat_patched_mats_.begin(); it != morph_compat_patched_mats_.end(); ) {
        if (!refl_.ResolveWeak(it->second)) {
            it = morph_compat_patched_mats_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = mesh_morph_fnames_cache_.begin(); it != mesh_morph_fnames_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.mesh_weak)) {
            it = mesh_morph_fnames_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = mesh_bone_fnames_cache_.begin(); it != mesh_bone_fnames_cache_.end(); ) {
        if (!refl_.ResolveWeak(it->second.mesh_weak)) {
            it = mesh_bone_fnames_cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = adopted_author_ppabp_.begin(); it != adopted_author_ppabp_.end(); ) {
        if (!refl_.ResolveWeak(it->second)) {
            it = adopted_author_ppabp_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    auto prune_weak_comp_map = [&](std::unordered_map<UeComponentHandle, UeWeakObjectHandle>& m) {
        for (auto it = m.begin(); it != m.end(); ) {
            if (!refl_.ResolveWeak(it->second)) {
                it = m.erase(it);
                ++evicted;
            } else {
                ++it;
            }
        }
        if (m.size() >= 2048u) EvictHalfMap(m);
    };
    prune_weak_comp_map(morph_diag_logged_comps_);
    prune_weak_comp_map(anim_var_diag_logged_comps_);
    prune_weak_comp_map(anim_var_matched_logged_comps_);
    prune_weak_comp_map(prehook_need_init_logged_);
    if (morph_missing_logged_keys_.size() >= 256u) morph_missing_logged_keys_.clear();
    stale_gc_evictions_ += evicted;
    return evicted;
}

SpfUe54LiveBridge::PeFastTag SpfUe54LiveBridge::ClassifyFunctionFast(const void* uobj, const void* ufunc) {
    // O(1) single-word atomic zero-allocation hot-path lookup using ufunc->NamePrivate.ComparisonIndex
    const int32_t fn_idx = refl_.GetObjectFName(ufunc).comparison_index;
    auto& slot = pe_fast_cache_[static_cast<uint32_t>(fn_idx) & (kFastCacheSize - 1u)];
    const uint64_t packed = slot.load(std::memory_order_relaxed);
    const auto cached_tag = static_cast<PeFastTag>(packed & 0xFFu);
    const int32_t cached_idx = static_cast<int32_t>(static_cast<uint32_t>(packed >> 8));
    if (cached_tag != PeFastTag::Unknown && cached_idx == fn_idx) {
        return cached_tag;
    }

    // Cold path: resolve FName ONCE and populate direct-mapped slot atomically
    ++cold_classifications_;
    const std::string fn_name = refl_.GetObjectName(ufunc);
    PeFastTag tag = PeFastTag::Ignored;

    if (!fn_name.empty()) {
        if (EqualsIgnoreCase(fn_name, "ShowMaterialSection")) {
            tag = PeFastTag::ShowMaterialSection;
        } else if (EqualsIgnoreCase(fn_name, "ShowAllMaterialSections")) {
            tag = PeFastTag::ShowAllMaterialSections;
        } else if (EqualsIgnoreCase(fn_name, "SetMaterial")) {
            tag = PeFastTag::SetMaterial;
        } else if (EqualsIgnoreCase(fn_name, "SetMaterialByName")) {
            tag = PeFastTag::SetMaterialByName;
        } else if (EqualsIgnoreCase(fn_name, "CreateDynamicMaterialInstance")) {
            tag = PeFastTag::CreateDynamicMaterialInstance;
        } else if (EqualsIgnoreCase(fn_name, "SetDisablePostProcessBlueprint")) {
            tag = PeFastTag::SetDisablePostProcessBlueprint;
        } else if (EqualsIgnoreCase(fn_name, "SetOverridePostProcessAnimBP")) {
            tag = PeFastTag::SetOverridePostProcessAnimBP;
        } else if (EqualsIgnoreCase(fn_name, "SetAnimInstanceClass")) {
            tag = PeFastTag::SetAnimInstanceClass;
        } else if (EqualsIgnoreCase(fn_name, "OnClicked")) {
            tag = PeFastTag::ChildOnClicked;
        } else if (EqualsIgnoreCase(fn_name, "OnValueChanged")) {
            tag = PeFastTag::ChildOnValueChanged;
        } else if (EqualsIgnoreCase(fn_name, "OnCheckStateChanged")) {
            tag = PeFastTag::ChildOnCheckStateChanged;
        } else if (StartsWithIgnoreCaseLocal(fn_name, "Spf")) {
            const std::string cls_name = refl_.GetClassName(uobj);
            const std::string owner_name = refl_.GetObjectName(refl_.GetObjectOuter(ufunc));
            if (cls_name.find("BFL_SpfApi") != std::string::npos ||
                owner_name.find("BFL_SpfApi") != std::string::npos) {
                tag = PeFastTag::BflSpfApi;
            }
        }
    }

    slot.store(PackFastFnSlot(fn_idx, tag), std::memory_order_relaxed);
    return tag;
}

std::shared_ptr<const SpfUe54LiveBridge::CachedUFunction> SpfUe54LiveBridge::LookupCachedFunction(
    const void* uclass, std::string_view func_name) {
    if (!IsFastUserPtr(uclass) || func_name.empty()) return nullptr;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = func_cache_.find(uclass); it != func_cache_.end()) {
            if (refl_.ResolveWeak(it->second.cls_weak) == uclass) {
                for (auto eit = it->second.entries.begin(); eit != it->second.entries.end(); ++eit) {
                    if (EqualsIgnoreCase(eit->first, func_name)) {
                        if (!eit->second || !eit->second->ufunc) return nullptr;
                        if (refl_.ResolveWeak(eit->second->ufunc_weak) == eit->second->ufunc) {
                            return eit->second;
                        }
                        it->second.entries.erase(eit);
                        ++stale_gc_evictions_;
                        break;
                    }
                }
            } else {
                func_cache_.erase(it);
                ++stale_gc_evictions_;
            }
        }
    }

    // Cold path: walk UStruct::SuperStruct + Children ONCE per live (UClass*, FuncName)
    void* ufunc = refl_.FindFunction(uclass, func_name, true);
    auto entry = std::make_shared<CachedUFunction>();
    entry->ufunc = ufunc;
    if (ufunc) {
        entry->ufunc_weak = refl_.MakeWeak(ufunc);
        entry->params = refl_.EnumerateFunctionParams(ufunc);
        uint16_t sz = refl_.GetFunctionParmsSize(ufunc);
        for (const auto& p : entry->params) {
            const uint32_t end = p.offset + static_cast<uint32_t>(std::max(1, p.element_size));
            if (end > sz) sz = static_cast<uint16_t>(end);
        }
        entry->parms_size = sz;
    }

    std::lock_guard<std::mutex> lk(cache_mu_);
    if (func_cache_.size() >= 2048u) {
        for (auto it = func_cache_.begin(); it != func_cache_.end(); ) {
            if (!refl_.ResolveWeak(it->second.cls_weak)) {
                it = func_cache_.erase(it);
                ++stale_gc_evictions_;
            } else {
                ++it;
            }
        }
        if (func_cache_.size() >= 2048u) EvictHalfMap(func_cache_);
    }
    auto& slot = func_cache_[uclass];
    if (slot.cls_weak.expected_ptr != uclass || refl_.ResolveWeak(slot.cls_weak) != uclass) {
        slot.cls_weak = refl_.MakeWeak(uclass);
        slot.entries.clear();
    }
    for (const auto& kv : slot.entries) {
        if (EqualsIgnoreCase(kv.first, func_name)) {
            return (kv.second && kv.second->ufunc) ? kv.second : nullptr;
        }
    }
    slot.entries.emplace_back(std::string(func_name), entry);
    return entry->ufunc ? entry : nullptr;
}

std::shared_ptr<const std::vector<ReflectedParamInfo>> SpfUe54LiveBridge::LookupCachedFuncParams(const void* ufunc) {
    static const auto kEmpty = std::make_shared<const std::vector<ReflectedParamInfo>>();
    if (!IsFastUserPtr(ufunc)) return kEmpty;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = ufunc_params_cache_.find(ufunc); it != ufunc_params_cache_.end()) {
            if (refl_.ResolveWeak(it->second.ufunc_weak) == ufunc && it->second.params) {
                return it->second.params;
            }
            ufunc_params_cache_.erase(it);
            ++stale_gc_evictions_;
        }
    }
    auto parms = std::make_shared<const std::vector<ReflectedParamInfo>>(refl_.EnumerateFunctionParams(ufunc));
    std::lock_guard<std::mutex> lk(cache_mu_);
    if (ufunc_params_cache_.size() >= 4096u) {
        for (auto it = ufunc_params_cache_.begin(); it != ufunc_params_cache_.end(); ) {
            if (!refl_.ResolveWeak(it->second.ufunc_weak)) {
                it = ufunc_params_cache_.erase(it);
                ++stale_gc_evictions_;
            } else {
                ++it;
            }
        }
        if (ufunc_params_cache_.size() >= 4096u) EvictHalfMap(ufunc_params_cache_);
    }
    ufunc_params_cache_[ufunc] = {refl_.MakeWeak(ufunc), parms};
    return parms;
}

std::shared_ptr<const SpfUe54LiveBridge::CachedClassAnimProps>
SpfUe54LiveBridge::GetOrBuildAnimClassProps(const void* uclass) {
    if (!IsFastUserPtr(uclass)) return nullptr;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = anim_prop_cache_.find(uclass); it != anim_prop_cache_.end()) {
            if (it->second && refl_.ResolveWeak(it->second->cls_weak) == uclass) {
                return it->second;
            }
            anim_prop_cache_.erase(it);
            ++stale_gc_evictions_;
        }
    }

    // Single-pass zero-alloc full FProperty indexer for this AnimInstance UClass hierarchy:
    // eliminates repeated SuperStruct/ChildProperties walks on first bind (70 walks -> 2 walks!)
    // and turns every 60Hz AnimVar lookup into an O(1) integer hash probe with 0 string compares.
    static const uint64_t kHashFloatProp  = Ue54ReflectionReader::HashShortNameLowerFnv1a("FloatProperty");
    static const uint64_t kHashDoubleProp = Ue54ReflectionReader::HashShortNameLowerFnv1a("DoubleProperty");
    static const uint64_t kHashBoolProp   = Ue54ReflectionReader::HashShortNameLowerFnv1a("BoolProperty");
    static const uint64_t kHashIntProp    = Ue54ReflectionReader::HashShortNameLowerFnv1a("IntProperty");
    static const uint64_t kHashStructProp = Ue54ReflectionReader::HashShortNameLowerFnv1a("StructProperty");
    static const uint64_t kHashVector     = Ue54ReflectionReader::HashShortNameLowerFnv1a("Vector");
    static const uint64_t kHashVector3d   = Ue54ReflectionReader::HashShortNameLowerFnv1a("Vector3d");
    static const uint64_t kHashVector3f   = Ue54ReflectionReader::HashShortNameLowerFnv1a("Vector3f");
    static const uint64_t kHashRotator    = Ue54ReflectionReader::HashShortNameLowerFnv1a("Rotator");
    static const uint64_t kHashRotator3d  = Ue54ReflectionReader::HashShortNameLowerFnv1a("Rotator3d");
    static const uint64_t kHashRotator3f  = Ue54ReflectionReader::HashShortNameLowerFnv1a("Rotator3f");

    auto table = std::make_shared<CachedClassAnimProps>();
    table->cls_weak = refl_.MakeWeak(uclass);
    table->by_hash.reserve(64u);

    const auto& prof = refl_.Profile();
    const uint32_t pay = refl_.PropertySubclassPayloadOffset();
    auto hash_fname_fast = [&](UeFName fn, uint64_t& out_h) -> bool {
        if (refl_.HashFNameLowerZeroAlloc(fn, out_h)) return true;
        const std::string nm = refl_.ResolveFName(fn);
        if (nm.empty()) return false;
        out_h = Ue54ReflectionReader::HashShortNameLowerFnv1a(nm);
        return true;
    };

    const void* cur_struct = uclass;
    const bool walked_ok = InvokeWithSeh([&]() {
        for (int cls_depth = 0; cur_struct && cls_depth < 32 && IsFastUserPtr(cur_struct); ++cls_depth) {
            const void* field = ReadAt<const void*>(cur_struct, prof.ustruct_child_properties);
            for (int guard = 0; field && guard < 1024 && IsFastUserPtr(field); ++guard) {
                const void* fcls = ReadAt<const void*>(field, prof.ffield_class);
                if (IsFastUserPtr(fcls)) {
                    uint64_t fcls_h = 0;
                    if (hash_fname_fast(ReadAt<UeFName>(fcls, 0), fcls_h)) {
                        const int32_t elem_sz = ReadAt<int32_t>(field, prof.fprop_element_size);
                        CachedAnimProp cap;
                        cap.offset = ReadAt<uint32_t>(field, prof.fprop_offset_internal);
                        cap.elem_size = elem_sz;
                        if (fcls_h == kHashFloatProp && elem_sz == 4) {
                            cap.kind = AnimPropKind::Float;
                        } else if (fcls_h == kHashDoubleProp && elem_sz == 8) {
                            cap.kind = AnimPropKind::Double;
                        } else if (fcls_h == kHashBoolProp && elem_sz == 1) {
                            cap.kind = AnimPropKind::Bool;
                            const uint8_t fsz = ReadAt<uint8_t>(field, pay + 0u);
                            const uint8_t boff = ReadAt<uint8_t>(field, pay + 1u);
                            const uint8_t bmask = ReadAt<uint8_t>(field, pay + 2u);
                            const uint8_t fmask = ReadAt<uint8_t>(field, pay + 3u);
                            if (fsz > 0u && fsz <= 8u && boff < 8u && bmask != 0u && fmask != 0u) {
                                cap.bool_byte_offset = boff;
                                cap.bool_byte_mask = bmask;
                                cap.bool_field_mask = fmask;
                            }
                        } else if (fcls_h == kHashIntProp && elem_sz == 4) {
                            cap.kind = AnimPropKind::Int;
                        } else if (fcls_h == kHashStructProp) {
                            const void* st = refl_.GetStructPropertyStruct(field);
                            uint64_t st_h = 0;
                            if (IsFastUserPtr(st) && hash_fname_fast(ReadAt<UeFName>(st, prof.uobj_name), st_h) &&
                                (st_h == kHashVector || st_h == kHashVector3d || st_h == kHashVector3f ||
                                 st_h == kHashRotator || st_h == kHashRotator3d || st_h == kHashRotator3f)) {
                                if (elem_sz == 24) cap.kind = AnimPropKind::StructVec3D;
                                else if (elem_sz == 12) cap.kind = AnimPropKind::StructVec3F;
                            }
                        }
                        if (cap.kind != AnimPropKind::NotFound) {
                            uint64_t name_h = 0;
                            if (hash_fname_fast(ReadAt<UeFName>(field, prof.ffield_name), name_h)) {
                                table->by_hash.try_emplace(name_h, cap);
                            }
                        }
                    }
                }
                field = ReadAt<const void*>(field, prof.ffield_next);
            }
            cur_struct = ReadAt<const void*>(cur_struct, prof.ustruct_super);
        }
    });
    if (!walked_ok) {
        return nullptr;
    }

    std::lock_guard<std::mutex> lk(cache_mu_);
    if (anim_prop_cache_.size() >= 2048u) {
        for (auto it = anim_prop_cache_.begin(); it != anim_prop_cache_.end(); ) {
            if (!it->second || !refl_.ResolveWeak(it->second->cls_weak)) {
                it = anim_prop_cache_.erase(it);
                ++stale_gc_evictions_;
            } else {
                ++it;
            }
        }
        if (anim_prop_cache_.size() >= 2048u) EvictHalfMap(anim_prop_cache_);
    }
    anim_prop_cache_[uclass] = table;
    return table;
}

SpfUe54LiveBridge::CachedAnimProp SpfUe54LiveBridge::LookupCachedAnimProp(
    const void* uclass, std::string_view prop_name) {
    if (!IsFastUserPtr(uclass) || prop_name.empty()) return {};
    const auto table = GetOrBuildAnimClassProps(uclass);
    if (!table) return {};
    const uint64_t h = Ue54ReflectionReader::HashShortNameLowerFnv1a(prop_name);
    if (auto it = table->by_hash.find(h); it != table->by_hash.end()) {
        return it->second;
    }
    return {};
}

void SpfUe54LiveBridge::InvalidateComponentAnimCache(UeComponentHandle comp) {
    if (comp == 0) return;
    std::lock_guard<std::mutex> lk(cache_mu_);
    // NOTE: Never erase component_weaks_ here! InvalidateComponentAnimCache is invoked on LIVE components
    // whenever AnimInstance changes (ReinitPostProcessAnimInstance / SetOverridePostProcessAnimBP).
    comp_anim_cache_.erase(comp);
}

void SpfUe54LiveBridge::InvokeOriginalProcessEventDirect(void* obj, void* ufunc, void* params) {
    if (!obj || !ufunc || !refl_.Symbols().process_event) return;
    ScopedInternalPeDepth pe_guard;
    refl_.Symbols().process_event(obj, ufunc, params);
    ++pe_calls_issued_;
}

bool SpfUe54LiveBridge::InvokeReflectedFunction(
    void* target_obj,
    std::string_view func_name,
    const std::function<void(void*, const std::vector<ReflectedParamInfo>&)>& fill_fn,
    const std::function<void(const void*, const std::vector<ReflectedParamInfo>&)>& read_fn) {
    if (!target_obj || !refl_.Symbols().process_event) return false;
    if (!refl_.IsObjectAlive(target_obj)) return false;

    const void* uclass = refl_.GetObjectClass(target_obj);
    auto cf = LookupCachedFunction(uclass, func_name);
    if (!cf || !cf->ufunc || !refl_.ResolveWeak(cf->ufunc_weak)) return false;

    // 32-byte aligned buffer (safe for AVX FTransform / VectorRegister4Double + LineTraceSingle/BreakHitResult!)
    constexpr size_t kStackBufSize = 640;
    alignas(32) uint8_t stack_buf[kStackBufSize]{};
    std::vector<uint8_t> heap_buf;
    const size_t needed = std::max<size_t>(cf->parms_size, 64);
    uint8_t* raw_buf = stack_buf;
    if (needed > kStackBufSize) {
        heap_buf.assign(needed + 32u, 0);
        const uintptr_t p = reinterpret_cast<uintptr_t>(heap_buf.data());
        raw_buf = reinterpret_cast<uint8_t*>((p + 31u) & ~static_cast<uintptr_t>(31u));
    }

    if (fill_fn) fill_fn(raw_buf, cf->params);

    uint32_t seh_code = 0;
    bool invoked = false;
    {
        ScopedInternalPeDepth pe_guard;
        invoked = InvokeWithSeh([&]() {
            refl_.Symbols().process_event(target_obj, cf->ufunc, raw_buf);
        }, &seh_code);
    }
    if (!invoked) {
        SpfLogger::Instance().Log(
            LogLevel::Error, "SEH",
            "ProcessEvent faulted on %s (exc=0x%08X); call aborted safely",
            std::string(func_name).c_str(), seh_code);
        return false;
    }
    ++pe_calls_issued_;

    if (read_fn) read_fn(raw_buf, cf->params);
    return true;
}

void SpfUe54LiveBridge::RecordMidOwner(
    void* mid,
    void* owner_comp,
    int slot_index,
    const std::string& source_mat_path) {
    if (!mid || !owner_comp || slot_index < 0) return;
    std::lock_guard<std::mutex> lk(cache_mu_);
    if (mid_owner_map_.size() >= 4096u) {
        for (auto it = mid_owner_map_.begin(); it != mid_owner_map_.end(); ) {
            const bool mid_ok = !it->second.mid_weak.IsSet() || refl_.ResolveWeak(it->second.mid_weak) == it->first;
            if (!mid_ok || !refl_.ResolveWeak(it->second.comp_weak)) it = mid_owner_map_.erase(it);
            else ++it;
        }
        if (mid_owner_map_.size() >= 4096u) EvictHalfMap(mid_owner_map_);
    }
    auto& entry = mid_owner_map_[mid];
    entry.comp_weak = refl_.MakeWeak(owner_comp);
    entry.mid_weak = refl_.MakeWeak(mid);
    entry.slot_index = slot_index;
    TrackCompMidPtrLocked(reinterpret_cast<UeComponentHandle>(owner_comp), mid);
    if (!source_mat_path.empty()) {
        entry.source_mat_path = source_mat_path;
    }
}

std::string SpfUe54LiveBridge::ResolveMidParentMaterialPath(void* mid) {
    if (!mid || !refl_.IsObjectAlive(mid)) return {};
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = mid_owner_map_.find(mid); it != mid_owner_map_.end() && !it->second.source_mat_path.empty()) {
            const bool mid_ok = !it->second.mid_weak.IsSet() || refl_.ResolveWeak(it->second.mid_weak) == mid;
            if (mid_ok) return it->second.source_mat_path;
            mid_owner_map_.erase(it);
        }
    }
    if (!mid_parent_prop_probed_) {
        mid_parent_prop_probed_ = true;
        uint32_t off = 0;
        if (refl_.FindPropertyOffset(mid, "Parent", off)) {
            mid_parent_prop_offset_ = off;
        }
    }
    if (mid_parent_prop_offset_ == UINT32_MAX) return {};
    void* cur = ReadAt<void*>(mid, mid_parent_prop_offset_);
    for (int hop = 0; cur && hop < 4 && refl_.IsObjectAlive(cur); ++hop) {
        const std::string cls = refl_.GetClassName(cur);
        if (cls.find("MaterialInstanceDynamic") == std::string::npos) {
            const std::string p = NormalizeUePath(refl_.GetFullObjectPath(cur));
            if (!p.empty()) {
                CacheObservedAssetPtr(p, cur);
                return p;
            }
            break;
        }
        cur = ReadAt<void*>(cur, mid_parent_prop_offset_);
    }
    return {};
}

void SpfUe54LiveBridge::CacheObservedAssetPtr(const std::string& ue_path, void* obj) {
    if (ue_path.empty() || !obj) return;
    const std::string key = "o:" + ToLowerAscii(NormalizeUePath(ue_path));
    std::lock_guard<std::mutex> lk(cache_mu_);
    if (asset_ptr_cache_.size() >= 4096u) {
        for (auto it = asset_ptr_cache_.begin(); it != asset_ptr_cache_.end(); ) {
            if (!refl_.ResolveWeak(it->second)) it = asset_ptr_cache_.erase(it);
            else ++it;
        }
        if (asset_ptr_cache_.size() >= 4096u) asset_ptr_cache_.clear();
    }
    asset_ptr_cache_[key] = refl_.MakeWeak(obj);
    failed_asset_cache_.erase(key);
}

int SpfUe54LiveBridge::ResolveMaterialSlotIndexByName(void* comp, UeFName slot_name) {
    if (!comp || slot_name.IsNone()) return -1;
    int32_t out_idx = -1;
    InvokeReflectedFunction(
        comp, "GetMaterialIndex",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"MaterialSlotName", "SlotName"})) {
                    std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &slot_name, sizeof(UeFName));
                }
            }
        },
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    out_idx = static_cast<int32_t>(Ue54ReflectionReader::ReadIntParam(buf, p));
                    break;
                }
            }
        });
    return out_idx;
}

// ----------------------------------------------------------------------------
// ProcessEvent Interception (O(1) Hot-Path Filter + Way B + Zero-Flicker + Way A)
// ----------------------------------------------------------------------------

bool SpfUe54LiveBridge::TryLazyBindUnboundMesh(void* uobj, LiveBridgeContext& ctx) {
    if (!uobj || !on_demand_bind_cb_) return false;
    const UeComponentHandle comp = reinterpret_cast<UeComponentHandle>(uobj);
    if (ctx.ue_runtime.IsComponentManaged(comp)) return true;
    if (!refl_.IsObjectAlive(uobj)) return false;

    const auto& prof = refl_.Profile();
    void* cur_asset = (prof.skinned_mesh_asset != 0) ? ReadAt<void*>(uobj, prof.skinned_mesh_asset) : nullptr;
    if (!cur_asset || !refl_.IsObjectAlive(cur_asset)) return false;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = pe_unbound_neg_cache_.find(uobj); it != pe_unbound_neg_cache_.end()) {
            if (refl_.ResolveWeak(it->second.comp_weak) == uobj &&
                refl_.ResolveWeak(it->second.asset_weak) == cur_asset) {
                return false; // Already checked this exact live (comp, asset) pair and confirmed unmodded (~5 ns fast skip)
            }
            pe_unbound_neg_cache_.erase(it);
        }
    }
    if (on_demand_bind_cb_(uobj)) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        pe_unbound_neg_cache_.erase(uobj);
        return ctx.ue_runtime.IsComponentManaged(comp);
    }
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (pe_unbound_neg_cache_.size() > 4096) pe_unbound_neg_cache_.clear();
        pe_unbound_neg_cache_[uobj] = {refl_.MakeWeak(uobj), refl_.MakeWeak(cur_asset)};
    }
    return false;
}

int32_t SpfUe54LiveBridge::GetComponentNumLods(void* comp) {
    if (!comp || !refl_.Symbols().process_event) return 1;
    if (!IsComponentAlive(reinterpret_cast<UeComponentHandle>(comp))) return 1;
    const auto& prof = refl_.Profile();
    void* asset = (prof.skinned_mesh_asset != 0) ? ReadAt<void*>(comp, prof.skinned_mesh_asset) : nullptr;
    if (asset && !refl_.IsObjectAlive(asset)) asset = nullptr;
    if (asset) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = asset_num_lods_cache_.find(asset); it != asset_num_lods_cache_.end()) {
            if (refl_.ResolveWeak(it->second.asset_weak) == asset) {
                return it->second.num_lods;
            }
            asset_num_lods_cache_.erase(it);
        }
    }
    int32_t num_lods = 1;
    bool got = false;
    InvokeReflectedFunction(
        comp, "GetNumLODs", nullptr,
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    const int32_t v = static_cast<int32_t>(Ue54ReflectionReader::ReadIntParam(buf, p));
                    if (v >= 1 && v <= 8) {
                        num_lods = v;
                        got = true;
                    }
                    break;
                }
            }
        });
    if (asset && got) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        asset_num_lods_cache_[asset] = {refl_.MakeWeak(asset), num_lods};
    }
    return num_lods;
}

int32_t SpfUe54LiveBridge::CachedNumLodsForComponent(UeComponentHandle comp) {
    return GetComponentNumLods(reinterpret_cast<void*>(comp));
}

int32_t SpfUe54LiveBridge::CurrentGObjectsCount() const {
    if (!refl_.Symbols().gobjects) return 0;
    return ReadAt<int32_t>(refl_.Symbols().gobjects, refl_.Profile().gobjects_num_elements);
}

bool SpfUe54LiveBridge::OnPreProcessEvent(void* uobj, void* ufunc, void* params, LiveBridgeContext& ctx) {
    if (!uobj || !ufunc) return false;
    if (g_tls_internal_pe_depth > 0) return false;
    ++pe_hook_calls_;

    const PeFastTag tag = ClassifyFunctionFast(uobj, ufunc);
    if (tag == PeFastTag::Ignored ||
        tag == PeFastTag::ShowAllMaterialSections ||
        tag == PeFastTag::CreateDynamicMaterialInstance ||
        tag == PeFastTag::SetOverridePostProcessAnimBP ||
        tag == PeFastTag::SetAnimInstanceClass ||
        (tag == PeFastTag::ShowMaterialSection &&
         native_show_section_detour_active_.load(std::memory_order_acquire))) {
        ++fast_path_skips_;
        return false;
    }

    // Lock-free O(1) pre-filters BEFORE acquiring runtime_mutex:
    //   - SetMaterial/SetMaterialByName: only care if SPF holds a saved slot override on this component
    //   - SetDisablePostProcessBlueprint: only care if this component is tracked by SPF
    //   - ChildOnClicked/OnValueChanged/OnCheckStateChanged: only care if any Way-A child controls are bound
    if ((tag == PeFastTag::SetMaterial || tag == PeFastTag::SetMaterialByName) &&
        !HasSavedSlotMaterialForCompFast(uobj)) {
        ++fast_path_skips_;
        return false;
    }
    if (tag == PeFastTag::SetDisablePostProcessBlueprint && !IsTrackedComponentFast(uobj)) {
        ++fast_path_skips_;
        return false;
    }
    if ((tag == PeFastTag::ChildOnClicked ||
         tag == PeFastTag::ChildOnValueChanged ||
         tag == PeFastTag::ChildOnCheckStateChanged) &&
        !HasAnyBoundChildrenFast()) {
        ++fast_path_skips_;
        return false;
    }
    ++pe_handled_hits_;

    // Acquire runtime_mutex ONLY on verified slow paths so UI thread reads are 100% race-free
    // while 99.9%+ of game ProcessEvent calls remain completely lock-free!
    std::unique_lock<std::recursive_mutex> rt_lock;
    if (ctx.runtime_mutex) rt_lock = std::unique_lock<std::recursive_mutex>(*ctx.runtime_mutex);

    // 1) Way B: Pure-Blueprint BFL_SpfApi::Spf* interception
    if (tag == PeFastTag::BflSpfApi) {
        const std::string fn_name = refl_.GetObjectName(ufunc);
        const auto plist = LookupCachedFuncParams(ufunc);
        std::string mod_id, arg1, arg2;
        double num_val = 0.0;
        int positional_str = 0;

        for (const auto& p : *plist) {
            if (p.is_return_param || !params) continue;
            if (ParamNameMatches(p.name, {"ModId", "ModID"})) {
                mod_id = Ue54ReflectionReader::ReadStringOrNameParam(params, p, refl_);
            } else if (ParamNameMatches(p.name, {"CommandLine", "VarName", "GroupId", "ActionId", "AnimId", "WidgetId", "Arg1"})) {
                arg1 = Ue54ReflectionReader::ReadStringOrNameParam(params, p, refl_);
            } else if (ParamNameMatches(p.name, {"Arg2"})) {
                arg2 = Ue54ReflectionReader::ReadStringOrNameParam(params, p, refl_);
            } else if (ParamNameMatches(p.name, {"Value", "StateIndex", "bOpen"})) {
                if (p.is_bool || p.element_size == 1) {
                    num_val = Ue54ReflectionReader::ReadBoolParam(params, p) ? 1.0 : 0.0;
                } else if (ParamNameMatches(p.name, {"StateIndex"})) {
                    num_val = static_cast<double>(Ue54ReflectionReader::ReadIntParam(params, p));
                } else {
                    num_val = Ue54ReflectionReader::ReadFloatOrDoubleParam(params, p);
                }
            } else if (p.kind == ReflectedParamKind::String ||
                       p.kind == ReflectedParamKind::Name ||
                       (p.kind == ReflectedParamKind::Unknown &&
                        p.element_size == static_cast<int32_t>(sizeof(UeFString)))) {
                const std::string s = Ue54ReflectionReader::ReadStringOrNameParam(params, p, refl_);
                if (positional_str == 0 && mod_id.empty()) mod_id = s;
                else if (positional_str == 1 && arg1.empty()) arg1 = s;
                else if (arg2.empty()) arg2 = s;
                ++positional_str;
            }
        }

        ++bfl_calls_intercepted_;
        ExprEvalContext env;
        env.game_in_cutscene = cached_in_cutscene_;
        std::vector<RuntimeCommand> cmds;
        const auto counts = ctx.ue_runtime.CollectEntityCounts();
        if (ctx.ui_orchestrator.OnBlueprintApiCall(
                fn_name, mod_id, arg1, arg2, num_val, ctx.store, counts, env, cmds)) {
            if (!cmds.empty()) ctx.ue_runtime.ApplyCommands(cmds, ctx.store, env);
            if (on_umg_mutated_cb_) on_umg_mutated_cb_();
        }
        return true; // Short-circuit empty Blueprint stub
    }

    // 2) Zero-flicker guard on USkinnedMeshComponent::ShowMaterialSection!
    if (tag == PeFastTag::ShowMaterialSection && params) {
        const auto plist = LookupCachedFuncParams(ufunc);
        const ReflectedParamInfo* p_mat = nullptr;
        const ReflectedParamInfo* p_sec = nullptr;
        const ReflectedParamInfo* p_show = nullptr;
        for (const auto& p : *plist) {
            if (ParamNameMatches(p.name, {"MaterialID"})) p_mat = &p;
            else if (ParamNameMatches(p.name, {"SectionIndex"})) p_sec = &p;
            else if (ParamNameMatches(p.name, {"bShow", "Show"})) p_show = &p;
        }
        if ((p_mat || p_sec) && p_show) {
            int slot_idx = p_mat ? static_cast<int>(Ue54ReflectionReader::ReadIntParam(params, *p_mat)) : -1;
            if (slot_idx < 0 && p_sec) {
                slot_idx = static_cast<int>(Ue54ReflectionReader::ReadIntParam(params, *p_sec));
            }
            if (slot_idx >= 0) {
                bool show_val = Ue54ReflectionReader::ReadBoolParam(params, *p_show);
                const UeComponentHandle comp = reinterpret_cast<UeComponentHandle>(uobj);
                bool managed = ctx.ue_runtime.IsComponentManaged(comp);
                if (!managed) {
                    // Frame-0 lazy bind: catches freshly spawned components in recycled GUObjectArray slots immediately!
                    managed = TryLazyBindUnboundMesh(uobj, ctx);
                }
                if (managed && !ctx.store.IsGlobalPaused() && ctx.config.enable_zero_flicker_guard) {
                    if (!ctx.ue_runtime.FilterGameShowMaterialSection(comp, slot_idx, show_val)) {
                        Ue54ReflectionReader::WriteBoolParam(params, *p_show, show_val);
                    }
                }
            }
        }
        return false;
    }

    // 2a) Guard SetDisablePostProcessBlueprint(true) when an active physics profile/layer requires PPABP enabled!
    if (tag == PeFastTag::SetDisablePostProcessBlueprint && params) {
        const UeComponentHandle comp = reinterpret_cast<UeComponentHandle>(uobj);
        if (!ctx.store.IsGlobalPaused() && ctx.ue_runtime.ShouldKeepPostProcessAnimEnabled(comp)) {
            const auto plist = LookupCachedFuncParams(ufunc);
            for (const auto& p : *plist) {
                if (!p.is_return_param && ParamNameMatches(p.name, {"bInDisablePostProcess", "InDisablePostProcess"})) {
                    if (Ue54ReflectionReader::ReadBoolParam(params, p)) {
                        {
                            std::lock_guard<std::mutex> lk(cache_mu_);
                            if (saved_disable_ppabp_.find(comp) == saved_disable_ppabp_.end()) {
                                saved_disable_ppabp_[comp] = {refl_.MakeWeak(uobj), true};
                            }
                        }
                        Ue54ReflectionReader::WriteBoolParam(params, p, false);
                    }
                    break;
                }
            }
        }
        return false;
    }

    // 2b) MIEffectMgr Translucent Guard: SetMaterial / SetMaterialByName
    if ((tag == PeFastTag::SetMaterial || tag == PeFastTag::SetMaterialByName) && params) {
        const auto plist = LookupCachedFuncParams(ufunc);
        int slot_idx = -1;
        void* mat_ptr = nullptr;
        const ReflectedParamInfo* p_mat_arg = nullptr;
        for (const auto& p : *plist) {
            if (p.is_return_param) continue;
            if (tag == PeFastTag::SetMaterial && ParamNameMatches(p.name, {"ElementIndex", "MaterialIndex"})) {
                slot_idx = static_cast<int>(Ue54ReflectionReader::ReadIntParam(params, p));
            } else if (tag == PeFastTag::SetMaterialByName && ParamNameMatches(p.name, {"MaterialSlotName", "SlotName"})) {
                slot_idx = ResolveMaterialSlotIndexByName(uobj, ReadAt<UeFName>(params, p.offset));
            } else if (ParamNameMatches(p.name, {"Material", "NewMaterial"})) {
                mat_ptr = Ue54ReflectionReader::ReadPtrParam(params, p);
                p_mat_arg = &p;
            }
        }
        if (slot_idx >= 0 && !ctx.store.IsGlobalPaused() && p_mat_arg) {
            const UeComponentHandle comp = reinterpret_cast<UeComponentHandle>(uobj);
            // Zero-flicker MIEffectMgr guard: if SPF holds an active translucent MID on this slot,
            // rewrite the incoming Material pointer to our translucent MID so hit-flash/wet/UI lighting
            // swaps cannot silently clobber transparency!
            const uint64_t key = (static_cast<uint64_t>(comp) << 16) ^ static_cast<uint64_t>(slot_idx & 0xFFFF);
            void* guarded_tmid = nullptr;
            {
                std::lock_guard<std::mutex> lk(cache_mu_);
                auto sit = saved_slot_materials_.find(key);
                if (sit != saved_slot_materials_.end() &&
                    refl_.ResolveWeak(sit->second.comp_weak) == uobj &&
                    sit->second.translucent_swapped) {
                    void* tmid = refl_.ResolveWeak(sit->second.translucent_mid_weak);
                    if (tmid && tmid != mat_ptr && refl_.IsObjectAlive(tmid)) {
                        if (mat_ptr && refl_.IsObjectAlive(mat_ptr) && !refl_.ResolveWeak(sit->second.orig_mat_weak)) {
                            UnpinMaterialRootLocked(sit->second.orig_mat_weak, sit->second.orig_mat_pinned);
                            sit->second.orig_mat_pinned = false;
                            sit->second.orig_mat_weak = refl_.MakeWeak(mat_ptr);
                            const std::string mat_cls = refl_.GetClassName(mat_ptr);
                            if (!EqualsIgnoreCase(mat_cls, "MaterialInstanceDynamic")) {
                                sit->second.orig_mat_pinned = PinMaterialRootLocked(mat_ptr);
                            }
                        }
                        guarded_tmid = tmid;
                    }
                }
            }
            if (guarded_tmid) {
                Ue54ReflectionReader::WritePtrParam(params, *p_mat_arg, guarded_tmid);
            }
        }
        return false;
    }

    // 3) Way A: Zero-Blueprint auto-bound child UMG control callback (GC-validated!)
    if (tag == PeFastTag::ChildOnClicked ||
        tag == PeFastTag::ChildOnValueChanged ||
        tag == PeFastTag::ChildOnCheckStateChanged) {
        BoundChildEntry entry;
        bool found = false;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (auto it = child_ptr_to_binding_.find(uobj); it != child_ptr_to_binding_.end()) {
                if (refl_.ResolveWeak(it->second.child_weak) == uobj) {
                    entry = it->second;
                    found = true;
                } else {
                    child_ptr_to_binding_.erase(it);
                    bound_child_count_.store(static_cast<uint32_t>(child_ptr_to_binding_.size()), std::memory_order_relaxed);
                    ++stale_gc_evictions_;
                }
            }
        }
        if (found) {
            bool has_num = false;
            double val = 0.0;
            if (params && tag != PeFastTag::ChildOnClicked) {
                const auto plist = LookupCachedFuncParams(ufunc);
                for (const auto& p : *plist) {
                    if (p.is_return_param) continue;
                    has_num = true;
                    val = (p.is_bool || p.element_size == 1)
                              ? (Ue54ReflectionReader::ReadBoolParam(params, p) ? 1.0 : 0.0)
                              : Ue54ReflectionReader::ReadFloatOrDoubleParam(params, p);
                    break;
                }
            }
            ExprEvalContext env;
            env.game_in_cutscene = cached_in_cutscene_;
            std::vector<RuntimeCommand> cmds;
            const auto counts = ctx.ue_runtime.CollectEntityCounts();
            if (ctx.ui_orchestrator.OnBoundControlTriggered(
                    entry.parent_widget, entry.child_name, has_num, val,
                    ctx.store, counts, env, cmds)) {
                if (!cmds.empty()) ctx.ue_runtime.ApplyCommands(cmds, ctx.store, env);
                if (on_umg_mutated_cb_) on_umg_mutated_cb_();
            }
        }
    }

    return false;
}

void SpfUe54LiveBridge::OnPostProcessEvent(void* uobj, void* ufunc, void* params, LiveBridgeContext& ctx) {
    if (!uobj || !ufunc) return;
    if (g_tls_internal_pe_depth > 0) return;

    const PeFastTag tag = ClassifyFunctionFast(uobj, ufunc);
    if ((tag != PeFastTag::CreateDynamicMaterialInstance &&
         tag != PeFastTag::ShowAllMaterialSections &&
         tag != PeFastTag::SetMaterial &&
         tag != PeFastTag::SetMaterialByName &&
         tag != PeFastTag::SetOverridePostProcessAnimBP &&
         tag != PeFastTag::SetAnimInstanceClass &&
         tag != PeFastTag::SetDisablePostProcessBlueprint) ||
        (tag == PeFastTag::ShowAllMaterialSections &&
         native_show_all_detour_active_.load(std::memory_order_acquire))) {
        ++fast_path_skips_;
        return;
    }

    // Lock-free O(1) pre-filters BEFORE acquiring runtime_mutex:
    if ((tag == PeFastTag::CreateDynamicMaterialInstance ||
         tag == PeFastTag::SetMaterial ||
         tag == PeFastTag::SetMaterialByName) &&
        !HasSavedSlotMaterialForCompFast(uobj) &&
        !HasMorphCompatForCompFast(uobj)) {
        ++fast_path_skips_;
        return;
    }
    if ((tag == PeFastTag::SetOverridePostProcessAnimBP ||
         tag == PeFastTag::SetAnimInstanceClass ||
         tag == PeFastTag::SetDisablePostProcessBlueprint) &&
        !IsTrackedComponentFast(uobj)) {
        ++fast_path_skips_;
        return;
    }

    ++pe_handled_hits_;
    std::unique_lock<std::recursive_mutex> rt_lock;
    if (ctx.runtime_mutex) rt_lock = std::unique_lock<std::recursive_mutex>(*ctx.runtime_mutex);

    // Event-driven PPABP lifecycle handler: re-apply KawaiiPhysics immediately after AnimInstance recreation!
    if (tag == PeFastTag::SetOverridePostProcessAnimBP ||
        tag == PeFastTag::SetAnimInstanceClass ||
        tag == PeFastTag::SetDisablePostProcessBlueprint) {
        const UeComponentHandle comp = reinterpret_cast<UeComponentHandle>(uobj);
        InvalidateComponentAnimCache(comp);
        if (!ctx.store.IsGlobalPaused()) {
            ExprEvalContext env;
            env.game_in_cutscene = cached_in_cutscene_;
            ctx.ue_runtime.OnPostProcessAnimChanged(comp, ctx.store, env);
        }
        return;
    }

    auto reapply_saved_slot_params = [&](UeComponentHandle comp, int slot_idx, void* new_mid_if_any) {
        if (slot_idx < 0 || ctx.store.IsGlobalPaused()) return;
        const uint64_t key = (static_cast<uint64_t>(comp) << 16) ^ static_cast<uint64_t>(slot_idx & 0xFFFF);
        bool swapped = false;
        void* tmid = nullptr;
        std::vector<std::pair<std::string, float>> scalars;
        std::vector<std::pair<std::string, std::array<float, 4>>> vectors;
        std::vector<std::pair<std::string, std::string>> textures;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            auto sit = saved_slot_materials_.find(key);
            if (sit == saved_slot_materials_.end() || refl_.ResolveWeak(sit->second.comp_weak) != uobj) return;
            swapped = sit->second.translucent_swapped;
            if (swapped) tmid = refl_.ResolveWeak(sit->second.translucent_mid_weak);
            scalars = sit->second.active_scalars;
            vectors = sit->second.active_vectors;
            textures = sit->second.active_textures;
            if (!swapped) {
                mid_cache_.erase(key);
            }
        }
        if (swapped && tmid && tmid != new_mid_if_any && refl_.IsObjectAlive(tmid)) {
            InvokeReflectedFunction(uobj, "SetMaterial", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"ElementIndex"})) {
                        Ue54ReflectionReader::WriteIntParam(buf, p, slot_idx);
                    } else if (ParamNameMatches(p.name, {"Material"})) {
                        Ue54ReflectionReader::WritePtrParam(buf, p, tmid);
                    }
                }
            });
            return;
        }
        if (!swapped && (!scalars.empty() || !vectors.empty() || !textures.empty())) {
            void* target_mid = (new_mid_if_any && refl_.IsObjectAlive(new_mid_if_any)) ? new_mid_if_any : GetOrCreateMid(comp, slot_idx);
            if (!target_mid) return;
            for (const auto& [pname, tex_path] : textures) {
                void* tex = ResolveObjectByPath(tex_path, false);
                const UeFName pn = refl_.MakeFName(pname);
                if (!tex || pn.IsNone()) continue;
                InvokeReflectedFunction(target_mid, "SetTextureParameterValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (ParamNameMatches(p.name, {"ParameterName"})) {
                            std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
                        } else if (ParamNameMatches(p.name, {"Value"})) {
                            Ue54ReflectionReader::WritePtrParam(buf, p, tex);
                        }
                    }
                });
            }
            for (const auto& [pname, val] : scalars) {
                const UeFName pn = refl_.MakeFName(pname);
                if (pn.IsNone()) continue;
                InvokeReflectedFunction(target_mid, "SetScalarParameterValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (ParamNameMatches(p.name, {"ParameterName"})) {
                            std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
                        } else if (ParamNameMatches(p.name, {"Value"})) {
                            Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(val));
                        }
                    }
                });
            }
            for (const auto& [pname, rgba] : vectors) {
                const UeFName pn = refl_.MakeFName(pname);
                if (pn.IsNone()) continue;
                InvokeReflectedFunction(target_mid, "SetVectorParameterValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (ParamNameMatches(p.name, {"ParameterName"})) {
                            std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
                        } else if (ParamNameMatches(p.name, {"Value"})) {
                            std::memcpy(static_cast<uint8_t*>(buf) + p.offset, rgba.data(), sizeof(rgba));
                        }
                    }
                });
            }
        }
    };

    if ((tag == PeFastTag::SetMaterial || tag == PeFastTag::SetMaterialByName) && params) {
        const auto plist = LookupCachedFuncParams(ufunc);
        int slot_idx = -1;
        for (const auto& p : *plist) {
            if (p.is_return_param) continue;
            if (tag == PeFastTag::SetMaterial && ParamNameMatches(p.name, {"ElementIndex", "MaterialIndex"})) {
                slot_idx = static_cast<int>(Ue54ReflectionReader::ReadIntParam(params, p));
            } else if (tag == PeFastTag::SetMaterialByName && ParamNameMatches(p.name, {"MaterialSlotName", "SlotName"})) {
                slot_idx = ResolveMaterialSlotIndexByName(uobj, ReadAt<UeFName>(params, p.offset));
            }
        }
        const UeComponentHandle comp = reinterpret_cast<UeComponentHandle>(uobj);
        reapply_saved_slot_params(comp, slot_idx, nullptr);
        bool has_morph_compat = false;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            has_morph_compat = HasLiveMorphCompatLocked(comp, uobj);
        }
        if (has_morph_compat) {
            void* slot_mat = (slot_idx >= 0) ? GetMaterialSlotObject(uobj, slot_idx) : nullptr;
            if (slot_mat) {
                EnsureMorphTargetCompatibleOnSingleMat(comp, slot_mat);
            } else {
                EnsureMorphTargetCompatibleOnComponent(comp, true);
            }
        }
        return;
    }

    if (tag == PeFastTag::CreateDynamicMaterialInstance && params) {
        const auto plist = LookupCachedFuncParams(ufunc);
        int slot_idx = -1;
        void* mid_ptr = nullptr;
        void* src_mat_ptr = nullptr;
        for (const auto& p : *plist) {
            if (p.is_return_param) {
                mid_ptr = Ue54ReflectionReader::ReadPtrParam(params, p);
            } else if (ParamNameMatches(p.name, {"ElementIndex", "MaterialIndex"})) {
                slot_idx = static_cast<int>(Ue54ReflectionReader::ReadIntParam(params, p));
            } else if (ParamNameMatches(p.name, {"SourceMaterial", "Parent"})) {
                src_mat_ptr = Ue54ReflectionReader::ReadPtrParam(params, p);
            }
        }
        const UeComponentHandle comp = reinterpret_cast<UeComponentHandle>(uobj);
        if (mid_ptr && slot_idx >= 0) {
            std::string src_path;
            if (src_mat_ptr && refl_.IsObjectAlive(src_mat_ptr)) {
                const std::string src_cls = refl_.GetClassName(src_mat_ptr);
                if (src_cls.find("MaterialInstanceDynamic") == std::string::npos) {
                    src_path = NormalizeUePath(refl_.GetFullObjectPath(src_mat_ptr));
                    if (!src_path.empty()) CacheObservedAssetPtr(src_path, src_mat_ptr);
                } else {
                    src_path = ResolveMidParentMaterialPath(src_mat_ptr);
                }
            }
            RecordMidOwner(mid_ptr, uobj, slot_idx, src_path);
            reapply_saved_slot_params(comp, slot_idx, mid_ptr);
        }
        bool has_morph_compat = false;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            has_morph_compat = HasLiveMorphCompatLocked(comp, uobj);
        }
        if (has_morph_compat) {
            if (mid_ptr) {
                EnsureMorphTargetCompatibleOnSingleMat(comp, mid_ptr);
            } else {
                EnsureMorphTargetCompatibleOnComponent(comp, true);
            }
        }
        return;
    }

    const UeComponentHandle comp = reinterpret_cast<UeComponentHandle>(uobj);
    bool managed = ctx.ue_runtime.IsComponentManaged(comp);
    if (!managed) {
        managed = TryLazyBindUnboundMesh(uobj, ctx);
    }
    if (managed && ctx.config.enable_zero_flicker_guard) {
        ExprEvalContext env;
        env.game_in_cutscene = cached_in_cutscene_;
        ctx.ue_runtime.OnGameShowAllMaterialSections(comp, ctx.store, env);
    }
}

// ----------------------------------------------------------------------------
// IUeEngineBackend
// ----------------------------------------------------------------------------

void SpfUe54LiveBridge::RebuildTrackedCompsBloomLocked() {
    uint64_t tmp[64]{};
    for (const auto& [ch, _] : component_weaks_) {
        const uintptr_t p = static_cast<uintptr_t>(ch);
        const size_t h0 = static_cast<size_t>(((p >> 4) ^ (p >> 17)) & 4095u);
        const size_t h1 = static_cast<size_t>((((p >> 7) * 2654435761ULL) >> 20) & 4095u);
        tmp[h0 >> 6] |= (1ULL << (h0 & 63u));
        tmp[h1 >> 6] |= (1ULL << (h1 & 63u));
    }
    for (size_t i = 0; i < 64u; ++i) {
        tracked_comps_bloom_[i].store(tmp[i], std::memory_order_release);
    }
}

void SpfUe54LiveBridge::AddSavedSlotCompBloomLocked(const void* comp_ptr) {
    const uintptr_t p = reinterpret_cast<uintptr_t>(comp_ptr);
    if (p != 0) {
        const size_t h0 = static_cast<size_t>(((p >> 4) ^ (p >> 17)) & 4095u);
        const size_t h1 = static_cast<size_t>((((p >> 7) * 2654435761ULL) >> 20) & 4095u);
        saved_slot_comps_bloom_[h0 >> 6].fetch_or(1ULL << (h0 & 63u), std::memory_order_release);
        saved_slot_comps_bloom_[h1 >> 6].fetch_or(1ULL << (h1 & 63u), std::memory_order_release);
    }
    saved_slot_mat_count_.store(static_cast<uint32_t>(saved_slot_materials_.size()), std::memory_order_release);
}

void SpfUe54LiveBridge::RebuildSavedSlotCompsBloomLocked() {
    uint64_t tmp[64]{};
    for (const auto& [_, rec] : saved_slot_materials_) {
        const uintptr_t p = reinterpret_cast<uintptr_t>(rec.comp_weak.expected_ptr);
        if (p == 0) continue;
        const size_t h0 = static_cast<size_t>(((p >> 4) ^ (p >> 17)) & 4095u);
        const size_t h1 = static_cast<size_t>((((p >> 7) * 2654435761ULL) >> 20) & 4095u);
        tmp[h0 >> 6] |= (1ULL << (h0 & 63u));
        tmp[h1 >> 6] |= (1ULL << (h1 & 63u));
    }
    for (size_t i = 0; i < 64u; ++i) {
        saved_slot_comps_bloom_[i].store(tmp[i], std::memory_order_release);
    }
    saved_slot_mat_count_.store(static_cast<uint32_t>(saved_slot_materials_.size()), std::memory_order_release);
}

void SpfUe54LiveBridge::AddMorphCompatBloomLocked(UeComponentHandle comp) {
    const uintptr_t p = static_cast<uintptr_t>(comp);
    if (p != 0) {
        const size_t h0 = static_cast<size_t>(((p >> 4) ^ (p >> 17)) & 4095u);
        const size_t h1 = static_cast<size_t>((((p >> 7) * 2654435761ULL) >> 20) & 4095u);
        morph_compat_comps_bloom_[h0 >> 6].fetch_or(1ULL << (h0 & 63u), std::memory_order_release);
        morph_compat_comps_bloom_[h1 >> 6].fetch_or(1ULL << (h1 & 63u), std::memory_order_release);
    }
    morph_compat_comp_count_.store(static_cast<uint32_t>(morph_compat_ready_comps_.size()), std::memory_order_release);
}

void SpfUe54LiveBridge::RebuildMorphCompatBloomLocked() {
    uint64_t tmp[64]{};
    for (const auto& [comp, _] : morph_compat_ready_comps_) {
        const uintptr_t p = static_cast<uintptr_t>(comp);
        if (p == 0) continue;
        const size_t h0 = static_cast<size_t>(((p >> 4) ^ (p >> 17)) & 4095u);
        const size_t h1 = static_cast<size_t>((((p >> 7) * 2654435761ULL) >> 20) & 4095u);
        tmp[h0 >> 6] |= (1ULL << (h0 & 63u));
        tmp[h1 >> 6] |= (1ULL << (h1 & 63u));
    }
    for (size_t i = 0; i < 64u; ++i) {
        morph_compat_comps_bloom_[i].store(tmp[i], std::memory_order_release);
    }
    morph_compat_comp_count_.store(static_cast<uint32_t>(morph_compat_ready_comps_.size()), std::memory_order_release);
}

void SpfUe54LiveBridge::AddSavedNeedInitBloomLocked(UeComponentHandle comp) {
    const uintptr_t p = static_cast<uintptr_t>(comp);
    if (p != 0) {
        const size_t h0 = static_cast<size_t>(((p >> 4) ^ (p >> 17)) & 4095u);
        const size_t h1 = static_cast<size_t>((((p >> 7) * 2654435761ULL) >> 20) & 4095u);
        saved_need_init_bloom_[h0 >> 6].fetch_or(1ULL << (h0 & 63u), std::memory_order_release);
        saved_need_init_bloom_[h1 >> 6].fetch_or(1ULL << (h1 & 63u), std::memory_order_release);
    }
    saved_need_init_count_.store(static_cast<uint32_t>(saved_need_init_pp_.size()), std::memory_order_release);
}

void SpfUe54LiveBridge::RebuildSavedNeedInitBloomLocked() {
    uint64_t tmp[64]{};
    for (const auto& [comp, _] : saved_need_init_pp_) {
        const uintptr_t p = static_cast<uintptr_t>(comp);
        if (p == 0) continue;
        const size_t h0 = static_cast<size_t>(((p >> 4) ^ (p >> 17)) & 4095u);
        const size_t h1 = static_cast<size_t>((((p >> 7) * 2654435761ULL) >> 20) & 4095u);
        tmp[h0 >> 6] |= (1ULL << (h0 & 63u));
        tmp[h1 >> 6] |= (1ULL << (h1 & 63u));
    }
    for (size_t i = 0; i < 64u; ++i) {
        saved_need_init_bloom_[i].store(tmp[i], std::memory_order_release);
    }
    saved_need_init_count_.store(static_cast<uint32_t>(saved_need_init_pp_.size()), std::memory_order_release);
}

void SpfUe54LiveBridge::RegisterTrackedComponent(UeComponentHandle comp) {
    if (comp == 0) return;
    void* obj = reinterpret_cast<void*>(comp);
    if (!refl_.IsObjectAlive(obj)) return;
    const UeWeakObjectHandle weak = refl_.MakeWeak(obj);
    std::lock_guard<std::mutex> lk(cache_mu_);
    component_weaks_[comp] = weak;
    const uintptr_t p = static_cast<uintptr_t>(comp);
    const size_t h0 = static_cast<size_t>(((p >> 4) ^ (p >> 17)) & 4095u);
    const size_t h1 = static_cast<size_t>((((p >> 7) * 2654435761ULL) >> 20) & 4095u);
    tracked_comps_bloom_[h0 >> 6].fetch_or(1ULL << (h0 & 63u), std::memory_order_release);
    tracked_comps_bloom_[h1 >> 6].fetch_or(1ULL << (h1 & 63u), std::memory_order_release);
}

void SpfUe54LiveBridge::UnregisterTrackedComponent(UeComponentHandle comp) {
    if (comp == 0) return;
    // Evict ALL per-component caches & unpin RF_RootSet original materials immediately on unregister/prune!
    EvictComponentCaches(comp);
}

bool SpfUe54LiveBridge::IsComponentAlive(UeComponentHandle comp) const {
    if (comp == 0) return false;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = component_weaks_.find(comp); it != component_weaks_.end()) {
            return refl_.ResolveWeak(it->second) != nullptr;
        }
    }
    return refl_.IsObjectAlive(reinterpret_cast<const void*>(comp));
}

void SpfUe54LiveBridge::SetMaterialSectionVisible(UeComponentHandle comp, int lod, int section_index, bool visible) {
    if (comp == 0 || !IsComponentAlive(comp)) return;
    void* obj = reinterpret_cast<void*>(comp);
    // UE 5.4 USkinnedMeshComponent::ShowMaterialSection(MaterialID, SectionIndex=INDEX_NONE(-1), bShow, LODIndex)
    // Apply across ALL LODs (0..num_lods-1) when lod == 0 so LOD transitions on map switch / distance / modes
    // NEVER pop hidden clothing back to visible!
    const int32_t lod_begin = (lod > 0) ? lod : 0;
    const int32_t num_lods = (lod > 0) ? (lod + 1) : GetComponentNumLods(obj);
    bool any_ok = false;
    const auto direct_fn = direct_show_section_fn_.load(std::memory_order_acquire);
    if (direct_fn) {
        ScopedInternalPeDepth pe_guard;
        for (int32_t l = lod_begin; l < num_lods; ++l) {
            direct_fn(
                obj,
                static_cast<uintptr_t>(static_cast<uint32_t>(section_index)),
                static_cast<uintptr_t>(static_cast<uint32_t>(-1)),
                static_cast<uintptr_t>(visible ? 1u : 0u),
                static_cast<uintptr_t>(static_cast<uint32_t>(l)));
            any_ok = true;
        }
    } else {
        for (int32_t l = lod_begin; l < num_lods; ++l) {
            const bool ok = InvokeReflectedFunction(obj, "ShowMaterialSection", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"MaterialID"})) {
                        Ue54ReflectionReader::WriteIntParam(buf, p, section_index);
                    } else if (ParamNameMatches(p.name, {"SectionIndex"})) {
                        Ue54ReflectionReader::WriteIntParam(buf, p, -1); // INDEX_NONE: hides/shows all sections for this MaterialID!
                    } else if (ParamNameMatches(p.name, {"bShow", "Show"})) {
                        Ue54ReflectionReader::WriteBoolParam(buf, p, visible);
                    } else if (ParamNameMatches(p.name, {"LODIndex"})) {
                        Ue54ReflectionReader::WriteIntParam(buf, p, l);
                    }
                }
            });
            any_ok = any_ok || ok;
        }
    }
    static std::atomic<bool> logged_once{false};
    if (!logged_once.exchange(true, std::memory_order_acq_rel)) {
        SpfLogger::Instance().Log(
            LogLevel::Info, "UE54",
            "First ShowMaterialSection call: ok=%d comp=0x%llX mat=%d show=%d lod_range=%d..%d",
            any_ok ? 1 : 0, static_cast<unsigned long long>(comp), section_index, visible ? 1 : 0,
            lod_begin, num_lods - 1);
    }
}

bool SpfUe54LiveBridge::QueryMaterialSectionVisible(UeComponentHandle comp, int lod, int section_index, bool& out_visible) {
    void* obj = reinterpret_cast<void*>(comp);
    if (!obj || !refl_.Symbols().process_event || !IsComponentAlive(comp)) return false;

    bool shown = true;
    bool has_ret = false;
    const bool ok = InvokeReflectedFunction(
        obj, "IsMaterialSectionShown",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) continue;
                if (ParamNameMatches(p.name, {"MaterialID"})) {
                    Ue54ReflectionReader::WriteIntParam(buf, p, section_index);
                } else if (ParamNameMatches(p.name, {"LODIndex"})) {
                    Ue54ReflectionReader::WriteIntParam(buf, p, lod);
                }
            }
        },
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    shown = Ue54ReflectionReader::ReadBoolParam(buf, p);
                    has_ret = true;
                    break;
                }
            }
        });
    static std::atomic<bool> logged_probe{false};
    if (!logged_probe.exchange(true, std::memory_order_acq_rel)) {
        SpfLogger::Instance().Log(
            LogLevel::Info, "UE54",
            "First IsMaterialSectionShown probe: ok=%d has_ret=%d comp=0x%llX mat=%d lod=%d shown=%d",
            ok ? 1 : 0, has_ret ? 1 : 0, static_cast<unsigned long long>(comp), section_index, lod, shown ? 1 : 0);
    }
    if (!ok || !has_ret) return false;
    out_visible = shown;
    return true;
}

ComponentVisibilityStatus SpfUe54LiveBridge::QueryComponentVisibility(UeComponentHandle comp, EntitySource source) {
    ComponentVisibilityStatus st;
    void* obj = reinterpret_cast<void*>(comp);
    if (!obj || !refl_.Symbols().process_event) return st;
    if (!IsComponentAlive(comp)) {
        st.supported = true;
        return st;
    }

    // Probe direct FProperty bitfield offsets ONCE so visibility checks avoid redundant ProcessEvents per call!
    if (!comp_vis_props_probed_) {
        comp_vis_props_probed_ = true;
        uint32_t off = 0;
        if (const void* vf = refl_.FindPropertyField(obj, "bVisible", off, nullptr, false)) {
            const BoolBitSpec bs = ExtractBoolBitSpec(refl_, vf);
            if (bs.byte_mask != 0) {
                off_scene_comp_visible_ = off;
                scene_comp_visible_boff_ = bs.byte_off;
                scene_comp_visible_bmask_ = bs.byte_mask;
                scene_comp_visible_fmask_ = bs.field_mask;
            }
        }
        uint32_t hig_off = 0;
        if (const void* hf = refl_.FindPropertyField(obj, "bHiddenInGame", hig_off, nullptr, false)) {
            const BoolBitSpec bs = ExtractBoolBitSpec(refl_, hf);
            if (bs.byte_mask != 0) {
                off_scene_comp_hidden_in_game_ = hig_off;
                scene_comp_hig_boff_ = bs.byte_off;
                scene_comp_hig_bmask_ = bs.byte_mask;
                scene_comp_hig_fmask_ = bs.field_mask;
            }
        }
    }

    bool any_checked = false;
    bool comp_visible = true;
    bool has_vis = false;
    if (off_scene_comp_visible_ != UINT32_MAX) {
        comp_visible = ReadBoolBitSpec(
            obj, off_scene_comp_visible_,
            {scene_comp_visible_boff_, scene_comp_visible_bmask_, scene_comp_visible_fmask_});
        has_vis = true;
    } else if (InvokeReflectedFunction(
                   obj, "IsVisible", nullptr,
                   [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                       for (const auto& p : ps) {
                           if (p.is_return_param) {
                               comp_visible = Ue54ReflectionReader::ReadBoolParam(buf, p);
                               has_vis = true;
                               break;
                           }
                       }
                   })) {
    }
    if (off_scene_comp_hidden_in_game_ != UINT32_MAX) {
        const bool comp_hig = ReadBoolBitSpec(
            obj, off_scene_comp_hidden_in_game_,
            {scene_comp_hig_boff_, scene_comp_hig_bmask_, scene_comp_hig_fmask_});
        any_checked = true;
        if (comp_hig) comp_visible = false;
        has_vis = true;
    }
    if (has_vis) {
        any_checked = true;
        if (!comp_visible) {
            st.supported = true;
            return st;
        }
    }

    bool owner_hidden = false;
    // Fast O(1) OuterPrivate read first (99.9% of UE SceneComponents have AActor as OuterPrivate — 0 ProcessEvents!)
    void* owner = const_cast<void*>(refl_.GetObjectOuter(obj));
    if (!owner || !refl_.IsObjectAlive(owner)) {
        owner = nullptr;
        InvokeReflectedFunction(
            obj, "GetOwner", nullptr,
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) {
                        owner = Ue54ReflectionReader::ReadPtrParam(buf, p);
                        break;
                    }
                }
            });
    }
    if (owner && refl_.IsObjectAlive(owner)) {
        if (!actor_hidden_prop_probed_) {
            uint32_t off = 0;
            if (const void* hf = refl_.FindPropertyField(owner, "bHidden", off, nullptr, false)) {
                const BoolBitSpec bs = ExtractBoolBitSpec(refl_, hf);
                if (bs.byte_mask != 0) {
                    actor_hidden_prop_probed_ = true;
                    off_actor_hidden_ = off;
                    actor_hidden_boff_ = bs.byte_off;
                    actor_hidden_bmask_ = bs.byte_mask;
                    actor_hidden_fmask_ = bs.field_mask;
                    // Record the base UClass (AActor) that declares bHidden so non-AActor outers are never read at off_actor_hidden_.
                    const void* cur_cls = refl_.GetObjectClass(owner);
                    const void* owner_cls = cur_cls;
                    const uint32_t super_off = refl_.Profile().ustruct_super;
                    for (int depth = 0; depth < 16 && IsFastUserPtr(cur_cls); ++depth) {
                        uint32_t tmp_off = 0;
                        if (!refl_.FindPropertyOffset(cur_cls, "bHidden", tmp_off, nullptr, true)) break;
                        owner_cls = cur_cls;
                        if (super_off == 0) break;
                        cur_cls = ReadAt<const void*>(cur_cls, super_off);
                    }
                    if (IsFastUserPtr(owner_cls)) {
                        actor_hidden_owner_cls_weak_ = refl_.MakeWeak(owner_cls);
                    }
                }
            }
        }
        bool owner_is_actor_cls = (off_actor_hidden_ != UINT32_MAX);
        if (owner_is_actor_cls && actor_hidden_owner_cls_weak_.IsSet()) {
            const void* base_cls = refl_.ResolveWeak(actor_hidden_owner_cls_weak_);
            if (base_cls) {
                owner_is_actor_cls = false;
                const void* cur_cls = refl_.GetObjectClass(owner);
                const uint32_t super_off = refl_.Profile().ustruct_super;
                for (int depth = 0; depth < 16 && IsFastUserPtr(cur_cls); ++depth) {
                    if (cur_cls == base_cls) {
                        owner_is_actor_cls = true;
                        break;
                    }
                    if (super_off == 0) break;
                    cur_cls = ReadAt<const void*>(cur_cls, super_off);
                }
            }
        }
        bool has_hidden = false;
        if (owner_is_actor_cls) {
            owner_hidden = ReadBoolBitSpec(
                owner, off_actor_hidden_,
                {actor_hidden_boff_, actor_hidden_bmask_, actor_hidden_fmask_});
            has_hidden = true;
        } else if (InvokeReflectedFunction(
                       owner, "IsHidden", nullptr,
                       [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                           for (const auto& p : ps) {
                               if (p.is_return_param) {
                                   owner_hidden = Ue54ReflectionReader::ReadBoolParam(buf, p);
                                   has_hidden = true;
                                   break;
                               }
                           }
                       })) {
        }
        if (has_hidden) {
            any_checked = true;
            if (owner_hidden) {
                st.supported = true;
                return st;
            }
        }
    }

    st.visible_unhidden = (comp_visible && !owner_hidden);

    bool recent = false;
    bool has_recent = false;
    const bool recent_ok = InvokeReflectedFunction(
        obj, "WasRecentlyRendered",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (!p.is_return_param && ParamNameMatches(p.name, {"Tolerance"})) {
                    Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, 0.50);
                }
            }
        },
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    recent = Ue54ReflectionReader::ReadBoolParam(buf, p);
                    has_recent = true;
                    break;
                }
            }
        });

    static std::atomic<bool> logged_vis_probe{false};
    if (!logged_vis_probe.exchange(true, std::memory_order_acq_rel)) {
        SpfLogger::Instance().Log(
            LogLevel::Info, "UE54",
            "First OnScreen probe: recent_ok=%d recent=%d vis=%d owner_hidden=%d comp=0x%llX src=%d",
            (recent_ok && has_recent) ? 1 : 0, recent ? 1 : 0, comp_visible ? 1 : 0, owner_hidden ? 1 : 0,
            static_cast<unsigned long long>(comp), static_cast<int>(source));
    }

    if (recent_ok && has_recent) {
        st.supported = true;
        st.recently_rendered = recent;
        return st;
    }

    if (any_checked) {
        st.supported = true;
        st.recently_rendered = st.visible_unhidden;
        return st;
    }
    return st;
}

bool SpfUe54LiveBridge::IsComponentOnScreen(UeComponentHandle comp, EntitySource source, bool& out_on_screen) {
    const ComponentVisibilityStatus st = QueryComponentVisibility(comp, source);
    if (!st.supported) return false;
    out_on_screen = st.visible_unhidden && st.recently_rendered;
    return true;
}

bool SpfUe54LiveBridge::IsComponentHiddenFast(UeComponentHandle comp) const {
    if (comp == 0) return true;
    const void* obj = reinterpret_cast<const void*>(comp);
    if (!IsFastUserPtr(obj) || !IsComponentAlive(comp)) return true;

    bool hidden = false;
    InvokeWithSeh([&]() {
        if (!comp_vis_props_probed_) {
            comp_vis_props_probed_ = true;
            uint32_t off = 0;
            if (const void* vf = refl_.FindPropertyField(obj, "bVisible", off, nullptr, false)) {
                const BoolBitSpec bs = ExtractBoolBitSpec(refl_, vf);
                if (bs.byte_mask != 0) {
                    off_scene_comp_visible_ = off;
                    scene_comp_visible_boff_ = bs.byte_off;
                    scene_comp_visible_bmask_ = bs.byte_mask;
                    scene_comp_visible_fmask_ = bs.field_mask;
                }
            }
            uint32_t hig_off = 0;
            if (const void* hf = refl_.FindPropertyField(obj, "bHiddenInGame", hig_off, nullptr, false)) {
                const BoolBitSpec bs = ExtractBoolBitSpec(refl_, hf);
                if (bs.byte_mask != 0) {
                    off_scene_comp_hidden_in_game_ = hig_off;
                    scene_comp_hig_boff_ = bs.byte_off;
                    scene_comp_hig_bmask_ = bs.byte_mask;
                    scene_comp_hig_fmask_ = bs.field_mask;
                }
            }
        }
        if (off_scene_comp_visible_ != UINT32_MAX &&
            !ReadBoolBitSpec(obj, off_scene_comp_visible_,
                             {scene_comp_visible_boff_, scene_comp_visible_bmask_, scene_comp_visible_fmask_})) {
            hidden = true;
            return;
        }
        if (off_scene_comp_hidden_in_game_ != UINT32_MAX &&
            ReadBoolBitSpec(obj, off_scene_comp_hidden_in_game_,
                            {scene_comp_hig_boff_, scene_comp_hig_bmask_, scene_comp_hig_fmask_})) {
            hidden = true;
            return;
        }
        const void* owner = refl_.GetObjectOuter(obj);
        if (!IsFastUserPtr(owner) || !refl_.IsObjectAlive(owner)) return;
        if (!actor_hidden_prop_probed_) {
            uint32_t off = 0;
            if (const void* hf = refl_.FindPropertyField(owner, "bHidden", off, nullptr, false)) {
                const BoolBitSpec bs = ExtractBoolBitSpec(refl_, hf);
                if (bs.byte_mask != 0) {
                    actor_hidden_prop_probed_ = true;
                    off_actor_hidden_ = off;
                    actor_hidden_boff_ = bs.byte_off;
                    actor_hidden_bmask_ = bs.byte_mask;
                    actor_hidden_fmask_ = bs.field_mask;
                    const void* cur_cls = refl_.GetObjectClass(owner);
                    const void* owner_cls = cur_cls;
                    const uint32_t super_off = refl_.Profile().ustruct_super;
                    for (int depth = 0; depth < 16 && IsFastUserPtr(cur_cls); ++depth) {
                        uint32_t tmp_off = 0;
                        if (!refl_.FindPropertyOffset(cur_cls, "bHidden", tmp_off, nullptr, true)) break;
                        owner_cls = cur_cls;
                        if (super_off == 0) break;
                        cur_cls = ReadAt<const void*>(cur_cls, super_off);
                    }
                    if (IsFastUserPtr(owner_cls)) {
                        actor_hidden_owner_cls_weak_ = refl_.MakeWeak(owner_cls);
                    }
                }
            }
        }
        if (off_actor_hidden_ == UINT32_MAX) return;
        if (actor_hidden_owner_cls_weak_.IsSet()) {
            const void* base_cls = refl_.ResolveWeak(actor_hidden_owner_cls_weak_);
            if (base_cls) {
                bool is_actor = false;
                const void* cur_cls = refl_.GetObjectClass(owner);
                const uint32_t super_off = refl_.Profile().ustruct_super;
                for (int depth = 0; depth < 16 && IsFastUserPtr(cur_cls); ++depth) {
                    if (cur_cls == base_cls) {
                        is_actor = true;
                        break;
                    }
                    if (super_off == 0) break;
                    cur_cls = ReadAt<const void*>(cur_cls, super_off);
                }
                if (!is_actor) return;
            }
        }
        if (ReadBoolBitSpec(owner, off_actor_hidden_,
                            {actor_hidden_boff_, actor_hidden_bmask_, actor_hidden_fmask_})) {
            hidden = true;
        }
    });
    return hidden;
}

void* SpfUe54LiveBridge::FindKismetSystemLibraryCdo() {
    if (void* cached = refl_.ResolveWeak(cached_ksl_cdo_weak_)) {
        return cached;
    }
    void* cdo = nullptr;
    if (refl_.Symbols().static_find_object) {
        cdo = refl_.Symbols().static_find_object(
            nullptr, nullptr, L"/Script/Engine.Default__KismetSystemLibrary", false);
    }
    if (!cdo) {
        cdo = refl_.FindLoadedObjectByPathOrName("Default__KismetSystemLibrary", false);
    }
    if (cdo && refl_.IsObjectAlive(cdo)) {
        cached_ksl_cdo_weak_ = refl_.MakeWeak(cdo);
        return cdo;
    }
    return nullptr;
}

void* SpfUe54LiveBridge::FindGameplayStaticsCdo() {
    if (void* cached = refl_.ResolveWeak(cached_gps_cdo_weak_)) {
        return cached;
    }
    void* cdo = nullptr;
    if (refl_.Symbols().static_find_object) {
        cdo = refl_.Symbols().static_find_object(
            nullptr, nullptr, L"/Script/Engine.Default__GameplayStatics", false);
    }
    if (!cdo) {
        cdo = refl_.FindLoadedObjectByPathOrName("Default__GameplayStatics", false);
    }
    if (!cdo) {
        if (void* gps_cls = ResolveObjectByPath("/Script/Engine.GameplayStatics", false)) {
            cdo = ResolveClassDefaultObjectFast(gps_cls);
        }
    }
    if (cdo && refl_.IsObjectAlive(cdo)) {
        cached_gps_cdo_weak_ = refl_.MakeWeak(cdo);
        return cdo;
    }
    return nullptr;
}

void* SpfUe54LiveBridge::LoadAssetViaKismet(
    std::string_view ue_path, bool require_class, bool* out_load_invoked) {
    if (out_load_invoked) *out_load_invoked = false;
    if (ue_path.empty() || !refl_.Symbols().process_event) return nullptr;
    void* ksl = FindKismetSystemLibraryCdo();
    if (!ksl) return nullptr;

    // Build canonical UE full object/class path:
    //   Object: /Game/Dir/Asset.Asset
    //   Class : /Game/Dir/BP_Asset.BP_Asset_C
    std::string full_str = TrimCopy(ue_path);
    const size_t slash = full_str.find_last_of('/');
    const std::string_view tail =
        (slash == std::string::npos) ? std::string_view(full_str) : std::string_view(full_str).substr(slash + 1);
    const size_t dot = tail.find('.');
    const bool is_native_script = StartsWithIgnoreCaseLocal(full_str, "/Script/");
    if (require_class && !is_native_script) {
        if (dot == std::string_view::npos) {
            if (!tail.empty()) {
                full_str.push_back('.');
                full_str.append(tail.data(), tail.size());
                full_str += "_C";
            }
        } else if (full_str.size() < 2 || full_str.substr(full_str.size() - 2) != "_C") {
            full_str += "_C";
        }
    } else if (!is_native_script) {
        if (dot == std::string_view::npos && !tail.empty()) {
            full_str.push_back('.');
            full_str.append(tail.data(), tail.size());
        }
    }

    OwnedUeFString path_fstr(full_str);
    std::vector<uint8_t> soft_path_bytes;
    const char* make_fn = require_class ? "MakeSoftClassPath" : "MakeSoftObjectPath";
    if (!InvokeReflectedFunction(
            ksl, make_fn,
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (!p.is_return_param && ParamNameMatches(p.name, {"PathString", "InPathString"})) {
                        UeFString v = path_fstr.View();
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &v, sizeof(UeFString));
                    }
                }
            },
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param && p.element_size > 0) {
                        soft_path_bytes.resize(static_cast<size_t>(p.element_size));
                        std::memcpy(soft_path_bytes.data(),
                                    static_cast<const uint8_t*>(buf) + p.offset,
                                    static_cast<size_t>(p.element_size));
                        break;
                    }
                }
            }) || soft_path_bytes.empty()) {
        return nullptr;
    }

    std::vector<uint8_t> soft_ref_bytes;
    const char* conv_fn = require_class ? "Conv_SoftClassPathToSoftClassRef" : "Conv_SoftObjPathToSoftObjRef";
    if (!InvokeReflectedFunction(
            ksl, conv_fn,
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (!p.is_return_param && p.element_size > 0) {
                        const size_t n = std::min<size_t>(soft_path_bytes.size(), static_cast<size_t>(p.element_size));
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, soft_path_bytes.data(), n);
                        break;
                    }
                }
            },
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param && p.element_size > 0) {
                        soft_ref_bytes.resize(static_cast<size_t>(p.element_size));
                        std::memcpy(soft_ref_bytes.data(),
                                    static_cast<const uint8_t*>(buf) + p.offset,
                                    static_cast<size_t>(p.element_size));
                        break;
                    }
                }
            }) || soft_ref_bytes.empty()) {
        return nullptr;
    }

    void* loaded_obj = nullptr;
    const char* load_fn = require_class ? "LoadClassAsset_Blocking" : "LoadAsset_Blocking";
    const bool invoked = InvokeReflectedFunction(
        ksl, load_fn,
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (!p.is_return_param && p.element_size > 0) {
                    const size_t n = std::min<size_t>(soft_ref_bytes.size(), static_cast<size_t>(p.element_size));
                    std::memcpy(static_cast<uint8_t*>(buf) + p.offset, soft_ref_bytes.data(), n);
                    break;
                }
            }
        },
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    loaded_obj = Ue54ReflectionReader::ReadPtrParam(buf, p);
                    break;
                }
            }
        });
    if (out_load_invoked) *out_load_invoked = invoked;
    return (loaded_obj && refl_.IsObjectAlive(loaded_obj)) ? loaded_obj : nullptr;
}

void* SpfUe54LiveBridge::ResolveObjectByPath(std::string_view ue_path, bool require_class) {
    if (ue_path.empty()) return nullptr;
    const std::string key = (require_class ? "c:" : "o:") + ToLowerAscii(NormalizeUePath(ue_path));
    const uint64_t now_ms = NowSteadyMs();
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = asset_ptr_cache_.find(key); it != asset_ptr_cache_.end()) {
            if (void* alive = refl_.ResolveWeak(it->second)) return alive;
            asset_ptr_cache_.erase(it);
        }
        if (auto fit = failed_asset_cache_.find(key); fit != failed_asset_cache_.end()) {
            if (now_ms >= fit->second && (now_ms - fit->second) < kFailedAssetTtlMs) {
                return nullptr;
            }
            failed_asset_cache_.erase(fit);
        }
    }

    const auto cold_t0 = std::chrono::steady_clock::now();
    void* resolved = nullptr;
    bool kismet_load_invoked = false;
    OwnedUeFString path_w(ue_path);
    if (refl_.Symbols().static_find_object) {
        resolved = refl_.Symbols().static_find_object(nullptr, nullptr, path_w.storage.c_str(), false);
    }
    if (!resolved && refl_.Symbols().static_load_object) {
        resolved = refl_.Symbols().static_load_object(
            nullptr, nullptr, path_w.storage.c_str(), nullptr, 0, nullptr, true);
    }
    // Zero-RVA UE 5.4 native Pak asset loader via KismetSystemLibrary::LoadAsset_Blocking / LoadClassAsset_Blocking!
    if (!resolved && ue_path.front() == '/') {
        resolved = LoadAssetViaKismet(ue_path, require_class, &kismet_load_invoked);
    }
    // Never fall back to a 400k+ GUObjectArray linear scan when LoadAsset_Blocking ALREADY ran StaticLoadObject
    // for any UE rooted path (StaticLoadObject already checked UE's O(1) hash table + Pak/IoStore!).
    if (!resolved && !(kismet_load_invoked && !ue_path.empty() && ue_path.front() == '/')) {
        resolved = refl_.FindLoadedObjectByPathOrName(ue_path, require_class);
    }
    const uint64_t cold_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - cold_t0)
            .count());

    std::lock_guard<std::mutex> lk(cache_mu_);
    if (cold_us >= 1000u && cold_us > last_slow_asset_us_) {
        last_slow_asset_us_ = cold_us;
        last_slow_asset_path_ = std::string(ue_path);
    }
    if (resolved && refl_.IsObjectAlive(resolved)) {
        if (asset_ptr_cache_.size() >= 4096u) {
            for (auto it = asset_ptr_cache_.begin(); it != asset_ptr_cache_.end(); ) {
                if (!refl_.ResolveWeak(it->second)) it = asset_ptr_cache_.erase(it);
                else ++it;
            }
            if (asset_ptr_cache_.size() >= 4096u) asset_ptr_cache_.clear();
        }
        asset_ptr_cache_[key] = refl_.MakeWeak(resolved);
        failed_asset_cache_.erase(key);
        return resolved;
    }
    if (failed_asset_cache_.size() >= 4096u) failed_asset_cache_.clear();
    failed_asset_cache_[key] = now_ms;
    return nullptr;
}

void SpfUe54LiveBridge::CacheLiveGameEngine(void* engine) {
    if (!IsFastUserPtr(engine) || !refl_.IsObjectAlive(engine)) return;
    cached_engine_weak_ = refl_.MakeWeak(engine);
}

void SpfUe54LiveBridge::NotifyLivePlayerController(void* pc) {
    if (!IsFastUserPtr(pc) || !refl_.IsObjectAlive(pc)) return;
    // Validate pc derives from APlayerController when class is known (O(depth) pointer walk, ~5ns).
    if (player_controller_class_) {
        const void* cur = refl_.GetObjectClass(pc);
        bool ok = false;
        const uint32_t super_off = refl_.Profile().ustruct_super;
        for (int depth = 0; IsFastUserPtr(cur) && depth < 16; ++depth) {
            if (cur == player_controller_class_) {
                ok = true;
                break;
            }
            if (super_off == 0) break;
            cur = ReadAt<const void*>(cur, super_off);
        }
        if (!ok) return;
    }
    cached_pc_weak_ = refl_.MakeWeak(pc);

    // Opportunistically capture persistent UGameEngine singleton in O(1) via:
    //   APlayerController::Player (ULocalPlayer*) -> ViewportClient (UGameViewportClient*) -> OuterPrivate (UGameEngine*)
    if (!refl_.ResolveWeak(cached_engine_weak_)) {
        if (off_pc_player_ == UINT32_MAX) {
            uint32_t off = 0;
            if (refl_.FindPropertyOffset(pc, "Player", off, nullptr, false)) {
                off_pc_player_ = off;
            }
        }
        if (off_pc_player_ != UINT32_MAX) {
            void* lp = ReadAt<void*>(pc, off_pc_player_);
            if (IsFastUserPtr(lp) && refl_.IsObjectAlive(lp)) {
                if (off_lp_viewport_client_ == UINT32_MAX) {
                    uint32_t off = 0;
                    if (refl_.FindPropertyOffset(lp, "ViewportClient", off, nullptr, false)) {
                        off_lp_viewport_client_ = off;
                    }
                }
                if (off_lp_viewport_client_ != UINT32_MAX) {
                    void* vp = ReadAt<void*>(lp, off_lp_viewport_client_);
                    if (IsFastUserPtr(vp) && refl_.IsObjectAlive(vp)) {
                        void* eng = refl_.GetObjectOuter(vp);
                        if (IsFastUserPtr(eng) && refl_.IsObjectAlive(eng)) {
                            cached_engine_weak_ = refl_.MakeWeak(eng);
                        }
                    }
                }
            }
        }
    }
}

void* SpfUe54LiveBridge::ResolveLiveWorldFast() const {
    if (refl_.Symbols().gworld_ptr && IsFastUserPtr(refl_.Symbols().gworld_ptr)) {
        void* w = *refl_.Symbols().gworld_ptr;
        if (IsFastUserPtr(w) && refl_.IsObjectAlive(w)) return w;
    }
    void* engine = nullptr;
    if (refl_.Symbols().gengine_ptr && IsFastUserPtr(refl_.Symbols().gengine_ptr)) {
        engine = *refl_.Symbols().gengine_ptr;
    }
    if (!IsFastUserPtr(engine) || !refl_.IsObjectAlive(engine)) {
        engine = refl_.ResolveWeak(cached_engine_weak_);
    }
    if (IsFastUserPtr(engine) && refl_.IsObjectAlive(engine)) {
        if (off_engine_game_viewport_ == UINT32_MAX) {
            uint32_t off = 0;
            if (refl_.FindPropertyOffset(engine, "GameViewport", off, nullptr, false)) {
                off_engine_game_viewport_ = off;
            } else {
                off_engine_game_viewport_ = refl_.Profile().engine_game_viewport;
            }
        }
        if (off_engine_game_viewport_ != UINT32_MAX) {
            void* vp = ReadAt<void*>(engine, off_engine_game_viewport_);
            if (IsFastUserPtr(vp) && refl_.IsObjectAlive(vp)) {
                if (off_viewport_world_ == UINT32_MAX) {
                    uint32_t woff = 0;
                    if (refl_.FindPropertyOffset(vp, "World", woff, nullptr, false)) {
                        off_viewport_world_ = woff;
                    }
                }
                if (off_viewport_world_ != UINT32_MAX) {
                    void* w = ReadAt<void*>(vp, off_viewport_world_);
                    if (IsFastUserPtr(w) && refl_.IsObjectAlive(w)) return w;
                }
            }
        }
    }
    // Fallback #3: derive live UWorld directly from cached live APlayerController's OuterPrivate chain
    // (APlayerController -> ULevel -> UWorld) when GWorld & GameEngine->GameViewport->World are unavailable.
    if (void* pc = refl_.ResolveWeak(cached_pc_weak_)) {
        void* cur = refl_.GetObjectOuter(pc);
        for (int hop = 0; hop < 4 && IsFastUserPtr(cur) && refl_.IsObjectAlive(cur); ++hop) {
            const void* cls = refl_.GetObjectClass(cur);
            if (world_class_ != nullptr) {
                if (cls == world_class_) return cur;
            } else if (EqualsIgnoreCase(refl_.GetClassName(cur), "World")) {
                return cur;
            }
            cur = refl_.GetObjectOuter(cur);
        }
    }
    return nullptr;
}

void* SpfUe54LiveBridge::ResolveLiveGameInstanceFast(void* world) const {
    if (IsFastUserPtr(world) && refl_.IsObjectAlive(world)) {
        if (off_world_game_instance_ == UINT32_MAX) {
            uint32_t off = 0;
            if (refl_.FindPropertyOffset(world, "OwningGameInstance", off, nullptr, false)) {
                off_world_game_instance_ = off;
            }
        }
        if (off_world_game_instance_ != UINT32_MAX) {
            void* gi = ReadAt<void*>(world, off_world_game_instance_);
            if (IsFastUserPtr(gi) && refl_.IsObjectAlive(gi)) return gi;
        }
    }
    void* engine = nullptr;
    if (refl_.Symbols().gengine_ptr && IsFastUserPtr(refl_.Symbols().gengine_ptr)) {
        engine = *refl_.Symbols().gengine_ptr;
    }
    if (!IsFastUserPtr(engine) || !refl_.IsObjectAlive(engine)) {
        engine = refl_.ResolveWeak(cached_engine_weak_);
    }
    if (IsFastUserPtr(engine) && refl_.IsObjectAlive(engine)) {
        if (off_engine_game_instance_ == UINT32_MAX) {
            uint32_t off = 0;
            if (refl_.FindPropertyOffset(engine, "GameInstance", off, nullptr, false)) {
                off_engine_game_instance_ = off;
            }
        }
        if (off_engine_game_instance_ != UINT32_MAX) {
            void* gi = ReadAt<void*>(engine, off_engine_game_instance_);
            if (IsFastUserPtr(gi) && refl_.IsObjectAlive(gi)) return gi;
        }
        if (off_engine_game_viewport_ == UINT32_MAX) {
            uint32_t off = 0;
            if (refl_.FindPropertyOffset(engine, "GameViewport", off, nullptr, false)) {
                off_engine_game_viewport_ = off;
            } else {
                off_engine_game_viewport_ = refl_.Profile().engine_game_viewport;
            }
        }
        if (off_engine_game_viewport_ != UINT32_MAX) {
            void* vp = ReadAt<void*>(engine, off_engine_game_viewport_);
            if (IsFastUserPtr(vp) && refl_.IsObjectAlive(vp)) {
                if (off_viewport_game_instance_ == UINT32_MAX) {
                    uint32_t gioff = 0;
                    if (refl_.FindPropertyOffset(vp, "GameInstance", gioff, nullptr, false)) {
                        off_viewport_game_instance_ = gioff;
                    }
                }
                if (off_viewport_game_instance_ != UINT32_MAX) {
                    void* gi = ReadAt<void*>(vp, off_viewport_game_instance_);
                    if (IsFastUserPtr(gi) && refl_.IsObjectAlive(gi)) return gi;
                }
            }
        }
    }
    return nullptr;
}

void* SpfUe54LiveBridge::ResolvePlayerControllerFromWorldFast(void* world) const {
    if (!IsFastUserPtr(world) || !refl_.IsObjectAlive(world)) return nullptr;
    if (off_world_game_instance_ == UINT32_MAX) {
        uint32_t off = 0;
        if (refl_.FindPropertyOffset(world, "OwningGameInstance", off, nullptr, false)) {
            off_world_game_instance_ = off;
        }
    }
    if (off_world_game_instance_ == UINT32_MAX) return nullptr;
    void* gi = ReadAt<void*>(world, off_world_game_instance_);
    if (!IsFastUserPtr(gi) || !refl_.IsObjectAlive(gi)) return nullptr;

    if (off_gi_local_players_ == UINT32_MAX) {
        uint32_t off = 0;
        if (refl_.FindPropertyOffset(gi, "LocalPlayers", off, nullptr, false)) {
            off_gi_local_players_ = off;
        }
    }
    if (off_gi_local_players_ == UINT32_MAX) return nullptr;
    const auto lps = ReadAt<UeTArray<void*>>(gi, off_gi_local_players_);
    if (!IsFastUserPtr(lps.data) || lps.num <= 0 || lps.num > 16 || lps.num > lps.max) return nullptr;

    void* lp0 = lps.data[0];
    if (!IsFastUserPtr(lp0) || !refl_.IsObjectAlive(lp0)) return nullptr;
    if (off_lp_player_controller_ == UINT32_MAX) {
        uint32_t off = 0;
        if (refl_.FindPropertyOffset(lp0, "PlayerController", off, nullptr, false)) {
            off_lp_player_controller_ = off;
        }
    }
    if (off_lp_player_controller_ == UINT32_MAX) return nullptr;
    void* pc = ReadAt<void*>(lp0, off_lp_player_controller_);
    return (IsFastUserPtr(pc) && refl_.IsObjectAlive(pc)) ? pc : nullptr;
}

void* SpfUe54LiveBridge::FindPrimaryPlayerController() {
    if (void* cached = refl_.ResolveWeak(cached_pc_weak_)) {
        return cached;
    }

    // O(1) zero-scan UE chain: GWorld/GEngine->GameViewport->World->OwningGameInstance->LocalPlayers[0]->PlayerController
    if (void* world = ResolveLiveWorldFast()) {
        if (void* pc = ResolvePlayerControllerFromWorldFast(world)) {
            cached_pc_weak_ = refl_.MakeWeak(pc);
            return pc;
        }
        // In live UE games (>4096 UObjects), when UWorld is valid during map/title transitions and
        // LocalPlayers[0]->PlayerController is legitimately null, DO NOT scan 600k UObjects!
        // ContextNotify (ClientRestart/AcknowledgePossession) pushes the live PC in O(1) the instant it spawns.
        if (CurrentGObjectsCount() > 4096) {
            return nullptr;
        }
    }

    if (!refl_.Symbols().gobjects || refl_.Profile().gobjects_chunk_size == 0) return nullptr;

    // Negative backoff (1500ms) so login/loading screens NEVER spam full GUObjectArray scans!
    const uint64_t now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    if (last_pc_scan_tick_ms_ != 0 && (now_ms - last_pc_scan_tick_ms_) < 1500u) {
        return nullptr;
    }
    last_pc_scan_tick_ms_ = now_ms;

    const auto& prof = refl_.Profile();
    const int32_t num_elems = std::min<int32_t>(
        ReadAt<int32_t>(refl_.Symbols().gobjects, prof.gobjects_num_elements), 2'000'000);
    // Avoid 400k string-allocating GUObjectArray scan when player_controller_class_ is uncalibrated in live game!
    if (player_controller_class_ == nullptr && num_elems > 4096) return nullptr;
    const auto* chunks = ReadAt<const uint8_t* const*>(refl_.Symbols().gobjects, prof.gobjects_objects_ptr);
    const int32_t num_chunks = ReadAt<int32_t>(refl_.Symbols().gobjects, prof.gobjects_num_chunks);
    if (num_elems <= 0 || !IsFastUserPtr(chunks)) return nullptr;
    pc_full_scans_.fetch_add(1, std::memory_order_relaxed);

    constexpr uint32_t kSkipFlags = 0x00000010u | 0x00000020u | kUObjDeadFlagsMask; // CDO | Archetype | Dead
    void* active_pc = nullptr;
    void* fallback_pc = nullptr;
    InvokeWithSeh([&]() {
        for (int32_t i = 0; i < num_elems; ++i) {
            const uint32_t cidx = static_cast<uint32_t>(i) / prof.gobjects_chunk_size;
            if (num_chunks > 0 && cidx >= static_cast<uint32_t>(num_chunks)) break;
            const uint8_t* chunk = chunks[cidx];
            if (!IsFastUserPtr(chunk)) continue;
            const uint8_t* item = chunk + static_cast<size_t>(static_cast<uint32_t>(i) % prof.gobjects_chunk_size) * prof.fuobject_item_size;
            void* obj = ReadAt<void*>(item, prof.fuobject_item_object);
            const uint32_t flags = ReadAt<uint32_t>(item, prof.fuobject_item_flags);
            if (!IsFastUserPtr(obj) || (flags & prof.garbage_flags_mask) != 0) continue;
            int32_t uflags = 0;
            if (!SafeReadInt32Raw(static_cast<const uint8_t*>(obj) + prof.uobj_flags, uflags)) continue;
            if ((static_cast<uint32_t>(uflags) & kSkipFlags) != 0) continue;

            bool is_pc = false;
            const void* obj_cls = refl_.GetObjectClass(obj);
            if (!IsFastUserPtr(obj_cls)) continue;
            if (player_controller_class_ != nullptr) {
                // Zero-allocation O(depth) UClass* SuperStruct pointer walk (survives custom PC subclass names!)
                const void* cur = obj_cls;
                for (int depth = 0; IsFastUserPtr(cur) && depth < 16; ++depth) {
                    if (cur == player_controller_class_) {
                        is_pc = true;
                        break;
                    }
                    cur = ReadAt<const void*>(cur, prof.ustruct_super);
                }
            } else {
                const std::string cname = refl_.GetClassName(obj);
                is_pc = (cname.find("PlayerController") != std::string::npos);
            }
            if (!is_pc) continue;

            // Prefer the active PlayerController that currently possesses a live Pawn (handles SeamlessTravel transitions!)
            void* test_pawn = nullptr;
            const bool has_get_pawn = InvokeReflectedFunction(
                obj, "K2_GetPawn", nullptr,
                [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (p.is_return_param) {
                            test_pawn = Ue54ReflectionReader::ReadPtrParam(buf, p);
                            break;
                        }
                    }
                });
            if (has_get_pawn && test_pawn && refl_.IsObjectAlive(test_pawn)) {
                active_pc = obj;
                return;
            }
            if (!fallback_pc && (has_get_pawn || LookupCachedFunction(obj_cls, "ProjectWorldLocationToScreen") != nullptr)) {
                fallback_pc = obj;
            }
        }
    });
    if (active_pc) {
        NotifyLivePlayerController(active_pc);
        return active_pc;
    }
    if (fallback_pc) NotifyLivePlayerController(fallback_pc);
    return fallback_pc;
}

void* SpfUe54LiveBridge::GetCachedPlayerPawn() const {
    UeWeakObjectHandle w;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        w = cached_player_pawn_weak_;
    }
    return refl_.ResolveWeak(w);
}

void SpfUe54LiveBridge::QueryLiveGameContext(bool& out_in_cutscene, void*& out_player_pawn, bool force_refresh) {
    const uint64_t now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());

    if (!force_refresh && last_context_query_tick_ms_ != 0 && (now_ms - last_context_query_tick_ms_) < 250u) {
        out_in_cutscene = cached_in_cutscene_;
        out_player_pawn = GetCachedPlayerPawn();
        return;
    }
    last_context_query_tick_ms_ = now_ms;

    void* pc = FindPrimaryPlayerController();
    if (!pc) {
        cached_in_cutscene_ = false;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            cached_player_pawn_weak_ = {};
        }
        out_in_cutscene = false;
        out_player_pawn = nullptr;
        return;
    }

    if (!pc_fast_props_probed_) {
        pc_fast_props_probed_ = true;
        uint32_t off = 0;
        if (refl_.FindPropertyOffset(pc, "Pawn", off) || refl_.FindPropertyOffset(pc, "AcknowledgedPawn", off)) {
            off_pc_pawn_ = off;
        }
        if (refl_.FindPropertyOffset(pc, "PlayerCameraManager", off)) {
            off_pc_camera_mgr_ = off;
        }
    }

    // Zero-ProcessEvent direct FProperty read (~1 ns!) when standard UE 5.4 PC properties are reflected;
    // transparently falls back to K2_GetPawn / GetViewTarget if absent (e.g. minimal mock tests).
    void* pawn = nullptr;
    if (off_pc_pawn_ != UINT32_MAX) {
        void* raw_pawn = ReadAt<void*>(pc, off_pc_pawn_);
        if (IsFastUserPtr(raw_pawn) && refl_.IsObjectAlive(raw_pawn)) {
            pawn = raw_pawn;
        }
    } else {
        InvokeReflectedFunction(
            pc, "K2_GetPawn", nullptr,
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) {
                        pawn = Ue54ReflectionReader::ReadPtrParam(buf, p);
                        break;
                    }
                }
            });
    }
    if (pawn && refl_.IsObjectAlive(pawn)) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        cached_player_pawn_weak_ = refl_.MakeWeak(pawn);
    } else {
        pawn = nullptr;
        std::lock_guard<std::mutex> lk(cache_mu_);
        cached_player_pawn_weak_ = {};
    }

    void* view_target = nullptr;
    bool resolved_vt_direct = false;
    if (off_pc_camera_mgr_ != UINT32_MAX) {
        void* cam_mgr = ReadAt<void*>(pc, off_pc_camera_mgr_);
        if (IsFastUserPtr(cam_mgr) && refl_.IsObjectAlive(cam_mgr)) {
            if (!cam_vt_prop_probed_) {
                cam_vt_prop_probed_ = true;
                uint32_t off = 0;
                if (refl_.FindPropertyOffset(cam_mgr, "ViewTarget", off)) {
                    off_cam_view_target_ = off;
                }
            }
            if (off_cam_view_target_ != UINT32_MAX) {
                // UE 5.4 PlayerCameraManager.h: FTViewTarget::Target is at offset 0 of ViewTarget!
                void* raw_vt = ReadAt<void*>(cam_mgr, off_cam_view_target_);
                if (IsFastUserPtr(raw_vt) && refl_.IsObjectAlive(raw_vt)) {
                    view_target = raw_vt;
                } else {
                    view_target = pc;
                }
                resolved_vt_direct = true;
            }
        }
    }
    if (!resolved_vt_direct) {
        InvokeReflectedFunction(
            pc, "GetViewTarget", nullptr,
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) {
                        view_target = Ue54ReflectionReader::ReadPtrParam(buf, p);
                        break;
                    }
                }
            });
    }

    bool in_cut = false;
    if (view_target && view_target != pawn && view_target != pc && refl_.IsObjectAlive(view_target)) {
        const void* vt_cls_ptr = refl_.GetObjectClass(view_target);
        if (vt_cls_ptr) {
            bool cache_hit = false;
            {
                std::lock_guard<std::mutex> lk(cache_mu_);
                auto cit = cutscene_cam_class_cache_.find(vt_cls_ptr);
                if (cit != cutscene_cam_class_cache_.end() && refl_.ResolveWeak(cit->second.cls_weak) == vt_cls_ptr) {
                    in_cut = cit->second.is_cutscene;
                    cache_hit = true;
                }
            }
            if (!cache_hit) {
                const std::string vt_cls = ToLowerAscii(refl_.GetClassName(view_target));
                in_cut = (vt_cls.find("cinecamera") != std::string::npos ||
                          vt_cls.find("sequencecamera") != std::string::npos ||
                          vt_cls.find("cutscenecamera") != std::string::npos ||
                          vt_cls.find("plotcamera") != std::string::npos);
                std::lock_guard<std::mutex> lk(cache_mu_);
                if (cutscene_cam_class_cache_.size() >= 256u) cutscene_cam_class_cache_.clear();
                cutscene_cam_class_cache_[vt_cls_ptr] = {refl_.MakeWeak(vt_cls_ptr), in_cut};
            }
        }
    }

    // ABA-safe weak comparison: even if UE allocates the new map's APlayerController at the exact same address
    // after OpenLevel, its object_index/serial_number differs -> reliably triggers map_context_changed_!
    const void* prev_pc = last_observed_pc_weak_.IsSet() ? refl_.ResolveWeak(last_observed_pc_weak_) : nullptr;
    const void* prev_pawn = last_observed_pawn_weak_.IsSet() ? refl_.ResolveWeak(last_observed_pawn_weak_) : nullptr;
    const bool pc_changed = (pc != prev_pc);
    const bool pawn_changed = (pawn != prev_pawn) || (pawn == nullptr && last_observed_pawn_weak_.IsSet());
    const bool cut_changed = (in_cut != last_observed_cutscene_);
    if (!has_logged_context_ || pc_changed || pawn_changed || cut_changed) {
        const bool important_change = (!has_logged_context_ || pc_changed || cut_changed);
        if (pc_changed && has_logged_context_) {
            map_context_changed_ = true;
        }
        if (pawn_changed) {
            player_pawn_changed_ = true;
        }
        has_logged_context_ = true;
        last_observed_pc_weak_ = refl_.MakeWeak(pc);
        last_observed_pawn_weak_ = pawn ? refl_.MakeWeak(pawn) : UeWeakObjectHandle{};
        last_observed_cutscene_ = in_cut;
        // Only log Info on initial/map/cutscene changes; demote routine combat 1/2/3/4 pawn switches to Debug!
        if (important_change) {
            const std::string pc_cls = refl_.GetClassName(pc);
            const std::string pawn_cls = pawn ? refl_.GetClassName(pawn) : "none";
            const std::string vt_cls_raw =
                (view_target && refl_.IsObjectAlive(view_target)) ? refl_.GetClassName(view_target) : std::string("none");
            SpfLogger::Instance().Log(
                LogLevel::Info, "UE54",
                "Live context: pc=0x%llX(%s) pawn=0x%llX(%s) view=0x%llX(%s) in_cutscene=%d direct=%d",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pc)), pc_cls.c_str(),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pawn)), pawn_cls.c_str(),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(view_target)),
                vt_cls_raw.empty() ? "none" : vt_cls_raw.c_str(),
                in_cut ? 1 : 0,
                (off_pc_pawn_ != UINT32_MAX && resolved_vt_direct) ? 1 : 0);
        }
    }

    cached_in_cutscene_ = in_cut;
    out_in_cutscene = in_cut;
    out_player_pawn = pawn;
}

// ----------------------------------------------------------------------------
// IUeUmgBackend (Level-Persistent UMG Mounting + GC-Safe Way A & Way B)
// ----------------------------------------------------------------------------

void* SpfUe54LiveBridge::FindWidgetBlueprintLibraryCdo() {
    if (void* cached = refl_.ResolveWeak(cached_wbl_cdo_weak_)) {
        return cached;
    }
    void* cdo = nullptr;
    if (refl_.Symbols().static_find_object) {
        cdo = refl_.Symbols().static_find_object(
            nullptr, nullptr, L"/Script/UMG.Default__WidgetBlueprintLibrary", false);
    }
    if (!cdo) {
        cdo = refl_.FindLoadedObjectByPathOrName("Default__WidgetBlueprintLibrary", false);
    }
    if (cdo && refl_.IsObjectAlive(cdo)) {
        cached_wbl_cdo_weak_ = refl_.MakeWeak(cdo);
        return cdo;
    }
    return nullptr;
}

bool SpfUe54LiveBridge::ReadWritePlayerShowMouseCursor(void* pc, bool write, bool new_val, bool& out_cur) {
    out_cur = false;
    if (!pc || !refl_.IsObjectAlive(pc)) return false;
    if (!pc_cursor_prop_probed_) {
        pc_cursor_prop_probed_ = true;
        uint32_t off = 0;
        int32_t esz = 0;
        if (const void* field = refl_.FindPropertyField(pc, "bShowMouseCursor", off, &esz, false)) {
            pc_cursor_prop_off_ = off;
            const uint32_t pay = refl_.PropertySubclassPayloadOffset();
            const uint8_t fsz = ReadAt<uint8_t>(field, pay + 0u);
            const uint8_t boff = ReadAt<uint8_t>(field, pay + 1u);
            const uint8_t bmask = ReadAt<uint8_t>(field, pay + 2u);
            const uint8_t fmask = ReadAt<uint8_t>(field, pay + 3u);
            if (fsz > 0u && fsz <= 8u && boff < 8u && bmask != 0u && fmask != 0u) {
                pc_cursor_byte_offset_ = boff;
                pc_cursor_byte_mask_ = bmask;
                pc_cursor_field_mask_ = fmask;
            } else {
                pc_cursor_byte_offset_ = 0u;
                pc_cursor_byte_mask_ = 1u;
                pc_cursor_field_mask_ = 0xFFu;
            }
        }
    }
    if (pc_cursor_prop_off_ == UINT32_MAX) return false;
    auto* bp = static_cast<uint8_t*>(pc) + pc_cursor_prop_off_ + pc_cursor_byte_offset_;
    out_cur = ((*bp) & pc_cursor_field_mask_) != 0u;
    if (write) {
        *bp = static_cast<uint8_t>(((*bp) & static_cast<uint8_t>(~pc_cursor_field_mask_)) |
                                   (new_val ? pc_cursor_byte_mask_ : 0u));
    }
    return true;
}

UeWidgetHandle SpfUe54LiveBridge::CreateUserWidget(const std::string& ue_class_path) {
    if (ue_class_path.empty()) return 0;
    void* uclass = ResolveObjectByPath(ue_class_path, true);
    if (!uclass) {
        SpfLogger::Instance().Log(LogLevel::Warn, "UMG", "Failed to resolve UUserWidget class: %s", ue_class_path.c_str());
        return 0;
    }

    void* owning_pc = FindPrimaryPlayerController();
    void* world = ResolveLiveWorldFast();
    if (!world) world = owning_pc;
    if (!world && refl_.Symbols().gobjects && refl_.Profile().gobjects_chunk_size > 0) {
        // Fallback: locate active UWorld via zero-alloc UClass* pointer match when GWorld & GEngine are unbound
        const auto& prof = refl_.Profile();
        const int32_t num_elems = std::min<int32_t>(
            ReadAt<int32_t>(refl_.Symbols().gobjects, prof.gobjects_num_elements), 2'000'000);
        const int32_t num_chunks = ReadAt<int32_t>(refl_.Symbols().gobjects, prof.gobjects_num_chunks);
        const auto* chunks = ReadAt<uint8_t* const*>(refl_.Symbols().gobjects, prof.gobjects_objects_ptr);
        if (world_class_ != nullptr || num_elems <= 4096) {
            constexpr uint32_t kSkipFlags = 0x00000010u | 0x00000020u | kUObjDeadFlagsMask;
            for (int32_t i = 0; i < num_elems && IsFastUserPtr(chunks); ++i) {
                const uint32_t cidx = static_cast<uint32_t>(i) / prof.gobjects_chunk_size;
                if (num_chunks > 0 && cidx >= static_cast<uint32_t>(num_chunks)) break;
                const uint8_t* chunk = chunks[cidx];
                if (!IsFastUserPtr(chunk)) continue;
                const uint8_t* item = chunk + static_cast<size_t>(static_cast<uint32_t>(i) % prof.gobjects_chunk_size) * prof.fuobject_item_size;
                void* obj = ReadAt<void*>(item, prof.fuobject_item_object);
                const uint32_t flags = ReadAt<uint32_t>(item, prof.fuobject_item_flags);
                if (!IsFastUserPtr(obj) || (flags & prof.garbage_flags_mask) != 0) continue;
                int32_t uflags = 0;
                if (!SafeReadInt32Raw(static_cast<const uint8_t*>(obj) + prof.uobj_flags, uflags)) continue;
                if ((static_cast<uint32_t>(uflags) & kSkipFlags) != 0) continue;
                const void* obj_cls = refl_.GetObjectClass(obj);
                if (!IsFastUserPtr(obj_cls)) continue;
                if (world_class_ != nullptr) {
                    if (obj_cls == world_class_) {
                        world = obj;
                        break;
                    }
                } else if (EqualsIgnoreCase(refl_.GetClassName(obj), "World")) {
                    world = obj;
                    break;
                }
            }
        }
    }

    const auto result = CreateWidgetForPlayer(uclass, world, owning_pc);
    if (result != 0) {
        void* wptr = reinterpret_cast<void*>(result);
        if (refl_.IsObjectAlive(wptr)) {
            std::lock_guard<std::mutex> lk(cache_mu_);
            widget_weaks_[result] = refl_.MakeWeak(wptr);
        }
        if (on_widget_created_cb_) on_widget_created_cb_();
    }
    return result;
}

bool SpfUe54LiveBridge::IsWidgetAlive(UeWidgetHandle widget) const {
    if (widget == 0) return false;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = widget_weaks_.find(widget); it != widget_weaks_.end()) {
            return refl_.ResolveWeak(it->second) != nullptr;
        }
    }
    return refl_.IsObjectAlive(reinterpret_cast<const void*>(widget));
}

UeWidgetHandle SpfUe54LiveBridge::CreateWidgetForPlayer(void* uclass, void* world, void* owning_pc) {
    void* created = nullptr;
    if (void* wbl_cdo = FindWidgetBlueprintLibraryCdo()) {
        InvokeReflectedFunction(
            wbl_cdo, "Create",
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"WorldContextObject"})) {
                        Ue54ReflectionReader::WritePtrParam(buf, p, world ? world : owning_pc);
                    } else if (ParamNameMatches(p.name, {"WidgetType"})) {
                        Ue54ReflectionReader::WritePtrParam(buf, p, uclass);
                    } else if (ParamNameMatches(p.name, {"OwningPlayer"})) {
                        Ue54ReflectionReader::WritePtrParam(buf, p, owning_pc);
                    }
                }
            },
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) {
                        created = Ue54ReflectionReader::ReadPtrParam(buf, p);
                        break;
                    }
                }
            });
    }
    return reinterpret_cast<UeWidgetHandle>(created);
}

void SpfUe54LiveBridge::DestroyUserWidget(UeWidgetHandle widget) {
    if (widget == 0) return;
    const bool alive = IsWidgetAlive(widget);
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        widget_weaks_.erase(widget);
        if (auto it = widget_child_cache_.find(widget); it != widget_child_cache_.end()) {
            for (const auto& [_, weak_h] : it->second) {
                child_ptr_to_binding_.erase(weak_h.expected_ptr);
            }
            widget_child_cache_.erase(it);
            bound_child_count_.store(static_cast<uint32_t>(child_ptr_to_binding_.size()), std::memory_order_relaxed);
        }
    }
    if (alive) {
        InvokeReflectedFunction(reinterpret_cast<void*>(widget), "RemoveFromParent", nullptr);
    }
}

void SpfUe54LiveBridge::MountViewportWidget(UeWidgetHandle widget, int z_order, UiInputMode /*input_mode*/) {
    void* w = reinterpret_cast<void*>(widget);
    if (!w || !refl_.IsObjectAlive(w)) return;
    if (refl_.Symbols().mount_viewport_widget_fn && refl_.Symbols().mount_viewport_widget_fn(w, z_order)) {
        return;
    }
    InvokeReflectedFunction(w, "AddToViewport", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"ZOrder"})) {
                Ue54ReflectionReader::WriteIntParam(buf, p, z_order);
            }
        }
    });
}

void SpfUe54LiveBridge::UnmountViewportWidget(UeWidgetHandle widget) {
    void* w = reinterpret_cast<void*>(widget);
    if (!w || !refl_.IsObjectAlive(w)) return;
    if (refl_.Symbols().unmount_viewport_widget_fn) {
        refl_.Symbols().unmount_viewport_widget_fn(w);
        return;
    }
    InvokeReflectedFunction(w, "RemoveFromParent", nullptr);
}

void SpfUe54LiveBridge::SetWidgetVisible(UeWidgetHandle widget, bool visible) {
    void* w = reinterpret_cast<void*>(widget);
    InvokeReflectedFunction(w, "SetVisibility", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"InVisibility"})) {
                Ue54ReflectionReader::WriteIntParam(buf, p, visible ? kSlateSelfHitTestInvisible : kSlateCollapsed);
            }
        }
    });
}

bool SpfUe54LiveBridge::SetCursorAndInputMode(UiInputMode effective_mode) {
    if (effective_mode == applied_input_mode_) return true;

    void* pc = FindPrimaryPlayerController();
    void* wbl = FindWidgetBlueprintLibraryCdo();
    if (!pc || !refl_.Symbols().process_event) {
        // Do NOT mark applied_input_mode_ = effective_mode when PC is temporarily null (e.g. map transition),
        // so the orchestrator retries once PlayerController becomes valid!
        if (effective_mode == UiInputMode::None) {
            cursor_forced_by_spf_ = false;
            applied_input_mode_ = UiInputMode::None;
            return true;
        }
        return false;
    }
    applied_input_mode_ = effective_mode;

    const bool want_cursor = (effective_mode == UiInputMode::Cursor || effective_mode == UiInputMode::Modal);
    if (want_cursor) {
        if (!cursor_forced_by_spf_) {
            bool cur_show = false;
            if (ReadWritePlayerShowMouseCursor(pc, true, true, cur_show)) {
                prev_pc_show_cursor_ = cur_show;
                cursor_forced_by_spf_ = true;
            }
        } else {
            bool dummy = false;
            ReadWritePlayerShowMouseCursor(pc, true, true, dummy);
        }
        if (wbl) {
            const char* fn = (effective_mode == UiInputMode::Modal)
                                 ? "SetInputMode_UIOnlyEx"
                                 : "SetInputMode_GameAndUIEx";
            InvokeReflectedFunction(wbl, fn, [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"PlayerController"})) {
                        Ue54ReflectionReader::WritePtrParam(buf, p, pc);
                    } else if (ParamNameMatches(p.name, {"InWidgetToFocus"})) {
                        Ue54ReflectionReader::WritePtrParam(buf, p, nullptr);
                    } else if (ParamNameMatches(p.name, {"InMouseLockMode"})) {
                        Ue54ReflectionReader::WriteIntParam(buf, p, 0); // EMouseLockMode::DoNotLock
                    } else if (ParamNameMatches(p.name, {"bHideCursorDuringCapture"})) {
                        Ue54ReflectionReader::WriteBoolParam(buf, p, false);
                    } else if (ParamNameMatches(p.name, {"bFlushInput"})) {
                        Ue54ReflectionReader::WriteBoolParam(buf, p, false);
                    }
                }
            });
        }
        return true;
    }

    // Returning to None / Passthrough: restore only if SPF previously opened the cursor
    // and the game has not already taken back cursor/input ownership!
    if (cursor_forced_by_spf_) {
        const bool restore_cursor = prev_pc_show_cursor_;
        cursor_forced_by_spf_ = false;
        bool cur_cursor = false;
        const bool read_ok = ReadWritePlayerShowMouseCursor(pc, false, false, cur_cursor);
        if (!restore_cursor && (!read_ok || cur_cursor)) {
            bool dummy = false;
            ReadWritePlayerShowMouseCursor(pc, true, false, dummy);
            if (wbl) {
                InvokeReflectedFunction(wbl, "SetInputMode_GameOnly", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (ParamNameMatches(p.name, {"PlayerController"})) {
                            Ue54ReflectionReader::WritePtrParam(buf, p, pc);
                        } else if (ParamNameMatches(p.name, {"bFlushInput"})) {
                            Ue54ReflectionReader::WriteBoolParam(buf, p, false);
                        }
                    }
                });
            }
        }
    }
    return true;
}

void SpfUe54LiveBridge::CallShellSetVisible(UeWidgetHandle shell, bool visible) {
    void* s = reinterpret_cast<void*>(shell);
    if (!InvokeReflectedFunction(s, "SpfShellSetVisible", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"bVisible", "Visible"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, visible);
                }
            }
        })) {
        SetWidgetVisible(shell, visible);
    }
}

void SpfUe54LiveBridge::CallShellRefreshMods(
    UeWidgetHandle shell,
    const std::vector<ShellModTabInfo>& tabs,
    const std::string& selected_mod_id) {
    void* s = reinterpret_cast<void*>(shell);
    OwnedUeFString sel_w(selected_mod_id);
    std::string csv;
    for (size_t i = 0; i < tabs.size(); ++i) {
        if (i > 0) csv.push_back('\n');
        csv += tabs[i].mod_id + "|" + tabs[i].display_name + "|" +
               (tabs[i].in_scene ? "1" : "0") + "|" +
               (tabs[i].has_custom_tab_widget ? "1" : "0");
    }
    OwnedUeFString csv_w(csv);
    InvokeReflectedFunction(s, "SpfShellRefreshMods", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (p.is_ref_param || p.is_out_param) continue; // Never pass CRT-backed FString to mutable ref/out Blueprint param
            if (ParamNameMatches(p.name, {"SelectedModId"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &sel_w.View(), sizeof(UeFString));
            } else if (ParamNameMatches(p.name, {"ModsTable", "ModsCsv"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &csv_w.View(), sizeof(UeFString));
            } else if (ParamNameMatches(p.name, {"ModCount"})) {
                Ue54ReflectionReader::WriteIntParam(buf, p, static_cast<int64_t>(tabs.size()));
            }
        }
    });
}

void SpfUe54LiveBridge::CallShellMountTabContent(
    UeWidgetHandle shell,
    const std::string& mod_id,
    UeWidgetHandle custom_tab_widget) {
    void* s = reinterpret_cast<void*>(shell);
    OwnedUeFString id_w(mod_id);
    InvokeReflectedFunction(s, "SpfShellMountTabContent", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (p.is_ref_param || p.is_out_param) continue;
            if (ParamNameMatches(p.name, {"ModId"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &id_w.View(), sizeof(UeFString));
            } else if (ParamNameMatches(p.name, {"CustomWidget", "Widget"})) {
                Ue54ReflectionReader::WritePtrParam(buf, p, reinterpret_cast<void*>(custom_tab_widget));
            }
        }
    });
}

void SpfUe54LiveBridge::CallShellSyncStandardModView(
    UeWidgetHandle shell,
    const ShellStandardModSnapshot& snapshot) {
    void* s = reinterpret_cast<void*>(shell);
    OwnedUeFString id_w(snapshot.mod_id);
    OwnedUeFString name_w(snapshot.display_name);
    InvokeReflectedFunction(s, "SpfShellSyncStandardModView", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (p.is_ref_param || p.is_out_param) continue;
            if (ParamNameMatches(p.name, {"ModId"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &id_w.View(), sizeof(UeFString));
            } else if (ParamNameMatches(p.name, {"DisplayName"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &name_w.View(), sizeof(UeFString));
            } else if (ParamNameMatches(p.name, {"GroupCount"})) {
                Ue54ReflectionReader::WriteIntParam(buf, p, static_cast<int64_t>(snapshot.toggle_groups.size()));
            } else if (ParamNameMatches(p.name, {"MorphCount"})) {
                Ue54ReflectionReader::WriteIntParam(buf, p, static_cast<int64_t>(snapshot.morphs.size()));
            }
        }
    });
}

void SpfUe54LiveBridge::CallWidgetOnInit(UeWidgetHandle widget, const std::string& mod_id) {
    OwnedUeFString id_w(mod_id);
    InvokeReflectedFunction(reinterpret_cast<void*>(widget), "SpfOnInit",
                            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (p.is_ref_param || p.is_out_param) continue;
            if (ParamNameMatches(p.name, {"ModId"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &id_w.View(), sizeof(UeFString));
            }
        }
    });
}

void SpfUe54LiveBridge::CallWidgetOnParamChanged(UeWidgetHandle widget, const std::string& var_name, double value) {
    OwnedUeFString var_w(var_name);
    InvokeReflectedFunction(reinterpret_cast<void*>(widget), "SpfOnParamChanged",
                            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (p.is_ref_param || p.is_out_param) continue;
            if (ParamNameMatches(p.name, {"VarName"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &var_w.View(), sizeof(UeFString));
            } else if (ParamNameMatches(p.name, {"Value"})) {
                Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, value);
            }
        }
    });
}

void SpfUe54LiveBridge::CallWidgetOnStateSync(
    UeWidgetHandle widget,
    const std::vector<std::string>& var_names,
    const std::vector<double>& values) {
    std::string csv;
    for (size_t i = 0; i < var_names.size() && i < values.size(); ++i) {
        if (i > 0) csv.push_back('\n');
        char num[48];
        std::snprintf(num, sizeof(num), "%.6g", values[i]);
        csv += var_names[i] + "=" + num;
    }
    OwnedUeFString csv_w(csv);
    InvokeReflectedFunction(reinterpret_cast<void*>(widget), "SpfOnStateSync",
                            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (p.is_ref_param || p.is_out_param) continue;
            if (ParamNameMatches(p.name, {"StateCsv", "StateData"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &csv_w.View(), sizeof(UeFString));
            } else if (ParamNameMatches(p.name, {"Count"})) {
                Ue54ReflectionReader::WriteIntParam(buf, p, static_cast<int64_t>(var_names.size()));
            }
        }
    });
}

void SpfUe54LiveBridge::CallWidgetOnEntityCounts(UeWidgetHandle widget, const EntityCountSummary& counts) {
    InvokeReflectedFunction(reinterpret_cast<void*>(widget), "SpfOnEntityCountsChanged",
                            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"WorldCount"})) Ue54ReflectionReader::WriteIntParam(buf, p, counts.world_count);
            else if (ParamNameMatches(p.name, {"NpcCount"})) Ue54ReflectionReader::WriteIntParam(buf, p, counts.npc_count);
            else if (ParamNameMatches(p.name, {"CutsceneCount"})) Ue54ReflectionReader::WriteIntParam(buf, p, counts.cutscene_count);
            else if (ParamNameMatches(p.name, {"UiCount"})) Ue54ReflectionReader::WriteIntParam(buf, p, counts.ui_count);
        }
    });
}

void SpfUe54LiveBridge::CallWidgetOnThemeChanged(UeWidgetHandle widget, bool light_mode, float ui_scale) {
    InvokeReflectedFunction(reinterpret_cast<void*>(widget), "SpfOnThemeChanged",
                            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"bLightMode", "LightMode"})) {
                Ue54ReflectionReader::WriteBoolParam(buf, p, light_mode);
            } else if (ParamNameMatches(p.name, {"UiScale", "Scale"})) {
                Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(ui_scale));
            }
        }
    });
}

void* SpfUe54LiveBridge::ResolveChildWidgetPtr(UeWidgetHandle parent_widget, const std::string& child_name) const {
    if (parent_widget == 0 || child_name.empty() || !IsWidgetAlive(parent_widget)) return nullptr;
    const void* wptr = reinterpret_cast<const void*>(parent_widget);
    const void* tree = ReadAt<const void*>(wptr, refl_.Profile().user_widget_tree);
    if (!IsFastUserPtr(tree) || !refl_.IsObjectAlive(tree)) return nullptr;
    const auto arr = ReadAt<UeTArray<void*>>(tree, refl_.Profile().widget_tree_all_widgets);
    if (!IsFastUserPtr(arr.data) || arr.num <= 0 || arr.num > 4096 || arr.num > arr.max) return nullptr;
    for (int32_t i = 0; i < arr.num; ++i) {
        void* child = arr.data[i];
        if (IsFastUserPtr(child) && refl_.IsObjectAlive(child) && EqualsIgnoreCase(refl_.GetObjectName(child), child_name)) {
            return child;
        }
    }
    return nullptr;
}

bool SpfUe54LiveBridge::BindChildControl(UeWidgetHandle widget, const std::string& child_widget_name) {
    void* child = ResolveChildWidgetPtr(widget, child_widget_name);
    if (!child) return false;
    const UeWeakObjectHandle weak = refl_.MakeWeak(child);
    std::lock_guard<std::mutex> lk(cache_mu_);
    widget_child_cache_[widget][ToLowerAscii(child_widget_name)] = weak;
    child_ptr_to_binding_[child] = {widget, child_widget_name, weak};
    bound_child_count_.store(static_cast<uint32_t>(child_ptr_to_binding_.size()), std::memory_order_relaxed);
    return true;
}

void SpfUe54LiveBridge::SyncChildControl(
    UeWidgetHandle widget,
    const std::string& child_widget_name,
    double numeric_value,
    const std::string& text_label) {
    void* child = nullptr;
    const std::string low_name = ToLowerAscii(child_widget_name);
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto wit = widget_child_cache_.find(widget); wit != widget_child_cache_.end()) {
            if (auto cit = wit->second.find(low_name); cit != wit->second.end()) {
                child = refl_.ResolveWeak(cit->second);
                if (!child) {
                    child_ptr_to_binding_.erase(cit->second.expected_ptr);
                    wit->second.erase(cit);
                    bound_child_count_.store(static_cast<uint32_t>(child_ptr_to_binding_.size()), std::memory_order_relaxed);
                    ++stale_gc_evictions_;
                }
            }
        }
    }
    if (!child) child = ResolveChildWidgetPtr(widget, child_widget_name);
    if (!child) return;

    if (InvokeReflectedFunction(child, "SetValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"InValue", "Value"})) {
                    Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, numeric_value);
                }
            }
        })) {
        return;
    }
    if (InvokeReflectedFunction(child, "SetIsChecked", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"InIsChecked"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, std::fabs(numeric_value) >= 0.5);
                }
            }
        })) {
        return;
    }
    // Optional FString label sync for author custom Blueprint label widgets (never touches FText structs!)
    if (!text_label.empty()) {
        const void* cls = refl_.GetObjectClass(child);
        const auto fn = LookupCachedFunction(cls, "SetLabelText");
        if (fn && fn->ufunc) {
            const auto params = LookupCachedFuncParams(fn->ufunc);
            bool has_safe_fstr = false;
            for (const auto& p : *params) {
                if (!p.is_return_param && !p.is_ref_param && !p.is_out_param &&
                    p.kind == ReflectedParamKind::String) {
                    has_safe_fstr = true;
                    break;
                }
            }
            if (has_safe_fstr) {
                OwnedUeFString lbl_w(text_label);
                InvokeReflectedFunction(child, "SetLabelText", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (!p.is_return_param && !p.is_ref_param && !p.is_out_param &&
                            p.kind == ReflectedParamKind::String) {
                            std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &lbl_w.View(), sizeof(UeFString));
                            break;
                        }
                    }
                });
            }
        }
    }
}


} // namespace spf