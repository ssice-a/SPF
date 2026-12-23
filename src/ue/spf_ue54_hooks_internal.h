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
    const uint8_t* code = FollowLeadingJmps(native_ptr, is_readable);
    if (!code) return UINT32_MAX;

    const size_t len = is_readable(code, 512) ? 512
                     : (is_readable(code, 384) ? 384
                     : (is_readable(code, 256) ? 256
                     : (is_readable(code, 96) ? 96 : 0)));
    if (len < 4) return UINT32_MAX;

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
            out_disp = ins[o];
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

} // namespace ue54_hooks_internal
} // namespace spf
