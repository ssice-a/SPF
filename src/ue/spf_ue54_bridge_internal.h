#pragma once

#include "ue/spf_ue54_live_bridge.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <excpt.h>
#include <initializer_list>
#include <string>
#include <string_view>
#ifdef _WIN32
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
#ifdef GetObject
#undef GetObject
#endif
#ifdef PlaySound
#undef PlaySound
#endif
#endif

namespace spf {
namespace ue54_internal {

constexpr uint64_t kCpfParm = 0x0000000000000080ULL;
constexpr uint64_t kCpfOutParm = 0x0000000000000100ULL;
constexpr uint64_t kCpfReturnParm = 0x0000000000000400ULL;
constexpr uint64_t kCpfReferenceParm = 0x0000000008000000ULL;

// UE 5.4 ESlateVisibility values
constexpr uint8_t kSlateVisible = 0;
constexpr uint8_t kSlateCollapsed = 1;
constexpr uint8_t kSlateHidden = 2;
constexpr uint8_t kSlateHitTestInvisible = 3;
constexpr uint8_t kSlateSelfHitTestInvisible = 4;

// UE 5.4 ETeleportType values
constexpr uint8_t kTeleportResetPhysics = 2;

// UE 5.4 EObjectFlags dead/garbage bits on UObjectBase::ObjectFlags
constexpr uint32_t kUObjDeadFlagsMask = 0x00008000u | 0x00010000u | 0x40000000u; // RF_BeginDestroyed | RF_FinishDestroyed | RF_MirroredGarbage

// Negative asset-resolution TTL (30 seconds): avoids repeated blocking Pak probes/full scans on missing assets
// while still allowing late-streaming assets to recover (and cleared immediately on F10 reload / map transition).
constexpr uint64_t kFailedAssetTtlMs = 30000u;

extern thread_local int g_tls_internal_pe_depth;

struct ScopedInternalPeDepth {
    ScopedInternalPeDepth() noexcept { ++g_tls_internal_pe_depth; }
    ~ScopedInternalPeDepth() noexcept { --g_tls_internal_pe_depth; }
    ScopedInternalPeDepth(const ScopedInternalPeDepth&) = delete;
    ScopedInternalPeDepth& operator=(const ScopedInternalPeDepth&) = delete;
};

inline uint64_t NowSteadyMs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

inline bool IsFastUserPtr(const void* ptr) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    return addr >= 0x10000ULL && addr <= 0x00007FFFFFFEFFFFULL && (addr & 0x7ULL) == 0;
}

inline bool IsFastWidePtr(const void* ptr) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    return addr >= 0x10000ULL && addr <= 0x00007FFFFFFEFFFFULL && (addr & 0x1ULL) == 0;
}

inline bool SameWeakIdentityOrPromoted(const UeWeakObjectHandle& a, const UeWeakObjectHandle& b) noexcept {
    if (!a.expected_ptr || a.expected_ptr != b.expected_ptr) return false;
    if (a.object_index != b.object_index) return false;
    if (a.expected_class != b.expected_class) return false;
    if (!(a.expected_name == b.expected_name)) return false;
    return a.serial_number == 0 || b.serial_number == 0 || a.serial_number == b.serial_number;
}

template <typename MapT>
inline void EvictHalfMap(MapT& m) {
    const size_t target = m.size() / 2u;
    size_t removed = 0;
    for (auto it = m.begin(); it != m.end() && removed < target; ) {
        it = m.erase(it);
        ++removed;
    }
}

template <typename T>
inline T ReadAt(const void* base, uint32_t offset) {
    T val{};
    if (!base) return val;
    std::memcpy(&val, static_cast<const uint8_t*>(base) + offset, sizeof(T));
    return val;
}

template <typename T>
inline void WriteAt(void* base, uint32_t offset, const T& val) {
    if (!base) return;
    std::memcpy(static_cast<uint8_t*>(base) + offset, &val, sizeof(T));
}

