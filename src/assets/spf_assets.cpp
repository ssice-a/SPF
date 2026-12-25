#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>

#include "assets/spf_image_wic.h"
#include "assets/spf_resource_manager.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace spf {

namespace {

constexpr uint32_t kDdsMagic = 0x20534444u; // "DDS "
constexpr uint32_t kDdsPixelFormatFourCc = 0x00000004u;
constexpr uint32_t kDdsPixelFormatRgb = 0x00000040u;
constexpr uint32_t kDdsPixelFormatAlphaPixels = 0x00000001u;
constexpr uint32_t kDdsCaps2Cubemap = 0x00000200u;
constexpr uint32_t kDdsCaps2Volume = 0x00200000u;

constexpr uint32_t kDxgiR8G8B8A8Unorm = 28u;
constexpr uint32_t kDxgiR8G8B8A8UnormSrgb = 29u;
constexpr uint32_t kDxgiBc1Unorm = 71u;
constexpr uint32_t kDxgiBc1UnormSrgb = 72u;
constexpr uint32_t kDxgiBc3Unorm = 77u;
constexpr uint32_t kDxgiBc3UnormSrgb = 78u;
constexpr uint32_t kDxgiBc5Unorm = 83u;
constexpr uint32_t kDxgiB8G8R8A8Unorm = 87u;
constexpr uint32_t kDxgiB8G8R8A8UnormSrgb = 91u;
constexpr uint32_t kDxgiBc7Unorm = 98u;
constexpr uint32_t kDxgiBc7UnormSrgb = 99u;

constexpr uint32_t MakeFourCc(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

#pragma pack(push, 1)
struct DdsPixelFormatRaw {
    uint32_t size;
    uint32_t flags;
    uint32_t four_cc;
    uint32_t rgb_bit_count;
    uint32_t r_mask;
    uint32_t g_mask;
    uint32_t b_mask;
    uint32_t a_mask;
};

struct DdsHeaderRaw {
    uint32_t size;
    uint32_t flags;
    uint32_t height;
    uint32_t width;
    uint32_t pitch_or_linear_size;
    uint32_t depth;
    uint32_t mip_map_count;
    uint32_t reserved1[11];
    DdsPixelFormatRaw ddspf;
    uint32_t caps;
    uint32_t caps2;
    uint32_t caps3;
    uint32_t caps4;
    uint32_t reserved2;
};

struct DdsHeaderDx10Raw {
    uint32_t dxgi_format;
    uint32_t resource_dimension;
    uint32_t misc_flag;
    uint32_t array_size;
    uint32_t misc_flags2;
};
#pragma pack(pop)

static_assert(sizeof(DdsPixelFormatRaw) == 32, "DDS_PIXELFORMAT size mismatch");
static_assert(sizeof(DdsHeaderRaw) == 124, "DDS_HEADER size mismatch");
static_assert(sizeof(DdsHeaderDx10Raw) == 20, "DDS_HEADER_DXT10 size mismatch");

bool HasDdsExtension(std::string_view path) {
    return path.size() >= 4 && EqualsIgnoreCase(path.substr(path.size() - 4), ".dds");
}

std::string MakeDdsSiblingPath(const std::string& path) {
    if (HasDdsExtension(path)) return path;
    const size_t dot = path.find_last_of('.');
    const size_t slash = path.find_last_of("/\\");
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        return path.substr(0, dot) + ".dds";
    }
    return path + ".dds";
}

bool QueryDdsFormatLayout(uint32_t raw_dxgi_fmt, uint32_t& out_unorm_fmt, bool& out_is_bc, uint32_t& out_bytes_per_unit) {
    // Normalize *_SRGB formats to their identical bit-layout *_UNORM twins because the overlay RT is UNORM
    // (avoiding hardware sRGB->linear darkening when ImGui draws straight to BGRA8_UNORM).
    switch (raw_dxgi_fmt) {
        case kDxgiBc1Unorm:
        case kDxgiBc1UnormSrgb:
            out_unorm_fmt = kDxgiBc1Unorm;
            out_is_bc = true;
            out_bytes_per_unit = 8u;
            return true;
        case kDxgiBc3Unorm:
        case kDxgiBc3UnormSrgb:
            out_unorm_fmt = kDxgiBc3Unorm;
            out_is_bc = true;
            out_bytes_per_unit = 16u;
            return true;
        case kDxgiBc5Unorm:
            out_unorm_fmt = kDxgiBc5Unorm;
            out_is_bc = true;
            out_bytes_per_unit = 16u;
            return true;
        case kDxgiBc7Unorm:
        case kDxgiBc7UnormSrgb:
            out_unorm_fmt = kDxgiBc7Unorm;
            out_is_bc = true;
            out_bytes_per_unit = 16u;
            return true;
        case kDxgiR8G8B8A8Unorm:
        case kDxgiR8G8B8A8UnormSrgb:
            out_unorm_fmt = kDxgiR8G8B8A8Unorm;
            out_is_bc = false;
            out_bytes_per_unit = 4u;
            return true;
        case kDxgiB8G8R8A8Unorm:
        case kDxgiB8G8R8A8UnormSrgb:
            out_unorm_fmt = kDxgiB8G8R8A8Unorm;
            out_is_bc = false;
            out_bytes_per_unit = 4u;
            return true;
        default:
            return false;
    }
}

std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring wide(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), len);
    return wide;
}

