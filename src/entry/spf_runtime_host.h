#pragma once

#include "assets/spf_iostore_scanner.h"
#include "assets/spf_resource_manager.h"
#include "core/spf_config.h"
#include "core/spf_input_router.h"
#include "core/spf_state_store.h"
#include "entry/spf_overlay_window.h"
#include "entry/spf_win32_input.h"
#include "ue/spf_ue54_hooks.h"
#include "ue/spf_ue54_live_bridge.h"
#include "ue/spf_ue_runtime.h"
#include "ui/spf_ui_orchestrator.h"
#include "ui/spf_ui_panel.h"

#include <mutex>
#include <string>
#include <vector>

namespace spf {

// Central SPF Runtime Coordinator (strictly enforces RenderThread <-> GameThread isolation):
//   - Scans configured AuroraMods/<ModDir>/mod.ini (auto-probes ..\..\..\Content\Paks\AuroraMods)
//   - Binds live UE 5.4 reflection bridge (IUeEngineBackend + IUeUmgBackend)
//   - Orchestrates author UMG Shells/Pages/Overlays with EFF-style offscreen D3D11 layered window (ZERO DX12 hook!)
//   - Persists _SPF/state.ini, _SPF/spf.ini, and structured _SPF/spf.log cleanly
class SpfRuntimeHost {
public:
    bool Initialize(const std::string& plugin_root_dir);
    void Shutdown(bool allow_ue_calls = true);

    // Bind live UE 5.4 reflection pointers (from offsets INI or external Aurora/UE4SS host).
    bool BindUeSymbols(const Ue54SymbolTable& symbols);

    // Deferred post-window Tier 3/4 auto-discovery (AOB + compiler-independent .data/.bss structural scan).
    bool TryAutoDiscoverLiveUeSymbols();

    // Attach Win32 raw key/focus hook to the game window.
    bool AttachGameWindow(HWND hwnd);

    // Enable automatic live UnrealWindow discovery & self-healing re-attach in RunEventDrivenWorkerLoop().
    void EnableAutoWindowWatch(bool enabled) {
        auto_window_watch_enabled_.store(enabled, std::memory_order_release);
    }

    // Locate the current process's real UE game window (strictly excluding SPF/EFF layered overlays,
    // UE4SS consoles, splash screens, WebView2/SDK popups, and modal dialogs).
    static bool IsExcludedGameWindowClass(std::wstring_view class_name);
    static HWND FindPreferredGameWindow(
        HWND exclude_hwnd = nullptr,
        bool allow_fallback = false,
        bool* out_is_unreal = nullptr);

    // Discover & attach to the preferred game window (also starts/retargets the layered overlay window).
    bool EnsureBestGameWindowAttached(bool allow_fallback = false);

    // Start EFF-style dedicated UI thread (offscreen D3D11 + UpdateLayeredWindow; ZERO DX12 game hook!).
    bool StartOverlayWindow(HWND game_hwnd) { return overlay_window_.Start(this, game_hwnd); }

    // Coalesced GameThread tick request via UnrealWindow's Win32 message queue.
    void RequestGameThreadPump() { win32_input_.RequestGameThreadPump(); }

    // Scan AuroraMods & global logic mods, compile mod.ini v1 programs, publish F10 generation.
    ReloadReport ReloadAllMods();

    // Reload spf.ini + all mods (used by automatic directory watcher & deferred F10 sync with Aurora).
    ReloadReport ReloadConfigAndMods();

    // Thread-safe panel geometry/UI state memory helpers (persisted atomically in state.ini).
    PanelPersistedMemory GetPanelMemorySnapshot() const;
    void NotifyPanelGeometryChanged(int pos_x, int pos_y, int width, int height);

    // Thread-safe deferred reload scheduling & async debounced state.ini / spf.ini persistence (0 GameThread disk I/O!)
    void ScheduleDeferredReload(uint32_t delay_ms);
    void SchedulePostBindVerify(uint32_t delay_ms = 150u, int shots = 2);
    void MarkStateDirty(uint32_t debounce_ms = 1000u);
    void FlushStateSaveIfDue(uint64_t now_ms, bool force_sync = false);
    void MarkConfigDirty(uint32_t debounce_ms = 250u);
    void FlushConfigSaveIfDue(uint64_t now_ms, bool force_sync = false);
    void WakeWorker();
    void SignalShutdown();

    // Pure event-driven worker loop: WaitForMultipleObjects on kernel directory notifications,
    // debounced async state saves, F10 reload timers, and on-demand high-freq animation pumps (INFINITE idle sleep!).
    void RunEventDrivenWorkerLoop();

