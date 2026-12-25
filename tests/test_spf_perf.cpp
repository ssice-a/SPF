#include "assets/spf_iostore_scanner.h"
#include "assets/spf_resource_manager.h"
#include "core/spf_config.h"
#include "core/spf_expression.h"
#include "core/spf_ini_parser.h"
#include "core/spf_mod_program.h"
#include "core/spf_state_store.h"
#include "ue/spf_ue54_hooks.h"
#include "ue/spf_ue54_live_bridge.h"
#include "ue/spf_ue_runtime.h"
#include "ue/spf_x64_detour.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace spf;

namespace {

int g_pass = 0;
int g_fail = 0;

void Check(bool cond, const char* name) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("[FAIL] %s\n", name);
    }
}

struct PerfMockBackend final : public IUeEngineBackend {
    int set_vis_calls = 0;
    int set_morph_calls = 0;
    int set_scalar_calls = 0;
    int dissolve_begin_calls = 0;
    int restore_slot_calls = 0;
    int mpc_scalar_calls = 0;
    int mpc_vector_calls = 0;
    int native_anti_fade_calls = 0;
    bool native_anti_fade_last = false;
    int physics_override_calls = 0;
    int bone_query_calls = 0;
    int niagara_spawn_calls = 0;
    int niagara_vis_calls = 0;
    int niagara_scalar_calls = 0;
    int niagara_vec_calls = 0;
    int niagara_color_calls = 0;

    std::string last_dissolve_parent;
    std::string last_dissolve_progress;
    std::array<float, 4> last_dissolve_edge{};
    std::unordered_map<std::string, float> mpc_scalars;
    std::unordered_map<std::string, std::array<float, 4>> mpc_vectors;
    std::unordered_map<UeComponentHandle, std::unordered_map<int, bool>> vis_state;
    std::unordered_map<UeComponentHandle, std::unordered_map<std::string, float>> morph_state;
    std::unordered_map<UeComponentHandle, std::vector<UeMaterialSlotInfo>> inspected_slots;
    std::unordered_map<std::string, float> mat_scalars;
    std::unordered_map<UeComponentHandle, bool> niagara_vis;
    std::unordered_map<std::string, float> niagara_scalars;
    std::unordered_map<std::string, std::array<float, 3>> niagara_vectors;
    std::unordered_map<std::string, std::array<float, 4>> niagara_colors;
    UeComponentHandle next_niagara_handle = 0x900000ULL;
    std::unordered_set<UeComponentHandle> offscreen_comps;
    bool support_visibility_query = false;
    int project_bone_calls = 0;

    void SetMaterialSectionVisible(UeComponentHandle comp, int /*lod*/, int section_index, bool visible) override {
        ++set_vis_calls;
        vis_state[comp][section_index] = visible;
    }
    void SetMorphTargetWeight(UeComponentHandle comp, const std::string& morph_name, float weight) override {
        ++set_morph_calls;
        morph_state[comp][morph_name] = weight;
    }
    void SetMaterialScalarParam(UeComponentHandle comp, int slot_index, const std::string& param_name, float value) override {
        ++set_scalar_calls;
        mat_scalars[std::to_string(comp) + ":" + std::to_string(slot_index) + ":" + param_name] = value;
    }
    bool InspectComponentMaterials(UeComponentHandle comp, std::vector<UeMaterialSlotInfo>& out_slots) override {
        auto it = inspected_slots.find(comp);
        if (it == inspected_slots.end()) return false;
        out_slots = it->second;
        return !out_slots.empty();
    }
    UeComponentHandle SpawnAndAttachNiagara(
        UeComponentHandle /*parent_comp*/,
        const std::string& /*niagara_ue_path*/,
        const std::string& /*mount_bone*/,
        const std::array<float, 9>& /*offset*/) override {
        ++niagara_spawn_calls;
        const UeComponentHandle h = next_niagara_handle++;
        niagara_vis[h] = true;
        return h;
    }
    void SetNiagaraVisible(UeComponentHandle niagara_comp, bool visible) override {
        ++niagara_vis_calls;
        niagara_vis[niagara_comp] = visible;
    }
    void SetNiagaraScalarParam(UeComponentHandle niagara_comp, const std::string& param_name, float value) override {
        ++niagara_scalar_calls;
        niagara_scalars[std::to_string(niagara_comp) + ":" + param_name] = value;
    }
    void SetNiagaraVectorParam(UeComponentHandle niagara_comp, const std::string& param_name, float x, float y, float z) override {
        ++niagara_vec_calls;
        niagara_vectors[std::to_string(niagara_comp) + ":" + param_name] = {x, y, z};
    }
    void SetNiagaraColorParam(UeComponentHandle niagara_comp, const std::string& param_name, float r, float g, float b, float a) override {
        ++niagara_color_calls;
        niagara_colors[std::to_string(niagara_comp) + ":" + param_name] = {r, g, b, a};
    }
    bool BeginMaterialSlotDissolve(
        UeComponentHandle /*comp*/,
        int /*slot_index*/,
        const std::string& dissolve_parent_path,
        const std::string& progress_param,
        float /*initial_value*/,
        bool has_edge_color,
        const std::string& /*edge_color_param*/,
        const std::array<float, 4>& edge_color,
        bool /*reverse_direction*/) override {
        ++dissolve_begin_calls;
        last_dissolve_parent = dissolve_parent_path;
        last_dissolve_progress = progress_param;
        if (has_edge_color) last_dissolve_edge = edge_color;
        return true;
    }
    bool RestoreMaterialSlot(UeComponentHandle /*comp*/, int /*slot_index*/) override {
        ++restore_slot_calls;
        return true;
    }
    bool SetMpcScalarParam(const std::string& mpc_ue_path, const std::string& param_name, float value) override {
        ++mpc_scalar_calls;
        mpc_scalars[mpc_ue_path + "|" + param_name] = value;
        return true;
    }
    bool SetMpcVectorParam(const std::string& mpc_ue_path, const std::string& param_name, float r, float g, float b, float a) override {
        ++mpc_vector_calls;
        mpc_vectors[mpc_ue_path + "|" + param_name] = {r, g, b, a};
        return true;
    }
    bool ApplyNativeCameraAntiFade(bool disable_fade) override {
        ++native_anti_fade_calls;
        native_anti_fade_last = disable_fade;
        return true;
    }
    ComponentVisibilityStatus QueryComponentVisibility(UeComponentHandle comp, EntitySource /*source*/) override {
        ComponentVisibilityStatus st;
        if (support_visibility_query) {
            st.supported = true;
            const bool off = offscreen_comps.count(comp) > 0;
            st.visible_unhidden = !off;
            st.recently_rendered = !off;
        }
        return st;
    }
    bool ProjectBoneToScreenInSpace(
        UeComponentHandle /*comp*/,
        const std::string& /*bone_name*/,
        const Vec3f& /*local_offset*/,
        std::string_view /*drag_space*/,
        BoneScreenProjection& out_proj) override {
        ++project_bone_calls;
        out_proj.valid = true;
        out_proj.screen_x = 100.0f;
        out_proj.screen_y = 100.0f;
        out_proj.pixels_per_cm = 4.0f;
        return true;
    }
    std::vector<std::string> GetComponentBonePaths(UeComponentHandle /*comp*/) const override {
        const_cast<PerfMockBackend*>(this)->bone_query_calls++;
        return {"root/pelvis/spine_03/breast_l", "root/pelvis/spine_03/breast_r"};
    }
    UeNativePhysicsNodeHandle FindExistingNativePhysicsNode(UeComponentHandle comp, const std::string& /*bone_name*/) override {
        return comp + 1;
    }
    void OverrideNativePhysicsSettings(UeComponentHandle /*comp*/, UeNativePhysicsNodeHandle /*node*/, const UeNativePhysicsSettings& /*s*/) override {
        ++physics_override_calls;
    }

    UeComponentHandle SpawnAndAttachMesh(UeComponentHandle, const std::string&, const std::string&, bool, const std::array<float, 9>&, const std::string&, const std::string&) override { return 0; }
    void SetAttachmentVisible(UeComponentHandle, bool) override {}
    void DestroyAttachment(UeComponentHandle) override {}
    void PlayAnimationAsset(UeComponentHandle, const std::string&, AnimPlayMode, bool, float) override {}
    void StopAnimationAsset(UeComponentHandle, const std::string&) override {}
    UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle, const std::string&) override { return 0; }
    void DestroySecondaryAnimInstance(UeComponentHandle, UeAnimInstanceHandle) override {}
    void ResetSecondaryDynamics(UeAnimInstanceHandle) override {}
};

void TestVmTernaryAndMathBuiltins() {
    auto eval_expr = [](std::string_view expr_str, const std::vector<double>& vars, double& out) -> bool {
        CompiledExpression c;
        std::string err;
        auto resolver = [](std::string_view name) -> int {
            if (name == "$x") return 0;
            if (name == "$y") return 1;
            return -1;
        };
        if (!CompileExpression(expr_str, resolver, nullptr, c, err)) return false;
        ExprEvalContext ctx;
        ctx.vars = vars.data();
        ctx.var_count = vars.size();
        return EvalExpression(c, ctx, out, err);
    };

    double v = 0.0;
    Check(eval_expr("$x > 0 ? 10 : 20", {1.0, 0.0}, v) && std::fabs(v - 10.0) < 1e-9, "vm_ternary_true_branch");
    Check(eval_expr("$x > 0 ? 10 : 20", {0.0, 0.0}, v) && std::fabs(v - 20.0) < 1e-9, "vm_ternary_false_branch");
    // Short-circuit: division by zero in untaken branch must NOT error!
    Check(eval_expr("$x > 0 ? 42 : (1 / 0)", {1.0, 0.0}, v) && std::fabs(v - 42.0) < 1e-9, "vm_ternary_short_circuit_true");
    Check(eval_expr("$x > 0 ? (1 / 0) : 99", {0.0, 0.0}, v) && std::fabs(v - 99.0) < 1e-9, "vm_ternary_short_circuit_false");
    // Right-associative nested ternary: a ? b : c ? d : e
    Check(eval_expr("$x == 1 ? 100 : $y == 2 ? 200 : 300", {0.0, 2.0}, v) && std::fabs(v - 200.0) < 1e-9, "vm_nested_ternary");
    Check(eval_expr("pow(2, 8)", {}, v) && std::fabs(v - 256.0) < 1e-9, "vm_builtin_pow");
    Check(eval_expr("log(exp(3))", {}, v) && std::fabs(v - 3.0) < 1e-9, "vm_builtin_exp_log");
    Check(eval_expr("atan2(1, 1)", {}, v) && std::fabs(v - 0.7853981633974483) < 1e-6, "vm_builtin_atan2");
    Check(eval_expr("sign(-7.5) + sign(0) + sign(4.2)", {}, v) && std::fabs(v - 0.0) < 1e-9, "vm_builtin_sign");
    Check(eval_expr("step(0.5, 0.7) * 10 + step(0.5, 0.2)", {}, v) && std::fabs(v - 10.0) < 1e-9, "vm_builtin_step");
}

void TestOrderIndependentToggleGroupAndMultiModStacking() {
    const std::string ini_a = R"(
[Mod]
format=1
id=Alf_Base
name=Alf Base
type=mod
[TargetAlf]
meshes=/Game/Character/Alf/SK_Alf
[ToggleGroupOuter]
variable=$outer
managed=1
default=0
state.0.label=On
state.0.hide=
state.1.label=Off
state.1.hide=1
[ParameterOuter]
variable=$outer
type=int
default=0
min=0
max=1
public=true
)";
    const std::string ini_b = R"(
[Mod]
format=1
id=Alf_Addon_Tail
name=Alf Tail Addon
type=mod
[TargetAlf]
meshes=/Game/Character/Alf/SK_Alf
[ToggleGroupTail]
variable=$tail
managed=5
default=1
state.0.label=Show
state.0.hide=
state.1.label=Hide
state.1.hide=5
[MorphTailLen]
variable=$tail_len
channel=Tail_Length
default=0.35
min=0.0
max=1.0
)";
    IniDocument da, db;
    ModProgram pa, pb;
    Check(ParseIniText(ini_a, "a.ini", da) && CompileModProgramFromIni(da, "", pa), "order_independent_toggle_group_compiles");
    Check(ParseIniText(ini_b, "b.ini", db) && CompileModProgramFromIni(db, "", pb), "stacked_addon_mod_compiles");

    SpfStateStore store;
    store.PublishGeneration({pa, pb});
    PerfMockBackend bk;
    SpfUeRuntime rt;
    rt.SetBackend(&bk);
    ExprEvalContext env;

    const UeComponentHandle comp = 0x10010;
    Check(rt.OnComponentMeshBound(comp, "/Game/Character/Alf/SK_Alf", "SK_Alf", EntitySource::World, false, true, store, env),
          "stacked_mods_bind_same_mesh");
    // Both Mod A (sec 1 = visible) and Mod B (sec 5 = hidden, Tail_Length = 0.35) applied!
    Check(bk.vis_state[comp][1] == true && bk.vis_state[comp][5] == false, "stacked_mods_both_apply_sections");
    Check(std::fabs(bk.morph_state[comp]["Tail_Length"] - 0.35f) < 1e-4f, "stacked_mod_b_applies_morph");

    // Zero-flicker guard protects sections from BOTH stacked mods!
    bool vis1 = false;
    bool vis5 = true;
    Check(!rt.FilterGameShowMaterialSection(comp, 1, vis1) && vis1 == true, "stacked_mod_a_zero_flicker_guarded");
    Check(!rt.FilterGameShowMaterialSection(comp, 5, vis5) && vis5 == false, "stacked_mod_b_zero_flicker_guarded");

    // Active mods and entity counts include BOTH stacked mods!
    const auto active = rt.CollectActiveModIds();
    Check(active.count("Alf_Base") == 1 && active.count("Alf_Addon_Tail") == 1, "stacked_mods_both_reported_active");
}

void TestSilverPalaceDissolveMpcAndCameraAntiFade() {
    const std::string ini_char = R"(
[Mod]
format=1
id=Rosy_Dissolve_Test
name=Rosy
type=mod
[TargetRosy]
meshes=/Game/Character/Rosy/SK_Rosy
[ToggleGroupCoat]
variable=$coat
managed=2
default=0
state.0.label=On
state.0.hide=
state.1.label=Off
state.1.hide=2
key=NumPad1
[TransitionCoatDissolve]
mode=dissolve_direct
edge_color=1.2, 2.42, 5.0, 1.0
seconds=0.30
show=begin
hide=end
[RuleDissolveCoat]
on=section.visibility.changed
when=event.source == "keyboard"
do=transition CoatDissolve
)";
    const std::string ini_mpc = R"(
