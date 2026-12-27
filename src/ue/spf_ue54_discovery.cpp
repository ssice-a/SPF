#include "ue/spf_ue54_bridge_internal.h"
#include "ue/spf_ue54_hooks_internal.h"

#include "core/spf_log.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

namespace spf {

using namespace ue54_hooks_internal;

bool SpfUe54ClassVTableHooker::DefaultIsReadable(const void* addr, size_t bytes) {
    if (!addr || bytes == 0) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(addr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD p = mbi.Protect & 0xFFu;
    const bool ok = (p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY ||
                     p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY);
    if (!ok || (mbi.Protect & PAGE_GUARD)) return false;
    const uintptr_t start = reinterpret_cast<uintptr_t>(addr);
    const uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return start + bytes <= end;
}

bool SpfUe54ClassVTableHooker::DefaultPatchVTable(void** vtable, size_t index, void* replacement, void** out_orig) {
    if (!vtable || !replacement) return false;
    DWORD old_prot = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_READWRITE, &old_prot)) return false;
    void* prev = InterlockedExchangePointer(&vtable[index], replacement);
    DWORD dummy = 0;
    VirtualProtect(&vtable[index], sizeof(void*), old_prot, &dummy);
    if (out_orig) *out_orig = prev;
    return prev != nullptr;
}

