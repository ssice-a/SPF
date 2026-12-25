#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifdef GetClassName
#undef GetClassName
#endif

#include "ue/spf_ue54_hooks.h"

#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>

namespace spf {
namespace ue54_hooks_internal {

template <typename T>
inline T ReadField(const void* base, uint32_t offset) {
    T val{};
    if (!base) return val;
    std::memcpy(&val, static_cast<const uint8_t*>(base) + offset, sizeof(T));
    return val;
}

inline bool IsExecutableCodePtr(const void* addr) {
    if (!addr) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(addr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD)) return false;
    const DWORD p = mbi.Protect & 0xFFu;
    return p == PAGE_EXECUTE || p == PAGE_EXECUTE_READ ||
           p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
}

inline std::string FormatHexBytes(const uint8_t* p, size_t n) {
    if (!p || n == 0) return "(null)";
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(n * 3);
    for (size_t i = 0; i < n; ++i) {
        if (i > 0) out.push_back(' ');
        out.push_back(kHex[(p[i] >> 4) & 0xFu]);
        out.push_back(kHex[p[i] & 0xFu]);
    }
    return out;
}

inline const uint8_t* FollowLeadingJmps(
    const void* fn_ptr,
    const std::function<bool(const void*, size_t)>& is_readable) {
    const auto* p = static_cast<const uint8_t*>(fn_ptr);
    if (!p || !is_readable(p, 8)) return nullptr;
    for (int hop = 0; hop < 3; ++hop) {
        if (p[0] == 0xF3 && p[1] == 0x0F && p[2] == 0x1E && p[3] == 0xFA && is_readable(p + 4, 8)) {
            p += 4; // Skip endbr64 if present
        }
        if (p[0] != 0xE9) break;
        int32_t rel = 0;
        std::memcpy(&rel, p + 1, 4);
        const auto* next = p + 5 + rel;
        if (!is_readable(next, 8)) break;
        p = next;
    }
    return p;
}

// Unified instruction-decoded vtable slot extractor over raw x64 machine code.
inline uint32_t DecodeVCallSlotFromCode(
    const void* native_ptr,
    uint32_t min_idx,
    uint32_t max_idx,
    const std::function<bool(uint32_t)>& valid_fn,
    const std::function<bool(const void*, size_t)>& is_readable,
    size_t max_scan_bytes = 512u) {
    const uint8_t* code = FollowLeadingJmps(native_ptr, is_readable);
    if (!code) return UINT32_MAX;

    const size_t cap = std::min<size_t>(max_scan_bytes, 512u);
    const size_t len = (cap >= 512u && is_readable(code, 512u)) ? 512u
                     : (cap >= 384u && is_readable(code, 384u)) ? 384u
                     : (cap >= 256u && is_readable(code, 256u)) ? 256u
                     : (cap >= 96u && is_readable(code, 96u))   ? 96u
                     : (is_readable(code, 32u) ? std::min<size_t>(cap, 32u) : 0u);
    if (len < 4u) return UINT32_MAX;

    auto extract_vtable_disp = [](const uint8_t* ins, uint8_t ins_len, bool want_mov_load, uint32_t& out_disp) -> bool {
        size_t o = 0;
        uint8_t rex = 0;
        if (o < ins_len && ins[o] >= 0x40 && ins[o] <= 0x4F) {
            rex = ins[o++];
        }
        if (o + 2 > ins_len) return false;
        const uint8_t op = ins[o++];
        const uint8_t modrm = ins[o++];
        const uint8_t mod = (modrm >> 6) & 3u;
        const uint8_t reg_op = (modrm >> 3) & 7u;
        const uint8_t rm = modrm & 7u;
        if (mod != 1u && mod != 2u) return false;

        if (want_mov_load) {
            if (rex < 0x48 || op != 0x8Bu) return false; // mov r64, [r64 + disp]
        } else {
            if (op != 0xFFu || (reg_op != 2u && reg_op != 4u)) return false; // call/jmp qword ptr [reg + disp]
        }
        if (rm == 4u) {
            if (o >= ins_len || ins[o] != 0x24u) return false;
            ++o;
        }
        if (mod == 2u && o + 4u <= ins_len) {
            std::memcpy(&out_disp, ins + o, 4);
            return (out_disp & 7u) == 0;
        }
        if (mod == 1u && o + 1u <= ins_len) {
            const int8_t d8 = static_cast<int8_t>(ins[o]);
            if (d8 < 0) return false;
            out_disp = static_cast<uint32_t>(d8);
            return (out_disp & 7u) == 0;
        }
        return false;
    };

    auto is_indirect_call_or_jmp = [](const uint8_t* ins, uint8_t ins_len) -> bool {
        size_t o = 0;
        if (o < ins_len && ins[o] >= 0x40 && ins[o] <= 0x4F) ++o;
        if (o + 2 > ins_len || ins[o] != 0xFFu) return false;
        const uint8_t m = ins[o + 1];
        return (m >= 0xD0 && m <= 0xD7) || (m >= 0xE0 && m <= 0xE7) || m == 0x15u || m == 0x25u;
    };

    uint32_t last_match = UINT32_MAX;
    size_t pos = 0;
    while (pos < len) {
        const X64InsnInfo ins = DecodeX64Insn(code + pos, len - pos, reinterpret_cast<uintptr_t>(code + pos));
        if (ins.length == 0 || ins.is_int3_or_ud2) break;

        uint32_t disp = 0;
        if (extract_vtable_disp(code + pos, ins.length, false, disp)) {
            const uint32_t idx = disp / 8u;
            if (idx >= min_idx && idx <= max_idx && valid_fn(idx)) {
                last_match = idx;
            }
        } else if (extract_vtable_disp(code + pos, ins.length, true, disp)) {
            const uint32_t idx = disp / 8u;
            if (idx >= min_idx && idx <= max_idx && valid_fn(idx)) {
                size_t look = pos + ins.length;
                for (int step = 0; step < 8 && look < len; ++step) {
                    const X64InsnInfo nxt = DecodeX64Insn(code + look, len - look, reinterpret_cast<uintptr_t>(code + look));
                    if (nxt.length == 0 || nxt.is_int3_or_ud2) break;
                    if (is_indirect_call_or_jmp(code + look, nxt.length)) {
                        last_match = idx;
                        break;
                    }
                    look += nxt.length;
                }
            }
        }
        pos += ins.length;
        // Stop cleanly at function return once a valid vcall match has been found (prevents bleeding into adjacent functions!).
        if (last_match != UINT32_MAX &&
            (code[pos - ins.length] == 0xC3 ||
             (ins.length >= 2 && code[pos - ins.length] == 0xF3 && code[pos - ins.length + 1] == 0xC3))) {
            break;
        }
    }
    return last_match;
}

// Unified instruction-decoded vtable slot extractor shared by VerifyAndDiscover and TryLateCalibrateDeferredHooks.
inline uint32_t DecodeVCallSlotFromUFunc(
    const Ue54ReflectionReader& refl,
    void* cdo,
    std::string_view fn_name,
    uint32_t min_idx,
    uint32_t max_idx,
    const std::function<bool(uint32_t)>& valid_fn,
    const std::function<bool(const void*, size_t)>& is_readable) {
    if (!cdo) return UINT32_MAX;
    const auto& prof = refl.Profile();
    void* ufn = refl.FindFunction(cdo, fn_name, false);
    if (!ufn || !is_readable(ufn, prof.ufunc_native_ptr + sizeof(void*))) return UINT32_MAX;
    const void* native_ptr = ReadField<const void*>(ufn, prof.ufunc_native_ptr);
    return DecodeVCallSlotFromCode(native_ptr, min_idx, max_idx, valid_fn, is_readable);
}

// 100% verified UE 5.4 USkeletalMeshComponent::SetSkeletalMesh vtable slot resolver (zero blind s_idx-1 guess!):
//   1) Decode UFUNCTION SetSkeletalMeshAsset (UE 5.4: { SetSkeletalMesh(NewMesh, false); })
//   2) Decode UFUNCTION SetSkeletalMesh (if exposed as UFUNCTION in custom engine builds)
//   3) Verify forwarding thunk in USkinnedMeshComponent::vtable[cand] -> vtable[set_skinned_idx]
//      (UE 5.4 SkinnedMeshComponent.cpp:2157: SetSkeletalMesh literally calls SetSkinnedAssetAndUpdate!)
//   4) Decode USkeletalMeshComponent::SetSkinnedAssetAndUpdate (SkeletalMeshComponent.cpp:3083: calls SetSkeletalMesh!)
inline uint32_t DecodeSetSkeletalMeshSlot(
    const Ue54ReflectionReader& refl,
    void* skeletal_mesh_cdo,
    void** vt_skinned,
    void** vt_skeletal,
    uint32_t set_skinned_idx,
    const std::function<bool(uint32_t)>& valid_slot,
    const std::function<bool(const void*, size_t)>& is_readable) {
    auto valid_distinct = [&](uint32_t idx) -> bool {
        return idx != set_skinned_idx && valid_slot(idx);
    };
    uint32_t sk_idx = DecodeVCallSlotFromUFunc(
        refl, skeletal_mesh_cdo, "SetSkeletalMeshAsset", 60u, 520u, valid_distinct, is_readable);
    if (sk_idx != UINT32_MAX) return sk_idx;

    sk_idx = DecodeVCallSlotFromUFunc(
        refl, skeletal_mesh_cdo, "SetSkeletalMesh", 60u, 520u, valid_distinct, is_readable);
    if (sk_idx != UINT32_MAX) return sk_idx;

    if (set_skinned_idx != UINT32_MAX && vt_skinned) {
        static constexpr int kDeltas[] = {-1, 1, -2, 2, -3, 3, -4, 4};
        auto match_target = [&](uint32_t idx) -> bool { return idx == set_skinned_idx; };
        for (int d : kDeltas) {
            const int64_t cand_i = static_cast<int64_t>(set_skinned_idx) + d;
            if (cand_i < 60 || cand_i > 520) continue;
            const uint32_t cand = static_cast<uint32_t>(cand_i);
            if (!valid_distinct(cand)) continue;
            if (!is_readable(&vt_skinned[cand], sizeof(void*)) || !vt_skinned[cand]) continue;
            if (DecodeVCallSlotFromCode(vt_skinned[cand], set_skinned_idx, set_skinned_idx, match_target, is_readable, 96u) ==
                set_skinned_idx) {
                return cand;
            }
        }
    }

    if (set_skinned_idx != UINT32_MAX && vt_skeletal &&
        is_readable(&vt_skeletal[set_skinned_idx], sizeof(void*)) && vt_skeletal[set_skinned_idx]) {
        sk_idx = DecodeVCallSlotFromCode(
            vt_skeletal[set_skinned_idx], 60u, 520u, valid_distinct, is_readable, 256u);
        if (sk_idx != UINT32_MAX) return sk_idx;
    }
    return UINT32_MAX;
}

} // namespace ue54_hooks_internal
} // namespace spf
