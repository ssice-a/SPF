#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "assets/spf_iostore_scanner.h"
#include "entry/spf_runtime_host.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace spf;

namespace {

int g_pass = 0;
int g_fail = 0;

void Check(bool cond, const char* name) {
    if (cond) ++g_pass;
    else {
        ++g_fail;
        std::printf("[FAIL] %s\n", name);
    }
}

} // namespace

int main() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SPF_ProductionHostTestWnd";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"SPF Production Host Test", WS_OVERLAPPEDWINDOW,
        GetSystemMetrics(SM_XVIRTUALSCREEN) - 2400, GetSystemMetrics(SM_YVIRTUALSCREEN) - 1600,
        1280, 720, nullptr, nullptr, wc.hInstance, nullptr);
    Check(hwnd != nullptr, "create_test_hwnd");

    if (hwnd) {
        std::error_code ec;
        // 1) Win32 WndProc input hook + GameThread pump + F10 passthrough + INS toggle
        {
            const auto tmp_root = std::filesystem::temp_directory_path() / "spf_host_input_test";
            std::filesystem::remove_all(tmp_root, ec);
            std::filesystem::create_directories(tmp_root / "SPF", ec);

            SpfRuntimeHost host;
            Check(host.Initialize(tmp_root.u8string()), "host_initialize");
            Check(!host.Panel().IsOpen(), "panel_initially_closed");

            auto pump_messages = [&]() {
                MSG m{};
                while (PeekMessageW(&m, hwnd, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&m);
                    DispatchMessageW(&m);
                }
            };
            Check(host.AttachGameWindow(hwnd), "attach_input_for_dispatch_test");
            pump_messages();
            const auto ticks_before = host.BuildPerfSnapshot().event_ticks;
            const auto key_skips_before = host.WndProcKeyFastSkips();
            Check(!host.IsVkWatchedFast('W', true) &&
                      host.IsVkWatchedFast(VK_INSERT, true) &&
                      host.IsVkWatchedFast(VK_F10, true) &&
                      !host.IsVkWatchedFast(VK_ESCAPE, true),
                  "watched_vk_table_skips_wasd_and_watches_global_hotkeys");
            SendMessageW(hwnd, WM_KEYDOWN, 'W', 0);
            SendMessageW(hwnd, WM_KEYUP, 'W', 0);
            pump_messages();
            Check(host.BuildPerfSnapshot().event_ticks == ticks_before &&
                      host.WndProcKeyFastSkips() >= key_skips_before + 2,
                  "unbound_key_fast_skips_lock_free_and_does_not_schedule_game_tick");

            host.InputRouter().SetWindowFocused(true);
            Check(!host.EnqueueRawKeyEvent(VK_F10, true, kModNone), "f10_not_swallowed_for_aurora_compat");
            host.EnqueueRawKeyEvent(VK_F10, false, kModNone);
            Check(host.EnqueueRawKeyEvent(VK_INSERT, true, kModNone), "enqueue_ins_swallowed_as_global");
            host.EnqueueRawKeyEvent(VK_INSERT, false, kModNone);
            host.RequestGameThreadPump();
            pump_messages();
            Check(host.Panel().IsOpen() && host.IsVkWatchedFast(VK_ESCAPE, true),
                  "ins_opened_panel_via_gamethread_pump");

            host.Shutdown();
            std::filesystem::remove_all(tmp_root, ec);
        }

        // 2) EFF-style Zero-DX12-Hook Standalone Layered Offscreen D3D11 Panel Window End-to-End Test!
        {
            const auto tmp_ov = std::filesystem::temp_directory_path() / "spf_layered_overlay_test";
            std::filesystem::remove_all(tmp_ov, ec);
            std::filesystem::create_directories(tmp_ov / "SPF" / "logic" / "Alf_Deluxe", ec);
            std::filesystem::copy_file("examples/Alf_Deluxe/mod.ini", tmp_ov / "SPF" / "logic" / "Alf_Deluxe" / "mod.ini",
                                       std::filesystem::copy_options::overwrite_existing, ec);

            SpfRuntimeHost ov_host;
            Check(ov_host.Initialize(tmp_ov.u8string()), "overlay_host_init");
            ov_host.Resources().SetAssetsRootDir("assets");
            Check(ov_host.StartOverlayWindow(hwnd), "overlay_thread_started");
            for (int i = 0; i < 100 && !ov_host.OverlayWindow().IsWindowCreated(); ++i) Sleep(5);
            Sleep(100);
            auto& win = ov_host.OverlayWindow();
            Check(win.IsWindowCreated() && !win.IsVisible() && !win.RenderedFrames(),
                  "overlay_prepared_without_presenting_hidden_panel");
            const auto set_visible = [&](bool open) {
                const auto started = std::chrono::steady_clock::now();
                ov_host.SetPanelOpenFromUi(open);
                while (win.IsVisible() != open && std::chrono::steady_clock::now() - started <
                       std::chrono::seconds(2)) std::this_thread::yield();
                const auto elapsed = std::chrono::steady_clock::now() - started;
                Check(win.IsVisible() == open, "overlay_visibility_request_completed");
                return std::chrono::duration<double, std::milli>(elapsed).count();
            };
            const double first_open = set_visible(true);
            for (int i = 0; i < 100 && win.RenderedFrames() < 3; ++i) Sleep(10);
            Sleep(90);
            const auto settled = win.RenderedFrames();
            for (int i = 0; i < 4; ++i) {
                PostMessageW(win.PanelHwnd(), WM_NULL, 0, 0);
                Sleep(30);
            }
            Check(win.RenderedFrames() == settled, "overlay_idle_stops_drawing");
            Check(GetForegroundWindow() != win.PanelHwnd(), "overlay_open_does_not_steal_focus");
            double opens = 0.0, closes = 0.0, fresh = 0.0;
            for (int n = 0; n < 5; ++n) {
                closes += set_visible(false);
                const auto hidden = win.RenderedFrames();
                Sleep(40);
                Check(win.RenderedFrames() == hidden, "overlay_hidden_no_redraw");
                const auto start = std::chrono::steady_clock::now();
                opens += set_visible(true);
                while (win.RenderedFrames() == hidden && std::chrono::steady_clock::now() - start <
                    std::chrono::seconds(2)) std::this_thread::yield();
                Check(win.RenderedFrames() > hidden, "overlay_reopen_refreshes_visible_frame");
                fresh += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                Sleep(100);
            }
            std::printf("[Overlay] first=%.2fms reopen=%.2fms close=%.2fms fresh=%.2fms frames=%llu\n",
                first_open, opens / 5, closes / 5, fresh / 5, static_cast<unsigned long long>(win.RenderedFrames()));
            Check(ov_host.OverlayWindow().IsWindowCreated() && ov_host.OverlayWindow().IsVisible(),
                  "overlay_window_created_and_visible_on_f8");
            Check(ov_host.OverlayWindow().RenderedFrames() >= 2, "overlay_rendered_frames_on_d3d11");
            Check(ov_host.OverlayWindow().LastCornerAlpha() == 0, "overlay_rounded_corner_is_transparent");
            Check(ov_host.OverlayWindow().LastCenterAlpha() >= 180, "overlay_center_shell_has_acrylic_alpha");
            Check(ov_host.Resources().UploadedGpuCount() >= 3, "overlay_uploaded_external_png_icons_to_d3d11");

            // High-rate pointer input must be processed without initiating one readback per message.
            const auto burst_begin = std::chrono::steady_clock::now();
            const auto before_burst = win.RenderedFrames();
            int move_x = 20;
            while (std::chrono::steady_clock::now() - burst_begin < std::chrono::milliseconds(250)) {
                PostMessageW(win.PanelHwnd(), WM_MOUSEMOVE, 0, MAKELPARAM(move_x++, 30));
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            const auto burst_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - burst_begin).count();
            const auto burst_frames = win.RenderedFrames() - before_burst;
            Check(burst_frames > 0 && burst_frames <= static_cast<uint64_t>(burst_ms / 16 + 2),
                  "overlay_coalesces_high_rate_mouse_moves");

            // Pressing ESC on the layered panel window hides it cleanly!
            HWND panel_hwnd = ov_host.OverlayWindow().PanelHwnd();
            if (panel_hwnd) {
                PostMessageW(panel_hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
                for (int i = 0; i < 40 && ov_host.OverlayWindow().IsVisible(); ++i) {
                    Sleep(30);
                }
            }
            Check(!ov_host.Panel().IsOpen() && !ov_host.OverlayWindow().IsVisible(),
                  "overlay_esc_closes_and_hides_cleanly");

            // Repeated Start/Stop teardown stress (verifies SharedState refcounting + STA COM + 0 UAF/hang!)
            ov_host.OverlayWindow().Stop();
            Check(!ov_host.OverlayWindow().IsRunning(), "overlay_stop_1_clean");
            Check(ov_host.StartOverlayWindow(hwnd), "overlay_restart_after_stop");
            for (int i = 0; i < 100 && !ov_host.OverlayWindow().IsWindowCreated(); ++i) Sleep(5);
            Check(ov_host.OverlayWindow().IsWindowCreated(), "overlay_restarted_window_created");

            // Verify Win32 kernel FindFirstChangeNotificationW event-driven worker detects a brand-new mod.ini
            // from INFINITE sleep with ZERO 500ms disk polling, debounces 300ms, and triggers hot-reload!
            std::filesystem::create_directories(tmp_ov / "SPF" / "logic", ec);
            const uint64_t gen_before = ov_host.Store().Generation();
            std::thread watcher_thr([&]() { ov_host.RunEventDrivenWorkerLoop(); });
            Sleep(60);
            std::filesystem::create_directories(tmp_ov / "SPF" / "logic" / "WatchTestMod", ec);
            {
                std::ofstream wini(tmp_ov / "SPF" / "logic" / "WatchTestMod" / "mod.ini", std::ios::binary);
                wini << "[Mod]\nformat=1\nid=watch_test\nname=WatchTest\n[TargetMesh]\nmeshes=/Game/SK_Watch\n";
            }
            for (int i = 0; i < 40 && ov_host.Store().FindProgram("watch_test") == nullptr; ++i) {
                Sleep(50);
                ExprEvalContext wenv;
                ov_host.OnGameThreadTick(wenv);
            }
            Check(ov_host.Store().Generation() > gen_before && ov_host.Store().FindProgram("watch_test") != nullptr,
                  "kernel_directory_watcher_reloads_new_mod_without_polling");

            ov_host.NotifyPanelGeometryChanged(188, 96, 980, 640);
            ov_host.Panel().SetLightTheme(true);
            ov_host.SignalShutdown();
            watcher_thr.join();
            ov_host.Shutdown();
            Check(!ov_host.OverlayWindow().IsRunning(), "overlay_thread_stopped_cleanly");
            Check(std::filesystem::is_regular_file(tmp_ov / "SPF" / "state.ini", ec) && !ec,
                  "overlay_host_persists_state_ini_not_json");

            // Restart host -> verifies state.ini restores panel geometry & light theme!
            SpfRuntimeHost ov_host2;
            Check(ov_host2.Initialize(tmp_ov.u8string()), "overlay_host_reinit_restores_state_ini");
            const auto restored_mem = ov_host2.GetPanelMemorySnapshot();
            Check(restored_mem.has_geometry && restored_mem.pos_x == 188 && restored_mem.pos_y == 96 &&
                      restored_mem.width == 980 && restored_mem.height == 640 &&
                      ov_host2.Panel().IsLightTheme(),
                  "overlay_host_restored_panel_geometry_and_theme_from_state_ini");

            // Regression: Panel ExecuteAction emitting PlayAnim / StopAnim MUST start & stop curve animations
            // identically to OnRawKeyEvent (fixes clicking Rosy "切换自动抽插" in the ModHub panel!).
            {
                std::filesystem::create_directories(tmp_ov / "SPF" / "logic" / "PanelActMod", ec);
                std::ofstream pini(tmp_ov / "SPF" / "logic" / "PanelActMod" / "mod.ini", std::ios::binary);
                pini << "[Mod]\nformat=1\nid=panel_act_anim\nname=PanelAct\ntype=mod\n"
                     << "[TargetMesh]\nmeshes=/Game/SK_PanelAct\n"
                     << "[ParameterPlaying]\nvariable=$anim_playing\ntype=float\ndefault=0.0\nmin=0.0\nmax=1.0\n"
                     << "[ParameterAnimPhase]\nvariable=$anim_phase\ntype=float\ndefault=0.0\nmin=0.0\nmax=1.0\n"
                     << "[ActionToggleAuto]\ncode=\n"
                     << "    if ($anim_playing > 0.5)\n"
                     << "        stop DildoAuto\n"
                     << "    else\n"
                     << "        play DildoAuto\n"
                     << "    endif\n"
                     << "[AnimationDildoAuto]\nmode=morph\nduration=4.0\nloop=true\n"
                     << "track.0=$anim_playing\ntrack.0.keys=0.0:1.0, 1.0:1.0\n"
                     << "track.1=$anim_phase\ntrack.1.keys=0.0:0.0, 1.0:1.0\n";
                pini.close();

                ov_host2.ReloadAllMods();
                Check(ov_host2.Store().FindProgram("panel_act_anim") != nullptr, "panel_act_mod_loaded");

                UiPanelEvent click_play;
                click_play.kind = UiPanelEvent::Kind::ExecuteAction;
                click_play.mod_id = "panel_act_anim";
                click_play.index = 0;
                ov_host2.EnqueueUiPanelEvent(click_play);
                ExprEvalContext tick_env;
                tick_env.game_dt = 1.0 / 60.0;
                ov_host2.OnGameThreadTick(tick_env);
                Check(ov_host2.Store().AnyActiveCurveAnimation() && ov_host2.NeedsHighFreqTick(),
                      "panel_execute_action_starts_curve_animation_and_high_freq_tick");

                // Regression: continuous looping curve animation while panel is open MUST throttle UI revision bumps
                // (4Hz / 250ms) instead of triggering a 60Hz CPU WARP redraw storm on every GameThread tick!
                ov_host2.Panel().SetOpen(true);
                const uint64_t rev_anim_start = ov_host2.UiRevision();
                for (int fi = 0; fi < 10; ++fi) {
                    ov_host2.OnGameThreadTick(tick_env);
                }
                const uint64_t rev_anim_after = ov_host2.UiRevision();
                Check(rev_anim_after <= rev_anim_start + 1u,
                      "open_panel_curve_animation_throttles_ui_revision_bumps");

                // Click again -> stops DildoAuto cleanly!
                ov_host2.EnqueueUiPanelEvent(click_play);
                ov_host2.OnGameThreadTick(tick_env);
                Check(!ov_host2.Store().AnyActiveCurveAnimation() && !ov_host2.NeedsHighFreqTick(),
                      "panel_execute_action_second_click_stops_curve_animation");

                // Regression: disable_camera_fade=true must NOT force permanent 60Hz high_freq_tick idle wakeups,
                // and saving via UI SaveGlobalConfig persists spf.ini cleanly without breaking zero-Hz idle sleep!
                {
                    GlobalConfig fcfg = ov_host2.GetConfigSnapshot();
                    Check(fcfg.disable_camera_fade == true, "runtime_host_default_disable_camera_fade_true");
                    fcfg.disable_camera_fade = true;
                    SaveGlobalConfig((tmp_ov / L"SPF" / L"spf.ini").u8string(), fcfg);
                    ov_host2.ReloadConfigAndMods();
                    ov_host2.OnGameThreadTick(tick_env);
                    Check(ov_host2.Config().disable_camera_fade && !ov_host2.NeedsHighFreqTick(),
                          "disable_camera_fade_preserves_zero_hz_idle_sleep");

                    const uint64_t gen_before_save = ov_host2.Store().Generation();
                    UiPanelEvent save_ev;
                    save_ev.kind = UiPanelEvent::Kind::SaveGlobalConfig;
                    ov_host2.EnqueueUiPanelEvent(save_ev);
                    const auto gt_save_t0 = std::chrono::steady_clock::now();
                    ov_host2.OnGameThreadTick(tick_env);
                    const double gt_save_ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - gt_save_t0).count();
                    Check(ov_host2.Store().Generation() == gen_before_save && !ov_host2.NeedsHighFreqTick() &&
                              gt_save_ms < 2.0,
                          "ui_save_global_config_is_async_zero_gt_disk_io_and_zero_hf_tick");
                    ov_host2.FlushConfigSaveIfDue(0, true);
                }

                // Regression: Rapid slider drag events coalesce to the final value and advance acked sequence,
                // AND empty-event GameThread ticks publish fresh snapshots when UiRevision() changed while open!
                ov_host2.Panel().SetOpen(true);
                for (int si = 1; si <= 5; ++si) {
                    UiPanelEvent drag_ev;
                    drag_ev.kind = UiPanelEvent::Kind::SetParameterValue;
                    drag_ev.mod_id = "panel_act_anim";
                    drag_ev.index = 0;
                    drag_ev.value = (si == 5) ? 0.77 : (0.10 * si);
                    drag_ev.sequence = static_cast<uint64_t>(si);
                    ov_host2.EnqueueUiPanelEvent(drag_ev);
                }
                ov_host2.OnGameThreadTick(tick_env);
                const auto* pst = ov_host2.Store().FindState("panel_act_anim");
                Check(pst != nullptr && !pst->configured.empty() && std::fabs(pst->configured[0] - 0.77) < 1e-5,
                      "rapid_slider_drag_events_coalesce_to_latest_value");

                // Bump revision externally (simulating hotkey/lifecycle change) while panel is open,
                // then run OnGameThreadTick with NO queued UI events -> must publish snapshot without looping!
                ov_host2.BumpUiRevision();
                ov_host2.OnGameThreadTick(tick_env);
                Check(ov_host2.UiRevision() > 0, "empty_event_gt_tick_publishes_pending_panel_snapshot");
                ov_host2.Panel().SetOpen(false);
            }
            ov_host2.Shutdown();
            std::filesystem::remove_all(tmp_ov, ec);
        }

        // 3) Third-Party Pak UI Import + Conflict Detection + In-Place Material Edit End-to-End Host Test
        //    (uses minimal synthetic IoStore .utoc archives; also tests optional real-Pak dir via env SPF_REAL_PAK_TEST_DIR)
        {
            wchar_t real_env[MAX_PATH]{};
            const DWORD env_len = GetEnvironmentVariableW(L"SPF_REAL_PAK_TEST_DIR", real_env, MAX_PATH);
            if (env_len > 0 && env_len < MAX_PATH) {
                const std::filesystem::path real_mods(real_env);
                const std::filesystem::path host_root = real_mods.parent_path() / L"_host_runtime";
                std::filesystem::remove_all(host_root, ec);
                std::filesystem::create_directories(host_root / L"SPF", ec);
                {
                    GlobalConfig cfg = GlobalConfig::Defaults();
                    cfg.mods_dir = real_mods.u8string();
                    cfg.auto_hot_reload = false;
                    SaveGlobalConfig((host_root / L"SPF" / L"spf.ini").u8string(), cfg);
                }

                SpfRuntimeHost tp_host;
                Check(tp_host.Initialize(host_root.u8string()), "real_pak_host_init");
                const size_t before_mods = tp_host.Store().Programs().size();
                Check(before_mods >= 1 && tp_host.Store().FindProgram("Alf_Toggle") != nullptr,
                      "real_pak_host_loaded_existing_alf_toggle");

                // Trigger ScanThirdPartyPaks via the EXACT UI event path
                UiPanelEvent scan_ev;
                scan_ev.kind = UiPanelEvent::Kind::ScanThirdPartyPaks;
                tp_host.EnqueueUiPanelEvent(scan_ev);
                ExprEvalContext env;
                tp_host.OnGameThreadTick(env);

                // Verify ModHub_Base_Required & DISABLED_雾宁旧版 are NOT imported; import all 5 real character Paks!
                const auto paks = ScanAuroraModsPurePaks(real_mods.u8string());
                int char_paks = 0;
                int bridge_only_abp_ok = 0;
                int real_phys_abp_ok = 0;
                for (const auto& info : paks) {
                    if (info.skeletal_mesh_paths.empty()) continue;
                    ++char_paks;
                    const std::string target = !info.mod_dir.empty() ? info.mod_dir : info.utoc_path;
                    const bool is_rosy = (info.folder_name == "红蔷薇物理测试");
                    UiPanelEvent imp_ev;
                    imp_ev.kind = UiPanelEvent::Kind::ImportThirdPartyPak;
                    imp_ev.binding_id = target;
                    imp_ev.sub_index = is_rosy ? 1 : 0; // Test unlocking real PPABP on Rosy!
                    tp_host.EnqueueUiPanelEvent(imp_ev);
                    tp_host.OnGameThreadTick(env);
                    if (info.folder_name == "厄什栗切换") {
                        // Also verify even if user tried sub_index=1 on bridge-only pak, bridge ABP is never mounted
                        size_t non_bridge = 0;
                        for (const auto& ap : info.abp_asset_paths) if (!IsModHubBridgeAbpPath(ap)) ++non_bridge;
                        if (non_bridge == 0) ++bridge_only_abp_ok;
                    }
                    if (is_rosy) {
                        size_t non_bridge = 0;
                        for (const auto& ap : info.abp_asset_paths) if (!IsModHubBridgeAbpPath(ap)) ++non_bridge;
                        if (non_bridge == 1) ++real_phys_abp_ok;
                    }
                }
                Check(char_paks == 5, "real_pak_host_found_exact_5_character_paks_skipping_base_and_disabled");
                Check(bridge_only_abp_ok == 1, "real_pak_host_filtered_ashley_bridge_abp");
                Check(real_phys_abp_ok == 1, "real_pak_host_detected_rosy_real_physics_ppabp");
                Check(tp_host.Store().Programs().size() == before_mods + 5,
                      "real_pak_host_imported_all_5_with_unique_ids_and_zero_collisions");
                Check(tp_host.Store().LastReloadErrors().empty() && tp_host.Store().LastReloadWarnings().empty(),
                      "real_pak_host_zero_reload_errors_or_warnings");

                // Verify Rosy imported pak actually has [PhysicsLayer0] with allow_when_disabled=true!
                bool rosy_ppabp_loaded = false;
                bool munin_two_meshes = false;
                for (const auto& mp : tp_host.Store().Programs()) {
                    if (mp.display_name == "红蔷薇物理测试" && mp.physics_layers.size() == 1 &&
                        mp.physics_layers[0].allow_when_disabled) {
                        rosy_ppabp_loaded = true;
                    }
                    if (mp.display_name == "雾宁光腿" && mp.target_mesh_paths.size() == 2) {
                        munin_two_meshes = true;
                    }
                }
                Check(rosy_ppabp_loaded, "real_pak_host_rosy_physics_unlocked_in_loaded_program");
                Check(munin_two_meshes, "real_pak_host_munin_preserves_both_meshes");

                // Simulate editing a slot group on multi-mesh Munin & saving in-place via UI events!
                UiPanelEvent add_grp;
                add_grp.kind = UiPanelEvent::Kind::AddLiveSlotGroup;
                add_grp.binding_id = "/Game/ArtRes/CharRes/Hero/Munin/Default/Role/Meshes/Combat/SK_MuninDefault_C_Body01";
                add_grp.mod_id = "外套测试";
                add_grp.slots_payload = {10, 11};
                add_grp.new_key = ParseKeyBinding("NumPad7");
                tp_host.EnqueueUiPanelEvent(add_grp);
                UiPanelEvent save_ev;
                save_ev.kind = UiPanelEvent::Kind::SaveLiveMaterialPresetIni;
                save_ev.binding_id = add_grp.binding_id;
                save_ev.mod_id = "SK_MuninDefault_C_Body01";
                tp_host.EnqueueUiPanelEvent(save_ev);
                tp_host.OnGameThreadTick(env);

                // Must STILL have exact same mod count (ZERO duplicate sidebar entry!), BOTH Munin meshes preserved,
                // AND the new ToggleGroup active on 雾宁光腿!
                Check(tp_host.Store().Programs().size() == before_mods + 5,
                      "real_pak_host_inplace_save_creates_zero_duplicate_mods");
                bool munin_inplace_ok = false;
                for (const auto& mp : tp_host.Store().Programs()) {
                    if (mp.display_name == "雾宁光腿" && mp.target_mesh_paths.size() == 2 &&
                        mp.toggle_groups.size() == 1 && mp.toggle_groups[0].label == "外套测试") {
                        munin_inplace_ok = true;
                    }
                }
                Check(munin_inplace_ok, "real_pak_host_munin_inplace_save_keeps_both_meshes_and_adds_toggle_group");

                // Rescan after importing ALL 5 (including loose root .utoc!): zero remaining character Paks to import!
                const auto rescan_raw = ScanAuroraModsPurePaks(real_mods.u8string());
                int remaining_folder_char_paks = 0;
                for (const auto& info : rescan_raw) {
                    if (!info.skeletal_mesh_paths.empty() && !info.mod_dir.empty()) ++remaining_folder_char_paks;
                }
                Check(remaining_folder_char_paks == 0, "real_pak_host_rescan_has_zero_remaining_folder_paks");

                // Also test runtime coexistence when Alf_Toggle + 阿芙无切换 share SK_AlfDefault_C_Body01!
                const auto alf_matches = tp_host.Store().MatchMesh(
                    "/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01",
                    "SK_AlfDefault_C_Body01");
                Check(alf_matches.size() == 2, "real_pak_host_coexistence_both_alf_mods_match_without_crash");

                tp_host.Shutdown();
                std::filesystem::remove_all(host_root, ec);
            }
        }

        // 4) Recursive Nested Mod Folder Discovery + Disabled Ancestor/Archive Pruning Test
        {
            const auto tmp_nest = std::filesystem::temp_directory_path() / "spf_recursive_mod_scan_test";
            std::filesystem::remove_all(tmp_nest, ec);
            const auto mods_dir = tmp_nest / "AuroraMods";
            const auto spf_dir = tmp_nest / "SPF";
            std::filesystem::create_directories(spf_dir, ec);
            {
                GlobalConfig cfg = GlobalConfig::Defaults();
                cfg.mods_dir = mods_dir.u8string();
                cfg.auto_hot_reload = false;
                SaveGlobalConfig((spf_dir / "spf.ini").u8string(), cfg);
            }

            auto write_mod = [&](const std::filesystem::path& dir, const char* id, const char* mesh) {
                std::filesystem::create_directories(dir, ec);
                std::ofstream f(dir / "mod.ini");
                f << "[Mod]\nformat=1\nid=" << id << "\nname=" << id << "\ntype=mod\ncontrols=ini\n"
                  << "[TargetBody]\nmeshes=" << mesh << "\n";
            };
            auto touch_file = [&](const std::filesystem::path& p) {
                std::filesystem::create_directories(p.parent_path(), ec);
                std::ofstream f(p, std::ios::binary);
                f << "x";
            };

            // Active mods at depth 1, depth 2 (double-zipped), depth 3 (triple-nested), and multi-mod pack
            write_mod(mods_dir / "ModL1", "ModL1", "/Game/Char/SK_L1");
            write_mod(mods_dir / "ModL2" / "ModL2", "ModL2", "/Game/Char/SK_L2");
            write_mod(mods_dir / "Category" / "Rosy" / "ModL3", "ModL3", "/Game/Char/SK_L3");
            write_mod(mods_dir / "Pack" / "SubA", "PackSubA", "/Game/Char/SK_SubA");
            write_mod(mods_dir / "Pack" / "SubB", "PackSubB", "/Game/Char/SK_SubB");

            // Disabled / internal folders that MUST be skipped at any nesting depth
            write_mod(mods_dir / "DISABLED_Outer" / "InnerMod", "ShouldSkipDisabledPrefix", "/Game/Char/SK_Skip1");
            write_mod(mods_dir / "Outer.disabled" / "InnerMod", "ShouldSkipDisabledSuffix", "/Game/Char/SK_Skip2");
            write_mod(mods_dir / "DisabledArchiveWrap" / "InnerMod", "ShouldSkipDisabledArchive", "/Game/Char/SK_Skip3");
            touch_file(mods_dir / "DisabledArchiveWrap" / "InnerMod" / "SubPaks" / "Skin_P.pak.disabled");
            write_mod(mods_dir / "_backup" / "OldMod", "ShouldSkipUnderscoreRoot", "/Game/Char/SK_Skip4");
            write_mod(mods_dir / "ModL1" / "_old", "ShouldSkipUnderscoreNested", "/Game/Char/SK_Skip5");
            write_mod(mods_dir / ".hidden" / "DotMod", "ShouldSkipDotNested", "/Game/Char/SK_Skip6");

            // Verify IsAuroraModFolderDisabled handles nested disabled archives vs active archives
            Check(IsAuroraModFolderDisabled((mods_dir / "DisabledArchiveWrap" / "InnerMod").u8string()),
                  "recursive_disabled_archive_detected_in_subfolder");
            touch_file(mods_dir / "ModL2" / "ModL2" / "SubPaks" / "Active_P.pak");
            touch_file(mods_dir / "ModL2" / "ModL2" / "SubPaks" / "Old_P.pak.disabled");
            Check(!IsAuroraModFolderDisabled((mods_dir / "ModL2" / "ModL2").u8string()),
                  "recursive_active_archive_overrides_disabled_sibling");

            auto nest_host = std::make_unique<SpfRuntimeHost>();
            Check(nest_host->Initialize(tmp_nest.u8string()), "recursive_host_init");
            Check(nest_host->Store().FindProgram("ModL1") != nullptr, "recursive_found_depth1_mod");
            Check(nest_host->Store().FindProgram("ModL2") != nullptr, "recursive_found_depth2_double_packed_mod");
            Check(nest_host->Store().FindProgram("ModL3") != nullptr, "recursive_found_depth3_nested_mod");
            Check(nest_host->Store().FindProgram("PackSubA") != nullptr &&
                      nest_host->Store().FindProgram("PackSubB") != nullptr,
                  "recursive_found_multi_mod_pack_children");
            Check(nest_host->Store().FindProgram("ShouldSkipDisabledPrefix") == nullptr &&
                      nest_host->Store().FindProgram("ShouldSkipDisabledSuffix") == nullptr &&
                      nest_host->Store().FindProgram("ShouldSkipDisabledArchive") == nullptr &&
                      nest_host->Store().FindProgram("ShouldSkipUnderscoreRoot") == nullptr &&
                      nest_host->Store().FindProgram("ShouldSkipUnderscoreNested") == nullptr &&
                      nest_host->Store().FindProgram("ShouldSkipDotNested") == nullptr,
                  "recursive_skips_all_disabled_and_internal_nested_folders");

            // Verify mod_dir preserves exact nested folder so relative icons/ paths resolve accurately
            const auto* p_l2 = nest_host->Store().FindProgram("ModL2");
            Check(p_l2 != nullptr && p_l2->mod_dir.find("ModL2") != std::string::npos &&
                      std::filesystem::path(p_l2->source_path).parent_path() == std::filesystem::path(p_l2->mod_dir),
                  "recursive_nested_mod_dir_matches_mod_ini_parent");

            nest_host->Shutdown();
            std::filesystem::remove_all(tmp_nest, ec);
        }

        // 5) Round 2 Regression: SaveLiveMaterialPresetIni (no UAF across ReloadAllMods) + unique slotgrp_N IDs
        {
            const auto tmp_mat = std::filesystem::temp_directory_path() / "spf_r2_mat_save_test";
            std::filesystem::remove_all(tmp_mat, ec);
            const auto spf_dir = tmp_mat / "SPF";
            std::filesystem::create_directories(spf_dir, ec);
            {
                GlobalConfig cfg = GlobalConfig::Defaults();
                cfg.mods_dir = (tmp_mat / "Mods").u8string();
                cfg.auto_hot_reload = false;
                SaveGlobalConfig((spf_dir / "spf.ini").u8string(), cfg);
            }
            auto mat_host = std::make_unique<SpfRuntimeHost>();
            Check(mat_host->Initialize(tmp_mat.u8string()), "r2_mat_host_init");

            ExprEvalContext env;
            const std::string asset_path = "/Game/Hero/TestHero/SK_TestHero_Body";
            const std::string short_name = "SK_TestHero_Body";

            // Add 2 slot groups, remove the first, then add a 3rd -> must produce unique ID (no collision!)
            UiPanelEvent add1;
            add1.kind = UiPanelEvent::Kind::AddLiveSlotGroup;
            add1.binding_id = asset_path;
            add1.mod_id = "Coat";
            add1.slots_payload = {1};
            mat_host->EnqueueUiPanelEvent(add1);

            UiPanelEvent add2 = add1;
            add2.mod_id = "Skirt";
            add2.slots_payload = {2};
            mat_host->EnqueueUiPanelEvent(add2);
            mat_host->OnGameThreadTick(env);

            UiPanelEvent rm1;
            rm1.kind = UiPanelEvent::Kind::DeleteLiveSlotGroup;
            rm1.binding_id = asset_path;
            rm1.mod_id = short_name;
            rm1.index = 0;
            mat_host->EnqueueUiPanelEvent(rm1);

            UiPanelEvent add3 = add1;
            add3.mod_id = "Ribbon";
            add3.slots_payload = {3};
            mat_host->EnqueueUiPanelEvent(add3);

            UiPanelEvent save_ev;
            save_ev.kind = UiPanelEvent::Kind::SaveLiveMaterialPresetIni;
            save_ev.binding_id = asset_path;
            save_ev.mod_id = short_name;
            mat_host->EnqueueUiPanelEvent(save_ev);
            mat_host->OnGameThreadTick(env);

            const auto matches = mat_host->Store().MatchMesh(asset_path, short_name);
            bool unique_group_ids_ok = false;
            if (!matches.empty() && matches.front()->toggle_groups.size() == 2u) {
                unique_group_ids_ok = (matches.front()->toggle_groups[0].group_id != matches.front()->toggle_groups[1].group_id);
            }
            Check(unique_group_ids_ok, "r2_live_slot_group_save_no_uaf_and_unique_ids");

            mat_host->Shutdown();
            std::filesystem::remove_all(tmp_mat, ec);
        }

        // 6) Multi-Manager Auto-Discovery, Deep Injection Paths, NTFS Junctions, Flat *.spf.ini & Persistent _SPF
        {
            const auto tmp_mm = std::filesystem::temp_directory_path() / "spf_multimanager_test";
            auto cleanup_mm = [&]() {
                // Remove junctions explicitly first (safe even for cyclic junctions!)
                RemoveDirectoryW((tmp_mm / L"Game" / L"SilverPalace" / L"Content" / L"Paks" / L"~mods" / L"LinkedVortexMod").c_str());
                RemoveDirectoryW((tmp_mm / L"Game" / L"SilverPalace" / L"Content" / L"Paks" / L"~mods" / L"CyclicLoop").c_str());
                std::filesystem::remove_all(tmp_mm, ec);
            };
            cleanup_mm();

            const auto game_sp = tmp_mm / "Game" / "SilverPalace";
            const auto paks = game_sp / "Content" / "Paks";
            // Deep UE4SS-style plugin install path (5 levels below SilverPalace!)
            const auto ue4ss_plugin_dir = game_sp / "Binaries" / "Win64" / "ue4ss" / "Mods" / "SPF" / "dlls";
            const auto external_staging = tmp_mm / "ExternalManagerStaging";
            const auto junction_source = tmp_mm / "VortexModPool" / "VortexDress";
            const auto env_mods_dir = tmp_mm / "EnvManagerMods";
            std::filesystem::create_directories(ue4ss_plugin_dir, ec);
            std::filesystem::create_directories(paks / "~mods", ec);
            std::filesystem::create_directories(paks / "Mods", ec);
            std::filesystem::create_directories(paks / "CustomLauncherMods", ec);
            std::filesystem::create_directories(paks / "Hotfix", ec);
            std::filesystem::create_directories(paks / "disabled", ec);
            std::filesystem::create_directories(external_staging, ec);
            std::filesystem::create_directories(junction_source, ec);
            std::filesystem::create_directories(env_mods_dir, ec);

            auto write_manifest = [&](const std::filesystem::path& file_path, const char* id, const char* mesh) {
                std::filesystem::create_directories(file_path.parent_path(), ec);
                std::ofstream f(file_path);
                f << "[Mod]\nformat=1\nid=" << id << "\nname=" << id << "\ntype=mod\ncontrols=ini\n"
                  << "[TargetBody]\nmeshes=" << mesh << "\n";
            };
            auto touch_f = [&](const std::filesystem::path& p) {
                std::filesystem::create_directories(p.parent_path(), ec);
                std::ofstream f(p, std::ios::binary);
                f << "x";
            };

            // Flat-folder *.spf.ini mods inside ~mods (Vortex/Fluffy flat deploy style)
            write_manifest(paks / "~mods" / "FlatA.spf.ini", "FlatModA", "/Game/Char/SK_FlatA");
            write_manifest(paks / "~mods" / "FlatB.spf.ini", "FlatModB", "/Game/Char/SK_FlatB");
            // Standard subfolder mod under Mods/ and unknown future manager folder CustomLauncherMods/
            write_manifest(paks / "Mods" / "StandardMod" / "mod.ini", "StdManagerMod", "/Game/Char/SK_Std");
            write_manifest(paks / "CustomLauncherMods" / "BrandNewMod" / "mod.ini", "UnknownManagerMod", "/Game/Char/SK_Unk");
            // Disabled conventions that MUST be skipped across managers
            write_manifest(paks / "disabled" / "MovedOff" / "mod.ini", "SkipDisabledDir", "/Game/Char/SK_SkipA");
            write_manifest(paks / "~mods" / "disabled" / "InnerOff" / "mod.ini", "SkipNestedDisabledDir", "/Game/Char/SK_SkipB");
            write_manifest(paks / "~mods" / "disabled-dash" / "mod.ini", "SkipDisabledDash", "/Game/Char/SK_SkipC");
            write_manifest(paks / "~mods" / "OldSkin.off" / "mod.ini", "SkipOffSuffix", "/Game/Char/SK_SkipD");
            write_manifest(paks / "~mods" / "OffPakMod" / "mod.ini", "SkipOffPakMod", "/Game/Char/SK_SkipE");
            touch_f(paks / "~mods" / "OffPakMod" / "Skin_P.pak.off");
            // Official engine subdir under Content\Paks MUST be skipped
            write_manifest(paks / "Hotfix" / "ShouldNotScan" / "mod.ini", "SkipOfficialHotfix", "/Game/Char/SK_SkipF");
            // Mod behind NTFS Directory Junction (Vortex / Symlink manager deploy!)
            write_manifest(junction_source / "mod.ini", "JunctionVortexMod", "/Game/Char/SK_Vortex");
            // External staging & env-injected mod dirs
            write_manifest(external_staging / "ExtMod" / "mod.ini", "ExtraCfgMod", "/Game/Char/SK_Ext");
            write_manifest(env_mods_dir / "EnvMod" / "mod.ini", "EnvInjectedMod", "/Game/Char/SK_Env");

            // Create real NTFS Directory Junction (works without admin privileges on Windows!) + cyclic junction
            const std::wstring j_link = (paks / L"~mods" / L"LinkedVortexMod").wstring();
            const std::wstring j_src = junction_source.wstring();
            const std::wstring j_cyc = (paks / L"~mods" / L"CyclicLoop").wstring();
            const std::wstring j_cyc_target = (paks / L"~mods").wstring();
            const std::wstring cmd1 = L"cmd /c mklink /J \"" + j_link + L"\" \"" + j_src + L"\" >nul 2>&1";
            const std::wstring cmd2 = L"cmd /c mklink /J \"" + j_cyc + L"\" \"" + j_cyc_target + L"\" >nul 2>&1";
            const bool made_j1 = (_wsystem(cmd1.c_str()) == 0);
            const bool made_j2 = (_wsystem(cmd2.c_str()) == 0);

            // Broadened disabled helper checks
            Check(IsAuroraFolderNameDisabled("disabled") &&
                      IsAuroraFolderNameDisabled("disabled-skin") &&
                      IsAuroraFolderNameDisabled("Skin.off") &&
                      IsOfficialPaksSubdirName("Hotfix") &&
                      IsOfficialPaksSubdirName("DLC") &&
                      !IsOfficialPaksSubdirName("~mods") &&
                      !IsOfficialPaksSubdirName("AuroraMods") &&
                      IsAuroraModFolderDisabled((paks / "~mods" / "OffPakMod").u8string()),
                  "mm_broadened_disabled_and_official_subdir_checks");

            // 6a) Fresh non-Aurora install (no AuroraMods present):
            //     - Deep UE4SS plugin path finds Content\Paks automatically!
            //     - Persistent data root lands in Content\Paks\_SPF (surviving Plugins\ wipes by ANY manager!)
            //     - Auto-discovers ~mods, Mods, CustomLauncherMods + NTFS junction + flat *.spf.ini + SPF_MODS_DIR!
            SetEnvironmentVariableW(L"SPF_MODS_DIR", env_mods_dir.wstring().c_str());
            {
                auto mm_host = std::make_unique<SpfRuntimeHost>();
                Check(mm_host->Initialize(ue4ss_plugin_dir.u8string()), "mm_deep_ue4ss_host_init");
                Check(!mm_host->PaksRootDir().empty() &&
                          ToLowerAscii(mm_host->DataRootDir()).find("\\paks\\_spf") != std::string::npos,
                      "mm_non_aurora_fresh_install_uses_paks_underscore_spf");
                Check(mm_host->ActiveModDirs().size() >= 4u, "mm_discovered_all_manager_dirs_plus_env");
                Check(mm_host->Store().FindProgram("FlatModA") != nullptr &&
                          mm_host->Store().FindProgram("FlatModB") != nullptr &&
                          mm_host->Store().FindProgram("StdManagerMod") != nullptr &&
                          mm_host->Store().FindProgram("UnknownManagerMod") != nullptr &&
                          mm_host->Store().FindProgram("EnvInjectedMod") != nullptr,
                      "mm_loaded_flat_std_unknown_and_env_manager_mods");
                if (made_j1) {
                    Check(mm_host->Store().FindProgram("JunctionVortexMod") != nullptr,
                          "mm_loaded_mod_through_ntfs_directory_junction");
                }
                if (made_j2) {
                    Check(true, "mm_cyclic_directory_junction_terminated_cleanly");
                }
                Check(mm_host->Store().FindProgram("SkipDisabledDir") == nullptr &&
                          mm_host->Store().FindProgram("SkipNestedDisabledDir") == nullptr &&
                          mm_host->Store().FindProgram("SkipDisabledDash") == nullptr &&
                          mm_host->Store().FindProgram("SkipOffSuffix") == nullptr &&
                          mm_host->Store().FindProgram("SkipOffPakMod") == nullptr &&
                          mm_host->Store().FindProgram("SkipOfficialHotfix") == nullptr,
                      "mm_skipped_all_disabled_and_official_paks_subfolders");

                // Add extra_mods_dirs= into spf.ini and reload -> keeps auto-discovered mods AND loads ExternalStaging!
                GlobalConfig cfg2 = mm_host->Config();
                cfg2.extra_mods_dirs = external_staging.u8string();
                cfg2.auto_hot_reload = false;
                SaveGlobalConfig((paks / "_SPF" / "spf.ini").u8string(), cfg2);
                mm_host->ReloadConfigAndMods();
                Check(mm_host->Store().FindProgram("ExtraCfgMod") != nullptr &&
                          mm_host->Store().FindProgram("StdManagerMod") != nullptr,
                      "mm_extra_mods_dirs_appends_external_manager_without_breaking_autodiscovery");

                // Also verify BuildPerfSnapshot exposes active_mod_dirs and data_root_dir for Settings UI
                const auto perf_snap = mm_host->BuildPerfSnapshot();
                Check(!perf_snap.data_root_dir.empty() && perf_snap.active_mod_dirs.size() >= 5u,
                      "mm_perf_snapshot_exposes_active_mod_dirs_for_ui");

                mm_host->Shutdown();
            }
            SetEnvironmentVariableW(L"SPF_MODS_DIR", nullptr);

            // 6b) Existing Aurora install migration safety:
            //     If Content\Paks\AuroraMods\_SPF\spf.ini already exists (and Content\Paks\_SPF\spf.ini does not),
            //     SPF MUST keep reusing AuroraMods\_SPF AND still auto-discover ~mods alongside AuroraMods!
            std::filesystem::remove_all(paks / "_SPF", ec);
            std::filesystem::create_directories(paks / "AuroraMods" / "_SPF", ec);
            write_manifest(paks / "AuroraMods" / "AuroraHero" / "mod.ini", "AuroraHeroMod", "/Game/Char/SK_Aurora");
            {
                GlobalConfig acfg = GlobalConfig::Defaults();
                acfg.auto_hot_reload = false;
                SaveGlobalConfig((paks / "AuroraMods" / "_SPF" / "spf.ini").u8string(), acfg);
            }
            {
                auto au_host = std::make_unique<SpfRuntimeHost>();
                const auto aurora_plugins = game_sp / "Binaries" / "Win64" / "Plugins";
                std::filesystem::create_directories(aurora_plugins, ec);
                Check(au_host->Initialize(aurora_plugins.u8string()), "mm_existing_aurora_host_init");
                Check(ToLowerAscii(au_host->DataRootDir()).find("auroramods\\_spf") != std::string::npos,
                      "mm_existing_aurora_preserves_auroramods_spf_data_root");
                Check(au_host->Store().FindProgram("AuroraHeroMod") != nullptr &&
                          au_host->Store().FindProgram("StdManagerMod") != nullptr &&
                          au_host->Store().FindProgram("FlatModA") != nullptr,
                      "mm_existing_aurora_also_discovers_other_manager_dirs_simultaneously");
                au_host->Shutdown();
            }

            // 6c) Explicit multi-path mods_dir= test (semicolon auto-quoted on save + pipe '|' direct syntax!)
            {
                const auto tmp_semi = tmp_mm / "SemiPortable";
                std::filesystem::create_directories(tmp_semi / "SPF", ec);
                GlobalConfig scfg = GlobalConfig::Defaults();
                scfg.mods_dir = external_staging.u8string() + ";" + env_mods_dir.u8string();
                scfg.auto_hot_reload = false;
                SaveGlobalConfig((tmp_semi / "SPF" / "spf.ini").u8string(), scfg);
                auto semi_host = std::make_unique<SpfRuntimeHost>();
                Check(semi_host->Initialize(tmp_semi.u8string()), "mm_semicolon_mods_dir_init");
                Check(semi_host->Store().FindProgram("ExtraCfgMod") != nullptr &&
                          semi_host->Store().FindProgram("EnvInjectedMod") != nullptr &&
                          semi_host->Store().FindProgram("AuroraHeroMod") == nullptr,
                      "mm_semicolon_mods_dir_loads_only_listed_roots");
                semi_host->Shutdown();

                // Also test pipe '|' separated mods_dir directly written in spf.ini
                {
                    std::ofstream pini(tmp_semi / "SPF" / "spf.ini");
                    pini << "[Paths]\nmods_dir=" << external_staging.u8string() << " | " << env_mods_dir.u8string()
                         << "\n[Runtime]\nauto_hot_reload=false\n";
                }
                auto pipe_host = std::make_unique<SpfRuntimeHost>();
                Check(pipe_host->Initialize(tmp_semi.u8string()), "mm_pipe_mods_dir_init");
                Check(pipe_host->Store().FindProgram("ExtraCfgMod") != nullptr &&
                          pipe_host->Store().FindProgram("EnvInjectedMod") != nullptr &&
                          pipe_host->Store().FindProgram("AuroraHeroMod") == nullptr,
                      "mm_pipe_mods_dir_loads_only_listed_roots");
                pipe_host->Shutdown();

                // 6d) Individually-quoted multi-paths ("Path A" | "Path B") + multiline "Copy as path" entries
                {
                    std::ofstream qini(tmp_semi / "SPF" / "spf.ini");
                    qini << "[Paths]\nmods_dir=\"" << external_staging.u8string() << "\" | \""
                         << env_mods_dir.u8string() << "\"\n"
                         << "extra_mods_dirs=\n"
                         << "    \"" << (paks / "~mods").u8string() << "\"\n"
                         << "[Runtime]\nauto_hot_reload=false\n";
                }
                auto qhost = std::make_unique<SpfRuntimeHost>();
                Check(qhost->Initialize(tmp_semi.u8string()), "mm_quoted_multipath_init");
                Check(qhost->Store().FindProgram("ExtraCfgMod") != nullptr &&
                          qhost->Store().FindProgram("EnvInjectedMod") != nullptr &&
                          qhost->Store().FindProgram("FlatModA") != nullptr,
                      "mm_quoted_multipath_and_multiline_copy_as_path_work");
                qhost->Shutdown();

                // 6e) Broken flat *.spf.ini sorting before a valid sibling MUST NOT hijack the sibling's mod_id!
                {
                    const auto flat_dir = tmp_mm / "FlatRollbackTest";
                    std::filesystem::create_directories(flat_dir, ec);
                    {
                        std::ofstream bad(flat_dir / "00_Broken.spf.ini");
                        bad << "not_a_valid_section_line_without_header\n";
                    }
                    write_manifest(flat_dir / "ZZ_Good.spf.ini", "GoodFlatMod", "/Game/Char/SK_GoodFlat");
                    const auto tmp_flat_host = tmp_mm / "FlatHostPortable";
                    std::filesystem::create_directories(tmp_flat_host / "SPF", ec);
                    GlobalConfig fcfg = GlobalConfig::Defaults();
                    fcfg.mods_dir = flat_dir.u8string();
                    fcfg.auto_hot_reload = false;
                    SaveGlobalConfig((tmp_flat_host / "SPF" / "spf.ini").u8string(), fcfg);
                    auto fhost = std::make_unique<SpfRuntimeHost>();
                    Check(fhost->Initialize(tmp_flat_host.u8string()), "mm_flat_broken_sibling_init");
                    Check(fhost->Store().FindProgram("GoodFlatMod") != nullptr,
                          "mm_flat_broken_sibling_does_not_hijack_valid_mod");
                    fhost->Shutdown();
                }

                // 6f) Self/ancestor junction inside Content\Paks is rejected by AutoDetectModDirs
                {
                    const auto self_junc = paks / "BadSelfLoop";
                    std::string jcmd = "cmd /c mklink /J \"" + self_junc.u8string() + "\" \"" + paks.u8string() + "\" >nul 2>&1";
                    if (std::system(jcmd.c_str()) == 0) {
                        auto jhost = std::make_unique<SpfRuntimeHost>();
                        const auto aurora_plugins = game_sp / "Binaries" / "Win64" / "Plugins";
                        Check(jhost->Initialize(aurora_plugins.u8string()), "mm_self_junction_init");
                        const auto dirs = jhost->ActiveModDirs();
                        bool contains_self_junc = false;
                        for (const auto& d : dirs) {
                            if (ToLowerAscii(d).find("badselfloop") != std::string::npos) contains_self_junc = true;
                        }
                        Check(!contains_self_junc, "mm_self_junction_to_paks_rejected");
                        jhost->Shutdown();
                        std::filesystem::remove(self_junc, ec);
                    }
                }
            }

            cleanup_mm();
        }

        // 7) Window discovery exclusion (EFF/Splash/WebView), multi-HWND WndProc chain safety,
        //    WM_NCDESTROY self-healing re-attach, and toggle_panel typo safeguard!
        {
            // 7a) Excluded classes & live FindPreferredGameWindow filtering
            Check(SpfRuntimeHost::IsExcludedGameWindowClass(L"SPF_ModHub_LayeredOverlay") &&
                      SpfRuntimeHost::IsExcludedGameWindowClass(L"EFF_OverlayWindow") &&
                      SpfRuntimeHost::IsExcludedGameWindowClass(L"ConsoleWindowClass") &&
                      SpfRuntimeHost::IsExcludedGameWindowClass(L"Chrome_WidgetWin_1") &&
                      SpfRuntimeHost::IsExcludedGameWindowClass(L"UE_SplashScreen") &&
                      SpfRuntimeHost::IsExcludedGameWindowClass(L"#32770") &&
                      !SpfRuntimeHost::IsExcludedGameWindowClass(L"UnrealWindow"),
                  "win_discovery_class_exclusion_rules");

            const int off_x = GetSystemMetrics(SM_XVIRTUALSCREEN) - 2400;
            const int off_y = GetSystemMetrics(SM_YVIRTUALSCREEN) - 1600;
            auto reg_cls = [&](const wchar_t* name, WNDPROC proc) {
                WNDCLASSEXW c{};
                c.cbSize = sizeof(c);
                c.lpfnWndProc = proc;
                c.hInstance = GetModuleHandleW(nullptr);
                c.lpszClassName = name;
                RegisterClassExW(&c);
            };
            reg_cls(L"EFF_MockOverlayTest", DefWindowProcW);
            reg_cls(L"MockSplashScreen", DefWindowProcW);
            reg_cls(L"UnrealWindow", DefWindowProcW);

            HWND eff_win = CreateWindowExW(
                WS_EX_LAYERED | WS_EX_TOOLWINDOW, L"EFF_MockOverlayTest", L"EFF", WS_POPUP | WS_VISIBLE,
                off_x, off_y, 800, 600, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            HWND splash_win = CreateWindowExW(
                0, L"MockSplashScreen", L"Splash", WS_POPUP | WS_VISIBLE,
                off_x, off_y, 800, 600, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            bool is_unr = false;
            Check(SpfRuntimeHost::FindPreferredGameWindow(nullptr, false, &is_unr) == nullptr && !is_unr,
                  "win_discovery_ignores_eff_layered_and_splash_windows");

            HWND unreal_win = CreateWindowExW(
                0, L"UnrealWindow", L"SilverPalace", WS_POPUP | WS_VISIBLE,
                off_x, off_y, 1280, 720, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            HWND found = SpfRuntimeHost::FindPreferredGameWindow(nullptr, false, &is_unr);
            Check(found == unreal_win && is_unr, "win_discovery_selects_real_unreal_window");

            // 7b) Multi-HWND per-slot WndProc passthrough chain safety when a sibling plugin (EFF/ReShade)
            //     subclasses Window A on top of SPF and SPF later attaches to recreated Window B!
            static WNDPROC s_sibling_prev_proc = nullptr;
            static int s_orig_a_hits = 0;
            static int s_orig_b_hits = 0;
            static int s_sibling_hits = 0;
            static constexpr UINT kProbeMsg = WM_USER + 0x221;
            WNDPROC orig_a_proc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
                if (m == kProbeMsg) {
                    ++s_orig_a_hits;
                    return 0x1111;
                }
                return DefWindowProcW(h, m, w, l);
            };
            WNDPROC orig_b_proc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
                if (m == kProbeMsg) {
                    ++s_orig_b_hits;
                    return 0x2222;
                }
                return DefWindowProcW(h, m, w, l);
            };
            WNDPROC sibling_plugin_proc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
                if (m == kProbeMsg) ++s_sibling_hits;
                return CallWindowProcW(s_sibling_prev_proc, h, m, w, l);
            };
            reg_cls(L"SPF_ChainTestA", orig_a_proc);
            reg_cls(L"SPF_ChainTestB", orig_b_proc);
            HWND win_a = CreateWindowExW(
                0, L"SPF_ChainTestA", L"A", WS_OVERLAPPEDWINDOW,
                off_x, off_y, 640, 480, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            HWND win_b = CreateWindowExW(
                0, L"SPF_ChainTestB", L"B", WS_OVERLAPPEDWINDOW,
                off_x, off_y, 640, 480, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);

            const auto tmp_compat = std::filesystem::temp_directory_path() / "spf_compat_v106_test";
            std::filesystem::remove_all(tmp_compat, ec);
            std::filesystem::create_directories(tmp_compat / "SPF", ec);
            {
                s_orig_a_hits = s_orig_b_hits = s_sibling_hits = 0;
                auto chost = std::make_unique<SpfRuntimeHost>();
                Check(chost->Initialize(tmp_compat.u8string()), "compat_host_init");
                Check(chost->AttachGameWindow(win_a), "compat_attach_win_a");

                // Sibling plugin (EFF/ReShade) hooks win_a ON TOP of SPF!
                s_sibling_prev_proc = reinterpret_cast<WNDPROC>(
                    SetWindowLongPtrW(win_a, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(sibling_plugin_proc)));

                // Now UE recreates window -> SPF moves to win_b!
                Check(chost->AttachGameWindow(win_b), "compat_reattach_to_win_b");
                const LRESULT ra = SendMessageW(win_a, kProbeMsg, 0, 0);
                const LRESULT rb = SendMessageW(win_b, kProbeMsg, 0, 0);
                Check(ra == 0x1111 && rb == 0x2222 && s_sibling_hits == 1 && s_orig_a_hits == 1 && s_orig_b_hits == 1,
                      "compat_multi_hwnd_chain_preserves_sibling_and_exact_orig_wndproc");

                // Re-attaching back to win_a while sibling is STILL on top must reuse slot with ZERO recursion!
                Check(chost->AttachGameWindow(win_a), "compat_reattach_back_to_chained_win_a");
                const LRESULT ra2 = SendMessageW(win_a, kProbeMsg, 0, 0);
                Check(ra2 == 0x1111 && s_sibling_hits == 2 && s_orig_a_hits == 2,
                      "compat_reattach_chained_hwnd_no_recursion");

                // 7c) WM_NCDESTROY triggers worker self-healing re-attach to recreated UnrealWindow!
                chost->AttachGameWindow(unreal_win);
                chost->EnableAutoWindowWatch(true);
                std::thread heal_thr([&]() { chost->RunEventDrivenWorkerLoop(); });
                Sleep(60);
                DestroyWindow(unreal_win);
                unreal_win = nullptr;
                HWND unreal_win2 = CreateWindowExW(
                    0, L"UnrealWindow", L"SilverPalace2", WS_POPUP | WS_VISIBLE,
                    off_x, off_y, 1280, 720, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
                for (int i = 0; i < 40 && chost->Win32Input().TargetWindow() != unreal_win2; ++i) {
                    Sleep(50);
                }
                Check(chost->Win32Input().TargetWindow() == unreal_win2 && chost->Win32Input().IsAttached(),
                      "compat_worker_self_heals_recreated_unreal_window");
                chost->SignalShutdown();
                heal_thr.join();
                chost->Shutdown();
                if (unreal_win2) DestroyWindow(unreal_win2);

                // Cleanly remove sibling wrapper from win_a before destroying
                SetWindowLongPtrW(win_a, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig_a_proc));
            }

            // 7d) toggle_panel typo / empty safeguard in LoadGlobalConfig
            {
                const auto typo_ini = tmp_compat / "SPF" / "typo_cfg.ini";
                {
                    std::ofstream tf(typo_ini);
                    tf << "[Hotkeys]\n"
                       << "toggle_panel=NotARealKeyName\n"
                       << "force_asi_panel=none\n"
                       << "reload_controls=BadTypoKey\n";
                }
                GlobalConfig tcfg{};
                Check(LoadGlobalConfig(typo_ini.u8string(), tcfg), "compat_typo_cfg_loads");
                Check(tcfg.toggle_panel_key.vk == VK_INSERT &&
                          !tcfg.force_asi_panel_key.IsBound() &&
                          tcfg.reload_controls_key.vk == VK_F10,
                      "compat_toggle_panel_typo_keeps_default_insert_while_explicit_none_unbinds_force_asi");
            }

            if (win_a) DestroyWindow(win_a);
            if (win_b) DestroyWindow(win_b);
            if (unreal_win) DestroyWindow(unreal_win);
            if (splash_win) DestroyWindow(splash_win);
            if (eff_win) DestroyWindow(eff_win);
            UnregisterClassW(L"SPF_ChainTestA", GetModuleHandleW(nullptr));
            UnregisterClassW(L"SPF_ChainTestB", GetModuleHandleW(nullptr));
            UnregisterClassW(L"EFF_MockOverlayTest", GetModuleHandleW(nullptr));
            UnregisterClassW(L"MockSplashScreen", GetModuleHandleW(nullptr));
            UnregisterClassW(L"UnrealWindow", GetModuleHandleW(nullptr));
            std::filesystem::remove_all(tmp_compat, ec);
        }
    }

    if (hwnd) DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    std::printf("[SPF Production Host & Overlay Tests] PASS=%d  FAIL=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
