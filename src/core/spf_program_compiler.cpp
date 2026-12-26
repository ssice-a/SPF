#include "core/spf_config.h"
#include "core/spf_core_internal.h"
#include "core/spf_expression.h"
#include "core/spf_ini_parser.h"
#include "core/spf_mod_program.h"
#include "core/spf_types.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace spf {
using namespace core_internal;
// ============================================================================
// 5. ModProgram Compiler (mod.ini v1 + Legacy PDA_ModConfig Translator)
// ============================================================================

int ModProgram::FindVar(std::string_view var_name) const {
    const auto it = var_to_index.find(ToLowerAscii(var_name));
    return (it == var_to_index.end()) ? -1 : it->second;
}

bool ModProgram::MatchesExactMeshPath(std::string_view normalized_ue_path) const {
    if (kind != ModKind::CharacterMod || normalized_ue_path.empty()) return false;
    for (const auto& t : target_mesh_paths) {
        if (EqualsIgnoreCase(t, normalized_ue_path)) return true;
    }
    return false;
}

bool ModProgram::MatchesMeshShortName(std::string_view short_name) const {
    if (kind != ModKind::CharacterMod || short_name.empty()) return false;
    for (const auto& sn : target_mesh_names) {
        if (EqualsIgnoreCase(sn, short_name)) return true;
    }
    return false;
}

bool ModProgram::MatchesMeshPath(std::string_view normalized_ue_path, std::string_view short_name) const {
    if (kind != ModKind::CharacterMod) return false;
    const std::string norm = NormalizeUePath(normalized_ue_path);
    return MatchesExactMeshPath(norm) || MatchesMeshShortName(short_name);
}

namespace {

bool ExprUsesPointerOrInteract(const CompiledExpression& ce) {
    for (const auto& ins : ce.code) {
        if (ins.op == ExprOpCode::LoadMouse || ins.op == ExprOpCode::LoadInteract) return true;
    }
    return false;
}

bool DetectPointerUsage(const ModProgram& prog) {
    if (!prog.interacts.empty()) return true;
    for (const auto& p : prog.parameters) {
        if (ExprUsesPointerOrInteract(p.derived_expr)) return true;
    }
    for (const auto& m : prog.morph_bindings) {
        if (ExprUsesPointerOrInteract(m.value_expr)) return true;
    }
    for (const auto& sr : prog.section_rules) {
        if (ExprUsesPointerOrInteract(sr.visible_expr)) return true;
    }
    for (const auto& an : prog.animations) {
        if (ExprUsesPointerOrInteract(an.speed_expr) || ExprUsesPointerOrInteract(an.when_expr)) return true;
    }
    for (const auto& pl : prog.physics_layers) {
        if (ExprUsesPointerOrInteract(pl.when_expr)) return true;
    }
    for (const auto& pp : prog.physics_profiles) {
        if (ExprUsesPointerOrInteract(pp.damping_expr) ||
            ExprUsesPointerOrInteract(pp.stiffness_expr) ||
            ExprUsesPointerOrInteract(pp.world_damping_expr) ||
            ExprUsesPointerOrInteract(pp.world_damping_rot_expr) ||
            ExprUsesPointerOrInteract(pp.preview_world_damping_expr) ||
            ExprUsesPointerOrInteract(pp.limit_angle_expr) ||
            ExprUsesPointerOrInteract(pp.radius_expr) ||
            ExprUsesPointerOrInteract(pp.alpha_expr) ||
            ExprUsesPointerOrInteract(pp.gravity_z_expr) ||
            ExprUsesPointerOrInteract(pp.dummy_bone_length_expr) ||
            ExprUsesPointerOrInteract(pp.wind_scale_expr) ||
            ExprUsesPointerOrInteract(pp.enable_wind_expr) ||
            ExprUsesPointerOrInteract(pp.teleport_distance_expr) ||
            ExprUsesPointerOrInteract(pp.unlock_excluded_expr) ||
            ExprUsesPointerOrInteract(pp.allow_when_disabled_expr)) {
            return true;
        }
    }
    for (const auto& sp : prog.springs) {
        if (ExprUsesPointerOrInteract(sp.input_expr)) return true;
    }
    for (const auto& sb : prog.stamp_buffers) {
        if (ExprUsesPointerOrInteract(sb.when_expr)) return true;
    }
    for (const auto& mpc : prog.mpc_overrides) {
        if (ExprUsesPointerOrInteract(mpc.when_expr)) return true;
        for (const auto& sc : mpc.scalars) {
            if (ExprUsesPointerOrInteract(sc.value_expr)) return true;
        }
        for (const auto& vc : mpc.vectors) {
            for (const auto& ce : vc.rgba_exprs) {
                if (ExprUsesPointerOrInteract(ce)) return true;
            }
        }
    }
    for (const auto& mo : prog.material_overrides) {
        if (ExprUsesPointerOrInteract(mo.when_expr) ||
            ExprUsesPointerOrInteract(mo.opacity_expr) ||
            ExprUsesPointerOrInteract(mo.translucent_mode_expr)) return true;
        for (const auto& sc : mo.scalars) {
            if (ExprUsesPointerOrInteract(sc.value_expr)) return true;
        }
        for (const auto& vc : mo.vectors) {
            for (const auto& ce : vc.rgba_exprs) {
                if (ExprUsesPointerOrInteract(ce)) return true;
            }
        }
    }
    for (const auto& av : prog.anim_vars) {
        if (ExprUsesPointerOrInteract(av.when_expr) || ExprUsesPointerOrInteract(av.value_expr)) return true;
        for (const auto& ce : av.vec_exprs) {
            if (ExprUsesPointerOrInteract(ce)) return true;
        }
    }
    for (const auto& at : prog.attachments) {
        if (ExprUsesPointerOrInteract(at.visible_expr) || ExprUsesPointerOrInteract(at.speed_expr)) return true;
        for (const auto& ns : at.niagara_scalars) {
            if (ExprUsesPointerOrInteract(ns.value_expr)) return true;
        }
        for (const auto& nv : at.niagara_vectors) {
            for (const auto& ce : nv.xyz_exprs) {
                if (ExprUsesPointerOrInteract(ce)) return true;
            }
        }
        for (const auto& nc : at.niagara_colors) {
            for (const auto& ce : nc.rgba_exprs) {
                if (ExprUsesPointerOrInteract(ce)) return true;
            }
        }
        for (const auto& ms : at.niagara_override.mat_scalars) {
            if (ExprUsesPointerOrInteract(ms.value_expr)) return true;
        }
        for (const auto& mc : at.niagara_override.mat_colors) {
            for (const auto& ce : mc.rgba_exprs) {
                if (ExprUsesPointerOrInteract(ce)) return true;
            }
        }
        if (at.niagara_ground_trace.enabled && at.niagara_ground_trace.has_offset_expr) {
            for (const auto& oe : at.niagara_ground_trace.offset_exprs) {
                if (ExprUsesPointerOrInteract(oe)) return true;
            }
        }
    }
    for (const auto& tr : prog.transitions) {
        if (ExprUsesPointerOrInteract(tr.seconds_expr)) return true;
    }
    for (const auto& act : prog.actions) {
        for (const auto& ce : act.exprs) {
            if (ExprUsesPointerOrInteract(ce)) return true;
        }
    }
    for (const auto& r : prog.rules) {
        if (ExprUsesPointerOrInteract(r.where_expr) || ExprUsesPointerOrInteract(r.when_expr)) return true;
        for (const auto& ce : r.inline_action.exprs) {
            if (ExprUsesPointerOrInteract(ce)) return true;
        }
    }
    for (const auto& w : prog.ui_widgets) {
        if (ExprUsesPointerOrInteract(w.visible_expr)) return true;
    }
    for (const auto& u : prog.ui_nodes) {
        if (ExprUsesPointerOrInteract(u.visible_expr) || ExprUsesPointerOrInteract(u.enabled_expr)) return true;
    }
    return false;
}

PhysicsBackendKind ParsePhysicsBackendKind(std::string_view raw) {
    const std::string low = ToLowerAscii(TrimCopy(raw));
    if (low == "anim_dynamics" || low == "animdynamics") return PhysicsBackendKind::AnimDynamics;
    if (low == "rigid_body" || low == "rigidbody" || low == "rban") return PhysicsBackendKind::RigidBody;
    return PhysicsBackendKind::KawaiiPhysics;
}

bool CompileActionBlock(
    const std::vector<std::string>& lines,
    int base_line,
    const std::string& sec_name,
    const ModProgram& prog,
    ActionDecl& out_action,
    std::vector<IniDiagnostic>& diags) {

    auto var_lookup = [&](std::string_view name) -> int { return prog.FindVar(name); };
    auto local_lookup = [&](std::string_view name) -> int {
        for (size_t i = 0; i < out_action.local_names.size(); ++i) {
            if (EqualsIgnoreCase(out_action.local_names[i], name)) return static_cast<int>(i);
        }
        return -1;
    };
    auto interact_lookup = [&](std::string_view name) -> int {
        auto it = prog.interact_to_index.find(ToLowerAscii(name));
        if (it != prog.interact_to_index.end()) return it->second;
        it = prog.interact_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(name, "Interact")));
        return (it == prog.interact_to_index.end()) ? -1 : it->second;
    };
    auto anim_lookup = [&](std::string_view name) -> int {
        auto it = prog.anim_to_index.find(ToLowerAscii(name));
        if (it != prog.anim_to_index.end()) return it->second;
        it = prog.anim_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(name, "Animation")));
        return (it == prog.anim_to_index.end()) ? -1 : it->second;
    };

    struct IfFrame {
        int last_cond_jmp = -1;
        bool seen_else = false;
        std::vector<int> exit_jmps;
    };
    std::vector<IfFrame> if_stack;

    for (size_t li = 0; li < lines.size(); ++li) {
        const std::string line = TrimCopy(lines[li]);
        if (line.empty()) continue;
        const int cur_line = base_line + static_cast<int>(li);

        if (StartsWithIgnoreCase(line, "if ")) {
            CompiledExpression ce;
            std::string err;
            if (!CompileExpression(std::string_view(line).substr(3), var_lookup, local_lookup, ce, err, interact_lookup, anim_lookup)) {
                diags.push_back({cur_line, sec_name, "if condition error: " + err});
                return false;
            }
            const uint16_t eidx = static_cast<uint16_t>(out_action.exprs.size());
            out_action.exprs.push_back(std::move(ce));
            const int jpc = static_cast<int>(out_action.code.size());
            out_action.code.push_back({ActionOpCode::JumpIfFalse, 0, eidx, -1});
            if_stack.push_back({jpc, false, {}});
        } else if (StartsWithIgnoreCase(line, "elseif ")) {
            if (if_stack.empty()) {
                diags.push_back({cur_line, sec_name, "Unexpected elseif without matching if"});
                return false;
            }
            auto& top = if_stack.back();
            if (top.seen_else) {
                diags.push_back({cur_line, sec_name, "Unexpected elseif after else"});
                return false;
            }
            top.exit_jmps.push_back(static_cast<int>(out_action.code.size()));
            out_action.code.push_back({ActionOpCode::Jump, 0, 0, -1});
            if (top.last_cond_jmp >= 0) {
                out_action.code[top.last_cond_jmp].jump_pc = static_cast<int32_t>(out_action.code.size());
            }
            CompiledExpression ce;
            std::string err;
            if (!CompileExpression(std::string_view(line).substr(7), var_lookup, local_lookup, ce, err, interact_lookup, anim_lookup)) {
                diags.push_back({cur_line, sec_name, "elseif condition error: " + err});
                return false;
            }
            const uint16_t eidx = static_cast<uint16_t>(out_action.exprs.size());
            out_action.exprs.push_back(std::move(ce));
            top.last_cond_jmp = static_cast<int>(out_action.code.size());
            out_action.code.push_back({ActionOpCode::JumpIfFalse, 0, eidx, -1});
        } else if (EqualsIgnoreCase(line, "else")) {
            if (if_stack.empty()) {
                diags.push_back({cur_line, sec_name, "Unexpected else without matching if"});
                return false;
            }
            auto& top = if_stack.back();
            if (top.seen_else) {
                diags.push_back({cur_line, sec_name, "Duplicate else in if block"});
                return false;
            }
            top.seen_else = true;
            top.exit_jmps.push_back(static_cast<int>(out_action.code.size()));
            out_action.code.push_back({ActionOpCode::Jump, 0, 0, -1});
            if (top.last_cond_jmp >= 0) {
                out_action.code[top.last_cond_jmp].jump_pc = static_cast<int32_t>(out_action.code.size());
                top.last_cond_jmp = -1;
            }
        } else if (EqualsIgnoreCase(line, "endif")) {
            if (if_stack.empty()) {
                diags.push_back({cur_line, sec_name, "Unexpected endif without matching if"});
                return false;
            }
            auto top = std::move(if_stack.back());
            if_stack.pop_back();
            const int32_t end_pc = static_cast<int32_t>(out_action.code.size());
            if (top.last_cond_jmp >= 0) out_action.code[top.last_cond_jmp].jump_pc = end_pc;
            for (int ej : top.exit_jmps) out_action.code[ej].jump_pc = end_pc;
        } else if (StartsWithIgnoreCase(line, "let ")) {
            const std::string rest = TrimCopy(std::string_view(line).substr(4));
            const size_t eq = rest.find('=');
            if (eq == std::string::npos) {
                diags.push_back({cur_line, sec_name, "Expected 'let name = expr'"});
                return false;
            }
            const std::string lname = TrimCopy(std::string_view(rest).substr(0, eq));
            const std::string rhs = TrimCopy(std::string_view(rest).substr(eq + 1));
            CompiledExpression ce;
            std::string err;
            if (!CompileExpression(rhs, var_lookup, local_lookup, ce, err, interact_lookup, anim_lookup)) {
                diags.push_back({cur_line, sec_name, "let expr error: " + err});
                return false;
            }
            int lidx = local_lookup(lname);
            if (lidx < 0) {
                lidx = static_cast<int>(out_action.local_names.size());
                out_action.local_names.push_back(lname);
            }
            const uint16_t eidx = static_cast<uint16_t>(out_action.exprs.size());
            out_action.exprs.push_back(std::move(ce));
            out_action.code.push_back({ActionOpCode::AssignLocal, static_cast<uint16_t>(lidx), eidx, -1});
        } else if (StartsWithIgnoreCase(line, "call ")) {
            const std::string target = TrimCopy(std::string_view(line).substr(5));
            auto it = prog.action_to_index.find(ToLowerAscii(target));
            if (it == prog.action_to_index.end()) {
                it = prog.action_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(target, "Action")));
            }
            if (it == prog.action_to_index.end()) {
                diags.push_back({cur_line, sec_name, "Unknown action target: " + target});
                return false;
            }
            out_action.code.push_back({ActionOpCode::CallAction, static_cast<uint16_t>(it->second), 0, -1});
        } else if (StartsWithIgnoreCase(line, "play ") || StartsWithIgnoreCase(line, "pause ") ||
                   StartsWithIgnoreCase(line, "stop ")) {
            ActionOpCode op = ActionOpCode::PlayAnim;
            size_t prefix_len = 5;
            if (StartsWithIgnoreCase(line, "pause ")) { op = ActionOpCode::PauseAnim; prefix_len = 6; }
            else if (StartsWithIgnoreCase(line, "stop ")) { op = ActionOpCode::StopAnim; prefix_len = 5; }
            const std::string target = TrimCopy(std::string_view(line).substr(prefix_len));
            auto it = prog.anim_to_index.find(ToLowerAscii(target));
            if (it == prog.anim_to_index.end()) {
                it = prog.anim_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(target, "Animation")));
            }
            if (it == prog.anim_to_index.end()) {
                diags.push_back({cur_line, sec_name, "Unknown animation target: " + target});
                return false;
            }
            out_action.code.push_back({op, static_cast<uint16_t>(it->second), 0, -1});
        } else if (StartsWithIgnoreCase(line, "transition ")) {
            const std::string target = TrimCopy(std::string_view(line).substr(11));
            auto it = prog.transition_to_index.find(ToLowerAscii(target));
            if (it == prog.transition_to_index.end()) {
                it = prog.transition_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(target, "Transition")));
            }
            if (it == prog.transition_to_index.end()) {
                diags.push_back({cur_line, sec_name, "Unknown transition target: " + target});
                return false;
            }
            out_action.code.push_back({ActionOpCode::RunTransition, static_cast<uint16_t>(it->second), 0, -1});
        } else if (StartsWithIgnoreCase(line, "simulate ")) {
            const std::string target = TrimCopy(std::string_view(line).substr(9));
            auto it = prog.physics_profile_to_index.find(ToLowerAscii(target));
            if (it == prog.physics_profile_to_index.end()) {
                it = prog.physics_profile_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(target, "PhysicsProfile")));
            }
            if (it == prog.physics_profile_to_index.end()) {
                diags.push_back({cur_line, sec_name, "Unknown physics profile target: " + target});
                return false;
            }
            out_action.code.push_back({ActionOpCode::SimulatePhysics, static_cast<uint16_t>(it->second), 0, -1});
        } else if (StartsWithIgnoreCase(line, "stamp ")) {
            const std::string rest = TrimCopy(std::string_view(line).substr(6));
            size_t sp_pos = 0;
            while (sp_pos < rest.size() && !std::isspace(static_cast<unsigned char>(rest[sp_pos]))) ++sp_pos;
            const std::string target = rest.substr(0, sp_pos);
            const std::string args_str = (sp_pos < rest.size()) ? TrimCopy(std::string_view(rest).substr(sp_pos)) : std::string{};
            auto it = prog.stamp_buffer_to_index.find(ToLowerAscii(target));
            if (it == prog.stamp_buffer_to_index.end()) {
                it = prog.stamp_buffer_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(target, "StampBuffer")));
            }
            if (it == prog.stamp_buffer_to_index.end()) {
                diags.push_back({cur_line, sec_name, "Unknown stamp buffer target: " + target});
                return false;
            }
            const auto comps = SplitTopLevelCommas(args_str);
            if (comps.size() < 3 || comps.size() > 4) {
                diags.push_back({cur_line, sec_name, "stamp expects 3 or 4 expressions: stamp <Buffer> x, y, z[, w]"});
                return false;
            }
            const uint16_t first_eidx = static_cast<uint16_t>(out_action.exprs.size());
            for (const auto& cexpr : comps) {
                CompiledExpression ce;
                std::string err;
                if (!CompileExpression(cexpr, var_lookup, local_lookup, ce, err, interact_lookup, anim_lookup)) {
                    diags.push_back({cur_line, sec_name, "stamp expr error: " + err});
                    return false;
                }
                out_action.exprs.push_back(std::move(ce));
            }
            out_action.code.push_back({
                ActionOpCode::Stamp,
                static_cast<uint16_t>(it->second),
                first_eidx,
                static_cast<int32_t>(comps.size()),
            });
        } else if (StartsWithIgnoreCase(line, "clear_stamps ")) {
            const std::string target = TrimCopy(std::string_view(line).substr(13));
            uint16_t bidx = 0xFFFFu;
            if (!EqualsIgnoreCase(target, "all") && target != "*") {
                auto it = prog.stamp_buffer_to_index.find(ToLowerAscii(target));
                if (it == prog.stamp_buffer_to_index.end()) {
                    it = prog.stamp_buffer_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(target, "StampBuffer")));
                }
                if (it == prog.stamp_buffer_to_index.end()) {
                    diags.push_back({cur_line, sec_name, "Unknown stamp buffer in clear_stamps: " + target});
                    return false;
                }
                bidx = static_cast<uint16_t>(it->second);
            }
            out_action.code.push_back({ActionOpCode::ClearStamps, bidx, 0, -1});
        } else if (StartsWithIgnoreCase(line, "reset_spring ")) {
            const std::string target = TrimCopy(std::string_view(line).substr(13));
            uint16_t sidx = 0xFFFFu;
            if (!EqualsIgnoreCase(target, "all") && target != "*") {
                auto it = prog.spring_to_index.find(ToLowerAscii(target));
                if (it == prog.spring_to_index.end()) {
                    it = prog.spring_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(target, "Spring")));
                }
                if (it == prog.spring_to_index.end()) {
                    diags.push_back({cur_line, sec_name, "Unknown spring in reset_spring: " + target});
                    return false;
                }
                sidx = static_cast<uint16_t>(it->second);
            }
            out_action.code.push_back({ActionOpCode::ResetSpring, sidx, 0, -1});
        } else if (line[0] == '$') {
            const size_t eq = line.find('=');
            if (eq == std::string::npos) {
                diags.push_back({cur_line, sec_name, "Expected '$var = expr'"});
                return false;
            }
            const std::string vname = TrimCopy(std::string_view(line).substr(0, eq));
            const std::string rhs = TrimCopy(std::string_view(line).substr(eq + 1));
            const int vidx = prog.FindVar(vname);
            if (vidx < 0) {
                diags.push_back({cur_line, sec_name, "Undeclared variable in assignment: " + vname});
                return false;
            }
            if (prog.parameters[vidx].is_derived) {
                diags.push_back({cur_line, sec_name, "Cannot assign to derived readonly variable: " + vname});
                return false;
            }
            CompiledExpression ce;
            std::string err;
            if (!CompileExpression(rhs, var_lookup, local_lookup, ce, err, interact_lookup, anim_lookup)) {
                diags.push_back({cur_line, sec_name, "Assignment expr error: " + err});
                return false;
            }
            const uint16_t eidx = static_cast<uint16_t>(out_action.exprs.size());
            out_action.exprs.push_back(std::move(ce));
            out_action.code.push_back({ActionOpCode::AssignVar, static_cast<uint16_t>(vidx), eidx, -1});
        } else {
            diags.push_back({cur_line, sec_name, "Unsupported action statement: " + line});
            return false;
        }
    }

    if (!if_stack.empty()) {
        diags.push_back({base_line, sec_name, "Unclosed 'if' block (missing endif)"});
        return false;
    }
    return true;
}