    // True only when a native UE UMG Shell is mounted AND ui_frontend allows it ("umg_shell" or "auto").
    bool IsUsingUmgAsMainPanel() const;

    // Called from SpfOverlayWindow UI thread (single-threaded ImGui context; zero DX12 lock!).
    void RenderStandalonePanelFrame();

    // Called from SpfOverlayWindow UI thread on [X] / F8 / ESC close.
    void SetPanelOpenFromUi(bool open);

    uint64_t UiRevision() const { return ui_revision_.load(std::memory_order_acquire); }
    uint64_t PublishedPanelRevision() const { return published_panel_rev_atomic_.load(std::memory_order_acquire); }
    void BumpUiRevision() { ui_revision_.fetch_add(1, std::memory_order_acq_rel); }
    void GetFastGlobalKeysSnapshot(
        KeyBindingSpec& out_toggle,
        KeyBindingSpec& out_force_asi,
        KeyBindingSpec& out_reload,
        KeyBindingSpec& out_pause) const {
        std::lock_guard<std::mutex> ev_lk(event_mutex_);
        out_toggle = fast_global_keys_.toggle_panel_key;
        out_force_asi = fast_global_keys_.force_asi_panel_key;
        out_reload = fast_global_keys_.reload_controls_key;
        out_pause = fast_global_keys_.toggle_global_pause_key;
    }
    bool NeedsHighFreqTick() const { return high_freq_tick_.load(std::memory_order_acquire); }
    uint32_t HighFreqIntervalMs() const { return high_freq_interval_ms_.load(std::memory_order_acquire); }
    bool NeedsFallbackDiscovery() const {
        return discovery_interval_ms_.load(std::memory_order_acquire) != 0;
    }
    SpfPerfSnapshot BuildPerfSnapshot(bool include_paths = true) const;

    // Called from GameThread tick: drains queued UI/input commands and applies UE appearance safely.
    void OnGameThreadTick(const ExprEvalContext& env_ctx);

    // Thread-safe enqueue from UI panel / tests into GameThread tick.
    void EnqueueUiPanelEvent(UiPanelEvent ev) {
        {
            std::lock_guard<std::mutex> ev_lk(event_mutex_);
            pending_ui_events_.push_back(std::move(ev));
        }
        BumpUiRevision();
        win32_input_.RequestGameThreadPump();
    }

    // Thread-safe lock-free WndProc pre-filter: skips 99% of unbound gameplay keys (WASD/Shift/Space/1-4)
    // in ~1ns with ZERO GetAsyncKeyState syscalls and ZERO runtime_mutex_ contention!
    bool IsVkWatchedFast(uint32_t vk, bool pressed) const {
        if (vk == 0 || vk >= 256) return false;
        if (watched_vks_[vk].load(std::memory_order_relaxed) != 0) return true;
        if (!pressed && queued_key_down_fast_[vk].load(std::memory_order_relaxed) != 0) return true;
        return vk == VK_ESCAPE && panel_.IsOpen();
    }
    void RecordWndProcKeyFastSkip() { wndproc_key_fast_skips_.fetch_add(1, std::memory_order_relaxed); }
    uint64_t WndProcKeyFastSkips() const { return wndproc_key_fast_skips_.load(std::memory_order_relaxed); }
    void RebuildWatchedVkTable();

    // Thread-safe enqueue from Win32 WndProc (ZERO UObject mutations on WndProc thread!).
    // Returns true if this key matches a reserved global SPF hotkey and should be swallowed immediately.
    bool EnqueueRawKeyEvent(
        uint32_t vk,
        bool pressed,
        uint8_t modifiers,
        bool* queued = nullptr,
        bool from_overlay = false);

    // Direct GameThread key processor (consumed inside OnGameThreadTick & offline tests).
    bool OnRawKeyEvent(
        uint32_t vk,
        bool pressed,
        uint8_t modifiers,
        const ExprEvalContext& env_ctx,
        bool allow_unfocused_global = false);

    // ProcessEvent hook entrypoints forwarded to live UE 5.4 reflection bridge.
    bool OnPreProcessEvent(void* uobj, void* ufunc, void* params) {
        LiveBridgeContext ctx{store_, ue_runtime_, ui_orchestrator_, config_, &runtime_mutex_};
        return ue_bridge_.OnPreProcessEvent(uobj, ufunc, params, ctx);
    }
    void OnPostProcessEvent(void* uobj, void* ufunc, void* params) {
        LiveBridgeContext ctx{store_, ue_runtime_, ui_orchestrator_, config_, &runtime_mutex_};
        ue_bridge_.OnPostProcessEvent(uobj, ufunc, params, ctx);
    }