template <typename T>
struct ComPtr {
    T* ptr = nullptr;
    ~ComPtr() { if (ptr) ptr->Release(); }
    T** put() { return &ptr; }
    T* get() const { return ptr; }
    T* operator->() const { return ptr; }
    explicit operator bool() const { return ptr != nullptr; }
};

// Per-icon resource safety limits (prevents malicious/corrupt 8K icons from spiking RAM/VRAM)
constexpr uint64_t kMaxIconFileBytes = 8u * 1024u * 1024u; // 8 MB per icon file
constexpr uint32_t kMaxIconDimension = 1024u;              // 1024x1024 max UI icon size

// Thread-local reusable WIC factory (avoids per-image CoCreateInstance overhead on the UI thread!)
struct ThreadLocalWicState {
    bool com_inited = false;
    IWICImagingFactory* factory = nullptr;

    IWICImagingFactory* Get() {
        if (factory) return factory;
        bool did_init = false;
        if (!com_inited) {
            const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (co_hr == S_OK || co_hr == S_FALSE) {
                com_inited = true;
                did_init = true;
            }
        }
        HRESULT hr = CoCreateInstance(
            CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        if (FAILED(hr)) {
            factory = nullptr;
            if (did_init) {
                CoUninitialize();
                com_inited = false;
            }
        }
        return factory;
    }

    void Release() {
        if (factory) {
            factory->Release();
            factory = nullptr;
        }
        if (com_inited) {
            CoUninitialize();
            com_inited = false;
        }
    }

    ~ThreadLocalWicState() {
        // NEVER invoke COM Release/CoUninitialize inside a thread_local destructor (may run under
        // Windows loader lock during DLL_PROCESS_DETACH). Callers release explicitly via ShutdownThreadLocalWic().
        factory = nullptr;
        com_inited = false;
    }
};

ThreadLocalWicState& GetThreadLocalWicState() {
    thread_local ThreadLocalWicState tls_wic;
    return tls_wic;
}

} // namespace

void ShutdownThreadLocalWic() {
    GetThreadLocalWicState().Release();
}

