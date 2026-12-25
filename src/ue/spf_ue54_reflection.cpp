#include "ue/spf_ue54_bridge_internal.h"

#include "core/spf_ini_parser.h"
#include "core/spf_log.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace spf {

using namespace ue54_internal;

namespace {

ReflectedParamKind ClassifyFieldParamKind(std::string_view fcls) {
    if (fcls.empty()) return ReflectedParamKind::Unknown;
    if (EqualsIgnoreCase(fcls, "BoolProperty")) return ReflectedParamKind::Bool;
    if (EqualsIgnoreCase(fcls, "StrProperty")) return ReflectedParamKind::String;
    if (EqualsIgnoreCase(fcls, "NameProperty")) return ReflectedParamKind::Name;
    if (EqualsIgnoreCase(fcls, "TextProperty")) return ReflectedParamKind::Text;
    if (EqualsIgnoreCase(fcls, "FloatProperty")) return ReflectedParamKind::Float;
    if (EqualsIgnoreCase(fcls, "DoubleProperty")) return ReflectedParamKind::Double;
    if (EqualsIgnoreCase(fcls, "StructProperty")) return ReflectedParamKind::Struct;
    if (EqualsIgnoreCase(fcls, "ArrayProperty")) return ReflectedParamKind::Array;
    if (EqualsIgnoreCase(fcls, "IntProperty") || EqualsIgnoreCase(fcls, "Int8Property") ||
        EqualsIgnoreCase(fcls, "Int16Property") || EqualsIgnoreCase(fcls, "Int64Property") ||
        EqualsIgnoreCase(fcls, "UInt16Property") || EqualsIgnoreCase(fcls, "UInt32Property") ||
        EqualsIgnoreCase(fcls, "UInt64Property") || EqualsIgnoreCase(fcls, "ByteProperty") ||
        EqualsIgnoreCase(fcls, "EnumProperty")) {
        return ReflectedParamKind::Int;
    }
    if (EqualsIgnoreCase(fcls, "ObjectProperty") || EqualsIgnoreCase(fcls, "ClassProperty") ||
        EqualsIgnoreCase(fcls, "WeakObjectProperty") || EqualsIgnoreCase(fcls, "SoftObjectProperty") ||
        EqualsIgnoreCase(fcls, "SoftClassProperty") || EqualsIgnoreCase(fcls, "InterfaceProperty")) {
        return ReflectedParamKind::Object;
    }
    return ReflectedParamKind::Unknown;
}

bool TryParseU64HexOrDec(std::string_view sv, uint64_t& out) {
    const std::string s = TrimCopy(sv);
    if (s.empty()) return false;
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s.c_str(), &end, 0);
    if (end == s.c_str() || *end != '\0') return false;
    out = static_cast<uint64_t>(v);
    return true;
}

bool TryParseI32(std::string_view sv, int32_t& out) {
    const std::string s = TrimCopy(sv);
    if (s.empty()) return false;
    char* end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 0);
    if (end == s.c_str() || *end != '\0') return false;
    out = static_cast<int32_t>(v);
    return true;
}

bool TryParseI32Dec(std::string_view sv, int32_t& out) {
    const std::string s = TrimCopy(sv);
    if (s.empty() || s.size() > 10u) return false;
    if (s.size() > 1u && s[0] == '0') return false;
    for (unsigned char c : s) {
        if (c < '0' || c > '9') return false;
    }
    char* end = nullptr;
    const long long v = std::strtoll(s.c_str(), &end, 10);
    if (end == s.c_str() || *end != '\0' || v < 0 || v > INT32_MAX) return false;
    out = static_cast<int32_t>(v);
    return true;
}

uint32_t ReadOffsetU32(const IniSection* sec, std::string_view key, uint32_t fallback) {
    if (!sec) return fallback;
    if (const auto* e = sec->FindFirst(key)) {
        uint64_t v = fallback;
        if (TryParseU64HexOrDec(e->value, v)) return static_cast<uint32_t>(v);
    }
    return fallback;
}

uint64_t ReadOffsetU64(const IniSection* sec, std::string_view key, uint64_t fallback) {
    if (!sec) return fallback;
    if (const auto* e = sec->FindFirst(key)) {
        uint64_t v = fallback;
        if (TryParseU64HexOrDec(e->value, v)) return v;
    }
    return fallback;
}

void ReadPatternSpec(const IniSection* sec, const std::string& key, AobPatternSpec& spec) {
    if (!sec) return;
    if (const auto* e = sec->FindFirst(key)) {
        spec.pattern = TrimCopy(e->value);
    }
    if (const auto* re = sec->FindFirst(key + "_rip")) {
        const auto parts = SplitTrimmed(re->value, ',');
        if (parts.size() >= 1) TryParseI32(parts[0], spec.rip_offset);
        if (parts.size() >= 2) TryParseI32(parts[1], spec.rip_instr_len);
    }
}

std::string WideSliceToUtf8(const wchar_t* data, size_t len) {
    if (!data || len == 0) return {};
    std::string out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        const uint32_t cp = static_cast<uint32_t>(data[i]);
        if (cp == 0) break;
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

int HexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

} // namespace

// ============================================================================
// 1. Read-Only AOB Pattern Scanner + UeFString + Ue54OffsetsProfile
// ============================================================================

uintptr_t ScanReadOnlyAobPatternVerified(
    const uint8_t* image_base,
    size_t image_size,
    const AobPatternSpec& spec,
    const std::function<bool(uintptr_t resolved_addr)>& validator) {
    if (!image_base || image_size == 0 || spec.IsEmpty()) return 0;

    std::vector<int16_t> bytes;
    size_t pos = 0;
    const std::string& p = spec.pattern;
    while (pos < p.size()) {
        while (pos < p.size() && std::isspace(static_cast<unsigned char>(p[pos]))) ++pos;
        if (pos >= p.size()) break;
        if (p[pos] == '?') {
            bytes.push_back(-1);
            ++pos;
            if (pos < p.size() && p[pos] == '?') ++pos;
            continue;
        }
        if (pos + 1 >= p.size()) return 0;
        const int hi = HexNibble(p[pos]);
        const int lo = HexNibble(p[pos + 1]);
        if (hi < 0 || lo < 0) return 0;
        bytes.push_back(static_cast<int16_t>((hi << 4) | lo));
        pos += 2;
    }

    if (bytes.empty() || bytes.size() > image_size) return 0;

    // Pick first concrete anchor byte for fast scan
    size_t anchor_idx = 0;
    while (anchor_idx < bytes.size() && bytes[anchor_idx] < 0) ++anchor_idx;
    if (anchor_idx == bytes.size()) return 0;
    const uint8_t anchor_val = static_cast<uint8_t>(bytes[anchor_idx]);

    const size_t pat_len = bytes.size();
    const uintptr_t img_start = reinterpret_cast<uintptr_t>(image_base);
    const uintptr_t img_end = img_start + image_size;

    // Walk contiguous readable VirtualQuery regions (never touch PAGE_NOACCESS / PAGE_GUARD / unmapped PE gaps!)
    uintptr_t found_addr = 0;
    uintptr_t cur = img_start;
    while (cur < img_end && found_addr == 0) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0 || mbi.RegionSize == 0) {
            break;
        }
        const uintptr_t reg_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        const uintptr_t next = (reg_end > cur) ? std::min(reg_end, img_end) : img_end;
        const DWORD prot = mbi.Protect & 0xFFu;
        const bool readable = (mbi.State == MEM_COMMIT) &&
                              ((mbi.Protect & PAGE_GUARD) == 0u) &&
                              (prot == PAGE_READONLY || prot == PAGE_READWRITE || prot == PAGE_WRITECOPY ||
                               prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY);
        if (readable && next > cur && (next - cur) >= pat_len) {
            const uint8_t* span = reinterpret_cast<const uint8_t*>(cur);
            const size_t span_sz = static_cast<size_t>(next - cur);
            const size_t limit = span_sz - pat_len;
            InvokeWithSeh([&]() {
                for (size_t i = 0; i <= limit; ++i) {
                    if (span[i + anchor_idx] != anchor_val) continue;
                    bool matched = true;
                    for (size_t j = 0; j < pat_len; ++j) {
                        if (bytes[j] >= 0 && span[i + j] != static_cast<uint8_t>(bytes[j])) {
                            matched = false;
                            break;
                        }
                    }
                    if (!matched) continue;

                    uintptr_t resolved_addr = reinterpret_cast<uintptr_t>(span + i);
                    if (spec.rip_offset >= 0) {
                        const size_t disp_end = i + static_cast<size_t>(spec.rip_offset) + sizeof(int32_t);
                        if (disp_end > span_sz) continue;
                        int32_t disp = 0;
                        std::memcpy(&disp, span + i + spec.rip_offset, sizeof(int32_t));
                        const int64_t resolved = static_cast<int64_t>(resolved_addr) +
                                                 static_cast<int64_t>(spec.rip_instr_len) +
                                                 static_cast<int64_t>(disp);
                        if (resolved <= 0) continue;
                        resolved_addr = static_cast<uintptr_t>(resolved);
                    }
                    if (!validator || validator(resolved_addr)) {
                        found_addr = resolved_addr;
                        return;
                    }
                }
            });
        }
        cur = next;
    }
    return found_addr;
}

