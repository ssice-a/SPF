#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "assets/spf_embedded_seed.h"
#include "assets/spf_iostore_scanner.h"
#include "core/spf_i18n.h"
#include "core/spf_log.h"
#include "entry/spf_runtime_host.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <set>
#include <sstream>

namespace spf {

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWideLocal(const std::string& s) {
    if (s.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring w(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), len);
    return w;
}

size_t QueryModuleImageSize(HMODULE mod) {
    if (!mod) return 0;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(mod);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
        reinterpret_cast<const uint8_t*>(mod) + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    return static_cast<size_t>(nt->OptionalHeader.SizeOfImage);
}

std::atomic<SpfRuntimeHost*> g_host{nullptr};
HANDLE g_bootstrap_thread = nullptr;
std::atomic<bool> g_shutdown_requested{false};
std::atomic<bool> g_explicit_shutdown_done{false};
wchar_t g_plugin_dir_wide[MAX_PATH]{};

bool ContainsCaseInsensitiveWide(std::wstring_view hay, std::wstring_view needle) {
    if (needle.empty() || hay.size() < needle.size()) return false;
    auto to_low = [](wchar_t c) -> wchar_t {
        return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
    };
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool ok = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (to_low(hay[i + j]) != to_low(needle[j])) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

bool EqualsCaseInsensitiveWide(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    return ContainsCaseInsensitiveWide(a, b);
}

bool StartsWithCaseInsensitiveWide(std::wstring_view s, std::wstring_view prefix) {
    if (s.size() < prefix.size()) return false;
    return ContainsCaseInsensitiveWide(s.substr(0, prefix.size()), prefix);
}

DWORD WINAPI BootstrapWorkerThread(LPVOID /*param*/) {
    try {
        if (g_shutdown_requested.load(std::memory_order_acquire)) return 0;
        const std::string plugin_dir_utf8 = WideToUtf8(g_plugin_dir_wide);
        auto* host = new SpfRuntimeHost();
        if (!host->Initialize(plugin_dir_utf8)) {
            delete host;
            return 0;
        }
        g_host.store(host, std::memory_order_release);
        host->EnableAutoWindowWatch(true);

        // Wait cleanly (up to 60s) for UE's real UnrealWindow HWND to appear — NEVER latch onto a temporary
        // splash screen, WebView2 login popup, UE4SS console, or sibling plugin's layered overlay (e.g. EFF)!
        // If cold-start PSO shader compilation takes >60s, RunEventDrivenWorkerLoop() keeps self-healing!
        for (int attempt = 0; attempt < 300 && !g_shutdown_requested.load(std::memory_order_acquire); ++attempt) {
            if (host->Win32Input().IsAttached()) break;
            if (host->EnsureBestGameWindowAttached(false)) break;
            if (attempt == 50) {
                SpfLogger::Instance().Log(
                    LogLevel::Info, "HOST",
                    "Waiting for UnrealWindow to appear (skipping splash/overlay windows)...");
            }
            Sleep(200);
        }

        // DoEarlyScan=0 deferred retry loop (mirrors Aurora SP UE4SS strategy):
        // Wait 2s after UnrealWindow appears for engine unpack & GUObjectArray CDO population, then auto-discover symbols!
        for (int retry = 0; retry < 30 && !g_shutdown_requested.load(std::memory_order_acquire); ++retry) {
            if (!host->Win32Input().IsAttached() || !host->OverlayWindow().IsRunning()) {
                host->EnsureBestGameWindowAttached(false);
            }
            if (host->UeBridge().IsReady()) break;
            for (int s = 0; s < 20 && !g_shutdown_requested.load(std::memory_order_acquire); ++s) {
                Sleep(100);
            }
            if (g_shutdown_requested.load(std::memory_order_acquire)) break;
            if (host->TryAutoDiscoverLiveUeSymbols()) break;
        }

        // Pure event-driven worker loop: kernel ReadDirectoryChangesW directory watch + debounced
        // async state.ini persistence + on-demand animation/reload timers + self-healing window attach
        // (INFINITE idle kernel sleep = 0.00% CPU once UnrealWindow is attached!).
        host->RunEventDrivenWorkerLoop();
    } catch (const std::exception& e) {
        SpfLogger::Instance().Log(
            LogLevel::Error, "HOST",
            "Caught C++ exception in BootstrapWorkerThread: %s", e.what());
    } catch (...) {
        SpfLogger::Instance().Log(
            LogLevel::Error, "HOST",
            "Caught unknown C++ exception in BootstrapWorkerThread");
    }
    return 0;
}

} // namespace

// ============================================================================
// 1. SpfRuntimeHost Coordinator
// ============================================================================

bool SpfRuntimeHost::IsExcludedGameWindowClass(std::wstring_view class_name) {
    if (class_name.empty()) return true;
    if (EqualsCaseInsensitiveWide(class_name, L"SPF_ModHub_LayeredOverlay") ||
        EqualsCaseInsensitiveWide(class_name, L"ConsoleWindowClass") ||
        EqualsCaseInsensitiveWide(class_name, L"IME") ||
        EqualsCaseInsensitiveWide(class_name, L"MSCTFIME UI") ||
        EqualsCaseInsensitiveWide(class_name, L"tooltips_class32") ||
        EqualsCaseInsensitiveWide(class_name, L"#32770") ||
        EqualsCaseInsensitiveWide(class_name, L"Static") ||
        EqualsCaseInsensitiveWide(class_name, L"ApplicationFrameWindow") ||
        EqualsCaseInsensitiveWide(class_name, L"Intermediate D3D Window")) {
        return true;
    }
    if (StartsWithCaseInsensitiveWide(class_name, L"Chrome_WidgetWin_") ||
        StartsWithCaseInsensitiveWide(class_name, L"EFF_") ||
        ContainsCaseInsensitiveWide(class_name, L"Splash")) {
        return true;
    }
    return false;
}

HWND SpfRuntimeHost::FindPreferredGameWindow(
    HWND exclude_hwnd, bool allow_fallback, bool* out_is_unreal) {
    if (out_is_unreal) *out_is_unreal = false;
    struct SearchCtx {
        DWORD pid = 0;
        HWND exclude = nullptr;
        bool allow_fallback = false;
        HWND best_unreal = nullptr;
        int64_t best_unreal_area = -1;
        HWND best_fallback = nullptr;
        int64_t best_fallback_area = -1;
    } ctx{GetCurrentProcessId(), exclude_hwnd, allow_fallback, nullptr, -1, nullptr, -1};

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<SearchCtx*>(lp);
            if (!hwnd || hwnd == c->exclude) return TRUE;
            DWORD wpid = 0;
            GetWindowThreadProcessId(hwnd, &wpid);
            if (wpid != c->pid || !IsWindowVisible(hwnd)) return TRUE;

            const LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            // NEVER hijack SPF's own layered window or sibling plugin overlays (EFF / ImGui tool windows)!
            if ((ex_style & (WS_EX_LAYERED | WS_EX_TOOLWINDOW)) != 0) return TRUE;

            wchar_t cls[128]{};
            const int clen = GetClassNameW(hwnd, cls, 128);
            if (clen <= 0) return TRUE;
            const std::wstring_view cls_sv(cls, static_cast<size_t>(clen));
            if (SpfRuntimeHost::IsExcludedGameWindowClass(cls_sv)) return TRUE;

            RECT rc{};
            const bool iconic = (IsIconic(hwnd) != FALSE);
            int64_t area = 0;
            LONG w = 0, h = 0;
            if (!iconic && GetClientRect(hwnd, &rc)) {
                w = rc.right - rc.left;
                h = rc.bottom - rc.top;
                area = static_cast<int64_t>(w) * static_cast<int64_t>(h);
            }

            if (ContainsCaseInsensitiveWide(cls_sv, L"UnrealWindow")) {
                if (iconic || (w >= 200 && h >= 200)) {
                    if (!c->best_unreal || area > c->best_unreal_area) {
                        c->best_unreal = hwnd;
                        c->best_unreal_area = area;
                    }
                }
                return TRUE;
            }

            if (c->allow_fallback && !iconic && w >= 640 && h >= 360) {
                if (!c->best_fallback || area > c->best_fallback_area) {
                    c->best_fallback = hwnd;
                    c->best_fallback_area = area;
                }
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    if (ctx.best_unreal) {
        if (out_is_unreal) *out_is_unreal = true;
        return ctx.best_unreal;
    }
    return ctx.best_fallback;
}

bool SpfRuntimeHost::AttachGameWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    overlay_window_.SetGameWindow(hwnd);
    const bool ok = win32_input_.AttachToWindow(hwnd, this);
    if (ok) {
        wchar_t cls[128]{};
        const int clen = GetClassNameW(hwnd, cls, 128);
        const bool is_unreal =
            (clen > 0) && ContainsCaseInsensitiveWide(std::wstring_view(cls, static_cast<size_t>(clen)), L"UnrealWindow");
        attached_to_unreal_window_.store(is_unreal, std::memory_order_release);
        ue_vtable_hooker_.SetGameThreadId(win32_input_.GameThreadId());
        if (overlay_window_.IsRunning()) {
            overlay_window_.Wake();
        }
    }
    return ok;
}

bool SpfRuntimeHost::EnsureBestGameWindowAttached(bool allow_fallback) {
    bool is_unreal = false;
    HWND found = FindPreferredGameWindow(overlay_window_.PanelHwnd(), allow_fallback, &is_unreal);
    if (!found) return false;

    const HWND cur = win32_input_.TargetWindow();
    const bool already_same = (cur == found && win32_input_.IsAttached() && IsWindow(cur));
    if (!already_same) {
        if (!AttachGameWindow(found)) return false;
    } else if (is_unreal) {
        attached_to_unreal_window_.store(true, std::memory_order_release);
    }

    if (!overlay_window_.IsRunning()) {
        StartOverlayWindow(found);
    } else {
        overlay_window_.SetGameWindow(found);
        overlay_window_.Wake();
    }
    if (ue_bridge_.IsReady()) {
        win32_input_.RequestGameThreadPump();
    }
    return true;
}

std::string SpfRuntimeHost::ResolvePluginPath(const std::string& maybe_rel) const {
    if (maybe_rel.empty()) return {};
    const std::filesystem::path p(Utf8ToWideLocal(maybe_rel));
    if (p.is_absolute()) return maybe_rel;
    const std::filesystem::path full = std::filesystem::path(Utf8ToWideLocal(plugin_root_dir_)) / p;
    return WideToUtf8(full.wstring());
}

std::string SpfRuntimeHost::ResolveDataPath(const std::string& maybe_rel) const {
    if (maybe_rel.empty()) return {};
    const std::filesystem::path p(Utf8ToWideLocal(maybe_rel));
    if (p.is_absolute()) return maybe_rel;

    // Strip redundant leading "SPF\" or "SPF/" because data_root_dir_ is already ...\SPF or ...\_SPF!
    std::string trimmed = maybe_rel;
    if (trimmed.size() >= 4 &&
        (trimmed[0] == 'S' || trimmed[0] == 's') &&
        (trimmed[1] == 'P' || trimmed[1] == 'p') &&
        (trimmed[2] == 'F' || trimmed[2] == 'f') &&
        (trimmed[3] == '\\' || trimmed[3] == '/')) {
        trimmed = trimmed.substr(4);
    }
    const std::filesystem::path full = std::filesystem::path(Utf8ToWideLocal(data_root_dir_)) / Utf8ToWideLocal(trimmed);
    return WideToUtf8(full.wstring());
}

namespace {

std::string ReadEnvVarUtf8(const wchar_t* name) {
    if (!name || !*name) return {};
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0 || needed > 32768u) return {};
    std::wstring buf(needed, L'\0');
    const DWORD got = GetEnvironmentVariableW(name, buf.data(), needed);
    if (got == 0 || got >= needed) return {};
    buf.resize(got);
    return WideToUtf8(buf);
}

std::vector<std::string> SplitMultiPathSpec(std::string_view raw) {
    std::string trimmed = TrimCopy(raw);
    // Only strip outer quotes if they wrap the ENTIRE string (not `"Path A" | "Path B"`!)
    if (trimmed.size() >= 2 &&
        (trimmed.front() == '"' || trimmed.front() == '\'') &&
        trimmed.back() == trimmed.front() &&
        trimmed.find(trimmed.front(), 1) == trimmed.size() - 1) {
        trimmed = TrimCopy(std::string_view(trimmed).substr(1, trimmed.size() - 2));
    }
    std::vector<std::string> out;
    std::string cur;
    char in_quote = '\0';
    auto flush_cur = [&]() {
        std::string item = TrimCopy(cur);
        cur.clear();
        if (item.size() >= 2 &&
            (item.front() == '"' || item.front() == '\'') &&
            item.back() == item.front() &&
            item.find(item.front(), 1) == item.size() - 1) {
            item = TrimCopy(std::string_view(item).substr(1, item.size() - 2));
        }
        if (!item.empty()) out.push_back(std::move(item));
    };
    for (char ch : trimmed) {
        if (in_quote != '\0') {
            if (ch == in_quote) in_quote = '\0';
            cur.push_back(ch);
        } else if (ch == '"' || ch == '\'') {
            in_quote = ch;
            cur.push_back(ch);
        } else if (ch == ';' || ch == '|') {
            flush_cur();
        } else {
            cur.push_back(ch);
        }
    }
    flush_cur();
    return out;
}

std::string CanonicalPathKey(const std::filesystem::path& p) {
    std::error_code ec;
    auto c = std::filesystem::canonical(p, ec);
    if (ec) {
        ec.clear();
        c = std::filesystem::weakly_canonical(p, ec);
    }
    return ToLowerAscii(WideToUtf8((ec ? p : c).wstring()));
}

std::string NormalizeExistingDirUtf8(const std::filesystem::path& p) {
    std::error_code ec;
    if (!std::filesystem::is_directory(p, ec) || ec) return {};
    auto c = std::filesystem::weakly_canonical(p, ec);
    return WideToUtf8((ec ? p : c).wstring());
}

bool IsSpfModManifestFilename(std::string_view fname_lower) {
    if (fname_lower == "mod.ini") return true;
    return fname_lower.size() > 8 && fname_lower.compare(fname_lower.size() - 8, 8, ".spf.ini") == 0;
}

} // namespace

std::string SpfRuntimeHost::AutoDetectPaksRootDir() const {
    auto probe_ancestors = [](const std::filesystem::path& start, int max_up) -> std::string {
        if (start.empty()) return {};
        std::error_code ec;
        std::filesystem::path cur = std::filesystem::weakly_canonical(start, ec);
        if (ec) cur = start;
        for (int up = 0; up <= max_up && !cur.empty(); ++up) {
            if (EqualsIgnoreCase(WideToUtf8(cur.filename().wstring()), "Paks") &&
                cur.has_parent_path() &&
                EqualsIgnoreCase(WideToUtf8(cur.parent_path().filename().wstring()), "Content")) {
                if (auto hit = NormalizeExistingDirUtf8(cur); !hit.empty()) return hit;
            }
            const std::filesystem::path c1 = cur / L"Content" / L"Paks";
            if (auto hit = NormalizeExistingDirUtf8(c1); !hit.empty()) return hit;
            const std::filesystem::path c2 = cur / L"SilverPalace" / L"Content" / L"Paks";
            if (auto hit = NormalizeExistingDirUtf8(c2); !hit.empty()) return hit;
            if (!cur.has_parent_path() || cur.parent_path() == cur) break;
            cur = cur.parent_path();
        }
        return {};
    };

    // Stage A: Walk up to 6 ancestors from SPF.asi location (covers Plugins/, scripts/, Everlight/Modules/,
    // UE4SS ue4ss/Mods/SPF/dlls/, Win64 root, and keeps offline unit tests isolated to their temp tree!).
    if (!plugin_root_dir_.empty()) {
        if (auto hit = probe_ancestors(std::filesystem::path(Utf8ToWideLocal(plugin_root_dir_)), 6); !hit.empty()) {
            return hit;
        }
    }

    // Stage B: Walk up from the running game executable (GetModuleFileNameW(nullptr)) so external DLL injectors
    // or mod managers loading SPF.asi from AppData/another drive ALWAYS locate the live game's Content\Paks!
    std::wstring exe_buf(512u, L'\0');
    DWORD exe_len = 0;
    for (;;) {
        exe_len = GetModuleFileNameW(nullptr, exe_buf.data(), static_cast<DWORD>(exe_buf.size()));
        if (exe_len == 0) break;
        if (exe_len < exe_buf.size() - 1u) {
            exe_buf.resize(exe_len);
            break;
        }
        if (exe_buf.size() >= 32768u) {
            exe_len = 0;
            break;
        }
        exe_buf.resize(exe_buf.size() * 2u, L'\0');
    }
    if (exe_len > 0) {
        const std::filesystem::path exe_dir = std::filesystem::path(exe_buf).parent_path();
        if (auto hit = probe_ancestors(exe_dir, 4); !hit.empty()) {
            return hit;
        }
    }
    return {};
}

std::vector<std::string> SpfRuntimeHost::AutoDetectModDirs() const {
    std::vector<std::string> out;
    std::unordered_set<std::string> seen_keys;
    const std::string paks_root = !paks_root_dir_.empty() ? paks_root_dir_ : AutoDetectPaksRootDir();
    std::string paks_canon;
    if (!paks_root.empty()) {
        paks_canon = CanonicalPathKey(std::filesystem::path(Utf8ToWideLocal(paks_root)));
        // Never allow a junction inside Content\Paks to bounce back to Content\Paks itself or any ancestor dir!
        if (!paks_canon.empty()) seen_keys.insert(paks_canon);
    }
    auto is_ancestor_of_paks = [&](const std::string& key) -> bool {
        if (paks_canon.empty() || key.empty() || key.size() >= paks_canon.size()) return false;
        if (paks_canon.compare(0, key.size(), key) != 0) return false;
        const char tail = key.back();
        const char sep = paks_canon[key.size()];
        return tail == '\\' || tail == '/' || sep == '\\' || sep == '/';
    };
    auto push_dir = [&](const std::filesystem::path& p) {
        const std::string norm = NormalizeExistingDirUtf8(p);
        if (norm.empty()) return;
        const std::string key = CanonicalPathKey(std::filesystem::path(Utf8ToWideLocal(norm)));
        if (is_ancestor_of_paks(key)) return;
        if (seen_keys.insert(key).second) {
            out.push_back(norm);
        }
    };

    if (!paks_root.empty()) {
        const std::filesystem::path paks_path(Utf8ToWideLocal(paks_root));
        // Scan all direct subdirectories of Content\Paks\ so EVERY mod manager works with zero hardcoding:
        //   Pass 1: Well-known manager folders in deterministic priority order
        //   Pass 2: Any other non-system, non-internal (_* / .*), non-disabled manager folder
        struct DirectSub {
            std::string name;
            std::string low_name;
            std::filesystem::path path;
        };
        std::vector<DirectSub> subs;
        std::error_code it_ec;
        for (auto it = std::filesystem::directory_iterator(paks_path, it_ec), end = std::filesystem::directory_iterator();
             !it_ec && it != end; it.increment(it_ec)) {
            const auto& entry = *it;
            std::error_code d_ec;
            if (!entry.is_directory(d_ec) || d_ec) continue;
            const std::string nm = WideToUtf8(entry.path().filename().wstring());
            if (nm.empty() || nm[0] == '_' || nm[0] == '.') continue;
            if (IsAuroraFolderNameDisabled(nm) || IsOfficialPaksSubdirName(nm)) continue;
            subs.push_back({nm, ToLowerAscii(nm), entry.path()});
        }

        static constexpr const char* kPreferredManagerFolders[] = {
            "auroramods", "~mods", "mods", "logicmods", "spfmods", "modloader",
        };
        std::vector<uint8_t> used(subs.size(), 0u);
        for (const char* pref : kPreferredManagerFolders) {
            for (size_t i = 0; i < subs.size(); ++i) {
                if (!used[i] && subs[i].low_name == pref) {
                    used[i] = 1u;
                    push_dir(subs[i].path);
                }
            }
        }
        std::vector<size_t> rest;
        for (size_t i = 0; i < subs.size(); ++i) {
            if (!used[i]) rest.push_back(i);
        }
        std::sort(rest.begin(), rest.end(), [&](size_t a, size_t b) {
            return subs[a].low_name < subs[b].low_name;
        });
        for (size_t idx : rest) {
            push_dir(subs[idx].path);
        }
    }

    // Portable / test fallback when no Content\Paks exists in the ancestor tree
    if (out.empty() && !plugin_root_dir_.empty()) {
        const std::filesystem::path root(Utf8ToWideLocal(plugin_root_dir_));
        for (const wchar_t* rel : {L"AuroraMods", L"~mods", L"Mods"}) {
            push_dir(root / rel);
        }
    }
    return out;
}

std::vector<std::string> SpfRuntimeHost::ResolveAllModScanDirs(const GlobalConfig& cfg) const {
    std::vector<std::string> out;
    std::unordered_set<std::string> seen_keys;
    const std::string paks_root = !paks_root_dir_.empty() ? paks_root_dir_ : AutoDetectPaksRootDir();

    auto push_dir_str = [&](const std::string& dir_utf8) {
        if (dir_utf8.empty()) return;
        const std::filesystem::path p(Utf8ToWideLocal(dir_utf8));
        const std::string norm = NormalizeExistingDirUtf8(p);
        if (norm.empty()) return;
        const std::string key = CanonicalPathKey(std::filesystem::path(Utf8ToWideLocal(norm)));
        if (seen_keys.insert(key).second) {
            out.push_back(norm);
        }
    };

    auto resolve_one_spec = [&](std::string_view spec) -> std::string {
        const std::string tok = TrimCopy(spec);
        if (tok.empty()) return {};
        const std::filesystem::path p(Utf8ToWideLocal(tok));
        if (p.is_absolute()) return tok;
        // Relative path resolution order: Content\Paks\<rel>, then data_root\<rel>, then plugin_root\<rel>
        if (!paks_root.empty()) {
            const auto cand = std::filesystem::path(Utf8ToWideLocal(paks_root)) / p;
            if (auto hit = NormalizeExistingDirUtf8(cand); !hit.empty()) return hit;
        }
        if (!data_root_dir_.empty()) {
            const auto cand = std::filesystem::path(Utf8ToWideLocal(data_root_dir_)) / p;
            if (auto hit = NormalizeExistingDirUtf8(cand); !hit.empty()) return hit;
        }
        return ResolvePluginPath(tok);
    };

    auto push_auto = [&]() {
        for (const auto& d : AutoDetectModDirs()) push_dir_str(d);
    };

    const std::string mods_spec = TrimCopy(cfg.mods_dir);
    if (mods_spec.empty() || EqualsIgnoreCase(mods_spec, "auto")) {
        push_auto();
    } else {
        for (const auto& tok : SplitMultiPathSpec(mods_spec)) {
            if (EqualsIgnoreCase(tok, "auto")) {
                push_auto();
            } else {
                push_dir_str(resolve_one_spec(tok));
            }
        }
    }

    // Additive extra_mods_dirs= (keeps auto-discovery while adding custom external manager folders!)
    if (!cfg.extra_mods_dirs.empty()) {
        for (const auto& tok : SplitMultiPathSpec(cfg.extra_mods_dirs)) {
            if (EqualsIgnoreCase(tok, "auto")) {
                push_auto();
            } else {
                push_dir_str(resolve_one_spec(tok));
            }
        }
    }

    // Optional mod-manager injected environment variables (SPF_MODS_DIR supports ';'-separated multi-paths)
    for (const wchar_t* env_name : {L"SPF_MODS_DIR", L"AURORA_MODS_DIR"}) {
        const std::string env_val = ReadEnvVarUtf8(env_name);
        if (env_val.empty()) continue;
        for (const auto& tok : SplitMultiPathSpec(env_val)) {
            push_dir_str(resolve_one_spec(tok));
        }
    }

    return out;
}

std::string SpfRuntimeHost::AutoDetectAuroraModsDir() const {
    const auto dirs = AutoDetectModDirs();
    return dirs.empty() ? std::string{} : dirs.front();
}

void SpfRuntimeHost::ReassertCameraAntiFadeIfEnabled(bool force) {
    if (!ue_bridge_.IsReady()) return;
    if (!config_.disable_camera_fade || store_.IsGlobalPaused()) return;
    const uint64_t now_ms = GetTickCount64();
    if (!force && last_antifade_reassert_ms_ != 0 && (now_ms - last_antifade_reassert_ms_) < 350u) {
        return;
    }
    last_antifade_reassert_ms_ = now_ms;
    if (force) {
        ue_runtime_.ApplyCameraAntiFade(true, true);
    } else {
        ue_runtime_.ReassertCameraAntiFade();
    }
}

void SpfRuntimeHost::ReassertHideUidIfEnabled(bool force_rescan, bool bypass_throttle) {
    if (!ue_bridge_.IsReady()) return;
    // Privacy protection: Hide UID intentionally remains active during F11 Global Pause!
    if (!config_.hide_uid) return;
    const uint64_t now_ms = GetTickCount64();
    if (!force_rescan && !bypass_throttle &&
        last_hide_uid_reassert_ms_ != 0 && (now_ms - last_hide_uid_reassert_ms_) < 1500u) {
        return;
    }
    last_hide_uid_reassert_ms_ = now_ms;
    if (force_rescan) {
        ue_runtime_.ApplyHideUid(true, true);
    } else {
        ue_runtime_.ReassertHideUid(false);
    }
}

void SpfRuntimeHost::RefreshRuntimeWakeAndPointerStateLocked() {
    const bool active_unpaused = !store_.IsGlobalPaused();
    const bool has_bound_ptr = active_unpaused && ue_runtime_.HasBoundPointerConsumer(store_);
    win32_input_.SetPointerTrackingEnabled(has_bound_ptr);
    win32_input_.SetPointerCursorRequirement(
        ue_runtime_.AllBoundPointersRequireCursor(store_), ue_runtime_.IsPointerDragging());
    ExprEvalContext wake_env;
    wake_env.game_in_cutscene = ue_bridge_.IsReady() && ue_bridge_.IsInCutsceneCached();
    const auto* bound_mods_ptr = ue_bridge_.IsReady() ? &ue_runtime_.BoundModIdsFast() : nullptr;
    const bool want_60hz = store_.AnyActiveCurveAnimation(bound_mods_ptr, &wake_env) ||
                           store_.AnyActiveSpringOrInteract(bound_mods_ptr) ||
                           ue_runtime_.Transitions().ActiveCount() > 0 ||
                           ue_runtime_.IsPointerDragging() ||
                           (active_unpaused && store_.HasActiveContinuousMpcOverrides(wake_env)) ||
                           (config_.hide_uid && ue_bridge_.HasPendingHideUidSweep());
    const bool want_gt = active_unpaused && ue_runtime_.HasActiveNiagaraGroundTraces();
    const uint32_t next_iv = want_60hz ? 16u : (want_gt ? ue_runtime_.MinGroundTraceIntervalMs() : 0u);
    const bool want_hf = (next_iv != 0u);
    const uint32_t prev_iv = high_freq_interval_ms_.exchange(next_iv, std::memory_order_acq_rel);
    const bool prev_hf = high_freq_tick_.exchange(want_hf, std::memory_order_acq_rel);
    if (want_hf && (!prev_hf || next_iv < prev_iv)) {
        WakeWorker();
    }
    if (ue_runtime_.HasDeferredLifecycleCleanups()) {
        win32_input_.RequestGameThreadPump();
    }
}

bool SpfRuntimeHost::SaveGlobalConfigAndSuppressWatchLocked() {
    // Suppress self-write watcher notifications BEFORE atomic MoveFileExW so WorkerThread never races ahead!
    self_cfg_suppress_until_ms_.store(GetTickCount64() + 1500u, std::memory_order_release);
    if (!SaveGlobalConfig(config_ini_path_, config_)) return false;
    std::error_code ec;
    const std::filesystem::path p(Utf8ToWideLocal(config_ini_path_));
    if (std::filesystem::is_regular_file(p, ec) && !ec) {
        const auto sz = std::filesystem::file_size(p, ec);
        const auto ft = ec ? std::filesystem::file_time_type{} : std::filesystem::last_write_time(p, ec);
        if (!ec) {
            std::lock_guard<std::mutex> slk(self_cfg_stamp_mu_);
            self_cfg_stamp_ = {static_cast<uint64_t>(sz), static_cast<int64_t>(ft.time_since_epoch().count())};
        }
    }
    return true;
}

void SpfRuntimeHost::SyncLiveBridgeBindings() {
    discovery_interval_ms_.store(0, std::memory_order_release);
    ue_vtable_hooker_.UninstallAll();
    ActivateVerifiedBridge(ue_vtable_hooker_.VerifyAndDiscover(ue_bridge_, discovered_cdos_));
}