bool LoadPrebakedDdsFile(const std::string& utf8_path, PrebakedDdsTexture& out_dds, std::string* out_error) {
    out_dds = PrebakedDdsTexture{};
    if (utf8_path.empty()) {
        if (out_error) *out_error = "Empty DDS path";
        return false;
    }

    const std::filesystem::path p(Utf8ToWide(utf8_path));
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) {
        if (out_error) *out_error = "Failed to open DDS file: " + utf8_path;
        return false;
    }
    const std::streamoff total_size_off = ifs.tellg();
    if (total_size_off < static_cast<std::streamoff>(4 + sizeof(DdsHeaderRaw)) ||
        total_size_off > static_cast<std::streamoff>(64 * 1024 * 1024)) {
        if (out_error) *out_error = "Invalid DDS file size";
        return false;
    }
    const size_t file_size = static_cast<size_t>(total_size_off);
    ifs.seekg(0, std::ios::beg);

    uint32_t magic = 0;
    DdsHeaderRaw hdr{};
    ifs.read(reinterpret_cast<char*>(&magic), sizeof(magic));
    ifs.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
    if (!ifs || magic != kDdsMagic || hdr.size != sizeof(DdsHeaderRaw) || hdr.ddspf.size != sizeof(DdsPixelFormatRaw)) {
        if (out_error) *out_error = "Invalid DDS header";
        return false;
    }
    if (hdr.width == 0 || hdr.height == 0 || hdr.width > 8192u || hdr.height > 8192u) {
        if (out_error) *out_error = "Unsupported DDS dimensions";
        return false;
    }
    if ((hdr.caps2 & (kDdsCaps2Cubemap | kDdsCaps2Volume)) != 0) {
        if (out_error) *out_error = "Cubemap/volume DDS textures are not supported for 2D UI icons";
        return false;
    }

    size_t data_start = sizeof(magic) + sizeof(DdsHeaderRaw);
    uint32_t raw_dxgi_fmt = 0;
    if ((hdr.ddspf.flags & kDdsPixelFormatFourCc) != 0) {
        if (hdr.ddspf.four_cc == MakeFourCc('D', 'X', '1', '0')) {
            if (file_size < data_start + sizeof(DdsHeaderDx10Raw)) {
                if (out_error) *out_error = "Truncated DDS DX10 header";
                return false;
            }
            DdsHeaderDx10Raw dx10{};
            ifs.read(reinterpret_cast<char*>(&dx10), sizeof(dx10));
            if (!ifs) {
                if (out_error) *out_error = "Failed to read DDS DX10 header";
                return false;
            }
            data_start += sizeof(DdsHeaderDx10Raw);
            if (dx10.resource_dimension != 3u || dx10.array_size != 1u) { // 3 == D3D11_RESOURCE_DIMENSION_TEXTURE2D
                if (out_error) *out_error = "Unsupported DDS DX10 dimension/array size";
                return false;
            }
            raw_dxgi_fmt = dx10.dxgi_format;
        } else if (hdr.ddspf.four_cc == MakeFourCc('D', 'X', 'T', '1')) {
            raw_dxgi_fmt = kDxgiBc1Unorm;
        } else if (hdr.ddspf.four_cc == MakeFourCc('D', 'X', 'T', '5')) {
            raw_dxgi_fmt = kDxgiBc3Unorm;
        } else {
            if (out_error) *out_error = "Unsupported legacy DDS FourCC";
            return false;
        }
    } else if ((hdr.ddspf.flags & kDdsPixelFormatRgb) != 0 &&
               (hdr.ddspf.flags & kDdsPixelFormatAlphaPixels) != 0 &&
               hdr.ddspf.rgb_bit_count == 32u) {
        if (hdr.ddspf.r_mask == 0x000000FFu && hdr.ddspf.g_mask == 0x0000FF00u &&
            hdr.ddspf.b_mask == 0x00FF0000u && hdr.ddspf.a_mask == 0xFF000000u) {
            raw_dxgi_fmt = kDxgiR8G8B8A8Unorm;
        } else if (hdr.ddspf.b_mask == 0x000000FFu && hdr.ddspf.g_mask == 0x0000FF00u &&
                   hdr.ddspf.r_mask == 0x00FF0000u && hdr.ddspf.a_mask == 0xFF000000u) {
            raw_dxgi_fmt = kDxgiB8G8R8A8Unorm;
        } else {
            if (out_error) *out_error = "Unsupported 32-bit DDS channel masks";
            return false;
        }
    } else {
        if (out_error) *out_error = "Unsupported DDS pixel format";
        return false;
    }

    uint32_t dxgi_fmt = 0;
    bool is_bc = false;
    uint32_t bytes_per_unit = 0;
    if (!QueryDdsFormatLayout(raw_dxgi_fmt, dxgi_fmt, is_bc, bytes_per_unit)) {
        if (out_error) *out_error = "Unsupported DDS DXGI format";
        return false;
    }

    uint32_t max_mips = 1u;
    for (uint32_t d = std::max(hdr.width, hdr.height); d > 1u; d >>= 1) ++max_mips;
    const uint32_t mip_count = (hdr.mip_map_count == 0u) ? 1u : std::min(hdr.mip_map_count, max_mips);

    std::vector<PrebakedDdsMip> mips;
    mips.reserve(mip_count);
    size_t payload_bytes = 0;
    uint32_t mw = hdr.width;
    uint32_t mh = hdr.height;
    for (uint32_t i = 0; i < mip_count; ++i) {
        PrebakedDdsMip m;
        m.width = mw;
        m.height = mh;
        if (is_bc) {
            const uint32_t nbw = std::max(1u, (mw + 3u) / 4u);
            const uint32_t nbh = std::max(1u, (mh + 3u) / 4u);
            m.row_pitch = nbw * bytes_per_unit;
            m.slice_pitch = m.row_pitch * nbh;
        } else {
            m.row_pitch = mw * bytes_per_unit;
            m.slice_pitch = m.row_pitch * mh;
        }
        m.data_offset = payload_bytes;
        m.data_size = m.slice_pitch;
        payload_bytes += m.data_size;
        mips.push_back(m);
        mw = std::max(1u, mw / 2u);
        mh = std::max(1u, mh / 2u);
    }

    if (payload_bytes == 0 || data_start + payload_bytes > file_size) {
        if (out_error) *out_error = "DDS file truncated before end of mip chain";
        return false;
    }

    std::vector<uint8_t> payload(payload_bytes);
    ifs.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(payload_bytes));
    if (!ifs) {
        if (out_error) *out_error = "Failed to read DDS payload";
        return false;
    }

    out_dds.width = hdr.width;
    out_dds.height = hdr.height;
    out_dds.dxgi_format = dxgi_fmt;
    out_dds.mip_count = mip_count;
    out_dds.mips = std::move(mips);
    out_dds.payload = std::move(payload);
    return true;
}

