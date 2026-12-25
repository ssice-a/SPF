#include "ui/spf_ui_orchestrator.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

namespace spf {

namespace {

bool TryParseNumLocal(std::string_view sv, double& out) {
    const std::string s = TrimCopy(sv);
    if (s.empty()) return false;
    if (EqualsIgnoreCase(s, "true")) { out = 1.0; return true; }
    if (EqualsIgnoreCase(s, "false")) { out = 0.0; return true; }
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || *end != '\0' || !std::isfinite(v)) return false;
    out = v;
    return true;
}

std::vector<std::string> SplitWhitespace(std::string_view sv) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < sv.size()) {
        while (i < sv.size() && std::isspace(static_cast<unsigned char>(sv[i]))) ++i;
        const size_t start = i;
        while (i < sv.size() && !std::isspace(static_cast<unsigned char>(sv[i]))) ++i;
        if (i > start) out.emplace_back(sv.substr(start, i - start));
    }
    return out;
}

} // namespace

std::string SpfUiOrchestrator::MakeWidgetKey(const std::string& mod_id, const std::string& widget_id) {
    return ToLowerAscii(mod_id) + "::" + ToLowerAscii(widget_id);
}

const UiWidgetMountDecl* SpfUiOrchestrator::FindDecl(
    const SpfStateStore& store,
    const std::string& mod_id,
    const std::string& widget_id) const {
    const ModProgram* prog = store.FindProgram(mod_id);
    if (!prog) return nullptr;
    auto it = prog->ui_widget_to_index.find(ToLowerAscii(widget_id));
    if (it == prog->ui_widget_to_index.end()) return nullptr;
    if (it->second < 0 || static_cast<size_t>(it->second) >= prog->ui_widgets.size()) return nullptr;
    return &prog->ui_widgets[static_cast<size_t>(it->second)];
}

ShellStandardModSnapshot SpfUiOrchestrator::BuildStandardSnapshot(
    const ModProgram& prog,
    const ModRuntimeState& st,
    const SpfStateStore& store,
    const EntityCountSummary& counts) {
    ShellStandardModSnapshot snap;
    snap.mod_id = prog.mod_id;
    snap.display_name = prog.display_name;
    snap.kind = prog.kind;
    snap.global_paused = store.IsGlobalPaused();
    snap.counts = counts;

    std::unordered_set<int> covered_params;
    for (const auto& g : prog.toggle_groups) {
        covered_params.insert(g.param_index);
        ShellToggleGroupSnapshot gs;
        gs.group_id = g.group_id;
        gs.label = g.label;
        gs.icon = g.icon;
        gs.ui_style = g.ui_style;
        gs.hotkey_display = store.GetEffectiveKeyBinding(prog.mod_id, "group:" + g.group_id, g.hotkey).display_name;
        if (g.param_index >= 0 && static_cast<size_t>(g.param_index) < st.effective.size() && !g.states.empty()) {
            gs.active_state = std::clamp(
                static_cast<int>(std::round(st.effective[static_cast<size_t>(g.param_index)])),
                0, static_cast<int>(g.states.size() - 1));
        }
        for (const auto& st_decl : g.states) gs.state_labels.push_back(st_decl.label);
        snap.toggle_groups.push_back(std::move(gs));
    }

    for (const auto& m : prog.morph_bindings) {
        if (m.param_index < 0 || static_cast<size_t>(m.param_index) >= prog.parameters.size()) continue;
        covered_params.insert(m.param_index);
        const auto& p = prog.parameters[static_cast<size_t>(m.param_index)];
        ShellMorphSnapshot ms;
        ms.channel = m.channel;
        ms.label = m.label;
        ms.icon = m.icon;
        ms.variable = p.variable;
        ms.value = st.effective[static_cast<size_t>(m.param_index)];
        ms.min_value = p.has_min ? p.min_value : 0.0;
        ms.max_value = p.has_max ? p.max_value : 1.0;
        ms.default_value = p.default_value;
        snap.morphs.push_back(std::move(ms));
    }

    for (const auto& a : prog.animations) {
        ShellAnimSnapshot as;
        as.anim_id = a.id;
        as.label = a.label;
        as.mode = a.mode;
        as.loop = a.loop;
        as.hotkey_display = store.GetEffectiveKeyBinding(prog.mod_id, "anim:" + a.id, a.hotkey).display_name;
        snap.animations.push_back(std::move(as));
    }

    for (size_t pi = 0; pi < prog.parameters.size(); ++pi) {
        const auto& p = prog.parameters[pi];
        if (!p.is_public || covered_params.count(static_cast<int>(pi)) > 0) continue;
        ShellParamSnapshot ps;
        ps.variable = p.variable;
        ps.label = p.label;
        ps.type = p.type;
        ps.value = st.effective[pi];
        ps.min_value = p.has_ui_min ? p.ui_min : (p.has_min ? p.min_value : 0.0);
        ps.max_value = p.has_ui_max ? p.ui_max : (p.has_max ? p.max_value : std::max(1.0, p.default_value));
        ps.default_value = p.default_value;
        ps.is_derived = p.is_derived;
        snap.public_params.push_back(std::move(ps));
    }

    return snap;
}