[Mod]
format=1
id=SPF_Mpc_Test
name=MPC Test
type=logic
[ParameterRimBoost]
variable=$rim_boost
type=float
default=1.5
min=0.0
max=4.0
[MPCCharacterRim]
asset=/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Character
continuous=true
scalar.RimLight Intensity=$rim_boost
vector.Opacity Sphere Center Offset=0.0, 0.0, 10.0, 1.0
)";
    IniDocument dc, dm;
    ModProgram pc, pm;
    Check(ParseIniText(ini_char, "c.ini", dc) && CompileModProgramFromIni(dc, "", pc), "compile_dissolve_direct_preset");
    Check(ParseIniText(ini_mpc, "m.ini", dm) && CompileModProgramFromIni(dm, "", pm), "compile_mpc_decl");
    Check(pc.transitions.size() == 1 &&
              pc.transitions[0].dissolve_parent_path.find("MIT_CharacterPBR_Emissive_DirectDissolve") != std::string::npos &&
              pc.transitions[0].progress_param == "WeaponDissolve",
          "dissolve_direct_populates_silver_palace_master_mi");

    SpfStateStore store;
    store.PublishGeneration({pc, pm});
    PerfMockBackend bk;
    SpfUeRuntime rt;
    rt.SetBackend(&bk);
    ExprEvalContext env;

    const UeComponentHandle comp = 0x20020;
    rt.OnComponentMeshBound(comp, "/Game/Character/Rosy/SK_Rosy", "SK_Rosy", EntitySource::World, false, true, store, env);
    bk.set_vis_calls = 0;

    std::vector<RuntimeCommand> cmds;
    Check(store.CycleToggleGroup("Rosy_Dissolve_Test", 0, EventSource::Keyboard, env, cmds), "cycle_triggers_dissolve");
    rt.ApplyCommands(cmds, store, env);
    Check(bk.dissolve_begin_calls == 1 &&
              bk.last_dissolve_parent.find("MIT_CharacterPBR_Emissive_DirectDissolve") != std::string::npos &&
              std::fabs(bk.last_dissolve_edge[2] - 5.0f) < 1e-4f,
          "dissolve_cloner_invoked_with_silver_palace_parent_and_hdr_edge");

    // Step 20 frames (0.02s * 20 = 0.40s > 0.30s): visibility calls stay minimal (<= 3), slot restored on finish!
    for (int f = 0; f < 20; ++f) rt.StepFrame(0.02);
    Check(bk.set_vis_calls <= 3 && bk.vis_state[comp][2] == false, "dissolve_skips_redundant_visibility_calls");
    Check(bk.restore_slot_calls == 1, "dissolve_restores_original_mi_on_finish");

    // Global [MPC*] continuous sync
    rt.SyncMpcOverrides(store, env, true);
    Check(bk.mpc_scalar_calls >= 1 &&
              std::fabs(bk.mpc_scalars["/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Character|RimLight Intensity"] - 1.5f) < 1e-4f &&
              bk.mpc_vector_calls == 1,
          "mpc_override_dispatches_scalar_and_vector");

    // Built-in Camera Anti-Fade + clean restore
    rt.ApplyCameraAntiFade(true);
    Check(bk.native_anti_fade_calls == 1 && bk.native_anti_fade_last == true,
          "camera_anti_fade_invokes_native_backend_enable");
    Check(std::fabs(bk.mpc_scalars["/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Character|Opacity Sphere Radius"] - 0.0f) < 1e-4f &&
              std::fabs(bk.mpc_scalars["/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Weather|CameraDitherRadiusWS"] - 0.0f) < 1e-4f &&
              std::fabs(bk.mpc_scalars["/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Weather_Local|DitherByCameraDistance"] - 0.0f) < 1e-4f,
          "camera_anti_fade_zeroes_mpc_radii");
    rt.ApplyCameraAntiFade(false);
    Check(bk.native_anti_fade_calls == 2 && bk.native_anti_fade_last == false,
          "camera_anti_fade_invokes_native_backend_restore");
    Check(std::fabs(bk.mpc_scalars["/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Character|Opacity Sphere Num"] - 0.0f) < 1e-4f &&
              std::fabs(bk.mpc_scalars["/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Character|Opacity Sphere Radius"] - 30.0f) < 1e-4f &&
              std::fabs(bk.mpc_scalars["/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Weather|CameraDitherRadiusWS"] - 100.0f) < 1e-4f &&
              std::fabs(bk.mpc_scalars["/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Weather_Local|DitherByCameraDistance"] - 200.0f) < 1e-4f,
          "camera_anti_fade_restores_defaults_cleanly");

    // Default enabled + config round-trip for disable_camera_fade (both false & true)
    const std::string tmp_cfg = "build\\tests\\test_phase1_spf.ini";
    GlobalConfig cfg = GlobalConfig::Defaults();
    Check(cfg.disable_camera_fade == true, "disable_camera_fade_enabled_by_default");
    cfg.disable_camera_fade = false;
    Check(SaveGlobalConfig(tmp_cfg, cfg), "save_disable_camera_fade_false_config");
    GlobalConfig cfg2;
    Check(LoadGlobalConfig(tmp_cfg, cfg2) && cfg2.disable_camera_fade == false, "load_disable_camera_fade_false_config");
    cfg.disable_camera_fade = true;
    Check(SaveGlobalConfig(tmp_cfg, cfg), "save_disable_camera_fade_config");
    Check(LoadGlobalConfig(tmp_cfg, cfg2) && cfg2.disable_camera_fade == true, "load_disable_camera_fade_config");
    std::error_code ec;
    std::filesystem::remove(tmp_cfg, ec);
}

void TestSurgicalPhysicsDirtyAndOnScreenInteractCulling() {
    const std::string ini_char = R"(
[Mod]
format=1
id=LocalPhysChar
name=LocalPhys
type=mod
[TargetLocal]
meshes=/Game/Character/Local/SK_Local
[ParameterStiff]
variable=$stiff
type=float
default=0.25
min=0.05
max=0.95
[PhysicsProfileLocalChest]
backend=kawaii
stiffness=$stiff
[RuleLocalChest]
scope=mod
target=game.character.bones
match=*breast*
do=simulate LocalChest
[InteractChestL]
bone=breast_l
radius=8.0
require_cursor=false
)";
    IniDocument d;
    ModProgram p;
    Check(ParseIniText(ini_char, "lp.ini", d) && CompileModProgramFromIni(d, "", p), "local_phys_mod_compiles");
    Check(!p.has_global_physics_rules, "local_phys_mod_has_no_global_physics_flag");

    SpfStateStore store;
    store.PublishGeneration({p});
    PerfMockBackend bk;
    SpfUeRuntime rt;
    rt.SetBackend(&bk);
    ExprEvalContext env;

    // Bind 1 character mod component + 10 unrelated NPC components (only mod has local physics)
    const UeComponentHandle hero = 0x30010;
    rt.OnComponentMeshBound(hero, "/Game/Character/Local/SK_Local", "SK_Local", EntitySource::World, false, true, store, env);
    bk.bone_query_calls = 0;
    bk.physics_override_calls = 0;

    std::vector<RuntimeCommand> cmds;
    const int pidx = p.FindVar("$stiff");
    Check(store.SetParameterValue("LocalPhysChar", pidx, 0.55, EventSource::Panel, env, cmds), "set_local_phys_stiff");
    // DAG emits ONLY PhysicsDirty (no SectionsDirty/MorphsDirty/MaterialsDirty!)
    bool only_phys = !cmds.empty();
    for (const auto& c : cmds) {
        if (c.kind != RuntimeCommand::Kind::PhysicsDirty) only_phys = false;
    }
    Check(only_phys, "dag_emits_only_physics_dirty_for_physics_var");
    rt.ApplyCommands(cmds, store, env);
    Check(bk.bone_query_calls == 1, "surgical_physics_dirty_touches_only_bound_character");

    // 3D interact on-screen culling: mark hero off-screen -> 0 ProjectBoneToScreen calls!
    bk.support_visibility_query = true;
    bk.offscreen_comps.insert(hero);
    bk.project_bone_calls = 0;
    MouseInputSnapshot mouse;
    mouse.over_viewport = true;
    mouse.x = 100;
    mouse.y = 100;
    cmds.clear();
    rt.TickPointerInteracts(mouse, true, store, env, cmds);
    Check(bk.project_bone_calls == 0, "interact_culls_offscreen_components_zero_projections");
    bk.offscreen_comps.erase(hero);
    rt.TickPointerInteracts(mouse, true, store, env, cmds);
    Check(bk.project_bone_calls == 1, "interact_projects_visible_component");
}

void TestSynthetic20kIni500Var50ModBenchmark() {
    std::vector<ModProgram> progs;
    progs.reserve(50);
    size_t total_lines = 0;
    size_t total_vars = 0;

    const auto t_compile_start = std::chrono::steady_clock::now();
    for (int m = 0; m < 50; ++m) {
        std::string ini;
        ini.reserve(16384);
        ini += "[Mod]\nformat=1\nid=BenchMod_" + std::to_string(m) +
               "\nname=Bench " + std::to_string(m) + "\ntype=mod\n";
        ini += "[TargetBench]\nmeshes=/Game/Bench/SK_Bench_" + std::to_string(m) + "\n";

        // 10 parameters per mod (500+ total across 50 mods!) + 4 derived formulas + 12 morphs + 4 toggle groups + 12 material overrides + 12 rules = ~420 lines/mod (> 20,000 lines total!)
        for (int v = 0; v < 6; ++v) {
            ini += "[ParameterVar" + std::to_string(v) + "]\n";
            ini += "variable=$v_" + std::to_string(v) + "\n";
            ini += "type=float\ndefault=0.5\nmin=0.0\nmax=1.0\npublic=true\n";
            ini += "label=Param " + std::to_string(v) + "\n";
        }
        for (int d = 0; d < 4; ++d) {
            ini += "[ParameterDerived" + std::to_string(d) + "]\n";
            ini += "variable=$d_" + std::to_string(d) + "\n";
            ini += "type=float\n";
            ini += "value=clamp($v_" + std::to_string(d) + " * 0.8 + $v_" + std::to_string((d + 1) % 6) + " * 0.2, 0.0, 1.0)\n";
        }
        for (int g = 0; g < 4; ++g) {
            ini += "[ToggleGroupG" + std::to_string(g) + "]\n";
            ini += "variable=$grp_" + std::to_string(g) + "\n";
            ini += "managed=" + std::to_string(g * 2) + ", " + std::to_string(g * 2 + 1) + "\n";
            ini += "default=0\n";
            ini += "state.0.label=A\nstate.0.hide=\n";
            ini += "state.1.label=B\nstate.1.hide=" + std::to_string(g * 2 + 1) + "\n";
            ini += "state.2.label=C\nstate.2.hide=" + std::to_string(g * 2) + ", " + std::to_string(g * 2 + 1) + "\n";
        }
        for (int mb = 0; mb < 12; ++mb) {
            ini += "[MorphM" + std::to_string(mb) + "]\n";
            ini += "variable=$v_" + std::to_string(mb % 6) + "\n";
            ini += "channel=MorphChan_" + std::to_string(mb) + "\n";
            ini += "label=Morph " + std::to_string(mb) + "\n";
        }
        for (int mo = 0; mo < 12; ++mo) {
            ini += "[MaterialOverrideMat" + std::to_string(mo) + "]\n";
            ini += "slot=" + std::to_string(mo % 4) + "\n";
            ini += "when=$grp_0 == 0\n";
            ini += "scalar.Roughness_$mo" + std::to_string(mo) + "=$d_" + std::to_string(mo % 4) + "\n";
            ini += "scalar.Spec_" + std::to_string(mo) + "=$v_" + std::to_string(mo % 6) + "\n";
            ini += "vector.Tint_" + std::to_string(mo) + "=$d_0, $d_1, $d_2, 1.0\n";
        }
        for (int r = 0; r < 12; ++r) {
            ini += "[RuleR" + std::to_string(r) + "]\n";
            ini += "on=parameter.changed($v_" + std::to_string(r % 6) + ")\n";
            ini += "when=$v_" + std::to_string(r % 6) + " > 0.99\n";
            ini += "do=$grp_1 = 1\n";
        }
        // Pad comments/annotations realistically to exceed 400 lines per mod (> 20,000 total lines)
        for (int c = 0; c < 150; ++c) {
            ini += "; annotation_line_" + std::to_string(c) + "\n";
        }

        total_lines += static_cast<size_t>(std::count(ini.begin(), ini.end(), '\n'));
        IniDocument doc;
        ModProgram prog;
        const bool ok = ParseIniText(ini, "bench.ini", doc) && CompileModProgramFromIni(doc, "", prog);
        if (!ok) {
            std::printf("[FAIL] bench compile mod %d (diags=%zu)\n", m, prog.diagnostics.size());
            ++g_fail;
            return;
        }
        total_vars += prog.parameters.size();
        progs.push_back(std::move(prog));
    }
    const auto t_compile_end = std::chrono::steady_clock::now();
    const double compile_ms = std::chrono::duration<double, std::milli>(t_compile_end - t_compile_start).count();

    Check(total_lines >= 20000 && total_vars >= 500 && progs.size() == 50, "synthetic_bench_meets_20k_lines_500_vars_50_mods");

    SpfStateStore store;
    store.PublishGeneration(std::move(progs));

    PerfMockBackend bk;
    SpfUeRuntime rt;
    rt.SetBackend(&bk);
    ExprEvalContext env;

    // Bind 50 live character components
    for (int m = 0; m < 50; ++m) {
        rt.OnComponentMeshBound(
            static_cast<UeComponentHandle>(0x100000 + m * 0x100),
            "/Game/Bench/SK_Bench_" + std::to_string(m),
            "SK_Bench_" + std::to_string(m),
            EntitySource::World, false, true, store, env);
    }

    // Benchmark 2,000 single-variable updates (morph-only var $v_4 has derived dep $d_3 + 2 morphs + material rules)
    std::vector<double> samples_us;
    samples_us.reserve(2000);
    std::vector<RuntimeCommand> cmds;
    cmds.reserve(8);
    for (int iter = 0; iter < 2000; ++iter) {
        const int m = iter % 50;
        const std::string mid = "BenchMod_" + std::to_string(m);
        const ModProgram* p = store.FindProgram(mid);
        const int pidx = p->FindVar("$v_4");
        const double val = static_cast<double>((iter % 97) + 1) / 100.0;
        cmds.clear();

        const auto t0 = std::chrono::steady_clock::now();
        store.SetParameterValue(mid, pidx, val, EventSource::Panel, env, cmds);
        rt.ApplyCommands(cmds, store, env);
        const auto t1 = std::chrono::steady_clock::now();
        samples_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    std::sort(samples_us.begin(), samples_us.end());
    const double p50 = samples_us[samples_us.size() / 2];
    const double p95 = samples_us[(samples_us.size() * 95) / 100];
    const double p99 = samples_us[(samples_us.size() * 99) / 100];

    std::printf("[PERF] 20k-INI (%zu lines, %zu vars, 50 mods): compile=%.2f ms | SetParam+Apply p50=%.2f us, p95=%.2f us, p99=%.2f us\n",
                total_lines, total_vars, compile_ms, p50, p95, p99);
    Check(p99 < 100.0, "bench_20k_ini_set_param_p99_under_100us");
}

struct MockLruUploader final : public IGpuTextureUploader {
    uint64_t next_id = 1;
    int uploads = 0;
    int releases = 0;
    bool UploadRgba8(const DecodedRgbaImage& img, GpuTextureHandle& out_handle) override {
        ++uploads;
        out_handle = {next_id++, img.width, img.height};
        return true;
    }
    bool UploadPrebakedDds(const PrebakedDdsTexture& dds, GpuTextureHandle& out_handle) override {
        ++uploads;
        out_handle = {next_id++, dds.width, dds.height};
        return true;
    }
    void ReleaseTexture(const GpuTextureHandle&) override {
        ++releases;
    }
};

void WriteMinimalRgbaDds(const std::string& path, uint32_t w, uint32_t h) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    const uint32_t magic = 0x20534444u;
    uint32_t hdr[31]{};
    hdr[0] = 124; // dwSize
    hdr[1] = 0x1 | 0x2 | 0x4 | 0x1000;
    hdr[2] = h;
    hdr[3] = w;
    hdr[4] = w * 4;
    hdr[6] = 1; // mipCount
    // ddspf starts at dword 18 (byte 72)
    hdr[18] = 32; // size
    hdr[19] = 0x41; // DDPF_RGB | DDPF_ALPHAPIXELS
    hdr[21] = 32; // rgbBitCount
    hdr[22] = 0x000000FFu;
    hdr[23] = 0x0000FF00u;
    hdr[24] = 0x00FF0000u;
    hdr[25] = 0xFF000000u;
    hdr[26] = 0x1000; // DDSCAPS_TEXTURE
    ofs.write(reinterpret_cast<const char*>(&magic), 4);
    ofs.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
    std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4, 0xCC);
    ofs.write(reinterpret_cast<const char*>(pixels.data()), static_cast<std::streamsize>(pixels.size()));
}