bool SpfUe54ClassVTableHooker::AutoDiscoverSymbolsInImage(
    SpfUe54LiveBridge& bridge,
    uintptr_t module_base,
    size_t image_size,
    const std::string& cache_file_path) const {
    if (module_base == 0 || image_size == 0) return false;
    const auto disc_t0 = std::chrono::steady_clock::now();
    auto& refl = bridge.Reflection();
    const auto& prof = refl.Profile();
    auto& syms = refl.MutableSymbols();

    struct MemRange {
        const uint8_t* base = nullptr;
        size_t size = 0;
    };
    std::vector<MemRange> exec_ranges;
    std::vector<MemRange> data_ranges;

    // Parse PE sections cleanly if this is a real Win64 PE image; otherwise scan the raw synthetic test buffer.
    const auto* raw_base = reinterpret_cast<const uint8_t*>(module_base);
    bool parsed_pe = false;
    uint32_t pe_timestamp = 0;
    uint32_t pe_size_of_image = 0;
    uint32_t pe_entry_point = 0;
    const IMAGE_NT_HEADERS* parsed_nt = nullptr;
    if (image_size >= sizeof(IMAGE_DOS_HEADER) && IsReadable(raw_base, sizeof(IMAGE_DOS_HEADER))) {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(raw_base);
        if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 &&
            static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS) <= image_size &&
            IsReadable(raw_base + dos->e_lfanew, sizeof(IMAGE_NT_HEADERS))) {
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(raw_base + dos->e_lfanew);
            if (nt->Signature == IMAGE_NT_SIGNATURE) {
                parsed_pe = true;
                parsed_nt = nt;
                pe_timestamp = nt->FileHeader.TimeDateStamp;
                pe_size_of_image = nt->OptionalHeader.SizeOfImage;
                pe_entry_point = nt->OptionalHeader.AddressOfEntryPoint;
            }
        }
    }
    bool ranges_populated = false;
    auto ensure_pe_ranges_populated = [&]() {
        if (ranges_populated) return;
        ranges_populated = true;
        if (parsed_pe && parsed_nt) {
            auto append_readable_spans = [](const uint8_t* start, size_t total_sz, std::vector<MemRange>& dst) {
                const uintptr_t end_addr = reinterpret_cast<uintptr_t>(start) + total_sz;
                uintptr_t cur = reinterpret_cast<uintptr_t>(start);
                while (cur < end_addr) {
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0 || mbi.RegionSize == 0) {
                        break;
                    }
                    const uintptr_t reg_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                    const uintptr_t next = (reg_end > cur) ? std::min(reg_end, end_addr) : end_addr;
                    const DWORD p = mbi.Protect & 0xFFu;
                    const bool readable = (mbi.State == MEM_COMMIT) &&
                                          ((mbi.Protect & PAGE_GUARD) == 0u) &&
                                          (p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY ||
                                           p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY);
                    if (readable && next > cur) {
                        dst.push_back({reinterpret_cast<const uint8_t*>(cur), static_cast<size_t>(next - cur)});
                    }
                    cur = next;
                }
            };
            const auto* sec = IMAGE_FIRST_SECTION(parsed_nt);
            for (WORD i = 0; i < parsed_nt->FileHeader.NumberOfSections; ++i) {
                const size_t va = sec[i].VirtualAddress;
                const size_t vsz = sec[i].Misc.VirtualSize ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
                if (va == 0 || vsz == 0 || va + vsz > image_size) continue;
                const uint8_t* sptr = raw_base + va;
                const DWORD ch = sec[i].Characteristics;
                if (ch & IMAGE_SCN_MEM_EXECUTE) {
                    append_readable_spans(sptr, vsz, exec_ranges);
                }
                if ((ch & IMAGE_SCN_MEM_READ) && (ch & IMAGE_SCN_MEM_WRITE)) {
                    append_readable_spans(sptr, vsz, data_ranges);
                }
            }
        } else {
            exec_ranges.push_back({raw_base, image_size});
            data_ranges.push_back({raw_base, image_size});
        }
    };

    auto is_canonical_heap_ptr = [&](uintptr_t p) -> bool {
        if (p < 0x10000ULL || p > 0x00007FFFFFFFFFFFULL || (p & 7u) != 0) return false;
        // In a real PE image, FNamePool Blocks[0] and FUObjectArray Objects chunks live on the dynamic heap,
        // NEVER inside the static PE image [module_base, module_base + image_size). Filtering this in pure
        // register math eliminates ~99.9% of .data pointers BEFORE issuing a single VirtualQuery syscall!
        if (parsed_pe && p >= module_base && p < module_base + image_size) return false;
        return true;
    };

    // Strict FNamePool validator: checks CurrentBlock, CurrentByteCursor, Blocks[0], AND
    // exact UE 5.4 entry 0 = "None" (len 4, ANSI) immediately followed at +6 by entry 1 = "ByteProperty" (len 12, ANSI)!
    auto is_valid_fname_pool = [&](uintptr_t cand_addr, bool cand_known_readable) -> bool {
        bool ok = false;
        ue54_internal::InvokeWithSeh([&]() {
            const void* cand = reinterpret_cast<const void*>(cand_addr);
            if (!cand_known_readable && !IsReadable(cand, 0x20)) return;
            const uint32_t cur_block = ReadField<uint32_t>(cand, 0x08);
            const uint32_t cur_cursor = ReadField<uint32_t>(cand, 0x0C);
            // When CurrentBlock > 0, CurrentByteCursor resets to 0 on a fresh block allocation!
            if (cur_block >= 8192u || (cur_block == 0u && cur_cursor < 20u) || cur_cursor > 0x20000u) return;
            const uint8_t* b0 = ReadField<const uint8_t*>(cand, 0x10);
            const uintptr_t b0_addr = reinterpret_cast<uintptr_t>(b0);
            if (b0_addr < 0x10000ULL || b0_addr > 0x00007FFFFFFFFFFFULL || (b0_addr & 1u) != 0) return;
            if (cand_known_readable) {
                if (!is_canonical_heap_ptr(b0_addr)) return;
                const uintptr_t b1_addr = reinterpret_cast<uintptr_t>(ReadField<const uint8_t*>(cand, 0x18));
                if (cur_block == 0u) {
                    if (b1_addr != 0u) return;
                } else if (!is_canonical_heap_ptr(b1_addr)) {
                    return;
                }
            }
            if (!IsReadable(b0, 24)) return;
            const uint16_t h0 = ReadField<uint16_t>(b0, 0);
            if ((h0 & 1u) != 0 || (h0 >> 6) != 4u || std::memcmp(b0 + 2, "None", 4) != 0) return;
            const uint16_t h1 = ReadField<uint16_t>(b0, 6);
            if ((h1 & 1u) != 0 || (h1 >> 6) != 12u || std::memcmp(b0 + 8, "ByteProperty", 12) != 0) return;
            ok = true;
        });
        return ok;
    };

    // Strict FUObjectArray validator (requires verified GNames so we cross-check real UObject names!)
    auto is_valid_guobject_array = [&](uintptr_t cand_addr, bool cand_known_readable) -> bool {
        if (!syms.gnames || prof.gobjects_chunk_size == 0 || prof.fuobject_item_size == 0) return false;
        bool ok = false;
        ue54_internal::InvokeWithSeh([&]() {
            const void* cand = reinterpret_cast<const void*>(cand_addr);
            if (!cand_known_readable && !IsReadable(cand, prof.gobjects_num_elements + 12)) return;

            const uint32_t chunk_sz = prof.gobjects_chunk_size;
            const int32_t max_elems = ReadField<int32_t>(cand, prof.gobjects_num_elements - 4);
            const int32_t num_elems = ReadField<int32_t>(cand, prof.gobjects_num_elements);
            const int32_t max_chunks = ReadField<int32_t>(cand, prof.gobjects_num_elements + 4);
            const int32_t num_chunks = ReadField<int32_t>(cand, prof.gobjects_num_elements + 8);
            if (max_elems <= 0 || max_elems > 33'554'432 || (static_cast<uint32_t>(max_elems) % chunk_sz) != 0) return;
            if (num_elems <= 0 || num_elems > max_elems) return;
            if (max_chunks != static_cast<int32_t>(static_cast<uint32_t>(max_elems) / chunk_sz)) return;
            const int32_t expected_chunks =
                static_cast<int32_t>((static_cast<uint32_t>(num_elems) + chunk_sz - 1u) / chunk_sz);
            if (num_chunks < expected_chunks || num_chunks > max_chunks) return;

            const auto* chunks = ReadField<const uint8_t* const*>(cand, prof.gobjects_objects_ptr);
            const uintptr_t chunks_addr = reinterpret_cast<uintptr_t>(chunks);
            if (cand_known_readable && !is_canonical_heap_ptr(chunks_addr)) return;
            if (!chunks || (chunks_addr & 7u) != 0 ||
                !IsReadable(chunks, static_cast<size_t>(num_chunks) * sizeof(void*))) {
                return;
            }
            const uint8_t* c0 = chunks[0];
            const int32_t sample_cnt = std::min<int32_t>(num_elems, 32);
            if (!c0 || !IsReadable(c0, static_cast<size_t>(sample_cnt) * prof.fuobject_item_size)) return;

            int valid_objs = 0;
            for (int32_t i = 0; i < sample_cnt; ++i) {
                const uint8_t* item = c0 + static_cast<size_t>(i) * prof.fuobject_item_size;
                const uint32_t iflags = ReadField<uint32_t>(item, prof.fuobject_item_flags);
                if ((iflags & prof.garbage_flags_mask) != 0) continue;
                const void* obj = ReadField<const void*>(item, prof.fuobject_item_object);
                if (!obj || !IsReadable(obj, prof.uobj_outer + 8)) continue;
                if (ReadField<int32_t>(obj, prof.uobj_internal_index) != i) return;
                const std::string nm = refl.GetObjectName(obj);
                if (!nm.empty() && nm != "None") ++valid_objs;
            }
            ok = (valid_objs >= 1);
        });
        return ok;
    };

    // Tier 2.5: PE-Keyed Disk RVA Cache (UE4SS-style UseCache + TimeDateStamp/SizeOfImage validation).
    // Cuts repeat launch symbol discovery from ~4,000ms down to <0.1ms (ZERO .text/.data scans, 2 VirtualQueries)!
    bool gnames_from_cache = false;
    bool gobjects_from_cache = false;
    if (!cache_file_path.empty() && (!syms.gnames || !syms.gobjects)) {
        std::ifstream cf(cache_file_path);
        if (cf.is_open()) {
            uint32_t c_ts = 0, c_sz = 0, c_ep = 0;
            uintptr_t c_rva_gnames = 0, c_rva_gobjects = 0;
            bool has_ts = false, has_sz = false, has_ep = false;
            std::string line;
            while (std::getline(cf, line)) {
                const size_t eq = line.find('=');
                if (eq == std::string::npos) continue;
                const std::string k = TrimCopy(line.substr(0, eq));
                const std::string v = TrimCopy(line.substr(eq + 1));
                uint64_t num = 0;
                try { num = std::stoull(v, nullptr, 0); } catch (...) { continue; }
                if (k == "pe_timestamp") { c_ts = static_cast<uint32_t>(num); has_ts = true; }
                else if (k == "pe_image_size") { c_sz = static_cast<uint32_t>(num); has_sz = true; }
                else if (k == "pe_entry_point") { c_ep = static_cast<uint32_t>(num); has_ep = true; }
                else if (k == "rva_gnames") { c_rva_gnames = static_cast<uintptr_t>(num); }
                else if (k == "rva_gobjects") { c_rva_gobjects = static_cast<uintptr_t>(num); }
            }
            const bool stamp_ok = parsed_pe
                ? (has_ts && has_sz && has_ep &&
                   c_ts == pe_timestamp && c_sz == pe_size_of_image && c_ep == pe_entry_point)
                : (has_sz && c_sz == static_cast<uint32_t>(image_size));
            if (stamp_ok) {
                if (!syms.gnames && c_rva_gnames > 0 && c_rva_gnames + 0x20 <= image_size) {
                    const uintptr_t cand = module_base + c_rva_gnames;
                    if (is_valid_fname_pool(cand, false)) {
                        syms.gnames = reinterpret_cast<void*>(cand);
                        gnames_from_cache = true;
                    }
                }
                if (!syms.gobjects && syms.gnames && c_rva_gobjects > 0 &&
                    c_rva_gobjects + prof.gobjects_num_elements + 12 <= image_size) {
                    const uintptr_t cand = module_base + c_rva_gobjects;
                    if (is_valid_guobject_array(cand, false)) {
                        syms.gobjects = reinterpret_cast<void*>(cand);
                        gobjects_from_cache = true;
                    }
                }
                if (gnames_from_cache || gobjects_from_cache) {
                    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - disc_t0).count();
                    SpfLogger::Instance().Log(
                        LogLevel::Info, "UE54",
                        "Loaded verified symbol cache in %lldus (gnames=0x%llX[%d] gobjects=0x%llX[%d])",
                        static_cast<long long>(us),
                        static_cast<unsigned long long>(syms.gnames ? (reinterpret_cast<uintptr_t>(syms.gnames) - module_base) : 0ULL),
                        gnames_from_cache ? 1 : 0,
                        static_cast<unsigned long long>(syms.gobjects ? (reinterpret_cast<uintptr_t>(syms.gobjects) - module_base) : 0ULL),
                        gobjects_from_cache ? 1 : 0);
                }
            }
        }
    }

    // 1) Discover GNames:
    //    - Explicit user AOB first if configured;
    //    - Otherwise Tier 3 .data/.bss Structural Scan BEFORE built-in .text AOB so we NEVER page-in ~150MB of cold .text!
    if (!syms.gnames) {
        ensure_pe_ranges_populated();
        if (!prof.pat_gnames.IsEmpty()) {
            for (const auto& r : exec_ranges) {
                const uintptr_t hit = ScanReadOnlyAobPatternVerified(
                    r.base, r.size, prof.pat_gnames, [&](uintptr_t c) { return is_valid_fname_pool(c, false); });
                if (hit != 0) {
                    syms.gnames = reinterpret_cast<void*>(hit);
                    SpfLogger::Instance().Log(
                        LogLevel::Info, "UE54",
                        "Auto-discovered GNames via configured AOB at RVA=0x%llX",
                        static_cast<unsigned long long>(hit - module_base));
                    break;
                }
            }
        }

        // Fast .data/.bss structural scan (~2-3ms, <5 VirtualQueries, ZERO .text page faults!)
        if (!syms.gnames) {
            for (const auto& r : data_ranges) {
                if (syms.gnames || r.size < 0x20) break;
                const size_t lim = r.size - 0x20;
                ue54_internal::InvokeWithSeh([&]() {
                    for (size_t off = 0; off <= lim; off += 8) {
                        const uint8_t* ptr = r.base + off;
                        const uint32_t cur_block = ReadField<uint32_t>(ptr, 0x08);
                        const uint32_t cur_cursor = ReadField<uint32_t>(ptr, 0x0C);
                        if (cur_block >= 8192u || (cur_block == 0u && cur_cursor < 20u) || cur_cursor > 0x20000u) continue;
                        const uintptr_t b0_addr = reinterpret_cast<uintptr_t>(ReadField<const uint8_t*>(ptr, 0x10));
                        if (!is_canonical_heap_ptr(b0_addr)) continue;
                        const uintptr_t b1_addr = reinterpret_cast<uintptr_t>(ReadField<const uint8_t*>(ptr, 0x18));
                        if (cur_block == 0u ? (b1_addr != 0u) : !is_canonical_heap_ptr(b1_addr)) continue;
                        const uintptr_t cand = reinterpret_cast<uintptr_t>(ptr);
                        if (is_valid_fname_pool(cand, true)) {
                            syms.gnames = reinterpret_cast<void*>(cand);
                            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - disc_t0).count();
                            SpfLogger::Instance().Log(
                                LogLevel::Info, "UE54",
                                "Auto-discovered GNames via structural .data scan at RVA=0x%llX (%lldus)",
                                static_cast<unsigned long long>(cand - module_base),
                                static_cast<long long>(us));
                            break;
                        }
                    }
                });
            }
        }

        // Tier 4 fallback: built-in .text AOB only if .data structural scan missed
        if (!syms.gnames) {
            const AobPatternSpec gnames_pats[] = {
                {"74 09 48 8D 15 ? ? ? ? EB 16", 5, 9},
                {"48 8D 0D ? ? ? ? E8 ? ? ? ? C6 05 ? ? ? ? 01", 3, 7},
                {"4C 8D 05 ? ? ? ? EB ? 48 8D 0D", 3, 7},
            };
            for (const auto& pat : gnames_pats) {
                if (syms.gnames) break;
                for (const auto& r : exec_ranges) {
                    const uintptr_t hit = ScanReadOnlyAobPatternVerified(
                        r.base, r.size, pat, [&](uintptr_t c) { return is_valid_fname_pool(c, false); });
                    if (hit != 0) {
                        syms.gnames = reinterpret_cast<void*>(hit);
                        SpfLogger::Instance().Log(
                            LogLevel::Info, "UE54",
                            "Auto-discovered GNames via AOB fallback at RVA=0x%llX",
                            static_cast<unsigned long long>(hit - module_base));
                        break;
                    }
                }
            }
        }
    }

    // 2) Discover GUObjectArray:
    //    - Explicit user AOB first if configured;
    //    - Otherwise Tier 3 .data/.bss Structural Scan BEFORE built-in .text AOB (1 VirtualQuery, ~1-2ms!)
    if (!syms.gobjects && syms.gnames) {
        ensure_pe_ranges_populated();
        auto try_gobj_aob = [&](const AobPatternSpec& pat, const char* tag) -> bool {
            for (const auto& r : exec_ranges) {
                uintptr_t confirmed = 0;
                ScanReadOnlyAobPatternVerified(r.base, r.size, pat, [&](uintptr_t hit) -> bool {
                    if (is_valid_guobject_array(hit, false)) {
                        confirmed = hit;
                        return true;
                    }
                    if (hit > prof.gobjects_objects_ptr &&
                        is_valid_guobject_array(hit - prof.gobjects_objects_ptr, false)) {
                        confirmed = hit - prof.gobjects_objects_ptr;
                        return true;
                    }
                    return false;
                });
                if (confirmed != 0) {
                    syms.gobjects = reinterpret_cast<void*>(confirmed);
                    SpfLogger::Instance().Log(
                        LogLevel::Info, "UE54",
                        "Auto-discovered GUObjectArray via %s at RVA=0x%llX",
                        tag, static_cast<unsigned long long>(confirmed - module_base));
                    return true;
                }
            }
            return false;
        };

        if (!prof.pat_gobjects.IsEmpty()) {
            (void)try_gobj_aob(prof.pat_gobjects, "configured AOB");
        }

        // Fast .data/.bss structural scan with ALL 6 integer invariants + canonical heap pointer pre-filtered BEFORE VirtualQuery!
        if (!syms.gobjects && prof.gobjects_chunk_size > 0) {
            const uint32_t need = prof.gobjects_num_elements + 12;
            const uint32_t chunk_sz = prof.gobjects_chunk_size;
            for (const auto& r : data_ranges) {
                if (syms.gobjects || r.size < need) break;
                const size_t lim = r.size - need;
                ue54_internal::InvokeWithSeh([&]() {
                    for (size_t off = 0; off <= lim; off += 8) {
                        const uint8_t* ptr = r.base + off;
                        const int32_t max_elems = ReadField<int32_t>(ptr, prof.gobjects_num_elements - 4);
                        const int32_t num_elems = ReadField<int32_t>(ptr, prof.gobjects_num_elements);
                        if (max_elems <= 0 || max_elems > 33'554'432 || num_elems <= 0 || num_elems > max_elems) continue;
                        if ((static_cast<uint32_t>(max_elems) % chunk_sz) != 0) continue;
                        const int32_t max_chunks = ReadField<int32_t>(ptr, prof.gobjects_num_elements + 4);
                        if (max_chunks != static_cast<int32_t>(static_cast<uint32_t>(max_elems) / chunk_sz)) continue;
                        const int32_t num_chunks = ReadField<int32_t>(ptr, prof.gobjects_num_elements + 8);
                        const int32_t expected_chunks =
                            static_cast<int32_t>((static_cast<uint32_t>(num_elems) + chunk_sz - 1u) / chunk_sz);
                        if (num_chunks < expected_chunks || num_chunks > max_chunks) continue;
                        const uintptr_t chunks_addr = reinterpret_cast<uintptr_t>(ReadField<const void*>(ptr, prof.gobjects_objects_ptr));
                        if (!is_canonical_heap_ptr(chunks_addr)) continue;

                        const uintptr_t cand = reinterpret_cast<uintptr_t>(ptr);
                        if (is_valid_guobject_array(cand, true)) {
                            syms.gobjects = reinterpret_cast<void*>(cand);
                            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - disc_t0).count();
                            SpfLogger::Instance().Log(
                                LogLevel::Info, "UE54",
                                "Auto-discovered GUObjectArray via structural .data scan at RVA=0x%llX (%lldus)",
                                static_cast<unsigned long long>(cand - module_base),
                                static_cast<long long>(us));
                            break;
                        }
                    }
                });
            }
        }

        // Tier 4 fallback: built-in .text AOB only if .data structural scan missed
        if (!syms.gobjects) {
            const AobPatternSpec gobj_pats[] = {
                {"48 8B 05 ? ? ? ? 48 8B 0C C8", 3, 7},
                {"48 8B 0D ? ? ? ? 48 98 4C 8B 04 D1", 3, 7},
                {"48 8D 0D ? ? ? ? E8 ? ? ? ? 48 8B", 3, 7},
            };
            for (const auto& pat : gobj_pats) {
                if (try_gobj_aob(pat, "AOB fallback")) break;
            }
        }
    }

    // Persist verified RVAs keyed by PE fingerprint so every future launch skips all scanning (<0.1ms)!
    if (!cache_file_path.empty() && syms.gnames && syms.gobjects && (!gnames_from_cache || !gobjects_from_cache)) {
        const uintptr_t gn = reinterpret_cast<uintptr_t>(syms.gnames);
        const uintptr_t go = reinterpret_cast<uintptr_t>(syms.gobjects);
        if (gn >= module_base && gn < module_base + image_size &&
            go >= module_base && go < module_base + image_size) {
            std::ofstream out(cache_file_path, std::ios::trunc);
            if (out.is_open()) {
                char buf[384];
                std::snprintf(
                    buf, sizeof(buf),
                    "; Auto-generated by SPF — auto-invalidated on game executable update\n"
                    "[SymbolCache]\n"
                    "pe_timestamp=0x%08X\n"
                    "pe_image_size=0x%08X\n"
                    "pe_entry_point=0x%08X\n"
                    "rva_gnames=0x%llX\n"
                    "rva_gobjects=0x%llX\n",
                    pe_timestamp,
                    parsed_pe ? pe_size_of_image : static_cast<uint32_t>(image_size),
                    pe_entry_point,
                    static_cast<unsigned long long>(gn - module_base),
                    static_cast<unsigned long long>(go - module_base));
                out << buf;
            }
        }
    }

    bridge.RefreshReadyFlag();
    return syms.gnames != nullptr && syms.gobjects != nullptr;
}

