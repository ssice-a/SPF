#include "ue/spf_x64_detour.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#endif

namespace spf {

namespace {

int32_t ReadI32Le(const uint8_t* p) {
    int32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

void WriteI32Le(uint8_t* p, int32_t v) {
    std::memcpy(p, &v, sizeof(v));
}

void WriteU64Le(uint8_t* p, uint64_t v) {
    std::memcpy(p, &v, sizeof(v));
}

bool FitsRel32(uintptr_t from_next_rip, uintptr_t target) {
    const int64_t diff = static_cast<int64_t>(target) - static_cast<int64_t>(from_next_rip);
    return diff >= INT32_MIN && diff <= INT32_MAX;
}

// 1-byte opcode ModRM table (bit 0 = has_modrm, bits 4..7 = imm_kind):
// imm_kind: 0=none, 1=imm8, 2=imm16, 3=imm_z (16 if 66h else 32), 4=imm_v (16 if 66h, 64 if REX.W, else 32),
//           5=imm16+imm8 (ENTER), 6=moffs (64 in 64-bit mode, 32 if 67h), 7=group3 (F6/F7: reg 0/1 has imm),
//           8=rel8, 9=rel32
enum : uint8_t {
    kF_None = 0,
    kF_ModRM = 1 << 0,
    kF_Imm8 = 1 << 4,
    kF_Imm16 = 2 << 4,
    kF_ImmZ = 3 << 4,
    kF_ImmV = 4 << 4,
    kF_ImmEnter = 5 << 4,
    kF_Moffs = 6 << 4,
    kF_Grp3B = 7 << 4,
    kF_Grp3V = 8 << 4,
    kF_Rel8 = 9 << 4,
    kF_Rel32 = 10 << 4,
};

uint8_t ClassifyOneByteOpcode(uint8_t op) {
    // ALU 00..3F: r/m,r | r,r/m | AL,imm8 | rAX,immZ
    if (op < 0x40) {
        const uint8_t lo = op & 0x07;
        if (lo <= 3) return kF_ModRM;
        if (lo == 4) return kF_Imm8;
        if (lo == 5) return kF_ImmZ;
        return kF_None; // 06/07/0E/0F/16/... (0F handled separately)
    }
    // 50..5F: PUSH/POP r64
    if (op >= 0x50 && op <= 0x5F) return kF_None;
    // 60..6F
    switch (op) {
        case 0x63: return kF_ModRM;                     // MOVSXD
        case 0x68: return kF_ImmZ;                      // PUSH imm32
        case 0x69: return kF_ModRM | kF_ImmZ;           // IMUL r, r/m, imm32
        case 0x6A: return kF_Imm8;                      // PUSH imm8
        case 0x6B: return kF_ModRM | kF_Imm8;           // IMUL r, r/m, imm8
        case 0x6C: case 0x6D: case 0x6E: case 0x6F: return kF_None;
        default: break;
    }
    // 70..7F: Jcc rel8
    if (op >= 0x70 && op <= 0x7F) return kF_Rel8;
    // 80..8F
    switch (op) {
        case 0x80: case 0x82: case 0x83: return kF_ModRM | kF_Imm8;
        case 0x81: return kF_ModRM | kF_ImmZ;
        case 0x84: case 0x85: case 0x86: case 0x87:
        case 0x88: case 0x89: case 0x8A: case 0x8B:
        case 0x8C: case 0x8D: case 0x8E: case 0x8F: return kF_ModRM;
        default: break;
    }
    // 90..9F: NOP/XCHG/CBW/CQO/WAIT/PUSHF/POPF/SAHF/LAHF
    if (op >= 0x90 && op <= 0x9F) return kF_None;
    // A0..AF
    switch (op) {
        case 0xA0: case 0xA1: case 0xA2: case 0xA3: return kF_Moffs;
        case 0xA4: case 0xA5: case 0xA6: case 0xA7: return kF_None;
        case 0xA8: return kF_Imm8;
        case 0xA9: return kF_ImmZ;
        case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF: return kF_None;
        default: break;
    }
    // B0..B7: MOV r8, imm8
    if (op >= 0xB0 && op <= 0xB7) return kF_Imm8;
    // B8..BF: MOV r, immV (64-bit if REX.W!)
    if (op >= 0xB8 && op <= 0xBF) return kF_ImmV;
    // C0..CF
    switch (op) {
        case 0xC0: case 0xC1: return kF_ModRM | kF_Imm8; // Shift r/m, imm8
        case 0xC2: return kF_Imm16;                      // RET imm16
        case 0xC3: return kF_None;                       // RET
        case 0xC6: return kF_ModRM | kF_Imm8;            // MOV r/m8, imm8
        case 0xC7: return kF_ModRM | kF_ImmZ;            // MOV r/m, imm32
        case 0xC8: return kF_ImmEnter;                   // ENTER imm16, imm8
        case 0xC9: return kF_None;                       // LEAVE
        case 0xCA: return kF_Imm16;                      // RETF imm16
        case 0xCB: case 0xCC: case 0xCE: case 0xCF: return kF_None;
        case 0xCD: return kF_Imm8;                       // INT imm8
        default: break;
    }
    // D0..DF
    switch (op) {
        case 0xD0: case 0xD1: case 0xD2: case 0xD3: return kF_ModRM;
        case 0xD7: return kF_None;
        default:
            if (op >= 0xD8 && op <= 0xDF) return kF_ModRM; // x87 FPU
            break;
    }
    // E0..EF
    switch (op) {
        case 0xE0: case 0xE1: case 0xE2: case 0xE3: return kF_Rel8;
        case 0xE4: case 0xE5: case 0xE6: case 0xE7: return kF_Imm8;
        case 0xE8: case 0xE9: return kF_Rel32;
        case 0xEB: return kF_Rel8;
        case 0xEC: case 0xED: case 0xEE: case 0xEF: return kF_None;
        default: break;
    }
    // F0..FF
    switch (op) {
        case 0xF1: case 0xF4: case 0xF5:
        case 0xF8: case 0xF9: case 0xFA: case 0xFB: case 0xFC: case 0xFD: return kF_None;
        case 0xF6: return kF_ModRM | kF_Grp3B;
        case 0xF7: return kF_ModRM | kF_Grp3V;
        case 0xFE: case 0xFF: return kF_ModRM;
        default: break;
    }
    return kF_None;
}

uint8_t ClassifyTwoByteOpcode(uint8_t op2) {
    // 0F 00..0F
    if (op2 <= 0x03 || op2 == 0x0D || op2 == 0x18 || op2 == 0x1F) return kF_ModRM;
    if (op2 == 0x05 || op2 == 0x06 || op2 == 0x07 || op2 == 0x08 || op2 == 0x09 || op2 == 0x0B) return kF_None;
    // 0F 10..17, 19..1F: SSE/NOP
    if (op2 >= 0x10 && op2 <= 0x1F) return kF_ModRM;
    // 0F 20..2F: CR/DR mov, SSE
    if (op2 >= 0x20 && op2 <= 0x2F) return kF_ModRM;
    // 0F 30..37: WRMSR/RDTSC/RDMSR/RDPMC/SYSENTER/SYSEXIT
    if (op2 >= 0x30 && op2 <= 0x37) return kF_None;
    // 0F 40..4F: CMOVcc
    if (op2 >= 0x40 && op2 <= 0x4F) return kF_ModRM;
    // 0F 50..6F: SSE/MMX
    if (op2 >= 0x50 && op2 <= 0x6F) return kF_ModRM;
    // 0F 70..76: PSHUF/PSHIFT with imm8 on 70..73
    if (op2 >= 0x70 && op2 <= 0x73) return kF_ModRM | kF_Imm8;
    if (op2 >= 0x74 && op2 <= 0x76) return kF_ModRM;
    if (op2 == 0x77) return kF_None; // EMMS
    if (op2 >= 0x78 && op2 <= 0x7F) return kF_ModRM;
    // 0F 80..8F: Jcc rel32
    if (op2 >= 0x80 && op2 <= 0x8F) return kF_Rel32;
    // 0F 90..9F: SETcc
    if (op2 >= 0x90 && op2 <= 0x9F) return kF_ModRM;
    // 0F A0..AF
    switch (op2) {
        case 0xA0: case 0xA1: case 0xA2: case 0xA8: case 0xA9: case 0xAA: return kF_None;
        case 0xA4: case 0xAC: case 0xBA: return kF_ModRM | kF_Imm8;
        case 0xA3: case 0xA5: case 0xAB: case 0xAD: case 0xAE: case 0xAF: return kF_ModRM;
        default: break;
    }
    // 0F B0..BF: CMPXCHG, MOVZX, MOVSX, BSF/BSR, POPCNT, BSWAP
    if (op2 >= 0xB0 && op2 <= 0xBF) return kF_ModRM;
    // 0F C0..CF
    if (op2 == 0xC0 || op2 == 0xC1 || op2 == 0xC3 || op2 == 0xC7) return kF_ModRM;
    if (op2 == 0xC2 || op2 == 0xC4 || op2 == 0xC5 || op2 == 0xC6) return kF_ModRM | kF_Imm8;
    if (op2 >= 0xC8 && op2 <= 0xCF) return kF_None; // BSWAP r
    // 0F D0..FF: SSE/MMX
    if (op2 >= 0xD0) return kF_ModRM;
    return kF_None;
}

bool DecodeModRMAndSib(
    const uint8_t* code,
    size_t max_bytes,
    size_t& pos,
    bool addr_size_32,
    uint8_t& out_modrm,
    bool& out_rip_rel,
    uint8_t& out_disp_off,
    int32_t& out_disp_val) {
    if (pos >= max_bytes) return false;
    const uint8_t modrm = code[pos++];
    out_modrm = modrm;
    const uint8_t mod = (modrm >> 6) & 3u;
    const uint8_t rm = modrm & 7u;
    if (mod == 3u) return true; // register-direct

    if (!addr_size_32) {
        if (rm == 4u) {
            // SIB byte follows
            if (pos >= max_bytes) return false;
            const uint8_t sib = code[pos++];
            const uint8_t base = sib & 7u;
            if (mod == 0u && base == 5u) {
                if (pos + 4 > max_bytes) return false;
                out_disp_off = static_cast<uint8_t>(pos);
                out_disp_val = ReadI32Le(code + pos);
                pos += 4;
                return true;
            }
        } else if (mod == 0u && rm == 5u) {
            // RIP-relative [RIP + disp32]
            if (pos + 4 > max_bytes) return false;
            out_rip_rel = true;
            out_disp_off = static_cast<uint8_t>(pos);
            out_disp_val = ReadI32Le(code + pos);
            pos += 4;
            return true;
        }
        if (mod == 1u) {
            if (pos + 1 > max_bytes) return false;
            pos += 1;
        } else if (mod == 2u) {
            if (pos + 4 > max_bytes) return false;
            pos += 4;
        }
        return true;
    }

    // 32-bit address-size override (67h) in 64-bit mode
    if (rm == 4u) {
        if (pos >= max_bytes) return false;
        const uint8_t sib = code[pos++];
        const uint8_t base = sib & 7u;
        if (mod == 0u && base == 5u) {
            if (pos + 4 > max_bytes) return false;
            pos += 4;
            return true;
        }
    } else if (mod == 0u && rm == 5u) {
        if (pos + 4 > max_bytes) return false;
        pos += 4;
        return true;
    }
    if (mod == 1u) {
        if (pos + 1 > max_bytes) return false;
        pos += 1;
    } else if (mod == 2u) {
        if (pos + 4 > max_bytes) return false;
        pos += 4;
    }
    return true;
}

#ifdef _WIN32
bool IsRangeCommittedAndReadable(const uint8_t* addr, size_t len) {
    if (!addr || len == 0) return false;
    uintptr_t cur = reinterpret_cast<uintptr_t>(addr);
    const uintptr_t end = cur + len;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0 || mbi.RegionSize == 0) {
            return false;
        }
        if (mbi.State != MEM_COMMIT) return false;
        const DWORD p = mbi.Protect & 0xFFu;
        if (p == PAGE_NOACCESS || (mbi.Protect & PAGE_GUARD) != 0) return false;
        const uintptr_t reg_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (reg_end <= cur) return false;
        cur = reg_end;
    }
    return true;
}

// Suspends sibling threads in this process while patching [patch_start, patch_end), retrying briefly if any
// thread's RIP is mid-window so 5-byte/14-byte inline code writes can NEVER cause torn instruction execution!
class ScopedSiblingThreadFreeze {
public:
    void FreezeOutsideRange(uintptr_t range_start, uintptr_t range_end) {
        const DWORD self_pid = GetCurrentProcessId();
        const DWORD self_tid = GetCurrentThreadId();
        for (int attempt = 0; attempt < 6; ++attempt) {
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snap == INVALID_HANDLE_VALUE) return;
            THREADENTRY32 te{};
            te.dwSize = sizeof(te);
            bool any_inside = false;
            if (Thread32First(snap, &te)) {
                do {
                    if (te.th32OwnerProcessID != self_pid || te.th32ThreadID == self_tid) continue;
                    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, te.th32ThreadID);
                    if (!th) continue;
                    if (SuspendThread(th) != static_cast<DWORD>(-1)) {
                        suspended_.push_back(th);
                        CONTEXT ctx{};
                        ctx.ContextFlags = CONTEXT_CONTROL;
                        if (GetThreadContext(th, &ctx)) {
                            const uintptr_t rip = static_cast<uintptr_t>(ctx.Rip);
                            if (rip >= range_start && rip < range_end) {
                                any_inside = true;
                            }
                        }
                    } else {
                        CloseHandle(th);
                    }
                } while (Thread32Next(snap, &te));
            }
            CloseHandle(snap);
            if (!any_inside) return;
            ResumeAll();
            Sleep(1);
        }
    }

    void ResumeAll() {
        for (HANDLE th : suspended_) {
            ResumeThread(th);
            CloseHandle(th);
        }
        suspended_.clear();
    }

    ~ScopedSiblingThreadFreeze() { ResumeAll(); }

