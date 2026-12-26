#include "assets/spf_iostore_scanner.h"

#include "core/spf_log.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace spf {

namespace {

bool Utf8ToPathSafe(const std::string& utf8, std::filesystem::path& out_path) {
    if (utf8.empty()) return false;
    try {
        out_path = std::filesystem::u8path(utf8);
        return true;
    } catch (...) {
        return false;
    }
}

bool CheckedMulSize(size_t a, size_t b, size_t& out) {
    if (a != 0 && b > (std::numeric_limits<size_t>::max() / a)) return false;
    out = a * b;
    return true;
}

bool CheckedAddSize(size_t a, size_t b, size_t& out) {
    if (b > std::numeric_limits<size_t>::max() - a) return false;
    out = a + b;
    return true;
}

// Strict bounds-checked little/big endian cursor over a byte buffer.
struct ByteCursor {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;

    bool CanRead(size_t n) const { return n <= size && pos <= size - n; }

    bool ReadU8(uint8_t& out) {
        if (!CanRead(1)) return false;
        out = data[pos++];
        return true;
    }

    bool ReadU16BE(uint16_t& out) {
        if (!CanRead(2)) return false;
        out = static_cast<uint16_t>((static_cast<uint16_t>(data[pos]) << 8) | static_cast<uint16_t>(data[pos + 1]));
        pos += 2;
        return true;
    }

    bool ReadU32LE(uint32_t& out) {
        if (!CanRead(4)) return false;
        std::memcpy(&out, data + pos, 4);
        pos += 4;
        return true;
    }

    bool ReadI32LE(int32_t& out) {
        uint32_t u = 0;
        if (!ReadU32LE(u)) return false;
        out = static_cast<int32_t>(u);
        return true;
    }

    bool ReadU64LE(uint64_t& out) {
        if (!CanRead(8)) return false;
        std::memcpy(&out, data + pos, 8);
        pos += 8;
        return true;
    }

    bool Skip(size_t n) {
        if (!CanRead(n)) return false;
        pos += n;
        return true;
    }
};

std::string Utf16LeToUtf8(const uint8_t* bytes, size_t wchar_count) {
    std::string out;
    out.reserve(wchar_count * 2);
    size_t i = 0;
    while (i < wchar_count) {
        uint16_t cu = static_cast<uint16_t>(bytes[i * 2] | (static_cast<uint16_t>(bytes[i * 2 + 1]) << 8));
        ++i;
        if (cu == 0) break;
        uint32_t cp = cu;
        if (cu >= 0xD800u && cu <= 0xDBFFu && i < wchar_count) {
            uint16_t lo = static_cast<uint16_t>(bytes[i * 2] | (static_cast<uint16_t>(bytes[i * 2 + 1]) << 8));
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                cp = 0x10000u + ((static_cast<uint32_t>(cu - 0xD800u) << 10) | static_cast<uint32_t>(lo - 0xDC00u));
                ++i;
            }
        }
        if (cp < 0x80u) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800u) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp < 0x10000u) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

bool ReadUeFString(ByteCursor& cur, std::string& out) {
    int32_t len = 0;
    if (!cur.ReadI32LE(len)) return false;
    if (len == 0) {
        out.clear();
        return true;
    }
    if (len > 0) {
        const size_t n = static_cast<size_t>(len);
        if (n > 65536 || !cur.CanRead(n)) return false;
        const size_t slen = (cur.data[cur.pos + n - 1] == 0) ? (n - 1) : n;
        out.assign(reinterpret_cast<const char*>(cur.data + cur.pos), slen);
        cur.pos += n;
        return true;
    }
    const int64_t neg_len = -static_cast<int64_t>(len);
    if (neg_len <= 0 || neg_len > 32768) return false;
    const size_t wlen = static_cast<size_t>(neg_len);
    if (!cur.CanRead(wlen * 2u)) return false;
    out = Utf16LeToUtf8(cur.data + cur.pos, wlen);
    cur.pos += wlen * 2u;
    return true;
}

bool StartsWithIgnoreCaseLocal(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && EqualsIgnoreCase(s.substr(0, prefix.size()), prefix);
}

bool FieldMatchesPrefix(std::string_view prop_name, std::string_view prefix) {
    if (EqualsIgnoreCase(prop_name, prefix)) return true;
    return prop_name.size() > prefix.size() &&
           prop_name[prefix.size()] == '_' &&
           EqualsIgnoreCase(prop_name.substr(0, prefix.size()), prefix);
}

std::string ConvertArchivePathToGameUePath(std::string_view raw_path) {
    std::string s(raw_path);
    for (char& c : s) {
        if (c == '\\') c = '/';
    }
    const std::string low = ToLowerAscii(s);
    const size_t content_pos = low.find("/content/");
    if (content_pos != std::string::npos) {
        s = "/Game/" + s.substr(content_pos + 9);
    } else if (StartsWithIgnoreCaseLocal(s, "content/")) {
        s = "/Game/" + s.substr(8);
    }
    if (s.size() > 7 && EqualsIgnoreCase(std::string_view(s).substr(s.size() - 7), ".uasset")) {
        s.resize(s.size() - 7);
    }
    return NormalizeUePath(s);
}

std::string ExtractBasename(std::string_view p) {
    const size_t sl = p.find_last_of('/');
    return std::string((sl == std::string_view::npos) ? p : p.substr(sl + 1));
}

// ============================================================================
// UE 5.4 Zen Package NameMap Header Parser (Zero global.utoc needed!)
// ============================================================================

bool ParseZenNameMapHeader(
    const std::vector<uint8_t>& buf,
    uint32_t& out_hdr_sz,
    std::vector<std::string>& out_names) {
    out_hdr_sz = 0;
    out_names.clear();
    if (buf.size() < 80) return false;

    ByteCursor cur{buf.data(), buf.size(), 0};
    uint32_t b_has_ver = 0;
    uint32_t hdr_sz = 0;
    uint64_t pkg_name_u64 = 0;
    uint32_t pkg_flags = 0;
    uint32_t cooked_hdr_sz = 0;
    if (!cur.ReadU32LE(b_has_ver) || !cur.ReadU32LE(hdr_sz) || !cur.ReadU64LE(pkg_name_u64) ||
        !cur.ReadU32LE(pkg_flags) || !cur.ReadU32LE(cooked_hdr_sz)) {
        return false;
    }
    if (hdr_sz < 52) return false;
    // Skip remaining 7 uint32 summary offsets (52 bytes total)
    if (!cur.Skip(28)) return false;

    if (b_has_ver != 0) {
        // FZenPackageVersioningInfo: 4x uint32 + TArray<FCustomVersion(20B)>
        if (!cur.Skip(16)) return false;
        uint32_t ncv = 0;
        if (!cur.ReadU32LE(ncv) || ncv > 1024 || !cur.Skip(static_cast<size_t>(ncv) * 20u)) return false;
    }

    // LoadNameBatch: NumStrings(4), NumStringBytes(4), HashVersion(8), Hashes[N*8], Headers[N*2 BE], Strings
    uint32_t num_names = 0;
    uint32_t num_str_bytes = 0;
    uint64_t hash_ver = 0;
    if (!cur.ReadU32LE(num_names) || !cur.ReadU32LE(num_str_bytes) || !cur.ReadU64LE(hash_ver)) return false;
    if (num_names == 0 || num_names > 65536) return false;
    if (!cur.Skip(static_cast<size_t>(num_names) * 8u)) return false;

    std::vector<uint16_t> hdrs(num_names);
    for (uint32_t i = 0; i < num_names; ++i) {
        if (!cur.ReadU16BE(hdrs[i])) return false;
    }

    out_names.reserve(num_names);
    for (uint32_t i = 0; i < num_names; ++i) {
        const bool is_wide = (hdrs[i] & 0x8000u) != 0;
        const size_t ln = static_cast<size_t>(hdrs[i] & 0x7FFFu);
        if (is_wide) {
            if (!cur.CanRead(ln * 2u)) return false;
            out_names.push_back(Utf16LeToUtf8(cur.data + cur.pos, ln));
            cur.pos += ln * 2u;
        } else {
            if (!cur.CanRead(ln)) return false;
            out_names.emplace_back(reinterpret_cast<const char*>(cur.data + cur.pos), ln);
            cur.pos += ln;
        }
    }
    out_hdr_sz = hdr_sz;
    return true;
}

