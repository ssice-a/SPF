#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <d3d11.h>
#include <wrl/client.h>

#include "assets/spf_image_wic.h"
#include "core/spf_log.h"
#include "entry/spf_overlay_window.h"
#include "entry/spf_runtime_host.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <unordered_map>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace spf {

namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT_PTR kResizeRedrawTimerId = 0x5346;

enum class FgRelation : uint8_t {
    TransientNull = 0,
    SelfOverlay = 1,
    GameWindow = 2,
    SameProcessOther = 3,
    ExternalProcess = 4,
};

FgRelation ClassifyForegroundWindow(HWND overlay_hwnd, HWND game_hwnd) noexcept {
    HWND fg = GetForegroundWindow();
    if (!fg) return FgRelation::TransientNull;
    if (overlay_hwnd && fg == overlay_hwnd) return FgRelation::SelfOverlay;
    if (game_hwnd && (fg == game_hwnd || GetAncestor(fg, GA_ROOT) == game_hwnd)) {
        return FgRelation::GameWindow;
    }
    DWORD fg_pid = 0;
    GetWindowThreadProcessId(fg, &fg_pid);
    if (fg_pid == GetCurrentProcessId()) {
        return FgRelation::SameProcessOther;
    }
    return FgRelation::ExternalProcess;
}

bool IsWindowAboveInZOrder(HWND upper, HWND lower) noexcept {
    if (!upper || !lower || upper == lower) return false;
    HWND cur = GetWindow(lower, GW_HWNDPREV);
    for (int step = 0; cur && step < 32; ++step) {
        if (cur == upper) return true;
        cur = GetWindow(cur, GW_HWNDPREV);
    }
    return false;
}

// Zero-DX12-hook Exclusive Fullscreen detector via official Shell32 SHQueryUserNotificationState.
// Returns true ONLY when Windows reports QUNS_RUNNING_D3D_FULL_SCREEN (3).
bool QueryIsExclusiveD3DFullscreen() noexcept {
    using QueryStateFn = HRESULT(WINAPI*)(int* pquns);
    static QueryStateFn s_fn = []() -> QueryStateFn {
        HMODULE shell = GetModuleHandleW(L"shell32.dll");
        if (!shell) shell = LoadLibraryW(L"shell32.dll");
        if (!shell) return nullptr;
        return reinterpret_cast<QueryStateFn>(GetProcAddress(shell, "SHQueryUserNotificationState"));
    }();
    if (!s_fn) return false;
    int state = 0;
    return SUCCEEDED(s_fn(&state)) && state == 3;
}

void LogUiErrorThrottled(const char* stage, unsigned long code, const char* extra = nullptr) {
    static std::atomic<uint64_t> s_last_ms{0};
    const uint64_t now = GetTickCount64();
    uint64_t prev = s_last_ms.load(std::memory_order_relaxed);
    if (now >= prev + 3000u && s_last_ms.compare_exchange_strong(prev, now)) {
        if (extra && *extra) {
            SpfLogger::Instance().Log(
                LogLevel::Warn, "UI",
                "Overlay %s failed (code=0x%08lX / %lu): %s", stage, code, code, extra);
        } else {
            SpfLogger::Instance().Log(
                LogLevel::Warn, "UI",
                "Overlay %s failed (code=0x%08lX / %lu)", stage, code, code);
        }
    }
}
constexpr int kShadowMarginPx = 16;
constexpr int kMinClientWidth = 720 + kShadowMarginPx * 2;
constexpr int kMinClientHeight = 440 + kShadowMarginPx * 2;

uint8_t QueryCurrentModifiers() {
    uint8_t mask = kModNone;
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mask |= kModCtrl;
    if (GetAsyncKeyState(VK_MENU) & 0x8000) mask |= kModAlt;
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000) mask |= kModShift;
    return mask;
}

// Fast, zero-fence D3D11 immutable texture uploader owned exclusively by the UI thread.
class D3D11OverlayTextureUploader final : public IGpuTextureUploader {
public:
    void SetDevice(ID3D11Device* dev) { device_ = dev; }

    bool UploadRgba8(const DecodedRgbaImage& img, GpuTextureHandle& out_handle) override {
        out_handle = GpuTextureHandle{};
        if (!device_ || !img.Valid()) return false;

        // Direct single-level immutable upload (MipLevels = 1; ZERO runtime CPU mipmap generation!).
        D3D11_SUBRESOURCE_DATA subdata{};
        subdata.pSysMem = img.rgba.data();
        subdata.SysMemPitch = img.width * 4u;
        subdata.SysMemSlicePitch = 0;

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = img.width;
        desc.Height = img.height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        ComPtr<ID3D11Texture2D> tex;
        if (FAILED(device_->CreateTexture2D(&desc, &subdata, &tex)) || !tex) return false;

        ComPtr<ID3D11ShaderResourceView> srv;
        if (FAILED(device_->CreateShaderResourceView(tex.Get(), nullptr, &srv)) || !srv) return false;

        const uint64_t tid = reinterpret_cast<uint64_t>(srv.Get());
        srvs_[tid] = srv;
        out_handle.texture_id = tid;
        out_handle.width = img.width;
        out_handle.height = img.height;
        return true;
    }

    bool UploadPrebakedDds(const PrebakedDdsTexture& dds, GpuTextureHandle& out_handle) override {
        out_handle = GpuTextureHandle{};
        if (!device_ || !dds.Valid()) return false;

        std::vector<D3D11_SUBRESOURCE_DATA> subdata(dds.mip_count);
        for (uint32_t i = 0; i < dds.mip_count; ++i) {
            const auto& m = dds.mips[i];
            subdata[i].pSysMem = dds.payload.data() + m.data_offset;
            subdata[i].SysMemPitch = m.row_pitch;
            subdata[i].SysMemSlicePitch = m.slice_pitch;
        }

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = dds.width;
        desc.Height = dds.height;
        desc.MipLevels = dds.mip_count;
        desc.ArraySize = 1;
        desc.Format = static_cast<DXGI_FORMAT>(dds.dxgi_format);
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        ComPtr<ID3D11Texture2D> tex;
        if (FAILED(device_->CreateTexture2D(&desc, subdata.data(), &tex)) || !tex) return false;

        ComPtr<ID3D11ShaderResourceView> srv;
        if (FAILED(device_->CreateShaderResourceView(tex.Get(), nullptr, &srv)) || !srv) return false;

        const uint64_t tid = reinterpret_cast<uint64_t>(srv.Get());
        srvs_[tid] = srv;
        out_handle.texture_id = tid;
        out_handle.width = dds.width;
        out_handle.height = dds.height;
        return true;
    }

    void ReleaseTexture(const GpuTextureHandle& handle) override {
        if (handle.texture_id != 0) {
            srvs_.erase(handle.texture_id);
        }
    }

    void ReleaseAll() {
        srvs_.clear();
        device_ = nullptr;
    }

private:
    ID3D11Device* device_ = nullptr;
    std::unordered_map<uint64_t, ComPtr<ID3D11ShaderResourceView>> srvs_;
};