uintptr_t ScanReadOnlyAobPattern(const uint8_t* image_base, size_t image_size, const AobPatternSpec& spec) {
    return ScanReadOnlyAobPatternVerified(image_base, image_size, spec, nullptr);
}

std::string UeFString::ToUtf8() const {
    if (!data || num <= 0) return {};
    return WideSliceToUtf8(data, static_cast<size_t>(num));
}

OwnedUeFString::OwnedUeFString(std::string_view utf8) {
    if (utf8.empty()) {
        // UE FString invariant: empty FString has ArrayNum == 0 and Data == nullptr.
        view.data = nullptr;
        view.num = 0;
        view.max = 0;
        return;
    }
    storage = Utf8ToWideBasic(utf8);
    storage.push_back(L'\0');
    view.data = storage.data();
    view.num = static_cast<int32_t>(storage.size());
    view.max = static_cast<int32_t>(storage.size());
}

bool LoadUe54OffsetsProfile(
    const std::string& ini_path,
    Ue54OffsetsProfile& out_profile,
    std::string* out_error) {
    out_profile = Ue54OffsetsProfile::Defaults();
    IniDocument doc;
    if (!ParseIniFile(ini_path, doc)) {
        if (out_error && !doc.diagnostics.empty()) *out_error = doc.diagnostics.front().message;
        return false;
    }

    if (const auto* s = doc.FindSection("Meta")) {
        out_profile.engine_version = s->GetString("engine_version", out_profile.engine_version);
        out_profile.game_profile = s->GetString("game_profile", out_profile.game_profile);
    }
    if (const auto* s = doc.FindSection("Globals")) {
        out_profile.rva_gobjects = ReadOffsetU64(s, "rva_gobjects", out_profile.rva_gobjects);
        out_profile.rva_gnames = ReadOffsetU64(s, "rva_gnames", out_profile.rva_gnames);
        out_profile.rva_gworld = ReadOffsetU64(s, "rva_gworld", out_profile.rva_gworld);
        out_profile.rva_gengine = ReadOffsetU64(s, "rva_gengine", out_profile.rva_gengine);
        out_profile.rva_process_event = ReadOffsetU64(s, "rva_process_event", out_profile.rva_process_event);
        out_profile.rva_static_find_object = ReadOffsetU64(s, "rva_static_find_object", out_profile.rva_static_find_object);
        out_profile.rva_static_load_object = ReadOffsetU64(s, "rva_static_load_object", out_profile.rva_static_load_object);
        out_profile.rva_create_package = ReadOffsetU64(s, "rva_create_package", out_profile.rva_create_package);
        out_profile.rva_load_package = ReadOffsetU64(s, "rva_load_package", out_profile.rva_load_package);
        out_profile.rva_fmemory_realloc = ReadOffsetU64(s, "rva_fmemory_realloc", out_profile.rva_fmemory_realloc);
    }
    if (const auto* s = doc.FindSection("Patterns")) {
        ReadPatternSpec(s, "pattern_gobjects", out_profile.pat_gobjects);
        ReadPatternSpec(s, "pattern_gnames", out_profile.pat_gnames);
        ReadPatternSpec(s, "pattern_gworld", out_profile.pat_gworld);
        ReadPatternSpec(s, "pattern_gengine", out_profile.pat_gengine);
        ReadPatternSpec(s, "pattern_process_event", out_profile.pat_process_event);
        ReadPatternSpec(s, "pattern_static_find_object", out_profile.pat_static_find_object);
        ReadPatternSpec(s, "pattern_static_load_object", out_profile.pat_static_load_object);
        ReadPatternSpec(s, "pattern_create_package", out_profile.pat_create_package);
        ReadPatternSpec(s, "pattern_load_package", out_profile.pat_load_package);
        ReadPatternSpec(s, "pattern_fmemory_realloc", out_profile.pat_fmemory_realloc);
    }
    if (const auto* s = doc.FindSection("GUObjectArray")) {
        out_profile.gobjects_objects_ptr = ReadOffsetU32(s, "objects_ptr", out_profile.gobjects_objects_ptr);
        out_profile.gobjects_num_elements = ReadOffsetU32(s, "num_elements", out_profile.gobjects_num_elements);
        out_profile.gobjects_num_chunks = ReadOffsetU32(s, "num_chunks", out_profile.gobjects_num_chunks);
        out_profile.gobjects_chunk_size = ReadOffsetU32(s, "chunk_size", out_profile.gobjects_chunk_size);
        out_profile.fuobject_item_size = ReadOffsetU32(s, "item_size", out_profile.fuobject_item_size);
        out_profile.fuobject_item_object = ReadOffsetU32(s, "item_object", out_profile.fuobject_item_object);
        out_profile.fuobject_item_flags = ReadOffsetU32(s, "item_flags", out_profile.fuobject_item_flags);
        out_profile.fuobject_item_serial = ReadOffsetU32(s, "item_serial", out_profile.fuobject_item_serial);
        out_profile.garbage_flags_mask = ReadOffsetU32(s, "garbage_flags_mask", out_profile.garbage_flags_mask);
        // Upgrade legacy UE 5.3-only 0x20000000 mask in user INI files so UE 5.4 Garbage/Unreachable/PendingConstruction are always caught.
        if (out_profile.garbage_flags_mask == 0x20000000u) {
            out_profile.garbage_flags_mask |= 0xB0200000u;
        }
    }
    if (const auto* s = doc.FindSection("VTableIndices")) {
        out_profile.vtable_process_event = ReadOffsetU32(s, "uobject_process_event", out_profile.vtable_process_event);
        out_profile.vtable_post_load = ReadOffsetU32(s, "uobject_post_load", out_profile.vtable_post_load);
    }
    if (const auto* s = doc.FindSection("UObject")) {
        out_profile.uobj_vtable = ReadOffsetU32(s, "vtable", out_profile.uobj_vtable);
        out_profile.uobj_flags = ReadOffsetU32(s, "flags", out_profile.uobj_flags);
        out_profile.uobj_internal_index = ReadOffsetU32(s, "internal_index", out_profile.uobj_internal_index);
        out_profile.uobj_class = ReadOffsetU32(s, "class_private", out_profile.uobj_class);
        out_profile.uobj_name = ReadOffsetU32(s, "name_private", out_profile.uobj_name);
        out_profile.uobj_outer = ReadOffsetU32(s, "outer_private", out_profile.uobj_outer);
    }
    if (const auto* s = doc.FindSection("UStruct")) {
        out_profile.ustruct_super = ReadOffsetU32(s, "super_struct", out_profile.ustruct_super);
        out_profile.ustruct_children = ReadOffsetU32(s, "children", out_profile.ustruct_children);
        out_profile.ustruct_child_properties = ReadOffsetU32(s, "child_properties", out_profile.ustruct_child_properties);
        out_profile.ustruct_properties_size = ReadOffsetU32(s, "properties_size", out_profile.ustruct_properties_size);
        out_profile.ufunc_flags = ReadOffsetU32(s, "func_flags", out_profile.ufunc_flags);
        out_profile.ufunc_num_parms = ReadOffsetU32(s, "num_parms", out_profile.ufunc_num_parms);
        out_profile.ufunc_parms_size = ReadOffsetU32(s, "parms_size", out_profile.ufunc_parms_size);
        out_profile.ufunc_native_ptr = ReadOffsetU32(s, "func_native_ptr", out_profile.ufunc_native_ptr);
    }
    if (const auto* s = doc.FindSection("FField")) {
        out_profile.ffield_class = ReadOffsetU32(s, "class_private", out_profile.ffield_class);
        out_profile.ffield_next = ReadOffsetU32(s, "next", out_profile.ffield_next);
        out_profile.ffield_name = ReadOffsetU32(s, "name_private", out_profile.ffield_name);
        out_profile.fprop_element_size = ReadOffsetU32(s, "element_size", out_profile.fprop_element_size);
        out_profile.fprop_flags = ReadOffsetU32(s, "property_flags", out_profile.fprop_flags);
        out_profile.fprop_offset_internal = ReadOffsetU32(s, "offset_internal", out_profile.fprop_offset_internal);
    }
    if (const auto* s = doc.FindSection("UMG")) {
        out_profile.user_widget_tree = ReadOffsetU32(s, "user_widget_tree", out_profile.user_widget_tree);
        out_profile.widget_tree_all_widgets = ReadOffsetU32(s, "widget_tree_all_widgets", out_profile.widget_tree_all_widgets);
        out_profile.engine_game_viewport = ReadOffsetU32(s, "game_engine_game_viewport", out_profile.engine_game_viewport);
    }
    return true;
}