bool DecodeImageFileWic(
    const std::string& utf8_path,
    DecodedRgbaImage& out_img,
    std::string* out_error,
    uint32_t max_dimension) {
    out_img = DecodedRgbaImage{};
    if (utf8_path.empty()) {
        if (out_error) *out_error = "Empty image path";
        return false;
    }

    IWICImagingFactory* factory = GetThreadLocalWicState().Get();
    if (!factory) {
        if (out_error) *out_error = "Failed to initialize WIC imaging factory";
        return false;
    }

    const std::wstring wpath = Utf8ToWide(utf8_path);
    ComPtr<IWICBitmapDecoder> decoder;
    HRESULT hr = factory->CreateDecoderFromFilename(
        wpath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, decoder.put());
    if (FAILED(hr) || !decoder) {
        if (out_error) *out_error = "WIC failed to open image: " + utf8_path;
        return false;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, frame.put());
    if (FAILED(hr) || !frame) {
        if (out_error) *out_error = "WIC failed to decode frame 0";
        return false;
    }

    UINT w = 0, h = 0;
    hr = frame->GetSize(&w, &h);
    const UINT limit = (max_dimension > 0u && max_dimension <= 8192u) ? max_dimension : 8192u;
    if (FAILED(hr) || w == 0 || h == 0 || w > limit || h > limit) {
        if (out_error) *out_error = "Invalid image dimensions";
        return false;
    }

    ComPtr<IWICFormatConverter> converter;
    hr = factory->CreateFormatConverter(converter.put());
    if (FAILED(hr) || !converter) {
        if (out_error) *out_error = "WIC failed to create format converter";
        return false;
    }

    hr = converter->Initialize(
        frame.get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) {
        if (out_error) *out_error = "WIC failed to convert image to RGBA8";
        return false;
    }

    const UINT stride = w * 4;
    std::vector<uint8_t> pixels(static_cast<size_t>(stride) * h);
    hr = converter->CopyPixels(nullptr, stride, static_cast<UINT>(pixels.size()), pixels.data());
    if (FAILED(hr)) {
        if (out_error) *out_error = "WIC CopyPixels failed";
        return false;
    }

    out_img.width = w;
    out_img.height = h;
    out_img.rgba = std::move(pixels);
    return true;
}

SpfResourceManager::~SpfResourceManager() {
    ReleaseAll();
}

void SpfResourceManager::SetAssetsRootDir(const std::string& assets_root_dir) {
    std::lock_guard<std::mutex> lk(mu_);
    assets_root_dir_ = assets_root_dir;
}

void SpfResourceManager::SetGpuUploader(IGpuTextureUploader* uploader) {
    std::lock_guard<std::mutex> lk(mu_);
    if (gpu_uploader_ && !retired_gpu_textures_.empty()) {
        for (const auto& h : retired_gpu_textures_) {
            if (h.IsValid()) gpu_uploader_->ReleaseTexture(h);
        }
        retired_gpu_textures_.clear();
    }
    gpu_uploader_ = uploader;
    if (gpu_uploader_) {
        // Retry icons that failed earlier only because no GPU uploader was attached yet.
        for (auto it = cache_.begin(); it != cache_.end(); ) {
            if (it->second.failed) it = cache_.erase(it);
            else ++it;
        }
    }
}

void SpfResourceManager::BeginFrame() {
    std::lock_guard<std::mutex> lk(mu_);
    ++frame_epoch_;
    if (gpu_uploader_ && !retired_gpu_textures_.empty()) {
        for (const auto& h : retired_gpu_textures_) {
            if (h.IsValid()) gpu_uploader_->ReleaseTexture(h);
        }
        retired_gpu_textures_.clear();
    }
}

void SpfResourceManager::SetMaxGpuBytes(size_t max_bytes) {
    std::lock_guard<std::mutex> lk(mu_);
    max_gpu_bytes_ = std::max<size_t>(max_bytes, 64u * 1024u);
    EvictLruToBudgetLocked(0);
}

size_t SpfResourceManager::TotalGpuBytes() const {
    std::lock_guard<std::mutex> lk(mu_);
    return total_gpu_bytes_;
}

size_t SpfResourceManager::CachedCount() const {
    std::lock_guard<std::mutex> lk(mu_);
    return cache_.size();
}

