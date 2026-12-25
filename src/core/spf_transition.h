#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace spf {

struct ActiveSectionTransition {
    uintptr_t component = 0;
    int section_index = 0;
    std::string transition_id;
    std::string progress_param;
    std::string dissolve_parent_path; // Optional built-in/custom dissolve parent MI (cloned on start, restored on show finish)
    bool has_edge_color = false;
    std::string edge_color_param;
    std::array<float, 4> edge_color = {1.2f, 2.42f, 5.0f, 1.0f};
    bool reverse_direction = false;
    double from_value = 0.0;
    double to_value = 1.0;
    double duration = 0.5;
    double progress = 0.0; // Normalized 0.0 (visible/start) .. 1.0 (hidden/end)
    bool target_visible = true;
    bool show_at_begin = true;
    bool hide_at_end = true;
    bool first_step = true;
    bool has_last_visible = false;
    bool last_visible = true;
    bool cloned_dissolve_mid = false;

    bool EffectiveVisible() const {
        if (target_visible) {
            return show_at_begin ? true : (progress <= 1e-4);
        }
        return hide_at_end ? (progress < 1.0 - 1e-4) : false;
    }

    double EffectiveParamValue() const {
        return from_value + (to_value - from_value) * std::clamp(progress, 0.0, 1.0);
    }
};

struct TransitionOutput {
    uintptr_t component = 0;
    int section_index = 0;
    bool effective_visible = true;
    bool visibility_changed = true;
    std::string progress_param;
    std::string dissolve_parent_path;
    bool has_edge_color = false;
    std::string edge_color_param;
    std::array<float, 4> edge_color = {1.2f, 2.42f, 5.0f, 1.0f};
    bool reverse_direction = false;
    double param_value = 0.0;
    bool started = false;
    bool finished = false;
    bool target_visible = true;
};

struct TransitionStartResult {
    bool effective_visible = true;
    double param_value = 0.0;
    bool reversed_in_flight = false;
};

// Frame-stepped [Transition*] material dissolve / scalar tween runner:
//   - Supports mid-transition rapid reversal from current progress (no visual pop!)
//   - Supports show=begin / hide=end semantics matching EFF [TransitionOutfit]
//   - Supports Silver Palace MIT_CharacterPBR_Emissive_DirectDissolve & FlowMap dissolve material swap/restore!
class SpfTransitionRunner {
public:
    TransitionStartResult TriggerSectionTransition(
        uintptr_t component,
        int section_index,
        const std::string& transition_id,
        const std::string& progress_param,
        double from_value,
        double to_value,
        double duration_sec,
        bool target_visible,
        bool show_at_begin = true,
        bool hide_at_end = true,
        const std::string& dissolve_parent_path = {},
        bool has_edge_color = false,
        const std::string& edge_color_param = {},
        const std::array<float, 4>& edge_color = {1.2f, 2.42f, 5.0f, 1.0f},
        bool reverse_direction = false) {
        const TransitionKey key{component, section_index};
        const double raw_dur = std::isfinite(duration_sec) ? duration_sec : 0.35;
        const double dur = std::clamp(raw_dur, 0.05, 5.0);
        auto it = active_.find(key);
        if (it != active_.end()) {
            // Rapid reversal: smoothly reverse from current progress without snapping!
            it->second.transition_id = transition_id;
            it->second.progress_param = progress_param;
            it->second.dissolve_parent_path = dissolve_parent_path;
            it->second.has_edge_color = has_edge_color;
            it->second.edge_color_param = edge_color_param;
            it->second.edge_color = edge_color;
            it->second.reverse_direction = reverse_direction;
            it->second.from_value = from_value;
            it->second.to_value = to_value;
            it->second.duration = dur;
            it->second.target_visible = target_visible;
            it->second.show_at_begin = show_at_begin;
            it->second.hide_at_end = hide_at_end;
            return {it->second.EffectiveVisible(), it->second.EffectiveParamValue(), true};
        }
        ActiveSectionTransition tr;
        tr.component = component;
        tr.section_index = section_index;
        tr.transition_id = transition_id;
        tr.progress_param = progress_param;
        tr.dissolve_parent_path = dissolve_parent_path;
        tr.has_edge_color = has_edge_color;
        tr.edge_color_param = edge_color_param;
        tr.edge_color = edge_color;
        tr.reverse_direction = reverse_direction;
        tr.from_value = from_value;
        tr.to_value = to_value;
        tr.duration = dur;
        tr.progress = target_visible ? 1.0 : 0.0; // Showing starts from hidden(1.0)->0.0; hiding 0.0->1.0
        tr.target_visible = target_visible;
        tr.show_at_begin = show_at_begin;
        tr.hide_at_end = hide_at_end;
        const TransitionStartResult res{tr.EffectiveVisible(), tr.EffectiveParamValue(), false};
        active_.emplace(key, std::move(tr));
        return res;
    }