void AppendUniqueStr(std::vector<std::string>& vec, const std::string& val) {
    if (val.empty()) return;
    for (const auto& existing : vec) {
        if (EqualsIgnoreCase(existing, val)) return;
    }
    vec.push_back(val);
}

bool ContainsIgnoreCaseLocal(std::string_view hay, std::string_view needle) {
    if (needle.empty() || hay.size() < needle.size()) return false;
    const auto it = std::search(
        hay.begin(), hay.end(), needle.begin(), needle.end(),
        [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a)) ==
                   std::tolower(static_cast<unsigned char>(b));
        });
    return it != hay.end();
}

void DetectMechanismsFromZenNameMap(
    const std::vector<std::string>& names,
    std::vector<std::string>& io_mechanisms,
    std::vector<std::string>* io_key_hints = nullptr,
    bool* out_has_mid_or_tex_param = nullptr) {
    // UE 5.4 Zen packages store bare /Script/Engine function names in global.utoc, while Blueprint local
    // NameMaps keep CallFunc_* temp vars, property names, and MID helpers — detect both cleanly!
    bool has_mid = false;
    bool has_basemap_param = false;
    static constexpr const char* kKnownKeyNames[] = {
        "NumPadZero", "NumPadOne", "NumPadTwo", "NumPadThree", "NumPadFour",
        "NumPadFive", "NumPadSix", "NumPadSeven", "NumPadEight", "NumPadNine",
        "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9",
        "Insert", "Home", "End", "PageUp", "PageDown",
    };
    for (const auto& n : names) {
        if (EqualsIgnoreCase(n, "ShowMaterialSection") ||
            ContainsIgnoreCaseLocal(n, "ShowMaterialSection") ||
            ContainsIgnoreCaseLocal(n, "IsMaterialSectionShown")) {
            AppendUniqueStr(io_mechanisms, "材质显隐");
        } else if (EqualsIgnoreCase(n, "SetMaterial") ||
                   EqualsIgnoreCase(n, "SetMaterialByName") ||
                   ContainsIgnoreCaseLocal(n, "CreateDynamicMaterialInstance")) {
            AppendUniqueStr(io_mechanisms, "材质替换");
            if (ContainsIgnoreCaseLocal(n, "CreateDynamicMaterialInstance")) has_mid = true;
        } else if (EqualsIgnoreCase(n, "SetTextureParameterValue") ||
                   ContainsIgnoreCaseLocal(n, "TextureParameterValue")) {
            AppendUniqueStr(io_mechanisms, "贴图切换");
            has_basemap_param = true;
        } else if (EqualsIgnoreCase(n, "SetScalarParameterValue") ||
                   EqualsIgnoreCase(n, "SetVectorParameterValue") ||
                   ContainsIgnoreCaseLocal(n, "SetScalarParameterValue") ||
                   ContainsIgnoreCaseLocal(n, "SetVectorParameterValue")) {
            AppendUniqueStr(io_mechanisms, "材质参数");
        } else if (EqualsIgnoreCase(n, "SetMorphTarget") ||
                   ContainsIgnoreCaseLocal(n, "SetMorphTarget")) {
            AppendUniqueStr(io_mechanisms, "形态键");
        } else if (ContainsIgnoreCaseLocal(n, "KawaiiPhysics")) {
            AppendUniqueStr(io_mechanisms, "Kawaii物理");
        } else if (EqualsIgnoreCase(n, "BaseMap") || EqualsIgnoreCase(n, "MainTex") ||
                   EqualsIgnoreCase(n, "DiffuseMap") || EqualsIgnoreCase(n, "AlbedoMap")) {
            has_basemap_param = true;
        }
        if (io_key_hints) {
            for (const char* kn : kKnownKeyNames) {
                if (EqualsIgnoreCase(n, kn)) {
                    AppendUniqueStr(*io_key_hints, kn);
                    break;
                }
            }
        }
    }
    if (out_has_mid_or_tex_param && has_mid && has_basemap_param) {
        *out_has_mid_or_tex_param = true;
    }
}

std::string DeriveArchiveModSlug(const std::string& utoc_stem) {
    std::string s = utoc_stem;
    // Strip leading "pakchunk<digits>-" or "pakchunk<digits>_"
    if (StartsWithIgnoreCaseLocal(s, "pakchunk")) {
        size_t pos = 8;
        while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
        if (pos < s.size() && (s[pos] == '-' || s[pos] == '_')) {
            s = s.substr(pos + 1);
        }
    }
    // Strip trailing "-WindowsClient..." or "-Windows..." or "_P"
    const std::string low = ToLowerAscii(s);
    const size_t wc = low.find("-windows");
    if (wc != std::string::npos && wc > 0) {
        s.resize(wc);
    } else if (s.size() > 2 && EqualsIgnoreCase(std::string_view(s).substr(s.size() - 2), "_p")) {
        s.resize(s.size() - 2);
    }
    return s.empty() ? utoc_stem : s;
}

} // namespace