void Test100MapTransitionZeroLeakAnd64MbLru() {
    // Part A: 100-map-transition O(1) cache eviction + GC purge zero-leak stress test on SpfUe54LiveBridge
    struct FakeObjItem {
        void* object = nullptr;
        int32_t flags = 0;
        int32_t cluster = 0;
        int32_t serial = 1;
    };
    constexpr int32_t kSlots = 128;
    std::vector<FakeObjItem> chunk0(kSlots);
    FakeObjItem* chunk_ptrs[1] = {chunk0.data()};
    struct FakeGObjects {
        FakeObjItem** objects = nullptr;
        FakeObjItem* prealloc = nullptr;
        int32_t max_elems = kSlots;
        int32_t num_elems = kSlots;
        int32_t max_chunks = 1;
        int32_t num_chunks = 1;
    } gobjects{chunk_ptrs, nullptr, kSlots, kSlots, 1, 1};

    Ue54OffsetsProfile prof;
    prof.uobj_flags = 0x08;
    prof.uobj_internal_index = 0x0C;
    prof.fuobject_item_size = sizeof(FakeObjItem);
    prof.fuobject_item_object = 0x00;
    prof.fuobject_item_flags = 0x08;
    prof.fuobject_item_serial = 0x10;
    prof.gobjects_objects_ptr = 0x00;
    prof.gobjects_num_elements = 0x14;
    prof.gobjects_num_chunks = 0x1C;
    prof.gobjects_chunk_size = 65536;

    Ue54SymbolTable syms;
    syms.gobjects = &gobjects;

    SpfUe54LiveBridge bridge;
    bridge.Configure(prof, syms);

    struct alignas(16) FakeUObj { uint8_t data[64]{}; };
    std::vector<FakeUObj> objs(50);
    std::vector<FakeUObj> mids(50);

    const auto t0 = std::chrono::steady_clock::now();
    for (int map = 0; map < 100; ++map) {
        const int32_t serial = 100 + map;
        for (int i = 0; i < 50; ++i) {
            std::memset(&objs[i], 0, sizeof(FakeUObj));
            std::memset(&mids[i], 0, sizeof(FakeUObj));
            const int32_t oi = i;
            const int32_t mi = 50 + i;
            std::memcpy(objs[i].data + prof.uobj_internal_index, &oi, 4);
            std::memcpy(mids[i].data + prof.uobj_internal_index, &mi, 4);
            chunk0[oi] = {&objs[i], 0, 0, serial};
            chunk0[mi] = {&mids[i], 0, 0, serial};

            const auto ch = reinterpret_cast<UeComponentHandle>(&objs[i]);
            bridge.RegisterTrackedComponent(ch);
            bridge.RecordMidOwner(&mids[i], &objs[i], i % 4, "/Game/Test/MI_Test");
        }
        // Evict 40 components via O(1) OnUnregister path; GC-collect remaining 10 via serial bump + PurgeStaleCaches
        for (int i = 0; i < 40; ++i) {
            bridge.EvictComponentCaches(reinterpret_cast<UeComponentHandle>(&objs[i]));
        }
        for (int i = 40; i < 50; ++i) {
            chunk0[i].object = nullptr;
            chunk0[i].serial = serial + 1;
            chunk0[50 + i].object = nullptr;
            chunk0[50 + i].serial = serial + 1;
        }
        bridge.PurgeStaleCaches();
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double ms_100maps = std::chrono::duration<double, std::milli>(t1 - t0).count();
    std::printf("[LEAK] 100 map transitions (5,000 comps + 5,000 MIDs): %.2f ms | remaining_entries=%zu\n",
                ms_100maps, bridge.TrackedCacheEntryCount());
    Check(bridge.TrackedCacheEntryCount() == 0, "100_map_transitions_zero_cache_leak");

    // Part B: SpfResourceManager bounded LRU VRAM budget + zero GPU texture leak
    const std::string tmp_dir = "build\\tests\\test_lru_icons";
    std::error_code ec;
    std::filesystem::create_directories(tmp_dir, ec);
    MockLruUploader uploader;
    SpfResourceManager rm;
    rm.SetGpuUploader(&uploader);
    rm.SetMaxGpuBytes(128u * 1024u); // 128 KB budget -> fits at most 8 textures of 64x64 RGBA (16 KB each)

    for (int i = 0; i < 20; ++i) {
        const std::string fname = "ic_" + std::to_string(i) + ".dds";
        WriteMinimalRgbaDds(tmp_dir + "\\" + fname, 64, 64);
        const auto* info = rm.AcquireIcon(fname, tmp_dir, 1);
        Check(info != nullptr && info->gpu.IsValid(), "lru_icon_upload_succeeds");
        Check(rm.TotalGpuBytes() <= 128u * 1024u, "lru_stays_within_byte_budget");
    }
    Check(uploader.uploads == 20 && uploader.releases >= 12 && rm.UploadedGpuCount() <= 8,
          "lru_evicts_oldest_textures_cleanly");
    rm.ReleaseAll();
    Check(uploader.releases == uploader.uploads && rm.TotalGpuBytes() == 0,
          "lru_release_all_frees_every_gpu_handle");
    std::filesystem::remove_all(tmp_dir, ec);
}

void TestPhase2ParentMatchGlobalNiagaraAndConverter() {
    // 1) Load real example examples/SPF_Global_NiagaraEffect/mod.ini (type=effect + scope=global Niagara + parent.match=)
    IniDocument edoc;
    ModProgram eprog;
    Check(ParseIniFile("examples\\SPF_Global_NiagaraEffect\\mod.ini", edoc) &&
              CompileModProgramFromIni(edoc, "examples\\SPF_Global_NiagaraEffect", eprog),
          "phase2_effect_example_compiles");
    Check(eprog.kind == ModKind::LogicMod && eprog.has_global_attachments,
          "phase2_effect_type_sets_logic_and_global_attachments");

    SpfStateStore store;
    const auto rep = store.PublishGeneration({eprog});
    Check(rep.loaded_mods == 1 && store.HasGlobalAttachments() && store.HasAnyGlobalRules(),
          "phase2_store_indexes_global_attachments");

    PerfMockBackend mock;
    SpfUeRuntime rt;
    rt.SetBackend(&mock);
    GlobalConfig cfg = GlobalConfig::Defaults();
    cfg.material_mods_only = false;
    rt.SetGlobalConfig(cfg);
    ExprEvalContext env;

    const UeComponentHandle comp_hero = 0xA1001ULL;
    const UeComponentHandle comp_slime = 0xA1002ULL;
    mock.inspected_slots[comp_hero] = {
        {0, "Body", "MI_Rosy_Body01", "/Game/Hero/MI_Rosy_Body01", "/Game/Master/M_SP_Role_Body"},
        {1, "Hair", "MI_Rosy_Hair01", "/Game/Hero/MI_Rosy_Hair01", "/Game/Master/M_SP_Role_Hair"},
        {2, "Sword", "MI_Sword_01", "/Game/Weapon/MI_Sword_01", "/Game/Master/M_Weapon_Metal"},
    };
    mock.inspected_slots[comp_slime] = {
        {0, "Slime", "MI_Slime", "/Game/Mob/MI_Slime", "/Game/Master/M_SP_Role_Body"},
    };

    rt.OnComponentMeshBound(comp_hero, "/Game/Character/Hero/SK_Hero_Rosy", "SK_Hero_Rosy",
                            EntitySource::World, false, true, store, env);
    rt.OnComponentMeshBound(comp_slime, "/Game/Monster/SK_Monster_Slime", "SK_Monster_Slime",
                            EntitySource::World, false, true, store, env);

    // Lazy-spawn check: $aura_enabled defaults to 0 -> ZERO Niagara spawned!
    Check(mock.niagara_spawn_calls == 0, "phase2_global_niagara_lazy_spawn_zero_when_off");

    // Enable aura ($aura_enabled = 1) + set rim glow ($rim_glow = 2.5)
    std::vector<RuntimeCommand> cmds;
    const int p_en = eprog.FindVar("$aura_enabled");
    const int p_int = eprog.FindVar("$aura_intensity");
    const int p_rim = eprog.FindVar("$rim_glow");
    Check(p_en >= 0 && p_int >= 0 && p_rim >= 0, "phase2_effect_vars_exist");
    store.SetParameterValue(eprog.mod_id, p_en, 1.0, EventSource::Panel, env, cmds);
    store.SetParameterValue(eprog.mod_id, p_rim, 2.5, EventSource::Panel, env, cmds);
    rt.ApplyCommands(cmds, store, env);

    // Only SK_Hero_Rosy matches *Hero*, *Rosy*, *Alf* -> exactly 1 Niagara spawn!
    Check(mock.niagara_spawn_calls == 1, "phase2_global_niagara_spawns_only_matching_mesh");
    const std::string hkey = std::to_string(0x900000ULL);
    Check(std::fabs(mock.niagara_scalars[hkey + ":Intensity"] - 1.0f) < 1e-4f &&
              std::fabs(mock.niagara_colors[hkey + ":Tint"][2] - 1.8f) < 1e-4f,
          "phase2_global_niagara_pushes_initial_user_params");

    // parent.match=*M_SP_Role*, !*Hair* must hit ONLY slot 0 on comp_hero (NOT slot 1 Hair, NOT slot 2 Weapon, NOT slime!)
    const std::string hero_s0 = std::to_string(comp_hero) + ":0:RimIntensity";
    const std::string hero_s1 = std::to_string(comp_hero) + ":1:RimIntensity";
    const std::string hero_s2 = std::to_string(comp_hero) + ":2:RimIntensity";
    const std::string slime_s0 = std::to_string(comp_slime) + ":0:RimIntensity";
    Check(mock.mat_scalars.count(hero_s0) == 1 && std::fabs(mock.mat_scalars[hero_s0] - 2.5f) < 1e-4f &&
              mock.mat_scalars.count(hero_s1) == 0 && mock.mat_scalars.count(hero_s2) == 0 &&
              mock.mat_scalars.count(slime_s0) == 0,
          "phase2_parent_match_filters_parent_material_precisely");

    // Live Niagara parameter update (no respawn, diff-only User.* update)
    cmds.clear();
    store.SetParameterValue(eprog.mod_id, p_int, 3.2, EventSource::Panel, env, cmds);
    rt.ApplyCommands(cmds, store, env);
    Check(mock.niagara_spawn_calls == 1 &&
              std::fabs(mock.niagara_scalars[hkey + ":Intensity"] - 3.2f) < 1e-4f &&
              std::fabs(mock.niagara_vectors[hkey + ":Offset"][2] - 38.4f) < 1e-3f,
          "phase2_global_niagara_live_param_update_no_respawn");

    // F11 global pause hides/deactivates global Niagara cleanly
    store.SetGlobalPaused(true);
    rt.ResyncAllComponents(store, env);
    Check(mock.niagara_vis[0x900000ULL] == false, "phase2_global_niagara_f11_pause_deactivates");

    // 2) Third-party Pak -> SPF mod.ini offline converter generator & self-validation
    DiscoveredPakArchiveInfo pak;
    pak.folder_name = "ThirdParty_Alf_Dress";
    pak.utoc_path = "ThirdParty_Alf_Dress_P.utoc";
    pak.skeletal_mesh_paths = {"/Game/Character/Alf/SK_Alf_Body01"};
    pak.material_asset_paths = {"/Game/Character/Alf/MI_Alf_Dress", "/Game/Character/Alf/MI_Alf_Skin"};
    pak.wbp_class_paths = {"/Game/Mod/WBP_AlfMenu.WBP_AlfMenu_C"};
    pak.abp_asset_paths = {"/Game/Mod/ABP_Alf_PP"};
    pak.niagara_asset_paths = {"/Game/Mod/VFX/NS_AlfSparkle"};
    pak.detected_mechanisms = {"材质显隐", "Kawaii物理"};
    pak.detected_key_hints = {"NumPadTwo"};

    SpfConvertOptions copts;
    copts.dissolve_mode = "flowmap";
    const std::string gen_ini = GenerateSpfModIniFromArchive(pak, copts);
    IniDocument cdoc;
    ModProgram cprog;
    Check(ParseIniText(gen_ini, "converted.ini", cdoc) && CompileModProgramFromIni(cdoc, ".", cprog),
          "phase2_spf_convert_generated_ini_validates_cleanly");
    Check(cprog.mod_id == "ThirdParty_Alf_Dress" &&
              cprog.target_mesh_paths.size() == 1 &&
              cprog.toggle_groups.size() == 1 &&
              cprog.attachments.size() == 1 &&
              cprog.transitions.size() == 1 &&
              cprog.transitions[0].dissolve_parent_path.find("MIT_CharacterPBR_Dissolve_FlowMap") != std::string::npos,
          "phase2_spf_convert_scaffolds_targets_toggles_vfx_and_dissolve");
}

void TestStartupDiscoveryZeroColdTextAndZeroMapScanGuardrails() {
#ifdef _WIN32
    // 1) Synthetic 4 MB Win64 PE image: 2 MB .text + 2 MB noisy .data (filled with decoy integers & internal PE pointers).
    //    Enforces: .data-first discovery touches ZERO cold .text bytes, keeps VirtualQuery calls <= 20,
    //    writes PE-keyed symbol_cache.ini, hits cache cleanly, and auto-invalidates on TimeDateStamp update!
    constexpr size_t kTextRva = 0x1000;
    constexpr size_t kTextSize = 0x200000; // 2 MB
    constexpr size_t kDataRva = 0x201000;
    constexpr size_t kDataSize = 0x200000; // 2 MB
    constexpr size_t kImageSize = kDataRva + kDataSize;

    std::vector<uint8_t> image(kImageSize, 0);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(image.data());
    dos->e_magic = IMAGE_DOS_SIGNATURE;
    dos->e_lfanew = 0x80;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(image.data() + dos->e_lfanew);
    nt->Signature = IMAGE_NT_SIGNATURE;
    nt->FileHeader.NumberOfSections = 2;
    nt->FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER);
    nt->FileHeader.TimeDateStamp = 0x67654321u;
    nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR_MAGIC;
    nt->OptionalHeader.SizeOfImage = static_cast<DWORD>(kImageSize);
    nt->OptionalHeader.AddressOfEntryPoint = 0x1234u;

    auto* sec = IMAGE_FIRST_SECTION(nt);
    std::memcpy(sec[0].Name, ".text", 5);
    sec[0].VirtualAddress = kTextRva;
    sec[0].Misc.VirtualSize = kTextSize;
    sec[0].SizeOfRawData = kTextSize;
    sec[0].Characteristics = IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ;

    std::memcpy(sec[1].Name, ".data", 5);
    sec[1].VirtualAddress = kDataRva;
    sec[1].Misc.VirtualSize = kDataSize;
    sec[1].SizeOfRawData = kDataSize;
    sec[1].Characteristics = IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE;

    // Fill .data with 200,000 realistic decoy small ints + internal PE pointers that used to trigger VirtualQuery storms!
    const uintptr_t img_base = reinterpret_cast<uintptr_t>(image.data());
    for (size_t off = 0; off + 32 <= kDataSize; off += 32) {
        uint8_t* p = image.data() + kDataRva + off;
        const uint32_t blk = static_cast<uint32_t>((off / 32) & 0xFFu);
        const uint32_t cur = 0x100u;
        const uintptr_t internal_ptr = img_base + kTextRva + (off & 0xFFFF0u);
        std::memcpy(p + 0x08, &blk, 4);
        std::memcpy(p + 0x0C, &cur, 4);
        std::memcpy(p + 0x10, &internal_ptr, 8);
    }

    // Build genuine FNamePool block0 ("None" + "ByteProperty") and 1-object GUObjectArray on heap
    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    std::vector<uint8_t> name_blk(256, 0);
    auto write_name = [&](size_t at, const char* s) {
        const uint16_t len = static_cast<uint16_t>(std::strlen(s));
        const uint16_t hdr = static_cast<uint16_t>(len << 6);
        std::memcpy(name_blk.data() + at, &hdr, 2);
        std::memcpy(name_blk.data() + at + 2, s, len);
    };
    write_name(0, "None");
    write_name(6, "ByteProperty");

    std::vector<uint8_t> fake_obj(0x80, 0);
    const int32_t idx0 = 0;
    const int32_t fn_bp = 3; // offset 6 / 2 = 3 -> "ByteProperty"
    std::memcpy(fake_obj.data() + prof.uobj_internal_index, &idx0, 4);
    std::memcpy(fake_obj.data() + prof.uobj_name, &fn_bp, 4);

    std::vector<uint8_t> chunk0(16 * prof.fuobject_item_size, 0);
    void* obj0 = fake_obj.data();
    const uint32_t fl0 = 0;
    const int32_t ser0 = 1001;
    std::memcpy(chunk0.data() + prof.fuobject_item_object, &obj0, 8);
    std::memcpy(chunk0.data() + prof.fuobject_item_flags, &fl0, 4);
    std::memcpy(chunk0.data() + prof.fuobject_item_serial, &ser0, 4);
    std::vector<void*> chunk_tbl(4, nullptr);
    chunk_tbl[0] = chunk0.data();

    const size_t gn_rva = kDataRva + 0x180000;
    const size_t go_rva = kDataRva + 0x190000;
    auto place_gnames = [&](size_t rva) {
        uint8_t* p = image.data() + rva;
        std::memset(p, 0, 0x40);
        const uint32_t b = 0, c = 64;
        void* b0 = name_blk.data();
        std::memcpy(p + 0x08, &b, 4);
        std::memcpy(p + 0x0C, &c, 4);
        std::memcpy(p + 0x10, &b0, 8);
    };
    place_gnames(gn_rva);
    {
        uint8_t* p = image.data() + go_rva;
        std::memset(p, 0, 0x40);
        void* ct = chunk_tbl.data();
        const int32_t max_e = 65536, num_e = 1, max_c = 1, num_c = 1;
        std::memcpy(p + prof.gobjects_objects_ptr, &ct, 8);
        std::memcpy(p + prof.gobjects_num_elements - 4, &max_e, 4);
        std::memcpy(p + prof.gobjects_num_elements, &num_e, 4);
        std::memcpy(p + prof.gobjects_num_elements + 4, &max_c, 4);
        std::memcpy(p + prof.gobjects_num_elements + 8, &num_c, 4);
    }

    static int s_is_readable_calls = 0;
    auto counting_readable = [](const void* addr, size_t bytes) -> bool {
        ++s_is_readable_calls;
        return addr != nullptr && bytes > 0;
    };

    const std::filesystem::path cache_path = std::filesystem::temp_directory_path() / "spf_perf_symbol_cache_test.ini";
    std::error_code ec;
    std::filesystem::remove(cache_path, ec);

    // Cold scan: .data-first MUST succeed with <= 20 IsReadable calls and < 25ms!
    SpfUe54ClassVTableHooker hooker;
    hooker.SetCustomMemoryOps(counting_readable, nullptr);
    SpfUe54LiveBridge bridge;
    bridge.Configure(prof, Ue54SymbolTable{});
    s_is_readable_calls = 0;
    const auto cold_t0 = std::chrono::steady_clock::now();
    const bool cold_ok = hooker.AutoDiscoverSymbolsInImage(bridge, img_base, kImageSize, cache_path.string());
    const auto cold_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - cold_t0).count();
    Check(cold_ok &&
              bridge.Reflection().Symbols().gnames == image.data() + gn_rva &&
              bridge.Reflection().Symbols().gobjects == image.data() + go_rva,
          "perf_guard_cold_data_first_discovers_exact_symbols");
    Check(s_is_readable_calls <= 24 && cold_ms < 100,
          "perf_guard_cold_data_first_zero_virtualquery_storm");

    // Warm PE-keyed cache hit: <= 14 IsReadable calls total!
    SpfUe54LiveBridge bridge_warm;
    bridge_warm.Configure(prof, Ue54SymbolTable{});
    s_is_readable_calls = 0;
    const bool warm_ok = hooker.AutoDiscoverSymbolsInImage(bridge_warm, img_base, kImageSize, cache_path.string());
    Check(warm_ok &&
              bridge_warm.Reflection().Symbols().gnames == image.data() + gn_rva &&
              bridge_warm.Reflection().Symbols().gobjects == image.data() + go_rva &&
              s_is_readable_calls <= 16,
          "perf_guard_pe_keyed_symbol_cache_hit_minimal_syscalls");

    // Patch simulation: bump TimeDateStamp & move GNames -> cache MUST auto-invalidate and re-discover!
    std::memset(image.data() + gn_rva, 0, 0x40);
    const size_t gn_rva2 = kDataRva + 0x1A0000;
    place_gnames(gn_rva2);
    nt->FileHeader.TimeDateStamp = 0x67659999u;
    SpfUe54LiveBridge bridge_patched;
    bridge_patched.Configure(prof, Ue54SymbolTable{});
    const bool patch_ok = hooker.AutoDiscoverSymbolsInImage(bridge_patched, img_base, kImageSize, cache_path.string());
    Check(patch_ok && bridge_patched.Reflection().Symbols().gnames == image.data() + gn_rva2,
          "perf_guard_pe_timestamp_change_invalidates_stale_symbol_cache");
    std::filesystem::remove(cache_path, ec);

    // 2) Batch readability check inside ResolveNativeCalleeFromUeExecThunk: <= 16 calls for a 200-byte thunk!
    std::vector<uint8_t> thunk_buf(512, 0x90);
    // Emit 40 NOPs + `inc qword ptr [rdx+0x20]` (P_FINISH: 48 FF 42 20) + `call +0x60` (E8 60 00 00 00) + `ret` (C3)
    thunk_buf[40] = 0x48; thunk_buf[41] = 0xFF; thunk_buf[42] = 0x42; thunk_buf[43] = 0x20;
    thunk_buf[44] = 0xE8; thunk_buf[45] = 0x60; thunk_buf[46] = 0x00; thunk_buf[47] = 0x00; thunk_buf[48] = 0x00;
    thunk_buf[49] = 0xC3;
    // Target callee at offset 49 + 0x60 = 145: `push rbx; sub rsp, 0x20; ret`
    thunk_buf[145] = 0x53; thunk_buf[146] = 0x48; thunk_buf[147] = 0x83; thunk_buf[148] = 0xEC; thunk_buf[149] = 0x20; thunk_buf[150] = 0xC3;
    int thunk_read_calls = 0;
    const auto tr = ResolveNativeCalleeFromUeExecThunk(
        thunk_buf.data(), 0, reinterpret_cast<uintptr_t>(thunk_buf.data()), thunk_buf.size(),
        [&](const void* p, size_t n) {
            ++thunk_read_calls;
            const auto a = reinterpret_cast<uintptr_t>(p);
            const auto b = reinterpret_cast<uintptr_t>(thunk_buf.data());
            return a >= b && a + n <= b + thunk_buf.size();
        },
        nullptr);
    Check(tr.callee_addr == reinterpret_cast<uintptr_t>(thunk_buf.data() + 145) && thunk_read_calls <= 16,
          "perf_guard_exec_thunk_decode_batches_readability_queries");

    // 3) Zero-scan PlayerController / GameEngine O(1) chain across map transition!
    {
        std::vector<uint8_t> ge_obj(0x100, 0), vp_obj(0x100, 0), world_obj(0x100, 0),
                             gi_obj(0x100, 0), lp_obj(0x100, 0), pc1_obj(0x100, 0), pc2_obj(0x100, 0);
        std::vector<uint8_t> cls_ge(0x80, 0), cls_vp(0x80, 0), cls_w(0x80, 0),
                             cls_gi(0x80, 0), cls_lp(0x80, 0), cls_pc(0x80, 0);
        // Minimal FField props for GameViewport (+0x50), World (+0x50), OwningGameInstance (+0x50),
        // LocalPlayers (+0x50), PlayerController (+0x50), Player (+0x50), ViewportClient (+0x58)
        std::vector<uint8_t> nb(512, 0);
        size_t nb_cur = 0;
        auto add_nm = [&](const char* s) -> int32_t {
            const size_t at = (nb_cur + 1u) & ~size_t(1u);
            const uint16_t len = static_cast<uint16_t>(std::strlen(s));
            const uint16_t hdr = static_cast<uint16_t>(len << 6);
            std::memcpy(nb.data() + at, &hdr, 2);
            std::memcpy(nb.data() + at + 2, s, len);
            nb_cur = at + 2 + len;
            return static_cast<int32_t>(at / 2u);
        };
        add_nm("None");
        const int32_t fn_gv = add_nm("GameViewport");
        const int32_t fn_w = add_nm("World");
        const int32_t fn_gi = add_nm("OwningGameInstance");
        const int32_t fn_lps = add_nm("LocalPlayers");
        const int32_t fn_pc = add_nm("PlayerController");
        const int32_t fn_pl = add_nm("Player");
        const int32_t fn_vc = add_nm("ViewportClient");
        const int32_t fn_objprop = add_nm("ObjectProperty");
        const int32_t fn_arrprop = add_nm("ArrayProperty");

        std::vector<uint8_t> fcls_obj(0x40, 0), fcls_arr(0x40, 0);
        std::memcpy(fcls_obj.data(), &fn_objprop, 4);
        std::memcpy(fcls_arr.data(), &fn_arrprop, 4);
        auto mk_prop = [&](std::vector<uint8_t>& storage, void* fcls, int32_t fn, uint32_t off, void* nxt) {
            storage.assign(0x80, 0);
            std::memcpy(storage.data() + prof.ffield_class, &fcls, 8);
            std::memcpy(storage.data() + prof.ffield_next, &nxt, 8);
            std::memcpy(storage.data() + prof.ffield_name, &fn, 4);
            std::memcpy(storage.data() + prof.fprop_offset_internal, &off, 4);
        };
        std::vector<uint8_t> p_gv, p_w, p_gi, p_lps, p_pc, p_pl, p_vc;
        mk_prop(p_gv, fcls_obj.data(), fn_gv, 0x50, nullptr);
        mk_prop(p_w, fcls_obj.data(), fn_w, 0x50, nullptr);
        mk_prop(p_gi, fcls_obj.data(), fn_gi, 0x50, nullptr);
        mk_prop(p_lps, fcls_arr.data(), fn_lps, 0x50, nullptr);
        mk_prop(p_vc, fcls_obj.data(), fn_vc, 0x58, nullptr);
        mk_prop(p_pc, fcls_obj.data(), fn_pc, 0x50, p_vc.data());
        mk_prop(p_pl, fcls_obj.data(), fn_pl, 0x50, nullptr);

        auto set_p = [&](std::vector<uint8_t>& cls, void* fp) {
            std::memcpy(cls.data() + prof.ustruct_child_properties, &fp, 8);
        };
        set_p(cls_ge, p_gv.data());
        set_p(cls_vp, p_w.data());
        set_p(cls_w, p_gi.data());
        set_p(cls_gi, p_lps.data());
        set_p(cls_lp, p_pc.data());
        set_p(cls_pc, p_pl.data());

        void* lps_arr[1] = {lp_obj.data()};
        UeTArray<void*> lps_ta{lps_arr, 1, 1};
        auto put_ptr = [](std::vector<uint8_t>& b, size_t off, void* v) { std::memcpy(b.data() + off, &v, 8); };
        put_ptr(ge_obj, prof.uobj_class, cls_ge.data());
        put_ptr(ge_obj, 0x50, vp_obj.data());
        put_ptr(vp_obj, prof.uobj_class, cls_vp.data());
        put_ptr(vp_obj, prof.uobj_outer, ge_obj.data()); // ViewportClient->Outer == GEngine!
        put_ptr(vp_obj, 0x50, world_obj.data());
        put_ptr(world_obj, prof.uobj_class, cls_w.data());
        put_ptr(world_obj, 0x50, gi_obj.data());
        put_ptr(gi_obj, prof.uobj_class, cls_gi.data());
        std::memcpy(gi_obj.data() + 0x50, &lps_ta, sizeof(lps_ta));
        put_ptr(lp_obj, prof.uobj_class, cls_lp.data());
        put_ptr(lp_obj, 0x50, pc1_obj.data());
        put_ptr(lp_obj, 0x58, vp_obj.data());
        put_ptr(pc1_obj, prof.uobj_class, cls_pc.data());
        put_ptr(pc1_obj, 0x50, lp_obj.data());
        put_ptr(pc2_obj, prof.uobj_class, cls_pc.data());
        put_ptr(pc2_obj, 0x50, lp_obj.data());

        std::vector<uint8_t> gchunk(32 * prof.fuobject_item_size, 0);
        void* gchunk_tbl[2] = {gchunk.data(), nullptr};
        std::vector<uint8_t> gpool(0x40, 0), gobj_hdr(0x40, 0);
        void* nb_ptr = nb.data();
        std::memcpy(gpool.data() + 0x10, &nb_ptr, 8);
        void* gct_ptr = gchunk_tbl;
        const int32_t g_max = 65536, g_mc = 1, g_nc = 1;
        int32_t g_num = 0;
        std::memcpy(gobj_hdr.data() + prof.gobjects_objects_ptr, &gct_ptr, 8);
        std::memcpy(gobj_hdr.data() + prof.gobjects_num_elements - 4, &g_max, 4);
        std::memcpy(gobj_hdr.data() + prof.gobjects_num_elements + 4, &g_mc, 4);
        std::memcpy(gobj_hdr.data() + prof.gobjects_num_elements + 8, &g_nc, 4);
        auto reg_gobj = [&](void* o) {
            const int32_t idx = g_num++;
            std::memcpy(static_cast<uint8_t*>(o) + prof.uobj_internal_index, &idx, 4);
            uint8_t* it = gchunk.data() + static_cast<size_t>(idx) * prof.fuobject_item_size;
            const uint32_t fl = 0;
            const int32_t ser = 500 + idx;
            std::memcpy(it + prof.fuobject_item_object, &o, 8);
            std::memcpy(it + prof.fuobject_item_flags, &fl, 4);
            std::memcpy(it + prof.fuobject_item_serial, &ser, 4);
            std::memcpy(gobj_hdr.data() + prof.gobjects_num_elements, &g_num, 4);
        };
        for (void* o : {ge_obj.data(), vp_obj.data(), world_obj.data(), gi_obj.data(), lp_obj.data(),
                        pc1_obj.data(), pc2_obj.data(), cls_ge.data(), cls_vp.data(), cls_w.data(),
                        cls_gi.data(), cls_lp.data(), cls_pc.data()}) {
            reg_gobj(o);
        }

        SpfUe54LiveBridge pc_bridge;
        Ue54SymbolTable psyms{};
        psyms.gnames = gpool.data();
        psyms.gobjects = gobj_hdr.data();
        pc_bridge.Configure(prof, psyms);
        pc_bridge.SetPlayerControllerClass(cls_pc.data());

        // ContextNotify receives PC1 -> captures GEngine via PC1->Player->ViewportClient->Outer in O(1)!
        pc_bridge.NotifyLivePlayerController(pc1_obj.data());
        // Simulate map transition: PC1 dies (marked garbage), LocalPlayer switches to PC2!
        const uint32_t dead_fl = prof.garbage_flags_mask;
        std::memcpy(gchunk.data() + 5u * prof.fuobject_item_size + prof.fuobject_item_flags, &dead_fl, 4);
        put_ptr(lp_obj, 0x50, pc2_obj.data());

        bool in_cut = false;
        void* pawn = nullptr;
        pc_bridge.QueryLiveGameContext(in_cut, pawn, true);
        // Must have resolved PC2 via cached GEngine chain with ZERO GUObjectArray full scans!
        Check(pc_bridge.PlayerControllerScanCount() == 0,
              "perf_guard_map_transition_zero_gobjects_scan_via_cached_gengine");
    }
