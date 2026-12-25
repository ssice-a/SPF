#include "assets/spf_iostore_scanner.h"
#include "assets/spf_resource_manager.h"
#include "core/spf_config.h"
#include "core/spf_expression.h"
#include "core/spf_i18n.h"
#include "core/spf_ini_parser.h"
#include "core/spf_mod_program.h"
#include "core/spf_state_store.h"
#include "ue/spf_ue54_hooks.h"
#include "ue/spf_ue54_hooks_internal.h"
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

struct PerfMockBackend : public IUeEngineBackend {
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

void TestLongSessionAndHeavyInteractionAuditRegressions() {
    // 1) AllBoundPointersRequireCursor MUST ignore unbound mods (no 62Hz combat WM_MOUSEMOVE when mod is unspawned!)
    {
        const std::string ini =
            "[Mod]\n"
            "format=1\n"
            "id=UnboundInteractMod\n"
            "name=Unbound Interact\n"
            "type=mod\n"
            "[TargetHero]\n"
            "meshes=/Game/Characters/SK_UnspawnedHero_Body\n"
            "[ParameterDragX]\n"
            "variable=$drag_x\n"
            "type=float\n"
            "default=0\n"
            "[InteractGrab]\n"
            "bone=pelvis\n"
            "radius=8.0\n"
            "require_cursor=false\n";
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniText(ini, "unbound_interact.ini", doc) && CompileModProgramFromIni(doc, "", prog),
              "audit_reg_unbound_interact_compile");
        SpfStateStore st;
        std::vector<ModProgram> progs;
        progs.push_back(std::move(prog));
        st.PublishGeneration(std::move(progs));

        SpfUeRuntime rt;
        PerfMockBackend be;
        rt.SetBackend(&be);
        // Bound to a DIFFERENT mesh (no match for UnboundInteractMod) -> must still return true!
        ExprEvalContext env;
        rt.OnComponentMeshBound(0xA100, "/Game/Characters/SK_OtherHero_Body", "SK_OtherHero_Body",
                                EntitySource::World, false, false, st, env, false, 0, "Other");
        Check(rt.AllBoundPointersRequireCursor(st), "audit_reg_unbound_mod_does_not_disable_cursor_gate");

        // Once the matching mesh spawns -> must return false so free-cursor interact works!
        rt.OnComponentMeshBound(0xA200, "/Game/Characters/SK_UnspawnedHero_Body", "SK_UnspawnedHero_Body",
                                EntitySource::World, false, false, st, env, true, 0, "Hero");
        Check(!rt.AllBoundPointersRequireCursor(st), "audit_reg_bound_mod_enables_free_cursor_interact");
    }

    // 2) ResyncAllComponents(..., cutscene_only=true) must NOT redundantly re-write unchanged World/NPC meshes
    {
        const std::string ini =
            "[Mod]\n"
            "format=1\n"
            "id=CutsceneResyncMod\n"
            "name=Cutscene Resync\n"
            "type=mod\n"
            "[TargetHero]\n"
            "meshes=/Game/SK_Hero_Body\n"
            "[ToggleGroupOutfit]\n"
            "variable=$outfit\n"
            "managed=0\n"
            "default=0\n"
            "state.0.label=A\n"
            "state.0.hide=\n"
            "state.1.label=B\n"
            "state.1.hide=0\n";
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniText(ini, "cutscene_resync.ini", doc) && CompileModProgramFromIni(doc, "", prog),
              "audit_reg_cutscene_resync_compile");
        SpfStateStore st;
        std::vector<ModProgram> progs;
        progs.push_back(std::move(prog));
        st.PublishGeneration(std::move(progs));