bool InspectIoStoreUtocArchive(
    const std::string& utoc_path_utf8,
    const std::string& mod_dir_utf8,
    const std::string& folder_name_utf8,
    DiscoveredPakArchiveInfo& out_info) {
    out_info = DiscoveredPakArchiveInfo{};
    out_info.mod_dir = mod_dir_utf8;
    out_info.folder_name = folder_name_utf8;
    out_info.utoc_path = utoc_path_utf8;

    std::filesystem::path utoc_fs_path;
    if (!Utf8ToPathSafe(utoc_path_utf8, utoc_fs_path)) return false;
    std::ifstream ifs(utoc_fs_path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return false;
    const std::streamoff fsz = ifs.tellg();
    if (fsz < 144 || fsz > 32 * 1024 * 1024) return false;
    std::vector<uint8_t> data(static_cast<size_t>(fsz));
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(data.data()), fsz)) return false;

    static constexpr char kTocMagic[16] = {'-', '=', '=', '-', '-', '=', '=', '-', '-', '=', '=', '-', '-', '=', '=', '-'};
    if (std::memcmp(data.data(), kTocMagic, 16) != 0) return false;

    const uint8_t version = data[16];
    uint32_t hdr_sz = 0, entry_cnt = 0, blk_cnt = 0, blk_sz = 0, comp_cnt = 0, comp_len = 0, comp_blk_sz = 0, dir_sz = 0;
    std::memcpy(&hdr_sz, data.data() + 20, 4);
    std::memcpy(&entry_cnt, data.data() + 24, 4);
    std::memcpy(&blk_cnt, data.data() + 28, 4);
    std::memcpy(&blk_sz, data.data() + 32, 4);
    std::memcpy(&comp_cnt, data.data() + 36, 4);
    std::memcpy(&comp_len, data.data() + 40, 4);
    std::memcpy(&comp_blk_sz, data.data() + 44, 4);
    std::memcpy(&dir_sz, data.data() + 48, 4);
    const uint8_t container_flags = data[80];
    uint32_t ph_seeds = 0, ph_without = 0;
    std::memcpy(&ph_seeds, data.data() + 84, 4);
    std::memcpy(&ph_without, data.data() + 96, 4);

    if (hdr_sz < 144 || hdr_sz > data.size() || blk_sz < 12 || comp_blk_sz == 0 || dir_sz == 0 ||
        entry_cnt > 2'000'000u || blk_cnt > 2'000'000u || comp_cnt > 4096u ||
        (container_flags & 0x04u) != 0) {
        return false; // Invalid, oversized, or encrypted directory index
    }

    size_t off = hdr_sz;
    size_t entries_total_bytes = 0;
    size_t entries_end = 0;
    if (!CheckedMulSize(static_cast<size_t>(entry_cnt), 22u, entries_total_bytes) ||
        !CheckedAddSize(off, entries_total_bytes, entries_end) ||
        entries_end > data.size()) {
        return false;
    }
    off += static_cast<size_t>(entry_cnt) * 12u; // FIoChunkId[entry_cnt]

    struct ChunkOffLen { uint64_t offset = 0; uint64_t length = 0; };
    std::vector<ChunkOffLen> chunk_off_lens(entry_cnt);
    for (uint32_t i = 0; i < entry_cnt; ++i) {
        const uint8_t* b = data.data() + off + static_cast<size_t>(i) * 10u;
        uint64_t co = 0, cl = 0;
        for (int k = 0; k < 5; ++k) co = (co << 8) | b[k];
        for (int k = 0; k < 5; ++k) cl = (cl << 8) | b[5 + k];
        chunk_off_lens[i] = {co, cl};
    }
    off += static_cast<size_t>(entry_cnt) * 10u;
    if (version >= 6) {
        size_t ph_total = 0;
        size_t ph_bytes = 0;
        if (!CheckedAddSize(static_cast<size_t>(ph_seeds), static_cast<size_t>(ph_without), ph_total) ||
            !CheckedMulSize(ph_total, 4u, ph_bytes) ||
            !CheckedAddSize(off, ph_bytes, off) ||
            off > data.size()) {
            return false;
        }
    }

    size_t blks_bytes = 0;
    size_t comps_bytes = 0;
    size_t blk_and_comp_bytes = 0;
    size_t blk_comp_end = 0;
    if (!CheckedMulSize(static_cast<size_t>(blk_cnt), static_cast<size_t>(blk_sz), blks_bytes) ||
        !CheckedMulSize(static_cast<size_t>(comp_cnt), static_cast<size_t>(comp_len), comps_bytes) ||
        !CheckedAddSize(blks_bytes, comps_bytes, blk_and_comp_bytes) ||
        !CheckedAddSize(off, blk_and_comp_bytes, blk_comp_end) ||
        blk_comp_end > data.size()) {
        return false;
    }

    struct CompBlock { uint64_t offset = 0; uint32_t comp_sz = 0; uint32_t uncomp_sz = 0; uint8_t method = 0; };
    std::vector<CompBlock> comp_blocks(blk_cnt);
    for (uint32_t i = 0; i < blk_cnt; ++i) {
        const uint8_t* b = data.data() + off + static_cast<size_t>(i) * static_cast<size_t>(blk_sz);
        uint64_t bo = 0;
        for (int k = 4; k >= 0; --k) bo = (bo << 8) | b[k];
        const uint32_t csz = static_cast<uint32_t>(b[5]) | (static_cast<uint32_t>(b[6]) << 8) | (static_cast<uint32_t>(b[7]) << 16);
        const uint32_t usz = static_cast<uint32_t>(b[8]) | (static_cast<uint32_t>(b[9]) << 8) | (static_cast<uint32_t>(b[10]) << 16);
        comp_blocks[i] = {bo, csz, usz, b[11]};
    }
    off = blk_comp_end;

    if ((container_flags & 0x02u) != 0) {
        size_t sig_hdr_end = 0;
        if (!CheckedAddSize(off, 4u, sig_hdr_end) || sig_hdr_end > data.size()) return false;
        uint32_t sig_sz = 0;
        std::memcpy(&sig_sz, data.data() + off, 4);
        size_t sig_bytes = 0, hash_bytes = 0, sig_total = 0;
        if (!CheckedMulSize(static_cast<size_t>(sig_sz), 2u, sig_bytes) ||
            !CheckedMulSize(static_cast<size_t>(blk_cnt), 20u, hash_bytes) ||
            !CheckedAddSize(sig_bytes, hash_bytes, sig_total) ||
            !CheckedAddSize(sig_hdr_end, sig_total, off) ||
            off > data.size()) {
            return false;
        }
    }
    size_t dir_end = 0;
    if (!CheckedAddSize(off, static_cast<size_t>(dir_sz), dir_end) || dir_end > data.size()) return false;

    // Parse FIoDirectoryIndexResource
    ByteCursor dcur{data.data() + off, dir_sz, 0};
    std::string mount_point;
    if (!ReadUeFString(dcur, mount_point)) return false;

    uint32_t ndirs = 0;
    if (!dcur.ReadU32LE(ndirs) || ndirs == 0 || ndirs > 65536 || !dcur.CanRead(static_cast<size_t>(ndirs) * 16u)) {
        return false;
    }
    struct DirEntry { uint32_t name; uint32_t first_child; uint32_t next_sibling; uint32_t first_file; };
    std::vector<DirEntry> dirs(ndirs);
    std::memcpy(dirs.data(), dcur.data + dcur.pos, static_cast<size_t>(ndirs) * 16u);
    dcur.pos += static_cast<size_t>(ndirs) * 16u;

    uint32_t nfiles = 0;
    if (!dcur.ReadU32LE(nfiles) || nfiles > 131072 || !dcur.CanRead(static_cast<size_t>(nfiles) * 12u)) {
        return false;
    }
    struct FileEntry { uint32_t name; uint32_t next_file; uint32_t user_data; };
    std::vector<FileEntry> files(nfiles);
    if (nfiles > 0) {
        std::memcpy(files.data(), dcur.data + dcur.pos, static_cast<size_t>(nfiles) * 12u);
        dcur.pos += static_cast<size_t>(nfiles) * 12u;
    }

    uint32_t nstrs = 0;
    if (!dcur.ReadU32LE(nstrs) || nstrs > 262144) return false;
    std::vector<std::string> strs(nstrs);
    for (uint32_t i = 0; i < nstrs; ++i) {
        if (!ReadUeFString(dcur, strs[i])) return false;
    }

    std::vector<std::pair<std::string, uint32_t>> archive_files;
    archive_files.reserve(std::min<uint32_t>(nfiles, 4096u));
    std::vector<uint8_t> visited_dirs(ndirs, 0);
    std::vector<uint8_t> visited_files(nfiles, 0);
    auto walk_dir = [&](auto&& self, uint32_t didx, const std::string& prefix, int depth) -> void {
        if (didx >= ndirs || depth > 64 || visited_dirs[didx]) return;
        visited_dirs[didx] = 1;
        const auto& de = dirs[didx];
        std::string cur = prefix;
        if (de.name != 0xFFFFFFFFu && de.name < nstrs) {
            cur += strs[de.name];
            cur.push_back('/');
        }
        uint32_t fi = de.first_file;
        while (fi != 0xFFFFFFFFu && fi < nfiles && !visited_files[fi] && archive_files.size() < nfiles) {
            visited_files[fi] = 1;
            const auto& fe = files[fi];
            if (fe.name < nstrs) {
                archive_files.emplace_back(mount_point + cur + strs[fe.name], fe.user_data);
            }
            fi = fe.next_file;
        }
        uint32_t ci = de.first_child;
        for (uint32_t cguard = 0; ci != 0xFFFFFFFFu && ci < ndirs && cguard < ndirs; ++cguard) {
            const uint32_t next_sib = dirs[ci].next_sibling;
            if (!visited_dirs[ci]) {
                self(self, ci, cur, depth + 1);
            } else {
                break;
            }
            ci = next_sib;
        }
    };
    walk_dir(walk_dir, 0, {}, 0);

    // Open .ucas ONCE and reuse scratch buffers + 1-block cache across all assets in this archive.
    std::filesystem::path ucas_p = utoc_fs_path;
    ucas_p.replace_extension(L".ucas");
    std::ifstream ucas(ucas_p, std::ios::binary);
    std::vector<uint8_t> tmp;
    size_t cached_blk_idx = std::numeric_limits<size_t>::max();
    auto read_ucas_chunk = [&](uint32_t chunk_idx, std::vector<uint8_t>& out_buf, size_t max_bytes = 0) -> bool {
        if (!ucas.is_open() || chunk_idx >= chunk_off_lens.size()) return false;
        const uint64_t coff = chunk_off_lens[chunk_idx].offset;
        const uint64_t clen = chunk_off_lens[chunk_idx].length;
        if (clen == 0) return false;
        if (max_bytes == 0 && clen > 4 * 1024 * 1024) return false;
        const uint64_t want_len = (max_bytes > 0) ? std::min<uint64_t>(clen, static_cast<uint64_t>(max_bytes)) : clen;

        out_buf.clear();
        out_buf.reserve(static_cast<size_t>(want_len));
        size_t bi = static_cast<size_t>(coff / comp_blk_sz);
        size_t blk_off = static_cast<size_t>(coff % comp_blk_sz);
        uint64_t rem = want_len;
        while (rem > 0 && bi < comp_blocks.size()) {
            const auto& cb = comp_blocks[bi];
            if (cb.method != 0 || cb.uncomp_sz == 0) return false; // Skip compressed chunks cleanly
            if (bi != cached_blk_idx) {
                tmp.resize(cb.uncomp_sz);
                ucas.clear();
                ucas.seekg(static_cast<std::streamoff>(cb.offset), std::ios::beg);
                if (!ucas.read(reinterpret_cast<char*>(tmp.data()), static_cast<std::streamsize>(cb.uncomp_sz))) {
                    cached_blk_idx = std::numeric_limits<size_t>::max();
                    return false;
                }
                cached_blk_idx = bi;
            }
            if (blk_off >= tmp.size()) return false;
            const size_t take = static_cast<size_t>(std::min<uint64_t>(rem, tmp.size() - blk_off));
            out_buf.insert(out_buf.end(), tmp.begin() + static_cast<ptrdiff_t>(blk_off),
                           tmp.begin() + static_cast<ptrdiff_t>(blk_off + take));
            rem -= take;
            blk_off = 0;
            ++bi;
        }
        return rem == 0;
    };

    static constexpr size_t kNameMapPrefixBytes = 262144;
    bool bp_uses_mid_tex_param = false;
    std::vector<uint8_t> chunk_bytes;
    std::vector<std::string> names;
    std::unordered_set<std::string> seen_paths;
    seen_paths.reserve(archive_files.size());
    auto append_unique_fast = [&](std::vector<std::string>& vec, const std::string& val) {
        if (val.empty()) return;
        if (seen_paths.insert(ToLowerAscii(val)).second) vec.push_back(val);
    };

    for (const auto& [raw_path, chunk_idx] : archive_files) {
        if (raw_path.size() <= 7 || !EqualsIgnoreCase(std::string_view(raw_path).substr(raw_path.size() - 7), ".uasset")) {
            continue;
        }
        const std::string ue_path = ConvertArchivePathToGameUePath(raw_path);
        const std::string base = ExtractBasename(ue_path);
        if (StartsWithIgnoreCaseLocal(base, "SK_")) {
            append_unique_fast(out_info.skeletal_mesh_paths, ue_path);
            uint32_t zen_hdr_sz = 0;
            if (read_ucas_chunk(chunk_idx, chunk_bytes, kNameMapPrefixBytes) &&
                ParseZenNameMapHeader(chunk_bytes, zen_hdr_sz, names)) {
                DetectMechanismsFromZenNameMap(names, out_info.detected_mechanisms, &out_info.detected_key_hints, &bp_uses_mid_tex_param);
            }
        } else if (StartsWithIgnoreCaseLocal(base, "SM_")) {
            append_unique_fast(out_info.static_mesh_paths, ue_path);
        } else if (StartsWithIgnoreCaseLocal(base, "WBP_") && !EqualsIgnoreCase(base, "WBP_ModHub")) {
            append_unique_fast(out_info.wbp_class_paths, ue_path + "." + base + "_C");
            uint32_t zen_hdr_sz = 0;
            if (read_ucas_chunk(chunk_idx, chunk_bytes, kNameMapPrefixBytes) &&
                ParseZenNameMapHeader(chunk_bytes, zen_hdr_sz, names)) {
                DetectMechanismsFromZenNameMap(names, out_info.detected_mechanisms, &out_info.detected_key_hints, &bp_uses_mid_tex_param);
            }
        } else if (StartsWithIgnoreCaseLocal(base, "ABP_") || StartsWithIgnoreCaseLocal(base, "PPABP_") ||
                   StartsWithIgnoreCaseLocal(base, "SP_PABP_") || StartsWithIgnoreCaseLocal(base, "BP_")) {
            if (!StartsWithIgnoreCaseLocal(base, "BP_")) {
                append_unique_fast(out_info.abp_asset_paths, ue_path);
            }
            uint32_t zen_hdr_sz = 0;
            if (read_ucas_chunk(chunk_idx, chunk_bytes, kNameMapPrefixBytes) &&
                ParseZenNameMapHeader(chunk_bytes, zen_hdr_sz, names)) {
                DetectMechanismsFromZenNameMap(names, out_info.detected_mechanisms, &out_info.detected_key_hints, &bp_uses_mid_tex_param);
            }
        } else if (StartsWithIgnoreCaseLocal(base, "MI_") || StartsWithIgnoreCaseLocal(base, "M_")) {
            append_unique_fast(out_info.material_asset_paths, ue_path);
        } else if (StartsWithIgnoreCaseLocal(base, "T_")) {
            append_unique_fast(out_info.texture_asset_paths, ue_path);
        } else if (StartsWithIgnoreCaseLocal(base, "NS_")) {
            append_unique_fast(out_info.niagara_asset_paths, ue_path);
        } else if (StartsWithIgnoreCaseLocal(base, "AS_") || StartsWithIgnoreCaseLocal(base, "AM_") ||
                   StartsWithIgnoreCaseLocal(base, "Anim_")) {
            append_unique_fast(out_info.anim_asset_paths, ue_path);
        }
    }

    if (bp_uses_mid_tex_param && out_info.texture_asset_paths.size() >= 2) {
        AppendUniqueStr(out_info.detected_mechanisms, "贴图切换");
    }

    return !out_info.skeletal_mesh_paths.empty() || !out_info.wbp_class_paths.empty() ||
           !out_info.niagara_asset_paths.empty() || !out_info.abp_asset_paths.empty();
}