void SpfRuntimeHost::ActivateVerifiedBridge(const Ue54SymbolVerificationReport& rep) {
    ++binding_revision_;
    if (rep.gnames_valid && ue_bridge_.IsReady()) {
        ue_runtime_.SetBackend(&ue_bridge_);
        ui_orchestrator_.SetUmgBackend(&ue_bridge_);
        ue_bridge_.SetOnDemandBindCallback([this](void* comp) {
            ExprEvalContext bind_env;
            bind_env.game_in_cutscene = ue_bridge_.IsInCutsceneCached();
            const uint64_t bind_now_ms = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
            return ue_vtable_hooker_.TryBindSingleComponentOnDemand(
                comp, ue_bridge_, discovered_cdos_, ue_runtime_, store_, bind_env, bind_now_ms);
        });
        ue_bridge_.SetOnWidgetCreatedCallback([this]() {
            ue_vtable_hooker_.EnsureUmgControlHooks(ue_bridge_);
            ue_vtable_hooker_.EnsureBflSpfApiHooked(ue_bridge_);
        });
        ue_bridge_.SetOnUmgMutatedCallback([this]() {
            // Keep SpfInputRouter panel-open flag synchronized if a native UMG Shell closed itself via Blueprint [X]!
            input_router_.SetPanelOpen(ui_orchestrator_.IsShellOpen() || panel_.IsOpen());
            MarkStateDirty(1000u);
            BumpUiRevision();
            if (panel_.IsOpen()) {
                PublishPanelSnapshotLocked();
                overlay_window_.Wake();
            }
            RefreshRuntimeWakeAndPointerStateLocked();
        });
        ue_vtable_hooker_.SetCalibrationWake([this]() { SchedulePostBindVerify(32u, 1); });
        ue_vtable_hooker_.SetLifecycleChangeCallback([this]() {
            RefreshRuntimeWakeAndPointerStateLocked();
            const bool need_phys_retry = ue_runtime_.HasPendingPhysicsRetry();
            const bool need_verify = ue_vtable_hooker_.HasPendingNativeDetourCalibration() ||
                                     need_phys_retry;
            // NEVER run synchronous GUObjectArray HideUid sweeps or AntiFade ProcessEvents inside OnRegister/OnUnregister!
            pending_reassert_antifade_uid_.store(true, std::memory_order_release);
            if (need_verify) {
                SchedulePostBindVerify(need_phys_retry ? 50u : 250u, need_phys_retry ? 3 : 1);
            } else {
                SchedulePostBindVerify(200u, 1);
            }
            BumpUiRevision();
            if (panel_.IsOpen()) {
                overlay_window_.Wake();
            }
        });
        ue_vtable_hooker_.SetUidWidgetMatchedCallback([this]() {
            uid_post_bind_bypass_throttle_.store(true, std::memory_order_release);
            SchedulePostBindVerify(150u, 1);
        });
        ue_vtable_hooker_.SetContextChangeCallback([this](bool in_cutscene) {
            // Defer heavy map-transition (PurgeStaleCaches, AntiFade, time-sliced HideUid, OnMapTransition)
            // and cutscene resync OFF UE's ClientRestart/SetViewTarget hook stack onto the next GameThread pump!
            bool wake_pump = false;
            if (ue_bridge_.ConsumeMapContextChanged()) {
                pending_map_transition_.store(true, std::memory_order_release);
                wake_pump = true;
            }
            if (in_cutscene != prev_in_cutscene_) {
                pending_cutscene_val_.store(in_cutscene, std::memory_order_release);
                pending_cutscene_resync_.store(true, std::memory_order_release);
                wake_pump = true;
            }
            if (wake_pump) {
                win32_input_.RequestGameThreadPump();
            }
        });
        live_bridge_ctx_.runtime_mutex = &runtime_mutex_;
        ue_vtable_hooker_.InstallHooksForDiscoveredCdos(discovered_cdos_, &ue_bridge_, &live_bridge_ctx_);
        initial_bind_pending_.store(true, std::memory_order_release);
        win32_input_.RequestGameThreadPump();
        WakeWorker();
        SpfLogger::Instance().Log(
            LogLevel::Info, "HOST",
            "Live UE 5.4 reflection bridge ACTIVE (cdos=%zu pe_hooks=%zu lifecycle_hooks=%zu ufunc_hooks=%zu cpp_detour=%d/%d zero_polling=%d).",
            rep.discovered_target_cdos,
            ue_vtable_hooker_.HookedVTableCount(),
            ue_vtable_hooker_.LifecycleHookedVTableCount(),
            ue_vtable_hooker_.HookedUFuncExecCount(),
            ue_vtable_hooker_.HasNativeShowMaterialSectionHook() ? 1 : 0,
            ue_vtable_hooker_.HasNativeShowAllSectionsHook() ? 1 : 0,
            ue_vtable_hooker_.HasFullLifecycleHooks() ? 1 : 0);
    } else {
        ue_vtable_hooker_.SetLifecycleChangeCallback({});
        ue_vtable_hooker_.SetContextChangeCallback({});
        ue_bridge_.SetOnWidgetCreatedCallback({});
        ue_bridge_.SetOnUmgMutatedCallback({});
        ue_bridge_.SetOnDemandBindCallback({});
        ue_runtime_.SetBackend(nullptr);
        ui_orchestrator_.SetUmgBackend(nullptr);
        SpfLogger::Instance().Log(
            LogLevel::Info, "HOST",
            "UE 5.4 symbols not yet bound (%s); standalone layered panel ready.", rep.detail.c_str());
    }
}

bool SpfRuntimeHost::Initialize(const std::string& plugin_root_dir) {
    if (initialized_) return true;
    plugin_root_dir_ = plugin_root_dir;
    if (!shutdown_event_) shutdown_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!worker_wake_event_) worker_wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    // Resolve manager-safe persistent data root:
    //   1) Explicit env override SPF_DATA_DIR (for third-party launchers that want custom persistent storage)
    //   2) Portable mode: <PluginDir>\SPF\spf.ini already exists next to SPF.asi
    //   3) Reuse any already-initialized _SPF\spf.ini (<Paks>\_SPF, <Paks>\AuroraMods\_SPF, or <ModDir>\_SPF)
    //      so existing Aurora or multi-manager users NEVER lose config/state/custom presets!
    //   4) Fresh install:
    //        - If <Paks>\AuroraMods exists -> <Paks>\AuroraMods\_SPF (preserves Aurora layout)
    //        - Else if <Paks> exists       -> <Paks>\_SPF (manager-agnostic; survives Plugins\ wipes by ANY manager!)
    //        - Else if <PluginDir>\AuroraMods exists -> <PluginDir>\AuroraMods\_SPF
    //        - Else fallback               -> <PluginDir>\SPF
    std::error_code ec;
    paks_root_dir_ = AutoDetectPaksRootDir();
    const std::filesystem::path plugin_path(Utf8ToWideLocal(plugin_root_dir_));
    const std::filesystem::path portable_dir = plugin_path / L"SPF";
    std::string env_data_dir = TrimCopy(ReadEnvVarUtf8(L"SPF_DATA_DIR"));
    if (env_data_dir.size() >= 2 &&
        (env_data_dir.front() == '"' || env_data_dir.front() == '\'') &&
        env_data_dir.back() == env_data_dir.front() &&
        env_data_dir.find(env_data_dir.front(), 1) == env_data_dir.size() - 1) {
        env_data_dir = TrimCopy(std::string_view(env_data_dir).substr(1, env_data_dir.size() - 2));
    }
    const auto detected_mod_dirs = AutoDetectModDirs();

    auto has_spf_ini = [](const std::filesystem::path& dir) -> bool {
        std::error_code fec;
        return std::filesystem::is_regular_file(dir / L"spf.ini", fec) && !fec;
    };

    if (!env_data_dir.empty()) {
        const std::filesystem::path env_p(Utf8ToWideLocal(env_data_dir));
        ec.clear();
        std::filesystem::create_directories(env_p, ec);
        std::error_code dir_ec;
        if (!ec || std::filesystem::is_directory(env_p, dir_ec)) {
            data_root_dir_ = WideToUtf8(env_p.wstring());
        } else {
            ec.clear();
            std::filesystem::create_directories(portable_dir, ec);
            data_root_dir_ = WideToUtf8(portable_dir.wstring());
        }
    } else if (has_spf_ini(portable_dir)) {
        data_root_dir_ = WideToUtf8(portable_dir.wstring());
    } else {
        std::filesystem::path chosen_data_dir;
        if (!paks_root_dir_.empty()) {
            const std::filesystem::path paks_p(Utf8ToWideLocal(paks_root_dir_));
            const std::filesystem::path paks_spf = paks_p / L"_SPF";
            const std::filesystem::path aurora_dir = paks_p / L"AuroraMods";
            const std::filesystem::path aurora_spf = aurora_dir / L"_SPF";
            if (has_spf_ini(paks_spf)) {
                chosen_data_dir = paks_spf;
            } else if (has_spf_ini(aurora_spf)) {
                chosen_data_dir = aurora_spf;
            } else {
                for (const auto& md : detected_mod_dirs) {
                    const std::filesystem::path cand = std::filesystem::path(Utf8ToWideLocal(md)) / L"_SPF";
                    if (has_spf_ini(cand)) {
                        chosen_data_dir = cand;
                        break;
                    }
                }
            }
            if (chosen_data_dir.empty()) {
                if (std::filesystem::is_directory(aurora_dir, ec) && !ec) {
                    chosen_data_dir = aurora_spf;
                } else {
                    chosen_data_dir = paks_spf;
                }
            }
        } else {
            const std::filesystem::path local_aurora = plugin_path / L"AuroraMods";
            if (std::filesystem::is_directory(local_aurora, ec) && !ec) {
                chosen_data_dir = local_aurora / L"_SPF";
            } else {
                chosen_data_dir = portable_dir;
            }
        }
        ec.clear();
        std::filesystem::create_directories(chosen_data_dir, ec);
        std::error_code dir_ec;
        if (ec && !std::filesystem::is_directory(chosen_data_dir, dir_ec)) {
            ec.clear();
            std::filesystem::create_directories(portable_dir, ec);
            chosen_data_dir = portable_dir;
        }
        data_root_dir_ = WideToUtf8(chosen_data_dir.wstring());
    }

    // Self-contained single-ASI bootstrap: auto-seed default configs, versioned game_profile.ini,
    // 29 pre-baked builtin DDS icons, and first-run default logic pack into _SPF/ (zero-decomp
    // fast path <0.1ms when already present & up to date; NEVER overwrites user spf.ini/state.ini).
    EmbeddedSeedReport seed_rep;
    const bool seed_ok = EnsureEmbeddedSeedPack(data_root_dir_, &seed_rep);

    config_ini_path_ = ResolveDataPath("spf.ini");
    LoadGlobalConfig(config_ini_path_, config_);
    auto_hot_reload_cached_.store(config_.auto_hot_reload, std::memory_order_release);
    state_file_path_ = ResolveDataPath(config_.state_file);
    offsets_ini_path_ = ResolveDataPath(config_.ue_offsets_file);
    game_profile_ini_path_ = ResolveDataPath(config_.game_profile_file);
    log_file_path_ = ResolveDataPath(config_.log_file);

    SpfLogger::Instance().Initialize(log_file_path_, ParseLogLevel(config_.log_level));
    SpfLogger::Instance().Log(
        LogLevel::Info, "HOST",
        "SPF initializing: plugin_root=%s paks_root=%s data_root=%s",
        plugin_root_dir_.c_str(),
        paks_root_dir_.empty() ? "(none)" : paks_root_dir_.c_str(),
        data_root_dir_.c_str());
    if (!seed_ok) {
        SpfLogger::Instance().Log(
            LogLevel::Warn, "HOST",
            "Embedded seed bootstrap incomplete: extracted=%u upgraded=%u skipped=%u failed=%u err=%s",
            seed_rep.extracted, seed_rep.upgraded, seed_rep.skipped, seed_rep.failed, seed_rep.error.c_str());
    } else if (seed_rep.extracted > 0 || seed_rep.upgraded > 0) {
        SpfLogger::Instance().Log(
            LogLevel::Info, "HOST",
            "Embedded seed pack synced to _SPF: fresh=%d extracted=%u upgraded=%u skipped=%u (profile=v%u elapsed=%lluus)",
            seed_rep.fresh_init ? 1 : 0,
            seed_rep.extracted, seed_rep.upgraded, seed_rep.skipped,
            seed_rep.profile_version,
            static_cast<unsigned long long>(seed_rep.elapsed_us));
    }

    ReloadGameProfile();
    resources_.SetAssetsRootDir(ResolveDataPath(config_.assets_dir));
    input_router_.SetGlobalConfig(config_);
    ue_runtime_.SetGlobalConfig(config_);

    const HMODULE main_exe = GetModuleHandleW(nullptr);
    const uintptr_t main_exe_base = reinterpret_cast<uintptr_t>(main_exe);
    const size_t main_exe_size = QueryModuleImageSize(main_exe);
    std::string off_err;
    // Load explicit RVAs & patterns immediately (zero heavy scan on t=0; deferred retry runs after UnrealWindow!)
    ue_bridge_.LoadOffsetsAndBind(offsets_ini_path_, main_exe_base, 0, &off_err);
    ue_bridge_.Reflection().MutableSymbols().image_size = main_exe_size;
    SyncLiveBridgeBindings();

    // Load persisted state.ini (atomic INI format)
    {
        std::error_code st_ec;
        if (std::filesystem::is_regular_file(Utf8ToWideLocal(state_file_path_), st_ec) && !st_ec) {
            store_.LoadPersistedState(state_file_path_);
        }
        panel_.ApplyPanelMemory(store_.PanelMemory());
    }
    const auto rep = ReloadAllMods();
    SpfLogger::Instance().Log(
        LogLevel::Info, "HOST",
        "Initial generation #%llu published: loaded=%zu failed=%zu native_umg_shell=%d",
        static_cast<unsigned long long>(rep.generation),
        rep.loaded_mods, rep.failed_mods,
        ui_orchestrator_.IsUsingNativeUmgShell() ? 1 : 0);

    initialized_ = true;
    return true;
}

bool SpfRuntimeHost::BindUeSymbols(const Ue54SymbolTable& symbols) {
    // Uninstall any live hooks BEFORE acquiring runtime_mutex_ to prevent AB-BA drain stall!
    ue_vtable_hooker_.UninstallAll();
    std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
    publish_on_bind_ = false;
    ue_bridge_.Configure(ue_bridge_.Reflection().Profile(), symbols);
    discovery_interval_ms_.store(0, std::memory_order_release);
    ActivateVerifiedBridge(ue_vtable_hooker_.VerifyAndDiscover(ue_bridge_, discovered_cdos_));
    if (initialized_.load(std::memory_order_acquire)) {
        ExprEvalContext env;
        ue_runtime_.ResyncAllComponents(store_, env);
        ui_orchestrator_.OnGenerationPublished(store_, config_, ue_runtime_.CollectEntityCounts(), env);
    }
    return ue_bridge_.IsReady();
}

bool SpfRuntimeHost::TryAutoDiscoverLiveUeSymbols() {
    const HMODULE main_exe = GetModuleHandleW(nullptr);
    const uintptr_t base = reinterpret_cast<uintptr_t>(main_exe);
    const size_t size = QueryModuleImageSize(main_exe);
    if (base == 0 || size == 0) return false;

    // Discovery already runs on the bootstrap worker. Give it private state so
    // input and UI do not wait on runtime_mutex_ during the expensive read-only phase.
    auto probe = std::make_unique<SpfUe54LiveBridge>();
    uint64_t revision;
    std::string symbol_cache_path;
    {
        std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
        if (!initialized_.load(std::memory_order_acquire) || ue_bridge_.IsReady()) return ue_bridge_.IsReady();
        revision = binding_revision_;
        symbol_cache_path = ResolveDataPath("symbol_cache.ini");
        probe->Configure(ue_bridge_.Reflection().Profile(), ue_bridge_.Reflection().Symbols());
    }
    auto discovery = std::make_unique<SpfUe54ClassVTableHooker>();
    if (!discovery->AutoDiscoverSymbolsInImage(*probe, base, size, symbol_cache_path)) return false;
    probe->Reflection().MutableSymbols().image_size = size;
    Ue54DiscoveredCdos cdos;
    const auto report = discovery->VerifyAndDiscover(*probe, cdos);
    if (!report.gnames_valid || !report.gobjects_valid || !probe->IsReady()) return false;

    // Drain any prior hooks OFF runtime_mutex_ (no-op on initial cold bind).
    ue_vtable_hooker_.UninstallAll();

    std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
    // An explicit host binding made during discovery takes precedence.
    if (!initialized_.load(std::memory_order_acquire) || g_shutdown_requested.load(std::memory_order_acquire)) return false;
    if (revision != binding_revision_ || ue_bridge_.IsReady()) return ue_bridge_.IsReady();
    const auto& refl = probe->Reflection();
    ue_bridge_.Configure(refl.Profile(), refl.Symbols());
    if (cdos.player_controller_cdo) ue_bridge_.SetPlayerControllerClass(refl.GetObjectClass(cdos.player_controller_cdo));
    if (cdos.world_cdo) ue_bridge_.SetWorldClass(refl.GetObjectClass(cdos.world_cdo));
    if (cdos.primitive_comp_cdo) ue_bridge_.SetPrimitiveComponentClass(refl.GetObjectClass(cdos.primitive_comp_cdo));
    if (cdos.live_game_engine) ue_bridge_.CacheLiveGameEngine(cdos.live_game_engine);
    if (cdos.widget_bp_lib_cdo) ue_bridge_.CacheWidgetLibrary(cdos.widget_bp_lib_cdo);
    if (cdos.kismet_sys_lib_cdo) ue_bridge_.CacheKismetLibrary(cdos.kismet_sys_lib_cdo);
    if (cdos.kismet_mat_lib_cdo) ue_bridge_.CacheMaterialLibrary(cdos.kismet_mat_lib_cdo);
    if (cdos.gameplay_statics_cdo) ue_bridge_.CacheGameplayStatics(cdos.gameplay_statics_cdo);
    discovered_cdos_ = std::move(cdos);
    publish_on_bind_ = true;
    if (win32_input_.IsAttached()) {
        // Defer live UE VTable patching to GameThread (OnGameThreadTick) so worker thread NEVER patches
        // live UE .rdata vtables concurrently while GameThread dispatches virtual calls!
        pending_bridge_report_ = report;
        pending_deferred_bridge_activation_ = true;
        win32_input_.RequestGameThreadPump();
    } else {
        ActivateVerifiedBridge(report);
    }
    return true;
}

void SpfRuntimeHost::Shutdown(bool allow_ue_calls) {
    if (!initialized_.exchange(false, std::memory_order_acq_rel)) return;
    SignalShutdown();
    const SpfPerfSnapshot perf = BuildPerfSnapshot();
    SpfLogger::Instance().Log(
        LogLevel::Info, "PERF",
        "Session summary: mode=%s whitelist=%d event_ticks=%llu avg=%lluus max=%lluus total_hook=%lluus on_reg=%llu on_unreg=%llu set_mesh=%llu "
        "hook_skip=%llu key_skip=%llu ufunc_exec=%llu ufunc_skip=%llu cpp_guard=%llu bone_q=%llu "
        "hook_max_us=(bind=%llu ctx=%llu show=%llu ufunc=%llu) pe_hook=%llu(hit=%llu skip=%llu) tracked=%zu evictions=%llu",
        perf.lifecycle_hooks_active ? "event_driven" : "fallback",
        perf.mod_whitelist_active ? 1 : 0,
        static_cast<unsigned long long>(perf.event_ticks),
        static_cast<unsigned long long>(perf.avg_tick_us),
        static_cast<unsigned long long>(perf.max_tick_us),
        static_cast<unsigned long long>(perf.total_hook_us),
        static_cast<unsigned long long>(perf.on_register_events),
        static_cast<unsigned long long>(perf.on_unregister_events),
        static_cast<unsigned long long>(perf.set_skinned_events),
        static_cast<unsigned long long>(perf.hook_fast_skips),
        static_cast<unsigned long long>(perf.wndproc_key_fast_skips),
        static_cast<unsigned long long>(ue_vtable_hooker_.UFuncExecHits()),
        static_cast<unsigned long long>(ue_vtable_hooker_.UFuncFastSkips()),
        static_cast<unsigned long long>(ue_vtable_hooker_.NativeShowSectionGuardHits()),
        static_cast<unsigned long long>(ue_bridge_.BoneQueryCount()),
        static_cast<unsigned long long>(perf.bind_max_us),
        static_cast<unsigned long long>(perf.ctx_max_us),
        static_cast<unsigned long long>(perf.show_detour_max_us),
        static_cast<unsigned long long>(perf.ufunc_max_us),
        static_cast<unsigned long long>(perf.pe_hook_calls),
        static_cast<unsigned long long>(perf.pe_hits),
        static_cast<unsigned long long>(perf.pe_skips),
        perf.tracked_meshes,
        static_cast<unsigned long long>(ue_bridge_.StaleGcEvictions()));
    SpfLogger::Instance().Log(LogLevel::Info, "HOST", "SPF shutting down (allow_ue_calls=%d)...", allow_ue_calls ? 1 : 0);

    // Strict race-free teardown order:
    //   1) Detach WndProc pump FIRST so no new OnGameThreadTick enters while tearing down hooks/overlay!
    //   2) Uninstall & drain all UE hooks OFF runtime_mutex_ (zero AB-BA stall!).
    //   3) Stop dedicated overlay UI thread cleanly.
    //   4) Under runtime_mutex_, restore memory/UE state, save persisted state, release UI & GPU resources.
    //   5) Shut down logger BEFORE closing worker_wake_event_!
    win32_input_.Detach();
    ue_vtable_hooker_.UninstallAll();
    overlay_window_.Stop();
    {
        std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
        if (allow_ue_calls && ue_bridge_.IsReady()) {
            ue_runtime_.ApplyCameraAntiFade(false);
            ue_runtime_.ApplyHideUid(false);
        } else {
            ue_bridge_.RestoreAntiFadeMemoryOnly();
            ue_bridge_.RestoreHideUidMemoryOnly();
        }
        ue_bridge_.RestoreUnlockedExcludedPhysicsBonesMemoryOnly();
        ue_bridge_.RestoreMorphTargetCompatMemoryOnly();
        ue_bridge_.RestoreSavedNeedInitPpabpMemoryOnly();
        ue_bridge_.UnpinAllRootMaterialsMemoryOnly();
        ue_bridge_.ClearNiagaraTemplateCache(allow_ue_calls);
        PanelPersistedMemory mem = store_.PanelMemory();
        panel_.CapturePanelMemory(mem);
        store_.SetPanelMemory(mem);
        ui_orchestrator_.Shutdown(allow_ue_calls);
    }
    if (config_dirty_.load(std::memory_order_acquire)) {
        FlushConfigSaveIfDue(0, true);
    }
    state_dirty_.store(true, std::memory_order_release);
    FlushStateSaveIfDue(0, true);
    resources_.ReleaseAll();
    SpfLogger::Instance().Shutdown();
    if (worker_wake_event_) {
        CloseHandle(worker_wake_event_);
        worker_wake_event_ = nullptr;
    }
    if (shutdown_event_) {
        CloseHandle(shutdown_event_);
        shutdown_event_ = nullptr;
    }
}

void SpfRuntimeHost::ReloadGameProfile() {
    game_profile_ini_path_ = ResolveDataPath(config_.game_profile_file);
    std::string prof_err;
    bool user_overlay_loaded = false;
    const bool loaded = LoadGameProfileWithUserOverlay(
        game_profile_ini_path_, game_profile_, &prof_err, &user_overlay_loaded);
    const std::string primary_trans =
        !game_profile_.translucent_parents.empty() ? game_profile_.translucent_parents.front() : std::string{};
    store_.SetMaterialDefaults(primary_trans, game_profile_.opacity_param);
    std::vector<std::string> dissolve_parents;
    if (!game_profile_.dissolve_direct_parent.empty()) {
        dissolve_parents.push_back(game_profile_.dissolve_direct_parent);
    }
    if (!game_profile_.dissolve_flowmap_parent.empty()) {
        dissolve_parents.push_back(game_profile_.dissolve_flowmap_parent);
    }
    ue_bridge_.SetMaterialDefaults(
        game_profile_.translucent_parents,
        game_profile_.opacity_param,
        game_profile_.opacity_masked_param,
        game_profile_.translucent_reset_scalars,
        std::move(dissolve_parents),
        game_profile_.morph_usage_bit_override);
    ue_runtime_.SetAntiFadeProfile(game_profile_.anti_fade);
    ue_bridge_.SetAntiFadeProfile(game_profile_.anti_fade);
    ue_runtime_.SetHideUidProfile(game_profile_.hide_uid);
    ue_bridge_.SetHideUidProfile(game_profile_.hide_uid);
    cached_game_profile_snap_.reset();
    SpfLogger::Instance().Log(
        LogLevel::Info, "HOST",
        "Game profile %s: %s (v%d user_overlay=%d char_aliases=%zu translucent_parents=%zu anti_fade_fields=%zu anti_fade_mpcs=%zu hide_uid_rules=%zu)",
        loaded ? "loaded" : "not found (using built-in defaults)",
        game_profile_ini_path_.c_str(),
        game_profile_.profile_version,
        user_overlay_loaded ? 1 : 0,
        game_profile_.character_names.size(),
        game_profile_.translucent_parents.size(),
        game_profile_.anti_fade.field_rules.size(),
        game_profile_.anti_fade.mpc_scalars.size(),
        game_profile_.hide_uid.widget_rules.size());
}

std::vector<ModProgram> SpfRuntimeHost::ScanAndCompileModCandidates(
    const std::vector<std::string>& mods_dirs,
    const std::string& custom_dir,
    const std::string& logic_dir,
    std::unordered_map<std::string, std::string>& io_dir_to_mod_id,
    const GameProfileConfig* game_profile) const {
    std::vector<ModProgram> candidates;
    // Pre-scan _SPF\i18n once per reload batch so ApplyExternalModTranslations is O(M + F) instead of O(M * F)!
    const ExternalModI18nIndex ext_mod_i18n_idx = BuildExternalModTranslationIndex(data_root_dir_);
    std::unordered_set<std::string> visited_dirs;
    std::unordered_set<std::string> seen_ini_keys;

    auto scan_dir = [&](const std::string& dir_utf8) {
        if (dir_utf8.empty()) return;
        const std::filesystem::path root(Utf8ToWideLocal(dir_utf8));
        std::error_code root_ec;
        if (!std::filesystem::is_directory(root, root_ec) || root_ec) return;

        // Bounded recursive discovery (up to 8 levels deep) across ANY mod manager directory structure:
        //   - Supports nested/wrapped archives (ModA/ModA/mod.ini), flat managers (*.spf.ini), AND NTFS Junctions/Symlinks!
        //   - Cycle-safe via canonical directory set; strictly prunes `_`-prefixed (_SPF/_backup), `.`-prefixed,
        //     and disabled folders (disabled / DISABLED_* / DISABLED-* / *.disabled / *.off)!
        constexpr int kMaxModScanDepth = 8;
        struct FoundManifest {
            std::string sort_key;
            std::filesystem::path dir_path;
            std::filesystem::path ini_path;
            bool is_root = false;
        };
        std::vector<FoundManifest> found_manifests;

        const bool root_is_paks = EqualsIgnoreCase(WideToUtf8(root.filename().wstring()), "paks");
        auto collect_recursive = [&](auto&& self, const std::filesystem::path& cur, int depth, const std::string& rel_prefix) -> void {
            const std::string canon_key = CanonicalPathKey(cur);
            if (!visited_dirs.insert(canon_key).second) return;

            std::vector<std::pair<std::string, std::filesystem::path>> ini_files;
            std::vector<std::pair<std::string, std::filesystem::path>> children;
            std::error_code it_ec;
            for (auto it = std::filesystem::directory_iterator(cur, it_ec), end = std::filesystem::directory_iterator();
                 !it_ec && it != end; it.increment(it_ec)) {
                const auto& entry = *it;
                std::error_code f_ec;
                if (entry.is_regular_file(f_ec) && !f_ec) {
                    const std::string fname = WideToUtf8(entry.path().filename().wstring());
                    const std::string fname_low = ToLowerAscii(fname);
                    if (IsSpfModManifestFilename(fname_low)) {
                        const std::string skey = (fname_low == "mod.ini") ? std::string("\x01") : fname_low;
                        ini_files.emplace_back(skey, entry.path());
                    }
                    continue;
                }
                std::error_code d_ec;
                if (depth < kMaxModScanDepth && entry.is_directory(d_ec) && !d_ec) {
                    const std::string child_name = WideToUtf8(entry.path().filename().wstring());
                    if (child_name.empty() || child_name[0] == '_' || child_name[0] == '.') continue;
                    if (depth == 0 && root_is_paks && IsOfficialPaksSubdirName(child_name)) continue;
                    if (IsAuroraFolderNameDisabled(child_name)) {
                        SpfLogger::Instance().Log(
                            LogLevel::Info, "MOD", "Skipping disabled mod folder subtree: %s",
                            (rel_prefix.empty() ? child_name : (rel_prefix + "/" + child_name)).c_str());
                        continue;
                    }
                    children.emplace_back(ToLowerAscii(child_name), entry.path());
                }
            }
            std::sort(ini_files.begin(), ini_files.end(), [](const auto& a, const auto& b) {
                return a.first < b.first;
            });
            for (const auto& [_, ipath] : ini_files) {
                const std::string iname = ToLowerAscii(WideToUtf8(ipath.filename().wstring()));
                const std::string full_sort =
                    rel_prefix.empty() ? iname : (ToLowerAscii(rel_prefix) + "/" + iname);
                found_manifests.push_back({full_sort, cur, ipath, depth == 0});
            }
            std::sort(children.begin(), children.end(), [](const auto& a, const auto& b) {
                return a.first < b.first;
            });
            for (const auto& [_, child_path] : children) {
                const std::string cname = WideToUtf8(child_path.filename().wstring());
                const std::string next_rel = rel_prefix.empty() ? cname : (rel_prefix + "/" + cname);
                self(self, child_path, depth + 1, next_rel);
            }
        };
        collect_recursive(collect_recursive, root, 0, "");

        std::sort(found_manifests.begin(), found_manifests.end(), [](const FoundManifest& a, const FoundManifest& b) {
            return a.sort_key < b.sort_key;
        });

        for (const auto& item : found_manifests) {
            const std::filesystem::path& entry_path = item.dir_path;
            const std::string dir_name = WideToUtf8(entry_path.filename().wstring());
            const std::string dir_str = WideToUtf8(entry_path.wstring());
            const std::string ini_utf8 = WideToUtf8(item.ini_path.wstring());
            const std::string ini_canon = CanonicalPathKey(item.ini_path);
            if (!seen_ini_keys.insert(ini_canon).second) continue;

            const std::string low_ini = ToLowerAscii(ini_utf8);
            const std::string low_dir = ToLowerAscii(dir_str);
            if (!item.is_root && IsAuroraModFolderDisabled(dir_str)) {
                SpfLogger::Instance().Log(
                    LogLevel::Info, "MOD", "Skipping disabled mod folder: %s",
                    item.sort_key.empty() ? dir_name.c_str() : item.sort_key.c_str());
                continue;
            }
            IniDocument doc;
            ModProgram prog;
            if (ParseIniFile(ini_utf8, doc)) {
                if (CompileModProgramFromIni(doc, dir_str, prog, game_profile)) {
                    ApplyExternalModTranslations(prog, data_root_dir_, &ext_mod_i18n_idx);
                }
            } else {
                prog.mod_dir = dir_str;
                prog.source_path = ini_utf8;
                prog.diagnostics = std::move(doc.diagnostics);
                prog.valid = false;
            }
            const std::string ini_fname_low = ToLowerAscii(WideToUtf8(item.ini_path.filename().wstring()));
            const bool is_standard_mod_ini = (ini_fname_low == "mod.ini");
            if (prog.valid && !prog.mod_id.empty()) {
                io_dir_to_mod_id[low_ini] = prog.mod_id;
                if (is_standard_mod_ini) {
                    io_dir_to_mod_id[low_dir] = prog.mod_id;
                }
            } else {
                if (prog.mod_id.empty()) {
                    if (const auto iit = io_dir_to_mod_id.find(low_ini); iit != io_dir_to_mod_id.end()) {
                        prog.mod_id = iit->second;
                    } else if (is_standard_mod_ini) {
                        if (const auto dit = io_dir_to_mod_id.find(low_dir); dit != io_dir_to_mod_id.end()) {
                            prog.mod_id = dit->second;
                        } else {
                            prog.mod_id = dir_name;
                        }
                    } else {
                        const std::string fname = WideToUtf8(item.ini_path.filename().wstring());
                        prog.mod_id = (fname.size() > 8) ? fname.substr(0, fname.size() - 8) : fname;
                    }
                }
                for (const auto& d : prog.diagnostics) {
                    SpfLogger::Instance().Log(
                        LogLevel::Error, "MOD", "%s line %d [%s]: %s",
                        prog.mod_id.c_str(), d.line, d.section.c_str(), d.message.c_str());
                }
            }
            candidates.push_back(std::move(prog));
        }
    };

    ReloadExternalI18nExtensions(data_root_dir_);
    for (const auto& md : mods_dirs) {
        if (!md.empty()) {
            SpfLogger::Instance().Log(LogLevel::Info, "MOD", "Scanning mod root: %s", md.c_str());
            scan_dir(md);
        }
    }
    scan_dir(custom_dir);
    scan_dir(logic_dir);

    // Deterministic stacking order: ascending priority (higher overrides lower), then alphabetical mod_id!
    std::stable_sort(candidates.begin(), candidates.end(), [](const ModProgram& a, const ModProgram& b) {
        if (a.priority != b.priority) return a.priority < b.priority;
        return ToLowerAscii(a.mod_id) < ToLowerAscii(b.mod_id);
    });
    return candidates;
}

