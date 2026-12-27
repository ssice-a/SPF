#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace spf {

// Decoded single x86-64 instruction metadata for safe prologue relocation & UE thunk analysis.
struct X64InsnInfo {
    uint8_t length = 0;            // Total instruction length in bytes (0 = invalid / unsupported)
    bool is_ret = false;           // C3 / C2 / CB / CA
    bool is_int3_or_ud2 = false;   // CC / 0F 0B
    bool is_call_rel32 = false;    // E8 rel32
    bool is_jmp_rel32 = false;     // E9 rel32
    bool is_jmp_rel8 = false;      // EB rel8
    bool is_jcc_rel8 = false;      // 70..7F rel8
    bool is_jcc_rel32 = false;     // 0F 80..8F rel32
    bool has_rip_rel = false;      // ModRM mod==00 && rm==101 (RIP + disp32)
    uint8_t disp_offset = 0;       // Byte offset of rel/disp field within instruction
    uint8_t jcc_cc = 0;            // Condition code 0..15 for conditional jumps
    int32_t rel_disp = 0;          // Signed relative displacement (rel8 sign-extended or rel32)
    uintptr_t target_addr = 0;     // Resolved absolute target address (rip_next + rel_disp) when applicable
};

// Exact x86-64 instruction length decoder covering legacy prefixes, REX, VEX/EVEX,
// 1/2/3-byte opcodes, ModRM/SIB, displacements, immediates, RIP-relative ops, and branches.
X64InsnInfo DecodeX64Insn(const uint8_t* code, size_t max_bytes, uintptr_t rip_addr);

// Lightweight, zero-dependency, self-contained x64 inline trampoline detour.
// Allocates RWX relay+trampoline memory within +/-2GB of target when possible (5-byte E9 patch),
// automatically relocating RIP-relative instructions and relative branches in the stolen prologue,
// and cleanly restores exact original bytes on Uninstall().
class X64Detour {
public:
    X64Detour() = default;
    ~X64Detour() { Uninstall(); }

    X64Detour(const X64Detour&) = delete;
    X64Detour& operator=(const X64Detour&) = delete;

    bool Install(void* target, void* detour, void** out_trampoline, std::string* out_error = nullptr);
    // Two-phase safe teardown:
    //   1) UnpatchTarget() atomically restores original prologue bytes if our patch is still intact
    //      (returns false without clobbering if another plugin overwrote target_ after SPF).
    //   2) ReleaseTrampoline() frees the trampoline slab ONLY after the caller confirms in-flight drain == 0.
    //   3) DetachAndLeak() abandons ownership of the trampoline slab without VirtualFree when drain timed out
    //      or a downstream plugin chained over target_.
    bool UnpatchTarget();
    void ReleaseTrampoline();
    void DetachAndLeak();
    void Uninstall();

    bool IsInstalled() const { return installed_; }
    void* Target() const { return target_; }
    void* Trampoline() const { return trampoline_; }

private:
    bool installed_ = false;
    bool patched_ = false;
    bool used_near_jmp_ = false;
    void* target_ = nullptr;
    void* trampoline_ = nullptr;
    void* alloc_block_ = nullptr;
    size_t stolen_len_ = 0;
    size_t patched_len_ = 0;
    uint8_t orig_bytes_[32]{};
    uint8_t patched_bytes_[16]{};
};

// Disassembles a decrypted UE 5.4 DEFINE_FUNCTION(exec*) thunk using DecodeX64Insn
// to recover the underlying non-virtual C++ member function (e.g. USkinnedMeshComponent::ShowMaterialSection
// or ShowAllMaterialSections) with zero hardcoded RVAs or AOBs.
struct UeExecCalleeResult {
    uintptr_t callee_addr = 0;
    size_t step_calls_seen = 0;
    size_t candidate_calls_seen = 0;
    bool saw_p_finish = false;
    std::vector<uintptr_t> repeated_helper_addrs;
    std::string diag;
};

UeExecCalleeResult ResolveNativeCalleeFromUeExecThunk(
    const void* exec_func,
    uintptr_t fframe_step_addr,
    uintptr_t module_base,
    size_t module_size,
    const std::function<bool(const void*, size_t)>& is_readable,
    const std::function<bool(const void*)>& is_executable,
    const std::vector<uintptr_t>& excluded_addrs = {});

// Returns true if code looks like MSVC's __security_check_cookie helper (cmp rcx, [rip+...]; jne ...).
bool LooksLikeSecurityCheckCookie(
    const void* fn_addr,
    const std::function<bool(const void*, size_t)>& is_readable);

} // namespace spf