// ============================================================================
// 2. Ue54ReflectionReader (4-Tier Symbol Cascade + FUObjectArray Weak Handles)
// ============================================================================

void Ue54ReflectionReader::ResolveSymbolsFromModuleImage(uintptr_t module_base, size_t image_size) {
    symbols_.module_base = module_base;
    if (module_base == 0) return;

    const auto* img_bytes = reinterpret_cast<const uint8_t*>(module_base);
    auto resolve_one = [&](uintptr_t existing, uint64_t rva, const AobPatternSpec& pat) -> uintptr_t {
        if (existing != 0) return existing;              // Tier 1: External Loader injection wins!
        if (rva != 0) return module_base + rva;          // Tier 2: Explicit RVA override
        if (image_size > 0 && !pat.IsEmpty()) {          // Tier 3: Read-only AOB pattern scan
            return ScanReadOnlyAobPattern(img_bytes, image_size, pat);
        }
        return 0;                                        // Tier 4: Safe fallback (unresolved)
    };

    symbols_.gobjects = reinterpret_cast<void*>(
        resolve_one(reinterpret_cast<uintptr_t>(symbols_.gobjects), profile_.rva_gobjects, profile_.pat_gobjects));
    symbols_.gnames = reinterpret_cast<void*>(
        resolve_one(reinterpret_cast<uintptr_t>(symbols_.gnames), profile_.rva_gnames, profile_.pat_gnames));
    symbols_.gworld_ptr = reinterpret_cast<void**>(
        resolve_one(reinterpret_cast<uintptr_t>(symbols_.gworld_ptr), profile_.rva_gworld, profile_.pat_gworld));
    symbols_.gengine_ptr = reinterpret_cast<void**>(
        resolve_one(reinterpret_cast<uintptr_t>(symbols_.gengine_ptr), profile_.rva_gengine, profile_.pat_gengine));
    symbols_.process_event = reinterpret_cast<UeProcessEventFn>(
        resolve_one(reinterpret_cast<uintptr_t>(symbols_.process_event), profile_.rva_process_event, profile_.pat_process_event));
    symbols_.static_find_object = reinterpret_cast<UeStaticFindObjectFn>(resolve_one(
        reinterpret_cast<uintptr_t>(symbols_.static_find_object), profile_.rva_static_find_object, profile_.pat_static_find_object));
    symbols_.static_load_object = reinterpret_cast<UeStaticLoadObjectFn>(resolve_one(
        reinterpret_cast<uintptr_t>(symbols_.static_load_object), profile_.rva_static_load_object, profile_.pat_static_load_object));
    symbols_.create_package = reinterpret_cast<UeCreatePackageFn>(resolve_one(
        reinterpret_cast<uintptr_t>(symbols_.create_package), profile_.rva_create_package, profile_.pat_create_package));
    symbols_.load_package = reinterpret_cast<UeLoadPackageFn>(resolve_one(
        reinterpret_cast<uintptr_t>(symbols_.load_package), profile_.rva_load_package, profile_.pat_load_package));
    symbols_.fmemory_realloc = reinterpret_cast<UeMemoryReallocFn>(resolve_one(
        reinterpret_cast<uintptr_t>(symbols_.fmemory_realloc), profile_.rva_fmemory_realloc, profile_.pat_fmemory_realloc));
}

const void* Ue54ReflectionReader::GetObjectItemPtr(int32_t object_index) const {
    if (!symbols_.gobjects || object_index < 0 || profile_.gobjects_chunk_size == 0 || profile_.fuobject_item_size == 0) {
        return nullptr;
    }
    int32_t num_elems = 0;
    if (!SafeReadInt32Raw(static_cast<const uint8_t*>(symbols_.gobjects) + profile_.gobjects_num_elements, num_elems) ||
        num_elems <= 0 || object_index >= num_elems) {
        return nullptr;
    }

    void* chunks_raw = nullptr;
    if (!SafeReadPtrRaw(static_cast<const uint8_t*>(symbols_.gobjects) + profile_.gobjects_objects_ptr, chunks_raw) ||
        !IsFastUserPtr(chunks_raw)) {
        return nullptr;
    }
    const auto* chunks = static_cast<uint8_t* const*>(chunks_raw);

    const uint32_t u_idx = static_cast<uint32_t>(object_index);
    const uint32_t chunk_idx = u_idx / profile_.gobjects_chunk_size;
    const uint32_t within_chunk = u_idx % profile_.gobjects_chunk_size;
    int32_t num_chunks = 0;
    if (!SafeReadInt32Raw(static_cast<const uint8_t*>(symbols_.gobjects) + profile_.gobjects_num_chunks, num_chunks)) {
        return nullptr;
    }
    if (num_chunks > 0 && chunk_idx >= static_cast<uint32_t>(num_chunks)) return nullptr;

    void* chunk_raw = nullptr;
    if (!SafeReadPtrRaw(&chunks[chunk_idx], chunk_raw) || !IsFastUserPtr(chunk_raw)) return nullptr;
    return static_cast<const uint8_t*>(chunk_raw) + static_cast<size_t>(within_chunk) * profile_.fuobject_item_size;
}

UeWeakObjectHandle Ue54ReflectionReader::MakeWeak(const void* uobj) const {
    UeWeakObjectHandle h;
    if (!IsFastUserPtr(uobj)) return h;
    int32_t idx = -1;
    void* cls = nullptr;
    void* outer = nullptr;
    void* vtbl = nullptr;
    UeFName fname{};
    if (!SafeReadInt32Raw(static_cast<const uint8_t*>(uobj) + profile_.uobj_internal_index, idx)) return h;
    if (!SafeReadPtrRaw(static_cast<const uint8_t*>(uobj) + profile_.uobj_class, cls)) return h;
    SafeReadPtrRaw(static_cast<const uint8_t*>(uobj) + profile_.uobj_outer, outer);
    SafeReadPtrRaw(static_cast<const uint8_t*>(uobj) + profile_.uobj_vtable, vtbl);
    SafeReadMemRaw(static_cast<const uint8_t*>(uobj) + profile_.uobj_name, &fname, sizeof(fname));
    if (symbols_.gobjects) {
        const void* item = GetObjectItemPtr(idx);
        void* item_obj = nullptr;
        if (!item || !SafeReadPtrRaw(static_cast<const uint8_t*>(item) + profile_.fuobject_item_object, item_obj) ||
            item_obj != uobj) {
            return h; // Not registered at idx in GUObjectArray (avoid bogus index-0 weak handles!)
        }
        int32_t ser = 0;
        if (SafeReadInt32Raw(static_cast<const uint8_t*>(item) + profile_.fuobject_item_serial, ser)) {
            h.serial_number = ser;
        }
        h.object_index = idx;
    }
    h.expected_ptr = const_cast<void*>(uobj);
    h.expected_class = cls;
    h.expected_outer = outer;
    h.expected_vtable = vtbl;
    h.expected_name = fname;
    return h;
}

