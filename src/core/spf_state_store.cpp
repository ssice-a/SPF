#include "core/spf_config.h"
#include "core/spf_core_internal.h"
#include "core/spf_expression.h"
#include "core/spf_ini_parser.h"
#include "core/spf_input_router.h"
#include "core/spf_mod_program.h"
#include "core/spf_state_store.h"
#include "core/spf_types.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <locale>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace spf {
using namespace core_internal;
// ============================================================================
// 6. State Store (Transactional Commit, Sync Channel, F10 Migration, state.ini)
// ============================================================================

int SpfStateStore::FindProgramIndex(const std::string& mod_id) const {
    const auto it = mod_id_to_index_.find(ToLowerAscii(mod_id));
    return (it == mod_id_to_index_.end()) ? -1 : it->second;
}

const ModProgram* SpfStateStore::FindProgram(const std::string& mod_id) const {
    const int idx = FindProgramIndex(mod_id);
    return (idx >= 0) ? &programs_[static_cast<size_t>(idx)] : nullptr;
}

const ModRuntimeState* SpfStateStore::FindState(const std::string& mod_id) const {
    const int idx = FindProgramIndex(mod_id);
    return (idx >= 0) ? &states_[static_cast<size_t>(idx)] : nullptr;
}

std::vector<const ModProgram*> SpfStateStore::MatchMesh(
    std::string_view normalized_ue_path,
    std::string_view short_name) const {
    std::vector<const ModProgram*> out;
    auto lookup = [&](const MeshIndex& index, const std::string& key) {
        const auto it = index.find(key);
        if (it == index.end()) return;
        out.reserve(it->second.size());
        for (size_t i : it->second) out.push_back(&programs_[i]);
    };
    if (!normalized_ue_path.empty()) lookup(mesh_paths_, ToLowerAscii(NormalizeUePath(normalized_ue_path)));
    if (out.empty() && !short_name.empty()) lookup(mesh_names_, ToLowerAscii(short_name));
    return out;
}

bool SpfStateStore::ValidateAndCoerce(
    const ParameterDecl& decl,
    double raw_val,
    double& out_val,
    std::string* out_error) const {
    if (decl.is_derived) {
        if (out_error) *out_error = "Derived parameter is read-only: " + decl.variable;
        return false;
    }
    if (!std::isfinite(raw_val)) {
        if (out_error) *out_error = "Non-finite value for " + decl.variable;
        return false;
    }
    double v = raw_val;
    if (decl.type == ParamType::Bool) {
        v = (std::fabs(v) >= 1e-6) ? 1.0 : 0.0;
    } else if (decl.type == ParamType::Int) {
        const double r = std::round(v);
        if (std::fabs(v - r) > 1e-4) {
            if (out_error) *out_error = "Int parameter requires integer value: " + decl.variable;
            return false;
        }
        v = r;
    }
    if (decl.has_min && v < decl.min_value - 1e-6) {
        if (out_error) *out_error = "Value below hard min for " + decl.variable;
        return false;
    }
    if (decl.has_max && v > decl.max_value + 1e-6) {
        if (out_error) *out_error = "Value above hard max for " + decl.variable;
        return false;
    }
    out_val = v;
    return true;
}

bool SpfStateStore::RecomputeEffective(int idx, const ExprEvalContext& env_ctx, std::string* out_error, bool sample_springs) {
    const auto& prog = programs_[static_cast<size_t>(idx)];
    auto& st = states_[static_cast<size_t>(idx)];
    if (sample_springs && !prog.springs.empty()) st.spring_input_dirty = true;
    st.effective = st.configured;
    for (size_t i = 0; i < prog.parameters.size(); ++i) {
        if (!prog.parameters[i].is_derived && st.has_anim_sample[i]) {
            st.effective[i] = st.anim_overrides[i];
        }
    }
    for (size_t si = 0; si < prog.springs.size() && si < st.spring_states.size(); ++si) {
        const int pidx = prog.springs[si].param_index;
        if (pidx >= 0 && static_cast<size_t>(pidx) < st.effective.size()) {
            st.effective[static_cast<size_t>(pidx)] = st.spring_states[si].value;
        }
    }
    ExprEvalContext ctx = env_ctx;
    ctx.vars = st.effective.data();
    ctx.var_count = st.effective.size();
    ctx.interacts = st.interact_states.data();
    ctx.interact_count = st.interact_states.size();
    ctx.anims = st.anim_states.data();
    ctx.anim_count = st.anim_states.size();
    for (int dep_idx : prog.derived_eval_order) {
        double v = 0.0;
        std::string err;
        if (!EvalExpression(prog.parameters[static_cast<size_t>(dep_idx)].derived_expr, ctx, v, err)) {
            if (out_error) *out_error = err;
            st.last_error = err;
            return false;
        }
        st.effective[static_cast<size_t>(dep_idx)] = v;
    }
    return true;
}

bool SpfStateStore::RecomputeEffectiveIncremental(
    int idx,
    const std::vector<int>& changed_vars,
    const ExprEvalContext& env_ctx,
    std::string* out_error,
    bool sample_springs) {
    const auto& prog = programs_[static_cast<size_t>(idx)];
    auto& st = states_[static_cast<size_t>(idx)];
    if (sample_springs && !prog.springs.empty()) st.spring_input_dirty = true;
    if (st.effective.size() != prog.parameters.size()) {
        return RecomputeEffective(idx, env_ctx, out_error, sample_springs);
    }

    for (int vi : changed_vars) {
        if (vi < 0 || static_cast<size_t>(vi) >= prog.parameters.size()) continue;
        const size_t u = static_cast<size_t>(vi);
        if (!prog.parameters[u].is_derived) {
            bool driven_by_spring = false;
            for (size_t si = 0; si < prog.springs.size() && si < st.spring_states.size(); ++si) {
                if (prog.springs[si].param_index == vi) {
                    st.effective[u] = st.spring_states[si].value;
                    driven_by_spring = true;
                    break;
                }
            }
            if (!driven_by_spring) {
                st.effective[u] = st.has_anim_sample[u] ? st.anim_overrides[u] : st.configured[u];
            }
        }
    }

    ExprEvalContext ctx = env_ctx;
    ctx.vars = st.effective.data();
    ctx.var_count = st.effective.size();
    ctx.interacts = st.interact_states.data();
    ctx.interact_count = st.interact_states.size();
    ctx.anims = st.anim_states.data();
    ctx.anim_count = st.anim_states.size();

    if (changed_vars.size() == 1) {
        const int v0 = changed_vars[0];
        if (v0 >= 0 && static_cast<size_t>(v0) < prog.var_to_derived_deps.size()) {
            for (int dep_idx : prog.var_to_derived_deps[static_cast<size_t>(v0)]) {
                double v = 0.0;
                std::string err;
                if (!EvalExpression(prog.parameters[static_cast<size_t>(dep_idx)].derived_expr, ctx, v, err)) {
                    if (out_error) *out_error = err;
                    st.last_error = err;
                    return false;
                }
                st.effective[static_cast<size_t>(dep_idx)] = v;
            }
        }
        return true;
    }

    std::vector<uint8_t> need(prog.parameters.size(), 0);
    bool any_dep = false;
    for (int vi : changed_vars) {
        if (vi < 0 || static_cast<size_t>(vi) >= prog.var_to_derived_deps.size()) continue;
        for (int dep_idx : prog.var_to_derived_deps[static_cast<size_t>(vi)]) {
            if (dep_idx >= 0 && static_cast<size_t>(dep_idx) < need.size()) {
                need[static_cast<size_t>(dep_idx)] = 1;
                any_dep = true;
            }
        }
    }
    if (!any_dep) return true;
    for (int dep_idx : prog.derived_eval_order) {
        if (dep_idx < 0 || static_cast<size_t>(dep_idx) >= need.size() || !need[static_cast<size_t>(dep_idx)]) continue;
        double v = 0.0;
        std::string err;
        if (!EvalExpression(prog.parameters[static_cast<size_t>(dep_idx)].derived_expr, ctx, v, err)) {
            if (out_error) *out_error = err;
            st.last_error = err;
            return false;
        }
        st.effective[static_cast<size_t>(dep_idx)] = v;
    }
    return true;
}

void SpfStateStore::EmitDirtyCommandsFromMask(
    const ModProgram& prog,
    uint32_t dom_mask,
    const std::string& target_id,
    EventSource source,
    bool interaction_only,
    std::vector<RuntimeCommand>& out_cmds,
    std::string_view scope_key) const {
    const std::string sk(scope_key);
    if (dom_mask & kDomSections) {
        out_cmds.push_back({RuntimeCommand::Kind::SectionsDirty, prog.mod_id, target_id, 0.0, source, interaction_only, sk});
    }
    if (dom_mask & kDomMorphs) {
        out_cmds.push_back({RuntimeCommand::Kind::MorphsDirty, prog.mod_id, target_id, 0.0, source, interaction_only, sk});
    }
    if (dom_mask & kDomMaterials) {
        out_cmds.push_back({RuntimeCommand::Kind::MaterialsDirty, prog.mod_id, target_id, 0.0, source, interaction_only, sk});
    }
    if (dom_mask & kDomPhysics) {
        out_cmds.push_back({RuntimeCommand::Kind::PhysicsDirty, prog.mod_id, target_id, 0.0, source, interaction_only, sk});
    }
    if (dom_mask & kDomAttachments) {
        out_cmds.push_back({RuntimeCommand::Kind::AttachmentsDirty, prog.mod_id, target_id, 0.0, source, interaction_only, sk});
    }
    if (dom_mask & kDomMpc) {
        out_cmds.push_back({RuntimeCommand::Kind::MpcDirty, prog.mod_id, target_id, 0.0, source, interaction_only, sk});
    }
    if (dom_mask & kDomAnimations) {
        out_cmds.push_back({RuntimeCommand::Kind::AnimationsDirty, prog.mod_id, target_id, 0.0, source, interaction_only, sk});
    }
}

void SpfStateStore::RecomputeScopedEffective(int idx, const std::string& scope_key, const ExprEvalContext& env_ctx) {
    if (idx < 0 || static_cast<size_t>(idx) >= programs_.size()) return;
    const auto& prog = programs_[static_cast<size_t>(idx)];
    auto& st = states_[static_cast<size_t>(idx)];
    auto sit = st.instance_overrides.find(scope_key);
    if (sit == st.instance_overrides.end()) return;
    auto& sc = sit->second;
    const size_t n = prog.parameters.size();
    if (sc.configured.size() != n) sc.configured = st.configured;
    if (sc.has_override.size() != n) sc.has_override.resize(n, 0);
    sc.effective = st.effective;
    if (sc.effective.size() != n) sc.effective.resize(n, 0.0);
    for (size_t i = 0; i < n; ++i) {
        if (!prog.parameters[i].is_derived && sc.has_override[i]) {
            sc.effective[i] = sc.configured[i];
        }
    }
    ExprEvalContext ctx = env_ctx;
    ctx.vars = sc.effective.data();
    ctx.var_count = sc.effective.size();
    ctx.interacts = st.interact_states.data();
    ctx.interact_count = st.interact_states.size();
    ctx.anims = st.anim_states.data();
    ctx.anim_count = st.anim_states.size();
    for (int dep_idx : prog.derived_eval_order) {
        double v = 0.0;
        std::string err;
        if (EvalExpression(prog.parameters[static_cast<size_t>(dep_idx)].derived_expr, ctx, v, err)) {
            sc.effective[static_cast<size_t>(dep_idx)] = v;
        }
    }
}

void SpfStateStore::SyncSharedChangeIntoScopes(int idx, const ExprEvalContext& env_ctx) {
    if (idx < 0 || static_cast<size_t>(idx) >= states_.size()) return;
    auto& st = states_[static_cast<size_t>(idx)];
    if (st.instance_overrides.empty()) return;
    for (auto& [skey, sc] : st.instance_overrides) {
        for (size_t i = 0; i < sc.configured.size() && i < st.configured.size(); ++i) {
            if (!sc.has_override[i]) sc.configured[i] = st.configured[i];
        }
        RecomputeScopedEffective(idx, skey, env_ctx);
    }
}

void SpfStateStore::SetGlobalPaused(bool paused) {
    if (global_paused_ == paused) return;
    global_paused_ = paused;
    ExprEvalContext env;
    if (!paused) {
        for (size_t i = 0; i < programs_.size(); ++i) {
            const auto& prog = programs_[i];
            auto& st = states_[i];
            bool any_changed = false;
            std::vector<size_t> bfs_q;
            for (size_t a = 0; a < prog.animations.size(); ++a) {
                if (!prog.animations[a].HasCurveTracks() && prog.animations[a].auto_play) {
                    if (!st.anim_states[a].playing) any_changed = true;
                    st.anim_states[a].playing = true;
                    st.anim_states[a].time_sec = 0.0;
                    if (prog.animations[a].when_expr.IsEmpty()) bfs_q.push_back(a);
                }
            }
            // Mirror PublishGeneration unconditional sync_anim BFS so companion UI & anim.<id>.playing stay synced!
            for (size_t qi = 0; qi < bfs_q.size(); ++qi) {
                const auto& src = prog.animations[bfs_q[qi]];
                for (const auto& sid : src.sync_anims) {
                    auto sit = prog.anim_to_index.find(ToLowerAscii(sid));
                    if (sit == prog.anim_to_index.end()) {
                        sit = prog.anim_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(sid, "Animation")));
                    }
                    if (sit != prog.anim_to_index.end()) {
                        const size_t ci = static_cast<size_t>(sit->second);
                        if (ci < st.anim_states.size() && !prog.animations[ci].HasCurveTracks() && !st.anim_states[ci].playing) {
                            st.anim_states[ci].playing = true;
                            st.anim_states[ci].time_sec = 0.0;
                            any_changed = true;
                            if (prog.animations[ci].when_expr.IsEmpty()) bfs_q.push_back(ci);
                        }
                    }
                }
            }
            if (any_changed && prog.has_anim_state_consumers) {
                RecomputeEffective(static_cast<int>(i), env, nullptr, /*sample_springs=*/true);
            }
        }
        return;
    }
    for (auto index : dynamic_programs_) {
        if (!programs_[index].interacts.empty()) ResetInteraction(programs_[index].mod_id, {});
    }
    for (size_t i = 0; i < programs_.size(); ++i) {
        bool any_changed = false;
        for (size_t a = 0; a < programs_[i].animations.size(); ++a) {
            if (!programs_[i].animations[a].HasCurveTracks()) {
                if (states_[i].anim_states[a].playing) any_changed = true;
                states_[i].anim_states[a].playing = false;
                states_[i].anim_states[a].time_sec = 0.0;
            }
        }
        if (any_changed && programs_[i].has_anim_state_consumers) {
            RecomputeEffective(static_cast<int>(i), env, nullptr, /*sample_springs=*/true);
        }
    }
}