private:
    std::vector<HANDLE> suspended_;
};

void* AllocNearExecutableMemory(void* target, size_t size) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000u;
    const uintptr_t min_addr = reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress);
    const uintptr_t max_addr = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);
    const uintptr_t tgt = reinterpret_cast<uintptr_t>(target);
    // Keep strictly inside +/- 1.8 GB so every RIP-relative and E9 rel32 displacement fits comfortably in int32.
    constexpr uintptr_t kSearchRadius = 0x70000000ULL;
    const uintptr_t lo_bound = (tgt > min_addr + kSearchRadius) ? (tgt - kSearchRadius) : min_addr;
    const uintptr_t hi_bound = (tgt + kSearchRadius < max_addr) ? (tgt + kSearchRadius) : max_addr;

    // Skip an entire occupied reservation downwards, and the contiguous
    // region returned by Windows upwards. A large image used to cost one
    // kernel query for every 64 KiB in both directions.
    const uintptr_t aligned = tgt & ~(gran - 1u);
    uintptr_t up = aligned + gran, down = aligned >= gran ? aligned - gran : 0;
    while (up < hi_bound || down >= lo_bound) {
        const bool higher = down < lo_bound || (up < hi_bound && up - aligned <= aligned - down);
        const uintptr_t cand = higher ? up : down;
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<void*>(cand), &mbi, sizeof(mbi))) {
            if (higher) up = hi_bound;
            else down = 0;
            continue;
        }
        const uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (mbi.State == MEM_FREE && end - cand >= size) {
            void* p = VirtualAlloc(reinterpret_cast<void*>(cand), size,
                                   MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (p) return p;
        }
        if (higher) {
            up = (end + gran - 1u) & ~(gran - 1u);
        } else {
            const uintptr_t start = mbi.AllocationBase ? reinterpret_cast<uintptr_t>(mbi.AllocationBase) : cand;
            down = start > lo_bound ? ((start - 1u) & ~(gran - 1u)) : 0;
        }
    }
    return VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
}