bool ValidateActionCallAcyclic(const ModProgram& prog, std::vector<IniDiagnostic>& diags) {
    // 0 = unvisited, 1 = visiting, 2 = done
    std::vector<uint8_t> color(prog.actions.size(), 0);
    std::function<bool(size_t)> dfs = [&](size_t u) -> bool {
        color[u] = 1;
        for (const auto& ins : prog.actions[u].code) {
            if (ins.op == ActionOpCode::CallAction) {
                const size_t v = ins.target_idx;
                if (v < prog.actions.size()) {
                    if (color[v] == 1) {
                        diags.push_back({0, prog.actions[u].section_id,
                                         "Cyclic action call detected involving " + prog.actions[v].section_id});
                        return false;
                    }
                    if (color[v] == 0 && !dfs(v)) return false;
                }
            }
        }
        color[u] = 2;
        return true;
    };
    for (size_t i = 0; i < prog.actions.size(); ++i) {
        if (color[i] == 0 && !dfs(i)) return false;
    }
    return true;
}

bool TopoSortDerivedParameters(ModProgram& prog) {
    std::vector<uint8_t> color(prog.parameters.size(), 0);
    prog.derived_eval_order.clear();
    std::function<bool(int)> dfs = [&](int u) -> bool {
        color[u] = 1;
        const auto& p = prog.parameters[u];
        if (p.is_derived) {
            for (uint16_t dep : p.derived_expr.referenced_vars) {
                if (dep < prog.parameters.size() && prog.parameters[dep].is_derived) {
                    if (color[dep] == 1) {
                        prog.diagnostics.push_back({0, p.section_id,
                                                    "Cyclic derived parameter dependency on " + p.variable});
                        return false;
                    }
                    if (color[dep] == 0 && !dfs(static_cast<int>(dep))) return false;
                }
            }
            prog.derived_eval_order.push_back(u);
        }
        color[u] = 2;
        return true;
    };
    for (int i = 0; i < static_cast<int>(prog.parameters.size()); ++i) {
        if (prog.parameters[i].is_derived && color[i] == 0) {
            if (!dfs(i)) return false;
        }
    }
    return true;
}

bool RegisterParameter(ModProgram& prog, ParameterDecl decl, int line) {
    if (decl.variable.empty() || decl.variable[0] != '$') {
        prog.diagnostics.push_back({line, decl.section_id, "Parameter variable must start with '$'"});
        return false;
    }
    const std::string key = ToLowerAscii(decl.variable);
    if (prog.var_to_index.count(key) > 0) {
        prog.diagnostics.push_back({line, decl.section_id, "Duplicate parameter variable: " + decl.variable});
        return false;
    }
    const int idx = static_cast<int>(prog.parameters.size());
    prog.var_to_index[key] = idx;
    prog.parameters.push_back(std::move(decl));
    return true;
}

bool ParseSemverTriplet(std::string_view raw, int& maj, int& min, int& pat) {
    maj = min = pat = 0;
    std::string s = TrimCopy(raw);
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.erase(s.begin());
    const size_t dash = s.find('-');
    if (dash != std::string::npos) s.resize(dash);
    const auto parts = SplitTrimmed(s, '.');
    if (parts.empty()) return false;
    if (!TryParseInt(parts[0], maj) || maj < 0) return false;
    if (parts.size() >= 2 && (!TryParseInt(parts[1], min) || min < 0)) return false;
    if (parts.size() >= 3 && (!TryParseInt(parts[2], pat) || pat < 0)) return false;
    return true;
}

int CompareSemver(std::string_view a, std::string_view b) {
    int a1 = 0, a2 = 0, a3 = 0;
    int b1 = 0, b2 = 0, b3 = 0;
    if (!ParseSemverTriplet(a, a1, a2, a3) || !ParseSemverTriplet(b, b1, b2, b3)) return 0;
    if (a1 != b1) return (a1 < b1) ? -1 : 1;
    if (a2 != b2) return (a2 < b2) ? -1 : 1;
    if (a3 != b3) return (a3 < b3) ? -1 : 1;
    return 0;
}

bool IsKnownSectionName(std::string_view name) {
    return EqualsIgnoreCase(name, "Mod") ||
           EqualsIgnoreCase(name, "Constants") ||
           StartsWithIgnoreCase(name, "Target") ||
           StartsWithIgnoreCase(name, "Parameter") ||
           StartsWithIgnoreCase(name, "ToggleGroup") ||
           StartsWithIgnoreCase(name, "Morph") ||
           StartsWithIgnoreCase(name, "PhysicsProfile") ||
           StartsWithIgnoreCase(name, "Physics") ||
           StartsWithIgnoreCase(name, "Interact") ||
           StartsWithIgnoreCase(name, "Spring") ||
           StartsWithIgnoreCase(name, "StampBuffer") ||
           StartsWithIgnoreCase(name, "MPC") ||
           StartsWithIgnoreCase(name, "MaterialOverride") ||
           StartsWithIgnoreCase(name, "AnimVar") ||
           StartsWithIgnoreCase(name, "Attach") ||
           StartsWithIgnoreCase(name, "Section") ||
           StartsWithIgnoreCase(name, "Animation") ||
           StartsWithIgnoreCase(name, "Transition") ||
           StartsWithIgnoreCase(name, "Action") ||
           StartsWithIgnoreCase(name, "Key") ||
           StartsWithIgnoreCase(name, "Event") ||
           StartsWithIgnoreCase(name, "Rule") ||
           StartsWithIgnoreCase(name, "UIWidget") ||
           StartsWithIgnoreCase(name, "UI");
}

void CollectLocalizedAlts(const IniSection& sec, std::string_view base_key, LocalizedAlts& out_alts) {
    const std::string pref = ToLowerAscii(base_key) + ".";
    for (const auto& e : sec.entries) {
        if (e.key.size() <= pref.size()) continue;
        if (!StartsWithIgnoreCase(e.key, pref)) continue;
        const std::string_view suffix = std::string_view(e.key).substr(pref.size());
        if (suffix.find('.') != std::string_view::npos) continue;
        const std::string val = e.multiline.empty() ? e.value : JoinMultiline(e, '\n');
        if (!val.empty()) {
            out_alts.Set(suffix, val);
        }
    }
}

} // namespace