ReloadReport SpfStateStore::PublishGeneration(std::vector<ModProgram> candidates) {
    ReloadReport report;
    const uint64_t next_gen = generation_.load(std::memory_order_relaxed) + 1u;
    report.generation = next_gen;

    std::vector<ModProgram> next_programs;
    std::vector<ModRuntimeState> next_states;
    std::unordered_map<std::string, int> next_index;

    for (auto& cand : candidates) {
        const std::string key = ToLowerAscii(cand.mod_id);
        // Reject duplicate mod_id cleanly so programs_/states_/mod_id_to_index_ remain strictly 1:1 (no ghost entries!).
        if (!key.empty() && next_index.count(key) > 0) {
            ++report.failed_mods;
            report.errors.push_back("Duplicate mod_id '" + cand.mod_id + "' ignored (" + cand.source_path + ")");
            continue;
        }
        const int old_idx = FindProgramIndex(cand.mod_id);

        if (!cand.valid) {
            ++report.failed_mods;
            for (const auto& d : cand.diagnostics) {
                report.errors.push_back(cand.mod_id + ":" + std::to_string(d.line) + " [" + d.section + "] " + d.message);
            }
            // EFF rollback guarantee: retain last valid program + runtime state on compile failure!
            if (old_idx >= 0) {
                ModProgram kept_p = programs_[static_cast<size_t>(old_idx)];
                ModRuntimeState kept_s = states_[static_cast<size_t>(old_idx)];
                if (!cand.diagnostics.empty()) kept_s.last_error = cand.diagnostics.front().message;
                next_index[key] = static_cast<int>(next_programs.size());
                next_programs.push_back(std::move(kept_p));
                next_states.push_back(std::move(kept_s));
                ++report.preserved_mods;
            }
            continue;
        }

        ModRuntimeState st;
        st.mod_id = cand.mod_id;
        const size_t n = cand.parameters.size();
        st.configured.resize(n, 0.0);
        st.effective.resize(n, 0.0);
        st.anim_overrides.resize(n, 0.0);
        st.has_anim_sample.resize(n, 0);
        st.anim_states.resize(cand.animations.size());
        for (size_t ai = 0; ai < cand.animations.size(); ++ai) {
            st.anim_states[ai].playing = cand.animations[ai].auto_play;
            st.anim_states[ai].time_sec = 0.0;
            st.anim_states[ai].duration = std::max(1e-4, cand.animations[ai].duration);
            if (old_idx >= 0) {
                const auto& old_prog = programs_[static_cast<size_t>(old_idx)];
                const auto& old_st = states_[static_cast<size_t>(old_idx)];
                const auto oit = old_prog.anim_to_index.find(ToLowerAscii(cand.animations[ai].id));
                if (oit != old_prog.anim_to_index.end() &&
                    static_cast<size_t>(oit->second) < old_st.anim_states.size()) {
                    st.anim_states[ai].playing = old_st.anim_states[static_cast<size_t>(oit->second)].playing;
                    st.anim_states[ai].time_sec = old_st.anim_states[static_cast<size_t>(oit->second)].time_sec;
                }
            }
        }
        if (old_idx < 0) {
            // Propagate initial auto_play across unconditional sync_anim chains (cycle-safe BFS).
            // Animations gated by when= propagate dynamically in SpfUeRuntime::ApplyComponentState!
            std::vector<size_t> q;
            for (size_t ai = 0; ai < cand.animations.size(); ++ai) {
                if (st.anim_states[ai].playing && cand.animations[ai].when_expr.IsEmpty()) q.push_back(ai);
            }
            for (size_t qi = 0; qi < q.size(); ++qi) {
                const auto& src = cand.animations[q[qi]];
                for (const auto& sid : src.sync_anims) {
                    const auto sit = cand.anim_to_index.find(ToLowerAscii(sid));
                    if (sit != cand.anim_to_index.end()) {
                        const size_t ci = static_cast<size_t>(sit->second);
                        if (ci < st.anim_states.size() && !st.anim_states[ci].playing) {
                            st.anim_states[ci].playing = true;
                            if (cand.animations[ci].when_expr.IsEmpty()) q.push_back(ci);
                        }
                    }
                }
            }
        }
        st.spring_states.resize(cand.springs.size());
        for (size_t si = 0; si < cand.springs.size(); ++si) {
            st.spring_states[si].Reset(cand.springs[si].initial);
        }
        st.interact_states.resize(cand.interacts.size());
        st.interact_enabled = cand.interact_enabled_default;
        st.stamp_buffers.resize(cand.stamp_buffers.size());
        for (size_t bi = 0; bi < cand.stamp_buffers.size(); ++bi) {
            st.stamp_buffers[bi].slots.resize(static_cast<size_t>(std::max(1, cand.stamp_buffers[bi].capacity)));
            st.stamp_buffers[bi].write_cursor = 0;
        }

        const auto pers_it = persisted_.find(key);
        if (pers_it != persisted_.end()) {
            st.key_overrides = pers_it->second.key_overrides;
            if (pers_it->second.has_interact_enabled) {
                st.interact_enabled = pers_it->second.interact_enabled;
            }
            for (size_t bi = 0; bi < cand.stamp_buffers.size(); ++bi) {
                const auto& decl = cand.stamp_buffers[bi];
                if (!decl.persist) continue;
                const auto sbit = pers_it->second.stamp_buffers.find(ToLowerAscii(decl.id));
                if (sbit != pers_it->second.stamp_buffers.end()) {
                    auto& buf = st.stamp_buffers[bi];
                    const size_t cnt = std::min(buf.slots.size(), sbit->second.size());
                    for (size_t si = 0; si < cnt; ++si) {
                        buf.slots[si].xyzw = sbit->second[si];
                        buf.slots[si].active = true;
                    }
                    buf.write_cursor = buf.slots.empty() ? 0 : (cnt % buf.slots.size());
                }
            }
        }
        if (old_idx >= 0) {
            const auto& old_prog = programs_[static_cast<size_t>(old_idx)];
            const auto& old_st = states_[static_cast<size_t>(old_idx)];
            st.key_overrides = old_st.key_overrides;
            if (old_st.interact_enabled != old_prog.interact_enabled_default) {
                st.interact_enabled = old_st.interact_enabled;
            }
            for (size_t bi = 0; bi < cand.stamp_buffers.size(); ++bi) {
                const auto oit = old_prog.stamp_buffer_to_index.find(ToLowerAscii(cand.stamp_buffers[bi].id));
                if (oit != old_prog.stamp_buffer_to_index.end() &&
                    static_cast<size_t>(oit->second) < old_st.stamp_buffers.size()) {
                    const auto& obuf = old_st.stamp_buffers[static_cast<size_t>(oit->second)];
                    auto& nbuf = st.stamp_buffers[bi];
                    nbuf.Clear();
                    size_t dst = 0;
                    for (const auto& s : obuf.slots) {
                        if (s.active && dst < nbuf.slots.size()) {
                            nbuf.slots[dst++] = s;
                        }
                    }
                    nbuf.write_cursor = nbuf.slots.empty() ? 0 : (dst % nbuf.slots.size());
                }
            }
        }

        for (size_t pi = 0; pi < n; ++pi) {
            const auto& np = cand.parameters[pi];
            double chosen = np.default_value;

            if (!np.is_derived && np.reload == ReloadPolicy::Preserve) {
                bool found_in_old = false;
                if (old_idx >= 0) {
                    const auto& old_prog = programs_[static_cast<size_t>(old_idx)];
                    const auto& old_st = states_[static_cast<size_t>(old_idx)];
                    const int opi = old_prog.FindVar(np.variable);
                    if (opi >= 0) {
                        found_in_old = true;
                        const auto& op = old_prog.parameters[static_cast<size_t>(opi)];
                        const double cur_val = old_st.configured[static_cast<size_t>(opi)];
                        // EFF 3-way merge: adopt new_default if user never modified from old_default;
                        // otherwise keep user value if compatible with new type & range.
                        const bool user_modified = std::fabs(cur_val - op.default_value) > 1e-6;
                        if (user_modified && !op.is_derived && op.type == np.type) {
                            double coerced = 0.0;
                            if (ValidateAndCoerce(np, cur_val, coerced, nullptr)) {
                                chosen = coerced;
                            }
                        } else if (!user_modified && np.persist && pers_it != persisted_.end()) {
                            // User left param at old_default on hot-reload: drop stale persisted value so
                            // new author default survives both now and on next cold boot!
                            persisted_[key].params.erase(ToLowerAscii(np.variable));
                        }
                    }
                }
                // Consult persisted state ONLY on cold boot (old_idx < 0) or for newly added variables!
                if (!found_in_old && np.persist && pers_it != persisted_.end()) {
                    const auto pit = pers_it->second.params.find(ToLowerAscii(np.variable));
                    if (pit != pers_it->second.params.end()) {
                        double coerced = 0.0;
                        if (ValidateAndCoerce(np, pit->second, coerced, nullptr)) {
                            chosen = coerced;
                        }
                    }
                }
            }
            st.configured[pi] = chosen;
        }

        // Migrate per-role / per-instance scoped overrides across compatible F10 hot-reload
        if (old_idx >= 0 && cand.instance_scope != InstanceScope::Shared) {
            const auto& old_prog = programs_[static_cast<size_t>(old_idx)];
            const auto& old_st = states_[static_cast<size_t>(old_idx)];
            for (const auto& [skey, osc] : old_st.instance_overrides) {
                ScopedParamState nsc;
                nsc.configured = st.configured;
                nsc.effective = st.configured;
                nsc.has_override.assign(n, 0);
                bool any_ovr = false;
                for (size_t pi = 0; pi < n; ++pi) {
                    const auto& np = cand.parameters[pi];
                    if (np.is_derived || np.reload != ReloadPolicy::Preserve) continue;
                    const int opi = old_prog.FindVar(np.variable);
                    if (opi >= 0 && static_cast<size_t>(opi) < osc.has_override.size() &&
                        osc.has_override[static_cast<size_t>(opi)] != 0) {
                        const auto& op = old_prog.parameters[static_cast<size_t>(opi)];
                        double coerced = 0.0;
                        if (!op.is_derived && op.type == np.type &&
                            ValidateAndCoerce(np, osc.configured[static_cast<size_t>(opi)], coerced, nullptr)) {
                            nsc.configured[pi] = coerced;
                            nsc.has_override[pi] = 1;
                            any_ovr = true;
                        }
                    }
                }
                if (any_ovr) st.instance_overrides[skey] = std::move(nsc);
            }
        }

        for (const auto& w : cand.warnings) {
            report.warnings.push_back(cand.mod_id + ":" + std::to_string(w.line) + " [" + w.section + "] " + w.message);
        }

        next_index[key] = static_cast<int>(next_programs.size());
        next_programs.push_back(std::move(cand));
        next_states.push_back(std::move(st));
        ++report.loaded_mods;
    }

    // Check mod dependency / conflict declarations across the published generation
    for (const auto& p : next_programs) {
        for (const auto& req : p.requires_mods) {
            if (next_index.count(ToLowerAscii(req)) == 0) {
                report.warnings.push_back(p.mod_id + ": missing required mod '" + req + "'");
            }
        }
        for (const auto& conf : p.conflicts_mods) {
            if (next_index.count(ToLowerAscii(conf)) > 0) {
                report.warnings.push_back(p.mod_id + ": declared conflict with loaded mod '" + conf + "'");
            }
        }
    }

    programs_ = std::move(next_programs);
    states_ = std::move(next_states);
    mod_id_to_index_ = std::move(next_index);
    last_reload_errors_ = report.errors;
    last_reload_warnings_ = report.warnings;
    RebuildKeyIndex();
    dynamic_programs_.clear();
    curve_programs_.clear();
    physics_programs_.clear();
    material_programs_.clear();
    attachment_programs_.clear();
    mpc_programs_.clear();
    has_continuous_mpc_ = false;
    mesh_paths_.clear();
    mesh_names_.clear();
    has_pointer_consumer_ = false;
    has_global_rules_ = false;
    has_global_physics_rules_ = false;
    has_author_physics_layers_ = false;
    for (size_t i = 0; i < programs_.size(); ++i) {
        const auto& p = programs_[i];
        if (!p.physics_layers.empty()) has_author_physics_layers_ = true;
        if (p.kind == ModKind::CharacterMod) {
            // Preserve publication order and coalesce repeated aliases within one mod.
            auto add = [i](MeshIndex& index, const std::string& key) {
                if (key.empty()) return;
                auto& ids = index[ToLowerAscii(key)];
                if (ids.empty() || ids.back() != i) ids.push_back(i);
            };
            for (const auto& path : p.target_mesh_paths) add(mesh_paths_, path);
            for (const auto& name : p.target_mesh_names) add(mesh_names_, name);
        }
        bool has_any_phys = false;
        for (const auto& r : p.rules) {
            if (r.simulate_profile_index >= 0) {
                if (!has_any_phys) {
                    physics_programs_.push_back(i);
                    has_any_phys = true;
                }
                if (r.scope == RuleScope::Global) {
                    has_global_rules_ = true;
                    has_global_physics_rules_ = true;
                }
            }
        }
        for (const auto& mo : p.material_overrides) {
            if (mo.scope == RuleScope::Global) {
                material_programs_.push_back(i);
                has_global_rules_ = true;
                break;
            }
        }
        if (p.has_global_attachments) {
            attachment_programs_.push_back(i);
            has_global_rules_ = true;
        }
        if (!p.mpc_overrides.empty()) {
            mpc_programs_.push_back(i);
            for (const auto& mpc : p.mpc_overrides) {
                if (mpc.continuous) {
                    has_continuous_mpc_ = true;
                    break;
                }
            }
        }
        if (!p.springs.empty() || !p.interacts.empty()) dynamic_programs_.push_back(i);
        if (p.has_anim_time_consumers) {
            curve_programs_.push_back(i);
        } else {
            for (const auto& a : p.animations) {
                if (a.HasCurveTracks()) { curve_programs_.push_back(i); break; }
            }
        }
        has_pointer_consumer_ |= (p.uses_pointer_or_interact && states_[i].interact_enabled);
        for (const auto& it : p.interacts) {
            if (it.scope == RuleScope::Global) has_global_rules_ = true;
        }
    }

    ExprEvalContext default_env;
    for (int i = 0; i < static_cast<int>(programs_.size()); ++i) {
        RecomputeEffective(i, default_env, nullptr);
        SyncSharedChangeIntoScopes(i, default_env);
    }
    generation_.store(next_gen, std::memory_order_release);
    return report;
}

bool SpfStateStore::SetParameterValue(
    const std::string& mod_id,
    int param_index,
    double value,
    EventSource source,
    const ExprEvalContext& env_ctx,
    std::vector<RuntimeCommand>& out_cmds,
    std::string* out_error) {
    const int idx = FindProgramIndex(mod_id);
    if (idx < 0) {
        if (out_error) *out_error = "Unknown mod_id: " + mod_id;
        return false;
    }
    const auto& prog = programs_[static_cast<size_t>(idx)];
    if (param_index < 0 || param_index >= static_cast<int>(prog.parameters.size())) {
        if (out_error) *out_error = "Parameter index out of range";
        return false;
    }
    const auto& decl = prog.parameters[static_cast<size_t>(param_index)];
    double coerced = 0.0;
    if (!ValidateAndCoerce(decl, value, coerced, out_error)) return false;

    auto& st = states_[static_cast<size_t>(idx)];
    const bool had_anim_sample = st.has_anim_sample[static_cast<size_t>(param_index)] != 0;
    const double prev_effective = st.effective[static_cast<size_t>(param_index)];
    const bool changed = std::fabs(st.configured[static_cast<size_t>(param_index)] - coerced) > 1e-6 ||
                         (had_anim_sample && std::fabs(prev_effective - coerced) > 1e-6);
    st.configured[static_cast<size_t>(param_index)] = coerced;
    // Manual write takes ownership from active animation channel (EFF semantics)
    st.has_anim_sample[static_cast<size_t>(param_index)] = 0;
    st.dirty = true;
    RecomputeEffectiveIncremental(idx, {param_index}, env_ctx, out_error);
    if (!st.instance_overrides.empty()) SyncSharedChangeIntoScopes(idx, env_ctx);

    if (decl.persist) {
        persisted_[ToLowerAscii(mod_id)].params[ToLowerAscii(decl.variable)] = coerced;
    }

    if (!changed) return true;

    const uint32_t dom_mask =
        (static_cast<size_t>(param_index) < prog.var_to_dirty_domains.size())
            ? prog.var_to_dirty_domains[static_cast<size_t>(param_index)]
            : kDomAll;
    const bool sections_changed = (dom_mask & kDomSections) != 0u;
    std::string target_label = decl.variable;
    for (const auto& g : prog.toggle_groups) {
        if (g.param_index == param_index) {
            target_label = g.group_id;
            break;
        }
    }
    EmitDirtyCommandsFromMask(prog, dom_mask, target_label, source, false, out_cmds);

    DispatchRulesAfterCommit(idx, {param_index}, sections_changed, source, env_ctx, out_cmds);
    PropagateSyncChannel(idx, param_index, coerced, source, env_ctx, out_cmds);
    return true;
}

bool SpfStateStore::SetScopedParameterValue(
    const std::string& mod_id,
    const std::string& scope_key,
    int param_index,
    double value,
    EventSource source,
    const ExprEvalContext& env_ctx,
    std::vector<RuntimeCommand>& out_cmds,
    std::string* out_error) {
    if (scope_key.empty()) {
        return SetParameterValue(mod_id, param_index, value, source, env_ctx, out_cmds, out_error);
    }
    const int idx = FindProgramIndex(mod_id);
    if (idx < 0) {
        if (out_error) *out_error = "Unknown mod_id: " + mod_id;
        return false;
    }
    const auto& prog = programs_[static_cast<size_t>(idx)];
    if (prog.instance_scope == InstanceScope::Shared) {
        return SetParameterValue(mod_id, param_index, value, source, env_ctx, out_cmds, out_error);
    }
    if (param_index < 0 || param_index >= static_cast<int>(prog.parameters.size())) {
        if (out_error) *out_error = "Parameter index out of range";
        return false;
    }
    const auto& decl = prog.parameters[static_cast<size_t>(param_index)];
    double coerced = 0.0;
    if (!ValidateAndCoerce(decl, value, coerced, out_error)) return false;

    auto& st = states_[static_cast<size_t>(idx)];
    constexpr size_t kMaxScopedOverrides = 128u;
    if (st.instance_overrides.find(scope_key) == st.instance_overrides.end() &&
        st.instance_overrides.size() >= kMaxScopedOverrides) {
        st.instance_overrides.erase(st.instance_overrides.begin());
    }
    auto [sit, inserted] = st.instance_overrides.try_emplace(scope_key);
    auto& sc = sit->second;
    if (inserted || sc.configured.size() != prog.parameters.size()) {
        sc.configured = st.configured;
        sc.effective = st.effective;
        sc.has_override.assign(prog.parameters.size(), 0);
    }
    const size_t u = static_cast<size_t>(param_index);
    const bool changed = (!sc.has_override[u]) || std::fabs(sc.configured[u] - coerced) > 1e-6;
    sc.configured[u] = coerced;
    sc.has_override[u] = 1;
    st.dirty = true;
    RecomputeScopedEffective(idx, scope_key, env_ctx);
    if (!changed) return true;

    const uint32_t dom_mask =
        (u < prog.var_to_dirty_domains.size()) ? prog.var_to_dirty_domains[u] : kDomAll;
    EmitDirtyCommandsFromMask(prog, dom_mask, decl.variable, source, false, out_cmds, scope_key);
    DispatchRulesAfterCommit(idx, {param_index}, (dom_mask & kDomSections) != 0u, source, env_ctx, out_cmds);
    return true;
}

void SpfStateStore::ClearScopedOverrides(const std::string& mod_id, const std::string& scope_key) {
    const int idx = FindProgramIndex(mod_id);
    if (idx < 0) return;
    auto& st = states_[static_cast<size_t>(idx)];
    if (scope_key.empty()) {
        st.instance_overrides.clear();
    } else {
        st.instance_overrides.erase(scope_key);
    }
}

bool SpfStateStore::CycleToggleGroup(
    const std::string& mod_id,
    int group_index,
    EventSource source,
    const ExprEvalContext& env_ctx,
    std::vector<RuntimeCommand>& out_cmds,
    std::string* out_error) {
    const int idx = FindProgramIndex(mod_id);
    if (idx < 0) return false;
    const auto& prog = programs_[static_cast<size_t>(idx)];
    if (group_index < 0 || group_index >= static_cast<int>(prog.toggle_groups.size())) return false;
    const auto& g = prog.toggle_groups[static_cast<size_t>(group_index)];
    if (g.states.empty() || g.param_index < 0) return false;
    const int cur = static_cast<int>(std::round(states_[static_cast<size_t>(idx)].configured[static_cast<size_t>(g.param_index)]));
    const int next = (cur + 1) % static_cast<int>(g.states.size());
    return SetParameterValue(mod_id, g.param_index, static_cast<double>(next), source, env_ctx, out_cmds, out_error);
}

bool SpfStateStore::SetToggleGroupState(
    const std::string& mod_id,
    int group_index,
    int state_index,
    EventSource source,
    const ExprEvalContext& env_ctx,
    std::vector<RuntimeCommand>& out_cmds,
    std::string* out_error) {
    const int idx = FindProgramIndex(mod_id);
    if (idx < 0) return false;
    const auto& prog = programs_[static_cast<size_t>(idx)];
    if (group_index < 0 || group_index >= static_cast<int>(prog.toggle_groups.size())) return false;
    const auto& g = prog.toggle_groups[static_cast<size_t>(group_index)];
    if (g.param_index < 0) return false;
    return SetParameterValue(mod_id, g.param_index, static_cast<double>(state_index), source, env_ctx, out_cmds, out_error);
}

bool SpfStateStore::ExecuteActionInstructions(
    int mod_idx,
    const ActionDecl& action,
    std::vector<double>& scratch_configured,
    const ExprEvalContext& env_ctx,
    std::vector<RuntimeCommand>& pending_cmds,
    PendingActionEffects& pending_effects,
    uint32_t& io_steps,
    int call_depth,
    std::string* out_error,
    std::vector<double>* shared_eval_vars) const {
    if (call_depth > 32) {
        if (out_error) *out_error = "Action call depth limit exceeded";
        return false;
    }
    const auto& prog = programs_[static_cast<size_t>(mod_idx)];
    const auto& cur_st = states_[static_cast<size_t>(mod_idx)];
    // Read expressions against live effective values (curve anim tracks, springs, derived params)
    // overlaid with any in-flight transactional writes in scratch_configured!
    std::vector<double> owned_eval_vars;
    if (!shared_eval_vars) {
        owned_eval_vars = cur_st.effective;
        if (owned_eval_vars.size() < scratch_configured.size()) owned_eval_vars = scratch_configured;
        for (size_t i = 0; i < scratch_configured.size() && i < cur_st.configured.size(); ++i) {
            if (std::fabs(scratch_configured[i] - cur_st.configured[i]) > 1e-12) {
                owned_eval_vars[i] = scratch_configured[i];
            }
        }
        shared_eval_vars = &owned_eval_vars;
    }
    std::vector<double>& eval_vars = *shared_eval_vars;
    std::vector<double> locals(action.local_names.size(), 0.0);

    size_t pc = 0;
    while (pc < action.code.size()) {
        if (++io_steps > kMaxVmInstructions) {
            if (out_error) *out_error = "Action instruction limit exceeded (65536)";
            return false;
        }
        const auto& ins = action.code[pc++];
        ExprEvalContext ctx = env_ctx;
        ctx.vars = eval_vars.data();
        ctx.var_count = eval_vars.size();
        ctx.locals = locals.data();
        ctx.local_count = locals.size();
        ctx.interacts = cur_st.interact_states.data();
        ctx.interact_count = cur_st.interact_states.size();
        ctx.anims = cur_st.anim_states.data();
        ctx.anim_count = cur_st.anim_states.size();

        switch (ins.op) {
            case ActionOpCode::AssignVar: {
                double val = 0.0;
                std::string err;
                if (!EvalExpression(action.exprs[ins.expr_idx], ctx, val, err, &io_steps)) {
                    if (out_error) *out_error = err;
                    return false;
                }
                double coerced = 0.0;
                if (!ValidateAndCoerce(prog.parameters[ins.target_idx], val, coerced, out_error)) {
                    return false;
                }
                scratch_configured[ins.target_idx] = coerced;
                if (ins.target_idx < eval_vars.size()) eval_vars[ins.target_idx] = coerced;
                break;
            }
            case ActionOpCode::AssignLocal: {
                double val = 0.0;
                std::string err;
                if (!EvalExpression(action.exprs[ins.expr_idx], ctx, val, err, &io_steps)) {
                    if (out_error) *out_error = err;
                    return false;
                }
                locals[ins.target_idx] = val;
                break;
            }
            case ActionOpCode::JumpIfFalse: {
                double cond = 0.0;
                std::string err;
                if (!EvalExpression(action.exprs[ins.expr_idx], ctx, cond, err, &io_steps)) {
                    if (out_error) *out_error = err;
                    return false;
                }
                if (std::fabs(cond) < 1e-12 && ins.jump_pc >= 0) {
                    pc = static_cast<size_t>(ins.jump_pc);
                }
                break;
            }
            case ActionOpCode::Jump:
                if (ins.jump_pc >= 0) pc = static_cast<size_t>(ins.jump_pc);
                break;
            case ActionOpCode::CallAction:
                if (!ExecuteActionInstructions(
                        mod_idx, prog.actions[ins.target_idx], scratch_configured,
                        env_ctx, pending_cmds, pending_effects, io_steps, call_depth + 1, out_error, &eval_vars)) {
                    return false;
                }
                break;
            case ActionOpCode::PlayAnim:
                pending_cmds.push_back({RuntimeCommand::Kind::PlayAnim, prog.mod_id,
                                        prog.animations[ins.target_idx].id, 0.0, EventSource::External});
                break;
            case ActionOpCode::PauseAnim:
                pending_cmds.push_back({RuntimeCommand::Kind::PauseAnim, prog.mod_id,
                                        prog.animations[ins.target_idx].id, 0.0, EventSource::External});
                break;
            case ActionOpCode::StopAnim:
                pending_cmds.push_back({RuntimeCommand::Kind::StopAnim, prog.mod_id,
                                        prog.animations[ins.target_idx].id, 0.0, EventSource::External});
                break;
            case ActionOpCode::RunTransition: {
                double dur = 0.5;
                std::string err;
                EvalExpression(prog.transitions[ins.target_idx].seconds_expr, ctx, dur, err, &io_steps);
                pending_cmds.push_back({RuntimeCommand::Kind::RunTransition, prog.mod_id,
                                        prog.transitions[ins.target_idx].id, dur, EventSource::External});
                break;
            }
            case ActionOpCode::SimulatePhysics:
                break;
            case ActionOpCode::SetToggleState:
                break;
            case ActionOpCode::Stamp: {
                const int arg_cnt = std::clamp<int>(ins.jump_pc, 3, 4);
                std::array<float, 4> xyzw = {0.0f, 0.0f, 0.0f, 0.0f};
                for (int ai = 0; ai < arg_cnt; ++ai) {
                    const size_t eidx = static_cast<size_t>(ins.expr_idx) + static_cast<size_t>(ai);
                    if (eidx >= action.exprs.size()) return false;
                    double v = 0.0;
                    std::string err;
                    if (!EvalExpression(action.exprs[eidx], ctx, v, err, &io_steps)) {
                        if (out_error) *out_error = err;
                        return false;
                    }
                    xyzw[static_cast<size_t>(ai)] = std::isfinite(v) ? static_cast<float>(v) : 0.0f;
                }
                pending_effects.stamps.push_back({static_cast<int>(ins.target_idx), xyzw});
                break;
            }
            case ActionOpCode::ClearStamps: {
                const int bi = (ins.target_idx == 0xFFFFu) ? -1 : static_cast<int>(ins.target_idx);
                pending_effects.clear_stamp_buffers.push_back(bi);
                break;
            }
            case ActionOpCode::ResetSpring: {
                const int si = (ins.target_idx == 0xFFFFu) ? -1 : static_cast<int>(ins.target_idx);
                pending_effects.reset_springs.push_back(si);
                break;
            }
        }
    }
    return true;
}