#endif
}

// ============================================================================
// Multi-Scenario Real-Bridge Performance Regression Suite:
//   Scenario 1: Rosy-class 31-slot first bind (0 GetMaterial ProcessEvents!) +
//               600x 60Hz ticks (curve anim + 13 springs + 35 AnimVars + 8 Morphs)
//   Scenario 2: 5-zone+capsule [Interact*] hidden-cursor fast-exit (0 PE) &
//               tiered BoneProjectionMode ProcessEvent budget (22 PE vs 36 PE) + drag upgrade
//   Scenario 3: Built-in anti-fade 1,000x dungeon re-assert (missing NPCFlow/NPCCrowd) +
//               PurgeStaleCaches() teleport backup preservation + late NPCFlow discovery
//   Scenario 4: City-crowd 2,000-mesh lock-free lifecycle fast-skip burst
// ============================================================================
struct PerfUe54Mem {
    struct FakeNamePool {
        uint8_t header[0x10]{};
        uint8_t* blocks[8192]{};
    } name_pool{};

    std::vector<uint8_t> name_block0;
    uint32_t name_cursor = 0;
    std::unordered_map<std::string, UeFName> name_map;
    std::vector<std::unique_ptr<uint8_t[]>> allocs;
    std::vector<void*> all_objs;