ReloadReport SpfRuntimeHost::CommitCompiledCandidatesLocked(
    std::vector<ModProgram> candidates,
    const std::unordered_map<std::string, std::string>* updated_dir_map) {
    if (updated_dir_map) {
        dir_to_mod_id_ = *updated_dir_map;
    }
    // Prune stale deleted directories from dir_to_mod_id_ so long sessions / mod removals never leak map entries
    if (dir_to_mod_id_.size() > 64u) {
        std::unordered_set<std::string> live_keys;
        for (const auto& c : candidates) {
            if (!c.mod_dir.empty()) live_keys.insert(ToLowerAscii(c.mod_dir));
            if (!c.source_path.empty()) live_keys.insert(ToLowerAscii(c.source_path));
        }
        for (auto it = dir_to_mod_id_.begin(); it != dir_to_mod_id_.end(); ) {
            if (live_keys.count(it->first) == 0) it = dir_to_mod_id_.erase(it);
            else ++it;
        }
    }
    ReloadReport report = store_.PublishGeneration(std::move(candidates));
    RebuildWatchedVkTable();
    if (!overlay_window_.IsRunning()) {
        resources_.RefreshOnGeneration(report.generation);
    }
    ue_runtime_.DestroyAllNiagaraAttachments();
    ue_bridge_.ClearNegativeAssetCache();
    ue_bridge_.ClearNiagaraTemplateCache(true);
    ue_bridge_.PurgeStaleCaches();
    ue_vtable_hooker_.ResetComponentDiscovery();
    ue_vtable_hooker_.RebuildModTargetWhitelist(store_, ue_runtime_);
    mat_inspector_snap_ = {};
    cached_materials_snap_.reset();
    live_mesh_drafts_.clear();
    initial_bind_pending_.store(true, std::memory_order_release);

    ExprEvalContext env;
    env.game_in_cutscene = ue_bridge_.IsInCutsceneCached();
    ue_runtime_.ResyncAllComponents(store_, env);
    ue_runtime_.ApplyCameraAntiFade(config_.disable_camera_fade && !store_.IsGlobalPaused());
    ue_runtime_.ApplyHideUid(config_.hide_uid, false);
    ui_orchestrator_.OnGenerationPublished(store_, config_, ue_runtime_.CollectEntityCounts(), env);
    RefreshRuntimeWakeAndPointerStateLocked();
    win32_input_.RequestGameThreadPump();
    BumpUiRevision();
    overlay_window_.Wake();
    return report;
}

ReloadReport SpfRuntimeHost::ReloadAllMods() {
    std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
    active_mod_dirs_ = ResolveAllModScanDirs(config_);
    auto candidates = ScanAndCompileModCandidates(
        active_mod_dirs_, ResolveDataPath("custom"), ResolveDataPath("logic"), dir_to_mod_id_, &game_profile_);
    return CommitCompiledCandidatesLocked(std::move(candidates));
}

void SpfRuntimeHost::PrepareBackgroundReload(std::vector<std::string>* out_scan_dirs) {
    std::string cfg_path;
    std::string custom_dir;
    std::string logic_dir;
    std::unordered_map<std::string, std::string> dir_map_copy;
    {
        std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
        if (!initialized_) return;
        cfg_path = config_ini_path_;
        custom_dir = ResolveDataPath("custom");
        logic_dir = ResolveDataPath("logic");
        dir_map_copy = dir_to_mod_id_;
    }

    // Perform ALL filesystem I/O, INI parsing, and bytecode compilation 100% OFF GameThread!
    auto batch = std::make_unique<StagedReloadBatch>();
    batch->config = GlobalConfig::Defaults();
    LoadGlobalConfig(cfg_path, batch->config);
    batch->has_config = true;

    const std::string prof_path = ResolveDataPath(batch->config.game_profile_file);
    std::string prof_err;
    batch->has_game_profile = LoadGameProfileWithUserOverlay(prof_path, batch->game_profile, &prof_err);

    batch->mod_scan_dirs = ResolveAllModScanDirs(batch->config);
    if (out_scan_dirs) *out_scan_dirs = batch->mod_scan_dirs;
    batch->candidates = ScanAndCompileModCandidates(
        batch->mod_scan_dirs, custom_dir, logic_dir, dir_map_copy, &batch->game_profile);
    batch->dir_to_mod_id = std::move(dir_map_copy);

    {
        std::lock_guard<std::mutex> slk(staged_reload_mu_);
        staged_reload_ = std::move(batch);
    }
    deferred_reload_ready_.store(true, std::memory_order_release);
    win32_input_.RequestGameThreadPump();
}

ReloadReport SpfRuntimeHost::CommitStagedReloadOnGameThreadLocked() {
    std::unique_ptr<StagedReloadBatch> batch;
    {
        std::lock_guard<std::mutex> slk(staged_reload_mu_);
        batch = std::move(staged_reload_);
    }
    if (!batch) {
        return ReloadConfigAndMods();
    }
    if (batch->has_config) {
        config_ = batch->config;
        auto_hot_reload_cached_.store(config_.auto_hot_reload, std::memory_order_release);
        SpfLogger::Instance().SetLevel(ParseLogLevel(config_.log_level));
        input_router_.SetGlobalConfig(config_);
        ue_runtime_.SetGlobalConfig(config_);
    }
    if (batch->has_game_profile) {
        game_profile_ = batch->game_profile;
    }
    active_mod_dirs_ = std::move(batch->mod_scan_dirs);
    const std::string primary_trans =
        !game_profile_.translucent_parents.empty() ? game_profile_.translucent_parents.front() : std::string{};
    store_.SetMaterialDefaults(primary_trans, game_profile_.opacity_param);
    std::vector<std::string> dissolve_parents;
    if (!game_profile_.dissolve_direct_parent.empty()) dissolve_parents.push_back(game_profile_.dissolve_direct_parent);
    if (!game_profile_.dissolve_flowmap_parent.empty()) dissolve_parents.push_back(game_profile_.dissolve_flowmap_parent);
    ue_bridge_.SetMaterialDefaults(
        game_profile_.translucent_parents,
        game_profile_.opacity_param,
        game_profile_.opacity_masked_param,
        game_profile_.translucent_reset_scalars,
        std::move(dissolve_parents),
        game_profile_.morph_usage_bit_override);
    ue_runtime_.SetAntiFadeProfile(game_profile_.anti_fade);
    ue_bridge_.SetAntiFadeProfile(game_profile_.anti_fade);
    ue_runtime_.SetHideUidProfile(game_profile_.hide_uid);
    ue_bridge_.SetHideUidProfile(game_profile_.hide_uid);
    cached_game_profile_snap_.reset();

    const auto rep = CommitCompiledCandidatesLocked(std::move(batch->candidates), &batch->dir_to_mod_id);
    SpfLogger::Instance().Log(
        LogLevel::Info, "MOD",
        "Background hot-reload published on GameThread: gen=#%llu loaded=%d failed=%d toggle_panel=%s",
        static_cast<unsigned long long>(rep.generation), rep.loaded_mods, rep.failed_mods,
        config_.toggle_panel_key.display_name.c_str());
    return rep;
}

bool SpfRuntimeHost::IsUsingUmgAsMainPanel() const {
    if (EqualsIgnoreCase(config_.ui_frontend, "asi")) return false;
    return ui_orchestrator_.IsUsingNativeUmgShell();
}

void SpfRuntimeHost::WakeWorker() {
    if (worker_wake_event_) SetEvent(worker_wake_event_);
}

void SpfRuntimeHost::SignalShutdown() {
    if (shutdown_event_) SetEvent(shutdown_event_);
    if (worker_wake_event_) SetEvent(worker_wake_event_);
}

void SpfRuntimeHost::ScheduleDeferredReload(uint32_t delay_ms) {
    const uint64_t due = GetTickCount64() + static_cast<uint64_t>(delay_ms);
    scheduled_reload_due_ms_.store(due, std::memory_order_release);
    WakeWorker();
}

void SpfRuntimeHost::SchedulePostBindVerify(uint32_t delay_ms, int shots) {
    if (shots <= 0) return;
    int prev = post_bind_verify_remaining_.load(std::memory_order_acquire);
    if (prev < shots) {
        post_bind_verify_remaining_.store(shots, std::memory_order_release);
    }
    const uint64_t due = GetTickCount64() + static_cast<uint64_t>(delay_ms);
    const uint64_t cur_due = post_bind_verify_due_ms_.load(std::memory_order_acquire);
    if (cur_due == 0 || due < cur_due) {
        post_bind_verify_due_ms_.store(due, std::memory_order_release);
    }
    WakeWorker();
}

void SpfRuntimeHost::MarkStateDirty(uint32_t debounce_ms) {
    state_dirty_.store(true, std::memory_order_release);
    state_save_due_ms_.store(GetTickCount64() + static_cast<uint64_t>(debounce_ms), std::memory_order_release);
    WakeWorker();
}

void SpfRuntimeHost::FlushStateSaveIfDue(uint64_t now_ms, bool force_sync) {
    if ((!force_sync && !initialized_.load(std::memory_order_acquire)) || state_file_path_.empty()) return;
    if (!force_sync) {
        if (!state_dirty_.load(std::memory_order_acquire)) return;
        const uint64_t due = state_save_due_ms_.load(std::memory_order_acquire);
        if (due != 0 && now_ms < due) return;
    }
    if (!state_dirty_.exchange(false, std::memory_order_acq_rel) && !force_sync) return;
    state_save_due_ms_.store(0, std::memory_order_release);

    std::string serialized;
    {
        std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
        serialized = store_.SerializePersistedState();
    }
    // Atomic write executes completely OFF the GameThread!
    WriteTextFileAtomic(state_file_path_, serialized);
}

void SpfRuntimeHost::MarkConfigDirty(uint32_t debounce_ms) {
    config_dirty_.store(true, std::memory_order_release);
    config_save_due_ms_.store(GetTickCount64() + static_cast<uint64_t>(debounce_ms), std::memory_order_release);
    WakeWorker();
}

void SpfRuntimeHost::FlushConfigSaveIfDue(uint64_t now_ms, bool force_sync) {
    if ((!force_sync && !initialized_.load(std::memory_order_acquire)) || config_ini_path_.empty()) return;
    if (!force_sync) {
        if (!config_dirty_.load(std::memory_order_acquire)) return;
        const uint64_t due = config_save_due_ms_.load(std::memory_order_acquire);
        if (due != 0 && now_ms < due) return;
    }
    if (!config_dirty_.exchange(false, std::memory_order_acq_rel) && !force_sync) return;
    config_save_due_ms_.store(0, std::memory_order_release);

    GlobalConfig cfg_copy;
    std::string cfg_path;
    {
        std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
        cfg_copy = config_;
        cfg_path = config_ini_path_;
    }
    // Suppress self-write watcher notifications BEFORE atomic MoveFileExW so WorkerThread never self-reloads!
    self_cfg_suppress_until_ms_.store(GetTickCount64() + 1500u, std::memory_order_release);
    if (!SaveGlobalConfig(cfg_path, cfg_copy)) return;
    std::error_code ec;
    const std::filesystem::path p(Utf8ToWideLocal(cfg_path));
    if (std::filesystem::is_regular_file(p, ec) && !ec) {
        const auto sz = std::filesystem::file_size(p, ec);
        const auto ft = ec ? std::filesystem::file_time_type{} : std::filesystem::last_write_time(p, ec);
        if (!ec) {
            std::lock_guard<std::mutex> slk(self_cfg_stamp_mu_);
            self_cfg_stamp_ = {static_cast<uint64_t>(sz), static_cast<int64_t>(ft.time_since_epoch().count())};
        }
    }
}