Ue54SymbolVerificationReport SpfUe54ClassVTableHooker::VerifyAndDiscover(
    SpfUe54LiveBridge& bridge,
    Ue54DiscoveredCdos& out_cdos) const {
    Ue54SymbolVerificationReport rep;
    out_cdos = Ue54DiscoveredCdos{};
    auto& refl = bridge.Reflection();
    const auto& prof = refl.Profile();
    auto& syms = refl.MutableSymbols();

    // 1) Self-verify GNames (FName(0) MUST resolve to "None"!)
    if (syms.custom_name_to_string != nullptr) {
        rep.gnames_valid = EqualsIgnoreCase(refl.ResolveFName(UeFName{0, 0}), "None");
    } else if (syms.gnames != nullptr && IsReadable(syms.gnames, 0x20)) {
        const auto* blocks = reinterpret_cast<const uint8_t* const*>(static_cast<const uint8_t*>(syms.gnames) + 0x10);
        if (blocks[0] != nullptr && IsReadable(blocks[0], 16)) {
            rep.gnames_valid = EqualsIgnoreCase(refl.ResolveFName(UeFName{0, 0}), "None");
        }
    }
    if (!rep.gnames_valid) {
        syms.gnames = nullptr; // Reject unverified pointer so we NEVER crash reading FNames!
        rep.detail = "GNames unverified or missing (FName(0) != None)";
        return rep;
    }

    // 2) Self-verify GUObjectArray readability & bounds
    if (syms.gobjects != nullptr && IsReadable(syms.gobjects, prof.gobjects_num_elements + 4)) {
        const int32_t num_elems = ReadField<int32_t>(syms.gobjects, prof.gobjects_num_elements);
        const auto* chunks = ReadField<uint8_t* const*>(syms.gobjects, prof.gobjects_objects_ptr);
        if (num_elems > 0 && num_elems <= 10'000'000 && chunks != nullptr &&
            IsReadable(chunks, sizeof(void*)) && chunks[0] != nullptr &&
            IsReadable(chunks[0], prof.fuobject_item_size)) {
            rep.gobjects_valid = true;
            rep.gobjects_count = num_elems;
        } else {
            syms.gobjects = nullptr; // Reject unverified GUObjectArray!
        }
    }

    // 3) Single-pass GUObjectArray CDO discovery (zero world scanning! SEH-guarded against concurrent GC/EDL)
    std::vector<void*> all_discovered_cdos;
    if (rep.gobjects_valid && prof.gobjects_chunk_size > 0) {
        const auto* chunks = ReadField<uint8_t* const*>(syms.gobjects, prof.gobjects_objects_ptr);
        const int32_t num_chunks = ReadField<int32_t>(syms.gobjects, prof.gobjects_num_chunks);
        const int32_t limit = std::min<int32_t>(rep.gobjects_count, 2'000'000);
        constexpr uint32_t kDeadObjFlags = 0x00008000u | 0x00010000u | 0x40000000u;
        ue54_internal::InvokeWithSeh([&]() {
        for (int32_t i = 0; i < limit; ++i) {
            const uint32_t cidx = static_cast<uint32_t>(i) / prof.gobjects_chunk_size;
            const uint32_t widx = static_cast<uint32_t>(i) % prof.gobjects_chunk_size;
            if (num_chunks > 0 && cidx >= static_cast<uint32_t>(num_chunks)) break;
            const uint8_t* chunk = chunks[cidx];
            if (!chunk) continue;
            const uint8_t* item = chunk + static_cast<size_t>(widx) * prof.fuobject_item_size;
            void* obj = ReadField<void*>(item, prof.fuobject_item_object);
            const uint32_t flags = ReadField<uint32_t>(item, prof.fuobject_item_flags);
            if (!obj || (flags & prof.garbage_flags_mask) != 0) continue;
            if (!IsFastHotPtr(obj, prof.uobj_outer + 8)) continue;
            const uint32_t uflags = ReadField<uint32_t>(obj, prof.uobj_flags);
            if ((uflags & kDeadObjFlags) != 0) continue;
            // In a real UE 5.4 process (module_base != 0), every CDO carries RF_ClassDefaultObject (0x10).
            // Filtering on the integer flag skips ~99.5% of objects before touching GNames or allocating strings.
            if (syms.module_base != 0 && (uflags & 0x00000010u) == 0) continue;

            const std::string name = refl.GetObjectName(obj);
            if (name.size() < 9 || std::memcmp(name.data(), "Default__", 9) != 0) continue;
            all_discovered_cdos.push_back(obj);

            if (!out_cdos.skinned_mesh_cdo && EqualsIgnoreCase(name, "Default__SkinnedMeshComponent")) {
                out_cdos.skinned_mesh_cdo = obj;
                ++rep.discovered_target_cdos;
            } else if (!out_cdos.skeletal_mesh_cdo && EqualsIgnoreCase(name, "Default__SkeletalMeshComponent")) {
                out_cdos.skeletal_mesh_cdo = obj;
                ++rep.discovered_target_cdos;
            } else if (!out_cdos.poseable_mesh_cdo && EqualsIgnoreCase(name, "Default__PoseableMeshComponent")) {
                out_cdos.poseable_mesh_cdo = obj;
                ++rep.discovered_target_cdos;
            } else if (!out_cdos.bfl_spf_api_cdo && name.find("BFL_SpfApi") != std::string::npos) {
                out_cdos.bfl_spf_api_cdo = obj;
                ++rep.discovered_target_cdos;
            } else if (!out_cdos.button_cdo && EqualsIgnoreCase(name, "Default__Button")) {
                out_cdos.button_cdo = obj;
                ++rep.discovered_target_cdos;
            } else if (!out_cdos.slider_cdo && EqualsIgnoreCase(name, "Default__Slider")) {
                out_cdos.slider_cdo = obj;
                ++rep.discovered_target_cdos;
            } else if (!out_cdos.checkbox_cdo && EqualsIgnoreCase(name, "Default__CheckBox")) {
                out_cdos.checkbox_cdo = obj;
                ++rep.discovered_target_cdos;
            } else if (!out_cdos.widget_bp_lib_cdo && EqualsIgnoreCase(name, "Default__WidgetBlueprintLibrary")) {
                out_cdos.widget_bp_lib_cdo = obj;
                bridge.CacheWidgetLibrary(obj);
                ++rep.discovered_target_cdos;
            } else if (!out_cdos.kismet_sys_lib_cdo && EqualsIgnoreCase(name, "Default__KismetSystemLibrary")) {
                out_cdos.kismet_sys_lib_cdo = obj;
                bridge.CacheKismetLibrary(obj);
            } else if (!out_cdos.kismet_mat_lib_cdo && EqualsIgnoreCase(name, "Default__KismetMaterialLibrary")) {
                out_cdos.kismet_mat_lib_cdo = obj;
                bridge.CacheMaterialLibrary(obj);
            } else if (!out_cdos.gameplay_statics_cdo && EqualsIgnoreCase(name, "Default__GameplayStatics")) {
                out_cdos.gameplay_statics_cdo = obj;
                bridge.CacheGameplayStatics(obj);
            } else if (!out_cdos.user_widget_cdo && EqualsIgnoreCase(name, "Default__UserWidget")) {
                out_cdos.user_widget_cdo = obj;
            } else if (!out_cdos.widget_tree_cdo && EqualsIgnoreCase(name, "Default__WidgetTree")) {
                out_cdos.widget_tree_cdo = obj;
            } else if (!out_cdos.game_engine_cdo && EqualsIgnoreCase(name, "Default__GameEngine")) {
                out_cdos.game_engine_cdo = obj;
            } else if (!out_cdos.player_controller_cdo && EqualsIgnoreCase(name, "Default__PlayerController")) {
                out_cdos.player_controller_cdo = obj;
                bridge.SetPlayerControllerClass(refl.GetObjectClass(obj));
            } else if (!out_cdos.actor_comp_cdo && EqualsIgnoreCase(name, "Default__ActorComponent")) {
                out_cdos.actor_comp_cdo = obj;
            } else if (!out_cdos.scene_comp_cdo && EqualsIgnoreCase(name, "Default__SceneComponent")) {
                out_cdos.scene_comp_cdo = obj;
            } else if (!out_cdos.primitive_comp_cdo && EqualsIgnoreCase(name, "Default__PrimitiveComponent")) {
                out_cdos.primitive_comp_cdo = obj;
                bridge.SetPrimitiveComponentClass(refl.GetObjectClass(obj));
            } else if (!out_cdos.world_cdo && EqualsIgnoreCase(name, "Default__World")) {
                out_cdos.world_cdo = obj;
                bridge.SetWorldClass(refl.GetObjectClass(obj));
            }
        }
        });

        // 3a-0) Auto-calibrate UStruct::SuperStruct / Children / ChildProperties BEFORE live_game_engine
        //       inheritance walk so future UE 5.5/5.6+ UStruct layout shifts never break UGameEngine discovery!
        auto& mprof = refl.MutableProfile();
        if (out_cdos.skeletal_mesh_cdo && out_cdos.skinned_mesh_cdo) {
            const void* cls_skel = refl.GetObjectClass(out_cdos.skeletal_mesh_cdo);
            const void* cls_skinned = refl.GetObjectClass(out_cdos.skinned_mesh_cdo);
            const void* anc_prim = out_cdos.primitive_comp_cdo ? refl.GetObjectClass(out_cdos.primitive_comp_cdo) : nullptr;
            const void* anc_scene = out_cdos.scene_comp_cdo ? refl.GetObjectClass(out_cdos.scene_comp_cdo) : nullptr;
            const void* anc_actor = out_cdos.actor_comp_cdo ? refl.GetObjectClass(out_cdos.actor_comp_cdo) : nullptr;
            if (cls_skel && cls_skinned && cls_skel != cls_skinned) {
                auto verify_super_off = [&](uint32_t off) -> bool {
                    if (!IsReadable(cls_skel, off + sizeof(void*))) return false;
                    if (ReadField<const void*>(cls_skel, off) != cls_skinned) return false;
                    if (!anc_prim && !anc_scene && !anc_actor) return true;
                    const void* cur = cls_skinned;
                    for (int hop = 0; cur && hop < 10; ++hop) {
                        if (cur == anc_prim || cur == anc_scene || cur == anc_actor ||
                            EqualsIgnoreCase(refl.GetObjectName(cur), "Object")) {
                            return true;
                        }
                        if (!IsReadable(cur, off + sizeof(void*))) break;
                        const void* nxt = ReadField<const void*>(cur, off);
                        if (nxt == cur) break;
                        cur = nxt;
                    }
                    return false;
                };
                uint32_t cal_super = mprof.ustruct_super;
                bool super_found = verify_super_off(cal_super);
                if (!super_found) {
                    for (uint32_t cand = 0x30u; cand <= 0x78u; cand += 8u) {
                        if (verify_super_off(cand)) {
                            cal_super = cand;
                            super_found = true;
                            break;
                        }
                    }
                }
                if (super_found && cal_super != mprof.ustruct_super) {
                    const uint32_t old_super = mprof.ustruct_super;
                    mprof.ustruct_super = cal_super;
                    // Verify Children / ChildProperties shifted in lockstep (standard UE5 UStruct layout:
                    // SuperStruct (+0x00), Children (+0x08), ChildProperties (+0x10)).
                    void* probe_fn = refl.FindFunction(out_cdos.skinned_mesh_cdo, "ShowMaterialSection", false);
                    if (!probe_fn) probe_fn = refl.FindFunction(out_cdos.skinned_mesh_cdo, "SetMaterial", false);
                    if (!probe_fn) {
                        const uint32_t saved_ch = mprof.ustruct_children;
                        const uint32_t saved_cp = mprof.ustruct_child_properties;
                        mprof.ustruct_children = cal_super + 0x08u;
                        mprof.ustruct_child_properties = cal_super + 0x10u;
                        probe_fn = refl.FindFunction(out_cdos.skinned_mesh_cdo, "ShowMaterialSection", false);
                        if (!probe_fn) probe_fn = refl.FindFunction(out_cdos.skinned_mesh_cdo, "SetMaterial", false);
                        if (!probe_fn) {
                            mprof.ustruct_children = saved_ch;
                            mprof.ustruct_child_properties = saved_cp;
                        }
                    }
                    SpfLogger::Instance().Log(
                        LogLevel::Info, "UE54",
                        "Calibrated UStruct ABI (shifted 0x%X -> 0x%X): SuperStruct=0x%X Children=0x%X ChildProperties=0x%X",
                        old_super, cal_super, mprof.ustruct_super, mprof.ustruct_children, mprof.ustruct_child_properties);
                }
            }
        }

        // Pointer-only (<0.2ms, zero string allocations) capture of the persistent live UGameEngine singleton
        // while GUObjectArray is tiny at startup -> eliminates 488k-object PlayerController scans on EVERY map load!
        if (out_cdos.game_engine_cdo) {
            const void* ge_base_cls = refl.GetObjectClass(out_cdos.game_engine_cdo);
            if (ge_base_cls) {
                constexpr uint32_t kSkipArchetype = 0x00000010u | 0x00000020u | kDeadObjFlags; // CDO | Archetype | Dead
                ue54_internal::InvokeWithSeh([&]() {
                for (int32_t i = 0; i < limit; ++i) {
                    const uint32_t cidx = static_cast<uint32_t>(i) / prof.gobjects_chunk_size;
                    if (num_chunks > 0 && cidx >= static_cast<uint32_t>(num_chunks)) break;
                    const uint8_t* chunk = chunks[cidx];
                    if (!chunk) continue;
                    const uint8_t* item = chunk + static_cast<size_t>(static_cast<uint32_t>(i) % prof.gobjects_chunk_size) * prof.fuobject_item_size;
                    void* obj = ReadField<void*>(item, prof.fuobject_item_object);
                    const uint32_t flags = ReadField<uint32_t>(item, prof.fuobject_item_flags);
                    if (!obj || (flags & prof.garbage_flags_mask) != 0) continue;
                    if (!IsFastHotPtr(obj, prof.uobj_outer + 8)) continue;
                    if ((ReadField<uint32_t>(obj, prof.uobj_flags) & kSkipArchetype) != 0) continue;
                    const void* cur = refl.GetObjectClass(obj);
                    for (int depth = 0; cur && depth < 12 && IsFastHotPtr(cur, mprof.ustruct_super + sizeof(void*)); ++depth) {
                        if (cur == ge_base_cls) {
                            out_cdos.live_game_engine = obj;
                            break;
                        }
                        cur = ReadField<const void*>(cur, mprof.ustruct_super);
                    }
                    if (out_cdos.live_game_engine) break;
                }
                });
            }
        }

        // Collect ALL CDOs deriving from USkinnedMeshComponent so game-custom C++ skeletal mesh subclasses
        // get ProcessEvent + OnRegister + OnUnregister + SetSkinnedAssetAndUpdate hooked ONCE at startup!
        if (out_cdos.skinned_mesh_cdo) {
            const void* sk_base_cls = refl.GetObjectClass(out_cdos.skinned_mesh_cdo);
            if (sk_base_cls) {
                for (void* cdo : all_discovered_cdos) {
                    const void* cls = refl.GetObjectClass(cdo);
                    for (int depth = 0; cls && depth < 32; ++depth) {
                        if (cls == sk_base_cls) {
                            out_cdos.skinned_subclass_cdos.push_back(cdo);
                            break;
                        }
                        if (!IsReadable(cls, mprof.ustruct_super + sizeof(void*))) break;
                        cls = ReadField<const void*>(cls, mprof.ustruct_super);
                    }
                }
            }
        }

        // 3a) Auto-calibrate FField / FProperty ABI directly from live ShowMaterialSection UFunction!
        //     Handles both UE 5.3/5.4 compact 8-byte FFieldVariant (next=0x18, off=0x44) and 16-byte (next=0x20, off=0x4C).
        void* sk_primary = out_cdos.skinned_mesh_cdo ? out_cdos.skinned_mesh_cdo : out_cdos.skeletal_mesh_cdo;
        if (sk_primary) {
            void* show_fn = refl.FindFunction(sk_primary, "ShowMaterialSection", false);
            if (!show_fn && out_cdos.skeletal_mesh_cdo && out_cdos.skeletal_mesh_cdo != sk_primary) {
                show_fn = refl.FindFunction(out_cdos.skeletal_mesh_cdo, "ShowMaterialSection", false);
            }
            if (show_fn && IsReadable(show_fn, mprof.ustruct_child_properties + sizeof(void*))) {
                struct FFieldCand {
                    const char* label;
                    uint32_t next;
                    uint32_t name;
                    uint32_t elem_size;
                    uint32_t flags;
                    uint32_t offset_internal;
                };
                const FFieldCand cands[] = {
                    {"profile",             mprof.ffield_next, mprof.ffield_name, mprof.fprop_element_size, mprof.fprop_flags, mprof.fprop_offset_internal},
                    {"ue54_compact_8b",     0x18u, 0x20u, 0x34u, 0x38u, 0x44u},
                    {"ue50_variant_16b",    0x20u, 0x28u, 0x3Cu, 0x40u, 0x4Cu},
                    {"ue54_compact_12b_fn", 0x18u, 0x20u, 0x3Cu, 0x40u, 0x4Cu},
                    {"ue50_16b_12b_fn",     0x20u, 0x28u, 0x44u, 0x48u, 0x54u},
                };
                const void* head = ReadField<const void*>(show_fn, mprof.ustruct_child_properties);
                for (const auto& c : cands) {
                    const size_t min_bytes = static_cast<size_t>(std::max(c.offset_internal + 4u, c.flags + 8u));
                    const void* f = head;
                    bool saw_mat_or_sec = false;
                    bool saw_show = false;
                    bool layout_ok = true;
                    for (int guard = 0; f && guard < 16; ++guard) {
                        if (!IsReadable(f, min_bytes)) {
                            layout_ok = false;
                            break;
                        }
                        const UeFName fn = ReadField<UeFName>(f, c.name);
                        const std::string pname = refl.ResolveFName(fn);
                        const int32_t esz = ReadField<int32_t>(f, c.elem_size);
                        const uint64_t pflags = ReadField<uint64_t>(f, c.flags);
                        const uint32_t poff = ReadField<uint32_t>(f, c.offset_internal);
                        if ((pflags & 0x80ULL) != 0 && poff <= 64u) {
                            if ((EqualsIgnoreCase(pname, "MaterialID") || EqualsIgnoreCase(pname, "SectionIndex")) && esz == 4) {
                                saw_mat_or_sec = true;
                            } else if ((EqualsIgnoreCase(pname, "bShow") || EqualsIgnoreCase(pname, "Show")) && esz == 1) {
                                saw_show = true;
                            }
                        }
                        f = ReadField<const void*>(f, c.next);
                    }
                    if (layout_ok && saw_mat_or_sec && saw_show) {
                        mprof.ffield_next = c.next;
                        mprof.ffield_name = c.name;
                        mprof.fprop_element_size = c.elem_size;
                        mprof.fprop_flags = c.flags;
                        mprof.fprop_offset_internal = c.offset_internal;
                        SpfLogger::Instance().Log(
                            LogLevel::Info, "UE54",
                            "Calibrated FField/FProperty ABI [%s] via ShowMaterialSection: next=0x%X name=0x%X elem=0x%X flags=0x%X off=0x%X",
                            c.label, c.next, c.name, c.elem_size, c.flags, c.offset_internal);
                        break;
                    }
                }
            }
        }

        // 3a-2) Auto-calibrate UFunction::Func (FNativeFuncPtr) offset across live native UFunctions!
        //       Handles WITH_LIVE_CODING / UE_BLUEPRINT_EVENTGRAPH_FASTCALLS / custom UFunction fields automatically.
        {
            std::vector<void*> native_probes;
            auto add_probe = [&](void* cdo, std::string_view fn_name) {
                if (!cdo) return;
                void* ufn = refl.FindFunction(cdo, fn_name, false);
                if (ufn) native_probes.push_back(ufn);
            };
            add_probe(sk_primary, "ShowMaterialSection");
            add_probe(sk_primary, "SetMaterial");
            add_probe(sk_primary, "GetMaterial");
            add_probe(out_cdos.actor_comp_cdo, "Activate");
            add_probe(out_cdos.skeletal_mesh_cdo, "SetMorphTarget");

            if (native_probes.size() >= 3) {
                const uint32_t cand_offs[] = {
                    mprof.ufunc_native_ptr, 0xD8u, 0xE0u, 0xC8u, 0xD0u, 0xE8u, 0xC0u, 0xF0u, 0xF8u
                };
                for (size_t ci = 0; ci < sizeof(cand_offs) / sizeof(cand_offs[0]); ++ci) {
                    const uint32_t off = cand_offs[ci];
                    bool dup = false;
                    for (size_t pj = 0; pj < ci; ++pj) {
                        if (cand_offs[pj] == off) { dup = true; break; }
                    }
                    if (dup) continue;

                    std::vector<const void*> ptrs;
                    bool all_exec = true;
                    for (void* ufn : native_probes) {
                        if (!IsReadable(ufn, off + sizeof(void*))) {
                            all_exec = false;
                            break;
                        }
                        const void* p = ReadField<const void*>(ufn, off);
                        if (!IsExecutableCodePtr(p)) {
                            all_exec = false;
                            break;
                        }
                        if (syms.module_base != 0 && syms.image_size != 0) {
                            const uintptr_t pa = reinterpret_cast<uintptr_t>(p);
                            if (pa < syms.module_base || pa >= syms.module_base + syms.image_size) {
                                all_exec = false;
                                break;
                            }
                        }
                        ptrs.push_back(p);
                    }
                    if (!all_exec) continue;

                    int distinct = 0;
                    for (size_t a = 0; a < ptrs.size(); ++a) {
                        bool seen = false;
                        for (size_t b = 0; b < a; ++b) {
                            if (ptrs[a] == ptrs[b]) { seen = true; break; }
                        }
                        if (!seen) ++distinct;
                    }
                    if (distinct >= 3) {
                        mprof.ufunc_native_ptr = off;
                        SpfLogger::Instance().Log(
                            LogLevel::Info, "UE54",
                            "Calibrated UFunction::Func offset=0x%X (probes=%zu distinct=%d first=0x%p)",
                            off, native_probes.size(), distinct, ptrs.front());
                        break;
                    }
                }
            }
        }

        // 3b) Dynamic FProperty offset reflection (ZERO hardcoded upper-layer offsets!)
        uint32_t dyn_off = 0;
        if (sk_primary) {
            if (refl.FindPropertyOffset(sk_primary, "SkinnedAsset", dyn_off) ||
                refl.FindPropertyOffset(sk_primary, "SkeletalMesh", dyn_off) ||
                (out_cdos.skeletal_mesh_cdo &&
                 (refl.FindPropertyOffset(out_cdos.skeletal_mesh_cdo, "SkinnedAsset", dyn_off) ||
                  refl.FindPropertyOffset(out_cdos.skeletal_mesh_cdo, "SkeletalMesh", dyn_off)))) {
                mprof.skinned_mesh_asset = dyn_off;
            }
        }
        if (out_cdos.user_widget_cdo && refl.FindPropertyOffset(out_cdos.user_widget_cdo, "WidgetTree", dyn_off)) {
            mprof.user_widget_tree = dyn_off;
        }
        if (out_cdos.widget_tree_cdo && refl.FindPropertyOffset(out_cdos.widget_tree_cdo, "AllWidgets", dyn_off)) {
            mprof.widget_tree_all_widgets = dyn_off;
        }
        if (out_cdos.game_engine_cdo && refl.FindPropertyOffset(out_cdos.game_engine_cdo, "GameViewport", dyn_off)) {
            mprof.engine_game_viewport = dyn_off;
        }
        // 3b-2) Auto-calibrate UClass::ClassDefaultObject offset ONCE from >=2 discovered CDOs!
        //       Enables 1-instruction O(1) CDO lookup in FindExistingNativePhysicsNodes (0 GUObjectArray scans!).
        {
            std::vector<std::pair<const void*, void*>> cls_cdo_pairs;
            auto try_add_pair = [&](void* cdo) {
                if (!cdo || cls_cdo_pairs.size() >= 4) return;
                const void* cls = refl.GetObjectClass(cdo);
                if (!cls) return;
                for (const auto& kv : cls_cdo_pairs) {
                    if (kv.first == cls) return;
                }
                cls_cdo_pairs.emplace_back(cls, cdo);
            };
            try_add_pair(out_cdos.skinned_mesh_cdo);
            try_add_pair(out_cdos.skeletal_mesh_cdo);
            try_add_pair(out_cdos.button_cdo);
            try_add_pair(out_cdos.actor_comp_cdo);
            for (void* cdo : all_discovered_cdos) {
                if (cls_cdo_pairs.size() >= 4) break;
                try_add_pair(cdo);
            }
            if (cls_cdo_pairs.size() >= 2) {
                for (uint32_t off = 0x80u; off <= 0x240u; off += 8u) {
                    bool all_match = true;
                    for (const auto& [cls, cdo] : cls_cdo_pairs) {
                        if (!IsReadable(cls, off + sizeof(void*)) || ReadField<void*>(cls, off) != cdo) {
                            all_match = false;
                            break;
                        }
                    }
                    if (all_match) {
                        mprof.uclass_cdo = off;
                        break;
                    }
                }
            }
        }
        SpfLogger::Instance().Log(
            LogLevel::Info, "UE54",
            "Reflected FProperty offsets: SkinnedAsset=0x%X WidgetTree=0x%X AllWidgets=0x%X GameViewport=0x%X ClassDefaultObject=0x%X",
            mprof.skinned_mesh_asset, mprof.user_widget_tree,
            mprof.widget_tree_all_widgets, mprof.engine_game_viewport,
            mprof.uclass_cdo == UINT32_MAX ? 0u : mprof.uclass_cdo);

        // 3c) Auto-calibrate & resolve UObject::ProcessEvent from shared CDO vtable slots [50..100]!
        if (!syms.process_event) {
            void* sample_a = out_cdos.skinned_mesh_cdo
                                 ? out_cdos.skinned_mesh_cdo
                                 : (out_cdos.skeletal_mesh_cdo ? out_cdos.skeletal_mesh_cdo : out_cdos.bfl_spf_api_cdo);
            void* sample_b = out_cdos.button_cdo
                                 ? out_cdos.button_cdo
                                 : (out_cdos.widget_bp_lib_cdo ? out_cdos.widget_bp_lib_cdo : out_cdos.user_widget_cdo);
            if (sample_a) {
                void** vt_a = ReadField<void**>(sample_a, prof.uobj_vtable);
                void** vt_b = sample_b ? ReadField<void**>(sample_b, prof.uobj_vtable) : nullptr;
                auto has_u32_bytes = [](const uint8_t* p, size_t n, uint32_t v) {
                    if (n < 4) return false;
                    uint8_t b[4];
                    std::memcpy(b, &v, 4);
                    for (size_t k = 0; k + 4 <= n; ++k) {
                        if (p[k] == b[0] && p[k + 1] == b[1] && p[k + 2] == b[2] && p[k + 3] == b[3]) return true;
                    }
                    return false;
                };

                uint32_t best_idx = prof.vtable_process_event;
                int best_score = 0;
                if (vt_a && vt_b && vt_a != vt_b) {
                    auto score_pe_body = [&](const uint8_t* p) -> int {
                        if (!p || !IsReadable(p, 64)) return 0;
                        if (p[0] == 0xC3 || p[0] == 0xCC) return 0;
                        const size_t scan_len = IsReadable(p, 1024) ? 1024 : (IsReadable(p, 384) ? 384 : 64);
                        const bool has_flags_off =
                            has_u32_bytes(p, scan_len, mprof.ufunc_flags) ||
                            has_u32_bytes(p, scan_len, mprof.ufunc_flags + 1u);
                        if (!has_flags_off) return 0;
                        int sc = 2;
                        if (has_u32_bytes(p, scan_len, mprof.ufunc_parms_size)) ++sc;
                        if (has_u32_bytes(p, scan_len, 0xC0u)) ++sc;
                        if (has_u32_bytes(p, scan_len, mprof.ufunc_native_ptr)) ++sc;
                        if (has_u32_bytes(p, scan_len, 0x00000400u)) ++sc;
                        if (has_u32_bytes(p, scan_len, 0x00400000u)) ++sc;
                        return sc;
                    };
                    for (uint32_t idx = 50; idx <= 100; ++idx) {
                        if (!IsReadable(&vt_a[idx], sizeof(void*)) || !IsReadable(&vt_b[idx], sizeof(void*))) break;
                        if (vt_a[idx] == nullptr || vt_a[idx] != vt_b[idx]) continue;
                        const auto* raw_code = static_cast<const uint8_t*>(vt_a[idx]);
                        if (!IsReadable(raw_code, 64)) continue;
                        // Score BOTH raw_code (survives UE4SS/PolyHook/MinHook E9/FF25 inline detours at byte 0!)
                        // AND any leading E9 thunk target (incremental link / LTCG thunks)!
                        int score = score_pe_body(raw_code);
                        if (raw_code[0] == 0xE9) {
                            int32_t rel = 0;
                            std::memcpy(&rel, raw_code + 1, 4);
                            const auto* target = raw_code + 5 + rel;
                            score = std::max(score, score_pe_body(target));
                        }
                        if (score == 0) continue;
                        if (score > best_score || (score == best_score && idx == prof.vtable_process_event)) {
                            best_score = score;
                            best_idx = idx;
                        }
                    }
                }
                if (best_score >= 3) {
                    mprof.vtable_process_event = best_idx;
                    syms.process_event = reinterpret_cast<UeProcessEventFn>(vt_a[best_idx]);
                    SpfLogger::Instance().Log(
                        LogLevel::Info, "UE54",
                        "Calibrated UObject::ProcessEvent at vtable[%u] = 0x%p (RVA=0x%llX score=%d)",
                        best_idx, reinterpret_cast<void*>(syms.process_event),
                        syms.module_base
                            ? static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(syms.process_event) - syms.module_base)
                            : 0ULL,
                        best_score);
                } else if (vt_a && IsReadable(&vt_a[prof.vtable_process_event], sizeof(void*))) {
                    syms.process_event = reinterpret_cast<UeProcessEventFn>(vt_a[prof.vtable_process_event]);
                }
            }
        }

        // 3d) Auto-calibrate UE 5.4 native lifecycle vtable slots (ZERO hardcoded offsets!):
        //     - SetSkinnedAssetAndUpdate / SetSkeletalMesh: decoded via unified DecodeVCallSlotFromUFunc (DecodeX64Insn)
        //     - OnRegister / OnUnregister: uniquely matched via UE 5.4's 5-slot consecutive vtable fingerprint
        {
            auto read_cb = [this](const void* p, size_t n) { return this->IsReadable(p, n); };
            auto follow_jmp = [&](const void* fn_ptr) -> const uint8_t* {
                return FollowLeadingJmps(fn_ptr, read_cb);
            };
            auto is_empty_void_stub = [&](const void* fn_ptr) -> bool {
                const uint8_t* p = follow_jmp(fn_ptr);
                if (!p) return false;
                return p[0] == 0xC3 || (p[0] == 0xF3 && p[1] == 0xC3) ||
                       (p[0] == 0xC2 && p[1] == 0x00 && p[2] == 0x00);
            };
            auto is_returns_false_stub = [&](const void* fn_ptr) -> bool {
                const uint8_t* p = follow_jmp(fn_ptr);
                if (!p) return false;
                if ((p[0] == 0x32 || p[0] == 0x33 || p[0] == 0x31) && p[1] == 0xC0 &&
                    (p[2] == 0xC3 || (p[2] == 0xF3 && p[3] == 0xC3))) {
                    return true; // xor al/eax, al/eax; ret
                }
                if (p[0] == 0x48 && (p[1] == 0x33 || p[1] == 0x31) && p[2] == 0xC0 &&
                    (p[3] == 0xC3 || (p[3] == 0xF3 && p[4] == 0xC3))) {
                    return true; // xor rax, rax; ret
                }
                if (p[0] == 0xB0 && p[1] == 0x00 && (p[2] == 0xC3 || (p[2] == 0xF3 && p[3] == 0xC3))) {
                    return true; // mov al, 0; ret
                }
                if (p[0] == 0xB8 && p[1] == 0x00 && p[2] == 0x00 && p[3] == 0x00 && p[4] == 0x00 &&
                    (p[5] == 0xC3 || (p[5] == 0xF3 && p[6] == 0xC3))) {
                    return true; // mov eax, 0; ret
                }
                return false;
            };
            auto is_returns_true_stub = [&](const void* fn_ptr) -> bool {
                const uint8_t* p = follow_jmp(fn_ptr);
                if (!p) return false;
                if (p[0] == 0xB0 && p[1] == 0x01 && (p[2] == 0xC3 || (p[2] == 0xF3 && p[3] == 0xC3))) {
                    return true; // mov al, 1; ret
                }
                if (p[0] == 0xB8 && p[1] == 0x01 && p[2] == 0x00 && p[3] == 0x00 && p[4] == 0x00 &&
                    (p[5] == 0xC3 || (p[5] == 0xF3 && p[6] == 0xC3))) {
                    return true; // mov eax, 1; ret
                }
                return false;
            };
            auto decode_vcall_from_ufunc = [&](void* cdo, std::string_view fn_name, uint32_t min_idx, uint32_t max_idx,
                                               const std::function<bool(uint32_t)>& valid_fn) -> uint32_t {
                return DecodeVCallSlotFromUFunc(refl, cdo, fn_name, min_idx, max_idx, valid_fn, read_cb);
            };

            void** vt_actor = out_cdos.actor_comp_cdo ? ReadField<void**>(out_cdos.actor_comp_cdo, prof.uobj_vtable) : nullptr;
            void** vt_scene = out_cdos.scene_comp_cdo ? ReadField<void**>(out_cdos.scene_comp_cdo, prof.uobj_vtable) : nullptr;
            void** vt_prim = out_cdos.primitive_comp_cdo ? ReadField<void**>(out_cdos.primitive_comp_cdo, prof.uobj_vtable) : nullptr;
            void** vt_skinned = out_cdos.skinned_mesh_cdo ? ReadField<void**>(out_cdos.skinned_mesh_cdo, prof.uobj_vtable) : nullptr;
            void** vt_skeletal = out_cdos.skeletal_mesh_cdo ? ReadField<void**>(out_cdos.skeletal_mesh_cdo, prof.uobj_vtable) : nullptr;
            void** vt_post_ref = out_cdos.widget_bp_lib_cdo
                                     ? ReadField<void**>(out_cdos.widget_bp_lib_cdo, prof.uobj_vtable)
                                     : (out_cdos.kismet_sys_lib_cdo
                                            ? ReadField<void**>(out_cdos.kismet_sys_lib_cdo, prof.uobj_vtable)
                                            : (out_cdos.button_cdo ? ReadField<void**>(out_cdos.button_cdo, prof.uobj_vtable) : nullptr));

            // (0) Auto-calibrate UObject::PostLoad vtable slot via UE 5.4's 4-slot fingerprint:
            //     [idx-2]=ResolveSubobject (ret false), [idx-1]=IsReadyForAsyncPostLoad (ret true),
            //     [idx]=PostLoad (non-empty & distinct across CDOs), [idx+3]=IsReadyForFinishDestroy (ret true).
            {
                void** vt_post_a = vt_skinned ? vt_skinned : vt_skeletal;
                if (vt_post_a && vt_post_ref && vt_post_a != vt_post_ref) {
                    uint32_t matched_pl = UINT32_MAX;
                    int match_cnt = 0;
                    const uint32_t max_pl = std::min<uint32_t>(45u, mprof.vtable_process_event > 4u ? mprof.vtable_process_event - 4u : 45u);
                    for (uint32_t idx = 10u; idx <= max_pl; ++idx) {
                        if (!IsReadable(&vt_post_a[idx - 2u], 6u * sizeof(void*)) ||
                            !IsReadable(&vt_post_ref[idx - 2u], 6u * sizeof(void*))) {
                            break;
                        }
                        if (!is_returns_false_stub(vt_post_a[idx - 2u]) ||
                            !is_returns_false_stub(vt_post_ref[idx - 2u])) {
                            continue;
                        }
                        if (!is_returns_true_stub(vt_post_a[idx - 1u]) ||
                            !is_returns_true_stub(vt_post_ref[idx - 1u])) {
                            continue;
                        }
                        if (!vt_post_a[idx] || !vt_post_ref[idx] || vt_post_a[idx] == vt_post_ref[idx] ||
                            is_empty_void_stub(vt_post_a[idx])) {
                            continue;
                        }
                        if (!is_returns_true_stub(vt_post_ref[idx + 3u])) {
                            continue;
                        }
                        matched_pl = idx;
                        ++match_cnt;
                    }
                    if (match_cnt == 1 && matched_pl != UINT32_MAX) {
                        mprof.vtable_post_load = matched_pl;
                        SpfLogger::Instance().Log(
                            LogLevel::Info, "UE54",
                            "Calibrated UObject::PostLoad at vtable[%u]",
                            matched_pl);
                    }
                }
            }

            // (1) SetSkinnedAssetAndUpdate & SetSkeletalMesh vtable indices
            //     In UE 5.4, USkeletalMeshComponent::SetSkinnedAssetAndUpdate calls SetSkeletalMesh, while
            //     USkeletalMeshComponent::SetSkeletalMesh calls Super::SetSkinnedAssetAndUpdate NON-VIRTUALLY!
            //     So hooking BOTH guarantees catching C++ calls to Comp->SetSkeletalMesh(Mesh) AND SetSkinnedAssetAndUpdate!
            if (vt_skinned && vt_skeletal && vt_skinned != vt_skeletal) {
                auto valid_set_skinned = [&](uint32_t idx) -> bool {
                    if (!IsReadable(&vt_skinned[idx], sizeof(void*)) || !IsReadable(&vt_skeletal[idx], sizeof(void*))) {
                        return false;
                    }
                    const void* f1 = vt_skinned[idx];
                    const void* f2 = vt_skeletal[idx];
                    return f1 != nullptr && f2 != nullptr && f1 != f2 &&
                           IsReadable(f1, 4) && IsReadable(f2, 4) &&
                           !is_empty_void_stub(f1) && !is_empty_void_stub(f2);
                };
                uint32_t s_idx = decode_vcall_from_ufunc(
                    out_cdos.skinned_mesh_cdo, "SetSkinnedAssetAndUpdate", 60u, 520u, valid_set_skinned);
                if (s_idx == UINT32_MAX) {
                    s_idx = decode_vcall_from_ufunc(
                        out_cdos.skeletal_mesh_cdo, "SetSkinnedAssetAndUpdate", 60u, 520u, valid_set_skinned);
                }
                out_cdos.vtable_set_skinned_asset_and_update = s_idx;

                const uint32_t sk_idx = DecodeSetSkeletalMeshSlot(
                    refl, out_cdos.skeletal_mesh_cdo, vt_skinned, vt_skeletal, s_idx, valid_set_skinned, read_cb);
                if (sk_idx != UINT32_MAX && sk_idx != s_idx) {
                    out_cdos.vtable_set_skeletal_mesh = sk_idx;
                }
            }

            // (2) OnRegister / OnUnregister via 5-CDO UE 5.4 lockstep fingerprint anchored to Activate()
            uint32_t act_anchor = UINT32_MAX;
            if (vt_actor && vt_skinned && vt_skeletal) {
                act_anchor = decode_vcall_from_ufunc(
                    out_cdos.actor_comp_cdo, "Activate", mprof.vtable_process_event + 1u, mprof.vtable_process_event + 100u,
                    [&](uint32_t idx) {
                        return IsReadable(&vt_actor[idx], sizeof(void*)) && vt_actor[idx] != nullptr &&
                               IsReadable(vt_actor[idx], 4);
                    });
                const uint32_t scan_begin = (act_anchor != UINT32_MAX) ? (act_anchor + 1u) : (mprof.vtable_process_event + 1u);
                const uint32_t scan_end = (act_anchor != UINT32_MAX) ? (act_anchor + 80u) : (mprof.vtable_process_event + 240u);

                auto try_on_reg_pattern = [&](uint32_t gap, bool require_precache_override) -> uint32_t {
                    uint32_t matched_k = UINT32_MAX;
                    int match_count = 0;
                    const size_t need_slots = static_cast<size_t>(gap) + 2u;
                    for (uint32_t k = scan_begin; k <= scan_end; ++k) {
                        if (!IsReadable(&vt_actor[k], need_slots * sizeof(void*)) ||
                            !IsReadable(&vt_skinned[k], need_slots * sizeof(void*)) ||
                            !IsReadable(&vt_skeletal[k], need_slots * sizeof(void*))) {
                            break;
                        }
                        if (vt_scene && !IsReadable(&vt_scene[k], need_slots * sizeof(void*))) break;
                        if (vt_prim && !IsReadable(&vt_prim[k], need_slots * sizeof(void*))) break;

                        // Slot k+gap: ShouldCreateRenderState (false in ActorComponent -> true in SceneComponent/SkinnedMeshComponent)
                        if (!is_returns_false_stub(vt_actor[k + gap]) || !is_returns_true_stub(vt_skinned[k + gap])) continue;
                        if (vt_scene && (!is_returns_true_stub(vt_scene[k + gap]) || vt_scene[k + gap] != vt_skinned[k + gap])) {
                            continue;
                        }
                        // Slot k+2 (when gap==3): PrecachePSOs (empty ret in ActorComponent; allow ICF-folded empty in Shipping on fallback pass!)
                        if (gap == 3u) {
                            if (!is_empty_void_stub(vt_actor[k + 2])) continue;
                            if (require_precache_override &&
                                (vt_skinned[k + 2] == vt_actor[k + 2] || is_empty_void_stub(vt_skinned[k + 2]))) {
                                continue;
                            }
                        }
                        // Slot k: OnRegister (overridden in Actor -> Scene -> Skinned -> Skeletal)
                        if (!vt_actor[k] || !vt_skinned[k] || !vt_skeletal[k] ||
                            vt_actor[k] == vt_skinned[k] || vt_skinned[k] == vt_skeletal[k]) {
                            continue;
                        }
                        if (vt_scene && (vt_actor[k] == vt_scene[k] || vt_scene[k] == vt_skinned[k])) {
                            continue;
                        }
                        // Slot k+1: OnUnregister (overridden in Actor -> Scene -> Skinned -> Skeletal)
                        if (!vt_actor[k + 1] || !vt_skinned[k + 1] || !vt_skeletal[k + 1] ||
                            vt_actor[k + 1] == vt_skinned[k + 1] || vt_skinned[k + 1] == vt_skeletal[k + 1]) {
                            continue;
                        }
                        if (vt_scene && (vt_actor[k + 1] == vt_scene[k + 1] || vt_scene[k + 1] == vt_skinned[k + 1])) {
                            continue;
                        }
                        // Slot k+gap+1: CreateRenderState_Concurrent (overridden in PrimitiveComponent -> SkinnedMeshComponent)
                        if (!vt_actor[k + gap + 1] || !vt_skinned[k + gap + 1] ||
                            vt_actor[k + gap + 1] == vt_skinned[k + gap + 1]) {
                            continue;
                        }
                        if (vt_prim && vt_prim[k + gap + 1] == vt_skinned[k + gap + 1]) {
                            continue;
                        }
                        matched_k = k;
                        ++match_count;
                    }
                    return (match_count == 1) ? matched_k : UINT32_MAX;
                };

                uint32_t matched_k = try_on_reg_pattern(3u, true);
                if (matched_k == UINT32_MAX) matched_k = try_on_reg_pattern(3u, false);
                if (matched_k == UINT32_MAX) matched_k = try_on_reg_pattern(2u, false);
                if (matched_k != UINT32_MAX) {
                    out_cdos.vtable_on_register = matched_k;
                    out_cdos.vtable_on_unregister = matched_k + 1u;
                } else {
                    // Concise diagnostic so a single live log reveals exact vtable layout if customized
                    std::string ft_slots;
                    for (uint32_t k = scan_begin; k <= scan_end; ++k) {
                        if (!IsReadable(&vt_actor[k], sizeof(void*)) || !IsReadable(&vt_skinned[k], sizeof(void*))) break;
                        if (is_returns_false_stub(vt_actor[k]) && is_returns_true_stub(vt_skinned[k])) {
                            if (!ft_slots.empty()) ft_slots += ",";
                            ft_slots += std::to_string(k);
                        }
                    }
                    SpfLogger::Instance().Log(
                        LogLevel::Info, "UE54",
                        "Lifecycle diag: false->true slots=[%s] scene=%d prim=%d",
                        ft_slots.empty() ? "none" : ft_slots.c_str(),
                        vt_scene ? 1 : 0, vt_prim ? 1 : 0);
                }
            }

            SpfLogger::Instance().Log(
                LogLevel::Info, "UE54",
                "Calibrated lifecycle vtable slots: OnRegister=%d OnUnregister=%d SetSkinnedAssetAndUpdate=%d (activate_anchor=%d skinned_subclasses=%zu)",
                out_cdos.vtable_on_register == UINT32_MAX ? -1 : static_cast<int>(out_cdos.vtable_on_register),
                out_cdos.vtable_on_unregister == UINT32_MAX ? -1 : static_cast<int>(out_cdos.vtable_on_unregister),
                out_cdos.vtable_set_skinned_asset_and_update == UINT32_MAX ? -1 : static_cast<int>(out_cdos.vtable_set_skinned_asset_and_update),
                act_anchor == UINT32_MAX ? -1 : static_cast<int>(act_anchor),
                out_cdos.skinned_subclass_cdos.size());
            if (act_anchor == UINT32_MAX || out_cdos.vtable_set_skinned_asset_and_update == UINT32_MAX) {
                auto fn_head_hex = [&](void* cdo, std::string_view fn_name) -> std::string {
                    if (!cdo) return "(no-cdo)";
                    void* ufn = refl.FindFunction(cdo, fn_name, false);
                    if (!ufn || !IsReadable(ufn, mprof.ufunc_native_ptr + sizeof(void*))) return "(no-ufn)";
                    const uint8_t* c = follow_jmp(ReadField<const void*>(ufn, mprof.ufunc_native_ptr));
                    return (c && IsReadable(c, 24)) ? FormatHexBytes(c, 24) : "(unreadable)";
                };
                SpfLogger::Instance().Log(
                    LogLevel::Info, "UE54",
                    "VCall diag: func_off=0x%X execActivate=[%s] execSetSkinned=[%s]",
                    mprof.ufunc_native_ptr,
                    fn_head_hex(out_cdos.actor_comp_cdo, "Activate").c_str(),
                    fn_head_hex(out_cdos.skinned_mesh_cdo, "SetSkinnedAssetAndUpdate").c_str());
            }

            CalibrateBlueprintVm(refl, out_cdos, all_discovered_cdos);
        }
    }

    rep.process_event_resolved = (syms.process_event != nullptr);
    rep.detail = rep.process_event_resolved ? "OK" : "GNames/GObjects verified; ProcessEvent not yet resolved";
    bridge.RefreshReadyFlag();
    SpfLogger::Instance().Log(
        LogLevel::Info, "UE54",
        "VerifyAndDiscover: gnames=%d gobjects=%d(n=%d) cdos=%zu process_event=%d (%s)",
        rep.gnames_valid ? 1 : 0, rep.gobjects_valid ? 1 : 0, rep.gobjects_count,
        rep.discovered_target_cdos, rep.process_event_resolved ? 1 : 0, rep.detail.c_str());
    return rep;
}

