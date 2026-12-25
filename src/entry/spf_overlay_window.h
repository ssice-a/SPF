#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "assets/spf_resource_manager.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

namespace spf {

class SpfRuntimeHost;

// EFF-inspired Zero-DX12-Hook Standalone Layered Panel Window:
//   - Runs on its own dedicated STA Win32 UI thread owning ImGui + an offscreen D3D11 device (hardware with WARP fallback)
//   - Creates ZERO DXGI SwapChain and installs ZERO DX12/Vulkan hooks on the game process (zero GPU TDR / DLSS / HDR risk!)
//   - Presents per-pixel alpha premultiplied BGRA via UpdateLayeredWindow (14px rounded frosted-glass WBP_ModHub style!)
//   - Prepares a hidden device once, sleeps when closed, and renders strictly on input or content changes.
class SpfOverlayWindow {
public:
    SpfOverlayWindow();
    ~SpfOverlayWindow();

    SpfOverlayWindow(const SpfOverlayWindow&) = delete;
    SpfOverlayWindow& operator=(const SpfOverlayWindow&) = delete;

    bool Start(SpfRuntimeHost* host, HWND game_hwnd);
    void SetGameWindow(HWND game_hwnd);
    void Wake();
    void Stop();

    bool IsRunning() const;
    bool IsWindowCreated() const;
    bool IsVisible() const;
    uint64_t RenderedFrames() const;
    uint32_t LastCornerAlpha() const;
    uint32_t LastCenterAlpha() const;
    HWND PanelHwnd() const;

    struct SharedState;

private:
    static DWORD WINAPI ThreadMain(LPVOID param);
    static void RunLoop(const std::shared_ptr<SharedState>& state);

    std::shared_ptr<SharedState> CopyState() const;

    mutable std::mutex state_mu_;
    std::shared_ptr<SharedState> state_;
    // Immutable-pointer atomic mirrors: lock-free 1ns reads on 1000Hz SubclassWndProc with zero shared_ptr copy & zero UAF!
    std::shared_ptr<std::atomic<bool>> visible_atom_;
    std::shared_ptr<std::atomic<bool>> running_atom_;
    HANDLE thread_ = nullptr;
};

} // namespace spf