void SpfRuntimeHost::RebuildWatchedVkTable() {
    uint8_t mask[256]{};
    auto mark = [&](const KeyBindingSpec& kb) {
        if (kb.IsBound() && kb.vk < 256) mask[kb.vk] = 1u;
    };
    mark(config_.toggle_panel_key);
    mark(config_.force_asi_panel_key);
    mark(config_.toggle_global_pause_key);
    mark(config_.reload_controls_key);
    for (uint32_t vk = 1; vk < 256; ++vk) {
        if (store_.HasAnyKeyConsumerForVk(vk)) mask[vk] = 1u;
    }
    for (size_t vk = 0; vk < 256; ++vk) {
        watched_vks_[vk].store(mask[vk], std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> ev_lk(event_mutex_);
        fast_global_keys_.toggle_panel_key = config_.toggle_panel_key;
        fast_global_keys_.force_asi_panel_key = config_.force_asi_panel_key;
        fast_global_keys_.toggle_global_pause_key = config_.toggle_global_pause_key;
        fast_global_keys_.reload_controls_key = config_.reload_controls_key;
        fast_global_keys_.swallow_reload_key = config_.swallow_reload_key;
    }
}

SpfPerfSnapshot SpfRuntimeHost::BuildPerfSnapshot(bool include_paths) const {
    SpfPerfSnapshot snap;
    snap.lifecycle_hooks_active = ue_vtable_hooker_.HasFullLifecycleHooks();
    snap.high_freq_active = high_freq_tick_.load(std::memory_order_relaxed);
    snap.mod_whitelist_active = ue_vtable_hooker_.IsModWhitelistActive();
    const uint64_t ticks = perf_stats_.event_ticks.load(std::memory_order_relaxed);
    const uint64_t total_us = perf_stats_.total_tick_us.load(std::memory_order_relaxed);
    snap.event_ticks = ticks;
    snap.last_tick_us = perf_stats_.last_tick_us.load(std::memory_order_relaxed);
    snap.avg_tick_us = ticks > 0 ? (total_us / ticks) : 0;
    snap.max_tick_us = perf_stats_.max_tick_us.load(std::memory_order_relaxed);
    snap.on_register_events = ue_vtable_hooker_.OnRegisterEvents();
    snap.on_unregister_events = ue_vtable_hooker_.OnUnregisterEvents();
    snap.set_skinned_events = ue_vtable_hooker_.SetSkinnedAssetEvents();
    snap.hook_fast_skips =
        ue_vtable_hooker_.OnRegisterFastSkips() +
        ue_vtable_hooker_.OnUnregisterFastSkips() +
        ue_vtable_hooker_.SetSkinnedFastSkips() +
        ue_vtable_hooker_.ShowSectionFastSkips() +
        ue_vtable_hooker_.ShowAllFastSkips() +
        ue_vtable_hooker_.PreHookFastSkips();
    snap.wndproc_key_fast_skips = wndproc_key_fast_skips_.load(std::memory_order_relaxed);
    snap.pe_hook_calls = ue_bridge_.ProcessEventHookCalls();
    snap.pe_hits = ue_bridge_.ProcessEventHits();
    snap.pe_skips = ue_bridge_.FastPathSkips();
    snap.bind_max_us = ue_vtable_hooker_.BindHookMaxUs();
    snap.ctx_max_us = ue_vtable_hooker_.ContextNotifyMaxUs();
    snap.show_detour_max_us = ue_vtable_hooker_.ShowDetourMaxUs();
    snap.ufunc_max_us = ue_vtable_hooker_.UFuncExecMaxUs();
    snap.total_hook_us = ue_vtable_hooker_.TotalHookUs();
    snap.tracked_meshes = ue_vtable_hooker_.TrackedLiveComponentCount();
    snap.gobjects_count = ue_bridge_.IsReady() ? ue_bridge_.CurrentGObjectsCount() : 0;
    snap.morph_compat_tripped = ue_bridge_.IsMorphCompatTripped();
    snap.physics_bridge_tripped = ue_bridge_.IsPhysicsBridgeTripped();
    snap.data_root_dir = data_root_dir_;
    if (include_paths) {
        std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
        snap.active_mod_dirs = active_mod_dirs_;
    }
    return snap;
}

void SpfRuntimeHost::RunEventDrivenWorkerLoop() {
    if (!initialized_) return;

    auto read_file_stamp = [](const std::string& utf8_path) -> std::pair<uint64_t, int64_t> {
        std::error_code ec;
        const std::filesystem::path p(Utf8ToWideLocal(utf8_path));
        if (!std::filesystem::is_regular_file(p, ec) || ec) return {0, 0};
        const auto sz = std::filesystem::file_size(p, ec);
        if (ec) return {0, 0};
        const auto ft = std::filesystem::last_write_time(p, ec);
        if (ec) return {0, 0};
        return {static_cast<uint64_t>(sz), static_cast<int64_t>(ft.time_since_epoch().count())};
    };

    // Overlapped ReadDirectoryChangesW(bWatchSubtree=TRUE):
    //   - Uses AT MOST 4 directory handles for UNLIMITED mods (eliminates Win32 56-handle cap!)
    //   - Automatically detects brand-new mod folders added at runtime
    //   - Filters out _SPF\ writes (spf.log / state.ini) in memory with ZERO disk polling & ZERO self-reload loops!
    struct OverlappedDirWatch {
        enum class Kind : uint8_t {
            ModsSubtree = 0, // Any mod manager root (AuroraMods / ~mods / Mods / extra; subtree=TRUE; skips _* & .*)
            DataSubtree = 1, // _SPF\custom & _SPF\logic (subtree=TRUE)
            ConfigDir = 2,   // _SPF (subtree=FALSE; only reacts to spf.ini / game_profile.ini)
            PaksRootDir = 3, // Content\Paks (subtree=FALSE; detects newly created manager folders like ~mods at runtime)
        };
        HANDLE dir_handle = INVALID_HANDLE_VALUE;
        HANDLE event_handle = nullptr;
        OVERLAPPED ov{};
        Kind kind = Kind::ModsSubtree;
        bool subtree = true;
        DWORD filter = 0;
        std::string watched_dir;
        uint64_t last_dir_fp = 0;
        alignas(4) std::array<uint8_t, 16384> buffer{};
        bool armed = false;

        bool Arm() {
            if (dir_handle == INVALID_HANDLE_VALUE || !event_handle) return false;
            ResetEvent(event_handle);
            std::memset(&ov, 0, sizeof(ov));
            ov.hEvent = event_handle;
            DWORD bytes = 0;
            const BOOL ok = ReadDirectoryChangesW(
                dir_handle, buffer.data(), static_cast<DWORD>(buffer.size()),
                subtree ? TRUE : FALSE, filter, &bytes, &ov, nullptr);
            armed = (ok != FALSE) || (GetLastError() == ERROR_IO_PENDING);
            return armed;
        }
    };
    using WatchKind = OverlappedDirWatch::Kind;
    auto compute_mods_dir_fingerprint = [](const std::string& dir_utf8) -> uint64_t {
        if (dir_utf8.empty()) return 0;
        std::error_code ec;
        const std::filesystem::path root(Utf8ToWideLocal(dir_utf8));
        if (!std::filesystem::is_directory(root, ec) || ec) return 0;
        uint64_t h = 14695981039346656037ULL;
        for (auto it = std::filesystem::directory_iterator(root, ec), end = std::filesystem::directory_iterator();
             !ec && it != end; it.increment(ec)) {
            const auto& de = *it;
            const std::string nm = WideToUtf8(de.path().filename().wstring());
            if (nm.empty() || nm[0] == '_' || nm[0] == '.') continue;
            for (char c : nm) { h ^= static_cast<uint8_t>(c); h *= 1099511628211ULL; }
            const auto wt = de.last_write_time(ec);
            if (!ec) {
                const uint64_t ticks = static_cast<uint64_t>(wt.time_since_epoch().count());
                h ^= ticks;
                h *= 1099511628211ULL;
            }
        }
        return h;
    };

    std::vector<std::unique_ptr<OverlappedDirWatch>> watches;
    std::vector<std::string> watched_mod_dirs;
    auto add_watch = [&](const std::string& dir_utf8, bool subtree, WatchKind kind) {
        if (dir_utf8.empty() || watches.size() >= 56u) return; // Stay safely under MAXIMUM_WAIT_OBJECTS (64)
        const std::wstring wdir = Utf8ToWideLocal(dir_utf8);
        const DWORD attrs = GetFileAttributesW(wdir.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) return;
        HANDLE dh = CreateFileW(
            wdir.c_str(), FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        if (dh == INVALID_HANDLE_VALUE || dh == nullptr) return;
        HANDLE eh = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!eh) {
            CloseHandle(dh);
            return;
        }
        auto w = std::make_unique<OverlappedDirWatch>();
        w->dir_handle = dh;
        w->event_handle = eh;
        w->kind = kind;
        w->subtree = subtree;
        w->watched_dir = dir_utf8;
        w->filter = (kind == WatchKind::ConfigDir)
                        ? (FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_FILE_NAME)
                        : (kind == WatchKind::PaksRootDir
                               ? FILE_NOTIFY_CHANGE_DIR_NAME
                               : (FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                                  FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE));
        if (kind == WatchKind::ModsSubtree || kind == WatchKind::PaksRootDir) {
            w->last_dir_fp = compute_mods_dir_fingerprint(dir_utf8);
        }
        if (w->Arm()) {
            watches.push_back(std::move(w));
        } else {
            CloseHandle(eh);
            CloseHandle(dh);
        }
    };

    worker_loop_active_.store(true, std::memory_order_release);
    struct ScopedWorkerActiveGuard {
        std::atomic<bool>& flag;
        ~ScopedWorkerActiveGuard() noexcept { flag.store(false, std::memory_order_release); }
    } worker_active_guard{worker_loop_active_};

    const std::string user_prof_ini_path = ComputeUserGameProfilePath(game_profile_ini_path_);
    const std::string user_prof_rel_lower =
        ToLowerAscii(WideToUtf8(std::filesystem::path(Utf8ToWideLocal(user_prof_ini_path)).filename().wstring()));
    auto last_cfg_stamp = read_file_stamp(config_ini_path_);
    auto last_prof_stamp = read_file_stamp(game_profile_ini_path_);
    auto last_user_prof_stamp = read_file_stamp(user_prof_ini_path);
    const GlobalConfig init_cfg = GetConfigSnapshot();
    auto_hot_reload_cached_.store(init_cfg.auto_hot_reload, std::memory_order_release);
    auto close_one_watch = [](OverlappedDirWatch& w) {
        if (w.dir_handle != INVALID_HANDLE_VALUE && w.dir_handle != nullptr) {
            CancelIoEx(w.dir_handle, &w.ov);
            if (w.armed) {
                // Drain pending overlapped IRP BEFORE freeing OverlappedDirWatch::ov/buffer!
                DWORD dummy_bytes = 0;
                GetOverlappedResult(w.dir_handle, &w.ov, &dummy_bytes, TRUE);
                w.armed = false;
            }
            CloseHandle(w.dir_handle);
            w.dir_handle = INVALID_HANDLE_VALUE;
        }
        if (w.event_handle) {
            CloseHandle(w.event_handle);
            w.event_handle = nullptr;
        }
    };
    auto close_all_watches = [&]() {
        for (auto& w : watches) {
            if (w) close_one_watch(*w);
        }
        watches.clear();
        watched_mod_dirs.clear();
    };
    auto open_all_watches = [&](const std::vector<std::string>* explicit_mod_dirs = nullptr) {
        if (!watches.empty()) return;
        std::error_code dir_ec;
        const std::string custom_dir = ResolveDataPath("custom");
        const std::string logic_dir = ResolveDataPath("logic");
        if (!custom_dir.empty()) std::filesystem::create_directories(Utf8ToWideLocal(custom_dir), dir_ec);
        if (!logic_dir.empty()) std::filesystem::create_directories(Utf8ToWideLocal(logic_dir), dir_ec);
        if (explicit_mod_dirs) {
            watched_mod_dirs = *explicit_mod_dirs;
        } else {
            const GlobalConfig cur_cfg = GetConfigSnapshot();
            watched_mod_dirs = ResolveAllModScanDirs(cur_cfg);
        }
        for (size_t i = 0; i < watched_mod_dirs.size() && i < 48u; ++i) {
            add_watch(watched_mod_dirs[i], true, WatchKind::ModsSubtree);
        }
        add_watch(custom_dir, true, WatchKind::DataSubtree);
        add_watch(logic_dir, true, WatchKind::DataSubtree);
        add_watch(data_root_dir_, false, WatchKind::ConfigDir);
        if (!paks_root_dir_.empty()) {
            add_watch(paks_root_dir_, false, WatchKind::PaksRootDir);
        }
    };
    if (init_cfg.auto_hot_reload) {
        open_all_watches();
    }

    auto should_trigger_from_records = [&](OverlappedDirWatch& w, const uint8_t* buf, DWORD bytes) -> bool {
        if (bytes == 0) {
            // Kernel 16KB buffer overflow: NEVER blindly trigger a full reload on ModsSubtree (in Aurora mode
            // _SPF\spf.log bursts inside AuroraMods\_SPF can overflow the buffer!). Verify top-level fingerprint!
            if (w.kind == WatchKind::ConfigDir) return false;
            if (GetTickCount64() <= self_mod_write_suppress_until_ms_.load(std::memory_order_acquire)) return false;
            if (w.kind == WatchKind::ModsSubtree || w.kind == WatchKind::PaksRootDir) {
                const uint64_t cur_fp = compute_mods_dir_fingerprint(w.watched_dir);
                if (cur_fp == w.last_dir_fp) return false;
                w.last_dir_fp = cur_fp;
            }
            return true;
        }
        size_t off = 0;
        while (off + sizeof(FILE_NOTIFY_INFORMATION) <= bytes) {
            const auto* fni = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(buf + off);
            const size_t wlen = fni->FileNameLength / sizeof(wchar_t);
            const std::wstring wrel(fni->FileName, wlen);
            const std::string rel = ToLowerAscii(WideToUtf8(wrel));
            if (w.kind == WatchKind::ConfigDir) {
                if (rel == "spf.ini" || rel == "game_profile.ini" ||
                    (!user_prof_rel_lower.empty() && rel == user_prof_rel_lower)) return true;
            } else if (w.kind == WatchKind::PaksRootDir) {
                if (!rel.empty() && rel[0] != '_' && rel[0] != '.' && !IsOfficialPaksSubdirName(rel)) {
                    return true;
                }
            } else {
                // Strictly ignore _SPF\ and any path containing an internal _* or .* directory segment
                // (spf.log / state.ini / .tmp / _backup), while catching nested mod folder changes at any depth!
                auto has_hidden_segment = [](std::string_view p) -> bool {
                    size_t pos = 0;
                    while (pos < p.size()) {
                        const size_t sep = p.find_first_of("\\/", pos);
                        const std::string_view seg =
                            (sep == std::string_view::npos) ? p.substr(pos) : p.substr(pos, sep - pos);
                        if (!seg.empty() && (seg[0] == '_' || seg[0] == '.')) return true;
                        if (sep == std::string_view::npos) break;
                        pos = sep + 1u;
                    }
                    return false;
                };
                if (!rel.empty() && !has_hidden_segment(rel)) {
                    const size_t slash = rel.find_last_of("\\/");
                    const std::string_view fname =
                        (slash == std::string::npos) ? std::string_view(rel) : std::string_view(rel).substr(slash + 1u);
                    if (IsSpfModManifestFilename(fname) ||
                        (fname.size() > 4 && fname.substr(fname.size() - 4) == ".pak") ||
                        (fname.size() > 5 && fname.substr(fname.size() - 5) == ".utoc") ||
                        (fname.size() > 9 && fname.substr(fname.size() - 9) == ".disabled") ||
                        (fname.size() > 4 && fname.substr(fname.size() - 4) == ".off") ||
                        fni->Action == FILE_ACTION_ADDED || fni->Action == FILE_ACTION_REMOVED ||
                        fni->Action == FILE_ACTION_RENAMED_OLD_NAME || fni->Action == FILE_ACTION_RENAMED_NEW_NAME) {
                        return true;
                    }
                }
            }
            if (fni->NextEntryOffset == 0) break;
            off += fni->NextEntryOffset;
        }
        return false;
    };

    uint64_t watch_reload_due_ms = 0;
    uint64_t next_window_probe_ms = 0;

    // Move all spf.log writes & flushes OFF UE's GameThread onto this background worker!
    SpfLogger::Instance().SetAsyncMode(true, [this]() { WakeWorker(); });

    // Lock-free aggregate SPF overhead witness (runs 100% on WorkerThread, 0 GameThread cost!):
    // Logs at most 3 initial post-world-enter checkpoints (10s apart) + only if cumulative SPF time >= 2ms/10s!
    uint64_t last_perf_report_ms = 0;
    uint64_t prev_rep_hook_us = 0;
    uint64_t prev_rep_tick_us = 0;
    uint64_t prev_rep_ticks = 0;
    uint64_t prev_rep_on_reg = 0;
    uint64_t prev_rep_set_mesh = 0;
    uint64_t prev_rep_ctx = 0;
    uint64_t prev_rep_ufunc = 0;
    uint64_t prev_rep_skips = 0;
    int initial_perf_reports_left = 3;
    std::vector<HANDLE> wait_handles;
    wait_handles.reserve(8);

    while (!g_shutdown_requested.load(std::memory_order_acquire)) {
        const uint64_t now_ms = GetTickCount64();
        SpfLogger::Instance().FlushPendingToDisk(false);
        FlushPendingAsyncIoTasksOnWorker();

        // Self-healing live UnrealWindow attach: handles slow >60s cold starts (DX12 PSO compile)
        // and display-mode window recreations (WM_NCDESTROY) with ZERO polling once attached!
        bool need_window_probe = false;
        if (auto_window_watch_enabled_.load(std::memory_order_acquire)) {
            const HWND cur_hwnd = win32_input_.TargetWindow();
            const bool valid_attached =
                win32_input_.IsAttached() && cur_hwnd != nullptr && IsWindow(cur_hwnd) &&
                !win32_input_.WasWindowDestroyed();
            const bool want_upgrade_to_unreal = !attached_to_unreal_window_.load(std::memory_order_acquire);
            const bool overlay_ok = overlay_window_.IsRunning();
            if (!valid_attached || want_upgrade_to_unreal || !overlay_ok) {
                need_window_probe = true;
                if (now_ms >= next_window_probe_ms) {
                    next_window_probe_ms = now_ms + 1000u;
                    if (EnsureBestGameWindowAttached(false)) {
                        SpfLogger::Instance().Log(
                            LogLevel::Info, "HOST",
                            "Self-healed game window attachment on worker loop (HWND=0x%p overlay_running=%d)",
                            win32_input_.TargetWindow(), overlay_window_.IsRunning() ? 1 : 0);
                        need_window_probe = !attached_to_unreal_window_.load(std::memory_order_acquire) ||
                                            !overlay_window_.IsRunning();
                    }
                }
            }
        }

        // Dynamically release/re-arm directory watches when user toggles Auto Hot-Reload in Settings
        // (eliminates 100% of kernel watcher wakeups from AuroraMods\_SPF\spf.log when disabled!).
        const bool want_watches = auto_hot_reload_cached_.load(std::memory_order_acquire);
        if (want_watches && watches.empty()) {
            open_all_watches();
        } else if (!want_watches && !watches.empty()) {
            close_all_watches();
            watch_reload_due_ms = 0;
        }

        // Report 10s telemetry window in BOTH event-driven AND fallback lifecycle modes!
        if (ue_bridge_.IsReady()) {
            if (last_perf_report_ms == 0) {
                last_perf_report_ms = now_ms;
                prev_rep_hook_us = ue_vtable_hooker_.TotalHookUs();
                prev_rep_tick_us = perf_stats_.total_tick_us.load(std::memory_order_relaxed);
                prev_rep_ticks = perf_stats_.event_ticks.load(std::memory_order_relaxed);
                prev_rep_on_reg = ue_vtable_hooker_.OnRegisterEvents();
                prev_rep_set_mesh = ue_vtable_hooker_.SetSkinnedAssetEvents();
                prev_rep_ctx = ue_vtable_hooker_.ContextNotifyHits();
                prev_rep_ufunc = ue_vtable_hooker_.UFuncExecHits();
                prev_rep_skips =
                    ue_vtable_hooker_.OnRegisterFastSkips() + ue_vtable_hooker_.OnUnregisterFastSkips() +
                    ue_vtable_hooker_.SetSkinnedFastSkips() + ue_vtable_hooker_.ShowSectionFastSkips() +
                    ue_vtable_hooker_.ShowAllFastSkips() + ue_vtable_hooker_.PreHookFastSkips();
            } else if (now_ms >= last_perf_report_ms + 10000u) {
                const uint64_t dt_ms = now_ms - last_perf_report_ms;
                const uint64_t cur_hook_us = ue_vtable_hooker_.TotalHookUs();
                const uint64_t cur_tick_us = perf_stats_.total_tick_us.load(std::memory_order_relaxed);
                const uint64_t cur_ticks = perf_stats_.event_ticks.load(std::memory_order_relaxed);
                const uint64_t cur_on_reg = ue_vtable_hooker_.OnRegisterEvents();
                const uint64_t cur_set_mesh = ue_vtable_hooker_.SetSkinnedAssetEvents();
                const uint64_t cur_ctx = ue_vtable_hooker_.ContextNotifyHits();
                const uint64_t cur_ufunc = ue_vtable_hooker_.UFuncExecHits();
                const uint64_t cur_skips =
                    ue_vtable_hooker_.OnRegisterFastSkips() + ue_vtable_hooker_.OnUnregisterFastSkips() +
                    ue_vtable_hooker_.SetSkinnedFastSkips() + ue_vtable_hooker_.ShowSectionFastSkips() +
                    ue_vtable_hooker_.ShowAllFastSkips() + ue_vtable_hooker_.PreHookFastSkips();
                const uint64_t d_hook_us = cur_hook_us - prev_rep_hook_us;
                const uint64_t d_tick_us = cur_tick_us - prev_rep_tick_us;
                const uint64_t d_total_us = d_hook_us + d_tick_us;
                if (initial_perf_reports_left > 0 || d_total_us >= 2000u) {
                    if (initial_perf_reports_left > 0) --initial_perf_reports_left;
                    SpfLogger::Instance().Log(
                        LogLevel::Info, "PERF",
                        "Window %llums SPF total=%.2fms (hooks=%.2fms ticks=%llu/%.2fms | max_us: bind=%llu ctx=%llu show=%llu ufunc=%llu | +on_reg=%llu +set_mesh=%llu +ctx=%llu +ufunc=%llu +skip=%llu | wl=%d hf=%d disc_ms=%u)",
                        static_cast<unsigned long long>(dt_ms),
                        static_cast<double>(d_total_us) / 1000.0,
                        static_cast<double>(d_hook_us) / 1000.0,
                        static_cast<unsigned long long>(cur_ticks - prev_rep_ticks),
                        static_cast<double>(d_tick_us) / 1000.0,
                        static_cast<unsigned long long>(ue_vtable_hooker_.BindHookMaxUs()),
                        static_cast<unsigned long long>(ue_vtable_hooker_.ContextNotifyMaxUs()),
                        static_cast<unsigned long long>(ue_vtable_hooker_.ShowDetourMaxUs()),
                        static_cast<unsigned long long>(ue_vtable_hooker_.UFuncExecMaxUs()),
                        static_cast<unsigned long long>(cur_on_reg - prev_rep_on_reg),
                        static_cast<unsigned long long>(cur_set_mesh - prev_rep_set_mesh),
                        static_cast<unsigned long long>(cur_ctx - prev_rep_ctx),
                        static_cast<unsigned long long>(cur_ufunc - prev_rep_ufunc),
                        static_cast<unsigned long long>(cur_skips - prev_rep_skips),
                        ue_vtable_hooker_.IsModWhitelistActive() ? 1 : 0,
                        NeedsHighFreqTick() ? 1 : 0,
                        discovery_interval_ms_.load(std::memory_order_relaxed));
                    SpfLogger::Instance().FlushPendingToDisk(true);
                }
                last_perf_report_ms = now_ms;
                prev_rep_hook_us = cur_hook_us;
                prev_rep_tick_us = cur_tick_us;
                prev_rep_ticks = cur_ticks;
                prev_rep_on_reg = cur_on_reg;
                prev_rep_set_mesh = cur_set_mesh;
                prev_rep_ctx = cur_ctx;
                prev_rep_ufunc = cur_ufunc;
                prev_rep_skips = cur_skips;
            }
        }

        // 1) Fire debounced explicit F10 reload or kernel-notified directory reload
        //    Compile ALL mod.ini files OFF-THREAD on this worker so GameThread only swaps in-memory state (<0.5ms)!
        bool trigger_bg_reload = false;
        const uint64_t sched_due = scheduled_reload_due_ms_.load(std::memory_order_acquire);
        if (sched_due != 0 && now_ms >= sched_due) {
            scheduled_reload_due_ms_.store(0, std::memory_order_release);
            trigger_bg_reload = true;
        }
        if (watch_reload_due_ms != 0 && now_ms >= watch_reload_due_ms) {
            watch_reload_due_ms = 0;
            trigger_bg_reload = true;
        }
        if (trigger_bg_reload) {
            // Flush any pending in-memory spf.ini / state.ini edits BEFORE PrepareBackgroundReload reads disk,
            // so recent UI toggle/setting changes within the 250ms debounce window are never reverted!
            FlushStateSaveIfDue(now_ms, true);
            FlushConfigSaveIfDue(now_ms, true);
            std::vector<std::string> next_dirs;
            PrepareBackgroundReload(&next_dirs);
            if (want_watches && next_dirs != watched_mod_dirs) {
                close_all_watches();
                open_all_watches(&next_dirs);
            }
        }
        const uint64_t verify_due = post_bind_verify_due_ms_.load(std::memory_order_acquire);
        if (verify_due != 0 && now_ms >= verify_due) {
            const int rem_shots = post_bind_verify_remaining_.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (rem_shots > 0) {
                post_bind_verify_due_ms_.store(now_ms + 450u, std::memory_order_release);
            } else {
                post_bind_verify_remaining_.store(0, std::memory_order_release);
                post_bind_verify_due_ms_.store(0, std::memory_order_release);
            }
            post_bind_verify_ready_.store(true, std::memory_order_release);
            win32_input_.RequestGameThreadPump();
        }

        // 2) Flush debounced async state.ini & spf.ini writes OFF the GameThread (0 GameThread disk I/O!)
        FlushStateSaveIfDue(now_ms, false);
        FlushConfigSaveIfDue(now_ms, false);

        // 3) Compute exact sleep timeout: INFINITE when idle (0% CPU, 0 wakes/sec, 0 GameThread heartbeats!)
        DWORD wait_ms = INFINITE;
        const uint32_t hf_iv = HighFreqIntervalMs();
        const bool need_hf = (hf_iv != 0u) || NeedsHighFreqTick();
        const auto discovery_ms = discovery_interval_ms_.load(std::memory_order_acquire);
        if (need_hf) {
            const uint32_t target_iv = (hf_iv != 0u) ? hf_iv : 16u;
            const uint32_t throttle_iv = (target_iv <= 20u) ? 12u : (target_iv - 4u);
            const uint32_t rem_ms = win32_input_.RequestGameThreadPumpThrottled(throttle_iv);
            wait_ms = rem_ms > 0 ? rem_ms : target_iv;
            // Never let a slower ground-trace interval (e.g. 250ms while hidden) starve active discovery!
            if (discovery_ms && discovery_ms < wait_ms) {
                wait_ms = discovery_ms;
            }
        } else if (discovery_ms) {
            win32_input_.RequestGameThreadPump();
            wait_ms = discovery_ms;
        }

        auto tighten_wait = [&](uint64_t due_ms) {
            if (due_ms == 0) return;
            const uint64_t rem = (due_ms > now_ms) ? (due_ms - now_ms) : 0u;
            const DWORD d = static_cast<DWORD>(std::min<uint64_t>(std::max<uint64_t>(rem, 5u), 5000u));
            if (wait_ms == INFINITE || d < wait_ms) wait_ms = d;
        };
        tighten_wait(scheduled_reload_due_ms_.load(std::memory_order_acquire));
        tighten_wait(watch_reload_due_ms);
        tighten_wait(post_bind_verify_due_ms_.load(std::memory_order_acquire));
        if (state_dirty_.load(std::memory_order_acquire)) {
            tighten_wait(state_save_due_ms_.load(std::memory_order_acquire));
        }
        if (config_dirty_.load(std::memory_order_acquire)) {
            tighten_wait(config_save_due_ms_.load(std::memory_order_acquire));
        }
        if (SpfLogger::Instance().HasPendingBytes()) {
            if (wait_ms == INFINITE || 250u < wait_ms) wait_ms = 250u;
        }
        if (need_window_probe) {
            tighten_wait(next_window_probe_ms);
        }
        if (initial_perf_reports_left > 0 && last_perf_report_ms != 0) {
            const uint64_t next_rep = last_perf_report_ms + 10000u;
            const DWORD rem = (next_rep > now_ms)
                                  ? static_cast<DWORD>(std::min<uint64_t>(next_rep - now_ms, 10000u))
                                  : 50u;
            if (wait_ms == INFINITE || rem < wait_ms) wait_ms = rem;
        }

        wait_handles.clear();
        if (shutdown_event_) wait_handles.push_back(shutdown_event_);
        if (worker_wake_event_) wait_handles.push_back(worker_wake_event_);
        const size_t watch_base_idx = wait_handles.size();
        for (const auto& w : watches) wait_handles.push_back(w->event_handle);

        if (wait_handles.empty()) {
            Sleep(wait_ms == INFINITE ? 200 : wait_ms);
            continue;
        }

        const DWORD res = WaitForMultipleObjects(
            static_cast<DWORD>(wait_handles.size()), wait_handles.data(), FALSE, wait_ms);
        if (g_shutdown_requested.load(std::memory_order_acquire)) break;
        if (shutdown_event_ && res == WAIT_OBJECT_0) break;

        if (res >= WAIT_OBJECT_0 + watch_base_idx &&
            res < WAIT_OBJECT_0 + watch_base_idx + watches.size()) {
            const size_t wi = static_cast<size_t>(res - WAIT_OBJECT_0) - watch_base_idx;
            auto& w = *watches[wi];
            DWORD bytes_transferred = 0;
            const BOOL got_res = GetOverlappedResult(w.dir_handle, &w.ov, &bytes_transferred, FALSE);
            const bool relevant =
                got_res && auto_hot_reload_cached_.load(std::memory_order_acquire) &&
                should_trigger_from_records(w, w.buffer.data(), bytes_transferred);
            w.armed = false;
            const WatchKind wkind = w.kind;
            const bool rearmed = w.Arm();
            if (!rearmed) {
                // Release deleted/inaccessible directory handle immediately so mod managers (Vortex/Fluffy)
                // never hit ERROR_ACCESS_DENIED (STATUS_DELETE_PENDING) when recreating the folder!
                close_one_watch(w);
                watches.erase(watches.begin() + static_cast<std::ptrdiff_t>(wi));
                watched_mod_dirs.clear(); // Force watch refresh on debounced reload
                if (auto_hot_reload_cached_.load(std::memory_order_acquire)) {
                    watch_reload_due_ms = GetTickCount64() + 350u;
                }
            }
            if (relevant) {
                if (wkind == WatchKind::ConfigDir) {
                    const auto cur_stamp = read_file_stamp(config_ini_path_);
                    const auto cur_prof_stamp = read_file_stamp(game_profile_ini_path_);
                    const auto cur_user_prof_stamp = read_file_stamp(user_prof_ini_path);
                    std::pair<uint64_t, int64_t> self_stamp{0, 0};
                    {
                        std::lock_guard<std::mutex> slk(self_cfg_stamp_mu_);
                        self_stamp = self_cfg_stamp_;
                    }
                    const bool cfg_changed = (cur_stamp != last_cfg_stamp);
                    const bool prof_changed = (cur_prof_stamp != last_prof_stamp) ||
                                              (cur_user_prof_stamp != last_user_prof_stamp);
                    if (cfg_changed || prof_changed) {
                        last_cfg_stamp = cur_stamp;
                        last_prof_stamp = cur_prof_stamp;
                        last_user_prof_stamp = cur_user_prof_stamp;
                        const bool only_self_cfg_write =
                            cfg_changed && !prof_changed &&
                            ((self_stamp.first != 0 && cur_stamp == self_stamp) ||
                             GetTickCount64() <= self_cfg_suppress_until_ms_.load(std::memory_order_acquire));
                        if (!only_self_cfg_write) {
                            watch_reload_due_ms = GetTickCount64() + 300u;
                        }
                    }
                } else {
                    // Suppress self-triggered double-reload storm when SPF itself just wrote custom/imported mod.ini!
                    if (GetTickCount64() > self_mod_write_suppress_until_ms_.load(std::memory_order_acquire)) {
                        if (rearmed && (wkind == WatchKind::ModsSubtree || wkind == WatchKind::PaksRootDir)) {
                            w.last_dir_fp = compute_mods_dir_fingerprint(w.watched_dir);
                        }
                        watch_reload_due_ms = GetTickCount64() + 300u;
                    }
                }
            }
        }
    }

    SpfLogger::Instance().SetAsyncMode(false, {});
    close_all_watches();
}

ReloadReport SpfRuntimeHost::ReloadConfigAndMods() {
    std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
    LoadGlobalConfig(config_ini_path_, config_);
    auto_hot_reload_cached_.store(config_.auto_hot_reload, std::memory_order_release);
    ReloadGameProfile();
    SpfLogger::Instance().SetLevel(ParseLogLevel(config_.log_level));
    input_router_.SetGlobalConfig(config_);
    ue_runtime_.SetGlobalConfig(config_);
    const auto rep = ReloadAllMods();
    SpfLogger::Instance().Log(
        LogLevel::Info, "MOD",
        "Auto/Deferred hot-reload complete: gen=#%llu loaded=%d failed=%d toggle_panel=%s",
        static_cast<unsigned long long>(rep.generation), rep.loaded_mods, rep.failed_mods,
        config_.toggle_panel_key.display_name.c_str());
    return rep;
}

PanelPersistedMemory SpfRuntimeHost::GetPanelMemorySnapshot() const {
    std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
    return store_.PanelMemory();
}

void SpfRuntimeHost::NotifyPanelGeometryChanged(int pos_x, int pos_y, int width, int height) {
    if (!initialized_) return;
    std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
    PanelPersistedMemory mem = store_.PanelMemory();
    mem.has_geometry = true;
    mem.pos_x = pos_x;
    mem.pos_y = pos_y;
    mem.width = width;
    mem.height = height;
    panel_.CapturePanelMemory(mem);
    store_.SetPanelMemory(mem);
    MarkStateDirty(1000u);
}

namespace {

std::string MakeSafeSlug(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') out.push_back(c);
        else if (c == '-' || c == ' ' || c == '.') out.push_back('_');
    }
    if (out.empty()) out = "PurePakMod";
    return out;
}

std::string FormatCompactFloat(float v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.3g", static_cast<double>(v));
    return buf;
}

} // namespace

std::string SpfRuntimeHost::ResolveCustomProfileIniPath(std::string_view short_name, std::string& out_mod_id) const {
    const std::string slug = MakeSafeSlug(short_name.empty() ? "CustomMesh" : short_name);
    out_mod_id = "SPF_Profile_" + slug;
    const std::filesystem::path dir =
        std::filesystem::path(Utf8ToWideLocal(ResolveDataPath("custom"))) / Utf8ToWideLocal(out_mod_id);
    return WideToUtf8((dir / L"mod.ini").wstring());
}

const ModProgram* SpfRuntimeHost::FindImportedPakProgramForAsset(
    std::string_view asset_path,
    std::string_view short_name) const {
    const auto matches = store_.MatchMesh(NormalizeUePath(asset_path), short_name);
    for (const ModProgram* mp : matches) {
        if (mp && mp->kind == ModKind::CharacterMod &&
            EqualsIgnoreCase(mp->author, "SPF Imported Pak") &&
            !mp->source_path.empty() &&
            mp->attachments.empty() &&
            mp->morph_bindings.empty() &&
            mp->animations.empty() &&
            mp->interacts.empty()) {
            return mp;
        }
    }
    return nullptr;
}

CustomMeshProfileDraft& SpfRuntimeHost::GetOrLoadMeshProfileDraft(
    const std::string& asset_path,
    const std::string& short_name) {
    const std::string norm = NormalizeUePath(asset_path);
    const std::string key = ToLowerAscii(norm);
    auto it = live_mesh_drafts_.find(key);
    if (it == live_mesh_drafts_.end()) {
        CustomMeshProfileDraft draft;
        std::string mod_id;
        std::string ini_path = ResolveCustomProfileIniPath(short_name, mod_id);
        if (const ModProgram* imp = FindImportedPakProgramForAsset(norm, short_name)) {
            ini_path = imp->source_path;
            mod_id = imp->mod_id;
        }
        std::error_code ec;
        if (std::filesystem::is_regular_file(Utf8ToWideLocal(ini_path), ec) && !ec) {
            LoadCustomMeshProfileFromIni(ini_path, draft);
        }
        if (draft.mod_id.empty()) draft.mod_id = mod_id;
        if (draft.asset_path.empty()) draft.asset_path = norm;
        if (draft.short_name.empty()) draft.short_name = short_name;
        it = live_mesh_drafts_.emplace(key, std::move(draft)).first;
    }
    return it->second;
}

void SpfRuntimeHost::SyncDraftIntoInspectorSnapshot(
    const std::string& asset_path,
    const std::string& short_name) {
    const std::string norm = NormalizeUePath(asset_path);
    const auto& draft = GetOrLoadMeshProfileDraft(norm, short_name);
    std::string mod_id;
    std::string ini_path = ResolveCustomProfileIniPath(short_name, mod_id);
    if (const ModProgram* imp = FindImportedPakProgramForAsset(norm, short_name)) {
        ini_path = imp->source_path;
        mod_id = imp->mod_id;
    }
    std::error_code ec;
    mat_inspector_snap_.has_saved_custom_profile =
        std::filesystem::is_regular_file(Utf8ToWideLocal(ini_path), ec) && !ec;
    mat_inspector_snap_.saved_custom_mod_id = mod_id;
    mat_inspector_snap_.preset_cycle_key = draft.preset_cycle_key;
    mat_inspector_snap_.presets = draft.presets;
    mat_inspector_snap_.slot_groups = draft.slot_groups;
    mat_inspector_snap_.third_party_pak_name.clear();
    mat_inspector_snap_.author_wbp_path = draft.author_wbp_path;
    cached_materials_snap_.reset();
}

void SpfRuntimeHost::RefreshMaterialInspectorSnapshotOnGameThread(
    UeComponentHandle preferred_comp,
    const std::string& preferred_mod_id) {
    const std::string lang = ResolveEffectiveLanguageCode(config_.language);
    const auto ext_i18n = GetExternalI18nSnapshot();
    auto tr = [&](const char* zh, const char* en) -> const char* {
        return TranslateUiText(lang, zh, en, ext_i18n.get());
    };
    cached_materials_snap_.reset();
    ++mat_inspector_snap_.inspect_seq;
    mat_inspector_snap_.meshes.clear();
    mat_inspector_snap_.allow_section_toggle = true;
    if (!ue_bridge_.IsReady()) {
        mat_inspector_snap_.inspected_component = 0;
        mat_inspector_snap_.slots.clear();
        mat_inspector_snap_.presets.clear();
        mat_inspector_snap_.slot_groups.clear();
        mat_inspector_snap_.status_msg = tr("等待 UE 反射初始化...", "Waiting for UE reflection...");
        return;
    }
    ue_vtable_hooker_.PruneDeadTrackedComponents(ue_bridge_, ue_runtime_);
    // Strictly O(tracked_comps_) mods-only inspection: ZERO 454k GUObjectArray full-scene scans!
    const auto entries = ue_vtable_hooker_.CollectLiveMeshEntries(ue_bridge_, ue_runtime_, true, false);
    mat_inspector_snap_.meshes.reserve(entries.size());
    for (const auto& e : entries) {
        std::string matched_mid;
        const auto mprogs = store_.MatchMesh(NormalizeUePath(e.asset_path), e.short_name);
        if (!mprogs.empty() && mprogs.front()) matched_mid = mprogs.front()->mod_id;
        mat_inspector_snap_.meshes.push_back({
            e.component, e.asset_path, e.short_name, e.source, e.is_player_pawn, e.is_mod_managed,
            std::move(matched_mid), {}, 0
        });
    }

    const LiveMeshListEntry* matched = nullptr;
    if (preferred_comp != 0) {
        for (const auto& m : mat_inspector_snap_.meshes) {
            if (m.component == preferred_comp) { matched = &m; break; }
        }
    }
    if (!matched && !preferred_mod_id.empty()) {
        for (const auto& m : mat_inspector_snap_.meshes) {
            if (EqualsIgnoreCase(m.matched_mod_id, preferred_mod_id)) { matched = &m; break; }
        }
    }
    if (!matched && mat_inspector_snap_.inspected_component != 0) {
        for (const auto& m : mat_inspector_snap_.meshes) {
            if (m.component == mat_inspector_snap_.inspected_component) { matched = &m; break; }
        }
    }
    if (!matched && !mat_inspector_snap_.meshes.empty()) {
        matched = &mat_inspector_snap_.meshes.front();
    }
    if (!matched) {
        mat_inspector_snap_.inspected_component = 0;
        mat_inspector_snap_.inspected_asset_path.clear();
        mat_inspector_snap_.inspected_short_name.clear();
        mat_inspector_snap_.slots.clear();
        mat_inspector_snap_.presets.clear();
        mat_inspector_snap_.slot_groups.clear();
        mat_inspector_snap_.has_saved_custom_profile = false;
        mat_inspector_snap_.saved_custom_mod_id.clear();
        mat_inspector_snap_.third_party_pak_name.clear();
        mat_inspector_snap_.author_wbp_path.clear();
        mat_inspector_snap_.status_msg = tr("当前场景暂无可检查的骨骼网格", "No active skeletal meshes in scene");
        return;
    }

    mat_inspector_snap_.inspected_component = matched->component;
    mat_inspector_snap_.allow_section_toggle = true; // Unlocked for ALL live meshes (SPF, 3rd-party Pak, vanilla)!
    mat_inspector_snap_.inspected_asset_path = matched->asset_path;
    mat_inspector_snap_.inspected_short_name = matched->short_name;
    mat_inspector_snap_.slots.clear();
    if (ue_bridge_.InspectComponentMaterials(matched->component, mat_inspector_snap_.slots)) {
        char mbuf[128];
        std::snprintf(mbuf, sizeof(mbuf),
                      tr("已读取 %zu 个实时材质槽", "Loaded %zu live material slot(s)"),
                      mat_inspector_snap_.slots.size());
        mat_inspector_snap_.status_msg = mbuf;
    } else {
        mat_inspector_snap_.status_msg = tr(
            "未能读取该网格材质槽 (对象可能正在卸载)",
            "Failed to read material slots (component may be unloading)");
    }
    SyncDraftIntoInspectorSnapshot(matched->asset_path, matched->short_name);
}

std::vector<UeComponentHandle> SpfRuntimeHost::ResolveMaterialEditTargets(
    UeComponentHandle primary_comp,
    std::string_view asset_path,
    bool sync_same_asset) const {
    std::vector<UeComponentHandle> out;
    // An editor snapshot may outlive a pooled component. Validate its current mesh
    // before writing, including in single-instance mode.
    if (asset_path.empty()) return out;
    if (sync_same_asset) return ue_vtable_hooker_.FindLiveComponentsByAsset(ue_bridge_, asset_path);
    if (ue_vtable_hooker_.IsLiveMeshInstance(ue_bridge_, primary_comp, asset_path)) out.push_back(primary_comp);
    return out;
}

