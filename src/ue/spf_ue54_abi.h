#pragma once

#include "core/spf_types.h"

#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#ifdef GetClassName
#undef GetClassName
#endif

namespace spf {

// ============================================================================
// UE 5.4.4 Win64 ABI Value Types (zero Windows.h dependency, unit-testable!)
// ============================================================================

struct UeFName {
    int32_t comparison_index = 0;
    int32_t number = 0;

    bool IsNone() const { return comparison_index == 0 && number == 0; }
    bool operator==(const UeFName& o) const {
        return comparison_index == o.comparison_index && number == o.number;
    }
};

template <typename T>
struct UeTArray {
    T* data = nullptr;
    int32_t num = 0;
    int32_t max = 0;
};

// UE 5.4 FString (UTF-16LE TArray<wchar_t> with null terminator included in num)
struct UeFString {
    wchar_t* data = nullptr;
    int32_t num = 0;
    int32_t max = 0;

    std::string ToUtf8() const;
};

// RAII owning UTF-16 buffer compatible with UE 5.4 FString parameter layout on stack.
struct OwnedUeFString {
    std::wstring storage;
    UeFString view{};

    explicit OwnedUeFString(std::string_view utf8 = {});
    UeFString& View() { return view; }
    const UeFString& View() const { return view; }
};

// GC-safe weak identity for any cached UObject* (validated in O(1) via FUObjectArray SerialNumber,
// UE 5.4 EInternalObjectFlags + EObjectFlags, and 6-field zero-serial ABA verification under SEH!)
struct UeWeakObjectHandle {
    int32_t object_index = -1;
    int32_t serial_number = 0;
    void* expected_ptr = nullptr;
    void* expected_class = nullptr;
    void* expected_outer = nullptr;
    void* expected_vtable = nullptr;
    UeFName expected_name{};

    bool IsSet() const { return expected_ptr != nullptr; }
};

// IDA-style read-only AOB pattern with optional RIP-relative 32-bit displacement resolution
struct AobPatternSpec {
    std::string pattern;     // e.g. "48 8B 05 ? ? ? ? 48 85 C0"
    int32_t rip_offset = -1; // Byte offset of int32 disp within match (<0 => return match address directly)
    int32_t rip_instr_len = 0;

    bool IsEmpty() const { return pattern.empty(); }
};

// Pure read-only AOB scanner over [image_base, image_base + image_size).
// Returns resolved target address (with RIP-relative displacement applied if rip_offset >= 0), or 0 if not found.
uintptr_t ScanReadOnlyAobPattern(const uint8_t* image_base, size_t image_size, const AobPatternSpec& spec);

// Multi-match read-only AOB scanner: invokes validator(resolved_addr) on every match and returns the first validated hit.
uintptr_t ScanReadOnlyAobPatternVerified(
    const uint8_t* image_base,
    size_t image_size,
    const AobPatternSpec& spec,
    const std::function<bool(uintptr_t resolved_addr)>& validator);

struct Ue54OffsetsProfile {
    std::string engine_version = "5.4.4";
    std::string game_profile = "SilverPalace_Win64";

    // Tier 2: Module-relative RVAs (0 = fall through to Tier 3 AOB patterns or external SpfBindUeSymbols)
    uint64_t rva_gobjects = 0;
    uint64_t rva_gnames = 0;
    uint64_t rva_gworld = 0;
    uint64_t rva_gengine = 0;
    uint64_t rva_process_event = 0;
    uint64_t rva_static_find_object = 0;
    uint64_t rva_static_load_object = 0;
    uint64_t rva_create_package = 0;
    uint64_t rva_load_package = 0;
    uint64_t rva_fmemory_realloc = 0;

    // Tier 3: Optional read-only AOB signatures for minor-patch resilience
    AobPatternSpec pat_gobjects{{}, 3, 7};
    AobPatternSpec pat_gnames{{}, 3, 7};
    AobPatternSpec pat_gworld{{}, 3, 7};
    AobPatternSpec pat_gengine{{}, 3, 7};
    AobPatternSpec pat_process_event{{}, -1, 0};
    AobPatternSpec pat_static_find_object{{}, -1, 0};
    AobPatternSpec pat_static_load_object{{}, -1, 0};
    AobPatternSpec pat_create_package{{}, -1, 0};
    AobPatternSpec pat_load_package{{}, -1, 0};
    AobPatternSpec pat_fmemory_realloc{{}, -1, 0};