// Shared 4 KiB near-executable trampoline slab pool (16 x 256B slots per slab):
// eliminates repeated process-wide VirtualQuery + VirtualAlloc walks for subsequent detours!
struct NearExecSlab {
    uint8_t* base = nullptr;
    uint16_t used_mask = 0;
};
constexpr size_t kSlabPageBytes = 4096u;
constexpr size_t kSlabSlotBytes = 256u;
constexpr size_t kSlabSlots = kSlabPageBytes / kSlabSlotBytes; // 16 slots

std::mutex& SlabMutex() {
    static std::mutex m;
    return m;
}
std::vector<NearExecSlab>& SlabPool() {
    static std::vector<NearExecSlab> pool;
    return pool;
}

void* AllocNearTrampolineSlot(void* target) {
    const uintptr_t tgt = reinterpret_cast<uintptr_t>(target);
    std::lock_guard<std::mutex> lk(SlabMutex());
    auto& pool = SlabPool();
    for (auto& slab : pool) {
        if (!slab.base || slab.used_mask == 0xFFFFu) continue;
        for (size_t i = 0; i < kSlabSlots; ++i) {
            if ((slab.used_mask & (1u << i)) != 0) continue;
            uint8_t* slot = slab.base + i * kSlabSlotBytes;
            if (FitsRel32(tgt + 5u, reinterpret_cast<uintptr_t>(slot)) &&
                FitsRel32(reinterpret_cast<uintptr_t>(slot) + 64u, tgt)) {
                slab.used_mask = static_cast<uint16_t>(slab.used_mask | (1u << i));
                std::memset(slot, 0xCC, kSlabSlotBytes);
                return slot;
            }
        }
    }
    auto* page = static_cast<uint8_t*>(AllocNearExecutableMemory(target, kSlabPageBytes));
    if (!page) return nullptr;
    std::memset(page, 0xCC, kSlabPageBytes);
    pool.push_back({page, 1u});
    return page;
}

void FreeNearTrampolineSlot(void* slot_ptr) {
    if (!slot_ptr) return;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(slot_ptr);
    std::lock_guard<std::mutex> lk(SlabMutex());
    auto& pool = SlabPool();
    for (auto it = pool.begin(); it != pool.end(); ++it) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(it->base);
        if (addr >= base && addr < base + kSlabPageBytes) {
            const size_t idx = static_cast<size_t>((addr - base) / kSlabSlotBytes);
            it->used_mask = static_cast<uint16_t>(it->used_mask & ~(1u << idx));
            if (it->used_mask == 0) {
                VirtualFree(it->base, 0, MEM_RELEASE);
                pool.erase(it);
            }
            return;
        }
    }
    VirtualFree(slot_ptr, 0, MEM_RELEASE);
}
#endif

} // namespace