// Complete single-threaded Win32 + Offscreen D3D11 + UpdateLayeredWindow owner (lives only on UI thread).
struct OverlayWindowImpl {
    SpfRuntimeHost& host;
    std::atomic<HWND>& game_hwnd_ref;
    std::atomic<HWND>& published_hwnd_ref;
    std::atomic<bool>& published_visible_ref;
    std::shared_ptr<std::atomic<bool>> fast_visible_atom;
    std::atomic<bool>& active_gen_ref;
    std::atomic<bool>& stop_requested_ref;
    std::atomic<uint64_t>& rendered_frames_ref;
    std::atomic<uint32_t>& last_corner_alpha_ref;
    std::atomic<uint32_t>& last_center_alpha_ref;

    HWND hwnd = nullptr;
    bool shown = false;
    bool presented = false;
    bool win32_ready = false;
    bool dx11_ready = false;
    bool com_inited = false;
    ImGuiContext* gui = nullptr;
    D3D_DRIVER_TYPE driver_type = D3D_DRIVER_TYPE_WARP;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> rt_tex;
    ComPtr<ID3D11Texture2D> staging_tex;
    ComPtr<ID3D11RenderTargetView> rtv;
    D3D11OverlayTextureUploader uploader;

    HDC mem_dc = nullptr;
    HBITMAP dib_bmp = nullptr;
    HGDIOBJ old_bmp = nullptr;
    uint8_t* dib_bits = nullptr;

    UINT width = 920 + kShadowMarginPx * 2;
    UINT height = 600 + kShadowMarginPx * 2;
    UINT surface_w = 0;
    UINT surface_h = 0;
    uint64_t last_generation = 0;
    bool in_size_move = false;
    bool resize_timer_active = false;
    bool in_render_frame = false;

    OverlayWindowImpl(
        SpfRuntimeHost& h,
        std::atomic<HWND>& g_hwnd,
        std::atomic<HWND>& p_hwnd,
        std::atomic<bool>& p_vis,
        std::shared_ptr<std::atomic<bool>> fast_vis,
        std::atomic<bool>& active_gen,
        std::atomic<bool>& stop_req,
        std::atomic<uint64_t>& frames,
        std::atomic<uint32_t>& c_alpha,
        std::atomic<uint32_t>& m_alpha)
        : host(h),
          game_hwnd_ref(g_hwnd),
          published_hwnd_ref(p_hwnd),
          published_visible_ref(p_vis),
          fast_visible_atom(std::move(fast_vis)),
          active_gen_ref(active_gen),
          stop_requested_ref(stop_req),
          rendered_frames_ref(frames),
          last_corner_alpha_ref(c_alpha),
          last_center_alpha_ref(m_alpha) {}

    ~OverlayWindowImpl() { Destroy(); }

    void ReleaseDib() {
        if (mem_dc && old_bmp) {
            SelectObject(mem_dc, old_bmp);
            old_bmp = nullptr;
        }
        if (dib_bmp) {
            DeleteObject(dib_bmp);
            dib_bmp = nullptr;
        }
        if (mem_dc) {
            DeleteDC(mem_dc);
            mem_dc = nullptr;
        }
        dib_bits = nullptr;
    }

    void ReleaseGraphics() {
        host.Resources().SetDeferredLoadMode(false);
        host.Resources().ReleaseAll();
        host.Resources().SetGpuUploader(nullptr);
        uploader.ReleaseAll();
        if (gui) ImGui::SetCurrentContext(gui);
        if (dx11_ready) {
            ImGui_ImplDX11_Shutdown();
            dx11_ready = false;
        }
        if (context) context->ClearState();
        rtv.Reset();
        staging_tex.Reset();
        rt_tex.Reset();
        context.Reset();
        device.Reset();
        surface_w = 0;
        surface_h = 0;
        ReleaseDib();
    }

    void Destroy() {
        SetVisible(false);
        published_hwnd_ref.store(nullptr, std::memory_order_release);
        ReleaseGraphics();
        if (gui) {
            ImGui::SetCurrentContext(gui);
            if (win32_ready) {
                ImGui_ImplWin32_Shutdown();
                win32_ready = false;
            }
            ImGui::DestroyContext(gui);
            gui = nullptr;
        }
        if (hwnd) {
            DestroyWindow(hwnd);
            hwnd = nullptr;
        }
        // Always release thread-local WIC COM factory BEFORE CoUninitialize() tears down this STA apartment!
        ShutdownThreadLocalWic();
        if (com_inited) {
            CoUninitialize();
            com_inited = false;
        }
    }

