#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <array>
#include <atomic>
#include <cstdint>

namespace spf {

class SpfRuntimeHost;

// Clean Win32 WndProc subclass for raw physical hotkeys, focus loss guard, and ImGui fallback routing.
// Bypasses UE UIOnly / Image_DisableInput cleanly without ever touching game anti-cheat/integrity code.
class SpfWin32InputHook {
public:
    // Private coalesced message posted to UnrealWindow so OnGameThreadTick runs synchronously
    // inside UE's FWindowsApplication::PumpMessages() directly on UE GameThread (0 engine offsets!).
    static constexpr UINT kWmSpfGameThreadPump = WM_APP + 0x5346;

    bool AttachToWindow(HWND hwnd, SpfRuntimeHost* host);
    void Detach();
    void RequestGameThreadPump();
    // Throttled pump for high-frequency sources (WM_MOUSEMOVE / 60Hz worker):
    // returns 0 if pumped now, or remaining ms until min_interval_ms elapses since last GameThread tick.
    uint32_t RequestGameThreadPumpThrottled(uint32_t min_interval_ms);
    bool IsAttached() const {
        return hwnd_.load(std::memory_order_acquire) != nullptr &&
               orig_wndproc_.load(std::memory_order_acquire) != nullptr &&
               !window_destroyed_.load(std::memory_order_acquire);
    }
    bool WasWindowDestroyed() const { return window_destroyed_.load(std::memory_order_acquire); }
    HWND TargetWindow() const { return hwnd_.load(std::memory_order_acquire); }
    DWORD GameThreadId() const { return game_thread_id_.load(std::memory_order_acquire); }

    // Zero-idle-cost pointer tracking controls (enabled ONLY when at least one loaded mod uses mouse.* / [Interact*])
    void SetPointerTrackingEnabled(bool enabled) {
        pointer_tracking_enabled_.store(enabled, std::memory_order_release);
        if (!enabled) pointer_capture_mask_.store(0u, std::memory_order_release);
    }
    void SetPointerCursorRequirement(bool require_cursor_when_idle, bool is_dragging) {
        pointer_requires_cursor_.store(require_cursor_when_idle, std::memory_order_relaxed);
        pointer_dragging_.store(is_dragging, std::memory_order_relaxed);
    }
    void SetPointerCaptureMask(uint8_t button_mask) {
        pointer_capture_mask_.store(button_mask, std::memory_order_release);
    }

private:
    static LRESULT CALLBACK SubclassWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static uint8_t QueryCurrentModifiers();

    std::atomic<HWND> hwnd_{nullptr};
    std::atomic<WNDPROC> orig_wndproc_{nullptr};
    std::atomic<SpfRuntimeHost*> host_{nullptr};
    std::atomic<DWORD> game_thread_id_{0};
    std::atomic<bool> detaching_{false};
    std::atomic<bool> window_destroyed_{false};
    std::atomic<uint32_t> in_flight_wndproc_{0};
    std::atomic<bool> pump_posted_{false};
    std::atomic<bool> in_game_tick_{false};
    std::atomic<bool> pointer_tracking_enabled_{false};
    std::atomic<bool> pointer_requires_cursor_{true};
    std::atomic<bool> pointer_dragging_{false};
    std::atomic<uint8_t> pointer_capture_mask_{0};
    std::atomic<uint8_t> swallowed_button_down_mask_{0};
    std::array<std::atomic<uint8_t>, 256> swallowed_vk_down_{};
    std::atomic<int> wheel_accum_{0};
    bool has_prev_mouse_ = false;
    double prev_mouse_x_ = 0.0;
    double prev_mouse_y_ = 0.0;
    uint64_t qpc_freq_ = 0;
    uint64_t last_qpc_ = 0;
    std::atomic<uint64_t> last_tick_qpc_{0};
};

} // namespace spf