SpfUiOrchestrator::MountedWidgetInstance* SpfUiOrchestrator::EnsureWidgetCreated(
    const ModProgram& prog,
    const UiWidgetMountDecl& decl,
    const SpfStateStore& store,
    const std::unordered_map<std::string, EntityCountSummary>& counts,
    bool* out_newly_created) {
    if (out_newly_created) *out_newly_created = false;
    if (!umg_ || decl.widget_class_path.empty()) return nullptr;
    const std::string key = MakeWidgetKey(prog.mod_id, decl.id);
    if (auto it = instances_.find(key); it != instances_.end()) {
        if (it->second.class_path == decl.widget_class_path &&
            it->second.handle != 0 &&
            umg_->IsWidgetAlive(it->second.handle)) {
            return &it->second;
        }
        if (it->second.handle == active_shell_widget_) {
            active_shell_widget_ = 0;
        }
        DestroyWidgetInstance(it->second);
        instances_.erase(it);
    }

    const UeWidgetHandle h = umg_->CreateUserWidget(decl.widget_class_path);
    if (h == 0) return nullptr;

    MountedWidgetInstance inst;
    inst.key = key;
    inst.mod_id = prog.mod_id;
    inst.widget_id = decl.id;
    inst.class_path = decl.widget_class_path;
    inst.mode = decl.mode;
    inst.input_mode = decl.input_mode;
    inst.z_order = decl.z_order;
    inst.handle = h;

    // Auto-wire all zero-Blueprint bind.<ChildWidgetName> controls inside author's WidgetTree
    for (const auto& b : decl.bindings) {
        umg_->BindChildControl(h, b.child_widget_name);
    }

    umg_->CallWidgetOnInit(h, prog.mod_id);
    if (const auto* st = store.FindState(prog.mod_id)) {
        PushFullWidgetSync(inst, prog, decl, *st, counts);
    }

    handle_to_key_[h] = key;
    auto [inserted, _] = instances_.emplace(key, std::move(inst));
    if (out_newly_created) *out_newly_created = true;
    return &inserted->second;
}

void SpfUiOrchestrator::PushFullWidgetSync(
    MountedWidgetInstance& inst,
    const ModProgram& prog,
    const UiWidgetMountDecl& decl,
    const ModRuntimeState& st,
    const std::unordered_map<std::string, EntityCountSummary>& counts) {
    if (!umg_ || inst.handle == 0) return;

    std::vector<std::string> var_names;
    std::vector<double> values;
    var_names.reserve(prog.parameters.size());
    values.reserve(prog.parameters.size());
    for (size_t i = 0; i < prog.parameters.size() && i < st.effective.size(); ++i) {
        var_names.push_back(prog.parameters[i].variable);
        values.push_back(st.effective[i]);
    }
    inst.last_pushed_effective = values;
    umg_->CallWidgetOnStateSync(inst.handle, var_names, values);

    if (const auto cit = counts.find(prog.mod_id); cit != counts.end()) {
        umg_->CallWidgetOnEntityCounts(inst.handle, cit->second);
    } else {
        umg_->CallWidgetOnEntityCounts(inst.handle, EntityCountSummary{});
    }

    // Reverse-sync bound child widgets (sliders, checkboxes, state labels); skip active BindVar drag control to avoid re-entrancy!
    for (const auto& b : decl.bindings) {
        if (b.op == UiWidgetBindOp::BindVar &&
            inst.handle == active_bound_widget_ &&
            EqualsIgnoreCase(b.child_widget_name, active_bound_child_)) {
            continue;
        }
        if (b.op == UiWidgetBindOp::BindVar && b.target_index >= 0 &&
            static_cast<size_t>(b.target_index) < st.effective.size()) {
            umg_->SyncChildControl(inst.handle, b.child_widget_name,
                                   st.effective[static_cast<size_t>(b.target_index)], {});
        } else if ((b.op == UiWidgetBindOp::CycleGroup || b.op == UiWidgetBindOp::SetGroupState) &&
                   b.target_index >= 0 && static_cast<size_t>(b.target_index) < prog.toggle_groups.size()) {
            const auto& grp = prog.toggle_groups[static_cast<size_t>(b.target_index)];
            int sidx = 0;
            if (grp.param_index >= 0 && static_cast<size_t>(grp.param_index) < st.effective.size() && !grp.states.empty()) {
                sidx = std::clamp(static_cast<int>(std::round(st.effective[static_cast<size_t>(grp.param_index)])),
                                  0, static_cast<int>(grp.states.size() - 1));
            }
            const std::string lbl = grp.states.empty() ? std::string{} : grp.states[static_cast<size_t>(sidx)].label;
            umg_->SyncChildControl(inst.handle, b.child_widget_name, static_cast<double>(sidx), lbl);
        }
    }
}

void SpfUiOrchestrator::DestroyWidgetInstance(MountedWidgetInstance& inst) {
    if (!umg_ || inst.handle == 0) return;
    const bool alive = umg_->IsWidgetAlive(inst.handle);
    if (inst.mounted_to_viewport) {
        if (alive) {
            if (inst.mode == UiMountMode::WorldSpace) {
                umg_->UnmountWorldSpaceWidget(inst.handle);
            } else {
                umg_->UnmountViewportWidget(inst.handle);
            }
        }
        inst.mounted_to_viewport = false;
    }
    handle_to_key_.erase(inst.handle);
    if (alive) {
        umg_->DestroyUserWidget(inst.handle);
    }
    inst.handle = 0;
}