inline bool StartsWithIgnoreCaseLocal(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && EqualsIgnoreCase(s.substr(0, prefix.size()), prefix);
}

inline bool ParamNameMatches(std::string_view prop_name, std::initializer_list<std::string_view> aliases) {
    for (auto a : aliases) {
        if (EqualsIgnoreCase(prop_name, a)) return true;
    }
    return false;
}

inline char AsciiLowerByte(uint8_t c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : static_cast<char>(c);
}

inline std::wstring Utf8ToWideBasic(std::string_view utf8) {
    std::wstring out;
    out.reserve(utf8.size());
    size_t i = 0;
    while (i < utf8.size()) {
        const unsigned char c = static_cast<unsigned char>(utf8[i]);
        if (c < 0x80) {
            out.push_back(static_cast<wchar_t>(c));
            ++i;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < utf8.size()) {
            const uint32_t cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3F);
            out.push_back(static_cast<wchar_t>(cp));
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < utf8.size()) {
            const uint32_t cp = ((c & 0x0F) << 12) |
                                ((static_cast<unsigned char>(utf8[i + 1]) & 0x3F) << 6) |
                                (static_cast<unsigned char>(utf8[i + 2]) & 0x3F);
            out.push_back(static_cast<wchar_t>(cp));
            i += 3;
        } else {
            out.push_back(L'?');
            ++i;
        }
    }
    return out;
}

