#include "ue/spf_ue54_bridge_internal.h"

#include "core/spf_log.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace spf {

using namespace ue54_internal;

SpfUe54LiveBridge::CachedSkelMeshLayout SpfUe54LiveBridge::GetOrBuildSkelMeshLayout(const void* mesh_asset) const {
    CachedSkelMeshLayout layout;
    if (!mesh_asset) return layout;
    void* cls = refl_.GetObjectClass(mesh_asset);
    if (!IsFastUserPtr(cls) || !refl_.IsObjectAlive(cls)) return layout;

    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = skel_mesh_layout_cache_.find(cls); it != skel_mesh_layout_cache_.end()) {
            if (refl_.ResolveWeak(it->second.cls_weak) == cls) {
                return it->second;
            }
            skel_mesh_layout_cache_.erase(it);
        }
    }

    const auto& prof = refl_.Profile();
    layout.cls_weak = refl_.MakeWeak(cls);

    uint32_t lod_arr_off = 0;
    if (const void* lod_field = refl_.FindPropertyField(cls, "LODInfo", lod_arr_off, nullptr, true)) {
        const void* inner = refl_.GetArrayPropertyInner(lod_field);
        const void* est = inner ? refl_.GetStructPropertyStruct(inner) : nullptr;
        const int32_t esz = inner ? ReadAt<int32_t>(inner, prof.fprop_element_size) : 0;
        uint32_t scu_off = 0;
        int32_t scu_esz = 0;
        if (est && esz > 0 && esz <= 4096 &&
            refl_.FindPropertyOffset(est, "SkinCacheUsage", scu_off, &scu_esz, true) && scu_esz == 1) {
            layout.lod_arr_off = lod_arr_off;
            layout.lod_elem_size = esz;
            layout.lod_scu_off = scu_off;
        }
    }

    uint32_t mats_off = 0;
    if (const void* mf = refl_.FindPropertyField(cls, "Materials", mats_off, nullptr, true)) {
        const void* inner = refl_.GetArrayPropertyInner(mf);
        const void* est = inner ? refl_.GetStructPropertyStruct(inner) : nullptr;
        const int32_t esz = inner ? ReadAt<int32_t>(inner, prof.fprop_element_size) : 0;
        if (est && esz > 0 && esz <= 256) {
            layout.mats_arr_off = mats_off;
            layout.mats_elem_size = esz;
            uint32_t mi_off = 0;
            if (refl_.FindPropertyOffset(est, "MaterialInterface", mi_off, nullptr, true)) {
                layout.mats_iface_off = mi_off;
            }
            uint32_t sn_off = 0;
            if (refl_.FindPropertyOffset(est, "MaterialSlotName", sn_off, nullptr, true)) {
                layout.mats_sname_off = sn_off;
            }
        }
    }

    uint32_t morph_off = 0;
    if (const void* mtf = refl_.FindPropertyField(cls, "MorphTargets", morph_off, nullptr, true)) {
        const void* inner = refl_.GetArrayPropertyInner(mtf);
        int32_t esz = inner ? ReadAt<int32_t>(inner, prof.fprop_element_size) : 0;
        if (esz <= 0) esz = static_cast<int32_t>(sizeof(void*));
        if (esz >= static_cast<int32_t>(sizeof(void*)) && esz <= 32) {
            layout.morph_arr_off = morph_off;
            layout.morph_elem_size = esz;
        }
    }

    uint32_t ppabp_off = 0;
    if (refl_.FindPropertyOffset(cls, "PostProcessAnimBlueprint", ppabp_off, nullptr, true)) {
        layout.ppabp_prop_off = ppabp_off;
    }

    std::lock_guard<std::mutex> lk(cache_mu_);
    if (skel_mesh_layout_cache_.size() >= 128u) EvictHalfMap(skel_mesh_layout_cache_);
    skel_mesh_layout_cache_[cls] = layout;
    return layout;
}

SpfUe54LiveBridge::CachedCompScuLayout SpfUe54LiveBridge::GetOrBuildCompMorphLayout(const void* comp_obj) {
    CachedCompScuLayout layout;
    if (!comp_obj) return layout;
    void* cls = refl_.GetObjectClass(comp_obj);
    if (!IsFastUserPtr(cls) || !refl_.IsObjectAlive(cls)) return layout;

    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = comp_scu_layout_cache_.find(cls); it != comp_scu_layout_cache_.end()) {
            if (refl_.ResolveWeak(it->second.cls_weak) == cls) {
                return it->second;
            }
            comp_scu_layout_cache_.erase(it);
        }
    }

    layout.cls_weak = refl_.MakeWeak(cls);
    uint32_t scu_off = 0;
    if (refl_.FindPropertyOffset(cls, "SkinCacheUsage", scu_off, nullptr, true)) {
        layout.scu_arr_off = scu_off;
    }
    uint32_t ov_mats_off = 0;
    if (refl_.FindPropertyOffset(cls, "OverrideMaterials", ov_mats_off, nullptr, true)) {
        layout.override_mats_arr_off = ov_mats_off;
    }
    uint32_t dm_off = 0;
    if (const void* dm_field = refl_.FindPropertyField(cls, "bDisableMorphTarget", dm_off, nullptr, true)) {
        layout.disable_morph_off = dm_off;
        const BoolBitSpec bs = ExtractBoolBitSpec(refl_, dm_field);
        layout.disable_morph_bool = {bs.byte_off, bs.byte_mask, bs.field_mask};
    }

    std::lock_guard<std::mutex> lk(cache_mu_);
    if (comp_scu_layout_cache_.size() >= 128u) EvictHalfMap(comp_scu_layout_cache_);
    comp_scu_layout_cache_[cls] = layout;
    return layout;
}

UeFName SpfUe54LiveBridge::ResolveMorphTargetFName(
    void* mesh_asset,
    const std::string& morph_name,
    int32_t* out_mesh_morphs,
    bool* out_found_on_mesh,
    bool* out_reflected_ok) {
    if (out_mesh_morphs) *out_mesh_morphs = -1;
    if (out_found_on_mesh) *out_found_on_mesh = false;
    if (out_reflected_ok) *out_reflected_ok = false;

    const uint64_t morph_hash = morph_name.empty() ? 0ULL : Ue54ReflectionReader::HashShortNameLowerFnv1a(morph_name);

    if (mesh_asset && IsFastUserPtr(mesh_asset) && refl_.IsObjectAlive(mesh_asset)) {
        bool have_cached = false;
        bool reflected_ok = false;
        int32_t total_morphs = 0;
        UeFName found_fn{};
        bool found_hit = false;
        std::vector<std::string> sample_names;

        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (auto it = mesh_morph_fnames_cache_.find(mesh_asset); it != mesh_morph_fnames_cache_.end()) {
                if (refl_.ResolveWeak(it->second.mesh_weak) == mesh_asset) {
                    have_cached = true;
                    reflected_ok = it->second.reflected_ok;
                    total_morphs = it->second.total_morphs;
                    if (!morph_name.empty()) {
                        if (auto mit = it->second.by_hash.find(morph_hash); mit != it->second.by_hash.end()) {
                            found_fn = mit->second;
                            found_hit = true;
                        } else {
                            sample_names = it->second.sample_names;
                        }
                    }
                } else {
                    mesh_morph_fnames_cache_.erase(it);
                }
            }
        }

        if (!have_cached) {
            CachedMeshMorphFNames entry;
            entry.mesh_weak = refl_.MakeWeak(mesh_asset);
            const CachedSkelMeshLayout sk_lay = GetOrBuildSkelMeshLayout(mesh_asset);
            if (sk_lay.morph_arr_off != UINT32_MAX && sk_lay.morph_elem_size >= static_cast<int32_t>(sizeof(void*))) {
                struct RawTArrayHdr {
                    const uint8_t* data = nullptr;
                    int32_t num = 0;
                    int32_t max_n = 0;
                } hdr{};
                if (SafeReadMemRaw(static_cast<const uint8_t*>(mesh_asset) + sk_lay.morph_arr_off, &hdr, sizeof(hdr)) &&
                    hdr.num >= 0 && hdr.num <= 4096 && hdr.num <= hdr.max_n &&
                    (hdr.num == 0 || IsFastUserPtr(hdr.data))) {
                    entry.reflected_ok = true;
                    entry.total_morphs = hdr.num;
                    entry.by_hash.reserve(static_cast<size_t>(hdr.num));
                    const size_t stride = static_cast<size_t>(sk_lay.morph_elem_size);
                    for (int32_t i = 0; i < hdr.num; ++i) {
                        void* mt = nullptr;
                        if (!SafeReadMemRaw(hdr.data + static_cast<size_t>(i) * stride, &mt, sizeof(void*))) break;
                        if (!IsFastUserPtr(mt) || !refl_.IsObjectAlive(mt)) continue;
                        const UeFName fn = refl_.GetObjectFName(mt);
                        if (fn.IsNone()) continue;
                        const std::string nm = refl_.ResolveFName(fn);
                        if (nm.empty()) continue;
                        refl_.RememberFName(nm, fn);
                        entry.by_hash[Ue54ReflectionReader::HashShortNameLowerFnv1a(nm)] = fn;
                        if (entry.sample_names.size() < 8u) entry.sample_names.push_back(nm);
                    }
                }
            }

            reflected_ok = entry.reflected_ok;
            total_morphs = entry.total_morphs;
            if (!morph_name.empty()) {
                if (auto mit = entry.by_hash.find(morph_hash); mit != entry.by_hash.end()) {
                    found_fn = mit->second;
                    found_hit = true;
                } else {
                    sample_names = entry.sample_names;
                }
            }

            std::lock_guard<std::mutex> lk(cache_mu_);
            if (mesh_morph_fnames_cache_.size() >= 512u) EvictHalfMap(mesh_morph_fnames_cache_);
            mesh_morph_fnames_cache_[mesh_asset] = std::move(entry);
        }

        if (out_mesh_morphs) *out_mesh_morphs = total_morphs;
        if (out_reflected_ok) *out_reflected_ok = reflected_ok;
        if (morph_name.empty()) return UeFName{};
        if (found_hit) {
            if (out_found_on_mesh) *out_found_on_mesh = true;
            return found_fn;
        }
        if (reflected_ok) {
            // Live USkeletalMesh::MorphTargets was read cleanly and does NOT contain this morph:
            // skip expensive 20MB GNames linear scan and emit one-time diagnostic listing actual mesh morphs.
            const std::string mkey =
                std::to_string(reinterpret_cast<uintptr_t>(mesh_asset)) + "|" + ToLowerAscii(morph_name);
            bool should_log = false;
            {
                std::lock_guard<std::mutex> lk(cache_mu_);
                if (morph_missing_logged_keys_.size() < 256u) {
                    should_log = morph_missing_logged_keys_.insert(mkey).second;
                }
            }
            if (should_log) {
                std::string sample_str;
                for (size_t i = 0; i < sample_names.size(); ++i) {
                    if (i > 0) sample_str += ',';
                    sample_str += sample_names[i];
                }
                SpfLogger::Instance().Log(
                    LogLevel::Warn, "MORPH",
                    "MorphTarget '%s' not found on live mesh %s (MorphTargets=%d sample=[%s])",
                    morph_name.c_str(), refl_.GetObjectName(mesh_asset).c_str(),
                    total_morphs, sample_str.empty() ? "none" : sample_str.c_str());
            }
            return UeFName{};
        }
    }

    if (morph_name.empty()) return UeFName{};
    return refl_.MakeFName(morph_name);
}