void* Ue54ReflectionReader::ResolveWeak(const UeWeakObjectHandle& handle) const {
    if (!IsFastUserPtr(handle.expected_ptr)) return nullptr;
    if (!symbols_.gobjects) return handle.expected_ptr; // Minimal test mode without GUObjectArray

    const void* item = GetObjectItemPtr(handle.object_index);
    if (!item) return nullptr;
    void* cur_obj = nullptr;
    int32_t flags_i = 0;
    int32_t cur_serial = 0;
    if (!SafeReadPtrRaw(static_cast<const uint8_t*>(item) + profile_.fuobject_item_object, cur_obj) ||
        !SafeReadInt32Raw(static_cast<const uint8_t*>(item) + profile_.fuobject_item_flags, flags_i) ||
        !SafeReadInt32Raw(static_cast<const uint8_t*>(item) + profile_.fuobject_item_serial, cur_serial)) {
        return nullptr;
    }
    const uint32_t flags = static_cast<uint32_t>(flags_i);
    if (!cur_obj || cur_obj != handle.expected_ptr) return nullptr;
    if ((flags & profile_.garbage_flags_mask) != 0) return nullptr;
    if (handle.serial_number != 0 && cur_serial != handle.serial_number) return nullptr;

    int32_t obj_flags = 0;
    if (!SafeReadInt32Raw(static_cast<const uint8_t*>(cur_obj) + profile_.uobj_flags, obj_flags)) return nullptr;
    if ((static_cast<uint32_t>(obj_flags) & kUObjDeadFlagsMask) != 0) return nullptr;

    // 6-field SEH-protected zero-serial ABA defense: UE allocates SerialNumber lazily on FWeakObjectPtr,
    // so recycled LIFO slots with serial_number==0 are disambiguated by VTable, UClass*, OuterPrivate, and FName.
    if (handle.expected_vtable != nullptr) {
        void* cur_vt = nullptr;
        if (!SafeReadPtrRaw(static_cast<const uint8_t*>(cur_obj) + profile_.uobj_vtable, cur_vt) ||
            cur_vt != handle.expected_vtable) {
            return nullptr;
        }
    }
    if (handle.expected_class != nullptr) {
        void* cur_cls = nullptr;
        if (!SafeReadPtrRaw(static_cast<const uint8_t*>(cur_obj) + profile_.uobj_class, cur_cls) ||
            cur_cls != handle.expected_class) {
            return nullptr;
        }
    }
    if (handle.serial_number == 0 && handle.expected_outer != nullptr) {
        void* cur_outer = nullptr;
        if (!SafeReadPtrRaw(static_cast<const uint8_t*>(cur_obj) + profile_.uobj_outer, cur_outer) ||
            cur_outer != handle.expected_outer) {
            return nullptr;
        }
    }
    if (!handle.expected_name.IsNone()) {
        UeFName cur_fn{};
        if (!SafeReadMemRaw(static_cast<const uint8_t*>(cur_obj) + profile_.uobj_name, &cur_fn, sizeof(cur_fn)) ||
            !(cur_fn == handle.expected_name)) {
            return nullptr;
        }
    }
    return cur_obj;
}

bool Ue54ReflectionReader::IsObjectAlive(const void* uobj) const {
    if (!IsFastUserPtr(uobj)) return false;
    if (!symbols_.gobjects) return true;
    int32_t idx = -1;
    if (!SafeReadInt32Raw(static_cast<const uint8_t*>(uobj) + profile_.uobj_internal_index, idx)) {
        return false;
    }
    const void* item = GetObjectItemPtr(idx);
    if (!item) return false;
    void* cur_obj = nullptr;
    int32_t flags_i = 0;
    if (!SafeReadPtrRaw(static_cast<const uint8_t*>(item) + profile_.fuobject_item_object, cur_obj) ||
        !SafeReadInt32Raw(static_cast<const uint8_t*>(item) + profile_.fuobject_item_flags, flags_i)) {
        return false;
    }
    if (cur_obj != uobj || (static_cast<uint32_t>(flags_i) & profile_.garbage_flags_mask) != 0) return false;
    int32_t obj_flags = 0;
    if (!SafeReadInt32Raw(static_cast<const uint8_t*>(uobj) + profile_.uobj_flags, obj_flags)) {
        return false;
    }
    return (static_cast<uint32_t>(obj_flags) & kUObjDeadFlagsMask) == 0;
}

bool Ue54ReflectionReader::TryPinObjectRootSet(const void* uobj, bool& out_was_already_root) const {
    out_was_already_root = false;
    if (!symbols_.gobjects || !IsObjectAlive(uobj)) return false;
    int32_t idx = -1;
    if (!SafeReadInt32Raw(static_cast<const uint8_t*>(uobj) + profile_.uobj_internal_index, idx)) return false;
    const void* item = GetObjectItemPtr(idx);
    if (!item) return false;
    auto* flags_ptr = reinterpret_cast<volatile LONG*>(
        const_cast<uint8_t*>(static_cast<const uint8_t*>(item) + profile_.fuobject_item_flags));
    bool ok = false;
    InvokeWithSeh([&]() {
        const LONG prev = InterlockedOr(flags_ptr, static_cast<LONG>(Ue54OffsetsProfile::kInternalRootSetFlag));
        out_was_already_root = (static_cast<uint32_t>(prev) & Ue54OffsetsProfile::kInternalRootSetFlag) != 0u;
        ok = true;
    });
    return ok;
}

bool Ue54ReflectionReader::TryUnpinObjectRootSet(const UeWeakObjectHandle& handle) const {
    if (!symbols_.gobjects || !handle.IsSet()) return false;
    if (!ResolveWeak(handle)) return false;
    const void* item = GetObjectItemPtr(handle.object_index);
    if (!item) return false;
    auto* flags_ptr = reinterpret_cast<volatile LONG*>(
        const_cast<uint8_t*>(static_cast<const uint8_t*>(item) + profile_.fuobject_item_flags));
    bool ok = false;
    InvokeWithSeh([&]() {
        InterlockedAnd(flags_ptr, static_cast<LONG>(~Ue54OffsetsProfile::kInternalRootSetFlag));
        ok = true;
    });
    return ok;
}

void* Ue54ReflectionReader::GetObjectClass(const void* uobj) const {
    return ReadAt<void*>(uobj, profile_.uobj_class);
}

void* Ue54ReflectionReader::GetObjectOuter(const void* uobj) const {
    return ReadAt<void*>(uobj, profile_.uobj_outer);
}

int32_t Ue54ReflectionReader::GetObjectInternalIndex(const void* uobj) const {
    return ReadAt<int32_t>(uobj, profile_.uobj_internal_index);
}

UeFName Ue54ReflectionReader::GetObjectFName(const void* uobj) const {
    return ReadAt<UeFName>(uobj, profile_.uobj_name);
}

std::string Ue54ReflectionReader::ResolveFName(UeFName name) const {
    if (symbols_.custom_name_to_string) {
        return symbols_.custom_name_to_string(name, symbols_.custom_name_ctx);
    }
    if (!symbols_.gnames || name.comparison_index < 0) return {};

    // Standard UE 5.4 FNamePool layout: Lock(8) + CurrentBlock(4) + CurrentByteCursor(4) + Blocks[8192] at +0x10
    const uint32_t idx = static_cast<uint32_t>(name.comparison_index);
    const uint32_t block_idx = idx >> 16;
    const uint32_t stride_off = (idx & 0xFFFFu) * 2u;
    if (block_idx >= 8192u) return {};

    const auto* blocks = reinterpret_cast<uint8_t* const*>(static_cast<const uint8_t*>(symbols_.gnames) + 0x10);
    const uint8_t* block = blocks[block_idx];
    if (!IsFastUserPtr(block) || stride_off + 2u > 0x20000u) return {};

    const uint8_t* entry = block + stride_off;
    const uint16_t header = ReadAt<uint16_t>(entry, 0);
    const bool is_wide = (header & 1u) != 0;
    const uint16_t len = static_cast<uint16_t>(header >> 6);
    if (len == 0 || len > 1024) return {};
    const uint32_t payload = static_cast<uint32_t>(len) * (is_wide ? 2u : 1u);
    if (stride_off + 2u + payload > 0x20000u) return {};

    std::string out;
    if (is_wide) {
        out = WideSliceToUtf8(reinterpret_cast<const wchar_t*>(entry + 2), len);
    } else {
        out.assign(reinterpret_cast<const char*>(entry + 2), len);
    }
    if (name.number > 0) {
        out.push_back('_');
        out += std::to_string(name.number - 1);
    }
    return out;
}