bool SpfRuntimeHost::SaveLiveMaterialEditsToCustomIni(
    UeComponentHandle comp_handle,
    const std::string& asset_path,
    const std::string& short_name) {
    if (asset_path.empty()) return false;
    const std::string lang = ResolveEffectiveLanguageCode(config_.language);
    const auto ext_i18n = GetExternalI18nSnapshot();
    auto tr = [&](const char* zh, const char* en) -> const char* {
        return TranslateUiText(lang, zh, en, ext_i18n.get());
    };
    auto& draft = GetOrLoadMeshProfileDraft(asset_path, short_name);
    if (draft.IsEmpty()) {
        mat_inspector_snap_.status_msg = tr(
            "当前尚未修改槽位显隐/透明度，也未添加预设或槽位组，无需保存",
            "No slot edits, presets, or slot groups to save");
        return false;
    }

    std::string trans_parent, op_param;
    store_.GetMaterialInspectorDefaults(trans_parent, op_param);
    std::string mod_id;
    std::string ini_path = ResolveCustomProfileIniPath(short_name, mod_id);
    bool in_place_imported = false;
    if (const ModProgram* imp = FindImportedPakProgramForAsset(asset_path, short_name)) {
        ini_path = imp->source_path;
        mod_id = imp->mod_id;
        draft.author = "SPF Imported Pak";
        if (draft.display_name.empty()) draft.display_name = imp->display_name;
        if (draft.display_name_en.empty()) {
            if (const std::string* en_nm = imp->display_name_i18n.Find("en")) draft.display_name_en = *en_nm;
        }
        const std::string cur_norm = NormalizeUePath(asset_path);
        for (const auto& mp : imp->target_mesh_paths) {
            const std::string mpn = NormalizeUePath(mp);
            if (mpn.empty() || EqualsIgnoreCase(mpn, cur_norm)) continue;
            bool dup = false;
            for (const auto& ex : draft.extra_asset_paths) {
                if (EqualsIgnoreCase(ex, mpn)) { dup = true; break; }
            }
            if (!dup) draft.extra_asset_paths.push_back(mpn);
        }
        if (draft.physics_layers.empty()) {
            for (const auto& pl : imp->physics_layers) {
                if (!pl.ppabp_path.empty()) {
                    draft.physics_layers.push_back({pl.ppabp_path, pl.allow_when_disabled});
                }
            }
        }
        in_place_imported = true;
    }
    draft.mod_id = mod_id;
    draft.asset_path = NormalizeUePath(asset_path);
    draft.short_name = short_name;
    if (draft.display_name.empty()) {
        draft.display_name = FormatFriendlyCharacterName(asset_path, short_name, &game_profile_, false) + " · 槽位控制";
        if (draft.display_name_en.empty()) {
            draft.display_name_en = FormatFriendlyCharacterName(asset_path, short_name, &game_profile_, true) + " · Slot Controls";
        }
    }

    const std::string saved_disp_zh = draft.display_name;
    const std::string saved_disp_en = draft.display_name_en;
    const size_t saved_preset_count = draft.presets.size();
    const size_t saved_group_count = draft.slot_groups.size();
    const std::filesystem::path out_file(Utf8ToWideLocal(ini_path));
    std::error_code ec;
    std::filesystem::create_directories(out_file.parent_path(), ec);
    const std::string serialized = SerializeCustomMeshProfileIni(draft, trans_parent, op_param);
    self_mod_write_suppress_until_ms_.store(GetTickCount64() + 1500u, std::memory_order_release);
    if (!WriteTextFileAtomic(ini_path, serialized)) {
        mat_inspector_snap_.status_msg = std::string(tr("保存 INI 失败: ", "Failed to save INI: ")) + ini_path;
        return false;
    }
    SpfLogger::Instance().Log(
        LogLevel::Info, "MAT",
        "Saved %s CharacterMod INI: %s (presets=%zu groups=%zu)",
        in_place_imported ? "in-place imported Pak" : "custom slot/preset",
        ini_path.c_str(), saved_preset_count, saved_group_count);
    // NOTE: ReloadAllMods() calls live_mesh_drafts_.clear(), invalidating `draft` — use only local copies below!
    ReloadAllMods();
    if (ue_bridge_.IsReady() && initial_bind_pending_.exchange(false, std::memory_order_acq_rel)) {
        ExprEvalContext bind_env;
        bind_env.game_in_cutscene = ue_bridge_.IsInCutsceneCached();
        ue_vtable_hooker_.RunInitialMeshBindOnce(
            ue_bridge_, discovered_cdos_, ue_runtime_, store_, bind_env, GetTickCount64());
        RefreshRuntimeWakeAndPointerStateLocked();
    }
    RefreshMaterialInspectorSnapshotOnGameThread(comp_handle);
    const std::string show_disp = TranslateRawModLabel(
        (lang == "en" && !saved_disp_en.empty()) ? saved_disp_en : saved_disp_zh,
        lang, ext_i18n.get());
    mat_inspector_snap_.status_msg = in_place_imported
        ? (std::string(tr("已更新导入 Mod 配置: ", "Updated imported mod config: ")) + show_disp)
        : (std::string(tr("已保存角色槽位配置: _SPF\\custom\\", "Saved slot config: _SPF\\custom\\")) + mod_id + "\\mod.ini");
    return true;
}

bool SpfRuntimeHost::DeleteLiveMeshCustomIni(const std::string& asset_path, const std::string& short_name) {
    const std::string lang = ResolveEffectiveLanguageCode(config_.language);
    const auto ext_i18n = GetExternalI18nSnapshot();
    auto tr = [&](const char* zh, const char* en) -> const char* {
        return TranslateUiText(lang, zh, en, ext_i18n.get());
    };
    std::string mod_id;
    const std::string ini_path = ResolveCustomProfileIniPath(short_name, mod_id);
    std::error_code ec;
    if (const ModProgram* imp = FindImportedPakProgramForAsset(asset_path, short_name)) {
        // For an imported third-party Pak, reset its in-place mod.ini back to clean mesh-only manifest (preserve PPABP).
        CustomMeshProfileDraft clean;
        clean.mod_id = imp->mod_id;
        clean.display_name = imp->display_name;
        if (const std::string* en_nm = imp->display_name_i18n.Find("en")) clean.display_name_en = *en_nm;
        clean.author = "SPF Imported Pak";
        clean.asset_path = NormalizeUePath(asset_path);
        clean.short_name = short_name;
        for (const auto& mp : imp->target_mesh_paths) {
            if (!EqualsIgnoreCase(mp, clean.asset_path)) clean.extra_asset_paths.push_back(mp);
        }
        for (const auto& pl : imp->physics_layers) {
            if (!pl.ppabp_path.empty()) {
                clean.physics_layers.push_back({pl.ppabp_path, pl.allow_when_disabled});
            }
        }
        const std::string serialized = SerializeCustomMeshProfileIni(clean);
        self_mod_write_suppress_until_ms_.store(GetTickCount64() + 1500u, std::memory_order_release);
        if (WriteTextFileAtomic(imp->source_path, serialized)) {
            live_mesh_drafts_.erase(ToLowerAscii(NormalizeUePath(asset_path)));
            ReloadAllMods();
            if (ue_bridge_.IsReady() && initial_bind_pending_.exchange(false, std::memory_order_acq_rel)) {
                ExprEvalContext bind_env;
                bind_env.game_in_cutscene = ue_bridge_.IsInCutsceneCached();
                ue_vtable_hooker_.RunInitialMeshBindOnce(
                    ue_bridge_, discovered_cdos_, ue_runtime_, store_, bind_env, GetTickCount64());
                RefreshRuntimeWakeAndPointerStateLocked();
            }
            RefreshMaterialInspectorSnapshotOnGameThread(0);
            mat_inspector_snap_.status_msg = tr(
                "已清空导入 Mod 的槽位/预设配置",
                "Cleared slot & preset edits on imported mod");
            return true;
        }
        return false;
    }
    const std::filesystem::path out_file(Utf8ToWideLocal(ini_path));
    self_mod_write_suppress_until_ms_.store(GetTickCount64() + 1500u, std::memory_order_release);
    const bool existed = std::filesystem::remove(out_file, ec);
    std::filesystem::remove(out_file.parent_path(), ec);
    live_mesh_drafts_.erase(ToLowerAscii(NormalizeUePath(asset_path)));
    if (existed) {
        SpfLogger::Instance().Log(LogLevel::Info, "MAT", "Removed custom profile INI: %s", ini_path.c_str());
        ReloadAllMods();
        if (ue_bridge_.IsReady() && initial_bind_pending_.exchange(false, std::memory_order_acq_rel)) {
            ExprEvalContext bind_env;
            bind_env.game_in_cutscene = ue_bridge_.IsInCutsceneCached();
            ue_vtable_hooker_.RunInitialMeshBindOnce(
                ue_bridge_, discovered_cdos_, ue_runtime_, store_, bind_env, GetTickCount64());
            RefreshRuntimeWakeAndPointerStateLocked();
        }
        RefreshMaterialInspectorSnapshotOnGameThread(0);
        mat_inspector_snap_.status_msg =
            std::string(tr("已移除自定义槽位配置: ", "Removed custom slot config: ")) + mod_id;
        return true;
    }
    return false;
}

void SpfRuntimeHost::ApplyDiscoveredThirdPartyPaksLocked(const std::vector<DiscoveredPakArchiveInfo>& discovered) {
    const std::string lang = ResolveEffectiveLanguageCode(config_.language);
    const auto ext_i18n = GetExternalI18nSnapshot();
    auto tr = [&](const char* zh, const char* en) -> const char* {
        return TranslateUiText(lang, zh, en, ext_i18n.get());
    };
    third_party_pak_snap_.paks.clear();
    third_party_pak_snap_.scanned = true;
    auto basename_of = [](std::string_view p) -> std::string {
        const size_t sl = p.find_last_of('/');
        return std::string(sl == std::string_view::npos ? p : p.substr(sl + 1));
    };

    for (const auto& info : discovered) {
        // Only surface character-mesh Paks (skip ModHub_Base / utility / library Paks with 0 skeletal meshes!)
        if (info.skeletal_mesh_paths.empty()) continue;

        // Skip loose root .utoc if already imported into _SPF\custom\<slug> OR accompanied by a flat *.spf.ini in the same folder
        if (info.mod_dir.empty()) {
            bool already_loaded = false;
            const std::filesystem::path utoc_p(Utf8ToWideLocal(info.utoc_path));
            const std::string utoc_parent_canon =
                utoc_p.has_parent_path() ? CanonicalPathKey(utoc_p.parent_path()) : std::string{};
            if (utoc_p.has_parent_path()) {
                std::error_code fec;
                const std::filesystem::path p_dir = utoc_p.parent_path();
                if ((std::filesystem::is_regular_file(p_dir / Utf8ToWideLocal(info.folder_name + ".spf.ini"), fec) && !fec) ||
                    (std::filesystem::is_regular_file(p_dir / (utoc_p.stem().wstring() + L".spf.ini"), fec) && !fec)) {
                    already_loaded = true;
                }
            }
            for (const auto& sk : info.skeletal_mesh_paths) {
                if (already_loaded) break;
                for (const ModProgram* mp : store_.MatchMesh(NormalizeUePath(sk), basename_of(sk))) {
                    if (!mp) continue;
                    if (EqualsIgnoreCase(mp->author, "SPF Imported Pak") &&
                        EqualsIgnoreCase(mp->display_name, info.folder_name)) {
                        already_loaded = true;
                        break;
                    }
                    if (!utoc_parent_canon.empty() && !mp->mod_dir.empty() &&
                        CanonicalPathKey(std::filesystem::path(Utf8ToWideLocal(mp->mod_dir))) == utoc_parent_canon) {
                        already_loaded = true;
                        break;
                    }
                }
            }
            if (already_loaded) continue;
        }

        ThirdPartyPakSummary sum;
        sum.folder_name = info.folder_name;
        sum.mod_dir = info.mod_dir;
        sum.utoc_path = info.utoc_path;
        sum.mesh_count = info.skeletal_mesh_paths.size();
        sum.vfx_count = info.niagara_asset_paths.size();
        for (const auto& ap : info.abp_asset_paths) {
            if (IsModHubBridgeAbpPath(ap)) continue;
            ++sum.abp_count;
            if (sum.physics_abp_hint.empty()) sum.physics_abp_hint = basename_of(ap);
        }

        std::vector<std::string> conflicts;
        for (const auto& sk : info.skeletal_mesh_paths) {
            const auto hits = store_.MatchMesh(NormalizeUePath(sk), basename_of(sk));
            for (const ModProgram* mp : hits) {
                if (!mp || mp->kind != ModKind::CharacterMod) continue;
                const std::string& nm = mp->display_name.empty() ? mp->mod_id : mp->display_name;
                if (std::find(conflicts.begin(), conflicts.end(), nm) == conflicts.end()) {
                    conflicts.push_back(nm);
                }
            }
        }
        for (size_t ci = 0; ci < conflicts.size(); ++ci) {
            if (ci > 0) sum.conflict_mods += " / ";
            sum.conflict_mods += conflicts[ci];
        }
        third_party_pak_snap_.paks.push_back(std::move(sum));
    }

    if (!pending_import_status_msg_.empty()) {
        third_party_pak_snap_.status_msg = std::move(pending_import_status_msg_);
        pending_import_status_msg_.clear();
    } else if (third_party_pak_snap_.paks.empty()) {
        third_party_pak_snap_.status_msg = tr(
            "未发现尚未导入的第三方角色 Pak（均已有 mod.ini 或当前目录无纯 Pak）",
            "No unimported third-party character Paks found (all have mod.ini or none present)");
    } else {
        char sbuf[160];
        std::snprintf(sbuf, sizeof(sbuf),
                      tr("扫描到 %zu 个第三方角色 Pak", "Found %zu third-party character Pak(s)"),
                      third_party_pak_snap_.paks.size());
        third_party_pak_snap_.status_msg = sbuf;
    }
    cached_third_party_snap_.reset();
}

void SpfRuntimeHost::FlushPendingAsyncIoTasksOnWorker() {
    std::string dump_path;
    std::string dump_text;
    std::vector<std::string> scan_dirs;
    bool do_pak_scan = false;
    {
        std::lock_guard<std::mutex> lk(bg_io_mu_);
        if (!pending_diag_dump_path_.empty()) {
            dump_path = std::move(pending_diag_dump_path_);
            dump_text = std::move(pending_diag_dump_text_);
            pending_diag_dump_path_.clear();
            pending_diag_dump_text_.clear();
        }
        if (bg_pak_scan_requested_.exchange(false, std::memory_order_acq_rel)) {
            scan_dirs = bg_pak_scan_mods_dirs_;
            do_pak_scan = true;
        }
    }
    if (!dump_path.empty()) {
        const bool ok = WriteTextFileAtomic(dump_path, dump_text);
        SpfLogger::Instance().Log(
            ok ? LogLevel::Info : LogLevel::Error, "DIAG",
            "Exported diagnostics snapshot to %s (ok=%d bytes=%zu, async)",
            dump_path.c_str(), ok ? 1 : 0, dump_text.size());
        SpfLogger::Instance().FlushPendingToDisk(true);
    }
    if (do_pak_scan) {
        auto discovered = ScanModDirsPurePaks(scan_dirs);
        {
            std::lock_guard<std::mutex> lk(bg_io_mu_);
            staged_pak_scan_results_ = std::move(discovered);
        }
        bg_pak_scan_ready_.store(true, std::memory_order_release);
        win32_input_.RequestGameThreadPump();
    }
}

void SpfRuntimeHost::ScanThirdPartyPaksLocked() {
    const std::string lang = ResolveEffectiveLanguageCode(config_.language);
    const auto ext_i18n = GetExternalI18nSnapshot();
    auto tr = [&](const char* zh, const char* en) -> const char* {
        return TranslateUiText(lang, zh, en, ext_i18n.get());
    };
    const auto mods_dirs = ResolveAllModScanDirs(config_);
    if (mods_dirs.empty()) {
        third_party_pak_snap_.paks.clear();
        third_party_pak_snap_.scanned = true;
        third_party_pak_snap_.status_msg = tr("未定位到任何 Mod 目录", "No mod directories found");
        cached_third_party_snap_.reset();
        return;
    }

    if (worker_loop_active_.load(std::memory_order_acquire)) {
        // Offload multi-megabyte .utoc/.ucas archive scans completely OFF GameThread!
        {
            std::lock_guard<std::mutex> lk(bg_io_mu_);
            bg_pak_scan_mods_dirs_ = mods_dirs;
        }
        bg_pak_scan_requested_.store(true, std::memory_order_release);
        third_party_pak_snap_.scanned = true;
        third_party_pak_snap_.status_msg = tr("正在后台扫描第三方 Pak...", "Scanning third-party Paks in background...");
        cached_third_party_snap_.reset();
        WakeWorker();
        return;
    }

    const auto discovered = ScanModDirsPurePaks(mods_dirs);
    ApplyDiscoveredThirdPartyPaksLocked(discovered);
}

bool SpfRuntimeHost::ImportThirdPartyPakLocked(const std::string& target_path, bool enable_ppabp) {
    if (target_path.empty()) return false;
    const std::string lang = ResolveEffectiveLanguageCode(config_.language);
    const auto ext_i18n = GetExternalI18nSnapshot();
    auto tr = [&](const char* zh, const char* en) -> const char* {
        return TranslateUiText(lang, zh, en, ext_i18n.get());
    };
    DiscoveredPakArchiveInfo info;
    if (!InspectModDirectoryOrUtoc(target_path, info) || info.skeletal_mesh_paths.empty()) {
        third_party_pak_snap_.status_msg = tr(
            "导入失败：未能从该 Pak 中识别到角色骨骼网格",
            "Import failed: no character skeletal mesh found in this Pak");
        cached_third_party_snap_.reset();
        return false;
    }

    SpfConvertOptions opts;
    opts.author = "SPF Imported Pak";
    opts.emit_default_toggle = false;
    opts.enable_discovered_ppabp = enable_ppabp;
    opts.include_wbp_template = false;

    // Ensure unique mod_id if another loaded mod already uses the same sanitized ID
    const std::string base_ini = GenerateSpfModIniFromArchive(info, opts);
    IniDocument probe_doc;
    std::string chosen_id;
    if (ParseIniText(base_ini, "probe.ini", probe_doc)) {
        if (const auto* ms = probe_doc.FindSection("Mod")) chosen_id = TrimCopy(ms->GetString("id"));
    }
    if (!chosen_id.empty() && store_.FindProgram(chosen_id) != nullptr) {
        for (int suf = 2; suf < 100; ++suf) {
            const std::string cand = chosen_id + "_" + std::to_string(suf);
            if (store_.FindProgram(cand) == nullptr) {
                opts.mod_id_override = cand;
                chosen_id = cand;
                break;
            }
        }
    }
    const std::string ini_text = opts.mod_id_override.empty() ? base_ini : GenerateSpfModIniFromArchive(info, opts);

    std::filesystem::path out_file;
    std::error_code ec;
    const std::filesystem::path src_p(Utf8ToWideLocal(target_path));
    if (std::filesystem::is_directory(src_p, ec) && !ec) {
        out_file = src_p / L"mod.ini";
    } else {
        const std::string slug = chosen_id.empty() ? "SPF_ImportedPak" : chosen_id;
        out_file = std::filesystem::path(Utf8ToWideLocal(ResolveDataPath("custom"))) /
                   Utf8ToWideLocal(slug) / L"mod.ini";
        std::filesystem::create_directories(out_file.parent_path(), ec);
    }

    const std::string out_utf8 = WideToUtf8(out_file.wstring());
    self_mod_write_suppress_until_ms_.store(GetTickCount64() + 1500u, std::memory_order_release);
    if (!WriteTextFileAtomic(out_utf8, ini_text)) {
        third_party_pak_snap_.status_msg = std::string(tr("写入 mod.ini 失败: ", "Failed to write mod.ini: ")) + out_utf8;
        cached_third_party_snap_.reset();
        return false;
    }
    SpfLogger::Instance().Log(
        LogLevel::Info, "MOD",
        "Imported third-party Pak '%s' -> %s (meshes=%zu enable_ppabp=%d)",
        info.folder_name.c_str(), out_utf8.c_str(), info.skeletal_mesh_paths.size(), enable_ppabp ? 1 : 0);

    ReloadAllMods();
    ue_vtable_hooker_.ScheduleCatchUpSweep();
    WakeWorker();
    char ibuf[320];
    std::snprintf(ibuf, sizeof(ibuf),
                  tr("已导入「%s」并生效，请前往「角色 → 材质槽」配置显隐与快捷键",
                     "Imported '%s' — configure visibility & hotkeys in Characters -> Materials"),
                  info.folder_name.c_str());
    pending_import_status_msg_ = ibuf;
    ScanThirdPartyPaksLocked();
    third_party_pak_snap_.status_msg = ibuf;
    cached_third_party_snap_.reset();
    return true;
}

bool SpfRuntimeHost::ExportDiagnosticsSnapshotLocked() {
    const std::string dump_path = ResolveDataPath("diagnostics_dump.txt");
    const SpfPerfSnapshot perf = BuildPerfSnapshot();
    const auto conflicts = input_router_.FindConflicts(store_);
    const auto phys_diags = ue_runtime_.CollectPhysicsDiagnostics();

    std::string out;
    out.reserve(8192);
    char buf[512];
    out += "=== SPF Diagnostics Snapshot ===\n";
    std::snprintf(buf, sizeof(buf),
                  "Protocol: %s | Generation: #%llu | Paused: %d | UMGMainShell: %d\n",
                  kSpfProtocolVersion,
                  static_cast<unsigned long long>(store_.Generation()),
                  store_.IsGlobalPaused() ? 1 : 0,
                  IsUsingUmgAsMainPanel() ? 1 : 0);
    out += buf;
    std::snprintf(buf, sizeof(buf),
                  "BridgeReady: %d | FullLifecycleHooks: %d | WhitelistActive: %d | HighFreq: %d | GObjects: %d\n",
                  ue_bridge_.IsReady() ? 1 : 0,
                  perf.lifecycle_hooks_active ? 1 : 0,
                  perf.mod_whitelist_active ? 1 : 0,
                  perf.high_freq_active ? 1 : 0,
                  perf.gobjects_count);
    out += buf;
    std::snprintf(buf, sizeof(buf),
                  "CircuitBreakers: morph_compat_tripped=%d physics_bridge_tripped=%d\n",
                  perf.morph_compat_tripped ? 1 : 0,
                  perf.physics_bridge_tripped ? 1 : 0);
    out += buf;
    std::snprintf(buf, sizeof(buf),
                  "Perf: ticks=%llu last=%lluus avg=%lluus max=%lluus hook_skips=%llu key_skips=%llu pe_hits=%llu pe_skips=%llu\n",
                  static_cast<unsigned long long>(perf.event_ticks),
                  static_cast<unsigned long long>(perf.last_tick_us),
                  static_cast<unsigned long long>(perf.avg_tick_us),
                  static_cast<unsigned long long>(perf.max_tick_us),
                  static_cast<unsigned long long>(perf.hook_fast_skips),
                  static_cast<unsigned long long>(perf.wndproc_key_fast_skips),
                  static_cast<unsigned long long>(perf.pe_hits),
                  static_cast<unsigned long long>(perf.pe_skips));
    out += buf;

    out += "\n[Paths]\n";
    out += "  plugin_root: " + plugin_root_dir_ + "\n";
    out += "  paks_root  : " + (paks_root_dir_.empty() ? std::string("(none)") : paks_root_dir_) + "\n";
    out += "  data_root  : " + data_root_dir_ + "\n";
    out += "  mod_roots (" + std::to_string(perf.active_mod_dirs.size()) + "):\n";
    for (const auto& d : perf.active_mod_dirs) {
        out += "    - " + d + "\n";
    }

    out += "\n[Loaded Mods (" + std::to_string(store_.Programs().size()) + ")]\n";
    for (size_t i = 0; i < store_.Programs().size(); ++i) {
        const auto& p = store_.Programs()[i];
        const auto& s = store_.States()[i];
        const char* kind_s = (p.kind == ModKind::LogicMod) ? "logic"
                             : (p.kind == ModKind::UiShellMod ? "ui_shell" : "mod");
        const char* scope_s = (p.instance_scope == InstanceScope::PerRole) ? "per_role"
                              : (p.instance_scope == InstanceScope::PerInstance ? "per_instance" : "shared");
        std::snprintf(buf, sizeof(buf),
                      "  - %s (name='%s' kind=%s prio=%d scope=%s targets=%zu groups=%zu morphs=%zu phys_layers=%zu phys_rules=%zu anims=%zu)\n",
                      p.mod_id.c_str(), p.display_name.c_str(), kind_s, p.priority, scope_s,
                      p.target_mesh_paths.size(), p.toggle_groups.size(), p.morph_bindings.size(),
                      p.physics_layers.size(), p.physics_profiles.size(), p.animations.size());
        out += buf;
        if (!s.last_error.empty()) {
            out += "      last_error: " + s.last_error + "\n";
        }
    }

    if (!store_.LastReloadErrors().empty()) {
        out += "\n[Reload Errors (" + std::to_string(store_.LastReloadErrors().size()) + ")]\n";
        for (const auto& e : store_.LastReloadErrors()) out += "  [ERR] " + e + "\n";
    }
    if (!store_.LastReloadWarnings().empty()) {
        out += "\n[Reload Warnings (" + std::to_string(store_.LastReloadWarnings().size()) + ")]\n";
        for (const auto& w : store_.LastReloadWarnings()) out += "  [WARN] " + w + "\n";
    }

    out += "\n[Hotkey Conflicts (" + std::to_string(conflicts.size()) + ")]\n";
    for (const auto& c : conflicts) {
        out += "  - [" + c.binding.display_name + "] " + c.mod_id + "/" + c.label + " <-> " + c.conflicts_with + "\n";
    }

    const auto& regs = ue_runtime_.RegisteredComponents();
    out += "\n[Registered Components (" + std::to_string(regs.size()) + ")]\n";
    for (const auto& [comp, reg] : regs) {
        std::string mods_str;
        for (size_t mi = 0; mi < reg.matched_mod_ids.size(); ++mi) {
            if (mi > 0) mods_str += ",";
            mods_str += reg.matched_mod_ids[mi];
        }
        const bool is_hid = ue_bridge_.IsReady() && ue_bridge_.IsComponentHiddenFast(comp);
        std::snprintf(buf, sizeof(buf),
                      "  - comp=0x%llX role=%s player=%d hidden=%d slept=%d actor='%s' mesh='%s' mods=[%s]\n",
                      static_cast<unsigned long long>(comp),
                      reg.role.c_str(), reg.is_player_pawn ? 1 : 0,
                      is_hid ? 1 : 0, reg.slept_while_hidden ? 1 : 0,
                      reg.actor_name.c_str(), reg.mesh_short_name.c_str(),
                      mods_str.c_str());
        out += buf;
    }

    out += "\n[Native Physics Diagnostics (" + std::to_string(phys_diags.size()) + ")]\n";
    for (const auto& d : phys_diags) {
        std::snprintf(buf, sizeof(buf),
                      "  - comp=0x%llX mesh='%s' has_ppabp=%d overridden=%d matched_bones=%zu unlocked_cdo=%d\n",
                      static_cast<unsigned long long>(d.component),
                      d.short_name.c_str(), d.has_ppabp ? 1 : 0,
                      d.overridden_node_count, d.matched_bones.size(),
                      d.unlocked_excluded_cdo ? 1 : 0);
        out += buf;
    }

    std::snprintf(buf, sizeof(buf),
                  "\n[Active Transitions]: %zu | [Total Section Heals]: %llu\n",
                  ue_runtime_.Transitions().ActiveCount(),
                  static_cast<unsigned long long>(ue_runtime_.TotalSectionHeals()));
    out += buf;

    out += "\n[Game Profile]\n";
    std::snprintf(buf, sizeof(buf),
                  "  profile_version=%d file='%s' user_aliases=%zu translucent_parents=%zu morph_usage_bit_override=%u anti_fade_fields=%zu anti_fade_cvars=%zu anti_fade_mpcs=%zu hide_uid=%d hide_uid_rules=%zu\n",
                  game_profile_.profile_version,
                  game_profile_ini_path_.c_str(),
                  game_profile_.character_names.size(),
                  game_profile_.translucent_parents.size(),
                  game_profile_.morph_usage_bit_override,
                  game_profile_.anti_fade.field_rules.size(),
                  game_profile_.anti_fade.cvars.size(),
                  game_profile_.anti_fade.mpc_scalars.size(),
                  config_.hide_uid ? 1 : 0,
                  game_profile_.hide_uid.widget_rules.size());
    out += buf;
    out += ue_bridge_.BuildUpdateResilienceDiagnostics();

    if (worker_loop_active_.load(std::memory_order_acquire)) {
        // Offload atomic MoveFileExW(WRITE_THROUGH) + log flush OFF GameThread!
        {
            std::lock_guard<std::mutex> lk(bg_io_mu_);
            pending_diag_dump_path_ = dump_path;
            pending_diag_dump_text_ = std::move(out);
        }
        WakeWorker();
        return true;
    }

    const bool ok = WriteTextFileAtomic(dump_path, out);
    SpfLogger::Instance().Log(
        ok ? LogLevel::Info : LogLevel::Error, "DIAG",
        "Exported diagnostics snapshot to %s (ok=%d bytes=%zu)",
        dump_path.c_str(), ok ? 1 : 0, out.size());
    SpfLogger::Instance().Flush();
    return ok;
}

void SpfRuntimeHost::PublishMaterialsSnapshotOnlyLocked() {
    if (!cached_materials_snap_) {
        cached_materials_snap_ = std::make_shared<const LiveMaterialInspectorSnapshot>(mat_inspector_snap_);
    }
    const uint64_t rev = UiRevision();
    std::lock_guard<std::mutex> slk(panel_snapshot_mu_);
    if (!published_panel_snapshot_) return;
    published_materials_override_ = cached_materials_snap_;
    published_materials_override_rev_ = rev;
    published_materials_override_ack_ = acked_ui_event_seq_;
    published_panel_revision_ = rev;
    published_panel_rev_atomic_.store(rev, std::memory_order_release);
}

void SpfRuntimeHost::PublishPanelSnapshotLocked(bool refresh_physics) {
    // Triple-buffered pool: once each of the 3 slots warms up on the current generation,
    // CopyPanelStateTo() skips deep-copying ModPrograms completely (~1us instead of ~3000us per slider pixel!).
    std::shared_ptr<PanelSnapshot> snap;
    {
        std::lock_guard<std::mutex> slk(panel_snapshot_mu_);
        for (auto& slot : panel_snap_pool_) {
            if (!slot) {
                slot = std::make_shared<PanelSnapshot>();
                snap = slot;
                break;
            }
            if (slot != published_panel_snapshot_ && slot.use_count() == 1) {
                snap = slot;
                break;
            }
        }
    }
    if (!snap) snap = std::make_shared<PanelSnapshot>();

    if (!cached_game_profile_snap_) {
        cached_game_profile_snap_ = std::make_shared<const GameProfileConfig>(game_profile_);
    }
    const uint64_t cur_counts_rev = ue_runtime_.EntityCountRevision();
    const bool topology_changed = (!cached_counts_snap_ || cached_counts_rev_ != cur_counts_rev);
    if (topology_changed) {
        cached_counts_snap_ = std::make_shared<const std::unordered_map<std::string, EntityCountSummary>>(
            ue_runtime_.CollectEntityCounts());
        cached_counts_rev_ = cur_counts_rev;
    }
    if (!cached_materials_snap_) {
        cached_materials_snap_ = std::make_shared<const LiveMaterialInspectorSnapshot>(mat_inspector_snap_);
    }
    if (!cached_third_party_snap_) {
        cached_third_party_snap_ = std::make_shared<const ThirdPartyPakScanSnapshot>(third_party_pak_snap_);
    }
    if (refresh_physics || topology_changed || !cached_physics_snap_) {
        cached_physics_snap_ = std::make_shared<const std::vector<PhysicsComponentDiagnostic>>(
            store_.HasPhysicsRules() ? ue_runtime_.CollectPhysicsDiagnostics()
                                     : std::vector<PhysicsComponentDiagnostic>{});
    }

    const uint64_t rev = UiRevision();
    store_.CopyPanelStateTo(snap->state);
    snap->input_router = input_router_;
    snap->config = config_;
    snap->game_profile = cached_game_profile_snap_;
    snap->counts = cached_counts_snap_;
    snap->physics = cached_physics_snap_;
    snap->materials = cached_materials_snap_;
    snap->third_party_paks = cached_third_party_snap_;
    snap->perf = BuildPerfSnapshot();
    snap->revision = rev;
    snap->acked_ui_event_seq = acked_ui_event_seq_;
    {
        std::lock_guard<std::mutex> slk(panel_snapshot_mu_);
        published_panel_snapshot_ = std::move(snap);
        published_materials_override_.reset();
        published_materials_override_rev_ = 0;
        published_panel_revision_ = rev;
        published_panel_rev_atomic_.store(rev, std::memory_order_release);
    }
}

