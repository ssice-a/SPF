#pragma once

#include "assets/spf_image_wic.h"
#include "core/spf_types.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace spf {

struct GpuTextureHandle {
    uint64_t texture_id = 0; // ImTextureID (D3D11 SRV pointer, DX12 GPU descriptor handle, or test ID)
    uint32_t width = 0;
    uint32_t height = 0;

    bool IsValid() const { return texture_id != 0; }
};

// Pluggable GPU uploader (D3D11 SRV uploader in production; lightweight counter in headless UI tests).
class IGpuTextureUploader {
public:
    virtual ~IGpuTextureUploader() = default;
    virtual bool UploadRgba8(const DecodedRgbaImage& img, GpuTextureHandle& out_handle) = 0;
    virtual bool UploadPrebakedDds(const PrebakedDdsTexture& /*dds*/, GpuTextureHandle& out_handle) {
        out_handle = GpuTextureHandle{};
        return false;
    }
    virtual void ReleaseTexture(const GpuTextureHandle& handle) = 0;
};

enum class IconResolutionSource : uint8_t {
    None = 0,
    ExternalBuiltinPng, // SPF/assets/icons/builtin/IC_Mod_*.png (single-mip fallback)
    ExternalModPng,     // <ModDir>/icons/*.png (single-mip fallback)
    ExternalBuiltinDds, // SPF/assets/icons/builtin/IC_Mod_*.dds (pre-baked GPU direct upload)
    ExternalModDds,     // <ModDir>/icons/*.dds (pre-baked GPU direct upload)
};

struct ResolvedIconInfo {
    std::string logical_key;
    std::string resolved_path;
    IconResolutionSource source = IconResolutionSource::None;
    GpuTextureHandle gpu;
    uint64_t generation = 0;
    uint64_t file_size = 0;
    int64_t file_mtime = 0;
    uint64_t gpu_bytes = 0;
    uint64_t last_use_seq = 0;
    uint64_t last_use_frame = 0;
    bool failed = false;
};

// External icon resource manager for the standalone INS overlay window:
//   - ZERO art assets compiled into SPF.asi
//   - Priority 1: Pre-baked .dds direct GPU upload (BC7/BC3/BC1/RGBA8/BGRA8, zero CPU decode/mipmap)
//   - Priority 2: External loose .png single-mip fallback via WIC (zero runtime CPU mipmap generation)
//   - Note: In-world 3D textures & custom UMG WBP_* textures live directly in UE Paks (/Game/...) and are
//     resolved natively by UE via SpfUe54LiveBridge::SetMaterialTextureParam / UMG without crossing DX12<->D3D11.
//   - Optional deferred off-lock loading mode (AcquireIcon stays O(1) under runtime_mutex_; FlushPendingLoads runs off-lock)
//   - Generation-based eviction on F10 reload (releases unused GPU descriptors cleanly)
class SpfResourceManager {
public:
    SpfResourceManager() = default;
    ~SpfResourceManager();

    SpfResourceManager(const SpfResourceManager&) = delete;
    SpfResourceManager& operator=(const SpfResourceManager&) = delete;

    void SetAssetsRootDir(const std::string& assets_root_dir);
    void SetGpuUploader(IGpuTextureUploader* uploader);
    // Advance UI render frame epoch: releases GPU textures retired on prior frames and protects
    // pointers/textures acquired during the current frame from same-frame LRU eviction UAF.
    void BeginFrame();

    // When enabled, AcquireIcon() NEVER performs disk/WIC/GPU I/O on cache miss; it queues the icon
    // for FlushPendingLoads(), which runs on the UI thread AFTER runtime_mutex_ is released.
    void SetDeferredLoadMode(bool enabled) {
        std::lock_guard<std::mutex> lk(mu_);
        deferred_load_mode_ = enabled;
    }
    bool IsDeferredLoadMode() const {
        std::lock_guard<std::mutex> lk(mu_);
        return deferred_load_mode_;
    }
    size_t PendingLoadCount() const {
        std::lock_guard<std::mutex> lk(mu_);
        return pending_loads_.size();
    }
    size_t FlushPendingLoads(uint64_t current_generation);

    // Resolve and lazily load an icon reference (builtin key e.g. "coat", UE path "/Game/...",
    // or mod-relative DDS/PNG path "icons/ribbon.dds"). Rejects path traversal ("..").
    const ResolvedIconInfo* AcquireIcon(
        std::string_view icon_ref,
        std::string_view mod_dir = {},
        uint64_t current_generation = 0);

    // Inspect purely logical path mapping without triggering GPU upload (for diagnostics/tests).
    bool ResolveIconTarget(
        std::string_view icon_ref,
        std::string_view mod_dir,
        std::string& out_logical_key,
        std::string& out_ue_path,
        std::string& out_disk_path,
        IconResolutionSource& out_disk_source) const;

    // F10 reload: release failed cache entries and evict textures whose files changed or belong to retired generations.
    size_t RefreshOnGeneration(uint64_t new_generation);

    // Shutdown: release every GPU descriptor we uploaded (never releases UE-owned textures).
    void ReleaseAll();

    // Enforce bounded GPU texture memory budget (default 64 MB LRU eviction).
    void SetMaxGpuBytes(size_t max_bytes);
    size_t MaxGpuBytes() const {
        std::lock_guard<std::mutex> lk(mu_);
        return max_gpu_bytes_;
    }
    size_t TotalGpuBytes() const;

    size_t CachedCount() const;
    size_t UploadedGpuCount() const;

private:
    struct PendingIconLoad {
        std::string logical_key;
        std::string ue_path;
        std::string disk_path;
        IconResolutionSource disk_source = IconResolutionSource::None;
        uint64_t generation = 0;
    };

    const ResolvedIconInfo* LoadIconNowLocked(
        const std::string& logical_key,
        const std::string& ue_path,
        const std::string& disk_path,
        IconResolutionSource disk_source,
        uint64_t current_generation);
    void EvictLruToBudgetLocked(size_t incoming_bytes);

    static bool TryStatFile(const std::string& path, uint64_t& out_size, int64_t& out_mtime);
    static bool IsSafeRelativePath(std::string_view rel);
    static std::string JoinPath(std::string_view a, std::string_view b);

    mutable std::mutex mu_;
    std::string assets_root_dir_ = "assets";
    IGpuTextureUploader* gpu_uploader_ = nullptr;
    bool deferred_load_mode_ = false;
    size_t max_gpu_bytes_ = 64u * 1024u * 1024u; // 64 MB LRU VRAM ceiling
    size_t total_gpu_bytes_ = 0;
    uint64_t use_seq_ = 0;
    uint64_t frame_epoch_ = 0;
    std::unordered_map<std::string, ResolvedIconInfo> cache_;
    std::vector<GpuTextureHandle> retired_gpu_textures_;
    std::vector<PendingIconLoad> pending_loads_;
    std::unordered_set<std::string> pending_keys_;
};

} // namespace spf