void SpfStateStore::ApplyPendingActionEffects(
    int mod_idx,
    const PendingActionEffects& effects,
    uint32_t& io_dom_mask) {
    if (mod_idx < 0 || static_cast<size_t>(mod_idx) >= programs_.size()) return;
    const auto& prog = programs_[static_cast<size_t>(mod_idx)];
    auto& st = states_[static_cast<size_t>(mod_idx)];
    const std::string mod_key = ToLowerAscii(prog.mod_id);

    auto sync_persisted_buf = [&](size_t bi) {
        if (bi >= prog.stamp_buffers.size() || !prog.stamp_buffers[bi].persist) return;
        std::vector<std::array<float, 4>> active_list;
        for (const auto& s : st.stamp_buffers[bi].slots) {
            if (s.active) active_list.push_back(s.xyzw);
        }
        const std::string bkey = ToLowerAscii(prog.stamp_buffers[bi].id);
        if (active_list.empty()) {
            auto pit = persisted_.find(mod_key);
            if (pit != persisted_.end()) pit->second.stamp_buffers.erase(bkey);
        } else {
            persisted_[mod_key].stamp_buffers[bkey] = std::move(active_list);
        }
    };

    for (int bi : effects.clear_stamp_buffers) {
        if (bi < 0) {
            for (size_t i = 0; i < st.stamp_buffers.size(); ++i) {
                st.stamp_buffers[i].Clear();
                sync_persisted_buf(i);
            }
            if (!st.stamp_buffers.empty()) io_dom_mask |= kDomMaterials;
        } else if (static_cast<size_t>(bi) < st.stamp_buffers.size()) {
            st.stamp_buffers[static_cast<size_t>(bi)].Clear();
            sync_persisted_buf(static_cast<size_t>(bi));
            io_dom_mask |= kDomMaterials;
        }
    }

    for (const auto& op : effects.stamps) {
        if (op.buffer_index < 0 || static_cast<size_t>(op.buffer_index) >= st.stamp_buffers.size()) continue;
        const size_t bi = static_cast<size_t>(op.buffer_index);
        const auto& decl = prog.stamp_buffers[bi];
        auto& buf = st.stamp_buffers[bi];
        if (buf.slots.empty()) continue;

        int match_idx = -1;
        if (decl.merge_radius > 1e-6f) {
            const float r2 = decl.merge_radius * decl.merge_radius;
            float best_d2 = r2;
            for (size_t si = 0; si < buf.slots.size(); ++si) {
                if (!buf.slots[si].active) continue;
                const float dx = buf.slots[si].xyzw[0] - op.xyzw[0];
                const float dy = buf.slots[si].xyzw[1] - op.xyzw[1];
                const float d2 = dx * dx + dy * dy;
                if (d2 <= best_d2) {
                    best_d2 = d2;
                    match_idx = static_cast<int>(si);
                }
            }
        }

        if (match_idx >= 0) {
            auto& slot = buf.slots[static_cast<size_t>(match_idx)];
            if (decl.merge_mode == StampMergeMode::Replace) {
                slot.xyzw = op.xyzw;
            } else if (decl.merge_mode == StampMergeMode::Add) {
                slot.xyzw[2] += op.xyzw[2];
                slot.xyzw[3] += op.xyzw[3];
            } else {
                slot.xyzw[2] = std::max(slot.xyzw[2], op.xyzw[2]);
                slot.xyzw[3] = std::max(slot.xyzw[3], op.xyzw[3]);
            }
            slot.active = true;
        } else {
            size_t target = buf.write_cursor % buf.slots.size();
            for (size_t si = 0; si < buf.slots.size(); ++si) {
                if (!buf.slots[si].active) {
                    target = si;
                    break;
                }
            }
            buf.slots[target].xyzw = op.xyzw;
            buf.slots[target].active = true;
            buf.write_cursor = (target + 1u) % buf.slots.size();
        }
        sync_persisted_buf(bi);
        io_dom_mask |= kDomMaterials;
    }

    for (int si : effects.reset_springs) {
        auto reset_one = [&](size_t idx) {
            if (idx >= st.spring_states.size() || idx >= prog.springs.size()) return;
            const auto& sp = prog.springs[idx];
            st.spring_states[idx].Reset(sp.initial);
            st.spring_input_dirty = true;
            if (sp.param_index >= 0 && static_cast<size_t>(sp.param_index) < st.effective.size()) {
                st.effective[static_cast<size_t>(sp.param_index)] = sp.initial;
                if (static_cast<size_t>(sp.param_index) < prog.var_to_dirty_domains.size()) {
                    io_dom_mask |= prog.var_to_dirty_domains[static_cast<size_t>(sp.param_index)];
                }
            }
        };
        if (si < 0) {
            for (size_t i = 0; i < st.spring_states.size(); ++i) reset_one(i);
        } else {
            reset_one(static_cast<size_t>(si));
        }
    }
}

void SpfStateStore::RefreshPointerConsumerFlag() {
    bool any = false;
    for (size_t i = 0; i < programs_.size() && i < states_.size(); ++i) {
        if (programs_[i].uses_pointer_or_interact && states_[i].interact_enabled) {
            any = true;
            break;
        }
    }
    has_pointer_consumer_ = any;
}

bool SpfStateStore::IsModInteractEnabled(const std::string& mod_id) const {
    const int idx = FindProgramIndex(mod_id);
    if (idx < 0 || static_cast<size_t>(idx) >= states_.size()) return false;
    return states_[static_cast<size_t>(idx)].interact_enabled;
}

bool SpfStateStore::SetModInteractEnabled(const std::string& mod_id, bool enabled) {
    const int idx = FindProgramIndex(mod_id);
    if (idx < 0 || static_cast<size_t>(idx) >= states_.size()) return false;
    auto& st = states_[static_cast<size_t>(idx)];
    if (st.interact_enabled == enabled) return false;
    st.interact_enabled = enabled;
    auto& ps = persisted_[ToLowerAscii(mod_id)];
    ps.has_interact_enabled = true;
    ps.interact_enabled = enabled;
    RefreshPointerConsumerFlag();
    return true;
}

bool SpfStateStore::ExecuteAction(
    const std::string& mod_id,
    int action_index,
    EventSource source,
    const ExprEvalContext& env_ctx,
    std::vector<RuntimeCommand>& out_cmds,
    std::string* out_error) {
    const int idx = FindProgramIndex(mod_id);
    if (idx < 0) return false;
    const auto& prog = programs_[static_cast<size_t>(idx)];
    if (action_index < 0 || action_index >= static_cast<int>(prog.actions.size())) return false;
    return ExecuteRuleAction(mod_id, prog.actions[static_cast<size_t>(action_index)], source, env_ctx, out_cmds, out_error);
}

bool SpfStateStore::ExecuteRuleAction(
    const std::string& mod_id,
    const ActionDecl& inline_action,
    EventSource source,
    const ExprEvalContext& env_ctx,
    std::vector<RuntimeCommand>& out_cmds,
    std::string* out_error) {
    const int idx = FindProgramIndex(mod_id);
    if (idx < 0) return false;
    const auto& prog = programs_[static_cast<size_t>(idx)];
    auto& st = states_[static_cast<size_t>(idx)];
    // Transactional scratch execution: if ANY op fails, nothing is committed!
    std::vector<double> scratch = st.configured;
    std::vector<RuntimeCommand> pending_cmds;
    PendingActionEffects pending_effects;
    uint32_t steps = 0;
    if (!ExecuteActionInstructions(idx, inline_action, scratch, env_ctx, pending_cmds, pending_effects, steps, 0, out_error)) {
        return false;
    }

    // Commit atomically
    std::vector<int> changed_params;
    uint32_t dom_mask = 0u;
    for (size_t i = 0; i < scratch.size(); ++i) {
        if (std::fabs(scratch[i] - st.configured[i]) > 1e-6) {
            st.configured[i] = scratch[i];
            st.has_anim_sample[i] = 0;
            changed_params.push_back(static_cast<int>(i));
            if (i < prog.var_to_dirty_domains.size()) {
                dom_mask |= prog.var_to_dirty_domains[i];
            } else {
                dom_mask |= kDomAll;
            }
            if (prog.parameters[i].persist) {
                persisted_[ToLowerAscii(mod_id)].params[ToLowerAscii(prog.parameters[i].variable)] = scratch[i];
            }
        }
    }
    ApplyPendingActionEffects(idx, pending_effects, dom_mask);
    const bool sections_changed = (dom_mask & kDomSections) != 0u;
    st.dirty = true;
    if (!changed_params.empty()) {
        RecomputeEffectiveIncremental(idx, changed_params, env_ctx, out_error);
        if (!st.instance_overrides.empty()) SyncSharedChangeIntoScopes(idx, env_ctx);
    } else if (!pending_effects.reset_springs.empty()) {
        RecomputeEffective(idx, env_ctx, out_error);
        if (!st.instance_overrides.empty()) SyncSharedChangeIntoScopes(idx, env_ctx);
    }
    std::vector<RuntimeCommand> anim_dirty_cmds;
    for (auto& c : pending_cmds) {
        c.source = source;
        if (c.kind == RuntimeCommand::Kind::PlayAnim) {
            SetAnimationPlaying(c.mod_id, c.target_id, true, false, &anim_dirty_cmds, source);
        } else if (c.kind == RuntimeCommand::Kind::PauseAnim) {
            SetAnimationPlaying(c.mod_id, c.target_id, false, false, &anim_dirty_cmds, source);
        } else if (c.kind == RuntimeCommand::Kind::StopAnim) {
            SetAnimationPlaying(c.mod_id, c.target_id, false, true, &anim_dirty_cmds, source);
        }
        out_cmds.push_back(std::move(c));
    }
    for (auto& dc : anim_dirty_cmds) out_cmds.push_back(std::move(dc));
    if (!changed_params.empty() || dom_mask != 0u) {
        EmitDirtyCommandsFromMask(prog, dom_mask, "action", source, false, out_cmds);
    }
    if (!changed_params.empty()) {
        DispatchRulesAfterCommit(idx, changed_params, sections_changed, source, env_ctx, out_cmds);
        for (int cp : changed_params) {
            PropagateSyncChannel(idx, cp, st.configured[static_cast<size_t>(cp)], source, env_ctx, out_cmds);
        }
    }
    return true;
}

void SpfStateStore::DispatchRulesAfterCommit(
    int source_mod_idx,
    const std::vector<int>& changed_params,
    bool sections_changed,
    EventSource source,
    const ExprEvalContext& env_ctx,
    std::vector<RuntimeCommand>& out_cmds,
    int depth) {
    constexpr int kMaxSyncRuleDepth = 16;
    if (depth >= kMaxSyncRuleDepth) return;
    // 1) Local parameter.changed rules on source mod (O(1) via compiled var_to_param_rules index!)
    {
        const auto& prog = programs_[static_cast<size_t>(source_mod_idx)];
        std::vector<size_t> candidate_rules;
        for (int cp : changed_params) {
            if (cp >= 0 && static_cast<size_t>(cp) < prog.var_to_param_rules.size()) {
                for (size_t ri : prog.var_to_param_rules[static_cast<size_t>(cp)]) {
                    if (std::find(candidate_rules.begin(), candidate_rules.end(), ri) == candidate_rules.end()) {
                        candidate_rules.push_back(ri);
                    }
                }
            }
        }
        for (size_t ri : candidate_rules) {
            const auto& r = prog.rules[ri];
            const auto& st = states_[static_cast<size_t>(source_mod_idx)];
            ExprEvalContext ctx = env_ctx;
            ctx.vars = st.effective.data();
            ctx.var_count = st.effective.size();
            ctx.interacts = st.interact_states.data();
            ctx.interact_count = st.interact_states.size();
            ctx.anims = st.anim_states.data();
            ctx.anim_count = st.anim_states.size();
            ctx.event_source = EventSourceToString(source);
            double cond = 1.0;
            std::string err;
            if (!r.when_expr.IsEmpty() && (!EvalExpression(r.when_expr, ctx, cond, err) || std::fabs(cond) < 1e-12)) {
                continue;
            }
            std::vector<double> scratch = st.configured;
            std::vector<RuntimeCommand> pending;
            PendingActionEffects pending_effects;
            uint32_t steps = 0;
            if (ExecuteActionInstructions(source_mod_idx, r.inline_action, scratch, ctx, pending, pending_effects, steps, 0, nullptr)) {
                std::vector<int> rule_changed_params;
                uint32_t rule_dom_mask = 0u;
                auto& dst_st = states_[static_cast<size_t>(source_mod_idx)];
                for (size_t pi = 0; pi < scratch.size() && pi < dst_st.configured.size(); ++pi) {
                    if (std::fabs(scratch[pi] - dst_st.configured[pi]) > 1e-6) {
                        dst_st.configured[pi] = scratch[pi];
                        dst_st.has_anim_sample[pi] = 0;
                        rule_changed_params.push_back(static_cast<int>(pi));
                        if (pi < prog.var_to_dirty_domains.size()) {
                            rule_dom_mask |= prog.var_to_dirty_domains[pi];
                        } else {
                            rule_dom_mask |= kDomAll;
                        }
                        if (prog.parameters[pi].persist) {
                            persisted_[ToLowerAscii(prog.mod_id)].params[ToLowerAscii(prog.parameters[pi].variable)] = scratch[pi];
                        }
                    }
                }
                ApplyPendingActionEffects(source_mod_idx, pending_effects, rule_dom_mask);
                if (!rule_changed_params.empty()) {
                    RecomputeEffectiveIncremental(source_mod_idx, rule_changed_params, env_ctx, nullptr);
                    if (!dst_st.instance_overrides.empty()) SyncSharedChangeIntoScopes(source_mod_idx, env_ctx);
                } else if (!pending_effects.reset_springs.empty()) {
                    RecomputeEffective(source_mod_idx, env_ctx, nullptr);
                    if (!dst_st.instance_overrides.empty()) SyncSharedChangeIntoScopes(source_mod_idx, env_ctx);
                }
                std::vector<RuntimeCommand> anim_dirty_cmds;
                for (auto& c : pending) {
                    c.source = source;
                    if (c.kind == RuntimeCommand::Kind::PlayAnim) {
                        SetAnimationPlaying(c.mod_id, c.target_id, true, false, &anim_dirty_cmds, source);
                    } else if (c.kind == RuntimeCommand::Kind::PauseAnim) {
                        SetAnimationPlaying(c.mod_id, c.target_id, false, false, &anim_dirty_cmds, source);
                    } else if (c.kind == RuntimeCommand::Kind::StopAnim) {
                        SetAnimationPlaying(c.mod_id, c.target_id, false, true, &anim_dirty_cmds, source);
                    }
                    out_cmds.push_back(std::move(c));
                }
                for (auto& dc : anim_dirty_cmds) out_cmds.push_back(std::move(dc));
                if (!rule_changed_params.empty() || rule_dom_mask != 0u) {
                    EmitDirtyCommandsFromMask(prog, rule_dom_mask, "rule", source, false, out_cmds);
                }
                if (!rule_changed_params.empty()) {
                    for (int cp : rule_changed_params) {
                        PropagateSyncChannel(source_mod_idx, cp, dst_st.configured[static_cast<size_t>(cp)], source, env_ctx, out_cmds, depth + 1);
                    }
                }
            }
        }
    }

    // 2) Global section.visibility.changed rules (e.g., SPF_Global_Dissolve), sorted by descending priority
    if (sections_changed && !global_paused_) {
        struct GlobalMatch {
            int priority;
            int mod_idx;
            size_t rule_idx;
        };
        std::vector<GlobalMatch> matches;
        for (int mi = 0; mi < static_cast<int>(programs_.size()); ++mi) {
            const auto& prog = programs_[static_cast<size_t>(mi)];
            for (size_t ri = 0; ri < prog.rules.size(); ++ri) {
                const auto& r = prog.rules[ri];
                if (r.event_kind == RuleEventKind::SectionVisibilityChanged &&
                    (r.scope == RuleScope::Global || mi == source_mod_idx)) {
                    matches.push_back({r.priority, mi, ri});
                }
            }
        }
        std::sort(matches.begin(), matches.end(), [](const GlobalMatch& a, const GlobalMatch& b) {
            return a.priority > b.priority;
        });
        for (const auto& m : matches) {
            const auto& prog = programs_[static_cast<size_t>(m.mod_idx)];
            const auto& st = states_[static_cast<size_t>(m.mod_idx)];
            const auto& r = prog.rules[m.rule_idx];
            ExprEvalContext ctx = env_ctx;
            ctx.vars = st.effective.data();
            ctx.var_count = st.effective.size();
            ctx.interacts = st.interact_states.data();
            ctx.interact_count = st.interact_states.size();
            ctx.anims = st.anim_states.data();
            ctx.anim_count = st.anim_states.size();
            ctx.event_source = EventSourceToString(source);
            double cond = 1.0;
            std::string err;
            if (!r.when_expr.IsEmpty() && (!EvalExpression(r.when_expr, ctx, cond, err) || std::fabs(cond) < 1e-12)) {
                continue;
            }
            std::vector<double> scratch = st.configured;
            std::vector<RuntimeCommand> pending;
            PendingActionEffects pending_effects;
            uint32_t steps = 0;
            if (ExecuteActionInstructions(m.mod_idx, r.inline_action, scratch, ctx, pending, pending_effects, steps, 0, nullptr)) {
                auto& dst_st = states_[static_cast<size_t>(m.mod_idx)];
                std::vector<int> rule_changed_vars;
                uint32_t gdom_mask = 0u;
                for (size_t pi = 0; pi < scratch.size() && pi < dst_st.configured.size(); ++pi) {
                    if (std::fabs(scratch[pi] - dst_st.configured[pi]) > 1e-6) {
                        dst_st.configured[pi] = scratch[pi];
                        dst_st.has_anim_sample[pi] = 0;
                        dst_st.dirty = true;
                        rule_changed_vars.push_back(static_cast<int>(pi));
                        if (prog.parameters[pi].persist) {
                            persisted_[ToLowerAscii(prog.mod_id)].params[ToLowerAscii(prog.parameters[pi].variable)] = scratch[pi];
                        }
                        if (pi < prog.var_to_dirty_domains.size()) {
                            gdom_mask |= prog.var_to_dirty_domains[pi];
                        }
                    }
                }
                if (!rule_changed_vars.empty()) {
                    RecomputeEffectiveIncremental(m.mod_idx, rule_changed_vars, env_ctx, nullptr);
                    if (!dst_st.instance_overrides.empty()) SyncSharedChangeIntoScopes(m.mod_idx, env_ctx);
                    if (gdom_mask == 0u) gdom_mask = kDomSections;
                }
                ApplyPendingActionEffects(m.mod_idx, pending_effects, gdom_mask);
                if (gdom_mask != 0u) {
                    EmitDirtyCommandsFromMask(prog, gdom_mask, "rule", source, false, out_cmds);
                }
                for (auto& c : pending) {
                    c.source = source;
                    out_cmds.push_back(std::move(c));
                }
            }
        }
    }
}

