#include "entry/spf_win32_input.h"

#include "core/spf_log.h"
#include "core/spf_types.h"
#include "entry/spf_runtime_host.h"

#include <algorithm>

namespace spf {

namespace {

std::atomic<SpfWin32InputHook*> g_active_input_hook{nullptr};
// Preserved across Detach() when another overlay (ReShade/Steam/RTSS/Discord) subclassed on top of SPF:
// ensures SubclassWndProc ALWAYS forwards to UE's real WndProc rather than severing game input via DefWindowProcW!
std::atomic<WNDPROC> g_passthrough_orig_wndproc{nullptr};

} // namespace

uint8_t SpfWin32InputHook::QueryCurrentModifiers() {
    uint8_t mask = kModNone;
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mask |= kModCtrl;
    if (GetAsyncKeyState(VK_MENU) & 0x8000) mask |= kModAlt;
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000) mask |= kModShift;
    return mask;
}

bool SpfWin32InputHook::AttachToWindow(HWND hwnd, SpfRuntimeHost* host) {
    if (!hwnd || !host || !IsWindow(hwnd)) return false;
    if (hwnd_.load(std::memory_order_acquire) == hwnd &&
        orig_wndproc_.load(std::memory_order_acquire) != nullptr) {
        return true;
    }
    Detach();

    host_.store(host, std::memory_order_release);
    hwnd_.store(hwnd, std::memory_order_release);
    game_thread_id_.store(GetWindowThreadProcessId(hwnd, nullptr), std::memory_order_release);
    detaching_.store(false, std::memory_order_release);
    pump_posted_.store(false, std::memory_order_release);
    in_game_tick_.store(false, std::memory_order_release);
    pointer_capture_mask_.store(0u, std::memory_order_release);
    wheel_accum_.store(0, std::memory_order_release);
    has_prev_mouse_ = false;

    LARGE_INTEGER freq{}, now{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    qpc_freq_ = static_cast<uint64_t>(freq.QuadPart > 0 ? freq.QuadPart : 1);
    last_qpc_ = static_cast<uint64_t>(now.QuadPart);
    last_tick_qpc_.store(0u, std::memory_order_release);

    g_active_input_hook.store(this, std::memory_order_release);

    WNDPROC prev_proc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&SpfWin32InputHook::SubclassWndProc)));
    if (!prev_proc) {
        SpfWin32InputHook* exp = this;
        g_active_input_hook.compare_exchange_strong(exp, nullptr, std::memory_order_acq_rel);
        hwnd_.store(nullptr, std::memory_order_release);
        host_.store(nullptr, std::memory_order_release);
        return false;
    }
    orig_wndproc_.store(prev_proc, std::memory_order_release);
    if (prev_proc != &SpfWin32InputHook::SubclassWndProc) {
        g_passthrough_orig_wndproc.store(prev_proc, std::memory_order_release);
    }

    const HWND fg = GetForegroundWindow();
    const bool focused = (fg == hwnd) || (fg != nullptr && GetAncestor(fg, GA_ROOT) == hwnd);
    host->InputRouter().SetWindowFocused(focused);
    SpfLogger::Instance().Log(
        LogLevel::Info, "INPUT",
        "Attached WndProc hook + GameThread pump to HWND=0x%p (focused=%d)", hwnd, focused ? 1 : 0);
    RequestGameThreadPump();
    return true;
}

void SpfWin32InputHook::RequestGameThreadPump() {
    HWND hwnd = hwnd_.load(std::memory_order_acquire);
    if (!hwnd || !orig_wndproc_.load(std::memory_order_acquire) ||
        detaching_.load(std::memory_order_acquire)) {
        return;
    }
    if (!pump_posted_.exchange(true, std::memory_order_acq_rel)) {
        if (!PostMessageW(hwnd, kWmSpfGameThreadPump, 0, 0)) {
            pump_posted_.store(false, std::memory_order_release);
        }
    }
}

uint32_t SpfWin32InputHook::RequestGameThreadPumpThrottled(uint32_t min_interval_ms) {
    if (!hwnd_.load(std::memory_order_acquire) ||
        !orig_wndproc_.load(std::memory_order_acquire) ||
        detaching_.load(std::memory_order_acquire)) {
        return 0u;
    }
    if (min_interval_ms > 0 && qpc_freq_ > 0) {
        const uint64_t prev = last_tick_qpc_.load(std::memory_order_acquire);
        if (prev != 0) {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            const uint64_t cur = static_cast<uint64_t>(now.QuadPart);
            const uint64_t min_ticks = (qpc_freq_ * static_cast<uint64_t>(min_interval_ms)) / 1000u;
            if (cur >= prev && (cur - prev) < min_ticks) {
                const uint64_t rem_ticks = min_ticks - (cur - prev);
                const uint32_t rem_ms = static_cast<uint32_t>((rem_ticks * 1000u + qpc_freq_ - 1u) / qpc_freq_);
                return std::max<uint32_t>(1u, rem_ms);
            }
        }
    }
    RequestGameThreadPump();
    return 0u;
}