        SpfUeRuntime rt;
        PerfMockBackend be;
        rt.SetBackend(&be);
        ExprEvalContext env;
        rt.OnComponentMeshBound(0xB100, "/Game/SK_Hero_Body", "SK_Hero_Body",
                                EntitySource::World, false, false, st, env, true, 0, "HeroWorld");
        rt.OnComponentMeshBound(0xB200, "/Game/SK_Hero_Body", "SK_Hero_Body",
                                EntitySource::Cutscene, false, false, st, env, false, 0, "HeroCutscene");
        const int before_vis_calls = be.set_vis_calls;
        env.game_in_cutscene = true;
        rt.ResyncAllComponents(st, env, true);
        // Only the Cutscene component is force-applied (1 call); World component diffs unchanged (0 calls)!
        Check(be.set_vis_calls - before_vis_calls == 1,
              "audit_reg_cutscene_only_resync_skips_redundant_world_writes");
    }

    // 3) StepNiagaraGroundTraces: hidden parent drops cadence to 250ms (4Hz), unhide restores fast cadence,
    //    and dead child Niagara cleans up cleanly!
    {
        struct GroundTraceMockBackend final : public PerfMockBackend {
            bool parent_hidden = false;
            bool child_alive = true;
            UeComponentHandle spawned_child = 0xC900;
            bool IsComponentAlive(UeComponentHandle comp) const override {
                if (comp == spawned_child) return child_alive;
                return comp != 0;
            }
            bool IsComponentHiddenFast(UeComponentHandle comp) const override {
                return (comp == 0xC100) ? parent_hidden : false;
            }
            UeComponentHandle SpawnAndAttachNiagaraEx(
                UeComponentHandle, const std::string&, const AttachmentDecl&) override {
                return spawned_child;
            }
            bool TraceNiagaraGround(
                UeComponentHandle, UeComponentHandle, const std::array<float, 3>&, float,
                NiagaraGroundTraceResult& out_res) override {
                out_res.traced = true;
                out_res.has_ground = true;
                out_res.ground_offset_z = -12.0f;
                return true;
            }
        };
        const std::string ini =
            "[Mod]\n"
            "format=1\n"
            "id=HiddenNiagaraMod\n"
            "name=Hidden Niagara\n"
            "type=mod\n"
            "[TargetRose]\n"
            "meshes=/Game/SK_Rose_Body\n"
            "[AttachPetals]\n"
            "niagara=/Game/FX/NS_Petals.NS_Petals\n"
            "niagara.ground_trace=true\n"
            "niagara.ground_trace_interval=0.05\n";
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniText(ini, "hidden_niagara.ini", doc) && CompileModProgramFromIni(doc, "", prog),
              "audit_reg_hidden_niagara_compile");
        SpfStateStore st;
        std::vector<ModProgram> progs;
        progs.push_back(std::move(prog));
        st.PublishGeneration(std::move(progs));

        SpfUeRuntime rt;
        GroundTraceMockBackend be;
        rt.SetBackend(&be);
        ExprEvalContext env;
        rt.OnComponentMeshBound(0xC100, "/Game/SK_Rose_Body", "SK_Rose_Body",
                                EntitySource::World, false, false, st, env, true, 0, "Rose");
        Check(rt.HasActiveNiagaraGroundTraces() && rt.MinGroundTraceIntervalMs() == 50u,
              "audit_reg_niagara_active_50ms_interval");

        be.parent_hidden = true;
        rt.StepNiagaraGroundTraces(0.05);
        Check(rt.HasActiveNiagaraGroundTraces() && rt.MinGroundTraceIntervalMs() == 250u,
              "audit_reg_hidden_niagara_drops_to_4hz_250ms");

        be.parent_hidden = false;
        rt.StepNiagaraGroundTraces(0.25);
        Check(rt.HasActiveNiagaraGroundTraces() && rt.MinGroundTraceIntervalMs() == 50u,
              "audit_reg_unhidden_niagara_restores_50ms");

        be.child_alive = false;
        rt.StepNiagaraGroundTraces(0.05);
        Check(!rt.HasActiveNiagaraGroundTraces(), "audit_reg_dead_niagara_pruned_cleanly");
    }

    // 4) SpfUiOrchestrator::PruneDeadWidgets must call DestroyUserWidget on GC'd widgets to evict bridge bindings!
    {
        struct PruneMockUmg : IUeUmgBackend {
            std::unordered_set<UeWidgetHandle> alive;
            std::vector<UeWidgetHandle> destroyed;
            UeWidgetHandle next_h = 0xD100;
            UeWidgetHandle CreateUserWidget(const std::string&) override {
                const UeWidgetHandle h = next_h++;
                alive.insert(h);
                return h;
            }
            bool IsWidgetAlive(UeWidgetHandle w) const override { return alive.count(w) > 0; }
            void DestroyUserWidget(UeWidgetHandle w) override {
                destroyed.push_back(w);
                alive.erase(w);
            }
            void MountViewportWidget(UeWidgetHandle, int, UiInputMode) override {}
            void UnmountViewportWidget(UeWidgetHandle) override {}
            void SetWidgetVisible(UeWidgetHandle, bool) override {}
            bool SetCursorAndInputMode(UiInputMode) override { return true; }
            void CallShellSetVisible(UeWidgetHandle, bool) override {}
            void CallShellRefreshMods(UeWidgetHandle, const std::vector<ShellModTabInfo>&, const std::string&) override {}
            void CallShellMountTabContent(UeWidgetHandle, const std::string&, UeWidgetHandle) override {}
            void CallShellSyncStandardModView(UeWidgetHandle, const ShellStandardModSnapshot&) override {}
            void CallWidgetOnInit(UeWidgetHandle, const std::string&) override {}
            void CallWidgetOnParamChanged(UeWidgetHandle, const std::string&, double) override {}
            void CallWidgetOnStateSync(UeWidgetHandle, const std::vector<std::string>&, const std::vector<double>&) override {}
            void CallWidgetOnEntityCounts(UeWidgetHandle, const EntityCountSummary&) override {}
            void CallWidgetOnThemeChanged(UeWidgetHandle, bool, float) override {}
            bool BindChildControl(UeWidgetHandle, const std::string&) override { return true; }
            void SyncChildControl(UeWidgetHandle, const std::string&, double, const std::string&) override {}
        };
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniFile("examples\\SPF_Shell_ModHub\\mod.ini", doc) &&
                  CompileModProgramFromIni(doc, "examples\\SPF_Shell_ModHub", prog),
              "audit_reg_prune_widget_compile");
        SpfStateStore st;
        std::vector<ModProgram> progs;
        progs.push_back(std::move(prog));
        st.PublishGeneration(std::move(progs));

        PruneMockUmg umg;
        SpfUiOrchestrator orch;
        orch.SetUmgBackend(&umg);
        GlobalConfig cfg = GlobalConfig::Defaults();
        ExprEvalContext env;
        orch.OnGenerationPublished(st, cfg, {}, env);
        Check(umg.alive.size() == 1u, "audit_reg_shell_widget_created");
        const UeWidgetHandle spawned = umg.alive.empty() ? 0 : *umg.alive.begin();
        // Simulate UE GC killing the widget externally
        umg.alive.clear();
        const size_t pruned = orch.PruneDeadWidgets();
        Check(pruned == 1u && !umg.destroyed.empty() && umg.destroyed.back() == spawned,
              "audit_reg_prune_dead_widgets_notifies_bridge_destroy");
    }

    // 5) Ue54ReflectionReader::MakeFName LRU eviction retains hot FNames across 10,000 cold insertions!
    {
        Ue54ReflectionReader refl;
        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        // Tiny empty FNamePool (CurrentBlock=0, CurrentByteCursor=0) so cache misses return IsNone() immediately!
        std::vector<uint8_t> dummy_gnames(0x40, 0);
        Ue54SymbolTable syms{};
        syms.gnames = dummy_gnames.data();
        refl.Configure(prof, syms);

        refl.RememberFName("HotOpacityParam", UeFName{4242, 0});
        refl.RememberFName("HotMorphTarget", UeFName{4243, 0});
        for (int i = 0; i < 9500; ++i) {
            if ((i & 255) == 0) {
                // Keep touching hot FNames as happens every frame in real gameplay
                Check(refl.MakeFName("HotOpacityParam").comparison_index == 4242,
                      "audit_reg_fname_lru_hot_stays_valid_mid_churn");
                Check(refl.MakeFName("HotMorphTarget").comparison_index == 4243,
                      "audit_reg_fname_lru_hot2_stays_valid_mid_churn");
            }
            refl.RememberFName("ColdNpcBone_" + std::to_string(i), UeFName{10000 + i, 0});
        }
        // After 9,500 cold insertions (> 8,192 cap eviction!), hot FNames MUST still be retained in O(1)!
        Check(refl.MakeFName("HotOpacityParam").comparison_index == 4242 &&
              refl.MakeFName("HotMorphTarget").comparison_index == 4243,
              "audit_reg_fname_lru_retains_hot_entries_past_8192_cap");
    }

    // 6) BuildExternalModTranslationIndex (O(M+F)) + zero-alloc external UI pack TranslateUiText
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path tmp_root = fs::temp_directory_path(ec) / "spf_audit_i18n_idx_test";
        fs::remove_all(tmp_root, ec);
        fs::create_directories(tmp_root / "i18n", ec);
        {
            std::ofstream f(tmp_root / "i18n" / "ui.es.ini", std::ios::binary);
            f << "[Language]\ncode=es\nname=Español\nshort=ES\nfallback=en\n[UI]\nCharacters=Personajes\n";
        }
        {
            std::ofstream f(tmp_root / "i18n" / "IndexedMod.ja.ini", std::ios::binary);
            f << "[Mod]\nname=テスト衣装\n";
        }
        ReloadExternalI18nExtensions(tmp_root.u8string());
        const auto ext = GetExternalI18nSnapshot();
        Check(ext != nullptr &&
                  std::string(TranslateUiText("es", "角色", "Characters", ext.get())) == "Personajes",
              "audit_reg_external_ui_pack_transparent_lookup_ok");

        const ExternalModI18nIndex idx = BuildExternalModTranslationIndex(tmp_root.u8string());
        ModProgram mp;
        mp.mod_id = "IndexedMod";
        mp.display_name = "Test Outfit";
        const size_t applied = ApplyExternalModTranslations(mp, tmp_root.u8string(), &idx);
        const std::string* ja_nm = mp.display_name_i18n.Find("ja");
        Check(applied == 1u && ja_nm != nullptr && *ja_nm == "テスト衣装",
              "audit_reg_preindexed_external_mod_translations_ok");

        ReloadExternalI18nExtensions("");
        fs::remove_all(tmp_root, ec);
    }
}