bool Ue54ReflectionReader::ReadFNameAsciiLowerZeroAlloc(
    UeFName name,
    char* out_buf,
    size_t buf_cap,
    size_t& out_len,
    uint64_t& out_hash) const {
    out_len = 0;
    if (symbols_.custom_name_to_string || !symbols_.gnames || name.comparison_index < 0) return false;
    const uint32_t idx = static_cast<uint32_t>(name.comparison_index);
    const uint32_t block_idx = idx >> 16;
    const uint32_t stride_off = (idx & 0xFFFFu) * 2u;
    if (block_idx >= 8192u) return false;

    const auto* blocks = reinterpret_cast<uint8_t* const*>(static_cast<const uint8_t*>(symbols_.gnames) + 0x10);
    const uint8_t* block = blocks[block_idx];
    if (!IsFastUserPtr(block) || stride_off + 2u > 0x20000u) {
        return false;
    }
    const uint8_t* entry = block + stride_off;
    const uint16_t header = ReadAt<uint16_t>(entry, 0);
    const bool is_wide = (header & 1u) != 0;
    const uint16_t len = static_cast<uint16_t>(header >> 6);
    if (len == 0 || len > 1024u) return false;
    const uint32_t payload = static_cast<uint32_t>(len) * (is_wide ? 2u : 1u);
    if (stride_off + 2u + payload > 0x20000u) return false;

    uint64_t h = 14695981039346656037ULL;
    auto push_byte = [&](uint8_t c) {
        if (c >= 'A' && c <= 'Z') c = static_cast<uint8_t>(c + ('a' - 'A'));
        if (out_buf && out_len < buf_cap) out_buf[out_len++] = static_cast<char>(c);
        h ^= c;
        h *= 1099511628211ULL;
    };
    if (!is_wide) {
        const uint8_t* chars = entry + 2u;
        for (uint16_t i = 0; i < len; ++i) push_byte(chars[i]);
    } else {
        const auto* wchars = reinterpret_cast<const uint16_t*>(entry + 2u);
        for (uint16_t i = 0; i < len; ++i) {
            const uint16_t wc = wchars[i];
            if (wc < 0x80u) {
                push_byte(static_cast<uint8_t>(wc));
            } else {
                return false;
            }
        }
    }
    if (name.number > 0) {
        push_byte('_');
        char nbuf[16];
        const int nlen = std::snprintf(nbuf, sizeof(nbuf), "%d", name.number - 1);
        for (int i = 0; i < nlen; ++i) push_byte(static_cast<uint8_t>(nbuf[i]));
    }
    out_hash = (h == 0ULL) ? 1ULL : h;
    return true;
}

bool Ue54ReflectionReader::HashFNameLowerZeroAlloc(UeFName name, uint64_t& out_hash) const {
    size_t dummy_len = 0;
    return ReadFNameAsciiLowerZeroAlloc(name, nullptr, 0, dummy_len, out_hash);
}

bool Ue54ReflectionReader::FindFNameInPoolZeroAlloc(
    std::string_view low_name,
    uint32_t start_block,
    uint32_t start_cursor,
    uint32_t end_block,
    uint32_t end_cursor,
    int32_t& out_comp_idx) const {
    if (!symbols_.gnames || low_name.empty()) return false;
    if (end_block >= 8192u || end_cursor > 0x20000u) return false;
    if (start_block > end_block || (start_block == end_block && start_cursor >= end_cursor)) return false;

    const auto* blocks = reinterpret_cast<uint8_t* const*>(static_cast<const uint8_t*>(symbols_.gnames) + 0x10);
    const size_t target_len = low_name.size();
    bool target_is_ascii = true;
    for (unsigned char c : low_name) {
        if (c >= 0x80u) { target_is_ascii = false; break; }
    }

    for (uint32_t b = start_block; b <= end_block; ++b) {
        const uint8_t* block = blocks[b];
        if (!block || reinterpret_cast<uintptr_t>(block) < 0x10000ULL ||
            reinterpret_cast<uintptr_t>(block) > 0x00007FFFFFFEFFFFULL) {
            break;
        }
        const uint32_t begin_off = (b == start_block) ? start_cursor : 0u;
        const uint32_t lim_off = (b == end_block) ? end_cursor : 0x20000u;
        uint32_t off = begin_off;
        while (off + 2u <= lim_off) {
            const uint16_t header = ReadAt<uint16_t>(block, off);
            const bool is_wide = (header & 1u) != 0;
            const uint16_t len = static_cast<uint16_t>(header >> 6);
            if (len == 0 || len > 1024u) break;
            const uint32_t payload = static_cast<uint32_t>(len) * (is_wide ? 2u : 1u);
            if (off + 2u + payload > lim_off) break;

            bool matched = false;
            if (!is_wide) {
                if (len == target_len) {
                    const uint8_t* chars = block + off + 2u;
                    matched = true;
                    for (size_t i = 0; i < target_len; ++i) {
                        if (AsciiLowerByte(chars[i]) != low_name[i]) {
                            matched = false;
                            break;
                        }
                    }
                }
            } else if (target_is_ascii) {
                if (len == target_len) {
                    const auto* wchars = reinterpret_cast<const wchar_t*>(block + off + 2u);
                    matched = true;
                    for (size_t i = 0; i < target_len; ++i) {
                        const uint32_t cp = static_cast<uint32_t>(wchars[i]);
                        if (cp >= 0x80u || AsciiLowerByte(static_cast<uint8_t>(cp)) != low_name[i]) {
                            matched = false;
                            break;
                        }
                    }
                }
            } else {
                // Non-ASCII UTF-8 lookup (rare): quick UTF-8 length bound check before converting this single entry.
                if (target_len >= len && target_len <= static_cast<size_t>(len) * 3u) {
                    const std::string entry_utf8 =
                        ToLowerAscii(WideSliceToUtf8(reinterpret_cast<const wchar_t*>(block + off + 2u), len));
                    matched = (entry_utf8 == low_name);
                }
            }

            if (matched) {
                out_comp_idx = static_cast<int32_t>((b << 16) | (off >> 1));
                return true;
            }

            const uint32_t step = (2u + payload + 1u) & ~1u;
            if (step == 0) break;
            off += step;
        }
    }
    return false;
}

bool Ue54ReflectionReader::ResolveOrScanFNameBase(std::string_view low_name, int32_t& out_comp_idx) const {
    if (!symbols_.gnames || low_name.empty()) return false;
    const std::string key(low_name);

    uint32_t start_block = 0;
    uint32_t start_cursor = 0;
    uint32_t cur_block = 0;
    uint32_t cur_cursor = 0;
    uint64_t cur_pos = 0;

    // Consistent snapshot of (CurrentBlock, CurrentByteCursor) preventing torn reads on block rollover
    bool snapshot_ok = false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint32_t b1 = ReadAt<uint32_t>(symbols_.gnames, 0x08);
        const uint32_t c1 = ReadAt<uint32_t>(symbols_.gnames, 0x0C);
        const uint32_t b2 = ReadAt<uint32_t>(symbols_.gnames, 0x08);
        if (b1 == b2 && b1 < 8192u && c1 <= 0x20000u) {
            cur_block = b1;
            cur_cursor = c1;
            cur_pos = (static_cast<uint64_t>(cur_block) << 32) | cur_cursor;
            snapshot_ok = true;
            break;
        }
    }
    if (!snapshot_ok) return false;

    {
        std::lock_guard<std::mutex> lk(fname_cache_mu_);
        if (auto it = reverse_fname_cache_.find(key); it != reverse_fname_cache_.end()) {
            it->second.last_use = ++fname_lru_seq_;
            out_comp_idx = it->second.idx;
            return true;
        }
        if (auto nit = reverse_fname_neg_cache_.find(key); nit != reverse_fname_neg_cache_.end()) {
            nit->second.last_use = ++fname_lru_seq_;
            if (nit->second.pool_pos >= cur_pos) {
                return false; // FNamePool hasn't grown since we confirmed this name wasn't present!
            }
            start_block = static_cast<uint32_t>(nit->second.pool_pos >> 32);
            start_cursor = static_cast<uint32_t>(nit->second.pool_pos & 0xFFFFFFFFu);
        }
    }

    auto evict_oldest_half_lru = [](auto& m) {
        if (m.size() < 2u) {
            m.clear();
            return;
        }
        std::vector<uint64_t> stamps;
        stamps.reserve(m.size());
        for (const auto& kv : m) stamps.push_back(kv.second.last_use);
        const size_t mid = stamps.size() / 2u;
        std::nth_element(stamps.begin(), stamps.begin() + mid, stamps.end());
        const uint64_t cutoff = stamps[mid];
        size_t removed = 0;
        for (auto it = m.begin(); it != m.end() && removed < mid; ) {
            if (it->second.last_use <= cutoff) {
                it = m.erase(it);
                ++removed;
            } else {
                ++it;
            }
        }
    };

    int32_t found_idx = 0;
    if (FindFNameInPoolZeroAlloc(low_name, start_block, start_cursor, cur_block, cur_cursor, found_idx)) {
        std::lock_guard<std::mutex> lk(fname_cache_mu_);
        if (reverse_fname_cache_.size() >= 8192u) evict_oldest_half_lru(reverse_fname_cache_);
        reverse_fname_cache_[key] = {found_idx, ++fname_lru_seq_};
        reverse_fname_neg_cache_.erase(key);
        out_comp_idx = found_idx;
        return true;
    }

    std::lock_guard<std::mutex> lk(fname_cache_mu_);
    if (reverse_fname_neg_cache_.size() >= 4096u) evict_oldest_half_lru(reverse_fname_neg_cache_);
    reverse_fname_neg_cache_[key] = {cur_pos, ++fname_lru_seq_};
    return false;
}