void SpfUe54ClassVTableHooker::CalibrateBlueprintVm(
    const Ue54ReflectionReader& refl,
    Ue54DiscoveredCdos& out_cdos,
    const std::vector<void*>& candidates) const {
    const auto& syms = refl.Symbols();
    const auto& mprof = refl.Profile();
    void* sk_primary = out_cdos.skinned_mesh_cdo ? out_cdos.skinned_mesh_cdo : out_cdos.skeletal_mesh_cdo;
    auto read_cb = [this](const void* p, size_t n) { return IsReadable(p, n); };
    auto follow_jmp = [&](const void* fn) { return FollowLeadingJmps(fn, read_cb); };
    // Auto-calibrate UE 5.4 Blueprint VM FFrame::Step / GNatives[256] directly from native exec* thunks
    //     so UFunction::Func hooks intercept 100% of Blueprint-to-C++ calls (which bypass UObject::ProcessEvent!).
    //     Always validate computed code/table pointers with real OS DefaultIsReadable() (VirtualQuery) so
    //     synthetic test memory ops can never dereference unmapped RIP-relative targets!
    auto is_valid_gnatives = [&](uintptr_t tbl_addr) -> bool {
        if (tbl_addr == 0 || (tbl_addr & 7u) != 0) return false;
        if (!DefaultIsReadable(reinterpret_cast<const void*>(tbl_addr), 256u * sizeof(void*))) return false;
        const auto* tbl = reinterpret_cast<const uintptr_t*>(tbl_addr);
        static constexpr uint8_t kProbeOps[] = {0x00, 0x01, 0x16, 0x1D, 0x1E, 0x25, 0x26, 0x27, 0x28, 0x2A};
        if (tbl[0x25] == tbl[0x26] || tbl[0x27] == tbl[0x28]) return false;
        uintptr_t uniq[10]{};
        int uniq_cnt = 0;
        for (uint8_t op : kProbeOps) {
            const uintptr_t fn = tbl[op];
            if (fn == 0) return false;
            if (syms.module_base != 0 && syms.image_size != 0 &&
                (fn < syms.module_base || fn >= syms.module_base + syms.image_size)) {
                return false;
            }
            if (!DefaultIsReadable(reinterpret_cast<const void*>(fn), 4)) return false;
            if (syms.module_base != 0 && !IsExecutableCodePtr(reinterpret_cast<const void*>(fn))) return false;
            bool seen = false;
            for (int u = 0; u < uniq_cnt; ++u) if (uniq[u] == fn) { seen = true; break; }
            if (!seen) uniq[uniq_cnt++] = fn;
        }
        return uniq_cnt >= 7;
    };
    auto scan_lea_gnatives_in_code = [&](const uint8_t* code, size_t max_len) -> uintptr_t {
        if (!code) return 0;
        const size_t len = DefaultIsReadable(code, max_len) ? max_len
                         : (DefaultIsReadable(code, 256) ? 256
                         : (DefaultIsReadable(code, 64) ? 64
                         : (DefaultIsReadable(code, 8) ? 8 : 0)));
        for (size_t i = 0; i + 7 <= len; ++i) {
            if (i > 32 && code[i] == 0xCC && code[i + 1] == 0xCC) break;
            if ((code[i] == 0x48 || code[i] == 0x4C) && code[i + 1] == 0x8D && (code[i + 2] & 0xC7u) == 0x05u) {
                int32_t disp = 0;
                std::memcpy(&disp, code + i + 3, 4);
                const uintptr_t cand = reinterpret_cast<uintptr_t>(code + i + 7 + disp);
                if (is_valid_gnatives(cand)) return cand;
            }
        }
        return 0;
    };
    auto collect_e8_calls_in_code = [&](const uint8_t* code, size_t max_len) -> std::unordered_map<uintptr_t, int> {
        std::unordered_map<uintptr_t, int> counts;
        if (!code) return counts;
        const size_t len = DefaultIsReadable(code, max_len) ? max_len
                         : (DefaultIsReadable(code, 256) ? 256
                         : (DefaultIsReadable(code, 96) ? 96 : 0));
        int total_calls = 0;
        for (size_t i = 0; i + 5 <= len; ++i) {
            if (total_calls >= 2 && code[i] == 0xCC && code[i + 1] == 0xCC) break;
            if (i > 16 && i + 4 <= len && code[i] == 0xCC && code[i + 1] == 0xCC &&
                code[i + 2] == 0xCC && code[i + 3] == 0xCC) {
                break;
            }
            if (code[i] != 0xE8) continue;
            int32_t rel = 0;
            std::memcpy(&rel, code + i + 1, 4);
            const uintptr_t target = reinterpret_cast<uintptr_t>(code + i + 5 + rel);
            if (syms.module_base != 0 && syms.image_size != 0 &&
                (target < syms.module_base || target >= syms.module_base + syms.image_size)) {
                continue;
            }
            if (!DefaultIsReadable(reinterpret_cast<const void*>(target), 16)) continue;
            if (syms.module_base != 0 && !IsExecutableCodePtr(reinterpret_cast<const void*>(target))) continue;
            ++counts[target];
            ++total_calls;
        }
        return counts;
    };
    auto looks_like_fframe_step = [&](uintptr_t addr, uintptr_t* out_gn) -> bool {
        const uint8_t* p = follow_jmp(reinterpret_cast<const void*>(addr));
        if (!p || !DefaultIsReadable(p, 16)) return false;
        const size_t len = DefaultIsReadable(p, 128) ? 128 : (DefaultIsReadable(p, 48) ? 48 : 16);
        // FFrame::Step MUST reference a validated GNatives[256] table via RIP-relative LEA
        // AND access [reg + 0x20] (FFrame::Code) — zero false positives on ordinary C++ functions!
        const uintptr_t gn = scan_lea_gnatives_in_code(p, len);
        if (gn == 0) return false;
        bool has_code_20 = false;
        for (size_t i = 0; i + 4 <= len; ++i) {
            if (i > 12 && p[i] == 0xCC && p[i + 1] == 0xCC) break;
            if ((p[i] == 0x48 || p[i] == 0x4C || p[i] == 0x49 || p[i] == 0x4D) &&
                (p[i + 1] == 0x8B || p[i + 1] == 0x89) &&
                ((p[i + 2] & 0xC0u) == 0x40u) && p[i + 3] == 0x20u) {
                has_code_20 = true;
                break;
            }
        }
        if (!has_code_20) return false;
        if (out_gn) *out_gn = gn;
        return true;
    };

    // Dynamically harvest up to 24 already-decrypted native UFunction exec* thunks directly from live CDOs
    // (ZERO hardcoded probe function list — automatically finds whichever .text pages are already decrypted!)
    std::vector<const uint8_t*> readable_exec_codes;
    std::unordered_set<const uint8_t*> seen_exec_codes;
    constexpr uint32_t kUFieldNextOffset = 0x28;
    auto harvest_cdo_native_ufuncs = [&](void* cdo) {
        if (!cdo || readable_exec_codes.size() >= 24) return;
        const void* cls = refl.GetObjectClass(cdo);
        if (!cls || !IsReadable(cls, mprof.ustruct_children + sizeof(void*))) return;
        void* child = ReadField<void*>(cls, mprof.ustruct_children);
        for (int guard = 0; child && guard < 128 && readable_exec_codes.size() < 24; ++guard) {
            if (!IsReadable(child, mprof.ufunc_native_ptr + sizeof(void*))) break;
            const uint32_t fflags = ReadField<uint32_t>(child, mprof.ufunc_flags);
            const uint8_t nparms = ReadField<uint8_t>(child, mprof.ufunc_num_parms);
            const void* raw_fn = GetOriginalUFuncExecPtr(child, refl);
            // In real UE5 (syms.module_base != 0) require FUNC_Native (0x400) + >=2 params + executable page;
            // in unit tests (module_base == 0) allow synthetic thunks in .data!
            const bool flags_ok = (syms.module_base == 0) || ((fflags & 0x00000400u) != 0 && nparms >= 2u);
            if (flags_ok && raw_fn && DefaultIsReadable(raw_fn, 8)) {
                const uint8_t* code = follow_jmp(raw_fn);
                if (code && DefaultIsReadable(code, 8) &&
                    (syms.module_base == 0 || IsExecutableCodePtr(code)) &&
                    seen_exec_codes.insert(code).second) {
                    readable_exec_codes.push_back(code);
                }
            }
            child = ReadField<void*>(child, kUFieldNextOffset);
        }
    };
    // Check core CDOs first, then the supplied class list until we have up to 24 readable exec* thunks
    harvest_cdo_native_ufuncs(sk_primary);
    harvest_cdo_native_ufuncs(out_cdos.widget_bp_lib_cdo);
    for (void* cdo : candidates) {
        if (readable_exec_codes.size() >= 24) break;
        harvest_cdo_native_ufuncs(cdo);
    }

    std::unordered_map<uintptr_t, int> total_e8_hits;
    for (const uint8_t* code : readable_exec_codes) {
        const auto calls = collect_e8_calls_in_code(code, 512);
        for (const auto& [taddr, cnt] : calls) {
            total_e8_hits[taddr] += cnt;
        }
    }

    // Strategy 1: Find FFrame::Step (direct or 1-hop via non-inlined FFrame::StepCompiledIn) across harvested thunks
    uintptr_t matched_step = 0;
    uintptr_t matched_gn = 0;
    bool step_ambiguous = false;
    auto record_step_match = [&](uintptr_t cand, uintptr_t gn) {
        if (matched_step == 0) {
            matched_step = cand;
            if (gn != 0) matched_gn = gn;
        } else if (matched_step != cand) {
            step_ambiguous = true;
        }
    };
    for (int pass = 0; pass < 2 && matched_step == 0; ++pass) {
        for (const auto& [taddr, total_cnt] : total_e8_hits) {
            if (pass == 0 && total_cnt < 2) continue;
            if (pass == 1 && total_cnt >= 2) continue;
            uintptr_t gn = 0;
            if (looks_like_fframe_step(taddr, &gn)) {
                record_step_match(taddr, gn);
            } else {
                const auto inner = collect_e8_calls_in_code(follow_jmp(reinterpret_cast<const void*>(taddr)), 192);
                for (const auto& [iaddr, icnt] : inner) {
                    (void)icnt;
                    uintptr_t ign = 0;
                    if (looks_like_fframe_step(iaddr, &ign)) {
                        record_step_match(iaddr, ign);
                    }
                }
            }
        }
    }
    if (!step_ambiguous && matched_step != 0) {
        out_cdos.fframe_step_fn = reinterpret_cast<UeFrameStepFn>(matched_step);
        if (matched_gn != 0) {
            out_cdos.gnatives_table = reinterpret_cast<UeNativeFuncPtr*>(matched_gn);
        }
    }

    // Strategy 2: LTCG-inlined FFrame::Step -> locate RIP-relative GNatives[256] directly across harvested thunks & callees!
    if (!out_cdos.gnatives_table) {
        uintptr_t gn = 0;
        for (const uint8_t* code : readable_exec_codes) {
            gn = scan_lea_gnatives_in_code(code, 512);
            if (gn != 0) break;
        }
        if (gn == 0) {
            for (const auto& [taddr, total_cnt] : total_e8_hits) {
                (void)total_cnt;
                gn = scan_lea_gnatives_in_code(follow_jmp(reinterpret_cast<const void*>(taddr)), 256);
                if (gn != 0) break;
            }
        }
        if (gn == 0) {
            for (const auto& [taddr, total_cnt] : total_e8_hits) {
                (void)total_cnt;
                const auto inner = collect_e8_calls_in_code(follow_jmp(reinterpret_cast<const void*>(taddr)), 192);
                for (const auto& [iaddr, icnt] : inner) {
                    (void)icnt;
                    gn = scan_lea_gnatives_in_code(follow_jmp(reinterpret_cast<const void*>(iaddr)), 256);
                    if (gn != 0) break;
                }
                if (gn != 0) break;
            }
        }
        if (gn != 0) {
            out_cdos.gnatives_table = reinterpret_cast<UeNativeFuncPtr*>(gn);
        }
    }

    SpfLogger::Instance().Log(
        LogLevel::Info, "UE54",
        "Calibrated Blueprint VM step: fframe_step=0x%p gnatives=0x%p (harvested_execs=%zu unique_e8=%zu)",
        reinterpret_cast<void*>(out_cdos.fframe_step_fn),
        reinterpret_cast<void*>(out_cdos.gnatives_table),
        readable_exec_codes.size(), total_e8_hits.size());
    if (!out_cdos.fframe_step_fn && !out_cdos.gnatives_table) {
        const uint8_t* sample_code = readable_exec_codes.empty() ? nullptr : readable_exec_codes.front();
        void* show_ufn = sk_primary ? refl.FindFunction(sk_primary, "ShowMaterialSection", false) : nullptr;
        const void* show_raw = (show_ufn && IsReadable(show_ufn, mprof.ufunc_native_ptr + sizeof(void*)))
                                   ? ReadField<const void*>(show_ufn, mprof.ufunc_native_ptr)
                                   : nullptr;
        MEMORY_BASIC_INFORMATION mbi{};
        if (show_raw) VirtualQuery(show_raw, &mbi, sizeof(mbi));
        SpfLogger::Instance().Log(
            LogLevel::Info, "UE54",
            "VM diag: func_off=0x%X show_ptr=0x%p(st=0x%lX prot=0x%lX) sample_bytes=[%s]",
            mprof.ufunc_native_ptr, show_raw,
            static_cast<unsigned long>(mbi.State), static_cast<unsigned long>(mbi.Protect),
            (sample_code && DefaultIsReadable(sample_code, 32)) ? FormatHexBytes(sample_code, 32).c_str() : "unreadable");
    }
}

} // namespace spf