void SpfUe54LiveBridge::EnsureMorphTargetCompatibleOnComponent(UeComponentHandle comp, bool force_recheck_mats) {
    if (comp == 0 || !IsComponentAlive(comp)) return;
    if (morph_compat_tripped_.load(std::memory_order_acquire)) return;
    void* obj = reinterpret_cast<void*>(comp);
    const auto& prof = refl_.Profile();

    void* mesh_asset = (prof.skinned_mesh_asset != 0) ? ReadAt<void*>(obj, prof.skinned_mesh_asset) : nullptr;
    if (mesh_asset && !refl_.IsObjectAlive(mesh_asset)) mesh_asset = nullptr;
    void* ready_key = mesh_asset ? mesh_asset : obj;

    if (!force_recheck_mats) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = morph_compat_ready_comps_.find(comp); it != morph_compat_ready_comps_.end()) {
            if (refl_.ResolveWeak(it->second.comp_weak) == obj &&
                refl_.ResolveWeak(it->second.key_weak) == ready_key) {
                return; // O(1) ABA-safe cache hit: already enabled SkinCache + Morph usage on this (comp, mesh)
            }
        }
    }

    constexpr uint8_t kSkinCacheEnabled = 1u;             // ESkinCacheUsage::Enabled
    constexpr uint32_t kSpSkelUsageBit = 0x01u;           // MATUSAGE_SkeletalMesh (bit 0)
    uint32_t morph_usage_bit = 0x20u;                     // MATUSAGE_MorphTargets (UE 5.4 default bit 5, overridable via game_profile.ini)
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (profile_morph_usage_bit_override_ != 0u) morph_usage_bit = profile_morph_usage_bit_override_;
    }
    const uint32_t kSpMorphUsageBit = morph_usage_bit;
    constexpr uint32_t kSpStaticUsageBit = 0x01000000u;   // MATUSAGE_StaticMesh (bit 24)
    const uint32_t kSpRequiredMorphUsageBits = kSpSkelUsageBit | kSpMorphUsageBit | kSpStaticUsageBit;
    int lods_enabled = 0;
    int lods_already_enabled = 0;
    int comp_lods_enabled = 0;
    int disable_morph_cleared = 0;
    int mi_usage_unlocked = 0;
    int mi_cached_uf_unlocked = 0;
    int base_mats_unlocked = 0;
    int base_cached_uf_unlocked = 0;
    bool has_sample_mi = false;
    std::string sample_mi_name;
    uint32_t sample_uf_before = 0;
    uint32_t sample_uf_after = 0;
    uint32_t sample_ov_before = 0;
    uint32_t sample_ov_after = 0;
    uint32_t sample_cuf_before = 0;
    uint32_t sample_cuf_after = 0;
    bool has_sample_base = false;
    std::string sample_base_name;
    uint32_t sample_base_off = 0;
    uint8_t sample_base_boff = 0;
    uint8_t sample_base_bm = 0;
    uint8_t sample_base_fm = 0;
    uint8_t sample_base_byte_before = 0;
    uint8_t sample_base_byte_after = 0;
    uint32_t sample_base_warn_before = 0;
    CachedSkelMeshLayout sk_lay;
    uint32_t cached_mi_uf_off = UINT32_MAX;
    int32_t mesh_morphs = -1;
    bool morphs_reflected = false;

    auto record_bit_backup_dedup = [&](const UeWeakObjectHandle& ow, uint32_t poff,
                                       uint8_t boff, uint8_t bmask, uint8_t fmask, bool orig_bit) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (morph_mat_bit_backups_.size() >= 1024u) {
            morph_mat_bit_backups_.erase(
                std::remove_if(morph_mat_bit_backups_.begin(), morph_mat_bit_backups_.end(),
                               [&](const SavedMorphMaterialBitBackup& b) { return !refl_.ResolveWeak(b.mat_weak); }),
                morph_mat_bit_backups_.end());
        }
        for (auto& ex : morph_mat_bit_backups_) {
            if (SameWeakIdentityOrPromoted(ex.mat_weak, ow) &&
                ex.prop_off == poff && ex.byte_off == boff && ex.field_mask == fmask) {
                if (ex.mat_weak.serial_number == 0 && ow.serial_number != 0) {
                    ex.mat_weak.serial_number = ow.serial_number;
                }
                return;
            }
        }
        if (morph_mat_bit_backups_.size() < 4096u) {
            morph_mat_bit_backups_.push_back({ow, poff, boff, bmask, fmask, orig_bit});
        }
    };

    uint32_t seh_code = 0;
    const bool seh_ok = InvokeWithSeh([&]() {
    // 1) Enable GPU Skin Cache on USkeletalMesh::LODInfo[*].SkinCacheUsage so UE evaluates
    //    MorphTargets + Skinning inside global FGPUSkinCacheCS and renders via FGPUSkinPassthroughVertexFactory
    //    (FLocalVertexFactory — compiled on ALL vanilla game materials without needing a dedicated morph shader!).
    if (mesh_asset) {
        sk_lay = GetOrBuildSkelMeshLayout(mesh_asset);
        if (sk_lay.lod_arr_off != UINT32_MAX && sk_lay.lod_elem_size > 0 && sk_lay.lod_scu_off != UINT32_MAX) {
            auto* data = ReadAt<uint8_t*>(mesh_asset, sk_lay.lod_arr_off);
            const int32_t num = ReadAt<int32_t>(mesh_asset, sk_lay.lod_arr_off + 8);
            const int32_t max_n = ReadAt<int32_t>(mesh_asset, sk_lay.lod_arr_off + 12);
            if (IsFastUserPtr(data) && num > 0 && num <= 16 && num <= max_n) {
                const UeWeakObjectHandle mesh_weak = refl_.MakeWeak(mesh_asset);
                for (int32_t li = 0; li < num; ++li) {
                    uint8_t* elem = data + static_cast<size_t>(li) * static_cast<size_t>(sk_lay.lod_elem_size);
                    const uint8_t cur_scu = ReadAt<uint8_t>(elem, sk_lay.lod_scu_off);
                    if (cur_scu != kSkinCacheEnabled) {
                        {
                            std::lock_guard<std::mutex> lk(cache_mu_);
                            if (morph_lod_scu_backups_.size() >= 1024u) {
                                morph_lod_scu_backups_.erase(
                                    std::remove_if(morph_lod_scu_backups_.begin(), morph_lod_scu_backups_.end(),
                                                   [&](const SavedLodSkinCacheBackup& b) { return !refl_.ResolveWeak(b.mesh_weak); }),
                                    morph_lod_scu_backups_.end());
                            }
                            bool already = false;
                            for (auto& ex : morph_lod_scu_backups_) {
                                if (SameWeakIdentityOrPromoted(ex.mesh_weak, mesh_weak) && ex.lod_index == li) {
                                    if (ex.mesh_weak.serial_number == 0 && mesh_weak.serial_number != 0) {
                                        ex.mesh_weak.serial_number = mesh_weak.serial_number;
                                    }
                                    already = true;
                                    break;
                                }
                            }
                            if (!already && morph_lod_scu_backups_.size() < 4096u) {
                                morph_lod_scu_backups_.push_back(
                                    {mesh_weak, sk_lay.lod_arr_off, sk_lay.lod_elem_size, sk_lay.lod_scu_off, li, cur_scu});
                            }
                        }
                        WriteAt<uint8_t>(elem, sk_lay.lod_scu_off, kSkinCacheEnabled);
                        ++lods_enabled;
                    } else {
                        ++lods_already_enabled;
                    }
                }
            }
        }
    }

    // 2) Ensure USkinnedMeshComponent::SkinCacheUsage does not disable SkinCache AND
    //    clear USkinnedMeshComponent::bDisableMorphTarget if the game disabled morphs on this component!
    const CachedCompScuLayout comp_lay = GetOrBuildCompMorphLayout(obj);
    {
        const UeWeakObjectHandle comp_weak = refl_.MakeWeak(obj);
        if (comp_lay.scu_arr_off != UINT32_MAX) {
            auto* data = ReadAt<uint8_t*>(obj, comp_lay.scu_arr_off);
            const int32_t num = ReadAt<int32_t>(obj, comp_lay.scu_arr_off + 8);
            const int32_t max_n = ReadAt<int32_t>(obj, comp_lay.scu_arr_off + 12);
            if (IsFastUserPtr(data) && num > 0 && num <= 16 && num <= max_n) {
                for (int32_t li = 0; li < num; ++li) {
                    const uint8_t cur_scu = data[li];
                    if (cur_scu != kSkinCacheEnabled) {
                        {
                            std::lock_guard<std::mutex> lk(cache_mu_);
                            if (morph_comp_scu_backups_.size() >= 1024u) {
                                morph_comp_scu_backups_.erase(
                                    std::remove_if(morph_comp_scu_backups_.begin(), morph_comp_scu_backups_.end(),
                                                   [&](const SavedCompSkinCacheBackup& b) { return !refl_.ResolveWeak(b.comp_weak); }),
                                    morph_comp_scu_backups_.end());
                            }
                            bool already = false;
                            for (auto& ex : morph_comp_scu_backups_) {
                                if (SameWeakIdentityOrPromoted(ex.comp_weak, comp_weak) && ex.lod_index == li) {
                                    if (ex.comp_weak.serial_number == 0 && comp_weak.serial_number != 0) {
                                        ex.comp_weak.serial_number = comp_weak.serial_number;
                                    }
                                    already = true;
                                    break;
                                }
                            }
                            if (!already && morph_comp_scu_backups_.size() < 4096u) {
                                morph_comp_scu_backups_.push_back({comp_weak, comp_lay.scu_arr_off, li, cur_scu});
                            }
                        }
                        data[li] = kSkinCacheEnabled;
                        ++comp_lods_enabled;
                    }
                }
            }
        }
        if (comp_lay.disable_morph_off != UINT32_MAX) {
            const BoolBitSpec dm_spec{
                comp_lay.disable_morph_bool.byte_off,
                comp_lay.disable_morph_bool.byte_mask,
                comp_lay.disable_morph_bool.field_mask};
            if (ReadBoolBitSpec(obj, comp_lay.disable_morph_off, dm_spec)) {
                record_bit_backup_dedup(
                    comp_weak, comp_lay.disable_morph_off,
                    dm_spec.byte_off, dm_spec.byte_mask, dm_spec.field_mask, true);
                WriteBoolBitSpec(obj, comp_lay.disable_morph_off, dm_spec, false);
                ++disable_morph_cleared;
            }
        }
    }

    // 3) Collect all live slot materials & their Parent chains BEFORE mutating any UsageFlags.
    //    Fast direct-memory path (0 ProcessEvents!) reads UMeshComponent::OverrideMaterials + USkeletalMesh::Materials
    //    directly when both are reflected (eliminates 32 ProcessEvents on 31-slot characters on first bind!).
    std::vector<void*> slot_mats;
    bool collected_direct = false;
    if (mesh_asset && sk_lay.mats_arr_off != UINT32_MAX &&
        sk_lay.mats_elem_size > 0 && sk_lay.mats_iface_off != UINT32_MAX &&
        (comp_lay.override_mats_arr_off != UINT32_MAX || !refl_.Symbols().process_event)) {
        const auto* mesh_data = ReadAt<const uint8_t*>(mesh_asset, sk_lay.mats_arr_off);
        const int32_t mesh_num = ReadAt<int32_t>(mesh_asset, sk_lay.mats_arr_off + 8);
        const int32_t mesh_max = ReadAt<int32_t>(mesh_asset, sk_lay.mats_arr_off + 12);
        const bool mesh_ok = (mesh_num >= 0 && mesh_num <= 64 && mesh_num <= mesh_max &&
                              (mesh_num == 0 || IsFastUserPtr(mesh_data)));

        const uint8_t* ov_data = nullptr;
        int32_t ov_num = 0;
        bool ov_ok = true;
        if (comp_lay.override_mats_arr_off != UINT32_MAX) {
            ov_data = ReadAt<const uint8_t*>(obj, comp_lay.override_mats_arr_off);
            ov_num = ReadAt<int32_t>(obj, comp_lay.override_mats_arr_off + 8);
            const int32_t ov_max = ReadAt<int32_t>(obj, comp_lay.override_mats_arr_off + 12);
            ov_ok = (ov_num >= 0 && ov_num <= 64 && ov_num <= ov_max &&
                     (ov_num == 0 || IsFastUserPtr(ov_data)));
        }

        if (mesh_ok && ov_ok) {
            const int32_t lim = std::min<int32_t>(std::max<int32_t>(mesh_num, ov_num), 64);
            if (lim > 0) {
                slot_mats.reserve(static_cast<size_t>(lim));
                for (int32_t i = 0; i < lim; ++i) {
                    void* mat = nullptr;
                    if (i < ov_num && ov_data) {
                        void* ov = ReadAt<void*>(ov_data, static_cast<size_t>(i) * sizeof(void*));
                        if (IsFastUserPtr(ov) && refl_.IsObjectAlive(ov)) mat = ov;
                    }
                    if (!mat && i < mesh_num && mesh_data) {
                        void* mm = ReadAt<void*>(
                            mesh_data + static_cast<size_t>(i) * static_cast<size_t>(sk_lay.mats_elem_size),
                            sk_lay.mats_iface_off);
                        if (IsFastUserPtr(mm) && refl_.IsObjectAlive(mm)) mat = mm;
                    }
                    if (mat) slot_mats.push_back(mat);
                }
                collected_direct = !slot_mats.empty();
            }
        }
    }
    if (!collected_direct) {
        int32_t num_mats = 0;
        if (refl_.Symbols().process_event &&
            InvokeReflectedFunction(
                obj, "GetNumMaterials", nullptr,
                [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (p.is_return_param) {
                            num_mats = static_cast<int32_t>(Ue54ReflectionReader::ReadIntParam(buf, p));
                            break;
                        }
                    }
                }) && num_mats > 0) {
            const int32_t lim = std::min<int32_t>(num_mats, 64);
            slot_mats.reserve(static_cast<size_t>(lim));
            for (int32_t i = 0; i < lim; ++i) {
                if (void* mat = GetMaterialSlotObject(obj, i)) {
                    slot_mats.push_back(mat);
                }
            }
        }
    }

    struct ChainNode {
        void* obj = nullptr;
        CachedMiClassLayout lay;
    };
    struct MaterialChainRecord {
        std::vector<ChainNode> nodes;
        uint32_t inherited_uf = 0u;
        uint32_t root_mi_bpo_uf = 0u;
    };
    std::vector<MaterialChainRecord> all_chains;
    all_chains.reserve(slot_mats.size());
    for (void* root_slot_mat : slot_mats) {
        MaterialChainRecord rec;
        rec.nodes.reserve(6);
        void* cur = root_slot_mat;
        for (int hop = 0; cur && hop < 10 && IsFastUserPtr(cur) && refl_.IsObjectAlive(cur); ++hop) {
            CachedMiClassLayout lay;
            if (!GetOrBuildMiClassLayout(cur, lay)) break;
            if (lay.bpo_off != UINT32_MAX && lay.bpo_usage_flags_off != UINT32_MAX) {
                const uint32_t uf = ReadAt<uint32_t>(cur, lay.bpo_off + lay.bpo_usage_flags_off);
                rec.inherited_uf |= uf;
                if (uf != 0u) rec.root_mi_bpo_uf = uf;
            }
            const uint32_t next_parent_off = lay.parent_off;
            rec.nodes.push_back({cur, std::move(lay)});
            if (next_parent_off != UINT32_MAX) {
                void* next_p = ReadAt<void*>(cur, next_parent_off);
                if (IsFastUserPtr(next_p) && next_p != cur && refl_.IsObjectAlive(next_p)) {
                    cur = next_p;
                    continue;
                }
            }
            break;
        }
        if (!rec.nodes.empty()) all_chains.push_back(std::move(rec));
    }

    // 3.0) One-time multi-instance discovery of Silver Palace's non-UPROPERTY cached UMaterialInstance::UsageFlags
    //      (plus optional read-verified cross-check on base UMaterial if >=2 distinct bitmasks agree!)
    uint32_t cached_mi_uf_win = 0;
    bool need_probe_mi = false;
    uint32_t cached_mat_uf_off = UINT32_MAX;
    bool need_probe_mat = false;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        cached_mi_uf_off = mi_cached_usage_flags_off_;
        cached_mi_uf_win = mi_cached_usage_flags_window_;
        need_probe_mi = !mi_cached_usage_flags_probed_;
        cached_mat_uf_off = mat_cached_usage_flags_off_;
        need_probe_mat = !mat_cached_usage_flags_probed_;
    }

    if (need_probe_mi && !all_chains.empty()) {
        struct MiProbeSample {
            void* obj = nullptr;
            const CachedMiClassLayout* lay = nullptr;
            uint32_t bpo_uf = 0u;
            uint32_t eff_uf = 0u;
            uint32_t chain_union_uf = 0u;
        };
        std::vector<MiProbeSample> samples;
        std::unordered_set<void*> seen_mi;
        std::unordered_set<uint32_t> distinct_bpo_ufs;
        const CachedMiClassLayout* ref_lay = nullptr;

        auto compute_base_mat_uf = [&](const ChainNode& base_nd) -> uint32_t {
            uint32_t uf = 0u;
            bool any_reflected = false;
            if (base_nd.lay.used_with_skel_off != UINT32_MAX) {
                any_reflected = true;
                const auto& b = base_nd.lay.used_with_skel_bool;
                if ((ReadAt<uint8_t>(base_nd.obj, base_nd.lay.used_with_skel_off + b.byte_off) & b.field_mask) != 0u) {
                    uf |= kSpSkelUsageBit;
                }
            }
            if (base_nd.lay.used_with_morph_off != UINT32_MAX) {
                any_reflected = true;
                const auto& b = base_nd.lay.used_with_morph_bool;
                if ((ReadAt<uint8_t>(base_nd.obj, base_nd.lay.used_with_morph_off + b.byte_off) & b.field_mask) != 0u) {
                    uf |= kSpMorphUsageBit;
                }
            }
            if (base_nd.lay.used_with_static_off != UINT32_MAX) {
                any_reflected = true;
                const auto& b = base_nd.lay.used_with_static_bool;
                if ((ReadAt<uint8_t>(base_nd.obj, base_nd.lay.used_with_static_off + b.byte_off) & b.field_mask) != 0u) {
                    uf |= kSpStaticUsageBit;
                }
            }
            if (!any_reflected || uf == 0u) {
                return kSpSkelUsageBit | kSpStaticUsageBit;
            }
            return uf;
        };

        for (const auto& ch : all_chains) {
            // Walk top-down from base UMaterial -> root MIT -> ... -> leaf MI using Silver Palace's exact
            // UMaterialInstance::UpdateOverridableBaseProperties() inheritance rule:
            //   eff_uf = (parent_eff_uf & ~ov_mask) | (bpo_uf & ov_mask)
            uint32_t cur_eff_uf = 0u;
            const auto& back_nd = ch.nodes.back();
            if (back_nd.lay.bpo_off == UINT32_MAX) {
                cur_eff_uf = compute_base_mat_uf(back_nd);
                if (back_nd.lay.used_with_static_off == UINT32_MAX && (ch.inherited_uf & kSpStaticUsageBit) != 0u) {
                    cur_eff_uf |= kSpStaticUsageBit;
                }
            } else {
                cur_eff_uf = ch.root_mi_bpo_uf ? ch.root_mi_bpo_uf : (kSpSkelUsageBit | kSpStaticUsageBit);
            }
            const uint32_t chain_union_uf = ch.inherited_uf | cur_eff_uf;

            for (size_t ri = ch.nodes.size(); ri > 0u; --ri) {
                const auto& nd = ch.nodes[ri - 1u];
                if (nd.lay.bpo_off == UINT32_MAX || nd.lay.bpo_usage_flags_off == UINT32_MAX) continue;
                const uint32_t bpo_uf = ReadAt<uint32_t>(nd.obj, nd.lay.bpo_off + nd.lay.bpo_usage_flags_off);
                uint32_t ov_mask = 0u;
                if (nd.lay.bpo_ov_usage_off != UINT32_MAX && nd.lay.bpo_ov_usage_esz == 4) {
                    ov_mask = ReadAt<uint32_t>(nd.obj, nd.lay.bpo_off + nd.lay.bpo_ov_usage_off);
                }
                cur_eff_uf = (cur_eff_uf & ~ov_mask) | (bpo_uf & ov_mask);

                if (!seen_mi.insert(nd.obj).second) continue;
                {
                    std::lock_guard<std::mutex> lk(cache_mu_);
                    if (auto pit = morph_compat_patched_mats_.find(nd.obj); pit != morph_compat_patched_mats_.end()) {
                        if (refl_.ResolveWeak(pit->second) == nd.obj) continue;
                    }
                }
                if (cur_eff_uf == 0u && bpo_uf == 0u) continue;
                if (!ref_lay) ref_lay = &nd.lay;
                if (bpo_uf != 0u) distinct_bpo_ufs.insert(bpo_uf);
                samples.push_back({nd.obj, &nd.lay, bpo_uf, cur_eff_uf, chain_union_uf});
            }
        }

        if (!samples.empty() && ref_lay) {
            constexpr uint32_t kValidUsageBitsMask = 0x03FFFFFFu; // Silver Palace EMaterialUsage bits 0..25
            auto is_excluded_off = [&](uint32_t off) -> bool {
                const uint32_t bpo_end =
                    ref_lay->bpo_off + (ref_lay->bpo_size > 0 ? ref_lay->bpo_size : 0x30u);
                if (off >= ref_lay->bpo_off && off < bpo_end) return true;
                if (ref_lay->parent_off != UINT32_MAX && off >= ref_lay->parent_off && off < ref_lay->parent_off + 8u) {
                    return true;
                }
                auto in_arr = [&](const MiParamArrayLayout& al) {
                    return al.valid && off >= al.arr_off && off < al.arr_off + 16u;
                };
                if (in_arr(ref_lay->scalars) || in_arr(ref_lay->vectors) || in_arr(ref_lay->textures)) return true;
                if (ref_lay->scalar_arr_off != UINT32_MAX &&
                    off >= ref_lay->scalar_arr_off && off < ref_lay->scalar_arr_off + 16u) {
                    return true;
                }
                return false;
            };

            auto scan_window = [&](uint32_t w_start, uint32_t w_end) -> std::vector<uint32_t> {
                std::vector<uint32_t> hits;
                if (w_start >= w_end || w_end - w_start < 4u) return hits;
                const uint32_t aligned_start = (w_start + 3u) & ~3u;
                for (uint32_t off = aligned_start; off + 4u <= w_end; off += 4u) {
                    if (is_excluded_off(off)) continue;
                    bool all_ok = true;
                    int exact_matches = 0;
                    int multi_bit_matches = 0;
                    for (const auto& s : samples) {
                        uint32_t v = 0u;
                        if (!SafeReadMemRaw(static_cast<const uint8_t*>(s.obj) + off, &v, sizeof(v))) {
                            all_ok = false;
                            break;
                        }
                        if (v == 0u || (v & ~kValidUsageBitsMask) != 0u) {
                            all_ok = false;
                            break;
                        }
                        const bool exact_eff = (s.eff_uf != 0u && v == s.eff_uf);
                        const bool exact_bpo = (s.bpo_uf != 0u && v == s.bpo_uf);
                        const bool superset_in_chain =
                            (s.eff_uf != 0u && (v & s.eff_uf) == s.eff_uf && (v & ~s.chain_union_uf) == 0u);
                        if (!exact_eff && !exact_bpo && !superset_in_chain) {
                            all_ok = false;
                            break;
                        }
                        ++exact_matches;
                        if ((v & (v - 1u)) != 0u) ++multi_bit_matches;
                    }
                    if (all_ok && exact_matches > 0 && multi_bit_matches > 0) {
                        hits.push_back(off);
                    }
                }
                return hits;
            };

            // Window 1: UE 5.4 MaterialInstance.h:578-616 cached base overrides gap (bOverrideSubsurfaceProfile..ScalarParameterValues)
            std::vector<uint32_t> w1_hits;
            uint32_t w1_start = 0, w1_end = 0;
            if (ref_lay->ov_ssp_off != UINT32_MAX && ref_lay->scalar_arr_off != UINT32_MAX &&
                ref_lay->scalar_arr_off > ref_lay->ov_ssp_off + 4u) {
                w1_start = (ref_lay->ov_ssp_off + 4u) & ~3u;
                w1_end = ref_lay->scalar_arr_off;
                w1_hits = scan_window(w1_start, w1_end);
            }
            // Window 2: UE 5.4 MaterialInstance.h:652-687 post-BasePropertyOverrides gap (BasePropertyOverrides+size..StaticParametersRuntime)
            std::vector<uint32_t> w2_hits;
            uint32_t w2_start = 0, w2_end = 0;
            if (ref_lay->bpo_off != UINT32_MAX && ref_lay->bpo_size > 0 &&
                ref_lay->static_params_off != UINT32_MAX &&
                ref_lay->static_params_off > ref_lay->bpo_off + ref_lay->bpo_size) {
                w2_start = (ref_lay->bpo_off + ref_lay->bpo_size + 3u) & ~3u;
                w2_end = ref_lay->static_params_off;
                w2_hits = scan_window(w2_start, w2_end);
            }
            // Window 3: Bounded full UMaterialInstance fallback (strictly requires >=2 distinct UsageFlags values OR unique high-bit mask!)
            std::vector<uint32_t> w3_hits;
            uint32_t w3_end = 0;
            if (w1_hits.empty() && w2_hits.empty()) {
                const uint32_t est_end = std::max<uint32_t>(
                    ref_lay->class_props_size,
                    ref_lay->bpo_off + (ref_lay->bpo_size > 0 ? ref_lay->bpo_size : 0x30u) + 0x100u);
                w3_end = std::min<uint32_t>(est_end, 0x600u);
                w3_hits = scan_window(0x30u, w3_end);
            }

            uint32_t chosen_off = UINT32_MAX;
            uint32_t chosen_win = 0;
            // Require >=2 corroborated MI samples (or >=2 distinct UsageFlags masks) before trusting a
            // non-UPROPERTY heuristic offset so a single-sample coincidence never corrupts MI memory on a patch!
            const bool corroborated = (samples.size() >= 2u || distinct_bpo_ufs.size() >= 2u);
            if (corroborated && (w1_hits.size() == 1u || (!w1_hits.empty() && distinct_bpo_ufs.size() >= 2u))) {
                chosen_off = w1_hits.front();
                chosen_win = 1u;
            } else if (corroborated && (w2_hits.size() == 1u || (!w2_hits.empty() && distinct_bpo_ufs.size() >= 2u))) {
                chosen_off = w2_hits.front();
                chosen_win = 2u;
            } else if (w3_hits.size() == 1u && distinct_bpo_ufs.size() >= 2u) {
                chosen_off = w3_hits.front();
                chosen_win = 3u;
            }

            bool log_diag = false;
            {
                std::lock_guard<std::mutex> lk(cache_mu_);
                mi_cached_usage_flags_probed_ = true;
                if (chosen_off != UINT32_MAX) {
                    if (mi_cached_usage_flags_off_ == UINT32_MAX) {
                        morph_compat_patched_mats_.clear();
                    }
                    mi_cached_usage_flags_off_ = chosen_off;
                    mi_cached_usage_flags_window_ = chosen_win;
                }
                cached_mi_uf_off = mi_cached_usage_flags_off_;
                cached_mi_uf_win = mi_cached_usage_flags_window_;
                if (!mi_cached_usage_diag_logged_) {
                    mi_cached_usage_diag_logged_ = true;
                    log_diag = true;
                }
            }
            if (log_diag) {
                std::string win1_dump;
                if (chosen_off == UINT32_MAX && w1_end > w1_start && (w1_end - w1_start) <= 128u) {
                    const auto& s0 = samples.front();
                    for (uint32_t off = w1_start; off + 4u <= w1_end; off += 4u) {
                        uint32_t wv = 0u;
                        if (!SafeReadMemRaw(static_cast<const uint8_t*>(s0.obj) + off, &wv, 4u)) break;
                        char tmp[32];
                        std::snprintf(tmp, sizeof(tmp), "%s0x%X:%08X", win1_dump.empty() ? "" : " ", off, wv);
                        win1_dump += tmp;
                    }
                }
                SpfLogger::Instance().Log(
                    LogLevel::Info, "MORPH",
                    "Probed UMaterialInstance CachedUsageFlags: off=0x%X win=%u samples=%zu distinct_uf=%zu bpo=0x%X(sz=0x%X) ov_ssp=0x%X scalar=0x%X static_p=0x%X cls_sz=0x%X hits=(w1:%zu w2:%zu w3:%zu)%s%s",
                    cached_mi_uf_off, cached_mi_uf_win, samples.size(), distinct_bpo_ufs.size(),
                    ref_lay->bpo_off, ref_lay->bpo_size, ref_lay->ov_ssp_off, ref_lay->scalar_arr_off,
                    ref_lay->static_params_off, ref_lay->class_props_size,
                    w1_hits.size(), w2_hits.size(), w3_hits.size(),
                    win1_dump.empty() ? "" : " win1_hex=[",
                    win1_dump.empty() ? "" : (win1_dump + "]").c_str());
            }
        }
    }

    // 3.0b) Read-verified cross-check on base UMaterial (ONLY accepts if >=2 distinct UsageFlags values agree!)
    if (need_probe_mat && !all_chains.empty()) {
        struct BaseMatSample {
            void* obj = nullptr;
            const CachedMiClassLayout* lay = nullptr;
            uint32_t expected_uf = 0u;
        };
        std::vector<BaseMatSample> mat_samples;
        std::unordered_set<void*> seen_base;
        std::unordered_set<uint32_t> distinct_mat_ufs;
        const CachedMiClassLayout* ref_mat_lay = nullptr;
        for (const auto& ch : all_chains) {
            if (ch.nodes.size() < 2u) continue;
            const auto& base_nd = ch.nodes.back();
            const auto& child_nd = ch.nodes[ch.nodes.size() - 2u];
            if (base_nd.lay.bpo_off != UINT32_MAX || base_nd.lay.used_with_morph_off == UINT32_MAX) {
                continue;
            }
            if (child_nd.lay.bpo_off == UINT32_MAX || child_nd.lay.bpo_usage_flags_off == UINT32_MAX) {
                continue;
            }
            if (!seen_base.insert(base_nd.obj).second) continue;
            const uint32_t child_uf = ReadAt<uint32_t>(child_nd.obj, child_nd.lay.bpo_off + child_nd.lay.bpo_usage_flags_off);
            if (child_uf == 0u || (child_uf & (child_uf - 1u)) == 0u) continue;
            if (!ref_mat_lay) ref_mat_lay = &base_nd.lay;
            distinct_mat_ufs.insert(child_uf);
            mat_samples.push_back({base_nd.obj, &base_nd.lay, child_uf});
        }
        if (mat_samples.size() >= 2u && distinct_mat_ufs.size() >= 2u && ref_mat_lay) {
            const uint32_t scan_end = std::min<uint32_t>(
                std::max<uint32_t>(ref_mat_lay->class_props_size, ref_mat_lay->used_with_morph_off + 0x200u),
                0x800u);
            std::vector<uint32_t> mat_hits;
            for (uint32_t off = 0x30u; off + 4u <= scan_end; off += 4u) {
                if (ref_mat_lay->usage_warn_off != UINT32_MAX && off == ref_mat_lay->usage_warn_off) continue;
                bool all_ok = true;
                for (const auto& ms : mat_samples) {
                    uint32_t v = 0u;
                    if (!SafeReadMemRaw(static_cast<const uint8_t*>(ms.obj) + off, &v, 4u) || v != ms.expected_uf) {
                        all_ok = false;
                        break;
                    }
                }
                if (all_ok) mat_hits.push_back(off);
            }
            std::lock_guard<std::mutex> lk(cache_mu_);
            mat_cached_usage_flags_probed_ = true;
            if (mat_hits.size() == 1u) {
                mat_cached_usage_flags_off_ = mat_hits.front();
                cached_mat_uf_off = mat_cached_usage_flags_off_;
                SpfLogger::Instance().Log(
                    LogLevel::Info, "MORPH",
                    "Probed UMaterial CachedUsageFlags: off=0x%X (verified across %zu base mats, %zu distinct masks)",
                    cached_mat_uf_off, mat_samples.size(), distinct_mat_ufs.size());
            }
        }
    }

    // 3.1) Unlock MorphTarget usage across EVERY collected material chain:
    //      - Silver Palace BasePropertyOverrides.UsageFlags & non-zero bOverride_UsageFlags
    //      - Silver Palace non-UPROPERTY cached UMaterialInstance::UsageFlags (UpdateOverridableBaseProperties)
    //      - Stock UE 5.4 root UMaterial::bUsedWithMorphTargets bitfield + clear UsageFlagWarnings bit 5
    auto unlock_cached_bool_bit = [&](void* target_obj, const UeWeakObjectHandle& obj_weak,
                                      uint32_t prop_off, const CachedBoolBit& spec,
                                      uint8_t* out_before = nullptr, uint8_t* out_after = nullptr) -> bool {
        uint8_t before_val = 0u;
        if (!SafeReadMemRaw(static_cast<const uint8_t*>(target_obj) + prop_off + spec.byte_off, &before_val, 1u)) {
            return false;
        }
        if (out_before) *out_before = before_val;
        const bool cur_bit = (before_val & spec.field_mask) != 0u;
        if (cur_bit) {
            if (out_after) *out_after = before_val;
            return false;
        }
        record_bit_backup_dedup(obj_weak, prop_off, spec.byte_off, spec.byte_mask, spec.field_mask, false);
        WriteBoolBitSpec(target_obj, prop_off, {spec.byte_off, spec.byte_mask, spec.field_mask}, true);
        uint8_t after_val = before_val;
        SafeReadMemRaw(static_cast<const uint8_t*>(target_obj) + prop_off + spec.byte_off, &after_val, 1u);
        if (out_after) *out_after = after_val;
        return true;
    };

    for (const auto& ch : all_chains) {
        const uint32_t full_required_uf = ch.inherited_uf | kSpRequiredMorphUsageBits;
        for (const auto& node : ch.nodes) {
            {
                std::lock_guard<std::mutex> lk(cache_mu_);
                if (auto it = morph_compat_patched_mats_.find(node.obj); it != morph_compat_patched_mats_.end()) {
                    if (refl_.ResolveWeak(it->second) == node.obj) continue;
                }
            }
            const CachedMiClassLayout* lay = &node.lay;
            const UeWeakObjectHandle mat_weak = refl_.MakeWeak(node.obj);

            auto record_u32_backup_dedup = [&](const UeWeakObjectHandle& mw, uint32_t foff, uint32_t orig_v) {
                std::lock_guard<std::mutex> lk(cache_mu_);
                if (morph_mat_u32_backups_.size() >= 2048u) {
                    morph_mat_u32_backups_.erase(
                        std::remove_if(morph_mat_u32_backups_.begin(), morph_mat_u32_backups_.end(),
                                       [&](const SavedMorphMaterialU32Backup& b) { return !refl_.ResolveWeak(b.mat_weak); }),
                        morph_mat_u32_backups_.end());
                }
                for (auto& b : morph_mat_u32_backups_) {
                    if (SameWeakIdentityOrPromoted(b.mat_weak, mw) && b.field_off == foff &&
                        refl_.ResolveWeak(b.mat_weak) == mw.expected_ptr) {
                        if (b.mat_weak.serial_number == 0 && mw.serial_number != 0) {
                            b.mat_weak.serial_number = mw.serial_number;
                        }
                        return; // Already backed up original pre-SPF value!
                    }
                }
                if (morph_mat_u32_backups_.size() < 4096u) {
                    morph_mat_u32_backups_.push_back({mw, foff, orig_v});
                }
            };

            // 3A) Silver Palace per-MI BasePropertyOverrides.UsageFlags & bOverride_UsageFlags + non-UPROPERTY CachedUsageFlags
            if (lay->bpo_off != UINT32_MAX) {
                uint32_t uf_before = 0u, uf_after = 0u;
                uint32_t ov_before = 0u, ov_after = 0u;
                uint32_t cuf_before = 0u, cuf_after = 0u;
                bool uf_modified = false;
                if (lay->bpo_usage_flags_off != UINT32_MAX) {
                    const uint32_t field_off = lay->bpo_off + lay->bpo_usage_flags_off;
                    uf_before = ReadAt<uint32_t>(node.obj, field_off);
                    uf_after = uf_before | full_required_uf;
                    if (uf_before != uf_after) {
                        record_u32_backup_dedup(mat_weak, field_off, uf_before);
                        SafeAtomicPatchU32Raw(static_cast<uint8_t*>(node.obj) + field_off, 0u, full_required_uf);
                        ++mi_usage_unlocked;
                        uf_modified = true;
                    }
                }
                if (lay->bpo_ov_usage_off != UINT32_MAX && lay->bpo_ov_usage_esz == 4) {
                    const uint32_t field_off = lay->bpo_off + lay->bpo_ov_usage_off;
                    ov_before = ReadAt<uint32_t>(node.obj, field_off);
                    ov_after = ov_before;
                    // CRITICAL: Official Silver Palace MIs (MIT_Skin, MIT_Face, MI_RosyDefault_C_Skin01_A)
                    // have bOverride_UsageFlags == 0. Never flip 0 -> 0x20 on child MIs; only include bit 5
                    // when an MI already has non-zero bOverride_UsageFlags!
                    if (ov_before != 0u && (ov_before & kSpMorphUsageBit) == 0u) {
                        ov_after = ov_before | kSpMorphUsageBit;
                        record_u32_backup_dedup(mat_weak, field_off, ov_before);
                        SafeAtomicPatchU32Raw(static_cast<uint8_t*>(node.obj) + field_off, 0u, kSpMorphUsageBit);
                    }
                }
                if (cached_mi_uf_off != UINT32_MAX &&
                    SafeReadMemRaw(static_cast<const uint8_t*>(node.obj) + cached_mi_uf_off, &cuf_before, sizeof(cuf_before))) {
                    cuf_after = cuf_before | full_required_uf;
                    if (cuf_before != cuf_after) {
                        record_u32_backup_dedup(mat_weak, cached_mi_uf_off, cuf_before);
                        SafeAtomicPatchU32Raw(static_cast<uint8_t*>(node.obj) + cached_mi_uf_off, 0u, full_required_uf);
                        ++mi_cached_uf_unlocked;
                        uf_modified = true;
                    }
                }
                if (uf_modified && !has_sample_mi) {
                    has_sample_mi = true;
                    sample_mi_name = refl_.GetObjectName(node.obj);
                    sample_uf_before = uf_before;
                    sample_uf_after = uf_after;
                    sample_ov_before = ov_before;
                    sample_ov_after = ov_after;
                    sample_cuf_before = cuf_before;
                    sample_cuf_after = cuf_after;
                }
            }

            // 3B) Stock UE 5.4 root UMaterial::bUsedWithMorphTargets bitfield + UsageFlagWarnings clear
            if (lay->used_with_morph_off != UINT32_MAX) {
                uint8_t bb = 0, ba = 0;
                const bool bit_changed = unlock_cached_bool_bit(
                    node.obj, mat_weak, lay->used_with_morph_off, lay->used_with_morph_bool, &bb, &ba);
                if (bit_changed) ++base_mats_unlocked;

                uint32_t warn_before = 0u;
                if (lay->usage_warn_off != UINT32_MAX) {
                    warn_before = ReadAt<uint32_t>(node.obj, lay->usage_warn_off);
                    if ((warn_before & kSpMorphUsageBit) != 0u) {
                        record_u32_backup_dedup(mat_weak, lay->usage_warn_off, warn_before);
                        SafeAtomicPatchU32Raw(static_cast<uint8_t*>(node.obj) + lay->usage_warn_off, kSpMorphUsageBit, 0u);
                    }
                }
                if (cached_mat_uf_off != UINT32_MAX) {
                    uint32_t mcuf_before = 0u;
                    if (SafeReadMemRaw(static_cast<const uint8_t*>(node.obj) + cached_mat_uf_off, &mcuf_before, 4u)) {
                        const uint32_t mcuf_after = mcuf_before | full_required_uf;
                        if (mcuf_before != mcuf_after) {
                            record_u32_backup_dedup(mat_weak, cached_mat_uf_off, mcuf_before);
                            SafeAtomicPatchU32Raw(static_cast<uint8_t*>(node.obj) + cached_mat_uf_off, 0u, full_required_uf);
                            ++base_cached_uf_unlocked;
                        }
                    }
                }
                if (bit_changed && !has_sample_base) {
                    has_sample_base = true;
                    sample_base_name = refl_.GetObjectName(node.obj);
                    sample_base_off = lay->used_with_morph_off;
                    sample_base_boff = lay->used_with_morph_bool.byte_off;
                    sample_base_bm = lay->used_with_morph_bool.byte_mask;
                    sample_base_fm = lay->used_with_morph_bool.field_mask;
                    sample_base_byte_before = bb;
                    sample_base_byte_after = ba;
                    sample_base_warn_before = warn_before;
                }
            }

            {
                std::lock_guard<std::mutex> lk(cache_mu_);
                if (morph_compat_patched_mats_.size() >= 4096u) {
                    for (auto mit = morph_compat_patched_mats_.begin(); mit != morph_compat_patched_mats_.end(); ) {
                        if (!refl_.ResolveWeak(mit->second)) mit = morph_compat_patched_mats_.erase(mit);
                        else ++mit;
                    }
                    if (morph_compat_patched_mats_.size() >= 4096u) EvictHalfMap(morph_compat_patched_mats_);
                }
                morph_compat_patched_mats_[node.obj] = mat_weak;
            }
        }
    }

    // 4) Pre-warm O(1) USkeletalMesh::MorphTargets FName cache (zero GNames scan on subsequent morph writes!)
    if (mesh_asset) {
        ResolveMorphTargetFName(mesh_asset, "", &mesh_morphs, nullptr, &morphs_reflected);
    }
    }, &seh_code);
    if (!seh_ok) {
        if (morph_compat_faults_.fetch_add(1u, std::memory_order_acq_rel) + 1u >= 3u) {
            morph_compat_tripped_.store(true, std::memory_order_release);
        }
        SpfLogger::Instance().Log(
            LogLevel::Error, "SEH",
            "EnsureMorphTargetCompatibleOnComponent faulted (exc=0x%08X tripped=%d)",
            seh_code, morph_compat_tripped_.load(std::memory_order_relaxed) ? 1 : 0);
        return;
    }

    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        bool evicted_any = false;
        if (morph_compat_ready_comps_.size() >= 2048u) {
            EvictHalfMap(morph_compat_ready_comps_);
            evicted_any = true;
        }
        morph_compat_ready_comps_[comp] = {refl_.MakeWeak(obj), refl_.MakeWeak(ready_key)};
        if (evicted_any) RebuildMorphCompatBloomLocked();
        else AddMorphCompatBloomLocked(comp);
    }

    if (lods_enabled > 0 || comp_lods_enabled > 0 || disable_morph_cleared > 0 ||
        mi_usage_unlocked > 0 || mi_cached_uf_unlocked > 0 || base_mats_unlocked > 0 || base_cached_uf_unlocked > 0) {
        SpfLogger::Instance().Log(
            LogLevel::Info, "MORPH",
            "Auto-enabled vanilla-material MorphTarget compat on comp=0x%llX (%s): SkinCacheLODs=%d (already=%d) CompSCU=%d DisableMorphCleared=%d MeshMorphs=%d MiUsageUnlocked=%d CachedUF=%d@0x%X BaseMats=%d(cuf=%d) SampleMI=%s(bpo=0x%X->0x%X ov=0x%X->0x%X cuf=0x%X->0x%X) BaseBit=%s(off=0x%X+%u bm=0x%02X fm=0x%02X 0x%02X->0x%02X warn=0x%X)",
            static_cast<unsigned long long>(comp),
            mesh_asset ? refl_.GetObjectName(mesh_asset).c_str() : "?",
            lods_enabled, lods_already_enabled, comp_lods_enabled, disable_morph_cleared,
            mesh_morphs, mi_usage_unlocked, mi_cached_uf_unlocked, cached_mi_uf_off,
            base_mats_unlocked, base_cached_uf_unlocked,
            has_sample_mi ? sample_mi_name.c_str() : "none",
            sample_uf_before, sample_uf_after, sample_ov_before, sample_ov_after,
            sample_cuf_before, sample_cuf_after,
            has_sample_base ? sample_base_name.c_str() : "none",
            sample_base_off, static_cast<unsigned>(sample_base_boff),
            static_cast<unsigned>(sample_base_bm), static_cast<unsigned>(sample_base_fm),
            static_cast<unsigned>(sample_base_byte_before), static_cast<unsigned>(sample_base_byte_after),
            sample_base_warn_before);
    }
    if (mesh_asset && lods_enabled == 0 && lods_already_enabled == 0) {
        SpfLogger::Instance().Log(
            LogLevel::Warn, "MORPH",
            "MorphTarget SkinCache LODInfo patch skipped on comp=0x%llX (%s): lod_arr_off=0x%X esz=%d scu_off=0x%X",
            static_cast<unsigned long long>(comp),
            refl_.GetObjectName(mesh_asset).c_str(),
            sk_lay.lod_arr_off, sk_lay.lod_elem_size, sk_lay.lod_scu_off);
    }
}