bool IsAuroraFolderNameDisabled(std::string_view folder_name) {
    if (folder_name.empty()) return false;
    const std::string bname = ToLowerAscii(folder_name);
    if (bname == "disabled") return true;
    if (bname.rfind("disabled_", 0) == 0 ||
        bname.rfind("disabled-", 0) == 0 ||
        bname.rfind("disabled ", 0) == 0) {
        return true;
    }
    if ((bname.size() >= 9 && bname.compare(bname.size() - 9, 9, ".disabled") == 0) ||
        (bname.size() >= 4 && bname.compare(bname.size() - 4, 4, ".off") == 0)) {
        return true;
    }
    return false;
}

bool IsOfficialPaksSubdirName(std::string_view folder_name) {
    if (folder_name.empty()) return true;
    const std::string low = ToLowerAscii(folder_name);
    return low == "dlc" || low == "hotfix" || low == "patch" || low == "patches" ||
           low == "optional" || low == "localization" || low == "l10n" ||
           low == "movies" || low == "saved" || low == "logs" ||
           low == "cache" || low == "backup" || low == "backups" || low == "temp";
}

namespace {

bool ShouldPruneRecursiveModSubdir(std::string_view dir_name) {
    if (dir_name.empty()) return true;
    if (dir_name[0] == '_' || dir_name[0] == '.') return true;
    return IsAuroraFolderNameDisabled(dir_name);
}

bool IsOfficialEngineUtocFilename(std::string_view filename_lower) {
    // Skip global.utoc (engine metadata container) AND unpatched base-game pakchunk<N>-windows[client|noeditor].utoc
    // (protects against users setting mods_dir=Content\Paks). Custom character mods like pakchunk99-*_p.utoc,
    // pakchunk99-windows_p.utoc, or pakchunk0-modname.utoc are NEVER matched here and continue to be scanned!
    if (filename_lower == "global.utoc") return true;
    constexpr std::string_view kPrefix = "pakchunk";
    if (filename_lower.size() > kPrefix.size() + 5 &&
        filename_lower.compare(0, kPrefix.size(), kPrefix) == 0) {
        size_t i = kPrefix.size();
        const size_t digits_start = i;
        while (i < filename_lower.size() && filename_lower[i] >= '0' && filename_lower[i] <= '9') ++i;
        if (i > digits_start) {
            const std::string_view rest = filename_lower.substr(i);
            if (rest == "-windows.utoc" || rest == "-windowsclient.utoc" || rest == "-windowsnoeditor.utoc") {
                return true;
            }
        }
    }
    return false;
}

bool HasSpfManifestInDir(const std::filesystem::path& dir) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(dir / L"mod.ini", ec) && !ec) return true;
    ec.clear();
    for (auto it = std::filesystem::directory_iterator(dir, ec), end = std::filesystem::directory_iterator();
         !ec && it != end; it.increment(ec)) {
        const auto& f = *it;
        std::error_code r_ec;
        if (!f.is_regular_file(r_ec) || r_ec) continue;
        const std::string fn = ToLowerAscii(f.path().filename().u8string());
        if (fn.size() > 8 && fn.compare(fn.size() - 8, 8, ".spf.ini") == 0) {
            return true;
        }
    }
    return false;
}

