#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace spf {

struct DecodedRgbaImage {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> rgba; // 4 bytes per pixel (R8G8B8A8_UNORM)

    bool Valid() const {
        return width > 0 && height > 0 && rgba.size() == static_cast<size_t>(width) * height * 4;
    }
};

struct PrebakedDdsMip {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t row_pitch = 0;
    uint32_t slice_pitch = 0;
    size_t data_offset = 0;
    size_t data_size = 0;
};

// Pre-baked GPU texture loaded directly from a .dds file (BC7/BC3/BC1/BC5/RGBA8/BGRA8, optional mip chain).
// Uploaded straight to GPU with ZERO CPU decompression and ZERO runtime mipmap generation!
struct PrebakedDdsTexture {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t dxgi_format = 0; // Matches DXGI_FORMAT numeric enum without pulling dxgiformat.h into core headers
    uint32_t mip_count = 0;
    std::vector<PrebakedDdsMip> mips;
    std::vector<uint8_t> payload;

    bool Valid() const {
        return width > 0 && height > 0 && dxgi_format != 0 &&
               mip_count > 0 && mips.size() == mip_count && !payload.empty();
    }
};

// Parses a pre-baked .dds file (legacy DXT1/DXT5/RGBA8/BGRA8 or DX10 BC7/BC5/BC3/BC1/RGBA8/BGRA8)
// directly into GPU-ready subresource slices without CPU decode or runtime mip generation.
bool LoadPrebakedDdsFile(const std::string& utf8_path, PrebakedDdsTexture& out_dds, std::string* out_error = nullptr);

// Decodes an external PNG/JPG/BMP fallback file from disk to RGBA8 using Windows WIC (windowscodecs.dll).
// Zero third-party image decoders required and ZERO art embedded in SPF.asi.
// Pass max_dimension to reject oversized images BEFORE allocating the RGBA pixel buffer!
bool DecodeImageFileWic(
    const std::string& utf8_path,
    DecodedRgbaImage& out_img,
    std::string* out_error = nullptr,
    uint32_t max_dimension = 8192u);
// Release thread-local IWICImagingFactory cleanly BEFORE calling CoUninitialize() on that thread!
void ShutdownThreadLocalWic();

} // namespace spf