void SpfResourceManager::EvictLruToBudgetLocked(size_t incoming_bytes) {
    while (total_gpu_bytes_ + incoming_bytes > max_gpu_bytes_) {
        auto victim = cache_.end();
        uint64_t oldest_seq = UINT64_MAX;
        for (auto it = cache_.begin(); it != cache_.end(); ++it) {
            if (!it->second.failed && it->second.gpu.IsValid() && it->second.gpu_bytes > 0 &&
                (frame_epoch_ == 0 || it->second.last_use_frame != frame_epoch_) &&
                it->second.last_use_seq < oldest_seq) {
                oldest_seq = it->second.last_use_seq;
                victim = it;
            }
        }
        if (victim == cache_.end()) break;
        if (gpu_uploader_ && victim->second.gpu.IsValid()) {
            if (frame_epoch_ > 0) {
                retired_gpu_textures_.push_back(victim->second.gpu);
            } else {
                gpu_uploader_->ReleaseTexture(victim->second.gpu);
            }
        }
        const size_t freed = static_cast<size_t>(victim->second.gpu_bytes);
        total_gpu_bytes_ = (total_gpu_bytes_ >= freed) ? (total_gpu_bytes_ - freed) : 0;
        cache_.erase(victim);
    }
}

bool SpfResourceManager::IsSafeRelativePath(std::string_view rel) {
    if (rel.empty()) return false;
    if (rel[0] == '/' || rel[0] == '\\') return false;
    if (rel.size() >= 2 && rel[1] == ':') return false; // Drive letter
    size_t pos = 0;
    while (pos <= rel.size()) {
        size_t next = rel.find_first_of("/\\", pos);
        if (next == std::string_view::npos) next = rel.size();
        const std::string_view seg = rel.substr(pos, next - pos);
        if (seg == "..") return false;
        if (next == rel.size()) break;
        pos = next + 1;
    }
    return true;
}

std::string SpfResourceManager::JoinPath(std::string_view a, std::string_view b) {
    if (a.empty()) return std::string(b);
    if (b.empty()) return std::string(a);
    std::string out(a);
    while (!out.empty() && (out.back() == '/' || out.back() == '\\')) out.pop_back();
    out.push_back('\\');
    size_t start = 0;
    while (start < b.size() && (b[start] == '/' || b[start] == '\\')) ++start;
    for (size_t i = start; i < b.size(); ++i) {
        out.push_back(b[i] == '/' ? '\\' : b[i]);
    }
    return out;
}

bool SpfResourceManager::TryStatFile(const std::string& path, uint64_t& out_size, int64_t& out_mtime) {
    std::error_code ec;
    const std::filesystem::path p(Utf8ToWide(path));
    if (!std::filesystem::is_regular_file(p, ec) || ec) return false;
    out_size = static_cast<uint64_t>(std::filesystem::file_size(p, ec));
    if (ec) return false;
    const auto ft = std::filesystem::last_write_time(p, ec);
    if (ec) return false;
    out_mtime = static_cast<int64_t>(ft.time_since_epoch().count());
    return true;
}

bool SpfResourceManager::ResolveIconTarget(
    std::string_view icon_ref,
    std::string_view mod_dir,
    std::string& out_logical_key,
    std::string& out_ue_path,
    std::string& out_disk_path,
    IconResolutionSource& out_disk_source) const {
    out_logical_key.clear();
    out_ue_path.clear();
    out_disk_path.clear();
    out_disk_source = IconResolutionSource::None;

    const std::string ref = TrimCopy(icon_ref);
    if (ref.empty()) return false;

    // Case 1: Explicit UE logical asset path (/Game/...)
    if (ref[0] == '/') {
        out_ue_path = NormalizeUePath(ref);
        out_logical_key = "ue:" + ToLowerAscii(out_ue_path);
        // If it references a built-in ModHub icon (/Game/ModHub/Core/IC_Mod_*), also allow external PNG fallback
        const size_t slash = out_ue_path.find_last_of('/');
        const std::string_view stem =
            (slash == std::string::npos) ? std::string_view(out_ue_path) : std::string_view(out_ue_path).substr(slash + 1);
        const std::string builtin_file = ResolveBuiltinIconFilename(stem);
        if (!builtin_file.empty()) {
            out_disk_path = JoinPath(JoinPath(assets_root_dir_, "icons\\builtin"), builtin_file);
            out_disk_source = IconResolutionSource::ExternalBuiltinDds;
        }
        return true;
    }

    // Case 2: Built-in ModHub icon key (e.g. "coat" or "IC_Mod_Coat")
    if (const auto* bi = FindBuiltinIcon(ref)) {
        out_ue_path = ResolveBuiltinIconUePath(bi->key);
        out_logical_key = "builtin:" + std::string(bi->key);
        out_disk_path = JoinPath(JoinPath(assets_root_dir_, "icons\\builtin"), std::string(bi->ue_name) + ".dds");
        out_disk_source = IconResolutionSource::ExternalBuiltinDds;
        return true;
    }

    // Case 3: Mod-local relative DDS/PNG path (e.g. "icons/ribbon_thumb.dds" or "icons/ribbon_thumb.png")
    if (!mod_dir.empty() && IsSafeRelativePath(ref)) {
        out_disk_path = JoinPath(mod_dir, ref);
        out_logical_key = "mod:" + ToLowerAscii(out_disk_path);
        out_disk_source = HasDdsExtension(out_disk_path)
                              ? IconResolutionSource::ExternalModDds
                              : IconResolutionSource::ExternalModPng;
        return true;
    }

    return false;
}

