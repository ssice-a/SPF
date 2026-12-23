#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "entry/spf_dx12_overlay.h"
#include "imgui.h"
#include "imgui_impl_dx12.h"
#include "imgui_impl_win32.h"

#include <algorithm>
#include <cstring>
#include <filesystem>

namespace spf {

bool SpfDx12Overlay::Initialize(IDXGISwapChain3* swap_chain, ID3D12CommandQueue* cmd_queue, HWND hwnd) {
    if (initialized_ || !swap_chain || !cmd_queue || !hwnd) return false;
    hwnd_ = hwnd;
    cmd_queue_ = cmd_queue;

    if (FAILED(swap_chain->GetDevice(IID_PPV_ARGS(&device_))) || !device_) return false;

    DXGI_SWAP_CHAIN_DESC sd{};
    if (FAILED(swap_chain->GetDesc(&sd))) return false;
    const uint32_t buf_count = sd.BufferCount > 0 ? sd.BufferCount : 2;

    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{};
    rtv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_desc.NumDescriptors = buf_count;
    rtv_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(device_->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtv_heap_)))) {
        Shutdown();
        return false;
    }
    rtv_desc_size_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    D3D12_DESCRIPTOR_HEAP_DESC srv_desc{};
    srv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srv_desc.NumDescriptors = max_srv_slots_;
    srv_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device_->CreateDescriptorHeap(&srv_desc, IID_PPV_ARGS(&srv_heap_)))) {
        Shutdown();
        return false;
    }
    srv_desc_size_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) {
        Shutdown();
        return false;
    }
    fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fence_event_) {
        Shutdown();
        return false;
    }
    next_fence_value_ = 1;

    // Slot 0..15 reserved for ImGui dynamic font/backend textures; 16..255 for external SPF icons
    tex_slots_.resize(max_srv_slots_);

    frames_.resize(buf_count);
    for (uint32_t i = 0; i < buf_count; ++i) {
        if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frames_[i].allocator)))) {
            Shutdown();
            return false;
        }
    }
    if (FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames_[0].allocator, nullptr,
                                          IID_PPV_ARGS(&cmd_list_)))) {
        Shutdown();
        return false;
    }
    cmd_list_->Close();

    if (!CreateRenderTargets(swap_chain)) {
        Shutdown();
        return false;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
#ifndef SPF_UI_TEST
    io.ConfigDebugHighlightIdConflicts = false;
#endif
    ImGui_ImplWin32_Init(hwnd_);

    ImGui_ImplDX12_InitInfo init_info{};
    init_info.Device = device_;
    init_info.CommandQueue = cmd_queue_;
    init_info.NumFramesInFlight = static_cast<int>(buf_count);
    init_info.RTVFormat = sd.BufferDesc.Format;
    init_info.DSVFormat = DXGI_FORMAT_UNKNOWN;
    init_info.SrvDescriptorHeap = srv_heap_;
    init_info.UserData = this;
    init_info.SrvDescriptorAllocFn = [](ImGui_ImplDX12_InitInfo* info,
                                        D3D12_CPU_DESCRIPTOR_HANDLE* out_cpu,
                                        D3D12_GPU_DESCRIPTOR_HANDLE* out_gpu) {
        auto* self = static_cast<SpfDx12Overlay*>(info->UserData);
        for (uint32_t i = 0; i < 16 && i < self->tex_slots_.size(); ++i) {
            if (!self->tex_slots_[i].in_use) {
                self->tex_slots_[i].in_use = true;
                self->tex_slots_[i].descriptor_index = i;
                out_cpu->ptr = self->srv_heap_->GetCPUDescriptorHandleForHeapStart().ptr +
                               static_cast<SIZE_T>(i) * self->srv_desc_size_;
                out_gpu->ptr = self->srv_heap_->GetGPUDescriptorHandleForHeapStart().ptr +
                               static_cast<UINT64>(i) * self->srv_desc_size_;
                return;
            }
        }
    };
    init_info.SrvDescriptorFreeFn = [](ImGui_ImplDX12_InitInfo* info,
                                       D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle,
                                       D3D12_GPU_DESCRIPTOR_HANDLE) {
        auto* self = static_cast<SpfDx12Overlay*>(info->UserData);
        const SIZE_T base = self->srv_heap_->GetCPUDescriptorHandleForHeapStart().ptr;
        if (cpu_handle.ptr >= base && self->srv_desc_size_ > 0) {
            const uint32_t idx = static_cast<uint32_t>((cpu_handle.ptr - base) / self->srv_desc_size_);
            if (idx < self->tex_slots_.size()) self->tex_slots_[idx].in_use = false;
        }
    };

    if (!ImGui_ImplDX12_Init(&init_info)) {
        Shutdown();
        return false;
    }

    initialized_ = true;
    return true;
}