    std::recursive_mutex& RuntimeMutex() { return runtime_mutex_; }

    SpfStateStore& Store() { return store_; }
    SpfResourceManager& Resources() { return resources_; }
    SpfModHubPanel& Panel() { return panel_; }
    SpfUiOrchestrator& UiOrchestrator() { return ui_orchestrator_; }
    SpfUeRuntime& UeRuntime() { return ue_runtime_; }
    SpfUe54LiveBridge& UeBridge() { return ue_bridge_; }
    SpfInputRouter& InputRouter() { return input_router_; }
    SpfOverlayWindow& OverlayWindow() { return overlay_window_; }
    SpfUe54ClassVTableHooker& UeVTableHooker() { return ue_vtable_hooker_; }
    SpfWin32InputHook& Win32Input() { return win32_input_; }
    const GlobalConfig& Config() const { return config_; }
    const std::string& DataRootDir() const { return data_root_dir_; }
    const std::string& PaksRootDir() const { return paks_root_dir_; }
    std::vector<std::string> ActiveModDirs() const {
        std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
        return active_mod_dirs_;
    }
    GlobalConfig GetConfigSnapshot() const {
        std::lock_guard<std::recursive_mutex> lk(runtime_mutex_);
        return config_;
    }

private:
    std::string ResolveDataPath(const std::string& maybe_rel) const;
    std::string ResolvePluginPath(const std::string& maybe_rel) const;
    std::string AutoDetectPaksRootDir() const;
    std::vector<std::string> AutoDetectModDirs() const;
    std::vector<std::string> ResolveAllModScanDirs(const GlobalConfig& cfg) const;
    std::string AutoDetectAuroraModsDir() const;
    void SyncLiveBridgeBindings();
    void ActivateVerifiedBridge(const Ue54SymbolVerificationReport& report);
    void ReassertCameraAntiFadeIfEnabled(bool force = false);
    void ReassertHideUidIfEnabled(bool force_rescan = false, bool bypass_throttle = false);
    void RefreshRuntimeWakeAndPointerStateLocked();
    bool SaveGlobalConfigAndSuppressWatchLocked();
    void PublishPanelSnapshotLocked(bool refresh_physics = true);
    void PublishMaterialsSnapshotOnlyLocked();
    void ApplyDiscoveredThirdPartyPaksLocked(const std::vector<DiscoveredPakArchiveInfo>& discovered);
    void FlushPendingAsyncIoTasksOnWorker();
    uint64_t binding_revision_ = 0;
    bool publish_on_bind_ = false;
    bool pending_deferred_bridge_activation_ = false;
    Ue54SymbolVerificationReport pending_bridge_report_{};

    void ReloadGameProfile();
    struct StagedReloadBatch {
        bool has_config = false;
        GlobalConfig config = GlobalConfig::Defaults();
        bool has_game_profile = false;
        GameProfileConfig game_profile{};
        std::vector<std::string> mod_scan_dirs;
        std::vector<ModProgram> candidates;
        std::unordered_map<std::string, std::string> dir_to_mod_id;
    };
    std::vector<ModProgram> ScanAndCompileModCandidates(
        const std::vector<std::string>& mods_dirs,
        const std::string& custom_dir,
        const std::string& logic_dir,
        std::unordered_map<std::string, std::string>& io_dir_to_mod_id,
        const GameProfileConfig* game_profile = nullptr) const;
    ReloadReport CommitCompiledCandidatesLocked(
        std::vector<ModProgram> candidates,
        const std::unordered_map<std::string, std::string>* updated_dir_map = nullptr);
    void PrepareBackgroundReload(std::vector<std::string>* out_scan_dirs = nullptr);
    ReloadReport CommitStagedReloadOnGameThreadLocked();
    void RefreshMaterialInspectorSnapshotOnGameThread(
        UeComponentHandle preferred_comp = 0,
        const std::string& preferred_mod_id = {});
    std::vector<UeComponentHandle> ResolveMaterialEditTargets(
        UeComponentHandle primary_comp,
        std::string_view asset_path,
        bool sync_same_asset) const;
    std::string ResolveCustomProfileIniPath(std::string_view short_name, std::string& out_mod_id) const;
    CustomMeshProfileDraft& GetOrLoadMeshProfileDraft(
        const std::string& asset_path,
        const std::string& short_name);
    void SyncDraftIntoInspectorSnapshot(const std::string& asset_path, const std::string& short_name);
    bool SaveLiveMaterialEditsToCustomIni(
        UeComponentHandle comp_handle,
        const std::string& asset_path,
        const std::string& short_name);
    bool DeleteLiveMeshCustomIni(const std::string& asset_path, const std::string& short_name);
    const ModProgram* FindImportedPakProgramForAsset(std::string_view asset_path, std::string_view short_name) const;
    void ScanThirdPartyPaksLocked();
    bool ImportThirdPartyPakLocked(const std::string& target_path, bool enable_ppabp);
    bool ExportDiagnosticsSnapshotLocked();