void SpfUe54LiveBridge::EnsureMorphTargetCompatibleOnSingleMat(UeComponentHandle comp, void* mat_obj) {
    if (comp == 0 || !mat_obj || !refl_.IsObjectAlive(mat_obj)) return;
    if (morph_compat_tripped_.load(std::memory_order_acquire)) return;

    uint32_t cached_mi_uf_off = UINT32_MAX;
    uint32_t cached_mat_uf_off = UINT32_MAX;
    bool mi_probed = false;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        mi_probed = mi_cached_usage_flags_probed_;
        cached_mi_uf_off = mi_cached_usage_flags_off_;
        cached_mat_uf_off = mat_cached_usage_flags_off_;
    }
    if (!mi_probed) {
        EnsureMorphTargetCompatibleOnComponent(comp, true);
        return;
    }

    constexpr uint32_t kSpSkelUsageBit = 0x01u;
    uint32_t morph_usage_bit = 0x20u;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (profile_morph_usage_bit_override_ != 0u) morph_usage_bit = profile_morph_usage_bit_override_;
    }
    const uint32_t kSpMorphUsageBit = morph_usage_bit;
    constexpr uint32_t kSpStaticUsageBit = 0x01000000u;
    const uint32_t kSpRequiredMorphUsageBits = kSpSkelUsageBit | kSpMorphUsageBit | kSpStaticUsageBit;

    struct SingleNode {
        void* obj = nullptr;
        CachedMiClassLayout lay;
    };
    uint32_t seh_code = 0;
    const bool seh_ok = InvokeWithSeh([&]() {
    std::vector<SingleNode> nodes;
    uint32_t inherited_uf = 0u;
    void* cur = mat_obj;
    for (int depth = 0; cur && depth < 8; ++depth) {
        if (!IsFastUserPtr(cur) || !refl_.IsObjectAlive(cur)) break;
        CachedMiClassLayout lay;
        if (!GetOrBuildMiClassLayout(cur, lay)) break;
        if (lay.bpo_off != UINT32_MAX && lay.bpo_usage_flags_off != UINT32_MAX) {
            const uint32_t uf = ReadAt<uint32_t>(cur, lay.bpo_off + lay.bpo_usage_flags_off);
            if (uf != 0u && inherited_uf == 0u) inherited_uf = uf;
        }
        void* next_parent = nullptr;
        if (lay.parent_off != UINT32_MAX) {
            void* p = ReadAt<void*>(cur, lay.parent_off);
            if (IsFastUserPtr(p) && p != cur && refl_.IsObjectAlive(p)) next_parent = p;
        }
        nodes.push_back({cur, lay});
        cur = next_parent;
    }

    const uint32_t full_required_uf = inherited_uf | kSpRequiredMorphUsageBits;
    for (const auto& node : nodes) {
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (auto it = morph_compat_patched_mats_.find(node.obj); it != morph_compat_patched_mats_.end()) {
                if (refl_.ResolveWeak(it->second) == node.obj) continue;
            }
        }
        const CachedMiClassLayout* lay = &node.lay;
        const UeWeakObjectHandle mat_weak = refl_.MakeWeak(node.obj);

        auto record_u32_backup_single = [&](uint32_t foff, uint32_t orig_v) {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (morph_mat_u32_backups_.size() >= 1024u) {
                morph_mat_u32_backups_.erase(
                    std::remove_if(morph_mat_u32_backups_.begin(), morph_mat_u32_backups_.end(),
                                   [&](const SavedMorphMaterialU32Backup& b) { return !refl_.ResolveWeak(b.mat_weak); }),
                    morph_mat_u32_backups_.end());
            }
            for (auto& ex : morph_mat_u32_backups_) {
                if (SameWeakIdentityOrPromoted(ex.mat_weak, mat_weak) && ex.field_off == foff) {
                    if (ex.mat_weak.serial_number == 0 && mat_weak.serial_number != 0) {
                        ex.mat_weak.serial_number = mat_weak.serial_number;
                    }
                    return;
                }
            }
            if (morph_mat_u32_backups_.size() < 4096u) {
                morph_mat_u32_backups_.push_back({mat_weak, foff, orig_v});
            }
        };

        if (lay->bpo_off != UINT32_MAX) {
            if (lay->bpo_usage_flags_off != UINT32_MAX) {
                const uint32_t field_off = lay->bpo_off + lay->bpo_usage_flags_off;
                const uint32_t uf_before = ReadAt<uint32_t>(node.obj, field_off);
                const uint32_t uf_after = uf_before | full_required_uf;
                if (uf_before != uf_after) {
                    record_u32_backup_single(field_off, uf_before);
                    SafeAtomicPatchU32Raw(static_cast<uint8_t*>(node.obj) + field_off, 0u, full_required_uf);
                }
            }
            if (lay->bpo_ov_usage_off != UINT32_MAX && lay->bpo_ov_usage_esz == 4) {
                const uint32_t field_off = lay->bpo_off + lay->bpo_ov_usage_off;
                const uint32_t ov_before = ReadAt<uint32_t>(node.obj, field_off);
                if (ov_before != 0u && (ov_before & kSpMorphUsageBit) == 0u) {
                    record_u32_backup_single(field_off, ov_before);
                    SafeAtomicPatchU32Raw(static_cast<uint8_t*>(node.obj) + field_off, 0u, kSpMorphUsageBit);
                }
            }
            if (cached_mi_uf_off != UINT32_MAX) {
                uint32_t cuf_before = 0u;
                if (SafeReadMemRaw(static_cast<const uint8_t*>(node.obj) + cached_mi_uf_off, &cuf_before, sizeof(cuf_before))) {
                    const uint32_t cuf_after = cuf_before | full_required_uf;
                    if (cuf_before != cuf_after) {
                        record_u32_backup_single(cached_mi_uf_off, cuf_before);
                        SafeAtomicPatchU32Raw(static_cast<uint8_t*>(node.obj) + cached_mi_uf_off, 0u, full_required_uf);
                    }
                }
            }
        }
        if (lay->used_with_morph_off != UINT32_MAX) {
            uint8_t before_val = 0u;
            if (SafeReadMemRaw(static_cast<const uint8_t*>(node.obj) + lay->used_with_morph_off + lay->used_with_morph_bool.byte_off, &before_val, 1u) &&
                (before_val & lay->used_with_morph_bool.field_mask) == 0u) {
                {
                    std::lock_guard<std::mutex> lk(cache_mu_);
                    if (morph_mat_bit_backups_.size() >= 1024u) {
                        morph_mat_bit_backups_.erase(
                            std::remove_if(morph_mat_bit_backups_.begin(), morph_mat_bit_backups_.end(),
                                           [&](const SavedMorphMaterialBitBackup& b) { return !refl_.ResolveWeak(b.mat_weak); }),
                            morph_mat_bit_backups_.end());
                    }
                    bool already = false;
                    for (auto& ex : morph_mat_bit_backups_) {
                        if (SameWeakIdentityOrPromoted(ex.mat_weak, mat_weak) &&
                            ex.prop_off == lay->used_with_morph_off &&
                            ex.byte_off == lay->used_with_morph_bool.byte_off &&
                            ex.field_mask == lay->used_with_morph_bool.field_mask) {
                            if (ex.mat_weak.serial_number == 0 && mat_weak.serial_number != 0) {
                                ex.mat_weak.serial_number = mat_weak.serial_number;
                            }
                            already = true;
                            break;
                        }
                    }
                    if (!already && morph_mat_bit_backups_.size() < 4096u) {
                        morph_mat_bit_backups_.push_back(
                            {mat_weak, lay->used_with_morph_off, lay->used_with_morph_bool.byte_off,
                             lay->used_with_morph_bool.byte_mask, lay->used_with_morph_bool.field_mask, false});
                    }
                }
                WriteBoolBitSpec(node.obj, lay->used_with_morph_off,
                                 {lay->used_with_morph_bool.byte_off, lay->used_with_morph_bool.byte_mask,
                                  lay->used_with_morph_bool.field_mask},
                                 true);
            }
            if (lay->usage_warn_off != UINT32_MAX) {
                const uint32_t warn_before = ReadAt<uint32_t>(node.obj, lay->usage_warn_off);
                if ((warn_before & kSpMorphUsageBit) != 0u) {
                    record_u32_backup_single(lay->usage_warn_off, warn_before);
                    SafeAtomicPatchU32Raw(static_cast<uint8_t*>(node.obj) + lay->usage_warn_off, kSpMorphUsageBit, 0u);
                }
            }
            if (cached_mat_uf_off != UINT32_MAX) {
                uint32_t mcuf_before = 0u;
                if (SafeReadMemRaw(static_cast<const uint8_t*>(node.obj) + cached_mat_uf_off, &mcuf_before, 4u)) {
                    const uint32_t mcuf_after = mcuf_before | full_required_uf;
                    if (mcuf_before != mcuf_after) {
                        record_u32_backup_single(cached_mat_uf_off, mcuf_before);
                        SafeAtomicPatchU32Raw(static_cast<uint8_t*>(node.obj) + cached_mat_uf_off, 0u, full_required_uf);
                    }
                }
            }
        }
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (morph_compat_patched_mats_.size() >= 4096u) EvictHalfMap(morph_compat_patched_mats_);
            morph_compat_patched_mats_[node.obj] = mat_weak;
        }
    }
    }, &seh_code);
    if (!seh_ok) {
        if (morph_compat_faults_.fetch_add(1u, std::memory_order_acq_rel) + 1u >= 3u) {
            morph_compat_tripped_.store(true, std::memory_order_release);
        }
        SpfLogger::Instance().Log(
            LogLevel::Error, "SEH",
            "EnsureMorphTargetCompatibleOnSingleMat faulted (exc=0x%08X tripped=%d)",
            seh_code, morph_compat_tripped_.load(std::memory_order_relaxed) ? 1 : 0);
    }
}

void SpfUe54LiveBridge::RestoreMorphTargetCompatMemoryOnly() {
    std::vector<SavedMorphMaterialBitBackup> bit_backups;
    std::vector<SavedMorphMaterialU32Backup> u32_backups;
    std::vector<SavedLodSkinCacheBackup> lod_backups;
    std::vector<SavedCompSkinCacheBackup> comp_backups;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        bit_backups = std::move(morph_mat_bit_backups_);
        u32_backups = std::move(morph_mat_u32_backups_);
        lod_backups = std::move(morph_lod_scu_backups_);
        comp_backups = std::move(morph_comp_scu_backups_);
        morph_mat_bit_backups_.clear();
        morph_mat_u32_backups_.clear();
        morph_compat_patched_mats_.clear();
        morph_lod_scu_backups_.clear();
        morph_comp_scu_backups_.clear();
        morph_compat_ready_comps_.clear();
        RebuildMorphCompatBloomLocked();
        mesh_morph_fnames_cache_.clear();
        morph_diag_logged_comps_.clear();
        morph_missing_logged_keys_.clear();
    }

    for (const auto& b : bit_backups) {
        if (void* mat = refl_.ResolveWeak(b.mat_weak)) {
            InvokeWithSeh([&]() {
                // Atomic 32-bit CAS so RenderThread never sees torn bitfield writes!
                WriteBoolBitSpec(mat, b.prop_off, {b.byte_off, b.byte_mask, b.field_mask}, b.orig_bit);
            });
        }
    }
    for (const auto& b : u32_backups) {
        if (void* mat = refl_.ResolveWeak(b.mat_weak)) {
            InvokeWithSeh([&]() {
                SafeAtomicPatchU32Raw(static_cast<uint8_t*>(mat) + b.field_off, 0xFFFFFFFFu, b.orig_val);
            });
        }
    }
    for (const auto& b : lod_backups) {
        if (void* mesh = refl_.ResolveWeak(b.mesh_weak)) {
            InvokeWithSeh([&]() {
                auto* data = ReadAt<uint8_t*>(mesh, b.lod_arr_off);
                const int32_t num = ReadAt<int32_t>(mesh, b.lod_arr_off + 8);
                const int32_t max_n = ReadAt<int32_t>(mesh, b.lod_arr_off + 12);
                if (IsFastUserPtr(data) && b.lod_index >= 0 && b.lod_index < num && num <= max_n) {
                    uint8_t* elem = data + static_cast<size_t>(b.lod_index) * static_cast<size_t>(b.lod_elem_size);
                    WriteAt<uint8_t>(elem, b.scu_off, b.orig_usage);
                }
            });
        }
    }
    for (const auto& b : comp_backups) {
        if (void* comp = refl_.ResolveWeak(b.comp_weak)) {
            InvokeWithSeh([&]() {
                auto* data = ReadAt<uint8_t*>(comp, b.scu_arr_off);
                const int32_t num = ReadAt<int32_t>(comp, b.scu_arr_off + 8);
                const int32_t max_n = ReadAt<int32_t>(comp, b.scu_arr_off + 12);
                if (IsFastUserPtr(data) && b.lod_index >= 0 && b.lod_index < num && num <= max_n) {
                    data[b.lod_index] = b.orig_usage;
                }
            });
        }
    }
}

void SpfUe54LiveBridge::SetMorphTargetWeight(UeComponentHandle comp, const std::string& morph_name, float weight) {
    if (comp == 0 || morph_name.empty() || !IsComponentAlive(comp)) return;
    void* obj = reinterpret_cast<void*>(comp);
    const auto& prof = refl_.Profile();
    void* mesh_asset = (prof.skinned_mesh_asset != 0) ? ReadAt<void*>(obj, prof.skinned_mesh_asset) : nullptr;
    if (mesh_asset && !refl_.IsObjectAlive(mesh_asset)) mesh_asset = nullptr;

    const bool is_zero = std::fabs(weight) <= 1e-5f;
    bool already_logged = false;
    if (!is_zero) {
        void* ready_key = mesh_asset ? mesh_asset : obj;
        bool already_compat = false;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (auto dit = morph_diag_logged_comps_.find(comp); dit != morph_diag_logged_comps_.end()) {
                already_logged = (refl_.ResolveWeak(dit->second) == obj);
                if (!already_logged) morph_diag_logged_comps_.erase(dit);
            }
            if (auto it = morph_compat_ready_comps_.find(comp); it != morph_compat_ready_comps_.end()) {
                already_compat = (refl_.ResolveWeak(it->second.comp_weak) == obj &&
                                  refl_.ResolveWeak(it->second.key_weak) == ready_key);
            }
        }
        // Re-check live OverrideMaterials ONCE on first non-zero morph write (!already_logged) so any late
        // UMaterialInstanceDynamic swapped onto the component AFTER OnRegister gets unlocked immediately!
        // Already-patched materials are skipped in O(1) via morph_compat_patched_mats_ (zero ProcessEvents!).
        if (!already_compat || !already_logged) {
            EnsureMorphTargetCompatibleOnComponent(comp, !already_logged);
        }
    }

    int32_t mesh_morphs = -1;
    bool found_on_mesh = false;
    bool reflected_ok = false;
    const UeFName fn = ResolveMorphTargetFName(mesh_asset, morph_name, &mesh_morphs, &found_on_mesh, &reflected_ok);
    if (fn.IsNone()) return;

    const bool set_ok = InvokeReflectedFunction(obj, "SetMorphTarget", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"MorphTargetName"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &fn, sizeof(UeFName));
            } else if (ParamNameMatches(p.name, {"Value"})) {
                Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(weight));
            } else if (ParamNameMatches(p.name, {"bRemoveZeroWeight"})) {
                Ue54ReflectionReader::WriteBoolParam(buf, p, is_zero);
            }
        }
    });

    if (!is_zero && !already_logged) {
        bool log_first = false;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (morph_diag_logged_comps_.size() >= 2048u) {
                for (auto dit = morph_diag_logged_comps_.begin(); dit != morph_diag_logged_comps_.end(); ) {
                    if (!refl_.ResolveWeak(dit->second)) dit = morph_diag_logged_comps_.erase(dit);
                    else ++dit;
                }
                if (morph_diag_logged_comps_.size() >= 2048u) EvictHalfMap(morph_diag_logged_comps_);
            }
            auto [dit, inserted] = morph_diag_logged_comps_.emplace(comp, refl_.MakeWeak(obj));
            if (inserted) {
                log_first = true;
            } else if (refl_.ResolveWeak(dit->second) != obj) {
                dit->second = refl_.MakeWeak(obj);
                log_first = true;
            }
        }
        if (log_first) {
            // Single lightweight GetMorphTarget readback once per component lifetime (ZERO GetMaterial slot loop!)
            double readback = -1.0;
            bool get_ok = InvokeReflectedFunction(
                obj, "GetMorphTarget",
                [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (ParamNameMatches(p.name, {"MorphTargetName"})) {
                            std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &fn, sizeof(UeFName));
                        }
                    }
                },
                [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (p.is_return_param) {
                            readback = Ue54ReflectionReader::ReadFloatOrDoubleParam(buf, p);
                            break;
                        }
                    }
                });
            SpfLogger::Instance().Log(
                LogLevel::Info, "MORPH",
                "First non-zero SetMorphTarget comp=0x%llX morph=%s w=%.3f readback=%.3f(get_ok=%d) fn=%d mesh_morphs=%d found=%d refl=%d set_ok=%d",
                static_cast<unsigned long long>(comp),
                morph_name.c_str(),
                static_cast<double>(weight),
                readback, get_ok ? 1 : 0,
                fn.comparison_index,
                mesh_morphs,
                found_on_mesh ? 1 : 0,
                reflected_ok ? 1 : 0,
                set_ok ? 1 : 0);
        }
    }
}

void* SpfUe54LiveBridge::GetOrCreateMid(UeComponentHandle comp, int slot_index) {
    void* obj = reinterpret_cast<void*>(comp);
    const uint64_t key = (static_cast<uint64_t>(comp) << 16) ^ static_cast<uint64_t>(slot_index & 0xFFFF);
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = mid_cache_.find(key); it != mid_cache_.end()) {
            if (refl_.ResolveWeak(it->second.comp_weak) == obj) {
                if (void* alive = refl_.ResolveWeak(it->second.mid_weak)) return alive;
            }
            mid_cache_.erase(it);
            ++stale_gc_evictions_;
        }
    }
    // Reuse an existing MaterialInstanceDynamic already assigned to this slot so we NEVER clobber
    // a third-party author's cached MID (e.g. AlfAtelier SilkKnitMID / SilkTransMID)!
    void* cur_mat = nullptr;
    if (InvokeReflectedFunction(
            obj, "GetMaterial",
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"ElementIndex", "MaterialIndex"})) {
                        Ue54ReflectionReader::WriteIntParam(buf, p, slot_index);
                    }
                }
            },
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) {
                        cur_mat = Ue54ReflectionReader::ReadPtrParam(buf, p);
                        break;
                    }
                }
            }) && cur_mat && refl_.IsObjectAlive(cur_mat)) {
        const std::string cur_cls = refl_.GetClassName(cur_mat);
        if (cur_cls.find("MaterialInstanceDynamic") != std::string::npos) {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (mid_owner_map_.size() >= 4096u) {
                for (auto it = mid_owner_map_.begin(); it != mid_owner_map_.end(); ) {
                    const bool mid_ok = !it->second.mid_weak.IsSet() || refl_.ResolveWeak(it->second.mid_weak) == it->first;
                    if (!mid_ok || !refl_.ResolveWeak(it->second.comp_weak)) it = mid_owner_map_.erase(it);
                    else ++it;
                }
                if (mid_owner_map_.size() >= 4096u) EvictHalfMap(mid_owner_map_);
            }
            const UeWeakObjectHandle comp_w = refl_.MakeWeak(obj);
            const UeWeakObjectHandle mid_w = refl_.MakeWeak(cur_mat);
            mid_cache_[key] = {comp_w, mid_w};
            auto& entry = mid_owner_map_[cur_mat];
            entry.comp_weak = comp_w;
            entry.mid_weak = mid_w;
            entry.slot_index = slot_index;
            TrackCompMidKeyLocked(comp, key);
            TrackCompMidPtrLocked(comp, cur_mat);
            return cur_mat;
        }
    }

    void* mid = nullptr;
    InvokeReflectedFunction(
        obj, "CreateDynamicMaterialInstance",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"ElementIndex"})) {
                    Ue54ReflectionReader::WriteIntParam(buf, p, slot_index);
                }
            }
        },
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    mid = Ue54ReflectionReader::ReadPtrParam(buf, p);
                    break;
                }
            }
        });
    if (mid) {
        bool need_morph_recheck = false;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (auto old_it = mid_cache_.find(key); old_it != mid_cache_.end()) {
                if (old_it->second.mid_weak.expected_ptr && old_it->second.mid_weak.expected_ptr != mid) {
                    RemoveMidPtrTrackingLocked(comp, old_it->second.mid_weak.expected_ptr);
                }
            }
            if (mid_owner_map_.size() >= 4096u) {
                for (auto it = mid_owner_map_.begin(); it != mid_owner_map_.end(); ) {
                    const bool mid_ok = !it->second.mid_weak.IsSet() || refl_.ResolveWeak(it->second.mid_weak) == it->first;
                    if (!mid_ok || !refl_.ResolveWeak(it->second.comp_weak)) it = mid_owner_map_.erase(it);
                    else ++it;
                }
                if (mid_owner_map_.size() >= 4096u) EvictHalfMap(mid_owner_map_);
            }
            const UeWeakObjectHandle comp_w = refl_.MakeWeak(obj);
            const UeWeakObjectHandle mid_w = refl_.MakeWeak(mid);
            mid_cache_[key] = {comp_w, mid_w};
            auto& entry = mid_owner_map_[mid];
            entry.comp_weak = comp_w;
            entry.mid_weak = mid_w;
            entry.slot_index = slot_index;
            if (auto sit = saved_slot_materials_.find(key); sit != saved_slot_materials_.end()) {
                sit->second.active_scalars.clear();
                sit->second.active_vectors.clear();
                sit->second.active_textures.clear();
            }
            TrackCompMidKeyLocked(comp, key);
            TrackCompMidPtrLocked(comp, mid);
            need_morph_recheck = HasLiveMorphCompatLocked(comp, obj);
        }
        if (need_morph_recheck) {
            EnsureMorphTargetCompatibleOnSingleMat(comp, mid);
        }
    }
    return mid;
}

void SpfUe54LiveBridge::SetMaterialScalarParam(
    UeComponentHandle comp, int slot_index, const std::string& param_name, float value) {
    if (comp == 0 || !IsComponentAlive(comp)) return;
    void* obj = reinterpret_cast<void*>(comp);
    const uint64_t key = (static_cast<uint64_t>(comp) << 16) ^ static_cast<uint64_t>(slot_index & 0xFFFF);
    void* fast_mid = nullptr;
    bool has_saved_orig = false;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto mit = mid_cache_.find(key); mit != mid_cache_.end()) {
            if (refl_.ResolveWeak(mit->second.comp_weak) == obj) {
                fast_mid = refl_.ResolveWeak(mit->second.mid_weak);
            }
            if (!fast_mid) mid_cache_.erase(mit);
        }
        if (auto sit = saved_slot_materials_.find(key); sit != saved_slot_materials_.end() &&
            refl_.ResolveWeak(sit->second.comp_weak) == reinterpret_cast<void*>(comp) &&
            refl_.ResolveWeak(sit->second.orig_mat_weak) != nullptr) {
            has_saved_orig = true;
            if (fast_mid) {
                for (const auto& kv : sit->second.active_scalars) {
                    if (EqualsIgnoreCase(kv.first, param_name) && std::fabs(kv.second - value) <= 1e-5f) {
                        return; // O(1) diff-skip: unchanged scalar on live cached MID
                    }
                }
            }
        }
    }
    // Hot-path: when BOTH the live MID and original slot backup are already cached, skip redundant
    // ProcessEvent("GetMaterial") + GetFullObjectPath(Parent) completely (30x faster during slider drags)!
    if (!has_saved_orig) {
        if (void* cur = GetMaterialSlotObject(reinterpret_cast<void*>(comp), slot_index)) {
            EnsureOriginalSlotMaterialSaved(comp, slot_index, cur);
        }
    }
    void* mid = fast_mid ? fast_mid : GetOrCreateMid(comp, slot_index);
    if (!mid) return;
    const UeFName pn = refl_.MakeFName(param_name);
    if (pn.IsNone()) return;
    InvokeReflectedFunction(mid, "SetScalarParameterValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"ParameterName"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
            } else if (ParamNameMatches(p.name, {"Value"})) {
                Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(value));
            }
        }
    });
    std::lock_guard<std::mutex> lk(cache_mu_);
    if (auto sit = saved_slot_materials_.find(key); sit != saved_slot_materials_.end()) {
        auto& vec = sit->second.active_scalars;
        bool updated = false;
        for (auto& kv : vec) {
            if (EqualsIgnoreCase(kv.first, param_name)) { kv.second = value; updated = true; break; }
        }
        if (!updated && vec.size() < 32u) vec.emplace_back(param_name, value);
    }
}

void SpfUe54LiveBridge::SetMaterialVectorParam(
    UeComponentHandle comp, int slot_index, const std::string& param_name,
    float r, float g, float b, float a) {
    if (comp == 0 || !IsComponentAlive(comp)) return;
    void* obj = reinterpret_cast<void*>(comp);
    const uint64_t key = (static_cast<uint64_t>(comp) << 16) ^ static_cast<uint64_t>(slot_index & 0xFFFF);
    void* fast_mid = nullptr;
    bool has_saved_orig = false;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto mit = mid_cache_.find(key); mit != mid_cache_.end()) {
            if (refl_.ResolveWeak(mit->second.comp_weak) == obj) {
                fast_mid = refl_.ResolveWeak(mit->second.mid_weak);
            }
            if (!fast_mid) mid_cache_.erase(mit);
        }
        if (auto sit = saved_slot_materials_.find(key); sit != saved_slot_materials_.end() &&
            refl_.ResolveWeak(sit->second.comp_weak) == reinterpret_cast<void*>(comp) &&
            refl_.ResolveWeak(sit->second.orig_mat_weak) != nullptr) {
            has_saved_orig = true;
            if (fast_mid) {
                for (const auto& kv : sit->second.active_vectors) {
                    if (EqualsIgnoreCase(kv.first, param_name) &&
                        std::fabs(kv.second[0] - r) <= 1e-5f &&
                        std::fabs(kv.second[1] - g) <= 1e-5f &&
                        std::fabs(kv.second[2] - b) <= 1e-5f &&
                        std::fabs(kv.second[3] - a) <= 1e-5f) {
                        return; // O(1) diff-skip: unchanged vector on live cached MID
                    }
                }
            }
        }
    }
    if (!has_saved_orig) {
        if (void* cur = GetMaterialSlotObject(reinterpret_cast<void*>(comp), slot_index)) {
            EnsureOriginalSlotMaterialSaved(comp, slot_index, cur);
        }
    }
    void* mid = fast_mid ? fast_mid : GetOrCreateMid(comp, slot_index);
    if (!mid) return;
    const UeFName pn = refl_.MakeFName(param_name);
    if (pn.IsNone()) return;
    const float rgba[4] = {r, g, b, a};
    InvokeReflectedFunction(mid, "SetVectorParameterValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"ParameterName"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
            } else if (ParamNameMatches(p.name, {"Value"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, rgba, sizeof(rgba));
            }
        }
    });
    std::lock_guard<std::mutex> lk(cache_mu_);
    if (auto sit = saved_slot_materials_.find(key); sit != saved_slot_materials_.end()) {
        auto& vec = sit->second.active_vectors;
        const std::array<float, 4> arr{r, g, b, a};
        bool updated = false;
        for (auto& kv : vec) {
            if (EqualsIgnoreCase(kv.first, param_name)) { kv.second = arr; updated = true; break; }
        }
        if (!updated && vec.size() < 64u) vec.emplace_back(param_name, arr);
    }
}

void SpfUe54LiveBridge::SetMaterialTextureParam(
    UeComponentHandle comp, int slot_index,
    const std::string& param_name, const std::string& texture_ue_path) {
    if (comp == 0 || param_name.empty() || texture_ue_path.empty() || !IsComponentAlive(comp)) return;
    if (void* cur = GetMaterialSlotObject(reinterpret_cast<void*>(comp), slot_index)) {
        EnsureOriginalSlotMaterialSaved(comp, slot_index, cur);
    }
    void* tex = ResolveObjectByPath(texture_ue_path, false);
    if (!tex) return;
    void* mid = GetOrCreateMid(comp, slot_index);
    if (!mid) return;
    const UeFName pn = refl_.MakeFName(param_name);
    if (pn.IsNone()) return;
    InvokeReflectedFunction(mid, "SetTextureParameterValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"ParameterName"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
            } else if (ParamNameMatches(p.name, {"Value"})) {
                Ue54ReflectionReader::WritePtrParam(buf, p, tex);
            }
        }
    });
    const uint64_t key = (static_cast<uint64_t>(comp) << 16) ^ static_cast<uint64_t>(slot_index & 0xFFFF);
    std::lock_guard<std::mutex> lk(cache_mu_);
    if (auto sit = saved_slot_materials_.find(key); sit != saved_slot_materials_.end()) {
        auto& vec = sit->second.active_textures;
        bool updated = false;
        for (auto& kv : vec) {
            if (EqualsIgnoreCase(kv.first, param_name)) { kv.second = texture_ue_path; updated = true; break; }
        }
        if (!updated && vec.size() < 16u) vec.emplace_back(param_name, texture_ue_path);
    }
}

void SpfUe54LiveBridge::SetMaterialAsset(
    UeComponentHandle comp, int slot_index, const std::string& material_ue_path) {
    if (comp == 0 || material_ue_path.empty() || !IsComponentAlive(comp)) return;
    void* obj = reinterpret_cast<void*>(comp);
    if (void* cur = GetMaterialSlotObject(obj, slot_index)) {
        EnsureOriginalSlotMaterialSaved(comp, slot_index, cur);
    }
    void* mat = ResolveObjectByPath(material_ue_path, false);
    if (!mat) return;
    if (InvokeReflectedFunction(obj, "SetMaterial", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"ElementIndex"})) {
                    Ue54ReflectionReader::WriteIntParam(buf, p, slot_index);
                } else if (ParamNameMatches(p.name, {"Material"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, mat);
                }
            }
        })) {
        // Invalidate cached MID for this slot so subsequent scalar/vector writes clone from the new material!
        const uint64_t key = (static_cast<uint64_t>(comp) << 16) ^ static_cast<uint64_t>(slot_index & 0xFFFF);
        bool had_morph_compat = false;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (auto mit = mid_cache_.find(key); mit != mid_cache_.end()) {
                RemoveMidPtrTrackingLocked(comp, mit->second.mid_weak.expected_ptr);
                mid_cache_.erase(mit);
            }
            had_morph_compat = HasLiveMorphCompatLocked(comp, obj);
            if (auto sit = saved_slot_materials_.find(key); sit != saved_slot_materials_.end()) {
                if (sit->second.translucent_mid_weak.expected_ptr) {
                    RemoveMidPtrTrackingLocked(comp, sit->second.translucent_mid_weak.expected_ptr);
                }
                sit->second.translucent_swapped = false;
                sit->second.translucent_mid_weak = {};
                sit->second.has_applied_opacity = false;
                sit->second.active_scalars.clear();
                sit->second.active_vectors.clear();
                sit->second.active_textures.clear();
            }
        }
        if (had_morph_compat) {
            EnsureMorphTargetCompatibleOnSingleMat(comp, mat);
        }
    }
}

void* SpfUe54LiveBridge::GetMaterialSlotObject(void* comp_obj, int slot_index) {
    if (!comp_obj || slot_index < 0 || !refl_.Symbols().process_event || !refl_.IsObjectAlive(comp_obj)) return nullptr;
    void* cur_mat = nullptr;
    InvokeReflectedFunction(
        comp_obj, "GetMaterial",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"ElementIndex", "MaterialIndex"})) {
                    Ue54ReflectionReader::WriteIntParam(buf, p, slot_index);
                }
            }
        },
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    cur_mat = Ue54ReflectionReader::ReadPtrParam(buf, p);
                    break;
                }
            }
        });
    return (cur_mat && refl_.IsObjectAlive(cur_mat)) ? cur_mat : nullptr;
}