bool IsCompanionPakDisabledForUtoc(const std::filesystem::path& utoc_path) {
    std::filesystem::path pak_active = utoc_path;
    pak_active.replace_extension(L".pak");
    std::error_code a_ec;
    if (std::filesystem::is_regular_file(pak_active, a_ec) && !a_ec) {
        return false;
    }
    for (const wchar_t* dis_ext : {L".pak.disabled", L".pak.off"}) {
        std::filesystem::path pak_dis = utoc_path;
        pak_dis.replace_extension(dis_ext);
        std::error_code d_ec;
        if (std::filesystem::is_regular_file(pak_dis, d_ec) && !d_ec) {
            return true;
        }
    }
    return false;
}

std::string CanonicalDirKey(const std::filesystem::path& dir) {
    std::error_code ec;
    auto c = std::filesystem::canonical(dir, ec);
    if (ec) {
        ec.clear();
        c = std::filesystem::weakly_canonical(dir, ec);
    }
    return ToLowerAscii((ec ? dir : c).u8string());
}

void AccumulateArchiveActivityRecursive(
    const std::filesystem::path& dir,
    int depth,
    int& active_archives,
    int& disabled_archives,
    std::unordered_set<std::string>& visited_dirs) {
    constexpr int kMaxArchiveScanDepth = 6;
    if (depth > kMaxArchiveScanDepth) return;
    if (!visited_dirs.insert(CanonicalDirKey(dir)).second) return;
    std::error_code it_ec;
    std::unordered_set<std::string> disabled_pak_stems;
    std::vector<std::string> active_utoc_stems;
    std::vector<std::filesystem::path> child_dirs;

    for (auto it = std::filesystem::directory_iterator(dir, it_ec), end = std::filesystem::directory_iterator();
         !it_ec && it != end; it.increment(it_ec)) {
        const auto& f = *it;
        std::error_code reg_ec;
        if (f.is_regular_file(reg_ec) && !reg_ec) {
            const std::string fname = ToLowerAscii(f.path().filename().u8string());
            if (fname.size() > 4 && fname.compare(fname.size() - 4, 4, ".pak") == 0) {
                ++active_archives;
            } else if (fname.size() > 5 && fname.compare(fname.size() - 5, 5, ".utoc") == 0) {
                active_utoc_stems.push_back(fname.substr(0, fname.size() - 5));
            } else if (fname.size() > 13 && fname.compare(fname.size() - 13, 13, ".pak.disabled") == 0) {
                disabled_pak_stems.insert(fname.substr(0, fname.size() - 13));
                ++disabled_archives;
            } else if (fname.size() > 8 && fname.compare(fname.size() - 8, 8, ".pak.off") == 0) {
                disabled_pak_stems.insert(fname.substr(0, fname.size() - 8));
                ++disabled_archives;
            } else if ((fname.size() > 14 && fname.compare(fname.size() - 14, 14, ".utoc.disabled") == 0) ||
                       (fname.size() > 9 && fname.compare(fname.size() - 9, 9, ".utoc.off") == 0)) {
                ++disabled_archives;
            }
            continue;
        }
        std::error_code dir_ec;
        if (depth < kMaxArchiveScanDepth && f.is_directory(dir_ec) && !dir_ec) {
            const std::string dname = f.path().filename().u8string();
            if (!dname.empty() && dname[0] != '_' && dname[0] != '.') {
                child_dirs.push_back(f.path());
            }
        }
    }

    // Count a .utoc as active only if its companion .pak was NOT disabled (<stem>.pak.disabled / .pak.off).
    for (const auto& stem : active_utoc_stems) {
        if (disabled_pak_stems.count(stem) == 0) {
            ++active_archives;
        }
    }

    for (const auto& sub : child_dirs) {
        const std::string sname = sub.filename().u8string();
        if (IsAuroraFolderNameDisabled(sname)) {
            // Disabled child archive subfolder counts as disabled without granting active archives.
            int sub_active = 0;
            int sub_disabled = 0;
            AccumulateArchiveActivityRecursive(sub, depth + 1, sub_active, sub_disabled, visited_dirs);
            disabled_archives += sub_active + sub_disabled;
        } else {
            AccumulateArchiveActivityRecursive(sub, depth + 1, active_archives, disabled_archives, visited_dirs);
        }
    }
}