bool CompileModProgramFromIni(
    const IniDocument& doc,
    std::string_view mod_dir,
    ModProgram& out_program,
    const GameProfileConfig* game_profile) {
    out_program = ModProgram{};
    out_program.mod_dir = std::string(mod_dir);
    out_program.source_path = doc.source_path;
    out_program.diagnostics = doc.diagnostics;
    if (!doc.diagnostics.empty()) return false;

    // Pass 1: [Mod] header
    const IniSection* mod_sec = doc.FindSection("Mod");
    if (!mod_sec) {
        out_program.diagnostics.push_back({0, "", "Missing required [Mod] section"});
        return false;
    }
    out_program.format_version = mod_sec->GetInt("format", 1);
    if (out_program.format_version < 1 || out_program.format_version > 1) {
        out_program.diagnostics.push_back({
            mod_sec->line, "Mod",
            "Unsupported [Mod] format=" + std::to_string(out_program.format_version) + " (supported: 1)"});
        return false;
    }
    out_program.mod_id = mod_sec->GetString("id");
    if (out_program.mod_id.empty()) {
        out_program.diagnostics.push_back({mod_sec->line, "Mod", "[Mod] missing required 'id='"});
        return false;
    }
    out_program.display_name = mod_sec->GetString("name", out_program.mod_id);
    CollectLocalizedAlts(*mod_sec, "name", out_program.display_name_i18n);
    out_program.author = mod_sec->GetString("author");
    out_program.version = mod_sec->GetString("version", "1.0.0");
    out_program.sync_channel = ToLowerAscii(mod_sec->GetString("sync"));
    if (out_program.sync_channel.empty() && !TrimCopy(mod_sec->GetString("sync_channel")).empty()) {
        out_program.diagnostics.push_back(
            {mod_sec->line, mod_sec->name, "Use 'sync=' instead of 'sync_channel=' in [Mod]"});
        return false;
    }
    out_program.mod_icon = mod_sec->GetString("icon", "clothes");
    out_program.interact_enabled_default = mod_sec->GetBool(
        "interact_enabled", mod_sec->GetBool("interact_default", true));
    out_program.priority = mod_sec->GetInt("priority", 0);
    out_program.min_spf_version = TrimCopy(mod_sec->GetString("min_spf_version"));
    if (!out_program.min_spf_version.empty()) {
        int vm = 0, vn = 0, vp = 0;
        if (!ParseSemverTriplet(out_program.min_spf_version, vm, vn, vp)) {
            out_program.warnings.push_back({
                mod_sec->line, "Mod",
                "Invalid min_spf_version='" + out_program.min_spf_version + "' (expected major.minor.patch)"});
        } else if (CompareSemver(kSpfProtocolVersion, out_program.min_spf_version) < 0) {
            out_program.diagnostics.push_back({
                mod_sec->line, "Mod",
                "Mod requires SPF >= " + out_program.min_spf_version + " (current " + kSpfProtocolVersion + ")"});
            return false;
        }
    }
    for (const auto& req : SplitTrimmed(mod_sec->GetString("requires"), ',')) {
        if (!req.empty()) out_program.requires_mods.push_back(req);
    }
    for (const auto& conf : SplitTrimmed(mod_sec->GetString("conflicts"), ',')) {
        if (!conf.empty()) out_program.conflicts_mods.push_back(conf);
    }
    const std::string scope_str = ToLowerAscii(TrimCopy(mod_sec->GetString("instance_scope", "shared")));
    if (scope_str == "per_role" || scope_str == "role") {
        out_program.instance_scope = InstanceScope::PerRole;
    } else if (scope_str == "per_instance" || scope_str == "instance") {
        out_program.instance_scope = InstanceScope::PerInstance;
    } else {
        if (!scope_str.empty() && scope_str != "shared") {
            out_program.warnings.push_back({
                mod_sec->line, "Mod",
                "Unknown instance_scope='" + scope_str + "'; defaulting to 'shared'"});
        }
        out_program.instance_scope = InstanceScope::Shared;
    }
    const std::string kind_str = ToLowerAscii(mod_sec->GetString("type", "mod"));
    if (kind_str == "logic" || kind_str == "effect") {
        out_program.kind = ModKind::LogicMod;
        if (kind_str == "effect" && !mod_sec->FindFirst("icon")) {
            out_program.mod_icon = "fx";
        }
    } else if (kind_str == "ui_shell" || kind_str == "ui" || kind_str == "shell") {
        out_program.kind = ModKind::UiShellMod;
    } else {
        out_program.kind = ModKind::CharacterMod;
    }

    // Warn on unrecognized section names early (non-fatal so forward-compatible extensions still load).
    for (const auto& sec : doc.sections) {
        if (!IsKnownSectionName(sec.name)) {
            out_program.warnings.push_back({
                sec.line, sec.name,
                "Unrecognized section prefix [" + sec.name + "]; section will be ignored"});
        }
    }

    // Pass 2a: Register explicit [Target*], [Constants], and [Parameter*] first so
    //          [ToggleGroup*]/[Morph*]/[Spring*] can appear in any order relative to [Parameter*]!
    for (const auto& sec : doc.sections) {
        if (StartsWithIgnoreCase(sec.name, "Target")) {
            if (!sec.FindFirst("meshes")) {
                if (const auto* typo = sec.FindFirst("mesh")) {
                    out_program.warnings.push_back({
                        typo->line, sec.name,
                        "Unknown key 'mesh=' in [Target*]; did you mean 'meshes='?"});
                }
            }
            if (const auto* e = sec.FindFirst("meshes")) {
                const std::string joined = JoinMultiline(*e, ',');
                for (const auto& raw : SplitTrimmed(joined, ',')) {
                    std::string norm = NormalizeUePath(raw);
                    if (!norm.empty()) out_program.target_mesh_paths.push_back(std::move(norm));
                }
            }
            if (const auto* e = sec.FindFirst("mesh_names")) {
                for (const auto& raw : SplitTrimmed(JoinMultiline(*e, ','), ',')) {
                    if (!raw.empty()) out_program.target_mesh_names.push_back(raw);
                }
            }
        } else if (EqualsIgnoreCase(sec.name, "Constants")) {
            for (const auto& e : sec.entries) {
                std::string k = TrimCopy(e.key);
                bool persist = false;
                if (StartsWithIgnoreCase(k, "persist ")) {
                    persist = true;
                    k = TrimCopy(std::string_view(k).substr(8));
                }
                ParameterDecl p;
                p.section_id = sec.name;
                p.variable = k;
                p.type = ParamType::Float;
                p.persist = persist;
                TryParseDouble(e.value, p.default_value);
                RegisterParameter(out_program, std::move(p), e.line);
            }
        } else if (StartsWithIgnoreCase(sec.name, "Parameter")) {
            ParameterDecl p;
            p.section_id = sec.name;
            p.variable = sec.GetString("variable");
            const std::string t = ToLowerAscii(sec.GetString("type", "float"));
            if (t == "int") p.type = ParamType::Int;
            else if (t == "bool") p.type = ParamType::Bool;
            else p.type = ParamType::Float;
            p.default_value = sec.GetDouble("default", 0.0);
            if (sec.FindFirst("min")) { p.has_min = true; p.min_value = sec.GetDouble("min", 0.0); }
            if (sec.FindFirst("max")) { p.has_max = true; p.max_value = sec.GetDouble("max", 1.0); }
            if (sec.FindFirst("ui.min")) { p.has_ui_min = true; p.ui_min = sec.GetDouble("ui.min", p.min_value); }
            if (sec.FindFirst("ui.max")) { p.has_ui_max = true; p.ui_max = sec.GetDouble("ui.max", p.max_value); }
            const std::string ut = ToLowerAscii(sec.GetString("ui.type", "auto"));
            if (ut == "slider") p.ui_type = UiWidgetType::Slider;
            else if (ut == "number") p.ui_type = UiWidgetType::Number;
            else if (ut == "checkbox") p.ui_type = UiWidgetType::Checkbox;
            p.is_public = sec.GetBool("public", false);
            p.persist = sec.GetBool("persist", false);
            p.reload = EqualsIgnoreCase(sec.GetString("reload", "preserve"), "reset")
                           ? ReloadPolicy::Reset
                           : ReloadPolicy::Preserve;
            p.is_derived = (sec.FindFirst("value") != nullptr);
            p.label = sec.GetString("label", p.variable);
            CollectLocalizedAlts(sec, "label", p.label_i18n);
            p.description = sec.GetString("description");
            CollectLocalizedAlts(sec, "description", p.description_i18n);
            p.icon = sec.GetString("icon", "morph");
            RegisterParameter(out_program, std::move(p), sec.line);
        }
    }

    // Pass 2b: Register desugared variables ([ToggleGroup*], [Morph*], [Spring*]),
    //          plus named profiles, interacts, animations, transitions, and action stubs.
    std::unordered_map<std::string, size_t> morph_sec_to_idx;
    std::unordered_map<std::string, size_t> spring_sec_to_idx;
    for (const auto& sec : doc.sections) {
        if (StartsWithIgnoreCase(sec.name, "ToggleGroup")) {
            ToggleGroupDecl g;
            g.section_id = sec.name;
            g.group_id = sec.GetString("id", SlugifyVarName(StripPrefixIgnoreCase(sec.name, "ToggleGroup")));
            g.label = sec.GetString("label", g.group_id);
            CollectLocalizedAlts(sec, "label", g.label_i18n);
            g.icon = sec.GetString("icon", "clothes");
            g.ui_style = ParseToggleUiStyle(sec.GetString("ui.style", "auto"));
            g.hotkey = ParseKeyBinding(sec.GetString("key", "None"), sec.GetString("modifier", "None"));
            g.default_state = sec.GetInt("default", 0);

            for (const auto& s : SplitTrimmed(sec.GetString("managed"), ',')) {
                int idx = -1;
                if (TryParseInt(s, idx) && idx >= 0) g.managed_sections.push_back(idx);
            }

            // Collect state.N.* definitions (strictly bounded to [0, 63] to prevent OOM / INT_MAX overflow!)
            constexpr int kMaxToggleStates = 64;
            int max_state_idx = -1;
            bool state_idx_bad = false;
            for (const auto& e : sec.entries) {
                if (StartsWithIgnoreCase(e.key, "state.")) {
                    const size_t dot2 = e.key.find('.', 6);
                    if (dot2 != std::string::npos) {
                        int sidx = -1;
                        if (TryParseInt(std::string_view(e.key).substr(6, dot2 - 6), sidx)) {
                            if (sidx < 0 || sidx >= kMaxToggleStates) {
                                out_program.diagnostics.push_back({
                                    e.line, sec.name,
                                    "ToggleGroup state index out of range [0..63]: " + e.key});
                                state_idx_bad = true;
                            } else {
                                max_state_idx = std::max(max_state_idx, sidx);
                            }
                        }
                    }
                }
            }
            if (state_idx_bad) continue;
            if (max_state_idx < 0) max_state_idx = 1; // Minimum 2 states fallback
            g.states.resize(static_cast<size_t>(max_state_idx + 1));
            for (int si = 0; si <= max_state_idx; ++si) {
                auto& st = g.states[static_cast<size_t>(si)];
                const std::string pref = "state." + std::to_string(si) + ".";
                st.label = sec.GetString(pref + "label", "State " + std::to_string(si));
                CollectLocalizedAlts(sec, pref + "label", st.label_i18n);
                for (const auto& tok : SplitTrimmed(sec.GetString(pref + "hide"), ',')) {
                    int idx = -1;
                    if (TryParseInt(tok, idx) && idx >= 0) st.hide_sections.push_back(idx);
                }
                // Optional: slot:/Game/.../MI_xxx, ...
                for (const auto& tok : SplitTrimmed(sec.GetString(pref + "material"), ',')) {
                    const size_t colon = tok.find(':');
                    if (colon != std::string::npos) {
                        int slot = 0;
                        const std::string mat_p = NormalizeUePath(TrimCopy(std::string_view(tok).substr(colon + 1)));
                        if (TryParseInt(std::string_view(tok).substr(0, colon), slot) && slot >= 0 && !mat_p.empty()) {
                            st.mat_assets.push_back({slot, mat_p});
                        }
                    }
                }
                // Optional: slot:ParamName=/Game/.../T_xxx, ...
                for (const auto& tok : SplitTrimmed(sec.GetString(pref + "texture"), ',')) {
                    const size_t colon = tok.find(':');
                    const size_t eq = tok.find('=');
                    if (colon != std::string::npos && eq != std::string::npos && colon < eq) {
                        int slot = 0;
                        const std::string pname = TrimCopy(std::string_view(tok).substr(colon + 1, eq - colon - 1));
                        const std::string tex_p = NormalizeUePath(TrimCopy(std::string_view(tok).substr(eq + 1)));
                        if (TryParseInt(std::string_view(tok).substr(0, colon), slot) && slot >= 0 &&
                            !pname.empty() && !tex_p.empty()) {
                            st.mat_textures.push_back({slot, pname, tex_p});
                        }
                    }
                }
                // Optional: slot:Param=val, ...
                for (const auto& tok : SplitTrimmed(sec.GetString(pref + "mat_scalar"), ',')) {
                    const size_t colon = tok.find(':');
                    const size_t eq = tok.find('=');
                    if (colon != std::string::npos && eq != std::string::npos && colon < eq) {
                        int slot = 0;
                        double val = 0.0;
                        if (TryParseInt(std::string_view(tok).substr(0, colon), slot) &&
                            TryParseDouble(std::string_view(tok).substr(eq + 1), val)) {
                            st.mat_scalars.push_back({
                                slot, TrimCopy(std::string_view(tok).substr(colon + 1, eq - colon - 1)), val});
                        }
                    }
                }
                // Optional: slot:opacity[:translucent|masked], ...
                for (const auto& tok : SplitTrimmed(sec.GetString(pref + "opacity"), ',')) {
                    const size_t c1 = tok.find(':');
                    if (c1 == std::string::npos) continue;
                    int slot = 0;
                    if (!TryParseInt(std::string_view(tok).substr(0, c1), slot) || slot < 0) continue;
                    const size_t c2 = tok.find(':', c1 + 1);
                    const std::string_view val_sv = (c2 == std::string::npos)
                        ? std::string_view(tok).substr(c1 + 1)
                        : std::string_view(tok).substr(c1 + 1, c2 - c1 - 1);
                    double op_v = 1.0;
                    if (!TryParseDouble(val_sv, op_v)) continue;
                    MaterialOpacityOverrideItem item;
                    item.slot_index = slot;
                    item.opacity = static_cast<float>(std::clamp(op_v, 0.0, 1.0));
                    item.translucent_mode = true;
                    item.opacity_param_name.clear(); // Resolve dynamically from game_profile.ini / UE reflection
                    if (c2 != std::string::npos) {
                        const std::string mode_s = ToLowerAscii(TrimCopy(std::string_view(tok).substr(c2 + 1)));
                        if (mode_s == "masked" || mode_s == "inplace" || mode_s == "in_place") {
                            item.translucent_mode = false;
                        }
                    }
                    st.mat_opacities.push_back(std::move(item));
                }
                for (const auto& tok : SplitTrimmed(sec.GetString(pref + "morph"), ',')) {
                    const size_t eq = tok.find('=');
                    double val = 0.0;
                    if (eq != std::string::npos && TryParseDouble(std::string_view(tok).substr(eq + 1), val)) {
                        st.morph_links.push_back({TrimCopy(std::string_view(tok).substr(0, eq)), val});
                    }
                }
                for (const auto& tok : SplitTrimmed(sec.GetString(pref + "physics"), ',')) {
                    const size_t eq = tok.find('=');
                    if (eq != std::string::npos) {
                        const std::string rhs = ToLowerAscii(TrimCopy(std::string_view(tok).substr(eq + 1)));
                        st.physics_links.push_back({
                            TrimCopy(std::string_view(tok).substr(0, eq)), (rhs == "true" || rhs == "1")});
                    }
                }
                for (const auto& tok : SplitTrimmed(sec.GetString(pref + "attach"), ',')) {
                    const size_t eq = tok.find('=');
                    if (eq != std::string::npos) {
                        const std::string rhs = ToLowerAscii(TrimCopy(std::string_view(tok).substr(eq + 1)));
                        st.attach_links.push_back({
                            TrimCopy(std::string_view(tok).substr(0, eq)), (rhs == "true" || rhs == "1")});
                    }
                }
            }

            // Desugar ToggleGroup into a standard public persistent Int parameter!
            const std::string var_name = sec.GetString("variable", "$group_" + SlugifyVarName(g.group_id));
            int pidx = out_program.FindVar(var_name);
            if (pidx < 0) {
                ParameterDecl p;
                p.section_id = sec.name;
                p.variable = var_name;
                p.type = ParamType::Int;
                p.default_value = static_cast<double>(std::clamp(g.default_state, 0, max_state_idx));
                p.has_min = true;
                p.min_value = 0.0;
                p.has_max = true;
                p.max_value = static_cast<double>(max_state_idx);
                p.is_public = true;
                p.persist = true;
                p.label = g.label;
                p.label_i18n = g.label_i18n;
                p.icon = g.icon;
                pidx = static_cast<int>(out_program.parameters.size());
                if (!RegisterParameter(out_program, std::move(p), sec.line)) continue;
            }
            g.param_index = pidx;

            const int gidx = static_cast<int>(out_program.toggle_groups.size());
            out_program.group_to_index[ToLowerAscii(g.group_id)] = gidx;
            out_program.toggle_groups.push_back(std::move(g));

            // Always create cycle hotkey binding (even when key=None) so user can bind/record via Panel or state.ini!
            {
                KeyBindingDecl kb;
                kb.section_id = "group:" + out_program.toggle_groups.back().group_id;
                kb.binding = out_program.toggle_groups.back().hotkey;
                kb.trigger = KeyTriggerType::Cycle;
                kb.param_index = pidx;
                kb.toggle_group_index = gidx;
                for (int si = 0; si <= max_state_idx; ++si) kb.cycle_values.push_back(static_cast<double>(si));
                out_program.key_bindings.push_back(std::move(kb));
            }
        } else if (StartsWithIgnoreCase(sec.name, "Morph")) {
            if (!sec.FindFirst("channel")) {
                if (const auto* typo = sec.FindFirst("morph")) {
                    out_program.warnings.push_back({
                        typo->line, sec.name,
                        "Unknown key 'morph=' in [Morph*]; did you mean 'channel='?"});
                }
            }
            MorphBindingDecl m;
            m.section_id = sec.name;
            m.channel = sec.GetString("channel", StripPrefixIgnoreCase(sec.name, "Morph"));
            m.label = sec.GetString("label", m.channel);
            CollectLocalizedAlts(sec, "label", m.label_i18n);
            m.icon = sec.GetString("icon", "morph");
            if (const auto* ce = sec.FindFirst("component")) {
                if (!TryParseMeshComponentTarget(ce->value, m.target_component)) {
                    out_program.diagnostics.push_back({
                        ce->line, sec.name,
                        "Invalid component target '" + ce->value + "' in [Morph*] (expected body, face, head, or hair)"});
                    continue;
                }
            }
            const bool has_direct_value = (sec.FindFirst("value") != nullptr);
            if (!has_direct_value || sec.FindFirst("variable") != nullptr) {
                const std::string slug = SlugifyVarName(m.channel);
                const std::string default_var =
                    StartsWithIgnoreCase(slug, "morph_") ? ("$" + slug) : ("$morph_" + slug);
                const std::string var_name = sec.GetString("variable", default_var);
                int pidx = out_program.FindVar(var_name);
                if (pidx < 0) {
                    ParameterDecl p;
                    p.section_id = sec.name;
                    p.variable = var_name;
                    p.type = ParamType::Float;
                    p.default_value = sec.GetDouble("default", 0.0);
                    p.has_min = true;
                    p.min_value = sec.GetDouble("min", 0.0);
                    p.has_max = true;
                    p.max_value = sec.GetDouble("max", 1.0);
                    p.is_public = true;
                    p.persist = true;
                    p.label = m.label;
                    p.label_i18n = m.label_i18n;
                    p.icon = m.icon;
                    p.ui_type = UiWidgetType::Slider;
                    pidx = static_cast<int>(out_program.parameters.size());
                    if (!RegisterParameter(out_program, std::move(p), sec.line)) continue;
                }
                m.param_index = pidx;
            }
            const std::string low_sec = ToLowerAscii(sec.name);
            if (morph_sec_to_idx.count(low_sec) > 0) {
                out_program.diagnostics.push_back({sec.line, sec.name, "Duplicate section name: [" + sec.name + "]"});
                continue;
            }
            morph_sec_to_idx[low_sec] = out_program.morph_bindings.size();
            out_program.morph_bindings.push_back(std::move(m));
        } else if (StartsWithIgnoreCase(sec.name, "PhysicsProfile")) {
            const std::string low_sec = ToLowerAscii(sec.name);
            if (out_program.physics_profile_to_index.count(low_sec) > 0) {
                out_program.diagnostics.push_back({sec.line, sec.name, "Duplicate section name: [" + sec.name + "]"});
                continue;
            }
            PhysicsProfileDecl pp;
            pp.section_id = sec.name;
            pp.id = StripPrefixIgnoreCase(sec.name, "PhysicsProfile");
            pp.backend = ParsePhysicsBackendKind(sec.GetString("backend", "kawaii"));
            pp.override_alpha = sec.GetBool("override_alpha", false);
            pp.chain = sec.GetBool("chain", false);
            pp.chain_depth = sec.GetInt("chain_depth", 0);
            pp.reset_on_teleport = sec.GetBool("reset_on_teleport", true);
            const int pidx = static_cast<int>(out_program.physics_profiles.size());
            out_program.physics_profile_to_index[ToLowerAscii(pp.id)] = pidx;
            out_program.physics_profile_to_index[low_sec] = pidx;
            out_program.physics_profiles.push_back(std::move(pp));
        } else if (StartsWithIgnoreCase(sec.name, "Interact")) {
            const std::string low_sec = ToLowerAscii(sec.name);
            if (out_program.interact_to_index.count(low_sec) > 0) {
                out_program.diagnostics.push_back({sec.line, sec.name, "Duplicate section name: [" + sec.name + "]"});
                continue;
            }
            InteractDecl idc;
            idc.section_id = sec.name;
            idc.id = StripPrefixIgnoreCase(sec.name, "Interact");
            idc.scope = EqualsIgnoreCase(sec.GetString("scope", "mod"), "global") ? RuleScope::Global : RuleScope::Mod;
            idc.bone = sec.GetString("bone");
            idc.bone_b = sec.GetString("bone_b");
            const auto off_nums = SplitTrimmed(sec.GetString("offset"), ',');
            if (off_nums.size() >= 1) { double v = 0.0; if (TryParseDouble(off_nums[0], v)) idc.offset.x = static_cast<float>(v); }
            if (off_nums.size() >= 2) { double v = 0.0; if (TryParseDouble(off_nums[1], v)) idc.offset.y = static_cast<float>(v); }
            if (off_nums.size() >= 3) { double v = 0.0; if (TryParseDouble(off_nums[2], v)) idc.offset.z = static_cast<float>(v); }
            idc.radius = static_cast<float>(sec.GetDouble("radius", 6.0));
            idc.button = ToLowerAscii(sec.GetString("button", "left"));
            idc.require_cursor = sec.GetBool("require_cursor", true);
            idc.capture = ToLowerAscii(sec.GetString("capture", "drag"));
            idc.drag_space = ToLowerAscii(sec.GetString("drag_space", "actor"));
            idc.max_distance = static_cast<float>(sec.GetDouble("max_distance", 8.0));
            idc.spring_stiffness = sec.GetDouble("spring_stiffness", 220.0);
            idc.spring_damping = sec.GetDouble("spring_damping", 8.0);
            idc.stroke_decay = sec.GetDouble("stroke_decay", 1.0);
            idc.priority = sec.GetInt("priority", 10);
            const int iidx = static_cast<int>(out_program.interacts.size());
            out_program.interact_to_index[ToLowerAscii(idc.id)] = iidx;
            out_program.interact_to_index[ToLowerAscii(idc.section_id)] = iidx;
            out_program.interacts.push_back(std::move(idc));
            out_program.uses_pointer_or_interact = true;
        } else if (StartsWithIgnoreCase(sec.name, "Spring")) {
            const std::string low_sec = ToLowerAscii(sec.name);
            if (spring_sec_to_idx.count(low_sec) > 0) {
                out_program.diagnostics.push_back({sec.line, sec.name, "Duplicate section name: [" + sec.name + "]"});
                continue;
            }
            SpringDecl sp;
            sp.section_id = sec.name;
            sp.stiffness = sec.GetDouble("stiffness", 120.0);
            sp.damping = sec.GetDouble("damping", 14.0);
            sp.initial = sec.GetDouble("initial", 0.0);
            if (sec.FindFirst("min")) { sp.has_min = true; sp.min_value = sec.GetDouble("min", 0.0); }
            if (sec.FindFirst("max")) { sp.has_max = true; sp.max_value = sec.GetDouble("max", 1.0); }
            const std::string var_name = sec.GetString("variable", "$spring_" + SlugifyVarName(StripPrefixIgnoreCase(sec.name, "Spring")));
            int pidx = out_program.FindVar(var_name);
            if (pidx < 0) {
                ParameterDecl p;
                p.section_id = sec.name;
                p.variable = var_name;
                p.type = ParamType::Float;
                p.default_value = sp.initial;
                p.has_min = sp.has_min;
                p.min_value = sp.min_value;
                p.has_max = sp.has_max;
                p.max_value = sp.max_value;
                p.is_public = sec.GetBool("public", false);
                p.persist = false;
                p.label = sec.GetString("label", var_name);
                CollectLocalizedAlts(sec, "label", p.label_i18n);
                p.icon = sec.GetString("icon", "morph");
                pidx = static_cast<int>(out_program.parameters.size());
                if (!RegisterParameter(out_program, std::move(p), sec.line)) continue;
            }
            sp.param_index = pidx;
            const int sidx = static_cast<int>(out_program.springs.size());
            spring_sec_to_idx[ToLowerAscii(sec.name)] = static_cast<size_t>(sidx);
            out_program.spring_to_index[ToLowerAscii(sec.name)] = sidx;
            out_program.spring_to_index[ToLowerAscii(StripPrefixIgnoreCase(sec.name, "Spring"))] = sidx;
            out_program.spring_to_index[ToLowerAscii(var_name)] = sidx;
            out_program.springs.push_back(std::move(sp));
        } else if (StartsWithIgnoreCase(sec.name, "StampBuffer")) {
            const std::string low_sec = ToLowerAscii(sec.name);
            if (out_program.stamp_buffer_to_index.count(low_sec) > 0) {
                out_program.diagnostics.push_back({sec.line, sec.name, "Duplicate section name: [" + sec.name + "]"});
                continue;
            }
            StampBufferDecl sb;
            sb.section_id = sec.name;
            sb.id = StripPrefixIgnoreCase(sec.name, "StampBuffer");
            if (sb.id.empty()) sb.id = sec.name;
            sb.capacity = std::clamp(sec.GetInt("capacity", 8), 1, 16);
            sb.merge_radius = static_cast<float>(std::max(0.0, sec.GetDouble("merge_radius", 0.0)));
            const std::string mm = ToLowerAscii(TrimCopy(sec.GetString("merge_mode", "max")));
            if (mm == "add") sb.merge_mode = StampMergeMode::Add;
            else if (mm == "replace") sb.merge_mode = StampMergeMode::Replace;
            else sb.merge_mode = StampMergeMode::Max;
            if (const auto* se = sec.FindFirst("slots")) {
                for (const auto& tok : SplitTrimmed(se->value, ',')) {
                    int idx = -1;
                    if (TryParseInt(tok, idx) && idx >= 0) sb.slots.push_back(idx);
                }
            } else if (const auto* s1 = sec.FindFirst("slot")) {
                int idx = 0;
                if (TryParseInt(s1->value, idx) && idx >= 0) sb.slots.push_back(idx);
            }
            if (sb.slots.empty()) sb.slots.push_back(0);
            sb.param_prefix = TrimCopy(sec.GetString("param_prefix", "StampSpot"));
            if (sb.param_prefix.empty()) sb.param_prefix = "StampSpot";
            sb.count_param = TrimCopy(sec.GetString("count_param"));
            sb.persist = sec.GetBool("persist", false);
            const int bidx = static_cast<int>(out_program.stamp_buffers.size());
            out_program.stamp_buffer_to_index[ToLowerAscii(sb.id)] = bidx;
            out_program.stamp_buffer_to_index[ToLowerAscii(sb.section_id)] = bidx;
            out_program.stamp_buffers.push_back(std::move(sb));
        } else if (StartsWithIgnoreCase(sec.name, "Animation")) {
            const std::string low_sec = ToLowerAscii(sec.name);
            if (out_program.anim_to_index.count(low_sec) > 0) {
                out_program.diagnostics.push_back({sec.line, sec.name, "Duplicate section name: [" + sec.name + "]"});
                continue;
            }
            AnimationDecl a;
            a.section_id = sec.name;
            a.id = StripPrefixIgnoreCase(sec.name, "Animation");
            a.label = sec.GetString("label", a.id);
            CollectLocalizedAlts(sec, "label", a.label_i18n);
            a.ue_asset_path = NormalizeUePath(sec.GetString("asset"));
            if (const auto* fe = sec.FindFirst("file"); fe && !TrimCopy(fe->value).empty()) {
                out_program.diagnostics.push_back({
                    fe->line, sec.name,
                    "External animation files are not supported; use UE native 'asset=/Game/...' UAnimSequence/UAnimMontage"});
                continue;
            }
            a.mode = ParseAnimPlayMode(sec.GetString("mode", "full"));
            a.slot_name = TrimCopy(sec.GetString("slot", "DefaultSlot"));
            if (a.slot_name.empty()) a.slot_name = "DefaultSlot";
            a.section_name = TrimCopy(sec.GetString("section", sec.GetString("montage_section")));
            if (const auto* ce = sec.FindFirst("component")) {
                if (!TryParseMeshComponentTarget(ce->value, a.target_component)) {
                    out_program.diagnostics.push_back({
                        ce->line, sec.name,
                        "Invalid component target '" + ce->value + "' in [Animation*] (expected body, face, head, or hair)"});
                    continue;
                }
            }
            a.root_bones = SplitTrimmed(sec.GetString("root_bones"), ',');
            a.phase = ParsePhysicsPhase(sec.GetString("phase", "pre"));
            a.loop = sec.GetBool("loop", false);
            a.auto_play = sec.GetBool("auto", sec.GetBool("autoplay", false));
            a.stop_on_release = sec.GetBool("stop_on_release", false);
            a.allow_in_cutscene = sec.GetBool("allow_in_cutscene", false);
            a.duration = sec.GetDouble("duration", 1.0);
            if (a.duration <= 0.0) a.duration = 1.0;
            // Distinguish literal numeric rate=/speed= from dynamic expression speed=$var (compiled in Pass 3).
            double lit_rate = 1.0;
            bool has_lit_rate = false;
            if (const auto* re = sec.FindFirst("rate"); re && !TrimCopy(re->value).empty()) {
                if (TryParseDouble(re->value, lit_rate)) has_lit_rate = true;
            } else if (const auto* se = sec.FindFirst("speed"); se && !TrimCopy(se->value).empty()) {
                if (TryParseDouble(se->value, lit_rate)) has_lit_rate = true;
            }
            a.play_rate = has_lit_rate ? lit_rate : 1.0;
            if (a.play_rate <= 0.0) {
                out_program.diagnostics.push_back({sec.line, sec.name, "Animation play_rate must be > 0"});
                continue;
            }
            a.blend_in = sec.GetDouble("blend_in", 0.2);
            a.blend_out = sec.GetDouble("blend_out", 0.2);
            a.hotkey = ParseKeyBinding(sec.GetString("key", "None"), sec.GetString("modifier", "None"));
            const int aidx = static_cast<int>(out_program.animations.size());
            out_program.anim_to_index[ToLowerAscii(a.id)] = aidx;
            out_program.anim_to_index[ToLowerAscii(a.section_id)] = aidx;
            out_program.animations.push_back(std::move(a));
            if (out_program.animations.back().hotkey.IsBound()) {
                KeyBindingDecl kb;
                kb.section_id = "anim:" + out_program.animations.back().id;
                kb.binding = out_program.animations.back().hotkey;
                kb.trigger = out_program.animations.back().stop_on_release
                                 ? KeyTriggerType::Hold
                                 : KeyTriggerType::Press;
                kb.anim_index = aidx;
                out_program.key_bindings.push_back(std::move(kb));
            }
        } else if (StartsWithIgnoreCase(sec.name, "Transition")) {
            const std::string low_sec = ToLowerAscii(sec.name);
            if (out_program.transition_to_index.count(low_sec) > 0) {
                out_program.diagnostics.push_back({sec.line, sec.name, "Duplicate section name: [" + sec.name + "]"});
                continue;
            }
            TransitionDecl tr;
            tr.section_id = sec.name;
            tr.id = StripPrefixIgnoreCase(sec.name, "Transition");
            tr.show_at_begin = EqualsIgnoreCase(sec.GetString("show", "begin"), "begin");
            tr.hide_at_end = EqualsIgnoreCase(sec.GetString("hide", "end"), "end");
            const std::string mode_s = ToLowerAscii(TrimCopy(sec.GetString("mode")));
            std::string default_prog = "DissolveAmount";
            if (mode_s == "dissolve_direct" || mode_s == "direct_dissolve") {
                tr.dissolve_parent_path =
                    (game_profile && !game_profile->dissolve_direct_parent.empty())
                        ? game_profile->dissolve_direct_parent
                        : "/Game/MasterMaterial/Shaders/MainMaterialInstance/Character/MIT_CharacterPBR_Emissive_DirectDissolve";
                default_prog =
                    (game_profile && !game_profile->dissolve_direct_progress.empty())
                        ? game_profile->dissolve_direct_progress
                        : "WeaponDissolve";
                tr.edge_color_param =
                    (game_profile && !game_profile->dissolve_direct_edge_color.empty())
                        ? game_profile->dissolve_direct_edge_color
                        : "WeaponDissolveEdgeColor";
            } else if (mode_s == "dissolve_flowmap" || mode_s == "dissolve_rosy" || mode_s == "rosy_dissolve") {
                tr.dissolve_parent_path =
                    (game_profile && !game_profile->dissolve_flowmap_parent.empty())
                        ? game_profile->dissolve_flowmap_parent
                        : "/Game/MasterMaterial/MasterShader/VFX/MaterialVariation/Dissolve/MIT_CharacterPBR_Dissolve_FlowMap";
                default_prog =
                    (game_profile && !game_profile->dissolve_flowmap_progress.empty())
                        ? game_profile->dissolve_flowmap_progress
                        : "0-Time_DissolveOffset";
                tr.edge_color_param =
                    (game_profile && !game_profile->dissolve_flowmap_edge_color.empty())
                        ? game_profile->dissolve_flowmap_edge_color
                        : "1-EdgeColor";
            }
            const std::string custom_dp = NormalizeUePath(sec.GetString("dissolve_parent"));
            if (!custom_dp.empty()) tr.dissolve_parent_path = custom_dp;
            tr.progress_param = TrimCopy(sec.GetString("progress", default_prog));
            if (tr.progress_param.empty()) tr.progress_param = default_prog;
            const std::string custom_ecp = TrimCopy(sec.GetString("edge_color_param"));
            if (!custom_ecp.empty()) tr.edge_color_param = custom_ecp;
            if (tr.edge_color_param.empty() && !tr.dissolve_parent_path.empty()) {
                tr.edge_color_param = (tr.dissolve_parent_path.find("FlowMap") != std::string::npos)
                                          ? "1-EdgeColor"
                                          : "WeaponDissolveEdgeColor";
            }
            if (const auto* ece = sec.FindFirst("edge_color"); ece && !TrimCopy(ece->value).empty()) {
                const auto comps = SplitTrimmed(ece->value, ',');
                if (comps.size() >= 3) {
                    bool ok = true;
                    for (size_t ci = 0; ci < 4; ++ci) {
                        double cv = (ci == 3) ? 1.0 : 0.0;
                        if (ci < comps.size() && !TryParseDouble(comps[ci], cv)) { ok = false; break; }
                        tr.edge_color[ci] = static_cast<float>(cv);
                    }
                    if (ok) tr.has_edge_color = true;
                }
            }
            tr.reverse_direction = sec.GetBool("reverse", sec.GetBool("reverse_direction", false));
            tr.from_value = sec.GetDouble("from", 0.0);
            tr.to_value = sec.GetDouble("to", 1.0);
            const int tidx = static_cast<int>(out_program.transitions.size());
            out_program.transition_to_index[ToLowerAscii(tr.id)] = tidx;
            out_program.transition_to_index[ToLowerAscii(tr.section_id)] = tidx;
            out_program.transitions.push_back(std::move(tr));
        } else if (StartsWithIgnoreCase(sec.name, "Action")) {
            const std::string low_sec = ToLowerAscii(sec.name);
            if (out_program.action_to_index.count(low_sec) > 0) {
                out_program.diagnostics.push_back({sec.line, sec.name, "Duplicate section name: [" + sec.name + "]"});
                continue;
            }
            ActionDecl act;
            act.section_id = sec.name;
            act.id = StripPrefixIgnoreCase(sec.name, "Action");
            act.label = sec.GetString("label", act.id);
            CollectLocalizedAlts(sec, "label", act.label_i18n);
            act.is_public = sec.GetBool("public", false);
            const int idx = static_cast<int>(out_program.actions.size());
            out_program.action_to_index[ToLowerAscii(act.id)] = idx;
            out_program.action_to_index[ToLowerAscii(act.section_id)] = idx;
            out_program.actions.push_back(std::move(act));
        }
    }
    if (!out_program.diagnostics.empty()) return false;

    auto var_lookup = [&](std::string_view name) -> int { return out_program.FindVar(name); };
    auto interact_lookup = [&](std::string_view name) -> int {
        auto it = out_program.interact_to_index.find(ToLowerAscii(name));
        if (it != out_program.interact_to_index.end()) return it->second;
        it = out_program.interact_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(name, "Interact")));
        return (it == out_program.interact_to_index.end()) ? -1 : it->second;
    };
    auto anim_lookup = [&](std::string_view name) -> int {
        auto it = out_program.anim_to_index.find(ToLowerAscii(name));
        if (it != out_program.anim_to_index.end()) return it->second;
        it = out_program.anim_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(name, "Animation")));
        return (it == out_program.anim_to_index.end()) ? -1 : it->second;
    };

    // Pass 3: Compile derived expressions, morph expressions, profiles, interacts, springs,
    //         transitions, actions, physics, attachments, keys, rules, UI
    for (const auto& sec : doc.sections) {
        if (StartsWithIgnoreCase(sec.name, "Parameter")) {
            if (const auto* val_entry = sec.FindFirst("value")) {
                const int pidx = out_program.FindVar(sec.GetString("variable"));
                if (pidx >= 0) {
                    std::string err;
                    if (!CompileExpression(val_entry->value, var_lookup, nullptr,
                                           out_program.parameters[pidx].derived_expr, err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({val_entry->line, sec.name, "Derived expr error: " + err});
                        continue;
                    }
                }
            }
        } else if (StartsWithIgnoreCase(sec.name, "Morph")) {
            if (const auto* val_entry = sec.FindFirst("value")) {
                const auto mit = morph_sec_to_idx.find(ToLowerAscii(sec.name));
                if (mit != morph_sec_to_idx.end() && mit->second < out_program.morph_bindings.size()) {
                    auto& m = out_program.morph_bindings[mit->second];
                    std::string err;
                    if (!CompileExpression(val_entry->value, var_lookup, nullptr, m.value_expr, err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({val_entry->line, sec.name, "Morph value expr error: " + err});
                        continue;
                    }
                }
            }
        } else if (StartsWithIgnoreCase(sec.name, "Transition")) {
            const auto it = out_program.transition_to_index.find(ToLowerAscii(sec.name));
            if (it != out_program.transition_to_index.end()) {
                const std::string sec_str = sec.GetString("seconds", "0.5");
                std::string err;
                if (!CompileExpression(sec_str, var_lookup, nullptr,
                                       out_program.transitions[it->second].seconds_expr, err, interact_lookup, anim_lookup)) {
                    out_program.diagnostics.push_back({sec.line, sec.name, "Transition seconds expr error: " + err});
                    continue;
                }
            }
        } else if (StartsWithIgnoreCase(sec.name, "Action")) {
            const auto it = out_program.action_to_index.find(ToLowerAscii(sec.name));
            if (it != out_program.action_to_index.end()) {
                const auto* ce = sec.FindFirst("code");
                if (!ce) ce = sec.FindFirst("do");
                if (ce) {
                    std::vector<std::string> lines = ce->multiline;
                    if (!ce->value.empty()) lines.insert(lines.begin(), ce->value);
                    if (!CompileActionBlock(lines, ce->line, sec.name, out_program,
                                            out_program.actions[it->second], out_program.diagnostics)) {
                        continue;
                    }
                }
            }
        } else if (StartsWithIgnoreCase(sec.name, "PhysicsProfile")) {
            const auto it = out_program.physics_profile_to_index.find(ToLowerAscii(sec.name));
            if (it != out_program.physics_profile_to_index.end()) {
                auto& pp = out_program.physics_profiles[static_cast<size_t>(it->second)];
                std::string err;
                const std::string wd = sec.GetString("world_damping", "0.75");
                const std::string wdr = sec.GetString("world_damping_rot", wd);
                const std::string pwd = sec.GetString("preview_world_damping", wd);
                if (!CompileExpression(sec.GetString("damping", "0.2"), var_lookup, nullptr, pp.damping_expr, err, interact_lookup, anim_lookup) ||
                    !CompileExpression(sec.GetString("stiffness", "0.25"), var_lookup, nullptr, pp.stiffness_expr, err, interact_lookup, anim_lookup) ||
                    !CompileExpression(wd, var_lookup, nullptr, pp.world_damping_expr, err, interact_lookup, anim_lookup) ||
                    !CompileExpression(wdr, var_lookup, nullptr, pp.world_damping_rot_expr, err, interact_lookup, anim_lookup) ||
                    !CompileExpression(pwd, var_lookup, nullptr, pp.preview_world_damping_expr, err, interact_lookup, anim_lookup) ||
                    !CompileExpression(sec.GetString("limit_angle", "14.0"), var_lookup, nullptr, pp.limit_angle_expr, err, interact_lookup, anim_lookup) ||
                    !CompileExpression(sec.GetString("radius", "3.0"), var_lookup, nullptr, pp.radius_expr, err, interact_lookup, anim_lookup)) {
                    out_program.diagnostics.push_back({sec.line, sec.name, "PhysicsProfile expr error: " + err});
                    continue;
                }
                if (const auto* ae = sec.FindFirst("alpha"); ae && !TrimCopy(ae->value).empty()) {
                    if (!CompileExpression(ae->value, var_lookup, nullptr, pp.alpha_expr, err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({ae->line, sec.name, "PhysicsProfile alpha expr error: " + err});
                        continue;
                    }
                    pp.has_alpha_expr = true;
                }
                if (const auto* ge = sec.FindFirst("gravity_z"); ge && !TrimCopy(ge->value).empty()) {
                    if (!CompileExpression(ge->value, var_lookup, nullptr, pp.gravity_z_expr, err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({ge->line, sec.name, "PhysicsProfile gravity_z expr error: " + err});
                        continue;
                    }
                    pp.has_gravity_z_expr = true;
                }
                if (const auto* de = sec.FindFirst("dummy_bone_length"); de && !TrimCopy(de->value).empty()) {
                    if (!CompileExpression(de->value, var_lookup, nullptr, pp.dummy_bone_length_expr, err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({de->line, sec.name, "PhysicsProfile dummy_bone_length expr error: " + err});
                        continue;
                    }
                    pp.has_dummy_bone_length_expr = true;
                }
                if (const auto* ws = sec.FindFirst("wind_scale"); ws && !TrimCopy(ws->value).empty()) {
                    if (!CompileExpression(ws->value, var_lookup, nullptr, pp.wind_scale_expr, err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({ws->line, sec.name, "PhysicsProfile wind_scale expr error: " + err});
                        continue;
                    }
                    pp.has_wind_scale_expr = true;
                }
                if (const auto* ew = sec.FindFirst("enable_wind"); ew && !TrimCopy(ew->value).empty()) {
                    if (!CompileExpression(ew->value, var_lookup, nullptr, pp.enable_wind_expr, err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({ew->line, sec.name, "PhysicsProfile enable_wind expr error: " + err});
                        continue;
                    }
                    pp.has_enable_wind_expr = true;
                }
                if (const auto* td = sec.FindFirst("teleport_distance"); td && !TrimCopy(td->value).empty()) {
                    if (!CompileExpression(td->value, var_lookup, nullptr, pp.teleport_distance_expr, err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({td->line, sec.name, "PhysicsProfile teleport_distance expr error: " + err});
                        continue;
                    }
                    pp.has_teleport_distance_expr = true;
                }
                if (const auto* ue = sec.FindFirst("unlock_excluded"); ue && !TrimCopy(ue->value).empty()) {
                    if (!CompileExpression(ue->value, var_lookup, nullptr, pp.unlock_excluded_expr, err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({ue->line, sec.name, "PhysicsProfile unlock_excluded expr error: " + err});
                        continue;
                    }
                }
                if (const auto* awd = sec.FindFirst("allow_when_disabled"); awd && !TrimCopy(awd->value).empty()) {
                    if (!CompileExpression(awd->value, var_lookup, nullptr, pp.allow_when_disabled_expr, err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({awd->line, sec.name, "PhysicsProfile allow_when_disabled expr error: " + err});
                        continue;
                    }
                    pp.has_allow_when_disabled_expr = true;
                }
            }
        } else if (StartsWithIgnoreCase(sec.name, "Interact")) {
            const auto it = out_program.interact_to_index.find(ToLowerAscii(sec.name));
            if (it != out_program.interact_to_index.end()) {
                std::string err;
                if (!CompileExpression(sec.GetString("enabled"), var_lookup, nullptr,
                                       out_program.interacts[static_cast<size_t>(it->second)].enabled_expr, err, interact_lookup, anim_lookup)) {
                    out_program.diagnostics.push_back({sec.line, sec.name, "Interact enabled expr error: " + err});
                    continue;
                }
            }
        } else if (StartsWithIgnoreCase(sec.name, "Spring")) {
            const auto sit = spring_sec_to_idx.find(ToLowerAscii(sec.name));
            if (sit != spring_sec_to_idx.end() && sit->second < out_program.springs.size()) {
                auto& sp = out_program.springs[sit->second];
                std::string err;
                if (!CompileExpression(sec.GetString("input", "0"), var_lookup, nullptr,
                                       sp.input_expr, err, interact_lookup, anim_lookup)) {
                    out_program.diagnostics.push_back({sec.line, sec.name, "Spring input expr error: " + err});
                    continue;
                }
            }
        } else if (StartsWithIgnoreCase(sec.name, "StampBuffer")) {
            const auto bit = out_program.stamp_buffer_to_index.find(ToLowerAscii(sec.name));
            if (bit != out_program.stamp_buffer_to_index.end() &&
                static_cast<size_t>(bit->second) < out_program.stamp_buffers.size()) {
                auto& sb = out_program.stamp_buffers[static_cast<size_t>(bit->second)];
                std::string err;
                if (!CompileExpression(sec.GetString("when"), var_lookup, nullptr,
                                       sb.when_expr, err, interact_lookup, anim_lookup)) {
                    out_program.diagnostics.push_back({sec.line, sec.name, "StampBuffer when expr error: " + err});
                    continue;
                }
            }
        } else if (StartsWithIgnoreCase(sec.name, "MPC")) {
            MpcOverrideDecl mpc;
            mpc.section_id = sec.name;
            mpc.id = StripPrefixIgnoreCase(sec.name, "MPC");
            mpc.mpc_asset_path = NormalizeUePath(sec.GetString("asset", sec.GetString("mpc")));
            if (mpc.mpc_asset_path.empty()) {
                out_program.diagnostics.push_back({sec.line, sec.name, "[MPC*] missing required 'asset=/Game/.../MPC_*'"});
                continue;
            }
            mpc.priority = sec.GetInt("priority", 0);
            mpc.continuous = sec.GetBool("continuous", false);
            std::string err;
            if (!CompileExpression(sec.GetString("when"), var_lookup, nullptr, mpc.when_expr, err, interact_lookup, anim_lookup)) {
                out_program.diagnostics.push_back({sec.line, sec.name, "MPC when expr error: " + err});
                continue;
            }
            bool sec_ok = true;
            for (const auto& e : sec.entries) {
                if (StartsWithIgnoreCase(e.key, "scalar.") && e.key.size() > 7) {
                    MpcOverrideDecl::ScalarExprItem sc;
                    sc.param_name = TrimCopy(std::string_view(e.key).substr(7));
                    if (!CompileExpression(e.value, var_lookup, nullptr, sc.value_expr, err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({e.line, sec.name, "MPC scalar expr error: " + err});
                        sec_ok = false;
                        continue;
                    }
                    mpc.scalars.push_back(std::move(sc));
                } else if (StartsWithIgnoreCase(e.key, "vector.") && e.key.size() > 7) {
                    MpcOverrideDecl::VectorExprItem vc;
                    vc.param_name = TrimCopy(std::string_view(e.key).substr(7));
                    const auto comps = SplitTopLevelCommas(e.value);
                    if (comps.size() < 3) {
                        out_program.diagnostics.push_back({e.line, sec.name, "MPC vector expects r,g,b[,a]"});
                        sec_ok = false;
                        continue;
                    }
                    bool vec_ok = true;
                    for (size_t ci = 0; ci < 4; ++ci) {
                        const std::string expr_txt = (ci < comps.size()) ? comps[ci] : "1.0";
                        if (!CompileExpression(expr_txt, var_lookup, nullptr, vc.rgba_exprs[ci], err, interact_lookup, anim_lookup)) {
                            out_program.diagnostics.push_back({e.line, sec.name, "MPC vector expr error: " + err});
                            vec_ok = false;
                            sec_ok = false;
                            break;
                        }
                    }
                    if (vec_ok) mpc.vectors.push_back(std::move(vc));
                }
            }
            if (sec_ok) out_program.mpc_overrides.push_back(std::move(mpc));
        } else if (StartsWithIgnoreCase(sec.name, "MaterialOverride")) {
            std::vector<int> slots;
            bool all_slots = false;
            if (const auto* se = sec.FindFirst("slots")) {
                const std::string sv = TrimCopy(se->value);
                if (EqualsIgnoreCase(sv, "all") || sv == "*") {
                    all_slots = true;
                } else {
                    for (const auto& tok : SplitTrimmed(sv, ',')) {
                        if (EqualsIgnoreCase(tok, "all") || tok == "*") {
                            all_slots = true;
                            break;
                        }
                        int idx = -1;
                        if (TryParseInt(tok, idx) && idx >= 0) slots.push_back(idx);
                    }
                }
            } else if (const auto* s1 = sec.FindFirst("slot")) {
                const std::string sv = TrimCopy(s1->value);
                if (EqualsIgnoreCase(sv, "all") || sv == "*") {
                    all_slots = true;
                } else {
                    int idx = 0;
                    if (TryParseInt(sv, idx) && idx >= 0) slots.push_back(idx);
                }
            }
            if (all_slots) {
                slots = {-1};
            } else if (slots.empty()) {
                slots.push_back(0);
            }
            MaterialOverrideDecl base_mo;
            base_mo.section_id = sec.name;
            base_mo.id = StripPrefixIgnoreCase(sec.name, "MaterialOverride");
            base_mo.all_slots = all_slots;
            base_mo.scope = EqualsIgnoreCase(sec.GetString("scope", "mod"), "global")
                                ? RuleScope::Global
                                : RuleScope::Mod;
            base_mo.mesh_match_patterns = SplitTrimmed(sec.GetString("mesh.match", sec.GetString("mesh")), ',');
            base_mo.material_match_patterns = SplitTrimmed(sec.GetString("material_match", sec.GetString("slot_match")), ',');
            base_mo.parent_match_patterns = SplitTrimmed(sec.GetString("parent.match", sec.GetString("parent_match")), ',');
            base_mo.material_ue_path = NormalizeUePath(sec.GetString("material"));
            base_mo.translucent_parent_path = NormalizeUePath(sec.GetString("translucent_parent"));
            const std::string def_op_param =
                (game_profile && !game_profile->opacity_param.empty())
                    ? game_profile->opacity_param
                    : "Opacity Translucent Value";
            base_mo.opacity_param_name = TrimCopy(sec.GetString("opacity_param", def_op_param));
            if (base_mo.opacity_param_name.empty()) base_mo.opacity_param_name = def_op_param;
            std::string err;
            if (!CompileExpression(sec.GetString("when"), var_lookup, nullptr, base_mo.when_expr, err, interact_lookup, anim_lookup)) {
                out_program.diagnostics.push_back({sec.line, sec.name, "MaterialOverride when expr error: " + err});
                continue;
            }
            if (const auto* oe = sec.FindFirst("opacity"); oe && !TrimCopy(oe->value).empty()) {
                if (!CompileExpression(oe->value, var_lookup, nullptr, base_mo.opacity_expr, err, interact_lookup, anim_lookup)) {
                    out_program.diagnostics.push_back({oe->line, sec.name, "MaterialOverride opacity expr error: " + err});
                    continue;
                }
                base_mo.has_opacity = true;
            }
            if (const auto* te = sec.FindFirst("translucent"); te && !TrimCopy(te->value).empty()) {
                if (!CompileExpression(te->value, var_lookup, nullptr, base_mo.translucent_mode_expr, err, interact_lookup, anim_lookup)) {
                    out_program.diagnostics.push_back({te->line, sec.name, "MaterialOverride translucent expr error: " + err});
                    continue;
                }
                base_mo.has_translucent_mode_expr = true;
            } else {
                const std::string om = ToLowerAscii(TrimCopy(sec.GetString("opacity_mode", "translucent")));
                base_mo.default_translucent_mode = (om != "masked" && om != "dither" && om != "in_place");
            }
            bool sec_ok = true;
            for (const auto& e : sec.entries) {
                if (StartsWithIgnoreCase(e.key, "scalar.") && e.key.size() > 7) {
                    MaterialOverrideDecl::ScalarExprItem sc;
                    sc.param_name = TrimCopy(std::string_view(e.key).substr(7));
                    if (!CompileExpression(e.value, var_lookup, nullptr, sc.value_expr, err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({e.line, sec.name, "MaterialOverride scalar expr error: " + err});
                        sec_ok = false;
                        continue;
                    }
                    base_mo.scalars.push_back(std::move(sc));
                } else if (StartsWithIgnoreCase(e.key, "vector.") && e.key.size() > 7) {
                    MaterialOverrideDecl::VectorExprItem vc;
                    vc.param_name = TrimCopy(std::string_view(e.key).substr(7));
                    const auto comps = SplitTopLevelCommas(e.value);
                    if (comps.size() < 3) {
                        out_program.diagnostics.push_back({e.line, sec.name, "MaterialOverride vector expects r,g,b[,a]"});
                        sec_ok = false;
                        continue;
                    }
                    bool vec_ok = true;
                    for (size_t ci = 0; ci < 4; ++ci) {
                        const std::string expr_txt = (ci < comps.size()) ? comps[ci] : "1.0";
                        if (!CompileExpression(expr_txt, var_lookup, nullptr, vc.rgba_exprs[ci], err, interact_lookup, anim_lookup)) {
                            out_program.diagnostics.push_back({e.line, sec.name, "MaterialOverride vector expr error: " + err});
                            vec_ok = false;
                            sec_ok = false;
                            break;
                        }
                    }
                    if (vec_ok) base_mo.vectors.push_back(std::move(vc));
                } else if (StartsWithIgnoreCase(e.key, "texture.") && e.key.size() > 8) {
                    MaterialOverrideDecl::TextureExprItem tx;
                    tx.param_name = TrimCopy(std::string_view(e.key).substr(8));
                    tx.texture_ue_path = NormalizeUePath(e.value);
                    if (!tx.param_name.empty() && !tx.texture_ue_path.empty()) {
                        base_mo.textures.push_back(std::move(tx));
                    }
                }
            }
            if (sec_ok) {
                for (int sl : slots) {
                    MaterialOverrideDecl mo = base_mo;
                    mo.slot_index = sl;
                    out_program.material_overrides.push_back(std::move(mo));
                }
            }
        } else if (StartsWithIgnoreCase(sec.name, "Physics")) {
            PhysicsLayerDecl pl;
            pl.section_id = sec.name;
            pl.id = StripPrefixIgnoreCase(sec.name, "Physics");
            pl.ppabp_path = NormalizeUePath(sec.GetString("ppabp"));
            pl.phase = ParsePhysicsPhase(sec.GetString("phase", "auto"));
            pl.priority = sec.GetInt("priority", 0);
            pl.link_tag = TrimCopy(sec.GetString("link_tag", sec.GetString("slot_tag", sec.GetString("tag"))));
            pl.allow_when_disabled = sec.GetBool("allow_when_disabled", false);
            pl.reset_on_teleport = sec.GetBool("reset_on_teleport", true);
            std::string err;
            if (!CompileExpression(sec.GetString("when"), var_lookup, nullptr, pl.when_expr, err, interact_lookup, anim_lookup)) {
                out_program.diagnostics.push_back({sec.line, sec.name, "Physics when expr error: " + err});
                continue;
            }
            out_program.physics_layers.push_back(std::move(pl));
        } else if (StartsWithIgnoreCase(sec.name, "AnimVar")) {
            AnimVarBindingDecl av;
            av.section_id = sec.name;
            av.property_name = TrimCopy(sec.GetString("property", StripPrefixIgnoreCase(sec.name, "AnimVar")));
            if (av.property_name.empty()) {
                out_program.diagnostics.push_back({sec.line, sec.name, "[AnimVar*] missing property name"});
                continue;
            }
            if (const auto* ce = sec.FindFirst("component")) {
                if (!TryParseMeshComponentTarget(ce->value, av.target_component)) {
                    out_program.diagnostics.push_back({
                        ce->line, sec.name,
                        "Invalid component target '" + ce->value + "' in [AnimVar*] (expected body, face, head, or hair)"});
                    continue;
                }
            }
            std::string err;
            if (!CompileExpression(sec.GetString("when"), var_lookup, nullptr, av.when_expr, err, interact_lookup, anim_lookup)) {
                out_program.diagnostics.push_back({sec.line, sec.name, "AnimVar when expr error: " + err});
                continue;
            }
            if (const auto* ve = sec.FindFirst("vector"); ve && !TrimCopy(ve->value).empty()) {
                av.is_vector = true;
                const auto comps = SplitTopLevelCommas(ve->value);
                if (comps.size() != 3) {
                    out_program.diagnostics.push_back({ve->line, sec.name, "AnimVar vector expects exactly 3 expressions: x, y, z"});
                    continue;
                }
                bool vec_ok = true;
                for (size_t ci = 0; ci < 3; ++ci) {
                    if (!CompileExpression(comps[ci], var_lookup, nullptr, av.vec_exprs[ci], err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({ve->line, sec.name, "AnimVar vector expr error: " + err});
                        vec_ok = false;
                        break;
                    }
                }
                if (!vec_ok) continue;
            } else {
                av.is_vector = false;
                const std::string val_txt = sec.GetString("value");
                if (val_txt.empty()) {
                    out_program.diagnostics.push_back({sec.line, sec.name, "[AnimVar*] requires 'value=<expr>' or 'vector=x,y,z'"});
                    continue;
                }
                if (!CompileExpression(val_txt, var_lookup, nullptr, av.value_expr, err, interact_lookup, anim_lookup)) {
                    out_program.diagnostics.push_back({sec.line, sec.name, "AnimVar value expr error: " + err});
                    continue;
                }
            }
            out_program.anim_vars.push_back(std::move(av));
        } else if (StartsWithIgnoreCase(sec.name, "Attach")) {
            AttachmentDecl at;
            at.section_id = sec.name;
            at.id = StripPrefixIgnoreCase(sec.name, "Attach");
            at.label = sec.GetString("label", at.id);
            CollectLocalizedAlts(sec, "label", at.label_i18n);
            at.icon = sec.GetString("icon", "accessory");
            const std::string default_scope = (out_program.kind == ModKind::LogicMod) ? "global" : "mod";
            at.scope = EqualsIgnoreCase(sec.GetString("scope", default_scope), "global")
                           ? RuleScope::Global
                           : RuleScope::Mod;
            at.mesh_match_patterns = SplitTrimmed(
                sec.GetString("mesh.match", sec.GetString("mesh_match", sec.GetString("target_meshes"))), ',');
            if (at.scope == RuleScope::Global) out_program.has_global_attachments = true;
            at.mesh_path = NormalizeUePath(sec.GetString("mesh"));
            at.static_mesh_path = NormalizeUePath(sec.GetString("static_mesh"));
            at.niagara_path = NormalizeUePath(sec.GetString("niagara"));
            at.mount_bone = sec.GetString("mount_bone");
            at.copy_pose = sec.GetBool("copy_pose", false);
            at.loop_anim_path = NormalizeUePath(sec.GetString("loop_anim"));
            at.ppabp_path = NormalizeUePath(sec.GetString("ppabp"));
            at.hotkey = ParseKeyBinding(sec.GetString("key", "None"), sec.GetString("modifier", "None"));
            const auto nums = SplitTrimmed(sec.GetString("offset"), ',');
            for (size_t i = 0; i < nums.size() && i < 9; ++i) {
                double v = 0.0;
                if (TryParseDouble(nums[i], v)) at.offset[i] = static_cast<float>(v);
            }
            std::string err;
            if (!CompileExpression(sec.GetString("visible"), var_lookup, nullptr, at.visible_expr, err, interact_lookup, anim_lookup)) {
                out_program.diagnostics.push_back({sec.line, sec.name, "Attach visible expr error: " + err});
                continue;
            }
            const std::string spd_txt = sec.FindFirst("speed_variable")
                                            ? sec.GetString("speed_variable")
                                            : sec.GetString("speed");
            if (!spd_txt.empty()) {
                if (!CompileExpression(spd_txt, var_lookup, nullptr, at.speed_expr, err, interact_lookup, anim_lookup)) {
                    out_program.diagnostics.push_back({sec.line, sec.name, "Attach speed expr error: " + err});
                    continue;
                }
            }
            // Native UE Niagara Template Overrides + User Parameters:
            //   Template overrides: niagara.clone, niagara.clear_effect_type, niagara.emitter_index,
            //                       niagara.sub_image, niagara.mat.parent, niagara.mat.tex.<P>,
            //                       niagara.mat.scalar.<P>, niagara.mat.color.<P>,
            //                       niagara.mesh, niagara.mesh_scales, niagara.mesh_cast_shadows
            //   User parameters   : niagara.<Param>=<expr>, niagara.vec.<Param>=x,y,z, niagara.color.<Param>=r,g,b[,a]
            bool at_ok = true;
            bool explicit_clone_key = false;
            bool explicit_clear_effect_type = false;
            bool any_template_override_key = false;
            auto parse_bool_strict = [](std::string_view sv, bool& out_val) -> bool {
                const std::string low = ToLowerAscii(TrimCopy(sv));
                if (low == "true" || low == "1" || low == "yes" || low == "on") { out_val = true; return true; }
                if (low == "false" || low == "0" || low == "no" || low == "off") { out_val = false; return true; }
                return false;
            };
            for (const auto& e : sec.entries) {
                if (EqualsIgnoreCase(e.key, "niagara.clone")) {
                    bool bv = false;
                    if (!parse_bool_strict(e.value, bv)) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.clone expects true/false"});
                        at_ok = false;
                        continue;
                    }
                    at.niagara_override.clone = bv;
                    explicit_clone_key = true;
                } else if (EqualsIgnoreCase(e.key, "niagara.clear_effect_type")) {
                    bool bv = true;
                    if (!parse_bool_strict(e.value, bv)) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.clear_effect_type expects true/false"});
                        at_ok = false;
                        continue;
                    }
                    at.niagara_override.clear_effect_type = bv;
                    explicit_clear_effect_type = true;
                    if (bv) any_template_override_key = true;
                } else if (EqualsIgnoreCase(e.key, "niagara.emitter_index")) {
                    int eidx = 0;
                    if (!TryParseInt(e.value, eidx) || eidx < -1) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.emitter_index expects integer >= -1"});
                        at_ok = false;
                        continue;
                    }
                    at.niagara_override.emitter_index = eidx;
                } else if (EqualsIgnoreCase(e.key, "niagara.sub_image")) {
                    const auto comps = SplitTrimmed(e.value, ',');
                    double sx = 0.0, sy = 0.0;
                    if (comps.size() != 2 || !TryParseDouble(comps[0], sx) || !TryParseDouble(comps[1], sy) ||
                        !std::isfinite(sx) || !std::isfinite(sy) || sx <= 0.0 || sy <= 0.0) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.sub_image expects 2 positive numbers: cols, rows"});
                        at_ok = false;
                        continue;
                    }
                    at.niagara_override.has_sub_image = true;
                    at.niagara_override.sub_image = {static_cast<float>(sx), static_cast<float>(sy)};
                    any_template_override_key = true;
                } else if (EqualsIgnoreCase(e.key, "niagara.mat.parent")) {
                    const std::string p = NormalizeUePath(e.value);
                    if (p.empty()) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.mat.parent expects a non-empty UE material path"});
                        at_ok = false;
                        continue;
                    }
                    at.niagara_override.mat_parent_path = p;
                    any_template_override_key = true;
                } else if (StartsWithIgnoreCase(e.key, "niagara.mat.tex.") && e.key.size() > 16) {
                    const std::string pname = TrimCopy(std::string_view(e.key).substr(16));
                    const std::string tpath = NormalizeUePath(e.value);
                    if (pname.empty() || tpath.empty()) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.mat.tex.<Param> expects a non-empty UE texture path"});
                        at_ok = false;
                        continue;
                    }
                    at.niagara_override.mat_textures.emplace_back(pname, tpath);
                    any_template_override_key = true;
                } else if (StartsWithIgnoreCase(e.key, "niagara.mat.scalar.") && e.key.size() > 19) {
                    NiagaraTemplateOverrideDecl::ScalarExprItem ms;
                    ms.param_name = TrimCopy(std::string_view(e.key).substr(19));
                    if (ms.param_name.empty() ||
                        !CompileExpression(e.value, var_lookup, nullptr, ms.value_expr, err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({e.line, sec.name, "Attach niagara.mat.scalar expr error: " + err});
                        at_ok = false;
                        continue;
                    }
                    at.niagara_override.mat_scalars.push_back(std::move(ms));
                    any_template_override_key = true;
                } else if (StartsWithIgnoreCase(e.key, "niagara.mat.color.") && e.key.size() > 18) {
                    NiagaraTemplateOverrideDecl::ColorExprItem mc;
                    mc.param_name = TrimCopy(std::string_view(e.key).substr(18));
                    const auto comps = SplitTopLevelCommas(e.value);
                    if (mc.param_name.empty() || comps.size() < 3 || comps.size() > 4) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.mat.color expects r,g,b[,a]"});
                        at_ok = false;
                        continue;
                    }
                    bool col_ok = true;
                    for (size_t ci = 0; ci < 4; ++ci) {
                        const std::string expr_txt = (ci < comps.size()) ? comps[ci] : "1.0";
                        if (!CompileExpression(expr_txt, var_lookup, nullptr, mc.rgba_exprs[ci], err, interact_lookup, anim_lookup)) {
                            out_program.diagnostics.push_back({e.line, sec.name, "Attach niagara.mat.color expr error: " + err});
                            col_ok = false;
                            at_ok = false;
                            break;
                        }
                    }
                    if (col_ok) {
                        at.niagara_override.mat_colors.push_back(std::move(mc));
                        any_template_override_key = true;
                    }
                } else if (EqualsIgnoreCase(e.key, "niagara.mesh")) {
                    const std::string mp = NormalizeUePath(e.value);
                    if (mp.empty()) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.mesh expects a non-empty UE StaticMesh path"});
                        at_ok = false;
                        continue;
                    }
                    at.niagara_override.mesh_path = mp;
                    any_template_override_key = true;
                } else if (EqualsIgnoreCase(e.key, "niagara.mesh_scales")) {
                    const auto toks = SplitTrimmed(e.value, ',');
                    if (toks.empty() || toks.size() > 16) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.mesh_scales expects 1..16 positive numbers"});
                        at_ok = false;
                        continue;
                    }
                    std::vector<float> parsed;
                    parsed.reserve(toks.size());
                    bool scales_ok = true;
                    for (const auto& tok : toks) {
                        double sv = 0.0;
                        if (!TryParseDouble(tok, sv) || !std::isfinite(sv) || sv <= 0.0) {
                            out_program.diagnostics.push_back({e.line, sec.name, "niagara.mesh_scales values must be positive numbers"});
                            scales_ok = false;
                            at_ok = false;
                            break;
                        }
                        parsed.push_back(static_cast<float>(sv));
                    }
                    if (scales_ok) {
                        at.niagara_override.mesh_scales = std::move(parsed);
                        any_template_override_key = true;
                    }
                } else if (EqualsIgnoreCase(e.key, "niagara.mesh_cast_shadows")) {
                    bool bv = false;
                    if (!parse_bool_strict(e.value, bv)) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.mesh_cast_shadows expects true/false"});
                        at_ok = false;
                        continue;
                    }
                    at.niagara_override.mesh_cast_shadows = bv;
                    any_template_override_key = true;
                } else if (StartsWithIgnoreCase(e.key, "niagara.curve_scale.") && e.key.size() > 20) {
                    const std::string cname = TrimCopy(std::string_view(e.key).substr(20));
                    double sv = 0.0;
                    if (cname.empty() || !TryParseDouble(e.value, sv) || !std::isfinite(sv)) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.curve_scale.<Name> expects a finite number"});
                        at_ok = false;
                        continue;
                    }
                    at.niagara_override.curve_scales.emplace_back(cname, static_cast<float>(sv));
                    any_template_override_key = true;
                } else if (EqualsIgnoreCase(e.key, "niagara.ground_trace")) {
                    bool bv = false;
                    if (!parse_bool_strict(e.value, bv)) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.ground_trace expects true/false"});
                        at_ok = false;
                        continue;
                    }
                    at.niagara_ground_trace.enabled = bv;
                } else if (EqualsIgnoreCase(e.key, "niagara.ground_trace_offset")) {
                    const auto comps = SplitTopLevelCommas(e.value);
                    if (comps.size() != 3) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.ground_trace_offset expects 3 expressions: x,y,z"});
                        at_ok = false;
                        continue;
                    }
                    bool off_ok = true;
                    for (size_t ci = 0; ci < 3; ++ci) {
                        if (!CompileExpression(comps[ci], var_lookup, nullptr, at.niagara_ground_trace.offset_exprs[ci], err, interact_lookup, anim_lookup)) {
                            out_program.diagnostics.push_back({e.line, sec.name, "Attach niagara.ground_trace_offset expr error: " + err});
                            off_ok = false;
                            at_ok = false;
                            break;
                        }
                    }
                    if (off_ok) at.niagara_ground_trace.has_offset_expr = true;
                } else if (EqualsIgnoreCase(e.key, "niagara.ground_trace_dist")) {
                    double dv = 0.0;
                    if (!TryParseDouble(e.value, dv) || !std::isfinite(dv) || dv <= 0.0) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.ground_trace_dist expects a positive number (cm)"});
                        at_ok = false;
                        continue;
                    }
                    at.niagara_ground_trace.max_dist = static_cast<float>(std::clamp(dv, 10.0, 5000.0));
                } else if (EqualsIgnoreCase(e.key, "niagara.ground_trace_interval")) {
                    double iv = 0.0;
                    if (!TryParseDouble(e.value, iv) || !std::isfinite(iv) || iv <= 0.0) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.ground_trace_interval expects a positive number (seconds)"});
                        at_ok = false;
                        continue;
                    }
                    at.niagara_ground_trace.interval = static_cast<float>(std::clamp(iv, 0.01, 2.0));
                } else if (StartsWithIgnoreCase(e.key, "niagara.vec.") && e.key.size() > 12) {
                    AttachmentDecl::NiagaraVec3ExprItem nv;
                    nv.param_name = TrimCopy(std::string_view(e.key).substr(12));
                    const auto comps = SplitTopLevelCommas(e.value);
                    if (comps.size() != 3) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.vec expects 3 expressions: x,y,z"});
                        at_ok = false;
                        continue;
                    }
                    bool vec_ok = true;
                    for (size_t ci = 0; ci < 3; ++ci) {
                        if (!CompileExpression(comps[ci], var_lookup, nullptr, nv.xyz_exprs[ci], err, interact_lookup, anim_lookup)) {
                            out_program.diagnostics.push_back({e.line, sec.name, "Attach niagara.vec expr error: " + err});
                            vec_ok = false;
                            at_ok = false;
                            break;
                        }
                    }
                    if (vec_ok) at.niagara_vectors.push_back(std::move(nv));
                } else if (StartsWithIgnoreCase(e.key, "niagara.color.") && e.key.size() > 14) {
                    AttachmentDecl::NiagaraColorExprItem nc;
                    nc.param_name = TrimCopy(std::string_view(e.key).substr(14));
                    const auto comps = SplitTopLevelCommas(e.value);
                    if (comps.size() < 3) {
                        out_program.diagnostics.push_back({e.line, sec.name, "niagara.color expects r,g,b[,a]"});
                        at_ok = false;
                        continue;
                    }
                    bool col_ok = true;
                    for (size_t ci = 0; ci < 4; ++ci) {
                        const std::string expr_txt = (ci < comps.size()) ? comps[ci] : "1.0";
                        if (!CompileExpression(expr_txt, var_lookup, nullptr, nc.rgba_exprs[ci], err, interact_lookup, anim_lookup)) {
                            out_program.diagnostics.push_back({e.line, sec.name, "Attach niagara.color expr error: " + err});
                            col_ok = false;
                            at_ok = false;
                            break;
                        }
                    }
                    if (col_ok) at.niagara_colors.push_back(std::move(nc));
                } else if (StartsWithIgnoreCase(e.key, "niagara.") && e.key.size() > 8) {
                    AttachmentDecl::NiagaraScalarExprItem ns;
                    ns.param_name = TrimCopy(std::string_view(e.key).substr(8));
                    if (!CompileExpression(e.value, var_lookup, nullptr, ns.value_expr, err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({e.line, sec.name, "Attach niagara scalar expr error: " + err});
                        at_ok = false;
                        continue;
                    }
                    at.niagara_scalars.push_back(std::move(ns));
                }
            }
            // Spec §2: auto-enable clone=true when any template override is declared; clear_effect_type defaults to clone
            if (any_template_override_key && !explicit_clone_key) {
                at.niagara_override.clone = true;
            }
            if (at.niagara_override.clone && !explicit_clear_effect_type) {
                at.niagara_override.clear_effect_type = true;
            }
            if (at.niagara_path.empty() &&
                (at.niagara_override.HasAnyOverride() || at.niagara_ground_trace.enabled ||
                 !at.niagara_scalars.empty() || !at.niagara_vectors.empty() || !at.niagara_colors.empty())) {
                out_program.diagnostics.push_back({sec.line, sec.name, "[Attach*] niagara.* keys require 'niagara=<UE asset path>'"});
                at_ok = false;
            }
            if (at_ok) out_program.attachments.push_back(std::move(at));
        } else if (StartsWithIgnoreCase(sec.name, "Section")) {
            SectionVisibilityDecl sr;
            sr.section_id = sec.name;
            std::string raw_secs = sec.GetString("sections");
            if (raw_secs.empty()) raw_secs = sec.GetString("section");
            if (raw_secs.empty()) raw_secs = sec.GetString("slots");
            if (raw_secs.empty()) raw_secs = sec.GetString("slot");
            for (const auto& tok : SplitTrimmed(raw_secs, ',')) {
                int sidx = -1;
                if (TryParseInt(tok, sidx) && sidx >= 0) sr.sections.push_back(sidx);
            }
            std::string err;
            if (!CompileExpression(sec.GetString("visible"), var_lookup, nullptr, sr.visible_expr, err, interact_lookup, anim_lookup)) {
                out_program.diagnostics.push_back({sec.line, sec.name, "Section visible expr error: " + err});
                continue;
            }
            if (!sr.sections.empty()) {
                out_program.section_rules.push_back(std::move(sr));
            }
        } else if (StartsWithIgnoreCase(sec.name, "Animation")) {
            const auto it = out_program.anim_to_index.find(ToLowerAscii(sec.name));
            if (it != out_program.anim_to_index.end()) {
                auto& anim = out_program.animations[static_cast<size_t>(it->second)];
                std::string err;
                const std::string spd_expr_txt = sec.FindFirst("speed_variable")
                                                     ? sec.GetString("speed_variable")
                                                     : sec.GetString("speed");
                if (!spd_expr_txt.empty()) {
                    if (!CompileExpression(spd_expr_txt, var_lookup, nullptr, anim.speed_expr, err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({sec.line, sec.name, "Animation speed expr error: " + err});
                        continue;
                    }
                }
                if (const auto* we = sec.FindFirst("when"); we && !TrimCopy(we->value).empty()) {
                    if (!CompileExpression(we->value, var_lookup, nullptr, anim.when_expr, err, interact_lookup, anim_lookup)) {
                        out_program.diagnostics.push_back({we->line, sec.name, "Animation when expr error: " + err});
                        continue;
                    }
                }
                const auto* sync_entry = sec.FindFirst("sync_anim");
                if (!sync_entry) sync_entry = sec.FindFirst("sync_anims");
                if (sync_entry && !TrimCopy(sync_entry->value).empty()) {
                    for (const auto& tok : SplitTrimmed(sync_entry->value, ',')) {
                        const std::string low_tok = ToLowerAscii(tok);
                        auto sit = out_program.anim_to_index.find(low_tok);
                        if (sit == out_program.anim_to_index.end()) {
                            sit = out_program.anim_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(tok, "Animation")));
                        }
                        if (sit == out_program.anim_to_index.end()) {
                            out_program.diagnostics.push_back({
                                sync_entry->line, sec.name,
                                "Unknown animation referenced in sync_anim: '" + tok + "'"});
                            continue;
                        }
                        if (sit->second == it->second) {
                            out_program.diagnostics.push_back({
                                sync_entry->line, sec.name,
                                "Animation sync_anim cannot reference itself: '" + tok + "'"});
                            continue;
                        }
                        const std::string& canonical_id = out_program.animations[static_cast<size_t>(sit->second)].id;
                        bool dup = false;
                        for (const auto& existing : anim.sync_anims) {
                            if (EqualsIgnoreCase(existing, canonical_id)) {
                                dup = true;
                                break;
                            }
                        }
                        if (!dup) anim.sync_anims.push_back(canonical_id);
                    }
                }

                // Parse parallel curve tracks: track.<N>=$var, track.<N>.keys=t:v, ..., track.<N>.wave=sine(...)
                int max_track = -1;
                for (const auto& e : sec.entries) {
                    if (!StartsWithIgnoreCase(e.key, "track.")) continue;
                    std::string_view rest = std::string_view(e.key).substr(6);
                    const size_t dot = rest.find('.');
                    std::string_view idx_part = (dot == std::string_view::npos) ? rest : rest.substr(0, dot);
                    int tidx = -1;
                    if (TryParseInt(idx_part, tidx) && tidx >= 0 && tidx < 64) {
                        max_track = std::max(max_track, tidx);
                    }
                }

                if (max_track >= 0) {
                    std::vector<AnimCurveTrackDecl> raw_tracks(static_cast<size_t>(max_track + 1));
                    bool tracks_ok = true;
                    for (int ti = 0; ti <= max_track; ++ti) {
                        const std::string pref = "track." + std::to_string(ti);
                        const std::string var_nm = TrimCopy(sec.GetString(pref));
                        if (var_nm.empty()) continue;
                        const int pidx = out_program.FindVar(var_nm);
                        if (pidx < 0) {
                            out_program.diagnostics.push_back({sec.line, sec.name, "Unknown variable in " + pref + ": " + var_nm});
                            tracks_ok = false;
                            continue;
                        }
                        auto& tr = raw_tracks[static_cast<size_t>(ti)];
                        tr.param_index = pidx;

                        const std::string wave_str = TrimCopy(sec.GetString(pref + ".wave"));
                        if (!wave_str.empty()) {
                            std::string wname = wave_str;
                            std::vector<double> wargs;
                            const size_t lp = wave_str.find('(');
                            const size_t rp = wave_str.rfind(')');
                            if (lp != std::string::npos && rp != std::string::npos && rp > lp) {
                                wname = TrimCopy(std::string_view(wave_str).substr(0, lp));
                                for (const auto& tok : SplitTrimmed(std::string_view(wave_str).substr(lp + 1, rp - lp - 1), ',')) {
                                    double av = 0.0;
                                    if (TryParseDouble(tok, av)) wargs.push_back(av);
                                }
                            }
                            if (EqualsIgnoreCase(wname, "sine") || EqualsIgnoreCase(wname, "sin")) tr.wave = CurveWaveKind::Sine;
                            else if (EqualsIgnoreCase(wname, "triangle") || EqualsIgnoreCase(wname, "tri")) tr.wave = CurveWaveKind::Triangle;
                            else if (EqualsIgnoreCase(wname, "pulse") || EqualsIgnoreCase(wname, "square")) tr.wave = CurveWaveKind::Pulse;
                            else if (EqualsIgnoreCase(wname, "sawtooth") || EqualsIgnoreCase(wname, "saw")) tr.wave = CurveWaveKind::Sawtooth;
                            if (wargs.size() >= 1) tr.min_val = wargs[0];
                            if (wargs.size() >= 2) tr.max_val = wargs[1];
                            if (wargs.size() >= 3) tr.phase = wargs[2];
                            if (wargs.size() >= 4) tr.duty = std::clamp(wargs[3], 0.01, 0.99);
                        }

                        const std::string keys_str = TrimCopy(sec.GetString(pref + ".keys"));
                        if (!keys_str.empty()) {
                            tr.wave = CurveWaveKind::Keys;
                            for (const auto& tok : SplitTrimmed(keys_str, ',')) {
                                const size_t col = tok.find(':');
                                if (col == std::string::npos) continue;
                                double kt = 0.0, kv = 0.0;
                                if (TryParseDouble(std::string_view(tok).substr(0, col), kt) &&
                                    TryParseDouble(std::string_view(tok).substr(col + 1), kv)) {
                                    tr.keys.push_back({std::clamp(kt, 0.0, 1.0), kv});
                                }
                            }
                            std::sort(tr.keys.begin(), tr.keys.end(), [](const AnimKeyframe& a, const AnimKeyframe& b) {
                                return a.t < b.t;
                            });
                        }
                    }

                    if (!TrimCopy(sec.GetString("samples")).empty()) {
                        out_program.diagnostics.push_back(
                            {sec.line, sec.name,
                             "External 'samples=' CSV files are not supported; use UE UAnimSequence (asset=) or inline track.N.keys=/wave="});
                        tracks_ok = false;
                    }

                    if (tracks_ok) {
                        for (auto& tr : raw_tracks) {
                            if (tr.param_index >= 0) anim.tracks.push_back(std::move(tr));
                        }
                    }
                }
            }
        } else if (StartsWithIgnoreCase(sec.name, "Key") || StartsWithIgnoreCase(sec.name, "Event")) {
            KeyBindingDecl kb;
            kb.section_id = sec.name;
            kb.binding = ParseKeyBinding(sec.GetString("key", "None"), sec.GetString("modifier", "None"));
            const std::string trig = ToLowerAscii(sec.GetString("trigger", sec.GetString("type", "press")));
            if (trig == "cycle") kb.trigger = KeyTriggerType::Cycle;
            else if (trig == "release") kb.trigger = KeyTriggerType::Release;
            else if (trig == "hold") kb.trigger = KeyTriggerType::Hold;
            else kb.trigger = KeyTriggerType::Press;

            bool kb_ok = true;
            if (const auto* act_e = sec.FindFirst("action")) {
                auto it = out_program.action_to_index.find(ToLowerAscii(act_e->value));
                if (it == out_program.action_to_index.end()) {
                    it = out_program.action_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(act_e->value, "Action")));
                }
                if (it == out_program.action_to_index.end()) {
                    out_program.diagnostics.push_back({act_e->line, sec.name, "Unknown action: " + act_e->value});
                    kb_ok = false;
                } else {
                    kb.action_index = it->second;
                }
            }
            for (const auto& e : sec.entries) {
                if (!e.key.empty() && e.key[0] == '$') {
                    if (kb.param_index >= 0) {
                        out_program.diagnostics.push_back({
                            e.line, sec.name,
                            "Key section supports only one '$var=' binding (use [Action*] for multiple assignments)"});
                        kb_ok = false;
                        continue;
                    }
                    const int pidx = out_program.FindVar(e.key);
                    if (pidx < 0) {
                        out_program.diagnostics.push_back({e.line, sec.name, "Unknown variable in key section: " + e.key});
                        kb_ok = false;
                        continue;
                    }
                    if (out_program.parameters[static_cast<size_t>(pidx)].is_derived) {
                        out_program.diagnostics.push_back({
                            e.line, sec.name, "Cannot bind key cycle to derived readonly variable: " + e.key});
                        kb_ok = false;
                        continue;
                    }
                    kb.param_index = pidx;
                    for (const auto& tok : SplitTrimmed(e.value, ',')) {
                        double v = 0.0;
                        if (TryParseDouble(tok, v)) kb.cycle_values.push_back(v);
                    }
                    if (!kb.cycle_values.empty()) kb.target_value = kb.cycle_values.front();
                }
            }
            if (kb_ok && kb.binding.IsBound()) out_program.key_bindings.push_back(std::move(kb));
        } else if (StartsWithIgnoreCase(sec.name, "Rule")) {
            RuleDecl r;
            r.section_id = sec.name;
            r.scope = EqualsIgnoreCase(sec.GetString("scope", "mod"), "global") ? RuleScope::Global : RuleScope::Mod;
            r.priority = sec.GetInt("priority", 0);
            r.target_selector = sec.GetString("target");
            r.bone_match_patterns = SplitTrimmed(sec.GetString("match"), ',');
            r.kawaii_tag_patterns = SplitTrimmed(sec.GetString("tag", sec.GetString("tags")), ',');
            r.phase = ParsePhysicsPhase(sec.GetString("phase", "auto"));

            const std::string on_str = TrimCopy(sec.GetString("on"));
            if (!on_str.empty()) {
                if (StartsWithIgnoreCase(on_str, "key.press(") && on_str.back() == ')') {
                    r.event_kind = RuleEventKind::KeyPress;
                    r.event_key = ParseKeyBinding(std::string_view(on_str).substr(10, on_str.size() - 11));
                } else if (StartsWithIgnoreCase(on_str, "key.release(") && on_str.back() == ')') {
                    r.event_kind = RuleEventKind::KeyRelease;
                    r.event_key = ParseKeyBinding(std::string_view(on_str).substr(12, on_str.size() - 13));
                } else if (StartsWithIgnoreCase(on_str, "parameter.changed(") && on_str.back() == ')') {
                    r.event_kind = RuleEventKind::ParameterChanged;
                    const std::string vn = TrimCopy(std::string_view(on_str).substr(18, on_str.size() - 19));
                    r.event_param_index = out_program.FindVar(vn);
                    if (r.event_param_index < 0) {
                        out_program.diagnostics.push_back({sec.line, sec.name, "Unknown var in parameter.changed: " + vn});
                        continue;
                    }
                } else if (StartsWithIgnoreCase(on_str, "section.visibility.changed") ||
                           StartsWithIgnoreCase(on_str, "part.visibility.changed")) {
                    r.event_kind = RuleEventKind::SectionVisibilityChanged;
                } else if (StartsWithIgnoreCase(on_str, "interact.press(") && on_str.back() == ')') {
                    r.event_kind = RuleEventKind::InteractPress;
                    const std::string iname = TrimCopy(std::string_view(on_str).substr(15, on_str.size() - 16));
                    r.event_interact_index = interact_lookup(iname);
                    if (r.event_interact_index < 0) {
                        out_program.diagnostics.push_back({sec.line, sec.name, "Unknown interact handle in interact.press: " + iname});
                        continue;
                    }
                } else if (StartsWithIgnoreCase(on_str, "interact.drag(") && on_str.back() == ')') {
                    r.event_kind = RuleEventKind::InteractDrag;
                    const std::string iname = TrimCopy(std::string_view(on_str).substr(14, on_str.size() - 15));
                    r.event_interact_index = interact_lookup(iname);
                    if (r.event_interact_index < 0) {
                        out_program.diagnostics.push_back({sec.line, sec.name, "Unknown interact handle in interact.drag: " + iname});
                        continue;
                    }
                } else if (StartsWithIgnoreCase(on_str, "interact.release(") && on_str.back() == ')') {
                    r.event_kind = RuleEventKind::InteractRelease;
                    const std::string iname = TrimCopy(std::string_view(on_str).substr(17, on_str.size() - 18));
                    r.event_interact_index = interact_lookup(iname);
                    if (r.event_interact_index < 0) {
                        out_program.diagnostics.push_back({sec.line, sec.name, "Unknown interact handle in interact.release: " + iname});
                        continue;
                    }
                } else {
                    out_program.diagnostics.push_back({sec.line, sec.name, "Unsupported on= event: " + on_str});
                    continue;
                }
            }

            std::string err;
            if (!CompileExpression(sec.GetString("where"), var_lookup, nullptr, r.where_expr, err, interact_lookup, anim_lookup)) {
                out_program.diagnostics.push_back({sec.line, sec.name, "Rule where expr error: " + err});
                continue;
            }
            if (!CompileExpression(sec.GetString("when"), var_lookup, nullptr, r.when_expr, err, interact_lookup, anim_lookup)) {
                out_program.diagnostics.push_back({sec.line, sec.name, "Rule when expr error: " + err});
                continue;
            }
            if (const auto* do_e = sec.FindFirst("do")) {
                std::vector<std::string> lines = do_e->multiline;
                if (!do_e->value.empty()) lines.insert(lines.begin(), do_e->value);
                r.inline_action.section_id = sec.name;
                r.inline_action.id = sec.name;
                if (!CompileActionBlock(lines, do_e->line, sec.name, out_program,
                                        r.inline_action, out_program.diagnostics)) {
                    continue;
                }
                for (const auto& ins : r.inline_action.code) {
                    if (ins.op == ActionOpCode::SimulatePhysics) {
                        r.simulate_profile_index = static_cast<int>(ins.target_idx);
                    }
                }
            }
            out_program.rules.push_back(std::move(r));
        } else if (StartsWithIgnoreCase(sec.name, "UIWidget")) {
            UiWidgetMountDecl w;
            w.section_id = sec.name;
            w.id = StripPrefixIgnoreCase(sec.name, "UIWidget");
            w.widget_class_path = NormalizeUePath(sec.GetString("widget"));
            if (w.widget_class_path.empty()) {
                out_program.diagnostics.push_back({sec.line, sec.name, "[UIWidget*] missing required 'widget=/Game/..._C'"});
                continue;
            }
            w.mode = ParseUiMountMode(sec.GetString("mode", "tab_content"));
            w.priority = sec.GetInt("priority", 0);
            w.z_order = sec.GetInt("z_order", w.mode == UiMountMode::Shell ? 99999 : 99990);
            w.hotkey = ParseKeyBinding(sec.GetString("key", "None"), sec.GetString("modifier", "None"));
            if (const auto* ie = sec.FindFirst("input")) {
                w.input_mode = ParseUiInputMode(ie->value);
            } else if (w.mode == UiMountMode::Shell) {
                w.input_mode = UiInputMode::Modal;
            } else if (w.mode == UiMountMode::Overlay) {
                w.input_mode = w.hotkey.IsBound() ? UiInputMode::Cursor : UiInputMode::Passthrough;
            } else {
                w.input_mode = UiInputMode::None;
            }
            w.mount_bone = sec.GetString("mount_bone");
            const auto off_nums = SplitTrimmed(sec.GetString("offset"), ',');
            for (size_t i = 0; i < off_nums.size() && i < 9; ++i) {
                double v = 0.0;
                if (TryParseDouble(off_nums[i], v)) w.offset[i] = static_cast<float>(v);
            }

            std::string err;
            if (!CompileExpression(sec.GetString("visible"), var_lookup, nullptr, w.visible_expr, err, interact_lookup, anim_lookup)) {
                out_program.diagnostics.push_back({sec.line, sec.name, "UIWidget visible expr error: " + err});
                continue;
            }

            // Compile zero-Blueprint child widget auto-bindings: bind.<ChildWidgetName>=<command|$var>
            bool w_ok = true;
            for (const auto& e : sec.entries) {
                if (!StartsWithIgnoreCase(e.key, "bind.") || e.key.size() <= 5) continue;
                UiWidgetControlBinding b;
                b.child_widget_name = TrimCopy(std::string_view(e.key).substr(5));
                const std::string rhs = TrimCopy(e.value);
                if (rhs.empty()) {
                    out_program.diagnostics.push_back({e.line, sec.name, "Empty UIWidget bind target for " + b.child_widget_name});
                    w_ok = false;
                    continue;
                }
                if (rhs[0] == '$') {
                    const int pidx = out_program.FindVar(rhs);
                    if (pidx < 0) {
                        out_program.diagnostics.push_back({e.line, sec.name, "Unknown variable in UIWidget bind: " + rhs});
                        w_ok = false;
                        continue;
                    }
                    b.op = UiWidgetBindOp::BindVar;
                    b.target_index = pidx;
                } else if (StartsWithIgnoreCase(rhs, "cycle ")) {
                    const std::string gid = ToLowerAscii(TrimCopy(std::string_view(rhs).substr(6)));
                    const auto git = out_program.group_to_index.find(gid);
                    if (git == out_program.group_to_index.end()) {
                        out_program.diagnostics.push_back({e.line, sec.name, "Unknown toggle group in bind: " + gid});
                        w_ok = false;
                        continue;
                    }
                    b.op = UiWidgetBindOp::CycleGroup;
                    b.target_index = git->second;
                } else if (StartsWithIgnoreCase(rhs, "set_group ")) {
                    const std::string rest = TrimCopy(std::string_view(rhs).substr(10));
                    const size_t sp = rest.find_first_of(" \t");
                    int sidx = 0;
                    if (sp == std::string::npos || !TryParseInt(std::string_view(rest).substr(sp + 1), sidx)) {
                        out_program.diagnostics.push_back({e.line, sec.name, "Expected 'set_group <group_id> <state_index>'"});
                        w_ok = false;
                        continue;
                    }
                    const std::string gid = ToLowerAscii(TrimCopy(std::string_view(rest).substr(0, sp)));
                    const auto git = out_program.group_to_index.find(gid);
                    if (git == out_program.group_to_index.end()) {
                        out_program.diagnostics.push_back({e.line, sec.name, "Unknown toggle group in set_group bind: " + gid});
                        w_ok = false;
                        continue;
                    }
                    b.op = UiWidgetBindOp::SetGroupState;
                    b.target_index = git->second;
                    b.sub_index = sidx;
                } else if (StartsWithIgnoreCase(rhs, "set ")) {
                    const std::string rest = TrimCopy(std::string_view(rhs).substr(4));
                    const size_t sp = rest.find_first_of(" \t=");
                    double val = 0.0;
                    if (sp == std::string::npos) {
                        out_program.diagnostics.push_back({e.line, sec.name, "Expected 'set $var <value>'"});
                        w_ok = false;
                        continue;
                    }
                    const std::string vn = TrimCopy(std::string_view(rest).substr(0, sp));
                    std::string vstr = TrimCopy(std::string_view(rest).substr(sp + 1));
                    if (!vstr.empty() && vstr[0] == '=') vstr = TrimCopy(std::string_view(vstr).substr(1));
                    const int pidx = out_program.FindVar(vn);
                    if (pidx < 0 || !TryParseDouble(vstr, val)) {
                        out_program.diagnostics.push_back({e.line, sec.name, "Invalid variable or value in set bind: " + rhs});
                        w_ok = false;
                        continue;
                    }
                    b.op = UiWidgetBindOp::SetVar;
                    b.target_index = pidx;
                    b.const_value = val;
                } else if (StartsWithIgnoreCase(rhs, "call ") || StartsWithIgnoreCase(rhs, "action ")) {
                    const size_t plen = StartsWithIgnoreCase(rhs, "call ") ? 5 : 7;
                    const std::string target = TrimCopy(std::string_view(rhs).substr(plen));
                    auto ait = out_program.action_to_index.find(ToLowerAscii(target));
                    if (ait == out_program.action_to_index.end()) {
                        ait = out_program.action_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(target, "Action")));
                    }
                    if (ait == out_program.action_to_index.end()) {
                        out_program.diagnostics.push_back({e.line, sec.name, "Unknown action in bind: " + target});
                        w_ok = false;
                        continue;
                    }
                    b.op = UiWidgetBindOp::RunAction;
                    b.target_index = ait->second;
                } else if (StartsWithIgnoreCase(rhs, "play ") || StartsWithIgnoreCase(rhs, "stop ")) {
                    const bool is_play = StartsWithIgnoreCase(rhs, "play ");
                    const std::string target = TrimCopy(std::string_view(rhs).substr(5));
                    auto ait = out_program.anim_to_index.find(ToLowerAscii(target));
                    if (ait == out_program.anim_to_index.end()) {
                        ait = out_program.anim_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(target, "Animation")));
                    }
                    if (ait == out_program.anim_to_index.end()) {
                        out_program.diagnostics.push_back({e.line, sec.name, "Unknown animation in bind: " + target});
                        w_ok = false;
                        continue;
                    }
                    b.op = is_play ? UiWidgetBindOp::PlayAnim : UiWidgetBindOp::StopAnim;
                    b.target_index = ait->second;
                } else if (EqualsIgnoreCase(rhs, "reset")) {
                    b.op = UiWidgetBindOp::ResetMod;
                } else {
                    out_program.diagnostics.push_back({e.line, sec.name, "Unsupported UIWidget bind command: " + rhs});
                    w_ok = false;
                    continue;
                }
                w.bindings.push_back(std::move(b));
            }
            if (!w_ok) continue;

            const int widx = static_cast<int>(out_program.ui_widgets.size());
            out_program.ui_widget_to_index[ToLowerAscii(w.id)] = widx;
            out_program.ui_widget_to_index[ToLowerAscii(w.section_id)] = widx;
            out_program.ui_widgets.push_back(std::move(w));
            if (out_program.ui_widgets.back().hotkey.IsBound()) {
                KeyBindingDecl kb;
                kb.section_id = "uiwidget:" + out_program.ui_widgets.back().id;
                kb.binding = out_program.ui_widgets.back().hotkey;
                kb.trigger = KeyTriggerType::Press;
                kb.ui_widget_index = widx;
                out_program.key_bindings.push_back(std::move(kb));
            }
        } else if (StartsWithIgnoreCase(sec.name, "UI")) {
            UiNodeDecl u;
            u.section_id = sec.name;
            u.parent_id = sec.GetString("parent");
            u.order = sec.GetInt("order", 0);
            u.label = sec.GetString("label");
            CollectLocalizedAlts(sec, "label", u.label_i18n);
            u.icon = sec.GetString("icon");
            const std::string t = ToLowerAscii(sec.GetString("type", "auto"));
            if (t == "group") u.type = UiWidgetType::Group;
            else if (t == "row") u.type = UiWidgetType::Row;
            else if (t == "tabs") u.type = UiWidgetType::Tabs;
            else if (t == "tab") u.type = UiWidgetType::Tab;
            else if (t == "card") u.type = UiWidgetType::Card;
            else if (t == "switch") u.type = UiWidgetType::Switch;
            else if (t == "pills") u.type = UiWidgetType::Pills;
            else if (t == "slider") u.type = UiWidgetType::Slider;
            else if (t == "number") u.type = UiWidgetType::Number;
            else if (t == "checkbox") u.type = UiWidgetType::Checkbox;
            else if (t == "button") u.type = UiWidgetType::Button;
            else if (t == "text") u.type = UiWidgetType::Text;
            if (const auto* ve = sec.FindFirst("variable")) {
                u.param_index = out_program.FindVar(ve->value);
                if (u.param_index < 0) {
                    out_program.diagnostics.push_back({ve->line, sec.name, "Unknown UI variable: " + ve->value});
                    continue;
                }
            }
            if (const auto* ae = sec.FindFirst("action")) {
                auto it = out_program.action_to_index.find(ToLowerAscii(ae->value));
                if (it == out_program.action_to_index.end()) {
                    it = out_program.action_to_index.find(ToLowerAscii(StripPrefixIgnoreCase(ae->value, "Action")));
                }
                if (it == out_program.action_to_index.end()) {
                    out_program.diagnostics.push_back({ae->line, sec.name, "Unknown UI action: " + ae->value});
                    continue;
                }
                u.action_index = it->second;
            }
            std::string err;
            if (!CompileExpression(sec.GetString("visible"), var_lookup, nullptr, u.visible_expr, err, interact_lookup, anim_lookup)) {
                out_program.diagnostics.push_back({sec.line, sec.name, "UI visible expr error: " + err});
                continue;
            }
            if (!CompileExpression(sec.GetString("enabled"), var_lookup, nullptr, u.enabled_expr, err, interact_lookup, anim_lookup)) {
                out_program.diagnostics.push_back({sec.line, sec.name, "UI enabled expr error: " + err});
                continue;
            }
            out_program.ui_nodes.push_back(std::move(u));
        }
    }

    if (!out_program.diagnostics.empty()) return false;
    if (!TopoSortDerivedParameters(out_program)) return false;
    if (!ValidateActionCallAcyclic(out_program, out_program.diagnostics)) return false;

    // Follow derived and spring dependencies once at compile time. Ordinary
    // slider springs remain shared even in a mod containing a draggable bone.
    if (!out_program.interacts.empty() && !out_program.springs.empty()) {
        std::vector<bool> local(out_program.parameters.size());
        auto reads_local = [&](const CompiledExpression& expr) {
            for (const auto& ins : expr.code) if (ins.op == ExprOpCode::LoadInteract) return true;
            for (auto i : expr.referenced_vars) if (i < local.size() && local[i]) return true;
            return false;
        };
        bool changed;
        do {
            changed = false;
            for (int i : out_program.derived_eval_order) {
                if (!local[i] && reads_local(out_program.parameters[i].derived_expr)) {
                    local[i] = true;
                    changed = true;
                }
            }
            for (auto& sp : out_program.springs) {
                if (!sp.uses_interaction && reads_local(sp.input_expr)) {
                    local[sp.param_index] = sp.uses_interaction = true;
                    changed = true;
                }
            }
        } while (changed);
    }
    out_program.uses_pointer_or_interact = DetectPointerUsage(out_program);

    // Build Compile-Time Reverse Dependency DAG:
    //   1) var_to_derived_deps[v]: exact topologically sorted derived subset affected by $v
    //   2) var_to_dirty_domains[v]: exact kDom* bitmask directly or transitively affected by $v
    //   3) var_to_param_rules[v]: O(1) ParameterChanged rule index
    //   4) has_global_physics_rules: true ONLY when a global-scope physics rule exists
    {
        const size_t nvars = out_program.parameters.size();
        const size_t nanims = out_program.animations.size();
        out_program.var_to_derived_deps.assign(nvars, {});
        out_program.var_to_dirty_domains.assign(nvars, 0u);
        out_program.var_to_param_rules.assign(nvars, {});
        out_program.anim_to_dirty_domains.assign(nanims, 0u);
        out_program.anim_uses_time_consumer.assign(nanims, 0u);
        out_program.has_anim_state_consumers = false;
        out_program.has_anim_time_consumers = false;
        out_program.interact_dirty_domains = 0u;
        out_program.has_global_physics_rules = false;

        std::vector<std::vector<int>> direct_rev(nvars);
        for (int dep : out_program.derived_eval_order) {
            if (dep < 0 || static_cast<size_t>(dep) >= nvars) continue;
            for (uint16_t rv : out_program.parameters[static_cast<size_t>(dep)].derived_expr.referenced_vars) {
                if (rv < nvars) direct_rev[rv].push_back(dep);
            }
        }

        std::vector<int> topo_rank(nvars, -1);
        for (size_t r = 0; r < out_program.derived_eval_order.size(); ++r) {
            const int d = out_program.derived_eval_order[r];
            if (d >= 0 && static_cast<size_t>(d) < nvars) topo_rank[static_cast<size_t>(d)] = static_cast<int>(r);
        }
        std::vector<uint8_t> visited(nvars, 0);
        std::vector<int> bfs;
        bfs.reserve(32);
        for (size_t v = 0; v < nvars; ++v) {
            if (direct_rev[v].empty()) continue;
            bfs.clear();
            for (int d : direct_rev[v]) {
                if (!visited[static_cast<size_t>(d)]) {
                    visited[static_cast<size_t>(d)] = 1;
                    bfs.push_back(d);
                }
            }
            for (size_t q = 0; q < bfs.size(); ++q) {
                const int cur = bfs[q];
                for (int nxt : direct_rev[static_cast<size_t>(cur)]) {
                    if (!visited[static_cast<size_t>(nxt)]) {
                        visited[static_cast<size_t>(nxt)] = 1;
                        bfs.push_back(nxt);
                    }
                }
            }
            std::sort(bfs.begin(), bfs.end(), [&](int a, int b) {
                return topo_rank[static_cast<size_t>(a)] < topo_rank[static_cast<size_t>(b)];
            });
            out_program.var_to_derived_deps[v] = bfs;
            for (int d : bfs) visited[static_cast<size_t>(d)] = 0;
        }

        auto expr_uses_interact = [](const CompiledExpression& e) -> bool {
            for (const auto& ins : e.code) {
                if (ins.op == ExprOpCode::LoadInteract) return true;
            }
            return false;
        };
        auto record_expr_anim = [&](const CompiledExpression& e, uint32_t dom) {
            for (const auto& ins : e.code) {
                if (ins.op == ExprOpCode::LoadAnim && ins.arg < nanims) {
                    out_program.anim_to_dirty_domains[ins.arg] |= dom;
                    out_program.has_anim_state_consumers = true;
                    const auto f = static_cast<AnimFieldId>(ins.arg2);
                    if (f == AnimFieldId::Progress || f == AnimFieldId::Time) {
                        out_program.anim_uses_time_consumer[ins.arg] = 1u;
                        out_program.has_anim_time_consumers = true;
                    }
                }
            }
        };
        auto mark_expr_dom = [&](const CompiledExpression& e, uint32_t dom) {
            for (uint16_t rv : e.referenced_vars) {
                if (rv < nvars) out_program.var_to_dirty_domains[rv] |= dom;
            }
            if (expr_uses_interact(e)) out_program.interact_dirty_domains |= dom;
            record_expr_anim(e, dom);
        };

        for (const auto& g : out_program.toggle_groups) {
            if (g.param_index < 0 || static_cast<size_t>(g.param_index) >= nvars) continue;
            uint32_t dm = kDomSections;
            for (const auto& st : g.states) {
                if (!st.mat_assets.empty() || !st.mat_textures.empty() || !st.mat_scalars.empty() ||
                    !st.mat_opacities.empty()) {
                    dm |= kDomMaterials;
                }
                if (!st.morph_links.empty()) dm |= kDomMorphs;
                if (!st.physics_links.empty()) dm |= kDomPhysics;
                if (!st.attach_links.empty()) dm |= kDomAttachments;
            }
            out_program.var_to_dirty_domains[static_cast<size_t>(g.param_index)] |= dm;
        }
        for (const auto& sr : out_program.section_rules) mark_expr_dom(sr.visible_expr, kDomSections);
        for (const auto& m : out_program.morph_bindings) {
            if (m.param_index >= 0 && static_cast<size_t>(m.param_index) < nvars) {
                out_program.var_to_dirty_domains[static_cast<size_t>(m.param_index)] |= kDomMorphs;
            }
            mark_expr_dom(m.value_expr, kDomMorphs);
        }
        for (const auto& av : out_program.anim_vars) {
            mark_expr_dom(av.when_expr, kDomMorphs);
            if (av.is_vector) {
                for (const auto& ve : av.vec_exprs) mark_expr_dom(ve, kDomMorphs);
            } else {
                mark_expr_dom(av.value_expr, kDomMorphs);
            }
        }
        for (const auto& mo : out_program.material_overrides) {
            mark_expr_dom(mo.when_expr, kDomMaterials);
            if (mo.has_opacity) mark_expr_dom(mo.opacity_expr, kDomMaterials);
            if (mo.has_translucent_mode_expr) mark_expr_dom(mo.translucent_mode_expr, kDomMaterials);
            for (const auto& sc : mo.scalars) mark_expr_dom(sc.value_expr, kDomMaterials);
            for (const auto& vc : mo.vectors) {
                for (const auto& re : vc.rgba_exprs) mark_expr_dom(re, kDomMaterials);
            }
        }
        for (const auto& sb : out_program.stamp_buffers) {
            mark_expr_dom(sb.when_expr, kDomMaterials);
        }
        for (const auto& mpc : out_program.mpc_overrides) {
            mark_expr_dom(mpc.when_expr, kDomMpc);
            for (const auto& sc : mpc.scalars) mark_expr_dom(sc.value_expr, kDomMpc);
            for (const auto& vc : mpc.vectors) {
                for (const auto& re : vc.rgba_exprs) mark_expr_dom(re, kDomMpc);
            }
        }
        for (const auto& pl : out_program.physics_layers) mark_expr_dom(pl.when_expr, kDomPhysics);
        for (const auto& pp : out_program.physics_profiles) {
            mark_expr_dom(pp.damping_expr, kDomPhysics);
            mark_expr_dom(pp.stiffness_expr, kDomPhysics);
            mark_expr_dom(pp.world_damping_expr, kDomPhysics);
            mark_expr_dom(pp.world_damping_rot_expr, kDomPhysics);
            mark_expr_dom(pp.preview_world_damping_expr, kDomPhysics);
            mark_expr_dom(pp.limit_angle_expr, kDomPhysics);
            mark_expr_dom(pp.radius_expr, kDomPhysics);
            if (pp.has_alpha_expr) mark_expr_dom(pp.alpha_expr, kDomPhysics);
            if (pp.has_gravity_z_expr) mark_expr_dom(pp.gravity_z_expr, kDomPhysics);
            if (pp.has_dummy_bone_length_expr) mark_expr_dom(pp.dummy_bone_length_expr, kDomPhysics);
            if (pp.has_wind_scale_expr) mark_expr_dom(pp.wind_scale_expr, kDomPhysics);
            if (pp.has_enable_wind_expr) mark_expr_dom(pp.enable_wind_expr, kDomPhysics);
            if (pp.has_teleport_distance_expr) mark_expr_dom(pp.teleport_distance_expr, kDomPhysics);
            mark_expr_dom(pp.unlock_excluded_expr, kDomPhysics);
            if (pp.has_allow_when_disabled_expr) mark_expr_dom(pp.allow_when_disabled_expr, kDomPhysics);
        }
        for (size_t ri = 0; ri < out_program.rules.size(); ++ri) {
            const auto& r = out_program.rules[ri];
            if (r.event_kind == RuleEventKind::ParameterChanged &&
                r.event_param_index >= 0 && static_cast<size_t>(r.event_param_index) < nvars) {
                out_program.var_to_param_rules[static_cast<size_t>(r.event_param_index)].push_back(ri);
            }
            if (r.simulate_profile_index >= 0) {
                if (r.scope == RuleScope::Global) out_program.has_global_physics_rules = true;
                mark_expr_dom(r.when_expr, kDomPhysics);
                mark_expr_dom(r.where_expr, kDomPhysics);
            }
        }
        for (const auto& at : out_program.attachments) {
            mark_expr_dom(at.visible_expr, kDomAttachments);
            mark_expr_dom(at.speed_expr, kDomAttachments);
            for (const auto& ns : at.niagara_scalars) mark_expr_dom(ns.value_expr, kDomAttachments);
            for (const auto& nv : at.niagara_vectors) {
                for (const auto& ve : nv.xyz_exprs) mark_expr_dom(ve, kDomAttachments);
            }
            for (const auto& nc : at.niagara_colors) {
                for (const auto& ce : nc.rgba_exprs) mark_expr_dom(ce, kDomAttachments);
            }
            for (const auto& ms : at.niagara_override.mat_scalars) {
                mark_expr_dom(ms.value_expr, kDomAttachments);
            }
            for (const auto& mc : at.niagara_override.mat_colors) {
                for (const auto& ce : mc.rgba_exprs) mark_expr_dom(ce, kDomAttachments);
            }
            if (at.niagara_ground_trace.enabled && at.niagara_ground_trace.has_offset_expr) {
                for (const auto& oe : at.niagara_ground_trace.offset_exprs) mark_expr_dom(oe, kDomAttachments);
            }
        }
        for (const auto& anim : out_program.animations) {
            if (!anim.ue_asset_path.empty() || !anim.sync_anims.empty()) {
                mark_expr_dom(anim.speed_expr, kDomAnimations);
                mark_expr_dom(anim.when_expr, kDomAnimations);
            }
        }

        bool dom_prop = true;
        while (dom_prop) {
            dom_prop = false;
            for (size_t v = 0; v < nvars; ++v) {
                for (int dep : out_program.var_to_derived_deps[v]) {
                    if (dep >= 0 && static_cast<size_t>(dep) < nvars) {
                        const uint32_t ddom = out_program.var_to_dirty_domains[static_cast<size_t>(dep)];
                        if ((out_program.var_to_dirty_domains[v] & ddom) != ddom) {
                            out_program.var_to_dirty_domains[v] |= ddom;
                            dom_prop = true;
                        }
                    }
                }
            }
            for (const auto& sp : out_program.springs) {
                if (sp.param_index < 0 || static_cast<size_t>(sp.param_index) >= nvars) continue;
                const uint32_t sp_dom = out_program.var_to_dirty_domains[static_cast<size_t>(sp.param_index)];
                if (sp_dom == 0u) continue;
                if (sp.uses_interaction && (out_program.interact_dirty_domains & sp_dom) != sp_dom) {
                    out_program.interact_dirty_domains |= sp_dom;
                    dom_prop = true;
                }
                for (uint16_t rv : sp.input_expr.referenced_vars) {
                    if (rv < nvars && (out_program.var_to_dirty_domains[rv] & sp_dom) != sp_dom) {
                        out_program.var_to_dirty_domains[rv] |= sp_dom;
                        dom_prop = true;
                    }
                }
                record_expr_anim(sp.input_expr, sp_dom);
            }
        }
        for (int dep : out_program.derived_eval_order) {
            if (dep >= 0 && static_cast<size_t>(dep) < nvars) {
                const uint32_t ddom = out_program.var_to_dirty_domains[static_cast<size_t>(dep)];
                if (expr_uses_interact(out_program.parameters[static_cast<size_t>(dep)].derived_expr)) {
                    out_program.interact_dirty_domains |= ddom;
                }
                record_expr_anim(out_program.parameters[static_cast<size_t>(dep)].derived_expr, ddom);
            }
        }
    }

    out_program.valid = out_program.diagnostics.empty();
    return out_program.valid;
}

} // namespace spf