void SpfUe54LiveBridge::EnsureOriginalSlotMaterialSaved(UeComponentHandle comp, int slot_index, void* cur_mat) {
    if (comp == 0 || slot_index < 0 || !cur_mat || !refl_.IsObjectAlive(cur_mat)) return;
    void* comp_obj = reinterpret_cast<void*>(comp);
    if (!IsComponentAlive(comp)) return;
    const uint64_t key = (static_cast<uint64_t>(comp) << 16) ^ static_cast<uint64_t>(slot_index & 0xFFFF);
    std::string orig_parent_path;
    {
        CachedMiClassLayout lay;
        if (GetOrBuildMiClassLayout(cur_mat, lay) && lay.parent_off != UINT32_MAX) {
            void* p = ReadAt<void*>(cur_mat, lay.parent_off);
            if (IsFastUserPtr(p) && p != cur_mat && refl_.IsObjectAlive(p)) {
                orig_parent_path = NormalizeUePath(refl_.GetFullObjectPath(p));
            }
        }
    }
    std::lock_guard<std::mutex> lk(cache_mu_);
    auto it = saved_slot_materials_.find(key);
    if (it != saved_slot_materials_.end() &&
        refl_.ResolveWeak(it->second.comp_weak) == comp_obj &&
        refl_.ResolveWeak(it->second.orig_mat_weak) != nullptr) {
        if (it->second.orig_parent_path.empty() && !orig_parent_path.empty()) {
            it->second.orig_parent_path = std::move(orig_parent_path);
        }
        return;
    }
    bool pruned_any = false;
    if (it != saved_slot_materials_.end()) {
        // Evict stale record (dead comp or recycled slot) cleanly before overwriting so RootSet refcounts never leak!
        UnpinMaterialRootLocked(it->second.orig_mat_weak, it->second.orig_mat_pinned);
        saved_slot_materials_.erase(it);
        pruned_any = true;
    }
    if (saved_slot_materials_.size() >= 4096u) {
        for (auto sit = saved_slot_materials_.begin(); sit != saved_slot_materials_.end(); ) {
            if (!refl_.ResolveWeak(sit->second.comp_weak) || !refl_.ResolveWeak(sit->second.orig_mat_weak)) {
                UnpinMaterialRootLocked(sit->second.orig_mat_weak, sit->second.orig_mat_pinned);
                sit = saved_slot_materials_.erase(sit);
                pruned_any = true;
            } else {
                ++sit;
            }
        }
    }
    SavedSlotMaterialRecord rec;
    rec.comp_weak = refl_.MakeWeak(comp_obj);
    rec.orig_mat_weak = refl_.MakeWeak(cur_mat);
    rec.orig_mat_name = refl_.GetObjectName(cur_mat);
    rec.orig_mat_path = NormalizeUePath(refl_.GetFullObjectPath(cur_mat));
    rec.orig_parent_path = std::move(orig_parent_path);
    // Never pin transient component/world-outered UMaterialInstanceDynamic objects into RootSet
    // (otherwise their Outer chain can keep an unloaded UWorld alive across map transitions!).
    const std::string cur_cls_name = refl_.GetClassName(cur_mat);
    const bool is_transient_mid = EqualsIgnoreCase(cur_cls_name, "MaterialInstanceDynamic");
    if (!is_transient_mid) {
        rec.orig_mat_pinned = PinMaterialRootLocked(cur_mat);
    }
    saved_slot_materials_[key] = std::move(rec);
    TrackCompSavedSlotKeyLocked(comp, key);
    if (pruned_any) {
        RebuildSavedSlotCompsBloomLocked();
    } else {
        AddSavedSlotCompBloomLocked(comp_obj);
    }
}

bool SpfUe54LiveBridge::GetOrBuildMiClassLayout(const void* mat_obj, CachedMiClassLayout& out_layout) {
    if (!mat_obj) return false;
    void* cls = refl_.GetObjectClass(mat_obj);
    if (!IsFastUserPtr(cls) || !refl_.IsObjectAlive(cls)) return false;

    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = mi_layout_cache_.find(cls); it != mi_layout_cache_.end()) {
            if (refl_.ResolveWeak(it->second.cls_weak) == cls) {
                out_layout = it->second;
                return true;
            }
            mi_layout_cache_.erase(it);
        }
    }

    const auto& prof = refl_.Profile();
    CachedMiClassLayout layout;
    layout.cls_weak = refl_.MakeWeak(cls);

    auto probe_param_array = [&](const char* prop_name, int32_t max_elem_size, MiParamArrayLayout& out) {
        uint32_t arr_off = 0;
        if (const void* arr_field = refl_.FindPropertyField(mat_obj, prop_name, arr_off, nullptr, false)) {
            const void* inner = refl_.GetArrayPropertyInner(arr_field);
            const void* est = inner ? refl_.GetStructPropertyStruct(inner) : nullptr;
            const int32_t esz = inner ? ReadAt<int32_t>(inner, prof.fprop_element_size) : 0;
            uint32_t val_off = 0;
            if (est && esz > 0 && esz <= max_elem_size &&
                refl_.FindPropertyOffset(est, "ParameterValue", val_off, nullptr, true)) {
                out.arr_off = arr_off;
                out.elem_size = esz;
                out.val_off = val_off;
                uint32_t pi_off = 0;
                if (const void* pi_field = refl_.FindPropertyField(est, "ParameterInfo", pi_off, nullptr, true)) {
                    out.pi_off = pi_off;
                    const void* pi_struct = refl_.GetStructPropertyStruct(pi_field);
                    uint32_t n_off = 0;
                    if (pi_struct && refl_.FindPropertyOffset(pi_struct, "Name", n_off, nullptr, true)) {
                        out.pi_name_off = n_off;
                        out.pi_has_name = true;
                    }
                    out.valid = true;
                }
            }
        }
    };

    uint32_t bpo_off = 0;
    int32_t bpo_esz = 0;
    if (const void* bpo_field = refl_.FindPropertyField(mat_obj, "BasePropertyOverrides", bpo_off, &bpo_esz, false)) {
        if (const void* bpo_struct = refl_.GetStructPropertyStruct(bpo_field)) {
            layout.bpo_off = bpo_off;
            if (bpo_esz > 0 && bpo_esz <= 512) {
                layout.bpo_size = static_cast<uint32_t>(bpo_esz);
            } else if (prof.ustruct_properties_size != 0) {
                const int32_t ssz = ReadAt<int32_t>(bpo_struct, prof.ustruct_properties_size);
                if (ssz > 0 && ssz <= 512) layout.bpo_size = static_cast<uint32_t>(ssz);
            }
            uint32_t bm_off = 0;
            if (refl_.FindPropertyOffset(bpo_struct, "BlendMode", bm_off, nullptr, true)) {
                layout.bpo_bm_off = bm_off;
                uint32_t ov_off = 0;
                layout.bpo_ov_field = refl_.FindPropertyField(bpo_struct, "bOverride_BlendMode", ov_off, nullptr, true);
                layout.bpo_ov_off = ov_off;
            }
            uint32_t uf_off = 0;
            int32_t uf_esz = 0;
            if (refl_.FindPropertyOffset(bpo_struct, "UsageFlags", uf_off, &uf_esz, true) && uf_esz == 4) {
                layout.bpo_usage_flags_off = uf_off;
            }
            uint32_t ov_uf_off = 0;
            int32_t ov_uf_esz = 0;
            if (const void* ov_uf_field =
                    refl_.FindPropertyField(bpo_struct, "bOverride_UsageFlags", ov_uf_off, &ov_uf_esz, true)) {
                layout.bpo_ov_usage_off = ov_uf_off;
                layout.bpo_ov_usage_esz = ov_uf_esz;
                if (ov_uf_esz != 4 && refl_.GetFieldClassName(ov_uf_field) == "BoolProperty") {
                    layout.bpo_ov_usage_is_bool = true;
                    const BoolBitSpec bs = ExtractBoolBitSpec(refl_, ov_uf_field);
                    layout.bpo_ov_usage_bool = {bs.byte_off, bs.byte_mask, bs.field_mask};
                }
            }
        }
    }
    uint32_t ov_ssp_off = 0;
    if (refl_.FindPropertyOffset(mat_obj, "bOverrideSubsurfaceProfile", ov_ssp_off, nullptr, false)) {
        layout.ov_ssp_off = ov_ssp_off;
    }
    uint32_t sc_arr_off = 0;
    if (refl_.FindPropertyOffset(mat_obj, "ScalarParameterValues", sc_arr_off, nullptr, false)) {
        layout.scalar_arr_off = sc_arr_off;
    }
    uint32_t sp_rt_off = 0;
    if (refl_.FindPropertyOffset(mat_obj, "StaticParametersRuntime", sp_rt_off, nullptr, false)) {
        layout.static_params_off = sp_rt_off;
    }
    if (prof.ustruct_properties_size != 0) {
        const int32_t psz = ReadAt<int32_t>(cls, prof.ustruct_properties_size);
        if (psz > 0 && psz <= 0x4000) layout.class_props_size = static_cast<uint32_t>(psz);
    }
    uint32_t mt_off = 0;
    if (const void* mt_field = refl_.FindPropertyField(mat_obj, "bUsedWithMorphTargets", mt_off, nullptr, false)) {
        layout.used_with_morph_off = mt_off;
        const BoolBitSpec bs = ExtractBoolBitSpec(refl_, mt_field);
        layout.used_with_morph_bool = {bs.byte_off, bs.byte_mask, bs.field_mask};
    }
    uint32_t sk_off = 0;
    if (const void* sk_field = refl_.FindPropertyField(mat_obj, "bUsedWithSkeletalMesh", sk_off, nullptr, false)) {
        layout.used_with_skel_off = sk_off;
        const BoolBitSpec bs = ExtractBoolBitSpec(refl_, sk_field);
        layout.used_with_skel_bool = {bs.byte_off, bs.byte_mask, bs.field_mask};
    }
    uint32_t sm_off = 0;
    if (const void* sm_field = refl_.FindPropertyField(mat_obj, "bUsedWithStaticMesh", sm_off, nullptr, false)) {
        layout.used_with_static_off = sm_off;
        const BoolBitSpec bs = ExtractBoolBitSpec(refl_, sm_field);
        layout.used_with_static_bool = {bs.byte_off, bs.byte_mask, bs.field_mask};
    }
    uint32_t uw_off = 0;
    int32_t uw_esz = 0;
    if (refl_.FindPropertyOffset(mat_obj, "UsageFlagWarnings", uw_off, &uw_esz, false) && uw_esz == 4) {
        layout.usage_warn_off = uw_off;
    }
    uint32_t direct_bm = 0;
    if (refl_.FindPropertyOffset(mat_obj, "BlendMode", direct_bm, nullptr, false)) {
        layout.direct_bm_off = direct_bm;
    }
    uint32_t parent_off = 0;
    if (refl_.FindPropertyOffset(mat_obj, "Parent", parent_off, nullptr, false)) {
        layout.parent_off = parent_off;
    }
    probe_param_array("ScalarParameterValues", 128, layout.scalars);
    probe_param_array("VectorParameterValues", 160, layout.vectors);
    probe_param_array("TextureParameterValues", 160, layout.textures);

    std::lock_guard<std::mutex> lk(cache_mu_);
    if (mi_layout_cache_.size() >= 256u) EvictHalfMap(mi_layout_cache_);
    out_layout = layout;
    mi_layout_cache_.emplace(cls, std::move(layout));
    return true;
}

void SpfUe54LiveBridge::CollectMaterialInstanceParamsChain(
    void* mat_obj,
    std::string& out_parent_path,
    std::string& out_blend_mode,
    std::vector<UeMaterialScalarParam>* out_scalars,
    std::vector<UeMaterialVectorParam>* out_vectors,
    std::vector<UeMaterialTextureParam>* out_textures,
    std::vector<std::pair<std::string, void*>>* out_texture_ptrs) {
    out_parent_path.clear();
    out_blend_mode = "Unknown";
    if (out_scalars) out_scalars->clear();
    if (out_vectors) out_vectors->clear();
    if (out_textures) out_textures->clear();
    if (out_texture_ptrs) out_texture_ptrs->clear();
    if (!mat_obj || !refl_.IsObjectAlive(mat_obj)) return;

    std::unordered_set<std::string> seen_scalars;
    std::unordered_set<std::string> seen_vectors;
    std::unordered_set<std::string> seen_textures;
    bool got_blend = false;

    auto read_param_name = [&](const uint8_t* ep, const MiParamArrayLayout& lay) -> std::string {
        if (lay.pi_off == UINT32_MAX) return {};
        const UeFName raw_fn = lay.pi_has_name
                                   ? ReadAt<UeFName>(ep + lay.pi_off, lay.pi_name_off)
                                   : ReadAt<UeFName>(ep, lay.pi_off);
        const std::string resolved = refl_.ResolveFName(raw_fn);
        if (!resolved.empty()) refl_.RememberFName(resolved, raw_fn);
        return resolved;
    };

    void* cur = mat_obj;
    for (int depth = 0; cur && depth < 10; ++depth) {
        if (!IsFastUserPtr(cur) || !refl_.IsObjectAlive(cur)) break;
        CachedMiClassLayout lay_val;
        if (!GetOrBuildMiClassLayout(cur, lay_val)) break;
        const CachedMiClassLayout* lay = &lay_val;

        // 1) BlendMode from BasePropertyOverrides (on MaterialInstance) or BlendMode (on base UMaterial)
        if (!got_blend) {
            if (lay->bpo_off != UINT32_MAX && lay->bpo_bm_off != UINT32_MAX) {
                const uint8_t* bpo_ptr = static_cast<const uint8_t*>(cur) + lay->bpo_off;
                const bool is_ov = !lay->bpo_ov_field ||
                                   ReadPropertyBoolBit(refl_, bpo_ptr, lay->bpo_ov_field, lay->bpo_ov_off);
                if (is_ov) {
                    out_blend_mode = BlendModeByteToString(ReadAt<uint8_t>(bpo_ptr, lay->bpo_bm_off));
                    got_blend = true;
                }
            }
            if (!got_blend && lay->direct_bm_off != UINT32_MAX) {
                out_blend_mode = BlendModeByteToString(ReadAt<uint8_t>(cur, lay->direct_bm_off));
                got_blend = true;
            }
        }

        // 2) ScalarParameterValues (O(1) cached FProperty offsets + automatic reverse FName caching!)
        if (out_scalars && lay->scalars.valid) {
            const auto& sl = lay->scalars;
            const auto* data = ReadAt<const uint8_t*>(cur, sl.arr_off);
            const int32_t num = ReadAt<int32_t>(cur, sl.arr_off + 8);
            const int32_t max_n = ReadAt<int32_t>(cur, sl.arr_off + 12);
            if (IsFastUserPtr(data) && num > 0 && num <= 256 && num <= max_n) {
                for (int32_t i = 0; i < num; ++i) {
                    const uint8_t* ep = data + static_cast<size_t>(i) * static_cast<size_t>(sl.elem_size);
                    const std::string pn = read_param_name(ep, sl);
                    if (pn.empty() || EqualsIgnoreCase(pn, "None")) continue;
                    if (seen_scalars.insert(ToLowerAscii(pn)).second) {
                        const float v = ReadAt<float>(ep, sl.val_off);
                        if (std::isfinite(v)) out_scalars->push_back({pn, v});
                    }
                }
            }
        }

        // 3) VectorParameterValues
        if (out_vectors && lay->vectors.valid) {
            const auto& vl = lay->vectors;
            const auto* data = ReadAt<const uint8_t*>(cur, vl.arr_off);
            const int32_t num = ReadAt<int32_t>(cur, vl.arr_off + 8);
            const int32_t max_n = ReadAt<int32_t>(cur, vl.arr_off + 12);
            if (IsFastUserPtr(data) && num > 0 && num <= 256 && num <= max_n) {
                for (int32_t i = 0; i < num; ++i) {
                    const uint8_t* ep = data + static_cast<size_t>(i) * static_cast<size_t>(vl.elem_size);
                    const std::string pn = read_param_name(ep, vl);
                    if (pn.empty() || EqualsIgnoreCase(pn, "None")) continue;
                    if (seen_vectors.insert(ToLowerAscii(pn)).second) {
                        std::array<float, 4> rgba{1.f, 1.f, 1.f, 1.f};
                        std::memcpy(rgba.data(), ep + vl.val_off, sizeof(rgba));
                        out_vectors->push_back({pn, rgba});
                    }
                }
            }
        }

        // 4) TextureParameterValues (skip GetFullObjectPath outer-chain walks unless out_textures is requested!)
        if ((out_textures || out_texture_ptrs) && lay->textures.valid) {
            const auto& tl = lay->textures;
            const auto* data = ReadAt<const uint8_t*>(cur, tl.arr_off);
            const int32_t num = ReadAt<int32_t>(cur, tl.arr_off + 8);
            const int32_t max_n = ReadAt<int32_t>(cur, tl.arr_off + 12);
            if (IsFastUserPtr(data) && num > 0 && num <= 256 && num <= max_n) {
                for (int32_t i = 0; i < num; ++i) {
                    const uint8_t* ep = data + static_cast<size_t>(i) * static_cast<size_t>(tl.elem_size);
                    const std::string pn = read_param_name(ep, tl);
                    if (pn.empty() || EqualsIgnoreCase(pn, "None")) continue;
                    void* tex_ptr = ReadAt<void*>(ep, tl.val_off);
                    if (!IsFastUserPtr(tex_ptr) || !refl_.IsObjectAlive(tex_ptr)) continue;
                    if (seen_textures.insert(ToLowerAscii(pn)).second) {
                        if (out_textures) {
                            out_textures->push_back({pn, NormalizeUePath(refl_.GetFullObjectPath(tex_ptr))});
                        }
                        if (out_texture_ptrs) out_texture_ptrs->push_back({pn, tex_ptr});
                    }
                }
            }
        }

        // Walk Parent
        if (lay->parent_off == UINT32_MAX) break;
        void* next_parent = ReadAt<void*>(cur, lay->parent_off);
        if (!IsFastUserPtr(next_parent) || next_parent == cur || !refl_.IsObjectAlive(next_parent)) break;
        if (depth == 0) {
            out_parent_path = NormalizeUePath(refl_.GetFullObjectPath(next_parent));
        }
        cur = next_parent;
    }
}

bool SpfUe54LiveBridge::InspectComponentMaterials(
    UeComponentHandle comp,
    std::vector<UeMaterialSlotInfo>& out_slots) {
    out_slots.clear();
    if (comp == 0 || !refl_.Symbols().process_event || !IsComponentAlive(comp)) return false;
    void* obj = reinterpret_cast<void*>(comp);

    int32_t num_mats = 0;
    if (!InvokeReflectedFunction(
            obj, "GetNumMaterials", nullptr,
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) {
                        num_mats = static_cast<int32_t>(Ue54ReflectionReader::ReadIntParam(buf, p));
                        break;
                    }
                }
            }) || num_mats <= 0) {
        return false;
    }
    num_mats = std::min<int32_t>(num_mats, 64);

    // Zero-allocation read-only slot names from USkeletalMesh::Materials (cached per-UClass; avoids leaking TArray<FName> from GetMaterialSlotNames!)
    std::vector<std::string> slot_names(static_cast<size_t>(num_mats));
    const auto& prof = refl_.Profile();
    if (prof.skinned_mesh_asset != 0) {
        void* mesh_asset = ReadAt<void*>(obj, prof.skinned_mesh_asset);
        if (IsFastUserPtr(mesh_asset) && refl_.IsObjectAlive(mesh_asset)) {
            const CachedSkelMeshLayout sk_lay = GetOrBuildSkelMeshLayout(mesh_asset);
            if (sk_lay.mats_arr_off != UINT32_MAX && sk_lay.mats_elem_size > 0 && sk_lay.mats_sname_off != UINT32_MAX) {
                const auto* data = ReadAt<const uint8_t*>(mesh_asset, sk_lay.mats_arr_off);
                const int32_t num = ReadAt<int32_t>(mesh_asset, sk_lay.mats_arr_off + 8);
                const int32_t max_n = ReadAt<int32_t>(mesh_asset, sk_lay.mats_arr_off + 12);
                if (IsFastUserPtr(data) && num > 0 && num <= 128 && num <= max_n) {
                    const int32_t cnt = std::min<int32_t>(num, num_mats);
                    for (int32_t i = 0; i < cnt; ++i) {
                        const uint8_t* ep = data + static_cast<size_t>(i) * static_cast<size_t>(sk_lay.mats_elem_size);
                        const UeFName sfn = ReadAt<UeFName>(ep, sk_lay.mats_sname_off);
                        std::string sn = refl_.ResolveFName(sfn);
                        if (!sn.empty()) refl_.RememberFName(sn, sfn);
                        slot_names[static_cast<size_t>(i)] = std::move(sn);
                    }
                }
            }
        }
    }

    out_slots.reserve(static_cast<size_t>(num_mats));
    for (int32_t i = 0; i < num_mats; ++i) {
        UeMaterialSlotInfo info;
        info.slot_index = i;
        info.slot_name = slot_names[static_cast<size_t>(i)];
        if (info.slot_name.empty()) info.slot_name = "Slot_" + std::to_string(i);

        bool vis = true;
        if (QueryMaterialSectionVisible(comp, 0, i, vis)) {
            info.visible = vis;
        }

        void* mat = GetMaterialSlotObject(obj, i);
        if (mat) {
            info.material_name = refl_.GetObjectName(mat);
            info.material_path = NormalizeUePath(refl_.GetFullObjectPath(mat));
            const std::string mcls = refl_.GetClassName(mat);
            info.is_dynamic_mid = (mcls.find("MaterialInstanceDynamic") != std::string::npos);
            CollectMaterialInstanceParamsChain(
                mat, info.parent_path, info.blend_mode, &info.scalars, &info.vectors, nullptr);
            if (info.is_dynamic_mid && !info.parent_path.empty()) {
                // Present human-friendly parent asset name when slot is already a transient MID
                const size_t sl = info.parent_path.find_last_of('/');
                const std::string pshort = (sl == std::string::npos) ? info.parent_path : info.parent_path.substr(sl + 1);
                if (!pshort.empty() && info.material_name.find("MaterialInstanceDynamic") != std::string::npos) {
                    info.material_name = pshort + " (MID)";
                }
            }
        }

        const uint64_t key = (static_cast<uint64_t>(comp) << 16) ^ static_cast<uint64_t>(i & 0xFFFF);
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (auto sit = saved_slot_materials_.find(key); sit != saved_slot_materials_.end()) {
                if (refl_.ResolveWeak(sit->second.comp_weak) == obj) {
                    info.has_spf_override = true;
                    info.translucent_swapped = sit->second.translucent_swapped;
                    info.opacity = sit->second.last_opacity;
                    if (sit->second.translucent_swapped) {
                        if (!sit->second.orig_mat_name.empty()) {
                            info.material_name = sit->second.orig_mat_name;
                        }
                        if (!sit->second.orig_mat_path.empty()) {
                            info.material_path = sit->second.orig_mat_path;
                        }
                    }
                } else {
                    UnpinMaterialRootLocked(sit->second.orig_mat_weak, sit->second.orig_mat_pinned);
                    saved_slot_materials_.erase(sit);
                    RebuildSavedSlotCompsBloomLocked();
                }
            }
        }
        out_slots.push_back(std::move(info));
    }
    return !out_slots.empty();
}

bool SpfUe54LiveBridge::InspectComponentMaterialHeaders(
    UeComponentHandle comp,
    std::vector<UeMaterialSlotInfo>& out_slots) {
    out_slots.clear();
    if (comp == 0 || !IsComponentAlive(comp)) return false;
    void* obj = reinterpret_cast<void*>(comp);

    int32_t num_mats = 0;
    std::vector<std::string> slot_names;
    std::vector<void*> mesh_slot_mats;
    const auto& prof = refl_.Profile();
    if (prof.skinned_mesh_asset != 0) {
        void* mesh_asset = ReadAt<void*>(obj, prof.skinned_mesh_asset);
        if (IsFastUserPtr(mesh_asset) && refl_.IsObjectAlive(mesh_asset)) {
            const CachedSkelMeshLayout sk_lay = GetOrBuildSkelMeshLayout(mesh_asset);
            if (sk_lay.mats_arr_off != UINT32_MAX && sk_lay.mats_elem_size > 0) {
                const auto* data = ReadAt<const uint8_t*>(mesh_asset, sk_lay.mats_arr_off);
                const int32_t num = ReadAt<int32_t>(mesh_asset, sk_lay.mats_arr_off + 8);
                const int32_t max_n = ReadAt<int32_t>(mesh_asset, sk_lay.mats_arr_off + 12);
                if (IsFastUserPtr(data) && num > 0 && num <= 128 && num <= max_n) {
                    num_mats = std::min<int32_t>(num, 64);
                    slot_names.resize(static_cast<size_t>(num_mats));
                    mesh_slot_mats.resize(static_cast<size_t>(num_mats), nullptr);
                    for (int32_t i = 0; i < num_mats; ++i) {
                        const uint8_t* ep = data + static_cast<size_t>(i) * static_cast<size_t>(sk_lay.mats_elem_size);
                        if (sk_lay.mats_sname_off != UINT32_MAX) {
                            const UeFName sfn = ReadAt<UeFName>(ep, sk_lay.mats_sname_off);
                            std::string sn = refl_.ResolveFName(sfn);
                            if (!sn.empty()) refl_.RememberFName(sn, sfn);
                            slot_names[static_cast<size_t>(i)] = std::move(sn);
                        }
                        if (sk_lay.mats_iface_off != UINT32_MAX) {
                            void* m = ReadAt<void*>(ep, sk_lay.mats_iface_off);
                            if (IsFastUserPtr(m) && refl_.IsObjectAlive(m)) mesh_slot_mats[static_cast<size_t>(i)] = m;
                        }
                    }
                }
            }
        }
    }
    if (num_mats <= 0) {
        if (!refl_.Symbols().process_event ||
            !InvokeReflectedFunction(
                obj, "GetNumMaterials", nullptr,
                [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (p.is_return_param) {
                            num_mats = static_cast<int32_t>(Ue54ReflectionReader::ReadIntParam(buf, p));
                            break;
                        }
                    }
                }) || num_mats <= 0) {
            return false;
        }
        num_mats = std::min<int32_t>(num_mats, 64);
        slot_names.resize(static_cast<size_t>(num_mats));
        mesh_slot_mats.resize(static_cast<size_t>(num_mats), nullptr);
    }

    out_slots.reserve(static_cast<size_t>(num_mats));
    for (int32_t i = 0; i < num_mats; ++i) {
        UeMaterialSlotInfo info;
        info.slot_index = i;
        info.slot_name = slot_names[static_cast<size_t>(i)];
        if (info.slot_name.empty()) info.slot_name = "Slot_" + std::to_string(i);

        bool got_from_saved = false;
        const uint64_t key = (static_cast<uint64_t>(comp) << 16) ^ static_cast<uint64_t>(i & 0xFFFF);
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (auto sit = saved_slot_materials_.find(key); sit != saved_slot_materials_.end() &&
                refl_.ResolveWeak(sit->second.comp_weak) == obj) {
                info.has_spf_override = true;
                info.translucent_swapped = sit->second.translucent_swapped;
                info.opacity = sit->second.last_opacity;
                if (!sit->second.orig_mat_name.empty()) {
                    info.material_name = sit->second.orig_mat_name;
                    info.material_path = sit->second.orig_mat_path;
                    info.parent_path = sit->second.orig_parent_path;
                    got_from_saved = true;
                }
            }
        }
        if (!got_from_saved) {
            void* mat = mesh_slot_mats[static_cast<size_t>(i)];
            if (!mat && refl_.Symbols().process_event) {
                mat = GetMaterialSlotObject(obj, i);
            }
            if (mat) {
                info.material_name = refl_.GetObjectName(mat);
                info.material_path = NormalizeUePath(refl_.GetFullObjectPath(mat));
                CachedMiClassLayout lay;
                if (GetOrBuildMiClassLayout(mat, lay) && lay.parent_off != UINT32_MAX) {
                    void* p = ReadAt<void*>(mat, lay.parent_off);
                    if (IsFastUserPtr(p) && p != mat && refl_.IsObjectAlive(p)) {
                        info.parent_path = NormalizeUePath(refl_.GetFullObjectPath(p));
                    }
                }
            }
        }
        out_slots.push_back(std::move(info));
    }
    return !out_slots.empty();
}