X64InsnInfo DecodeX64Insn(const uint8_t* code, size_t max_bytes, uintptr_t rip_addr) {
    X64InsnInfo info{};
    if (!code || max_bytes == 0) return info;

    size_t pos = 0;
    bool has_66 = false;
    bool has_67 = false;
    uint8_t rex = 0;

    // 1) Legacy prefixes (max 15 bytes per x64 instruction)
    while (pos < max_bytes && pos < 15) {
        const uint8_t b = code[pos];
        if (b == 0x66) { has_66 = true; ++pos; }
        else if (b == 0x67) { has_67 = true; ++pos; }
        else if (b == 0xF0 || b == 0xF2 || b == 0xF3 ||
                 b == 0x26 || b == 0x2E || b == 0x36 || b == 0x3E || b == 0x64 || b == 0x65) {
            ++pos;
        } else {
            break;
        }
    }
    if (pos >= max_bytes) return info;

    // 2) VEX / EVEX prefixes (AVX/AVX2/AVX-512 in MSVC /arch:AVX2 prologues)
    if (code[pos] == 0xC5 || code[pos] == 0xC4 || code[pos] == 0x62) {
        const uint8_t lead = code[pos];
        uint8_t map_sel = 1;
        if (lead == 0xC5) {
            if (pos + 3 > max_bytes) return info;
            pos += 2; // C5 + 1 byte
            map_sel = 1;
        } else if (lead == 0xC4) {
            if (pos + 4 > max_bytes) return info;
            map_sel = code[pos + 1] & 0x1Fu;
            pos += 3; // C4 + 2 bytes
        } else { // EVEX 62
            if (pos + 5 > max_bytes) return info;
            map_sel = code[pos + 1] & 0x07u;
            pos += 4; // 62 + 3 bytes
        }
        const uint8_t op = code[pos++];
        if (op == 0x77) { // VZEROUPPER / VZEROALL
            info.length = static_cast<uint8_t>(pos);
            return info;
        }
        uint8_t modrm = 0;
        if (!DecodeModRMAndSib(code, max_bytes, pos, has_67, modrm, info.has_rip_rel, info.disp_offset, info.rel_disp)) {
            return {};
        }
        if (map_sel == 3 || (map_sel == 1 && (op == 0x70 || op == 0x71 || op == 0x72 || op == 0x73 ||
                                              op == 0xC2 || op == 0xC4 || op == 0xC5 || op == 0xC6))) {
            if (pos + 1 > max_bytes) return {};
            pos += 1;
        }
        if (pos > 15) return {};
        info.length = static_cast<uint8_t>(pos);
        if (info.has_rip_rel) {
            info.target_addr = static_cast<uintptr_t>(static_cast<int64_t>(rip_addr + pos) + info.rel_disp);
        }
        return info;
    }

    // 3) REX prefix (40..4F)
    if (code[pos] >= 0x40 && code[pos] <= 0x4F) {
        rex = code[pos++];
        if (pos >= max_bytes) return info;
    }
    const bool rex_w = (rex & 0x08u) != 0;

    // 4) Opcode decoding (1-byte, 0F 2-byte, 0F 38 / 0F 3A 3-byte)
    const uint8_t op1 = code[pos++];
    uint8_t flags = kF_None;
    bool is_two_byte = false;
    uint8_t op2 = 0;

    if (op1 == 0x0F) {
        is_two_byte = true;
        if (pos >= max_bytes) return info;
        op2 = code[pos++];
        if (op2 == 0x38) {
            if (pos >= max_bytes) return info;
            ++pos; // 3rd opcode byte
            flags = kF_ModRM;
        } else if (op2 == 0x3A) {
            if (pos >= max_bytes) return info;
            ++pos; // 3rd opcode byte
            flags = kF_ModRM | kF_Imm8;
        } else {
            if (op2 == 0x0B) info.is_int3_or_ud2 = true;
            flags = ClassifyTwoByteOpcode(op2);
        }
    } else {
        if (op1 == 0xC3 || op1 == 0xC2 || op1 == 0xCB || op1 == 0xCA) info.is_ret = true;
        if (op1 == 0xCC) info.is_int3_or_ud2 = true;
        flags = ClassifyOneByteOpcode(op1);
    }

    uint8_t modrm = 0;
    if (flags & kF_ModRM) {
        if (!DecodeModRMAndSib(code, max_bytes, pos, has_67, modrm, info.has_rip_rel, info.disp_offset, info.rel_disp)) {
            return {};
        }
    }

    const uint8_t imm_kind = flags & 0xF0u;
    switch (imm_kind) {
        case kF_Imm8:
            if (pos + 1 > max_bytes) return {};
            pos += 1;
            break;
        case kF_Imm16:
            if (pos + 2 > max_bytes) return {};
            pos += 2;
            break;
        case kF_ImmZ: {
            const size_t sz = (!rex_w && has_66) ? 2u : 4u;
            if (pos + sz > max_bytes) return {};
            pos += sz;
            break;
        }
        case kF_ImmV: {
            const size_t sz = rex_w ? 8u : (has_66 ? 2u : 4u);
            if (pos + sz > max_bytes) return {};
            pos += sz;
            break;
        }
        case kF_ImmEnter:
            if (pos + 3 > max_bytes) return {};
            pos += 3;
            break;
        case kF_Moffs: {
            const size_t sz = has_67 ? 4u : 8u;
            if (pos + sz > max_bytes) return {};
            pos += sz;
            break;
        }
        case kF_Grp3B: {
            const uint8_t reg = (modrm >> 3) & 7u;
            if (reg == 0u || reg == 1u) { // TEST r/m8, imm8
                if (pos + 1 > max_bytes) return {};
                pos += 1;
            }
            break;
        }
        case kF_Grp3V: {
            const uint8_t reg = (modrm >> 3) & 7u;
            if (reg == 0u || reg == 1u) { // TEST r/m, immZ
                const size_t sz = (!rex_w && has_66) ? 2u : 4u;
                if (pos + sz > max_bytes) return {};
                pos += sz;
            }
            break;
        }
        case kF_Rel8: {
            if (pos + 1 > max_bytes) return {};
            info.disp_offset = static_cast<uint8_t>(pos);
            info.rel_disp = static_cast<int8_t>(code[pos]);
            pos += 1;
            if (!is_two_byte) {
                if (op1 == 0xEB) info.is_jmp_rel8 = true;
                else if (op1 >= 0x70 && op1 <= 0x7F) {
                    info.is_jcc_rel8 = true;
                    info.jcc_cc = op1 & 0x0Fu;
                } else if (op1 >= 0xE0 && op1 <= 0xE3) {
                    // LOOPNE / LOOPE / LOOP / JRCXZ rel8 cannot be trivially widened; reject prologue safely!
                    return {};
                }
            }
            break;
        }
        case kF_Rel32: {
            if (pos + 4 > max_bytes) return {};
            info.disp_offset = static_cast<uint8_t>(pos);
            info.rel_disp = ReadI32Le(code + pos);
            pos += 4;
            if (!is_two_byte) {
                if (op1 == 0xE8) info.is_call_rel32 = true;
                else if (op1 == 0xE9) info.is_jmp_rel32 = true;
            } else if (op2 >= 0x80 && op2 <= 0x8F) {
                info.is_jcc_rel32 = true;
                info.jcc_cc = op2 & 0x0Fu;
            }
            break;
        }
        default:
            break;
    }

    if (pos == 0 || pos > 15) return {};
    info.length = static_cast<uint8_t>(pos);
    if (info.has_rip_rel || info.is_call_rel32 || info.is_jmp_rel32 ||
        info.is_jmp_rel8 || info.is_jcc_rel8 || info.is_jcc_rel32) {
        info.target_addr = static_cast<uintptr_t>(static_cast<int64_t>(rip_addr + pos) + info.rel_disp);
    }
    return info;
}