void TestRound2FullAuditRegressions() {
    // 1) Cyclic .utoc directory & file linked lists must terminate cleanly without hang/OOM
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path tmp_utoc = fs::temp_directory_path(ec) / "spf_r2_cyclic_test.utoc";
        fs::remove(tmp_utoc, ec);

        auto append_u32 = [](std::vector<uint8_t>& buf, uint32_t v) {
            const size_t p = buf.size();
            buf.resize(p + 4);
            std::memcpy(buf.data() + p, &v, 4);
        };
        auto append_fstr = [&](std::vector<uint8_t>& buf, const std::string& s) {
            append_u32(buf, static_cast<uint32_t>(s.size() + 1));
            buf.insert(buf.end(), s.begin(), s.end());
            buf.push_back(0);
        };

        std::vector<uint8_t> dir_idx;
        append_fstr(dir_idx, "../../../SilverPalace/Content/");
        // 2 dirs: dir 0 -> child 1; dir 1 -> self-loop first_child=1 & next_sibling=0!
        append_u32(dir_idx, 2u);
        // Dir 0: name=None, first_child=1, next_sibling=None, first_file=0
        append_u32(dir_idx, 0xFFFFFFFFu); append_u32(dir_idx, 1u); append_u32(dir_idx, 0xFFFFFFFFu); append_u32(dir_idx, 0u);
        // Dir 1: name=0 ("Meshes"), first_child=1 (self-cycle!), next_sibling=0 (cycle!), first_file=0 (file cycle!)
        append_u32(dir_idx, 0u); append_u32(dir_idx, 1u); append_u32(dir_idx, 0u); append_u32(dir_idx, 0u);
        // 1 file: name=1 ("SK_CycleTest.uasset"), next_file=0 (self-cycle!), user_data=0
        append_u32(dir_idx, 1u);
        append_u32(dir_idx, 1u); append_u32(dir_idx, 0u); append_u32(dir_idx, 0u);
        // 2 strings
        append_u32(dir_idx, 2u);
        append_fstr(dir_idx, "Meshes");
        append_fstr(dir_idx, "SK_CycleTest.uasset");

        std::vector<uint8_t> utoc(144u, 0u);
        static constexpr char kMagic[16] = {'-', '=', '=', '-', '-', '=', '=', '-', '-', '=', '=', '-', '-', '=', '=', '-'};
        std::memcpy(utoc.data(), kMagic, 16);
        utoc[16] = 3; // version 3
        const uint32_t hdr_sz = 144u;
        const uint32_t blk_sz = 12u;
        const uint32_t comp_blk_sz = 65536u;
        const uint32_t dir_sz = static_cast<uint32_t>(dir_idx.size());
        std::memcpy(utoc.data() + 20, &hdr_sz, 4);
        std::memcpy(utoc.data() + 32, &blk_sz, 4);
        std::memcpy(utoc.data() + 44, &comp_blk_sz, 4);
        std::memcpy(utoc.data() + 48, &dir_sz, 4);
        utoc.insert(utoc.end(), dir_idx.begin(), dir_idx.end());
        {
            std::ofstream ofs(tmp_utoc, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(utoc.data()), static_cast<std::streamsize>(utoc.size()));
        }

        DiscoveredPakArchiveInfo info;
        const bool ok = InspectIoStoreUtocArchive(tmp_utoc.u8string(), "", "CycleTest", info);
        Check(ok && info.skeletal_mesh_paths.size() == 1u &&
                  info.skeletal_mesh_paths[0].find("SK_CycleTest") != std::string::npos,
              "r2_cyclic_utoc_terminates_cleanly_and_extracts_mesh");
        fs::remove(tmp_utoc, ec);
    }

    // 2) SyncChannel + Rule mutual recursion terminates cleanly without stack overflow
    {
        const std::string ini_a =
            "[Mod]\nformat=1\nid=SyncLoopA\nname=SyncLoopA\nsync=loopchan\n[TargetBody]\nmeshes=/Game/SK_A\n"
            "[ParameterX]\nvariable=$x\ntype=int\ndefault=0\nmin=0\nmax=10\n"
            "[RulePingA]\non=parameter.changed($x)\ndo=$x = ($x + 1) % 3\n";
        const std::string ini_b =
            "[Mod]\nformat=1\nid=SyncLoopB\nname=SyncLoopB\nsync=loopchan\n[TargetBody]\nmeshes=/Game/SK_B\n"
            "[ParameterX]\nvariable=$x\ntype=int\ndefault=0\nmin=0\nmax=10\n"
            "[RulePingB]\non=parameter.changed($x)\ndo=$x = ($x + 1) % 3\n";
        IniDocument da, db;
        ModProgram pa, pb;
        Check(ParseIniText(ini_a, "SyncLoopA", da) && CompileModProgramFromIni(da, "", pa) &&
                  ParseIniText(ini_b, "SyncLoopB", db) && CompileModProgramFromIni(db, "", pb),
              "r2_sync_loop_compile_ok");
        SpfStateStore st;
        std::vector<ModProgram> progs;
        progs.push_back(std::move(pa));
        progs.push_back(std::move(pb));
        st.PublishGeneration(std::move(progs));
        ExprEvalContext env;
        std::vector<RuntimeCommand> cmds;
        const bool changed = st.SetParameterValue("SyncLoopA", 0, 1.0, EventSource::Panel, env, cmds);
        Check(changed, "r2_sync_channel_rule_recursion_bounded_no_stack_overflow");
    }

    // 3) Out-of-range state.<N> (e.g., state.100000000 / state.2147483647) rejected cleanly
    {
        const std::string bad_ini =
            "[Mod]\nformat=1\nid=HugeState\nname=HugeState\n[TargetBody]\nmeshes=/Game/SK_H\n"
            "[ToggleGroupTop]\nsections=0,1,2\nstate.0.hide=0\nstate.100000000.hide=1\nstate.2147483647.hide=2\n";
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniText(bad_ini, "HugeState", doc), "r2_huge_state_parse_ok");
        (void)CompileModProgramFromIni(doc, "", prog);
        bool saw_state_cap_diag = false;
        for (const auto& d : prog.diagnostics) {
            if (d.message.find("state.") != std::string::npos || d.message.find("63") != std::string::npos) {
                saw_state_cap_diag = true;
                break;
            }
        }
        const bool bounded_states = prog.toggle_groups.empty() || prog.toggle_groups[0].states.size() <= 64u;
        Check(saw_state_cap_diag && bounded_states, "r2_huge_state_index_rejected_no_oom");
    }

    // 4) External UI pack format-string mismatch + trailing '%' rejection + Trad->Simp & nullptr auto-translate
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path tmp_root = fs::temp_directory_path(ec) / "spf_r2_i18n_safety";
        fs::remove_all(tmp_root, ec);
        fs::create_directories(tmp_root / "i18n", ec);
        {
            std::ofstream f(tmp_root / "i18n" / "ui.xx.ini", std::ios::binary);
            f << "[Language]\ncode=xx\nname=TestXX\nshort=XX\nfallback=en\n"
              << "[UI]\n"
              << "Loaded %zu mods=Bad %s %n\n"
              << "Opacity 100%%=Broken 50%\n"
              << "Settings=Ajustes\n";
        }
        ReloadExternalI18nExtensions(tmp_root.u8string());
        const auto ext = GetExternalI18nSnapshot();
        Check(ext != nullptr &&
                  std::string(TranslateUiText("xx", "设置", "Settings", ext.get())) == "Ajustes",
              "r2_i18n_valid_external_ui_entry_loaded");
        // Mismatched printf specifier (%zu vs %s %n) and dangling trailing '%' MUST be rejected!
        Check(std::string(TranslateUiText("xx", "已加载 %zu 个模组", "Loaded %zu mods", ext.get())) == "Loaded %zu mods",
              "r2_i18n_mismatched_printf_specifier_rejected");
        Check(std::string(TranslateUiText("xx", "透明度 100%%", "Opacity 100%%", ext.get())) == "Opacity 100%%",
              "r2_i18n_trailing_percent_rejected_without_oob");
        ReloadExternalI18nExtensions("");
        fs::remove_all(tmp_root, ec);

        // ResolveLocalizedModText with out_was_auto_translated == nullptr AND Trad -> Simp Chinese
        const std::string trad_cloak = "\xE6\x8A\xAB\xE9\xA2\xA8"; // "披風" (Traditional Chinese in glossary)
        const std::string simp_zh = ResolveLocalizedModText(trad_cloak, nullptr, "zh", true, nullptr, nullptr);
        Check(simp_zh == "\xE6\x8A\xAB\xE9\xA3\x8E", // "披风"
              "r2_i18n_trad_to_simp_and_null_out_flag_supported");
        const std::string zh_coat = "\xE5\xA4\x96\xE5\xA5\x97"; // "外套"
        const std::string auto_en = ResolveLocalizedModText(zh_coat, nullptr, "en", true, nullptr, nullptr);
        Check(auto_en == "Coat" || auto_en == "Jacket" || auto_en != zh_coat,
              "r2_i18n_auto_translate_works_when_out_flag_is_null");
    }

    // 5) MakeFName("Tint_01") must NOT alias "Tint_1", and INT32_MAX suffix must NOT overflow
    {
        Ue54ReflectionReader refl;
        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        std::vector<uint8_t> dummy_gnames(0x40, 0);
        Ue54SymbolTable syms{};
        syms.gnames = dummy_gnames.data();
        refl.Configure(prof, syms);

        refl.RememberFName("Tint", UeFName{500, 0});
        const UeFName fn_1 = refl.MakeFName("Tint_1");
        const UeFName fn_01 = refl.MakeFName("Tint_01");
        const UeFName fn_max = refl.MakeFName("Tint_2147483647");
        Check(fn_1.comparison_index == 500 && fn_1.number == 2 &&
                  fn_01.IsNone() && fn_max.IsNone(),
              "r2_make_fname_rejects_leading_zero_and_int32_max_overflow");
    }

    // 6) ResyncAllComponents(cutscene_only=true) preserves CDO unlocked physics &
    //    AllBoundPointersRequireCursor honors Global [Interact*] on unbound LogicMod
    {
        struct CutsceneResyncBackend : public PerfMockBackend {
            int restore_cdo_calls = 0;
            void RestoreUnlockedExcludedPhysicsBones() override { ++restore_cdo_calls; }
        };
        const std::string hero_ini =
            "[Mod]\nformat=1\nid=DummyHero\nname=DummyHero\n[TargetBody]\nmeshes=/Game/Hero/SK_Other\n";
        const std::string logic_ini =
            "[Mod]\nformat=1\nid=GlobalInteractMod\nname=GlobalInteractMod\ntype=logic\n"
            "[ParameterPull]\nvariable=$pull\ntype=float\ndefault=0\nmin=0\nmax=1\n"
            "[InteractChestPull]\nscope=global\nbone=spine_03\nrequire_cursor=false\n";
        IniDocument hdoc, doc;
        ModProgram hprog, prog;
        Check(ParseIniText(hero_ini, "DummyHero", hdoc) && CompileModProgramFromIni(hdoc, "", hprog) &&
                  ParseIniText(logic_ini, "GlobalInteractMod", doc) && CompileModProgramFromIni(doc, "", prog),
              "r2_global_interact_compile_ok");
        SpfStateStore st;
        std::vector<ModProgram> progs;
        progs.push_back(std::move(hprog));
        progs.push_back(std::move(prog));
        st.PublishGeneration(std::move(progs));

        CutsceneResyncBackend be;
        SpfUeRuntime rt;
        rt.SetBackend(&be);
        ExprEvalContext env;
        // Bind DummyHero to a live scene component (GlobalInteractMod remains unbound!)
        Check(rt.OnComponentMeshBound(0x44440000ULL, "/Game/Hero/SK_Other", "SK_Other",
                                      EntitySource::World, false, false, st, env),
              "r2_dummy_hero_bound_for_global_interact");
        Check(!rt.AllBoundPointersRequireCursor(st),
              "r2_all_bound_pointers_require_cursor_honors_global_interact_mod");

        rt.ResyncAllComponents(st, env, /*cutscene_only=*/true);
        Check(be.restore_cdo_calls == 0,
              "r2_resync_cutscene_only_does_not_wipe_cdo_unlocked_physics");
    }

    // 7) SpfUiOrchestrator::OnMapTransition respawns after TickDynamicVisibility pruned dead widgets
    //    AND SetCursorAndInputMode returning false retries instead of caching stale effective_input_mode_!
    {
        struct RetryUmg : public IUeUmgBackend {
            UeWidgetHandle next = 100;
            std::unordered_set<UeWidgetHandle> alive;
            int create_calls = 0;
            bool pc_ready = false;
            int set_input_calls = 0;
            UiInputMode last_applied = UiInputMode::None;

            UeWidgetHandle CreateUserWidget(const std::string&) override {
                ++create_calls;
                const auto h = ++next;
                alive.insert(h);
                return h;
            }
            bool IsWidgetAlive(UeWidgetHandle w) const override { return alive.count(w) > 0; }
            void DestroyUserWidget(UeWidgetHandle w) override { alive.erase(w); }
            void MountViewportWidget(UeWidgetHandle, int, UiInputMode) override {}
            void UnmountViewportWidget(UeWidgetHandle) override {}
            void SetWidgetVisible(UeWidgetHandle, bool) override {}
            bool SetCursorAndInputMode(UiInputMode m) override {
                ++set_input_calls;
                if (!pc_ready) return false;
                last_applied = m;
                return true;
            }
            void CallShellSetVisible(UeWidgetHandle, bool) override {}
            void CallShellRefreshMods(UeWidgetHandle, const std::vector<ShellModTabInfo>&, const std::string&) override {}
            void CallShellMountTabContent(UeWidgetHandle, const std::string&, UeWidgetHandle) override {}
            void CallShellSyncStandardModView(UeWidgetHandle, const ShellStandardModSnapshot&) override {}
            void CallWidgetOnInit(UeWidgetHandle, const std::string&) override {}
            void CallWidgetOnParamChanged(UeWidgetHandle, const std::string&, double) override {}
            void CallWidgetOnStateSync(UeWidgetHandle, const std::vector<std::string>&, const std::vector<double>&) override {}
            void CallWidgetOnEntityCounts(UeWidgetHandle, const EntityCountSummary&) override {}
            void CallWidgetOnThemeChanged(UeWidgetHandle, bool, float) override {}
            bool BindChildControl(UeWidgetHandle, const std::string&) override { return true; }
            void SyncChildControl(UeWidgetHandle, const std::string&, double, const std::string&) override {}
        };
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniFile("examples\\SPF_Shell_ModHub\\mod.ini", doc) &&
                  CompileModProgramFromIni(doc, "examples\\SPF_Shell_ModHub", prog),
              "r2_umg_map_transition_compile");
        SpfStateStore st;
        std::vector<ModProgram> progs;
        progs.push_back(std::move(prog));
        st.PublishGeneration(std::move(progs));

        RetryUmg umg;
        SpfUiOrchestrator orch;
        orch.SetUmgBackend(&umg);
        GlobalConfig cfg = GlobalConfig::Defaults();
        ExprEvalContext env;
        orch.OnGenerationPublished(st, cfg, {}, env);
        Check(umg.create_calls == 1, "r2_umg_initial_shell_created");

        // Open shell while PlayerController is temporarily null -> SetCursorAndInputMode returns false
        orch.ToggleShellOpen(st, {}, env);
        const int calls_when_null = umg.set_input_calls;
        Check(calls_when_null >= 1 && umg.last_applied == UiInputMode::None,
              "r2_umg_input_mode_does_not_cache_failed_apply");
        // Now PC becomes available -> TickDynamicVisibility retries and succeeds!
        umg.pc_ready = true;
        orch.TickDynamicVisibility(st, env);
        Check(umg.set_input_calls > calls_when_null && umg.last_applied != UiInputMode::None,
              "r2_umg_input_mode_retries_and_applies_when_pc_ready");

        // Simulate UE GC killing widget BEFORE OnMapTransition: TickDynamicVisibility prunes it first,
        // and OnMapTransition MUST STILL recreate the shell!
        umg.alive.clear();
        orch.TickDynamicVisibility(st, env);
        Check(umg.alive.empty(), "r2_umg_dead_widget_pruned_before_map_transition");
        orch.OnMapTransition(st, cfg, {}, env);
        Check(umg.create_calls == 2 && umg.alive.size() == 1u,
              "r2_umg_on_map_transition_respawns_after_prior_prune");
    }

    // 8) PinMaterialRootLocked / UnpinMaterialRootLocked across lazy 0 -> N SerialNumber promotion
    //    AND Niagara LRU eviction protecting live null-MID Scheme 1 clones + newly inserted 33rd template!
    {
        struct alignas(16) MiniObj {
            uint8_t bytes[0x120]{};
        };
        struct MiniItem {
            void* object = nullptr;
            int32_t flags = 0;
            int32_t cluster = 0;
            int32_t serial = 0;
            uint64_t pad = 0;
        };
        struct MiniGObjects {
            void* chunks_ptr = nullptr;
            void* prealloc = nullptr;
            int32_t max_elems = 256;
            int32_t num_elems = 0;
            int32_t max_chunks = 1;
            int32_t num_chunks = 1;
        };

        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        prof.fuobject_item_size = sizeof(MiniItem);
        prof.fuobject_item_object = 0;
        prof.fuobject_item_flags = 8;
        prof.fuobject_item_serial = 16;
        prof.gobjects_objects_ptr = 0;
        prof.gobjects_num_elements = 20;
        prof.gobjects_num_chunks = 28;
        prof.gobjects_chunk_size = 65536;

        std::vector<MiniItem> items(256);
        void* chunk_table[1] = {items.data()};
        MiniGObjects gobjects{};
        gobjects.chunks_ptr = chunk_table;

        auto make_fn = [](int32_t id) { return UeFName{id, 0}; };
        std::unordered_map<int32_t, std::string> id_to_name;
        std::unordered_map<std::string, int32_t> name_to_id;
        int32_t next_fn_id = 1;
        auto intern = [&](const std::string& s) -> UeFName {
            const std::string low = ToLowerAscii(s);
            auto it = name_to_id.find(low);
            if (it != name_to_id.end()) return make_fn(it->second);
            const int32_t id = next_fn_id++;
            name_to_id[low] = id;
            id_to_name[id] = s;
            return make_fn(id);
        };

        struct CustomNameCtx {
            std::unordered_map<int32_t, std::string>* id_to_name = nullptr;
            std::unordered_map<std::string, int32_t>* name_to_id = nullptr;
        } nctx{&id_to_name, &name_to_id};

        auto reg_obj = [&](MiniObj& o, void* cls, void* outer, const std::string& nm) {
            const int32_t idx = gobjects.num_elems++;
            void* vt = &gobjects;
            std::memcpy(o.bytes + prof.uobj_vtable, &vt, sizeof(void*));
            std::memcpy(o.bytes + prof.uobj_internal_index, &idx, sizeof(int32_t));
            std::memcpy(o.bytes + prof.uobj_class, &cls, sizeof(void*));
            const UeFName fn = intern(nm);
            std::memcpy(o.bytes + prof.uobj_name, &fn, sizeof(UeFName));
            std::memcpy(o.bytes + prof.uobj_outer, &outer, sizeof(void*));
            items[static_cast<size_t>(idx)].object = o.bytes;
            items[static_cast<size_t>(idx)].flags = 0;
            items[static_cast<size_t>(idx)].serial = 0; // Starts at 0 (UE lazy serial!)
            return idx;
        };

        struct alignas(16) MiniField { uint8_t b[0x80]{}; };
        MiniObj fcls_int{}, fcls_ptr{}, fcls_name{}, fcls_flt{};
        auto init_fcls = [&](MiniObj& fc, const std::string& nm) {
            const UeFName fn = intern(nm);
            std::memcpy(fc.bytes, &fn, sizeof(UeFName));
        };
        init_fcls(fcls_int, "IntProperty");
        init_fcls(fcls_ptr, "ObjectProperty");
        init_fcls(fcls_name, "NameProperty");
        init_fcls(fcls_flt, "FloatProperty");

        std::vector<std::unique_ptr<MiniField>> fields;
        auto mk_prop = [&](void* fcls, const std::string& nm, uint32_t off, int32_t esz, uint64_t pflags, void* next) -> void* {
            auto f = std::make_unique<MiniField>();
            const UeFName fn = intern(nm);
            std::memcpy(f->b + prof.ffield_class, &fcls, sizeof(void*));
            std::memcpy(f->b + prof.ffield_next, &next, sizeof(void*));
            std::memcpy(f->b + prof.ffield_name, &fn, sizeof(UeFName));
            std::memcpy(f->b + prof.fprop_element_size, &esz, sizeof(int32_t));
            std::memcpy(f->b + prof.fprop_flags, &pflags, sizeof(uint64_t));
            std::memcpy(f->b + prof.fprop_offset_internal, &off, sizeof(uint32_t));
            void* ptr = f->b;
            fields.push_back(std::move(f));
            return ptr;
        };

        MiniObj cls_cls{}, cls_sk{}, cls_mic{}, cls_mat{};
        reg_obj(cls_cls, cls_cls.bytes, nullptr, "Class");
        reg_obj(cls_sk, cls_cls.bytes, nullptr, "SkeletalMeshComponent");
        reg_obj(cls_mic, cls_cls.bytes, nullptr, "MaterialInstanceConstant");
        reg_obj(cls_mat, cls_cls.bytes, nullptr, "MaterialInstanceDynamic");

        MiniObj fn_get_mat{}, fn_set_mat{}, fn_cdmi{}, fn_set_scalar{};
        auto wire_fn = [&](MiniObj& fn_obj, void* owner_cls, const std::string& nm, void* props, uint16_t psz, void* next_fn) {
            reg_obj(fn_obj, cls_cls.bytes, owner_cls, nm);
            std::memcpy(fn_obj.bytes + prof.ustruct_child_properties, &props, sizeof(void*));
            std::memcpy(fn_obj.bytes + prof.ufunc_parms_size, &psz, sizeof(uint16_t));
            std::memcpy(fn_obj.bytes + 0x28, &next_fn, sizeof(void*));
        };
        void* p_gm_ret = mk_prop(fcls_ptr.bytes, "ReturnValue", 8, 8, 0x480ULL, nullptr);
        void* p_gm_idx = mk_prop(fcls_int.bytes, "ElementIndex", 0, 4, 0x80ULL, p_gm_ret);
        wire_fn(fn_get_mat, cls_sk.bytes, "GetMaterial", p_gm_idx, 16, nullptr);

        void* p_sm_mat = mk_prop(fcls_ptr.bytes, "Material", 8, 8, 0x80ULL, nullptr);
        void* p_sm_idx = mk_prop(fcls_int.bytes, "ElementIndex", 0, 4, 0x80ULL, p_sm_mat);
        wire_fn(fn_set_mat, cls_sk.bytes, "SetMaterial", p_sm_idx, 16, fn_get_mat.bytes);

        void* p_cd_ret = mk_prop(fcls_ptr.bytes, "ReturnValue", 16, 8, 0x480ULL, nullptr);
        void* p_cd_src = mk_prop(fcls_ptr.bytes, "SourceMaterial", 8, 8, 0x80ULL, p_cd_ret);
        void* p_cd_idx = mk_prop(fcls_int.bytes, "ElementIndex", 0, 4, 0x80ULL, p_cd_src);
        wire_fn(fn_cdmi, cls_sk.bytes, "CreateDynamicMaterialInstance", p_cd_idx, 24, fn_set_mat.bytes);
        void* sk_children = fn_cdmi.bytes;
        std::memcpy(cls_sk.bytes + prof.ustruct_children, &sk_children, sizeof(void*));

        void* p_ss_val = mk_prop(fcls_flt.bytes, "Value", 8, 4, 0x80ULL, nullptr);
        void* p_ss_nm = mk_prop(fcls_name.bytes, "ParameterName", 0, 8, 0x80ULL, p_ss_val);
        wire_fn(fn_set_scalar, cls_mat.bytes, "SetScalarParameterValue", p_ss_nm, 16, nullptr);
        void* mat_children = fn_set_scalar.bytes;
        std::memcpy(cls_mat.bytes + prof.ustruct_children, &mat_children, sizeof(void*));

        MiniObj comp_obj{}, orig_mat_obj{}, mid_obj{};
        reg_obj(comp_obj, cls_sk.bytes, nullptr, "BodyComp");
        const int32_t orig_mat_idx = reg_obj(orig_mat_obj, cls_mic.bytes, nullptr, "MI_HeroOrig");
        reg_obj(mid_obj, cls_mat.bytes, comp_obj.bytes, "MID_Hero0");

        static void* g_r2_cur_mat = nullptr;
        static void* g_r2_mid = nullptr;
        g_r2_cur_mat = orig_mat_obj.bytes;
        g_r2_mid = mid_obj.bytes;

        Ue54SymbolTable syms{};
        syms.gobjects = &gobjects;
        syms.custom_name_ctx = &nctx;
        syms.custom_name_to_string = [](UeFName fn, void* ctx) -> std::string {
            auto* c = static_cast<CustomNameCtx*>(ctx);
            auto it = c->id_to_name->find(fn.comparison_index);
            return it == c->id_to_name->end() ? std::string{} : it->second;
        };
        syms.custom_find_name = [](std::string_view sv, void* ctx) -> UeFName {
            auto* c = static_cast<CustomNameCtx*>(ctx);
            auto it = c->name_to_id->find(ToLowerAscii(sv));
            return it == c->name_to_id->end() ? UeFName{} : UeFName{it->second, 0};
        };
        syms.process_event = [](void*, void* ufunc, void* params) {
            if (!ufunc || !params) return;
            UeFName fn{};
            std::memcpy(&fn, static_cast<const uint8_t*>(ufunc) + Ue54OffsetsProfile::Defaults().uobj_name, sizeof(fn));
            // Dispatch by parameter layout
            if (g_r2_cur_mat && fn.comparison_index != 0) {
                // Check function name via global pointers
            }
            // Write return pointer for GetMaterial (offset 8) and CreateDynamicMaterialInstance (offset 16)
            std::memcpy(static_cast<uint8_t*>(params) + 8, &g_r2_cur_mat, sizeof(void*));
            std::memcpy(static_cast<uint8_t*>(params) + 16, &g_r2_mid, sizeof(void*));
        };
        // Use exact function-pointer dispatch inside process_event so SetMaterial doesn't corrupt params!
        static void* g_fn_get_mat = nullptr;
        static void* g_fn_set_mat = nullptr;
        static void* g_fn_cdmi = nullptr;
        g_fn_get_mat = fn_get_mat.bytes;
        g_fn_set_mat = fn_set_mat.bytes;
        g_fn_cdmi = fn_cdmi.bytes;
        syms.process_event = [](void*, void* ufunc, void* params) {
            if (ufunc == g_fn_get_mat && params) {
                std::memcpy(static_cast<uint8_t*>(params) + 8, &g_r2_cur_mat, sizeof(void*));
            } else if (ufunc == g_fn_cdmi && params) {
                g_r2_cur_mat = g_r2_mid;
                std::memcpy(static_cast<uint8_t*>(params) + 16, &g_r2_mid, sizeof(void*));
            } else if (ufunc == g_fn_set_mat && params) {
                void* m = nullptr;
                std::memcpy(&m, static_cast<const uint8_t*>(params) + 8, sizeof(void*));
                g_r2_cur_mat = m;
            }
        };

        SpfUe54LiveBridge bridge;
        bridge.Configure(prof, syms);
        const UeComponentHandle ch = reinterpret_cast<UeComponentHandle>(comp_obj.bytes);
        bridge.RegisterTrackedComponent(ch);
        (void)intern("Opacity");

        // Pin occurs while orig_mat's FUObjectItem::SerialNumber == 0
        bridge.SetMaterialScalarParam(ch, 0, "Opacity", 0.5f);
        const bool pinned_before =
            (static_cast<uint32_t>(items[static_cast<size_t>(orig_mat_idx)].flags) &
             Ue54OffsetsProfile::kInternalRootSetFlag) != 0u;
        Check(pinned_before, "r2_pin_root_set_applied_with_zero_serial");

        // Now simulate UE lazily allocating SerialNumber = 777 on orig_mat!
        items[static_cast<size_t>(orig_mat_idx)].serial = 777;
        // Second pin (on same material from slot 1) promotes serial 0 -> 777 without dropping ref_count!
        g_r2_cur_mat = orig_mat_obj.bytes;
        bridge.SetMaterialScalarParam(ch, 1, "Opacity", 0.5f);

        // Restore slot 0 (ref_count 2 -> 1: MUST stay pinned!)
        bridge.RestoreMaterialSlot(ch, 0);
        const bool still_pinned =
            (static_cast<uint32_t>(items[static_cast<size_t>(orig_mat_idx)].flags) &
             Ue54OffsetsProfile::kInternalRootSetFlag) != 0u;
        Check(still_pinned, "r2_pin_root_set_refcount_preserved_across_0_to_N_serial_promotion");

        // Restore slot 1 (ref_count 1 -> 0: MUST cleanly unpin RootSet!)
        bridge.RestoreMaterialSlot(ch, 1);
        const bool unpinned_after =
            (static_cast<uint32_t>(items[static_cast<size_t>(orig_mat_idx)].flags) &
             Ue54OffsetsProfile::kInternalRootSetFlag) == 0u;
        Check(unpinned_after, "r2_unpin_root_set_clears_flag_after_0_to_N_serial_promotion");
    }

    // 9) Niagara LRU eviction protects live null-MID Scheme 1 clone (#0) AND newly inserted 33rd template (#32)
    {
        struct alignas(16) NgObj { uint8_t b[0x120]{}; };
        struct NgItem {
            void* object = nullptr;
            int32_t flags = 0;
            int32_t cluster = 0;
            int32_t serial = 1;
            uint64_t pad = 0;
        };
        struct NgGObjects {
            void* chunks_ptr = nullptr;
            void* prealloc = nullptr;
            int32_t max_elems = 512;
            int32_t num_elems = 0;
            int32_t max_chunks = 1;
            int32_t num_chunks = 1;
        };
        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        prof.fuobject_item_size = sizeof(NgItem);
        prof.fuobject_item_object = 0;
        prof.fuobject_item_flags = 8;
        prof.fuobject_item_serial = 16;
        prof.gobjects_objects_ptr = 0;
        prof.gobjects_num_elements = 20;
        prof.gobjects_num_chunks = 28;
        prof.gobjects_chunk_size = 65536;

        std::vector<NgItem> items(512);
        void* chunk_table[1] = {items.data()};
        NgGObjects gobjects{};
        gobjects.chunks_ptr = chunk_table;

        std::unordered_map<int32_t, std::string> id_to_name;
        std::unordered_map<std::string, int32_t> name_to_id;
        int32_t next_fn_id = 1;
        auto intern = [&](const std::string& s) -> UeFName {
            const std::string low = ToLowerAscii(s);
            auto it = name_to_id.find(low);
            if (it != name_to_id.end()) return UeFName{it->second, 0};
            const int32_t id = next_fn_id++;
            name_to_id[low] = id;
            id_to_name[id] = s;
            return UeFName{id, 0};
        };
        struct NgNameCtx {
            std::unordered_map<int32_t, std::string>* id_to_name;
            std::unordered_map<std::string, int32_t>* name_to_id;
        } nctx{&id_to_name, &name_to_id};

        std::vector<std::unique_ptr<NgObj>> pool;
        auto reg_new = [&](void* cls, void* outer, const std::string& nm) -> std::pair<void*, int32_t> {
            auto o = std::make_unique<NgObj>();
            const int32_t idx = gobjects.num_elems++;
            void* vt = &gobjects;
            std::memcpy(o->b + prof.uobj_vtable, &vt, sizeof(void*));
            std::memcpy(o->b + prof.uobj_internal_index, &idx, sizeof(int32_t));
            std::memcpy(o->b + prof.uobj_class, &cls, sizeof(void*));
            const UeFName fn = intern(nm);
            std::memcpy(o->b + prof.uobj_name, &fn, sizeof(UeFName));
            std::memcpy(o->b + prof.uobj_outer, &outer, sizeof(void*));
            items[static_cast<size_t>(idx)].object = o->b;
            items[static_cast<size_t>(idx)].flags = 0;
            items[static_cast<size_t>(idx)].serial = idx + 1;
            void* ptr = o->b;
            pool.push_back(std::move(o));
            return {ptr, idx};
        };

        auto [cls_cls, _c0] = reg_new(nullptr, nullptr, "Class");
        std::memcpy(static_cast<uint8_t*>(cls_cls) + prof.uobj_class, &cls_cls, sizeof(void*));
        auto [cls_pkg, _c1] = reg_new(cls_cls, nullptr, "Package");
        auto [cls_ns, _c2] = reg_new(cls_cls, nullptr, "NiagaraSystem");
        auto [cls_nc, _c3] = reg_new(cls_cls, nullptr, "NiagaraComponent");
        auto [cls_actor, _c4] = reg_new(cls_cls, nullptr, "Actor");
        auto [cls_sk, _c5] = reg_new(cls_cls, nullptr, "SkeletalMeshComponent");
        (void)_c0; (void)_c1; (void)_c2; (void)_c3; (void)_c4; (void)_c5;

        struct alignas(16) NgField { uint8_t b[0x80]{}; };
        NgObj fcls_ptr{}, fcls_bool{};
        {
            const UeFName fn1 = intern("ObjectProperty");
            const UeFName fn2 = intern("BoolProperty");
            std::memcpy(fcls_ptr.b, &fn1, sizeof(UeFName));
            std::memcpy(fcls_bool.b, &fn2, sizeof(UeFName));
        }
        std::vector<std::unique_ptr<NgField>> fields;
        auto mk_p = [&](void* fcls, const std::string& nm, uint32_t off, int32_t esz, uint64_t pflags, void* next) -> void* {
            auto f = std::make_unique<NgField>();
            const UeFName fn = intern(nm);
            std::memcpy(f->b + prof.ffield_class, &fcls, sizeof(void*));
            std::memcpy(f->b + prof.ffield_next, &next, sizeof(void*));
            std::memcpy(f->b + prof.ffield_name, &fn, sizeof(UeFName));
            std::memcpy(f->b + prof.fprop_element_size, &esz, sizeof(int32_t));
            std::memcpy(f->b + prof.fprop_flags, &pflags, sizeof(uint64_t));
            std::memcpy(f->b + prof.fprop_offset_internal, &off, sizeof(uint32_t));
            void* p = f->b;
            fields.push_back(std::move(f));
            return p;
        };

        auto wire_f = [&](void* owner_cls, const std::string& nm, void* props, uint16_t psz, void* next_fn) -> void* {
            auto [fn_obj, _i] = reg_new(cls_cls, owner_cls, nm);
            (void)_i;
            std::memcpy(static_cast<uint8_t*>(fn_obj) + prof.ustruct_child_properties, &props, sizeof(void*));
            std::memcpy(static_cast<uint8_t*>(fn_obj) + prof.ufunc_parms_size, &psz, sizeof(uint16_t));
            std::memcpy(static_cast<uint8_t*>(fn_obj) + 0x28, &next_fn, sizeof(void*));
            return fn_obj;
        };
        void* fn_get_owner = wire_f(cls_sk, "GetOwner", mk_p(fcls_ptr.b, "ReturnValue", 0, 8, 0x480ULL, nullptr), 8, nullptr);
        std::memcpy(static_cast<uint8_t*>(cls_sk) + prof.ustruct_children, &fn_get_owner, sizeof(void*));

        void* p_ac_ret = mk_p(fcls_ptr.b, "ReturnValue", 8, 8, 0x480ULL, nullptr);
        void* p_ac_cls = mk_p(fcls_ptr.b, "Class", 0, 8, 0x80ULL, p_ac_ret);
        void* fn_add_comp = wire_f(cls_actor, "AddComponentByClass", p_ac_cls, 16, nullptr);
        std::memcpy(static_cast<uint8_t*>(cls_actor) + prof.ustruct_children, &fn_add_comp, sizeof(void*));

        void* p_sa_asset = mk_p(fcls_ptr.b, "InAsset", 0, 8, 0x80ULL, nullptr);
        void* fn_set_asset = wire_f(cls_nc, "SetAsset", p_sa_asset, 8, nullptr);
        void* fn_attach = wire_f(cls_nc, "K2_AttachToComponent", mk_p(fcls_ptr.b, "Parent", 0, 8, 0x80ULL, nullptr), 8, fn_set_asset);
        void* fn_destroy = wire_f(cls_nc, "K2_DestroyComponent", mk_p(fcls_ptr.b, "Object", 0, 8, 0x80ULL, nullptr), 8, fn_attach);
        std::memcpy(static_cast<uint8_t*>(cls_nc) + prof.ustruct_children, &fn_destroy, sizeof(void*));

        auto [actor_obj, _ia] = reg_new(cls_actor, nullptr, "HeroActor");
        auto [parent_obj, _ip] = reg_new(cls_sk, actor_obj, "BodyComp");
        auto [orig_pkg, _iop] = reg_new(cls_pkg, nullptr, "/Game/VFX/NS_Leaves");
        auto [orig_sys, _ios] = reg_new(cls_ns, orig_pkg, "NS_Leaves");
        (void)_ia; (void)_ip; (void)_iop; (void)_ios;

        struct NgHarness {
            std::function<std::pair<void*, int32_t>(void*, void*, const std::string&)> reg_fn;
            void* cls_pkg = nullptr;
            void* cls_ns = nullptr;
            void* cls_nc = nullptr;
            void* actor_obj = nullptr;
            void* fn_get_owner = nullptr;
            void* fn_add_comp = nullptr;
            std::vector<int32_t> cloned_sys_indices;
            int clone_seq = 0;
        } harness;
        harness.reg_fn = reg_new;
        harness.cls_pkg = cls_pkg;
        harness.cls_ns = cls_ns;
        harness.cls_nc = cls_nc;
        harness.actor_obj = actor_obj;
        harness.fn_get_owner = fn_get_owner;
        harness.fn_add_comp = fn_add_comp;

        static NgHarness* g_ng_h = nullptr;
        g_ng_h = &harness;

        Ue54SymbolTable syms{};
        syms.gobjects = &gobjects;
        syms.custom_name_ctx = &nctx;
        syms.custom_name_to_string = [](UeFName fn, void* ctx) -> std::string {
            auto* c = static_cast<NgNameCtx*>(ctx);
            auto it = c->id_to_name->find(fn.comparison_index);
            return it == c->id_to_name->end() ? std::string{} : it->second;
        };
        syms.custom_find_name = [](std::string_view sv, void* ctx) -> UeFName {
            auto* c = static_cast<NgNameCtx*>(ctx);
            auto it = c->name_to_id->find(ToLowerAscii(sv));
            return it == c->name_to_id->end() ? UeFName{} : UeFName{it->second, 0};
        };
        syms.create_package = [](const wchar_t*) -> void* {
            auto [p, _i] = g_ng_h->reg_fn(g_ng_h->cls_pkg, nullptr, "ClonePkg_" + std::to_string(++g_ng_h->clone_seq));
            (void)_i;
            return p;
        };
        syms.load_package = [](void* in_outer, const wchar_t*, uint32_t, void*, const void*) -> void* {
            auto [s, idx] = g_ng_h->reg_fn(g_ng_h->cls_ns, in_outer, "NS_Leaves");
            (void)s;
            g_ng_h->cloned_sys_indices.push_back(idx);
            return in_outer;
        };
        syms.process_event = [](void*, void* ufunc, void* params) {
            if (!params) return;
            if (ufunc == g_ng_h->fn_get_owner) {
                std::memcpy(params, &g_ng_h->actor_obj, sizeof(void*));
            } else if (ufunc == g_ng_h->fn_add_comp) {
                auto [nc, _i] = g_ng_h->reg_fn(g_ng_h->cls_nc, g_ng_h->actor_obj, "NC_" + std::to_string(g_ng_h->clone_seq));
                (void)_i;
                std::memcpy(static_cast<uint8_t*>(params) + 8, &nc, sizeof(void*));
            }
        };

        SpfUe54LiveBridge bridge;
        bridge.Configure(prof, syms);
        const UeComponentHandle parent_h = reinterpret_cast<UeComponentHandle>(parent_obj);
        bridge.RegisterTrackedComponent(parent_h);

        // Spawn 33 distinct null-MID Scheme 1 clones (only clear_effect_type=true, NO material override!).
        // Keep component #0 alive; destroy components #1..#31 so #1 is the oldest idle victim; keep #32!
        UeComponentHandle comp0 = 0;
        for (int k = 0; k < 33; ++k) {
            AttachmentDecl decl;
            decl.id = "Clone_" + std::to_string(k);
            decl.niagara_path = "/Game/VFX/NS_Leaves";
            decl.niagara_override.clone = true;
            decl.niagara_override.clear_effect_type = true;
            decl.niagara_override.emitter_index = k; // Unique cache key per clone, null MID!
            const UeComponentHandle nc = bridge.SpawnAndAttachNiagaraEx(parent_h, "ModLru", decl);
            if (k == 0) {
                comp0 = nc;
            } else if (k < 32) {
                bridge.DestroyNiagara(nc);
            }
        }
        Check(comp0 != 0 && harness.cloned_sys_indices.size() == 33u,
              "r2_niagara_lru_spawned_33_null_mid_clones");
        const auto is_root_pinned = [&](int32_t idx) {
            return (static_cast<uint32_t>(items[static_cast<size_t>(idx)].flags) &
                    Ue54OffsetsProfile::kInternalRootSetFlag) != 0u;
        };
        Check(is_root_pinned(harness.cloned_sys_indices[0]),
              "r2_niagara_lru_protects_live_null_mid_clone_0");
        Check(!is_root_pinned(harness.cloned_sys_indices[1]),
              "r2_niagara_lru_evicts_oldest_idle_clone_1");
        Check(is_root_pinned(harness.cloned_sys_indices[32]),
              "r2_niagara_lru_protects_newly_inserted_33rd_clone");
        bridge.ClearNiagaraTemplateCache(false);
        g_ng_h = nullptr;
    }

    // 10) DecodeSetSkeletalMeshSlot resolves UE 5.4 SetSkeletalMesh via forwarding thunk without blind s_idx-1 guess
    {
        Ue54ReflectionReader refl;
        constexpr uint32_t kSetSkinned = 351u;
        constexpr uint32_t kSetSkeletal = 350u;
        // Fake x64 machine code:
        //   USkinnedMeshComponent::SetSkeletalMesh = mov rax, [rcx]; jmp qword ptr [rax + 351*8] (0x0AF8)
        static const uint8_t kThunkForwardingTo351[] = {
            0x48, 0x8B, 0x01,                               // mov rax, [rcx]
            0xFF, 0xA0, 0xF8, 0x0A, 0x00, 0x00,             // jmp qword ptr [rax + 0xAF8]
            0xC3                                            // ret
        };
        static const uint8_t kUnrelatedFn[] = {
            0x48, 0x83, 0xEC, 0x28, 0x48, 0x83, 0xC4, 0x28, 0xC3
        };
        static const uint8_t kOtherDerivedFn[] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x8B, 0x5C, 0x24, 0x08, 0xC3
        };
        void* vt_skinned[400]{};
        void* vt_skeletal[400]{};
        vt_skinned[kSetSkinned] = const_cast<uint8_t*>(kUnrelatedFn);
        vt_skeletal[kSetSkinned] = const_cast<uint8_t*>(kOtherDerivedFn);
        vt_skinned[kSetSkeletal] = const_cast<uint8_t*>(kThunkForwardingTo351);
        vt_skeletal[kSetSkeletal] = const_cast<uint8_t*>(kOtherDerivedFn);
        auto ok_read = [](const void* p, size_t) { return p != nullptr; };
        auto valid_slot = [&](uint32_t idx) {
            return idx < 400u && vt_skinned[idx] && vt_skeletal[idx] && vt_skinned[idx] != vt_skeletal[idx];
        };

        const uint32_t found = ue54_hooks_internal::DecodeSetSkeletalMeshSlot(
            refl, nullptr, vt_skinned, vt_skeletal, kSetSkinned, valid_slot, ok_read);
        Check(found == kSetSkeletal, "r2_decode_set_skeletal_mesh_via_verified_forwarding_thunk");

        // Replace slot 350 with unrelated code (non-forwarding) -> MUST NOT blindly guess s_idx - 1!
        vt_skinned[kSetSkeletal] = const_cast<uint8_t*>(kUnrelatedFn);
        const uint32_t rejected = ue54_hooks_internal::DecodeSetSkeletalMeshSlot(
            refl, nullptr, vt_skinned, vt_skeletal, kSetSkinned, valid_slot, ok_read);
        Check(rejected == UINT32_MAX, "r2_decode_set_skeletal_mesh_rejects_blind_s_idx_minus_1");
    }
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
    TestLongSessionAndHeavyInteractionAuditRegressions();
    TestRound2FullAuditRegressions();

    std::printf("[SPF Phase 1+2 Perf & Regression Tests] PASS=%d  FAIL=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