bool MergeUtocIntoInfo(
    const std::filesystem::path& utoc_path,
    const std::string& mod_dir,
    const std::string& folder_name,
    DiscoveredPakArchiveInfo& merged) {
    DiscoveredPakArchiveInfo part;
    if (!InspectIoStoreUtocArchive(utoc_path.u8string(), mod_dir, folder_name, part)) return false;
    if (merged.utoc_path.empty()) merged.utoc_path = part.utoc_path;
    for (const auto& s : part.skeletal_mesh_paths) AppendUniqueStr(merged.skeletal_mesh_paths, s);
    for (const auto& s : part.static_mesh_paths) AppendUniqueStr(merged.static_mesh_paths, s);
    for (const auto& s : part.wbp_class_paths) AppendUniqueStr(merged.wbp_class_paths, s);
    for (const auto& s : part.abp_asset_paths) AppendUniqueStr(merged.abp_asset_paths, s);
    for (const auto& s : part.material_asset_paths) AppendUniqueStr(merged.material_asset_paths, s);
    for (const auto& s : part.texture_asset_paths) AppendUniqueStr(merged.texture_asset_paths, s);
    for (const auto& s : part.niagara_asset_paths) AppendUniqueStr(merged.niagara_asset_paths, s);
    for (const auto& s : part.anim_asset_paths) AppendUniqueStr(merged.anim_asset_paths, s);
    for (const auto& s : part.detected_mechanisms) AppendUniqueStr(merged.detected_mechanisms, s);
    for (const auto& s : part.detected_key_hints) AppendUniqueStr(merged.detected_key_hints, s);
    return true;
}

void ScanPurePakFolderRecursive(
    const std::filesystem::path& dir,
    int depth,
    std::unordered_set<std::string>& visited_dirs,
    std::vector<DiscoveredPakArchiveInfo>& out) {
    constexpr int kMaxScanDepth = 8;
    if (depth > kMaxScanDepth) return;

    const std::string dir_utf8 = dir.u8string();
    const std::string dname = dir.filename().u8string();
    if (ShouldPruneRecursiveModSubdir(dname)) return;
    if (!visited_dirs.insert(CanonicalDirKey(dir)).second) return;
    if (IsAuroraModFolderDisabled(dir_utf8)) return;

    // Skip this directory's own .utoc files if it already has a mod.ini / *.spf.ini, while still recursing
    // into non-disabled child folders so nested multi-mod packs or wrapped folders are discovered.
    const bool has_mod_ini = HasSpfManifestInDir(dir);

    DiscoveredPakArchiveInfo merged;
    merged.mod_dir = dir_utf8;
    merged.folder_name = dname;
    bool any_hit = false;

    std::vector<std::filesystem::path> child_dirs;
    std::error_code fit_ec;
    for (auto it = std::filesystem::directory_iterator(dir, fit_ec), end = std::filesystem::directory_iterator();
         !fit_ec && it != end; it.increment(fit_ec)) {
        const auto& f = *it;
        std::error_code reg_ec;
        if (!has_mod_ini && f.is_regular_file(reg_ec) && !reg_ec) {
            const std::string fname_low = ToLowerAscii(f.path().filename().u8string());
            if (!EqualsIgnoreCase(f.path().extension().u8string(), ".utoc")) continue;
            if (IsOfficialEngineUtocFilename(fname_low)) continue;
            if (IsCompanionPakDisabledForUtoc(f.path())) continue;
            if (MergeUtocIntoInfo(f.path(), merged.mod_dir, dname, merged)) {
                any_hit = true;
            }
            continue;
        }
        std::error_code dir_ec;
        if (depth < kMaxScanDepth && f.is_directory(dir_ec) && !dir_ec) {
            const std::string sub_name = f.path().filename().u8string();
            if (!ShouldPruneRecursiveModSubdir(sub_name)) {
                child_dirs.push_back(f.path());
            }
        }
    }

    if (any_hit) {
        out.push_back(std::move(merged));
    }

    std::sort(child_dirs.begin(), child_dirs.end(), [](const auto& a, const auto& b) {
        return ToLowerAscii(a.filename().u8string()) < ToLowerAscii(b.filename().u8string());
    });
    for (const auto& sub : child_dirs) {
        ScanPurePakFolderRecursive(sub, depth + 1, visited_dirs, out);
    }
}

void CollectUtocsRecursive(
    const std::filesystem::path& dir,
    int depth,
    const std::string& root_dir_utf8,
    const std::string& folder_name,
    DiscoveredPakArchiveInfo& out_info,
    bool& any_hit,
    std::unordered_set<std::string>& visited_dirs) {
    constexpr int kMaxInspectDepth = 6;
    if (depth > kMaxInspectDepth) return;
    if (!visited_dirs.insert(CanonicalDirKey(dir)).second) return;
    std::error_code it_ec;
    for (auto it = std::filesystem::directory_iterator(dir, it_ec), end = std::filesystem::directory_iterator();
         !it_ec && it != end; it.increment(it_ec)) {
        const auto& f = *it;
        std::error_code reg_ec;
        if (f.is_regular_file(reg_ec) && !reg_ec) {
            const std::string fname_low = ToLowerAscii(f.path().filename().u8string());
            if (!EqualsIgnoreCase(f.path().extension().u8string(), ".utoc")) continue;
            if (IsOfficialEngineUtocFilename(fname_low)) continue;
            if (MergeUtocIntoInfo(f.path(), root_dir_utf8, folder_name, out_info)) {
                any_hit = true;
            }
            continue;
        }
        std::error_code dir_ec;
        if (depth < kMaxInspectDepth && f.is_directory(dir_ec) && !dir_ec) {
            const std::string sub_name = f.path().filename().u8string();
            if (!ShouldPruneRecursiveModSubdir(sub_name)) {
                CollectUtocsRecursive(f.path(), depth + 1, root_dir_utf8, folder_name, out_info, any_hit, visited_dirs);
            }
        }
    }
}