void SpfStateStore::PropagateSyncChannel(
    int source_mod_idx,
    int source_param_idx,
    double new_val,
    EventSource source,
    const ExprEvalContext& env_ctx,
    std::vector<RuntimeCommand>& out_cmds,
    int depth) {
    constexpr int kMaxSyncRuleDepth = 16;
    if (depth >= kMaxSyncRuleDepth) return;
    const auto& src_prog = programs_[static_cast<size_t>(source_mod_idx)];
    if (src_prog.sync_channel.empty()) return;
    const std::string& var_name = src_prog.parameters[static_cast<size_t>(source_param_idx)].variable;

    for (int mi = 0; mi < static_cast<int>(programs_.size()); ++mi) {
        if (mi == source_mod_idx) continue;
        const auto& dst_prog = programs_[static_cast<size_t>(mi)];
        if (dst_prog.sync_channel != src_prog.sync_channel) continue;
        const int dst_pidx = dst_prog.FindVar(var_name);
        if (dst_pidx < 0) continue;
        double coerced = 0.0;
        if (!ValidateAndCoerce(dst_prog.parameters[static_cast<size_t>(dst_pidx)], new_val, coerced, nullptr)) {
            continue;
        }
        auto& dst_st = states_[static_cast<size_t>(mi)];
        if (std::fabs(dst_st.configured[static_cast<size_t>(dst_pidx)] - coerced) <= 1e-6) continue;
        dst_st.configured[static_cast<size_t>(dst_pidx)] = coerced;
        dst_st.has_anim_sample[static_cast<size_t>(dst_pidx)] = 0;
        dst_st.dirty = true;
        RecomputeEffectiveIncremental(mi, {dst_pidx}, env_ctx, nullptr);
        if (!dst_st.instance_overrides.empty()) SyncSharedChangeIntoScopes(mi, env_ctx);
        if (dst_prog.parameters[static_cast<size_t>(dst_pidx)].persist) {
            persisted_[ToLowerAscii(dst_prog.mod_id)].params[ToLowerAscii(var_name)] = coerced;
        }
        const uint32_t dst_mask =
            (static_cast<size_t>(dst_pidx) < dst_prog.var_to_dirty_domains.size())
                ? dst_prog.var_to_dirty_domains[static_cast<size_t>(dst_pidx)]
                : kDomSections;
        EmitDirtyCommandsFromMask(dst_prog, dst_mask ? dst_mask : kDomSections, var_name, source, false, out_cmds);
        DispatchRulesAfterCommit(mi, {dst_pidx}, (dst_mask & kDomSections) != 0u, source, env_ctx, out_cmds, depth + 1);
    }
}

bool SpfStateStore::ResetModToDefaults(
    const std::string& mod_id,
    EventSource source,
    const ExprEvalContext& env_ctx,
    std::vector<RuntimeCommand>& out_cmds) {
    const int idx = FindProgramIndex(mod_id);
    if (idx < 0) return false;
    const auto& prog = programs_[static_cast<size_t>(idx)];
    auto& st = states_[static_cast<size_t>(idx)];
    std::vector<int> changed_params;
    for (size_t i = 0; i < prog.parameters.size(); ++i) {
        if (!prog.parameters[i].is_derived) {
            if (std::fabs(st.configured[i] - prog.parameters[i].default_value) > 1e-6 || st.has_anim_sample[i] != 0) {
                changed_params.push_back(static_cast<int>(i));
            }
            st.configured[i] = prog.parameters[i].default_value;
            st.has_anim_sample[i] = 0;
            if (prog.parameters[i].persist) {
                persisted_[ToLowerAscii(mod_id)].params[ToLowerAscii(prog.parameters[i].variable)] = st.configured[i];
            }
        }
    }
    for (size_t si = 0; si < prog.springs.size() && si < st.spring_states.size(); ++si) {
        st.spring_states[si].value = prog.springs[si].initial;
        st.spring_states[si].velocity = 0.0;
        st.spring_states[si].last_target = prog.springs[si].initial;
    }
    for (auto& ist : st.interact_states) {
        ist.hovered = false;
        ist.dragging = false;
        ist.raw_offset = {};
        ist.smooth_offset = {};
        ist.velocity = {};
        ist.stroke = 0.0f;
        ist.state_changed = false;
    }
    for (size_t ai = 0; ai < prog.animations.size() && ai < st.anim_states.size(); ++ai) {
        const bool was_playing = st.anim_states[ai].playing;
        st.anim_states[ai].playing = false;
        st.anim_states[ai].time_sec = 0.0;
        if (was_playing) {
            out_cmds.push_back({RuntimeCommand::Kind::StopAnim, mod_id, prog.animations[ai].id, 0.0, source});
        }
    }
    for (size_t bi = 0; bi < st.stamp_buffers.size(); ++bi) {
        st.stamp_buffers[bi].Clear();
    }
    if (auto pit = persisted_.find(ToLowerAscii(mod_id)); pit != persisted_.end()) {
        pit->second.stamp_buffers.clear();
        pit->second.has_interact_enabled = false;
    }
    st.interact_enabled = prog.interact_enabled_default;
    st.instance_overrides.clear();
    RefreshPointerConsumerFlag();
    st.dirty = true;
    RecomputeEffective(idx, env_ctx, nullptr);
    out_cmds.push_back({RuntimeCommand::Kind::SectionsDirty, mod_id, "reset", 0.0, source});
    out_cmds.push_back({RuntimeCommand::Kind::MorphsDirty, mod_id, "reset", 0.0, source});
    out_cmds.push_back({RuntimeCommand::Kind::MaterialsDirty, mod_id, "reset", 0.0, source});
    out_cmds.push_back({RuntimeCommand::Kind::PhysicsDirty, mod_id, "reset", 0.0, source});
    out_cmds.push_back({RuntimeCommand::Kind::AttachmentsDirty, mod_id, "reset", 0.0, source});
    if (!prog.mpc_overrides.empty()) {
        out_cmds.push_back({RuntimeCommand::Kind::MpcDirty, mod_id, "reset", 0.0, source});
    }
    if (!changed_params.empty()) {
        DispatchRulesAfterCommit(idx, changed_params, true, source, env_ctx, out_cmds);
        for (int cp : changed_params) {
            PropagateSyncChannel(idx, cp, st.configured[static_cast<size_t>(cp)], source, env_ctx, out_cmds);
        }
    }
    return true;
}

void SpfStateStore::RebuildKeyIndex() {
    key_consumers_.fill({});
    for (size_t i = 0; i < programs_.size(); ++i) {
        const auto& prog = programs_[i];
        const auto& overrides = states_[i].key_overrides;
        auto add = [&](const KeyBindingSpec& key, bool release) {
            if (!key.IsBound() || key.vk >= 256 || key.modifiers >= 8) return;
            key_consumers_[key.vk][key.modifiers + (release ? 8 : 0)] |=
                prog.kind == ModKind::CharacterMod ? kCharacterKey : kLogicKey;
        };
        for (const auto& kb : prog.key_bindings) {
            const auto it = overrides.find(kb.section_id);
            const KeyBindingSpec& eff = (it == overrides.end()) ? kb.binding : it->second;
            if (kb.trigger == KeyTriggerType::Hold) {
                add(eff, false);
                add(eff, true);
            } else {
                add(eff, kb.trigger == KeyTriggerType::Release);
            }
        }
        for (const auto& rule : prog.rules) {
            if (rule.event_kind == RuleEventKind::KeyPress || rule.event_kind == RuleEventKind::KeyRelease) {
                add(rule.event_key, rule.event_kind == RuleEventKind::KeyRelease);
            }
        }
    }
}

bool SpfStateStore::SetKeyOverride(
    const std::string& mod_id,
    const std::string& binding_id,
    const KeyBindingSpec& binding) {
    const int idx = FindProgramIndex(mod_id);
    if (idx < 0) return false;
    states_[static_cast<size_t>(idx)].key_overrides[binding_id] = binding;
    persisted_[ToLowerAscii(mod_id)].key_overrides[binding_id] = binding;
    RebuildKeyIndex();
    return true;
}

KeyBindingSpec SpfStateStore::GetEffectiveKeyBinding(
    const std::string& mod_id,
    const std::string& binding_id,
    const KeyBindingSpec& author_default) const {
    const auto* st = FindState(mod_id);
    if (st) {
        const auto it = st->key_overrides.find(binding_id);
        if (it != st->key_overrides.end()) return it->second;
    }
    return author_default;
}

void SpfStateStore::SetAnimChannelSample(const std::string& mod_id, int param_index, double value) {
    const int idx = FindProgramIndex(mod_id);
    if (idx < 0) return;
    auto& st = states_[static_cast<size_t>(idx)];
    if (param_index < 0 || param_index >= static_cast<int>(st.anim_overrides.size())) return;
    st.anim_overrides[static_cast<size_t>(param_index)] = value;
    st.has_anim_sample[static_cast<size_t>(param_index)] = 1;
    ExprEvalContext env;
    RecomputeEffective(idx, env, nullptr);
}

void SpfStateStore::ClearAnimChannelSample(const std::string& mod_id, int param_index) {
    const int idx = FindProgramIndex(mod_id);
    if (idx < 0) return;
    auto& st = states_[static_cast<size_t>(idx)];
    if (param_index < 0 || param_index >= static_cast<int>(st.has_anim_sample.size())) return;
    st.has_anim_sample[static_cast<size_t>(param_index)] = 0;
    ExprEvalContext env;
    RecomputeEffective(idx, env, nullptr);
}

namespace {

double SampleAnimTrack(const AnimCurveTrackDecl& tr, double u_norm) {
    const double u = std::clamp(u_norm, 0.0, 1.0);
    if (tr.wave == CurveWaveKind::Keys) {
        if (tr.keys.empty()) return tr.min_val;
        if (u <= tr.keys.front().t) return tr.keys.front().value;
        if (u >= tr.keys.back().t) return tr.keys.back().value;
        // O(log K) binary search over sorted keyframes
        const auto it = std::upper_bound(
            tr.keys.begin(), tr.keys.end(), u,
            [](double val, const AnimKeyframe& kf) { return val < kf.t; });
        if (it == tr.keys.begin()) return tr.keys.front().value;
        if (it == tr.keys.end()) return tr.keys.back().value;
        const auto& k0 = *(it - 1);
        const auto& k1 = *it;
        const double span = k1.t - k0.t;
        const double alpha = (span > 1e-9) ? ((u - k0.t) / span) : 0.0;
        return k0.value + (k1.value - k0.value) * alpha;
    }

    constexpr double kTwoPi = 6.28318530717958647692;
    double cyc = u + tr.phase;
    cyc = cyc - std::floor(cyc);
    double w = 0.0;
    switch (tr.wave) {
        case CurveWaveKind::Sine:
            w = 0.5 + 0.5 * std::sin(kTwoPi * cyc);
            break;
        case CurveWaveKind::Triangle:
            w = (cyc < 0.5) ? (cyc * 2.0) : (2.0 - cyc * 2.0);
            break;
        case CurveWaveKind::Pulse:
            w = (cyc < tr.duty) ? 1.0 : 0.0;
            break;
        case CurveWaveKind::Sawtooth:
            w = cyc;
            break;
        case CurveWaveKind::Keys:
            break;
    }
    return tr.min_val + (tr.max_val - tr.min_val) * w;
}

} // namespace

bool SpfStateStore::AnyActiveCurveAnimation(
    const std::unordered_set<std::string>* active_bound_mods,
    const ExprEvalContext* env_ctx) const {
    if (global_paused_) return false;
    for (size_t mi : curve_programs_) {
        const auto& prog = programs_[mi];
        if (active_bound_mods && prog.kind == ModKind::CharacterMod &&
            active_bound_mods->count(prog.mod_id) == 0) {
            continue; // Do not spin 60Hz curve animations for unloaded/unbound CharacterMods!
        }
        const auto& st = states_[mi];
        for (size_t ai = 0; ai < prog.animations.size() && ai < st.anim_states.size(); ++ai) {
            const bool need_tick =
                prog.animations[ai].HasCurveTracks() ||
                (ai < prog.anim_uses_time_consumer.size() && prog.anim_uses_time_consumer[ai] != 0u);
            if (!need_tick || !st.anim_states[ai].playing) continue;
            if (env_ctx && !prog.animations[ai].when_expr.IsEmpty()) {
                ExprEvalContext ctx = *env_ctx;
                ctx.vars = st.effective.data();
                ctx.var_count = st.effective.size();
                ctx.interacts = st.interact_states.data();
                ctx.interact_count = st.interact_states.size();
                ctx.anims = st.anim_states.data();
                ctx.anim_count = st.anim_states.size();
                double wv = 0.0;
                std::string err;
                if (!EvalExpression(prog.animations[ai].when_expr, ctx, wv, err) || std::fabs(wv) < 1e-12) {
                    continue;
                }
            }
            return true;
        }
    }
    return false;
}

bool SpfStateStore::HasActiveContinuousMpcOverrides(const ExprEvalContext& env_ctx) const {
    if (global_paused_ || !has_continuous_mpc_) return false;
    for (size_t mi : mpc_programs_) {
        const auto& prog = programs_[mi];
        const auto& st = states_[mi];
        ExprEvalContext ctx = env_ctx;
        ctx.vars = st.effective.data();
        ctx.var_count = st.effective.size();
        ctx.interacts = st.interact_states.data();
        ctx.interact_count = st.interact_states.size();
        ctx.anims = st.anim_states.data();
        ctx.anim_count = st.anim_states.size();
        for (const auto& decl : prog.mpc_overrides) {
            if (!decl.continuous) continue;
            if (decl.when_expr.IsEmpty()) return true;
            double cond = 0.0;
            std::string err;
            if (EvalExpression(decl.when_expr, ctx, cond, err) && std::fabs(cond) >= 1e-12) {
                return true;
            }
        }
    }
    return false;
}

bool SpfStateStore::SetAnimationPlaying(
    const std::string& mod_id,
    const std::string& anim_id,
    bool playing,
    bool reset_time,
    std::vector<RuntimeCommand>* out_dirty_cmds,
    EventSource source) {
    const int mi = FindProgramIndex(mod_id);
    if (mi < 0) return false;
    const auto& prog = programs_[static_cast<size_t>(mi)];
    auto& st = states_[static_cast<size_t>(mi)];
    auto ait = prog.anim_to_index.find(ToLowerAscii(anim_id));
    if (ait == prog.anim_to_index.end()) {
        ait = prog.anim_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(anim_id, "Animation")));
    }
    if (ait == prog.anim_to_index.end()) return false;
    const size_t root_ai = static_cast<size_t>(ait->second);
    if (root_ai >= st.anim_states.size()) return false;

    // Cycle-safe BFS across sync_anim companion animations.
    // When starting (playing == true), respect each parent's when_expr gate before activating sync_anim companions!
    auto anim_when_allows = [&](const AnimationDecl& a) -> bool {
        if (a.when_expr.IsEmpty()) return true;
        ExprEvalContext ctx;
        ctx.vars = st.effective.data();
        ctx.var_count = st.effective.size();
        ctx.interacts = st.interact_states.data();
        ctx.interact_count = st.interact_states.size();
        ctx.anims = st.anim_states.data();
        ctx.anim_count = st.anim_states.size();
        double gv = 0.0;
        std::string err;
        return EvalExpression(a.when_expr, ctx, gv, err) && (std::fabs(gv) >= 1e-12);
    };
    std::vector<size_t> targets;
    std::vector<uint8_t> visited(prog.animations.size(), 0u);
    targets.push_back(root_ai);
    visited[root_ai] = 1u;
    for (size_t qi = 0; qi < targets.size(); ++qi) {
        const auto& cur_anim = prog.animations[targets[qi]];
        if (playing && !anim_when_allows(cur_anim)) continue;
        for (const auto& sid : cur_anim.sync_anims) {
            auto sit = prog.anim_to_index.find(ToLowerAscii(sid));
            if (sit == prog.anim_to_index.end()) {
                sit = prog.anim_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(sid, "Animation")));
            }
            if (sit == prog.anim_to_index.end()) continue;
            const size_t next_ai = static_cast<size_t>(sit->second);
            if (next_ai < st.anim_states.size() && !visited[next_ai]) {
                if (playing && !anim_when_allows(prog.animations[next_ai])) continue;
                visited[next_ai] = 1u;
                targets.push_back(next_ai);
            }
        }
    }

    bool any_state_changed = false;
    bool any_newly_playing = false;
    bool any_has_curves = false;
    uint32_t anim_consumer_mask = 0u;
    for (size_t ai : targets) {
        const bool was_playing = st.anim_states[ai].playing;
        const double prev_time = st.anim_states[ai].time_sec;
        st.anim_states[ai].playing = playing;
        if (reset_time) st.anim_states[ai].time_sec = 0.0;
        const bool sc = (was_playing != playing) || (reset_time && std::fabs(prev_time) > 1e-6);
        if (sc) {
            any_state_changed = true;
            if (ai < prog.anim_to_dirty_domains.size()) {
                anim_consumer_mask |= prog.anim_to_dirty_domains[ai];
            }
        }
        if (!was_playing && playing) any_newly_playing = true;
        if (prog.animations[ai].HasCurveTracks()) any_has_curves = true;
    }

    if (!playing) {
        std::vector<int> cleared_vars;
        uint32_t cleared_mask = anim_consumer_mask;
        for (size_t ai : targets) {
            for (const auto& tr : prog.animations[ai].tracks) {
                if (tr.param_index >= 0 && static_cast<size_t>(tr.param_index) < st.has_anim_sample.size()) {
                    if (st.has_anim_sample[static_cast<size_t>(tr.param_index)] != 0) {
                        cleared_vars.push_back(tr.param_index);
                    }
                    st.has_anim_sample[static_cast<size_t>(tr.param_index)] = 0;
                    if (static_cast<size_t>(tr.param_index) < prog.var_to_dirty_domains.size()) {
                        cleared_mask |= prog.var_to_dirty_domains[static_cast<size_t>(tr.param_index)];
                    }
                }
            }
        }
        ExprEvalContext env;
        if (any_state_changed && prog.has_anim_state_consumers) {
            RecomputeEffective(mi, env, nullptr, /*sample_springs=*/true);
        } else if (!cleared_vars.empty()) {
            RecomputeEffectiveIncremental(mi, cleared_vars, env, nullptr, /*sample_springs=*/true);
        } else if (any_has_curves) {
            RecomputeEffective(mi, env, nullptr, /*sample_springs=*/true);
        }
        if (out_dirty_cmds && (!cleared_vars.empty() || cleared_mask != 0u || any_has_curves)) {
            EmitDirtyCommandsFromMask(prog, cleared_mask, anim_id, source, false, *out_dirty_cmds);
        }
    } else if (any_has_curves || anim_consumer_mask != 0u || (any_state_changed && prog.has_anim_state_consumers)) {
        // Immediately sample t = time_sec on play so indicator tracks & anim.<id>.playing consumers
        // take effect on frame 0 without waiting a tick (idempotent across duplicate PlayAnim calls).
        std::vector<int> sampled_vars;
        uint32_t sampled_mask = anim_consumer_mask;
        for (size_t ai : targets) {
            const auto& anim = prog.animations[ai];
            if (!anim.HasCurveTracks()) continue;
            ExprEvalContext ctx;
            ctx.vars = st.effective.data();
            ctx.var_count = st.effective.size();
            ctx.interacts = st.interact_states.data();
            ctx.interact_count = st.interact_states.size();
            ctx.anims = st.anim_states.data();
            ctx.anim_count = st.anim_states.size();
            bool gate_ok = true;
            if (!anim.when_expr.IsEmpty()) {
                double gv = 0.0;
                std::string err;
                gate_ok = EvalExpression(anim.when_expr, ctx, gv, err) && (std::fabs(gv) >= 1e-12);
            }
            if (gate_ok) {
                const double dur = std::max(1e-4, anim.duration);
                const double u_norm = std::clamp(st.anim_states[ai].time_sec / dur, 0.0, 1.0);
                for (const auto& tr : anim.tracks) {
                    if (tr.param_index < 0 || static_cast<size_t>(tr.param_index) >= st.anim_overrides.size()) continue;
                    const double val = SampleAnimTrack(tr, u_norm);
                    const size_t pi = static_cast<size_t>(tr.param_index);
                    if (st.has_anim_sample[pi] == 0 || std::fabs(st.anim_overrides[pi] - val) > 1e-5) {
                        st.anim_overrides[pi] = val;
                        st.has_anim_sample[pi] = 1;
                        sampled_vars.push_back(tr.param_index);
                        if (pi < prog.var_to_dirty_domains.size()) {
                            sampled_mask |= prog.var_to_dirty_domains[pi];
                        }
                    }
                }
            }
        }
        if (any_state_changed && prog.has_anim_state_consumers) {
            ExprEvalContext env;
            RecomputeEffective(mi, env, nullptr, /*sample_springs=*/true);
            if (out_dirty_cmds && sampled_mask != 0u) {
                EmitDirtyCommandsFromMask(prog, sampled_mask, anim_id, source, false, *out_dirty_cmds);
            }
        } else if (!sampled_vars.empty()) {
            ExprEvalContext env;
            RecomputeEffectiveIncremental(mi, sampled_vars, env, nullptr, /*sample_springs=*/true);
            if (out_dirty_cmds) {
                EmitDirtyCommandsFromMask(prog, sampled_mask, anim_id, source, false, *out_dirty_cmds);
            }
        } else if (any_newly_playing && !prog.springs.empty()) {
            st.spring_input_dirty = true;
        }
    }
    return true;
}