void SpfWin32InputHook::Detach() {
    HWND hwnd = hwnd_.load(std::memory_order_acquire);
    WNDPROC orig = orig_wndproc_.load(std::memory_order_acquire);
    if (!hwnd || !orig) return;
    detaching_.store(true, std::memory_order_release);
    pump_posted_.store(false, std::memory_order_release);
    last_tick_qpc_.store(0u, std::memory_order_release);
    if (IsWindow(hwnd)) {
        // Only restore GWLP_WNDPROC if we are still the top-most subclasser; otherwise leave chain intact
        // so downstream overlays/plugins (ReShade/Steam/RTSS/Discord) are not orphaned — SubclassWndProc
        // continues forwarding transparently via g_passthrough_orig_wndproc!
        const LONG_PTR cur_proc = GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
        if (cur_proc == reinterpret_cast<LONG_PTR>(&SubclassWndProc)) {
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
        }
    }
    for (int i = 0; i < 200 && in_flight_wndproc_.load(std::memory_order_acquire) > 0; ++i) {
        Sleep(1);
    }
    SpfWin32InputHook* exp = this;
    g_active_input_hook.compare_exchange_strong(exp, nullptr, std::memory_order_acq_rel);
    hwnd_.store(nullptr, std::memory_order_release);
    orig_wndproc_.store(nullptr, std::memory_order_release);
    host_.store(nullptr, std::memory_order_release);
}