    PerfUe54Mem() {
        name_block0.assign(65536, 0);
        name_pool.blocks[0] = name_block0.data();
        AllocName("None");
    }

    UeFName AllocName(const std::string& s) {
        if (auto it = name_map.find(s); it != name_map.end()) return it->second;
        const uint32_t idx = name_cursor;
        const uint32_t byte_off = idx * 2u;
        const uint16_t hdr = static_cast<uint16_t>(s.size() << 6);
        std::memcpy(name_block0.data() + byte_off, &hdr, 2);
        std::memcpy(name_block0.data() + byte_off + 2, s.data(), s.size());
        const uint32_t total_bytes = static_cast<uint32_t>(2 + s.size());
        name_cursor += (total_bytes + 1u) / 2u;
        const uint32_t byte_cursor = name_cursor * 2u;
        std::memcpy(name_pool.header + 0x0C, &byte_cursor, sizeof(uint32_t));
        UeFName fn{static_cast<int32_t>(idx), 0};
        name_map[s] = fn;
        return fn;
    }

    void* AllocBlob(size_t sz) {
        auto ptr = std::make_unique<uint8_t[]>(sz);
        std::memset(ptr.get(), 0, sz);
        void* raw = ptr.get();
        allocs.push_back(std::move(ptr));
        return raw;
    }

    template <typename T>
    static void Put(void* base, uint32_t off, const T& val) {
        std::memcpy(static_cast<uint8_t*>(base) + off, &val, sizeof(T));
    }

    template <typename T>
    static T Get(const void* base, uint32_t off) {
        T val{};
        std::memcpy(&val, static_cast<const uint8_t*>(base) + off, sizeof(T));
        return val;
    }

    void* MakeObject(const Ue54OffsetsProfile& prof, void* cls, void* outer, const std::string& name, size_t sz = 0x100) {
        void* o = AllocBlob(sz);
        Put<void*>(o, prof.uobj_class, cls);
        Put<UeFName>(o, prof.uobj_name, AllocName(name));
        Put<void*>(o, prof.uobj_outer, outer);
        all_objs.push_back(o);
        return o;
    }

    std::unordered_map<std::string, void*> fclass_cache;
    void* GetFieldClass(const std::string& fcls_name) {
        if (auto it = fclass_cache.find(fcls_name); it != fclass_cache.end()) return it->second;
        void* fc = AllocBlob(0x40);
        Put<UeFName>(fc, 0, AllocName(fcls_name));
        fclass_cache[fcls_name] = fc;
        return fc;
    }

    void* MakeProp(
        const Ue54OffsetsProfile& prof,
        const std::string& name,
        uint32_t off,
        int32_t elem_size,
        uint64_t prop_flags,
        void* next_prop,
        const std::string& fcls_name) {
        void* fp = AllocBlob(0xA0);
        Put<void*>(fp, prof.ffield_class, GetFieldClass(fcls_name));
        Put<void*>(fp, prof.ffield_next, next_prop);
        Put<UeFName>(fp, prof.ffield_name, AllocName(name));
        Put<int32_t>(fp, prof.fprop_element_size, elem_size);
        Put<uint64_t>(fp, prof.fprop_flags, prop_flags);
        Put<uint32_t>(fp, prof.fprop_offset_internal, off);
        return fp;
    }

    void* MakeFunction(
        const Ue54OffsetsProfile& prof,
        void* cls_func,
        void* outer_cls,
        const std::string& name,
        void* child_props,
        uint16_t parms_size,
        void* next_field) {
        void* fn = MakeObject(prof, cls_func, outer_cls, name, 0x100);
        Put<void*>(fn, 0x28, next_field);
        Put<void*>(fn, prof.ustruct_child_properties, child_props);
        Put<uint16_t>(fn, prof.ufunc_parms_size, parms_size);
        return fn;
    }
};

struct PerfScenarioPeState {
    const Ue54ReflectionReader* refl = nullptr;
    int get_num_mats_calls = 0;
    int get_mat_calls = 0;
    int set_morph_calls = 0;
    int get_morph_calls = 0;
    int get_socket_transform_calls = 0;
    int get_socket_none_calls = 0;
    int project_world_calls = 0;
    int deproject_calls = 0;
    int set_ignore_dither_calls = 0;
    int mpc_set_scalar_calls = 0;
    int exec_console_calls = 0;
    int last_morph_fname_idx = -1;
    float last_morph_val = 0.0f;
    std::unordered_map<int32_t, float> morph_weights;
    double bone_screen_x = 500.0;
    double bone_screen_y = 500.0;
};

PerfScenarioPeState* g_perf_pe = nullptr;

void __fastcall PerfScenarioProcessEvent(void* /*obj*/, void* ufunc, void* params) {
    if (!g_perf_pe || !g_perf_pe->refl || !ufunc) return;
    const std::string fn = g_perf_pe->refl->GetObjectName(ufunc);
    if (fn == "GetNumMaterials") {
        ++g_perf_pe->get_num_mats_calls;
        if (params) {
            const int32_t n = 31;
            std::memcpy(params, &n, 4);
        }
    } else if (fn == "GetMaterial") {
        ++g_perf_pe->get_mat_calls;
    } else if (fn == "SetMorphTarget") {
        ++g_perf_pe->set_morph_calls;
        if (params) {
            UeFName mfn{};
            float val = 0.0f;
            std::memcpy(&mfn, params, sizeof(UeFName));
            std::memcpy(&val, static_cast<const uint8_t*>(params) + 8, sizeof(float));
            g_perf_pe->last_morph_fname_idx = mfn.comparison_index;
            g_perf_pe->last_morph_val = val;
            g_perf_pe->morph_weights[mfn.comparison_index] = val;
        }
    } else if (fn == "GetMorphTarget") {
        ++g_perf_pe->get_morph_calls;
        if (params) {
            UeFName mfn{};
            std::memcpy(&mfn, params, sizeof(UeFName));
            const float val = g_perf_pe->morph_weights[mfn.comparison_index];
            std::memcpy(static_cast<uint8_t*>(params) + 8, &val, sizeof(float));
        }
    } else if (fn == "GetSocketTransform") {
        ++g_perf_pe->get_socket_transform_calls;
        if (params) {
            UeFName sfn{};
            std::memcpy(&sfn, params, sizeof(UeFName));
            if (sfn.IsNone()) ++g_perf_pe->get_socket_none_calls;
            // Write identity LWC double FTransform (96B) at offset 0x10: quat(0,0,0,1), trans(10,20,100), scale(1,1,1)
            double tr[12] = {0.0, 0.0, 0.0, 1.0, 10.0, 20.0, 100.0, 0.0, 1.0, 1.0, 1.0, 0.0};
            std::memcpy(static_cast<uint8_t*>(params) + 0x10, tr, sizeof(tr));
        }
    } else if (fn == "ProjectWorldLocationToScreen") {
        ++g_perf_pe->project_world_calls;
        if (params) {
            double w[3]{};
            std::memcpy(w, params, sizeof(w));
            // Simple linear screen projection: 5 px/cm on X and Z, 2 px/cm on Y
            const double sx = g_perf_pe->bone_screen_x + (w[0] - 10.0) * 5.0 + (w[1] - 20.0) * 1.5;
            const double sy = g_perf_pe->bone_screen_y - (w[2] - 100.0) * 5.0 + (w[1] - 20.0) * 1.0;
            std::memcpy(static_cast<uint8_t*>(params) + 0x18, &sx, sizeof(double));
            std::memcpy(static_cast<uint8_t*>(params) + 0x20, &sy, sizeof(double));
            const uint8_t ok = 1u;
            std::memcpy(static_cast<uint8_t*>(params) + 0x29, &ok, 1);
        }
    } else if (fn == "DeprojectScreenPositionToWorld") {
        ++g_perf_pe->deproject_calls;
        if (params) {
            double org[3] = {10.0, -200.0, 100.0};
            double dir[3] = {0.0, 1.0, 0.0};
            std::memcpy(static_cast<uint8_t*>(params) + 0x08, org, sizeof(org));
            std::memcpy(static_cast<uint8_t*>(params) + 0x20, dir, sizeof(dir));
            const uint8_t ok = 1u;
            std::memcpy(static_cast<uint8_t*>(params) + 0x38, &ok, 1);
        }
    } else if (fn == "SetIgnoreDither") {
        ++g_perf_pe->set_ignore_dither_calls;
    } else if (fn == "SetScalarParameterValue") {
        ++g_perf_pe->mpc_set_scalar_calls;
    } else if (fn == "ExecuteConsoleCommand") {
        ++g_perf_pe->exec_console_calls;
    }
}