    static void ClampRectToNearestMonitor(int& x, int& y, UINT& w, UINT& h) {
        POINT probe{x + static_cast<int>(w) / 2, y + 40};
        HMONITOR mon = MonitorFromPoint(probe, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        RECT work{};
        if (mon && GetMonitorInfoW(mon, &mi)) {
            work = mi.rcWork;
        } else {
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        }
        const int work_w = std::max<int>(kMinClientWidth, work.right - work.left);
        const int work_h = std::max<int>(kMinClientHeight, work.bottom - work.top);
        if (static_cast<int>(w) > work_w) w = static_cast<UINT>(work_w);
        if (static_cast<int>(h) > work_h) h = static_cast<UINT>(work_h);
        if (x + 120 > work.right || x + static_cast<int>(w) - 120 < work.left) {
            x = work.left + (work_w - static_cast<int>(w)) / 2;
        }
        if (y < work.top - 20 || y + 80 > work.bottom) {
            y = work.top + (work_h - static_cast<int>(h)) / 2;
        }
    }

    void EnsureWindowOnScreen() {
        if (!hwnd) return;
        RECT rc{};
        if (!GetWindowRect(hwnd, &rc)) return;
        int x = rc.left;
        int y = rc.top;
        UINT w = static_cast<UINT>(std::max<LONG>(kMinClientWidth, rc.right - rc.left));
        UINT h = static_cast<UINT>(std::max<LONG>(kMinClientHeight, rc.bottom - rc.top));
        const int ox = x, oy = y;
        const UINT ow = w, oh = h;
        ClampRectToNearestMonitor(x, y, w, h);
        if (x != ox || y != oy || w != ow || h != oh) {
            width = w;
            height = h;
            SetWindowPos(hwnd, nullptr, x, y, static_cast<int>(w), static_cast<int>(h),
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    void SyncTopmostWithForeground() {
        if (!hwnd || !shown) return;
        HWND game = game_hwnd_ref.load(std::memory_order_acquire);
        const FgRelation rel = ClassifyForegroundWindow(hwnd, game);
        if (rel == FgRelation::TransientNull) {
            // Never demote on transient fg==nullptr focus transitions!
            return;
        }
        const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        const bool cur_topmost = (ex & WS_EX_TOPMOST) != 0;
        if (rel == FgRelation::ExternalProcess) {
            // User Alt+Tabbed to another app (Chrome/Discord/Explorer): drop topmost cleanly.
            if (cur_topmost) {
                SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            return;
        }
        if (rel == FgRelation::SameProcessOther) {
            // Another window inside the same game process is focused (e.g. EFF panel, UE4SS console, IME):
            // NEVER demote SPF behind the game AND NEVER fight that sibling plugin for Z-order!
            return;
        }
        // GameWindow or SelfOverlay: ensure topmost so SPF sits cleanly above the game.
        const bool game_is_topmost =
            (rel == FgRelation::GameWindow && game != nullptr && IsWindow(game) &&
             (GetWindowLongPtrW(game, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0);
        if (!cur_topmost || (game_is_topmost && !IsWindowAboveInZOrder(hwnd, game))) {
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }

    void SetVisible(bool vis) {
        if (shown == vis) return;
        shown = vis;
        if (!hwnd) return;
        if (vis) {
            EnsureWindowOnScreen();
            HWND game = game_hwnd_ref.load(std::memory_order_acquire);
            const FgRelation rel = ClassifyForegroundWindow(hwnd, game);
            if (rel == FgRelation::ExternalProcess) {
                // Background / external-app foreground (e.g. user Alt+Tabbed away or automated test):
                // show non-intrusively without stealing focus or covering external desktop apps.
                SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            } else {
                // User is inside the game (or a sibling in-process plugin like EFF, or transient focus handoff):
                // ALWAYS promote to top of the topmost band so a topmost Borderless game never buries SPF!
                ClipCursor(nullptr);
                SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                ShowWindow(hwnd, SW_SHOW);
                SetForegroundWindow(hwnd);
                BringWindowToTop(hwnd);
                if (QueryIsExclusiveD3DFullscreen()) {
                    static std::atomic<uint64_t> s_last_fs_warn_ms{0};
                    const uint64_t now_ms = GetTickCount64();
                    uint64_t prev = s_last_fs_warn_ms.load(std::memory_order_relaxed);
                    if (now_ms >= prev + 15000u && s_last_fs_warn_ms.compare_exchange_strong(prev, now_ms)) {
                        SpfLogger::Instance().Log(
                            LogLevel::Warn, "UI",
                            "Game appears to be in Direct3D Exclusive Fullscreen (QUNS_RUNNING_D3D_FULL_SCREEN)! "
                            "Windows hides layered overlay panels behind Exclusive Fullscreen — switch Display Mode to Borderless Windowed.");
                    }
                }
            }
        } else {
            // WM_EXITSIZEMOVE already saves geometry. Closing should not take the game lock.
            host.Panel().CancelShortcutCapture();
            const bool had_focus = (GetForegroundWindow() == hwnd);
            ShowWindow(hwnd, SW_HIDE);
            if (had_focus) {
                HWND game = game_hwnd_ref.load(std::memory_order_acquire);
                if (game && IsWindow(game) && !IsIconic(game)) {
                    SetForegroundWindow(game);
                }
            }
        }
        published_visible_ref.store(vis, std::memory_order_release);
        if (fast_visible_atom && active_gen_ref.load(std::memory_order_acquire)) {
            fast_visible_atom->store(vis, std::memory_order_release);
        }
    }

    bool EnsureRenderSurface() {
        if (width < 64 || height < 64) return false;
        if (rtv && dib_bits && surface_w == width && surface_h == height) return true;

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;

        ComPtr<ID3D11Texture2D> next_rt;
        ComPtr<ID3D11RenderTargetView> next_rtv;
        HRESULT hr = device->CreateTexture2D(&desc, nullptr, &next_rt);
        if (FAILED(hr) || !next_rt) {
            LogUiErrorThrottled("CreateTexture2D(RT)", static_cast<unsigned long>(hr));
            return false;
        }
        hr = device->CreateRenderTargetView(next_rt.Get(), nullptr, &next_rtv);
        if (FAILED(hr) || !next_rtv) {
            LogUiErrorThrottled("CreateRenderTargetView", static_cast<unsigned long>(hr));
            return false;
        }

        D3D11_TEXTURE2D_DESC st_desc = desc;
        st_desc.Usage = D3D11_USAGE_STAGING;
        st_desc.BindFlags = 0;
        st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> next_staging;
        hr = device->CreateTexture2D(&st_desc, nullptr, &next_staging);
        if (FAILED(hr) || !next_staging) {
            LogUiErrorThrottled("CreateTexture2D(Staging)", static_cast<unsigned long>(hr));
            return false;
        }

        ReleaseDib();
        mem_dc = CreateCompatibleDC(nullptr);
        if (!mem_dc) {
            LogUiErrorThrottled("CreateCompatibleDC", GetLastError());
            return false;
        }

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = static_cast<LONG>(width);
        bmi.bmiHeader.biHeight = -static_cast<LONG>(height); // top-down BGRA32
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* raw_bits = nullptr;
        dib_bmp = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &raw_bits, nullptr, 0);
        if (!dib_bmp || !raw_bits) {
            LogUiErrorThrottled("CreateDIBSection", GetLastError());
            ReleaseDib();
            return false;
        }
        old_bmp = SelectObject(mem_dc, dib_bmp);
        dib_bits = static_cast<uint8_t*>(raw_bits);

        rt_tex = std::move(next_rt);
        rtv = std::move(next_rtv);
        staging_tex = std::move(next_staging);
        surface_w = width;
        surface_h = height;
        return true;
    }

    void LoadExternalFont() {
        const GlobalConfig cfg_snap = host.GetConfigSnapshot();
        const std::string pref = cfg_snap.font_path;
        const float px = (cfg_snap.font_size >= 10.0f && cfg_snap.font_size <= 40.0f)
                             ? cfg_snap.font_size
                             : 16.0f;
        std::vector<std::string> cands;
        if (!pref.empty()) cands.push_back(pref);
        cands.push_back("C:\\Windows\\Fonts\\msyh.ttc");
        cands.push_back("C:\\Windows\\Fonts\\msyh.ttf");
        cands.push_back("C:\\Windows\\Fonts\\msjh.ttc");
        cands.push_back("C:\\Windows\\Fonts\\YuGothM.ttc");
        cands.push_back("C:\\Windows\\Fonts\\simhei.ttf");
        cands.push_back("C:\\Windows\\Fonts\\segoeui.ttf");

        ImGuiIO& io = ImGui::GetIO();
        std::error_code ec;
        std::string loaded_primary;
        for (const auto& p : cands) {
            if (!std::filesystem::is_regular_file(p, ec) || ec) continue;
            ImFontConfig cfg;
            cfg.OversampleH = 2;
            cfg.OversampleV = 1;
            cfg.PixelSnapH = true;
            if (ImFont* f = io.Fonts->AddFontFromFileTTF(p.c_str(), px, &cfg)) {
                io.FontDefault = f;
                loaded_primary = p;
                break;
            }
        }
        if (io.FontDefault) {
            // Merge Korean Hangul (malgun.ttf) and CJK fallbacks when needed.
            // ImGui 1.93 rasterizes glyphs lazily on demand, so unused scripts cost zero VRAM.
            const std::string low_pri = ToLowerAscii(loaded_primary);
            const bool primary_covers_zh_ja_ru =
                (low_pri.find("msyh") != std::string::npos) ||
                (low_pri.find("msjh") != std::string::npos);
            const std::vector<std::string> fallbacks = {
                "C:\\Windows\\Fonts\\malgun.ttf",
                "C:\\Windows\\Fonts\\YuGothM.ttc",
                "C:\\Windows\\Fonts\\msyh.ttc",
                "C:\\Windows\\Fonts\\msjh.ttc",
                "C:\\Windows\\Fonts\\segoeui.ttf",
            };
            for (const auto& fb : fallbacks) {
                if (EqualsIgnoreCase(fb, loaded_primary)) continue;
                if (!std::filesystem::is_regular_file(fb, ec) || ec) continue;
                if (primary_covers_zh_ja_ru && ToLowerAscii(fb).find("malgun") == std::string::npos) {
                    continue;
                }
                ImFontConfig mcfg;
                mcfg.MergeMode = true;
                mcfg.OversampleH = 2;
                mcfg.OversampleV = 1;
                mcfg.PixelSnapH = true;
                io.Fonts->AddFontFromFileTTF(fb.c_str(), px, &mcfg);
                if (primary_covers_zh_ja_ru) break;
            }
        }
    }

    bool Create(D3D_DRIVER_TYPE preferred = D3D_DRIVER_TYPE_WARP) {
        const ULONGLONG create_t0 = GetTickCount64();
        if (!com_inited) {
            // Win32 GUI threads creating an HWND and pumping messages MUST initialize COM as STA!
            const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            com_inited = (co_hr == S_OK || co_hr == S_FALSE);
        }
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &OverlayWindowImpl::WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
        wc.lpszClassName = L"SPF_ModHub_LayeredOverlay";
        if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            LogUiErrorThrottled("RegisterClassExW", GetLastError());
            return false;
        }

        // Restore persisted panel geometry from state.ini (clamped safely onto an active monitor work area),
        // or center over the game window on first run!
        int init_x = 120;
        int init_y = 80;
        const PanelPersistedMemory mem = host.GetPanelMemorySnapshot();
        if (mem.has_geometry && mem.width >= kMinClientWidth && mem.height >= kMinClientHeight) {
            width = static_cast<UINT>(std::clamp(mem.width, kMinClientWidth, 3840));
            height = static_cast<UINT>(std::clamp(mem.height, kMinClientHeight, 2160));
            init_x = mem.pos_x;
            init_y = mem.pos_y;
            ClampRectToNearestMonitor(init_x, init_y, width, height);
        } else {
            RECT ref_rc{};
            HWND game = game_hwnd_ref.load(std::memory_order_acquire);
            if (game && IsWindow(game) && !IsIconic(game) && GetWindowRect(game, &ref_rc) &&
                (ref_rc.right - ref_rc.left) > 300 && (ref_rc.bottom - ref_rc.top) > 300) {
                init_x = ref_rc.left + ((ref_rc.right - ref_rc.left) - static_cast<int>(width)) / 2;
                init_y = ref_rc.top + ((ref_rc.bottom - ref_rc.top) - static_cast<int>(height)) / 2;
                ClampRectToNearestMonitor(init_x, init_y, width, height);
            } else {
                RECT work{};
                SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
                init_x = work.left + ((work.right - work.left) - static_cast<int>(width)) / 2;
                init_y = work.top + ((work.bottom - work.top) - static_cast<int>(height)) / 2;
                ClampRectToNearestMonitor(init_x, init_y, width, height);
            }
        }

        // Independent top-level layered window (NEVER cross-thread owned by UnrealWindow!)
        const DWORD ex_style = WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST;
        const DWORD style = WS_POPUP;
        hwnd = CreateWindowExW(
            ex_style, wc.lpszClassName, L"SPF Mod Hub", style,
            init_x, init_y, static_cast<int>(width), static_cast<int>(height),
            nullptr, nullptr, wc.hInstance, this);
        if (!hwnd) {
            SpfLogger::Instance().Log(LogLevel::Error, "UI", "CreateWindowExW failed: win32=%lu", GetLastError());
            return false;
        }

        IMGUI_CHECKVERSION();
        gui = ImGui::CreateContext();
        ImGui::SetCurrentContext(gui);
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
#ifndef SPF_UI_TEST
        io.ConfigDebugHighlightIdConflicts = false;
#endif
        LoadExternalFont();

        win32_ready = ImGui_ImplWin32_Init(hwnd);
        if (!win32_ready) {
            LogUiErrorThrottled("ImGui_ImplWin32_Init", GetLastError());
            Destroy();
            return false;
        }

        const D3D_DRIVER_TYPE drivers[2] = {
            preferred,
            preferred == D3D_DRIVER_TYPE_WARP ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP,
        };
        for (D3D_DRIVER_TYPE drv : drivers) {
            const char* drv_name = (drv == D3D_DRIVER_TYPE_WARP) ? "WARP" : "HARDWARE";
            HRESULT hr = D3D11CreateDevice(
                nullptr, drv, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
            if (FAILED(hr) || !device || !context) {
                LogUiErrorThrottled("D3D11CreateDevice", static_cast<unsigned long>(hr), drv_name);
                ReleaseGraphics();
                continue;
            }
            if (ImGui_ImplDX11_Init(device.Get(), context.Get()) && ImGui_ImplDX11_CreateDeviceObjects()) {
                dx11_ready = true;
                if (!EnsureRenderSurface()) {
                    ReleaseGraphics();
                    continue;
                }
                driver_type = drv;
                uploader.SetDevice(device.Get());
                host.Resources().SetGpuUploader(&uploader);
                // Defer icon disk/DDS/WIC/D3D11 loads OFF runtime_mutex_ (only visible icons load on demand!)
                host.Resources().SetDeferredLoadMode(true);
                last_generation = host.Store().Generation();
                host.Panel().SetStandaloneWindowMode(true, static_cast<float>(kShadowMarginPx));
                // Kick the first ImGui font texture and D3D shaders before the first hotkey.
                // This small offscreen draw never publishes a panel frame or dispatches input.
                ImGui_ImplDX11_NewFrame();
                ImGui_ImplWin32_NewFrame();
                ImGui::NewFrame();
                ImGui::GetBackgroundDrawList()->AddText(ImVec2(0, 0), IM_COL32_WHITE, "MOD HUB 角色 快捷键 材质 设置");
                ImGui::Render();
                ID3D11RenderTargetView* warm_rt = rtv.Get();
                context->OMSetRenderTargets(1, &warm_rt, nullptr);
                ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
                context->OMSetRenderTargets(0, nullptr, nullptr);
                context->Flush();
                published_hwnd_ref.store(hwnd, std::memory_order_release);
                SpfLogger::Instance().Log(
                    LogLevel::Info, "UI",
                    "Layered ModHub window created in %llums (offscreen D3D11 driver=%s size=%ux%u, ZERO DX12 game hook)",
                    static_cast<unsigned long long>(GetTickCount64() - create_t0),
                    drv_name, width, height);
                return true;
            }
            LogUiErrorThrottled("ImGui_ImplDX11_Init", 0, drv_name);
            ReleaseGraphics();
        }

        Destroy();
        return false;
    }

    bool RenderFrame(bool* out_loaded_icons = nullptr) {
        if (out_loaded_icons) *out_loaded_icons = false;
        if (in_render_frame) return true; // Prevent re-entrant WM_TIMER/WM_EXITSIZEMOVE nested ImGui NewFrame!
        if (!hwnd || !dx11_ready || !gui) return false;
        bool want_drag = false;
        bool want_resize = false;
        {
            in_render_frame = true;
            struct ScopedRenderGuard {
                bool& flag;
                ~ScopedRenderGuard() noexcept { flag = false; }
            } render_guard{in_render_frame};
            try {
                if (!EnsureRenderSurface()) return false;

                ImGui::SetCurrentContext(gui);

                // Protect current-frame icon pointers & GPU SRVs from same-frame LRU eviction UAF.
                host.Resources().BeginFrame();

                // Refresh external icon textures on UI thread whenever mod generation advances (e.g. F10 reload).
                const uint64_t cur_gen = host.Store().Generation();
                if (cur_gen != last_generation) {
                    host.Resources().RefreshOnGeneration(cur_gen);
                    last_generation = cur_gen;
                }

                ImGui_ImplDX11_NewFrame();
                ImGui_ImplWin32_NewFrame();
                ImGui::NewFrame();

                host.RenderStandalonePanelFrame();
                if (!host.Panel().IsOpen()) {
                    ImGui::EndFrame();
                    host.SetPanelOpenFromUi(false);
                    return true;
                }

                want_drag = host.Panel().ConsumeNativeDragRequest();
                want_resize = host.Panel().ConsumeNativeResizeRequest();

                ImGui::Render();

                // Offscreen D3D11 render onto transparent BGRA8 texture (premultiplied alpha output!)
                const float clear_rgba[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                ID3D11RenderTargetView* rt_ptr = rtv.Get();
                context->OMSetRenderTargets(1, &rt_ptr, nullptr);
                D3D11_VIEWPORT vp{};
                vp.Width = static_cast<float>(surface_w);
                vp.Height = static_cast<float>(surface_h);
                vp.MinDepth = 0.0f;
                vp.MaxDepth = 1.0f;
                context->RSSetViewports(1, &vp);
                context->ClearRenderTargetView(rt_ptr, clear_rgba);
                ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

                // ImGui DX11 blends RGB with SRC_ALPHA and alpha with ONE on a transparent
                // target. The resulting BGRA is already premultiplied for UpdateLayeredWindow.
                context->OMSetRenderTargets(0, nullptr, nullptr);
                context->CopyResource(staging_tex.Get(), rt_tex.Get());
                D3D11_MAPPED_SUBRESOURCE mapped{};
                const HRESULT map_hr = context->Map(staging_tex.Get(), 0, D3D11_MAP_READ, 0, &mapped);
                if (FAILED(map_hr) || !mapped.pData) {
                    LogUiErrorThrottled("Context::Map(Staging)", static_cast<unsigned long>(map_hr));
                    return false;
                }

                const auto* src_base = static_cast<const uint8_t*>(mapped.pData);
                const size_t row_bytes = static_cast<size_t>(surface_w) * 4u;
                if (mapped.RowPitch == row_bytes) {
                    std::memcpy(dib_bits, src_base, row_bytes * surface_h);
                } else {
                    for (size_t y = 0; y < surface_h; ++y) {
                        std::memcpy(dib_bits + y * row_bytes, src_base + y * mapped.RowPitch, row_bytes);
                    }
                }
                context->Unmap(staging_tex.Get(), 0);

                last_corner_alpha_ref.store(dib_bits[3], std::memory_order_release);
                const size_t mid_off = (static_cast<size_t>(surface_h / 2) * surface_w + (surface_w / 2)) * 4u;
                last_center_alpha_ref.store(dib_bits[mid_off + 3], std::memory_order_release);

                // Present layered per-pixel alpha bitmap directly to DWM (zero SwapChain, zero flicker!)
                POINT src_pt{0, 0};
                SIZE win_sz{static_cast<LONG>(surface_w), static_cast<LONG>(surface_h)};
                BLENDFUNCTION blend{};
                blend.BlendOp = AC_SRC_OVER;
                blend.BlendFlags = 0;
                blend.SourceConstantAlpha = 255;
                blend.AlphaFormat = AC_SRC_ALPHA;
                if (!UpdateLayeredWindow(hwnd, nullptr, nullptr, &win_sz, mem_dc, &src_pt, 0, &blend, ULW_ALPHA)) {
                    const DWORD ulw_err = GetLastError();
                    char diag[128]{};
                    std::snprintf(diag, sizeof(diag), "size=%ux%u ex=0x%llX", surface_w, surface_h,
                                  static_cast<unsigned long long>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE)));
                    LogUiErrorThrottled("UpdateLayeredWindow", ulw_err, diag);
                    return false;
                }
                presented = true;

                rendered_frames_ref.fetch_add(1, std::memory_order_relaxed);

                if (!shown && host.Panel().IsOpen()) SetVisible(true);

                // Flush any newly requested visible icons COMPLETELY OFF runtime_mutex_ (zero GameThread lock contention!)
                if (host.Resources().PendingLoadCount() > 0) {
                    const size_t loaded = host.Resources().FlushPendingLoads(cur_gen);
                    if (loaded > 0 && out_loaded_icons) {
                        *out_loaded_icons = true;
                    }
                }
            } catch (const std::exception& e) {
                SpfLogger::Instance().Log(
                    LogLevel::Warn, "UI",
                    "Offscreen D3D11 RenderFrame caught exception (will self-heal after 3 strikes): %s",
                    e.what());
                return false;
            } catch (...) {
                SpfLogger::Instance().Log(
                    LogLevel::Warn, "UI",
                    "Offscreen D3D11 RenderFrame caught unknown exception (will self-heal after 3 strikes)");
                return false;
            }
        }

        // Trigger native OS drag/resize modal loop AFTER releasing in_render_frame so WM_TIMER
        // live-resize redraws can execute cleanly inside the modal loop!
        if (want_drag && shown) {
            ReleaseCapture();
            SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
            ImGui::SetCurrentContext(gui);
            ImGui::GetIO().AddMouseButtonEvent(0, false);
        } else if (want_resize && shown) {
            ReleaseCapture();
            SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTBOTTOMRIGHT, 0);
            ImGui::SetCurrentContext(gui);
            ImGui::GetIO().AddMouseButtonEvent(0, false);
        }
        return true;
    }

    static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<OverlayWindowImpl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<OverlayWindowImpl*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            self->hwnd = h;
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(h, msg, wp, lp);

        try {
            if (msg == WM_GETMINMAXINFO) {
                auto* info = reinterpret_cast<MINMAXINFO*>(lp);
                info->ptMinTrackSize = {kMinClientWidth, kMinClientHeight};
                return 0;
            }
            if (msg == WM_ENTERSIZEMOVE) {
                self->in_size_move = true;
                self->resize_timer_active = false;
                return 0;
            }
            if (msg == WM_SIZING) {
                // Only run 60Hz WARP redraw timer during actual RESIZE; pure window MOVE lets DWM slide
                // the existing layered bitmap at 0% CPU!
                if (!self->resize_timer_active) {
                    SetTimer(h, kResizeRedrawTimerId, 16, nullptr);
                    self->resize_timer_active = true;
                }
                return TRUE;
            }
            if (msg == WM_EXITSIZEMOVE) {
                self->in_size_move = false;
                const bool was_resizing = self->resize_timer_active;
                if (self->resize_timer_active) {
                    KillTimer(h, kResizeRedrawTimerId);
                    self->resize_timer_active = false;
                }
                RECT rc{};
                if (GetWindowRect(h, &rc)) {
                    self->host.NotifyPanelGeometryChanged(rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top);
                }
                if (was_resizing || self->width != self->surface_w || self->height != self->surface_h) {
                    self->RenderFrame();
                }
                return 0;
            }
            if (msg == WM_TIMER && wp == kResizeRedrawTimerId) {
                if (self->stop_requested_ref.load(std::memory_order_acquire)) {
                    SendMessageW(h, WM_CANCELMODE, 0, 0);
                    return 0;
                }
                if (self->dx11_ready && self->shown &&
                    (self->width != self->surface_w || self->height != self->surface_h)) {
                    self->RenderFrame();
                }
                return 0;
            }
            if (msg == WM_DESTROY) {
                if (self->resize_timer_active) {
                    KillTimer(h, kResizeRedrawTimerId);
                    self->resize_timer_active = false;
                }
                return 0;
            }
            if (msg == WM_CLOSE) {
                if (self->stop_requested_ref.load(std::memory_order_acquire)) {
                    if (self->in_size_move) SendMessageW(h, WM_CANCELMODE, 0, 0);
                    return 0;
                }
                self->host.SetPanelOpenFromUi(false);
                self->SetVisible(false);
                return 0;
            }
            if (msg == WM_SIZE && wp != SIZE_MINIMIZED) {
                const UINT nw = LOWORD(lp);
                const UINT nh = HIWORD(lp);
                if (nw >= 64 && nh >= 64) {
                    self->width = nw;
                    self->height = nh;
                }
                return 0;
            }
            if (msg == WM_DISPLAYCHANGE) {
                self->EnsureWindowOnScreen();
                return 0;
            }
            if (msg == WM_ACTIVATE || msg == WM_ACTIVATEAPP) {
                self->SyncTopmostWithForeground();
            }
            if (msg == WM_KILLFOCUS) self->host.Panel().CancelShortcutCapture();
            if (msg == WM_XBUTTONDOWN) {
                const WORD xb = GET_XBUTTON_WPARAM(wp);
                const uint32_t vk = (xb == XBUTTON1) ? VK_XBUTTON1 : ((xb == XBUTTON2) ? VK_XBUTTON2 : 0u);
                if (vk != 0 && self->host.Panel().CaptureShortcut(vk, QueryCurrentModifiers())) {
                    return TRUE;
                }
            }
            if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
                const bool is_repeat = ((lp & (1LL << 30)) != 0);
                if (!is_repeat) {
                    const uint32_t vk = static_cast<uint32_t>(wp & 0xFFu);
                    const uint8_t mods = QueryCurrentModifiers();
                    if (self->host.Panel().CaptureShortcut(vk, mods)) return 0;
                    bool want_text = false;
                    if (self->gui) {
                        ImGui::SetCurrentContext(self->gui);
                        want_text = ImGui::GetIO().WantTextInput;
                    }
                    const KeyBindingSpec cur{vk, mods, {}};
                    KeyBindingSpec toggle_k{}, force_asi_k{}, reload_k{}, pause_k{};
                    // Uses leaf event_mutex_ (NEVER acquires GameThread runtime_mutex_ on WM_KEYDOWN!)
                    self->host.GetFastGlobalKeysSnapshot(toggle_k, force_asi_k, reload_k, pause_k);
                    const bool is_toggle_key = SpfInputRouter::OverlapsGlobalShortcut(cur, toggle_k) ||
                                               (force_asi_k.IsBound() && cur == force_asi_k);
                    if (!want_text && vk == VK_ESCAPE && self->host.Panel().IsRebindModalOpen()) {
                        self->host.Panel().CancelShortcutCapture();
                        return 0;
                    }
                    if (is_toggle_key || (!want_text && vk == VK_ESCAPE)) {
                        self->host.SetPanelOpenFromUi(false);
                        self->SetVisible(false);
                        return 0;
                    }
                    if (!want_text &&
                        (SpfInputRouter::OverlapsGlobalShortcut(cur, reload_k) ||
                         SpfInputRouter::OverlapsGlobalShortcut(cur, pause_k))) {
                        self->host.EnqueueRawKeyEvent(vk, true, mods, nullptr, true);
                        self->host.EnqueueRawKeyEvent(vk, false, mods, nullptr, true);
                        self->host.RequestGameThreadPump();
                        return 0;
                    }
                }
            }
            if (self->gui) {
                ImGui::SetCurrentContext(self->gui);
                if (ImGui_ImplWin32_WndProcHandler(h, msg, wp, lp)) return 1;
            }
            if (msg == WM_ERASEBKGND) return 1;
        } catch (const std::exception& e) {
            SpfLogger::Instance().Log(
                LogLevel::Error, "UI",
                "Caught C++ exception in OverlayWindowImpl::WndProc(msg=0x%X): %s", msg, e.what());
        } catch (...) {
            SpfLogger::Instance().Log(
                LogLevel::Error, "UI",
                "Caught unknown C++ exception in OverlayWindowImpl::WndProc(msg=0x%X)", msg);
        }
        return DefWindowProcW(h, msg, wp, lp);
    }
};

} // namespace

struct SpfOverlayWindow::SharedState {
    SpfRuntimeHost* host = nullptr;
    HANDLE wake_event = nullptr; // Owned until BOTH SpfOverlayWindow and the UI thread drop SharedState (0 UAF!)
    std::atomic<HWND> game_hwnd{nullptr};
    std::atomic<HWND> hwnd{nullptr};
    std::atomic<bool> running{false};
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> active_generation{true};
    std::atomic<bool> visible{false};
    std::shared_ptr<std::atomic<bool>> visible_mirror;
    std::shared_ptr<std::atomic<bool>> running_mirror;
    std::atomic<uint64_t> rendered_frames{0};
    std::atomic<uint32_t> last_corner_alpha{255};
    std::atomic<uint32_t> last_center_alpha{0};

    ~SharedState() {
        if (wake_event) {
            CloseHandle(wake_event);
            wake_event = nullptr;
        }
    }
};

SpfOverlayWindow::SpfOverlayWindow()
    : state_(std::make_shared<SharedState>()),
      visible_atom_(std::make_shared<std::atomic<bool>>(false)),
      running_atom_(std::make_shared<std::atomic<bool>>(false)) {}

SpfOverlayWindow::~SpfOverlayWindow() {
    Stop();
}

std::shared_ptr<SpfOverlayWindow::SharedState> SpfOverlayWindow::CopyState() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return state_;
}

void SpfOverlayWindow::SetGameWindow(HWND game_hwnd) {
    if (auto s = CopyState()) s->game_hwnd.store(game_hwnd, std::memory_order_release);
}

bool SpfOverlayWindow::IsRunning() const {
    return running_atom_->load(std::memory_order_acquire);
}
bool SpfOverlayWindow::IsWindowCreated() const {
    auto s = CopyState();
    return s && s->hwnd.load(std::memory_order_acquire) != nullptr;
}
bool SpfOverlayWindow::IsVisible() const {
    return visible_atom_->load(std::memory_order_acquire);
}
uint64_t SpfOverlayWindow::RenderedFrames() const {
    auto s = CopyState();
    return s ? s->rendered_frames.load(std::memory_order_acquire) : 0;
}
uint32_t SpfOverlayWindow::LastCornerAlpha() const {
    auto s = CopyState();
    return s ? s->last_corner_alpha.load(std::memory_order_acquire) : 255;
}
uint32_t SpfOverlayWindow::LastCenterAlpha() const {
    auto s = CopyState();
    return s ? s->last_center_alpha.load(std::memory_order_acquire) : 0;
}
HWND SpfOverlayWindow::PanelHwnd() const {
    auto s = CopyState();
    return s ? s->hwnd.load(std::memory_order_acquire) : nullptr;
}

bool SpfOverlayWindow::Start(SpfRuntimeHost* host, HWND game_hwnd) {
    if (!host) return false;
    if (auto cur = CopyState(); cur && cur->running.load(std::memory_order_acquire)) {
        cur->game_hwnd.store(game_hwnd, std::memory_order_release);
        return true;
    }
    auto next_state = std::make_shared<SharedState>();
    next_state->host = host;
    next_state->game_hwnd.store(game_hwnd, std::memory_order_release);
    next_state->stop_requested.store(false, std::memory_order_release);
    next_state->wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!next_state->wake_event) {
        return false;
    }
    next_state->visible_mirror = visible_atom_;
    next_state->running_mirror = running_atom_;
    next_state->running.store(true, std::memory_order_release);
    running_atom_->store(true, std::memory_order_release);
    visible_atom_->store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        state_ = next_state;
    }

    // Transfer an owning shared_ptr copy to the thread so wake_event/atomics can NEVER UAF on teardown!
    auto* thread_arg = new std::shared_ptr<SharedState>(next_state);
    thread_ = CreateThread(nullptr, 0, &SpfOverlayWindow::ThreadMain, thread_arg, 0, nullptr);
    if (!thread_) {
        delete thread_arg;
        next_state->running.store(false, std::memory_order_release);
        running_atom_->store(false, std::memory_order_release);
        return false;
    }
    return true;
}