void SpfRuntimeHost::RenderStandalonePanelFrame() {
    if (!initialized_ || !panel_.IsOpen()) return;
    std::vector<UiPanelEvent> frame_events;

    const uint64_t target_rev = UiRevision();
    std::shared_ptr<const PanelSnapshot> snap;
    std::shared_ptr<const LiveMaterialInspectorSnapshot> mat_override;
    uint64_t eff_rev = 0;
    uint64_t eff_ack = 0;
    {
        std::lock_guard<std::mutex> slk(panel_snapshot_mu_);
        snap = published_panel_snapshot_;
        eff_rev = published_panel_revision_;
        if (published_materials_override_ && snap && published_materials_override_rev_ >= snap->revision) {
            mat_override = published_materials_override_;
            eff_ack = published_materials_override_ack_;
        } else if (snap) {
            eff_ack = snap->acked_ui_event_seq;
        }
    }
    // Zero-GameThread-stall path: if GameThread already published an immutable snapshot for target_rev,
    // UI thread never touches runtime_mutex_! Only fall back when opened offline or before first GT publish.
    if (!snap || eff_rev != target_rev) {
        if (!win32_input_.IsAttached() || !snap) {
            std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
            PublishPanelSnapshotLocked();
            std::lock_guard<std::mutex> slk(panel_snapshot_mu_);
            snap = published_panel_snapshot_;
            eff_rev = published_panel_revision_;
            mat_override.reset();
            eff_ack = snap ? snap->acked_ui_event_seq : 0;
        } else {
            // Ask GameThread to publish the fresh immutable snapshot on next pump while rendering latest smoothly.
            win32_input_.RequestGameThreadPump();
        }
    }
    if (!snap) return;

    auto& view = ui_thread_scratch_snapshot_;
    if (view.revision != eff_rev) {
        const float live_opacity = view.config.background_opacity;
        view.config = snap->config;
        if (panel_.IsDraggingOpacitySlider() || ui_pending_opacity_commit_) {
            view.config.background_opacity = ui_pending_opacity_commit_ ? ui_pending_opacity_value_ : live_opacity;
        }
        view.perf = snap->perf;
        view.revision = eff_rev;
    } else if (panel_.ActiveNavTab() == SpfNavTab::Settings) {
        // Lock-free atomic telemetry refresh: zero runtime_mutex_ contention while browsing Settings!
        auto preserved_dirs = std::move(view.perf.active_mod_dirs);
        view.perf = BuildPerfSnapshot(false);
        view.perf.active_mod_dirs = std::move(preserved_dirs);
    }

    // ImGui layout, glyph rasterization and icon requests NEVER hold runtime_mutex_ and NEVER touch live input_router_!
    const bool was_dragging_opacity = panel_.IsDraggingOpacitySlider();
    const float scale = view.config.ui_scale;
    const float opacity = view.config.background_opacity;
    const bool prev_fade = view.config.disable_camera_fade;
    const bool prev_hide_uid = view.config.hide_uid;
    const bool prev_mat_only = view.config.material_mods_only;
    const bool prev_sync_ui = view.config.sync_ui_preview_with_world;
    const bool prev_badges = view.config.show_entity_badges;
    const bool prev_hdr_quick = view.config.show_header_quick_controls;
    const bool prev_footer = view.config.show_footer_bar;
    const bool prev_auto_tr = view.config.auto_translate_mod_labels;
    const bool prev_auto_reload = view.config.auto_hot_reload;
    const std::string prev_hk_policy = view.config.hotkey_conflict_policy;
    const std::string prev_lang = view.config.language;
    ExprEvalContext env;
    static const std::unordered_map<std::string, EntityCountSummary> kEmptyCounts;
    const LiveMaterialInspectorSnapshot* active_mats = mat_override ? mat_override.get() : snap->materials.get();
    panel_.SetSnapshotRevision(eff_rev);
    panel_.SetAckedEventSequence(eff_ack);
    panel_.Render(snap->state, resources_, snap->input_router, view.config,
                  snap->counts ? *snap->counts : kEmptyCounts, env, frame_events,
                  &view.perf, snap->physics.get(), active_mats,
                  snap->game_profile.get(), snap->third_party_paks.get());
    const bool dragging_opacity_now = panel_.IsDraggingOpacitySlider();
    const bool stopped_dragging_opacity = was_dragging_opacity && !dragging_opacity_now;
    {
        std::lock_guard<std::mutex> slk(panel_snapshot_mu_);
        ui_focus_snapshot_.active_nav_tab = panel_.ActiveNavTab();
        ui_focus_snapshot_.active_inner_tab = panel_.ActiveInnerTab();
        ui_focus_snapshot_.selected_mod_id = panel_.SelectedModId();
    }
    const bool opacity_changed = (opacity != view.config.background_opacity);
    if (dragging_opacity_now && opacity_changed) {
        ui_pending_opacity_commit_ = true;
        ui_pending_opacity_value_ = view.config.background_opacity;
    }
    const bool flush_pending_opacity =
        (!dragging_opacity_now && (opacity_changed || stopped_dragging_opacity || ui_pending_opacity_commit_)) ||
        (!panel_.IsOpen() && ui_pending_opacity_commit_);
    const bool non_opacity_cfg_changed =
        (scale != view.config.ui_scale) ||
        (prev_fade != view.config.disable_camera_fade) ||
        (prev_hide_uid != view.config.hide_uid) ||
        (prev_mat_only != view.config.material_mods_only) ||
        (prev_sync_ui != view.config.sync_ui_preview_with_world) ||
        (prev_badges != view.config.show_entity_badges) ||
        (prev_hdr_quick != view.config.show_header_quick_controls) ||
        (prev_footer != view.config.show_footer_bar) ||
        (prev_auto_tr != view.config.auto_translate_mod_labels) ||
        (prev_auto_reload != view.config.auto_hot_reload) ||
        (prev_hk_policy != view.config.hotkey_conflict_policy) ||
        (prev_lang != view.config.language);
    // While dragging panel opacity slider, defer writing config_.background_opacity until release or panel close so
    // drag frames NEVER acquire runtime_mutex_ (0 GameThread contention!).
    const bool sync_cfg_now = non_opacity_cfg_changed || flush_pending_opacity;

    bool has_save_panel_mem = false;
    for (const auto& ev : frame_events) {
        if (ev.kind == UiPanelEvent::Kind::SavePanelMemory) {
            has_save_panel_mem = true;
            break;
        }
    }

    // Lock-free generation check: regular slider drags NEVER acquire runtime_mutex_ on the UI thread!
    if ((sync_cfg_now || !frame_events.empty()) && snap->state.Generation() != store_.Generation()) {
        BumpUiRevision();
        win32_input_.RequestGameThreadPump();
        overlay_window_.Wake();
        return;
    }

    if (sync_cfg_now || has_save_panel_mem) {
        std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
        if (snap->state.Generation() != store_.Generation()) {
            PublishPanelSnapshotLocked();
            BumpUiRevision();
            overlay_window_.Wake();
            return;
        }
        if (scale != view.config.ui_scale) config_.ui_scale = view.config.ui_scale;
        if (flush_pending_opacity) {
            config_.background_opacity = view.config.background_opacity;
            ui_pending_opacity_commit_ = false;
            MarkConfigDirty(250u);
        }
        if (prev_fade != view.config.disable_camera_fade) config_.disable_camera_fade = view.config.disable_camera_fade;
        if (prev_hide_uid != view.config.hide_uid) config_.hide_uid = view.config.hide_uid;
        if (prev_mat_only != view.config.material_mods_only) config_.material_mods_only = view.config.material_mods_only;
        if (prev_sync_ui != view.config.sync_ui_preview_with_world) {
            config_.sync_ui_preview_with_world = view.config.sync_ui_preview_with_world;
        }
        if (prev_badges != view.config.show_entity_badges) config_.show_entity_badges = view.config.show_entity_badges;
        if (prev_hdr_quick != view.config.show_header_quick_controls) {
            config_.show_header_quick_controls = view.config.show_header_quick_controls;
        }
        if (prev_footer != view.config.show_footer_bar) config_.show_footer_bar = view.config.show_footer_bar;
        if (prev_auto_tr != view.config.auto_translate_mod_labels) {
            config_.auto_translate_mod_labels = view.config.auto_translate_mod_labels;
        }
        if (prev_auto_reload != view.config.auto_hot_reload) config_.auto_hot_reload = view.config.auto_hot_reload;
        if (prev_hk_policy != view.config.hotkey_conflict_policy) {
            config_.hotkey_conflict_policy = view.config.hotkey_conflict_policy;
        }
        if (prev_lang != view.config.language) {
            config_.language = view.config.language;
        }
        if (has_save_panel_mem) {
            auto mem = store_.PanelMemory();
            panel_.CapturePanelMemory(mem);
            store_.SetPanelMemory(mem);
        }
    }
    if (!frame_events.empty()) {
        {
            std::lock_guard<std::mutex> ev_lk(event_mutex_);
            for (auto& e : frame_events) pending_ui_events_.push_back(std::move(e));
        }
        BumpUiRevision();
        win32_input_.RequestGameThreadPump();
    } else if (sync_cfg_now) {
        BumpUiRevision();
        win32_input_.RequestGameThreadPump();
    }
}

void SpfRuntimeHost::SetPanelOpenFromUi(bool open) {
    panel_.SetOpen(open);
    input_router_.SetPanelOpen(open || ui_orchestrator_.IsShellOpen());
    BumpUiRevision();
    overlay_window_.Wake();
    SpfLogger::Instance().Log(LogLevel::Info, "UI", "Layered panel visibility set: open=%d", open ? 1 : 0);
}

bool SpfRuntimeHost::EnqueueRawKeyEvent(
    uint32_t vk, bool pressed, uint8_t modifiers, bool* queued, bool from_overlay) {
    if (queued) *queued = false;
    if (!initialized_.load(std::memory_order_acquire) || vk == 0 || vk >= 256) return false;
    // ZERO runtime_mutex_ acquisition inside Win32 SubclassWndProc / OverlayWndProc!
    // Uses only the tiny leaf event_mutex_ so UE PumpMessages NEVER blocks on WorkerThread/GameThread work.
    bool reserved = false;
    bool swallow = false;
    {
        std::lock_guard<std::mutex> ev_lk(event_mutex_);
        const auto& fg = fast_global_keys_;
        const KeyBindingSpec cur{vk, modifiers, {}};
        const bool is_force_asi = fg.force_asi_panel_key.IsBound() && cur == fg.force_asi_panel_key;
        const bool is_toggle = SpfInputRouter::OverlapsGlobalShortcut(cur, fg.toggle_panel_key);
        const bool is_pause = SpfInputRouter::OverlapsGlobalShortcut(cur, fg.toggle_global_pause_key);
        const bool is_reload = SpfInputRouter::OverlapsGlobalShortcut(cur, fg.reload_controls_key);
        reserved = is_force_asi || is_toggle || is_pause || is_reload;
        swallow = is_force_asi || is_toggle || is_pause || (is_reload && fg.swallow_reload_key);
        const bool watched_mod_vk = (watched_vks_[vk].load(std::memory_order_relaxed) != 0);
        // Keep the matching key-up even if modifiers changed or the binding was edited while held.
        if (!reserved && !watched_mod_vk &&
            !(vk == VK_ESCAPE && panel_.IsOpen()) && (pressed || !queued_key_down_[vk])) {
            return false;
        }
        queued_key_down_[vk] = pressed;
        queued_key_down_fast_[vk].store(pressed ? 1u : 0u, std::memory_order_relaxed);
        pending_raw_keys_.push_back({vk, pressed, modifiers, from_overlay});
    }
    if (queued) *queued = true;
    if (pressed && reserved) {
        SpfLogger::Instance().Log(
            LogLevel::Info, "INPUT",
            "Global hotkey pressed: vk=0x%02X mods=0x%02X (swallow=%d)",
            vk, modifiers, swallow ? 1 : 0);
    }
    return swallow;
}