void* SpfUe54LiveBridge::CreateClonedMidFromParent(
    UeComponentHandle comp,
    int slot_index,
    void* /*orig_mat*/,
    void* target_parent_mat,
    const std::unordered_set<std::string>& skip_scalars,
    const std::vector<UeMaterialScalarParam>& orig_scalars,
    const std::vector<UeMaterialVectorParam>& orig_vectors,
    const std::vector<std::pair<std::string, void*>>& orig_tex_ptrs) {
    if (comp == 0 || slot_index < 0 || !target_parent_mat || !IsComponentAlive(comp)) return nullptr;
    void* obj = reinterpret_cast<void*>(comp);
    void* cloned_mid = nullptr;
    InvokeReflectedFunction(
        obj, "CreateDynamicMaterialInstance",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"ElementIndex"})) {
                    Ue54ReflectionReader::WriteIntParam(buf, p, slot_index);
                } else if (ParamNameMatches(p.name, {"SourceMaterial", "Parent"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, target_parent_mat);
                }
            }
        },
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    cloned_mid = Ue54ReflectionReader::ReadPtrParam(buf, p);
                    break;
                }
            }
        });
    if (!cloned_mid || !refl_.IsObjectAlive(cloned_mid)) return nullptr;

    for (const auto& [tname, tptr] : orig_tex_ptrs) {
        if (!tptr || !refl_.IsObjectAlive(tptr)) continue;
        const UeFName pn = refl_.MakeFName(tname);
        if (pn.IsNone()) continue;
        InvokeReflectedFunction(cloned_mid, "SetTextureParameterValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"ParameterName"})) {
                    std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
                } else if (ParamNameMatches(p.name, {"Value"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, tptr);
                }
            }
        });
    }
    for (const auto& sc : orig_scalars) {
        if (skip_scalars.count(ToLowerAscii(sc.name)) > 0) continue;
        const UeFName pn = refl_.MakeFName(sc.name);
        if (pn.IsNone()) continue;
        InvokeReflectedFunction(cloned_mid, "SetScalarParameterValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"ParameterName"})) {
                    std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
                } else if (ParamNameMatches(p.name, {"Value"})) {
                    Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(sc.value));
                }
            }
        });
    }
    for (const auto& vc : orig_vectors) {
        const UeFName pn = refl_.MakeFName(vc.name);
        if (pn.IsNone()) continue;
        InvokeReflectedFunction(cloned_mid, "SetVectorParameterValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"ParameterName"})) {
                    std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
                } else if (ParamNameMatches(p.name, {"Value"})) {
                    std::memcpy(static_cast<uint8_t*>(buf) + p.offset, vc.rgba.data(), sizeof(vc.rgba));
                }
            }
        });
    }

    const uint64_t key = (static_cast<uint64_t>(comp) << 16) ^ static_cast<uint64_t>(slot_index & 0xFFFF);
    bool had_morph_compat = false;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto old_it = mid_cache_.find(key); old_it != mid_cache_.end()) {
            if (old_it->second.mid_weak.expected_ptr && old_it->second.mid_weak.expected_ptr != cloned_mid) {
                RemoveMidPtrTrackingLocked(comp, old_it->second.mid_weak.expected_ptr);
            }
        }
        if (mid_owner_map_.size() >= 4096u) {
            for (auto it = mid_owner_map_.begin(); it != mid_owner_map_.end(); ) {
                const bool mid_ok = !it->second.mid_weak.IsSet() || refl_.ResolveWeak(it->second.mid_weak) == it->first;
                if (!mid_ok || !refl_.ResolveWeak(it->second.comp_weak)) it = mid_owner_map_.erase(it);
                else ++it;
            }
            if (mid_owner_map_.size() >= 4096u) EvictHalfMap(mid_owner_map_);
        }
        const UeWeakObjectHandle comp_w = refl_.MakeWeak(obj);
        const UeWeakObjectHandle mid_w = refl_.MakeWeak(cloned_mid);
        mid_cache_[key] = {comp_w, mid_w};
        auto& owner_entry = mid_owner_map_[cloned_mid];
        owner_entry.comp_weak = comp_w;
        owner_entry.mid_weak = mid_w;
        owner_entry.slot_index = slot_index;
        auto& srec = saved_slot_materials_[key];
        if (srec.translucent_mid_weak.expected_ptr && srec.translucent_mid_weak.expected_ptr != cloned_mid) {
            RemoveMidPtrTrackingLocked(comp, srec.translucent_mid_weak.expected_ptr);
        }
        srec.comp_weak = comp_w;
        srec.translucent_mid_weak = refl_.MakeWeak(cloned_mid);
        srec.translucent_swapped = true;
        srec.active_scalars.clear();
        srec.active_vectors.clear();
        srec.active_textures.clear();
        TrackCompSavedSlotKeyLocked(comp, key);
        TrackCompMidKeyLocked(comp, key);
        TrackCompMidPtrLocked(comp, cloned_mid);
        had_morph_compat = HasLiveMorphCompatLocked(comp, obj);
        AddSavedSlotCompBloomLocked(obj);
    }
    if (had_morph_compat) {
        EnsureMorphTargetCompatibleOnSingleMat(comp, cloned_mid);
    }
    return cloned_mid;
}

bool SpfUe54LiveBridge::SetMaterialSlotOpacity(
    UeComponentHandle comp,
    int slot_index,
    float opacity,
    bool use_translucent_swap,
    const std::string& translucent_parent_path,
    const std::string& opacity_scalar_name) {
    if (comp == 0 || slot_index < 0 || !refl_.Symbols().process_event || !IsComponentAlive(comp)) return false;
    void* obj = reinterpret_cast<void*>(comp);

    const float clamped = std::clamp(opacity, 0.0f, 1.0f);
    std::vector<std::string> fallback_trans_parents;
    std::string prof_op_param;
    std::string prof_masked_param;
    std::vector<std::pair<std::string, float>> reset_scalars;
    const uint64_t key = (static_cast<uint64_t>(comp) << 16) ^ static_cast<uint64_t>(slot_index & 0xFFFF);
    void* orig_mat = nullptr;
    bool was_swapped = false;
    void* existing_tmid = nullptr;
    bool orig_blend_known = false;
    bool orig_is_translucent = false;
    bool translucent_parent_missing = false;
    bool has_applied_opacity = false;
    float prev_opacity = 1.0f;
    std::string cached_trans_param;
    std::string cached_inplace_param;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        fallback_trans_parents = profile_translucent_parents_;
        prof_op_param = profile_opacity_param_;
        prof_masked_param = profile_opacity_masked_param_;
        reset_scalars = profile_translucent_reset_scalars_;
        if (auto sit = saved_slot_materials_.find(key); sit != saved_slot_materials_.end()) {
            if (refl_.ResolveWeak(sit->second.comp_weak) == obj) {
                orig_mat = refl_.ResolveWeak(sit->second.orig_mat_weak);
                was_swapped = sit->second.translucent_swapped;
                existing_tmid = refl_.ResolveWeak(sit->second.translucent_mid_weak);
                orig_blend_known = sit->second.orig_blend_known;
                orig_is_translucent = sit->second.orig_is_translucent;
                const uint64_t now_ms_op = NowSteadyMs();
                translucent_parent_missing =
                    sit->second.translucent_parent_missing &&
                    sit->second.translucent_parent_failed_path == translucent_parent_path &&
                    now_ms_op < sit->second.translucent_parent_failed_ms + kFailedAssetTtlMs;
                has_applied_opacity = sit->second.has_applied_opacity;
                prev_opacity = sit->second.last_opacity;
                cached_trans_param = sit->second.cached_translucent_op_param;
                cached_inplace_param = sit->second.cached_in_place_op_param;
            } else {
                UnpinMaterialRootLocked(sit->second.orig_mat_weak, sit->second.orig_mat_pinned);
                saved_slot_materials_.erase(sit);
                RebuildSavedSlotCompsBloomLocked();
            }
        }
    }

    // Fast-path 0: opacity == 1.0 and slot was NEVER swapped or lowered -> zero work, zero MID creation!
    if (clamped >= 0.999f && !was_swapped && !has_applied_opacity) {
        return true;
    }

    std::string scalar_name = !opacity_scalar_name.empty() ? opacity_scalar_name : prof_op_param;

    // Fast-path 0c: Read UMeshComponent::OverrideMaterials[slot_index] directly from memory (~2ns vs ~15us ProcessEvent)
    // under SEH BEFORE Fast-path 0b so external game C++ slot overwrites heal automatically!
    void* cur_mat = nullptr;
    bool cur_mat_verified = false;
    if (was_swapped && existing_tmid) {
        const CachedCompScuLayout cl = GetOrBuildCompMorphLayout(obj);
        if (cl.override_mats_arr_off != UINT32_MAX) {
            InvokeWithSeh([&]() {
                const auto ov_arr = ReadAt<UeTArray<void*>>(obj, cl.override_mats_arr_off);
                if (IsFastUserPtr(ov_arr.data) && ov_arr.num > 0 && ov_arr.num <= 1024 &&
                    slot_index < ov_arr.num && ov_arr.num <= ov_arr.max) {
                    void* m = ov_arr.data[slot_index];
                    if (m == existing_tmid) {
                        cur_mat = m;
                        cur_mat_verified = true;
                    }
                }
            });
        }
    }

    // Fast-path 0b: Already-swapped translucent MID verified still live on slot with identical opacity -> skip ProcessEvent!
    if (cur_mat_verified && use_translucent_swap && clamped < 0.999f && was_swapped && existing_tmid &&
        has_applied_opacity && std::fabs(prev_opacity - clamped) <= 1e-4f) {
        return true;
    }

    if (!cur_mat_verified) {
        cur_mat = GetMaterialSlotObject(obj, slot_index);
    }
    if (cur_mat && !orig_mat) {
        EnsureOriginalSlotMaterialSaved(comp, slot_index, cur_mat);
        orig_mat = cur_mat;
    }

    // Detect external slot replacement by game code so cached MID assumptions stay 100% accurate.
    if (was_swapped && (!existing_tmid || cur_mat != existing_tmid)) {
        was_swapped = false;
        existing_tmid = nullptr;
        has_applied_opacity = false;
    }

    // Returning to full opacity cleanly restores the original material if we swapped to translucent!
    if (clamped >= 0.999f && was_swapped && orig_mat) {
        InvokeReflectedFunction(obj, "SetMaterial", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"ElementIndex"})) {
                    Ue54ReflectionReader::WriteIntParam(buf, p, slot_index);
                } else if (ParamNameMatches(p.name, {"Material"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, orig_mat);
                }
            }
        });
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto mit = mid_cache_.find(key); mit != mid_cache_.end()) {
            RemoveMidPtrTrackingLocked(comp, mit->second.mid_weak.expected_ptr);
            mid_cache_.erase(mit);
        }
        if (existing_tmid) {
            RemoveMidPtrTrackingLocked(comp, existing_tmid);
        }
        if (auto sit = saved_slot_materials_.find(key); sit != saved_slot_materials_.end()) {
            sit->second.translucent_swapped = false;
            sit->second.translucent_mid_weak = {};
            sit->second.has_applied_opacity = false;
            sit->second.last_opacity = 1.0f;
            sit->second.active_scalars.clear();
            sit->second.active_vectors.clear();
            if (sit->second.active_textures.empty()) {
                // No remaining overrides on this slot: unpin RootSet immediately so repeated 1.0 <-> <1.0 churn leaks 0 pins!
                UnpinMaterialRootLocked(sit->second.orig_mat_weak, sit->second.orig_mat_pinned);
                saved_slot_materials_.erase(sit);
                RebuildSavedSlotCompsBloomLocked();
            }
        }
        return true;
    }

    auto set_mid_scalar = [&](void* mid, const std::string& pname, float val) {
        const UeFName pn = refl_.MakeFName(pname);
        if (pn.IsNone()) return;
        InvokeReflectedFunction(mid, "SetScalarParameterValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"ParameterName"})) {
                    std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
                } else if (ParamNameMatches(p.name, {"Value"})) {
                    Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(val));
                }
            }
        });
    };

    // Fast-path 1: Already swapped translucent MID dragging opacity < 1.0 (0 MI-chain reflection, <5us/slot!)
    if (use_translucent_swap && clamped < 0.999f && was_swapped && existing_tmid && cur_mat == existing_tmid) {
        if (has_applied_opacity && std::fabs(prev_opacity - clamped) <= 1e-4f) {
            return true;
        }
        const std::string& eff_param = !cached_trans_param.empty()
                                           ? cached_trans_param
                                           : (!scalar_name.empty() ? scalar_name : std::string("Opacity"));
        set_mid_scalar(existing_tmid, eff_param, clamped);
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto sit = saved_slot_materials_.find(key); sit != saved_slot_materials_.end()) {
            sit->second.last_opacity = clamped;
            sit->second.has_applied_opacity = true;
        }
        return true;
    }

    // Fast-path 2: Already in-place MID dragging opacity with cached param name (0 MI-chain reflection!)
    if ((!use_translucent_swap || (orig_blend_known && (orig_is_translucent || translucent_parent_missing))) &&
        !was_swapped && !cached_inplace_param.empty()) {
        if (has_applied_opacity && std::fabs(prev_opacity - clamped) <= 1e-4f) {
            return true;
        }
        void* mid = GetOrCreateMid(comp, slot_index);
        if (mid) {
            set_mid_scalar(mid, cached_inplace_param, clamped);
            if (!prof_masked_param.empty() && !EqualsIgnoreCase(cached_inplace_param, prof_masked_param)) {
                set_mid_scalar(mid, prof_masked_param, clamped);
            }
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (auto sit = saved_slot_materials_.find(key); sit != saved_slot_materials_.end()) {
                sit->second.last_opacity = clamped;
                sit->second.has_applied_opacity = (clamped < 0.999f);
            }
            return true;
        }
    }

    // Slow-path (first-time swap or first-time in-place opacity): reflect parent MI chain ONCE & cache!
    std::string orig_parent;
    std::string orig_blend = "Unknown";
    std::vector<UeMaterialScalarParam> orig_scalars;
    std::vector<UeMaterialVectorParam> orig_vectors;
    std::vector<std::pair<std::string, void*>> orig_tex_ptrs;
    if (orig_mat) {
        CollectMaterialInstanceParamsChain(
            orig_mat, orig_parent, orig_blend, &orig_scalars, &orig_vectors, nullptr, &orig_tex_ptrs);
    }
    const bool already_translucent = EqualsIgnoreCase(orig_blend, "Translucent");

    auto auto_detect_opacity_param = [&](void* target_mat, const std::string& preferred) -> std::string {
        if (!target_mat) return preferred.empty() ? std::string("Opacity") : preferred;
        const std::string pref_low = ToLowerAscii(preferred);
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (auto pit = parent_opacity_param_cache_.find(target_mat); pit != parent_opacity_param_cache_.end()) {
                if (refl_.ResolveWeak(pit->second.mat_weak) == target_mat && pit->second.preferred_key == pref_low) {
                    return pit->second.resolved_param;
                }
            }
        }
        std::string dp, db;
        std::vector<UeMaterialScalarParam> dsc;
        CollectMaterialInstanceParamsChain(target_mat, dp, db, &dsc, nullptr, nullptr, nullptr);
        std::string chosen = preferred.empty() ? std::string("Opacity") : preferred;
        bool matched = false;
        if (!preferred.empty()) {
            for (const auto& sc : dsc) {
                if (EqualsIgnoreCase(sc.name, preferred)) { chosen = preferred; matched = true; break; }
            }
        }
        if (!matched) {
            for (const auto& sc : dsc) {
                const std::string low = ToLowerAscii(sc.name);
                if (low.find("opacity") != std::string::npos) { chosen = sc.name; matched = true; break; }
            }
        }
        if (!matched) {
            for (const auto& sc : dsc) {
                const std::string low = ToLowerAscii(sc.name);
                if (low.find("alpha") != std::string::npos) { chosen = sc.name; matched = true; break; }
            }
        }
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (parent_opacity_param_cache_.size() >= 256u) parent_opacity_param_cache_.clear();
        parent_opacity_param_cache_[target_mat] = {refl_.MakeWeak(target_mat), pref_low, chosen};
        return chosen;
    };

    bool tried_translucent_parent_failed = false;
    if (use_translucent_swap && !already_translucent && clamped < 0.999f) {
        void* tmid = nullptr;
        void* resolved_trans_parent = nullptr;
        if (!translucent_parent_path.empty()) {
            resolved_trans_parent = ResolveObjectByPath(translucent_parent_path, false);
        }
        if (!resolved_trans_parent) {
            for (const auto& fb : fallback_trans_parents) {
                resolved_trans_parent = ResolveObjectByPath(fb, false);
                if (resolved_trans_parent) break;
            }
        }
        if (!resolved_trans_parent) {
            tried_translucent_parent_failed = true;
        }
        if (resolved_trans_parent) {
            scalar_name = auto_detect_opacity_param(resolved_trans_parent, scalar_name);
            std::unordered_set<std::string> skip_scalars;
            if (!scalar_name.empty()) skip_scalars.insert(ToLowerAscii(scalar_name));
            if (!prof_masked_param.empty()) skip_scalars.insert(ToLowerAscii(prof_masked_param));
            for (const auto& rs : reset_scalars) skip_scalars.insert(ToLowerAscii(rs.first));
            tmid = CreateClonedMidFromParent(
                comp, slot_index, orig_mat, resolved_trans_parent,
                skip_scalars, orig_scalars, orig_vectors, orig_tex_ptrs);
            if (!tmid || !refl_.IsObjectAlive(tmid)) {
                tmid = nullptr;
            }
        }
        if (tmid && refl_.IsObjectAlive(tmid)) {
            const std::string eff_op = scalar_name.empty() ? std::string("Opacity") : scalar_name;
            set_mid_scalar(tmid, eff_op, clamped);
            for (const auto& rs : reset_scalars) {
                set_mid_scalar(tmid, rs.first, rs.second);
            }
            std::lock_guard<std::mutex> lk(cache_mu_);
            auto& srec = saved_slot_materials_[key];
            srec.comp_weak = refl_.MakeWeak(obj);
            srec.orig_blend_known = true;
            srec.orig_is_translucent = false;
            srec.translucent_parent_missing = false;
            srec.translucent_parent_failed_ms = 0;
            srec.translucent_parent_failed_path.clear();
            srec.cached_translucent_op_param = eff_op;
            srec.has_applied_opacity = true;
            srec.last_opacity = clamped;
            AddSavedSlotCompBloomLocked(obj);
            return true;
        }
    }

    // In-place opacity mode (for already-translucent materials or when user selects Masked/In-Place mode)
    if (was_swapped && orig_mat) {
        InvokeReflectedFunction(obj, "SetMaterial", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"ElementIndex"})) {
                    Ue54ReflectionReader::WriteIntParam(buf, p, slot_index);
                } else if (ParamNameMatches(p.name, {"Material"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, orig_mat);
                }
            }
        });
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto mit = mid_cache_.find(key); mit != mid_cache_.end()) {
            RemoveMidPtrTrackingLocked(comp, mit->second.mid_weak.expected_ptr);
            mid_cache_.erase(mit);
        }
        if (existing_tmid) {
            RemoveMidPtrTrackingLocked(comp, existing_tmid);
        }
        auto& srec = saved_slot_materials_[key];
        srec.comp_weak = refl_.MakeWeak(obj);
        srec.translucent_swapped = false;
        srec.translucent_mid_weak = {};
        srec.active_scalars.clear();
        srec.active_vectors.clear();
        srec.active_textures.clear();
        AddSavedSlotCompBloomLocked(obj);
    }
    void* mid = GetOrCreateMid(comp, slot_index);
    if (!mid) return false;
    const std::string eff_in_place = auto_detect_opacity_param(orig_mat ? orig_mat : mid, scalar_name);
    set_mid_scalar(mid, eff_in_place, clamped);
    if (!prof_masked_param.empty() && !EqualsIgnoreCase(eff_in_place, prof_masked_param)) {
        set_mid_scalar(mid, prof_masked_param, clamped);
    }
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        auto& srec = saved_slot_materials_[key];
        srec.comp_weak = refl_.MakeWeak(obj);
        srec.orig_blend_known = true;
        srec.orig_is_translucent = already_translucent;
        srec.translucent_parent_missing = tried_translucent_parent_failed;
        if (tried_translucent_parent_failed) {
            srec.translucent_parent_failed_ms = NowSteadyMs();
            srec.translucent_parent_failed_path = translucent_parent_path;
        } else {
            srec.translucent_parent_failed_ms = 0;
            srec.translucent_parent_failed_path.clear();
        }
        srec.cached_in_place_op_param = eff_in_place;
        srec.has_applied_opacity = (clamped < 0.999f);
        srec.last_opacity = clamped;
        AddSavedSlotCompBloomLocked(obj);
    }
    return true;
}

bool SpfUe54LiveBridge::RestoreMaterialSlot(UeComponentHandle comp, int slot_index) {
    if (comp == 0 || slot_index < 0 || !refl_.Symbols().process_event || !IsComponentAlive(comp)) return false;
    void* obj = reinterpret_cast<void*>(comp);

    const uint64_t key = (static_cast<uint64_t>(comp) << 16) ^ static_cast<uint64_t>(slot_index & 0xFFFF);
    void* orig_mat = nullptr;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto mit = mid_cache_.find(key); mit != mid_cache_.end()) {
            RemoveMidPtrTrackingLocked(comp, mit->second.mid_weak.expected_ptr);
            mid_cache_.erase(mit);
        }
        auto sit = saved_slot_materials_.find(key);
        if (sit != saved_slot_materials_.end()) {
            if (refl_.ResolveWeak(sit->second.comp_weak) == obj) {
                orig_mat = refl_.ResolveWeak(sit->second.orig_mat_weak);
            }
            if (sit->second.translucent_mid_weak.expected_ptr) {
                RemoveMidPtrTrackingLocked(comp, sit->second.translucent_mid_weak.expected_ptr);
            }
            UnpinMaterialRootLocked(sit->second.orig_mat_weak, sit->second.orig_mat_pinned);
            saved_slot_materials_.erase(sit);
            RebuildSavedSlotCompsBloomLocked();
        }
    }
    if (!orig_mat || !refl_.IsObjectAlive(orig_mat)) return false;
    return InvokeReflectedFunction(obj, "SetMaterial", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"ElementIndex"})) {
                Ue54ReflectionReader::WriteIntParam(buf, p, slot_index);
            } else if (ParamNameMatches(p.name, {"Material"})) {
                Ue54ReflectionReader::WritePtrParam(buf, p, orig_mat);
            }
        }
    });
}

bool SpfUe54LiveBridge::BeginMaterialSlotDissolve(
    UeComponentHandle comp,
    int slot_index,
    const std::string& dissolve_parent_path,
    const std::string& progress_param,
    float initial_value,
    bool has_edge_color,
    const std::string& edge_color_param,
    const std::array<float, 4>& edge_color,
    bool reverse_direction) {
    if (comp == 0 || slot_index < 0 || dissolve_parent_path.empty() ||
        !refl_.Symbols().process_event || !IsComponentAlive(comp)) {
        return false;
    }
    void* obj = reinterpret_cast<void*>(comp);
    void* cur_mat = GetMaterialSlotObject(obj, slot_index);
    if (cur_mat) EnsureOriginalSlotMaterialSaved(comp, slot_index, cur_mat);

    const uint64_t key = (static_cast<uint64_t>(comp) << 16) ^ static_cast<uint64_t>(slot_index & 0xFFFF);
    void* orig_mat = cur_mat;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto sit = saved_slot_materials_.find(key); sit != saved_slot_materials_.end() &&
            refl_.ResolveWeak(sit->second.comp_weak) == obj) {
            if (void* resolved_orig = refl_.ResolveWeak(sit->second.orig_mat_weak)) {
                orig_mat = resolved_orig;
            }
        }
    }

    void* dissolve_parent = ResolveObjectByPath(dissolve_parent_path, false);
    if (!dissolve_parent) {
        std::vector<std::string> fallback_dissolve_parents;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            fallback_dissolve_parents = profile_dissolve_parents_;
        }
        for (const auto& fb : fallback_dissolve_parents) {
            dissolve_parent = ResolveObjectByPath(fb, false);
            if (dissolve_parent) break;
        }
    }
    if (!dissolve_parent) return false;

    std::string orig_parent;
    std::string orig_blend = "Unknown";
    std::vector<UeMaterialScalarParam> orig_scalars;
    std::vector<UeMaterialVectorParam> orig_vectors;
    std::vector<std::pair<std::string, void*>> orig_tex_ptrs;
    if (orig_mat) {
        CollectMaterialInstanceParamsChain(
            orig_mat, orig_parent, orig_blend, &orig_scalars, &orig_vectors, nullptr, &orig_tex_ptrs);
    }
    // Pre-warm dissolve parent's own scalar/vector FNames (e.g. Dissolve, EmissiveColor, SwitchDissolveDir)
    // so SetScalarParameterValue/SetVectorParameterValue below never trigger a full FNamePool linear scan!
    {
        std::string dp, db;
        std::vector<UeMaterialScalarParam> dsc;
        std::vector<UeMaterialVectorParam> dvc;
        CollectMaterialInstanceParamsChain(dissolve_parent, dp, db, &dsc, &dvc, nullptr, nullptr);
    }

    std::unordered_set<std::string> skip_scalars;
    if (!progress_param.empty()) skip_scalars.insert(ToLowerAscii(progress_param));
    void* dmid = CreateClonedMidFromParent(
        comp, slot_index, orig_mat, dissolve_parent,
        skip_scalars, orig_scalars, orig_vectors, orig_tex_ptrs);
    if (!dmid || !refl_.IsObjectAlive(dmid)) return false;

    auto set_scalar = [&](const std::string& pname, float val) {
        const UeFName pn = refl_.MakeFName(pname);
        if (pn.IsNone()) return;
        InvokeReflectedFunction(dmid, "SetScalarParameterValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"ParameterName"})) {
                    std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
                } else if (ParamNameMatches(p.name, {"Value"})) {
                    Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(val));
                }
            }
        });
    };

    if (!progress_param.empty()) {
        set_scalar(progress_param, initial_value);
    }
    if (has_edge_color && !edge_color_param.empty()) {
        const UeFName pn = refl_.MakeFName(edge_color_param);
        if (!pn.IsNone()) {
            InvokeReflectedFunction(dmid, "SetVectorParameterValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"ParameterName"})) {
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
                    } else if (ParamNameMatches(p.name, {"Value"})) {
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, edge_color.data(), sizeof(edge_color));
                    }
                }
            });
        }
    }
    if (reverse_direction) {
        const std::string low_path = ToLowerAscii(dissolve_parent_path);
        set_scalar(low_path.find("flowmap") != std::string::npos
                       ? "2-RevertDissolveDirection"
                       : "SwitchDissolveDir",
                   1.0f);
    }
    return true;
}

void* SpfUe54LiveBridge::FindKismetMaterialLibraryCdo() {
    if (void* cached = refl_.ResolveWeak(cached_kml_cdo_weak_)) {
        return cached;
    }
    void* cdo = nullptr;
    if (refl_.Symbols().static_find_object) {
        cdo = refl_.Symbols().static_find_object(
            nullptr, nullptr, L"/Script/Engine.Default__KismetMaterialLibrary", false);
    }
    if (!cdo) {
        cdo = refl_.FindLoadedObjectByPathOrName("Default__KismetMaterialLibrary", false);
    }
    if (cdo && refl_.IsObjectAlive(cdo)) {
        cached_kml_cdo_weak_ = refl_.MakeWeak(cdo);
        return cdo;
    }
    return nullptr;
}

void SpfUe54LiveBridge::RememberMpcParameterFNames(void* mpc_obj) {
    if (!IsFastUserPtr(mpc_obj) || !refl_.IsObjectAlive(mpc_obj)) return;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = mpc_fnames_warmed_.find(mpc_obj); it != mpc_fnames_warmed_.end()) {
            if (refl_.ResolveWeak(it->second) == mpc_obj) return;
            mpc_fnames_warmed_.erase(it);
        }
    }
    const auto& prof = refl_.Profile();
    auto warm_param_array = [&](const char* prop_name) {
        uint32_t arr_off = 0;
        const void* arr_field = refl_.FindPropertyField(mpc_obj, prop_name, arr_off, nullptr, false);
        if (!arr_field) return;
        const void* inner = refl_.GetArrayPropertyInner(arr_field);
        const void* est = inner ? refl_.GetStructPropertyStruct(inner) : nullptr;
        const int32_t esz = inner ? ReadAt<int32_t>(inner, prof.fprop_element_size) : 0;
        uint32_t name_off = 0;
        if (!est || esz <= 0 || esz > 256 ||
            !refl_.FindPropertyOffset(est, "ParameterName", name_off, nullptr, true)) {
            return;
        }
        const auto* data = ReadAt<const uint8_t*>(mpc_obj, arr_off);
        const int32_t num = ReadAt<int32_t>(mpc_obj, arr_off + 8);
        const int32_t max_n = ReadAt<int32_t>(mpc_obj, arr_off + 12);
        if (!IsFastUserPtr(data) || num <= 0 || num > 1024 || num > max_n) return;
        for (int32_t i = 0; i < num; ++i) {
            const uint8_t* ep = data + static_cast<size_t>(i) * static_cast<size_t>(esz);
            const UeFName fn = ReadAt<UeFName>(ep, name_off);
            if (fn.IsNone()) continue;
            const std::string resolved = refl_.ResolveFName(fn);
            if (!resolved.empty()) refl_.RememberFName(resolved, fn);
        }
    };
    InvokeWithSeh([&]() {
        warm_param_array("ScalarParameters");
        warm_param_array("VectorParameters");
    });
    std::lock_guard<std::mutex> lk(cache_mu_);
    if (mpc_fnames_warmed_.size() >= 128u) mpc_fnames_warmed_.clear();
    mpc_fnames_warmed_[mpc_obj] = refl_.MakeWeak(mpc_obj);
}

bool SpfUe54LiveBridge::SetMpcScalarParam(
    const std::string& mpc_ue_path,
    const std::string& param_name,
    float value) {
    if (mpc_ue_path.empty() || param_name.empty() || !refl_.Symbols().process_event) return false;
    const std::string cache_key = ToLowerAscii(NormalizeUePath(mpc_ue_path)) + "|" + ToLowerAscii(param_name);
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = mpc_scalar_cache_.find(cache_key); it != mpc_scalar_cache_.end() &&
            std::fabs(it->second - value) <= 1e-5f) {
            return true; // O(1) diff-skip: unchanged MPC scalar
        }
    }
    void* kml = FindKismetMaterialLibraryCdo();
    if (!kml) return false;
    void* world = ResolveLiveWorldFast();
    if (!world) world = FindPrimaryPlayerController();
    if (!world) return false;
    void* mpc = ResolveObjectByPath(mpc_ue_path, false);
    if (!mpc) return false;
    // Reflect the MPC's own ScalarParameters/VectorParameters once so MakeFName never triggers a full FNamePool scan!
    RememberMpcParameterFNames(mpc);
    const UeFName pn = refl_.MakeFName(param_name);
    if (pn.IsNone()) return false;
    const bool ok = InvokeReflectedFunction(kml, "SetScalarParameterValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"WorldContextObject"})) {
                Ue54ReflectionReader::WritePtrParam(buf, p, world);
            } else if (ParamNameMatches(p.name, {"Collection"})) {
                Ue54ReflectionReader::WritePtrParam(buf, p, mpc);
            } else if (ParamNameMatches(p.name, {"ParameterName"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
            } else if (ParamNameMatches(p.name, {"ParameterValue", "Value"})) {
                Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(value));
            }
        }
    });
    if (ok) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (mpc_scalar_cache_.size() >= 256u) mpc_scalar_cache_.clear();
        mpc_scalar_cache_[cache_key] = value;
    }
    return ok;
}