void SpfOverlayWindow::Wake() {
    auto s = CopyState();
    if (s && s->wake_event) {
        SetEvent(s->wake_event);
    }
}

void SpfOverlayWindow::Stop() {
    auto s = CopyState();
    if (s) {
        s->active_generation.store(false, std::memory_order_release);
        s->stop_requested.store(true, std::memory_order_release);
        if (s->wake_event) {
            SetEvent(s->wake_event);
        }
        if (HWND h = s->hwnd.load(std::memory_order_acquire)) {
            // Break out of any active Win32 modal WM_ENTERSIZEMOVE drag/resize loop before waiting!
            PostMessageW(h, WM_CANCELMODE, 0, 0);
            PostMessageW(h, WM_CLOSE, 0, 0);
            PostMessageW(h, WM_NULL, 0, 0);
        }
    }
    if (thread_) {
        const DWORD wait_res = WaitForSingleObject(thread_, 4000);
        if (wait_res != WAIT_OBJECT_0 && s) {
            if (HWND h = s->hwnd.load(std::memory_order_acquire)) {
                PostMessageW(h, WM_CANCELMODE, 0, 0);
                PostMessageW(h, WM_QUIT, 0, 0);
            }
            WaitForSingleObject(thread_, 2000);
        }
        CloseHandle(thread_);
        thread_ = nullptr;
    }
    if (s) {
        s->running.store(false, std::memory_order_release);
        s->hwnd.store(nullptr, std::memory_order_release);
        s->visible.store(false, std::memory_order_release);
    }
    running_atom_->store(false, std::memory_order_release);
    visible_atom_->store(false, std::memory_order_release);
    // Detach our reference under state_mu_; if the thread were ever wedged in a GPU driver call,
    // its own shared_ptr keeps SharedState (including wake_event & atomics) alive until exit!
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        state_ = std::make_shared<SharedState>();
    }
}