size_t SpfUiOrchestrator::PruneDeadWidgets() {
    if (!umg_) return 0;
    size_t pruned = 0;
    for (auto it = instances_.begin(); it != instances_.end(); ) {
        if (it->second.handle == 0 || !umg_->IsWidgetAlive(it->second.handle)) {
            const UeWidgetHandle dead_h = it->second.handle;
            if (dead_h == active_shell_widget_) {
                active_shell_widget_ = 0;
                active_shell_mod_id_.clear();
                active_shell_widget_id_.clear();
            }
            handle_to_key_.erase(dead_h);
            // Evict bridge-side widget_weaks_ / widget_child_cache_ / child_ptr_to_binding_ even for GC'd widgets!
            if (dead_h != 0) {
                umg_->DestroyUserWidget(dead_h);
            }
            it = instances_.erase(it);
            ++pruned;
        } else {
            ++it;
        }
    }
    if (active_shell_widget_ != 0 && !umg_->IsWidgetAlive(active_shell_widget_)) {
        active_shell_widget_ = 0;
        active_shell_mod_id_.clear();
        active_shell_widget_id_.clear();
    }
    if (pruned > 0) RecomputeEffectiveInputMode();
    return pruned;
}

void SpfUiOrchestrator::OnMapTransition(
    const SpfStateStore& store,
    const GlobalConfig& config,
    const std::unordered_map<std::string, EntityCountSummary>& counts,
    const ExprEvalContext& env_ctx) {
    if (!umg_) return;
    // Always re-run OnGenerationPublished after pruning: TickDynamicVisibility may already have pruned
    // GC'd widgets earlier on the same transition, so gating on PruneDeadWidgets() > 0 would skip respawning!
    PruneDeadWidgets();
    OnGenerationPublished(store, config, counts, env_ctx);
}

void SpfUiOrchestrator::RefreshShellTabList(
    const SpfStateStore& store,
    const std::unordered_map<std::string, EntityCountSummary>& counts) {
    if (!umg_ || active_shell_widget_ == 0 || !umg_->IsWidgetAlive(active_shell_widget_)) return;
    std::vector<ShellModTabInfo> tabs;
    for (const auto& prog : store.Programs()) {
        if (prog.kind == ModKind::UiShellMod) continue; // Pure UI Skin packs don't clutter mod list!
        ShellModTabInfo ti;
        ti.mod_id = prog.mod_id;
        ti.display_name = prog.display_name;
        ti.kind = prog.kind;
        if (const auto cit = counts.find(prog.mod_id); cit != counts.end()) {
            ti.counts = cit->second;
            ti.in_scene = (cit->second.Total() > 0);
        }
        if (prog.kind == ModKind::LogicMod) {
            ti.in_scene = !store.IsGlobalPaused();
        }
        for (const auto& w : prog.ui_widgets) {
            if (w.mode == UiMountMode::TabContent) {
                ti.has_custom_tab_widget = true;
                break;
            }
        }
        tabs.push_back(std::move(ti));
    }
    umg_->CallShellRefreshMods(active_shell_widget_, tabs, selected_mod_id_);
}

void SpfUiOrchestrator::RecomputeEffectiveInputMode() {
    if (!umg_) {
        effective_input_mode_ = UiInputMode::None;
        return;
    }
    UiInputMode best = UiInputMode::None;
    for (const auto& [_, inst] : instances_) {
        if (!inst.visible || inst.handle == 0) continue;
        if (static_cast<uint8_t>(inst.input_mode) > static_cast<uint8_t>(best)) {
            best = inst.input_mode;
        }
    }
    if (best != effective_input_mode_) {
        if (umg_->SetCursorAndInputMode(best)) {
            effective_input_mode_ = best;
        }
    }
}