    // FUObjectArray / FUObjectItem layout (UE 5.4.4 Win64 standard defaults for GC-safe weak handles)
    uint32_t gobjects_objects_ptr = 0x10;
    uint32_t gobjects_num_elements = 0x24;
    uint32_t gobjects_num_chunks = 0x2C;
    uint32_t gobjects_chunk_size = 65536;
    uint32_t fuobject_item_size = 0x18;
    uint32_t fuobject_item_object = 0x00;
    uint32_t fuobject_item_flags = 0x08;
    uint32_t fuobject_item_serial = 0x10;
    // UE 5.4 EInternalObjectFlags: Garbage(1<<21=0x00200000) | AsyncLoading(1<<27=0x08000000) |
    // Unreachable(1<<28=0x10000000) | LegacyBit29(1<<29=0x20000000) | PendingConstruction(1<<31=0x80000000) = 0xB8200000!
    uint32_t garbage_flags_mask = 0xB8200000u;
    // UE 5.4 EInternalObjectFlags::RootSet = 1 << 30 (verified against UE 5.4.4 ObjectMacros.h:624)
    static constexpr uint32_t kInternalRootSetFlag = 0x40000000u;

    // VTable indices
    uint32_t vtable_process_event = 77;
    uint32_t vtable_post_load = 25;

    // UObjectBase offsets (UE 5.4 Win64 standard defaults)
    uint32_t uobj_vtable = 0x00;
    uint32_t uobj_flags = 0x08;
    uint32_t uobj_internal_index = 0x0C;
    uint32_t uobj_class = 0x10;
    uint32_t uobj_name = 0x18;
    uint32_t uobj_outer = 0x20;

    // UStruct / UFunction offsets
    uint32_t ustruct_super = 0x40;
    uint32_t ustruct_children = 0x48;
    uint32_t ustruct_child_properties = 0x50;
    uint32_t ustruct_properties_size = 0x58;
    uint32_t ufunc_flags = 0xB0;
    uint32_t ufunc_num_parms = 0xB4;
    uint32_t ufunc_parms_size = 0xB6;
    uint32_t ufunc_native_ptr = 0xD8;

    // FField / FProperty offsets
    uint32_t ffield_class = 0x08;
    uint32_t ffield_next = 0x20;
    uint32_t ffield_name = 0x28;
    uint32_t fprop_element_size = 0x3C;
    uint32_t fprop_flags = 0x40;
    uint32_t fprop_offset_internal = 0x4C;

    // Dynamically reflected upper-layer offsets (auto-populated via FProperty at runtime; 0 = fallback default!)
    uint32_t skinned_mesh_asset = 0; // USkinnedMeshComponent::SkinnedAsset (or SkeletalMesh)
    uint32_t uclass_cdo = UINT32_MAX; // UClass::ClassDefaultObject (auto-calibrated ONCE in VerifyAndDiscover -> O(1) CDO lookup!)
    uint32_t user_widget_tree = 0x1D8;
    uint32_t widget_tree_all_widgets = 0x40;
    uint32_t engine_game_viewport = 0xA88;

    static Ue54OffsetsProfile Defaults() { return Ue54OffsetsProfile{}; }
};

bool LoadUe54OffsetsProfile(
    const std::string& ini_path,
    Ue54OffsetsProfile& out_profile,
    std::string* out_error = nullptr);

// Live UE 5.4 process function & global pointers (can be bound from RVAs, AOB scan, or external loader/test harness)
using UeProcessEventFn = void(__fastcall*)(void* obj, void* ufunc, void* params);
using UeNativeFuncPtr = void(__fastcall*)(void* context, void* stack, void* result);
using UeFrameStepFn = void(__fastcall*)(void* stack, void* context, void* result);
using UeStaticFindObjectFn = void*(__fastcall*)(void* uclass, void* outer, const wchar_t* name, bool exact_class);
using UeStaticLoadObjectFn = void*(__fastcall*)(
    void* uclass, void* outer, const wchar_t* name, const wchar_t* filename,
    uint32_t load_flags, void* sandbox, bool allow_object_reconciliation);
using UeCreatePackageFn = void*(__fastcall*)(const wchar_t* package_name);
using UeLoadPackageFn = void*(__fastcall*)(
    void* in_outer, const wchar_t* long_package_name_or_filename,
    uint32_t load_flags, void* in_reader_override, const void* instancing_context);
using UeMemoryReallocFn = void*(__fastcall*)(void* original, size_t count, uint32_t alignment);
using UeNameToStringFn = std::string(*)(UeFName name, void* user_ctx);
using UeFindNameFn = UeFName(*)(std::string_view name, void* user_ctx);

struct Ue54SymbolTable {
    uintptr_t module_base = 0;
    size_t image_size = 0;
    void* gobjects = nullptr;
    void* gnames = nullptr;
    void** gworld_ptr = nullptr;
    void** gengine_ptr = nullptr;
    UeProcessEventFn process_event = nullptr;
    UeStaticFindObjectFn static_find_object = nullptr;
    UeStaticLoadObjectFn static_load_object = nullptr;
    UeCreatePackageFn create_package = nullptr;
    UeLoadPackageFn load_package = nullptr;
    UeMemoryReallocFn fmemory_realloc = nullptr;