const ResolvedIconInfo* SpfResourceManager::LoadIconNowLocked(
    const std::string& logical_key,
    const std::string& ue_path,
    const std::string& disk_path,
    IconResolutionSource disk_source,
    uint64_t current_generation) {
    ResolvedIconInfo info;
    info.logical_key = logical_key;
    info.generation = current_generation;
    info.last_use_seq = ++use_seq_;
    info.last_use_frame = frame_epoch_;

    // Priority 1: Pre-baked .dds direct GPU upload (explicit .dds or .dds sibling of .png; ZERO CPU decode/mipmap!)
    if (!disk_path.empty() && gpu_uploader_) {
        const bool explicit_dds = HasDdsExtension(disk_path);
        const std::string dds_path = explicit_dds ? disk_path : MakeDdsSiblingPath(disk_path);
        uint64_t fsize = 0;
        int64_t fmtime = 0;
        if (TryStatFile(dds_path, fsize, fmtime) && fsize <= kMaxIconFileBytes) {
            PrebakedDdsTexture dds;
            if (LoadPrebakedDdsFile(dds_path, dds) && dds.Valid() &&
                dds.width <= kMaxIconDimension && dds.height <= kMaxIconDimension) {
                const size_t bytes_needed = std::max<size_t>(dds.payload.size(), 4096u);
                EvictLruToBudgetLocked(bytes_needed);
                GpuTextureHandle h;
                if (gpu_uploader_->UploadPrebakedDds(dds, h) && h.IsValid()) {
                    info.resolved_path = dds_path;
                    info.source = (disk_source == IconResolutionSource::ExternalBuiltinPng ||
                                   disk_source == IconResolutionSource::ExternalBuiltinDds)
                                      ? IconResolutionSource::ExternalBuiltinDds
                                      : IconResolutionSource::ExternalModDds;
                    info.gpu = h;
                    info.file_size = fsize;
                    info.file_mtime = fmtime;
                    info.gpu_bytes = bytes_needed;
                    if (auto old = cache_.find(logical_key); old != cache_.end() && old->second.gpu.IsValid()) {
                        gpu_uploader_->ReleaseTexture(old->second.gpu);
                        const size_t prev_b = static_cast<size_t>(old->second.gpu_bytes);
                        total_gpu_bytes_ = (total_gpu_bytes_ >= prev_b) ? (total_gpu_bytes_ - prev_b) : 0;
                    }
                    total_gpu_bytes_ += bytes_needed;
                    auto [ins_it, _] = cache_.insert_or_assign(logical_key, std::move(info));
                    return &ins_it->second;
                }
            }
        }

        // Priority 2: External loose PNG/JPG/BMP fallback (single-mip direct upload; ZERO runtime CPU mipmaps!)
        // When disk_path is an explicit .dds (e.g. builtin IC_Mod_*.dds) that doesn't exist on disk,
        // also check the sibling .png so builtin/mod PNG fallbacks actually work!
        std::string wic_path = disk_path;
        IconResolutionSource wic_source = disk_source;
        if (explicit_dds) {
            const size_t dot = disk_path.find_last_of('.');
            if (dot != std::string::npos) {
                wic_path = disk_path.substr(0, dot) + ".png";
            } else {
                wic_path.clear();
            }
            wic_source = (disk_source == IconResolutionSource::ExternalBuiltinDds)
                             ? IconResolutionSource::ExternalBuiltinPng
                             : IconResolutionSource::ExternalModPng;
        }
        if (!wic_path.empty() && TryStatFile(wic_path, fsize, fmtime) && fsize <= kMaxIconFileBytes) {
            DecodedRgbaImage img;
            if (DecodeImageFileWic(wic_path, img, nullptr, kMaxIconDimension) && img.Valid() &&
                img.width <= kMaxIconDimension && img.height <= kMaxIconDimension) {
                const size_t bytes_needed = std::max<size_t>(img.rgba.size(), 4096u);
                EvictLruToBudgetLocked(bytes_needed);
                GpuTextureHandle h;
                if (gpu_uploader_->UploadRgba8(img, h) && h.IsValid()) {
                    info.resolved_path = wic_path;
                    info.source = wic_source;
                    info.gpu = h;
                    info.file_size = fsize;
                    info.file_mtime = fmtime;
                    info.gpu_bytes = bytes_needed;
                    if (auto old = cache_.find(logical_key); old != cache_.end() && old->second.gpu.IsValid()) {
                        gpu_uploader_->ReleaseTexture(old->second.gpu);
                        const size_t prev_b = static_cast<size_t>(old->second.gpu_bytes);
                        total_gpu_bytes_ = (total_gpu_bytes_ >= prev_b) ? (total_gpu_bytes_ - prev_b) : 0;
                    }
                    total_gpu_bytes_ += bytes_needed;
                    auto [ins_it, _] = cache_.insert_or_assign(logical_key, std::move(info));
                    return &ins_it->second;
                }
            }
        }
    }

    // Negative cache per generation (cleared on F10 RefreshOnGeneration)
    info.failed = true;
    info.resolved_path = !disk_path.empty() ? disk_path : ue_path;
    cache_.insert_or_assign(logical_key, std::move(info));
    return nullptr;
}