bool SpfUe54LiveBridge::SetMpcVectorParam(
    const std::string& mpc_ue_path,
    const std::string& param_name,
    float r, float g, float b, float a) {
    if (mpc_ue_path.empty() || param_name.empty() || !refl_.Symbols().process_event) return false;
    const std::string cache_key = ToLowerAscii(NormalizeUePath(mpc_ue_path)) + "|" + ToLowerAscii(param_name);
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = mpc_vector_cache_.find(cache_key); it != mpc_vector_cache_.end() &&
            std::fabs(it->second[0] - r) <= 1e-5f &&
            std::fabs(it->second[1] - g) <= 1e-5f &&
            std::fabs(it->second[2] - b) <= 1e-5f &&
            std::fabs(it->second[3] - a) <= 1e-5f) {
            return true; // O(1) diff-skip: unchanged MPC vector
        }
    }
    void* kml = FindKismetMaterialLibraryCdo();
    if (!kml) return false;
    void* world = ResolveLiveWorldFast();
    if (!world) world = FindPrimaryPlayerController();
    if (!world) return false;
    void* mpc = ResolveObjectByPath(mpc_ue_path, false);
    if (!mpc) return false;
    RememberMpcParameterFNames(mpc);
    const UeFName pn = refl_.MakeFName(param_name);
    if (pn.IsNone()) return false;
    const float rgba[4] = {r, g, b, a};
    const bool ok = InvokeReflectedFunction(kml, "SetVectorParameterValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"WorldContextObject"})) {
                Ue54ReflectionReader::WritePtrParam(buf, p, world);
            } else if (ParamNameMatches(p.name, {"Collection"})) {
                Ue54ReflectionReader::WritePtrParam(buf, p, mpc);
            } else if (ParamNameMatches(p.name, {"ParameterName"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
            } else if (ParamNameMatches(p.name, {"ParameterValue", "Value"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, rgba, sizeof(rgba));
            }
        }
    });
    if (ok) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (mpc_vector_cache_.size() >= 128u) mpc_vector_cache_.clear();
        mpc_vector_cache_[cache_key] = {r, g, b, a};
    }
    return ok;
}

bool SpfUe54LiveBridge::ExecuteConsoleCommand(const std::string& cmd) {
    if (cmd.empty() || !refl_.Symbols().process_event) return false;
    void* ksl = FindKismetSystemLibraryCdo();
    if (!ksl) return false;
    void* world = ResolveLiveWorldFast();
    void* pc = world ? ResolvePlayerControllerFromWorldFast(world) : FindPrimaryPlayerController();
    if (!world) world = pc;
    if (!world) return false;
    OwnedUeFString cmd_fstr(cmd);
    return InvokeReflectedFunction(
        ksl, "ExecuteConsoleCommand",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"WorldContextObject"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, world);
                } else if (ParamNameMatches(p.name, {"Command"})) {
                    UeFString v = cmd_fstr.View();
                    std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &v, sizeof(UeFString));
                } else if (ParamNameMatches(p.name, {"SpecificPlayer"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, pc);
                }
            }
        });
}

void SpfUe54LiveBridge::SetAntiFadeProfile(const AntiFadeProfileConfig& prof) {
    if (IsReady() &&
        (!anti_fade_float_backups_.empty() || !anti_fade_dither_opt_backups_.empty() ||
         sp_camera_ignore_dither_applied_ || anti_fade_cvar_state_ != 0)) {
        ApplyNativeCameraAntiFade(false);
    }
    anti_fade_profile_ = prof;
    anti_fade_profile_compiled_ = false;
    anti_fade_patched_configs_.clear();
    cached_sp_system_classes_.clear();
    cached_gsm_class_weak_ = {};
    anti_fade_sys_classes_probed_ = false;
    last_antifade_gobj_scan_ms_ = 0;
    anti_fade_empty_diag_logged_ = false;
    anti_fade_mpc_needs_reapply_ = false;
    cached_gsm_sig_valid_ = false;
    anti_fade_diag_mask_ = 0;
    EnsureAntiFadeProfileCompiled();
}

void SpfUe54LiveBridge::EnsureAntiFadeProfileCompiled() {
    if (anti_fade_profile_compiled_) return;
    anti_fade_system_names_.clear();
    cached_sp_systems_.clear();
    anti_fade_groups_.clear();
    anti_fade_ignore_dither_sys_idx_ = SIZE_MAX;

    auto intern_system = [&](const std::string& sys_cls) -> size_t {
        if (sys_cls.empty()) return SIZE_MAX;
        for (size_t i = 0; i < anti_fade_system_names_.size(); ++i) {
            if (EqualsIgnoreCase(anti_fade_system_names_[i], sys_cls)) return i;
        }
        anti_fade_system_names_.push_back(sys_cls);
        cached_sp_systems_.push_back(UeWeakObjectHandle{});
        return anti_fade_system_names_.size() - 1u;
    };

    if (!anti_fade_profile_.ignore_dither_system.empty() && !anti_fade_profile_.ignore_dither_func.empty()) {
        anti_fade_ignore_dither_sys_idx_ = intern_system(anti_fade_profile_.ignore_dither_system);
    }

    for (size_t ri = 0; ri < anti_fade_profile_.field_rules.size(); ++ri) {
        const auto& r = anti_fade_profile_.field_rules[ri];
        if (r.system_class.empty() || r.config_prop.empty() || r.field_prop.empty()) continue;
        const size_t sidx = intern_system(r.system_class);
        size_t gidx = SIZE_MAX;
        for (size_t gi = 0; gi < anti_fade_groups_.size(); ++gi) {
            if (anti_fade_groups_[gi].sys_idx == sidx &&
                EqualsIgnoreCase(anti_fade_groups_[gi].config_prop, r.config_prop)) {
                gidx = gi;
                break;
            }
        }
        if (gidx == SIZE_MAX) {
            gidx = anti_fade_groups_.size();
            CompiledAntiFadeGroup grp;
            grp.sys_idx = sidx;
            grp.config_prop = r.config_prop;
            anti_fade_groups_.push_back(std::move(grp));
        }
        anti_fade_groups_[gidx].rule_indices.push_back(ri);
    }
    anti_fade_profile_compiled_ = true;
}

void SpfUe54LiveBridge::DiscoverSpGameSystemsFast(std::vector<void*>& out_systems) {
    EnsureAntiFadeProfileCompiled();
    const size_t nsys = anti_fade_system_names_.size();
    out_systems.assign(nsys, nullptr);
    if (nsys == 0) return;

    bool any_cached_died = false;
    size_t found_count = 0;
    for (size_t i = 0; i < nsys; ++i) {
        void* p = refl_.ResolveWeak(cached_sp_systems_[i]);
        if (!p && cached_sp_systems_[i].expected_ptr) {
            cached_sp_systems_[i] = {};
            any_cached_died = true;
        }
        out_systems[i] = p;
        if (p) ++found_count;
    }
    if (found_count == nsys) {
        return; // O(1) fast path: all configured game systems already cached!
    }

    const auto& prof = refl_.Profile();
    const auto& syms = refl_.Symbols();
    void* world = ResolveLiveWorldFast();
    void* gi = nullptr;
    void* pc = refl_.ResolveWeak(cached_pc_weak_);
    if (!pc && world) pc = ResolvePlayerControllerFromWorldFast(world);
    void* gsm = refl_.ResolveWeak(cached_gsm_weak_);
    int32_t diag_map_num = -1;
    size_t tmap_valid_entries = 0;
    bool sig_cache_skipped = false;

    auto class_matches_hierarchy = [&](const void* cls_ptr, const std::string& target_name) -> bool {
        const void* cur = cls_ptr;
        for (int depth = 0; cur && depth < 8 && IsFastUserPtr(cur); ++depth) {
            if (!refl_.IsObjectAlive(cur)) break;
            if (EqualsIgnoreCase(refl_.GetObjectName(cur), target_name)) return true;
            cur = ReadAt<const void*>(cur, prof.ustruct_super);
        }
        return false;
    };

    auto scan_gsm_tmaps = [&](void* target_gsm, bool allow_sig_skip) {
        if (!IsFastUserPtr(target_gsm) || !refl_.IsObjectAlive(target_gsm)) return;
        if (off_gsm_map_ == UINT32_MAX) {
            uint32_t off = 0;
            if (refl_.FindPropertyOffset(target_gsm, "m_mapGameSystem", off, nullptr, false)) {
                off_gsm_map_ = off;
            }
        }
        if (off_gsm_collected_map_ == UINT32_MAX) {
            uint32_t off = 0;
            if (refl_.FindPropertyOffset(target_gsm, "CollectedGameSystem", off, nullptr, false)) {
                off_gsm_collected_map_ = off;
            }
        }

        auto compute_tmap_sig = [&](uint32_t map_off, int32_t* out_num) -> uint64_t {
            if (map_off == UINT32_MAX) return 0xA5A5A5A5ULL;
            const uint8_t* map_base = static_cast<const uint8_t*>(target_gsm) + map_off;
            const int32_t array_num = ReadAt<int32_t>(map_base, 0x08);
            if (out_num) *out_num = array_num;
            uint64_t sig = 14695981039346656037ULL ^ static_cast<uint32_t>(array_num);
            sig *= 1099511628211ULL;
            if (array_num > 0 && array_num <= 512) {
                const int32_t num_bits = ReadAt<int32_t>(map_base, 0x28);
                const int32_t max_bits = ReadAt<int32_t>(map_base, 0x2C);
                if (num_bits == array_num && max_bits >= array_num && max_bits <= 4096) {
                    const uint32_t* bit_words = nullptr;
                    if (max_bits <= 128) {
                        bit_words = reinterpret_cast<const uint32_t*>(map_base + 0x10);
                    } else {
                        const auto* sec = ReadAt<const uint32_t*>(map_base, 0x20);
                        if (IsFastUserPtr(sec)) bit_words = sec;
                    }
                    if (bit_words) {
                        const int32_t words = std::min<int32_t>((array_num + 31) / 32, 16);
                        for (int32_t w = 0; w < words; ++w) {
                            sig ^= bit_words[w];
                            sig *= 1099511628211ULL;
                        }
                    }
                }
            }
            return sig;
        };

        const uint64_t cur_map_sig = compute_tmap_sig(off_gsm_map_, &diag_map_num);
        const uint64_t cur_coll_sig = compute_tmap_sig(off_gsm_collected_map_, nullptr);
        if (allow_sig_skip && !any_cached_died &&
            cached_gsm_sig_valid_ &&
            cached_gsm_weak_.expected_ptr == target_gsm &&
            refl_.ResolveWeak(cached_gsm_weak_) == target_gsm &&
            cached_gsm_map_sig_ == cur_map_sig &&
            cached_gsm_collected_sig_ == cur_coll_sig) {
            sig_cache_skipped = true;
            return;
        }

        auto scan_single_tmap_stride = [&](uint32_t map_off, size_t elem_stride) -> size_t {
            if (map_off == UINT32_MAX) return 0;
            const uint8_t* map_base = static_cast<const uint8_t*>(target_gsm) + map_off;
            const uint8_t* elem_data = ReadAt<const uint8_t*>(map_base, 0x00);
            const int32_t array_num = ReadAt<int32_t>(map_base, 0x08);
            const int32_t array_max = ReadAt<int32_t>(map_base, 0x0C);
            if (!IsFastUserPtr(elem_data) || array_num <= 0 || array_num > 512 || array_num > array_max) return 0;

            const uint32_t* bit_words = nullptr;
            const int32_t num_bits = ReadAt<int32_t>(map_base, 0x28);
            const int32_t max_bits = ReadAt<int32_t>(map_base, 0x2C);
            if (num_bits == array_num && max_bits >= array_num && max_bits <= 4096) {
                if (max_bits <= 128) {
                    bit_words = reinterpret_cast<const uint32_t*>(map_base + 0x10);
                } else {
                    const auto* sec = ReadAt<const uint32_t*>(map_base, 0x20);
                    if (IsFastUserPtr(sec)) bit_words = sec;
                }
            }

            size_t valid_pairs = 0;
            for (int32_t i = 0; i < array_num; ++i) {
                if (bit_words) {
                    if ((bit_words[static_cast<size_t>(i) >> 5] & (1u << (static_cast<unsigned>(i) & 31u))) == 0u) {
                        continue;
                    }
                }
                const uint8_t* ep = elem_data + static_cast<size_t>(i) * elem_stride;
                void* key_cls = ReadAt<void*>(ep, 0x00);
                void* sys_obj = ReadAt<void*>(ep, 0x08);
                if (!IsFastUserPtr(key_cls) || !IsFastUserPtr(sys_obj)) continue;
                if (!refl_.IsObjectAlive(key_cls) || !refl_.IsObjectAlive(sys_obj)) continue;
                void* val_cls = refl_.GetObjectClass(sys_obj);
                if (!IsFastUserPtr(val_cls) || !refl_.IsObjectAlive(val_cls)) continue;
                ++valid_pairs;

                for (size_t si = 0; si < nsys; ++si) {
                    if (out_systems[si]) continue;
                    if (class_matches_hierarchy(key_cls, anti_fade_system_names_[si]) ||
                        class_matches_hierarchy(val_cls, anti_fade_system_names_[si])) {
                        out_systems[si] = sys_obj;
                        cached_sp_systems_[si] = refl_.MakeWeak(sys_obj);
                        ++found_count;
                    }
                }
            }
            return valid_pairs;
        };

        auto scan_single_tmap = [&](uint32_t map_off) {
            size_t valid = scan_single_tmap_stride(map_off, 24u);
            if (valid == 0 && map_off != UINT32_MAX) {
                const int32_t arr_n = ReadAt<int32_t>(static_cast<const uint8_t*>(target_gsm) + map_off, 0x08);
                if (arr_n > 0 && arr_n <= 512) {
                    valid = scan_single_tmap_stride(map_off, 32u);
                }
            }
            tmap_valid_entries += valid;
        };

        scan_single_tmap(off_gsm_map_);
        if (found_count < nsys) {
            scan_single_tmap(off_gsm_collected_map_);
        }
        cached_gsm_weak_ = refl_.MakeWeak(target_gsm);
        // Only latch signature skip once the manager actually holds entries or matched systems
        // (prevents an empty login-screen SPGameSystemManager from locking out later discovery!).
        if (tmap_valid_entries > 0 || found_count > 0) {
            cached_gsm_map_sig_ = cur_map_sig;
            cached_gsm_collected_sig_ = cur_coll_sig;
            cached_gsm_sig_valid_ = true;
        }
    };

    // Tier 1 + Tier 2: O(1) GameInstance / PlayerController -> SPGameSystemManager -> m_mapGameSystem
    InvokeWithSeh([&]() {
        if (!gsm) {
            gi = ResolveLiveGameInstanceFast(world);
            if (IsFastUserPtr(gi) && refl_.IsObjectAlive(gi)) {
                if (off_gi_gsm_ == UINT32_MAX) {
                    uint32_t off = 0;
                    if (refl_.FindPropertyOffset(gi, "GameSystemManager", off, nullptr, false)) {
                        off_gi_gsm_ = off;
                    }
                }
                if (off_gi_gsm_ != UINT32_MAX) {
                    void* cand = ReadAt<void*>(gi, off_gi_gsm_);
                    if (IsFastUserPtr(cand) && refl_.IsObjectAlive(cand)) gsm = cand;
                }
            }
        }
        if (!gsm && IsFastUserPtr(pc) && refl_.IsObjectAlive(pc)) {
            if (off_pc_gsm_ == UINT32_MAX) {
                uint32_t off = 0;
                if (refl_.FindPropertyOffset(pc, "GameSystemManager", off, nullptr, false)) {
                    off_pc_gsm_ = off;
                }
            }
            if (off_pc_gsm_ != UINT32_MAX) {
                void* cand = ReadAt<void*>(pc, off_pc_gsm_);
                if (IsFastUserPtr(cand) && refl_.IsObjectAlive(cand)) gsm = cand;
            }
        }
        if (gsm) {
            scan_gsm_tmaps(gsm, true);
        }
    });

    // Tier 3 (Unbreakable fallback): zero-alloc pointer-only GUObjectArray scan when GSM was unreachable,
    // its TMap was empty/layout-changed, or 0 target systems matched (throttled >= 5s; reset on map transition!).
    const bool need_gobj_fallback =
        !sig_cache_skipped && (found_count < nsys) &&
        (!gsm || tmap_valid_entries == 0 || found_count == 0);
    size_t resolved_cls_hits = 0;
    if (need_gobj_fallback && syms.gobjects && prof.gobjects_chunk_size > 0) {
        const uint64_t now_ms = NowSteadyMs();
        if (last_antifade_gobj_scan_ms_ == 0 || (now_ms >= last_antifade_gobj_scan_ms_ + antifade_gobj_backoff_ms_)) {
            last_antifade_gobj_scan_ms_ = now_ms;
            const size_t found_before_scan = found_count;
            const bool had_gsm_before = (gsm != nullptr);
            const int32_t num_elems = std::min<int32_t>(
                ReadAt<int32_t>(syms.gobjects, prof.gobjects_num_elements), 2'000'000);
            const int32_t num_chunks = ReadAt<int32_t>(syms.gobjects, prof.gobjects_num_chunks);
            const auto* chunks = ReadAt<const uint8_t* const*>(syms.gobjects, prof.gobjects_objects_ptr);

            if (num_elems > 0 && IsFastUserPtr(chunks)) {
                // Step 3A: Resolve UClass* for SPGameSystemManager + configured systems ONCE via CDOs
                if (!anti_fade_sys_classes_probed_ || cached_sp_system_classes_.size() != nsys) {
                    cached_sp_system_classes_.resize(nsys);
                    InvokeWithSeh([&]() {
                        for (int32_t i = 0; i < num_elems; ++i) {
                            const uint32_t cidx = static_cast<uint32_t>(i) / prof.gobjects_chunk_size;
                            if (num_chunks > 0 && cidx >= static_cast<uint32_t>(num_chunks)) break;
                            const uint8_t* chunk = chunks[cidx];
                            if (!IsFastUserPtr(chunk)) continue;
                            const uint8_t* item =
                                chunk + static_cast<size_t>(static_cast<uint32_t>(i) % prof.gobjects_chunk_size) *
                                            prof.fuobject_item_size;
                            void* obj = ReadAt<void*>(item, prof.fuobject_item_object);
                            const uint32_t flags = ReadAt<uint32_t>(item, prof.fuobject_item_flags);
                            if (!IsFastUserPtr(obj) || (flags & prof.garbage_flags_mask) != 0) continue;
                            int32_t uflags = 0;
                            if (!SafeReadInt32Raw(static_cast<const uint8_t*>(obj) + prof.uobj_flags, uflags)) continue;
                            if ((static_cast<uint32_t>(uflags) & kUObjDeadFlagsMask) != 0) continue;
                            const bool is_cdo = (static_cast<uint32_t>(uflags) & 0x00000010u) != 0u;
                            if (syms.module_base != 0 && !is_cdo) continue;

                            const std::string name = refl_.GetObjectName(obj);
                            if (name.size() > 9 && std::memcmp(name.data(), "Default__", 9) == 0) {
                                const std::string_view cls_name(name.data() + 9, name.size() - 9);
                                void* cls_ptr = refl_.GetObjectClass(obj);
                                if (!IsFastUserPtr(cls_ptr) || !refl_.IsObjectAlive(cls_ptr)) continue;
                                if (!cached_gsm_class_weak_.IsSet() &&
                                    EqualsIgnoreCase(cls_name, "SPGameSystemManager")) {
                                    cached_gsm_class_weak_ = refl_.MakeWeak(cls_ptr);
                                }
                                for (size_t si = 0; si < nsys; ++si) {
                                    if (!cached_sp_system_classes_[si].IsSet() &&
                                        EqualsIgnoreCase(cls_name, anti_fade_system_names_[si])) {
                                        cached_sp_system_classes_[si] = refl_.MakeWeak(cls_ptr);
                                    }
                                }
                            } else if (syms.module_base == 0 && EqualsIgnoreCase(refl_.GetClassName(obj), "Class")) {
                                if (!cached_gsm_class_weak_.IsSet() &&
                                    EqualsIgnoreCase(name, "SPGameSystemManager")) {
                                    cached_gsm_class_weak_ = refl_.MakeWeak(obj);
                                }
                                for (size_t si = 0; si < nsys; ++si) {
                                    if (!cached_sp_system_classes_[si].IsSet() &&
                                        EqualsIgnoreCase(name, anti_fade_system_names_[si])) {
                                        cached_sp_system_classes_[si] = refl_.MakeWeak(obj);
                                    }
                                }
                            }
                        }
                    });
                }

                void* gsm_cls = refl_.ResolveWeak(cached_gsm_class_weak_);
                std::vector<void*> target_clss(nsys, nullptr);
                if (gsm_cls) ++resolved_cls_hits;
                for (size_t si = 0; si < nsys && si < cached_sp_system_classes_.size(); ++si) {
                    target_clss[si] = refl_.ResolveWeak(cached_sp_system_classes_[si]);
                    if (target_clss[si]) ++resolved_cls_hits;
                }
                if (resolved_cls_hits > 0) {
                    anti_fade_sys_classes_probed_ = true;
                }

                // Step 3B: Zero-alloc pure pointer scan for live SPGameSystemManager & SPGameSystem instances
                if (resolved_cls_hits > 0) {
                    void* found_gsm_via_gobj = nullptr;
                    constexpr uint32_t kSkipFlags = 0x00000010u | 0x00000020u | kUObjDeadFlagsMask;
                    InvokeWithSeh([&]() {
                        for (int32_t i = 0; i < num_elems; ++i) {
                            const uint32_t cidx = static_cast<uint32_t>(i) / prof.gobjects_chunk_size;
                            if (num_chunks > 0 && cidx >= static_cast<uint32_t>(num_chunks)) break;
                            const uint8_t* chunk = chunks[cidx];
                            if (!IsFastUserPtr(chunk)) continue;
                            const uint8_t* item =
                                chunk + static_cast<size_t>(static_cast<uint32_t>(i) % prof.gobjects_chunk_size) *
                                            prof.fuobject_item_size;
                            void* obj = ReadAt<void*>(item, prof.fuobject_item_object);
                            const uint32_t flags = ReadAt<uint32_t>(item, prof.fuobject_item_flags);
                            if (!IsFastUserPtr(obj) || (flags & prof.garbage_flags_mask) != 0) continue;
                            int32_t uflags = 0;
                            if (!SafeReadInt32Raw(static_cast<const uint8_t*>(obj) + prof.uobj_flags, uflags)) continue;
                            if ((static_cast<uint32_t>(uflags) & kSkipFlags) != 0) continue;

                            const void* cur = refl_.GetObjectClass(obj);
                            for (int depth = 0; depth < 6 && IsFastUserPtr(cur); ++depth) {
                                if (!gsm && !found_gsm_via_gobj && gsm_cls && cur == gsm_cls) {
                                    found_gsm_via_gobj = obj;
                                    cached_gsm_weak_ = refl_.MakeWeak(obj);
                                }
                                for (size_t si = 0; si < nsys; ++si) {
                                    if (!out_systems[si] && target_clss[si] && cur == target_clss[si]) {
                                        out_systems[si] = obj;
                                        cached_sp_systems_[si] = refl_.MakeWeak(obj);
                                        ++found_count;
                                    }
                                }
                                if (prof.ustruct_super == 0) break;
                                cur = ReadAt<const void*>(cur, prof.ustruct_super);
                            }
                            if ((gsm || found_gsm_via_gobj) && found_count == nsys) break;
                        }
                    });
                    if (!gsm && found_gsm_via_gobj) {
                        gsm = found_gsm_via_gobj;
                        if (found_count < nsys) {
                            InvokeWithSeh([&]() { scan_gsm_tmaps(gsm, false); });
                        }
                    }
                }
            }
            if (found_count > found_before_scan || (!had_gsm_before && gsm != nullptr)) {
                antifade_gobj_backoff_ms_ = 5000u;
            } else {
                // Exponential backoff (5s -> 10s -> 20s -> 30s) when full GUObjectArray scan finds nothing!
                antifade_gobj_backoff_ms_ = std::min<uint64_t>(antifade_gobj_backoff_ms_ * 2u, 30000u);
            }
        }
    }

    if (found_count == 0 && !anti_fade_empty_diag_logged_ && CurrentGObjectsCount() > 60000) {
        anti_fade_empty_diag_logged_ = true;
        SpfLogger::Instance().Log(
            LogLevel::Warn, "UE54",
            "AntiFade discovered 0 game systems (gobj=%d world=0x%llX gi=0x%llX pc=0x%llX gsm=0x%llX map_off=0x%X map_num=%d cls_hits=%zu/%zu)",
            CurrentGObjectsCount(),
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(world)),
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(gi)),
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pc)),
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(gsm)),
            off_gsm_map_ == UINT32_MAX ? 0u : off_gsm_map_,
            diag_map_num,
            resolved_cls_hits,
            nsys + 1u);
    }
}