DWORD WINAPI SpfOverlayWindow::ThreadMain(LPVOID param) {
    std::unique_ptr<std::shared_ptr<SharedState>> arg(static_cast<std::shared_ptr<SharedState>*>(param));
    if (arg && *arg) {
        try {
            RunLoop(*arg);
        } catch (const std::exception& e) {
            SpfLogger::Instance().Log(
                LogLevel::Error, "UI",
                "Caught C++ exception in SpfOverlayWindow::ThreadMain: %s", e.what());
        } catch (...) {
            SpfLogger::Instance().Log(
                LogLevel::Error, "UI",
                "Caught unknown C++ exception in SpfOverlayWindow::ThreadMain");
        }
        (*arg)->running.store(false, std::memory_order_release);
        if ((*arg)->active_generation.load(std::memory_order_acquire)) {
            if ((*arg)->running_mirror) (*arg)->running_mirror->store(false, std::memory_order_release);
            if ((*arg)->visible_mirror) (*arg)->visible_mirror->store(false, std::memory_order_release);
        }
    }
    return 0;
}

void SpfOverlayWindow::RunLoop(const std::shared_ptr<SharedState>& state) {
    std::unique_ptr<OverlayWindowImpl> impl;
    uint64_t last_rev = 0;
    uint64_t last_pub_rev = 0;
    int settle_frames = 0;
    int consecutive_failures = 0;
    // Prefer WARP (CPU software D3D11) so SPF NEVER creates a competing hardware GPU device,
    // VRAM allocations, or Map(D3D11_MAP_READ) GPU pipeline drain stalls inside DX12 Silver Palace!
    // Falls back to HARDWARE automatically if WARP is ever unavailable.
    D3D_DRIVER_TYPE preferred_driver = D3D_DRIVER_TYPE_WARP;
    LPARAM last_mouse_pos = -1;
    using FrameClock = std::chrono::steady_clock;
    FrameClock::time_point next_frame{};
    ULONGLONG retry_at = 0;

    auto wait_event_or_msg = [&](DWORD timeout_ms) {
        if (state->stop_requested.load(std::memory_order_acquire)) return;
        if (state->wake_event) {
            MsgWaitForMultipleObjects(1, &state->wake_event, FALSE, timeout_ms, QS_ALLINPUT);
        } else {
            Sleep(timeout_ms == INFINITE ? 50 : timeout_ms);
        }
    };

    while (!state->stop_requested.load(std::memory_order_acquire)) {
        bool had_msg = false;
        bool urgent_msg = false;
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                state->stop_requested.store(true, std::memory_order_release);
                break;
            }
            // WM_PAINT, WM_SETCURSOR and housekeeping messages do not change ImGui content.
            const UINT m = msg.message;
            // The compositor can post WM_MOUSEMOVE at the same point after an update.
            if (m == WM_MOUSEMOVE) {
                had_msg |= msg.lParam != last_mouse_pos;
                last_mouse_pos = msg.lParam;
            } else if (m == WM_MOUSELEAVE) {
                last_mouse_pos = -1;
            }
            const bool is_click_or_key =
                m == WM_LBUTTONDOWN || m == WM_LBUTTONUP || m == WM_LBUTTONDBLCLK ||
                m == WM_RBUTTONDOWN || m == WM_RBUTTONUP ||
                m == WM_MBUTTONDOWN || m == WM_MBUTTONUP ||
                m == WM_KEYDOWN || m == WM_SYSKEYDOWN || m == WM_CHAR;
            urgent_msg |= is_click_or_key;
            had_msg |= is_click_or_key || (m > WM_MOUSEFIRST && m <= WM_MOUSELAST) ||
                       (m >= WM_KEYFIRST && m <= WM_KEYLAST) || m == WM_MOUSELEAVE ||
                       m == WM_SETFOCUS || m == WM_KILLFOCUS || m == WM_SIZE || m == WM_CAPTURECHANGED;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (state->stop_requested.load(std::memory_order_acquire)) break;

        const bool panel_open = state->host && state->host->Panel().IsOpen();
        HWND game = state->game_hwnd.load(std::memory_order_acquire);
        const bool game_minimized = (game != nullptr && IsWindow(game) && IsIconic(game));
        const bool want_visible = panel_open && !game_minimized;

        // Prepare the hidden device, font and surface once, then sleep until requested.
        if (!impl) {
            if (retry_at && !want_visible) {
                wait_event_or_msg(INFINITE);
                continue;
            }
            const ULONGLONG now_t = GetTickCount64();
            if (now_t < retry_at) {
                wait_event_or_msg(static_cast<DWORD>(std::min<ULONGLONG>(retry_at - now_t, 500)));
                continue;
            }
            auto cand = std::make_unique<OverlayWindowImpl>(
                *state->host, state->game_hwnd, state->hwnd, state->visible, state->visible_mirror,
                state->active_generation, state->stop_requested, state->rendered_frames,
                state->last_corner_alpha, state->last_center_alpha);
            if (!cand->Create(preferred_driver)) {
                retry_at = GetTickCount64() + 3000;
                wait_event_or_msg(500);
                continue;
            }
            impl = std::move(cand);
            last_rev = 0;
            last_pub_rev = 0;
            settle_frames = 0;
            consecutive_failures = 0;
        }

        if (!want_visible) {
            if (impl->shown) {
                impl->SetVisible(false);
            }
            wait_event_or_msg(INFINITE); // True 0-wake kernel sleep until INS or WM_SIZE restore!
            continue;
        }
        impl->SyncTopmostWithForeground();

        const uint64_t cur_rev = state->host->UiRevision();
        const bool first_show = !impl->shown;
        const bool rev_changed = (cur_rev != last_rev);
        if (first_show && impl->presented && impl->last_generation == state->host->Store().Generation() &&
            impl->surface_w == impl->width && impl->surface_h == impl->height) {
            // Windows retains the last composited bitmap. Refresh its content immediately below.
            impl->SetVisible(true);
        }
        if (urgent_msg) settle_frames = std::max(settle_frames, 3);
        else if (first_show || had_msg) settle_frames = std::max(settle_frames, 2);
        else if (rev_changed) settle_frames = std::max(settle_frames, 1);

        if (settle_frames > 0) {
            const auto now = FrameClock::now();
            if (!first_show && !urgent_msg && now < next_frame) {
                // Merge high-rate pointer moves between frames, while clicks & keys process immediately.
                const auto delay = std::chrono::ceil<std::chrono::milliseconds>(next_frame - now);
                wait_event_or_msg(static_cast<DWORD>(delay.count()));
                continue;
            }
            next_frame = now + std::chrono::milliseconds(16);
            bool loaded_icons = false;
            const bool frame_ok = impl->RenderFrame(&loaded_icons);
            if (!frame_ok) {
                if (++consecutive_failures >= 3) {
                    preferred_driver = (impl->driver_type == D3D_DRIVER_TYPE_WARP)
                                           ? D3D_DRIVER_TYPE_HARDWARE
                                           : D3D_DRIVER_TYPE_WARP;
                    SpfLogger::Instance().Log(
                        LogLevel::Warn, "UI",
                        "3 consecutive offscreen D3D11 frame failures; self-healing to driver=%s",
                        preferred_driver == D3D_DRIVER_TYPE_WARP ? "WARP" : "HARDWARE");
                    impl.reset();
                    consecutive_failures = 0;
                    retry_at = GetTickCount64() + 500;
                    wait_event_or_msg(500);
                    continue;
                }
            } else {
                consecutive_failures = 0;
            }
            if (!state->host->Panel().IsOpen()) {
                impl->SetVisible(false);
            }
            const uint64_t pub_rev = state->host->PublishedPanelRevision();
            const uint64_t live_rev = state->host->UiRevision();
            // Only re-render if UiRevision bumped during this frame OR GameThread actually published a newer snapshot!
            // Never spin at 60 FPS WARP while waiting for a lagging GameThread to publish the same pub_rev!
            const bool rev_bumped_in_frame = (live_rev != cur_rev) || (pub_rev != 0 && pub_rev != last_pub_rev);
            last_pub_rev = pub_rev;
            last_rev = (pub_rev != 0) ? pub_rev : cur_rev;

            // Keep rendering while dragging, draining ImGui's trickled click queue, or after an event bumped UiRevision.
            bool interactive = false;
            bool has_queued_input = false;
            if (impl->gui) {
                ImGui::SetCurrentContext(impl->gui);
                const ImGuiIO& io = ImGui::GetIO();
                interactive = io.MouseDown[0] || io.MouseDown[1];
                has_queued_input = (impl->gui->InputEventsQueue.Size > 0);
            }
            if (!frame_ok || loaded_icons || interactive || has_queued_input || rev_bumped_in_frame) {
                settle_frames = std::max(settle_frames, 2);
            } else {
                --settle_frames;
            }
            if (!settle_frames) wait_event_or_msg(INFINITE);
        } else {
            // Open & completely idle: true 0-wake kernel sleep until next Win32 mouse/key input, WM_SIZE, or UiRevision Wake()!
            wait_event_or_msg(INFINITE);
        }
    }

    impl.reset();
}

} // namespace spf