    // Optional pluggable FName resolver (defaults to standard UE 5.4 FNamePool reader if gnames != nullptr)
    UeNameToStringFn custom_name_to_string = nullptr;
    UeFindNameFn custom_find_name = nullptr;
    void* custom_name_ctx = nullptr;

    // Optional host callback for viewport widget mounting (UGameViewportClient::AddViewportWidgetContent)
    std::function<bool(void* uuser_widget, int z_order)> mount_viewport_widget_fn;
    std::function<void(void* uuser_widget)> unmount_viewport_widget_fn;

    bool HasCoreReflection() const {
        return process_event != nullptr && (gnames != nullptr || custom_name_to_string != nullptr);
    }
};

// Reflected FFieldClass kind for safe UFunction parameter marshaling
enum class ReflectedParamKind : uint8_t {
    Unknown = 0,
    Bool,
    Int,
    Float,
    Double,
    String,
    Name,
    Text,
    Object,
    Struct,
    Array,
};

// Described FProperty metadata read from a UFunction's ChildProperties chain
struct ReflectedParamInfo {
    std::string name;
    uint32_t offset = 0;
    int32_t element_size = 0;
    uint64_t property_flags = 0;
    ReflectedParamKind kind = ReflectedParamKind::Unknown;
    bool is_return_param = false;
    bool is_out_param = false;
    bool is_ref_param = false;
    bool is_bool = false;
    uint8_t bool_byte_offset = 0;
    uint8_t bool_byte_mask = 0;
    uint8_t bool_field_mask = 0;
};

// Clean offset-driven UE 5.4 UObject / UStruct / UFunction / FProperty reflection & GC-safe weak handle helper.
class Ue54ReflectionReader {
public:
    void Configure(const Ue54OffsetsProfile& profile, const Ue54SymbolTable& symbols) {
        profile_ = profile;
        symbols_ = symbols;
        std::lock_guard<std::mutex> lk(fname_cache_mu_);
        reverse_fname_cache_.clear();
        reverse_numbered_fname_cache_.clear();
        reverse_fname_neg_cache_.clear();
    }

    const Ue54OffsetsProfile& Profile() const { return profile_; }
    Ue54OffsetsProfile& MutableProfile() { return profile_; }
    const Ue54SymbolTable& Symbols() const { return symbols_; }
    Ue54SymbolTable& MutableSymbols() { return symbols_; }

    // 4-tier cascade: preserves externally pre-bound symbols, applies non-zero RVAs, then scans AOB patterns if image_size > 0.
    void ResolveSymbolsFromModuleImage(uintptr_t module_base, size_t image_size = 0);
    void ResolveSymbolsFromModuleBase(uintptr_t module_base) { ResolveSymbolsFromModuleImage(module_base, 0); }

    // GC-safe weak handle creation & O(1) FUObjectArray liveness verification
    UeWeakObjectHandle MakeWeak(const void* uobj) const;
    void* ResolveWeak(const UeWeakObjectHandle& handle) const;
    bool IsObjectAlive(const void* uobj) const;
    // Ref-counted UE 5.4 EInternalObjectFlags::RootSet pinning for saved transient materials/MIDs
    bool TryPinObjectRootSet(const void* uobj, bool& out_was_already_root) const;
    bool TryUnpinObjectRootSet(const UeWeakObjectHandle& handle) const;

    // Raw offset-based memory accessors (caller must pass valid/verified UObject/UStruct pointers)
    void* GetObjectClass(const void* uobj) const;
    void* GetObjectOuter(const void* uobj) const;
    int32_t GetObjectInternalIndex(const void* uobj) const;
    UeFName GetObjectFName(const void* uobj) const;
    std::string GetObjectName(const void* uobj) const;
    std::string GetClassName(const void* uobj) const;
    std::string GetFullObjectPath(const void* uobj) const;

    std::string ResolveFName(UeFName name) const;
    void RememberFName(std::string_view resolved_name, UeFName name) const;
    UeFName MakeFName(std::string_view name) const;

    // Walk UStruct::SuperStruct and Children (UField linked list via Next at offset 0x28) to find UFunction by name.
    void* FindFunction(const void* uobj_or_class, std::string_view func_name, bool input_is_class = false) const;