bool SpfUe54LiveBridge::ApplyPrimitiveDitherByCameraOption(bool disable_fade, uint32_t& io_patched_count) {
    // Silver Palace BasePass shader checks UPrimitiveComponent::DitherByCameraOption (EDitherByCameraOption):
    //   0 = FollowMesh, 1 = ForceOn, 2 = ForceOff.
    // Shipping builds ignore ExecuteConsoleCommand("r.DitherByCamera 0"), so calling
    // UPrimitiveComponent::SetDitherByCameraOption(2) directly updates FPrimitiveSceneProxy via MarkRenderStateDirty()!
    constexpr uint8_t kDitherByCameraForceOff = 2u;

    auto invoke_set_dither_opt = [&](void* comp, uint8_t opt) -> bool {
        if (!IsFastUserPtr(comp) || !refl_.IsObjectAlive(comp)) return false;
        bool ok = false;
        if (refl_.Symbols().process_event) {
            ok = InvokeReflectedFunction(
                comp, "SetDitherByCameraOption",
                [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (ParamNameMatches(p.name, {"NewOption", "Option", "InOption"})) {
                            Ue54ReflectionReader::WriteIntParam(buf, p, static_cast<int64_t>(opt));
                        }
                    }
                });
        }
        if (!ok && off_prim_dither_opt_ != UINT32_MAX) {
            WriteAt<uint8_t>(comp, off_prim_dither_opt_, opt);
            ok = true;
        }
        return ok;
    };

    if (!disable_fade) {
        bool restored_any = false;
        for (const auto& rec : anti_fade_dither_opt_backups_) {
            void* comp = refl_.ResolveWeak(rec.comp_weak);
            if (!comp) continue;
            if (invoke_set_dither_opt(comp, rec.orig_opt)) {
                ++io_patched_count;
                restored_any = true;
            }
        }
        if (!anti_fade_dither_opt_backups_.empty()) {
            anti_fade_dither_opt_backups_.clear();
            restored_any = true;
        }
        anti_fade_dither_opt_patched_.clear();
        return restored_any;
    }

    const auto& prof = refl_.Profile();
    auto is_primitive_comp = [&](void* comp) -> bool {
        const void* cls = refl_.GetObjectClass(comp);
        if (!IsFastUserPtr(cls) || !refl_.IsObjectAlive(cls)) return false;
        if (primitive_component_class_ != nullptr) {
            const void* cur = cls;
            for (int depth = 0; depth < 12 && IsFastUserPtr(cur); ++depth) {
                if (cur == primitive_component_class_) return true;
                if (prof.ustruct_super == 0) break;
                cur = ReadAt<const void*>(cur, prof.ustruct_super);
            }
            return false;
        }
        if (LookupCachedFunction(cls, "SetDitherByCameraOption") != nullptr) return true;
        uint32_t probe_off = 0;
        int32_t probe_esz = 0;
        return refl_.FindPropertyOffset(comp, "DitherByCameraOption", probe_off, &probe_esz, false) && probe_esz == 1;
    };

    // 1) Fast O(N) drift check on already-backed-up components (~1ns/comp, 0 ProcessEvents in steady state!)
    //    Also compacts dead weak handles in-place so the 512-entry cap NEVER gets poisoned over long open-world play!
    bool any_active = false;
    bool pruned_dead_dither = false;
    size_t write_idx = 0;
    volatile size_t scan_i = 0;
    const size_t total_dither = anti_fade_dither_opt_backups_.size();
    InvokeWithSeh([&]() {
        for (size_t i = 0; i < total_dither; ++i) {
            scan_i = i + 1u;
            const auto& rec = anti_fade_dither_opt_backups_[i];
            void* comp = refl_.ResolveWeak(rec.comp_weak);
            if (!comp) {
                anti_fade_dither_opt_patched_.erase(rec.comp_weak.expected_ptr);
                pruned_dead_dither = true;
                continue;
            }
            if (write_idx != i) anti_fade_dither_opt_backups_[write_idx] = rec;
            ++write_idx;
            any_active = true;
            const uint8_t cur = ReadAt<uint8_t>(comp, rec.offset);
            if (cur != kDitherByCameraForceOff) {
                invoke_set_dither_opt(comp, kDitherByCameraForceOff);
            }
        }
    });
    if (pruned_dead_dither) {
        // If SEH terminated mid-loop, preserve untouched tail entries safely with zero duplicates!
        const size_t reached = scan_i;
        for (size_t i = reached; i < total_dither; ++i) {
            if (write_idx != i) anti_fade_dither_opt_backups_[write_idx] = anti_fade_dither_opt_backups_[i];
            ++write_idx;
        }
        anti_fade_dither_opt_backups_.resize(write_idx);
    }

    // 2) Gather active PlayerPawn + tracked components and their owner actors
    std::vector<void*> actors;
    std::vector<void*> direct_comps;
    std::unordered_set<void*> seen_actors;
    auto add_actor = [&](void* actor) {
        if (IsFastUserPtr(actor) && refl_.IsObjectAlive(actor) && seen_actors.insert(actor).second &&
            actors.size() < 32u) {
            actors.push_back(actor);
        }
    };

    if (void* pawn = GetCachedPlayerPawn()) {
        add_actor(pawn);
    } else if (void* pc = refl_.ResolveWeak(cached_pc_weak_)) {
        if (off_pc_pawn_ != UINT32_MAX) {
            void* raw_pawn = ReadAt<void*>(pc, off_pc_pawn_);
            if (IsFastUserPtr(raw_pawn) && refl_.IsObjectAlive(raw_pawn)) add_actor(raw_pawn);
        }
    }
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        for (const auto& kv : component_weaks_) {
            if (direct_comps.size() >= 64u) break;
            if (void* tc = refl_.ResolveWeak(kv.second)) {
                direct_comps.push_back(tc);
            }
        }
    }
    for (void* tc : direct_comps) {
        add_actor(refl_.GetObjectOuter(tc));
    }

    auto patch_prim = [&](void* comp) {
        if (!IsFastUserPtr(comp) || !refl_.IsObjectAlive(comp)) return;
        auto it = anti_fade_dither_opt_patched_.find(comp);
        if (it != anti_fade_dither_opt_patched_.end() && refl_.ResolveWeak(it->second) == comp) {
            return; // Already tracked & drift-checked above!
        }
        if (!is_primitive_comp(comp)) return;
        if (off_prim_dither_opt_ == UINT32_MAX) {
            uint32_t off = 0;
            int32_t esz = 0;
            if (!refl_.FindPropertyOffset(comp, "DitherByCameraOption", off, &esz, false) || esz != 1) {
                return;
            }
            off_prim_dither_opt_ = off;
        }
        const uint8_t cur_opt = ReadAt<uint8_t>(comp, off_prim_dither_opt_);
        if (cur_opt == kDitherByCameraForceOff) return;
        if (anti_fade_dither_opt_backups_.size() >= 512u) return;
        if (invoke_set_dither_opt(comp, kDitherByCameraForceOff)) {
            const UeWeakObjectHandle w = refl_.MakeWeak(comp);
            anti_fade_dither_opt_backups_.push_back({w, off_prim_dither_opt_, cur_opt});
            anti_fade_dither_opt_patched_[comp] = w;
            ++io_patched_count;
            any_active = true;
        }
    };

    // 3) Traverse RootComponent -> recursive USceneComponent::AttachChildren (zero UE TArray return leaks!)
    InvokeWithSeh([&]() {
        std::unordered_set<void*> visited_comps;
        std::vector<void*> stack;
        stack.reserve(32u);

        for (void* actor : actors) {
            uint32_t root_off = off_actor_root_comp_;
            if (root_off == UINT32_MAX) {
                if (!refl_.FindPropertyOffset(actor, "RootComponent", root_off, nullptr, false)) continue;
                off_actor_root_comp_ = root_off;
            }
            void* root = ReadAt<void*>(actor, root_off);
            if (!IsFastUserPtr(root) || !refl_.IsObjectAlive(root)) continue;
            if (visited_comps.insert(root).second) stack.push_back(root);
        }
        for (void* tc : direct_comps) {
            if (visited_comps.insert(tc).second) stack.push_back(tc);
        }

        size_t walked = 0;
        while (!stack.empty() && walked < 256u) {
            void* sc = stack.back();
            stack.pop_back();
            ++walked;
            if (!IsFastUserPtr(sc) || !refl_.IsObjectAlive(sc)) continue;

            patch_prim(sc);

            if (off_scene_attach_children_ == UINT32_MAX) {
                uint32_t off = 0;
                if (refl_.FindPropertyOffset(sc, "AttachChildren", off, nullptr, false)) {
                    off_scene_attach_children_ = off;
                }
            }
            if (off_scene_attach_children_ != UINT32_MAX) {
                const auto children = ReadAt<UeTArray<void*>>(sc, off_scene_attach_children_);
                if (IsFastUserPtr(children.data) && children.num > 0 && children.num <= 128 &&
                    children.num <= children.max) {
                    for (int32_t ci = 0; ci < children.num; ++ci) {
                        void* ch = children.data[ci];
                        if (IsFastUserPtr(ch) && refl_.IsObjectAlive(ch) && visited_comps.insert(ch).second) {
                            stack.push_back(ch);
                        }
                    }
                }
            }
        }
    });

    return any_active;
}

bool SpfUe54LiveBridge::ApplyNativeCameraAntiFade(bool disable_fade) {
    if (!IsReady()) return false;
    EnsureAntiFadeProfileCompiled();

    std::vector<void*> systems;
    DiscoverSpGameSystemsFast(systems);
    void* cam_sys = (anti_fade_ignore_dither_sys_idx_ < systems.size())
                        ? systems[anti_fade_ignore_dither_sys_idx_]
                        : nullptr;

    auto invoke_set_ignore_dither = [&](bool ignore) -> bool {
        if (!cam_sys || anti_fade_profile_.ignore_dither_func.empty() ||
            !refl_.IsObjectAlive(cam_sys) || !refl_.Symbols().process_event) {
            return false;
        }
        const int64_t reason_val = anti_fade_profile_.ignore_dither_reason;
        return InvokeReflectedFunction(
            cam_sys, anti_fade_profile_.ignore_dither_func,
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"In_IgnoreDither", "bIgnoreDither", "IgnoreDither"})) {
                        Ue54ReflectionReader::WriteBoolParam(buf, p, ignore);
                    } else if (ParamNameMatches(p.name, {"Reason"})) {
                        Ue54ReflectionReader::WriteIntParam(buf, p, reason_val);
                    }
                }
            });
    };

    if (!disable_fade) {
        bool restored_any = false;
        if (sp_camera_ignore_dither_applied_) {
            invoke_set_ignore_dither(false);
            sp_camera_ignore_dither_applied_ = false;
            restored_any = true;
        }
        size_t restored_fields = 0;
        InvokeWithSeh([&]() {
            for (const auto& rec : anti_fade_float_backups_) {
                void* obj = refl_.ResolveWeak(rec.obj_weak);
                if (!obj) continue;
                WriteAt<float>(obj, rec.offset, rec.orig_value);
                ++restored_fields;
            }
        });
        if (!anti_fade_float_backups_.empty()) {
            anti_fade_float_backups_.clear();
            restored_any = true;
        }
        anti_fade_patched_configs_.clear();
        uint32_t restored_dither_opt = 0;
        if (ApplyPrimitiveDitherByCameraOption(false, restored_dither_opt)) {
            restored_any = true;
        }
        if (anti_fade_cvar_state_ != 0) {
            for (const auto& cv : anti_fade_profile_.cvars) {
                if (!cv.name.empty() && !cv.restore_value.empty()) {
                    ExecuteConsoleCommand(cv.name + " " + cv.restore_value);
                }
            }
            anti_fade_cvar_state_ = 0;
            restored_any = true;
        }
        anti_fade_mpc_needs_reapply_ = false;
        anti_fade_diag_mask_ = 0;
        if (restored_any) {
            SpfLogger::Instance().Log(
                LogLevel::Info, "UE54",
                "Native anti-fade disabled & restored (fields=%zu dither_opt=%u cvars=%zu)",
                restored_fields, restored_dither_opt, anti_fade_profile_.cvars.size());
        }
        return restored_any;
    }

    // ---- Enable data-driven multi-layer anti-fade (configured by game_profile.ini [AntiFade]) ----
    bool applied_any = false;
    uint32_t new_diag_bits = 0;
    std::string diag_detail;

    auto append_diag = [&](const char* fmt, ...) {
        char tmp[192];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(tmp, sizeof(tmp), fmt, ap);
        va_end(ap);
        if (!diag_detail.empty()) diag_detail += ' ';
        diag_detail += tmp;
    };

    auto patch_float_field = [&](void* obj, uint32_t byte_off, float target_val, const std::string* tag) -> bool {
        if (!IsFastUserPtr(obj) || !refl_.IsObjectAlive(obj)) return false;
        const float cur = ReadAt<float>(obj, byte_off);
        bool have_backup = false;
        for (const auto& b : anti_fade_float_backups_) {
            if (b.obj_weak.expected_ptr == obj && b.offset == byte_off && refl_.ResolveWeak(b.obj_weak) == obj) {
                have_backup = true;
                break;
            }
        }
        if (!have_backup) {
            AntiFadeFloatBackup b;
            b.obj_weak = refl_.MakeWeak(obj);
            b.offset = byte_off;
            b.orig_value = cur;
            b.target_value = target_val;
            anti_fade_float_backups_.push_back(b);
            if (tag) append_diag("%s=%.3g->%.3g", tag->c_str(), static_cast<double>(cur), static_cast<double>(target_val));
        }
        if (std::fabs(cur - target_val) > 1e-4f) {
            WriteAt<float>(obj, byte_off, target_val);
        }
        return true;
    };

    auto patch_obj_float = [&](void* obj, const std::string& prop_name, float target_val, const std::string* tag) -> bool {
        uint32_t off = 0;
        int32_t esz = 0;
        if (!refl_.FindPropertyOffset(obj, prop_name, off, &esz, false) || esz != 4) return false;
        return patch_float_field(obj, off, target_val, tag);
    };

    auto patch_struct_float = [&](void* obj, const std::string& struct_prop, const std::string& sub_prop, float target_val, const std::string* tag) -> bool {
        uint32_t s_off = 0;
        const void* s_field = refl_.FindPropertyField(obj, struct_prop, s_off, nullptr, false);
        if (!s_field) return false;
        const void* st = refl_.GetStructPropertyStruct(s_field);
        if (!st) return false;
        uint32_t sub_off = 0;
        int32_t sub_esz = 0;
        if (!refl_.FindPropertyOffset(st, sub_prop, sub_off, &sub_esz, true) || sub_esz != 4) return false;
        return patch_float_field(obj, s_off + sub_off, target_val, tag);
    };

    auto is_cfg_already_patched = [&](void* cfg) -> bool {
        if (!cfg) return true;
        auto it = anti_fade_patched_configs_.find(cfg);
        return it != anti_fade_patched_configs_.end() && refl_.ResolveWeak(it->second) == cfg;
    };

    // Layer 1: Camera system ignore-dither UFunction (e.g. SPCameraGameSystem::SetIgnoreDither(true, 3))
    if (invoke_set_ignore_dither(true)) {
        sp_camera_ignore_dither_applied_ = true;
        applied_any = true;
        if ((anti_fade_diag_mask_ & 1u) == 0u) {
            new_diag_bits |= 1u;
            append_diag("%s.%s(1,%lld)=ok",
                        anti_fade_profile_.ignore_dither_system.c_str(),
                        anti_fade_profile_.ignore_dither_func.c_str(),
                        static_cast<long long>(anti_fade_profile_.ignore_dither_reason));
        }
    }

    // Layer 2-5: Data-driven live SPGameSystem -> Config DataAsset float patches
    InvokeWithSeh([&]() {
        // Fast O(N_fields) re-assert over already-reflected config fields: ZERO FindPropertyOffset, ZERO ResolveFName!
        for (const auto& rec : anti_fade_float_backups_) {
            void* obj = refl_.ResolveWeak(rec.obj_weak);
            if (!obj) continue;
            applied_any = true;
            const float cur = ReadAt<float>(obj, rec.offset);
            if (std::fabs(cur - rec.target_value) > 1e-4f) {
                WriteAt<float>(obj, rec.offset, rec.target_value);
            }
        }

        for (size_t gi = 0; gi < anti_fade_groups_.size(); ++gi) {
            auto& grp = anti_fade_groups_[gi];
            if (grp.sys_idx >= systems.size()) continue;
            void* sys_obj = systems[grp.sys_idx];
            if (!IsFastUserPtr(sys_obj) || !refl_.IsObjectAlive(sys_obj)) continue;
            if (grp.cached_cfg_prop_off == UINT32_MAX) {
                uint32_t off = 0;
                if (!refl_.FindPropertyOffset(sys_obj, grp.config_prop, off, nullptr, false)) continue;
                grp.cached_cfg_prop_off = off;
            }
            void* cfg_obj = ReadAt<void*>(sys_obj, grp.cached_cfg_prop_off);
            if (!IsFastUserPtr(cfg_obj) || !refl_.IsObjectAlive(cfg_obj)) continue;
            if (is_cfg_already_patched(cfg_obj)) continue;

            const uint32_t diag_bit = (gi < 28u) ? (1u << (gi + 1u)) : 0u;
            const bool log_new = (diag_bit != 0u) && ((anti_fade_diag_mask_ & diag_bit) == 0u);
            bool ok = false;
            for (size_t ri : grp.rule_indices) {
                const auto& r = anti_fade_profile_.field_rules[ri];
                const std::string tag = log_new ? (r.config_prop + "." + r.field_prop) : std::string{};
                const std::string* tag_ptr = log_new ? &tag : nullptr;
                if (r.struct_prop.empty()) {
                    ok |= patch_obj_float(cfg_obj, r.field_prop, r.target_value, tag_ptr);
                } else {
                    ok |= patch_struct_float(cfg_obj, r.struct_prop, r.field_prop, r.target_value, tag_ptr);
                }
            }
            if (ok) {
                anti_fade_patched_configs_[cfg_obj] = refl_.MakeWeak(cfg_obj);
                applied_any = true;
                if (log_new) new_diag_bits |= diag_bit;
            }
        }
    });

    // Layer 5B: Direct per-component UPrimitiveComponent::SetDitherByCameraOption(ForceOff=2)
    // Bypasses Shipping-locked r.DitherByCamera CVar on PlayerPawn head/hair/face/body/weapon + tracked comps!
    uint32_t patched_dither_opt = 0;
    if (ApplyPrimitiveDitherByCameraOption(true, patched_dither_opt)) {
        applied_any = true;
    }
    if (patched_dither_opt > 0u) {
        constexpr uint32_t kDitherOptBit = 1u << 29;
        if ((anti_fade_diag_mask_ & kDitherOptBit) == 0u) {
            new_diag_bits |= kDitherOptBit;
            append_diag("DitherOpt=%u", patched_dither_opt);
        }
    }

    // Layer 6: Global UE renderer camera-dither CVars (once per enable / map load)
    if (anti_fade_cvar_state_ != 1 && !anti_fade_profile_.cvars.empty()) {
        int ok_cnt = 0;
        for (const auto& cv : anti_fade_profile_.cvars) {
            if (!cv.name.empty() && !cv.disable_value.empty()) {
                if (ExecuteConsoleCommand(cv.name + " " + cv.disable_value)) ++ok_cnt;
            }
        }
        if (ok_cnt > 0) {
            anti_fade_cvar_state_ = 1;
            applied_any = true;
            constexpr uint32_t kCvarBit = 1u << 30;
            if ((anti_fade_diag_mask_ & kCvarBit) == 0u) {
                new_diag_bits |= kCvarBit;
                append_diag("CVars=%d/%zu", ok_cnt, anti_fade_profile_.cvars.size());
            }
        }
    }

    // Whenever ANY game system/config (bits 0..28) is newly discovered/patched (e.g., SPRoleManagerSystem
    // spawning after map load and writing CameraDitherRadiusWS=100 into MPC_Weather), erase our anti-fade MPC
    // cache entries and signal SpfUeRuntime::ReassertCameraAntiFade() to re-push MPC_Weather / MPC_Weather_Local!
    if ((new_diag_bits & 0x1FFFFFFFu) != 0u) {
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            for (const auto& rule : anti_fade_profile_.mpc_scalars) {
                if (rule.asset_path.empty() || rule.param_name.empty()) continue;
                const std::string cache_key =
                    ToLowerAscii(NormalizeUePath(rule.asset_path)) + "|" + ToLowerAscii(rule.param_name);
                mpc_scalar_cache_.erase(cache_key);
            }
        }
        anti_fade_mpc_needs_reapply_ = true;
    }

    if (new_diag_bits != 0u) {
        anti_fade_diag_mask_ |= new_diag_bits;
        SpfLogger::Instance().Log(
            LogLevel::Info, "UE54",
            "Native anti-fade active (mask=0x%X): %s",
            anti_fade_diag_mask_, diag_detail.c_str());
    }
    return applied_any;
}

bool SpfUe54LiveBridge::ConsumeAntiFadeMpcNeedsReapply() {
    const bool v = anti_fade_mpc_needs_reapply_;
    anti_fade_mpc_needs_reapply_ = false;
    return v;
}

void SpfUe54LiveBridge::InvalidateAntiFadeMpcCache() {
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        for (const auto& rule : anti_fade_profile_.mpc_scalars) {
            if (rule.asset_path.empty() || rule.param_name.empty()) continue;
            const std::string cache_key =
                ToLowerAscii(NormalizeUePath(rule.asset_path)) + "|" + ToLowerAscii(rule.param_name);
            mpc_scalar_cache_.erase(cache_key);
        }
    }
    if (anti_fade_cvar_state_ == 1) {
        anti_fade_cvar_state_ = 2; // Force re-apply CVars on next ApplyNativeCameraAntiFade(true)
    }
}

std::string SpfUe54LiveBridge::BuildUpdateResilienceDiagnostics() const {
    const auto& prof = refl_.Profile();
    std::string out;
    char buf[512];
    out += "\n[ABI Calibration & Update Resilience]\n";
    uint32_t mi_cuf = UINT32_MAX;
    uint32_t morph_bit = 0x20u;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        mi_cuf = mi_cached_usage_flags_off_;
        if (profile_morph_usage_bit_override_ != 0u) morph_bit = profile_morph_usage_bit_override_;
    }
    std::snprintf(buf, sizeof(buf),
                  "  UStruct: Super=0x%X Children=0x%X ChildProps=0x%X | FField: Next=0x%X Name=0x%X Off=0x%X\n"
                  "  UFunction: Flags=0x%X ParmsSize=0x%X NativeFunc=0x%X | ProcessEvent=vt[%u]\n"
                  "  Reflected: SkinnedAsset=0x%X CDO=0x%X MiCachedUsageFlags=0x%X MorphBit=0x%X\n",
                  prof.ustruct_super, prof.ustruct_children, prof.ustruct_child_properties,
                  prof.ffield_next, prof.ffield_name, prof.fprop_offset_internal,
                  prof.ufunc_flags, prof.ufunc_parms_size, prof.ufunc_native_ptr,
                  prof.vtable_process_event,
                  prof.skinned_mesh_asset,
                  prof.uclass_cdo == UINT32_MAX ? 0u : prof.uclass_cdo,
                  mi_cuf == UINT32_MAX ? 0u : mi_cuf,
                  morph_bit);
    out += buf;

    std::snprintf(buf, sizeof(buf),
                  "  AntiFade: configured_systems=%zu field_rules=%zu cvars=%zu mpcs=%zu | live_backups=%zu dither_opt=%zu ignore_dither=%d cvar_state=%d\n",
                  anti_fade_system_names_.size(),
                  anti_fade_profile_.field_rules.size(),
                  anti_fade_profile_.cvars.size(),
                  anti_fade_profile_.mpc_scalars.size(),
                  anti_fade_float_backups_.size(),
                  anti_fade_dither_opt_backups_.size(),
                  sp_camera_ignore_dither_applied_ ? 1 : 0,
                  anti_fade_cvar_state_);
    out += buf;

    if (!anti_fade_system_names_.empty()) {
        out += "  AntiFade Systems:";
        for (size_t i = 0; i < anti_fade_system_names_.size(); ++i) {
            const bool alive = (i < cached_sp_systems_.size()) && (refl_.ResolveWeak(cached_sp_systems_[i]) != nullptr);
            out += " " + anti_fade_system_names_[i] + (alive ? "=LIVE" : "=absent");
        }
        out += "\n";
    }

    // List live SPGameSystem classes currently registered in SPGameSystemManager so future game patches
    // that rename a system can be updated in game_profile.ini without reverse engineering!
    void* gsm = refl_.ResolveWeak(cached_gsm_weak_);
    if (IsFastUserPtr(gsm) && off_gsm_map_ != UINT32_MAX) {
        std::vector<std::string> live_sys_names;
        InvokeWithSeh([&]() {
            const uint8_t* map_base = static_cast<const uint8_t*>(gsm) + off_gsm_map_;
            const uint8_t* elem_data = ReadAt<const uint8_t*>(map_base, 0x00);
            const int32_t array_num = ReadAt<int32_t>(map_base, 0x08);
            const int32_t array_max = ReadAt<int32_t>(map_base, 0x0C);
            if (!IsFastUserPtr(elem_data) || array_num <= 0 || array_num > 512 || array_num > array_max) return;
            const uint32_t* bit_words = nullptr;
            const int32_t num_bits = ReadAt<int32_t>(map_base, 0x28);
            const int32_t max_bits = ReadAt<int32_t>(map_base, 0x2C);
            if (num_bits == array_num && max_bits >= array_num && max_bits <= 4096) {
                if (max_bits <= 128) bit_words = reinterpret_cast<const uint32_t*>(map_base + 0x10);
                else {
                    const auto* sec = ReadAt<const uint32_t*>(map_base, 0x20);
                    if (IsFastUserPtr(sec)) bit_words = sec;
                }
            }
            for (int32_t i = 0; i < array_num && live_sys_names.size() < 48u; ++i) {
                if (bit_words && (bit_words[static_cast<size_t>(i) >> 5] & (1u << (static_cast<unsigned>(i) & 31u))) == 0u) {
                    continue;
                }
                void* sys_obj = ReadAt<void*>(elem_data + static_cast<size_t>(i) * 24u, 0x08);
                if (!IsFastUserPtr(sys_obj) || !refl_.IsObjectAlive(sys_obj)) continue;
                const std::string cn = refl_.GetClassName(sys_obj);
                if (!cn.empty()) live_sys_names.push_back(cn);
            }
        });
        if (!live_sys_names.empty()) {
            out += "  Live GameSystems (" + std::to_string(live_sys_names.size()) + "): ";
            for (size_t i = 0; i < live_sys_names.size(); ++i) {
                if (i > 0) out += ", ";
                out += live_sys_names[i];
            }
            out += "\n";
        }
    }

    size_t suppressed_uid_count = 0;
    for (const auto& rec : hidden_uid_targets_) {
        if (rec.suppressed) ++suppressed_uid_count;
    }
    std::snprintf(buf, sizeof(buf),
                  "  HideUid: active=%d configured_rules=%zu groups=%zu hidden_widgets=%zu vis_off=0x%X\n",
                  hide_uid_active_.load(std::memory_order_acquire) ? 1 : 0,
                  hide_uid_profile_.widget_rules.size(),
                  hide_uid_groups_.size(),
                  suppressed_uid_count,
                  off_uwidget_visibility_ == UINT32_MAX ? 0u : off_uwidget_visibility_);
    out += buf;
    if (!hide_uid_groups_.empty()) {
        out += "  HideUid Classes:";
        for (const auto& g : hide_uid_groups_) {
            const bool resolved = (g.cached_cls_weak.expected_ptr != nullptr) &&
                                  (refl_.ResolveWeak(g.cached_cls_weak) != nullptr);
            out += " " + g.widget_class + (resolved ? "=RESOLVED" : "=absent");
        }
        out += "\n";
    }
    {
        const auto& syms = refl_.Symbols();
        size_t nt_cached = 0;
        size_t nt_comps = 0;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            nt_cached = niagara_template_cache_.size();
            nt_comps = niagara_comp_usage_map_.size();
        }
        std::snprintf(buf, sizeof(buf),
                      "  NiagaraTemplate: cached=%zu bound_mids=%zu post_load=vt[%u] create_pkg=%d load_pkg=%d realloc=%d\n",
                      nt_cached, nt_comps, prof.vtable_post_load,
                      syms.create_package ? 1 : 0,
                      syms.load_package ? 1 : 0,
                      syms.fmemory_realloc ? 1 : 0);
        out += buf;
    }
    return out;
}

void SpfUe54LiveBridge::RestoreAntiFadeMemoryOnly() {
    if (!anti_fade_float_backups_.empty() || !anti_fade_dither_opt_backups_.empty()) {
        InvokeWithSeh([&]() {
            for (const auto& rec : anti_fade_float_backups_) {
                void* obj = refl_.ResolveWeak(rec.obj_weak);
                if (!obj) continue;
                WriteAt<float>(obj, rec.offset, rec.orig_value);
            }
            for (const auto& rec : anti_fade_dither_opt_backups_) {
                void* comp = refl_.ResolveWeak(rec.comp_weak);
                if (!comp) continue;
                WriteAt<uint8_t>(comp, rec.offset, rec.orig_opt);
            }
        });
    }
    anti_fade_float_backups_.clear();
    anti_fade_patched_configs_.clear();
    anti_fade_dither_opt_backups_.clear();
    anti_fade_dither_opt_patched_.clear();
    sp_camera_ignore_dither_applied_ = false;
    anti_fade_cvar_state_ = 0;
    anti_fade_mpc_needs_reapply_ = false;
    anti_fade_diag_mask_ = 0;
}

void SpfUe54LiveBridge::SetHideUidProfile(const HideUidProfileConfig& prof) {
    // Avoid flushing uid_class_verdicts_ and triggering a cold 500k UObject sweep when the UID rules didn't change!
    auto same_rules = [&](const HideUidProfileConfig& a, const HideUidProfileConfig& b) -> bool {
        if (a.widget_rules.size() != b.widget_rules.size()) return false;
        for (size_t i = 0; i < a.widget_rules.size(); ++i) {
            if (a.widget_rules[i].hidden_visibility != b.widget_rules[i].hidden_visibility ||
                !EqualsIgnoreCase(a.widget_rules[i].widget_class, b.widget_rules[i].widget_class) ||
                !EqualsIgnoreCase(a.widget_rules[i].child_widget, b.widget_rules[i].child_widget)) {
                return false;
            }
        }
        return true;
    };
    if (hide_uid_profile_compiled_ && same_rules(hide_uid_profile_, prof)) {
        return;
    }
    if (IsReady() && (hide_uid_active_.load(std::memory_order_acquire) || !hidden_uid_targets_.empty())) {
        ApplyNativeHideUid(false, false);
    }
    hide_uid_profile_ = prof;
    hide_uid_profile_compiled_ = false;
    hide_uid_groups_.clear();
    uid_class_verdicts_.clear();
    InvalidateNonUidWidgetClassCache();
    uid_sweep_pending_.store(false, std::memory_order_release);
    uid_gobj_watermark_ = 0;
    hide_uid_diag_logged_mask_ = 0;
    EnsureHideUidProfileCompiled();
}

bool SpfUe54LiveBridge::IsNonUidWidgetClassFast(const void* widget) const noexcept {
    if (!widget || !IsFastUserPtr(widget)) return false;
    const auto& prof = refl_.Profile();
    void* cls = nullptr;
    if (!SafeReadPtrRaw(static_cast<const uint8_t*>(widget) + prof.uobj_class, cls) || !IsFastUserPtr(cls)) {
        return false;
    }
    int32_t cidx = 0;
    if (!SafeReadInt32Raw(static_cast<const uint8_t*>(cls) + prof.uobj_name, cidx) || cidx <= 0) {
        return false;
    }
    const uintptr_t cu = reinterpret_cast<uintptr_t>(cls);
    const size_t slot = static_cast<size_t>(((cu >> 5) ^ (cu >> 15)) & (kUidFastSkipCacheSize - 1u));
    const uint64_t packed = uid_non_uid_cls_cache_[slot].load(std::memory_order_acquire);
    const uint64_t ep = static_cast<uint64_t>(uid_verdict_epoch_.load(std::memory_order_acquire) & 0xFFFFu);
    const uint64_t tag = static_cast<uint64_t>((cu >> 4) & 0xFFFFu);
    const uint64_t expected = (ep << 48) | (tag << 32) | static_cast<uint32_t>(cidx);
    return packed == expected;
}

void SpfUe54LiveBridge::RecordNonUidWidgetClassFast(const void* uclass) noexcept {
    if (!uclass || !IsFastUserPtr(uclass)) return;
    const auto& prof = refl_.Profile();
    int32_t cidx = 0;
    if (!SafeReadInt32Raw(static_cast<const uint8_t*>(uclass) + prof.uobj_name, cidx) || cidx <= 0) {
        return;
    }
    const uintptr_t cu = reinterpret_cast<uintptr_t>(uclass);
    const size_t slot = static_cast<size_t>(((cu >> 5) ^ (cu >> 15)) & (kUidFastSkipCacheSize - 1u));
    const uint64_t ep = static_cast<uint64_t>(uid_verdict_epoch_.load(std::memory_order_acquire) & 0xFFFFu);
    const uint64_t tag = static_cast<uint64_t>((cu >> 4) & 0xFFFFu);
    const uint64_t packed = (ep << 48) | (tag << 32) | static_cast<uint32_t>(cidx);
    uid_non_uid_cls_cache_[slot].store(packed, std::memory_order_release);
}

