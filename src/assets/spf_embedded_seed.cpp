#include "assets/spf_embedded_seed.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace spf {
namespace {

#include "spf_embedded_seed_data.inl"

constexpr uint8_t kPolicyIfMissing = 0;
constexpr uint8_t kPolicyUpgradeProfileVer = 1;
constexpr uint8_t kPolicyFirstInitOnly = 2;

constexpr USHORT kCompressionFormatXpressHuff = 0x0004;

using RtlGetCompressionWorkSpaceSizeFn = LONG(NTAPI*)(USHORT, PULONG, PULONG);
using RtlDecompressBufferExFn = LONG(NTAPI*)(USHORT, PUCHAR, ULONG, PUCHAR, ULONG, PULONG, PVOID);

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool FileExistsFast(const std::filesystem::path& p) {
    const DWORD attr = GetFileAttributesW(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

uint32_t ReadDiskProfileVersion(const std::filesystem::path& p) {
    if (!FileExistsFast(p)) return 0;
    std::ifstream in(p, std::ios::binary);
    if (!in) return 0;
    std::string line;
    int scanned = 0;
    while (std::getline(in, line) && scanned < 128) {
        ++scanned;
        // Strip UTF-8 BOM on line 1 if present
        if (scanned == 1 && line.size() >= 3 &&
            static_cast<uint8_t>(line[0]) == 0xEF &&
            static_cast<uint8_t>(line[1]) == 0xBB &&
            static_cast<uint8_t>(line[2]) == 0xBF) {
            line.erase(0, 3);
        }
        size_t pos = line.find_first_not_of(" \t\r\n");
        if (pos == std::string::npos || line[pos] == ';' || line[pos] == '#') continue;
        static constexpr const char* kKey = "profile_version";
        static constexpr size_t kKeyLen = 15;
        if (line.size() - pos < kKeyLen) continue;
        if (line.compare(pos, kKeyLen, kKey) != 0) continue;
        size_t eq = line.find_first_not_of(" \t", pos + kKeyLen);
        if (eq == std::string::npos || line[eq] != '=') continue;
        size_t val_pos = line.find_first_not_of(" \t", eq + 1);
        if (val_pos == std::string::npos) continue;
        uint32_t v = 0;
        bool any_digit = false;
        while (val_pos < line.size() && line[val_pos] >= '0' && line[val_pos] <= '9') {
            any_digit = true;
            v = v * 10u + static_cast<uint32_t>(line[val_pos] - '0');
            ++val_pos;
        }
        if (any_digit) return v;
    }
    return 1; // Exists but unversioned legacy file
}

uint32_t ReadDiskModVersion(const std::filesystem::path& p) {
    if (!FileExistsFast(p)) return 0;
    std::ifstream in(p, std::ios::binary);
    if (!in) return 0;
    std::string line;
    int scanned = 0;
    while (std::getline(in, line) && scanned < 64) {
        ++scanned;
        if (scanned == 1 && line.size() >= 3 &&
            static_cast<uint8_t>(line[0]) == 0xEF &&
            static_cast<uint8_t>(line[1]) == 0xBB &&
            static_cast<uint8_t>(line[2]) == 0xBF) {
            line.erase(0, 3);
        }
        size_t pos = line.find_first_not_of(" \t\r\n");
        if (pos == std::string::npos || line[pos] == ';' || line[pos] == '#') continue;
        static constexpr const char* kKey = "version";
        static constexpr size_t kKeyLen = 7;
        if (line.size() - pos < kKeyLen) continue;
        if (line.compare(pos, kKeyLen, kKey) != 0) continue;
        size_t eq = line.find_first_not_of(" \t", pos + kKeyLen);
        if (eq == std::string::npos || line[eq] != '=') continue;
        size_t vp = line.find_first_not_of(" \t", eq + 1);
        if (vp == std::string::npos) continue;
        if (line[vp] == 'v' || line[vp] == 'V') ++vp;
        uint32_t parts[3] = {0, 0, 0};
        int part_idx = 0;
        bool any_digit = false;
        while (vp < line.size() && part_idx < 3) {
            if (line[vp] >= '0' && line[vp] <= '9') {
                any_digit = true;
                parts[part_idx] = parts[part_idx] * 10u + static_cast<uint32_t>(line[vp] - '0');
                ++vp;
            } else if (line[vp] == '.') {
                ++part_idx;
                ++vp;
            } else {
                break;
            }
        }
        if (any_digit) {
            const uint32_t p0 = parts[0] > 255u ? 255u : parts[0];
            const uint32_t p1 = parts[1] > 255u ? 255u : parts[1];
            const uint32_t p2 = parts[2] > 255u ? 255u : parts[2];
            return (p0 << 16) | (p1 << 8) | p2;
        }
    }
    return 0x00010000u; // Exists but unversioned legacy file
}

uint32_t ComputeCrc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            const uint32_t mask = static_cast<uint32_t>(-static_cast<int32_t>(crc & 1u));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

bool WriteFileAtomic(const std::filesystem::path& dst, const uint8_t* data, size_t len) {
    std::error_code ec;
    const auto parent = dst.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) return false;
    }
    const std::filesystem::path tmp = dst.wstring() + L".spf_seed.tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        if (len > 0) {
            out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(len));
            if (!out.good()) {
                out.close();
                DeleteFileW(tmp.c_str());
                return false;
            }
        }
        out.flush();
        if (!out.good()) {
            out.close();
            DeleteFileW(tmp.c_str());
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

bool DecompressSeedPayload(std::vector<uint8_t>& out_raw, std::string& out_err) {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) {
        out_err = "ntdll.dll unavailable";
        return false;
    }
    auto get_ws = reinterpret_cast<RtlGetCompressionWorkSpaceSizeFn>(
        GetProcAddress(ntdll, "RtlGetCompressionWorkSpaceSize"));
    auto decomp = reinterpret_cast<RtlDecompressBufferExFn>(
        GetProcAddress(ntdll, "RtlDecompressBufferEx"));
    if (!get_ws || !decomp) {
        out_err = "RtlDecompressBufferEx unavailable";
        return false;
    }

    ULONG buf_ws = 0;
    ULONG frag_ws = 0;
    LONG st = get_ws(kCompressionFormatXpressHuff, &buf_ws, &frag_ws);
    if (st != 0) {
        out_err = "RtlGetCompressionWorkSpaceSize failed";
        return false;
    }

    std::vector<uint8_t> workspace(frag_ws > 0 ? frag_ws : 65536u);
    out_raw.resize(kSeedUncompressedSize);
    ULONG final_sz = 0;
    st = decomp(
        kCompressionFormatXpressHuff,
        out_raw.data(),
        static_cast<ULONG>(out_raw.size()),
        const_cast<PUCHAR>(kSeedCompressedBlob),
        static_cast<ULONG>(sizeof(kSeedCompressedBlob)),
        &final_sz,
        workspace.data());
    if (st != 0 || final_sz != kSeedUncompressedSize) {
        out_err = "RtlDecompressBufferEx failed";
        out_raw.clear();
        return false;
    }
    if (ComputeCrc32(out_raw.data(), out_raw.size()) != kSeedPayloadCrc32) {
        out_err = "Embedded seed CRC32 mismatch";
        out_raw.clear();
        return false;
    }
    return true;
}