bool SpfDx12Overlay::LoadExternalFont(const std::string& preferred_font_path, float font_size) {
    if (!initialized_) return false;
    const float px = (font_size >= 10.0f && font_size <= 40.0f) ? font_size : 16.0f;

    std::vector<std::string> candidates;
    if (!preferred_font_path.empty()) candidates.push_back(preferred_font_path);
    candidates.push_back("C:\\Windows\\Fonts\\msyh.ttc");
    candidates.push_back("C:\\Windows\\Fonts\\msyh.ttf");
    candidates.push_back("C:\\Windows\\Fonts\\simhei.ttf");
    candidates.push_back("C:\\Windows\\Fonts\\segoeui.ttf");

    ImGuiIO& io = ImGui::GetIO();
    std::error_code ec;
    for (const auto& path : candidates) {
        if (!std::filesystem::is_regular_file(path, ec) || ec) continue;
        ImFontConfig cfg;
        cfg.OversampleH = 2;
        cfg.OversampleV = 2;
        cfg.PixelSnapH = true;
        // ImGui 1.93.2 uses ImGuiBackendFlags_RendererHasTextures dynamic atlas: CJK glyphs load on demand!
        if (ImFont* f = io.Fonts->AddFontFromFileTTF(path.c_str(), px, &cfg)) {
            io.FontDefault = f;
            return true;
        }
    }
    return false;
}

bool SpfDx12Overlay::CreateRenderTargets(IDXGISwapChain3* swap_chain) {
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_cpu = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
    for (uint32_t i = 0; i < frames_.size(); ++i) {
        ID3D12Resource* bb = nullptr;
        if (FAILED(swap_chain->GetBuffer(i, IID_PPV_ARGS(&bb))) || !bb) return false;
        device_->CreateRenderTargetView(bb, nullptr, rtv_cpu);
        frames_[i].back_buffer = bb;
        frames_[i].rtv_handle = rtv_cpu;
        rtv_cpu.ptr += rtv_desc_size_;
    }
    return true;
}

void SpfDx12Overlay::ReleaseRenderTargets() {
    for (auto& f : frames_) {
        if (f.back_buffer) {
            f.back_buffer->Release();
            f.back_buffer = nullptr;
        }
    }
}

void SpfDx12Overlay::WaitForGpuIdle() {
    if (!cmd_queue_ || !fence_ || !fence_event_) return;
    const uint64_t val = next_fence_value_++;
    if (SUCCEEDED(cmd_queue_->Signal(fence_, val))) {
        if (fence_->GetCompletedValue() < val) {
            fence_->SetEventOnCompletion(val, fence_event_);
            WaitForSingleObject(fence_event_, 2000);
        }
    }
}

void SpfDx12Overlay::OnBeforeResize() {
    if (!initialized_) return;
    WaitForGpuIdle();
    ReleaseRenderTargets();
}

bool SpfDx12Overlay::OnAfterResize(IDXGISwapChain3* swap_chain) {
    if (!initialized_ || !swap_chain) return false;
    return CreateRenderTargets(swap_chain);
}

void SpfDx12Overlay::BeginFrame() {
    if (!initialized_) return;
    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
}

void SpfDx12Overlay::EndFrameAndRender(IDXGISwapChain3* swap_chain, const float* clear_rgba) {
    if (!initialized_ || !swap_chain) return;
    ImGui::Render();

    const uint32_t idx = swap_chain->GetCurrentBackBufferIndex();
    if (idx >= frames_.size()) return;
    auto& fc = frames_[idx];
    if (!fc.allocator || !fc.back_buffer) return;

    if (fence_ && fence_event_ && fc.fence_value > 0 && fence_->GetCompletedValue() < fc.fence_value) {
        fence_->SetEventOnCompletion(fc.fence_value, fence_event_);
        WaitForSingleObject(fence_event_, 2000);
    }

    fc.allocator->Reset();
    cmd_list_->Reset(fc.allocator, nullptr);

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = fc.back_buffer;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    cmd_list_->ResourceBarrier(1, &barrier);

    if (clear_rgba != nullptr) {
        cmd_list_->ClearRenderTargetView(fc.rtv_handle, clear_rgba, 0, nullptr);
    }
    cmd_list_->OMSetRenderTargets(1, &fc.rtv_handle, FALSE, nullptr);
    cmd_list_->SetDescriptorHeaps(1, &srv_heap_);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), cmd_list_);

    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    cmd_list_->ResourceBarrier(1, &barrier);
    cmd_list_->Close();

    ID3D12CommandList* lists[] = {cmd_list_};
    cmd_queue_->ExecuteCommandLists(1, lists);
    if (fence_) {
        const uint64_t val = next_fence_value_++;
        if (SUCCEEDED(cmd_queue_->Signal(fence_, val))) {
            fc.fence_value = val;
        }
    }
}