bool SpfStateStore::IsAnimationPlaying(const std::string& mod_id, int anim_index) const {
    const int mi = FindProgramIndex(mod_id);
    if (mi < 0 || anim_index < 0) return false;
    const auto& st = states_[static_cast<size_t>(mi)];
    return static_cast<size_t>(anim_index) < st.anim_states.size() &&
           st.anim_states[static_cast<size_t>(anim_index)].playing;
}

void SpfStateStore::StepCurveAnimations(
    double dt,
    const ExprEvalContext& env_ctx,
    std::vector<RuntimeCommand>& out_cmds) {
    if (global_paused_ || !std::isfinite(dt) || dt <= 0.0) return;

    for (size_t index : curve_programs_) {
        const int mi = static_cast<int>(index);
        const auto& prog = programs_[index];
        auto& st = states_[index];
        ExprEvalContext ctx = env_ctx;
        ctx.vars = st.effective.data();
        ctx.var_count = st.effective.size();
        ctx.interacts = st.interact_states.data();
        ctx.interact_count = st.interact_states.size();
        ctx.anims = st.anim_states.data();
        ctx.anim_count = st.anim_states.size();

        bool mod_dirty = false;
        bool anim_time_dirty = false;
        std::vector<int> curve_changed_vars;
        uint32_t curve_dom_mask = 0u;
        for (size_t ai = 0; ai < prog.animations.size() && ai < st.anim_states.size(); ++ai) {
            const auto& anim = prog.animations[ai];
            const bool has_time_consumer =
                (ai < prog.anim_uses_time_consumer.size() && prog.anim_uses_time_consumer[ai] != 0u);
            if (!anim.HasCurveTracks() && !has_time_consumer) continue;
            auto& ps = st.anim_states[ai];

            bool gate_ok = ps.playing;
            if (gate_ok && !anim.when_expr.IsEmpty()) {
                double gv = 0.0;
                std::string err;
                gate_ok = EvalExpression(anim.when_expr, ctx, gv, err) && (std::fabs(gv) >= 1e-12);
            }

            if (!gate_ok) {
                for (const auto& tr : anim.tracks) {
                    if (tr.param_index >= 0 && static_cast<size_t>(tr.param_index) < st.has_anim_sample.size()) {
                        if (st.has_anim_sample[static_cast<size_t>(tr.param_index)] != 0) {
                            st.has_anim_sample[static_cast<size_t>(tr.param_index)] = 0;
                            mod_dirty = true;
                            curve_changed_vars.push_back(tr.param_index);
                            if (static_cast<size_t>(tr.param_index) < prog.var_to_dirty_domains.size()) {
                                curve_dom_mask |= prog.var_to_dirty_domains[static_cast<size_t>(tr.param_index)];
                            }
                        }
                    }
                }
                continue;
            }

            double speed = anim.play_rate;
            if (!anim.speed_expr.IsEmpty()) {
                double sv = speed;
                std::string err;
                if (EvalExpression(anim.speed_expr, ctx, sv, err) && std::isfinite(sv)) {
                    speed = std::clamp(sv, 0.0, 20.0);
                }
            }

            const double dur = std::max(1e-4, anim.duration);
            ps.duration = dur;
            const double prev_t = ps.time_sec;
            const bool prev_playing = ps.playing;
            ps.time_sec += dt * speed;
            if (anim.loop) {
                if (ps.time_sec >= dur) ps.time_sec = std::fmod(ps.time_sec, dur);
                if (ps.time_sec < 0.0) ps.time_sec = 0.0;
            } else if (ps.time_sec >= dur) {
                ps.time_sec = dur;
                ps.playing = false;
            }

            if ((has_time_consumer && std::fabs(ps.time_sec - prev_t) > 1e-6) || (prev_playing != ps.playing)) {
                mod_dirty = true;
                anim_time_dirty = true;
                if (ai < prog.anim_to_dirty_domains.size()) {
                    curve_dom_mask |= prog.anim_to_dirty_domains[ai];
                }
            }

            const double u_norm = std::clamp(ps.time_sec / dur, 0.0, 1.0);
            for (const auto& tr : anim.tracks) {
                if (tr.param_index < 0 || static_cast<size_t>(tr.param_index) >= st.anim_overrides.size()) continue;
                const double val = SampleAnimTrack(tr, u_norm);
                const size_t pi = static_cast<size_t>(tr.param_index);
                if (st.has_anim_sample[pi] == 0 || std::fabs(st.anim_overrides[pi] - val) > 1e-5) {
                    st.anim_overrides[pi] = val;
                    st.has_anim_sample[pi] = 1;
                    mod_dirty = true;
                    curve_changed_vars.push_back(tr.param_index);
                    if (pi < prog.var_to_dirty_domains.size()) {
                        curve_dom_mask |= prog.var_to_dirty_domains[pi];
                    }
                }
            }
        }

        if (mod_dirty) {
            if (anim_time_dirty && prog.has_anim_state_consumers) {
                RecomputeEffective(mi, env_ctx, nullptr);
            } else if (!curve_changed_vars.empty()) {
                RecomputeEffectiveIncremental(mi, curve_changed_vars, env_ctx, nullptr);
            }
            if (curve_dom_mask != 0u) {
                EmitDirtyCommandsFromMask(prog, curve_dom_mask, {}, EventSource::Animation, false, out_cmds);
            }
        }
    }
}

bool SpfStateStore::EvaluateAppearance(
    const std::string& mod_id,
    const ExprEvalContext& env_ctx,
    SectionAppearanceState& out_state,
    bool include_interaction,
    uint32_t domain_mask,
    std::string_view scope_key) const {
    out_state.Clear();
    const int idx = FindProgramIndex(mod_id);
    if (idx < 0) return false;
    const auto& prog = programs_[static_cast<size_t>(idx)];
    const auto& st = states_[static_cast<size_t>(idx)];

    const std::vector<double>* active_effective = &st.effective;
    if (!scope_key.empty() && prog.instance_scope != InstanceScope::Shared && !st.instance_overrides.empty()) {
        const auto sit = st.instance_overrides.find(std::string(scope_key));
        if (sit != st.instance_overrides.end() && sit->second.effective.size() == prog.parameters.size()) {
            active_effective = &sit->second.effective;
        }
    }

    ExprEvalContext ctx = env_ctx;
    ctx.vars = active_effective->data();
    ctx.var_count = active_effective->size();
    ctx.interacts = st.interact_states.data();
    ctx.interact_count = st.interact_states.size();
    ctx.anims = st.anim_states.data();
    ctx.anim_count = st.anim_states.size();

    std::vector<double> neutral;
    if (!include_interaction && !prog.interacts.empty()) {
        ctx.interacts = nullptr;
        ctx.interact_count = 0;
        if (!prog.springs.empty() || !prog.derived_eval_order.empty()) {
            neutral = *active_effective;
            ctx.vars = neutral.data();
            for (const auto& sp : prog.springs) {
                if (sp.uses_interaction) neutral[sp.param_index] = sp.initial;
            }
            for (int i : prog.derived_eval_order) {
                double v = 0;
                std::string err;
                if (EvalExpression(prog.parameters[i].derived_expr, ctx, v, err)) neutral[i] = v;
            }
        }
    }

    const bool want_sec = (domain_mask & kDomSections) != 0u;
    const bool want_morph = (domain_mask & kDomMorphs) != 0u;
    const bool want_mat = (domain_mask & kDomMaterials) != 0u;
    const bool want_phys = (domain_mask & kDomPhysics) != 0u;
    const bool want_att = (domain_mask & kDomAttachments) != 0u;

    if (want_sec) {
        for (const auto& g : prog.toggle_groups) {
            for (int sec : g.managed_sections) {
                if (out_state.section_visible.find(sec) == out_state.section_visible.end()) {
                    out_state.section_visible[sec] = true;
                }
            }
        }
    }

    std::unordered_map<std::string, bool> phys_override;
    std::unordered_map<std::string, bool> attach_override;

    if (!prog.toggle_groups.empty() && (want_sec || want_mat || want_morph || want_phys || want_att)) {
        for (const auto& g : prog.toggle_groups) {
            if (g.param_index < 0 || g.states.empty()) continue;
            const int sidx = std::clamp(
                static_cast<int>(std::round(ctx.vars[static_cast<size_t>(g.param_index)])),
                0, static_cast<int>(g.states.size() - 1));
            const auto& active = g.states[static_cast<size_t>(sidx)];
            if (want_sec) {
                for (int h : active.hide_sections) {
                    out_state.section_visible[h] = false;
                }
            }
            if (want_mat) {
                for (const auto& ma : active.mat_assets) out_state.mat_assets.push_back(ma);
                for (const auto& tx : active.mat_textures) out_state.mat_textures.push_back(tx);
                for (const auto& sc : active.mat_scalars) out_state.mat_scalars.push_back(sc);
                if (!active.mat_opacities.empty()) {
                    std::string def_parent, def_param;
                    GetMaterialInspectorDefaults(def_parent, def_param);
                    for (auto op : active.mat_opacities) {
                        if (op.translucent_parent_path.empty()) op.translucent_parent_path = def_parent;
                        if (op.opacity_param_name.empty()) op.opacity_param_name = def_param;
                        out_state.mat_opacities.push_back(std::move(op));
                    }
                }
            }
            if (want_morph) {
                for (const auto& ml : active.morph_links) out_state.morph_values[ml.channel] = ml.value;
            }
            if (want_phys) {
                for (const auto& pl : active.physics_links) phys_override[ToLowerAscii(pl.target_id)] = pl.enabled;
            }
            if (want_att) {
                for (const auto& al : active.attach_links) attach_override[ToLowerAscii(al.target_id)] = al.enabled;
            }
        }
    }

    if (want_sec) {
        for (const auto& sr : prog.section_rules) {
            bool vis = true;
            if (!sr.visible_expr.IsEmpty()) {
                double v = 0.0;
                std::string err;
                vis = EvalExpression(sr.visible_expr, ctx, v, err) && (std::fabs(v) >= 1e-12);
            }
            for (int sec_idx : sr.sections) {
                out_state.section_visible[sec_idx] = vis;
            }
        }
    }

    if (want_morph) {
        for (const auto& m : prog.morph_bindings) {
            auto& target_map =
                (m.target_component == MeshComponentTarget::Face) ? out_state.face_morph_values
                : (m.target_component == MeshComponentTarget::Hair) ? out_state.hair_morph_values
                                                                    : out_state.morph_values;
            if (!m.value_expr.IsEmpty()) {
                double v = 0.0;
                std::string err;
                if (EvalExpression(m.value_expr, ctx, v, err)) {
                    target_map[m.channel] = v;
                }
            } else if (m.param_index >= 0) {
                target_map[m.channel] = ctx.vars[static_cast<size_t>(m.param_index)];
            }
        }

        for (const auto& av : prog.anim_vars) {
            bool active = true;
            if (!av.when_expr.IsEmpty()) {
                double cond = 0.0;
                std::string err;
                active = EvalExpression(av.when_expr, ctx, cond, err) && (std::fabs(cond) >= 1e-12);
            }
            if (av.is_vector) {
                std::array<float, 3> v3 = {0.0f, 0.0f, 0.0f};
                if (active) {
                    for (size_t ci = 0; ci < 3; ++ci) {
                        double v = 0.0;
                        std::string err;
                        if (EvalExpression(av.vec_exprs[ci], ctx, v, err) && std::isfinite(v)) {
                            v3[ci] = static_cast<float>(v);
                        }
                    }
                }
                auto& target_vec =
                    (av.target_component == MeshComponentTarget::Face) ? out_state.face_anim_vec_vars
                    : (av.target_component == MeshComponentTarget::Hair) ? out_state.hair_anim_vec_vars
                                                                         : out_state.anim_vec_vars;
                target_vec[av.property_name] = v3;
            } else {
                double val = 0.0;
                if (active) {
                    std::string err;
                    if (!EvalExpression(av.value_expr, ctx, val, err) || !std::isfinite(val)) {
                        val = 0.0;
                    }
                }
                auto& target_sc =
                    (av.target_component == MeshComponentTarget::Face) ? out_state.face_anim_vars
                    : (av.target_component == MeshComponentTarget::Hair) ? out_state.hair_anim_vars
                                                                         : out_state.anim_vars;
                target_sc[av.property_name] = val;
            }
        }
    }

    if (want_mat) {
        for (const auto& mo : prog.material_overrides) {
            if (!mo.when_expr.IsEmpty()) {
                double cond = 0.0;
                std::string err;
                if (!EvalExpression(mo.when_expr, ctx, cond, err) || std::fabs(cond) < 1e-12) continue;
            }
            if (!mo.material_ue_path.empty()) {
                out_state.mat_assets.push_back({mo.slot_index, mo.material_ue_path});
            }
            if (mo.has_opacity) {
                double ov = 1.0;
                std::string err;
                if (EvalExpression(mo.opacity_expr, ctx, ov, err) && std::isfinite(ov)) {
                    bool trans_mode = mo.default_translucent_mode;
                    if (mo.has_translucent_mode_expr) {
                        double tv = 1.0;
                        if (EvalExpression(mo.translucent_mode_expr, ctx, tv, err)) {
                            trans_mode = (std::fabs(tv) >= 1e-6);
                        }
                    }
                    out_state.mat_opacities.push_back({
                        mo.slot_index,
                        static_cast<float>(std::clamp(ov, 0.0, 1.0)),
                        trans_mode,
                        mo.translucent_parent_path,
                        mo.opacity_param_name,
                        mo.material_match_patterns,
                    });
                }
            }
            for (const auto& tx : mo.textures) {
                out_state.mat_textures.push_back({mo.slot_index, tx.param_name, tx.texture_ue_path});
            }
            for (const auto& sc : mo.scalars) {
                double v = 0.0;
                std::string err;
                if (EvalExpression(sc.value_expr, ctx, v, err)) {
                    out_state.mat_scalars.push_back({mo.slot_index, sc.param_name, v});
                }
            }
            for (const auto& vc : mo.vectors) {
                std::array<float, 4> rgba = {1.0f, 1.0f, 1.0f, 1.0f};
                bool ok = true;
                for (size_t ci = 0; ci < 4; ++ci) {
                    double v = 0.0;
                    std::string err;
                    if (!EvalExpression(vc.rgba_exprs[ci], ctx, v, err)) {
                        ok = false;
                        break;
                    }
                    rgba[ci] = static_cast<float>(v);
                }
                if (ok) {
                    out_state.mat_vectors.push_back({mo.slot_index, vc.param_name, rgba});
                }
            }
        }
        // Surface Stamp Buffers ([StampBuffer*]): emit TearSpot0..N-1 RGBA vectors + optional count scalar!
        for (size_t bi = 0; bi < prog.stamp_buffers.size() && bi < st.stamp_buffers.size(); ++bi) {
            const auto& sb = prog.stamp_buffers[bi];
            if (!sb.when_expr.IsEmpty()) {
                double cond = 0.0;
                std::string err;
                if (!EvalExpression(sb.when_expr, ctx, cond, err) || std::fabs(cond) < 1e-12) continue;
            }
            const auto& buf = st.stamp_buffers[bi];
            const int active_cnt = buf.ActiveCount();
            for (int sl : sb.slots) {
                for (size_t si = 0; si < buf.slots.size(); ++si) {
                    const std::array<float, 4> rgba = buf.slots[si].active
                        ? buf.slots[si].xyzw
                        : std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f};
                    out_state.mat_vectors.push_back({sl, sb.param_prefix + std::to_string(si), rgba});
                }
                if (!sb.count_param.empty()) {
                    out_state.mat_scalars.push_back({sl, sb.count_param, static_cast<double>(active_cnt)});
                }
            }
        }
    }

    if (want_phys) {
        for (const auto& pl : prog.physics_layers) {
            bool on = true;
            if (!pl.when_expr.IsEmpty()) {
                double v = 0.0;
                std::string err;
                on = EvalExpression(pl.when_expr, ctx, v, err) && (std::fabs(v) >= 1e-12);
            }
            const auto oit = phys_override.find(ToLowerAscii(pl.id));
            if (oit != phys_override.end()) on = on && oit->second;
            out_state.physics_enabled[pl.id] = on;
        }
    }

    if (want_att) {
        for (const auto& at : prog.attachments) {
            bool vis = true;
            if (!at.visible_expr.IsEmpty()) {
                double v = 0.0;
                std::string err;
                vis = EvalExpression(at.visible_expr, ctx, v, err) && (std::fabs(v) >= 1e-12);
            }
            const auto oit = attach_override.find(ToLowerAscii(at.id));
            if (oit != attach_override.end()) vis = vis && oit->second;
            out_state.attachment_visible[at.id] = vis;

            double spd = 1.0;
            if (!at.speed_expr.IsEmpty()) {
                double sv = 1.0;
                std::string err;
                if (EvalExpression(at.speed_expr, ctx, sv, err) && std::isfinite(sv)) {
                    spd = std::clamp(sv, 0.0, 20.0);
                }
            }
            out_state.attachment_speed[at.id] = spd;

            if (!at.niagara_scalars.empty() || !at.niagara_vectors.empty() || !at.niagara_colors.empty() ||
                !at.niagara_override.mat_scalars.empty() || !at.niagara_override.mat_colors.empty() ||
                at.niagara_ground_trace.enabled) {
                NiagaraEvaluatedParams np;
                for (const auto& ns : at.niagara_scalars) {
                    double v = 0.0;
                    std::string err;
                    if (EvalExpression(ns.value_expr, ctx, v, err) && std::isfinite(v)) {
                        np.scalars[ns.param_name] = static_cast<float>(v);
                    }
                }
                for (const auto& nv : at.niagara_vectors) {
                    std::array<float, 3> v3 = {0.0f, 0.0f, 0.0f};
                    for (size_t ci = 0; ci < 3; ++ci) {
                        double v = 0.0;
                        std::string err;
                        if (EvalExpression(nv.xyz_exprs[ci], ctx, v, err) && std::isfinite(v)) {
                            v3[ci] = static_cast<float>(v);
                        }
                    }
                    np.vectors[nv.param_name] = v3;
                }
                for (const auto& nc : at.niagara_colors) {
                    std::array<float, 4> rgba = {1.0f, 1.0f, 1.0f, 1.0f};
                    for (size_t ci = 0; ci < 4; ++ci) {
                        double v = 0.0;
                        std::string err;
                        if (EvalExpression(nc.rgba_exprs[ci], ctx, v, err) && std::isfinite(v)) {
                            rgba[ci] = static_cast<float>(v);
                        }
                    }
                    np.colors[nc.param_name] = rgba;
                }
                for (const auto& ms : at.niagara_override.mat_scalars) {
                    double v = 0.0;
                    std::string err;
                    if (EvalExpression(ms.value_expr, ctx, v, err) && std::isfinite(v)) {
                        np.mat_scalars[ms.param_name] = static_cast<float>(v);
                    }
                }
                for (const auto& mc : at.niagara_override.mat_colors) {
                    std::array<float, 4> rgba = {1.0f, 1.0f, 1.0f, 1.0f};
                    for (size_t ci = 0; ci < 4; ++ci) {
                        double v = 0.0;
                        std::string err;
                        if (EvalExpression(mc.rgba_exprs[ci], ctx, v, err) && std::isfinite(v)) {
                            rgba[ci] = static_cast<float>(v);
                        }
                    }
                    np.mat_colors[mc.param_name] = rgba;
                }
                if (at.niagara_ground_trace.enabled) {
                    np.has_ground_trace = true;
                    if (at.niagara_ground_trace.has_offset_expr) {
                        for (size_t ci = 0; ci < 3; ++ci) {
                            double v = 0.0;
                            std::string err;
                            if (EvalExpression(at.niagara_ground_trace.offset_exprs[ci], ctx, v, err) && std::isfinite(v)) {
                                np.ground_trace_offset[ci] = static_cast<float>(v);
                            }
                        }
                    }
                }
                out_state.attachment_niagara_params[at.id] = std::move(np);
            }
        }
    }

    return true;
}