void SpfRuntimeHost::OnGameThreadTick(const ExprEvalContext& env_ctx) {
    const auto tick_t0 = std::chrono::steady_clock::now();
    const uint64_t now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(tick_t0.time_since_epoch()).count());

    std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
    const auto lock_acquired = std::chrono::steady_clock::now();
    ue_runtime_.ResetTickPerfBreakdown();
    ue_bridge_.ResetSlowAssetRecord();
    uint64_t bind_us = 0, calibration_us = 0;
    auto elapsed_us = [](auto start) {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start).count());
    };
    bool calibrated_this_tick = false;
    auto calibrate = [&](bool deferred) {
        if (calibrated_this_tick) {
            if (ue_vtable_hooker_.HasPendingNativeDetourCalibration()) SchedulePostBindVerify(32u, 1);
            return;
        }
        calibrated_this_tick = true;
        const auto started = std::chrono::steady_clock::now();
        if (deferred) ue_vtable_hooker_.TryLateCalibrateDeferredHooks(ue_bridge_, &live_bridge_ctx_);
        else ue_vtable_hooker_.TryLateCalibrateNativeShowHooks(ue_bridge_, &live_bridge_ctx_);
        calibration_us += elapsed_us(started);
    };
    bool full_panel_dirty = (published_panel_revision_ != UiRevision());
    if (pending_deferred_bridge_activation_) {
        pending_deferred_bridge_activation_ = false;
        ActivateVerifiedBridge(pending_bridge_report_);
        full_panel_dirty = true;
    }
    if (deferred_reload_ready_.exchange(false, std::memory_order_acq_rel)) {
        CommitStagedReloadOnGameThreadLocked();
        full_panel_dirty = true;
    }
    if (bg_pak_scan_ready_.exchange(false, std::memory_order_acq_rel)) {
        std::vector<DiscoveredPakArchiveInfo> results;
        {
            std::lock_guard<std::mutex> io_lk(bg_io_mu_);
            results = std::move(staged_pak_scan_results_);
            staged_pak_scan_results_.clear();
        }
        ApplyDiscoveredThirdPartyPaksLocked(results);
        BumpUiRevision();
        if (panel_.IsOpen()) {
            PublishPanelSnapshotLocked(false);
            overlay_window_.Wake();
        }
    }

    bool did_initial_bind = false;
    ExprEvalContext live_env = env_ctx;
    if (ue_bridge_.IsReady()) {
        // Drain any child attachment destructions / PPABP restores deferred from inside OnRegister/SetSkinnedAssetAndUpdate.
        ue_runtime_.DrainDeferredLifecycleCleanups();
        live_env.game_in_cutscene = live_env.game_in_cutscene || ue_bridge_.IsInCutsceneCached();

        // Drain deferred map-transition & cutscene context work OUTSIDE UE's ClientRestart/SetViewTarget hooks!
        const bool did_deferred_map = pending_map_transition_.exchange(false, std::memory_order_acq_rel);
        if (did_deferred_map) {
            ue_bridge_.PurgeStaleCaches();
            last_periodic_purge_ms_ = now_ms;
            last_antifade_reassert_ms_ = 0;
            last_hide_uid_reassert_ms_ = 0;
            ue_runtime_.ApplyCameraAntiFade(config_.disable_camera_fade && !store_.IsGlobalPaused(), true);
            ue_runtime_.ApplyHideUid(config_.hide_uid, true);
            // Catch late-spawning SPGameSystems & PlayerPawn components after map load even when no character mods are bound.
            if (config_.disable_camera_fade && !store_.IsGlobalPaused()) {
                pending_reassert_antifade_uid_.store(true, std::memory_order_release);
                SchedulePostBindVerify(500u, 2);
            }
            ui_orchestrator_.OnMapTransition(store_, config_, ue_runtime_.CollectEntityCounts(), live_env);
        }
        if (pending_cutscene_resync_.exchange(false, std::memory_order_acq_rel)) {
            const bool new_cut = pending_cutscene_val_.load(std::memory_order_acquire);
            if (new_cut != prev_in_cutscene_) {
                prev_in_cutscene_ = new_cut;
                live_env.game_in_cutscene = new_cut;
                ue_runtime_.ResyncAllComponents(store_, live_env, true);
                if (!new_cut && !did_deferred_map) {
                    ReassertCameraAntiFadeIfEnabled(true);
                    ReassertHideUidIfEnabled(false, true);
                }
                if (ui_orchestrator_.HasAnyActiveOverlay()) {
                    ui_orchestrator_.TickDynamicVisibility(store_, live_env);
                }
                BumpUiRevision();
                if (panel_.IsOpen()) overlay_window_.Wake();
                SpfLogger::Instance().Log(
                    LogLevel::Info, "UE54",
                    "Event-driven cutscene state changed: in_cutscene=%d (resynced %zu components)",
                    new_cut ? 1 : 0, ue_runtime_.RegisteredComponentCount());
            }
        }
        // Advance time-sliced Hide UID GUObjectArray sweep smoothly (<= 500us/tick -> ZERO map-load frame drops!)
        if (!did_deferred_map && config_.hide_uid && ue_bridge_.HasPendingHideUidSweep()) {
            ue_runtime_.ReassertHideUid(false);
        }
        // Periodic lightweight open-world cache hygiene (every 90s when cache entries grow without map changes)
        if (last_periodic_purge_ms_ == 0) {
            last_periodic_purge_ms_ = now_ms;
        } else if (now_ms >= last_periodic_purge_ms_ + 90000u) {
            last_periodic_purge_ms_ = now_ms;
            if (ue_bridge_.TrackedCacheEntryCount() > 512u) {
                ue_bridge_.PurgeStaleCaches(false);
            }
        }

        // Lifecycle callbacks bind synchronously. Startup, reload and missed events
        // use a bounded pass driven by the worker only until the cursor catches up.
        if (initial_bind_pending_.exchange(false, std::memory_order_acq_rel)) {
            did_initial_bind = true;
            if (publish_on_bind_) {
                publish_on_bind_ = false;
                ue_runtime_.ResyncAllComponents(store_, live_env);
                ui_orchestrator_.OnGenerationPublished(store_, config_, ue_runtime_.CollectEntityCounts(), live_env);
            }
            // Query live PC & PlayerPawn BEFORE AntiFade so PC->GameSystemManager, PC->Outer UWorld fallback,
            // and PlayerPawn DitherByCameraOption are immediately available on Frame 0!
            bool in_cutscene = false;
            void* player_pawn = nullptr;
            ue_bridge_.QueryLiveGameContext(in_cutscene, player_pawn, true);
            prev_in_cutscene_ = in_cutscene;
            live_env.game_in_cutscene = live_env.game_in_cutscene || in_cutscene;
            const auto bind_start = std::chrono::steady_clock::now();
            const size_t bound = ue_vtable_hooker_.RunInitialMeshBindOnce(
                ue_bridge_, discovered_cdos_, ue_runtime_, store_, live_env, now_ms);
            bind_us = elapsed_us(bind_start);
            ue_runtime_.ApplyCameraAntiFade(config_.disable_camera_fade && !store_.IsGlobalPaused());
            ue_runtime_.ApplyHideUid(config_.hide_uid, true);
            const bool need_phys_retry = ue_runtime_.HasPendingPhysicsRetry();
            if (bound > 0 || need_phys_retry || ue_vtable_hooker_.TrackedLiveComponentCount() > 0) {
                calibrate(false);
                if (ue_vtable_hooker_.HasPendingNativeDetourCalibration() || need_phys_retry) {
                    SchedulePostBindVerify(need_phys_retry ? 50u : 250u, need_phys_retry ? 3 : 1);
                }
                BumpUiRevision();
                if (panel_.IsOpen()) overlay_window_.Wake();
            }
        } else if (now_ms >= next_discovery_ms_ &&
                   (ue_vtable_hooker_.HasPendingDiscovery() || !ue_vtable_hooker_.HasFullLifecycleHooks())) {
            const bool continuing = ue_vtable_hooker_.HasPendingDiscovery();
            bool in_cutscene = false;
            void* player_pawn = nullptr;
            ue_bridge_.QueryLiveGameContext(in_cutscene, player_pawn);
            const bool map_changed = ue_bridge_.ConsumeMapContextChanged();
            if (ue_bridge_.ConsumePlayerPawnChanged()) {
                ue_vtable_hooker_.RefreshPlayerPawnOwnership(ue_bridge_, ue_runtime_);
                pending_reassert_antifade_uid_.store(true, std::memory_order_release);
                SchedulePostBindVerify(150u, 1);
            }
            live_env.game_in_cutscene = live_env.game_in_cutscene || in_cutscene;
            if (map_changed) {
                ue_bridge_.PurgeStaleCaches();
                last_antifade_reassert_ms_ = 0;
                last_hide_uid_reassert_ms_ = 0;
                ue_runtime_.ApplyCameraAntiFade(config_.disable_camera_fade && !store_.IsGlobalPaused(), true);
                ue_runtime_.ApplyHideUid(config_.hide_uid, true);
                if (config_.disable_camera_fade && !store_.IsGlobalPaused()) {
                    pending_reassert_antifade_uid_.store(true, std::memory_order_release);
                    SchedulePostBindVerify(500u, 2);
                }
                ui_orchestrator_.OnMapTransition(store_, config_, ue_runtime_.CollectEntityCounts(), live_env);
            }
            if (live_env.game_in_cutscene != prev_in_cutscene_) {
                prev_in_cutscene_ = live_env.game_in_cutscene;
                ue_runtime_.ResyncAllComponents(store_, live_env);
                if (!live_env.game_in_cutscene) {
                    ReassertCameraAntiFadeIfEnabled(true);
                    ReassertHideUidIfEnabled(false, true);
                }
            }
            const size_t prev_tracked = ue_vtable_hooker_.TrackedLiveComponentCount();
            // Calibrate before scanning so a lifecycle upgrade requests one bounded
            // catch-up pass instead of performing two scans in the same event.
            bool upgraded = false;
            if (!continuing || map_changed) {
                const bool was_full = ue_vtable_hooker_.HasFullLifecycleHooks();
                calibrate(true);
                upgraded = !was_full && ue_vtable_hooker_.HasFullLifecycleHooks();
            }
            const auto bind_start = std::chrono::steady_clock::now();
            const size_t bound = ue_vtable_hooker_.TickLiveComponentDiscovery(
                ue_bridge_, discovered_cdos_, ue_runtime_, store_, live_env,
                map_changed || upgraded, now_ms);
            bind_us = elapsed_us(bind_start);
            if (!ue_vtable_hooker_.HasPendingDiscovery()) {
                if (!ue_vtable_hooker_.HasNativeShowMaterialSectionHook()) {
                    ue_runtime_.VerifyAndHealSectionVisibility(store_, live_env, now_ms);
                }
                if (ue_runtime_.HasPendingPhysicsRetry()) {
                    SchedulePostBindVerify(150u, 2);
                }
            }
            if (bound > 0 || ue_vtable_hooker_.TrackedLiveComponentCount() != prev_tracked) {
                if (bound > 0) {
                    pending_reassert_antifade_uid_.store(true, std::memory_order_release);
                    SchedulePostBindVerify(150u, ue_vtable_hooker_.HasNativeShowMaterialSectionHook() ? 1 : 2);
                }
                BumpUiRevision();
                if (panel_.IsOpen()) overlay_window_.Wake();
            }
        } else if (!post_bind_verify_ready_.load(std::memory_order_acquire) &&
                   ue_vtable_hooker_.HasFullLifecycleHooks() && !ue_vtable_hooker_.HasScriptStepHook()) {
            calibrate(true);
        }
        // When OnRegister is already hooked on all mesh vtables (only SetSkinnedAssetAndUpdate awaits
        // demand-decrypted pages on title/login screen), back off fallback discovery from 250ms to 1500ms (6x less load!).
        const uint32_t interval = ue_vtable_hooker_.HasPendingDiscovery() ? 16u :
                                  (ue_vtable_hooker_.HasFullLifecycleHooks()
                                       ? 0u
                                       : (ue_vtable_hooker_.LifecycleHookedVTableCount() > 0 ? 1500u : 500u));
        if (did_initial_bind || now_ms >= next_discovery_ms_) next_discovery_ms_ = now_ms + interval;
        if (discovery_interval_ms_.load(std::memory_order_relaxed) != interval) {
            discovery_interval_ms_.store(interval, std::memory_order_release);
            WakeWorker();
        }

        if (post_bind_verify_ready_.exchange(false, std::memory_order_acq_rel)) {
            ue_vtable_hooker_.PruneDeadTrackedComponents(ue_bridge_, ue_runtime_);
            calibrate(false);
            const bool bypass_uid_throttle = uid_post_bind_bypass_throttle_.exchange(false, std::memory_order_acq_rel);
            const bool want_reassert = pending_reassert_antifade_uid_.exchange(false, std::memory_order_acq_rel);
            if (want_reassert) {
                ReassertCameraAntiFadeIfEnabled(false);
                // Keep subsequent shots of a multi-shot map-transition verify armed for late-spawning SPGameSystems!
                if (post_bind_verify_remaining_.load(std::memory_order_acquire) > 0) {
                    pending_reassert_antifade_uid_.store(true, std::memory_order_release);
                }
            }
            ReassertHideUidIfEnabled(false, bypass_uid_throttle);
            // Skip managed section polling completely once native C++ ShowMaterialSection detour is active!
            if (!ue_vtable_hooker_.HasNativeShowMaterialSectionHook()) {
                ue_runtime_.VerifyAndHealSectionVisibility(store_, live_env, now_ms);
            }
            if ((store_.HasPhysicsRules() || ue_runtime_.HasPendingPhysicsRetry()) && ue_runtime_.VerifyAndHealLatePhysics(store_, live_env) > 0) {
                BumpUiRevision();
                if (panel_.IsOpen()) overlay_window_.Wake();
            }
        }
    }

    const uint64_t discovery_us = elapsed_us(lock_acquired);
    const auto anim_start = std::chrono::steady_clock::now();
    const auto* bound_mods_ptr = ue_bridge_.IsReady() ? &ue_runtime_.BoundModIdsFast() : nullptr;
    const bool has_bound_pointer = ue_runtime_.HasBoundPointerConsumer(store_);
    const bool has_curve_anim = store_.AnyActiveCurveAnimation(bound_mods_ptr, &live_env);
    const bool has_active_springs = store_.AnyActiveSpringOrInteract(bound_mods_ptr);
    const bool has_transitions = ue_runtime_.Transitions().ActiveCount() > 0;
    win32_input_.SetPointerTrackingEnabled(has_bound_pointer);
    win32_input_.SetPointerCursorRequirement(
        ue_runtime_.AllBoundPointersRequireCursor(store_), ue_runtime_.IsPointerDragging());

    std::vector<RuntimeCommand> frame_cmds;
    const bool release_pointer = ue_runtime_.NeedsPointerRelease() || (ue_runtime_.IsPointerDragging() && !live_env.mouse);
    if (release_pointer) {
        ue_runtime_.TickPointerInteracts({}, false, store_, live_env, frame_cmds);
        win32_input_.SetPointerCaptureMask(0u);
        win32_input_.SetPointerTrackingEnabled(ue_runtime_.HasBoundPointerConsumer(store_));
        win32_input_.SetPointerCursorRequirement(
            ue_runtime_.AllBoundPointersRequireCursor(store_), ue_runtime_.IsPointerDragging());
    }
    if (live_env.game_dt > 0.0) {
        if (!release_pointer && has_bound_pointer && live_env.mouse != nullptr) {
            const bool allow_cap = input_router_.IsWindowFocused() && !panel_.IsOpen() &&
                                   !ui_orchestrator_.IsShellOpen() && !store_.IsGlobalPaused();
            const uint8_t cap_mask = ue_runtime_.TickPointerInteracts(*live_env.mouse, allow_cap, store_, live_env, frame_cmds);
            win32_input_.SetPointerCaptureMask(cap_mask);
            win32_input_.SetPointerCursorRequirement(
                ue_runtime_.AllBoundPointersRequireCursor(store_), ue_runtime_.IsPointerDragging());
        } else if (!has_bound_pointer) {
            win32_input_.SetPointerCaptureMask(0u);
        }
        if (has_curve_anim) {
            store_.StepCurveAnimations(live_env.game_dt, live_env, frame_cmds);
        }
        if (has_active_springs || ue_runtime_.IsPointerDragging()) {
            store_.StepSpringsAndInteracts(live_env.game_dt, live_env, &frame_cmds);
        }
        if (has_transitions) {
            ue_runtime_.StepFrame(live_env.game_dt);
        }
        if (!store_.IsGlobalPaused() && ue_runtime_.HasActiveNiagaraGroundTraces()) {
            ue_runtime_.StepNiagaraGroundTraces(live_env.game_dt);
        }
    }
    if (!store_.IsGlobalPaused() && store_.HasActiveContinuousMpcOverrides(live_env)) {
        ue_runtime_.SyncMpcOverrides(store_, live_env, true);
    }
    input_router_.ConsumeFocusLostHoldReleases(store_, frame_cmds);
    if (!frame_cmds.empty()) {
        bool has_meta_cmds = false;
        for (const auto& cmd : frame_cmds) {
            if (cmd.kind == RuntimeCommand::Kind::ToggleUiWidget ||
                cmd.kind == RuntimeCommand::Kind::PlayAnim ||
                cmd.kind == RuntimeCommand::Kind::PauseAnim ||
                cmd.kind == RuntimeCommand::Kind::StopAnim) {
                has_meta_cmds = true;
                break;
            }
        }
        if (!has_meta_cmds) {
            ue_runtime_.ApplyCommands(frame_cmds, store_, live_env, true);
        } else {
            std::vector<RuntimeCommand> apply_frame_cmds = frame_cmds;
            for (const auto& cmd : frame_cmds) {
                if (cmd.kind == RuntimeCommand::Kind::ToggleUiWidget) {
                    ui_orchestrator_.ToggleOverlay(cmd.mod_id, cmd.target_id, store_, live_env);
                } else if (cmd.kind == RuntimeCommand::Kind::PlayAnim) {
                    store_.SetAnimationPlaying(cmd.mod_id, cmd.target_id, true, false, &apply_frame_cmds, cmd.source);
                } else if (cmd.kind == RuntimeCommand::Kind::PauseAnim) {
                    store_.SetAnimationPlaying(cmd.mod_id, cmd.target_id, false, false, &apply_frame_cmds, cmd.source);
                } else if (cmd.kind == RuntimeCommand::Kind::StopAnim) {
                    store_.SetAnimationPlaying(cmd.mod_id, cmd.target_id, false, true, &apply_frame_cmds, cmd.source);
                }
            }
            ue_runtime_.ApplyCommands(apply_frame_cmds, store_, live_env, true);
        }
    }
    if (ui_orchestrator_.HasAnyActiveOverlay()) {
        ui_orchestrator_.TickDynamicVisibility(store_, live_env);
    }

    // Only keep worker awake at 60Hz for curves/dissolves/springs/drag/continuous MPC,
    // or at low-rate 20Hz (50ms) when ONLY Niagara ground-trace attachments are active (0Hz INFINITE sleep when idle!).
    RefreshRuntimeWakeAndPointerStateLocked();

    const uint64_t anim_us = elapsed_us(anim_start);

    std::vector<QueuedRawKeyEvent> raw_keys;
    std::vector<UiPanelEvent> events;
    {
        std::lock_guard<std::mutex> ev_lk(event_mutex_);
        raw_keys.swap(pending_raw_keys_);
        events.swap(pending_ui_events_);
    }

    const auto key_start = std::chrono::steady_clock::now();
    for (const auto& rk : raw_keys) {
        OnRawKeyEvent(rk.vk, rk.pressed, rk.modifiers, live_env, rk.from_overlay);
    }
    const uint64_t key_us = elapsed_us(key_start);

    const auto events_start = std::chrono::steady_clock::now();
    auto record_perf_sample = [&]() {
        const uint64_t total_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - tick_t0).count());
        perf_stats_.event_ticks.fetch_add(1, std::memory_order_relaxed);
        perf_stats_.last_tick_us.store(total_us, std::memory_order_relaxed);
        perf_stats_.total_tick_us.fetch_add(total_us, std::memory_order_relaxed);
        uint64_t prev_max = perf_stats_.max_tick_us.load(std::memory_order_relaxed);
        while (total_us > prev_max &&
               !perf_stats_.max_tick_us.compare_exchange_weak(prev_max, total_us, std::memory_order_relaxed)) {}

        // Pure event-driven spike alert (ZERO periodic log spam!): warn ONLY on unexpected >= 3ms stalls,
        // including exact sub-phase breakdown, visible/hidden pooled component counts, and cold asset loads!
        if (total_us >= 3000u &&
            (perf_stats_.last_spike_log_ms == 0 || (now_ms - perf_stats_.last_spike_log_ms) >= 5000u)) {
            perf_stats_.last_spike_log_ms = now_ms;
            const auto& tp = ue_runtime_.TickPerfBreakdown();
            size_t vis_c = 0, hid_c = 0, npause_c = 0;
            ue_runtime_.CollectComponentVisibilitySummary(vis_c, hid_c, npause_c);
            std::string slow_asset;
            uint64_t slow_asset_us = 0;
            ue_bridge_.ConsumeSlowAssetRecord(slow_asset, slow_asset_us);
            SpfLogger::Instance().Log(
                LogLevel::Warn, "PERF",
                "Slow GameThread event: %lluus (lock_wait=%lluus discovery=%lluus bind=%lluus calibrate=%lluus anim=%lluus key=%lluus ui=%lluus | sub: morph=%lluus animvar=%lluus mat=%lluus att=%lluus trace=%lluus sec=%lluus phys=%lluus hskip=%u | comps: vis=%zu hid=%zu npause=%zu | slow_asset=%s:%lluus | initial=%d catch_up=%d gobjects=%d)",
                static_cast<unsigned long long>(total_us),
                static_cast<unsigned long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                    lock_acquired - tick_t0).count()),
                static_cast<unsigned long long>(discovery_us), static_cast<unsigned long long>(bind_us),
                static_cast<unsigned long long>(calibration_us), static_cast<unsigned long long>(anim_us),
                static_cast<unsigned long long>(key_us), static_cast<unsigned long long>(elapsed_us(events_start)),
                static_cast<unsigned long long>(tp.morph_us), static_cast<unsigned long long>(tp.anim_var_us),
                static_cast<unsigned long long>(tp.material_us), static_cast<unsigned long long>(tp.attach_us),
                static_cast<unsigned long long>(tp.trace_us), static_cast<unsigned long long>(tp.section_us),
                static_cast<unsigned long long>(tp.physics_us), tp.hidden_skips,
                vis_c, hid_c, npause_c,
                slow_asset.empty() ? "none" : slow_asset.c_str(),
                static_cast<unsigned long long>(slow_asset_us),
                did_initial_bind ? 1 : 0, ue_vtable_hooker_.HasPendingDiscovery() ? 1 : 0,
                ue_bridge_.IsReady() ? ue_bridge_.CurrentGObjectsCount() : 0);
        }
    };

    // Throttle continuous animation/spring UI refreshes to 4Hz (250ms) so an open panel NEVER triggers a
    // 60Hz CPU WARP software rasterization + snapshot publish storm during looping curves or spring settles!
    if (!frame_cmds.empty() && panel_.IsOpen() &&
        (last_anim_ui_refresh_ms_ == 0 || now_ms >= last_anim_ui_refresh_ms_ + 250u)) {
        last_anim_ui_refresh_ms_ = now_ms;
        BumpUiRevision();
    }
    if (events.empty()) {
        if (panel_.IsOpen()) {
            uint64_t pub_rev = 0;
            {
                std::lock_guard<std::mutex> slk(panel_snapshot_mu_);
                pub_rev = published_panel_revision_;
            }
            if (pub_rev != UiRevision()) {
                PublishPanelSnapshotLocked(false);
                overlay_window_.Wake();
            }
        }
        record_perf_sample();
        return;
    }

    // Track highest drained UI event sequence BEFORE coalescing so optimistic sliders reconcile race-free!
    for (const auto& ev : events) {
        if (ev.sequence > acked_ui_event_seq_) {
            acked_ui_event_seq_ = ev.sequence;
        }
    }

    // Coalesce repeated slider drag events queued between GameThread ticks (keeps ONLY the latest value per target,
    // eliminating redundant UE material/morph writes & preventing 1.0 -> 0.98 -> 1.0 -> 0.92 translucent swap churn!).
    if (events.size() > 1u) {
        std::vector<UiPanelEvent> coalesced;
        coalesced.reserve(events.size());
        auto is_slider_ev = [](UiPanelEvent::Kind k) {
            return k == UiPanelEvent::Kind::SetParameterValue ||
                   k == UiPanelEvent::Kind::SetLiveMaterialSlotOpacity ||
                   k == UiPanelEvent::Kind::SetLiveMaterialSlotScalar ||
                   k == UiPanelEvent::Kind::SetLiveMaterialSlotVector;
        };
        auto same_slider_target = [](const UiPanelEvent& a, const UiPanelEvent& b) {
            if (a.kind != b.kind || a.index != b.index) return false;
            if (a.kind == UiPanelEvent::Kind::SetParameterValue) {
                return a.mod_id == b.mod_id;
            }
            return a.comp_handle == b.comp_handle && a.binding_id == b.binding_id && a.mod_id == b.mod_id;
        };
        for (auto& ev : events) {
            if (is_slider_ev(ev.kind)) {
                bool merged = false;
                for (size_t ri = coalesced.size(); ri > 0u; --ri) {
                    auto& prev = coalesced[ri - 1u];
                    if (!is_slider_ev(prev.kind)) break; // Preserve exact causal order across non-slider clicks/resets!
                    if (same_slider_target(prev, ev)) {
                        prev = std::move(ev);
                        merged = true;
                        break;
                    }
                }
                if (!merged) coalesced.push_back(std::move(ev));
            } else {
                coalesced.push_back(std::move(ev));
            }
        }
        events.swap(coalesced);
    }

    std::vector<RuntimeCommand> cmds;
    bool state_changed = false;
    bool mat_inspector_mutated = false;
    bool need_physics_diag_refresh = false;

    // Sliders and whole-outfit edits emit multiple slots for one mesh in the same frame.
    UeComponentHandle last_comp = 0;
    std::string_view last_asset;
    bool last_sync = false;
    std::vector<UeComponentHandle> cached_targets;
    auto edit_targets = [&](UeComponentHandle comp, std::string_view asset, bool sync)
        -> const std::vector<UeComponentHandle>& {
        if (!last_comp || last_comp != comp || last_asset != asset || last_sync != sync) {
            cached_targets = ResolveMaterialEditTargets(comp, asset, sync);
            last_comp = comp;
            last_asset = asset;
            last_sync = sync;
        }
        return cached_targets;
    };
    for (const auto& ev : events) {
        switch (ev.kind) {
            case UiPanelEvent::Kind::CycleToggleGroup:
                state_changed |= store_.CycleToggleGroup(ev.mod_id, ev.index, EventSource::Panel, live_env, cmds);
                SpfLogger::Instance().Log(LogLevel::Info, "UI", "Panel CycleToggleGroup mod=%s grp=%d", ev.mod_id.c_str(), ev.index);
                break;
            case UiPanelEvent::Kind::SetToggleGroupState:
                state_changed |= store_.SetToggleGroupState(ev.mod_id, ev.index, ev.sub_index, EventSource::Panel, live_env, cmds);
                SpfLogger::Instance().Log(LogLevel::Info, "UI", "Panel SetToggleGroupState mod=%s grp=%d state=%d", ev.mod_id.c_str(), ev.index, ev.sub_index);
                break;
            case UiPanelEvent::Kind::SetParameterValue:
                state_changed |= store_.SetParameterValue(ev.mod_id, ev.index, ev.value, EventSource::Panel, live_env, cmds);
                break;
            case UiPanelEvent::Kind::ExecuteAction:
                state_changed |= store_.ExecuteAction(ev.mod_id, ev.index, EventSource::Panel, live_env, cmds);
                SpfLogger::Instance().Log(LogLevel::Info, "UI", "Panel ExecuteAction mod=%s act=%d cmds=%zu", ev.mod_id.c_str(), ev.index, cmds.size());
                break;
            case UiPanelEvent::Kind::PlayAnim:
                if (const auto* p = store_.FindProgram(ev.mod_id)) {
                    if (ev.index >= 0 && ev.index < static_cast<int>(p->animations.size())) {
                        const auto& an = p->animations[static_cast<size_t>(ev.index)];
                        cmds.push_back({RuntimeCommand::Kind::PlayAnim, ev.mod_id,
                                        an.id, 0.0, EventSource::Panel});
                        SpfLogger::Instance().Log(LogLevel::Info, "UI", "Panel PlayAnim mod=%s anim=%s", ev.mod_id.c_str(), an.id.c_str());
                    }
                }
                break;
            case UiPanelEvent::Kind::StopAnim:
                if (const auto* p = store_.FindProgram(ev.mod_id)) {
                    if (ev.index >= 0 && ev.index < static_cast<int>(p->animations.size())) {
                        const auto& an = p->animations[static_cast<size_t>(ev.index)];
                        cmds.push_back({RuntimeCommand::Kind::StopAnim, ev.mod_id,
                                        an.id, 0.0, EventSource::Panel});
                        SpfLogger::Instance().Log(LogLevel::Info, "UI", "Panel StopAnim mod=%s anim=%s", ev.mod_id.c_str(), an.id.c_str());
                    }
                }
                break;
            case UiPanelEvent::Kind::ResetMod:
                state_changed |= store_.ResetModToDefaults(ev.mod_id, EventSource::Panel, live_env, cmds);
                SpfLogger::Instance().Log(LogLevel::Info, "UI", "Panel ResetMod mod=%s", ev.mod_id.c_str());
                break;
            case UiPanelEvent::Kind::ReloadControls:
                if (worker_loop_active_.load(std::memory_order_acquire) && overlay_window_.IsRunning()) {
                    ScheduleDeferredReload(10u);
                } else {
                    ReloadAllMods();
                }
                break;
            case UiPanelEvent::Kind::ToggleGlobalPause:
                store_.SetGlobalPaused(!store_.IsGlobalPaused());
                if (store_.IsGlobalPaused() && input_router_.HasAnyActiveHold()) {
                    std::vector<RuntimeCommand> dropped_holds;
                    input_router_.ReleaseAllHoldAnimations(store_, dropped_holds);
                }
                ue_vtable_hooker_.RebuildModTargetWhitelist(store_, ue_runtime_);
                ue_runtime_.ResyncAllComponents(store_, live_env);
                last_antifade_reassert_ms_ = 0;
                ue_runtime_.ApplyCameraAntiFade(config_.disable_camera_fade && !store_.IsGlobalPaused(), true);
                if (!store_.IsGlobalPaused() && !config_.disable_camera_fade && store_.HasMpcOverrides()) {
                    ue_runtime_.SyncMpcOverrides(store_, live_env, false);
                }
                ui_orchestrator_.OnGlobalPauseChanged(store_.IsGlobalPaused(), store_, live_env);
                RefreshRuntimeWakeAndPointerStateLocked();
                break;
            case UiPanelEvent::Kind::SetKeyOverride:
                state_changed |= store_.SetKeyOverride(ev.mod_id, ev.binding_id, ev.new_key);
                RebuildWatchedVkTable();
                break;
            case UiPanelEvent::Kind::SaveGlobalConfig: {
                const bool prev_mat_mods_only = ue_runtime_.MaterialModsOnly();
                const bool prev_sync_ui = ue_runtime_.Config().sync_ui_preview_with_world;
                const bool prev_disable_fade = ue_runtime_.Config().disable_camera_fade;
                const bool prev_hide_uid = ue_runtime_.Config().hide_uid;
                const std::string prev_lang_code = ResolveEffectiveLanguageCode(ue_runtime_.Config().language);
                // Offload atomic MoveFileExW(WRITE_THROUGH) disk flush to WorkerThread (0ms GameThread disk stall!)
                MarkConfigDirty(250u);
                auto_hot_reload_cached_.store(config_.auto_hot_reload, std::memory_order_release);
                if (prev_lang_code != ResolveEffectiveLanguageCode(config_.language)) {
                    mat_inspector_snap_.status_msg.clear();
                    third_party_pak_snap_.status_msg.clear();
                    cached_materials_snap_.reset();
                    cached_third_party_snap_.reset();
                }
                SpfLogger::Instance().SetLevel(ParseLogLevel(config_.log_level));
                input_router_.SetGlobalConfig(config_);
                ue_runtime_.SetGlobalConfig(config_);
                ue_vtable_hooker_.RebuildModTargetWhitelist(store_, ue_runtime_);
                if (prev_mat_mods_only != config_.material_mods_only) {
                    if (!config_.material_mods_only && store_.HasGlobalMaterialRules()) {
                        ue_vtable_hooker_.ScheduleCatchUpSweep();
                        initial_bind_pending_.store(true, std::memory_order_release);
                        win32_input_.RequestGameThreadPump();
                        WakeWorker();
                    }
                    ue_runtime_.ResyncAllComponents(store_, live_env);
                } else if (prev_sync_ui != config_.sync_ui_preview_with_world) {
                    ue_runtime_.ResyncAllComponents(store_, live_env);
                }
                RebuildWatchedVkTable();
                if (prev_disable_fade != config_.disable_camera_fade) {
                    last_antifade_reassert_ms_ = 0;
                    ue_runtime_.ApplyCameraAntiFade(config_.disable_camera_fade && !store_.IsGlobalPaused(), true);
                    if (!config_.disable_camera_fade && !store_.IsGlobalPaused() && store_.HasMpcOverrides()) {
                        ue_runtime_.SyncMpcOverrides(store_, live_env, false);
                    }
                }
                if (prev_hide_uid != config_.hide_uid) {
                    last_hide_uid_reassert_ms_ = 0;
                    ue_runtime_.ApplyHideUid(config_.hide_uid, config_.hide_uid);
                }
                RefreshRuntimeWakeAndPointerStateLocked();
                break;
            }
            case UiPanelEvent::Kind::ToggleNativeUmgWidget:
                ui_orchestrator_.ToggleOverlay(ev.mod_id, ev.binding_id, store_, live_env);
                break;
            case UiPanelEvent::Kind::SavePanelMemory: {
                if (!overlay_window_.IsRunning()) {
                    auto mem = store_.PanelMemory();
                    panel_.CapturePanelMemory(mem);
                    store_.SetPanelMemory(mem);
                }
                state_changed = true;
                break;
            }
            case UiPanelEvent::Kind::SetModInteractEnabled: {
                const bool en = (ev.value > 0.5);
                if (store_.SetModInteractEnabled(ev.mod_id, en)) {
                    if (!en) {
                        store_.ResetInteraction(ev.mod_id, live_env);
                        ue_runtime_.ResyncAllComponents(store_, live_env);
                    }
                    win32_input_.SetPointerTrackingEnabled(ue_runtime_.HasBoundPointerConsumer(store_));
                    win32_input_.SetPointerCursorRequirement(
                        ue_runtime_.AllBoundPointersRequireCursor(store_), ue_runtime_.IsPointerDragging());
                    state_changed = true;
                    SpfLogger::Instance().Log(
                        LogLevel::Info, "UI", "Panel SetModInteractEnabled mod=%s enabled=%d",
                        ev.mod_id.c_str(), en ? 1 : 0);
                }
                break;
            }
            case UiPanelEvent::Kind::RefreshMaterialInspector:
                RefreshMaterialInspectorSnapshotOnGameThread(ev.comp_handle, ev.mod_id);
                break;
            case UiPanelEvent::Kind::SetLiveMaterialSlotOpacity: {
                mat_inspector_mutated = true;
                const bool use_trans = (ev.sub_index & 1) != 0;
                const bool sync_all = (ev.sub_index & 2) != 0;
                std::string trans_parent, op_param;
                store_.GetMaterialInspectorDefaults(trans_parent, op_param);
                const auto& targets = edit_targets(ev.comp_handle, ev.binding_id, sync_all);
                for (UeComponentHandle tc : targets) {
                    ue_bridge_.SetMaterialSlotOpacity(
                        tc, ev.index, static_cast<float>(ev.value), use_trans, trans_parent, op_param);
                }
                if (!ev.binding_id.empty()) {
                    auto& draft = GetOrLoadMeshProfileDraft(ev.binding_id, mat_inspector_snap_.inspected_short_name);
                    auto& ed = draft.baseline_material[ev.index];
                    ed.has_opacity = true;
                    ed.opacity = static_cast<float>(ev.value);
                    ed.translucent_mode = use_trans;
                }
                for (auto& sl : mat_inspector_snap_.slots) {
                    if (sl.slot_index == ev.index) {
                        sl.opacity = static_cast<float>(ev.value);
                        sl.translucent_swapped = use_trans && (ev.value < 0.999);
                        const bool has_other = !sl.scalars.empty() || !sl.vectors.empty();
                        sl.has_spf_override = (ev.value < 0.999) || has_other;
                        break;
                    }
                }
                break;
            }
            case UiPanelEvent::Kind::SetLiveMaterialSlotVisible: {
                mat_inspector_mutated = true;
                const bool vis = (ev.sub_index & 1) != 0;
                const bool sync_all = (ev.sub_index & 2) != 0;
                const auto& targets = edit_targets(ev.comp_handle, ev.binding_id, sync_all);
                for (UeComponentHandle tc : targets) {
                    ue_runtime_.OverrideLiveSectionVisibility(tc, ev.index, vis);
                    ue_bridge_.SetMaterialSectionVisible(tc, 0, ev.index, vis);
                }
                SpfLogger::Instance().Log(
                    LogLevel::Info, "UI", "Panel SetLiveMaterialSlotVisible slot=%d vis=%d targets=%zu",
                    ev.index, vis ? 1 : 0, targets.size());
                if (!ev.binding_id.empty()) {
                    auto& draft = GetOrLoadMeshProfileDraft(ev.binding_id, mat_inspector_snap_.inspected_short_name);
                    draft.baseline_visibility[ev.index] = vis;
                }
                for (auto& sl : mat_inspector_snap_.slots) {
                    if (sl.slot_index == ev.index) {
                        sl.visible = vis;
                        break;
                    }
                }
                break;
            }
            case UiPanelEvent::Kind::SetLiveMaterialSlotScalar: {
                mat_inspector_mutated = true;
                const bool sync_all = (ev.sub_index & 2) != 0;
                const auto& targets = edit_targets(ev.comp_handle, ev.mod_id, sync_all);
                for (UeComponentHandle tc : targets) {
                    ue_bridge_.SetMaterialScalarParam(tc, ev.index, ev.binding_id, static_cast<float>(ev.value));
                }
                if (!ev.mod_id.empty()) {
                    auto& draft = GetOrLoadMeshProfileDraft(ev.mod_id, mat_inspector_snap_.inspected_short_name);
                    draft.baseline_material[ev.index].scalars[ev.binding_id] = static_cast<float>(ev.value);
                }
                for (auto& sl : mat_inspector_snap_.slots) {
                    if (sl.slot_index == ev.index) {
                        sl.has_spf_override = true;
                        bool updated = false;
                        for (auto& sc : sl.scalars) {
                            if (EqualsIgnoreCase(sc.name, ev.binding_id)) {
                                sc.value = static_cast<float>(ev.value);
                                updated = true;
                                break;
                            }
                        }
                        if (!updated) sl.scalars.push_back({ev.binding_id, static_cast<float>(ev.value)});
                        break;
                    }
                }
                break;
            }
            case UiPanelEvent::Kind::SetLiveMaterialSlotVector: {
                mat_inspector_mutated = true;
                const bool sync_all = (ev.sub_index & 2) != 0;
                const auto& targets = edit_targets(ev.comp_handle, ev.mod_id, sync_all);
                for (UeComponentHandle tc : targets) {
                    ue_bridge_.SetMaterialVectorParam(
                        tc, ev.index, ev.binding_id,
                        ev.vec_value[0], ev.vec_value[1], ev.vec_value[2], ev.vec_value[3]);
                }
                if (!ev.mod_id.empty()) {
                    auto& draft = GetOrLoadMeshProfileDraft(ev.mod_id, mat_inspector_snap_.inspected_short_name);
                    draft.baseline_material[ev.index].vectors[ev.binding_id] = ev.vec_value;
                }
                for (auto& sl : mat_inspector_snap_.slots) {
                    if (sl.slot_index == ev.index) {
                        sl.has_spf_override = true;
                        bool updated = false;
                        for (auto& vc : sl.vectors) {
                            if (EqualsIgnoreCase(vc.name, ev.binding_id)) {
                                vc.rgba = ev.vec_value;
                                updated = true;
                                break;
                            }
                        }
                        if (!updated) sl.vectors.push_back({ev.binding_id, ev.vec_value});
                        break;
                    }
                }
                break;
            }
            case UiPanelEvent::Kind::RestoreLiveMaterialSlot: {
                const bool sync_all = (ev.sub_index & 2) != 0;
                const auto& targets = edit_targets(ev.comp_handle, ev.binding_id, sync_all);
                const std::string akey = ToLowerAscii(NormalizeUePath(ev.binding_id));
                bool any_managed = false;
                if (ev.index < 0) {
                    for (const auto& sl : mat_inspector_snap_.slots) {
                        for (UeComponentHandle tc : targets) {
                            ue_bridge_.RestoreMaterialSlot(tc, sl.slot_index);
                            ue_runtime_.OverrideLiveSectionVisibility(tc, sl.slot_index, true);
                            ue_bridge_.SetMaterialSectionVisible(tc, 0, sl.slot_index, true);
                            if (ue_runtime_.IsComponentManaged(tc)) any_managed = true;
                        }
                    }
                    if (auto dit = live_mesh_drafts_.find(akey); dit != live_mesh_drafts_.end()) {
                        dit->second.baseline_visibility.clear();
                        dit->second.baseline_material.clear();
                    }
                } else {
                    for (UeComponentHandle tc : targets) {
                        ue_bridge_.RestoreMaterialSlot(tc, ev.index);
                        ue_runtime_.OverrideLiveSectionVisibility(tc, ev.index, true);
                        ue_bridge_.SetMaterialSectionVisible(tc, 0, ev.index, true);
                        if (ue_runtime_.IsComponentManaged(tc)) any_managed = true;
                    }
                    if (auto dit = live_mesh_drafts_.find(akey); dit != live_mesh_drafts_.end()) {
                        dit->second.baseline_visibility.erase(ev.index);
                        dit->second.baseline_material.erase(ev.index);
                    }
                }
                if (any_managed) {
                    ue_runtime_.ResyncAllComponents(store_, live_env);
                }
                RefreshMaterialInspectorSnapshotOnGameThread(ev.comp_handle);
                const std::string lang = ResolveEffectiveLanguageCode(config_.language);
                const auto ext_i18n = GetExternalI18nSnapshot();
                mat_inspector_snap_.status_msg = (ev.index < 0)
                    ? std::string(TranslateUiText(lang, "已整身还原材质与槽位显隐", "Restored all material slots & visibility", ext_i18n.get()))
                    : (std::string(TranslateUiText(lang, "已还原 Slot ", "Restored Slot ", ext_i18n.get())) + std::to_string(ev.index));
                break;
            }
            case UiPanelEvent::Kind::SaveLiveMaterialPresetIni:
                SaveLiveMaterialEditsToCustomIni(ev.comp_handle, ev.binding_id, ev.mod_id);
                break;
            case UiPanelEvent::Kind::DeleteLiveMaterialPresetIni:
                DeleteLiveMeshCustomIni(ev.binding_id, ev.mod_id);
                break;
            case UiPanelEvent::Kind::CaptureLiveMeshPreset: {
                if (ev.binding_id.empty()) break;
                auto& draft = GetOrLoadMeshProfileDraft(ev.binding_id, mat_inspector_snap_.inspected_short_name);
                CustomSlotPresetEntry pr;
                pr.label = TrimCopy(ev.mod_id);
                for (const auto& sl : mat_inspector_snap_.slots) {
                    if (!sl.visible) pr.hidden_slots.push_back(sl.slot_index);
                    if (sl.opacity < 0.999f) {
                        pr.opacities.push_back({sl.slot_index, sl.opacity, sl.translucent_swapped});
                    }
                }
                std::sort(pr.hidden_slots.begin(), pr.hidden_slots.end());
                const std::string lang = ResolveEffectiveLanguageCode(config_.language);
                const auto ext_i18n = GetExternalI18nSnapshot();
                if (pr.label.empty()) {
                    pr.label = pr.hidden_slots.empty() && pr.opacities.empty()
                                   ? "全部显示"
                                   : ("预设 " + std::to_string(draft.presets.size() + 1));
                }
                draft.presets.push_back(std::move(pr));
                SyncDraftIntoInspectorSnapshot(ev.binding_id, mat_inspector_snap_.inspected_short_name);
                mat_inspector_snap_.status_msg = TranslateUiText(
                    lang,
                    "已捕获当前槽位显隐与透明度为预设 (点击「保存配置」持久化)",
                    "Captured current visibility & opacity as preset (click Save Config to persist)",
                    ext_i18n.get());
                break;
            }
            case UiPanelEvent::Kind::ApplyLiveMeshPreset: {
                if (ev.binding_id.empty()) break;
                const bool sync_all = (ev.sub_index & 2) != 0;
                auto& draft = GetOrLoadMeshProfileDraft(ev.binding_id, mat_inspector_snap_.inspected_short_name);
                if (ev.index < 0 || static_cast<size_t>(ev.index) >= draft.presets.size()) break;
                const auto& pr = draft.presets[static_cast<size_t>(ev.index)];
                const auto& targets = edit_targets(ev.comp_handle, ev.binding_id, sync_all);
                std::string trans_parent, op_param;
                store_.GetMaterialInspectorDefaults(trans_parent, op_param);
                std::unordered_set<int> hidden_set(pr.hidden_slots.begin(), pr.hidden_slots.end());
                std::unordered_map<int, CustomSlotOpacitySpec> op_map;
                for (const auto& o : pr.opacities) op_map[o.slot_index] = o;
                for (auto& sl : mat_inspector_snap_.slots) {
                    const bool want_vis = (hidden_set.count(sl.slot_index) == 0);
                    sl.visible = want_vis;
                    for (UeComponentHandle tc : targets) {
                        ue_runtime_.OverrideLiveSectionVisibility(tc, sl.slot_index, want_vis);
                        ue_bridge_.SetMaterialSectionVisible(tc, 0, sl.slot_index, want_vis);
                    }
                    if (auto oit = op_map.find(sl.slot_index); oit != op_map.end()) {
                        sl.opacity = oit->second.opacity;
                        sl.translucent_swapped = oit->second.translucent_mode && oit->second.opacity < 0.999f;
                        sl.has_spf_override = true;
                        for (UeComponentHandle tc : targets) {
                            ue_bridge_.SetMaterialSlotOpacity(
                                tc, sl.slot_index, oit->second.opacity, oit->second.translucent_mode,
                                trans_parent, op_param);
                        }
                    } else if (sl.opacity < 0.999f || sl.translucent_swapped) {
                        sl.opacity = 1.0f;
                        sl.translucent_swapped = false;
                        sl.has_spf_override = false;
                        for (UeComponentHandle tc : targets) {
                            ue_bridge_.RestoreMaterialSlot(tc, sl.slot_index);
                        }
                    }
                }
                ++mat_inspector_snap_.inspect_seq;
                mat_inspector_mutated = true;
                const std::string lang = ResolveEffectiveLanguageCode(config_.language);
                const auto ext_i18n = GetExternalI18nSnapshot();
                const std::string pr_disp = config_.auto_translate_mod_labels
                    ? TranslateRawModLabel(pr.label, lang, ext_i18n.get())
                    : pr.label;
                mat_inspector_snap_.status_msg =
                    std::string(TranslateUiText(lang, "已应用预览预设: ", "Applied preset: ", ext_i18n.get())) + pr_disp;
                break;
            }
            case UiPanelEvent::Kind::DeleteLiveMeshPreset: {
                if (ev.binding_id.empty()) break;
                auto& draft = GetOrLoadMeshProfileDraft(ev.binding_id, mat_inspector_snap_.inspected_short_name);
                if (ev.index >= 0 && static_cast<size_t>(ev.index) < draft.presets.size()) {
                    draft.presets.erase(draft.presets.begin() + ev.index);
                    SyncDraftIntoInspectorSnapshot(ev.binding_id, mat_inspector_snap_.inspected_short_name);
                    const std::string lang = ResolveEffectiveLanguageCode(config_.language);
                    const auto ext_i18n = GetExternalI18nSnapshot();
                    mat_inspector_snap_.status_msg = TranslateUiText(
                        lang,
                        "已删除预设 (点击「保存配置」更新文件)",
                        "Deleted preset (click Save Config to update file)",
                        ext_i18n.get());
                }
                break;
            }
            case UiPanelEvent::Kind::SetLivePresetCycleKey: {
                if (ev.binding_id.empty()) break;
                auto& draft = GetOrLoadMeshProfileDraft(ev.binding_id, mat_inspector_snap_.inspected_short_name);
                draft.preset_cycle_key = ev.new_key;
                SyncDraftIntoInspectorSnapshot(ev.binding_id, mat_inspector_snap_.inspected_short_name);
                const std::string lang = ResolveEffectiveLanguageCode(config_.language);
                const auto ext_i18n = GetExternalI18nSnapshot();
                mat_inspector_snap_.status_msg =
                    std::string(TranslateUiText(lang, "预设循环快捷键已设为: ", "Preset cycle hotkey set to: ", ext_i18n.get())) +
                    (ev.new_key.IsBound() ? ev.new_key.display_name : std::string(TranslateUiText(lang, "无", "None", ext_i18n.get())));
                break;
            }
            case UiPanelEvent::Kind::AddLiveSlotGroup: {
                if (ev.binding_id.empty() || ev.slots_payload.empty()) break;
                const std::string lang = ResolveEffectiveLanguageCode(config_.language);
                const auto ext_i18n = GetExternalI18nSnapshot();
                auto& draft = GetOrLoadMeshProfileDraft(ev.binding_id, mat_inspector_snap_.inspected_short_name);
                CustomSlotGroupEntry grp;
                size_t next_gid = 0;
                for (;;) {
                    const std::string cand_id = "slotgrp_" + std::to_string(next_gid);
                    bool used = false;
                    for (const auto& ex : draft.slot_groups) {
                        if (EqualsIgnoreCase(ex.id, cand_id)) { used = true; break; }
                    }
                    if (!used) {
                        grp.id = cand_id;
                        break;
                    }
                    ++next_gid;
                }
                grp.label = TrimCopy(ev.mod_id);
                if (grp.label.empty()) {
                    grp.label = "槽位组 " + std::to_string(next_gid + 1);
                }
                grp.slots = ev.slots_payload;
                std::sort(grp.slots.begin(), grp.slots.end());
                grp.slots.erase(std::unique(grp.slots.begin(), grp.slots.end()), grp.slots.end());
                grp.hotkey = ev.new_key;
                grp.toggle_opacity = (ev.sub_index & 1) != 0;
                grp.translucent_mode = (ev.sub_index & 2) != 0;
                grp.target_opacity = static_cast<float>(std::clamp(ev.value, 0.0, 1.0));
                draft.slot_groups.push_back(std::move(grp));
                SyncDraftIntoInspectorSnapshot(ev.binding_id, mat_inspector_snap_.inspected_short_name);
                mat_inspector_snap_.status_msg = TranslateUiText(
                    lang,
                    "已添加自定义槽位组 (点击「保存配置」后立即生效)",
                    "Added custom slot group (click Save Config to activate)",
                    ext_i18n.get());
                break;
            }
            case UiPanelEvent::Kind::UpdateLiveSlotGroupKey: {
                if (ev.binding_id.empty()) break;
                auto& draft = GetOrLoadMeshProfileDraft(ev.binding_id, mat_inspector_snap_.inspected_short_name);
                if (ev.index >= 0 && static_cast<size_t>(ev.index) < draft.slot_groups.size()) {
                    draft.slot_groups[static_cast<size_t>(ev.index)].hotkey = ev.new_key;
                    SyncDraftIntoInspectorSnapshot(ev.binding_id, mat_inspector_snap_.inspected_short_name);
                    const std::string lang = ResolveEffectiveLanguageCode(config_.language);
                    const auto ext_i18n = GetExternalI18nSnapshot();
                    mat_inspector_snap_.status_msg = TranslateUiText(
                        lang,
                        "已更新槽位组快捷键 (点击「保存配置」持久生效)",
                        "Updated slot group hotkey (click Save Config to persist)",
                        ext_i18n.get());
                }
                break;
            }
            case UiPanelEvent::Kind::DeleteLiveSlotGroup: {
                if (ev.binding_id.empty()) break;
                auto& draft = GetOrLoadMeshProfileDraft(ev.binding_id, mat_inspector_snap_.inspected_short_name);
                if (ev.index >= 0 && static_cast<size_t>(ev.index) < draft.slot_groups.size()) {
                    draft.slot_groups.erase(draft.slot_groups.begin() + ev.index);
                    SyncDraftIntoInspectorSnapshot(ev.binding_id, mat_inspector_snap_.inspected_short_name);
                    const std::string lang = ResolveEffectiveLanguageCode(config_.language);
                    const auto ext_i18n = GetExternalI18nSnapshot();
                    mat_inspector_snap_.status_msg = TranslateUiText(
                        lang,
                        "已移除槽位组 (点击「保存配置」更新文件)",
                        "Removed slot group (click Save Config to update file)",
                        ext_i18n.get());
                }
                break;
            }
            case UiPanelEvent::Kind::ExportDiagnosticsDump:
                ExportDiagnosticsSnapshotLocked();
                break;
            case UiPanelEvent::Kind::ScanThirdPartyPaks:
                ScanThirdPartyPaksLocked();
                break;
            case UiPanelEvent::Kind::ImportThirdPartyPak:
                ImportThirdPartyPakLocked(ev.binding_id, ev.sub_index != 0);
                break;
        }
    }

    if (mat_inspector_mutated) {
        cached_materials_snap_.reset();
    }

    bool non_material_ui_changed =
        full_panel_dirty || state_changed || need_physics_diag_refresh || !cmds.empty() ||
        (published_panel_revision_ != UiRevision());
    if (!non_material_ui_changed) {
        for (const auto& ev : events) {
            if (ev.kind != UiPanelEvent::Kind::SetLiveMaterialSlotOpacity &&
                ev.kind != UiPanelEvent::Kind::SetLiveMaterialSlotScalar &&
                ev.kind != UiPanelEvent::Kind::SetLiveMaterialSlotVector &&
                ev.kind != UiPanelEvent::Kind::SetLiveMaterialSlotVisible) {
                non_material_ui_changed = true;
                break;
            }
        }
    }

    if (!cmds.empty()) {
        std::vector<RuntimeCommand> apply_cmds = cmds;
        const auto counts = ui_orchestrator_.HasAnyActiveOverlay()
                                ? ue_runtime_.CollectEntityCounts()
                                : std::unordered_map<std::string, EntityCountSummary>{};
        bool touched_logic_mod = false;
        std::unordered_set<std::string> notified_ui_mods;
        for (const auto& cmd : cmds) {
            if (cmd.kind == RuntimeCommand::Kind::PhysicsDirty) need_physics_diag_refresh = true;
            if (const auto* cp = store_.FindProgram(cmd.mod_id); cp && cp->kind == ModKind::LogicMod) {
                touched_logic_mod = true;
            }
            if (cmd.kind == RuntimeCommand::Kind::ToggleUiWidget) {
                ui_orchestrator_.ToggleOverlay(cmd.mod_id, cmd.target_id, store_, live_env);
            } else {
                if (cmd.kind == RuntimeCommand::Kind::PlayAnim) {
                    store_.SetAnimationPlaying(cmd.mod_id, cmd.target_id, true, false, &apply_cmds, cmd.source);
                } else if (cmd.kind == RuntimeCommand::Kind::PauseAnim) {
                    store_.SetAnimationPlaying(cmd.mod_id, cmd.target_id, false, false, &apply_cmds, cmd.source);
                } else if (cmd.kind == RuntimeCommand::Kind::StopAnim) {
                    store_.SetAnimationPlaying(cmd.mod_id, cmd.target_id, false, true, &apply_cmds, cmd.source);
                }
                if (ui_orchestrator_.HasAnyActiveOverlay() && notified_ui_mods.insert(cmd.mod_id).second) {
                    ui_orchestrator_.NotifyStateChanged(cmd.mod_id, store_, counts, live_env);
                }
            }
        }
        if (touched_logic_mod) {
            ue_vtable_hooker_.RebuildModTargetWhitelist(store_, ue_runtime_);
        }
        ue_runtime_.ApplyCommands(apply_cmds, store_, live_env);
    }
    if (state_changed) MarkStateDirty(1000u);
    RefreshRuntimeWakeAndPointerStateLocked();
    BumpUiRevision();
    if (panel_.IsOpen()) {
        last_anim_ui_refresh_ms_ = now_ms;
        if (mat_inspector_mutated && !non_material_ui_changed && published_panel_rev_atomic_.load(std::memory_order_relaxed) != 0) {
            PublishMaterialsSnapshotOnlyLocked();
        } else {
            PublishPanelSnapshotLocked(need_physics_diag_refresh);
        }
        overlay_window_.Wake();
    }
    record_perf_sample();
}