bool X64Detour::Install(void* target, void* detour, void** out_trampoline, std::string* out_error) {
    auto fail = [&](const std::string& msg) {
        if (out_error) *out_error = msg;
        return false;
    };
    if (installed_) return true;
    if (!target || !detour) return fail("Null target or detour");

#ifndef _WIN32
    (void)out_trampoline;
    return fail("X64Detour only supported on Win64");
#else
    auto* tgt = static_cast<uint8_t*>(target);
    if (!IsRangeCommittedAndReadable(tgt, 32u)) {
        return fail("Target 32-byte window not committed/readable");
    }

    // Allocate near RWX slot (relay + trampoline) from shared 4 KiB slab pool (0 extra VirtualQuery/VirtualAlloc!)
    constexpr size_t kBlockSize = 256;
    void* block = AllocNearTrampolineSlot(target);
    if (!block) return fail("VirtualAlloc for trampoline failed");

    auto* blk = static_cast<uint8_t*>(block);
    // Reserve first 16 bytes for absolute relay jump to detour: FF 25 00 00 00 00 <detour_abs64>
    uint8_t* relay = blk;
    relay[0] = 0xFF;
    relay[1] = 0x25;
    WriteI32Le(relay + 2, 0);
    WriteU64Le(relay + 6, reinterpret_cast<uintptr_t>(detour));

    const bool use_near_jmp = FitsRel32(reinterpret_cast<uintptr_t>(tgt) + 5u, reinterpret_cast<uintptr_t>(relay));
    const size_t min_patch_len = use_near_jmp ? 5u : 14u;

    // Decode whole instructions covering >= min_patch_len bytes and relocate them into trampoline!
    uint8_t* tramp = blk + 32;
    size_t tramp_pos = 0;
    size_t src_pos = 0;

    while (src_pos < min_patch_len) {
        if (src_pos >= 28u) {
            FreeNearTrampolineSlot(block);
            return fail("Prologue exceeded 28 bytes");
        }
        // Coexist cleanly with plugins (PolyHook/MinHook/UE4SS/EFF) that already installed a 14-byte
        // absolute jump `FF 25 00 00 00 00 <abs64>` at target: preserve the full 14-byte stub verbatim
        // in our trampoline so chaining works even if our patch also uses 14 bytes!
        if (src_pos + 14u <= sizeof(orig_bytes_) &&
            tgt[src_pos] == 0xFF && tgt[src_pos + 1] == 0x25 && ReadI32Le(tgt + src_pos + 2) == 0) {
            std::memcpy(tramp + tramp_pos, tgt + src_pos, 14u);
            tramp_pos += 14u;
            src_pos += 14u;
            break;
        }
        const uintptr_t src_rip = reinterpret_cast<uintptr_t>(tgt + src_pos);
        const X64InsnInfo ins = DecodeX64Insn(tgt + src_pos, 32u - src_pos, src_rip);
        if (ins.length == 0 || src_pos + ins.length > sizeof(orig_bytes_)) {
            FreeNearTrampolineSlot(block);
            return fail("Failed to decode x64 prologue instruction");
        }
        if (ins.is_int3_or_ud2) {
            FreeNearTrampolineSlot(block);
            return fail("Hit INT3/UD2 inside prologue");
        }
        // Reject short branches jumping back inside the stolen prologue region [tgt, tgt + min_patch_len)
        if ((ins.is_jmp_rel8 || ins.is_jcc_rel8) &&
            ins.target_addr >= reinterpret_cast<uintptr_t>(tgt) &&
            ins.target_addr < reinterpret_cast<uintptr_t>(tgt) + std::max<size_t>(min_patch_len, src_pos + ins.length)) {
            FreeNearTrampolineSlot(block);
            return fail("Internal short branch targets overwritten prologue");
        }

        const uintptr_t dst_rip = reinterpret_cast<uintptr_t>(tramp + tramp_pos);
        if (ins.has_rip_rel) {
            // Relocate [RIP + disp32] relative to the new instruction end inside trampoline.
            if (!FitsRel32(dst_rip + ins.length, ins.target_addr)) {
                FreeNearTrampolineSlot(block);
                return fail("RIP-relative instruction out of +/-2GB trampoline range");
            }
            std::memcpy(tramp + tramp_pos, tgt + src_pos, ins.length);
            const int32_t new_disp = static_cast<int32_t>(
                static_cast<int64_t>(ins.target_addr) - static_cast<int64_t>(dst_rip + ins.length));
            WriteI32Le(tramp + tramp_pos + ins.disp_offset, new_disp);
            tramp_pos += ins.length;
        } else if (ins.is_call_rel32) {
            if (FitsRel32(dst_rip + 5u, ins.target_addr)) {
                tramp[tramp_pos] = 0xE8;
                WriteI32Le(tramp + tramp_pos + 1,
                           static_cast<int32_t>(static_cast<int64_t>(ins.target_addr) - static_cast<int64_t>(dst_rip + 5u)));
                tramp_pos += 5u;
            } else {
                // Indirect call through inline pointer: FF 15 02 00 00 00 EB 08 <abs64>
                tramp[tramp_pos + 0] = 0xFF;
                tramp[tramp_pos + 1] = 0x15;
                WriteI32Le(tramp + tramp_pos + 2, 2);
                tramp[tramp_pos + 6] = 0xEB;
                tramp[tramp_pos + 7] = 0x08;
                WriteU64Le(tramp + tramp_pos + 8, ins.target_addr);
                tramp_pos += 16u;
            }
        } else if (ins.is_jmp_rel32 || ins.is_jmp_rel8) {
            if (FitsRel32(dst_rip + 5u, ins.target_addr)) {
                tramp[tramp_pos] = 0xE9;
                WriteI32Le(tramp + tramp_pos + 1,
                           static_cast<int32_t>(static_cast<int64_t>(ins.target_addr) - static_cast<int64_t>(dst_rip + 5u)));
                tramp_pos += 5u;
            } else {
                tramp[tramp_pos + 0] = 0xFF;
                tramp[tramp_pos + 1] = 0x25;
                WriteI32Le(tramp + tramp_pos + 2, 0);
                WriteU64Le(tramp + tramp_pos + 6, ins.target_addr);
                tramp_pos += 14u;
            }
        } else if (ins.is_jcc_rel8 || ins.is_jcc_rel32) {
            if (FitsRel32(dst_rip + 6u, ins.target_addr)) {
                tramp[tramp_pos + 0] = 0x0F;
                tramp[tramp_pos + 1] = static_cast<uint8_t>(0x80u | ins.jcc_cc);
                WriteI32Le(tramp + tramp_pos + 2,
                           static_cast<int32_t>(static_cast<int64_t>(ins.target_addr) - static_cast<int64_t>(dst_rip + 6u)));
                tramp_pos += 6u;
            } else {
                // Invert Jcc short over 14-byte abs jmp: 7x 0E FF 25 00 00 00 00 <abs64>
                tramp[tramp_pos + 0] = static_cast<uint8_t>(0x70u | (ins.jcc_cc ^ 1u));
                tramp[tramp_pos + 1] = 14u;
                tramp[tramp_pos + 2] = 0xFF;
                tramp[tramp_pos + 3] = 0x25;
                WriteI32Le(tramp + tramp_pos + 4, 0);
                WriteU64Le(tramp + tramp_pos + 8, ins.target_addr);
                tramp_pos += 16u;
            }
        } else {
            std::memcpy(tramp + tramp_pos, tgt + src_pos, ins.length);
            tramp_pos += ins.length;
        }
        src_pos += ins.length;
        if (ins.is_ret && src_pos < min_patch_len) {
            FreeNearTrampolineSlot(block);
            return fail("Target function shorter than patch size");
        }
    }

    // Append absolute jump back to target + src_pos at end of trampoline
    const uintptr_t resume_addr = reinterpret_cast<uintptr_t>(tgt + src_pos);
    tramp[tramp_pos + 0] = 0xFF;
    tramp[tramp_pos + 1] = 0x25;
    WriteI32Le(tramp + tramp_pos + 2, 0);
    WriteU64Le(tramp + tramp_pos + 6, resume_addr);
    tramp_pos += 14u;

    std::memcpy(orig_bytes_, tgt, src_pos);
    FlushInstructionCache(GetCurrentProcess(), block, kBlockSize);

    const size_t prot_len = use_near_jmp ? 8u : src_pos;
    DWORD old_prot = 0;
    if (!VirtualProtect(tgt, prot_len, PAGE_EXECUTE_READWRITE, &old_prot)) {
        FreeNearTrampolineSlot(block);
        return fail("VirtualProtect(RWX) failed on target");
    }

    {
        ScopedSiblingThreadFreeze freezer;
        freezer.FreezeOutsideRange(reinterpret_cast<uintptr_t>(tgt), reinterpret_cast<uintptr_t>(tgt) + src_pos);
        if (use_near_jmp) {
            // Always write tgt[0..7] via a single atomic 8-byte exchange (even when src_pos > 8):
            // CPU enters at tgt[0] -> jumps immediately to relay -> trampoline executes stolen [0..src_pos-1]
            // and resumes at tgt+src_pos, so tgt[8..src_pos-1] never needs to be overwritten or torn!
            uint8_t patch[8]{};
            std::memcpy(patch, tgt, 8u);
            patch[0] = 0xE9;
            const int32_t rel = static_cast<int32_t>(
                static_cast<int64_t>(reinterpret_cast<uintptr_t>(relay)) -
                static_cast<int64_t>(reinterpret_cast<uintptr_t>(tgt) + 5u));
            WriteI32Le(patch + 1, rel);
            for (size_t i = 5; i < src_pos && i < 8u; ++i) patch[i] = 0x90;
            std::memcpy(patched_bytes_, patch, 5u);
            patched_len_ = 5u;
            uint64_t new_q = 0;
            std::memcpy(&new_q, patch, sizeof(new_q));
            InterlockedExchange64(reinterpret_cast<volatile LONG64*>(tgt), static_cast<LONG64>(new_q));
        } else {
            tgt[0] = 0xFF;
            tgt[1] = 0x25;
            WriteI32Le(tgt + 2, 0);
            WriteU64Le(tgt + 6, reinterpret_cast<uintptr_t>(detour));
            for (size_t i = 14; i < src_pos; ++i) tgt[i] = 0x90;
            std::memcpy(patched_bytes_, tgt, 14u);
            patched_len_ = 14u;
        }
        FlushInstructionCache(GetCurrentProcess(), tgt, prot_len);
    }

    DWORD dummy = 0;
    VirtualProtect(tgt, prot_len, old_prot, &dummy);

    target_ = target;
    trampoline_ = tramp;
    alloc_block_ = block;
    stolen_len_ = src_pos;
    used_near_jmp_ = use_near_jmp;
    patched_ = true;
    installed_ = true;
    if (out_trampoline) *out_trampoline = tramp;
    return true;
#endif
}