bool SpfStateStore::AnyPointerConsumer() const {
    return has_pointer_consumer_;
}

void SpfStateStore::ResetInteraction(const std::string& mod_id, const ExprEvalContext& env) {
    const int mi = FindProgramIndex(mod_id);
    if (mi < 0) return;
    auto& st = states_[mi];
    for (auto& input : st.interact_states) input = {};
    const auto& springs = programs_[mi].springs;
    for (size_t i = 0; i < springs.size(); ++i) {
        if (springs[i].uses_interaction) st.spring_states[i].Reset(springs[i].initial);
    }
    RecomputeEffective(mi, env, nullptr);
}

bool SpfStateStore::AnyActiveSpringOrInteract(
    const std::unordered_set<std::string>* active_bound_mods) const {
    if (global_paused_) return false;
    for (size_t mi : dynamic_programs_) {
        const auto& prog = programs_[mi];
        if (active_bound_mods && prog.kind == ModKind::CharacterMod &&
            active_bound_mods->count(prog.mod_id) == 0) {
            continue; // Do not spin 60Hz springs/interacts for unloaded/unbound CharacterMods!
        }
        const auto& st = states_[mi];
        if (st.spring_input_dirty) return true;
        for (size_t i = 0; i < st.interact_states.size(); ++i) {
            const auto& ist = st.interact_states[i];
            const Vec3f rest_target = ist.dragging ? ist.raw_offset : Vec3f{};
            if (ist.dragging || ist.state_changed ||
                LengthSq3(ist.smooth_offset - rest_target) > 1e-8f ||
                LengthSq3(ist.velocity) > 1e-8f ||
                (ist.stroke > 1e-4f && prog.interacts[i].stroke_decay > 0)) {
                return true;
            }
        }
        for (const auto& sp : st.spring_states) {
            if (std::fabs(sp.velocity) > 1e-4 || std::fabs(sp.value - sp.last_target) > 1e-4) {
                return true;
            }
        }
    }
    return false;
}

bool SpfStateStore::StepSpringsAndInteracts(
    double dt,
    const ExprEvalContext& env_ctx,
    std::vector<RuntimeCommand>* out_cmds) {
    if (global_paused_ || !std::isfinite(dt) || dt <= 0.0) return false;
    bool any_changed = false;
    for (size_t mi : dynamic_programs_) {
        const auto& prog = programs_[mi];
        auto& st = states_[mi];
        st.spring_input_dirty = false;

        ExprEvalContext ctx = env_ctx;
        ctx.vars = st.effective.data();
        ctx.var_count = st.effective.size();
        ctx.interacts = st.interact_states.data();
        ctx.interact_count = st.interact_states.size();
        ctx.anims = st.anim_states.data();
        ctx.anim_count = st.anim_states.size();

        bool mod_changed = false;
        bool interact_changed = false;
        bool shared_spring_changed = false;
        uint32_t step_dom_mask = 0u;
        std::vector<int> changed_spring_vars;
        for (size_t ii = 0; ii < prog.interacts.size() && ii < st.interact_states.size(); ++ii) {
            const auto& decl = prog.interacts[ii];
            auto& ist = st.interact_states[ii];
            // Reset target_source per interact so one handle's source NEVER leaks into subsequent handles or springs!
            ctx.target_source = ist.source ? std::string_view(ist.source) : env_ctx.target_source;
            if (ist.state_changed) {
                mod_changed = true;
                interact_changed = true;
                step_dom_mask |= prog.interact_dirty_domains;
            }
            ist.state_changed = false;
            const Vec3f prev_off = ist.smooth_offset;
            const float prev_stroke = ist.stroke;
            const bool prev_hov = ist.hovered;
            const bool prev_drag = ist.dragging;
            bool enabled = true;
            if (!decl.enabled_expr.IsEmpty()) {
                double ev = 0.0;
                std::string err;
                enabled = EvalExpression(decl.enabled_expr, ctx, ev, err) && (std::fabs(ev) >= 1e-12);
            }
            if (!enabled) {
                ist.hovered = false;
                ist.dragging = false;
                ist.raw_offset = {};
            }
            ist.StepSpring(decl.spring_stiffness, decl.spring_damping, decl.max_distance, decl.stroke_decay, dt);
            if (prev_hov != ist.hovered || prev_drag != ist.dragging ||
                LengthSq3(ist.smooth_offset - prev_off) > 1e-8f || std::fabs(ist.stroke - prev_stroke) > 1e-5f) {
                mod_changed = true;
                interact_changed = true;
                step_dom_mask |= prog.interact_dirty_domains;
            }
        }
        ctx.target_source = env_ctx.target_source;

        for (size_t si = 0; si < prog.springs.size() && si < st.spring_states.size(); ++si) {
            const auto& sp = prog.springs[si];
            const double prev_val = st.spring_states[si].value;
            double target = sp.initial;
            if (!sp.input_expr.IsEmpty()) {
                std::string err;
                EvalExpression(sp.input_expr, ctx, target, err);
            }
            st.spring_states[si].Step(
                target, sp.stiffness, sp.damping, dt,
                sp.has_min, sp.min_value, sp.has_max, sp.max_value);
            if (std::fabs(st.spring_states[si].value - prev_val) > 1e-6 ||
                (st.spring_states[si].value == target && prev_val != target)) {
                mod_changed = true;
                if (!sp.uses_interaction) shared_spring_changed = true;
                if (sp.param_index >= 0) {
                    changed_spring_vars.push_back(sp.param_index);
                    if (static_cast<size_t>(sp.param_index) < prog.var_to_dirty_domains.size()) {
                        step_dom_mask |= prog.var_to_dirty_domains[static_cast<size_t>(sp.param_index)];
                    }
                }
            }
        }

        // Only recompute effective values when an interact or spring actually moved;
        // pass sample_springs=false so stepping a spring NEVER self-re-dirties spring_input_dirty on rest frames!
        if (mod_changed) {
            if (interact_changed || changed_spring_vars.empty()) {
                RecomputeEffective(static_cast<int>(mi), env_ctx, nullptr, false);
            } else {
                RecomputeEffectiveIncremental(static_cast<int>(mi), changed_spring_vars, env_ctx, nullptr, false);
            }
            // If an interact or multi-spring chain moved, schedule one follow-up spring sample for downstream springs.
            if (interact_changed || (prog.springs.size() > 1u && !changed_spring_vars.empty())) {
                st.spring_input_dirty = true;
            }
            any_changed = true;
            if (out_cmds && step_dom_mask != 0u) {
                const bool local = !shared_spring_changed && !prog.interacts.empty();
                EmitDirtyCommandsFromMask(prog, step_dom_mask, {}, EventSource::External, local, *out_cmds);
            }
        }
    }
    return any_changed;
}

bool SpfStateStore::DispatchInteractEvent(
    const std::string& mod_id,
    const std::string& interact_id,
    RuleEventKind event_kind,
    const ExprEvalContext& env_ctx,
    std::vector<RuntimeCommand>& out_cmds) {
    if (global_paused_) return false;
    const int mi = FindProgramIndex(mod_id);
    if (mi < 0) return false;
    const auto& prog = programs_[static_cast<size_t>(mi)];
    auto it = prog.interact_to_index.find(ToLowerAscii(interact_id));
    if (it == prog.interact_to_index.end()) {
        it = prog.interact_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(interact_id, "Interact")));
    }
    if (it == prog.interact_to_index.end()) return false;
    const int target_iidx = it->second;

    bool fired = false;
    for (const auto& r : prog.rules) {
        if (r.event_kind != event_kind || r.event_interact_index != target_iidx) continue;
        auto& st = states_[static_cast<size_t>(mi)];
        ExprEvalContext ctx = env_ctx;
        ctx.vars = st.effective.data();
        ctx.var_count = st.effective.size();
        ctx.interacts = st.interact_states.data();
        ctx.interact_count = st.interact_states.size();
        ctx.anims = st.anim_states.data();
        ctx.anim_count = st.anim_states.size();
        ctx.event_source = "external";

        double cond = 1.0;
        std::string err;
        if (!r.when_expr.IsEmpty() && (!EvalExpression(r.when_expr, ctx, cond, err) || std::fabs(cond) < 1e-12)) {
            continue;
        }
        std::vector<double> scratch = st.configured;
        std::vector<RuntimeCommand> pending;
        PendingActionEffects pending_effects;
        uint32_t steps = 0;
        if (!ExecuteActionInstructions(mi, r.inline_action, scratch, ctx, pending, pending_effects, steps, 0, nullptr)) {
            continue;
        }

        std::vector<int> changed_params;
        uint32_t dom_mask = 0u;
        for (size_t i = 0; i < scratch.size(); ++i) {
            if (std::fabs(scratch[i] - st.configured[i]) > 1e-6) {
                st.configured[i] = scratch[i];
                st.has_anim_sample[i] = 0;
                changed_params.push_back(static_cast<int>(i));
                if (i < prog.var_to_dirty_domains.size()) dom_mask |= prog.var_to_dirty_domains[i];
                else dom_mask |= kDomAll;
                if (prog.parameters[i].persist) {
                    persisted_[ToLowerAscii(mod_id)].params[ToLowerAscii(prog.parameters[i].variable)] = scratch[i];
                }
            }
        }
        ApplyPendingActionEffects(mi, pending_effects, dom_mask);
        const bool sections_changed = (dom_mask & kDomSections) != 0u;
        st.dirty = true;
        if (!changed_params.empty()) {
            RecomputeEffectiveIncremental(mi, changed_params, env_ctx, nullptr);
        } else if (!pending_effects.reset_springs.empty()) {
            RecomputeEffective(mi, env_ctx, nullptr);
        }
        std::vector<RuntimeCommand> anim_dirty_cmds;
        for (auto& c : pending) {
            c.interaction_only = c.kind == RuntimeCommand::Kind::PlayAnim || c.kind == RuntimeCommand::Kind::StopAnim;
            if (c.kind == RuntimeCommand::Kind::PlayAnim) {
                SetAnimationPlaying(c.mod_id, c.target_id, true, false, &anim_dirty_cmds, EventSource::External);
            } else if (c.kind == RuntimeCommand::Kind::PauseAnim) {
                SetAnimationPlaying(c.mod_id, c.target_id, false, false, &anim_dirty_cmds, EventSource::External);
            } else if (c.kind == RuntimeCommand::Kind::StopAnim) {
                SetAnimationPlaying(c.mod_id, c.target_id, false, true, &anim_dirty_cmds, EventSource::External);
            }
            out_cmds.push_back(std::move(c));
        }
        for (auto& dc : anim_dirty_cmds) out_cmds.push_back(std::move(dc));
        if (!changed_params.empty() || dom_mask != 0u) {
            EmitDirtyCommandsFromMask(prog, dom_mask, interact_id, EventSource::External, false, out_cmds);
        }
        if (!changed_params.empty()) {
            DispatchRulesAfterCommit(mi, changed_params, sections_changed, EventSource::External, env_ctx, out_cmds);
            for (int cp : changed_params) {
                PropagateSyncChannel(mi, cp, st.configured[static_cast<size_t>(cp)], EventSource::External, env_ctx, out_cmds);
            }
        }
        fired = true;
    }
    return fired;
}

InteractRuntimeState* SpfStateStore::FindMutableInteractState(
    const std::string& mod_id,
    const std::string& interact_id) {
    const int mi = FindProgramIndex(mod_id);
    if (mi < 0) return nullptr;
    const auto& prog = programs_[static_cast<size_t>(mi)];
    auto it = prog.interact_to_index.find(ToLowerAscii(interact_id));
    if (it == prog.interact_to_index.end()) {
        it = prog.interact_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(interact_id, "Interact")));
    }
    if (it == prog.interact_to_index.end()) return nullptr;
    auto& vec = states_[static_cast<size_t>(mi)].interact_states;
    if (it->second < 0 || static_cast<size_t>(it->second) >= vec.size()) return nullptr;
    return &vec[static_cast<size_t>(it->second)];
}

std::vector<ResolvedNativePhysicsRule> SpfStateStore::EvaluateActiveNativePhysicsRules(
    const ExprEvalContext& env_ctx,
    const std::string& filter_mod_id) const {
    std::vector<ResolvedNativePhysicsRule> out;
    if (global_paused_) return out;

    for (size_t mi : physics_programs_) {
        const auto& prog = programs_[mi];
        const auto& st = states_[mi];
        for (const auto& r : prog.rules) {
            if (r.simulate_profile_index < 0 ||
                static_cast<size_t>(r.simulate_profile_index) >= prog.physics_profiles.size()) {
                continue;
            }
            if (!filter_mod_id.empty() && r.scope != RuleScope::Global &&
                !EqualsIgnoreCase(prog.mod_id, filter_mod_id)) {
                continue;
            }

            ExprEvalContext ctx = env_ctx;
            ctx.vars = st.effective.data();
            ctx.var_count = st.effective.size();
            ctx.interacts = st.interact_states.data();
            ctx.interact_count = st.interact_states.size();
            ctx.anims = st.anim_states.data();
            ctx.anim_count = st.anim_states.size();

            double cond = 1.0;
            std::string err;
            if (!r.where_expr.IsEmpty() && (!EvalExpression(r.where_expr, ctx, cond, err) || std::fabs(cond) < 1e-12)) {
                continue;
            }
            if (!r.when_expr.IsEmpty() && (!EvalExpression(r.when_expr, ctx, cond, err) || std::fabs(cond) < 1e-12)) {
                continue;
            }

            const auto& prof = prog.physics_profiles[static_cast<size_t>(r.simulate_profile_index)];
            ResolvedNativePhysicsRule rr;
            rr.mod_id = prog.mod_id;
            rr.rule_id = r.section_id;
            rr.profile_id = prof.id;
            rr.priority = r.priority;
            rr.backend = prof.backend;
            rr.phase = (r.phase == PhysicsPhase::Auto) ? PhysicsPhase::Post : r.phase;
            rr.bone_match_patterns = r.bone_match_patterns;
            rr.kawaii_tag_patterns = r.kawaii_tag_patterns;
            rr.override_alpha = prof.override_alpha;
            rr.chain = prof.chain;
            rr.chain_depth = prof.chain_depth;
            rr.reset_on_teleport = prof.reset_on_teleport;

            double v = 0.0;
            if (EvalExpression(prof.damping_expr, ctx, v, err)) rr.damping = std::clamp(v, 0.0, 1.0);
            if (EvalExpression(prof.stiffness_expr, ctx, v, err)) rr.stiffness = std::clamp(v, 0.0, 1.0);
            if (EvalExpression(prof.world_damping_expr, ctx, v, err)) rr.world_damping = std::clamp(v, 0.0, 5.0);
            if (EvalExpression(prof.world_damping_rot_expr, ctx, v, err)) {
                rr.world_damping_rot = std::clamp(v, 0.0, 5.0);
            } else {
                rr.world_damping_rot = rr.world_damping;
            }
            if (EvalExpression(prof.preview_world_damping_expr, ctx, v, err)) {
                rr.preview_world_damping = std::clamp(v, 0.0, 5.0);
            } else {
                rr.preview_world_damping = rr.world_damping;
            }
            if (EvalExpression(prof.limit_angle_expr, ctx, v, err)) rr.limit_angle = std::clamp(v, 0.0, 180.0);
            if (EvalExpression(prof.radius_expr, ctx, v, err)) rr.radius = std::clamp(v, 0.0, 100.0);
            if (prof.has_alpha_expr && EvalExpression(prof.alpha_expr, ctx, v, err)) {
                rr.alpha = std::clamp(v, 0.0, 1.0);
                rr.has_alpha = true;
            }
            if (prof.has_gravity_z_expr && EvalExpression(prof.gravity_z_expr, ctx, v, err)) {
                rr.gravity_z = std::clamp(v, -2000.0, 2000.0);
                rr.has_gravity_z = true;
            }
            if (prof.has_dummy_bone_length_expr && EvalExpression(prof.dummy_bone_length_expr, ctx, v, err)) {
                rr.dummy_bone_length = std::clamp(v, 0.0, 50.0);
                rr.has_dummy_bone_length = true;
            }
            if (prof.has_wind_scale_expr && EvalExpression(prof.wind_scale_expr, ctx, v, err)) {
                rr.wind_scale = std::clamp(v, 0.0, 20.0);
                rr.has_wind_scale = true;
            }
            if (prof.has_enable_wind_expr && EvalExpression(prof.enable_wind_expr, ctx, v, err)) {
                rr.enable_wind = (std::fabs(v) >= 1e-6);
                rr.has_enable_wind = true;
            }
            if (prof.has_teleport_distance_expr && EvalExpression(prof.teleport_distance_expr, ctx, v, err)) {
                rr.teleport_distance = std::clamp(v, 0.0, 10000.0);
                rr.has_teleport_distance = true;
            }
            if (!prof.unlock_excluded_expr.IsEmpty() && EvalExpression(prof.unlock_excluded_expr, ctx, v, err)) {
                rr.unlock_excluded = (std::fabs(v) >= 1e-6);
            }
            if (prof.has_allow_when_disabled_expr && EvalExpression(prof.allow_when_disabled_expr, ctx, v, err)) {
                rr.allow_when_disabled = (std::fabs(v) >= 1e-6);
            } else {
                rr.allow_when_disabled = false;
            }

            out.push_back(std::move(rr));
        }
    }

    std::sort(out.begin(), out.end(), [](const ResolvedNativePhysicsRule& a, const ResolvedNativePhysicsRule& b) {
        if (a.priority != b.priority) return a.priority > b.priority;
        if (a.mod_id != b.mod_id) return a.mod_id < b.mod_id;
        return a.rule_id < b.rule_id;
    });
    return out;
}