bool SpfDx12Overlay::UploadRgba8(const DecodedRgbaImage& img, GpuTextureHandle& out_handle) {
    out_handle = GpuTextureHandle{};
    if (!initialized_ || !device_ || !cmd_queue_ || !img.Valid()) return false;

    uint32_t slot_idx = 0;
    for (uint32_t i = 16; i < tex_slots_.size(); ++i) {
        if (!tex_slots_[i].in_use) {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx == 0) return false;

    // Single-level direct upload (MipLevels = 1; ZERO runtime CPU mipmap generation!).
    const UINT64 row_pitch = ((static_cast<UINT64>(img.width) * 4u) + 255u) & ~UINT64(255);
    const UINT64 upload_size = row_pitch * img.height;

    D3D12_HEAP_PROPERTIES default_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC tex_desc{};
    tex_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex_desc.Width = img.width;
    tex_desc.Height = img.height;
    tex_desc.DepthOrArraySize = 1;
    tex_desc.MipLevels = 1;
    tex_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex_desc.SampleDesc.Count = 1;
    tex_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

    ID3D12Resource* tex_res = nullptr;
    if (FAILED(device_->CreateCommittedResource(
            &default_heap, D3D12_HEAP_FLAG_NONE, &tex_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex_res))) ||
        !tex_res) {
        return false;
    }

    D3D12_HEAP_PROPERTIES upload_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC buf_desc{};
    buf_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf_desc.Width = upload_size;
    buf_desc.Height = 1;
    buf_desc.DepthOrArraySize = 1;
    buf_desc.MipLevels = 1;
    buf_desc.Format = DXGI_FORMAT_UNKNOWN;
    buf_desc.SampleDesc.Count = 1;
    buf_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ID3D12Resource* upload_buf = nullptr;
    if (FAILED(device_->CreateCommittedResource(
            &upload_heap, D3D12_HEAP_FLAG_NONE, &buf_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload_buf))) ||
        !upload_buf) {
        tex_res->Release();
        return false;
    }

    uint8_t* mapped = nullptr;
    if (SUCCEEDED(upload_buf->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) && mapped) {
        const size_t src_row = static_cast<size_t>(img.width) * 4u;
        for (uint32_t y = 0; y < img.height; ++y) {
            std::memcpy(mapped + static_cast<size_t>(y * row_pitch),
                        img.rgba.data() + static_cast<size_t>(y) * src_row, src_row);
        }
        upload_buf->Unmap(0, nullptr);
    }

    ID3D12CommandAllocator* up_alloc = nullptr;
    ID3D12GraphicsCommandList* up_list = nullptr;
    ID3D12Fence* up_fence = nullptr;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    bool copied = false;

    if (ev &&
        SUCCEEDED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&up_alloc))) &&
        SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, up_alloc, nullptr, IID_PPV_ARGS(&up_list))) &&
        SUCCEEDED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&up_fence)))) {
        D3D12_TEXTURE_COPY_LOCATION dst_loc{};
        dst_loc.pResource = tex_res;
        dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst_loc.SubresourceIndex = 0;

        D3D12_TEXTURE_COPY_LOCATION src_loc{};
        src_loc.pResource = upload_buf;
        src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src_loc.PlacedFootprint.Offset = 0;
        src_loc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        src_loc.PlacedFootprint.Footprint.Width = img.width;
        src_loc.PlacedFootprint.Footprint.Height = img.height;
        src_loc.PlacedFootprint.Footprint.Depth = 1;
        src_loc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(row_pitch);

        up_list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);

        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = tex_res;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        up_list->ResourceBarrier(1, &barrier);
        up_list->Close();

        ID3D12CommandList* lists[] = {up_list};
        cmd_queue_->ExecuteCommandLists(1, lists);
        cmd_queue_->Signal(up_fence, 1);
        up_fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, 2000);
        copied = true;
    }

    if (ev) CloseHandle(ev);
    if (up_fence) up_fence->Release();
    if (up_list) up_list->Release();
    if (up_alloc) up_alloc->Release();
    upload_buf->Release();

    if (!copied) {
        tex_res->Release();
        return false;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;

    D3D12_CPU_DESCRIPTOR_HANDLE cpu_h = srv_heap_->GetCPUDescriptorHandleForHeapStart();
    cpu_h.ptr += static_cast<SIZE_T>(slot_idx) * srv_desc_size_;
    device_->CreateShaderResourceView(tex_res, &srv, cpu_h);

    D3D12_GPU_DESCRIPTOR_HANDLE gpu_h = srv_heap_->GetGPUDescriptorHandleForHeapStart();
    gpu_h.ptr += static_cast<UINT64>(slot_idx) * srv_desc_size_;

    tex_slots_[slot_idx].resource = tex_res;
    tex_slots_[slot_idx].descriptor_index = slot_idx;
    tex_slots_[slot_idx].in_use = true;

    out_handle.texture_id = gpu_h.ptr;
    out_handle.width = img.width;
    out_handle.height = img.height;
    return true;
}