// Zero-overhead x64 table-based SEH guard: protects against GC-freed / unmapped UObject pages
// during map transitions without any VirtualQuery syscall!
inline bool SafeReadInt32Raw(const void* addr, int32_t& out_val) noexcept {
    if (!addr) return false;
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    if (a < 0x10000ULL || a > 0x00007FFFFFFEFFFFULL) return false;
    __try {
        out_val = *reinterpret_cast<const volatile int32_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool SafeReadMemRaw(const void* src, void* dst, size_t size) noexcept {
    if (!src || !dst || size == 0) return false;
    const uintptr_t a = reinterpret_cast<uintptr_t>(src);
    if (a < 0x10000ULL || a > 0x00007FFFFFFEFFFFULL) return false;
    if (a + size < a || a + size > 0x00007FFFFFFEFFFFULL) return false;
    __try {
        std::memcpy(dst, src, size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool SafeReadPtrRaw(const void* addr, void*& out_ptr) noexcept {
    out_ptr = nullptr;
    if (!addr) return false;
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    if (a < 0x10000ULL || a > 0x00007FFFFFFEFFFFULL) return false;
    __try {
        out_ptr = *reinterpret_cast<void* const volatile*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_ptr = nullptr;
        return false;
    }
}

inline bool SafeWriteU32Raw(void* addr, uint32_t val) noexcept {
    if (!addr) return false;
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    if (a < 0x10000ULL || a > 0x00007FFFFFFEFFFFULL) return false;
    __try {
        *reinterpret_cast<volatile uint32_t*>(addr) = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Atomic 32-bit read-modify-write for UE UMaterial UsageFlags / packed bitfields shared with RenderThread.
inline bool SafeAtomicPatchU32Raw(void* addr, uint32_t clear_mask, uint32_t set_mask, uint32_t* out_prev = nullptr) noexcept {
    if (!addr) return false;
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    if (a < 0x10000ULL || a > 0x00007FFFFFFEFFFFULL || (a & 3u) != 0) return false;
    __try {
        auto* slot = reinterpret_cast<volatile LONG*>(addr);
        for (int tries = 0; tries < 32; ++tries) {
            const LONG cur = *slot;
            const uint32_t cur_u = static_cast<uint32_t>(cur);
            const uint32_t next_u = (cur_u & ~clear_mask) | set_mask;
            if (next_u == cur_u) {
                if (out_prev) *out_prev = cur_u;
                return true;
            }
            if (InterlockedCompareExchange(slot, static_cast<LONG>(next_u), cur) == cur) {
                if (out_prev) *out_prev = cur_u;
                return true;
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Zero-C++-unwind SEH trampoline: catches hardware/memory faults (AV, guard pages) cleanly under
// /EHsc /W4 /WX without C2712, while intentionally letting MSVC C++ exceptions (0xE06D7363) unwind
// destructors normally to the outer C++ try/catch firewall!
inline bool InvokeWithSehRaw(void (*thunk)(void*), void* ctx, uint32_t* out_code = nullptr) {
    if (!thunk) return false;
    __try {
        thunk(ctx);
        return true;
    } __except (GetExceptionCode() == 0xE06D7363u ? EXCEPTION_CONTINUE_SEARCH : EXCEPTION_EXECUTE_HANDLER) {
        if (out_code) *out_code = static_cast<uint32_t>(GetExceptionCode());
        return false;
    }
}

template <typename Fn>
inline bool InvokeWithSeh(Fn&& fn, uint32_t* out_code = nullptr) {
    struct Holder {
        Fn* f;
    } h{&fn};
    return InvokeWithSehRaw(
        [](void* p) { (*static_cast<Holder*>(p)->f)(); },
        &h,
        out_code);
}

// Per-subsystem SEH circuit breaker: degrades ONLY the faulting UE subsystem on patch offset drift
// instead of crashing the entire game process!
struct SubsystemCircuitBreaker {
    std::atomic<uint32_t> fault_count{0};
    std::atomic<bool> tripped{false};
    std::atomic<uint32_t> last_exception_code{0};

    bool IsTripped() const noexcept { return tripped.load(std::memory_order_acquire); }
    bool RecordFault(uint32_t exc_code, uint32_t trip_threshold = 3u) noexcept {
        last_exception_code.store(exc_code, std::memory_order_relaxed);
        const uint32_t c = fault_count.fetch_add(1u, std::memory_order_acq_rel) + 1u;
        if (c >= trip_threshold) {
            return !tripped.exchange(true, std::memory_order_acq_rel);
        }
        return false;
    }
    void Reset() noexcept {
        fault_count.store(0u, std::memory_order_relaxed);
        last_exception_code.store(0u, std::memory_order_relaxed);
        tripped.store(false, std::memory_order_release);
    }
};

inline void WriteUeVec3Param(void* buf, const ReflectedParamInfo& p, double x, double y, double z) {
    if (p.element_size >= 24) {
        const double v[3] = {x, y, z};
        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, v, sizeof(v));
    } else if (p.element_size >= 12) {
        const float v[3] = {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, v, sizeof(v));
    }
}

inline void ReadUeVec3Param(const void* buf, const ReflectedParamInfo& p, double& x, double& y, double& z) {
    if (p.element_size >= 24) {
        double v[3]{};
        std::memcpy(v, static_cast<const uint8_t*>(buf) + p.offset, sizeof(v));
        x = v[0]; y = v[1]; z = v[2];
    } else if (p.element_size >= 12) {
        float v[3]{};
        std::memcpy(v, static_cast<const uint8_t*>(buf) + p.offset, sizeof(v));
        x = v[0]; y = v[1]; z = v[2];
    }
}

inline void ReadUeVec2Param(const void* buf, const ReflectedParamInfo& p, double& x, double& y) {
    if (p.element_size >= 16) {
        double v[2]{};
        std::memcpy(v, static_cast<const uint8_t*>(buf) + p.offset, sizeof(v));
        x = v[0]; y = v[1];
    } else if (p.element_size >= 8) {
        float v[2]{};
        std::memcpy(v, static_cast<const uint8_t*>(buf) + p.offset, sizeof(v));
        x = v[0]; y = v[1];
    }
}

inline const char* BlendModeByteToString(uint8_t bm) {
    switch (bm) {
        case 0: return "Opaque";
        case 1: return "Masked";
        case 2: return "Translucent";
        case 3: return "Additive";
        case 4: return "Modulate";
        case 5: return "AlphaComposite";
        case 6: return "AlphaHoldout";
        default: return "Unknown";
    }
}

struct BoolBitSpec {
    uint8_t byte_off = 0;
    uint8_t byte_mask = 1u;
    uint8_t field_mask = 0xFFu;
};

inline BoolBitSpec ExtractBoolBitSpec(
    const Ue54ReflectionReader& refl,
    const void* prop_field) {
    BoolBitSpec spec;
    if (!prop_field) return spec;
    const uint32_t pay = refl.PropertySubclassPayloadOffset();
    const uint8_t fsz = ReadAt<uint8_t>(prop_field, pay + 0u);
    const uint8_t boff = ReadAt<uint8_t>(prop_field, pay + 1u);
    const uint8_t bmask = ReadAt<uint8_t>(prop_field, pay + 2u);
    const uint8_t fmask = ReadAt<uint8_t>(prop_field, pay + 3u);
    if (fsz > 0u && fsz <= 8u && boff < 8u && bmask != 0u && fmask != 0u) {
        spec.byte_off = boff;
        spec.byte_mask = bmask;
        spec.field_mask = fmask;
    }
    return spec;
}

inline bool ReadBoolBitSpec(const void* base, uint32_t prop_off, const BoolBitSpec& spec) {
    if (!base || prop_off == UINT32_MAX) return false;
    return (ReadAt<uint8_t>(base, prop_off + spec.byte_off) & spec.field_mask) != 0u;
}

inline void WriteBoolBitSpec(void* base, uint32_t prop_off, const BoolBitSpec& spec, bool val) {
    if (!base || prop_off == UINT32_MAX) return;
#ifdef _WIN32
    // Lock-free 32-bit aligned CAS: prevents torn sibling bitfield writes against UE RenderThread /
    // ParallelEvaluateAnimation worker threads sharing the same packed uint32 bitfield word!
    uint8_t* target_byte = static_cast<uint8_t*>(base) + prop_off + spec.byte_off;
    const uintptr_t byte_addr = reinterpret_cast<uintptr_t>(target_byte);
    const uintptr_t word_addr = byte_addr & ~static_cast<uintptr_t>(3u);
    const uint32_t shift = static_cast<uint32_t>((byte_addr - word_addr) * 8u);
    const uint32_t clear_mask = ~(static_cast<uint32_t>(spec.field_mask) << shift);
    const uint32_t set_bits = (val ? static_cast<uint32_t>(spec.byte_mask) : 0u) << shift;
    auto* word_ptr = reinterpret_cast<volatile LONG*>(word_addr);
    for (int spin = 0; spin < 32; ++spin) {
        const LONG cur = *word_ptr;
        const LONG next = static_cast<LONG>((static_cast<uint32_t>(cur) & clear_mask) | set_bits);
        if (cur == next) return;
        if (InterlockedCompareExchange(word_ptr, next, cur) == cur) return;
    }
#else
    const uint8_t cur = ReadAt<uint8_t>(base, prop_off + spec.byte_off);
    const uint8_t next = static_cast<uint8_t>(
        (cur & static_cast<uint8_t>(~spec.field_mask)) | (val ? spec.byte_mask : 0u));
    WriteAt<uint8_t>(base, prop_off + spec.byte_off, next);
#endif
}

inline bool ReadPropertyBoolBit(
    const Ue54ReflectionReader& refl,
    const void* obj_or_struct,
    const void* prop_field,
    uint32_t prop_off) {
    if (!obj_or_struct || !prop_field) return false;
    const BoolBitSpec spec = ExtractBoolBitSpec(refl, prop_field);
    return ReadBoolBitSpec(obj_or_struct, prop_off, spec);
}

} // namespace ue54_internal
} // namespace spf