void ScanSingleModsRootPurePaks(
    const std::string& mods_dir_utf8,
    std::unordered_set<std::string>& visited_dirs,
    std::unordered_set<std::string>& seen_utoc_files,
    std::vector<DiscoveredPakArchiveInfo>& out) {
    std::filesystem::path root;
    if (!Utf8ToPathSafe(mods_dir_utf8, root)) return;
    std::error_code root_ec;
    if (!std::filesystem::is_directory(root, root_ec) || root_ec) return;
    if (!visited_dirs.insert(CanonicalDirKey(root)).second) return;

    const bool root_is_paks = EqualsIgnoreCase(root.filename().u8string(), "paks");
    std::vector<std::filesystem::path> top_dirs;
    std::error_code it_ec;
    for (auto it = std::filesystem::directory_iterator(root, it_ec), end = std::filesystem::directory_iterator();
         !it_ec && it != end; it.increment(it_ec)) {
        const auto& entry = *it;
        std::error_code d_ec;
        if (entry.is_regular_file(d_ec) && !d_ec) {
            // Also support loose third-party .utoc/.ucas archives dropped directly in a mod root (e.g. ~mods / AuroraMods)!
            const std::string fname_low = ToLowerAscii(entry.path().filename().u8string());
            if (!EqualsIgnoreCase(entry.path().extension().u8string(), ".utoc")) continue;
            if (IsOfficialEngineUtocFilename(fname_low)) continue;
            if (IsCompanionPakDisabledForUtoc(entry.path())) continue;
            const std::string canon_file = CanonicalDirKey(entry.path());
            if (!seen_utoc_files.insert(canon_file).second) continue;
            const std::string slug = DeriveArchiveModSlug(entry.path().stem().u8string());
            DiscoveredPakArchiveInfo loose;
            // Keep mod_dir empty for root-level archives so generated mod.ini routes to _SPF/logic/<slug>/mod.ini
            if (InspectIoStoreUtocArchive(entry.path().u8string(), {}, slug, loose)) {
                out.push_back(std::move(loose));
            }
            continue;
        }
        if (!entry.is_directory(d_ec) || d_ec) continue;
        const std::string dname = entry.path().filename().u8string();
        if (ShouldPruneRecursiveModSubdir(dname)) continue;
        if (root_is_paks && IsOfficialPaksSubdirName(dname)) continue;
        top_dirs.push_back(entry.path());
    }

    std::sort(top_dirs.begin(), top_dirs.end(), [](const auto& a, const auto& b) {
        return ToLowerAscii(a.filename().u8string()) < ToLowerAscii(b.filename().u8string());
    });
    for (const auto& td : top_dirs) {
        ScanPurePakFolderRecursive(td, 1, visited_dirs, out);
    }
}

} // namespace

bool IsAuroraModFolderDisabled(const std::string& dir_utf8) {
    std::filesystem::path dir;
    if (!Utf8ToPathSafe(dir_utf8, dir)) return false;
    if (IsAuroraFolderNameDisabled(dir.filename().u8string())) {
        return true;
    }
    int active_archives = 0;
    int disabled_archives = 0;
    std::unordered_set<std::string> visited_dirs;
    AccumulateArchiveActivityRecursive(dir, 0, active_archives, disabled_archives, visited_dirs);
    return disabled_archives > 0 && active_archives == 0;
}

std::vector<DiscoveredPakArchiveInfo> ScanAuroraModsPurePaks(const std::string& mods_dir_utf8) {
    std::vector<DiscoveredPakArchiveInfo> out;
    if (mods_dir_utf8.empty()) return out;
    std::unordered_set<std::string> visited_dirs;
    std::unordered_set<std::string> seen_utoc_files;
    ScanSingleModsRootPurePaks(mods_dir_utf8, visited_dirs, seen_utoc_files, out);
    return out;
}

std::vector<DiscoveredPakArchiveInfo> ScanModDirsPurePaks(const std::vector<std::string>& mods_dirs_utf8) {
    std::vector<DiscoveredPakArchiveInfo> out;
    std::unordered_set<std::string> visited_dirs;
    std::unordered_set<std::string> seen_utoc_files;
    for (const auto& dir_utf8 : mods_dirs_utf8) {
        if (dir_utf8.empty()) continue;
        ScanSingleModsRootPurePaks(dir_utf8, visited_dirs, seen_utoc_files, out);
    }
    return out;
}

bool InspectModDirectoryOrUtoc(
    const std::string& path_utf8,
    DiscoveredPakArchiveInfo& out_info) {
    out_info = DiscoveredPakArchiveInfo{};
    std::filesystem::path p;
    if (!Utf8ToPathSafe(path_utf8, p)) return false;
    std::error_code ec;
    if (std::filesystem::is_regular_file(p, ec) && !ec) {
        const std::string slug = DeriveArchiveModSlug(p.stem().u8string());
        return InspectIoStoreUtocArchive(path_utf8, p.parent_path().u8string(), slug, out_info);
    }
    if (!std::filesystem::is_directory(p, ec) || ec) return false;

    out_info.mod_dir = path_utf8;
    out_info.folder_name = p.filename().u8string();
    if (out_info.folder_name.empty()) out_info.folder_name = "ConvertedMod";

    bool any_hit = false;
    std::unordered_set<std::string> visited_dirs;
    CollectUtocsRecursive(p, 0, path_utf8, out_info.folder_name, out_info, any_hit, visited_dirs);
    return any_hit;
}

namespace {

std::string SanitizeModId(std::string_view raw) {
    std::string out;
    out.reserve(raw.size() + 12);
    bool had_non_ascii = false;
    for (unsigned char c : raw) {
        if (std::isalnum(c) || c == '_' || c == '-') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ' || c == '.') {
            if (!out.empty() && out.back() != '_') out.push_back('_');
        } else if (c >= 0x80u) {
            had_non_ascii = true;
        }
    }
    while (!out.empty() && (out.back() == '_' || out.back() == '-')) out.pop_back();
    if (out.empty() || had_non_ascii) {
        uint32_t h = 2166136261u;
        for (unsigned char c : raw) {
            h ^= c;
            h *= 16777619u;
        }
        char hex[12];
        std::snprintf(hex, sizeof(hex), "%08X", h);
        if (out.empty()) {
            out = std::string("SPF_Pak_") + hex;
        } else {
            out += "_";
            out += hex;
        }
    }
    return out;
}

std::string MapUeKeyHintToSpfKey(std::string_view ue_key) {
    if (EqualsIgnoreCase(ue_key, "NumPadZero")) return "NumPad0";
    if (EqualsIgnoreCase(ue_key, "NumPadOne")) return "NumPad1";
    if (EqualsIgnoreCase(ue_key, "NumPadTwo")) return "NumPad2";
    if (EqualsIgnoreCase(ue_key, "NumPadThree")) return "NumPad3";
    if (EqualsIgnoreCase(ue_key, "NumPadFour")) return "NumPad4";
    if (EqualsIgnoreCase(ue_key, "NumPadFive")) return "NumPad5";
    if (EqualsIgnoreCase(ue_key, "NumPadSix")) return "NumPad6";
    if (EqualsIgnoreCase(ue_key, "NumPadSeven")) return "NumPad7";
    if (EqualsIgnoreCase(ue_key, "NumPadEight")) return "NumPad8";
    if (EqualsIgnoreCase(ue_key, "NumPadNine")) return "NumPad9";
    return std::string(ue_key);
}

} // namespace

bool IsModHubBridgeAbpPath(std::string_view path) {
    return ContainsIgnoreCaseLocal(path, "ABP_ModBridge") ||
           ContainsIgnoreCaseLocal(path, "ABP_ModPassThrough") ||
           ContainsIgnoreCaseLocal(path, "ABP_Bridge_");
}