bool SpfRuntimeHost::OnRawKeyEvent(
    uint32_t vk, bool pressed, uint8_t modifiers, const ExprEvalContext& env_ctx, bool allow_unfocused_global) {
    std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
    // Allow ESC to close the active ASI panel (including Force-ASI Ctrl+INS) OR UMG shell cleanly.
    if (pressed && vk == VK_ESCAPE && !input_router_.IsTextInputActive()) {
        if (panel_.IsOpen()) {
            panel_.SetOpen(false);
            input_router_.SetPanelOpen(ui_orchestrator_.IsShellOpen());
            BumpUiRevision();
            overlay_window_.Wake();
            SpfLogger::Instance().Log(LogLevel::Info, "UI", "Panel closed via ESC");
            return true;
        }
        if (ui_orchestrator_.IsShellOpen()) {
            ui_orchestrator_.SetShellOpen(false, store_, ue_runtime_.CollectEntityCounts(), env_ctx);
            input_router_.SetPanelOpen(panel_.IsOpen() || ui_orchestrator_.IsShellOpen());
            SpfLogger::Instance().Log(LogLevel::Info, "UI", "Native UMG shell closed via ESC");
            return true;
        }
    }

    const bool character_key =
        (store_.KeyConsumers(vk, pressed, modifiers) & SpfStateStore::kCharacterKey) != 0;
    const bool needs_scene = character_key && input_router_.IsWindowFocused() &&
        !input_router_.IsPanelOpen() && !input_router_.IsTextInputActive() && !store_.IsGlobalPaused();
    std::unordered_map<std::string, EntityCountSummary> counts;
    std::unordered_set<std::string> active;
    std::unordered_set<std::string> preferred_world;
    std::vector<std::string> off_screen_mods;
    bool on_screen_filtered = false;
    const std::unordered_set<std::string>* active_filter_ptr = nullptr;

    if (needs_scene && ue_bridge_.IsReady()) {
        ue_vtable_hooker_.PruneDeadTrackedComponents(ue_bridge_, ue_runtime_);
        // On-demand PlayerPawn & cutscene refresh ONLY when a key is pressed (0 Hz idle polling!)
        bool in_cut = false;
        void* pawn = nullptr;
        ue_bridge_.QueryLiveGameContext(in_cut, pawn);
        if (ue_bridge_.ConsumeMapContextChanged()) {
            // Defer map-transition sweep to post-tick pump so hotkey response stays <1ms!
            pending_map_transition_.store(true, std::memory_order_release);
            win32_input_.RequestGameThreadPump();
        }
        if (ue_bridge_.ConsumePlayerPawnChanged()) {
            ue_vtable_hooker_.RefreshPlayerPawnOwnership(ue_bridge_, ue_runtime_);
            pending_reassert_antifade_uid_.store(true, std::memory_order_release);
            SchedulePostBindVerify(150u, 1);
        }
        counts = ue_runtime_.CollectEntityCounts();
        on_screen_filtered = ue_runtime_.CollectOnScreenActiveModIds(active, preferred_world, &off_screen_mods);
        if (!on_screen_filtered) {
            active = ue_runtime_.CollectActiveModIds();
            for (const auto& kv : counts) {
                if (kv.second.world_count > 0) preferred_world.insert(kv.first);
            }
        }
        active_filter_ptr = &active;
    } else if (needs_scene) {
        counts = ue_runtime_.CollectEntityCounts();
        active = ue_runtime_.CollectActiveModIds();
        if (!active.empty()) {
            for (const auto& kv : counts) {
                if (kv.second.world_count > 0) preferred_world.insert(kv.first);
            }
            active_filter_ptr = &active;
        }
    }

    auto refresh_mat_inspector_if_active = [&]() {
        if (!panel_.IsOpen() || !ue_bridge_.IsReady()) return;
        UiFocusSnapshot focus;
        {
            std::lock_guard<std::mutex> slk(panel_snapshot_mu_);
            focus = ui_focus_snapshot_;
        }
        if (focus.active_nav_tab == SpfNavTab::CharacterMods &&
            focus.active_inner_tab == SpfModInnerTab::MaterialSlots) {
            RefreshMaterialInspectorSnapshotOnGameThread(mat_inspector_snap_.inspected_component, focus.selected_mod_id);
        }
    };
    const auto res = input_router_.OnKeyEvent(
        vk, pressed, modifiers, store_, env_ctx, active_filter_ptr, &preferred_world, allow_unfocused_global);
    if (res.force_asi_panel_requested) {
        panel_.ToggleOpen();
        const bool any_open = panel_.IsOpen() || ui_orchestrator_.IsShellOpen();
        input_router_.SetPanelOpen(any_open);
        if (any_open && input_router_.HasAnyActiveHold()) {
            std::vector<RuntimeCommand> hold_stops;
            input_router_.ReleaseAllHoldAnimations(store_, hold_stops);
            if (!hold_stops.empty()) ue_runtime_.ApplyCommands(hold_stops, store_, env_ctx, true);
        }
        refresh_mat_inspector_if_active();
        BumpUiRevision();
        if (panel_.IsOpen()) PublishPanelSnapshotLocked();
        overlay_window_.Wake();
        SpfLogger::Instance().Log(LogLevel::Info, "UI", "Force ASI layered panel toggled (Ctrl+INS): open=%d",
                                  panel_.IsOpen() ? 1 : 0);
    } else if (res.toggle_panel_requested) {
        if (IsUsingUmgAsMainPanel()) {
            ui_orchestrator_.ToggleShellOpen(store_, ue_runtime_.CollectEntityCounts(), env_ctx);
            const bool any_open = panel_.IsOpen() || ui_orchestrator_.IsShellOpen();
            input_router_.SetPanelOpen(any_open);
            if (any_open && input_router_.HasAnyActiveHold()) {
                std::vector<RuntimeCommand> hold_stops;
                input_router_.ReleaseAllHoldAnimations(store_, hold_stops);
                if (!hold_stops.empty()) ue_runtime_.ApplyCommands(hold_stops, store_, env_ctx, true);
            }
            SpfLogger::Instance().Log(LogLevel::Info, "UI", "Native UMG shell toggled: open=%d",
                                      ui_orchestrator_.IsShellOpen() ? 1 : 0);
        } else {
            panel_.ToggleOpen();
            const bool any_open = panel_.IsOpen() || ui_orchestrator_.IsShellOpen();
            input_router_.SetPanelOpen(any_open);
            if (any_open && input_router_.HasAnyActiveHold()) {
                std::vector<RuntimeCommand> hold_stops;
                input_router_.ReleaseAllHoldAnimations(store_, hold_stops);
                if (!hold_stops.empty()) ue_runtime_.ApplyCommands(hold_stops, store_, env_ctx, true);
            }
            refresh_mat_inspector_if_active();
            BumpUiRevision();
            if (panel_.IsOpen()) PublishPanelSnapshotLocked();
            overlay_window_.Wake();
            SpfLogger::Instance().Log(LogLevel::Info, "UI", "Layered ModHub panel toggled: open=%d (tracked_meshes=%zu)",
                                      panel_.IsOpen() ? 1 : 0, ue_vtable_hooker_.TrackedLiveComponentCount());
        }
    }
    if (res.reload_controls_requested) {
        if (overlay_window_.IsRunning()) {
            // Always compile off-thread on WorkerThread (250ms delay when passing through to Aurora, 30ms when swallowed!)
            const uint32_t delay_ms = config_.swallow_reload_key ? 30u : 250u;
            ScheduleDeferredReload(delay_ms);
            SpfLogger::Instance().Log(LogLevel::Info, "MOD", "Scheduled async SPF hot-reload in %ums", delay_ms);
        } else {
            const auto rep = ReloadConfigAndMods();
            SpfLogger::Instance().Log(LogLevel::Info, "MOD", "Hot-reloaded generation #%llu (loaded=%zu failed=%zu)",
                                      static_cast<unsigned long long>(rep.generation), rep.loaded_mods, rep.failed_mods);
        }
    }
    if (res.toggle_global_pause_requested) {
        store_.SetGlobalPaused(!store_.IsGlobalPaused());
        if (store_.IsGlobalPaused()) {
            if (input_router_.HasAnyActiveHold()) {
                std::vector<RuntimeCommand> dropped_holds;
                input_router_.ReleaseAllHoldAnimations(store_, dropped_holds);
            }
            ue_bridge_.RestoreSavedNeedInitPpabpMemoryOnly();
        }
        ue_vtable_hooker_.RebuildModTargetWhitelist(store_, ue_runtime_);
        ue_runtime_.ResyncAllComponents(store_, env_ctx);
        last_antifade_reassert_ms_ = 0;
        ue_runtime_.ApplyCameraAntiFade(config_.disable_camera_fade && !store_.IsGlobalPaused(), true);
        if (!store_.IsGlobalPaused() && !config_.disable_camera_fade && store_.HasMpcOverrides()) {
            ue_runtime_.SyncMpcOverrides(store_, env_ctx, false);
        }
        ui_orchestrator_.OnGlobalPauseChanged(store_.IsGlobalPaused(), store_, env_ctx);
        RefreshRuntimeWakeAndPointerStateLocked();
        BumpUiRevision();
        overlay_window_.Wake();
        SpfLogger::Instance().Log(LogLevel::Info, "HOST", "Global pause toggled: paused=%d",
                                  store_.IsGlobalPaused() ? 1 : 0);
    }
    auto join_ids = [](const auto& items) {
        std::vector<std::string> sorted(items.begin(), items.end());
        std::sort(sorted.begin(), sorted.end());
        std::string s;
        for (size_t i = 0; i < sorted.size(); ++i) {
            if (i > 0) s += ',';
            s += sorted[i];
        }
        return s.empty() ? std::string("none") : s;
    };

    if (!res.commands.empty()) {
        if (!needs_scene) counts = ue_runtime_.CollectEntityCounts();
        std::unordered_set<std::string> toggled_mods;
        for (const auto& cmd : res.commands) toggled_mods.insert(cmd.mod_id);
        SpfLogger::Instance().Log(
            LogLevel::Info, "INPUT",
            "Mod hotkey dispatched: vk=0x%02X cmds=%zu toggled=[%s] on_screen=[%s] off_screen=[%s] filtered=%d",
            vk, res.commands.size(),
            join_ids(toggled_mods).c_str(),
            join_ids(active).c_str(),
            join_ids(off_screen_mods).c_str(),
            on_screen_filtered ? 1 : 0);
        std::vector<RuntimeCommand> apply_cmds = res.commands;
        bool touched_logic_mod = false;
        std::unordered_set<std::string> notified_ui_mods;
        for (const auto& cmd : res.commands) {
            if (const auto* cp = store_.FindProgram(cmd.mod_id); cp && cp->kind == ModKind::LogicMod) {
                touched_logic_mod = true;
            }
            if (cmd.kind == RuntimeCommand::Kind::ToggleUiWidget) {
                ui_orchestrator_.ToggleOverlay(cmd.mod_id, cmd.target_id, store_, env_ctx);
            } else {
                if (cmd.kind == RuntimeCommand::Kind::PlayAnim) {
                    store_.SetAnimationPlaying(cmd.mod_id, cmd.target_id, true, false, &apply_cmds, cmd.source);
                } else if (cmd.kind == RuntimeCommand::Kind::PauseAnim) {
                    store_.SetAnimationPlaying(cmd.mod_id, cmd.target_id, false, false, &apply_cmds, cmd.source);
                } else if (cmd.kind == RuntimeCommand::Kind::StopAnim) {
                    store_.SetAnimationPlaying(cmd.mod_id, cmd.target_id, false, true, &apply_cmds, cmd.source);
                }
                if ((ui_orchestrator_.HasAnyActiveOverlay() || ui_orchestrator_.IsShellOpen()) &&
                    notified_ui_mods.insert(cmd.mod_id).second) {
                    ui_orchestrator_.NotifyStateChanged(cmd.mod_id, store_, counts, env_ctx);
                }
            }
        }
        if (touched_logic_mod) {
            ue_vtable_hooker_.RebuildModTargetWhitelist(store_, ue_runtime_);
        }
        ue_runtime_.ApplyCommands(apply_cmds, store_, env_ctx);
        MarkStateDirty(1000u);
        RefreshRuntimeWakeAndPointerStateLocked();
        BumpUiRevision();
        if (panel_.IsOpen()) overlay_window_.Wake();
    } else if (character_key && pressed && !res.consumed) {
        // Log ONLY if the pressed key actually matched ANY loaded CharacterMod binding (never spams WASD/T/ESC!)
        const KeyBindingSpec cur_key{vk, modifiers, {}};
        std::vector<std::string> matching_mods;
        for (const auto& prog : store_.Programs()) {
            if (prog.kind != ModKind::CharacterMod) continue;
            for (const auto& kb : prog.key_bindings) {
                const KeyBindingSpec eff = store_.GetEffectiveKeyBinding(prog.mod_id, kb.section_id, kb.binding);
                if (eff.IsBound() && eff == cur_key) {
                    matching_mods.push_back(prog.mod_id);
                    break;
                }
            }
        }
        if (!matching_mods.empty()) {
            SpfLogger::Instance().Log(
                LogLevel::Info, "INPUT",
                "Hotkey vk=0x%02X mods=0x%02X not dispatched: matched=[%s] on_screen=[%s] off_screen=[%s] filtered=%d focused=%d panel=%d paused=%d tracked=%zu",
                vk, modifiers,
                join_ids(matching_mods).c_str(),
                join_ids(active).c_str(),
                join_ids(off_screen_mods).c_str(),
                on_screen_filtered ? 1 : 0,
                input_router_.IsWindowFocused() ? 1 : 0,
                (panel_.IsOpen() || ui_orchestrator_.IsShellOpen()) ? 1 : 0,
                store_.IsGlobalPaused() ? 1 : 0,
                ue_vtable_hooker_.TrackedLiveComponentCount());
        }
    }
    return res.consumed;
}

} // namespace spf

// ============================================================================
// 2. Clean C ABI Exports & Loader-Lock-Safe Win32 ASI Entry Point
// ============================================================================

struct SpfExternalUeSymbols {
    uint32_t struct_size;
    uintptr_t module_base;
    void* gobjects;
    void* gnames;
    void** gworld_ptr;
    void** gengine_ptr;
    spf::UeProcessEventFn process_event;
    spf::UeStaticFindObjectFn static_find_object;
    spf::UeStaticLoadObjectFn static_load_object;
};

extern "C" {

__declspec(dllexport) const char* SpfGetVersion() {
    return "SPF 1.0.6 (UE 5.4 Live Reflection Bridge + UMG Orchestrator + Native Physics)";
}

__declspec(dllexport) bool SpfBindUeSymbols(const SpfExternalUeSymbols* syms) {
    try {
        spf::SpfRuntimeHost* host = spf::g_host.load(std::memory_order_acquire);
        if (!syms || syms->struct_size < sizeof(SpfExternalUeSymbols) || !host) return false;
        spf::Ue54SymbolTable tbl;
        tbl.module_base = syms->module_base;
        tbl.gobjects = syms->gobjects;
        tbl.gnames = syms->gnames;
        tbl.gworld_ptr = syms->gworld_ptr;
        tbl.gengine_ptr = syms->gengine_ptr;
        tbl.process_event = syms->process_event;
        tbl.static_find_object = syms->static_find_object;
        tbl.static_load_object = syms->static_load_object;
        return host->BindUeSymbols(tbl);
    } catch (...) {
        return false;
    }
}

__declspec(dllexport) bool SpfAttachGameWindow(HWND hwnd) {
    try {
        spf::SpfRuntimeHost* host = spf::g_host.load(std::memory_order_acquire);
        if (!host) return false;
        return host->AttachGameWindow(hwnd);
    } catch (...) {
        return false;
    }
}

__declspec(dllexport) bool SpfOnPreProcessEvent(void* uobj, void* ufunc, void* params) {
    try {
        spf::SpfRuntimeHost* host = spf::g_host.load(std::memory_order_acquire);
        if (!host) return false;
        return host->OnPreProcessEvent(uobj, ufunc, params);
    } catch (...) {
        return false;
    }
}

__declspec(dllexport) void SpfOnPostProcessEvent(void* uobj, void* ufunc, void* params) {
    try {
        spf::SpfRuntimeHost* host = spf::g_host.load(std::memory_order_acquire);
        if (!host) return;
        host->OnPostProcessEvent(uobj, ufunc, params);
    } catch (...) {
    }
}

// Clean pre-FreeLibrary teardown export (runs outside Windows Loader Lock so threads join & COM/D3D11 release cleanly!).
__declspec(dllexport) void SpfShutdown() {
    try {
        if (spf::g_explicit_shutdown_done.exchange(true, std::memory_order_acq_rel)) return;
        spf::g_shutdown_requested.store(true, std::memory_order_release);
        if (spf::SpfRuntimeHost* host = spf::g_host.load(std::memory_order_acquire)) {
            host->SignalShutdown();
        }
        bool bootstrap_joined = true;
        if (spf::g_bootstrap_thread) {
            const DWORD wr = WaitForSingleObject(spf::g_bootstrap_thread, 4000);
            CloseHandle(spf::g_bootstrap_thread);
            spf::g_bootstrap_thread = nullptr;
            bootstrap_joined = (wr == WAIT_OBJECT_0);
        }
        // Always detach WndProc/UE hooks and stop overlay even if bootstrap timed out so an unloading DLL
        // never leaves live hooks dangling; only free `host` when the bootstrap thread actually joined!
        if (spf::SpfRuntimeHost* host = spf::g_host.exchange(nullptr, std::memory_order_acq_rel)) {
            host->Shutdown(false);
            if (bootstrap_joined) {
                delete host;
            }
        }
    } catch (...) {
    }
}

} // extern "C"

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID /*lpReserved*/) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        // Zero STL/heap allocations under Windows Loader Lock: pure stack wchar_t path extraction!
        wchar_t mod_path[MAX_PATH]{};
        const DWORD n = GetModuleFileNameW(hModule, mod_path, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            wchar_t* slash = wcsrchr(mod_path, L'\\');
            wchar_t* fslash = wcsrchr(mod_path, L'/');
            if (fslash && (!slash || fslash > slash)) slash = fslash;
            if (slash) *slash = L'\0';
            wcsncpy_s(spf::g_plugin_dir_wide, MAX_PATH, mod_path, _TRUNCATE);
            spf::g_shutdown_requested.store(false, std::memory_order_release);
            spf::g_explicit_shutdown_done.store(false, std::memory_order_release);
            // Spawn bootstrap worker thread so NO file I/O, STL alloc, or hook setup runs under Windows Loader Lock!
            spf::g_bootstrap_thread = CreateThread(nullptr, 0, &spf::BootstrapWorkerThread, nullptr, 0, nullptr);
        }
    } else if (ul_reason_for_call == DLL_PROCESS_DETACH) {
        // CRITICAL (Windows Loader Lock): NEVER WaitForSingleObject on threads, acquire mutexes, destroy COM/D3D11,
        // or delete g_host under DLL_PROCESS_DETACH! Loaders that support clean unload should call SpfShutdown()
        // beforehand; otherwise only signal shutdown atomics/events so neither FreeLibrary nor process exit can deadlock.
        spf::g_shutdown_requested.store(true, std::memory_order_release);
        if (spf::SpfRuntimeHost* host = spf::g_host.load(std::memory_order_acquire)) {
            host->SignalShutdown();
        }
    }
    return TRUE;
}