    std::string plugin_root_dir_;
    std::string paks_root_dir_; // Auto-discovered <Game>\...\Content\Paks (dual-anchored on plugin dir + game exe)
    std::string data_root_dir_; // Manager-safe persistent dir: <AuroraMods>\_SPF, <Paks>\_SPF, or portable <PluginDir>\SPF
    std::vector<std::string> active_mod_dirs_; // Currently resolved/scanned mod manager roots (deduplicated)
    std::string config_ini_path_;
    std::string state_file_path_;
    std::string offsets_ini_path_;
    std::string game_profile_ini_path_;
    std::string log_file_path_;
    GlobalConfig config_ = GlobalConfig::Defaults();
    GameProfileConfig game_profile_{};

    SpfStateStore store_;
    SpfResourceManager resources_;
    SpfInputRouter input_router_;
    SpfModHubPanel panel_;
    SpfUiOrchestrator ui_orchestrator_;
    SpfUeRuntime ue_runtime_;
    SpfUe54LiveBridge ue_bridge_;
    SpfUe54ClassVTableHooker ue_vtable_hooker_;
    Ue54DiscoveredCdos discovered_cdos_{};
    LiveBridgeContext live_bridge_ctx_{store_, ue_runtime_, ui_orchestrator_, config_, &runtime_mutex_};
    SpfOverlayWindow overlay_window_;
    SpfWin32InputHook win32_input_;
    HANDLE shutdown_event_ = nullptr;
    HANDLE worker_wake_event_ = nullptr;
    std::atomic<uint64_t> ui_revision_{1};
    std::atomic<uint64_t> scheduled_reload_due_ms_{0};
    std::atomic<bool> deferred_reload_ready_{false};
    std::atomic<uint64_t> post_bind_verify_due_ms_{0};
    std::atomic<int> post_bind_verify_remaining_{0};
    std::atomic<bool> post_bind_verify_ready_{false};
    std::atomic<bool> uid_post_bind_bypass_throttle_{false};
    std::atomic<uint64_t> self_cfg_suppress_until_ms_{0};
    std::atomic<uint64_t> self_mod_write_suppress_until_ms_{0};
    std::atomic<bool> worker_loop_active_{false};
    std::atomic<bool> auto_window_watch_enabled_{false};
    std::atomic<bool> attached_to_unreal_window_{false};
    std::atomic<bool> bg_pak_scan_requested_{false};
    std::atomic<bool> bg_pak_scan_ready_{false};
    std::atomic<bool> state_dirty_{false};
    std::atomic<uint64_t> state_save_due_ms_{0};
    std::atomic<bool> config_dirty_{false};
    std::atomic<uint64_t> config_save_due_ms_{0};
    std::atomic<bool> initial_bind_pending_{false};
    std::atomic<bool> pending_map_transition_{false};
    std::atomic<bool> pending_cutscene_resync_{false};
    std::atomic<bool> pending_cutscene_val_{false};
    std::atomic<bool> pending_reassert_antifade_uid_{false};
    // Published by the game thread. The worker need not read mutable UE objects or hook state.
    std::atomic<uint32_t> discovery_interval_ms_{0};
    uint64_t next_discovery_ms_ = 0;
    std::atomic<bool> high_freq_tick_{false};
    std::atomic<uint32_t> high_freq_interval_ms_{0};
    std::atomic<bool> auto_hot_reload_cached_{true};
    std::array<std::atomic<uint8_t>, 256> watched_vks_{};
    std::array<std::atomic<uint8_t>, 256> queued_key_down_fast_{};
    std::atomic<uint64_t> wndproc_key_fast_skips_{0};

    struct FastGlobalKeyTable {
        KeyBindingSpec toggle_panel_key;
        KeyBindingSpec force_asi_panel_key;
        KeyBindingSpec toggle_global_pause_key;
        KeyBindingSpec reload_controls_key;
        bool swallow_reload_key = false;
    };

    struct QueuedRawKeyEvent {
        uint32_t vk = 0;
        bool pressed = false;
        uint8_t modifiers = 0;
        bool from_overlay = false;
    };