void SpfUiOrchestrator::OnGenerationPublished(
    const SpfStateStore& store,
    const GlobalConfig& config,
    const std::unordered_map<std::string, EntityCountSummary>& counts,
    const ExprEvalContext& env_ctx) {
    if (!umg_) {
        active_shell_widget_ = 0;
        active_shell_mod_id_.clear();
        active_shell_widget_id_.clear();
        return;
    }

    // 1) Collect all valid widget keys in the new generation and prune removed/changed ones
    std::unordered_set<std::string> valid_keys;
    struct ShellCandidate {
        const ModProgram* prog = nullptr;
        const UiWidgetMountDecl* decl = nullptr;
        bool matches_preferred = false;
    };
    std::vector<ShellCandidate> shell_candidates;

    for (const auto& prog : store.Programs()) {
        for (const auto& w : prog.ui_widgets) {
            valid_keys.insert(MakeWidgetKey(prog.mod_id, w.id));
            if (w.mode == UiMountMode::Shell) {
                const bool pref = !config.active_shell.empty() &&
                                  (EqualsIgnoreCase(prog.mod_id, config.active_shell) ||
                                   EqualsIgnoreCase(w.id, config.active_shell));
                shell_candidates.push_back({&prog, &w, pref});
            }
        }
    }

    for (auto it = instances_.begin(); it != instances_.end(); ) {
        const auto* decl = FindDecl(store, it->second.mod_id, it->second.widget_id);
        const bool alive = (it->second.handle != 0) && umg_->IsWidgetAlive(it->second.handle);
        if (!alive || valid_keys.count(it->first) == 0 || !decl || decl->widget_class_path != it->second.class_path) {
            if (it->second.handle == active_shell_widget_) {
                active_shell_widget_ = 0;
                active_shell_mod_id_.clear();
                active_shell_widget_id_.clear();
            }
            DestroyWidgetInstance(it->second);
            it = instances_.erase(it);
        } else {
            // Propagate updated metadata & re-wire any newly added bindings on surviving widgets.
            it->second.mode = decl->mode;
            it->second.input_mode = decl->input_mode;
            it->second.z_order = decl->z_order;
            for (const auto& b : decl->bindings) {
                umg_->BindChildControl(it->second.handle, b.child_widget_name);
            }
            ++it;
        }
    }

    // 2) Arbitrate active Shell (config.active_shell > highest priority > none -> ImGui fallback!)
    std::sort(shell_candidates.begin(), shell_candidates.end(), [](const ShellCandidate& a, const ShellCandidate& b) {
        if (a.matches_preferred != b.matches_preferred) return a.matches_preferred > b.matches_preferred;
        if (a.decl->priority != b.decl->priority) return a.decl->priority > b.decl->priority;
        return a.prog->mod_id < b.prog->mod_id;
    });

    std::unordered_set<std::string> synced_this_pass;
    if (!shell_candidates.empty()) {
        const auto& win = shell_candidates.front();
        const std::string want_key = MakeWidgetKey(win.prog->mod_id, win.decl->id);
        // Unmount previous shell if switching skins!
        if (active_shell_widget_ != 0 &&
            MakeWidgetKey(active_shell_mod_id_, active_shell_widget_id_) != want_key) {
            const std::string old_key = MakeWidgetKey(active_shell_mod_id_, active_shell_widget_id_);
            if (auto oit = instances_.find(old_key); oit != instances_.end()) {
                DestroyWidgetInstance(oit->second);
                instances_.erase(oit);
            }
            active_shell_widget_ = 0;
        }

        bool created = false;
        if (auto* shell_inst = EnsureWidgetCreated(*win.prog, *win.decl, store, counts, &created)) {
            if (created) synced_this_pass.insert(shell_inst->key);
            if (!shell_inst->mounted_to_viewport) {
                umg_->MountViewportWidget(shell_inst->handle, shell_inst->z_order, shell_inst->input_mode);
                shell_inst->mounted_to_viewport = true;
            }
            shell_inst->visible = shell_open_;
            umg_->CallShellSetVisible(shell_inst->handle, shell_open_);
            umg_->SetWidgetVisible(shell_inst->handle, shell_open_);
            active_shell_mod_id_ = win.prog->mod_id;
            active_shell_widget_id_ = win.decl->id;
            active_shell_widget_ = shell_inst->handle;
        }
    } else if (active_shell_widget_ != 0 || shell_open_) {
        active_shell_widget_ = 0;
        active_shell_mod_id_.clear();
        active_shell_widget_id_.clear();
        shell_open_ = false;
    }

    // 3) Mount/sync all mode=overlay widgets
    for (const auto& prog : store.Programs()) {
        for (const auto& w : prog.ui_widgets) {
            if (w.mode != UiMountMode::Overlay) continue;
            bool created = false;
            auto* ov = EnsureWidgetCreated(prog, w, store, counts, &created);
            if (!ov) continue;
            if (created) synced_this_pass.insert(ov->key);
            if (!ov->mounted_to_viewport) {
                umg_->MountViewportWidget(ov->handle, ov->z_order, ov->input_mode);
                umg_->SetWidgetVisible(ov->handle, false);
                ov->visible = false;
                ov->mounted_to_viewport = true;
            }
        }
    }

    // 4) Re-sync ONLY pre-existing widgets (avoids double-syncing newly created Shell/Overlays!)
    for (auto& [key, inst] : instances_) {
        if (synced_this_pass.count(key) > 0) continue;
        const auto* prog = store.FindProgram(inst.mod_id);
        const auto* decl = FindDecl(store, inst.mod_id, inst.widget_id);
        const auto* st = store.FindState(inst.mod_id);
        if (prog && decl && st) {
            PushFullWidgetSync(inst, *prog, *decl, *st, counts);
        }
    }

    // 5) Ensure valid selected mod and refresh active Shell (single RefreshShellTabList call!)
    if (selected_mod_id_.empty() || !store.FindProgram(selected_mod_id_)) {
        selected_mod_id_.clear();
        for (const auto& p : store.Programs()) {
            if (p.kind != ModKind::UiShellMod) {
                selected_mod_id_ = p.mod_id;
                break;
            }
        }
    }
    RefreshShellTabList(store, counts);
    if (!selected_mod_id_.empty()) {
        SelectMod(selected_mod_id_, store, counts, env_ctx, false);
    }

    TickDynamicVisibility(store, env_ctx);
}