    // Step all active transitions by dt seconds; returns per-section visibility & MID scalar updates.
    std::vector<TransitionOutput> Step(double dt) {
        std::vector<TransitionOutput> out;
        if (active_.empty() || !std::isfinite(dt) || dt < 0.0) return out;
        const double safe_dt = std::clamp(dt, 0.0, 0.1);
        for (auto it = active_.begin(); it != active_.end(); ) {
            auto& tr = it->second;
            const double delta = safe_dt / tr.duration;
            bool done = false;
            if (tr.target_visible) {
                tr.progress -= delta;
                if (tr.progress <= 0.0) {
                    tr.progress = 0.0;
                    done = true;
                }
            } else {
                tr.progress += delta;
                if (tr.progress >= 1.0) {
                    tr.progress = 1.0;
                    done = true;
                }
            }
            const bool eff_vis = done ? tr.target_visible : tr.EffectiveVisible();
            const bool vis_changed = !tr.has_last_visible || (tr.last_visible != eff_vis);
            tr.has_last_visible = true;
            tr.last_visible = eff_vis;
            const bool started_now = tr.first_step;
            tr.first_step = false;

            out.push_back({
                tr.component,
                tr.section_index,
                eff_vis,
                vis_changed,
                tr.progress_param,
                tr.dissolve_parent_path,
                tr.has_edge_color,
                tr.edge_color_param,
                tr.edge_color,
                tr.reverse_direction,
                tr.EffectiveParamValue(),
                started_now,
                done,
                tr.target_visible,
            });
            if (done) {
                it = active_.erase(it);
            } else {
                ++it;
            }
        }
        return out;
    }

    bool HasActiveFor(uintptr_t component, int section_index) const {
        return active_.count(TransitionKey{component, section_index}) > 0;
    }

    void MarkClonedDissolveMid(uintptr_t component, int section_index) {
        if (auto it = active_.find(TransitionKey{component, section_index}); it != active_.end()) {
            it->second.cloned_dissolve_mid = true;
        }
    }

    bool HasClonedDissolveMid(uintptr_t component, int section_index) const {
        const auto it = active_.find(TransitionKey{component, section_index});
        return it != active_.end() && it->second.cloned_dissolve_mid;
    }

    bool CancelSection(uintptr_t component, int section_index, bool* out_had_dissolve_clone = nullptr) {
        if (out_had_dissolve_clone) *out_had_dissolve_clone = false;
        const auto it = active_.find(TransitionKey{component, section_index});
        if (it == active_.end()) return false;
        if (out_had_dissolve_clone) {
            *out_had_dissolve_clone = it->second.cloned_dissolve_mid || !it->second.dissolve_parent_path.empty();
        }
        active_.erase(it);
        return true;
    }

    std::vector<int> CancelComponentAndCollectSlots(uintptr_t component) {
        std::vector<int> out;
        for (auto it = active_.begin(); it != active_.end(); ) {
            if (it->second.component == component) {
                out.push_back(it->second.section_index);
                it = active_.erase(it);
            } else {
                ++it;
            }
        }
        return out;
    }

    void CancelComponent(uintptr_t component) {
        for (auto it = active_.begin(); it != active_.end(); ) {
            if (it->second.component == component) it = active_.erase(it);
            else ++it;
        }
    }

    std::vector<std::pair<uintptr_t, int>> ConsumeAllDissolveSlots() {
        std::vector<std::pair<uintptr_t, int>> out;
        out.reserve(active_.size());
        for (const auto& [k, tr] : active_) {
            if (tr.cloned_dissolve_mid || !tr.dissolve_parent_path.empty() || !tr.progress_param.empty()) {
                out.emplace_back(tr.component, tr.section_index);
            }
        }
        active_.clear();
        return out;
    }

    void ClearAll() { active_.clear(); }
    size_t ActiveCount() const { return active_.size(); }

private:
    struct TransitionKey {
        uintptr_t component = 0;
        int section_index = 0;
        bool operator==(const TransitionKey& o) const noexcept {
            return component == o.component && section_index == o.section_index;
        }
    };
    struct TransitionKeyHash {
        size_t operator()(const TransitionKey& k) const noexcept {
            const uint64_t a = static_cast<uint64_t>(k.component) * 11400714819323198485ULL;
            const uint64_t b = static_cast<uint64_t>(static_cast<uint32_t>(k.section_index)) * 14029467366897019727ULL;
            return static_cast<size_t>(a ^ (b + 0x9E3779B97F4A7C15ULL + (a << 6) + (a >> 2)));
        }
    };

    std::unordered_map<TransitionKey, ActiveSectionTransition, TransitionKeyHash> active_;
};

} // namespace spf