    struct PerfTelemetryStats {
        uint64_t last_spike_log_ms = 0;
        std::atomic<uint64_t> event_ticks{0};
        std::atomic<uint64_t> last_tick_us{0};
        std::atomic<uint64_t> total_tick_us{0};
        std::atomic<uint64_t> max_tick_us{0};
    };

    mutable std::recursive_mutex runtime_mutex_;   // Lock order 1: serializes store_/ue_runtime_ across GameThread & Worker
    mutable std::mutex event_mutex_;               // Lock order 2 (leaf): WndProc key/UI event queue & fast hotkey table
    FastGlobalKeyTable fast_global_keys_{};
    std::array<bool, 256> queued_key_down_{};
    std::vector<QueuedRawKeyEvent> pending_raw_keys_;
    std::vector<UiPanelEvent> pending_ui_events_;
    LiveMaterialInspectorSnapshot mat_inspector_snap_;
    ThirdPartyPakScanSnapshot third_party_pak_snap_;

    // Immutable UI snapshot published on GameThread (triple-buffered so ModPrograms & 31-slot materials
    // are NEVER deep-copied during slider drags; UI thread reads shared_ptr in ~10ns with ZERO runtime_mutex_ hold!)
    struct PanelSnapshot {
        uint64_t revision = 0;
        uint64_t acked_ui_event_seq = 0;
        SpfStateStore state;
        SpfInputRouter input_router;
        GlobalConfig config;
        std::shared_ptr<const GameProfileConfig> game_profile;
        std::shared_ptr<const std::unordered_map<std::string, EntityCountSummary>> counts;
        std::shared_ptr<const std::vector<PhysicsComponentDiagnostic>> physics;
        std::shared_ptr<const LiveMaterialInspectorSnapshot> materials;
        std::shared_ptr<const ThirdPartyPakScanSnapshot> third_party_paks;
        SpfPerfSnapshot perf;
    };
    struct UiFocusSnapshot {
        SpfNavTab active_nav_tab{};
        SpfModInnerTab active_inner_tab{};
        std::string selected_mod_id;
    };
    mutable std::mutex panel_snapshot_mu_;
    std::array<std::shared_ptr<PanelSnapshot>, 3> panel_snap_pool_;
    std::shared_ptr<const GameProfileConfig> cached_game_profile_snap_;
    std::shared_ptr<const std::unordered_map<std::string, EntityCountSummary>> cached_counts_snap_;
    uint64_t cached_counts_rev_ = 0;
    std::shared_ptr<const std::vector<PhysicsComponentDiagnostic>> cached_physics_snap_;
    std::shared_ptr<const LiveMaterialInspectorSnapshot> cached_materials_snap_;
    std::shared_ptr<const ThirdPartyPakScanSnapshot> cached_third_party_snap_;
    std::shared_ptr<const PanelSnapshot> published_panel_snapshot_;
    std::shared_ptr<const LiveMaterialInspectorSnapshot> published_materials_override_;
    uint64_t published_materials_override_rev_ = 0;
    uint64_t published_materials_override_ack_ = 0;
    uint64_t published_panel_revision_ = 0;
    std::atomic<uint64_t> published_panel_rev_atomic_{0};
    uint64_t acked_ui_event_seq_ = 0;
    uint64_t last_anim_ui_refresh_ms_ = 0;
    UiFocusSnapshot ui_focus_snapshot_{};
    PanelSnapshot ui_thread_scratch_snapshot_;
    bool ui_pending_opacity_commit_ = false;
    float ui_pending_opacity_value_ = 0.88f;
    std::string pending_import_status_msg_;
    std::unordered_map<std::string, CustomMeshProfileDraft> live_mesh_drafts_; // low asset_path -> editable draft
    std::unordered_map<std::string, std::string> dir_to_mod_id_;               // low mod_dir -> last valid mod_id (dir-keyed rollback!)
    std::mutex staged_reload_mu_;
    std::unique_ptr<StagedReloadBatch> staged_reload_;
    std::mutex bg_io_mu_;
    std::string pending_diag_dump_path_;
    std::string pending_diag_dump_text_;
    std::vector<std::string> bg_pak_scan_mods_dirs_;
    std::vector<DiscoveredPakArchiveInfo> staged_pak_scan_results_;
    mutable std::mutex self_cfg_stamp_mu_;
    std::pair<uint64_t, int64_t> self_cfg_stamp_{0, 0};
    uint64_t last_antifade_reassert_ms_ = 0;
    uint64_t last_hide_uid_reassert_ms_ = 0;
    uint64_t last_periodic_purge_ms_ = 0;
    PerfTelemetryStats perf_stats_{};
    bool prev_in_cutscene_ = false;
    std::atomic<bool> initialized_{false};
};

} // namespace spf