void SpfUiOrchestrator::SetShellOpen(
    bool open,
    const SpfStateStore& store,
    const std::unordered_map<std::string, EntityCountSummary>& counts,
    const ExprEvalContext& env_ctx) {
    shell_open_ = open;
    if (!umg_ || active_shell_widget_ == 0) return;
    if (!umg_->IsWidgetAlive(active_shell_widget_)) {
        PruneDeadWidgets();
        return;
    }
    const std::string key = MakeWidgetKey(active_shell_mod_id_, active_shell_widget_id_);
    if (auto it = instances_.find(key); it != instances_.end()) {
        it->second.visible = open;
    }
    umg_->CallShellSetVisible(active_shell_widget_, open);
    umg_->SetWidgetVisible(active_shell_widget_, open);
    if (open) {
        RefreshShellTabList(store, counts);
        if (!selected_mod_id_.empty()) {
            SelectMod(selected_mod_id_, store, counts, env_ctx, false);
        }
    }
    RecomputeEffectiveInputMode();
}

void SpfUiOrchestrator::SelectMod(
    const std::string& mod_id,
    const SpfStateStore& store,
    const std::unordered_map<std::string, EntityCountSummary>& counts,
    const ExprEvalContext& /*env_ctx*/,
    bool refresh_tabs) {
    const ModProgram* prog = store.FindProgram(mod_id);
    const ModRuntimeState* st = store.FindState(mod_id);
    if (!prog || !st) return;

    selected_mod_id_ = prog->mod_id;
    if (!umg_ || active_shell_widget_ == 0 || !umg_->IsWidgetAlive(active_shell_widget_)) return;

    if (refresh_tabs) RefreshShellTabList(store, counts);

    // Check if this mod defines a custom mode=tab_content UMG page!
    const UiWidgetMountDecl* custom_tab = nullptr;
    for (const auto& w : prog->ui_widgets) {
        if (w.mode == UiMountMode::TabContent) {
            custom_tab = &w;
            break;
        }
    }

    if (custom_tab != nullptr) {
        bool created = false;
        auto* inst = EnsureWidgetCreated(*prog, *custom_tab, store, counts, &created);
        if (inst && inst->handle != 0) {
            if (!created) PushFullWidgetSync(*inst, *prog, *custom_tab, *st, counts);
            umg_->CallShellMountTabContent(active_shell_widget_, prog->mod_id, inst->handle);
            return;
        }
    }

    // Standard mod.ini-only mod: mount 0 (standard slot) and push compiled view snapshot to Shell!
    umg_->CallShellMountTabContent(active_shell_widget_, prog->mod_id, 0);
    const auto cit = counts.find(prog->mod_id);
    const EntityCountSummary cnt = (cit != counts.end()) ? cit->second : EntityCountSummary{};
    umg_->CallShellSyncStandardModView(active_shell_widget_, BuildStandardSnapshot(*prog, *st, store, cnt));
}

bool SpfUiOrchestrator::ToggleOverlay(
    const std::string& mod_id,
    const std::string& widget_id,
    const SpfStateStore& store,
    const ExprEvalContext& env_ctx) {
    const std::string key = MakeWidgetKey(mod_id, widget_id);
    auto it = instances_.find(key);
    if (it == instances_.end() || it->second.handle == 0 || (umg_ && !umg_->IsWidgetAlive(it->second.handle))) {
        const ModProgram* prog = store.FindProgram(mod_id);
        const UiWidgetMountDecl* decl = FindDecl(store, mod_id, widget_id);
        if (!prog || !decl || decl->mode != UiMountMode::Overlay) return false;
        static const std::unordered_map<std::string, EntityCountSummary> kEmptyCounts;
        auto* ov = EnsureWidgetCreated(*prog, *decl, store, kEmptyCounts);
        if (!ov) return false;
        if (!ov->mounted_to_viewport && umg_) {
            umg_->MountViewportWidget(ov->handle, ov->z_order, ov->input_mode);
            umg_->SetWidgetVisible(ov->handle, false);
            ov->visible = false;
            ov->mounted_to_viewport = true;
        }
        it = instances_.find(key);
        if (it == instances_.end()) return false;
    }
    if (it->second.mode != UiMountMode::Overlay) return false;
    // Flip relative to current visibility on first explicit toggle so auto-shown key=None overlays close cleanly!
    it->second.user_toggled_open = it->second.has_user_toggle ? !it->second.user_toggled_open : !it->second.visible;
    it->second.has_user_toggle = true;
    TickDynamicVisibility(store, env_ctx);
    return true;
}