void SpfStateStore::EvaluateGlobalMaterialOverrides(
    const ExprEvalContext& env_ctx,
    const std::string& filter_mod_id,
    SectionAppearanceState& io_state) const {
    const auto rules = EvaluateGlobalMaterialRules(env_ctx, filter_mod_id);
    for (const auto& r : rules) {
        if (r.slot_index < 0 || !r.mesh_match_patterns.empty() ||
            !r.material_match_patterns.empty() || !r.parent_match_patterns.empty()) continue;
        if (!r.material_ue_path.empty()) {
            io_state.mat_assets.push_back({r.slot_index, r.material_ue_path});
        }
        if (r.has_opacity) {
            io_state.mat_opacities.push_back({
                r.slot_index, r.opacity, r.translucent_mode, r.translucent_parent_path, r.opacity_param_name, {}});
        }
        for (const auto& tx : r.textures) io_state.mat_textures.push_back({r.slot_index, tx.first, tx.second});
        for (const auto& sc : r.scalars) io_state.mat_scalars.push_back({r.slot_index, sc.first, sc.second});
        for (const auto& vc : r.vectors) io_state.mat_vectors.push_back({r.slot_index, vc.first, vc.second});
    }
}

std::vector<GlobalMaterialRuleEvaluation> SpfStateStore::EvaluateGlobalMaterialRules(
    const ExprEvalContext& env_ctx,
    const std::string& filter_mod_id) const {
    if (filter_mod_id.empty()) {
        return EvaluateGlobalMaterialRulesForMods(env_ctx, {});
    }
    return EvaluateGlobalMaterialRulesForMods(env_ctx, {filter_mod_id});
}

std::vector<GlobalMaterialRuleEvaluation> SpfStateStore::EvaluateGlobalMaterialRulesForMods(
    const ExprEvalContext& env_ctx,
    const std::vector<std::string>& exclude_mod_ids) const {
    std::vector<GlobalMaterialRuleEvaluation> out;
    if (global_paused_) return out;
    for (size_t mi : material_programs_) {
        const auto& prog = programs_[mi];
        if (prog.material_overrides.empty()) continue;
        const auto& st = states_[mi];
        ExprEvalContext ctx = env_ctx;
        ctx.vars = st.effective.data();
        ctx.var_count = st.effective.size();
        ctx.interacts = st.interact_states.data();
        ctx.interact_count = st.interact_states.size();
        ctx.anims = st.anim_states.data();
        ctx.anim_count = st.anim_states.size();

        bool excluded_mod = false;
        for (const auto& ex : exclude_mod_ids) {
            if (!ex.empty() && EqualsIgnoreCase(prog.mod_id, ex)) {
                excluded_mod = true;
                break;
            }
        }
        for (const auto& mo : prog.material_overrides) {
            if (mo.scope != RuleScope::Global) continue;
            if (excluded_mod) continue;
            if (!mo.when_expr.IsEmpty()) {
                double cond = 0.0;
                std::string err;
                if (!EvalExpression(mo.when_expr, ctx, cond, err) || std::fabs(cond) < 1e-12) continue;
            }
            GlobalMaterialRuleEvaluation ev;
            ev.slot_index = mo.all_slots ? -1 : mo.slot_index;
            ev.mesh_match_patterns = mo.mesh_match_patterns;
            ev.material_match_patterns = mo.material_match_patterns;
            ev.parent_match_patterns = mo.parent_match_patterns;
            ev.material_ue_path = mo.material_ue_path;
            ev.translucent_parent_path = mo.translucent_parent_path;
            ev.opacity_param_name = mo.opacity_param_name;
            if (mo.has_opacity) {
                double ov = 1.0;
                std::string err;
                if (EvalExpression(mo.opacity_expr, ctx, ov, err) && std::isfinite(ov)) {
                    ev.has_opacity = true;
                    ev.opacity = static_cast<float>(std::clamp(ov, 0.0, 1.0));
                    ev.translucent_mode = mo.default_translucent_mode;
                    if (mo.has_translucent_mode_expr) {
                        double tv = 1.0;
                        if (EvalExpression(mo.translucent_mode_expr, ctx, tv, err)) {
                            ev.translucent_mode = (std::fabs(tv) >= 1e-6);
                        }
                    }
                }
            }
            for (const auto& tx : mo.textures) {
                ev.textures.push_back({tx.param_name, tx.texture_ue_path});
            }
            for (const auto& sc : mo.scalars) {
                double v = 0.0;
                std::string err;
                if (EvalExpression(sc.value_expr, ctx, v, err) && std::isfinite(v)) {
                    ev.scalars.push_back({sc.param_name, v});
                }
            }
            for (const auto& vc : mo.vectors) {
                std::array<float, 4> rgba = {1.0f, 1.0f, 1.0f, 1.0f};
                bool ok = true;
                for (size_t ci = 0; ci < 4; ++ci) {
                    double v = 0.0;
                    std::string err;
                    if (!EvalExpression(vc.rgba_exprs[ci], ctx, v, err) || !std::isfinite(v)) {
                        ok = false;
                        break;
                    }
                    rgba[ci] = static_cast<float>(v);
                }
                if (ok) ev.vectors.push_back({vc.param_name, rgba});
            }
            out.push_back(std::move(ev));
        }
    }
    return out;
}

std::vector<EvaluatedMpcOverride> SpfStateStore::EvaluateActiveMpcOverrides(
    const ExprEvalContext& env_ctx,
    bool continuous_only) const {
    std::vector<EvaluatedMpcOverride> out;
    if (global_paused_ || mpc_programs_.empty()) return out;
    for (size_t mi : mpc_programs_) {
        const auto& prog = programs_[mi];
        const auto& st = states_[mi];
        ExprEvalContext ctx = env_ctx;
        ctx.vars = st.effective.data();
        ctx.var_count = st.effective.size();
        ctx.interacts = st.interact_states.data();
        ctx.interact_count = st.interact_states.size();
        ctx.anims = st.anim_states.data();
        ctx.anim_count = st.anim_states.size();

        for (const auto& mpc : prog.mpc_overrides) {
            if (continuous_only && !mpc.continuous) continue;
            if (!mpc.when_expr.IsEmpty()) {
                double cond = 0.0;
                std::string err;
                if (!EvalExpression(mpc.when_expr, ctx, cond, err) || std::fabs(cond) < 1e-12) continue;
            }
            EvaluatedMpcOverride ev;
            ev.mod_id = prog.mod_id;
            ev.mpc_asset_path = mpc.mpc_asset_path;
            ev.priority = mpc.priority;
            ev.continuous = mpc.continuous;
            for (const auto& sc : mpc.scalars) {
                double v = 0.0;
                std::string err;
                if (EvalExpression(sc.value_expr, ctx, v, err) && std::isfinite(v)) {
                    ev.scalars.push_back({sc.param_name, static_cast<float>(v)});
                }
            }
            for (const auto& vc : mpc.vectors) {
                std::array<float, 4> rgba = {1.0f, 1.0f, 1.0f, 1.0f};
                bool ok = true;
                for (size_t ci = 0; ci < 4; ++ci) {
                    double v = 0.0;
                    std::string err;
                    if (!EvalExpression(vc.rgba_exprs[ci], ctx, v, err) || !std::isfinite(v)) {
                        ok = false;
                        break;
                    }
                    rgba[ci] = static_cast<float>(v);
                }
                if (ok) ev.vectors.push_back({vc.param_name, rgba});
            }
            if (!ev.scalars.empty() || !ev.vectors.empty()) {
                out.push_back(std::move(ev));
            }
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const EvaluatedMpcOverride& a, const EvaluatedMpcOverride& b) {
        return a.priority > b.priority;
    });
    return out;
}

std::vector<GlobalAttachmentEvaluation> SpfStateStore::EvaluateGlobalAttachments(
    const ExprEvalContext& env_ctx) const {
    std::vector<GlobalAttachmentEvaluation> out;
    if (global_paused_ || attachment_programs_.empty()) return out;
    for (size_t mi : attachment_programs_) {
        const auto& prog = programs_[mi];
        const auto& st = states_[mi];
        ExprEvalContext ctx = env_ctx;
        ctx.vars = st.effective.data();
        ctx.var_count = st.effective.size();
        ctx.interacts = st.interact_states.data();
        ctx.interact_count = st.interact_states.size();
        ctx.anims = st.anim_states.data();
        ctx.anim_count = st.anim_states.size();

        for (const auto& at : prog.attachments) {
            if (at.scope != RuleScope::Global) continue;
            GlobalAttachmentEvaluation ev;
            ev.mod_id = prog.mod_id;
            ev.decl = &at;
            ev.visible = true;
            if (!at.visible_expr.IsEmpty()) {
                double v = 0.0;
                std::string err;
                ev.visible = EvalExpression(at.visible_expr, ctx, v, err) && (std::fabs(v) >= 1e-12);
            }
            if (!at.speed_expr.IsEmpty()) {
                double sv = 1.0;
                std::string err;
                if (EvalExpression(at.speed_expr, ctx, sv, err) && std::isfinite(sv) && sv > 0.0) {
                    ev.play_rate = static_cast<float>(std::clamp(sv, 0.05, 10.0));
                }
            }
            for (const auto& ns : at.niagara_scalars) {
                double v = 0.0;
                std::string err;
                if (EvalExpression(ns.value_expr, ctx, v, err) && std::isfinite(v)) {
                    ev.niagara_params.scalars[ns.param_name] = static_cast<float>(v);
                }
            }
            for (const auto& nv : at.niagara_vectors) {
                std::array<float, 3> xyz = {0.0f, 0.0f, 0.0f};
                bool ok = true;
                for (size_t ci = 0; ci < 3; ++ci) {
                    double v = 0.0;
                    std::string err;
                    if (!EvalExpression(nv.xyz_exprs[ci], ctx, v, err) || !std::isfinite(v)) {
                        ok = false;
                        break;
                    }
                    xyz[ci] = static_cast<float>(v);
                }
                if (ok) ev.niagara_params.vectors[nv.param_name] = xyz;
            }
            for (const auto& nc : at.niagara_colors) {
                std::array<float, 4> rgba = {1.0f, 1.0f, 1.0f, 1.0f};
                bool ok = true;
                for (size_t ci = 0; ci < 4; ++ci) {
                    double v = 0.0;
                    std::string err;
                    if (!EvalExpression(nc.rgba_exprs[ci], ctx, v, err) || !std::isfinite(v)) {
                        ok = false;
                        break;
                    }
                    rgba[ci] = static_cast<float>(v);
                }
                if (ok) ev.niagara_params.colors[nc.param_name] = rgba;
            }
            for (const auto& ms : at.niagara_override.mat_scalars) {
                double v = 0.0;
                std::string err;
                if (EvalExpression(ms.value_expr, ctx, v, err) && std::isfinite(v)) {
                    ev.niagara_params.mat_scalars[ms.param_name] = static_cast<float>(v);
                }
            }
            for (const auto& mc : at.niagara_override.mat_colors) {
                std::array<float, 4> rgba = {1.0f, 1.0f, 1.0f, 1.0f};
                bool ok = true;
                for (size_t ci = 0; ci < 4; ++ci) {
                    double v = 0.0;
                    std::string err;
                    if (!EvalExpression(mc.rgba_exprs[ci], ctx, v, err) || !std::isfinite(v)) {
                        ok = false;
                        break;
                    }
                    rgba[ci] = static_cast<float>(v);
                }
                if (ok) ev.niagara_params.mat_colors[mc.param_name] = rgba;
            }
            if (at.niagara_ground_trace.enabled) {
                ev.niagara_params.has_ground_trace = true;
                if (at.niagara_ground_trace.has_offset_expr) {
                    for (size_t ci = 0; ci < 3; ++ci) {
                        double v = 0.0;
                        std::string err;
                        if (EvalExpression(at.niagara_ground_trace.offset_exprs[ci], ctx, v, err) && std::isfinite(v)) {
                            ev.niagara_params.ground_trace_offset[ci] = static_cast<float>(v);
                        }
                    }
                }
            }
            out.push_back(std::move(ev));
        }
    }
    return out;
}

void SpfStateStore::GetMaterialInspectorDefaults(
    std::string& out_translucent_parent,
    std::string& out_opacity_param) const {
    out_translucent_parent = default_translucent_parent_;
    out_opacity_param = default_opacity_param_;
    for (const auto& prog : programs_) {
        for (const auto& mo : prog.material_overrides) {
            if (!mo.translucent_parent_path.empty() && out_translucent_parent.empty()) {
                out_translucent_parent = mo.translucent_parent_path;
            }
            if (!mo.opacity_param_name.empty() && out_opacity_param.empty()) {
                out_opacity_param = mo.opacity_param_name;
            }
            if (!out_translucent_parent.empty() && !out_opacity_param.empty()) return;
        }
    }
}

const TransitionDecl* SpfStateStore::FindTransition(
    const std::string& mod_id,
    const std::string& transition_id) const {
    const std::string key = ToLowerAscii(transition_id);
    const std::string stripped = ToLowerAscii(StripPrefixIgnoreCase(transition_id, "Transition"));
    auto search_prog = [&](const ModProgram& prog) -> const TransitionDecl* {
        auto it = prog.transition_to_index.find(key);
        if (it == prog.transition_to_index.end()) it = prog.transition_to_index.find(stripped);
        if (it != prog.transition_to_index.end() &&
            static_cast<size_t>(it->second) < prog.transitions.size()) {
            return &prog.transitions[static_cast<size_t>(it->second)];
        }
        return nullptr;
    };
    if (!mod_id.empty()) {
        if (const auto* prog = FindProgram(mod_id)) {
            if (const auto* tr = search_prog(*prog)) return tr;
        }
    }
    for (const auto& prog : programs_) {
        if (const auto* tr = search_prog(prog)) return tr;
    }
    return nullptr;
}

// Unified human-editable INI persistence (SPF/state.ini, atomic write)
std::string SpfStateStore::SerializePersistedState() const {
    std::ostringstream ofs;
    ofs.imbue(std::locale::classic());
    ofs << "; SPF (Silver Palace Framework) Persisted User State (auto-saved, human-editable)\n";
    ofs << "[Meta]\nformat=2\n\n";

    ofs << "[Panel]\n";
    if (panel_memory_.has_geometry) {
        ofs << "pos=" << panel_memory_.pos_x << "," << panel_memory_.pos_y << "\n";
        ofs << "size=" << panel_memory_.width << "," << panel_memory_.height << "\n";
    }
    ofs << "light_theme=" << (panel_memory_.light_theme ? "true" : "false") << "\n";
    ofs << "only_live_chars=" << (panel_memory_.only_live_chars ? "true" : "false") << "\n";
    if (!panel_memory_.selected_mod_id.empty()) {
        ofs << "selected_mod=" << panel_memory_.selected_mod_id << "\n";
    }
    if (!panel_memory_.selected_inner_tab.empty()) {
        ofs << "selected_tab=" << panel_memory_.selected_inner_tab << "\n";
    }

    std::vector<std::string> mod_keys;
    mod_keys.reserve(persisted_.size());
    for (const auto& kv : persisted_) mod_keys.push_back(kv.first);
    std::sort(mod_keys.begin(), mod_keys.end());

    for (const auto& mod_key : mod_keys) {
        const auto& ps = persisted_.at(mod_key);
        if (!ps.has_interact_enabled && ps.params.empty() && ps.key_overrides.empty() && ps.stamp_buffers.empty()) continue;
        ofs << "\n[State." << mod_key << "]\n";
        if (ps.has_interact_enabled) {
            ofs << "interact_enabled=" << (ps.interact_enabled ? "true" : "false") << "\n";
        }

        std::vector<std::string> pkeys;
        pkeys.reserve(ps.params.size());
        for (const auto& kv : ps.params) pkeys.push_back(kv.first);
        std::sort(pkeys.begin(), pkeys.end());
        for (const auto& vk : pkeys) {
            ofs << vk << "=" << ps.params.at(vk) << "\n";
        }

        std::vector<std::string> kkeys;
        kkeys.reserve(ps.key_overrides.size());
        for (const auto& kv : ps.key_overrides) kkeys.push_back(kv.first);
        std::sort(kkeys.begin(), kkeys.end());
        for (const auto& bid : kkeys) {
            ofs << "key." << bid << "=" << ps.key_overrides.at(bid).display_name << "\n";
        }

        std::vector<std::string> skeys;
        skeys.reserve(ps.stamp_buffers.size());
        for (const auto& kv : ps.stamp_buffers) skeys.push_back(kv.first);
        std::sort(skeys.begin(), skeys.end());
        for (const auto& bk : skeys) {
            const auto& arr = ps.stamp_buffers.at(bk);
            if (arr.empty()) continue;
            ofs << "stamps." << bk << "=";
            for (size_t i = 0; i < arr.size(); ++i) {
                if (i > 0) ofs << "|";
                ofs << arr[i][0] << "," << arr[i][1] << "," << arr[i][2] << "," << arr[i][3];
            }
            ofs << "\n";
        }
    }
    return ofs.str();
}

bool SpfStateStore::SavePersistedState(const std::string& path, std::string* out_error) const {
    return WriteTextFileAtomic(path, SerializePersistedState(), out_error);
}