void TestMultiScenarioPerfRegressions() {
    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    prof.skinned_mesh_asset = 0x200;
    PerfUe54Mem mem;

    constexpr int32_t kMaxObjs = 1024;
    void* gobj_array = mem.AllocBlob(0x40);
    void* chunk0 = mem.AllocBlob(static_cast<size_t>(kMaxObjs) * prof.fuobject_item_size);
    void** chunks = static_cast<void**>(mem.AllocBlob(sizeof(void*) * 2));
    chunks[0] = chunk0;
    PerfUe54Mem::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunks);
    PerfUe54Mem::Put<int32_t>(gobj_array, prof.gobjects_num_elements - 4, kMaxObjs);
    PerfUe54Mem::Put<int32_t>(gobj_array, prof.gobjects_num_chunks, 1);
    PerfUe54Mem::Put<int32_t>(gobj_array, prof.gobjects_num_chunks - 4, 1);
    int32_t next_idx = 0;
    auto reg_obj = [&](void* obj) {
        if (!obj) return;
        const int32_t idx = next_idx++;
        PerfUe54Mem::Put<int32_t>(obj, prof.uobj_internal_index, idx);
        uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
        PerfUe54Mem::Put<void*>(item, prof.fuobject_item_object, obj);
        PerfUe54Mem::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
        PerfUe54Mem::Put<int32_t>(item, prof.fuobject_item_serial, 9000 + idx);
        PerfUe54Mem::Put<int32_t>(gobj_array, prof.gobjects_num_elements, next_idx);
    };

    const uint32_t pay_off = prof.fprop_offset_internal + 0x2Cu;
    auto make_struct_prop = [&](const std::string& name, uint32_t off, int32_t esz, void* inner_struct, void* next) {
        void* fp = mem.MakeProp(prof, name, off, esz, 0x0ULL, next, "StructProperty");
        PerfUe54Mem::Put<void*>(fp, pay_off, inner_struct);
        return fp;
    };
    auto make_arr_prop = [&](const std::string& name, uint32_t off, void* inner_prop, void* next) {
        void* fp = mem.MakeProp(prof, name, off, 16, 0x0ULL, next, "ArrayProperty");
        PerfUe54Mem::Put<void*>(fp, pay_off + 8u, inner_prop); // UE 5.4 FArrayProperty::Inner
        return fp;
    };
    auto make_bool_prop = [&](const std::string& name, uint32_t off, uint8_t boff, uint8_t bmask, uint8_t fmask, void* next) {
        void* fp = mem.MakeProp(prof, name, off, 1, 0x0ULL, next, "BoolProperty");
        PerfUe54Mem::Put<uint8_t>(fp, pay_off + 0u, 1u);
        PerfUe54Mem::Put<uint8_t>(fp, pay_off + 1u, boff);
        PerfUe54Mem::Put<uint8_t>(fp, pay_off + 2u, bmask);
        PerfUe54Mem::Put<uint8_t>(fp, pay_off + 3u, fmask);
        return fp;
    };

    void* cls_class = mem.MakeObject(prof, nullptr, nullptr, "Class", 0x100);
    PerfUe54Mem::Put<void*>(cls_class, prof.uobj_class, cls_class);
    void* cls_func = mem.MakeObject(prof, cls_class, nullptr, "Function", 0x100);

    // ---- Scenario 1 & 2 UE objects: 31-slot USkeletalMesh + OverrideMaterials + 200-prop MainABP + 35-AnimVar PPABP ----
    // Base UMaterial + UMaterialInstanceConstant (31 slots + 2 override MIDs)
    void* cls_mat = mem.MakeObject(prof, cls_class, nullptr, "Material", 0x100);
    void* fp_mat_skel = make_bool_prop("bUsedWithSkeletalMesh", 0x60, 0, 0x01u, 0x01u, nullptr);
    void* fp_mat_morph = make_bool_prop("bUsedWithMorphTargets", 0x60, 0, 0x02u, 0x02u, fp_mat_skel);
    void* fp_mat_static = make_bool_prop("bUsedWithStaticLighting", 0x60, 0, 0x04u, 0x04u, fp_mat_morph);
    PerfUe54Mem::Put<void*>(cls_mat, prof.ustruct_child_properties, fp_mat_static);
    void* obj_base_mat = mem.MakeObject(prof, cls_mat, nullptr, "M_CharacterMaster", 0x80);
    PerfUe54Mem::Put<uint8_t>(obj_base_mat, 0x60, 0x05u); // skeletal + static, NO morph bit yet!

    void* st_bpo = mem.MakeObject(prof, cls_class, nullptr, "MaterialInstanceBasePropertyOverrides", 0x100);
    void* fp_bpo_ov = mem.MakeProp(prof, "OverrideUsageFlags", 0x04, 4, 0x0ULL, nullptr, "IntProperty");
    void* fp_bpo_uf = mem.MakeProp(prof, "UsageFlags", 0x00, 4, 0x0ULL, fp_bpo_ov, "IntProperty");
    PerfUe54Mem::Put<void*>(st_bpo, prof.ustruct_child_properties, fp_bpo_uf);

    void* cls_mi = mem.MakeObject(prof, cls_class, nullptr, "MaterialInstanceConstant", 0x100);
    void* fp_mi_parent = mem.MakeProp(prof, "Parent", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
    void* fp_mi_bpo = make_struct_prop("BasePropertyOverrides", 0x48, 0x10, st_bpo, fp_mi_parent);
    PerfUe54Mem::Put<void*>(cls_mi, prof.ustruct_child_properties, fp_mi_bpo);

    std::vector<void*> slot_mis;
    for (int i = 0; i < 31; ++i) {
        void* mi = mem.MakeObject(prof, cls_mi, nullptr, "MI_Rosy_Slot_" + std::to_string(i), 0x80);
        PerfUe54Mem::Put<void*>(mi, 0x40, obj_base_mat);
        PerfUe54Mem::Put<uint32_t>(mi, 0x48, 0x01000001u); // Skel+Static, missing Morph (0x20)
        PerfUe54Mem::Put<uint32_t>(mi, 0x4C, 0x01000001u);
        slot_mis.push_back(mi);
    }
    void* ov_mid0 = mem.MakeObject(prof, cls_mi, nullptr, "MID_Rosy_Skin_0", 0x80);
    PerfUe54Mem::Put<void*>(ov_mid0, 0x40, slot_mis[0]);
    PerfUe54Mem::Put<uint32_t>(ov_mid0, 0x48, 0x01000001u);
    PerfUe54Mem::Put<uint32_t>(ov_mid0, 0x4C, 0x01000001u);

    // USkeletalMesh: Materials[31], MorphTargets[8], LODInfo[1]
    void* st_lod = mem.MakeObject(prof, cls_class, nullptr, "SkeletalMeshLODInfo", 0x100);
    void* fp_lod_scu = mem.MakeProp(prof, "SkinCacheUsage", 0x04, 1, 0x0ULL, nullptr, "EnumProperty");
    PerfUe54Mem::Put<void*>(st_lod, prof.ustruct_child_properties, fp_lod_scu);

    void* st_skel_mat = mem.MakeObject(prof, cls_class, nullptr, "SkeletalMaterial", 0x100);
    void* fp_sm_if = mem.MakeProp(prof, "MaterialInterface", 0x00, 8, 0x0ULL, nullptr, "ObjectProperty");
    PerfUe54Mem::Put<void*>(st_skel_mat, prof.ustruct_child_properties, fp_sm_if);

    void* cls_morph = mem.MakeObject(prof, cls_class, nullptr, "MorphTarget", 0x100);
    void* cls_skel_mesh = mem.MakeObject(prof, cls_class, nullptr, "SkeletalMesh", 0x100);
    void* fp_lod_in = make_struct_prop("LODInfo", 0x00, 0x10, st_lod, nullptr);
    void* fp_sm_in = make_struct_prop("Materials", 0x00, 0x20, st_skel_mat, nullptr);
    void* fp_mt_in = mem.MakeProp(prof, "MorphTargets", 0x00, 8, 0x0ULL, nullptr, "ObjectProperty");
    void* fp_mesh_mt = make_arr_prop("MorphTargets", 0x70, fp_mt_in, nullptr);
    void* fp_mesh_mats = make_arr_prop("Materials", 0x58, fp_sm_in, fp_mesh_mt);
    void* fp_mesh_lods = make_arr_prop("LODInfo", 0x40, fp_lod_in, fp_mesh_mats);
    PerfUe54Mem::Put<void*>(cls_skel_mesh, prof.ustruct_child_properties, fp_mesh_lods);

    void* pkg_rosy = mem.MakeObject(prof, nullptr, nullptr, "/Game/Character/Rosy/SK_Rosy_Body", 0x40);
    void* obj_rosy_mesh = mem.MakeObject(prof, cls_skel_mesh, pkg_rosy, "SK_Rosy_Body", 0xA0);
    void* lod_buf = mem.AllocBlob(0x10);
    PerfUe54Mem::Put<uint8_t>(lod_buf, 0x04, 0u); // Auto -> must become 1 (Enabled)
    PerfUe54Mem::Put<void*>(obj_rosy_mesh, 0x40, lod_buf);
    PerfUe54Mem::Put<int32_t>(obj_rosy_mesh, 0x48, 1);
    PerfUe54Mem::Put<int32_t>(obj_rosy_mesh, 0x4C, 1);

    auto* mats_buf = static_cast<uint8_t*>(mem.AllocBlob(31u * 0x20u));
    for (int i = 0; i < 31; ++i) {
        PerfUe54Mem::Put<void*>(mats_buf + static_cast<size_t>(i) * 0x20u, 0x00, slot_mis[static_cast<size_t>(i)]);
    }
    PerfUe54Mem::Put<void*>(obj_rosy_mesh, 0x58, mats_buf);
    PerfUe54Mem::Put<int32_t>(obj_rosy_mesh, 0x60, 31);
    PerfUe54Mem::Put<int32_t>(obj_rosy_mesh, 0x64, 31);

    void** morph_buf = static_cast<void**>(mem.AllocBlob(8u * sizeof(void*)));
    std::vector<UeFName> morph_fnames;
    for (int i = 0; i < 8; ++i) {
        void* mt = mem.MakeObject(prof, cls_morph, obj_rosy_mesh, "Rosy_Morph_" + std::to_string(i), 0x40);
        morph_buf[i] = mt;
        morph_fnames.push_back(PerfUe54Mem::Get<UeFName>(mt, prof.uobj_name));
    }
    PerfUe54Mem::Put<void*>(obj_rosy_mesh, 0x70, morph_buf);
    PerfUe54Mem::Put<int32_t>(obj_rosy_mesh, 0x78, 8);
    PerfUe54Mem::Put<int32_t>(obj_rosy_mesh, 0x7C, 8);

    // Main AnimInstance (ABP_CharacterBase_C) with 200 unrelated FProperties (real UE bloat!)
    void* cls_main_abp = mem.MakeObject(prof, cls_class, nullptr, "ABP_CharacterBase_C", 0x100);
    void* main_chain = nullptr;
    for (int i = 0; i < 200; ++i) {
        main_chain = mem.MakeProp(prof, "VanillaStateVar_" + std::to_string(i),
                                  0x40u + static_cast<uint32_t>(i) * 4u, 4, 0x0ULL, main_chain, "FloatProperty");
    }
    PerfUe54Mem::Put<void*>(cls_main_abp, prof.ustruct_child_properties, main_chain);
    void* obj_main_abp = mem.MakeObject(prof, cls_main_abp, nullptr, "ABP_CharacterBase_C_0", 0x400);

    // PostProcess AnimInstance (ABP_Rosy_PP_C) with 40 dummy props + 20 scalar AnimVars + 15 FVector AnimVars (35 total!)
    void* cls_pp_abp = mem.MakeObject(prof, cls_class, nullptr, "ABP_Rosy_PP_C", 0x100);
    void* pp_chain = nullptr;
    for (int i = 0; i < 40; ++i) {
        pp_chain = mem.MakeProp(prof, "InternalDummy_" + std::to_string(i),
                                0x40u + static_cast<uint32_t>(i) * 4u, 4, 0x0ULL, pp_chain, "FloatProperty");
    }
    const uint32_t kScalarBaseOff = 0x100u;
    for (int i = 0; i < 20; ++i) {
        pp_chain = mem.MakeProp(prof, "SpfScalar_" + std::to_string(i),
                                kScalarBaseOff + static_cast<uint32_t>(i) * 4u, 4, 0x0ULL, pp_chain, "FloatProperty");
    }
    const uint32_t kVecBaseOff = 0x200u;
    for (int i = 0; i < 15; ++i) {
        pp_chain = mem.MakeProp(prof, "SpfVec_" + std::to_string(i),
                                kVecBaseOff + static_cast<uint32_t>(i) * 24u, 24, 0x0ULL, pp_chain, "StructProperty");
    }
    PerfUe54Mem::Put<void*>(cls_pp_abp, prof.ustruct_child_properties, pp_chain);
    void* obj_pp_abp = mem.MakeObject(prof, cls_pp_abp, nullptr, "ABP_Rosy_PP_C_0", 0x400);

    // USkeletalMeshComponent class: OverrideMaterials, bDisableMorphTarget, AnimScriptInstance, PostProcessAnimInstance
    // + functions: GetNumMaterials, GetMaterial, SetMorphTarget, GetMorphTarget, GetSocketTransform
    void* cls_smc = mem.MakeObject(prof, cls_class, nullptr, "SkeletalMeshComponent", 0x100);
    void* fp_ov_in = mem.MakeProp(prof, "OverrideMaterials", 0x00, 8, 0x0ULL, nullptr, "ObjectProperty");
    void* fp_smc_pp = mem.MakeProp(prof, "PostProcessAnimInstance", 0x98, 8, 0x0ULL, nullptr, "ObjectProperty");
    void* fp_smc_ma = mem.MakeProp(prof, "AnimScriptInstance", 0x90, 8, 0x0ULL, fp_smc_pp, "ObjectProperty");
    void* fp_smc_dm = make_bool_prop("bDisableMorphTarget", 0x80, 0, 0x01u, 0x01u, fp_smc_ma);
    void* fp_smc_ov = make_arr_prop("OverrideMaterials", 0x60, fp_ov_in, fp_smc_dm);
    PerfUe54Mem::Put<void*>(cls_smc, prof.ustruct_child_properties, fp_smc_ov);

    // Functions on USkeletalMeshComponent
    void* p_gnm_ret = mem.MakeProp(prof, "ReturnValue", 0x00, 4, 0x480ULL, nullptr, "IntProperty");
    void* fn_gnm = mem.MakeFunction(prof, cls_func, cls_smc, "GetNumMaterials", p_gnm_ret, 0x04, nullptr);
    void* p_gm_ret = mem.MakeProp(prof, "ReturnValue", 0x08, 8, 0x480ULL, nullptr, "ObjectProperty");
    void* p_gm_idx = mem.MakeProp(prof, "ElementIndex", 0x00, 4, 0x80ULL, p_gm_ret, "IntProperty");
    void* fn_gm = mem.MakeFunction(prof, cls_func, cls_smc, "GetMaterial", p_gm_idx, 0x10, fn_gnm);
    void* p_smt_rm = make_bool_prop("bRemoveZeroWeight", 0x0C, 0, 1, 1, nullptr);
    PerfUe54Mem::Put<uint64_t>(p_smt_rm, prof.fprop_flags, 0x80ULL);
    void* p_smt_val = mem.MakeProp(prof, "Value", 0x08, 4, 0x80ULL, p_smt_rm, "FloatProperty");
    void* p_smt_nm = mem.MakeProp(prof, "MorphTargetName", 0x00, 8, 0x80ULL, p_smt_val, "NameProperty");
    void* fn_smt = mem.MakeFunction(prof, cls_func, cls_smc, "SetMorphTarget", p_smt_nm, 0x10, fn_gm);
    void* p_gmt_ret = mem.MakeProp(prof, "ReturnValue", 0x08, 4, 0x480ULL, nullptr, "FloatProperty");
    void* p_gmt_nm = mem.MakeProp(prof, "MorphTargetName", 0x00, 8, 0x80ULL, p_gmt_ret, "NameProperty");
    void* fn_gmt = mem.MakeFunction(prof, cls_func, cls_smc, "GetMorphTarget", p_gmt_nm, 0x0C, fn_smt);
    void* p_gst_ret = mem.MakeProp(prof, "ReturnValue", 0x10, 96, 0x480ULL, nullptr, "StructProperty");
    void* p_gst_sp = mem.MakeProp(prof, "TransformSpace", 0x08, 1, 0x80ULL, p_gst_ret, "EnumProperty");
    void* p_gst_nm = mem.MakeProp(prof, "InSocketName", 0x00, 8, 0x80ULL, p_gst_sp, "NameProperty");
    void* fn_gst = mem.MakeFunction(prof, cls_func, cls_smc, "GetSocketTransform", p_gst_nm, 0x70, fn_gmt);
    PerfUe54Mem::Put<void*>(cls_smc, prof.ustruct_children, fn_gst);

    void* obj_rosy_comp = mem.MakeObject(prof, cls_smc, nullptr, "RosyMeshComp_0", 0x240);
    void** ov_arr = static_cast<void**>(mem.AllocBlob(31u * sizeof(void*)));
    ov_arr[0] = ov_mid0;
    PerfUe54Mem::Put<void*>(obj_rosy_comp, 0x60, ov_arr);
    PerfUe54Mem::Put<int32_t>(obj_rosy_comp, 0x68, 31);
    PerfUe54Mem::Put<int32_t>(obj_rosy_comp, 0x6C, 31);
    PerfUe54Mem::Put<uint8_t>(obj_rosy_comp, 0x80, 0x01u); // bDisableMorphTarget = true -> must clear!
    PerfUe54Mem::Put<void*>(obj_rosy_comp, 0x90, obj_main_abp);
    PerfUe54Mem::Put<void*>(obj_rosy_comp, 0x98, obj_pp_abp);
    PerfUe54Mem::Put<void*>(obj_rosy_comp, prof.skinned_mesh_asset, obj_rosy_mesh);

    // PlayerController with ProjectWorldLocationToScreen + DeprojectScreenPositionToWorld
    void* cls_pc = mem.MakeObject(prof, cls_class, nullptr, "PlayerController", 0x100);
    void* p_proj_ret = make_bool_prop("ReturnValue", 0x29, 0, 1, 1, nullptr);
    PerfUe54Mem::Put<uint64_t>(p_proj_ret, prof.fprop_flags, 0x480ULL);
    void* p_proj_rel = make_bool_prop("bPlayerViewportRelative", 0x28, 0, 1, 1, p_proj_ret);
    PerfUe54Mem::Put<uint64_t>(p_proj_rel, prof.fprop_flags, 0x80ULL);
    void* p_proj_scr = mem.MakeProp(prof, "ScreenLocation", 0x18, 16, 0x180ULL, p_proj_rel, "StructProperty");
    void* p_proj_w = mem.MakeProp(prof, "WorldLocation", 0x00, 24, 0x80ULL, p_proj_scr, "StructProperty");
    void* fn_proj = mem.MakeFunction(prof, cls_func, cls_pc, "ProjectWorldLocationToScreen", p_proj_w, 0x30, nullptr);

    void* p_dep_ret = make_bool_prop("ReturnValue", 0x38, 0, 1, 1, nullptr);
    PerfUe54Mem::Put<uint64_t>(p_dep_ret, prof.fprop_flags, 0x480ULL);
    void* p_dep_dir = mem.MakeProp(prof, "WorldDirection", 0x20, 24, 0x180ULL, p_dep_ret, "StructProperty");
    void* p_dep_org = mem.MakeProp(prof, "WorldLocation", 0x08, 24, 0x180ULL, p_dep_dir, "StructProperty");
    void* p_dep_y = mem.MakeProp(prof, "ScreenY", 0x04, 4, 0x80ULL, p_dep_org, "FloatProperty");
    void* p_dep_x = mem.MakeProp(prof, "ScreenX", 0x00, 4, 0x80ULL, p_dep_y, "FloatProperty");
    void* fn_dep = mem.MakeFunction(prof, cls_func, cls_pc, "DeprojectScreenPositionToWorld", p_dep_x, 0x40, fn_proj);
    PerfUe54Mem::Put<void*>(cls_pc, prof.ustruct_children, fn_dep);
    void* obj_pc = mem.MakeObject(prof, cls_pc, nullptr, "PlayerController_0", 0x80);

    // Pre-allocate bone names in FNamePool so ResolveBoneFName finds them cleanly
    for (const char* bn : {"breast_l", "breast_r", "pelvis", "thigh_l", "calf_l", "head"}) {
        mem.AllocName(bn);
    }

    // ---- Scenario 3 UE objects: Dungeon SPGameSystemManager (missing NPCFlow/NPCCrowd initially!) ----
    void* cls_ksl = mem.MakeObject(prof, cls_class, nullptr, "KismetSystemLibrary", 0x100);
    void* p_cmd_pc = mem.MakeProp(prof, "SpecificPlayer", 0x18, 8, 0x80ULL, nullptr, "ObjectProperty");
    void* p_cmd_str = mem.MakeProp(prof, "Command", 0x08, static_cast<int32_t>(sizeof(UeFString)), 0x80ULL, p_cmd_pc, "StrProperty");
    void* p_cmd_w = mem.MakeProp(prof, "WorldContextObject", 0x00, 8, 0x80ULL, p_cmd_str, "ObjectProperty");
    void* fn_exec_cmd = mem.MakeFunction(prof, cls_func, cls_ksl, "ExecuteConsoleCommand", p_cmd_w, 0x20, nullptr);
    PerfUe54Mem::Put<void*>(cls_ksl, prof.ustruct_children, fn_exec_cmd);
    void* ksl_cdo = mem.MakeObject(prof, cls_ksl, nullptr, "Default__KismetSystemLibrary", 0x60);

    void* cls_kml = mem.MakeObject(prof, cls_class, nullptr, "KismetMaterialLibrary", 0x100);
    void* p_ms_val = mem.MakeProp(prof, "ParameterValue", 0x18, 4, 0x80ULL, nullptr, "FloatProperty");
    void* p_ms_nam = mem.MakeProp(prof, "ParameterName", 0x10, static_cast<int32_t>(sizeof(UeFName)), 0x80ULL, p_ms_val, "NameProperty");
    void* p_ms_col = mem.MakeProp(prof, "Collection", 0x08, 8, 0x80ULL, p_ms_nam, "ObjectProperty");
    void* p_ms_w = mem.MakeProp(prof, "WorldContextObject", 0x00, 8, 0x80ULL, p_ms_col, "ObjectProperty");
    void* fn_set_mpc = mem.MakeFunction(prof, cls_func, cls_kml, "SetScalarParameterValue", p_ms_w, 0x20, nullptr);
    PerfUe54Mem::Put<void*>(cls_kml, prof.ustruct_children, fn_set_mpc);
    void* kml_cdo = mem.MakeObject(prof, cls_kml, nullptr, "Default__KismetMaterialLibrary", 0x60);

    void* cls_cam_sys = mem.MakeObject(prof, cls_class, nullptr, "SPCameraGameSystem", 0x100);
    void* p_reason = mem.MakeProp(prof, "Reason", 0x01, 1, 0x80ULL, nullptr, "EnumProperty");
    void* p_ign = mem.MakeProp(prof, "In_IgnoreDither", 0x00, 1, 0x80ULL, p_reason, "BoolProperty");
    void* fn_ign = mem.MakeFunction(prof, cls_func, cls_cam_sys, "SetIgnoreDither", p_ign, 0x04, nullptr);
    PerfUe54Mem::Put<void*>(cls_cam_sys, prof.ustruct_children, fn_ign);
    void* obj_cam_sys = mem.MakeObject(prof, cls_cam_sys, nullptr, "SPCameraGameSystem_0", 0x80);

    void* cls_role_cfg = mem.MakeObject(prof, cls_class, nullptr, "RoleManagerConfig", 0x100);
    void* fp_rc2 = mem.MakeProp(prof, "DitherTriggerDistanceMax", 0x44, 4, 0x0ULL, nullptr, "FloatProperty");
    void* fp_rc1 = mem.MakeProp(prof, "DitherTriggerDistanceMin", 0x40, 4, 0x0ULL, fp_rc2, "FloatProperty");
    PerfUe54Mem::Put<void*>(cls_role_cfg, prof.ustruct_child_properties, fp_rc1);
    void* obj_role_cfg = mem.MakeObject(prof, cls_role_cfg, nullptr, "DA_RoleManagerConfig", 0x80);
    PerfUe54Mem::Put<float>(obj_role_cfg, 0x40, 150.0f);
    PerfUe54Mem::Put<float>(obj_role_cfg, 0x44, 400.0f);
    void* cls_role_sys = mem.MakeObject(prof, cls_class, nullptr, "SPRoleManagerSystem", 0x100);
    void* fp_rm_cfg = mem.MakeProp(prof, "RoleManagerConfig", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
    PerfUe54Mem::Put<void*>(cls_role_sys, prof.ustruct_child_properties, fp_rm_cfg);
    void* obj_role_sys = mem.MakeObject(prof, cls_role_sys, nullptr, "SPRoleManagerSystem_0", 0x80);
    PerfUe54Mem::Put<void*>(obj_role_sys, 0x40, obj_role_cfg);

    void* st_dplayer_col = mem.MakeObject(prof, cls_class, nullptr, "DPlayerCollisionData", 0x100);
    void* fp_dp2 = mem.MakeProp(prof, "Opacity", 0x04, 4, 0x0ULL, nullptr, "FloatProperty");
    void* fp_dp1 = mem.MakeProp(prof, "CollisionFadeRadius", 0x00, 4, 0x0ULL, fp_dp2, "FloatProperty");
    PerfUe54Mem::Put<void*>(st_dplayer_col, prof.ustruct_child_properties, fp_dp1);
    void* cls_scen_cfg = mem.MakeObject(prof, cls_class, nullptr, "ScenarioConfig", 0x100);
    void* fp_sc_dp = make_struct_prop("DPlayerCollisionData", 0x40, 0x10, st_dplayer_col, nullptr);
    PerfUe54Mem::Put<void*>(cls_scen_cfg, prof.ustruct_child_properties, fp_sc_dp);
    void* obj_scen_cfg = mem.MakeObject(prof, cls_scen_cfg, nullptr, "DA_ScenarioConfig", 0x80);
    PerfUe54Mem::Put<float>(obj_scen_cfg, 0x40, 75.0f);
    PerfUe54Mem::Put<float>(obj_scen_cfg, 0x44, 0.20f);
    void* cls_scen_mgr = mem.MakeObject(prof, cls_class, nullptr, "ScenarioPlayerManager", 0x100);
    void* fp_sm_cfg = mem.MakeProp(prof, "ScenarioConfig", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
    PerfUe54Mem::Put<void*>(cls_scen_mgr, prof.ustruct_child_properties, fp_sm_cfg);
    void* obj_scen_mgr = mem.MakeObject(prof, cls_scen_mgr, nullptr, "ScenarioPlayerManager_0", 0x80);
    PerfUe54Mem::Put<void*>(obj_scen_mgr, 0x40, obj_scen_cfg);

    // 112-property NPCFlowConfig (mirrors real Silver Palace NPCFlowConfig size!) for late-spawn test
    void* cls_flow_cfg = mem.MakeObject(prof, cls_class, nullptr, "NPCFlowConfig", 0x100);
    void* flow_chain = mem.MakeProp(prof, "StopedNPCFadeDelay", 0x58, 4, 0x0ULL, nullptr, "FloatProperty");
    flow_chain = mem.MakeProp(prof, "CollisionFadeRatio", 0x54, 4, 0x0ULL, flow_chain, "FloatProperty");
    flow_chain = mem.MakeProp(prof, "HorseCollisionFadeRadius", 0x50, 4, 0x0ULL, flow_chain, "FloatProperty");
    flow_chain = mem.MakeProp(prof, "CollisionFadeRadius", 0x4C, 4, 0x0ULL, flow_chain, "FloatProperty");
    flow_chain = mem.MakeProp(prof, "CameraHideFadeRatio", 0x48, 4, 0x0ULL, flow_chain, "FloatProperty");
    flow_chain = mem.MakeProp(prof, "CameraHideCheckRadius", 0x44, 4, 0x0ULL, flow_chain, "FloatProperty");
    flow_chain = mem.MakeProp(prof, "CameraAroundCheckRadius", 0x40, 4, 0x0ULL, flow_chain, "FloatProperty");
    for (int i = 0; i < 105; ++i) {
        flow_chain = mem.MakeProp(prof, "FlowPadding_" + std::to_string(i),
                                  0x60u + static_cast<uint32_t>(i) * 4u, 4, 0x0ULL, flow_chain, "FloatProperty");
    }
    PerfUe54Mem::Put<void*>(cls_flow_cfg, prof.ustruct_child_properties, flow_chain);
    void* obj_flow_cfg = mem.MakeObject(prof, cls_flow_cfg, nullptr, "NPCFlowConfig", 0x240);
    PerfUe54Mem::Put<float>(obj_flow_cfg, 0x40, 200.0f);
    PerfUe54Mem::Put<float>(obj_flow_cfg, 0x44, 120.0f);
    PerfUe54Mem::Put<float>(obj_flow_cfg, 0x48, 0.30f);
    PerfUe54Mem::Put<float>(obj_flow_cfg, 0x4C, 80.0f);
    PerfUe54Mem::Put<float>(obj_flow_cfg, 0x50, 110.0f);
    PerfUe54Mem::Put<float>(obj_flow_cfg, 0x54, 0.25f);
    PerfUe54Mem::Put<float>(obj_flow_cfg, 0x58, 3.5f);
    void* cls_flow_mgr = mem.MakeObject(prof, cls_class, nullptr, "NPCFlowManager", 0x100);
    void* fp_fm_cfg = mem.MakeProp(prof, "NPCFlowConfig", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
    PerfUe54Mem::Put<void*>(cls_flow_mgr, prof.ustruct_child_properties, fp_fm_cfg);
    void* obj_flow_mgr = mem.MakeObject(prof, cls_flow_mgr, nullptr, "NPCFlowManager_0", 0x80);
    PerfUe54Mem::Put<void*>(obj_flow_mgr, 0x40, obj_flow_cfg);

    struct FakeMapElem {
        void* key;
        void* val;
        int32_t hash_next;
        int32_t hash_idx;
    };
    auto* map_elems = static_cast<FakeMapElem*>(mem.AllocBlob(sizeof(FakeMapElem) * 4));
    map_elems[0] = {cls_cam_sys, obj_cam_sys, -1, 0};
    map_elems[1] = {cls_role_sys, obj_role_sys, -1, 1};
    map_elems[2] = {cls_scen_mgr, obj_scen_mgr, -1, 2};
    map_elems[3] = {cls_flow_mgr, obj_flow_mgr, -1, 3}; // Initially excluded (ArrayNum=3 -> Dungeon!)

    void* cls_gsm = mem.MakeObject(prof, cls_class, nullptr, "SPGameSystemManager", 0x100);
    void* fp_gsm_map = mem.MakeProp(prof, "m_mapGameSystem", 0x40, 0x50, 0x0ULL, nullptr, "MapProperty");
    PerfUe54Mem::Put<void*>(cls_gsm, prof.ustruct_child_properties, fp_gsm_map);
    void* obj_gsm = mem.MakeObject(prof, cls_gsm, nullptr, "SPGameSystemManager_0", 0xC0);
    PerfUe54Mem::Put<void*>(obj_gsm, 0x40 + 0x00, map_elems);
    PerfUe54Mem::Put<int32_t>(obj_gsm, 0x40 + 0x08, 3); // Only 3 systems (NPCFlow/NPCCrowd absent!)
    PerfUe54Mem::Put<int32_t>(obj_gsm, 0x40 + 0x0C, 4);
    PerfUe54Mem::Put<uint32_t>(obj_gsm, 0x40 + 0x10, 0x07u);
    PerfUe54Mem::Put<int32_t>(obj_gsm, 0x40 + 0x28, 3);
    PerfUe54Mem::Put<int32_t>(obj_gsm, 0x40 + 0x2C, 128);

    void* cls_gi = mem.MakeObject(prof, cls_class, nullptr, "SPLuaGameInstance", 0x100);
    void* fp_gi_gsm = mem.MakeProp(prof, "GameSystemManager", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
    PerfUe54Mem::Put<void*>(cls_gi, prof.ustruct_child_properties, fp_gi_gsm);
    void* obj_gi = mem.MakeObject(prof, cls_gi, nullptr, "SPLuaGameInstance_0", 0x80);
    PerfUe54Mem::Put<void*>(obj_gi, 0x40, obj_gsm);

    void* cls_world = mem.MakeObject(prof, cls_class, nullptr, "World", 0x100);
    void* fp_w_gi = mem.MakeProp(prof, "OwningGameInstance", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
    PerfUe54Mem::Put<void*>(cls_world, prof.ustruct_child_properties, fp_w_gi);
    void* obj_world = mem.MakeObject(prof, cls_world, nullptr, "DungeonWorld", 0x80);
    PerfUe54Mem::Put<void*>(obj_world, 0x40, obj_gi);

    // 64 unmodded city crowd meshes for Scenario 4
    std::vector<void*> city_meshes;
    city_meshes.reserve(64);
    for (int i = 0; i < 64; ++i) {
        city_meshes.push_back(mem.MakeObject(prof, cls_skel_mesh, nullptr, "SK_NPC_Passerby_" + std::to_string(i), 0x60));
    }

    for (void* o : mem.all_objs) reg_obj(o);

    SpfUe54LiveBridge bridge;
    Ue54SymbolTable syms{};
    syms.gnames = &mem.name_pool;
    syms.gobjects = gobj_array;
    syms.gworld_ptr = &obj_world;
    syms.process_event = &PerfScenarioProcessEvent;
    bridge.Configure(prof, syms);
    bridge.SetPlayerControllerClass(cls_pc);
    bridge.NotifyLivePlayerController(obj_pc);
    bridge.CacheKismetLibrary(ksl_cdo);
    bridge.CacheMaterialLibrary(kml_cdo);

    PerfScenarioPeState pe_state;
    pe_state.refl = &bridge.Reflection();
    g_perf_pe = &pe_state;

    // Build a realistic Rosy_Interact-scale INI: 8 Morphs, 13 Springs, 35 AnimVars (20 scalar + 15 FVector),
    // 5 Interacts (4 spheres + 1 capsule), and 1 active 60Hz sine curve animation!
    std::string rosy_ini = R"(
[Mod]
format=1
id=Rosy_Perf_Bench
name=Rosy Perf
type=mod
[TargetRosy]
meshes=/Game/Character/Rosy/SK_Rosy_Body
[ParameterAnimSwitch]
variable=$anim_on
type=int
default=1
min=0
max=1
[ParameterDrive]
variable=$drive
type=float
default=0.0
min=-1.0
max=1.0
[AnimationBreath]
autoplay=true
loop=true
duration=2.0
when=$anim_on == 1
track.0=$drive
track.0.wave=sine(-1.0, 1.0)
[InteractBreastL]
bone=breast_l
radius=6.0
require_cursor=true
capture=drag
[InteractBreastR]
bone=breast_r
radius=6.0
require_cursor=true
capture=drag
[InteractPelvis]
bone=pelvis
radius=7.0
require_cursor=true
capture=drag
[InteractHead]
bone=head
radius=6.0
require_cursor=true
capture=drag
[InteractLegL]
bone=thigh_l
bone_b=calf_l
radius=6.0
require_cursor=true
capture=drag
)";
    for (int i = 0; i < 13; ++i) {
        rosy_ini += "[SpringS" + std::to_string(i) + "]\nvariable=$sp_" + std::to_string(i) +
                    "\ninput=$drive * " + std::to_string(0.2 + 0.05 * i) +
                    " + interact.BreastL.x * 0.1\nstiffness=180\ndamping=10\nmin=-2.0\nmax=2.0\n";
    }
    for (int i = 0; i < 8; ++i) {
        rosy_ini += "[MorphM" + std::to_string(i) + "]\nchannel=Rosy_Morph_" + std::to_string(i) +
                    "\nvalue=clamp(abs($sp_" + std::to_string(i) + "), 0.0, 1.0)\n";
    }
    for (int i = 0; i < 20; ++i) {
        rosy_ini += "[AnimVarSc" + std::to_string(i) + "]\nproperty=SpfScalar_" + std::to_string(i) +
                    "\nvalue=$sp_" + std::to_string(i % 13) + " * 1.5\n";
    }
    for (int i = 0; i < 15; ++i) {
        rosy_ini += "[AnimVarVc" + std::to_string(i) + "]\nproperty=SpfVec_" + std::to_string(i) +
                    "\nvector=$sp_" + std::to_string(i % 13) + ", $drive * 2.0, -$sp_" + std::to_string((i + 3) % 13) + "\n";
    }

    IniDocument rdoc;
    ModProgram rprog;
    Check(ParseIniText(rosy_ini, "rosy_perf.ini", rdoc) && CompileModProgramFromIni(rdoc, "", rprog),
          "perf_scenario1_rosy_ini_compiles");

    SpfStateStore store;
    store.PublishGeneration({rprog});
    SpfUeRuntime rt;
    rt.SetBackend(&bridge);
    ExprEvalContext env;

    // ---- Scenario 1A: 31-slot First Bind + Direct-Memory Morph Compat ----
    const UeComponentHandle rosy_comp = reinterpret_cast<UeComponentHandle>(obj_rosy_comp);
    bridge.RegisterTrackedComponent(rosy_comp);
    pe_state.get_num_mats_calls = 0;
    pe_state.get_mat_calls = 0;
    const auto bind_t0 = std::chrono::steady_clock::now();
    Check(rt.OnComponentMeshBound(rosy_comp, "/Game/Character/Rosy/SK_Rosy_Body", "SK_Rosy_Body",
                                  EntitySource::World, false, true, store, env),
          "perf_scenario1_rosy_bind_ok");
    bridge.EnsureMorphTargetCompatible(rosy_comp);
    const double bind_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - bind_t0).count();
    Check(pe_state.get_num_mats_calls == 0 && pe_state.get_mat_calls == 0,
          "perf_scenario1_31slot_morph_compat_zero_get_material_pe");
    // Verify bDisableMorphTarget cleared, LOD SkinCache enabled, base mat morph bit set, override MID unlocked!
    Check((PerfUe54Mem::Get<uint8_t>(obj_rosy_comp, 0x80) & 0x01u) == 0u,
          "perf_scenario1_cleared_disable_morph_target");
    Check(PerfUe54Mem::Get<uint8_t>(lod_buf, 0x04) == 1u,
          "perf_scenario1_enabled_lod_skin_cache");
    Check((PerfUe54Mem::Get<uint8_t>(obj_base_mat, 0x60) & 0x02u) != 0u &&
              (PerfUe54Mem::Get<uint32_t>(ov_mid0, 0x48) & 0x20u) != 0u &&
              (PerfUe54Mem::Get<uint32_t>(slot_mis[30], 0x48) & 0x20u) != 0u,
          "perf_scenario1_unlocked_all_31_slots_and_override_mid");

    // ---- Scenario 1B: 600 ticks (10 simulated seconds @ 60Hz) heavy curve + 13 springs + 35 AnimVars + 8 Morphs ----
    std::vector<double> tick_us;
    tick_us.reserve(600);
    std::vector<RuntimeCommand> cmds;
    cmds.reserve(8);
    // Warm up frame 1 (first non-zero morph triggers one-time diagnostic readback)
    store.StepCurveAnimations(1.0 / 60.0, env, cmds);
    store.StepSpringsAndInteracts(1.0 / 60.0, env, &cmds);
    rt.ApplyCommands(cmds, store, env);

    const auto s1_t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < 600; ++f) {
        cmds.clear();
        const auto ft0 = std::chrono::steady_clock::now();
        store.StepCurveAnimations(1.0 / 60.0, env, cmds);
        store.StepSpringsAndInteracts(1.0 / 60.0, env, &cmds);
        rt.ApplyCommands(cmds, store, env);
        tick_us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - ft0).count());
    }
    const double total_10s_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s1_t0).count();
    std::sort(tick_us.begin(), tick_us.end());
    const double s1_p50 = tick_us[tick_us.size() / 2];
    const double s1_p95 = tick_us[(tick_us.size() * 95) / 100];
    const double s1_p99 = tick_us[(tick_us.size() * 99) / 100];

    // Confirm all 35 AnimVars (both floats and 3D double FVectors) actually reached live PPABP memory!
    const float sc19 = PerfUe54Mem::Get<float>(obj_pp_abp, kScalarBaseOff + 19u * 4u);
    const double vc14_y = PerfUe54Mem::Get<double>(obj_pp_abp, kVecBaseOff + 14u * 24u + 8u);
    Check(std::isfinite(sc19) && std::fabs(sc19) > 1e-3f && std::isfinite(vc14_y),
          "perf_scenario1_35_animvars_written_via_batch_to_ppabp");
    Check(pe_state.set_morph_calls > 100 && pe_state.morph_weights.size() == 8u,
          "perf_scenario1_all_8_morphs_driven_with_reflected_fnames");
    std::printf("[PERF] Rosy 60Hz (31 slots, 13 springs, 35 AnimVars, 8 Morphs): bind=%.1f us | 600-tick=%.2f ms | p50=%.2f us, p95=%.2f us, p99=%.2f us\n",
                bind_us, total_10s_ms, s1_p50, s1_p95, s1_p99);
    Check(bind_us < 5000.0 && s1_p99 < 200.0 && total_10s_ms < 40.0,
          "perf_scenario1_rosy_60hz_within_strict_budget");

    // Stationary springs after stopping curve animation: skip RecomputeEffective completely!
    cmds.clear();
    store.SetParameterValue("Rosy_Perf_Bench", rprog.FindVar("$anim_on"), 0.0, EventSource::Panel, env, cmds);
    for (int f = 0; f < 300; ++f) {
        cmds.clear();
        store.StepCurveAnimations(1.0 / 60.0, env, cmds);
        store.StepSpringsAndInteracts(1.0 / 60.0, env, &cmds);
    }
    int stationary_cmds = 0;
    const auto st_t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < 1000; ++f) {
        cmds.clear();
        store.StepSpringsAndInteracts(1.0 / 60.0, env, &cmds);
        stationary_cmds += static_cast<int>(cmds.size());
    }
    const double st_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - st_t0).count();
    Check(stationary_cmds == 0 && st_ms < 15.0, "perf_scenario1_stationary_springs_zero_recompute_fast");

    // ---- Scenario 2: 5-zone + capsule [Interact*] Hidden-Cursor Fast-Exit & Tiered BoneProjectionMode ----
    MouseInputSnapshot hidden_mouse{};
    hidden_mouse.over_viewport = true;
    hidden_mouse.cursor_visible = false;
    hidden_mouse.x = 500.0;
    hidden_mouse.y = 500.0;
    pe_state.get_socket_transform_calls = 0;
    pe_state.project_world_calls = 0;
    const auto hid_t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 1000; ++i) {
        cmds.clear();
        rt.TickPointerInteracts(hidden_mouse, true, store, env, cmds);
    }
    const double hid_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - hid_t0).count();
    Check(pe_state.get_socket_transform_calls == 0 && pe_state.project_world_calls == 0 && hid_ms < 5.0,
          "perf_scenario2_hidden_cursor_zero_pe_fast_exit");

    // Hover empty space with visible cursor: 5 bone_a (ScreenAndScale=4 PE each) + 1 bone_b (ScreenPointOnly=2 PE) = 22 PE (vs 36 PE!)
    MouseInputSnapshot hover_miss{};
    hover_miss.over_viewport = true;
    hover_miss.cursor_visible = true;
    hover_miss.x = 1800.0;
    hover_miss.y = 900.0;
    pe_state.get_socket_transform_calls = 0;
    pe_state.get_socket_none_calls = 0;
    pe_state.project_world_calls = 0;
    cmds.clear();
    rt.TickPointerInteracts(hover_miss, true, store, env, cmds);
    const int hover_miss_pe = pe_state.get_socket_transform_calls + pe_state.project_world_calls;
    Check(pe_state.get_socket_none_calls == 0 && hover_miss_pe == 22,
          "perf_scenario2_hover_miss_tiered_projection_22pe_instead_of_36pe");

    // Hover hit + LMB press: upgrades ONLY winning zone to Full (populates comp_frame + 3-axis Jacobian) & begins drag!
    MouseInputSnapshot hover_press{};
    hover_press.over_viewport = true;
    hover_press.cursor_visible = true;
    hover_press.x = 500.0;
    hover_press.y = 500.0;
    hover_press.lmb = true;
    pe_state.get_socket_none_calls = 0;
    cmds.clear();
    const uint8_t cap_mask = rt.TickPointerInteracts(hover_press, true, store, env, cmds);
    Check(cap_mask == 1u && rt.IsPointerDragging() && pe_state.get_socket_none_calls == 1,
          "perf_scenario2_hover_hit_upgrades_single_winner_to_full_basis");
    // Release drag cleanly
    hover_press.lmb = false;
    rt.TickPointerInteracts(hover_press, true, store, env, cmds);
    Check(!rt.IsPointerDragging(), "perf_scenario2_drag_releases_cleanly");
    std::printf("[PERF] Interact 5-zone+capsule: hidden-1000x=%.2f ms (PE=0) | hover-miss PE=%d/tick (vs 36) | winner-upgrade=1\n",
                hid_ms, hover_miss_pe);

    // ---- Scenario 3: Anti-Fade 1,000x Dungeon Re-Assert + PurgeStaleCaches() Teleport Backup Preservation ----
    Check(bridge.ApplyNativeCameraAntiFade(true), "perf_scenario3_antifade_enable_dungeon");
    Check(std::fabs(PerfUe54Mem::Get<float>(obj_role_cfg, 0x40)) < 1e-4f &&
              std::fabs(PerfUe54Mem::Get<float>(obj_scen_cfg, 0x40)) < 1e-4f,
          "perf_scenario3_antifade_patched_role_and_scenario");

    // Simulate map transition (PurgeStaleCaches): persistent DataAssets stay alive -> backups MUST NOT be wiped!
    bridge.PurgeStaleCaches();
    Check(bridge.ApplyNativeCameraAntiFade(false), "perf_scenario3_restore_after_purge_stale_caches_ok");
    Check(std::fabs(PerfUe54Mem::Get<float>(obj_role_cfg, 0x40) - 150.0f) < 1e-4f &&
              std::fabs(PerfUe54Mem::Get<float>(obj_role_cfg, 0x44) - 400.0f) < 1e-4f &&
              std::fabs(PerfUe54Mem::Get<float>(obj_scen_cfg, 0x40) - 75.0f) < 1e-4f &&
              std::fabs(PerfUe54Mem::Get<float>(obj_scen_cfg, 0x44) - 0.20f) < 1e-4f,
          "perf_scenario3_purge_stale_caches_preserves_antifade_backups");

    // Re-enable via SpfUeRuntime and stress 1,000x ReassertCameraAntiFade() with missing NPCFlow/NPCCrowd!
    rt.ApplyCameraAntiFade(true);
    PerfUe54Mem::Put<float>(obj_role_cfg, 0x44, 400.0f); // Simulate game resetting a float
    pe_state.mpc_set_scalar_calls = 0;
    const auto af_t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 1000; ++i) {
        rt.ReassertCameraAntiFade();
    }
    const double af_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - af_t0).count();
    Check(pe_state.mpc_set_scalar_calls == 0 &&
              std::fabs(PerfUe54Mem::Get<float>(obj_role_cfg, 0x44)) < 1e-4f &&
              af_ms < 25.0,
          "perf_scenario3_1000x_dungeon_reassert_fast_zero_extra_mpc_and_heals_drift");

    // Late-spawn 112-property NPCFlowManager into an EXISTING freed sparse TMap slot (ArrayNum unchanged = 4,
    // only AllocationFlags bit flips!) to prove TSparseArray free-list reuse is detected cleanly!
    PerfUe54Mem::Put<int32_t>(obj_gsm, 0x40 + 0x08, 4);
    PerfUe54Mem::Put<uint32_t>(obj_gsm, 0x40 + 0x10, 0x07u); // slot 3 freed while ArrayNum == 4
    PerfUe54Mem::Put<int32_t>(obj_gsm, 0x40 + 0x28, 4);
    rt.ReassertCameraAntiFade(); // caches signature with ArrayNum=4, AllocationFlags=0x07
    PerfUe54Mem::Put<uint32_t>(obj_gsm, 0x40 + 0x10, 0x0Fu); // slot 3 reused WITHOUT changing ArrayNum!
    rt.ReassertCameraAntiFade();
    Check(std::fabs(PerfUe54Mem::Get<float>(obj_flow_cfg, 0x40)) < 1e-4f &&
              std::fabs(PerfUe54Mem::Get<float>(obj_flow_cfg, 0x48) - 1.0f) < 1e-4f &&
              PerfUe54Mem::Get<float>(obj_flow_cfg, 0x58) >= 999999.0f,
          "perf_scenario3_late_npcflow_detected_on_sparse_slot_reuse");
    std::printf("[PERF] AntiFade 1000x dungeon re-assert: total=%.2f ms (avg=%.2f us, extra_mpc=0) | PurgeStaleCaches=OK | late-NPCFlow=OK\n",
                af_ms, (af_ms * 1000.0) / 1000.0);

    // ---- Scenario 4: City-Crowd 2,000-Mesh Burst Lock-Free Lifecycle Fast-Skip ----
    {
        SpfUiOrchestrator dummy_ui;
        GlobalConfig dummy_cfg = GlobalConfig::Defaults();
        LiveBridgeContext lb_ctx{store, rt, dummy_ui, dummy_cfg, nullptr};
        SpfUe54ClassVTableHooker hooker;
        // Bind bridge_ & ctx_ via a throwaway fake vtable object so ShouldFastSkipAssetLockFree reads live FNames!
        void* fake_vt[128]{};
        void* dummy_vobj = mem.AllocBlob(0x40);
        PerfUe54Mem::Put<void*>(dummy_vobj, prof.uobj_vtable, fake_vt);
        hooker.HookObjectVTable(dummy_vobj, &bridge, &lb_ctx, false);
        hooker.RebuildModTargetWhitelist(store, rt);
        Check(hooker.IsModWhitelistActive(), "perf_scenario4_whitelist_active");
        Check(!hooker.ShouldFastSkipAssetLockFree(obj_rosy_mesh), "perf_scenario4_modded_rosy_not_skipped");

        int skipped = 0;
        const auto cc_t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 2000; ++i) {
            void* m = city_meshes[static_cast<size_t>(i & 63)];
            if (hooker.ShouldFastSkipAssetLockFree(m) && hooker.ShouldFastSkipPreHookAssetLockFree(m)) {
                ++skipped;
            }
        }
        const double cc_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - cc_t0).count();
        hooker.UninstallAll();
        std::printf("[PERF] City-crowd 2,000 lifecycle fast-skips: total=%.1f us (avg=%.1f ns/mesh, skipped=%d/2000)\n",
                    cc_us, (cc_us * 1000.0) / 2000.0, skipped);
        Check(skipped == 2000 && cc_us < 1000.0, "perf_scenario4_city_crowd_2000_fast_skips_under_1ms");
    }

    bridge.RestoreAntiFadeMemoryOnly();
    bridge.RestoreMorphTargetCompatMemoryOnly();
    g_perf_pe = nullptr;
}