const ResolvedIconInfo* SpfResourceManager::AcquireIcon(
    std::string_view icon_ref,
    std::string_view mod_dir,
    uint64_t current_generation) {
    std::string logical_key, ue_path, disk_path;
    IconResolutionSource disk_source = IconResolutionSource::None;
    std::lock_guard<std::mutex> lk(mu_);
    if (!ResolveIconTarget(icon_ref, mod_dir, logical_key, ue_path, disk_path, disk_source)) {
        return nullptr;
    }

    auto it = cache_.find(logical_key);
    if (it != cache_.end()) {
        if (current_generation != 0) it->second.generation = current_generation;
        it->second.last_use_seq = ++use_seq_;
        it->second.last_use_frame = frame_epoch_;
        return it->second.failed ? nullptr : &it->second;
    }

    if (deferred_load_mode_) {
        if (pending_keys_.insert(logical_key).second) {
            pending_loads_.push_back(PendingIconLoad{
                std::move(logical_key), std::move(ue_path), std::move(disk_path), disk_source, current_generation});
        }
        return nullptr;
    }

    return LoadIconNowLocked(logical_key, ue_path, disk_path, disk_source, current_generation);
}

size_t SpfResourceManager::FlushPendingLoads(uint64_t current_generation) {
    std::vector<PendingIconLoad> batch;
    bool has_uploader = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (pending_loads_.empty()) return 0;
        batch.swap(pending_loads_);
        pending_keys_.clear();
        has_uploader = (gpu_uploader_ != nullptr);
    }

    struct DecodedPending {
        PendingIconLoad req;
        bool is_dds = false;
        bool has_data = false;
        std::string resolved_path;
        IconResolutionSource resolved_source = IconResolutionSource::None;
        uint64_t fsize = 0;
        int64_t fmtime = 0;
        PrebakedDdsTexture dds;
        DecodedRgbaImage img;
    };

    // Perform ALL filesystem stat + DDS/WIC CPU decoding OFF-LOCK!
    std::vector<DecodedPending> decoded;
    decoded.reserve(batch.size());
    for (auto& item : batch) {
        DecodedPending dp;
        dp.req = std::move(item);
        if (has_uploader && !dp.req.disk_path.empty()) {
            const bool explicit_dds = HasDdsExtension(dp.req.disk_path);
            const std::string dds_path = explicit_dds ? dp.req.disk_path : MakeDdsSiblingPath(dp.req.disk_path);
            uint64_t fsize = 0;
            int64_t fmtime = 0;
            if (TryStatFile(dds_path, fsize, fmtime) && fsize <= kMaxIconFileBytes) {
                if (LoadPrebakedDdsFile(dds_path, dp.dds) && dp.dds.Valid() &&
                    dp.dds.width <= kMaxIconDimension && dp.dds.height <= kMaxIconDimension) {
                    dp.is_dds = true;
                    dp.has_data = true;
                    dp.resolved_path = dds_path;
                    dp.resolved_source = (dp.req.disk_source == IconResolutionSource::ExternalBuiltinPng ||
                                          dp.req.disk_source == IconResolutionSource::ExternalBuiltinDds)
                                             ? IconResolutionSource::ExternalBuiltinDds
                                             : IconResolutionSource::ExternalModDds;
                    dp.fsize = fsize;
                    dp.fmtime = fmtime;
                }
            }
            if (!dp.has_data) {
                std::string wic_path = dp.req.disk_path;
                IconResolutionSource wic_source = dp.req.disk_source;
                if (explicit_dds) {
                    const size_t dot = dp.req.disk_path.find_last_of('.');
                    wic_path = (dot != std::string::npos) ? (dp.req.disk_path.substr(0, dot) + ".png") : std::string{};
                    wic_source = (dp.req.disk_source == IconResolutionSource::ExternalBuiltinDds)
                                     ? IconResolutionSource::ExternalBuiltinPng
                                     : IconResolutionSource::ExternalModPng;
                }
                if (!wic_path.empty() && TryStatFile(wic_path, fsize, fmtime) && fsize <= kMaxIconFileBytes) {
                    if (DecodeImageFileWic(wic_path, dp.img, nullptr, kMaxIconDimension) && dp.img.Valid() &&
                        dp.img.width <= kMaxIconDimension && dp.img.height <= kMaxIconDimension) {
                        dp.is_dds = false;
                        dp.has_data = true;
                        dp.resolved_path = std::move(wic_path);
                        dp.resolved_source = wic_source;
                        dp.fsize = fsize;
                        dp.fmtime = fmtime;
                    }
                }
            }
        }
        decoded.push_back(std::move(dp));
    }

    size_t loaded_ok = 0;
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& dp : decoded) {
        if (cache_.find(dp.req.logical_key) != cache_.end()) continue;
        const uint64_t gen = (current_generation != 0) ? current_generation : dp.req.generation;
        ResolvedIconInfo info;
        info.logical_key = dp.req.logical_key;
        info.generation = gen;
        info.last_use_seq = ++use_seq_;
        info.last_use_frame = frame_epoch_;

        if (dp.has_data && gpu_uploader_) {
            const size_t bytes_needed = dp.is_dds
                                            ? std::max<size_t>(dp.dds.payload.size(), 4096u)
                                            : std::max<size_t>(dp.img.rgba.size(), 4096u);
            EvictLruToBudgetLocked(bytes_needed);
            GpuTextureHandle h;
            const bool up_ok = dp.is_dds
                                   ? (gpu_uploader_->UploadPrebakedDds(dp.dds, h) && h.IsValid())
                                   : (gpu_uploader_->UploadRgba8(dp.img, h) && h.IsValid());
            if (up_ok) {
                info.resolved_path = std::move(dp.resolved_path);
                info.source = dp.resolved_source;
                info.gpu = h;
                info.file_size = dp.fsize;
                info.file_mtime = dp.fmtime;
                info.gpu_bytes = bytes_needed;
                total_gpu_bytes_ += bytes_needed;
                cache_.insert_or_assign(dp.req.logical_key, std::move(info));
                ++loaded_ok;
                continue;
            }
        }

        info.failed = true;
        info.resolved_path = !dp.req.disk_path.empty() ? dp.req.disk_path : dp.req.ue_path;
        cache_.insert_or_assign(dp.req.logical_key, std::move(info));
    }
    return loaded_ok;
}