bool X64Detour::UnpatchTarget() {
    if (!patched_) return true;
    bool restored = true;
#ifdef _WIN32
    if (target_ && stolen_len_ > 0) {
        // Multi-plugin coexistence guard: if another plugin (UE4SS/EFF/MinHook/PolyHook) patched target_
        // AFTER SPF, do NOT overwrite their hook bytes (keep our trampoline alive as a passthrough)!
        if (patched_len_ > 0 && IsRangeCommittedAndReadable(static_cast<const uint8_t*>(target_), patched_len_) &&
            std::memcmp(target_, patched_bytes_, patched_len_) != 0) {
            restored = false;
        } else {
            const size_t prot_len = used_near_jmp_ ? 8u : stolen_len_;
            DWORD old_prot = 0;
            if (VirtualProtect(target_, prot_len, PAGE_EXECUTE_READWRITE, &old_prot)) {
                {
                    ScopedSiblingThreadFreeze freezer;
                    freezer.FreezeOutsideRange(
                        reinterpret_cast<uintptr_t>(target_),
                        reinterpret_cast<uintptr_t>(target_) + stolen_len_);
                    if (used_near_jmp_) {
                        uint8_t cur[8]{};
                        std::memcpy(cur, target_, 8u);
                        const size_t restore_len = std::min<size_t>(stolen_len_, 8u);
                        std::memcpy(cur, orig_bytes_, restore_len);
                        uint64_t q = 0;
                        std::memcpy(&q, cur, sizeof(q));
                        InterlockedExchange64(reinterpret_cast<volatile LONG64*>(target_), static_cast<LONG64>(q));
                    } else {
                        std::memcpy(target_, orig_bytes_, stolen_len_);
                    }
                    FlushInstructionCache(GetCurrentProcess(), target_, prot_len);
                }
                DWORD dummy = 0;
                VirtualProtect(target_, prot_len, old_prot, &dummy);
            } else {
                restored = false;
            }
        }
    }
#endif
    patched_ = false;
    installed_ = false;
    target_ = nullptr;
    stolen_len_ = 0;
    patched_len_ = 0;
    used_near_jmp_ = false;
    return restored;
}