void Ue54ReflectionReader::RememberFName(std::string_view resolved_name, UeFName name) const {
    if (symbols_.custom_find_name || !symbols_.gnames || resolved_name.empty() || name.comparison_index <= 0) {
        return;
    }
    const std::string low_full = ToLowerAscii(TrimCopy(resolved_name));
    if (low_full.empty()) return;

    auto evict_oldest_half_lru = [](auto& m) {
        if (m.size() < 2u) {
            m.clear();
            return;
        }
        std::vector<uint64_t> stamps;
        stamps.reserve(m.size());
        for (const auto& kv : m) stamps.push_back(kv.second.last_use);
        const size_t mid = stamps.size() / 2u;
        std::nth_element(stamps.begin(), stamps.begin() + mid, stamps.end());
        const uint64_t cutoff = stamps[mid];
        size_t removed = 0;
        for (auto it = m.begin(); it != m.end() && removed < mid; ) {
            if (it->second.last_use <= cutoff) {
                it = m.erase(it);
                ++removed;
            } else {
                ++it;
            }
        }
    };

    std::lock_guard<std::mutex> lk(fname_cache_mu_);
    if (name.number == 0) {
        if (reverse_fname_cache_.size() >= 8192u) evict_oldest_half_lru(reverse_fname_cache_);
        reverse_fname_cache_[low_full] = {name.comparison_index, ++fname_lru_seq_};
        reverse_fname_neg_cache_.erase(low_full);
        return;
    }

    if (reverse_numbered_fname_cache_.size() >= 4096u) evict_oldest_half_lru(reverse_numbered_fname_cache_);
    reverse_numbered_fname_cache_[low_full] = {name, ++fname_lru_seq_};
    reverse_fname_neg_cache_.erase(low_full);

    const size_t us = low_full.rfind('_');
    if (us != std::string::npos && us > 0 && us + 1 < low_full.size()) {
        int32_t suffix_num = -1;
        if (TryParseI32Dec(std::string_view(low_full).substr(us + 1), suffix_num) &&
            suffix_num == (name.number - 1)) {
            const std::string low_base = low_full.substr(0, us);
            if (reverse_fname_cache_.size() >= 8192u) evict_oldest_half_lru(reverse_fname_cache_);
            reverse_fname_cache_[low_base] = {name.comparison_index, ++fname_lru_seq_};
            reverse_fname_neg_cache_.erase(low_base);
        }
    }
}

UeFName Ue54ReflectionReader::MakeFName(std::string_view name) const {
    if (symbols_.custom_find_name) {
        return symbols_.custom_find_name(name, symbols_.custom_name_ctx);
    }
    if (!symbols_.gnames || name.empty()) return UeFName{};

    const std::string low = ToLowerAscii(TrimCopy(name));
    if (low.empty()) return UeFName{};

    // O(1) fast path: hit exact or numbered FName already remembered from live UE memory without scanning FNamePool!
    {
        std::lock_guard<std::mutex> lk(fname_cache_mu_);
        if (auto it = reverse_fname_cache_.find(low); it != reverse_fname_cache_.end()) {
            it->second.last_use = ++fname_lru_seq_;
            return UeFName{it->second.idx, 0};
        }
        if (auto nit = reverse_numbered_fname_cache_.find(low); nit != reverse_numbered_fname_cache_.end()) {
            nit->second.last_use = ++fname_lru_seq_;
            return nit->second.name;
        }
    }

    int32_t comp_idx = 0;
    if (ResolveOrScanFNameBase(low, comp_idx)) {
        return UeFName{comp_idx, 0};
    }

    // Support UE numbered FName syntax e.g. "Param_0" -> base="Param", number=1 (strictly base-10, no leading zeros, no int32 overflow!)
    const size_t us = low.rfind('_');
    if (us != std::string::npos && us > 0 && us + 1 < low.size()) {
        int32_t suffix_num = -1;
        if (TryParseI32Dec(std::string_view(low).substr(us + 1), suffix_num) &&
            suffix_num >= 0 && suffix_num < INT32_MAX) {
            int32_t base_idx = 0;
            if (ResolveOrScanFNameBase(std::string_view(low).substr(0, us), base_idx)) {
                const UeFName res{base_idx, suffix_num + 1};
                std::lock_guard<std::mutex> lk(fname_cache_mu_);
                if (reverse_numbered_fname_cache_.size() >= 4096u) {
                    std::vector<uint64_t> stamps;
                    stamps.reserve(reverse_numbered_fname_cache_.size());
                    for (const auto& kv : reverse_numbered_fname_cache_) stamps.push_back(kv.second.last_use);
                    const size_t mid = stamps.size() / 2u;
                    std::nth_element(stamps.begin(), stamps.begin() + mid, stamps.end());
                    const uint64_t cutoff = stamps[mid];
                    size_t removed = 0;
                    for (auto it = reverse_numbered_fname_cache_.begin();
                         it != reverse_numbered_fname_cache_.end() && removed < mid; ) {
                        if (it->second.last_use <= cutoff) { it = reverse_numbered_fname_cache_.erase(it); ++removed; }
                        else ++it;
                    }
                }
                reverse_numbered_fname_cache_[low] = {res, ++fname_lru_seq_};
                return res;
            }
        }
    }
    return UeFName{};
}

std::string Ue54ReflectionReader::GetObjectName(const void* uobj) const {
    if (!uobj) return {};
    return ResolveFName(GetObjectFName(uobj));
}

std::string Ue54ReflectionReader::GetClassName(const void* uobj) const {
    if (!uobj) return {};
    const void* cls = GetObjectClass(uobj);
    return cls ? GetObjectName(cls) : std::string{};
}

std::string Ue54ReflectionReader::GetFullObjectPath(const void* uobj) const {
    if (!uobj) return {};
    std::vector<std::string> parts;
    const void* cur = uobj;
    for (int depth = 0; cur && depth < 16; ++depth) {
        const std::string n = GetObjectName(cur);
        if (!n.empty()) parts.push_back(n);
        cur = GetObjectOuter(cur);
    }
    if (parts.empty()) return {};
    std::reverse(parts.begin(), parts.end());
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out.push_back(i + 1 == parts.size() ? '.' : '/');
        out += parts[i];
    }
    return out;
}

void* Ue54ReflectionReader::FindFunction(
    const void* uobj_or_class,
    std::string_view func_name,
    bool input_is_class) const {
    if (!uobj_or_class || func_name.empty()) return nullptr;
    const void* cur_struct = input_is_class ? uobj_or_class : GetObjectClass(uobj_or_class);

    // Precompute lowercase FNV-1a hash + lowercase copy of func_name on stack (0 heap allocations!)
    char target_low[192]{};
    const size_t tlen = func_name.size();
    const bool use_fast = (tlen < sizeof(target_low));
    uint64_t target_hash = 14695981039346656037ULL;
    if (use_fast) {
        for (size_t i = 0; i < tlen; ++i) {
            unsigned char c = static_cast<unsigned char>(func_name[i]);
            if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + ('a' - 'A'));
            target_low[i] = static_cast<char>(c);
            target_hash ^= c;
            target_hash *= 1099511628211ULL;
        }
    }

    // UField::Next is at +0x28 on standard UE 5.4 Win64 (immediately after UObjectBase 0x28)
    constexpr uint32_t kUFieldNextOffset = 0x28;
    char name_buf[192]{};

    for (int cls_depth = 0; cur_struct && cls_depth < 32; ++cls_depth) {
        void* child = ReadAt<void*>(cur_struct, profile_.ustruct_children);
        for (int field_guard = 0; child && field_guard < 1024; ++field_guard) {
            const UeFName fn = ReadAt<UeFName>(child, profile_.uobj_name);
            if (use_fast && fn.number == 0) {
                size_t nlen = 0;
                uint64_t nhash = 0;
                if (ReadFNameAsciiLowerZeroAlloc(fn, name_buf, sizeof(name_buf), nlen, nhash)) {
                    if (nhash == target_hash && nlen == tlen && std::memcmp(name_buf, target_low, tlen) == 0) {
                        return child;
                    }
                    child = ReadAt<void*>(child, kUFieldNextOffset);
                    continue;
                }
            }
            if (EqualsIgnoreCase(ResolveFName(fn), func_name)) {
                return child;
            }
            child = ReadAt<void*>(child, kUFieldNextOffset);
        }
        cur_struct = ReadAt<const void*>(cur_struct, profile_.ustruct_super);
    }
    return nullptr;
}

