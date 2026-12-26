#pragma once

#include "core/spf_config.h"
#include "core/spf_state_store.h"
#include "core/spf_types.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace spf {

struct KeyConflictInfo {
    std::string mod_id;
    std::string binding_id;
    std::string label;
    KeyBindingSpec binding;
    std::string conflicts_with;
};

struct InputDispatchResult {
    bool toggle_panel_requested = false;
    bool force_asi_panel_requested = false;
    bool reload_controls_requested = false;
    bool toggle_global_pause_requested = false;
    bool consumed = false;
    std::vector<RuntimeCommand> commands;
};

// EFF-hardened global input router:
//   - Bypasses UE UIOnly / DisableInput by reading raw physical key events
//   - Tracks focus loss / panel open / text input without phantom key triggers on refocus
//   - Arbitrates global reserved hotkeys (F8 / F10 / F11) & detects cross-mod conflicts
class SpfInputRouter {
public:
    SpfInputRouter() = default;
    SpfInputRouter(const SpfInputRouter& o)
        : cfg_(o.cfg_),
          focused_(o.focused_.load(std::memory_order_acquire)),
          panel_open_(o.panel_open_.load(std::memory_order_acquire)),
          text_input_active_(o.text_input_active_.load(std::memory_order_acquire)),
          focus_clear_epoch_(o.focus_clear_epoch_.load(std::memory_order_acquire)),
          applied_clear_epoch_(o.applied_clear_epoch_),
          key_down_(o.key_down_),
          key_down_mods_(o.key_down_mods_),
          active_hold_anims_(o.active_hold_anims_),
          active_hold_count_(o.active_hold_count_.load(std::memory_order_acquire)) {}
    SpfInputRouter& operator=(const SpfInputRouter& o) {
        if (this != &o) {
            cfg_ = o.cfg_;
            focused_.store(o.focused_.load(std::memory_order_acquire), std::memory_order_release);
            panel_open_.store(o.panel_open_.load(std::memory_order_acquire), std::memory_order_release);
            text_input_active_.store(o.text_input_active_.load(std::memory_order_acquire), std::memory_order_release);
            focus_clear_epoch_.store(o.focus_clear_epoch_.load(std::memory_order_acquire), std::memory_order_release);
            applied_clear_epoch_ = o.applied_clear_epoch_;
            key_down_ = o.key_down_;
            key_down_mods_ = o.key_down_mods_;
            active_hold_anims_ = o.active_hold_anims_;
            active_hold_count_.store(o.active_hold_count_.load(std::memory_order_acquire), std::memory_order_release);
        }
        return *this;
    }

    void SetGlobalConfig(const GlobalConfig& cfg);
    void SetWindowFocused(bool focused);
    void SetPanelOpen(bool open);
    void SetTextInputActive(bool active);
    bool IsWindowFocused() const { return focused_.load(std::memory_order_acquire); }
    bool IsPanelOpen() const { return panel_open_.load(std::memory_order_acquire); }
    bool IsTextInputActive() const { return text_input_active_.load(std::memory_order_acquire); }
    bool HasAnyActiveHold() const { return active_hold_count_.load(std::memory_order_acquire) != 0; }
    bool HasActiveHoldForVk(uint32_t vk) const;
    // Releases any active KeyTriggerType::Hold animations when focus is lost, panel opens, or pausing.
    void ReleaseAllHoldAnimations(SpfStateStore& store, std::vector<RuntimeCommand>& out_cmds);
    void ConsumeFocusLostHoldReleases(SpfStateStore& store, std::vector<RuntimeCommand>& out_cmds);

    // Process a physical key transition (vk = Win32 VK_*, pressed = true on down, false on up).
    // active_mod_ids limits character-mod hotkeys to mods present/rendered in current scene;
    // preferred_world_mod_ids prioritizes player/World characters over unrelated NPCs when hotkey_conflict_policy=world_first.
    InputDispatchResult OnKeyEvent(
        uint32_t vk,
        bool pressed,
        uint8_t modifiers,
        SpfStateStore& store,
        const ExprEvalContext& env_ctx,
        const std::unordered_set<std::string>* active_mod_ids = nullptr,
        const std::unordered_set<std::string>* preferred_world_mod_ids = nullptr,
        bool allow_unfocused_global = false);

    // Unified global shortcut overlap rule (mirrors EFF EiemShortcutOverlapsGlobal):
    //   - Unmodified global key reserves the entire VK across all modifiers
    //   - Modified global key reserves exact (vk, modifiers) match
    static bool OverlapsGlobalShortcut(const KeyBindingSpec& candidate, const KeyBindingSpec& global_key);

    std::vector<KeyConflictInfo> FindConflicts(const SpfStateStore& store) const;

private:
    GlobalConfig cfg_ = GlobalConfig::Defaults();
    std::atomic<bool> focused_{true};
    std::atomic<bool> panel_open_{false};
    std::atomic<bool> text_input_active_{false};
    std::atomic<uint32_t> focus_clear_epoch_{0};
    uint32_t applied_clear_epoch_ = 0;
    std::array<uint8_t, 256> key_down_{};
    std::array<uint8_t, 256> key_down_mods_{};
    struct ActiveHoldAnim {
        uint32_t vk = 0;
        std::string mod_id;
        std::string anim_id;
    };
    std::vector<ActiveHoldAnim> active_hold_anims_;
    std::atomic<uint32_t> active_hold_count_{0};
};

} // namespace spf