bool SpfDx12Overlay::UploadPrebakedDds(const PrebakedDdsTexture& dds, GpuTextureHandle& out_handle) {
    out_handle = GpuTextureHandle{};
    if (!initialized_ || !device_ || !cmd_queue_ || !dds.Valid()) return false;

    uint32_t slot_idx = 0;
    for (uint32_t i = 16; i < tex_slots_.size(); ++i) {
        if (!tex_slots_[i].in_use) {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx == 0) return false;

    const DXGI_FORMAT fmt = static_cast<DXGI_FORMAT>(dds.dxgi_format);
    D3D12_HEAP_PROPERTIES default_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC tex_desc{};
    tex_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex_desc.Width = dds.width;
    tex_desc.Height = dds.height;
    tex_desc.DepthOrArraySize = 1;
    tex_desc.MipLevels = static_cast<UINT16>(dds.mip_count);
    tex_desc.Format = fmt;
    tex_desc.SampleDesc.Count = 1;
    tex_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(dds.mip_count);
    std::vector<UINT> num_rows(dds.mip_count, 0);
    std::vector<UINT64> row_sizes(dds.mip_count, 0);
    UINT64 upload_size = 0;
    device_->GetCopyableFootprints(&tex_desc, 0, dds.mip_count, 0,
                                   footprints.data(), num_rows.data(), row_sizes.data(), &upload_size);
    if (upload_size == 0) return false;

    ID3D12Resource* tex_res = nullptr;
    if (FAILED(device_->CreateCommittedResource(
            &default_heap, D3D12_HEAP_FLAG_NONE, &tex_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex_res))) ||
        !tex_res) {
        return false;
    }

    D3D12_HEAP_PROPERTIES upload_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC buf_desc{};
    buf_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf_desc.Width = upload_size;
    buf_desc.Height = 1;
    buf_desc.DepthOrArraySize = 1;
    buf_desc.MipLevels = 1;
    buf_desc.Format = DXGI_FORMAT_UNKNOWN;
    buf_desc.SampleDesc.Count = 1;
    buf_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ID3D12Resource* upload_buf = nullptr;
    if (FAILED(device_->CreateCommittedResource(
            &upload_heap, D3D12_HEAP_FLAG_NONE, &buf_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload_buf))) ||
        !upload_buf) {
        tex_res->Release();
        return false;
    }

    uint8_t* mapped = nullptr;
    if (SUCCEEDED(upload_buf->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) && mapped) {
        for (uint32_t i = 0; i < dds.mip_count; ++i) {
            const auto& m = dds.mips[i];
            const size_t copy_bytes = static_cast<size_t>(row_sizes[i]) < m.row_pitch
                                          ? static_cast<size_t>(row_sizes[i])
                                          : static_cast<size_t>(m.row_pitch);
            uint8_t* dst_mip = mapped + footprints[i].Offset;
            const uint8_t* src_mip = dds.payload.data() + m.data_offset;
            for (UINT y = 0; y < num_rows[i]; ++y) {
                const size_t src_off = static_cast<size_t>(y) * m.row_pitch;
                if (src_off + copy_bytes > m.data_size) break;
                std::memcpy(dst_mip + static_cast<size_t>(y) * footprints[i].Footprint.RowPitch,
                            src_mip + src_off, copy_bytes);
            }
        }
        upload_buf->Unmap(0, nullptr);
    }

    ID3D12CommandAllocator* up_alloc = nullptr;
    ID3D12GraphicsCommandList* up_list = nullptr;
    ID3D12Fence* up_fence = nullptr;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    bool copied = false;

    if (ev &&
        SUCCEEDED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&up_alloc))) &&
        SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, up_alloc, nullptr, IID_PPV_ARGS(&up_list))) &&
        SUCCEEDED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&up_fence)))) {
        for (uint32_t i = 0; i < dds.mip_count; ++i) {
            D3D12_TEXTURE_COPY_LOCATION dst_loc{};
            dst_loc.pResource = tex_res;
            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst_loc.SubresourceIndex = i;

            D3D12_TEXTURE_COPY_LOCATION src_loc{};
            src_loc.pResource = upload_buf;
            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src_loc.PlacedFootprint = footprints[i];

            up_list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
        }

        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = tex_res;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        up_list->ResourceBarrier(1, &barrier);
        up_list->Close();

        ID3D12CommandList* lists[] = {up_list};
        cmd_queue_->ExecuteCommandLists(1, lists);
        cmd_queue_->Signal(up_fence, 1);
        up_fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, 2000);
        copied = true;
    }

    if (ev) CloseHandle(ev);
    if (up_fence) up_fence->Release();
    if (up_list) up_list->Release();
    if (up_alloc) up_alloc->Release();
    upload_buf->Release();

    if (!copied) {
        tex_res->Release();
        return false;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = fmt;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = dds.mip_count;

    D3D12_CPU_DESCRIPTOR_HANDLE cpu_h = srv_heap_->GetCPUDescriptorHandleForHeapStart();
    cpu_h.ptr += static_cast<SIZE_T>(slot_idx) * srv_desc_size_;
    device_->CreateShaderResourceView(tex_res, &srv, cpu_h);

    D3D12_GPU_DESCRIPTOR_HANDLE gpu_h = srv_heap_->GetGPUDescriptorHandleForHeapStart();
    gpu_h.ptr += static_cast<UINT64>(slot_idx) * srv_desc_size_;

    tex_slots_[slot_idx].resource = tex_res;
    tex_slots_[slot_idx].descriptor_index = slot_idx;
    tex_slots_[slot_idx].in_use = true;

    out_handle.texture_id = gpu_h.ptr;
    out_handle.width = dds.width;
    out_handle.height = dds.height;
    return true;
}