bool ShouldWriteEntry(
    const std::filesystem::path& dst,
    uint8_t policy,
    bool fresh_init,
    bool& out_is_upgrade) {
    out_is_upgrade = false;
    if (policy == kPolicyFirstInitOnly) {
        if (!FileExistsFast(dst)) return fresh_init;
        const uint32_t disk_ver = ReadDiskModVersion(dst);
        if (disk_ver < kSeedEmbeddedLogicVersion) {
            out_is_upgrade = true;
            return true;
        }
        return false;
    }
    if (policy == kPolicyUpgradeProfileVer) {
        if (!FileExistsFast(dst)) return true;
        const uint32_t disk_ver = ReadDiskProfileVersion(dst);
        if (disk_ver < kSeedEmbeddedProfileVersion) {
            out_is_upgrade = true;
            return true;
        }
        return false;
    }
    return !FileExistsFast(dst);
}

} // namespace

uint32_t GetEmbeddedSeedProfileVersion() {
    return kSeedEmbeddedProfileVersion;
}

bool EnsureEmbeddedSeedPack(const std::string& data_root_dir, EmbeddedSeedReport* out_report) {
    const auto t0 = std::chrono::steady_clock::now();
    EmbeddedSeedReport rep;
    rep.profile_version = kSeedEmbeddedProfileVersion;
    rep.total_entries = kSeedEntryCount;

    if (data_root_dir.empty()) {
        rep.error = "Empty data_root_dir";
        if (out_report) *out_report = rep;
        return false;
    }

    const std::wstring wroot = Utf8ToWide(data_root_dir);
    if (wroot.empty()) {
        rep.error = "Invalid UTF-8 data_root_dir";
        if (out_report) *out_report = rep;
        return false;
    }
    const std::filesystem::path root(wroot);
    std::error_code ec;
    std::filesystem::create_directories(root, ec);

    // Fresh first-time initialization is detected BEFORE writing spf.ini.
    // This guarantees user deletion of optional default logic packs is respected on future launches.
    rep.fresh_init = !FileExistsFast(root / L"spf.ini");

    // Fast path: check metadata before decompressing anything!
    bool any_needed = false;
    for (uint32_t i = 0; i < kSeedEntryCount; ++i) {
        const std::filesystem::path dst = root / Utf8ToWide(kSeedEntryMeta[i].rel_path);
        bool is_upg = false;
        if (ShouldWriteEntry(dst, kSeedEntryMeta[i].policy, rep.fresh_init, is_upg)) {
            any_needed = true;
            break;
        }
    }

    if (!any_needed) {
        rep.skipped = kSeedEntryCount;
        rep.elapsed_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        if (out_report) *out_report = rep;
        return true;
    }

    std::vector<uint8_t> raw;
    if (!DecompressSeedPayload(raw, rep.error)) {
        rep.failed = kSeedEntryCount;
        rep.elapsed_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        if (out_report) *out_report = rep;
        return false;
    }
    rep.decompressed = true;

    size_t cursor = 0;
    for (uint32_t i = 0; i < kSeedEntryCount; ++i) {
        if (cursor + 7 > raw.size()) {
            rep.error = "Truncated seed entry header";
            ++rep.failed;
            break;
        }
        const uint8_t policy = raw[cursor];
        uint16_t path_len = 0;
        uint32_t data_len = 0;
        std::memcpy(&path_len, raw.data() + cursor + 1, sizeof(path_len));
        std::memcpy(&data_len, raw.data() + cursor + 3, sizeof(data_len));
        cursor += 7;
        if (cursor + path_len + data_len > raw.size()) {
            rep.error = "Truncated seed entry payload";
            ++rep.failed;
            break;
        }
        const std::string rel(reinterpret_cast<const char*>(raw.data() + cursor), path_len);
        cursor += path_len;
        const uint8_t* data_ptr = raw.data() + cursor;
        cursor += data_len;

        const std::filesystem::path dst = root / Utf8ToWide(rel);
        bool is_upg = false;
        if (!ShouldWriteEntry(dst, policy, rep.fresh_init, is_upg)) {
            ++rep.skipped;
            continue;
        }
        if (WriteFileAtomic(dst, data_ptr, data_len)) {
            if (is_upg) ++rep.upgraded;
            else ++rep.extracted;
        } else {
            ++rep.failed;
        }
    }

    rep.elapsed_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    if (out_report) *out_report = rep;
    return rep.failed == 0;
}

} // namespace spf