void SpfUiOrchestrator::TickDynamicVisibility(const SpfStateStore& store, const ExprEvalContext& env_ctx) {
    if (!umg_) return;
    PruneDeadWidgets();
    const bool paused = store.IsGlobalPaused();
    for (auto& [_, inst] : instances_) {
        if (inst.mode != UiMountMode::Overlay || inst.handle == 0) continue;
        const auto* prog = store.FindProgram(inst.mod_id);
        const auto* decl = FindDecl(store, inst.mod_id, inst.widget_id);
        const auto* st = store.FindState(inst.mod_id);
        if (!prog || !decl || !st) continue;

        const KeyBindingSpec eff_key =
            store.GetEffectiveKeyBinding(prog->mod_id, "uiwidget:" + decl->id, decl->hotkey);
        const bool gated_by_toggle = eff_key.IsBound() || inst.has_user_toggle;

        bool want_vis = false;
        if (!paused) {
            if (!decl->visible_expr.IsEmpty()) {
                ExprEvalContext ctx = env_ctx;
                ctx.vars = st->effective.data();
                ctx.var_count = st->effective.size();
                ctx.interacts = st->interact_states.data();
                ctx.interact_count = st->interact_states.size();
                ctx.anims = st->anim_states.data();
                ctx.anim_count = st->anim_states.size();
                double v = 0.0;
                std::string err;
                const bool expr_ok = EvalExpression(decl->visible_expr, ctx, v, err) && (std::fabs(v) >= 1e-12);
                want_vis = gated_by_toggle ? (inst.user_toggled_open && expr_ok) : expr_ok;
            } else {
                want_vis = gated_by_toggle ? inst.user_toggled_open : true;
            }
        }

        if (inst.visible != want_vis) {
            inst.visible = want_vis;
            umg_->SetWidgetVisible(inst.handle, want_vis);
        }
    }
    RecomputeEffectiveInputMode();
}

void SpfUiOrchestrator::NotifyStateChanged(
    const std::string& mod_id,
    const SpfStateStore& store,
    const std::unordered_map<std::string, EntityCountSummary>& counts,
    const ExprEvalContext& env_ctx) {
    if (!umg_) return;
    const ModProgram* src_prog = store.FindProgram(mod_id);
    if (!src_prog) return;

    // Collect source mod + any mods sharing the same sync channel!
    std::vector<const ModProgram*> affected;
    affected.push_back(src_prog);
    if (!src_prog->sync_channel.empty()) {
        for (const auto& p : store.Programs()) {
            if (p.mod_id != src_prog->mod_id && p.sync_channel == src_prog->sync_channel) {
                affected.push_back(&p);
            }
        }
    }

    for (const ModProgram* prog : affected) {
        const ModRuntimeState* st = store.FindState(prog->mod_id);
        if (!st) continue;

        // 1) Push diff-only parameter updates to every mounted custom UMG widget owned by this mod
        for (auto& [_, inst] : instances_) {
            if (!EqualsIgnoreCase(inst.mod_id, prog->mod_id) || inst.handle == 0 || !umg_->IsWidgetAlive(inst.handle)) continue;
            const auto* decl = FindDecl(store, inst.mod_id, inst.widget_id);
            if (!decl) continue;
            const size_t n = std::min(prog->parameters.size(), st->effective.size());
            for (size_t i = 0; i < n; ++i) {
                const bool changed = (i >= inst.last_pushed_effective.size()) ||
                                     (std::fabs(inst.last_pushed_effective[i] - st->effective[i]) > 1e-6);
                if (changed) {
                    umg_->CallWidgetOnParamChanged(inst.handle, prog->parameters[i].variable, st->effective[i]);
                }
            }
            PushFullWidgetSync(inst, *prog, *decl, *st, counts);
        }

        // 2) If currently displayed as standard view in Shell, push updated Shell snapshot
        if (active_shell_widget_ != 0 && umg_->IsWidgetAlive(active_shell_widget_) &&
            EqualsIgnoreCase(selected_mod_id_, prog->mod_id)) {
            bool has_custom = false;
            for (const auto& w : prog->ui_widgets) {
                if (w.mode == UiMountMode::TabContent) { has_custom = true; break; }
            }
            if (!has_custom) {
                const auto cit = counts.find(prog->mod_id);
                const EntityCountSummary cnt = (cit != counts.end()) ? cit->second : EntityCountSummary{};
                umg_->CallShellSyncStandardModView(active_shell_widget_, BuildStandardSnapshot(*prog, *st, store, cnt));
            }
        }
    }

    TickDynamicVisibility(store, env_ctx);
}

void SpfUiOrchestrator::OnGlobalPauseChanged(
    bool /*paused*/,
    const SpfStateStore& store,
    const ExprEvalContext& env_ctx) {
    TickDynamicVisibility(store, env_ctx);
}