std::string GenerateSpfModIniFromArchive(
    const DiscoveredPakArchiveInfo& info,
    const SpfConvertOptions& opts) {
    const std::string raw_id = !opts.mod_id_override.empty()
                                   ? opts.mod_id_override
                                   : (!info.folder_name.empty() ? info.folder_name : "ConvertedMod");
    const std::string mod_id = SanitizeModId(raw_id);
    const std::string display_name = !opts.display_name_override.empty()
                                         ? opts.display_name_override
                                         : (!info.folder_name.empty() ? info.folder_name : mod_id);
    const bool is_effect_only = info.skeletal_mesh_paths.empty() && !info.niagara_asset_paths.empty();

    std::string out;
    out.reserve(4096);
    out += "; ============================================================================\n";
    out += "; SPF (Silver Palace Framework) Auto-Converted Mod Manifest\n";
    out += "; Source: " + (info.utoc_path.empty() ? info.folder_name : info.utoc_path) + "\n";
    if (!info.detected_mechanisms.empty()) {
        out += "; Detected mechanisms:";
        for (size_t i = 0; i < info.detected_mechanisms.size(); ++i) {
            out += (i == 0 ? " " : ", ") + info.detected_mechanisms[i];
        }
        out += "\n";
    }
    if (!info.detected_key_hints.empty()) {
        out += "; Detected Blueprint key hints:";
        for (size_t i = 0; i < info.detected_key_hints.size(); ++i) {
            out += (i == 0 ? " " : ", ") + MapUeKeyHintToSpfKey(info.detected_key_hints[i]);
        }
        out += "\n";
    }
    out += "; ============================================================================\n\n";

    out += "[Mod]\n";
    out += "format=1\n";
    out += "id=" + mod_id + "\n";
    out += "name=" + display_name + "\n";
    out += "author=" + opts.author + "\n";
    out += "version=1.0.0\n";
    out += std::string("type=") + (is_effect_only ? "effect" : "mod") + "\n";
    out += std::string("icon=") + (is_effect_only ? "fx" : "clothes") + "\n\n";

    if (!info.skeletal_mesh_paths.empty()) {
        out += "[TargetMain]\n";
        out += "meshes=";
        for (size_t i = 0; i < info.skeletal_mesh_paths.size(); ++i) {
            if (i > 0) out += ", ";
            out += info.skeletal_mesh_paths[i];
        }
        out += "\nmesh_names=";
        for (size_t i = 0; i < info.skeletal_mesh_paths.size(); ++i) {
            if (i > 0) out += ", ";
            out += ExtractBasename(info.skeletal_mesh_paths[i]);
        }
        out += "\n\n";

        if (opts.emit_default_toggle) {
            const std::string primary_key =
                !info.detected_key_hints.empty() ? MapUeKeyHintToSpfKey(info.detected_key_hints.front()) : "NumPad1";
            out += "; Adjust managed= / state.N.hide= slot indices after inspecting slots in the SPF Material tab.\n";
            out += "[ToggleGroupMain]\n";
            out += "label=服装状态切换\n";
            out += "label.en=Outfit Toggle\n";
            out += "icon=clothes\n";
            out += "key=" + primary_key + "\n";
            out += "default=0\n";
            out += "managed=0\n";
            out += "state.0.label=默认显示\n";
            out += "state.0.label.en=Default\n";
            out += "state.1.label=隐藏槽位 0\n";
            out += "state.1.label.en=Hide Slot 0\n";
            out += "state.1.hide=0\n\n";
        }
    }

    if (!info.niagara_asset_paths.empty()) {
        out += "[ParameterVfxEnabled]\n";
        out += "variable=$vfx_enabled\n";
        out += "type=bool\n";
        out += "default=1\n";
        out += "public=true\n";
        out += "persist=true\n";
        out += "label=启用粒子特效 (Niagara)\n";
        out += "label.en=Enable Niagara VFX\n\n";

        for (size_t i = 0; i < info.niagara_asset_paths.size() && i < 8; ++i) {
            const std::string& np = info.niagara_asset_paths[i];
            const std::string base = ExtractBasename(np);
            out += "[AttachVfx" + std::to_string(i) + "]\n";
            if (is_effect_only) {
                out += "scope=global\n";
                out += "mesh.match=*Hero*\n";
            }
            out += "label=" + base + "\n";
            out += "mount_bone=pelvis\n";
            out += "niagara=" + np + "." + base + "\n";
            out += "visible=$vfx_enabled == 1\n\n";
        }
    }

    const std::string dmode = ToLowerAscii(TrimCopy(opts.dissolve_mode));
    if (dmode == "direct" || dmode == "flowmap") {
        out += "[TransitionOutfitDissolve]\n";
        out += std::string("mode=") + (dmode == "flowmap" ? "dissolve_flowmap" : "dissolve_direct") + "\n";
        out += "seconds=0.85\n";
        out += "edge_color=1.2, 2.42, 5.0, 1.0\n";
        out += "show=begin\n";
        out += "hide=end\n\n";

        out += "[RuleAutoDissolve]\n";
        out += "on=section.visibility.changed\n";
        out += "when=target.source != \"ui\"\n";
        out += "do=transition OutfitDissolve\n\n";
    }

    if (!info.material_asset_paths.empty()) {
        out += "; --- Discovered Materials (" + std::to_string(info.material_asset_paths.size()) + ") ---\n";
        for (size_t i = 0; i < info.material_asset_paths.size() && i < 24; ++i) {
            out += ";   " + info.material_asset_paths[i] + "\n";
        }
        out += "\n";
    }
    if (!info.texture_asset_paths.empty()) {
        out += "; --- Discovered Textures (" + std::to_string(info.texture_asset_paths.size()) + ") ---\n";
        for (size_t i = 0; i < info.texture_asset_paths.size() && i < 24; ++i) {
            out += ";   " + info.texture_asset_paths[i] + "\n";
        }
        out += "\n";
    }
    if (!info.abp_asset_paths.empty()) {
        if (opts.enable_discovered_ppabp) {
            size_t emitted_phys = 0;
            for (size_t i = 0; i < info.abp_asset_paths.size() && emitted_phys < 8; ++i) {
                if (IsModHubBridgeAbpPath(info.abp_asset_paths[i])) continue;
                const std::string base = ExtractBasename(info.abp_asset_paths[i]);
                if (emitted_phys == 0) {
                    out += "; --- Auto-Enabled AnimBlueprints (unlocks PPABP in Cutscene / UI Formation) ---\n";
                }
                out += "[PhysicsLayer" + std::to_string(emitted_phys++) + "]\n";
                out += "ppabp=" + info.abp_asset_paths[i] + "." + base + "_C\n";
                out += "phase=auto\n";
                out += "allow_when_disabled=true\n\n";
            }
        } else {
            out += "; --- Discovered AnimBlueprints (uncomment to mount as [Physics*] PPABP) ---\n";
            for (size_t i = 0; i < info.abp_asset_paths.size() && i < 8; ++i) {
                const std::string base = ExtractBasename(info.abp_asset_paths[i]);
                out += "; [PhysicsLayer" + std::to_string(i) + "]\n";
                out += "; ppabp=" + info.abp_asset_paths[i] + "." + base + "_C\n";
                out += "; phase=auto\n";
            }
            out += "\n";
        }
    }
    if (opts.include_wbp_template && !info.wbp_class_paths.empty()) {
        out += "; --- Discovered Third-Party UMG Panels (Optional Zero-Blueprint [UIWidget*] Mount) ---\n";
        for (size_t i = 0; i < info.wbp_class_paths.size() && i < 4; ++i) {
            out += "; [UIWidgetLegacy" + std::to_string(i) + "]\n";
            out += "; widget=" + info.wbp_class_paths[i] + "\n";
            out += "; mode=tab_content\n";
            out += "; bind.Btn_ToggleMain=cycle Main\n";
        }
        out += "\n";
    }
    if (!info.anim_asset_paths.empty()) {
        out += "; --- Discovered Animations (" + std::to_string(info.anim_asset_paths.size()) + ") ---\n";
        for (size_t i = 0; i < info.anim_asset_paths.size() && i < 12; ++i) {
            out += ";   " + info.anim_asset_paths[i] + "\n";
        }
        out += "\n";
    }

    return out;
}

} // namespace spf