    // Walk UStruct::SuperStruct and ChildProperties (FField linked list) to dynamically resolve FProperty Offset_Internal!
    bool FindPropertyOffset(
        const void* uobj_or_class,
        std::string_view prop_name,
        uint32_t& out_offset,
        int32_t* out_elem_size = nullptr,
        bool input_is_class = false) const;

    // Extended FProperty lookup returning the raw FField* pointer (for FStructProperty::Struct / FArrayProperty::Inner).
    const void* FindPropertyField(
        const void* uobj_or_class,
        std::string_view prop_name,
        uint32_t& out_offset,
        int32_t* out_elem_size = nullptr,
        bool input_is_class = false) const;

    // Dynamic FProperty subclass helpers (automatically adapts to both 8-byte compact and 16-byte FFieldVariant!).
    uint32_t PropertySubclassPayloadOffset() const { return profile_.fprop_offset_internal + 0x2Cu; }
    std::string GetFieldClassName(const void* ffield) const;
    const void* GetStructPropertyStruct(const void* fprop) const;
    const void* GetArrayPropertyInner(const void* fprop) const;

    // Lock-free zero-allocation lowercase FNV-1a hash directly over GNames entry (0 heap allocs, 0 mutexes!).
    static uint64_t HashShortNameLowerFnv1a(std::string_view s) {
        uint64_t h = 14695981039346656037ULL;
        for (unsigned char c : s) {
            if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + ('a' - 'A'));
            h ^= c;
            h *= 1099511628211ULL;
        }
        return h == 0ULL ? 1ULL : h;
    }
    bool HashFNameLowerZeroAlloc(UeFName name, uint64_t& out_hash) const;
    // Single-pass zero-allocation lowercase ASCII extraction + FNV-1a hash directly from GNames (0 heap allocs, 0 locks!).
    bool ReadFNameAsciiLowerZeroAlloc(
        UeFName name,
        char* out_buf,
        size_t buf_cap,
        size_t& out_len,
        uint64_t& out_hash) const;

    // Fallback GUObjectArray lookup by full UE path or short object name (zero StaticLoadObject AOB required!).
    void* FindLoadedObjectByPathOrName(std::string_view ue_path_or_name, bool require_class = false) const;

    // Enumerate FProperty parameters on a UFunction (walks ChildProperties -> FField::Next).
    std::vector<ReflectedParamInfo> EnumerateFunctionParams(const void* ufunc) const;
    uint16_t GetFunctionParmsSize(const void* ufunc) const;

    // Helper: read/write typed parameter values from a ProcessEvent parameter buffer using reflected offset/size.
    static bool ReadBoolParam(const void* params, const ReflectedParamInfo& p);
    static int64_t ReadIntParam(const void* params, const ReflectedParamInfo& p);
    static double ReadFloatOrDoubleParam(const void* params, const ReflectedParamInfo& p);
    static std::string ReadStringOrNameParam(
        const void* params,
        const ReflectedParamInfo& p,
        const Ue54ReflectionReader& reader);
    static void* ReadPtrParam(const void* params, const ReflectedParamInfo& p);

    static void WriteBoolParam(void* params, const ReflectedParamInfo& p, bool v);
    static void WriteIntParam(void* params, const ReflectedParamInfo& p, int64_t v);
    static void WriteFloatOrDoubleParam(void* params, const ReflectedParamInfo& p, double v);
    static void WritePtrParam(void* params, const ReflectedParamInfo& p, void* ptr);

private:
    const void* GetObjectItemPtr(int32_t object_index) const;
    bool FindFNameInPoolZeroAlloc(
        std::string_view low_name,
        uint32_t start_block,
        uint32_t start_cursor,
        uint32_t end_block,
        uint32_t end_cursor,
        int32_t& out_comp_idx) const;
    bool ResolveOrScanFNameBase(std::string_view low_name, int32_t& out_comp_idx) const;

    Ue54OffsetsProfile profile_ = Ue54OffsetsProfile::Defaults();
    Ue54SymbolTable symbols_{};
    struct CachedFNameIdx {
        int32_t idx = 0;
        uint64_t last_use = 0;
    };
    struct CachedNumberedFName {
        UeFName name{};
        uint64_t last_use = 0;
    };
    struct CachedNegFName {
        uint64_t pool_pos = 0;
        uint64_t last_use = 0;
    };
    mutable std::mutex fname_cache_mu_;
    mutable uint64_t fname_lru_seq_ = 0;
    mutable std::unordered_map<std::string, CachedFNameIdx> reverse_fname_cache_;
    mutable std::unordered_map<std::string, CachedNumberedFName> reverse_numbered_fname_cache_;
    mutable std::unordered_map<std::string, CachedNegFName> reverse_fname_neg_cache_; // low_name -> (block<<32)|cursor
};

} // namespace spf