void X64Detour::ReleaseTrampoline() {
#ifdef _WIN32
    if (alloc_block_) {
        FreeNearTrampolineSlot(alloc_block_);
    }
#endif
    trampoline_ = nullptr;
    alloc_block_ = nullptr;
}

void X64Detour::DetachAndLeak() {
    patched_ = false;
    installed_ = false;
    target_ = nullptr;
    trampoline_ = nullptr;
    alloc_block_ = nullptr;
    stolen_len_ = 0;
    patched_len_ = 0;
    used_near_jmp_ = false;
}

void X64Detour::Uninstall() {
    if (!installed_ && !patched_ && !alloc_block_) return;
    const bool had_patch = patched_;
    const bool unpatched = UnpatchTarget();
    if (!unpatched) {
        DetachAndLeak();
        return;
    }
#ifdef _WIN32
    if (had_patch && alloc_block_) {
        // Grace period so any thread currently exiting the relay/trampoline finishes before releasing slot.
        Sleep(10);
    }
#endif
    ReleaseTrampoline();
}

bool LooksLikeSecurityCheckCookie(
    const void* fn_addr,
    const std::function<bool(const void*, size_t)>& is_readable) {
    if (!fn_addr || !is_readable || !is_readable(fn_addr, 12)) return false;
    const auto* b = static_cast<const uint8_t*>(fn_addr);
    // MSVC __security_check_cookie: 48 3B 0D <disp32> (cmp rcx, [rip+__security_cookie]) followed by 75 xx / 0F 85
    if (b[0] == 0x48 && b[1] == 0x3B && b[2] == 0x0D) {
        if (b[7] == 0x75 || (b[7] == 0x0F && b[8] == 0x85)) return true;
    }
    return false;
}

namespace {

bool IsWriteToStackCodeOffset20(const uint8_t* ins, uint8_t len) {
    // Matches UE 5.4 P_FINISH (`Stack.Code += !!Stack.Code;`, FFrame::Code at offset 0x20):
    //   - inc qword ptr [reg+0x20]        : 48/49 FF [mod=01,reg=0] [sib?] 20
    //   - add qword ptr [reg+0x20], 1     : 48/49 83 [mod=01,reg=0] [sib?] 20 01
    //   - mov qword ptr [reg+0x20], reg64 : 48..4F 89 [mod=01] [sib?] 20
    if (len < 4) return false;
    const uint8_t rex = ins[0];
    if (rex < 0x48 || rex > 0x4F) return false; // Must have REX.W (64-bit pointer store/inc)
    const uint8_t op = ins[1];
    const uint8_t modrm = ins[2];
    const uint8_t mod = (modrm >> 6) & 3u;
    const uint8_t reg = (modrm >> 3) & 7u;
    const uint8_t rm = modrm & 7u;
    if (mod != 1u) return false; // disp8
    const size_t disp_idx = (rm == 4u) ? 4u : 3u; // skip SIB byte when rm == 4 (e.g. [r12+0x20])
    if (disp_idx >= len) return false;
    if (ins[disp_idx] != 0x20u) return false;

    if (op == 0x89u) return true;
    if (op == 0xFFu && reg == 0u) return true;
    if (op == 0x83u && reg == 0u && disp_idx + 1u < len && ins[disp_idx + 1u] == 0x01u) return true;
    return false;
}

} // namespace