LRESULT CALLBACK SpfWin32InputHook::SubclassWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    SpfWin32InputHook* self = g_active_input_hook.load(std::memory_order_acquire);
    WNDPROC orig = self ? self->orig_wndproc_.load(std::memory_order_acquire) : nullptr;
    if (!orig) orig = g_passthrough_orig_wndproc.load(std::memory_order_acquire);
    if (!orig || orig == &SubclassWndProc) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (!self || self->detaching_.load(std::memory_order_acquire)) {
        return CallWindowProcW(orig, hwnd, msg, wp, lp);
    }
    SpfRuntimeHost* host_ptr = self->host_.load(std::memory_order_acquire);
    if (!host_ptr) {
        return CallWindowProcW(orig, hwnd, msg, wp, lp);
    }
    struct InFlightGuard {
        std::atomic<uint32_t>& counter;
        explicit InFlightGuard(std::atomic<uint32_t>& c) noexcept : counter(c) {
            counter.fetch_add(1u, std::memory_order_acq_rel);
        }
        ~InFlightGuard() noexcept { counter.fetch_sub(1u, std::memory_order_acq_rel); }
    } guard(self->in_flight_wndproc_);
    host_ptr = self->host_.load(std::memory_order_acquire);
    if (self->detaching_.load(std::memory_order_acquire) || !host_ptr) {
        return CallWindowProcW(orig, hwnd, msg, wp, lp);
    }

    SpfRuntimeHost& host = *host_ptr;

    // C++ exception firewall: NO std::exception may ever unwind across Win32 SubclassWndProc into UE Shipping!
    try {
        // 1) Coalesced GameThread pump: executes synchronously inside UE's FWindowsApplication::PumpMessages()!
        if (msg == kWmSpfGameThreadPump) {
            self->pump_posted_.store(false, std::memory_order_release);
            if (self->game_thread_id_.load(std::memory_order_relaxed) == 0) {
                self->game_thread_id_.store(GetCurrentThreadId(), std::memory_order_release);
            }
            if (!self->in_game_tick_.exchange(true, std::memory_order_acq_rel)) {
                struct ScopedGameTickGuard {
                    std::atomic<bool>& flag;
                    ~ScopedGameTickGuard() noexcept { flag.store(false, std::memory_order_release); }
                } tick_guard{self->in_game_tick_};

                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                const uint64_t cur = static_cast<uint64_t>(now.QuadPart);
                double dt = 0.0;
                if (cur > self->last_qpc_ && self->qpc_freq_ > 0) {
                    dt = static_cast<double>(cur - self->last_qpc_) / static_cast<double>(self->qpc_freq_);
                    if (dt > 0.1) dt = 0.1;
                }
                self->last_qpc_ = cur;
                self->last_tick_qpc_.store(cur, std::memory_order_release);

                ExprEvalContext env;
                env.game_dt = dt;
                MouseInputSnapshot mouse_snap;
                if (self->pointer_tracking_enabled_.load(std::memory_order_acquire)) {
                    POINT pt{};
                    RECT rc{};
                    if (GetCursorPos(&pt) && ScreenToClient(hwnd, &pt) && GetClientRect(hwnd, &rc)) {
                        const int cw = std::max<int>(1, rc.right - rc.left);
                        const int ch = std::max<int>(1, rc.bottom - rc.top);
                        mouse_snap.x = static_cast<double>(pt.x);
                        mouse_snap.y = static_cast<double>(pt.y);
                        mouse_snap.u = mouse_snap.x / static_cast<double>(cw);
                        mouse_snap.v = mouse_snap.y / static_cast<double>(ch);
                        if (self->has_prev_mouse_) {
                            mouse_snap.dx = mouse_snap.x - self->prev_mouse_x_;
                            mouse_snap.dy = mouse_snap.y - self->prev_mouse_y_;
                        }
                        self->prev_mouse_x_ = mouse_snap.x;
                        self->prev_mouse_y_ = mouse_snap.y;
                        self->has_prev_mouse_ = true;

                        const HWND fg = GetForegroundWindow();
                        const bool win_fg = (fg == hwnd) || (fg != nullptr && GetAncestor(fg, GA_ROOT) == hwnd);
                        mouse_snap.over_viewport = win_fg && !host.Panel().IsOpen() &&
                                                   pt.x >= 0 && pt.y >= 0 && pt.x < cw && pt.y < ch;

                        CURSORINFO ci{};
                        ci.cbSize = sizeof(CURSORINFO);
                        mouse_snap.cursor_visible = GetCursorInfo(&ci) && ((ci.flags & CURSOR_SHOWING) != 0);

                        const bool swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0;
                        mouse_snap.lmb = (GetAsyncKeyState(swapped ? VK_RBUTTON : VK_LBUTTON) & 0x8000) != 0;
                        mouse_snap.rmb = (GetAsyncKeyState(swapped ? VK_LBUTTON : VK_RBUTTON) & 0x8000) != 0;
                        mouse_snap.mmb = (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;
                        mouse_snap.wheel = static_cast<double>(self->wheel_accum_.exchange(0, std::memory_order_acq_rel)) / 120.0;
                        env.mouse = &mouse_snap;
                    }
                }
                const bool panel_was_open = host.Panel().IsOpen();
                host.OnGameThreadTick(env);
                if (!panel_was_open && host.Panel().IsOpen() && host.OverlayWindow().IsRunning()) {
                    // Release UE mouse capture on its owning thread. Keep keyboard focus until a panel click.
                    if (GetCapture() == hwnd) ReleaseCapture();
                    ClipCursor(nullptr);
                }
            }
            return 0;
        }

        if (host.Panel().IsOpen() && host.OverlayWindow().IsVisible()) {
            if (msg == WM_SETCURSOR && LOWORD(lp) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW)));
                return TRUE;
            }
            if (msg == WM_INPUT) {
                RAWINPUTHEADER h{};
                UINT size = sizeof(h);
                if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_HEADER, &h, &size, sizeof(h)) == sizeof(h)
                    && h.dwType == RIM_TYPEMOUSE) return DefWindowProcW(hwnd, msg, wp, lp);
            }
            if (msg == WM_MOUSEMOVE) return 0;
        }
        if (msg == WM_SIZE) {
            // Instantly notify overlay UI thread on game minimize/restore (0 IsIconic polling!)
            if (host.Panel().IsOpen()) {
                host.OverlayWindow().Wake();
            }
        } else if (msg == WM_SETFOCUS) {
            host.InputRouter().SetWindowFocused(true);
        } else if (msg == WM_KILLFOCUS) {
            host.InputRouter().SetWindowFocused(false);
            self->pointer_capture_mask_.store(0u, std::memory_order_release);
        } else if (msg == WM_ACTIVATE) {
            const bool active = LOWORD(wp) != WA_INACTIVE;
            host.InputRouter().SetWindowFocused(active);
            if (!active) self->pointer_capture_mask_.store(0u, std::memory_order_release);
        } else if (msg == WM_MOUSEMOVE && self->pointer_tracking_enabled_.load(std::memory_order_acquire)) {
            // Pure mouse-event-driven hover hit-testing: skip completely when cursor is hidden (combat camera mode)!
            if (!self->pointer_dragging_.load(std::memory_order_relaxed) &&
                self->pointer_requires_cursor_.load(std::memory_order_relaxed)) {
                CURSORINFO ci{};
                ci.cbSize = sizeof(CURSORINFO);
                if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING) == 0) {
                    return CallWindowProcW(orig, hwnd, msg, wp, lp);
                }
            }
            const bool dragging = self->pointer_dragging_.load(std::memory_order_relaxed);
            // Cap mouse-move pumps (~83Hz while dragging, ~62Hz while hovering) so 1000Hz gaming mice
            // never stack on top of the 60Hz WorkerThread pump; clicks/releases remain 0ms immediate.
            self->RequestGameThreadPumpThrottled(dragging ? 12u : 16u);
        } else if (msg == WM_MOUSEWHEEL && self->pointer_tracking_enabled_.load(std::memory_order_acquire)) {
            self->wheel_accum_.fetch_add(GET_WHEEL_DELTA_WPARAM(wp), std::memory_order_relaxed);
            self->RequestGameThreadPump();
        } else if ((msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_RBUTTONDOWN ||
                    msg == WM_RBUTTONUP || msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) &&
                   self->pointer_tracking_enabled_.load(std::memory_order_acquire)) {
            const uint8_t cap = self->pointer_capture_mask_.load(std::memory_order_acquire);
            const bool match_l = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) && ((cap & 1u) != 0);
            const bool match_r = (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) && ((cap & 2u) != 0);
            const bool match_m = (msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) && ((cap & 4u) != 0);
            self->RequestGameThreadPump();
            if (match_l || match_r || match_m) {
                return 0; // Swallow button click while hovering/dragging a capture [Interact*] zone!
            }
        } else if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYUP) {
            const bool pressed = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
            const bool is_repeat = pressed && ((lp & (1LL << 30)) != 0);
            if (!is_repeat) {
                const uint32_t vk = static_cast<uint32_t>(wp & 0xFFu);
                // Lock-free ~1ns fast-skip for 99% of unbound gameplay keys (WASD/Shift/Space/1-4):
                // ZERO GetAsyncKeyState syscalls and ZERO runtime_mutex_ lock acquisitions!
                if (!host.IsVkWatchedFast(vk, pressed)) {
                    host.RecordWndProcKeyFastSkip();
                    return CallWindowProcW(orig, hwnd, msg, wp, lp);
                }
                if (pressed) {
                    // Windows only dispatches WM_KEYDOWN to the keyboard-focused window; never let a stale
                    // focus flag drop hotkeys in Formation/UI scenes when an overlay or IME briefly held focus!
                    host.InputRouter().SetWindowFocused(true);
                }
                const uint8_t mods = QueryCurrentModifiers();
                bool queued = false;
                const bool swallow_global = host.EnqueueRawKeyEvent(vk, pressed, mods, &queued);
                if (queued) self->RequestGameThreadPump();
                if (swallow_global) {
                    return 0;
                }
                // Swallow ESC while fallback ImGui panel is open so UE doesn't open its pause menu behind us!
                if (pressed && vk == VK_ESCAPE &&
                    !host.UiOrchestrator().IsUsingNativeUmgShell() && host.Panel().IsOpen() &&
                    !host.InputRouter().IsTextInputActive()) {
                    return 0;
                }
            }
        }
    } catch (const std::exception& e) {
        static std::atomic<uint64_t> s_last_err_ms{0};
        const uint64_t now_ms = GetTickCount64();
        uint64_t prev = s_last_err_ms.load(std::memory_order_relaxed);
        if (now_ms >= prev + 3000u && s_last_err_ms.compare_exchange_strong(prev, now_ms)) {
            SpfLogger::Instance().Log(
                LogLevel::Error, "INPUT",
                "Caught C++ exception in SubclassWndProc(msg=0x%X): %s", msg, e.what());
        }
        if (msg == kWmSpfGameThreadPump) return 0;
    } catch (...) {
        static std::atomic<uint64_t> s_last_err_ms{0};
        const uint64_t now_ms = GetTickCount64();
        uint64_t prev = s_last_err_ms.load(std::memory_order_relaxed);
        if (now_ms >= prev + 3000u && s_last_err_ms.compare_exchange_strong(prev, now_ms)) {
            SpfLogger::Instance().Log(
                LogLevel::Error, "INPUT",
                "Caught unknown C++ exception in SubclassWndProc(msg=0x%X)", msg);
        }
        if (msg == kWmSpfGameThreadPump) return 0;
    }

    return CallWindowProcW(orig, hwnd, msg, wp, lp);
}

} // namespace spf