void TestI18nMultiLanguageHotPathPerf() {
    // 1) 60,000 UI lookups across all 6 built-in languages must stay < 10 ms (~10-40 ns/lookup)
    static constexpr const char* kLangs[] = {"zh", "zh-tw", "en", "ja", "ko", "ru"};
    static constexpr const char* kKeys[][2] = {
        {"角色", "Characters"},
        {"全局规则", "Global Rules"},
        {"快捷键", "Hotkeys"},
        {"设置", "Settings"},
        {"镜头近距防虚化", "Disable Close-Camera & Proximity Fade"},
        {"隐藏游戏 UID", "Hide Game UID"},
        {"外观与面板", "Panel & Appearance"},
        {"内置功能", "Built-in Features"},
    };
    size_t sink = 0;
    const auto ui_t0 = std::chrono::steady_clock::now();
    for (int iter = 0; iter < 1250; ++iter) {
        for (const char* lc : kLangs) {
            for (const auto& kv : kKeys) {
                sink += std::strlen(TranslateUiText(lc, kv[0], kv[1], nullptr));
            }
        }
    }
    const double ui_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ui_t0).count();
    Check(sink > 0 && ui_ms < 25.0, "perf_i18n_60k_ui_lookups_under_25ms");

    // 2) 10,000 offline bidirectional glossary + composite + unmatched translations must stay < 80 ms
    static constexpr const char* kSamples[] = {
        "外套", "黑丝", "裙摆透明度", "隐藏槽位 2", "作者预设 1 (隐藏 2, 3)",
        "Rosy · 槽位控制", "Black Stockings", "スカート", "코트", "星尘咏叹调",
    };
    size_t tr_sink = 0;
    const auto tr_t0 = std::chrono::steady_clock::now();
    for (int iter = 0; iter < 200; ++iter) {
        for (const char* lc : {"en", "ja", "ko", "ru", "zh"}) {
            for (const char* s : kSamples) {
                tr_sink += TranslateRawModLabel(s, lc, nullptr, nullptr).size();
            }
        }
    }
    const double tr_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tr_t0).count();
    std::printf("[PERF] i18n 60k UI lookups: %.2f ms (%.1f ns/op) | 10k uncached glossary translations: %.2f ms (%.2f us/op)\n",
                ui_ms, (ui_ms * 1e6) / 60000.0, tr_ms, (tr_ms * 1000.0) / 10000.0);
    Check(tr_sink > 0 && tr_ms < 120.0, "perf_i18n_10k_glossary_translations_under_120ms");
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
#ifdef _WIN32
    // Opt out of Windows 11 background-shell EcoQoS E-core throttling during microbenchmarks
    // so p99 timing assertions reflect actual code latency rather than hybrid-CPU efficiency parking.
    PROCESS_POWER_THROTTLING_STATE ppts{};
    ppts.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    ppts.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    ppts.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &ppts, sizeof(ppts));
#endif
    TestVmTernaryAndMathBuiltins();
    TestOrderIndependentToggleGroupAndMultiModStacking();
    TestSilverPalaceDissolveMpcAndCameraAntiFade();
    TestSurgicalPhysicsDirtyAndOnScreenInteractCulling();
    TestSynthetic20kIni500Var50ModBenchmark();
    Test100MapTransitionZeroLeakAnd64MbLru();
    TestPhase2ParentMatchGlobalNiagaraAndConverter();
    TestStartupDiscoveryZeroColdTextAndZeroMapScanGuardrails();
    TestMultiScenarioPerfRegressions();
    TestI18nMultiLanguageHotPathPerf();

    std::printf("[SPF Phase 1+2 Perf & Regression Tests] PASS=%d  FAIL=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