size_t SpfResourceManager::RefreshOnGeneration(uint64_t new_generation) {
    std::lock_guard<std::mutex> lk(mu_);
    pending_loads_.clear();
    pending_keys_.clear();
    size_t evicted = 0;
    for (auto it = cache_.begin(); it != cache_.end(); ) {
        auto& info = it->second;
        bool should_evict = false;

        const bool is_disk_external =
            info.source == IconResolutionSource::ExternalModPng ||
            info.source == IconResolutionSource::ExternalBuiltinPng ||
            info.source == IconResolutionSource::ExternalModDds ||
            info.source == IconResolutionSource::ExternalBuiltinDds;
        const bool is_mod_external =
            info.source == IconResolutionSource::ExternalModPng ||
            info.source == IconResolutionSource::ExternalModDds;

        if (info.failed) {
            should_evict = true; // Retry previously failed icons on F10!
        } else if (is_disk_external) {
            uint64_t cur_size = 0;
            int64_t cur_mtime = 0;
            if (!TryStatFile(info.resolved_path, cur_size, cur_mtime) ||
                cur_size != info.file_size || cur_mtime != info.file_mtime) {
                should_evict = true;
            }
        }

        if (!should_evict && new_generation > info.generation + 2 && is_mod_external) {
            should_evict = true; // Retire unused mod-local thumbnails after 2 generations
        }

        if (should_evict) {
            if (gpu_uploader_ && info.gpu.IsValid()) {
                gpu_uploader_->ReleaseTexture(info.gpu);
            }
            const size_t freed = static_cast<size_t>(info.gpu_bytes);
            total_gpu_bytes_ = (total_gpu_bytes_ >= freed) ? (total_gpu_bytes_ - freed) : 0;
            it = cache_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    return evicted;
}

void SpfResourceManager::ReleaseAll() {
    std::lock_guard<std::mutex> lk(mu_);
    pending_loads_.clear();
    pending_keys_.clear();
    if (gpu_uploader_) {
        for (const auto& h : retired_gpu_textures_) {
            if (h.IsValid()) gpu_uploader_->ReleaseTexture(h);
        }
        for (const auto& [_, info] : cache_) {
            if (info.gpu.IsValid()) {
                gpu_uploader_->ReleaseTexture(info.gpu);
            }
        }
    }
    retired_gpu_textures_.clear();
    cache_.clear();
    total_gpu_bytes_ = 0;
}

size_t SpfResourceManager::UploadedGpuCount() const {
    std::lock_guard<std::mutex> lk(mu_);
    size_t count = 0;
    for (const auto& [_, info] : cache_) {
        if (!info.failed && info.gpu.IsValid()) ++count;
    }
    return count;
}

} // namespace spf