const void* Ue54ReflectionReader::FindPropertyField(
    const void* uobj_or_class,
    std::string_view prop_name,
    uint32_t& out_offset,
    int32_t* out_elem_size,
    bool input_is_class) const {
    if (!uobj_or_class || prop_name.empty()) return nullptr;
    const void* cur_struct = input_is_class ? uobj_or_class : GetObjectClass(uobj_or_class);

    char target_low[192]{};
    const size_t tlen = prop_name.size();
    const bool use_fast = (tlen < sizeof(target_low));
    uint64_t target_hash = 14695981039346656037ULL;
    if (use_fast) {
        for (size_t i = 0; i < tlen; ++i) {
            unsigned char c = static_cast<unsigned char>(prop_name[i]);
            if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + ('a' - 'A'));
            target_low[i] = static_cast<char>(c);
            target_hash ^= c;
            target_hash *= 1099511628211ULL;
        }
    }
    char name_buf[192]{};

    for (int cls_depth = 0; cur_struct && cls_depth < 32; ++cls_depth) {
        const void* field = ReadAt<const void*>(cur_struct, profile_.ustruct_child_properties);
        for (int guard = 0; field && guard < 1024; ++guard) {
            const UeFName fn = ReadAt<UeFName>(field, profile_.ffield_name);
            bool matched = false;
            if (use_fast && fn.number == 0) {
                size_t nlen = 0;
                uint64_t nhash = 0;
                if (ReadFNameAsciiLowerZeroAlloc(fn, name_buf, sizeof(name_buf), nlen, nhash)) {
                    matched = (nhash == target_hash && nlen == tlen && std::memcmp(name_buf, target_low, tlen) == 0);
                } else {
                    matched = EqualsIgnoreCase(ResolveFName(fn), prop_name);
                }
            } else {
                matched = EqualsIgnoreCase(ResolveFName(fn), prop_name);
            }
            if (matched) {
                out_offset = ReadAt<uint32_t>(field, profile_.fprop_offset_internal);
                if (out_elem_size) *out_elem_size = ReadAt<int32_t>(field, profile_.fprop_element_size);
                return field;
            }
            field = ReadAt<const void*>(field, profile_.ffield_next);
        }
        cur_struct = ReadAt<const void*>(cur_struct, profile_.ustruct_super);
    }
    return nullptr;
}

bool Ue54ReflectionReader::FindPropertyOffset(
    const void* uobj_or_class,
    std::string_view prop_name,
    uint32_t& out_offset,
    int32_t* out_elem_size,
    bool input_is_class) const {
    return FindPropertyField(uobj_or_class, prop_name, out_offset, out_elem_size, input_is_class) != nullptr;
}

std::string Ue54ReflectionReader::GetFieldClassName(const void* ffield) const {
    if (!ffield) return {};
    const void* fcls = ReadAt<const void*>(ffield, profile_.ffield_class);
    if (!fcls) return {};
    return ResolveFName(ReadAt<UeFName>(fcls, 0));
}

const void* Ue54ReflectionReader::GetStructPropertyStruct(const void* fprop) const {
    if (!fprop) return nullptr;
    return ReadAt<const void*>(fprop, PropertySubclassPayloadOffset());
}

const void* Ue54ReflectionReader::GetArrayPropertyInner(const void* fprop) const {
    if (!fprop) return nullptr;
    const uint32_t pay = PropertySubclassPayloadOffset();
    // UE 5.3/5.4 FArrayProperty layout (UnrealType.h):
    //   +0x00: EArrayPropertyFlags ArrayFlags (+ padding to 8-byte alignment)
    //   +0x08: FProperty* Inner
    const void* inner_ue54 = ReadAt<const void*>(fprop, pay + 8u);
    const void* inner_legacy = ReadAt<const void*>(fprop, pay);
    const bool ok_ue54 = IsFastUserPtr(inner_ue54);
    const bool ok_legacy = IsFastUserPtr(inner_legacy);
    if (ok_ue54 && !ok_legacy) return inner_ue54;
    if (ok_ue54 && ok_legacy) {
        // Both slots look like user pointers (e.g. non-zero padding after ArrayFlags or legacy layout);
        // validate FField::ClassPrivate with UE 5.4 slot preferred.
        const void* cls_ue54 = nullptr;
        if (SafeReadMemRaw(
                static_cast<const uint8_t*>(inner_ue54) + profile_.ffield_class,
                &cls_ue54, sizeof(cls_ue54)) &&
            IsFastUserPtr(cls_ue54)) {
            return inner_ue54;
        }
        const void* cls_legacy = nullptr;
        if (SafeReadMemRaw(
                static_cast<const uint8_t*>(inner_legacy) + profile_.ffield_class,
                &cls_legacy, sizeof(cls_legacy)) &&
            IsFastUserPtr(cls_legacy)) {
            return inner_legacy;
        }
        return inner_ue54;
    }
    return ok_legacy ? inner_legacy : nullptr;
}

void* Ue54ReflectionReader::FindLoadedObjectByPathOrName(std::string_view ue_path_or_name, bool require_class) const {
    if (!symbols_.gobjects || ue_path_or_name.empty() || profile_.gobjects_chunk_size == 0) return nullptr;
    const std::string raw_trimmed = TrimCopy(ue_path_or_name);
    const std::string target_norm = NormalizeUePath(raw_trimmed);
    // Preserve explicit .SubObject / _C class suffix from raw path before NormalizeUePath strips it!
    std::string target_short = raw_trimmed;
    const size_t slash = target_short.find_last_of('/');
    if (slash != std::string::npos) target_short = target_short.substr(slash + 1);
    const size_t dot = target_short.find_last_of('.');
    if (dot != std::string::npos) target_short = target_short.substr(dot + 1);

    const int32_t num_elems = ReadAt<int32_t>(symbols_.gobjects, profile_.gobjects_num_elements);
    const auto* chunks = ReadAt<uint8_t* const*>(symbols_.gobjects, profile_.gobjects_objects_ptr);
    if (num_elems <= 0 || !chunks) return nullptr;

    // Zero-allocation fast pre-filter via FName ComparisonIndex!
    // When require_class==true, match BOTH target_short AND target_short+"_C" because a UPackage/UBlueprint
    // may already own the bare FName while the UClass* is named "<Name>_C"!
    const UeFName target_fn = MakeFName(target_short);
    std::string target_short_c;
    UeFName target_fn_c{};
    const bool want_c_variant =
        require_class &&
        (target_short.size() < 2u || !EqualsIgnoreCase(std::string_view(target_short).substr(target_short.size() - 2u), "_C"));
    if (want_c_variant) {
        target_short_c = target_short + "_C";
        target_fn_c = MakeFName(target_short_c);
    }
    const bool use_fname_fast = (!target_fn.IsNone() || !target_fn_c.IsNone());
    if (!use_fname_fast && symbols_.gnames != nullptr && !symbols_.custom_find_name) {
        return nullptr;
    }

    const int32_t limit = std::min<int32_t>(num_elems, 2'000'000);
    int32_t num_chunks = 0;
    SafeReadInt32Raw(static_cast<const uint8_t*>(symbols_.gobjects) + profile_.gobjects_num_chunks, num_chunks);
    void* exact_match = nullptr;
    void* short_fallback = nullptr;
    InvokeWithSeh([&]() {
        for (int32_t i = 0; i < limit; ++i) {
            const uint32_t cidx = static_cast<uint32_t>(i) / profile_.gobjects_chunk_size;
            const uint32_t widx = static_cast<uint32_t>(i) % profile_.gobjects_chunk_size;
            if (num_chunks > 0 && cidx >= static_cast<uint32_t>(num_chunks)) break;
            void* chunk_raw = nullptr;
            if (!SafeReadPtrRaw(&chunks[cidx], chunk_raw) || !IsFastUserPtr(chunk_raw)) continue;
            const uint8_t* item = static_cast<const uint8_t*>(chunk_raw) + static_cast<size_t>(widx) * profile_.fuobject_item_size;
            void* obj = nullptr;
            int32_t flags_i = 0;
            if (!SafeReadPtrRaw(item + profile_.fuobject_item_object, obj) ||
                !SafeReadInt32Raw(item + profile_.fuobject_item_flags, flags_i)) {
                continue;
            }
            if (!IsFastUserPtr(obj) || (static_cast<uint32_t>(flags_i) & profile_.garbage_flags_mask) != 0) continue;
            int32_t obj_flags = 0;
            if (!SafeReadInt32Raw(static_cast<const uint8_t*>(obj) + profile_.uobj_flags, obj_flags) ||
                (static_cast<uint32_t>(obj_flags) & kUObjDeadFlagsMask) != 0) {
                continue;
            }

            if (use_fname_fast) {
                const UeFName obj_fn = GetObjectFName(obj);
                const bool match_a = !target_fn.IsNone() &&
                                     obj_fn.comparison_index == target_fn.comparison_index &&
                                     obj_fn.number == target_fn.number;
                const bool match_b = !target_fn_c.IsNone() &&
                                     obj_fn.comparison_index == target_fn_c.comparison_index &&
                                     obj_fn.number == target_fn_c.number;
                if (!match_a && !match_b) {
                    continue;
                }
            } else {
                const std::string obj_name = GetObjectName(obj);
                if (!EqualsIgnoreCase(obj_name, target_short) &&
                    (target_short_c.empty() || !EqualsIgnoreCase(obj_name, target_short_c))) {
                    continue;
                }
            }
            if (require_class) {
                const std::string cls = GetClassName(obj);
                if (!EqualsIgnoreCase(cls, "Class") &&
                    !EqualsIgnoreCase(cls, "BlueprintGeneratedClass") &&
                    !EqualsIgnoreCase(cls, "AnimBlueprintGeneratedClass") &&
                    !EqualsIgnoreCase(cls, "WidgetBlueprintGeneratedClass")) {
                    continue;
                }
            }
            const std::string full_norm = NormalizeUePath(GetFullObjectPath(obj));
            if (EqualsIgnoreCase(full_norm, target_norm)) {
                exact_match = obj;
                return;
            }
            if (!short_fallback) short_fallback = obj;
        }
    });
    return exact_match ? exact_match : short_fallback;
}