UeExecCalleeResult ResolveNativeCalleeFromUeExecThunk(
    const void* exec_func,
    uintptr_t fframe_step_addr,
    uintptr_t module_base,
    size_t module_size,
    const std::function<bool(const void*, size_t)>& is_readable,
    const std::function<bool(const void*)>& is_executable,
    const std::vector<uintptr_t>& excluded_addrs) {
    UeExecCalleeResult res;
    if (!exec_func || !is_readable) {
        res.diag = "null exec_func";
        return res;
    }

    auto in_module = [&](uintptr_t addr) {
        if (module_base == 0 || module_size == 0) return true; // Test harness / arbitrary module mode
        return addr >= module_base && addr < (module_base + module_size);
    };

    // Follow up to 2 leading JMP rel32 thunks (common in incremental/LTCG builds)
    const uint8_t* code = static_cast<const uint8_t*>(exec_func);
    for (int hop = 0; hop < 2; ++hop) {
        if (!is_readable(code, 16)) {
            res.diag = "exec_func unreadable";
            return res;
        }
        const X64InsnInfo lead = DecodeX64Insn(code, 16, reinterpret_cast<uintptr_t>(code));
        if (lead.is_jmp_rel32 && in_module(lead.target_addr) &&
            is_readable(reinterpret_cast<const void*>(lead.target_addr), 16)) {
            code = reinterpret_cast<const uint8_t*>(lead.target_addr);
        } else {
            break;
        }
    }

    // Walk instructions inside DEFINE_FUNCTION(exec*) up to 768 bytes or function end.
    // Real UE 5.4 DEFINE_FUNCTION pattern:
    //   1) P_GET_* emits `if (Stack.Code) Stack.Step(...); else Stack.StepExplicitProperty(...);`
    //   2) P_FINISH emits `Stack.Code += !!Stack.Code;` -> writes [reg + 0x20]
    //   3) P_NATIVE_BEGIN -> P_THIS->NativeMethod(...) -> unique E8 rel32 or tail E9 rel32!
    constexpr size_t kMaxScan = 768;
    size_t pos = 0;

    auto follow_one_jmp = [&](uintptr_t addr) -> uintptr_t {
        if (!is_readable(reinterpret_cast<const void*>(addr), 8)) return addr;
        const auto* p = reinterpret_cast<const uint8_t*>(addr);
        if (p[0] == 0xE9) {
            const uintptr_t nxt = static_cast<uintptr_t>(static_cast<int64_t>(addr + 5u) + ReadI32Le(p + 1));
            if (in_module(nxt) && is_readable(reinterpret_cast<const void*>(nxt), 16)) {
                return nxt;
            }
        }
        return addr;
    };

    const uintptr_t norm_step = fframe_step_addr ? follow_one_jmp(fframe_step_addr) : 0;
    std::vector<uintptr_t> norm_excluded;
    norm_excluded.reserve(excluded_addrs.size());
    for (uintptr_t ea : excluded_addrs) {
        if (ea != 0) norm_excluded.push_back(follow_one_jmp(ea));
    }
    auto is_excluded = [&](uintptr_t raw_t, uintptr_t norm_t) {
        for (size_t i = 0; i < excluded_addrs.size(); ++i) {
            if (raw_t == excluded_addrs[i] || norm_t == norm_excluded[i]) return true;
        }
        return false;
    };

    struct CallRecord {
        uintptr_t target = 0;
        bool is_tail_jmp = false;
        bool after_p_finish = false;
    };
    std::vector<CallRecord> calls;

    // Batch-verify readable prefix of `code` (cuts ~80 per-instruction VirtualQuery syscalls to 1!).
    size_t verified_readable_end = 0;
    if (is_readable(code, kMaxScan + 16u)) {
        verified_readable_end = kMaxScan + 16u;
    }
    auto ensure_code_readable = [&](size_t at, size_t need) -> bool {
        if (at + need <= verified_readable_end) return true;
        const size_t chunk = std::min<size_t>(kMaxScan + 16u - at, std::max<size_t>(need, 64u));
        if (is_readable(code + at, chunk)) {
            verified_readable_end = at + chunk;
            return true;
        }
        return is_readable(code + at, need);
    };

    auto is_internal_func_jmp = [&](uintptr_t after_jmp_rip, uintptr_t raw_tgt) -> bool {
        const uintptr_t func_start = reinterpret_cast<uintptr_t>(code);
        if (raw_tgt < func_start || raw_tgt >= func_start + kMaxScan) return false;
        if (raw_tgt < after_jmp_rip) return true; // Backward jump into already-decoded bytes of this function
        // Forward jump: decode forward from after_jmp_rip to raw_tgt; if we hit INT3/UD2 or fail to land on raw_tgt,
        // then raw_tgt belongs to a separate function (e.g. a nearby tail-call target placed <768B away by the linker!).
        uintptr_t cur = after_jmp_rip;
        while (cur < raw_tgt) {
            const size_t rel_off = static_cast<size_t>(cur - func_start);
            if (!ensure_code_readable(rel_off, 16u)) return false;
            const X64InsnInfo probe = DecodeX64Insn(reinterpret_cast<const uint8_t*>(cur), 16, cur);
            if (probe.length == 0 || probe.is_int3_or_ud2) return false;
            cur += probe.length;
        }
        return cur == raw_tgt;
    };

    while (pos < kMaxScan) {
        if (!ensure_code_readable(pos, 16u)) break;
        const uintptr_t rip = reinterpret_cast<uintptr_t>(code + pos);
        const X64InsnInfo ins = DecodeX64Insn(code + pos, 16, rip);
        if (ins.length == 0 || ins.is_int3_or_ud2) break;

        if (IsWriteToStackCodeOffset20(code + pos, ins.length)) {
            res.saw_p_finish = true;
        }

        if (ins.is_call_rel32 || ins.is_jmp_rel32) {
            const uintptr_t raw_tgt = ins.target_addr;
            const uintptr_t tgt = follow_one_jmp(raw_tgt);
            const bool is_internal_jmp = ins.is_jmp_rel32 && is_internal_func_jmp(rip + ins.length, raw_tgt);
            if (!is_internal_jmp && in_module(tgt) &&
                is_readable(reinterpret_cast<const void*>(tgt), 16) &&
                (!is_executable || is_executable(reinterpret_cast<const void*>(tgt)))) {
                if (norm_step != 0 && (tgt == norm_step || raw_tgt == fframe_step_addr)) {
                    ++res.step_calls_seen;
                } else if (is_excluded(raw_tgt, tgt)) {
                    ++res.step_calls_seen; // Shared StepExplicitProperty / helper excluded
                } else if (!LooksLikeSecurityCheckCookie(reinterpret_cast<const void*>(tgt), is_readable)) {
                    const X64InsnInfo t0 = DecodeX64Insn(reinterpret_cast<const uint8_t*>(tgt), 16, tgt);
                    if (t0.length > 0 && !t0.is_ret && !t0.is_int3_or_ud2) {
                        ++res.candidate_calls_seen;
                        calls.push_back({tgt, ins.is_jmp_rel32, res.saw_p_finish});
                    }
                }
            }
            // Tail-call JMP after P_FINISH ends this thunk!
            if (ins.is_jmp_rel32 && !is_internal_jmp && res.saw_p_finish && !calls.empty()) {
                pos += ins.length;
                break;
            }
        }

        pos += ins.length;
        if (ins.is_ret && (res.saw_p_finish || (res.step_calls_seen > 0 && !calls.empty()))) {
            break;
        }
    }

    // Safety gate: NEVER guess a callee from a function that lacks BOTH P_FINISH and FFrame::Step!
    if (!res.saw_p_finish && res.step_calls_seen == 0) {
        char buf[192];
        std::snprintf(buf, sizeof(buf), "rejected_non_ue_thunk cands=%zu scanned=%zuB",
                      res.candidate_calls_seen, pos);
        res.diag = buf;
        return res;
    }

    // Any callee invoked >= 2 times in the same exec* thunk is a parameter-stepping helper
    // (e.g. FFrame::Step or FFrame::StepExplicitProperty), NEVER the target UFUNCTION method!
    auto count_target = [&](uintptr_t t) -> size_t {
        size_t n = 0;
        for (const auto& c : calls) {
            if (c.target == t) ++n;
        }
        return n;
    };

    for (const auto& c : calls) {
        if (count_target(c.target) >= 2u) {
            if (std::find(res.repeated_helper_addrs.begin(), res.repeated_helper_addrs.end(), c.target) ==
                res.repeated_helper_addrs.end()) {
                res.repeated_helper_addrs.push_back(c.target);
            }
        }
    }

    uintptr_t best_after_finish = 0;
    uintptr_t best_unique_any = 0;
    for (const auto& c : calls) {
        if (count_target(c.target) != 1u) continue;
        best_unique_any = c.target;
        if (c.after_p_finish) {
            best_after_finish = c.target;
        }
    }

    res.callee_addr = (best_after_finish != 0) ? best_after_finish : best_unique_any;
    char buf[224];
    std::snprintf(buf, sizeof(buf), "callee=0x%llX steps=%zu cands=%zu helpers=%zu p_finish=%d scanned=%zuB",
                  static_cast<unsigned long long>(res.callee_addr),
                  res.step_calls_seen, res.candidate_calls_seen,
                  res.repeated_helper_addrs.size(),
                  res.saw_p_finish ? 1 : 0, pos);
    res.diag = buf;
    return res;
}

} // namespace spf
