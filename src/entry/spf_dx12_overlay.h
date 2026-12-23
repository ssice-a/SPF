#pragma once

#include "assets/spf_resource_manager.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdint>
#include <string>
#include <vector>

namespace spf {

// Clean DX12 Overlay & SRV Descriptor Heap host for ImGui 1.93.2:
//   - Manages external PNG icon GPU uploads (zero embedded DLL art!)
//   - Loads external system/user fonts (e.g. C:\Windows\Fonts\msyh.ttc) with dynamic CJK glyph atlas
//   - Per-frame GPU fence sync + clean ResizeBuffers teardown & recreation without leaking descriptors
class SpfDx12Overlay : public IGpuTextureUploader {
public:
    SpfDx12Overlay() = default;
    ~SpfDx12Overlay() override { Shutdown(); }

    SpfDx12Overlay(const SpfDx12Overlay&) = delete;
    SpfDx12Overlay& operator=(const SpfDx12Overlay&) = delete;

    bool Initialize(IDXGISwapChain3* swap_chain, ID3D12CommandQueue* cmd_queue, HWND hwnd);
    bool LoadExternalFont(const std::string& preferred_font_path, float font_size);
    void OnBeforeResize();
    bool OnAfterResize(IDXGISwapChain3* swap_chain);
    void BeginFrame();
    void EndFrameAndRender(IDXGISwapChain3* swap_chain, const float* clear_rgba = nullptr);
    void WaitForGpuIdle();
    void Shutdown();

    bool IsInitialized() const { return initialized_; }

    // IGpuTextureUploader: lazily uploads external PNG/DDS icons to dedicated SRV slots
    bool UploadRgba8(const DecodedRgbaImage& img, GpuTextureHandle& out_handle) override;
    bool UploadPrebakedDds(const PrebakedDdsTexture& dds, GpuTextureHandle& out_handle) override;
    void ReleaseTexture(const GpuTextureHandle& handle) override;

private:
    struct FrameContext {
        ID3D12CommandAllocator* allocator = nullptr;
        ID3D12Resource* back_buffer = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle{};
        uint64_t fence_value = 0;
    };

    struct UploadedTexSlot {
        ID3D12Resource* resource = nullptr;
        uint32_t descriptor_index = 0;
        bool in_use = false;
    };

    bool CreateRenderTargets(IDXGISwapChain3* swap_chain);
    void ReleaseRenderTargets();

    bool initialized_ = false;
    HWND hwnd_ = nullptr;
    ID3D12Device* device_ = nullptr;
    ID3D12CommandQueue* cmd_queue_ = nullptr;
    ID3D12GraphicsCommandList* cmd_list_ = nullptr;
    ID3D12DescriptorHeap* rtv_heap_ = nullptr;
    ID3D12DescriptorHeap* srv_heap_ = nullptr;
    ID3D12Fence* fence_ = nullptr;
    HANDLE fence_event_ = nullptr;
    uint64_t next_fence_value_ = 1;
    uint32_t rtv_desc_size_ = 0;
    uint32_t srv_desc_size_ = 0;
    uint32_t max_srv_slots_ = 256;
    std::vector<FrameContext> frames_;
    std::vector<UploadedTexSlot> tex_slots_;
};

} // namespace spf