std::vector<ReflectedParamInfo> Ue54ReflectionReader::EnumerateFunctionParams(const void* ufunc) const {
    std::vector<ReflectedParamInfo> out;
    if (!ufunc) return out;
    const void* field = ReadAt<const void*>(ufunc, profile_.ustruct_child_properties);
    for (int guard = 0; field && guard < 128; ++guard) {
        const uint64_t flags = ReadAt<uint64_t>(field, profile_.fprop_flags);
        if ((flags & kCpfParm) != 0) {
            ReflectedParamInfo info;
            const UeFName fname = ReadAt<UeFName>(field, profile_.ffield_name);
            info.name = ResolveFName(fname);
            info.offset = ReadAt<uint32_t>(field, profile_.fprop_offset_internal);
            info.element_size = ReadAt<int32_t>(field, profile_.fprop_element_size);
            info.property_flags = flags;
            info.is_return_param = (flags & kCpfReturnParm) != 0;
            info.is_out_param = (flags & kCpfOutParm) != 0;
            info.is_ref_param = (flags & kCpfReferenceParm) != 0;
            const std::string fcls = GetFieldClassName(field);
            info.kind = ClassifyFieldParamKind(fcls);
            info.is_bool = (info.kind == ReflectedParamKind::Bool);
            if (info.is_bool) {
                const uint32_t pay = PropertySubclassPayloadOffset();
                const uint8_t fsz = ReadAt<uint8_t>(field, pay + 0u);
                const uint8_t boff = ReadAt<uint8_t>(field, pay + 1u);
                const uint8_t bmask = ReadAt<uint8_t>(field, pay + 2u);
                const uint8_t fmask = ReadAt<uint8_t>(field, pay + 3u);
                if (fsz > 0u && fsz <= 8u && boff < 8u && bmask != 0u && fmask != 0u) {
                    info.bool_byte_offset = boff;
                    info.bool_byte_mask = bmask;
                    info.bool_field_mask = fmask;
                }
            }
            out.push_back(std::move(info));
        }
        field = ReadAt<const void*>(field, profile_.ffield_next);
    }
    return out;
}

uint16_t Ue54ReflectionReader::GetFunctionParmsSize(const void* ufunc) const {
    return ReadAt<uint16_t>(ufunc, profile_.ufunc_parms_size);
}

bool Ue54ReflectionReader::ReadBoolParam(const void* params, const ReflectedParamInfo& p) {
    if (!params) return false;
    if (p.bool_field_mask != 0u) {
        return (ReadAt<uint8_t>(params, p.offset + p.bool_byte_offset) & p.bool_field_mask) != 0u;
    }
    return ReadAt<uint8_t>(params, p.offset) != 0;
}

int64_t Ue54ReflectionReader::ReadIntParam(const void* params, const ReflectedParamInfo& p) {
    if (p.element_size == 1) return static_cast<int64_t>(ReadAt<uint8_t>(params, p.offset));
    if (p.element_size == 2) return static_cast<int64_t>(ReadAt<int16_t>(params, p.offset));
    if (p.element_size == 8) return ReadAt<int64_t>(params, p.offset);
    return static_cast<int64_t>(ReadAt<int32_t>(params, p.offset));
}

double Ue54ReflectionReader::ReadFloatOrDoubleParam(const void* params, const ReflectedParamInfo& p) {
    if (p.element_size == 8) return ReadAt<double>(params, p.offset);
    return static_cast<double>(ReadAt<float>(params, p.offset));
}

std::string Ue54ReflectionReader::ReadStringOrNameParam(
    const void* params,
    const ReflectedParamInfo& p,
    const Ue54ReflectionReader& reader) {
    if (!params) return {};
    if (p.kind != ReflectedParamKind::Unknown &&
        p.kind != ReflectedParamKind::String &&
        p.kind != ReflectedParamKind::Name) {
        return {};
    }
    if (p.kind == ReflectedParamKind::Name ||
        (p.kind == ReflectedParamKind::Unknown && p.element_size == static_cast<int32_t>(sizeof(UeFName)))) {
        return reader.ResolveFName(ReadAt<UeFName>(params, p.offset));
    }
    if (p.kind == ReflectedParamKind::String ||
        (p.kind == ReflectedParamKind::Unknown && p.element_size == static_cast<int32_t>(sizeof(UeFString)))) {
        const UeFString fs = ReadAt<UeFString>(params, p.offset);
        if (!fs.data || fs.num <= 0 || fs.num > 65536 || fs.max < fs.num || !IsFastWidePtr(fs.data)) {
            return {};
        }
        return fs.ToUtf8();
    }
    return {};
}

void* Ue54ReflectionReader::ReadPtrParam(const void* params, const ReflectedParamInfo& p) {
    return ReadAt<void*>(params, p.offset);
}

void Ue54ReflectionReader::WriteBoolParam(void* params, const ReflectedParamInfo& p, bool v) {
    if (!params) return;
    if (p.bool_field_mask != 0u) {
        const uint32_t off = p.offset + p.bool_byte_offset;
        const uint8_t cur = ReadAt<uint8_t>(params, off);
        const uint8_t next = static_cast<uint8_t>(
            (cur & static_cast<uint8_t>(~p.bool_field_mask)) | (v ? p.bool_byte_mask : 0u));
        WriteAt<uint8_t>(params, off, next);
        return;
    }
    WriteAt<uint8_t>(params, p.offset, v ? 1u : 0u);
}

void Ue54ReflectionReader::WriteIntParam(void* params, const ReflectedParamInfo& p, int64_t v) {
    if (p.element_size == 1) WriteAt<uint8_t>(params, p.offset, static_cast<uint8_t>(v));
    else if (p.element_size == 2) WriteAt<int16_t>(params, p.offset, static_cast<int16_t>(v));
    else if (p.element_size == 8) WriteAt<int64_t>(params, p.offset, v);
    else WriteAt<int32_t>(params, p.offset, static_cast<int32_t>(v));
}

void Ue54ReflectionReader::WriteFloatOrDoubleParam(void* params, const ReflectedParamInfo& p, double v) {
    if (p.element_size == 8) WriteAt<double>(params, p.offset, v);
    else WriteAt<float>(params, p.offset, static_cast<float>(v));
}

void Ue54ReflectionReader::WritePtrParam(void* params, const ReflectedParamInfo& p, void* ptr) {
    WriteAt<void*>(params, p.offset, ptr);
}

} // namespace spf