bool SpfStateStore::LoadPersistedState(const std::string& path, std::string* out_error) {
    std::filesystem::path fpath;
    if (!Utf8ToPathSafe(path, fpath)) {
        if (out_error) *out_error = "Invalid UTF-8 state file path";
        return false;
    }
    std::ifstream ifs(fpath, std::ios::binary);
    if (!ifs.is_open()) {
        if (out_error) *out_error = "State file not found (starting fresh)";
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const std::string src = oss.str();

    size_t first_non_ws = 0;
    while (first_non_ws < src.size() && std::isspace(static_cast<unsigned char>(src[first_non_ws]))) {
        ++first_non_ws;
    }
    if (first_non_ws < src.size() && src[first_non_ws] == '{') {
        if (out_error) *out_error = "Legacy JSON state files are no longer supported (use state.ini)";
        return false;
    }

    IniDocument doc;
    ParseIniText(src, path, doc);
    if (const auto* meta = doc.FindSection("Meta")) {
        const int fmt = meta->GetInt("format", 2);
        if (fmt < 1 || fmt > 2) {
            if (out_error) *out_error = "Unsupported state.ini format version: " + std::to_string(fmt);
            return false;
        }
    }
    std::unordered_map<std::string, PersistedModState> loaded;
    PanelPersistedMemory pm = panel_memory_;
    for (const auto& sec : doc.sections) {
        if (EqualsIgnoreCase(sec.name, "Panel")) {
            const auto pos_parts = SplitTrimmed(sec.GetString("pos"), ',');
            if (pos_parts.size() == 2) {
                int px = 0, py = 0;
                if (TryParseInt(pos_parts[0], px) && TryParseInt(pos_parts[1], py)) {
                    pm.pos_x = px;
                    pm.pos_y = py;
                    pm.has_geometry = true;
                }
            }
            const auto sz_parts = SplitTrimmed(sec.GetString("size"), ',');
            if (sz_parts.size() == 2) {
                int sw = 0, sh = 0;
                if (TryParseInt(sz_parts[0], sw) && TryParseInt(sz_parts[1], sh) && sw >= 420 && sh >= 320) {
                    pm.width = sw;
                    pm.height = sh;
                    pm.has_geometry = true;
                }
            }
            pm.light_theme = sec.GetBool("light_theme", pm.light_theme);
            pm.only_live_chars = sec.GetBool("only_live_chars", pm.only_live_chars);
            pm.selected_mod_id = sec.GetString("selected_mod", pm.selected_mod_id);
            pm.selected_inner_tab = sec.GetString("selected_tab", pm.selected_inner_tab);
        } else if (StartsWithIgnoreCase(sec.name, "State.")) {
            const std::string mod_key = ToLowerAscii(TrimCopy(std::string_view(sec.name).substr(6)));
            if (mod_key.empty()) continue;
            PersistedModState ps;
            for (const auto& e : sec.entries) {
                if (EqualsIgnoreCase(e.key, "interact_enabled")) {
                    ps.has_interact_enabled = true;
                    const std::string low = ToLowerAscii(TrimCopy(e.value));
                    ps.interact_enabled = !(low == "0" || low == "false" || low == "off" || low == "no");
                } else if (StartsWithIgnoreCase(e.key, "key.")) {
                    const std::string bid = TrimCopy(std::string_view(e.key).substr(4));
                    if (!bid.empty()) ps.key_overrides[bid] = ParseKeyBinding(e.value);
                } else if (StartsWithIgnoreCase(e.key, "stamps.")) {
                    const std::string bk = ToLowerAscii(TrimCopy(std::string_view(e.key).substr(7)));
                    if (!bk.empty()) {
                        std::vector<std::array<float, 4>> list;
                        for (const auto& item : SplitTrimmed(e.value, '|')) {
                            const auto parts = SplitTrimmed(item, ',');
                            if (parts.size() >= 3) {
                                double x = 0, y = 0, z = 0, w = 0;
                                if (TryParseDouble(parts[0], x) && TryParseDouble(parts[1], y) &&
                                    TryParseDouble(parts[2], z)) {
                                    if (parts.size() >= 4) TryParseDouble(parts[3], w);
                                    list.push_back({static_cast<float>(x), static_cast<float>(y),
                                                    static_cast<float>(z), static_cast<float>(w)});
                                }
                            }
                        }
                        if (!list.empty()) ps.stamp_buffers[bk] = std::move(list);
                    }
                } else {
                    double val = 0.0;
                    if (TryParseDouble(e.value, val)) {
                        ps.params[ToLowerAscii(e.key)] = val;
                    }
                }
            }
            loaded[mod_key] = std::move(ps);
        }
    }
    persisted_ = std::move(loaded);
    panel_memory_ = std::move(pm);
    return true;
}

// ============================================================================
// 7. Global Input Router & Conflict Arbitration
// ============================================================================

void SpfInputRouter::SetGlobalConfig(const GlobalConfig& cfg) { cfg_ = cfg; }

void SpfInputRouter::SetWindowFocused(bool focused) {
    const bool prev = focused_.exchange(focused, std::memory_order_acq_rel);
    // Signal the GameThread to clear key_down_ on focus loss AND focus gain without touching
    // key_down_ from WndProc/overlay threads (eliminates cross-thread data race & stuck keys).
    if (!focused || prev != focused) {
        focus_clear_epoch_.fetch_add(1, std::memory_order_release);
    }
}

void SpfInputRouter::SetPanelOpen(bool open) { panel_open_.store(open, std::memory_order_release); }

void SpfInputRouter::SetTextInputActive(bool active) { text_input_active_.store(active, std::memory_order_release); }

bool SpfInputRouter::HasActiveHoldForVk(uint32_t vk) const {
    if (vk == 0 || active_hold_anims_.empty()) return false;
    for (const auto& h : active_hold_anims_) {
        if (h.vk == vk) return true;
    }
    return false;
}

void SpfInputRouter::ReleaseAllHoldAnimations(SpfStateStore& store, std::vector<RuntimeCommand>& out_cmds) {
    if (active_hold_anims_.empty()) return;
    auto holds = std::move(active_hold_anims_);
    active_hold_anims_.clear();
    active_hold_count_.store(0u, std::memory_order_release);
    for (const auto& h : holds) {
        store.SetAnimationPlaying(h.mod_id, h.anim_id, false, true, &out_cmds, EventSource::Keyboard);
        out_cmds.push_back({RuntimeCommand::Kind::StopAnim, h.mod_id, h.anim_id, 0.0, EventSource::Keyboard});
    }
}

void SpfInputRouter::ConsumeFocusLostHoldReleases(SpfStateStore& store, std::vector<RuntimeCommand>& out_cmds) {
    const uint32_t clear_epoch = focus_clear_epoch_.load(std::memory_order_acquire);
    if (clear_epoch != applied_clear_epoch_) {
        key_down_.fill(0);
        key_down_mods_.fill(0);
        applied_clear_epoch_ = clear_epoch;
        ReleaseAllHoldAnimations(store, out_cmds);
    }
}

bool SpfInputRouter::OverlapsGlobalShortcut(
    const KeyBindingSpec& candidate,
    const KeyBindingSpec& global_key) {
    if (!candidate.IsBound() || !global_key.IsBound()) return false;
    if (candidate.vk != global_key.vk) return false;
    // Unmodified global key reserves the whole VK across all modifiers (EFF rule)
    if (global_key.modifiers == kModNone) return true;
    return candidate.modifiers == global_key.modifiers;
}

InputDispatchResult SpfInputRouter::OnKeyEvent(
    uint32_t vk,
    bool pressed,
    uint8_t modifiers,
    SpfStateStore& store,
    const ExprEvalContext& env_ctx,
    const std::unordered_set<std::string>* active_mod_ids,
    const std::unordered_set<std::string>* preferred_world_mod_ids,
    bool allow_unfocused_global) {
    InputDispatchResult res;
    if (vk == 0 || vk >= 256) return res;

    const uint32_t clear_epoch = focus_clear_epoch_.load(std::memory_order_acquire);
    if (clear_epoch != applied_clear_epoch_) {
        key_down_.fill(0);
        key_down_mods_.fill(0);
        applied_clear_epoch_ = clear_epoch;
        ReleaseAllHoldAnimations(store, res.commands);
    }

    // Always release any active Hold-triggered animation on key-up BEFORE focus/panel/scene gating
    // so opening the panel, focusing text, Alt-Tabbing, or walking off-screen never leaves Hold stuck!
    bool released_tracked_hold = false;
    if (!pressed && !active_hold_anims_.empty()) {
        for (auto it = active_hold_anims_.begin(); it != active_hold_anims_.end(); ) {
            if (it->vk == vk) {
                store.SetAnimationPlaying(it->mod_id, it->anim_id, false, true, &res.commands, EventSource::Keyboard);
                res.commands.push_back({RuntimeCommand::Kind::StopAnim, it->mod_id,
                                        it->anim_id, 0.0, EventSource::Keyboard});
                it = active_hold_anims_.erase(it);
                released_tracked_hold = true;
                res.consumed = true;
            } else {
                ++it;
            }
        }
        active_hold_count_.store(static_cast<uint32_t>(active_hold_anims_.size()), std::memory_order_release);
    }

    const bool is_focused = focused_.load(std::memory_order_acquire);
    // Ignore unfocused events BEFORE mutating key_down_[vk] so background presses can never
    // leave key_down_ stuck or trigger phantom transitions on refocus.
    if (!is_focused && !allow_unfocused_global) return res;

    const bool was_down = key_down_[vk] != 0;
    const uint8_t down_mods = key_down_mods_[vk];
    key_down_[vk] = pressed ? 1 : 0;
    if (pressed && !was_down) {
        key_down_mods_[vk] = modifiers;
    } else if (!pressed) {
        key_down_mods_[vk] = 0;
    }

    if (pressed && was_down) return res;

    const KeyBindingSpec cur{vk, modifiers, {}};
    const KeyBindingSpec alt_release{vk, down_mods, {}};
    const bool has_alt_release = (!pressed && was_down && down_mods != modifiers);
    const bool is_text_input = text_input_active_.load(std::memory_order_acquire);

    // Global reserved hotkeys (check on BOTH press and release so releasing F10/F11/Ins
    // can never leak into a mod's trigger=release binding!).
    if (!is_text_input) {
        const bool match_force_asi =
            cfg_.force_asi_panel_key.IsBound() &&
            (cur == cfg_.force_asi_panel_key || (has_alt_release && alt_release == cfg_.force_asi_panel_key));
        const bool match_toggle_panel =
            OverlapsGlobalShortcut(cur, cfg_.toggle_panel_key) ||
            (has_alt_release && OverlapsGlobalShortcut(alt_release, cfg_.toggle_panel_key));
        const bool match_reload =
            OverlapsGlobalShortcut(cur, cfg_.reload_controls_key) ||
            (has_alt_release && OverlapsGlobalShortcut(alt_release, cfg_.reload_controls_key));
        const bool match_pause =
            OverlapsGlobalShortcut(cur, cfg_.toggle_global_pause_key) ||
            (has_alt_release && OverlapsGlobalShortcut(alt_release, cfg_.toggle_global_pause_key));

        if (match_force_asi) {
            if (pressed) res.force_asi_panel_requested = true;
            res.consumed = true;
            return res;
        }
        if (match_toggle_panel) {
            if (pressed) res.toggle_panel_requested = true;
            res.consumed = true;
            return res;
        }
        if (match_reload) {
            if (pressed) res.reload_controls_requested = true;
            res.consumed = true;
            return res;
        }
        if (match_pause) {
            if (pressed) res.toggle_global_pause_requested = true;
            res.consumed = true;
            return res;
        }
    }

    if (!is_focused) return res;

    // When panel is open or typing in an input box, suppress mod gameplay hotkeys
    const bool has_consumer =
        store.KeyConsumers(vk, pressed, modifiers) != 0 ||
        (has_alt_release && store.KeyConsumers(vk, false, down_mods) != 0);
    if (panel_open_.load(std::memory_order_acquire) || is_text_input || store.IsGlobalPaused() || !has_consumer) {
        return res;
    }

    auto dispatch_prog = [&](const ModProgram& prog) {
        // 1) Key bindings (includes desugared ToggleGroups and Animations)
        for (const auto& kb : prog.key_bindings) {
            const KeyBindingSpec eff = store.GetEffectiveKeyBinding(prog.mod_id, kb.section_id, kb.binding);
            if (!eff.IsBound()) continue;
            if (eff != cur && !(has_alt_release && eff == alt_release)) continue;

            if (kb.trigger == KeyTriggerType::Hold && kb.anim_index >= 0) {
                const auto& anim = prog.animations[static_cast<size_t>(kb.anim_index)];
                if (pressed) {
                    store.SetAnimationPlaying(prog.mod_id, anim.id, true, false, &res.commands, EventSource::Keyboard);
                    res.commands.push_back({RuntimeCommand::Kind::PlayAnim, prog.mod_id,
                                            anim.id, 0.0, EventSource::Keyboard});
                    const bool already_tracked = std::any_of(
                        active_hold_anims_.begin(), active_hold_anims_.end(),
                        [&](const ActiveHoldAnim& h) {
                            return h.vk == vk && h.mod_id == prog.mod_id && h.anim_id == anim.id;
                        });
                    if (!already_tracked) {
                        active_hold_anims_.push_back({vk, prog.mod_id, anim.id});
                        active_hold_count_.store(static_cast<uint32_t>(active_hold_anims_.size()), std::memory_order_release);
                    }
                } else if (!released_tracked_hold) {
                    store.SetAnimationPlaying(prog.mod_id, anim.id, false, true, &res.commands, EventSource::Keyboard);
                    res.commands.push_back({RuntimeCommand::Kind::StopAnim, prog.mod_id,
                                            anim.id, 0.0, EventSource::Keyboard});
                }
                res.consumed = true;
                continue;
            }

            const bool want_press = (kb.trigger != KeyTriggerType::Release);
            if (pressed != want_press) continue;

            if (kb.toggle_group_index >= 0) {
                store.CycleToggleGroup(prog.mod_id, kb.toggle_group_index, EventSource::Keyboard, env_ctx, res.commands);
                res.consumed = true;
            } else if (kb.action_index >= 0) {
                store.ExecuteAction(prog.mod_id, kb.action_index, EventSource::Keyboard, env_ctx, res.commands);
                res.consumed = true;
            } else if (kb.anim_index >= 0) {
                const auto& anim = prog.animations[static_cast<size_t>(kb.anim_index)];
                if (anim.loop && store.IsAnimationPlaying(prog.mod_id, kb.anim_index)) {
                    store.SetAnimationPlaying(prog.mod_id, anim.id, false, true, &res.commands, EventSource::Keyboard);
                    res.commands.push_back({RuntimeCommand::Kind::StopAnim, prog.mod_id,
                                            anim.id, 0.0, EventSource::Keyboard});
                } else {
                    store.SetAnimationPlaying(prog.mod_id, anim.id, true, false, &res.commands, EventSource::Keyboard);
                    res.commands.push_back({RuntimeCommand::Kind::PlayAnim, prog.mod_id,
                                            anim.id, 0.0, EventSource::Keyboard});
                }
                res.consumed = true;
            } else if (kb.ui_widget_index >= 0) {
                res.commands.push_back({RuntimeCommand::Kind::ToggleUiWidget, prog.mod_id,
                                        prog.ui_widgets[static_cast<size_t>(kb.ui_widget_index)].id, 0.0,
                                        EventSource::Keyboard});
                res.consumed = true;
            } else if (kb.param_index >= 0 && !kb.cycle_values.empty()) {
                const auto* st = store.FindState(prog.mod_id);
                if (st) {
                    const double cur_v = st->configured[static_cast<size_t>(kb.param_index)];
                    size_t next_i = 0;
                    for (size_t ci = 0; ci < kb.cycle_values.size(); ++ci) {
                        if (std::fabs(kb.cycle_values[ci] - cur_v) < 1e-6) {
                            next_i = (ci + 1) % kb.cycle_values.size();
                            break;
                        }
                    }
                    store.SetParameterValue(prog.mod_id, kb.param_index, kb.cycle_values[next_i],
                                            EventSource::Keyboard, env_ctx, res.commands);
                    res.consumed = true;
                }
            }
        }

        // 2) Direct rule on=key.press(...) / key.release(...)
        for (const auto& r : prog.rules) {
            const bool match_ev = (pressed && r.event_kind == RuleEventKind::KeyPress) ||
                                  (!pressed && r.event_kind == RuleEventKind::KeyRelease);
            if (!match_ev) continue;
            if (r.event_key != cur && !(has_alt_release && r.event_key == alt_release)) continue;
            const auto* st = store.FindState(prog.mod_id);
            if (!st) continue;
            ExprEvalContext ctx = env_ctx;
            ctx.vars = st->effective.data();
            ctx.var_count = st->effective.size();
            ctx.interacts = st->interact_states.data();
            ctx.interact_count = st->interact_states.size();
            ctx.anims = st->anim_states.data();
            ctx.anim_count = st->anim_states.size();
            ctx.event_source = "keyboard";
            double cond = 1.0;
            std::string err;
            if (!r.when_expr.IsEmpty() && (!EvalExpression(r.when_expr, ctx, cond, err) || std::fabs(cond) < 1e-12)) {
                continue;
            }
            if (store.ExecuteRuleAction(prog.mod_id, r.inline_action, EventSource::Keyboard, ctx, res.commands)) {
                res.consumed = true;
            }
        }
    };

    const bool use_world_first =
        EqualsIgnoreCase(cfg_.hotkey_conflict_policy, "world_first") &&
        preferred_world_mod_ids != nullptr && !preferred_world_mod_ids->empty();

    if (use_world_first) {
        // Pass 1: Player/World characters + Global logic mods first
        for (const auto& prog : store.Programs()) {
            if (prog.kind == ModKind::CharacterMod) {
                if (active_mod_ids != nullptr && active_mod_ids->count(prog.mod_id) == 0) continue;
                if (preferred_world_mod_ids->count(prog.mod_id) == 0) continue;
            }
            dispatch_prog(prog);
        }
        if (res.consumed) return res;
        // Pass 2: Remaining active on-screen NPC/Cutscene/UI character mods if no World mod bound this key
        for (const auto& prog : store.Programs()) {
            if (prog.kind != ModKind::CharacterMod) continue;
            if (preferred_world_mod_ids->count(prog.mod_id) != 0) continue;
            if (active_mod_ids != nullptr && active_mod_ids->count(prog.mod_id) == 0) {
                continue;
            }
            dispatch_prog(prog);
        }
    } else {
        for (const auto& prog : store.Programs()) {
            if (prog.kind == ModKind::CharacterMod && active_mod_ids != nullptr) {
                if (active_mod_ids->count(prog.mod_id) == 0) continue;
            }
            dispatch_prog(prog);
        }
    }

    return res;
}

std::vector<KeyConflictInfo> SpfInputRouter::FindConflicts(const SpfStateStore& store) const {
    std::vector<KeyConflictInfo> out;
    struct Entry {
        std::string mod_id;
        std::string binding_id;
        std::string label;
        KeyBindingSpec spec;
    };
    std::vector<Entry> all;

    for (const auto& prog : store.Programs()) {
        for (const auto& kb : prog.key_bindings) {
            const KeyBindingSpec eff = store.GetEffectiveKeyBinding(prog.mod_id, kb.section_id, kb.binding);
            if (!eff.IsBound()) continue;
            std::string lbl = kb.section_id;
            if (kb.toggle_group_index >= 0) lbl = prog.toggle_groups[static_cast<size_t>(kb.toggle_group_index)].label;
            else if (kb.anim_index >= 0) lbl = prog.animations[static_cast<size_t>(kb.anim_index)].label;
            else if (kb.ui_widget_index >= 0) lbl = prog.ui_widgets[static_cast<size_t>(kb.ui_widget_index)].id;

            auto check_global_conflict = [&](const std::string& mod_id, const std::string& bid,
                                             const std::string& lbl, const KeyBindingSpec& eff) {
                if (cfg_.force_asi_panel_key.IsBound() && eff == cfg_.force_asi_panel_key) {
                    out.push_back({mod_id, bid, lbl, eff, "Global: Force ASI Panel (" + cfg_.force_asi_panel_key.display_name + ")"});
                } else if (OverlapsGlobalShortcut(eff, cfg_.toggle_panel_key)) {
                    out.push_back({mod_id, bid, lbl, eff, "Global: Toggle Panel (" + cfg_.toggle_panel_key.display_name + ")"});
                } else if (OverlapsGlobalShortcut(eff, cfg_.reload_controls_key)) {
                    out.push_back({mod_id, bid, lbl, eff, "Global: Reload Controls (" + cfg_.reload_controls_key.display_name + ")"});
                } else if (OverlapsGlobalShortcut(eff, cfg_.toggle_global_pause_key)) {
                    out.push_back({mod_id, bid, lbl, eff, "Global: Pause (" + cfg_.toggle_global_pause_key.display_name + ")"});
                }
            };
            check_global_conflict(prog.mod_id, kb.section_id, lbl, eff);
            all.push_back({prog.mod_id, kb.section_id, lbl, eff});
        }
        for (const auto& r : prog.rules) {
            if ((r.event_kind != RuleEventKind::KeyPress && r.event_kind != RuleEventKind::KeyRelease) ||
                !r.event_key.IsBound()) {
                continue;
            }
            const std::string bid = "rule:" + r.section_id;
            if (cfg_.force_asi_panel_key.IsBound() && r.event_key == cfg_.force_asi_panel_key) {
                out.push_back({prog.mod_id, bid, r.section_id, r.event_key,
                               "Global: Force ASI Panel (" + cfg_.force_asi_panel_key.display_name + ")"});
            } else if (OverlapsGlobalShortcut(r.event_key, cfg_.toggle_panel_key)) {
                out.push_back({prog.mod_id, bid, r.section_id, r.event_key,
                               "Global: Toggle Panel (" + cfg_.toggle_panel_key.display_name + ")"});
            } else if (OverlapsGlobalShortcut(r.event_key, cfg_.reload_controls_key)) {
                out.push_back({prog.mod_id, bid, r.section_id, r.event_key,
                               "Global: Reload Controls (" + cfg_.reload_controls_key.display_name + ")"});
            } else if (OverlapsGlobalShortcut(r.event_key, cfg_.toggle_global_pause_key)) {
                out.push_back({prog.mod_id, bid, r.section_id, r.event_key,
                               "Global: Pause (" + cfg_.toggle_global_pause_key.display_name + ")"});
            }
            all.push_back({prog.mod_id, bid, r.section_id, r.event_key});
        }
    }

    // O(K) hash-bucket intra-mod conflict detection:
    // Cross-mod key sharing (e.g. multiple character mods binding Num 1) is expected & intentional
    // under default all_active on-screen dispatch, so only report same-mod duplicates or global reserved overlaps!
    std::unordered_map<uint16_t, std::vector<size_t>> buckets;
    buckets.reserve(all.size());
    for (size_t i = 0; i < all.size(); ++i) {
        const uint16_t key = static_cast<uint16_t>((all[i].spec.vk & 0xFFu) | (static_cast<uint16_t>(all[i].spec.modifiers) << 8));
        auto& bucket = buckets[key];
        for (size_t prev : bucket) {
            if (!EqualsIgnoreCase(all[prev].mod_id, all[i].mod_id)) continue;
            out.push_back({all[prev].mod_id, all[prev].binding_id, all[prev].label, all[prev].spec,
                           all[i].mod_id + "/" + all[i].label});
        }
        bucket.push_back(i);
    }
    return out;
}

} // namespace spf