void SpfUe54LiveBridge::EnsureHideUidProfileCompiled() {
    if (hide_uid_profile_compiled_) return;
    hide_uid_groups_.clear();
    for (const auto& r : hide_uid_profile_.widget_rules) {
        if (r.widget_class.empty()) continue;
        const uint8_t tvis = (r.hidden_visibility == kSlateHidden) ? kSlateHidden : kSlateCollapsed;
        size_t gidx = SIZE_MAX;
        for (size_t i = 0; i < hide_uid_groups_.size(); ++i) {
            if (EqualsIgnoreCase(hide_uid_groups_[i].widget_class, r.widget_class)) {
                gidx = i;
                break;
            }
        }
        if (gidx == SIZE_MAX) {
            gidx = hide_uid_groups_.size();
            CompiledHideUidGroup grp;
            grp.widget_class = r.widget_class;
            grp.widget_class_lower = ToLowerAscii(r.widget_class);
            hide_uid_groups_.push_back(std::move(grp));
        }
        auto& children = hide_uid_groups_[gidx].children;
        bool updated = false;
        for (auto& existing : children) {
            if (EqualsIgnoreCase(existing.child_widget, r.child_widget)) {
                existing.target_vis = tvis;
                updated = true;
                break;
            }
        }
        if (!updated) {
            CompiledHideUidChildRule cr;
            cr.child_widget = r.child_widget;
            cr.target_vis = tvis;
            children.push_back(std::move(cr));
        }
    }
    hide_uid_profile_compiled_ = true;
}

bool SpfUe54LiveBridge::MatchHideUidClassGroup(
    const void* uclass, int32_t& out_group_idx, bool& out_is_user_widget) {
    out_group_idx = -1;
    out_is_user_widget = false;
    if (!IsFastUserPtr(uclass)) return false;

    if (auto it = uid_class_verdicts_.find(uclass); it != uid_class_verdicts_.end()) {
        if (refl_.ResolveWeak(it->second.cls_weak) == uclass) {
            out_group_idx = it->second.group_idx;
            out_is_user_widget = it->second.is_user_widget;
            return out_group_idx >= 0;
        }
        uid_class_verdicts_.erase(it);
    }

    if (!refl_.IsObjectAlive(uclass)) return false;

    const auto& prof = refl_.Profile();
    int32_t matched = -1;
    bool is_uw = false;
    char name_buf[192]{};
    InvokeWithSeh([&]() {
        const void* cur = uclass;
        for (int depth = 0; cur && depth < 12 && IsFastUserPtr(cur); ++depth) {
            if (!refl_.IsObjectAlive(cur)) break;
            if (user_widget_class_ && cur == user_widget_class_) {
                is_uw = true;
            }
            const UeFName cur_fn = ReadAt<UeFName>(cur, prof.uobj_name);
            size_t nlen = 0;
            uint64_t nhash = 0;
            if (refl_.ReadFNameAsciiLowerZeroAlloc(cur_fn, name_buf, sizeof(name_buf), nlen, nhash) && nlen > 0) {
                const std::string_view sv(name_buf, nlen);
                if (!is_uw && sv == "userwidget") {
                    is_uw = true;
                }
                if (matched < 0) {
                    for (size_t gi = 0; gi < hide_uid_groups_.size(); ++gi) {
                        if (sv == hide_uid_groups_[gi].widget_class_lower) {
                            matched = static_cast<int32_t>(gi);
                            if (!hide_uid_groups_[gi].cached_cls_weak.expected_ptr ||
                                !refl_.ResolveWeak(hide_uid_groups_[gi].cached_cls_weak)) {
                                hide_uid_groups_[gi].cached_cls_weak = refl_.MakeWeak(cur);
                            }
                            break;
                        }
                    }
                }
            }
            if (is_uw && matched >= 0) break;
            cur = ReadAt<const void*>(cur, prof.ustruct_super);
        }
    });

    if (uid_class_verdicts_.size() >= 16384u) {
        EvictHalfMap(uid_class_verdicts_);
    }
    uid_class_verdicts_[uclass] = {refl_.MakeWeak(uclass), matched, is_uw, 0u};
    out_group_idx = matched;
    out_is_user_widget = is_uw;
    return matched >= 0;
}

bool SpfUe54LiveBridge::ReadWidgetVisibilityFast(void* widget, uint8_t& out_vis) {
    if (!IsFastUserPtr(widget) || !refl_.IsObjectAlive(widget)) return false;
    if (!uwidget_vis_probed_) {
        uwidget_vis_probed_ = true;
        uint32_t off = 0;
        int32_t esz = 0;
        if (refl_.FindPropertyOffset(widget, "Visibility", off, &esz, false) && esz == 1) {
            off_uwidget_visibility_ = off;
        }
    }
    if (off_uwidget_visibility_ != UINT32_MAX) {
        uint8_t v = 0xFFu;
        bool ok = false;
        InvokeWithSeh([&]() {
            v = ReadAt<uint8_t>(widget, off_uwidget_visibility_);
            ok = (v <= kSlateSelfHitTestInvisible);
        });
        if (ok) {
            out_vis = v;
            return true;
        }
    }
    if (!refl_.Symbols().process_event) return false;
    int64_t ret_vis = -1;
    if (InvokeReflectedFunction(
            widget, "GetVisibility", nullptr,
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) {
                        ret_vis = Ue54ReflectionReader::ReadIntParam(buf, p);
                        break;
                    }
                }
            }) &&
        ret_vis >= 0 && ret_vis <= static_cast<int64_t>(kSlateSelfHitTestInvisible)) {
        out_vis = static_cast<uint8_t>(ret_vis);
        return true;
    }
    return false;
}

bool SpfUe54LiveBridge::WriteWidgetVisibilityViaUe(void* widget, uint8_t vis) {
    if (!IsFastUserPtr(widget) || !refl_.IsObjectAlive(widget) || !refl_.Symbols().process_event) return false;
    return InvokeReflectedFunction(
        widget, "SetVisibility",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (!p.is_return_param && ParamNameMatches(p.name, {"InVisibility", "Visibility"})) {
                    Ue54ReflectionReader::WriteIntParam(buf, p, static_cast<int64_t>(vis));
                }
            }
        });
}

void* SpfUe54LiveBridge::ResolveChildWidgetPtrSafe(void* parent_widget, const std::string& child_name) const {
    if (!IsFastUserPtr(parent_widget) || child_name.empty() || !refl_.IsObjectAlive(parent_widget)) return nullptr;
    const auto& prof = refl_.Profile();
    if (prof.user_widget_tree == 0 || prof.widget_tree_all_widgets == 0) return nullptr;
    void* found = nullptr;
    InvokeWithSeh([&]() {
        const void* tree = ReadAt<const void*>(parent_widget, prof.user_widget_tree);
        if (!IsFastUserPtr(tree) || !refl_.IsObjectAlive(tree)) return;
        const auto arr = ReadAt<UeTArray<void*>>(tree, prof.widget_tree_all_widgets);
        if (!IsFastUserPtr(arr.data) || arr.num <= 0 || arr.num > 4096 || arr.num > arr.max) return;
        for (int32_t i = 0; i < arr.num; ++i) {
            void* child = arr.data[i];
            if (IsFastUserPtr(child) && refl_.IsObjectAlive(child) &&
                EqualsIgnoreCase(refl_.GetObjectName(child), child_name)) {
                found = child;
                return;
            }
        }
    });
    return found;
}

bool SpfUe54LiveBridge::SuppressSingleUidTarget(
    void* target_widget, uint8_t target_vis, const char* log_label, size_t group_idx) {
    if (!IsFastUserPtr(target_widget) || !refl_.IsObjectAlive(target_widget)) return false;

    for (auto& rec : hidden_uid_targets_) {
        if (rec.widget_weak.expected_ptr == target_widget && refl_.ResolveWeak(rec.widget_weak) == target_widget) {
            rec.target_vis = target_vis;
            uint8_t cur_vis = 0xFFu;
            if (!ReadWidgetVisibilityFast(target_widget, cur_vis)) return false;
            if (!rec.suppressed) {
                // Previously created Collapsed/Hidden (e.g. Photo Share screen); suppress the instant Blueprint reveals it!
                if (cur_vis == kSlateCollapsed || cur_vis == kSlateHidden) return false;
                rec.orig_vis = cur_vis;
                if (!WriteWidgetVisibilityViaUe(target_widget, target_vis)) return false;
                rec.suppressed = true;
                const uint64_t gbit = (group_idx < 64u) ? (1ULL << group_idx) : 0ULL;
                if (gbit == 0ULL || (hide_uid_diag_logged_mask_ & gbit) == 0ULL) {
                    hide_uid_diag_logged_mask_ |= gbit;
                    SpfLogger::Instance().Log(
                        LogLevel::Info, "UID",
                        "Suppressed delayed-reveal UID widget %s (orig_vis=%u -> %u, active_hidden=%zu)",
                        log_label ? log_label : "?",
                        static_cast<unsigned>(cur_vis),
                        static_cast<unsigned>(target_vis),
                        hidden_uid_targets_.size());
                }
                return true;
            }
            if (cur_vis == target_vis) {
                return false; // Already suppressed: 0 ProcessEvent calls!
            }
            return WriteWidgetVisibilityViaUe(target_widget, target_vis);
        }
    }

    uint8_t orig_vis = 0xFFu;
    if (!ReadWidgetVisibilityFast(target_widget, orig_vis)) return false;
    auto compact_hidden_uid_targets_if_full = [&]() {
        if (hidden_uid_targets_.size() < 512u) return;
        hidden_uid_targets_.erase(
            std::remove_if(hidden_uid_targets_.begin(), hidden_uid_targets_.end(),
                           [&](const HiddenUidWidgetBackup& b) { return !refl_.ResolveWeak(b.widget_weak); }),
            hidden_uid_targets_.end());
    };
    // If initially Collapsed/Hidden (e.g. Photo Mode Share / Profile sub-widget before Blueprint Construct),
    // track its weak handle in watch-only mode (suppressed=false) without mutating it, so we catch late reveals!
    if (orig_vis == kSlateCollapsed || orig_vis == kSlateHidden) {
        compact_hidden_uid_targets_if_full();
        if (hidden_uid_targets_.size() < 512u) {
            hidden_uid_targets_.push_back({
                refl_.MakeWeak(target_widget), orig_vis, target_vis, false, group_idx,
                log_label ? std::string(log_label) : std::string("?")});
        }
        return false;
    }

    // Enforce restore-table capacity BEFORE hiding so Hide UID NEVER suppresses a widget it cannot restore!
    compact_hidden_uid_targets_if_full();
    if (hidden_uid_targets_.size() >= 512u) return false;
    if (!WriteWidgetVisibilityViaUe(target_widget, target_vis)) return false;
    hidden_uid_targets_.push_back({
        refl_.MakeWeak(target_widget), orig_vis, target_vis, true, group_idx,
        log_label ? std::string(log_label) : std::string("?")});
    const uint64_t gbit = (group_idx < 64u) ? (1ULL << group_idx) : 0ULL;
    if (gbit == 0ULL || (hide_uid_diag_logged_mask_ & gbit) == 0ULL) {
        hide_uid_diag_logged_mask_ |= gbit;
        SpfLogger::Instance().Log(
            LogLevel::Info, "UID",
            "Suppressed UID widget %s (orig_vis=%u -> %u, active_hidden=%zu)",
            log_label ? log_label : "?",
            static_cast<unsigned>(orig_vis),
            static_cast<unsigned>(target_vis),
            hidden_uid_targets_.size());
    }
    return true;
}

bool SpfUe54LiveBridge::SuppressMatchingRootWidget(void* root_widget, size_t group_idx) {
    if (!IsFastUserPtr(root_widget) || group_idx >= hide_uid_groups_.size()) return false;
    auto& grp = hide_uid_groups_[group_idx];
    const void* root_cls = refl_.GetObjectClass(root_widget);
    bool any_changed = false;
    for (auto& cr : grp.children) {
        void* target = nullptr;
        if (cr.child_widget.empty()) {
            target = root_widget;
        } else {
            // Key cached child-widget property offset by concrete UClass* so sibling Blueprint subclasses
            // with different layouts never read an unrelated widget slot!
            uint32_t prop_off = UINT32_MAX;
            if (IsFastUserPtr(root_cls)) {
                auto cit = cr.cached_prop_off_by_cls.find(root_cls);
                if (cit != cr.cached_prop_off_by_cls.end() && refl_.ResolveWeak(cit->second.cls_weak) == root_cls) {
                    prop_off = cit->second.prop_off;
                } else {
                    uint32_t off = 0;
                    int32_t esz = 0;
                    if (refl_.FindPropertyOffset(root_cls, cr.child_widget, off, &esz, true) &&
                        esz == static_cast<int32_t>(sizeof(void*))) {
                        prop_off = off;
                    }
                    if (cr.cached_prop_off_by_cls.size() >= 64u) cr.cached_prop_off_by_cls.clear();
                    cr.cached_prop_off_by_cls[root_cls] = {refl_.MakeWeak(root_cls), prop_off};
                }
            }
            if (prop_off != UINT32_MAX) {
                InvokeWithSeh([&]() {
                    void* c = ReadAt<void*>(root_widget, prop_off);
                    if (IsFastUserPtr(c) && refl_.IsObjectAlive(c) &&
                        EqualsIgnoreCase(refl_.GetObjectName(c), cr.child_widget)) {
                        target = c;
                    }
                });
            }
            if (!target) {
                target = ResolveChildWidgetPtrSafe(root_widget, cr.child_widget);
            }
        }
        if (target) {
            const std::string lbl = cr.child_widget.empty()
                                        ? grp.widget_class
                                        : (grp.widget_class + "." + cr.child_widget);
            if (SuppressSingleUidTarget(target, cr.target_vis, lbl.c_str(), group_idx)) {
                any_changed = true;
            }
        }
    }
    return any_changed;
}

bool SpfUe54LiveBridge::InspectWidgetTreeForHideUid(void* root_widget) {
    if (!IsReady() || !hide_uid_active_.load(std::memory_order_acquire) || !IsFastUserPtr(root_widget)) {
        return false;
    }
    EnsureHideUidProfileCompiled();
    if (hide_uid_groups_.empty()) return false;
    if (!refl_.IsObjectAlive(root_widget)) return false;

    // O(1) zero-alloc fast-skip for non-UID UUserWidget Blueprint classes whose static WidgetTree
    // has already been verified to contain zero matching UID sub-widgets (map markers, nameplates, HUD icons).
    // Any dynamically created UID sub-widget is caught directly by its own WidgetCreateNotify/AddToViewport hook!
    const void* root_cls = refl_.GetObjectClass(root_widget);
    if (!IsFastUserPtr(root_cls)) return false;
    if (auto rit = uid_class_verdicts_.find(root_cls); rit != uid_class_verdicts_.end()) {
        if (refl_.ResolveWeak(rit->second.cls_weak) == root_cls &&
            rit->second.group_idx < 0 && rit->second.tree_verdict == 1u) {
            return false;
        }
    }

    const auto& prof = refl_.Profile();
    constexpr uint32_t kSkipObjFlags = 0x00000010u | 0x00000020u; // RF_ClassDefaultObject | RF_ArchetypeObject

    // Zero-heap-allocation stack BFS queue + open-addressed pointer visited set (eliminates per-widget malloc/free!)
    constexpr size_t kMaxQueue = 512u;
    constexpr size_t kVisitedMask = 1023u;
    void* queue_obj[kMaxQueue];
    uint8_t queue_depth[kMaxQueue];
    void* visited_ht[kVisitedMask + 1u]{};
    auto mark_visited = [&](void* ptr) -> bool {
        const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
        size_t slot = static_cast<size_t>(((p >> 4) ^ (p >> 15)) & kVisitedMask);
        for (size_t probe = 0; probe < 32u; ++probe) {
            void* cur = visited_ht[slot];
            if (cur == ptr) return false;
            if (!cur) {
                visited_ht[slot] = ptr;
                return true;
            }
            slot = (slot + 1u) & kVisitedMask;
        }
        return false;
    };

    size_t q_count = 0;
    queue_obj[q_count] = root_widget;
    queue_depth[q_count] = 0u;
    ++q_count;
    mark_visited(root_widget);

    bool matched_any_rule = false;
    bool root_had_nonempty_tree = false;
    bool had_uninitialized_sub_uw = false;
    bool hit_queue_cap = false;

    for (size_t qi = 0; qi < q_count; ++qi) {
        void* w = queue_obj[qi];
        const uint8_t depth = queue_depth[qi];
        if (qi > 0 && (!IsFastUserPtr(w) || !refl_.IsObjectAlive(w))) continue;
        const void* cls = (qi == 0) ? root_cls : refl_.GetObjectClass(w);
        int32_t gidx = -1;
        bool is_uw = false;
        if (MatchHideUidClassGroup(cls, gidx, is_uw) && gidx >= 0) {
            const uint32_t flags = ReadAt<uint32_t>(w, prof.uobj_flags);
            if ((flags & kSkipObjFlags) == 0u) {
                SuppressMatchingRootWidget(w, static_cast<size_t>(gidx));
                matched_any_rule = true;
            }
        }
        if (is_uw && depth < 4u && prof.user_widget_tree != 0 && prof.widget_tree_all_widgets != 0) {
            bool tree_populated = false;
            InvokeWithSeh([&]() {
                const void* tree = ReadAt<const void*>(w, prof.user_widget_tree);
                if (!IsFastUserPtr(tree) || !refl_.IsObjectAlive(tree)) return;
                const auto arr = ReadAt<UeTArray<void*>>(tree, prof.widget_tree_all_widgets);
                if (!IsFastUserPtr(arr.data) || arr.num <= 0 || arr.num > 1024 || arr.num > arr.max) return;
                tree_populated = true;
                for (int32_t i = 0; i < arr.num; ++i) {
                    if (q_count >= kMaxQueue) {
                        hit_queue_cap = true;
                        break;
                    }
                    void* child = arr.data[i];
                    if (IsFastUserPtr(child) && mark_visited(child)) {
                        queue_obj[q_count] = child;
                        queue_depth[q_count] = static_cast<uint8_t>(depth + 1u);
                        ++q_count;
                    }
                }
            });
            if (qi == 0) {
                root_had_nonempty_tree = tree_populated;
            } else if (!tree_populated) {
                had_uninitialized_sub_uw = true;
            }
        }
    }

    if (auto rit = uid_class_verdicts_.find(root_cls); rit != uid_class_verdicts_.end()) {
        if (matched_any_rule) {
            rit->second.tree_verdict = 2u;
        } else if (rit->second.group_idx < 0 && root_had_nonempty_tree &&
                   !had_uninitialized_sub_uw && !hit_queue_cap) {
            rit->second.tree_verdict = 1u;
            RecordNonUidWidgetClassFast(root_cls);
        }
    }
    return matched_any_rule;
}

bool SpfUe54LiveBridge::ApplyNativeHideUid(bool hide_uid, bool force_rescan) {
    if (!IsReady()) return false;
    EnsureHideUidProfileCompiled();

    if (!hide_uid) {
        hide_uid_active_.store(false, std::memory_order_release);
        uid_sweep_pending_.store(false, std::memory_order_release);
        size_t restored = 0;
        const bool had_targets = !hidden_uid_targets_.empty();
        for (const auto& rec : hidden_uid_targets_) {
            if (!rec.suppressed) continue; // Never un-hide a watch-only widget that remained Collapsed/Hidden!
            void* w = refl_.ResolveWeak(rec.widget_weak);
            if (!w) continue;
            if (WriteWidgetVisibilityViaUe(w, rec.orig_vis)) {
                ++restored;
            }
        }
        hidden_uid_targets_.clear();
        uid_gobj_watermark_ = 0;
        hide_uid_diag_logged_mask_ = 0;
        if (had_targets) {
            SpfLogger::Instance().Log(
                LogLevel::Info, "UID",
                "Hide UID disabled & restored (%zu live widgets restored)",
                restored);
        }
        return had_targets;
    }

    hide_uid_active_.store(true, std::memory_order_release);
    if (hide_uid_groups_.empty()) return false;

    // Step 1: O(K) re-assert over already-tracked live UID widgets (0 ProcessEvent calls if already collapsed!)
    bool any_changed = false;
    for (auto it = hidden_uid_targets_.begin(); it != hidden_uid_targets_.end(); ) {
        void* w = refl_.ResolveWeak(it->widget_weak);
        if (!w) {
            it = hidden_uid_targets_.erase(it);
            continue;
        }
        uint8_t cur_vis = 0xFFu;
        if (!it->suppressed) {
            // Watch-only widget (initially Collapsed/Hidden): suppress the instant Blueprint reveals it!
            if (ReadWidgetVisibilityFast(w, cur_vis) &&
                cur_vis != kSlateCollapsed && cur_vis != kSlateHidden) {
                it->orig_vis = cur_vis;
                if (WriteWidgetVisibilityViaUe(w, it->target_vis)) {
                    it->suppressed = true;
                    any_changed = true;
                    const uint64_t gbit = (it->group_idx < 64u) ? (1ULL << it->group_idx) : 0ULL;
                    if (gbit == 0ULL || (hide_uid_diag_logged_mask_ & gbit) == 0ULL) {
                        hide_uid_diag_logged_mask_ |= gbit;
                        SpfLogger::Instance().Log(
                            LogLevel::Info, "UID",
                            "Suppressed delayed-reveal UID widget %s (orig_vis=%u -> %u, active_hidden=%zu)",
                            it->diag_label.empty() ? "?" : it->diag_label.c_str(),
                            static_cast<unsigned>(cur_vis),
                            static_cast<unsigned>(it->target_vis),
                            hidden_uid_targets_.size());
                    }
                }
            }
        } else if (!ReadWidgetVisibilityFast(w, cur_vis) || cur_vis != it->target_vis) {
            if (WriteWidgetVisibilityViaUe(w, it->target_vis)) {
                any_changed = true;
            }
        }
        ++it;
    }

    // Step 2: Time-sliced discovery over GUObjectArray (<= 32768 objects & <= 500us per tick -> ZERO frame hitches!).
    // Small tables (unit tests / title screens <= 32768) finish in 1 call; 600k live maps smoothly slice across ticks!
    const auto& syms = refl_.Symbols();
    const auto& prof = refl_.Profile();
    const int32_t total = CurrentGObjectsCount();
    if (syms.gobjects && prof.gobjects_chunk_size > 0 && total > 0) {
        const int32_t limit = std::min<int32_t>(total, 2'000'000);
        if (force_rescan) {
            uid_gobj_watermark_ = 0;
            for (auto vit = uid_class_verdicts_.begin(); vit != uid_class_verdicts_.end(); ) {
                if (refl_.ResolveWeak(vit->second.cls_weak) != vit->first) {
                    vit = uid_class_verdicts_.erase(vit);
                } else {
                    ++vit;
                }
            }
            InvalidateNonUidWidgetClassCache();
        } else if (limit < uid_gobj_watermark_) {
            // Incremental GC shrank GUObjectArray tail during map unload/load: clamp watermark instead of
            // triggering repeated full 500k+ index-0 sweeps!
            uid_gobj_watermark_ = limit;
        }
        if (limit > uid_gobj_watermark_) {
            const int32_t start_idx = std::max<int32_t>(0, uid_gobj_watermark_);
            constexpr int32_t kMaxObjectsPerSlice = 32768;
            constexpr int64_t kSliceBudgetUs = 500;
            const int32_t slice_end = std::min<int32_t>(limit, start_idx + kMaxObjectsPerSlice);
            const auto slice_t0 = std::chrono::steady_clock::now();
            constexpr uint32_t kSkipObjFlags = 0x00000010u | 0x00000020u; // RF_ClassDefaultObject | RF_ArchetypeObject
            std::vector<std::pair<void*, size_t>> matched_roots;
            volatile int32_t reached_idx = start_idx;
            InvokeWithSeh([&]() {
                const auto* chunks = ReadAt<uint8_t* const*>(syms.gobjects, prof.gobjects_objects_ptr);
                if (!IsFastUserPtr(chunks)) {
                    reached_idx = limit;
                    return;
                }
                const int32_t num_chunks = ReadAt<int32_t>(syms.gobjects, prof.gobjects_num_chunks);
                uint32_t cached_cidx = UINT32_MAX;
                const uint8_t* cached_chunk = nullptr;
                const void* last_cls = nullptr;
                int32_t last_gidx = -1;
                char name_buf[192]{};
                int32_t i = start_idx;
                for (; i < slice_end; ++i) {
                    // Check wall-clock time budget every 1024 objects (only when remaining work exceeds 1 slice!)
                    if (((i - start_idx) & 1023) == 1023 && limit > kMaxObjectsPerSlice) {
                        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - slice_t0).count();
                        if (elapsed >= kSliceBudgetUs) break;
                    }
                    // Advance reached_idx BEFORE dereferencing slot i so an SEH fault skips past the bad index
                    // instead of leaving uid_gobj_watermark_ stuck in a permanent 60Hz re-fault loop!
                    reached_idx = i + 1;
                    const uint32_t cidx = static_cast<uint32_t>(i) / prof.gobjects_chunk_size;
                    const uint32_t widx = static_cast<uint32_t>(i) % prof.gobjects_chunk_size;
                    if (num_chunks > 0 && cidx >= static_cast<uint32_t>(num_chunks)) {
                        i = limit;
                        reached_idx = limit;
                        break;
                    }
                    if (cidx != cached_cidx) {
                        cached_cidx = cidx;
                        const uint8_t* cp = chunks[cidx];
                        cached_chunk = IsFastUserPtr(cp) ? cp : nullptr;
                    }
                    if (!cached_chunk) continue;
                    const uint8_t* item = cached_chunk + static_cast<size_t>(widx) * prof.fuobject_item_size;
                    void* obj = ReadAt<void*>(item, prof.fuobject_item_object);
                    const uint32_t item_flags = static_cast<uint32_t>(ReadAt<int32_t>(item, prof.fuobject_item_flags));
                    if (!IsFastUserPtr(obj) || (item_flags & prof.garbage_flags_mask) != 0u) continue;
                    const uint32_t obj_flags = ReadAt<uint32_t>(obj, prof.uobj_flags);
                    if ((obj_flags & (kUObjDeadFlagsMask | kSkipObjFlags)) != 0u) continue;
                    const void* cls = ReadAt<const void*>(obj, prof.uobj_class);
                    if (!IsFastUserPtr(cls)) continue;
                    if (cls == last_cls) {
                        if (last_gidx >= 0) matched_roots.emplace_back(obj, static_cast<size_t>(last_gidx));
                        continue;
                    }
                    int32_t gidx = -1;
                    bool cache_hit = false;
                    if (auto vit = uid_class_verdicts_.find(cls); vit != uid_class_verdicts_.end()) {
                        if (refl_.ResolveWeak(vit->second.cls_weak) == cls) {
                            gidx = vit->second.group_idx;
                            cache_hit = true;
                        } else {
                            uid_class_verdicts_.erase(vit);
                        }
                    }
                    if (!cache_hit) {
                        // Zero-alloc, zero-nested-SEH SuperStruct walk using direct GNames lowercase reader!
                        bool is_uw = false;
                        const void* cur = cls;
                        for (int depth = 0; cur && depth < 12 && IsFastUserPtr(cur); ++depth) {
                            if (user_widget_class_ && cur == user_widget_class_) {
                                is_uw = true;
                            }
                            const UeFName cur_fn = ReadAt<UeFName>(cur, prof.uobj_name);
                            size_t nlen = 0;
                            uint64_t nhash = 0;
                            if (refl_.ReadFNameAsciiLowerZeroAlloc(cur_fn, name_buf, sizeof(name_buf), nlen, nhash) && nlen > 0) {
                                const std::string_view sv(name_buf, nlen);
                                if (!is_uw && sv == "userwidget") {
                                    is_uw = true;
                                }
                                if (gidx < 0) {
                                    for (size_t gi = 0; gi < hide_uid_groups_.size(); ++gi) {
                                        if (sv == hide_uid_groups_[gi].widget_class_lower) {
                                            gidx = static_cast<int32_t>(gi);
                                            if (!hide_uid_groups_[gi].cached_cls_weak.expected_ptr) {
                                                hide_uid_groups_[gi].cached_cls_weak = refl_.MakeWeak(cur);
                                            }
                                            break;
                                        }
                                    }
                                }
                            }
                            if (is_uw && gidx >= 0) break;
                            cur = ReadAt<const void*>(cur, prof.ustruct_super);
                        }
                        if (uid_class_verdicts_.size() >= 16384u) {
                            EvictHalfMap(uid_class_verdicts_);
                        }
                        uid_class_verdicts_[cls] = {refl_.MakeWeak(cls), gidx, is_uw, 0u};
                    }
                    last_cls = cls;
                    last_gidx = gidx;
                    if (gidx >= 0) {
                        matched_roots.emplace_back(obj, static_cast<size_t>(gidx));
                    }
                }
                reached_idx = i;
            });
            for (const auto& [root_obj, gidx] : matched_roots) {
                if (SuppressMatchingRootWidget(root_obj, gidx)) {
                    any_changed = true;
                }
            }
            const int32_t reached_final = reached_idx;
            uid_gobj_watermark_ = std::min<int32_t>(limit, reached_final);
            uid_sweep_pending_.store(uid_gobj_watermark_ < limit, std::memory_order_release);
        } else {
            uid_sweep_pending_.store(false, std::memory_order_release);
        }
    } else {
        uid_sweep_pending_.store(false, std::memory_order_release);
    }

    return any_changed || !hidden_uid_targets_.empty();
}

void SpfUe54LiveBridge::RestoreHideUidMemoryOnly() {
    hide_uid_active_.store(false, std::memory_order_release);
    uid_sweep_pending_.store(false, std::memory_order_release);
    InvalidateNonUidWidgetClassCache();
    if (!hidden_uid_targets_.empty() && off_uwidget_visibility_ != UINT32_MAX) {
        InvokeWithSeh([&]() {
            for (const auto& rec : hidden_uid_targets_) {
                if (!rec.suppressed) continue;
                void* w = refl_.ResolveWeak(rec.widget_weak);
                if (!w) continue;
                WriteAt<uint8_t>(w, off_uwidget_visibility_, rec.orig_vis);
            }
        });
    }
    hidden_uid_targets_.clear();
    uid_gobj_watermark_ = 0;
    hide_uid_diag_logged_mask_ = 0;
}

} // namespace spf