void SpfDx12Overlay::ReleaseTexture(const GpuTextureHandle& handle) {
    if (!handle.IsValid() || !srv_heap_ || srv_desc_size_ == 0) return;
    const UINT64 base = srv_heap_->GetGPUDescriptorHandleForHeapStart().ptr;
    if (handle.texture_id < base) return;
    const uint32_t idx = static_cast<uint32_t>((handle.texture_id - base) / srv_desc_size_);
    if (idx < tex_slots_.size() && tex_slots_[idx].in_use) {
        if (tex_slots_[idx].resource) {
            tex_slots_[idx].resource->Release();
            tex_slots_[idx].resource = nullptr;
        }
        tex_slots_[idx].in_use = false;
    }
}

void SpfDx12Overlay::Shutdown() {
    WaitForGpuIdle();
    if (initialized_) {
        ImGui_ImplDX12_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        initialized_ = false;
    }
    for (auto& s : tex_slots_) {
        if (s.resource) {
            s.resource->Release();
            s.resource = nullptr;
        }
        s.in_use = false;
    }
    ReleaseRenderTargets();
    for (auto& f : frames_) {
        if (f.allocator) {
            f.allocator->Release();
            f.allocator = nullptr;
        }
        f.fence_value = 0;
    }
    frames_.clear();
    if (fence_event_) { CloseHandle(fence_event_); fence_event_ = nullptr; }
    if (fence_) { fence_->Release(); fence_ = nullptr; }
    if (cmd_list_) { cmd_list_->Release(); cmd_list_ = nullptr; }
    if (srv_heap_) { srv_heap_->Release(); srv_heap_ = nullptr; }
    if (rtv_heap_) { rtv_heap_->Release(); rtv_heap_ = nullptr; }
    if (device_) { device_->Release(); device_ = nullptr; }
    cmd_queue_ = nullptr;
    hwnd_ = nullptr;
}

} // namespace spf