bool SpfUiOrchestrator::OnBoundControlTriggered(
    UeWidgetHandle widget,
    const std::string& child_widget_name,
    bool has_numeric_value,
    double numeric_value,
    SpfStateStore& store,
    const std::unordered_map<std::string, EntityCountSummary>& counts,
    const ExprEvalContext& env_ctx,
    std::vector<RuntimeCommand>& out_cmds) {
    const auto hit = handle_to_key_.find(widget);
    if (hit == handle_to_key_.end()) return false;
    const auto iit = instances_.find(hit->second);
    if (iit == instances_.end()) return false;

    const auto& inst = iit->second;
    const ModProgram* prog = store.FindProgram(inst.mod_id);
    const UiWidgetMountDecl* decl = FindDecl(store, inst.mod_id, inst.widget_id);
    if (!prog || !decl) return false;

    const UiWidgetControlBinding* found = nullptr;
    for (const auto& b : decl->bindings) {
        if (EqualsIgnoreCase(b.child_widget_name, child_widget_name)) {
            found = &b;
            break;
        }
    }
    if (!found) return false;

    bool mutated = false;
    switch (found->op) {
        case UiWidgetBindOp::BindVar:
            if (has_numeric_value && found->target_index >= 0) {
                mutated = store.SetParameterValue(prog->mod_id, found->target_index, numeric_value,
                                                  EventSource::Panel, env_ctx, out_cmds);
            }
            break;
        case UiWidgetBindOp::SetVar:
            if (found->target_index >= 0) {
                mutated = store.SetParameterValue(prog->mod_id, found->target_index, found->const_value,
                                                  EventSource::Panel, env_ctx, out_cmds);
            }
            break;
        case UiWidgetBindOp::CycleGroup:
            if (found->target_index >= 0) {
                mutated = store.CycleToggleGroup(prog->mod_id, found->target_index,
                                                 EventSource::Panel, env_ctx, out_cmds);
            }
            break;
        case UiWidgetBindOp::SetGroupState:
            if (found->target_index >= 0) {
                mutated = store.SetToggleGroupState(prog->mod_id, found->target_index, found->sub_index,
                                                    EventSource::Panel, env_ctx, out_cmds);
            }
            break;
        case UiWidgetBindOp::RunAction:
            if (found->target_index >= 0) {
                mutated = store.ExecuteAction(prog->mod_id, found->target_index,
                                              EventSource::Panel, env_ctx, out_cmds);
            }
            break;
        case UiWidgetBindOp::PlayAnim:
            if (found->target_index >= 0 && static_cast<size_t>(found->target_index) < prog->animations.size()) {
                const auto& anim_id = prog->animations[static_cast<size_t>(found->target_index)].id;
                store.SetAnimationPlaying(prog->mod_id, anim_id, true, false, &out_cmds, EventSource::Panel);
                out_cmds.push_back({RuntimeCommand::Kind::PlayAnim, prog->mod_id, anim_id, 0.0, EventSource::Panel});
                mutated = true;
            }
            break;
        case UiWidgetBindOp::StopAnim:
            if (found->target_index >= 0 && static_cast<size_t>(found->target_index) < prog->animations.size()) {
                const auto& anim_id = prog->animations[static_cast<size_t>(found->target_index)].id;
                store.SetAnimationPlaying(prog->mod_id, anim_id, false, true, &out_cmds, EventSource::Panel);
                out_cmds.push_back({RuntimeCommand::Kind::StopAnim, prog->mod_id, anim_id, 0.0, EventSource::Panel});
                mutated = true;
            }
            break;
        case UiWidgetBindOp::ResetMod:
            mutated = store.ResetModToDefaults(prog->mod_id, EventSource::Panel, env_ctx, out_cmds);
            break;
    }

    if (mutated) {
        // Guard against UMG slider OnValueChanged -> SyncChildControl -> SetValue re-entrancy!
        const UeWidgetHandle prev_w = active_bound_widget_;
        const std::string prev_c = active_bound_child_;
        active_bound_widget_ = widget;
        active_bound_child_ = child_widget_name;
        NotifyStateChanged(prog->mod_id, store, counts, env_ctx);
        active_bound_widget_ = prev_w;
        active_bound_child_ = prev_c;
    }
    return mutated;
}

bool SpfUiOrchestrator::OnBlueprintApiCall(
    std::string_view api_name,
    const std::string& mod_id,
    const std::string& arg1,
    const std::string& arg2,
    double numeric_value,
    SpfStateStore& store,
    const std::unordered_map<std::string, EntityCountSummary>& counts,
    const ExprEvalContext& env_ctx,
    std::vector<RuntimeCommand>& out_cmds) {
    const std::string fn = ToLowerAscii(TrimCopy(api_name));

    // Universal text escape hatch: SpfSendCommand("set Alf_Deluxe $group_outer 2")
    if (fn == "spfsendcommand" || fn == "sendcommand") {
        const auto toks = SplitWhitespace(arg1);
        if (toks.empty()) return false;
        const std::string cmd = ToLowerAscii(toks[0]);
        if (cmd == "close") {
            SetShellOpen(false, store, counts, env_ctx);
            return true;
        }
        if (cmd == "select" && toks.size() >= 2) {
            SelectMod(toks[1], store, counts, env_ctx);
            return true;
        }
        if (cmd == "reset" && toks.size() >= 2) {
            return OnBlueprintApiCall("SpfResetMod", toks[1], {}, {}, 0.0, store, counts, env_ctx, out_cmds);
        }
        if (cmd == "cycle" && toks.size() >= 3) {
            return OnBlueprintApiCall("SpfCycleGroup", toks[1], toks[2], {}, 0.0, store, counts, env_ctx, out_cmds);
        }
        if (cmd == "set_group" && toks.size() >= 4) {
            double idx = 0.0;
            if (!TryParseNumLocal(toks[3], idx)) return false;
            return OnBlueprintApiCall("SpfSetGroupState", toks[1], toks[2], {}, idx, store, counts, env_ctx, out_cmds);
        }
        if (cmd == "set" && toks.size() >= 4) {
            double val = 0.0;
            if (!TryParseNumLocal(toks[3], val)) return false;
            return OnBlueprintApiCall("SpfSetParam", toks[1], toks[2], {}, val, store, counts, env_ctx, out_cmds);
        }
        if ((cmd == "play" || cmd == "stop") && toks.size() >= 3) {
            return OnBlueprintApiCall(cmd == "play" ? "SpfPlayAnim" : "SpfStopAnim",
                                      toks[1], toks[2], {}, 0.0, store, counts, env_ctx, out_cmds);
        }
        if ((cmd == "action" || cmd == "call") && toks.size() >= 3) {
            return OnBlueprintApiCall("SpfRunAction", toks[1], toks[2], {}, 0.0, store, counts, env_ctx, out_cmds);
        }
        if (cmd == "toggle_overlay" && toks.size() >= 3) {
            return ToggleOverlay(toks[1], toks[2], store, env_ctx);
        }
        return false;
    }

    if (fn == "spfsetpanelopen" || fn == "setpanelopen") {
        SetShellOpen(std::fabs(numeric_value) >= 1e-6, store, counts, env_ctx);
        return true;
    }
    if (fn == "spfselectmod" || fn == "selectmod") {
        SelectMod(mod_id.empty() ? arg1 : mod_id, store, counts, env_ctx);
        return true;
    }
    if (fn == "spftoggleoverlay" || fn == "toggleoverlay") {
        return ToggleOverlay(mod_id, arg1, store, env_ctx);
    }

    const ModProgram* prog = store.FindProgram(mod_id);
    if (!prog) return false;

    bool ok = false;
    if (fn == "spfsetparam" || fn == "setparam") {
        const int pidx = prog->FindVar(arg1);
        if (pidx >= 0) {
            ok = store.SetParameterValue(prog->mod_id, pidx, numeric_value, EventSource::Panel, env_ctx, out_cmds);
        }
    } else if (fn == "spfcyclegroup" || fn == "cyclegroup") {
        const auto git = prog->group_to_index.find(ToLowerAscii(arg1));
        if (git != prog->group_to_index.end()) {
            ok = store.CycleToggleGroup(prog->mod_id, git->second, EventSource::Panel, env_ctx, out_cmds);
        }
    } else if (fn == "spfsetgroupstate" || fn == "setgroupstate") {
        const auto git = prog->group_to_index.find(ToLowerAscii(arg1));
        if (git != prog->group_to_index.end()) {
            ok = store.SetToggleGroupState(prog->mod_id, git->second, static_cast<int>(std::round(numeric_value)),
                                           EventSource::Panel, env_ctx, out_cmds);
        }
    } else if (fn == "spfrunaction" || fn == "runaction") {
        const auto ait = prog->action_to_index.find(ToLowerAscii(arg1));
        if (ait != prog->action_to_index.end()) {
            ok = store.ExecuteAction(prog->mod_id, ait->second, EventSource::Panel, env_ctx, out_cmds);
        }
    } else if (fn == "spfplayanim" || fn == "playanim" || fn == "spfstopanim" || fn == "stopanim") {
        const bool is_play = (fn == "spfplayanim" || fn == "playanim");
        const auto ait = prog->anim_to_index.find(ToLowerAscii(arg1));
        if (ait != prog->anim_to_index.end()) {
            const auto& anim_id = prog->animations[static_cast<size_t>(ait->second)].id;
            store.SetAnimationPlaying(prog->mod_id, anim_id, is_play, !is_play, &out_cmds, EventSource::Panel);
            out_cmds.push_back({
                is_play ? RuntimeCommand::Kind::PlayAnim : RuntimeCommand::Kind::StopAnim,
                prog->mod_id, anim_id, 0.0, EventSource::Panel});
            ok = true;
        }
    } else if (fn == "spfresetmod" || fn == "resetmod") {
        ok = store.ResetModToDefaults(prog->mod_id, EventSource::Panel, env_ctx, out_cmds);
    }
    (void)arg2;

    if (ok) {
        NotifyStateChanged(prog->mod_id, store, counts, env_ctx);
    }
    return ok;
}

void SpfUiOrchestrator::Shutdown(bool allow_ue_calls) {
    if (allow_ue_calls) {
        for (auto& [_, inst] : instances_) {
            DestroyWidgetInstance(inst);
        }
    }
    instances_.clear();
    handle_to_key_.clear();
    active_shell_widget_ = 0;
    active_shell_mod_id_.clear();
    active_shell_widget_id_.clear();
    shell_open_ = false;
    if (allow_ue_calls && umg_ && effective_input_mode_ != UiInputMode::None) {
        effective_input_mode_ = UiInputMode::None;
        umg_->SetCursorAndInputMode(UiInputMode::None);
    } else {
        effective_input_mode_ = UiInputMode::None;
    }
}

UeWidgetHandle SpfUiOrchestrator::FindMountedWidget(
    const std::string& mod_id,
    const std::string& widget_id) const {
    const auto it = instances_.find(MakeWidgetKey(mod_id, widget_id));
    return (it == instances_.end()) ? 0 : it->second.handle;
}

} // namespace spf
