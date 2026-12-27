#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "assets/spf_embedded_seed.h"
#include "assets/spf_iostore_scanner.h"
#include "assets/spf_resource_manager.h"
#include "core/spf_config.h"
#include "core/spf_expression.h"
#include "core/spf_ini_parser.h"
#include "core/spf_input_router.h"
#include "core/spf_mod_program.h"
#include "core/spf_state_store.h"
#include "core/spf_log.h"
#include "ue/spf_ue54_bridge_internal.h"
#include "ue/spf_ue54_hooks.h"
#include "ue/spf_ue54_live_bridge.h"
#include "ue/spf_ue_runtime.h"
#include "ue/spf_x64_detour.h"
#include "ui/spf_ui_orchestrator.h"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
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

class MockGpuUploader : public IGpuTextureUploader {
public:
    uint64_t next_id = 100;
    int upload_calls = 0;
    int release_calls = 0;

    bool UploadRgba8(const DecodedRgbaImage& img, GpuTextureHandle& out_handle) override {
        if (!img.Valid()) return false;
        out_handle.texture_id = next_id++;
        out_handle.width = img.width;
        out_handle.height = img.height;
        ++upload_calls;
        return true;
    }
    bool UploadPrebakedDds(const PrebakedDdsTexture& dds, GpuTextureHandle& out_handle) override {
        if (!dds.Valid()) return false;
        out_handle.texture_id = next_id++;
        out_handle.width = dds.width;
        out_handle.height = dds.height;
        ++upload_calls;
        return true;
    }
    void ReleaseTexture(const GpuTextureHandle& h) override {
        if (h.IsValid()) ++release_calls;
    }
};

class MockUeBackend : public IUeEngineBackend {
public:
    std::unordered_map<UeComponentHandle, std::unordered_map<int, bool>> sections;
    std::unordered_map<UeComponentHandle, std::unordered_map<std::string, float>> morphs;
    std::unordered_map<UeComponentHandle, std::unordered_map<std::string, float>> scalars;
    std::unordered_map<UeComponentHandle, bool> attach_vis;
    std::unordered_map<UeComponentHandle, bool> niagara_vis;
    std::unordered_map<UeComponentHandle, std::vector<std::string>> bone_paths;
    std::unordered_map<UeComponentHandle, std::unordered_map<std::string, UeNativePhysicsNodeHandle>> existing_phys_nodes;
    std::unordered_map<UeNativePhysicsNodeHandle, UeNativePhysicsSettings> overridden_phys;
    int restored_phys_count = 0;
    int reset_native_phys_count = 0;
    std::vector<std::string> played_anims;
    int reset_dynamics_count = 0;
    int disable_ppabp_calls = 0;
    bool last_disable_ppabp = true;
    UeComponentHandle next_attach = 0x9000;
    UeComponentHandle next_niagara = 0xA000;
    UeAnimInstanceHandle next_anim_inst = 0x5000;
    std::unordered_map<UeAnimInstanceHandle, std::string> anim_inst_names;
    std::unordered_map<UeComponentHandle, void*> ppabp_ptrs;
    std::unordered_map<UeComponentHandle, std::unordered_map<std::string, double>> anim_scalar_props;
    std::unordered_map<UeComponentHandle, ComponentVisibilityStatus> visibility_status;
    mutable int visibility_query_count = 0;

    ComponentVisibilityStatus QueryComponentVisibility(UeComponentHandle comp, EntitySource source) override {
        ++visibility_query_count;
        auto it = visibility_status.find(comp);
        if (it != visibility_status.end()) return it->second;
        return IUeEngineBackend::QueryComponentVisibility(comp, source);
    }

    void SetAnimInstanceScalarProperty(UeComponentHandle comp, const std::string& prop_name, double value) override {
        anim_scalar_props[comp][prop_name] = value;
    }
    void* GetPostProcessAnimInstancePtr(UeComponentHandle comp) const override {
        auto it = ppabp_ptrs.find(comp);
        return (it == ppabp_ptrs.end()) ? nullptr : it->second;
    }

    void SetMaterialSectionVisible(UeComponentHandle comp, int /*lod*/, int section_index, bool visible) override {
        sections[comp][section_index] = visible;
    }
    void SetMorphTargetWeight(UeComponentHandle comp, const std::string& morph_name, float weight) override {
        morphs[comp][morph_name] = weight;
    }
    void SetMaterialScalarParam(UeComponentHandle comp, int slot_index, const std::string& param_name, float value) override {
        scalars[comp][std::to_string(slot_index) + ":" + param_name] = value;
    }
    UeComponentHandle SpawnAndAttachMesh(
        UeComponentHandle /*parent*/, const std::string& /*mesh*/, const std::string& /*bone*/,
        bool /*copy_pose*/, const std::array<float, 9>& /*off*/, const std::string& /*loop*/,
        const std::string& /*ppabp*/) override {
        const UeComponentHandle h = next_attach++;
        attach_vis[h] = true;
        return h;
    }
    void SetAttachmentVisible(UeComponentHandle child_comp, bool visible) override {
        attach_vis[child_comp] = visible;
    }
    void DestroyAttachment(UeComponentHandle child_comp) override {
        attach_vis.erase(child_comp);
    }
    UeComponentHandle SpawnAndAttachNiagara(
        UeComponentHandle, const std::string&, const std::string&, const std::array<float, 9>&) override {
        const UeComponentHandle h = next_niagara++;
        niagara_vis[h] = true;
        return h;
    }
    void SetNiagaraVisible(UeComponentHandle niagara_comp, bool visible) override {
        niagara_vis[niagara_comp] = visible;
    }
    void DestroyNiagara(UeComponentHandle niagara_comp) override {
        niagara_vis.erase(niagara_comp);
    }
    void PlayAnimationAsset(UeComponentHandle /*comp*/, const std::string& ue_asset_path, AnimPlayMode, bool, float) override {
        played_anims.push_back(ue_asset_path);
    }
    void StopAnimationAsset(UeComponentHandle, const std::string&) override {}
    UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle, const std::string& ppabp_class_path) override {
        const UeAnimInstanceHandle h = next_anim_inst++;
        anim_inst_names[h] = ppabp_class_path;
        return h;
    }
    void DestroySecondaryAnimInstance(UeComponentHandle, UeAnimInstanceHandle inst) override {
        anim_inst_names.erase(inst);
    }
    void ResetSecondaryDynamics(UeAnimInstanceHandle) override {
        ++reset_dynamics_count;
    }
    void SetDisablePostProcessBlueprint(UeComponentHandle, bool disable) override {
        ++disable_ppabp_calls;
        last_disable_ppabp = disable;
    }
    std::vector<std::string> GetComponentBonePaths(UeComponentHandle comp) const override {
        auto it = bone_paths.find(comp);
        return (it == bone_paths.end()) ? std::vector<std::string>{} : it->second;
    }
    UeNativePhysicsNodeHandle FindExistingNativePhysicsNode(UeComponentHandle comp, const std::string& bone_name) override {
        auto cit = existing_phys_nodes.find(comp);
        if (cit == existing_phys_nodes.end()) return 0;
        auto bit = cit->second.find(bone_name);
        return (bit == cit->second.end()) ? 0 : bit->second;
    }
    void OverrideNativePhysicsSettings(UeComponentHandle, UeNativePhysicsNodeHandle existing_node, const UeNativePhysicsSettings& settings) override {
        overridden_phys[existing_node] = settings;
    }
    void RestoreNativePhysicsNode(UeComponentHandle, UeNativePhysicsNodeHandle existing_node) override {
        overridden_phys.erase(existing_node);
        ++restored_phys_count;
    }
    void ResetNativePhysicsNode(UeNativePhysicsNodeHandle) override {
        ++reset_native_phys_count;
    }
};

void TestExpressionVm() {
    double vars[2] = {2.0, 0.5};
    auto lookup = [](std::string_view n) -> int {
        if (EqualsIgnoreCase(n, "$a")) return 0;
        if (EqualsIgnoreCase(n, "$b")) return 1;
        return -1;
    };
    CompiledExpression ce;
    std::string err;
    Check(CompileExpression("clamp($a * 0.25 + $b, 0, 1) == 1 && event.source == \"keyboard\" && target.source != \"ui\"",
                            lookup, nullptr, ce, err),
          "expr_compile_complex");
    ExprEvalContext ctx;
    ctx.vars = vars;
    ctx.var_count = 2;
    ctx.event_source = "keyboard";
    ctx.target_source = "world";
    double out = 0.0;
    Check(EvalExpression(ce, ctx, out, err) && std::fabs(out - 1.0) < 1e-6, "expr_eval_complex_true");

    // Short-circuit prevents divide-by-zero!
    CompiledExpression sc;
    Check(CompileExpression("false && (1 / 0 == 1)", lookup, nullptr, sc, err), "expr_compile_short_circuit");
    Check(EvalExpression(sc, ctx, out, err) && std::fabs(out) < 1e-6, "expr_eval_short_circuit_no_div0");

    // Actual divide-by-zero fails cleanly
    CompiledExpression div0;
    Check(CompileExpression("1 / 0", lookup, nullptr, div0, err), "expr_compile_div0");
    Check(!EvalExpression(div0, ctx, out, err), "expr_eval_div0_rejected");
}

void TestExamplesAndStateStore() {
    static constexpr const char* kTransitionLogicIni = R"(
[Mod]
format=1
id=Test_Local_Transition
name=Test Transition
type=logic
[ParameterDissolveEnabled]
variable=$dissolve_enabled
type=bool
default=true
[ParameterDissolveSeconds]
variable=$dissolve_seconds
type=float
default=0.55
min=0.05
max=2.0
[TransitionOutfitDissolve]
progress=WeaponDissolve
seconds=$dissolve_seconds
show=begin
hide=end
from=0.0
to=1.0
[RuleGlobalOutfitDissolve]
scope=global
on=section.visibility.changed
when=$dissolve_enabled && event.source == "keyboard" && target.source != "ui"
do=transition OutfitDissolve
)";
    IniDocument alf_doc, dissolve_doc;
    Check(ParseIniFile("examples\\Alf_Deluxe\\mod.ini", alf_doc), "parse_alf_deluxe_ini");
    Check(ParseIniText(kTransitionLogicIni, "transition_logic.ini", dissolve_doc), "parse_global_dissolve_ini");

    ModProgram alf_prog, dissolve_prog;
    Check(CompileModProgramFromIni(alf_doc, "examples\\Alf_Deluxe", alf_prog), "compile_alf_deluxe");
    Check(CompileModProgramFromIni(dissolve_doc, "", dissolve_prog), "compile_global_dissolve");

    Check(alf_prog.toggle_groups.size() == 3, "alf_has_3_toggle_groups");
    Check(alf_prog.toggle_groups[0].ui_style == ToggleUiStyle::Card, "alf_group0_card");
    Check(alf_prog.toggle_groups[1].ui_style == ToggleUiStyle::Switch, "alf_group1_switch");
    Check(alf_prog.toggle_groups[2].ui_style == ToggleUiStyle::Pills, "alf_group2_pills");
    Check(alf_prog.physics_layers.size() == 2, "alf_has_pre_and_post_physics");
    Check(alf_prog.physics_layers[0].phase == PhysicsPhase::Pre, "alf_physics0_pre");
    Check(alf_prog.physics_layers[1].phase == PhysicsPhase::Post, "alf_physics1_post");
    Check(alf_prog.attachments.size() == 1, "alf_has_wings_attachment");

    // Also create a second mod sharing sync=alf to verify cross-pack sync!
    const char* npc_ini = R"(
[Mod]
format=1
id=Alf_Dealer_Separate
name=阿芙荷官包
sync=alf
[TargetDealer]
meshes=/Game/ArtRes/CharRes/NPC/Class_S/AlfDealer/SK_AlfDealer
[ToggleGroupOuter]
label=外套与裙摆
managed=1, 4
state.0.label=完整
state.0.hide=
state.1.label=脱外套
state.1.hide=1
state.2.label=轻装
state.2.hide=1, 4
)";
    IniDocument dealer_doc;
    ModProgram dealer_prog;
    Check(ParseIniText(npc_ini, "dealer.ini", dealer_doc), "parse_dealer_ini");
    Check(CompileModProgramFromIni(dealer_doc, "", dealer_prog), "compile_dealer");

    SpfStateStore store;
    auto rep = store.PublishGeneration({alf_prog, dissolve_prog, dealer_prog});
    Check(rep.loaded_mods == 3 && rep.failed_mods == 0, "publish_gen1_3_mods");

    ExprEvalContext env;
    env.target_source = "world";
    std::vector<RuntimeCommand> cmds;

    // Cycle group 0 twice: 0 -> 1 -> 2 (triggers RuleTransformOnLight -> PlayAnim Transform + Global Dissolve + Sync to Dealer!)
    Check(store.CycleToggleGroup("Alf_Deluxe", 0, EventSource::Keyboard, env, cmds), "cycle_outer_0_to_1");
    Check(store.CycleToggleGroup("Alf_Deluxe", 0, EventSource::Keyboard, env, cmds), "cycle_outer_1_to_2");

    bool saw_play_transform = false;
    bool saw_global_dissolve = false;
    for (const auto& c : cmds) {
        if (c.kind == RuntimeCommand::Kind::PlayAnim && c.target_id == "Transform") saw_play_transform = true;
        if (c.kind == RuntimeCommand::Kind::RunTransition && c.target_id == "OutfitDissolve") saw_global_dissolve = true;
    }
    Check(saw_play_transform, "rule_triggered_play_transform_anim");
    Check(saw_global_dissolve, "global_rule_triggered_outfit_dissolve");

    // Verify sync=alf propagated state=2 to separate Dealer mod!
    SectionAppearanceState dealer_app;
    Check(store.EvaluateAppearance("Alf_Dealer_Separate", env, dealer_app), "eval_dealer_appearance");
    Check(!dealer_app.section_visible[1] && !dealer_app.section_visible[4], "sync_channel_propagated_to_dealer");

    // Verify state=2 on Alf disabled SkirtPhys and enabled Wings attachment!
    SectionAppearanceState alf_app;
    Check(store.EvaluateAppearance("Alf_Deluxe", env, alf_app), "eval_alf_appearance");
    Check(!alf_app.section_visible[2] && !alf_app.section_visible[3] && !alf_app.section_visible[5], "alf_state2_hides_sections");
    Check(!alf_app.physics_enabled["SkirtPhys"], "alf_state2_disables_skirt_physics");
    Check(alf_app.attachment_visible["Wings"], "alf_state2_shows_wings");

    // Verify F10 rollback when a broken mod.ini is published!
    ModProgram broken;
    broken.mod_id = "Alf_Deluxe";
    broken.valid = false;
    broken.diagnostics.push_back({12, "RuleBad", "Syntax error"});
    auto rep2 = store.PublishGeneration({broken, dissolve_prog, dealer_prog});
    Check(rep2.failed_mods == 1 && rep2.preserved_mods == 1, "f10_rollback_preserves_last_valid_mod");
    const auto* kept_st = store.FindState("Alf_Deluxe");
    Check(kept_st != nullptr && std::fabs(kept_st->configured[0] - 2.0) < 1e-6, "f10_rollback_keeps_user_state");

    // Verify state.ini persistence round-trip
    const std::string tmp_state = "build\\tests\\test_state.ini";
    Check(store.SavePersistedState(tmp_state), "save_state_ini");
    SpfStateStore store2;
    Check(store2.LoadPersistedState(tmp_state), "load_state_ini");
    store2.PublishGeneration({alf_prog, dissolve_prog, dealer_prog});
    const auto* restored = store2.FindState("Alf_Deluxe");
    Check(restored != nullptr && std::fabs(restored->configured[0] - 2.0) < 1e-6, "state_ini_roundtrip_restored");
    std::error_code ec;
    std::filesystem::remove(tmp_state, ec);
}

void TestTransactionalActionAndCycles() {
    const char* ini = R"(
[Mod]
format=1
id=TxTest
[ParameterA]
variable=$a
type=int
default=0
min=0
max=2
[ActionBad]
code=
    $a = 1
    $a = 99
)";
    IniDocument doc;
    ModProgram prog;
    Check(ParseIniText(ini, "tx.ini", doc), "parse_tx_ini");
    Check(CompileModProgramFromIni(doc, "", prog), "compile_tx");
    SpfStateStore store;
    store.PublishGeneration({prog});

    ExprEvalContext env;
    std::vector<RuntimeCommand> cmds;
    std::string err;
    Check(!store.ExecuteAction("TxTest", 0, EventSource::Panel, env, cmds, &err), "tx_action_fails_on_oob");
    Check(std::fabs(store.FindState("TxTest")->configured[0] - 0.0) < 1e-6, "tx_action_atomic_rollback_a_still_0");

    // Cyclic action calls rejected at compile time
    const char* cyc_ini = R"(
[Mod]
format=1
id=CycTest
[ActionA]
code=
    call ActionB
[ActionB]
code=
    call ActionA
)";
    IniDocument cdoc;
    ModProgram cprog;
    Check(ParseIniText(cyc_ini, "cyc.ini", cdoc), "parse_cyc_ini");
    Check(!CompileModProgramFromIni(cdoc, "", cprog), "compile_rejects_action_call_cycle");
}

void TestInputRouterAndConflicts() {
    IniDocument alf_doc;
    ModProgram alf_prog;
    ParseIniFile("examples\\Alf_Deluxe\\mod.ini", alf_doc);
    CompileModProgramFromIni(alf_doc, "examples\\Alf_Deluxe", alf_prog);

    SpfStateStore store;
    store.PublishGeneration({alf_prog});

    SpfInputRouter router;
    router.SetGlobalConfig(GlobalConfig::Defaults());
    ExprEvalContext env;

    // Insert (INS) opens panel even in UIOnly; Ctrl+Insert forces ASI layered panel
    auto r1 = router.OnKeyEvent(ParseVirtualKeyName("Insert"), true, kModNone, store, env);
    Check(r1.toggle_panel_requested && !r1.force_asi_panel_requested && r1.consumed, "input_ins_toggles_panel");
    router.OnKeyEvent(ParseVirtualKeyName("Insert"), false, kModNone, store, env);

    auto r_ctrl_ins = router.OnKeyEvent(ParseVirtualKeyName("Insert"), true, kModCtrl, store, env);
    Check(r_ctrl_ins.force_asi_panel_requested && !r_ctrl_ins.toggle_panel_requested && r_ctrl_ins.consumed,
          "input_ctrl_ins_forces_asi_panel");
    router.OnKeyEvent(ParseVirtualKeyName("Insert"), false, kModCtrl, store, env);

    // NumPad1 cycles Outer group when panel is closed & focused
    auto r2 = router.OnKeyEvent(ParseVirtualKeyName("NumPad1"), true, kModNone, store, env);
    Check(r2.consumed && std::fabs(store.FindState("Alf_Deluxe")->configured[0] - 1.0) < 1e-6, "input_numpad1_cycles_outer");
    router.OnKeyEvent(ParseVirtualKeyName("NumPad1"), false, kModNone, store, env);

    // Default all_active policy: BOTH on-screen Alf + NPC Ashley toggle on shared NumPad1!
    // Cross-mod shared NumPad1 is intentional and MUST NOT be flagged as a conflict by FindConflicts().
    const char* npc_ini =
        "[Mod]\nformat=1\nid=Npc_Ashley\nname=NPC Ashley\n[TargetMesh]\nmeshes=/Game/SK_Ashley\n"
        "[ToggleGroupCoat]\nid=coat\nlabel=Coat\nkey=NumPad1\nmanaged=1\nstate.0.label=On\nstate.0.hide=\nstate.1.label=Off\nstate.1.hide=1\n"
        "[ToggleGroupHat]\nid=hat\nlabel=Hat\nkey=NumPad9\nmanaged=2\nstate.0.label=On\nstate.0.hide=\nstate.1.label=Off\nstate.1.hide=2\n";
    IniDocument npc_doc;
    ModProgram npc_prog;
    Check(ParseIniText(npc_ini, "npc_ashley.ini", npc_doc) && CompileModProgramFromIni(npc_doc, ".", npc_prog),
          "compile_npc_arbitration_mod");
    store.PublishGeneration({alf_prog, npc_prog});
    const std::unordered_set<std::string> both_active = {"Alf_Deluxe", "Npc_Ashley"};
    const std::unordered_set<std::string> world_only = {"Alf_Deluxe"};
    Check(router.FindConflicts(store).empty(), "cross_mod_shared_hotkey_not_flagged_as_conflict");

    const double alf_before_all = store.FindState("Alf_Deluxe")->configured[0];
    const double npc_before_all = store.FindState("Npc_Ashley")->configured[0];
    auto r_all = router.OnKeyEvent(ParseVirtualKeyName("NumPad1"), true, kModNone, store, env, &both_active, &world_only);
    router.OnKeyEvent(ParseVirtualKeyName("NumPad1"), false, kModNone, store, env, &both_active, &world_only);
    Check(r_all.consumed &&
              std::fabs(store.FindState("Alf_Deluxe")->configured[0] - alf_before_all) > 0.5 &&
              std::fabs(store.FindState("Npc_Ashley")->configured[0] - npc_before_all) > 0.5,
          "default_all_active_toggles_all_onscreen_mods_on_shared_key");

    // Opt-in world_first policy still supported when explicitly configured
    GlobalConfig wf_cfg = GlobalConfig::Defaults();
    wf_cfg.hotkey_conflict_policy = "world_first";
    router.SetGlobalConfig(wf_cfg);
    const double alf_before = store.FindState("Alf_Deluxe")->configured[0];
    const double npc_coat_before = store.FindState("Npc_Ashley")->configured[0];
    auto r_arb1 = router.OnKeyEvent(ParseVirtualKeyName("NumPad1"), true, kModNone, store, env, &both_active, &world_only);
    router.OnKeyEvent(ParseVirtualKeyName("NumPad1"), false, kModNone, store, env, &both_active, &world_only);
    Check(r_arb1.consumed && std::fabs(store.FindState("Alf_Deluxe")->configured[0] - alf_before) > 0.5 &&
              std::fabs(store.FindState("Npc_Ashley")->configured[0] - npc_coat_before) < 1e-6,
          "world_first_prioritizes_world_mod_over_npc_on_shared_key");

    auto r_arb2 = router.OnKeyEvent(ParseVirtualKeyName("NumPad9"), true, kModNone, store, env, &both_active, &world_only);
    router.OnKeyEvent(ParseVirtualKeyName("NumPad9"), false, kModNone, store, env, &both_active, &world_only);
    Check(r_arb2.consumed && std::fabs(store.FindState("Npc_Ashley")->configured[1] - 1.0) < 1e-6,
          "world_first_falls_through_to_npc_when_world_has_no_binding");
    router.SetGlobalConfig(GlobalConfig::Defaults());

    // GlobalConfig config/spf.ini load verifies INS default + all_active on-screen policy
    GlobalConfig loaded_cfg;
    Check(LoadGlobalConfig("config/spf.ini", loaded_cfg), "load_repo_spf_ini");
    Check(loaded_cfg.toggle_panel_key.vk == ParseVirtualKeyName("Insert") &&
              loaded_cfg.force_asi_panel_key.vk == ParseVirtualKeyName("Insert") &&
              loaded_cfg.force_asi_panel_key.modifiers == kModCtrl &&
              loaded_cfg.ui_frontend == "asi" &&
              loaded_cfg.hotkey_conflict_policy == "all_active" &&
              loaded_cfg.auto_hot_reload && !loaded_cfg.swallow_reload_key,
          "repo_spf_ini_has_ins_and_arbitration_defaults");

    // Window unfocused: suppress mod keys & no phantom press on refocus
    router.SetWindowFocused(false);
    auto r3 = router.OnKeyEvent(ParseVirtualKeyName("NumPad1"), true, kModNone, store, env);
    Check(!r3.consumed, "input_ignored_when_unfocused");
    router.SetWindowFocused(true);
    const double alf_after_refocus = store.FindState("Alf_Deluxe")->configured[0];
    Check(std::fabs(alf_after_refocus - store.FindState("Alf_Deluxe")->configured[0]) < 1e-6, "no_phantom_trigger_on_refocus");

    // Rebinding a group to Alt+Insert must report conflict with Global Toggle Panel (unmodified Insert)
    store.SetKeyOverride("Alf_Deluxe", "group:outer", ParseKeyBinding("Alt+Insert"));
    const auto conflicts = router.FindConflicts(store);
    Check(!conflicts.empty(), "global_unmodified_ins_conflict_detected");
    Check(store.KeyConsumers(VK_INSERT, true, kModAlt) == SpfStateStore::kCharacterKey &&
              !store.KeyConsumers(VK_INSERT, false, kModAlt), "index_tracks_override_modifiers_and_edge");

    IniDocument keys;
    ModProgram logic;
    Check(ParseIniText("[Mod]\nformat=1\nid=Keys\ntype=logic\n"
                       "[ParameterTest]\nvariable=$v\ntype=bool\ndefault=false\n"
                       "[RuleUp]\non=key.release(Ctrl+Q)\ndo=$v = 1\n", "keys.ini", keys) &&
              CompileModProgramFromIni(keys, "", logic), "compile_release_only_rule");
    store.PublishGeneration({logic});
    Check(!store.KeyConsumers(VK_INSERT, true, kModAlt) &&
              !store.KeyConsumers('Q', true, kModCtrl) &&
              store.KeyConsumers('Q', false, kModCtrl) == SpfStateStore::kLogicKey,
          "reload_discards_old_keys_and_indexes_release_rules");
    Check(router.OnKeyEvent('Q', false, kModCtrl, store, env).consumed,
          "release_only_rule_dispatches_without_down_binding");
}

void TestUeAdapterAnimChainAndLegacyPda() {
    IniDocument alf_doc;
    ModProgram alf_prog;
    ParseIniFile("examples\\Alf_Deluxe\\mod.ini", alf_doc);
    CompileModProgramFromIni(alf_doc, "examples\\Alf_Deluxe", alf_prog);

    SpfStateStore store;
    store.PublishGeneration({alf_prog});

    MockUeBackend backend;
    SpfUeRuntime ue_rt;
    ue_rt.SetBackend(&backend);

    ExprEvalContext env;
    std::vector<RuntimeCommand> cmds;
    // Set Alf state=1 (hide section 2, set scalar 0:CoatAO=0.0) BEFORE spawning entities -> verify Frame-0 sync!
    store.SetToggleGroupState("Alf_Deluxe", 0, 1, EventSource::Panel, env, cmds);

    const UeComponentHandle player_comp = 0x1001;
    const UeComponentHandle npc_comp = 0x1002;
    const UeComponentHandle poseable_comp = 0x1003;
    Check(ue_rt.OnComponentMeshBound(player_comp, "/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01",
                                     "SK_AlfDefault_C_Body01", EntitySource::World, false, true, store, env),
          "bind_player_frame0");
    Check(ue_rt.OnComponentMeshBound(npc_comp, "/Game/ArtRes/CharRes/NPC/Class_S/AlfNPC/Role/Meshes/SK_AlfNPC_Body01",
                                     "SK_AlfNPC_Body01", EntitySource::Npc, false, true, store, env),
          "bind_npc_frame0");
    Check(ue_rt.OnComponentMeshBound(poseable_comp, "/Game/ArtRes/CharRes/NPC/Class_S/AlfNPC/Role/Meshes/SK_AlfNPC_Body01",
                                     "SK_AlfNPC_Body01", EntitySource::Cutscene, true, false, store, env),
          "bind_poseable_cutscene_frame0");

    // Frame-0 sync verified across World + NPC + UPoseableMeshComponent!
    Check(backend.sections[player_comp][2] == false, "player_frame0_section2_hidden");
    Check(backend.sections[npc_comp][2] == false, "npc_frame0_section2_hidden");
    Check(backend.sections[poseable_comp][2] == false, "poseable_frame0_section2_hidden");
    Check(std::fabs(backend.scalars[player_comp]["0:CoatAO"] - 0.0f) < 1e-5f, "player_frame0_mat_scalar");

    // Zero-flicker guard: game tries to show section 2 (managed) -> blocked; unmanaged section 0 -> allowed
    bool vis2 = true;
    Check(!ue_rt.FilterGameShowMaterialSection(player_comp, 2, vis2) && vis2 == false, "zero_flicker_blocks_managed_section2");
    bool vis0 = true;
    Check(ue_rt.FilterGameShowMaterialSection(player_comp, 0, vis0) && vis0 == true, "zero_flicker_allows_unmanaged_section0");

    Check(backend.anim_inst_names.empty() && ue_rt.HasPendingPhysicsRetry(), "defer_author_ppabp_during_registration");
    ue_rt.VerifyAndHealLatePhysics(store, env);
    Check(!ue_rt.HasPendingPhysicsRetry(), "author_layer_queue_drained");
    // AnimChain mounts author UE PPABP layers natively via SetOverridePostProcessAnimBP & honors allow_when_disabled!
    Check(backend.anim_inst_names.size() >= 2 && backend.disable_ppabp_calls >= 1 && !backend.last_disable_ppabp,
          "animchain_mounts_author_ppabp_and_enables_when_allowed");

    // Teleport triggers ResetDynamics
    ue_rt.AnimChain().NotifyTeleportOrReveal(player_comp);
    Check(backend.reset_dynamics_count >= 1, "animchain_teleport_resets_dynamics");

    // Unregister cleans up attachments & secondary anim instances
    ue_rt.OnComponentUnregistered(player_comp);
    Check(ue_rt.RegisteredComponentCount() == 2, "unregister_cleans_component");
}

void TestExternalResourceManager() {
    MockGpuUploader uploader;

    SpfResourceManager res;
    res.SetAssetsRootDir("assets");
    res.SetGpuUploader(&uploader);

    // 1) All 29 real pre-baked external DDS icons upload directly to GPU (zero WIC PNG decode / CPU mipmaps!)
    int external_ok = 0;
    for (const auto& entry : kBuiltinIcons) {
        const auto* info = res.AcquireIcon(entry.key, "", 1);
        if (info && info->source == IconResolutionSource::ExternalBuiltinDds &&
            info->gpu.IsValid() && info->gpu.width > 0 && info->gpu.height > 0) {
            ++external_ok;
        }
    }
    Check(external_ok == 29, "res_mgr_uploads_all_29_external_dds_icons");
    Check(uploader.upload_calls == 29, "res_mgr_lazy_uploaded_29_external_icons");

    // 2) Path traversal rejected
    Check(res.AcquireIcon("../../Windows/win.ini", "examples\\Alf_Deluxe", 1) == nullptr,
          "res_mgr_rejects_path_traversal");

    // 3) ReleaseAll frees all 29 uploaded GPU textures cleanly
    res.ReleaseAll();
    Check(uploader.release_calls == 29, "res_mgr_releases_all_29_gpu_uploads_cleanly");
}

void TestTransitionCompositorAndRapidReversal() {
    static constexpr const char* kSameMatTransitionIni = R"(
[Mod]
format=1
id=Test_SameMat_Transition
name=Same Material Transition
type=logic
[ParameterDissolveEnabled]
variable=$dissolve_enabled
type=bool
default=true
[ParameterDissolveSeconds]
variable=$dissolve_seconds
type=float
default=0.55
min=0.05
max=2.0
[TransitionOutfitDissolve]
progress=WeaponDissolve
seconds=$dissolve_seconds
show=begin
hide=end
from=0.0
to=1.0
[RuleGlobalOutfitDissolve]
scope=global
on=section.visibility.changed
when=$dissolve_enabled && event.source == "keyboard" && target.source != "ui"
do=transition OutfitDissolve
)";
    IniDocument alf_doc, dissolve_doc;
    ModProgram alf_prog, dissolve_prog;
    Check(ParseIniFile("examples\\Alf_Deluxe\\mod.ini", alf_doc), "tr_parse_alf");
    Check(ParseIniText(kSameMatTransitionIni, "same_mat_transition.ini", dissolve_doc), "tr_parse_dissolve");
    Check(CompileModProgramFromIni(alf_doc, "examples\\Alf_Deluxe", alf_prog), "tr_compile_alf");
    Check(CompileModProgramFromIni(dissolve_doc, "", dissolve_prog), "tr_compile_dissolve");

    SpfStateStore store;
    store.PublishGeneration({alf_prog, dissolve_prog});
    // Zero-idle-cost check: neither mod uses pointer or interact!
    Check(!store.AnyPointerConsumer(), "zero_idle_cost_no_pointer_consumer");

    MockUeBackend backend;
    SpfUeRuntime rt;
    rt.SetBackend(&backend);

    ExprEvalContext env;
    env.target_source = "world";
    const UeComponentHandle world_comp = 0x2001;
    const UeComponentHandle ui_comp = 0x2002;
    rt.OnComponentMeshBound(world_comp, "/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01",
                            "SK_AlfDefault_C_Body01", EntitySource::World, false, true, store, env);
    rt.OnComponentMeshBound(ui_comp, "/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01",
                            "SK_AlfDefault_C_Body01", EntitySource::Ui, false, true, store, env);

    // Keyboard cycle 0 -> 1 hides section 2 -> SPF_Global_Dissolve triggers OutfitDissolve (0.55s, hide=end)!
    std::vector<RuntimeCommand> cmds;
    Check(store.CycleToggleGroup("Alf_Deluxe", 0, EventSource::Keyboard, env, cmds), "tr_cycle_0_to_1");
    rt.ApplyCommands(cmds, store, env);

    // World component starts dissolve: section 2 stays visible until dissolve completes (hide=end)!
    // UI preview component skips dissolve and hides section 2 immediately!
    Check(rt.Transitions().ActiveCount() == 1, "tr_active_on_world_only");
    Check(backend.sections[world_comp][2] == true, "tr_world_hide_at_end_keeps_visible_during_dissolve");
    Check(backend.sections[ui_comp][2] == false, "tr_ui_preview_snaps_without_dissolve");

    // Step halfway (5 * 0.055s = 0.275s -> progress = 0.5; respects 0.1s hitch clamp!)
    for (int i = 0; i < 5; ++i) rt.StepFrame(0.055);
    const float mid_dissolve = backend.scalars[world_comp]["2:WeaponDissolve"];
    Check(mid_dissolve > 0.45f && mid_dissolve < 0.55f, "tr_halfway_dissolve_scalar_0_5");
    Check(backend.sections[world_comp][2] == true, "tr_still_visible_mid_dissolve");

    // Mid-transition rapid reversal: set back to state 0 (show section 2) -> reverses smoothly from 0.5 back toward 0!
    cmds.clear();
    Check(store.SetToggleGroupState("Alf_Deluxe", 0, 0, EventSource::Keyboard, env, cmds), "tr_rapid_reverse_to_0");
    rt.ApplyCommands(cmds, store, env);
    for (int i = 0; i < 2; ++i) rt.StepFrame(0.055); // 0.5 - 0.2 = 0.3
    const float rev_dissolve = backend.scalars[world_comp]["2:WeaponDissolve"];
    Check(rev_dissolve > 0.25f && rev_dissolve < 0.35f, "tr_rapid_reversal_smooth_from_midpoint");

    // Finish reversal back to 0.0
    for (int i = 0; i < 5; ++i) rt.StepFrame(0.08);
    Check(rt.Transitions().ActiveCount() == 0, "tr_finished_cleanly");
    Check(backend.sections[world_comp][2] == true, "tr_reversed_section_visible");
    Check(backend.scalars[world_comp]["2:WeaponDissolve"] <= 1e-4f, "tr_reversed_scalar_zero");

    // Full hide dissolve completion: 0 -> 1 then step > 0.55s -> section 2 hides at end!
    cmds.clear();
    store.SetToggleGroupState("Alf_Deluxe", 0, 1, EventSource::Keyboard, env, cmds);
    rt.ApplyCommands(cmds, store, env);
    for (int i = 0; i < 8; ++i) rt.StepFrame(0.08);
    Check(rt.Transitions().ActiveCount() == 0, "tr_hide_complete");
    Check(backend.sections[world_comp][2] == false, "tr_section2_hidden_at_end");
    Check(backend.scalars[world_comp]["2:WeaponDissolve"] >= 0.99f, "tr_scalar_reached_1");
}

void TestSpringAnd3dInteractMathAndZeroIdleCost() {
    // 1) Raycast & L-stable implicit spring math verification
    float ray_t = 0.0f;
    float hit_t = 0.0f;
    Check(RayIntersectsSphere({0, 0, 0}, {0, 0, 1}, {0, 0, 10}, 2.0f, ray_t) && std::fabs(ray_t - 8.0f) < 1e-4f,
          "ray_sphere_hit_distance");
    Check(!RayIntersectsSphere({0, 0, 0}, {0, 1, 0}, {0, 0, 10}, 2.0f, ray_t),
          "ray_sphere_miss");
    Check(RayIntersectsCapsule({0, 0, 0}, {0, 0, 1}, {-2, 0, 10}, {2, 0, 10}, 1.5f, ray_t, hit_t) &&
              std::fabs(hit_t - 0.5f) < 1e-4f,
          "ray_capsule_hit_midpoint");
    Vec3f plane_hit{};
    Check(RayIntersectsPlane({0, 0, 0}, {0, 0, 1}, {0, 0, 5}, {0, 0, -1}, plane_hit) &&
              std::fabs(plane_hit.z - 5.0f) < 1e-4f,
          "ray_plane_hit");

    ImplicitSpring1D sp;
    sp.Reset(0.0);
    for (int i = 0; i < 60; ++i) {
        sp.Step(1.0, 10000.0, 4.0, 0.05, true, 0.0, true, 1.0);
    }
    Check(std::isfinite(sp.value) && sp.value >= 0.95 && sp.value <= 1.0, "spring_l_stable_under_extreme_stiffness");

    // 2) Full Alf_Interactive example compilation, priority, press/release rules, and 1D spring filter
    IniDocument idoc;
    ModProgram iprog;
    Check(ParseIniFile("examples\\Alf_Interactive\\mod.ini", idoc), "parse_alf_interactive");
    Check(CompileModProgramFromIni(idoc, "examples\\Alf_Interactive", iprog), "compile_alf_interactive");
    Check(iprog.uses_pointer_or_interact, "interactive_marks_pointer_consumer");
    Check(iprog.interacts.size() == 2 && iprog.springs.size() == 1, "interactive_2_zones_1_spring");
    Check(iprog.interacts[1].priority > iprog.interacts[0].priority, "nipple_priority_beats_breast");

    SpfStateStore store;
    store.PublishGeneration({iprog});
    Check(store.AnyPointerConsumer(), "store_reports_pointer_consumer_active");

    ExprEvalContext env;
    std::vector<RuntimeCommand> cmds;
    Check(store.DispatchInteractEvent("Alf_Interactive", "BreastL", RuleEventKind::InteractPress, env, cmds),
          "interact_press_fires_rule");
    const int hold_idx = iprog.FindVar("$hold_l");
    const int squish_idx = iprog.FindVar("$squish_l");
    Check(hold_idx >= 0 && squish_idx >= 0, "interact_vars_found");
    Check(std::fabs(store.FindState("Alf_Interactive")->effective[static_cast<size_t>(hold_idx)] - 1.0) < 1e-6,
          "interact_press_sets_hold_l_true");

    // Simulate dragging BreastL by 4.0 units -> step springs -> verify $squish_l rises smoothly!
    auto* ist = store.FindMutableInteractState("Alf_Interactive", "BreastL");
    Check(ist != nullptr, "find_mutable_interact_state");
    ist->hovered = true;
    ist->dragging = true;
    ist->raw_offset = {0.0f, 4.0f, 0.0f};
    for (int f = 0; f < 30; ++f) {
        store.StepSpringsAndInteracts(1.0 / 60.0, env);
    }
    const double squish_drag = store.FindState("Alf_Interactive")->effective[static_cast<size_t>(squish_idx)];
    Check(squish_drag > 0.5 && squish_drag <= 1.0, "spring_squish_converges_during_drag");

    // Release -> $hold_l becomes false and spring decays cleanly back toward 0!
    ist->dragging = false;
    ist->raw_offset = {};
    store.DispatchInteractEvent("Alf_Interactive", "BreastL", RuleEventKind::InteractRelease, env, cmds);
    for (int f = 0; f < 90; ++f) {
        store.StepSpringsAndInteracts(1.0 / 60.0, env);
    }
    const double squish_rest = store.FindState("Alf_Interactive")->effective[static_cast<size_t>(squish_idx)];
    Check(squish_rest < 0.05 && squish_rest >= 0.0, "spring_squish_decays_after_release");
}

// Test-only synthetic cloth bones exercise the optional native node API. No installed pack required.
constexpr char kNativeNodeFixture[] = R"(
[Mod]
format=1
id=TestCloth
type=logic
[ParameterDamping]
variable=$damping
type=float
default=0.12
[ParameterCutscene]
variable=$cutscene
type=bool
default=true
[ParameterUnlock]
variable=$unlock
type=bool
default=true
[ParameterForce]
variable=$force
type=bool
default=true
[ParameterAngle]
variable=$angle
type=float
max=60
default=18
[ParameterGravity]
variable=$gravity
type=float
max=100
default=0
[ActionTune]
code=
    $damping = 0.06
    $angle = 28
    $gravity = 20
[PhysicsProfileCloth]
backend=kawaii
override_alpha=true
alpha=1
damping=$damping
world_damping=0.65
world_damping_rot=0.60
preview_world_damping=0.35
limit_angle=$angle
gravity_z=$gravity
unlock_excluded=$unlock
allow_when_disabled=$force
reset_on_teleport=true
[RuleCloth]
scope=global
target=game.character.bones
match=**/spine_03/*cloth*, !**/*ribbon*, !**/*wp_cloth*, !**/*bow*
when=$cutscene || !game.in_cutscene
do=simulate Cloth
)";

void TestGlobalNativePhysicsBridgeAndNiagara() {
    // 1) Verify legacy .effanim file= is explicitly rejected (100% UE native animations only!)
    const char* bad_anim_ini = R"(
[Mod]
format=1
id=BadAnimMod
[AnimationLegacy]
file=anims/dance.effanim
)";
    IniDocument bdoc;
    ModProgram bprog;
    Check(ParseIniText(bad_anim_ini, "bad.ini", bdoc), "parse_bad_anim_ini");
    Check(!CompileModProgramFromIni(bdoc, "", bprog), "rejects_external_effanim_file");

    // 2) Compile the native node fixture and a mod with a Niagara VFX attachment
    IniDocument pdoc, ndoc;
    ModProgram pprog, nprog;
    Check(ParseIniText(kNativeNodeFixture, "cloth.ini", pdoc), "parse_global_cloth_physics");
    Check(CompileModProgramFromIni(pdoc, "test", pprog), "compile_global_cloth_physics");
    Check(pprog.physics_profiles.size() == 1 &&
              pprog.physics_profiles[0].backend == PhysicsBackendKind::KawaiiPhysics,
          "global_cloth_profile_kawaii");

    const char* niagara_ini = R"(
[Mod]
format=1
id=SparkleMod
[TargetSparkle]
meshes=/Game/Hero/SK_Sparkle
[ParameterFxOn]
variable=$fx_on
type=bool
default=true
[AttachAura]
label=星光特效
niagara=/Game/FX/NS_SparkleAura
mount_bone=spine_03
visible=$fx_on
)";
    Check(ParseIniText(niagara_ini, "niagara.ini", ndoc), "parse_niagara_ini");
    Check(CompileModProgramFromIni(ndoc, "", nprog), "compile_niagara_mod");

    SpfStateStore store;
    store.PublishGeneration({pprog, nprog});

    MockUeBackend backend;
    SpfUeRuntime rt;
    rt.SetBackend(&backend);

    const std::vector<std::string> bones = {
        "root/pelvis/spine_01/spine_02/spine_03/cloth_l",
        "root/pelvis/spine_01/spine_02/spine_03/cloth_r",
        "root/pelvis/spine_01/thigh_l",
    };
    const UeComponentHandle unmodded_world = 0x3001;
    const UeComponentHandle unmodded_ui = 0x3002;
    const UeComponentHandle game_pabp_comp = 0x3003;
    const UeComponentHandle sparkle_comp = 0x3004;

    backend.bone_paths[unmodded_world] = bones;
    backend.bone_paths[unmodded_ui] = bones;
    backend.bone_paths[game_pabp_comp] = bones;
    backend.existing_phys_nodes[unmodded_world]["cloth_l"] = 0xCA01;
    backend.existing_phys_nodes[unmodded_world]["cloth_r"] = 0xCA01;
    backend.existing_phys_nodes[unmodded_ui]["cloth_l"] = 0xCA02;
    backend.existing_phys_nodes[unmodded_ui]["cloth_r"] = 0xCA02;
    backend.existing_phys_nodes[game_pabp_comp]["cloth_l"] = 0xCAFE; // Game SP_PABP already drives cloth_l!

    ExprEvalContext env;
    // World character with native SP_PABP / PPABP cloth node receives world_damping=0.75 in-place override!
    Check(rt.OnComponentMeshBound(unmodded_world, "/Game/Hero/SK_UnmoddedChar", "SK_UnmoddedChar",
                                  EntitySource::World, false, true, store, env),
          "global_phys_binds_unmodded_world_character");
    // UI preview receives preview_world_damping=0.45!
    Check(rt.OnComponentMeshBound(unmodded_ui, "/Game/Hero/SK_UnmoddedChar", "SK_UnmoddedChar",
                                  EntitySource::Ui, false, true, store, env),
          "global_phys_binds_ui_preview");
    // Component with existing SP_PABP cloth_l node gets in-place override!
    Check(rt.OnComponentMeshBound(game_pabp_comp, "/Game/Hero/SK_HasPabp", "SK_HasPabp",
                                  EntitySource::World, false, true, store, env),
          "global_phys_binds_existing_pabp_char");

    const auto* wb = rt.AnimChain().FindNativePhysicsBindings(unmodded_world);
    const auto* ub = rt.AnimChain().FindNativePhysicsBindings(unmodded_ui);
    Check(wb && wb->size() == 1 && wb->front().bone_names.size() == 2 &&
              std::fabs(wb->front().settings.world_damping - 0.65f) < 1e-4f,
          "world_native_kawaii_uses_world_damping_0_65");
    Check(ub && ub->size() == 1 &&
              std::fabs(ub->front().settings.world_damping - 0.35f) < 1e-4f,
          "ui_preview_native_kawaii_uses_preview_damping_0_35");
    Check(backend.overridden_phys.count(0xCAFE) == 1, "existing_sp_pabp_node_overridden_in_place");

    // Live slider tweak ($damping -> 0.42) updates all overridden nodes in-place!
    const int damp_idx = pprog.FindVar("$damping");
    std::vector<RuntimeCommand> cmds;
    Check(store.SetParameterValue("TestCloth", damp_idx, 0.42, EventSource::Panel, env, cmds),
          "slider_updates_damping");
    rt.ApplyCommands(cmds, store, env);
    Check(std::fabs(backend.overridden_phys[0xCA01].damping - 0.42f) < 1e-4f &&
              std::fabs(backend.overridden_phys[0xCAFE].damping - 0.42f) < 1e-4f,
          "live_slider_updates_sp_pabp_override");

    // Teleport reset
    rt.AnimChain().NotifyTeleportOrReveal(unmodded_world);
    Check(backend.reset_native_phys_count >= 1, "teleport_resets_native_physics_node");

    // F11 pause restores all in-place SP_PABP overrides cleanly!
    store.SetGlobalPaused(true);
    rt.ResyncAllComponents(store, env);
    Check(backend.restored_phys_count == 3 && backend.overridden_phys.empty(), "f11_restores_sp_pabp_overrides");
    store.SetGlobalPaused(false);

    // Niagara VFX attachment lifecycle (spawn -> hide -> destroy)
    Check(rt.OnComponentMeshBound(sparkle_comp, "/Game/Hero/SK_Sparkle", "SK_Sparkle",
                                  EntitySource::World, false, false, store, env),
          "niagara_mod_binds");
    Check(backend.niagara_vis.size() == 1 && backend.niagara_vis.begin()->second == true, "niagara_spawned_visible");
    cmds.clear();
    store.SetParameterValue("SparkleMod", nprog.FindVar("$fx_on"), 0.0, EventSource::Panel, env, cmds);
    rt.ApplyCommands(cmds, store, env);
    Check(backend.niagara_vis.begin()->second == false, "niagara_hidden_by_expr");
    rt.OnComponentUnregistered(sparkle_comp);
    Check(backend.niagara_vis.empty(), "niagara_destroyed_on_unregister");
}

class MockUmgBackend : public IUeUmgBackend {
public:
    struct WidgetRec {
        std::string class_path;
        bool mounted = false;
        int z_order = 0;
        UiInputMode mount_input = UiInputMode::None;
        bool visible = false;
        std::string init_mod_id;
        std::vector<std::string> bound_children;
        std::unordered_map<std::string, std::pair<double, std::string>> synced_children;
        std::unordered_map<std::string, double> last_params;
        EntityCountSummary last_counts;
    };

    UeWidgetHandle next_handle = 0x7001;
    std::unordered_map<UeWidgetHandle, WidgetRec> live_widgets;
    UiInputMode last_input_mode = UiInputMode::None;
    bool shell_visible = false;
    std::vector<ShellModTabInfo> last_tabs;
    std::string last_selected_tab;
    std::string mounted_tab_mod;
    UeWidgetHandle mounted_tab_widget = 0;
    ShellStandardModSnapshot last_standard_snapshot;
    int param_changed_pushes = 0;
    int state_sync_pushes = 0;
    int destroyed_count = 0;

    UeWidgetHandle CreateUserWidget(const std::string& ue_class_path) override {
        const UeWidgetHandle h = next_handle++;
        WidgetRec r;
        r.class_path = ue_class_path;
        live_widgets[h] = std::move(r);
        return h;
    }
    void DestroyUserWidget(UeWidgetHandle widget) override {
        if (live_widgets.erase(widget) > 0) ++destroyed_count;
    }
    void MountViewportWidget(UeWidgetHandle widget, int z_order, UiInputMode input_mode) override {
        auto& r = live_widgets[widget];
        r.mounted = true;
        r.z_order = z_order;
        r.mount_input = input_mode;
        r.visible = true; // Simulate UE AddViewportWidgetContent default visible!
    }
    void UnmountViewportWidget(UeWidgetHandle widget) override {
        if (auto it = live_widgets.find(widget); it != live_widgets.end()) {
            it->second.mounted = false;
        }
    }
    void SetWidgetVisible(UeWidgetHandle widget, bool visible) override {
        if (auto it = live_widgets.find(widget); it != live_widgets.end()) {
            it->second.visible = visible;
        }
    }
    bool SetCursorAndInputMode(UiInputMode effective_mode) override {
        last_input_mode = effective_mode;
        return true;
    }
    void CallShellSetVisible(UeWidgetHandle /*shell*/, bool visible) override {
        shell_visible = visible;
    }
    void CallShellRefreshMods(
        UeWidgetHandle /*shell*/,
        const std::vector<ShellModTabInfo>& tabs,
        const std::string& selected_mod_id) override {
        last_tabs = tabs;
        last_selected_tab = selected_mod_id;
    }
    void CallShellMountTabContent(
        UeWidgetHandle /*shell*/,
        const std::string& mod_id,
        UeWidgetHandle custom_tab_widget) override {
        mounted_tab_mod = mod_id;
        mounted_tab_widget = custom_tab_widget;
    }
    void CallShellSyncStandardModView(
        UeWidgetHandle /*shell*/,
        const ShellStandardModSnapshot& snapshot) override {
        last_standard_snapshot = snapshot;
    }
    void CallWidgetOnInit(UeWidgetHandle widget, const std::string& mod_id) override {
        if (auto it = live_widgets.find(widget); it != live_widgets.end()) {
            it->second.init_mod_id = mod_id;
        }
    }
    void CallWidgetOnParamChanged(UeWidgetHandle widget, const std::string& var_name, double value) override {
        ++param_changed_pushes;
        if (auto it = live_widgets.find(widget); it != live_widgets.end()) {
            it->second.last_params[var_name] = value;
        }
    }
    void CallWidgetOnStateSync(
        UeWidgetHandle widget,
        const std::vector<std::string>& var_names,
        const std::vector<double>& values) override {
        ++state_sync_pushes;
        if (auto it = live_widgets.find(widget); it != live_widgets.end()) {
            for (size_t i = 0; i < var_names.size() && i < values.size(); ++i) {
                it->second.last_params[var_names[i]] = values[i];
            }
        }
    }
    void CallWidgetOnEntityCounts(UeWidgetHandle widget, const EntityCountSummary& counts) override {
        if (auto it = live_widgets.find(widget); it != live_widgets.end()) {
            it->second.last_counts = counts;
        }
    }
    bool BindChildControl(UeWidgetHandle widget, const std::string& child_widget_name) override {
        if (auto it = live_widgets.find(widget); it != live_widgets.end()) {
            it->second.bound_children.push_back(child_widget_name);
            return true;
        }
        return false;
    }
    void SyncChildControl(
        UeWidgetHandle widget,
        const std::string& child_widget_name,
        double numeric_value,
        const std::string& text_label) override {
        if (auto it = live_widgets.find(widget); it != live_widgets.end()) {
            it->second.synced_children[child_widget_name] = {numeric_value, text_label};
        }
    }
};

void TestUiOrchestratorAndCustomUmg() {
    // 1) Compile real example UMG Shell + Custom UMG Mod + Standard Mod
    IniDocument d_shell, d_custom, d_deluxe;
    ModProgram p_shell, p_custom, p_deluxe;
    Check(ParseIniFile("examples/SPF_Shell_ModHub/mod.ini", d_shell) &&
              CompileModProgramFromIni(d_shell, "examples/SPF_Shell_ModHub", p_shell),
          "compile_example_shell_modhub");
    Check(ParseIniFile("examples/Alf_CustomUI/mod.ini", d_custom) &&
              CompileModProgramFromIni(d_custom, "examples/Alf_CustomUI", p_custom),
          "compile_example_alf_custom_ui");
    Check(ParseIniFile("examples/Alf_Deluxe/mod.ini", d_deluxe) &&
              CompileModProgramFromIni(d_deluxe, "examples/Alf_Deluxe", p_deluxe),
          "compile_example_alf_deluxe_for_umg");

    Check(p_shell.kind == ModKind::UiShellMod && p_shell.ui_widgets.size() == 1 &&
              p_shell.ui_widgets[0].mode == UiMountMode::Shell &&
              p_shell.ui_widgets[0].widget_class_path == "/Game/ModHub/Core/WBP_ModHub.WBP_ModHub_C",
          "shell_widget_class_path_preserves_c_suffix");
    Check(p_custom.ui_widgets.size() == 2 &&
              p_custom.ui_widgets[0].mode == UiMountMode::TabContent &&
              p_custom.ui_widgets[0].bindings.size() == 5 &&
              p_custom.ui_widgets[1].mode == UiMountMode::Overlay &&
              p_custom.ui_widgets[1].hotkey.IsBound() &&
              p_custom.ui_widgets[1].z_order == 99995,
          "custom_ui_tab_and_overlay_compiled");
    if (p_shell.ui_widgets.empty() || p_custom.ui_widgets.size() < 2) return;

    // 2) Graceful ImGui fallback when NO Shell UMG pack is installed
    SpfStateStore store;
    store.PublishGeneration({p_deluxe, p_custom});
    GlobalConfig cfg;
    std::unordered_map<std::string, EntityCountSummary> counts;
    counts["Alf_Deluxe"] = {1, 2, 0, 0};
    counts["Alf_CustomUI"] = {1, 0, 0, 0};
    ExprEvalContext env;

    MockUmgBackend umg;
    SpfUiOrchestrator orch;
    orch.SetUmgBackend(&umg);
    orch.OnGenerationPublished(store, cfg, counts, env);
    Check(!orch.IsUsingNativeUmgShell(), "no_shell_pack_triggers_imgui_fallback");
    // Even without a Shell pack, standalone overlay QuickWheel is mounted and initially hidden!
    const UeWidgetHandle wheel_h = orch.FindMountedWidget("Alf_CustomUI", "QuickWheel");
    Check(wheel_h != 0 && umg.live_widgets[wheel_h].mounted && !umg.live_widgets[wheel_h].visible,
          "overlay_mounted_hidden_on_frame0");

    // 3) Add SPF_Shell_ModHub -> Native UMG Shell activates, pure UiShellMod excluded from tab list!
    store.PublishGeneration({p_shell, p_deluxe, p_custom});
    orch.OnGenerationPublished(store, cfg, counts, env);
    Check(orch.IsUsingNativeUmgShell() && orch.ActiveShellModId() == "SPF_Shell_ModHub",
          "native_umg_shell_activated");
    const UeWidgetHandle shell_h = orch.ActiveShellWidget();
    Check(umg.live_widgets[shell_h].z_order == 99999 &&
              umg.live_widgets[shell_h].mount_input == UiInputMode::Modal &&
              !umg.live_widgets[shell_h].visible,
          "shell_mounted_zorder_99999_initially_closed");
    Check(umg.last_tabs.size() == 2, "ui_shell_excluded_from_mod_tabs");

    // Standard mod (Alf_Deluxe) selected -> custom_tab_widget == 0 + standard snapshot pushed!
    orch.SelectMod("Alf_Deluxe", store, counts, env);
    Check(umg.mounted_tab_mod == "Alf_Deluxe" && umg.mounted_tab_widget == 0 &&
              umg.last_standard_snapshot.mod_id == "Alf_Deluxe" &&
              !umg.last_standard_snapshot.toggle_groups.empty() &&
              umg.last_standard_snapshot.counts.npc_count == 2,
          "standard_mod_renders_via_shell_snapshot");

    // Custom UMG mod (Alf_CustomUI) selected -> embeds author WBP_AlfCustomPage + auto-wires all 5 bind.* controls!
    orch.SelectMod("Alf_CustomUI", store, counts, env);
    const UeWidgetHandle page_h = orch.FindMountedWidget("Alf_CustomUI", "AlfPage");
    Check(page_h != 0 && umg.mounted_tab_mod == "Alf_CustomUI" && umg.mounted_tab_widget == page_h,
          "custom_umg_tab_embedded_in_shell");
    Check(umg.live_widgets[page_h].init_mod_id == "Alf_CustomUI" &&
              umg.live_widgets[page_h].bound_children.size() == 5,
          "custom_umg_on_init_and_5_bindings_wired");

    // 4) Way A (Zero-Blueprint bind.*): click Btn_Coat, drag Slider_Bust, click Btn_Dance, click Btn_Reset!
    std::vector<RuntimeCommand> cmds;
    Check(orch.OnBoundControlTriggered(page_h, "Btn_Coat", false, 0.0, store, counts, env, cmds),
          "way_a_btn_coat_cycles_outer");
    const int custom_outer_idx = p_custom.FindVar("$group_outer");
    const int custom_bust_idx = p_custom.FindVar("$morph_bust");
    const int deluxe_outer_idx = p_deluxe.FindVar("$group_outer");
    Check(custom_outer_idx >= 0 && custom_bust_idx >= 0 && deluxe_outer_idx >= 0,
          "custom_and_deluxe_var_indices_valid");
    if (custom_outer_idx < 0 || custom_bust_idx < 0 || deluxe_outer_idx < 0) return;
    Check(std::fabs(store.FindState("Alf_CustomUI")->effective[custom_outer_idx] - 1.0) < 1e-6,
          "way_a_outer_state_is_1");
    Check(std::fabs(store.FindState("Alf_Deluxe")->effective[deluxe_outer_idx] - 1.0) < 1e-6,
          "way_a_cross_pack_sync_propagates_to_alf_deluxe");
    Check(umg.live_widgets[page_h].synced_children["Btn_Coat"].second == "脱外套",
          "way_a_reverse_syncs_state_label");

    cmds.clear();
    Check(orch.OnBoundControlTriggered(page_h, "Slider_Bust", true, 0.65, store, counts, env, cmds),
          "way_a_slider_bust_sets_morph");
    Check(std::fabs(store.FindState("Alf_CustomUI")->effective[custom_bust_idx] - 0.65) < 1e-6,
          "way_a_morph_bust_is_0_65");

    cmds.clear();
    Check(orch.OnBoundControlTriggered(page_h, "Btn_Dance", false, 0.0, store, counts, env, cmds),
          "way_a_btn_dance_emits_play_anim");
    bool saw_play_transform = false;
    for (const auto& c : cmds) {
        if (c.kind == RuntimeCommand::Kind::PlayAnim && c.target_id == "Transform") saw_play_transform = true;
    }
    Check(saw_play_transform, "way_a_play_anim_transform_command");

    cmds.clear();
    Check(orch.OnBoundControlTriggered(page_h, "Btn_Reset", false, 0.0, store, counts, env, cmds),
          "way_a_btn_reset_resets_mod");
    Check(std::fabs(store.FindState("Alf_CustomUI")->effective[custom_bust_idx] - 0.0) < 1e-6 &&
              std::fabs(umg.live_widgets[page_h].synced_children["Slider_Bust"].first - 0.0) < 1e-6,
          "way_a_reset_reverse_syncs_slider_to_0");

    // 5) Way B (BFL_SpfApi): SpfSetGroupState + SpfSendCommand + SpfOnParamChanged callback push
    const int pushes_before = umg.param_changed_pushes;
    cmds.clear();
    Check(orch.OnBlueprintApiCall("SpfSetGroupState", "Alf_CustomUI", "outer", "", 2.0, store, counts, env, cmds),
          "way_b_set_group_state_2");
    Check(std::fabs(store.FindState("Alf_CustomUI")->effective[custom_outer_idx] - 2.0) < 1e-6 &&
              std::fabs(store.FindState("Alf_Deluxe")->effective[deluxe_outer_idx] - 2.0) < 1e-6,
          "way_b_updates_and_syncs_state");
    cmds.clear();
    Check(orch.OnBlueprintApiCall("SpfSendCommand", "", "set Alf_CustomUI $morph_bust 0.42", "", 0.0,
                                  store, counts, env, cmds),
          "way_b_send_command_sets_param");
    Check(std::fabs(store.FindState("Alf_CustomUI")->effective[custom_bust_idx] - 0.42) < 1e-6 &&
              umg.param_changed_pushes > pushes_before &&
              std::fabs(umg.live_widgets[page_h].last_params["$morph_bust"] - 0.42) < 1e-6,
          "way_b_pushes_param_changed_back_to_umg");

    // 6) Overlay hotkey (Alt+Q via SpfInputRouter) + input priority arbitration + dynamic visibility + F11 pause
    SpfInputRouter router;
    router.SetGlobalConfig(cfg);
    router.SetWindowFocused(true);
    Check(orch.EffectiveInputMode() == UiInputMode::None, "input_mode_none_when_all_hidden");
    const auto alt_q_res = router.OnKeyEvent('Q', true, kModAlt, store, env);
    Check(alt_q_res.consumed && alt_q_res.commands.size() == 1 &&
              alt_q_res.commands[0].kind == RuntimeCommand::Kind::ToggleUiWidget &&
              alt_q_res.commands[0].mod_id == "Alf_CustomUI" &&
              alt_q_res.commands[0].target_id == "QuickWheel",
          "input_router_alt_q_emits_toggle_ui_widget");
    Check(orch.ToggleOverlay(alt_q_res.commands[0].mod_id, alt_q_res.commands[0].target_id, store, env),
          "overlay_toggled_open");
    Check(umg.live_widgets[wheel_h].visible && orch.EffectiveInputMode() == UiInputMode::Cursor &&
              umg.last_input_mode == UiInputMode::Cursor,
          "overlay_open_sets_cursor_input_mode");

    // Opening main Shell elevates input priority from Cursor -> Modal!
    orch.SetShellOpen(true, store, counts, env);
    Check(umg.shell_visible && orch.EffectiveInputMode() == UiInputMode::Modal &&
              umg.last_input_mode == UiInputMode::Modal,
          "shell_open_elevates_input_mode_to_modal");
    orch.SetShellOpen(false, store, counts, env);
    Check(orch.EffectiveInputMode() == UiInputMode::Cursor, "shell_close_restores_overlay_cursor_mode");

    // Entering cutscene auto-hides QuickWheel (visible=!game.in_cutscene)!
    env.game_in_cutscene = true;
    orch.TickDynamicVisibility(store, env);
    Check(!umg.live_widgets[wheel_h].visible && orch.EffectiveInputMode() == UiInputMode::None,
          "overlay_auto_hides_in_cutscene");
    env.game_in_cutscene = false;
    orch.TickDynamicVisibility(store, env);
    Check(umg.live_widgets[wheel_h].visible, "overlay_restores_after_cutscene");

    // F11 global pause hides overlay cleanly
    store.SetGlobalPaused(true);
    orch.OnGlobalPauseChanged(true, store, env);
    Check(!umg.live_widgets[wheel_h].visible && orch.EffectiveInputMode() == UiInputMode::None,
          "f11_hides_overlay_cleanly");
    store.SetGlobalPaused(false);
    orch.OnGlobalPauseChanged(false, store, env);

    // 7) Hot-swapping Shell skin via higher priority (and spf.ini active_shell override) without handle leak!
    IniDocument d_skin2;
    ModProgram p_skin2;
    const std::string skin2_ini = R"(
[Mod]
format=1
id=Neon_Shell_Skin
name=赛博霓虹皮肤
type=ui_shell
[UIWidgetNeonShell]
widget=/Game/Skins/Neon/WBP_NeonHub.WBP_NeonHub_C
mode=shell
priority=50
z_order=99999
input=modal
)";
    Check(ParseIniText(skin2_ini, "neon.ini", d_skin2) && CompileModProgramFromIni(d_skin2, "", p_skin2),
          "compile_second_shell_skin");
    store.PublishGeneration({p_shell, p_skin2, p_deluxe, p_custom});
    orch.OnGenerationPublished(store, cfg, counts, env);
    Check(orch.ActiveShellModId() == "Neon_Shell_Skin" &&
              umg.live_widgets.count(shell_h) == 0 &&
              umg.live_widgets[orch.ActiveShellWidget()].class_path == "/Game/Skins/Neon/WBP_NeonHub.WBP_NeonHub_C",
          "higher_priority_shell_hotswaps_and_destroys_old_shell");

    // Player pins spf.ini active_shell=SPF_Shell_ModHub -> overrides priority!
    cfg.active_shell = "SPF_Shell_ModHub";
    orch.OnGenerationPublished(store, cfg, counts, env);
    Check(orch.ActiveShellModId() == "SPF_Shell_ModHub", "config_active_shell_overrides_priority");

    // 8) Shutdown cleanly destroys EVERY live widget handle!
    orch.Shutdown();
    Check(umg.live_widgets.empty() && !orch.IsUsingNativeUmgShell() &&
              orch.EffectiveInputMode() == UiInputMode::None,
          "orchestrator_shutdown_destroys_all_widgets");
}

// ============================================================================
// In-Memory Byte-Accurate UE 5.4.4 Reflection Sandbox for LiveBridge Tests
// ============================================================================
struct FakeUe54Memory {
    // Standard UE 5.4 FNamePool layout: 0x10 header + Blocks[8192]
    struct FakeNamePool {
        uint8_t header[0x10]{};
        uint8_t* blocks[8192]{};
    } name_pool{};

    std::vector<uint8_t> name_block0;
    uint32_t name_cursor = 0; // in 2-byte strides
    std::unordered_map<std::string, UeFName> name_map;
    std::vector<std::unique_ptr<uint8_t[]>> allocs;

    FakeUe54Memory() {
        name_block0.assign(65536, 0);
        name_pool.blocks[0] = name_block0.data();
        AllocName("None");
    }

    UeFName AllocName(const std::string& s) {
        if (auto it = name_map.find(s); it != name_map.end()) return it->second;
        const uint32_t idx = name_cursor;
        const uint32_t byte_off = idx * 2u;
        const uint16_t hdr = static_cast<uint16_t>(s.size() << 6); // ANSI (bit 0 = 0)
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
    static void Put(void* base, uint32_t off, const T& v) {
        std::memcpy(static_cast<uint8_t*>(base) + off, &v, sizeof(T));
    }

    template <typename T>
    static T Read(const void* base, uint32_t off) {
        T v{};
        std::memcpy(&v, static_cast<const uint8_t*>(base) + off, sizeof(T));
        return v;
    }

    void* MakeObject(const Ue54OffsetsProfile& p, void* cls, void* outer, const std::string& name, size_t sz = 0x240) {
        void* o = AllocBlob(sz);
        Put<void*>(o, p.uobj_class, cls);
        Put<UeFName>(o, p.uobj_name, AllocName(name));
        Put<void*>(o, p.uobj_outer, outer);
        return o;
    }

    void* MakeProp(
        const Ue54OffsetsProfile& p,
        const std::string& name,
        uint32_t param_offset,
        int32_t elem_size,
        uint64_t flags = 0x80ULL,
        void* next = nullptr,
        const char* field_cls_name = nullptr) {
        void* fp = AllocBlob(0xA0);
        if (field_cls_name) {
            void* fc = AllocBlob(0x40);
            Put<UeFName>(fc, 0x00, AllocName(field_cls_name));
            Put<void*>(fp, p.ffield_class, fc);
        }
        Put<void*>(fp, p.ffield_next, next);
        Put<UeFName>(fp, p.ffield_name, AllocName(name));
        Put<int32_t>(fp, p.fprop_element_size, elem_size);
        Put<uint64_t>(fp, p.fprop_flags, flags);
        Put<uint32_t>(fp, p.fprop_offset_internal, param_offset);
        return fp;
    }

    std::vector<void*> created_functions;

    void* MakeFunction(
        const Ue54OffsetsProfile& p,
        void* owner_cls,
        const std::string& name,
        void* first_prop,
        uint16_t parms_size,
        void* next_field = nullptr) {
        void* fn = MakeObject(p, nullptr, owner_cls, name, 0x100);
        Put<void*>(fn, 0x28, next_field); // UField::Next
        Put<void*>(fn, p.ustruct_child_properties, first_prop);
        Put<uint16_t>(fn, p.ufunc_parms_size, parms_size);
        created_functions.push_back(fn);
        return fn;
    }

    // Ensures every UClass / SuperStruct / UFunction reachable from registered mock objects lives in GUObjectArray,
    // matching real UE 5.4 where every UObjectBase (including UClass & UFunction) has a valid FUObjectItem slot.
    void RegisterReflectionMetadataInGObjects(
        const Ue54OffsetsProfile& p,
        void* gobj_array,
        int32_t max_slots,
        int32_t* io_next_idx = nullptr) {
        if (!gobj_array || max_slots <= 0) return;
        uint8_t** chunks = nullptr;
        std::memcpy(&chunks, static_cast<const uint8_t*>(gobj_array) + p.gobjects_objects_ptr, sizeof(chunks));
        if (!chunks || !chunks[0]) return;
        uint8_t* chunk0 = chunks[0];
        int32_t num_elems = 0;
        std::memcpy(&num_elems, static_cast<const uint8_t*>(gobj_array) + p.gobjects_num_elements, sizeof(num_elems));
        if (num_elems < 0) num_elems = 0;
        if (io_next_idx && *io_next_idx > num_elems) num_elems = *io_next_idx;

        std::unordered_set<void*> registered;
        std::vector<void*> roots;
        for (int32_t i = 0; i < num_elems && i < max_slots; ++i) {
            void* obj = nullptr;
            std::memcpy(&obj, chunk0 + static_cast<size_t>(i) * p.fuobject_item_size + p.fuobject_item_object, sizeof(obj));
            if (obj) {
                registered.insert(obj);
                roots.push_back(obj);
            }
        }

        auto ensure_reg = [&](void* o) {
            if (!o || registered.count(o) != 0 || num_elems >= max_slots) return;
            const int32_t idx = num_elems++;
            Put<int32_t>(o, p.uobj_internal_index, idx);
            uint8_t* item = chunk0 + static_cast<size_t>(idx) * p.fuobject_item_size;
            Put<void*>(item, p.fuobject_item_object, o);
            Put<uint32_t>(item, p.fuobject_item_flags, 0u);
            Put<int32_t>(item, p.fuobject_item_serial, 9000 + idx);
            registered.insert(o);
        };

        auto walk_struct = [&](void* st) {
            for (int depth = 0; st && depth < 16; ++depth) {
                ensure_reg(st);
                void* child = nullptr;
                std::memcpy(&child, static_cast<const uint8_t*>(st) + p.ustruct_children, sizeof(child));
                for (int guard = 0; child && guard < 256; ++guard) {
                    ensure_reg(child);
                    void* nxt = nullptr;
                    std::memcpy(&nxt, static_cast<const uint8_t*>(child) + 0x28, sizeof(nxt));
                    child = nxt;
                }
                void* sup = nullptr;
                std::memcpy(&sup, static_cast<const uint8_t*>(st) + p.ustruct_super, sizeof(sup));
                st = sup;
            }
        };

        for (void* o : roots) {
            void* cls = nullptr;
            std::memcpy(&cls, static_cast<const uint8_t*>(o) + p.uobj_class, sizeof(cls));
            if (cls) walk_struct(cls);
        }
        for (void* fn : created_functions) {
            ensure_reg(fn);
        }
        Put<int32_t>(gobj_array, p.gobjects_num_elements, num_elems);
        if (io_next_idx) *io_next_idx = num_elems;
    }
};

struct LivePeCapture {
    FakeUe54Memory* mem = nullptr;
    Ue54OffsetsProfile prof;
    Ue54ReflectionReader* refl = nullptr;
    std::vector<std::string> call_log;
    std::unordered_map<int, bool> shown_sections;
    int last_show_section_index_arg = -999;
    std::string last_morph_name;
    float last_morph_val = 0.0f;
    std::string last_umg_param_var;
    double last_umg_param_val = 0.0;
    float last_slider_set_val = -1.0f;
    void* fake_created_widget = nullptr;
};

LivePeCapture* g_pe_cap = nullptr;

void __fastcall FakeProcessEvent(void* obj, void* ufunc, void* params) {
    if (!g_pe_cap || !g_pe_cap->refl || !ufunc) return;
    const std::string fn = g_pe_cap->refl->GetObjectName(ufunc);
    g_pe_cap->call_log.push_back(fn);
    const auto plist = g_pe_cap->refl->EnumerateFunctionParams(ufunc);

    if (EqualsIgnoreCase(fn, "ShowMaterialSection") && params) {
        int mat_id = -1;
        int sec_idx = -1;
        bool show = true;
        for (const auto& pr : plist) {
            if (EqualsIgnoreCase(pr.name, "MaterialID")) mat_id = static_cast<int>(Ue54ReflectionReader::ReadIntParam(params, pr));
            if (EqualsIgnoreCase(pr.name, "SectionIndex")) sec_idx = static_cast<int>(Ue54ReflectionReader::ReadIntParam(params, pr));
            if (EqualsIgnoreCase(pr.name, "bShow")) show = Ue54ReflectionReader::ReadBoolParam(params, pr);
        }
        g_pe_cap->last_show_section_index_arg = sec_idx;
        const int eff_slot = (mat_id >= 0) ? mat_id : sec_idx;
        if (eff_slot >= 0) g_pe_cap->shown_sections[eff_slot] = show;
    } else if (EqualsIgnoreCase(fn, "SetMorphTarget") && params) {
        for (const auto& pr : plist) {
            if (EqualsIgnoreCase(pr.name, "MorphTargetName")) {
                g_pe_cap->last_morph_name = Ue54ReflectionReader::ReadStringOrNameParam(params, pr, *g_pe_cap->refl);
            } else if (EqualsIgnoreCase(pr.name, "Value")) {
                g_pe_cap->last_morph_val = static_cast<float>(Ue54ReflectionReader::ReadFloatOrDoubleParam(params, pr));
            }
        }
    } else if (EqualsIgnoreCase(fn, "SpfOnParamChanged") && params) {
        for (const auto& pr : plist) {
            if (EqualsIgnoreCase(pr.name, "VarName")) {
                g_pe_cap->last_umg_param_var = Ue54ReflectionReader::ReadStringOrNameParam(params, pr, *g_pe_cap->refl);
            } else if (EqualsIgnoreCase(pr.name, "Value")) {
                g_pe_cap->last_umg_param_val = Ue54ReflectionReader::ReadFloatOrDoubleParam(params, pr);
            }
        }
    } else if (EqualsIgnoreCase(fn, "SetValue") && params) {
        for (const auto& pr : plist) {
            if (EqualsIgnoreCase(pr.name, "InValue")) {
                g_pe_cap->last_slider_set_val = static_cast<float>(Ue54ReflectionReader::ReadFloatOrDoubleParam(params, pr));
            }
        }
    } else if (EqualsIgnoreCase(fn, "Create") && params) {
        for (const auto& pr : plist) {
            if (pr.is_return_param) {
                Ue54ReflectionReader::WritePtrParam(params, pr, g_pe_cap->fake_created_widget);
            }
        }
    }
    (void)obj;
}

UeFName FakeFindName(std::string_view name, void* ctx) {
    auto* m = static_cast<FakeUe54Memory*>(ctx);
    return m->AllocName(std::string(name));
}

void* g_fake_wbl_cdo = nullptr;
void* g_fake_widget_cls = nullptr;
void* __fastcall FakeStaticFindObject(void*, void*, const wchar_t*, bool) { return g_fake_wbl_cdo; }
void* __fastcall FakeStaticLoadObject(void*, void*, const wchar_t*, const wchar_t*, uint32_t, void*, bool) {
    return g_fake_widget_cls;
}

void TestUe54AbiAndLiveBridge() {
    // 1) Parse real config/ue54_offsets.ini
    Ue54OffsetsProfile prof;
    std::string err;
    Check(LoadUe54OffsetsProfile("config/ue54_offsets.ini", prof, &err), "load_ue54_offsets_ini");
    Check(prof.engine_version == "5.4.4" && prof.uobj_name == 0x18 &&
              prof.ustruct_child_properties == 0x50 && prof.user_widget_tree == 0x1D8,
          "ue54_offsets_values_match_standard_5_4");

    // 2) Build byte-accurate UE 5.4 reflection memory (FNamePool + USkinnedMeshComponent + BFL_SpfApi + UUserWidget)
    FakeUe54Memory mem;
    void* pkg_game = mem.MakeObject(prof, nullptr, nullptr, "/Game/ModContent");
    void* cls_skinned = mem.MakeObject(prof, nullptr, pkg_game, "USkinnedMeshComponent");
    void* cls_bfl = mem.MakeObject(prof, nullptr, pkg_game, "BFL_SpfApi_C");
    void* cls_slider = mem.MakeObject(prof, nullptr, pkg_game, "USlider");
    void* cls_button = mem.MakeObject(prof, nullptr, pkg_game, "UButton");
    void* cls_umg = mem.MakeObject(prof, nullptr, pkg_game, "WBP_AlfCustomPage_C");
    void* cls_wbl = mem.MakeObject(prof, nullptr, pkg_game, "WidgetBlueprintLibrary");

    // USkinnedMeshComponent UFunctions: ShowMaterialSection, ShowAllMaterialSections, SetMorphTarget
    void* p_show_lod = mem.MakeProp(prof, "LODIndex", 12, 4);
    void* p_show_b = mem.MakeProp(prof, "bShow", 8, 1, 0x80ULL, p_show_lod);
    void* p_show_sec = mem.MakeProp(prof, "SectionIndex", 4, 4, 0x80ULL, p_show_b);
    void* p_show_mat = mem.MakeProp(prof, "MaterialID", 0, 4, 0x80ULL, p_show_sec);
    void* fn_show_sec = mem.MakeFunction(prof, cls_skinned, "ShowMaterialSection", p_show_mat, 16);

    void* fn_show_all = mem.MakeFunction(prof, cls_skinned, "ShowAllMaterialSections", nullptr, 0, fn_show_sec);

    void* p_morph_val = mem.MakeProp(prof, "Value", 8, 4);
    void* p_morph_nm = mem.MakeProp(prof, "MorphTargetName", 0, sizeof(UeFName), 0x80ULL, p_morph_val);
    void* fn_set_morph = mem.MakeFunction(prof, cls_skinned, "SetMorphTarget", p_morph_nm, 16, fn_show_all);
    FakeUe54Memory::Put<void*>(cls_skinned, prof.ustruct_children, fn_set_morph);

    // BFL_SpfApi_C::SpfSetParam(FString ModId, FString VarName, double Value) — UE5 Blueprint Float = 8-byte double!
    void* p_bfl_val = mem.MakeProp(prof, "Value", 32, 8);
    void* p_bfl_var = mem.MakeProp(prof, "VarName", 16, sizeof(UeFString), 0x80ULL, p_bfl_val);
    void* p_bfl_mod = mem.MakeProp(prof, "ModId", 0, sizeof(UeFString), 0x80ULL, p_bfl_var);
    void* fn_bfl_set = mem.MakeFunction(prof, cls_bfl, "SpfSetParam", p_bfl_mod, 40);
    FakeUe54Memory::Put<void*>(cls_bfl, prof.ustruct_children, fn_bfl_set);

    // USlider::SetValue(float InValue)
    void* p_sl_val = mem.MakeProp(prof, "InValue", 0, 4);
    void* fn_sl_set = mem.MakeFunction(prof, cls_slider, "SetValue", p_sl_val, 4);
    FakeUe54Memory::Put<void*>(cls_slider, prof.ustruct_children, fn_sl_set);

    // UButton::OnClicked()
    void* fn_btn_click = mem.MakeFunction(prof, cls_button, "OnClicked", nullptr, 0);
    FakeUe54Memory::Put<void*>(cls_button, prof.ustruct_children, fn_btn_click);

    // WBP_AlfCustomPage_C::SpfOnParamChanged(FString VarName, double Value)
    void* p_cb_val = mem.MakeProp(prof, "Value", 16, 8);
    void* p_cb_var = mem.MakeProp(prof, "VarName", 0, sizeof(UeFString), 0x80ULL, p_cb_val);
    void* fn_on_param = mem.MakeFunction(prof, cls_umg, "SpfOnParamChanged", p_cb_var, 24);
    FakeUe54Memory::Put<void*>(cls_umg, prof.ustruct_children, fn_on_param);

    // UWidgetBlueprintLibrary::Create(..., ReturnValue)
    void* p_wbl_ret = mem.MakeProp(prof, "ReturnValue", 16, 8, 0x480ULL); // CPF_Parm | CPF_ReturnParm
    void* p_wbl_cls = mem.MakeProp(prof, "WidgetType", 8, 8, 0x80ULL, p_wbl_ret);
    void* p_wbl_wld = mem.MakeProp(prof, "WorldContextObject", 0, 8, 0x80ULL, p_wbl_cls);
    void* fn_wbl_create = mem.MakeFunction(prof, cls_wbl, "Create", p_wbl_wld, 24);
    FakeUe54Memory::Put<void*>(cls_wbl, prof.ustruct_children, fn_wbl_create);

    // Live instances: SkinnedMeshComponent, BFL_SpfApi CDO, UUserWidget with WidgetTree -> [Btn_Coat, Slider_Bust]
    void* comp_obj = mem.MakeObject(prof, cls_skinned, pkg_game, "BodyMeshComp");
    void* bfl_cdo = mem.MakeObject(prof, cls_bfl, pkg_game, "Default__BFL_SpfApi_C");
    void* wbl_cdo = mem.MakeObject(prof, cls_wbl, pkg_game, "Default__WidgetBlueprintLibrary");
    void* widget_obj = mem.MakeObject(prof, cls_umg, pkg_game, "WBP_AlfCustomPage_Inst");
    void* widget_tree = mem.MakeObject(prof, nullptr, widget_obj, "WidgetTree");
    void* btn_coat = mem.MakeObject(prof, cls_button, widget_tree, "Btn_Coat");
    void* slider_bust = mem.MakeObject(prof, cls_slider, widget_tree, "Slider_Bust");
    std::vector<void*> all_widgets = {btn_coat, slider_bust};
    UeTArray<void*> arr{all_widgets.data(), static_cast<int32_t>(all_widgets.size()), static_cast<int32_t>(all_widgets.size())};
    FakeUe54Memory::Put<void*>(widget_obj, prof.user_widget_tree, widget_tree);
    FakeUe54Memory::Put<UeTArray<void*>>(widget_tree, prof.widget_tree_all_widgets, arr);

    g_fake_wbl_cdo = wbl_cdo;
    g_fake_widget_cls = cls_umg;

    SpfUe54LiveBridge bridge;
    Ue54SymbolTable syms;
    syms.gnames = &mem.name_pool; // Real UE 5.4 binary FNamePool reader (NOT custom string override!)
    syms.custom_find_name = &FakeFindName;
    syms.custom_name_ctx = &mem;
    syms.process_event = &FakeProcessEvent;
    syms.static_find_object = &FakeStaticFindObject;
    syms.static_load_object = &FakeStaticLoadObject;
    bool mounted_via_viewport = false;
    syms.mount_viewport_widget_fn = [&](void* w, int z) {
        mounted_via_viewport = (w == widget_obj && z == 99999);
        return true;
    };
    bridge.Configure(prof, syms);

    LivePeCapture cap;
    cap.mem = &mem;
    cap.prof = prof;
    cap.refl = &bridge.Reflection();
    cap.fake_created_widget = widget_obj;
    g_pe_cap = &cap;

    // 3) Verify real binary FNamePool resolution & full path reconstruction
    Check(bridge.IsReady(), "ue54_live_bridge_ready");
    Check(bridge.Reflection().GetObjectName(comp_obj) == "BodyMeshComp", "ue54_fnamepool_decodes_object_name");
    Check(bridge.Reflection().GetClassName(bfl_cdo) == "BFL_SpfApi_C", "ue54_reflection_reads_class_name");

    // 4) Wire bridge into real SpfStateStore + SpfUeRuntime + SpfUiOrchestrator
    IniDocument d_custom;
    ModProgram p_custom;
    Check(ParseIniFile("examples/Alf_CustomUI/mod.ini", d_custom) &&
              CompileModProgramFromIni(d_custom, "examples/Alf_CustomUI", p_custom),
          "ue54_live_compile_alf_custom");
    SpfStateStore store;
    store.PublishGeneration({p_custom});
    GlobalConfig cfg = GlobalConfig::Defaults();
    SpfUeRuntime rt;
    rt.SetBackend(&bridge);
    SpfUiOrchestrator orch;
    orch.SetUmgBackend(&bridge);
    LiveBridgeContext lctx{store, rt, orch, cfg};
    ExprEvalContext env;

    // Bind mesh component on Frame 0, then cycle outer (0 -> 1 hides section 2!)
    const UeComponentHandle comp_h = reinterpret_cast<UeComponentHandle>(comp_obj);
    Check(rt.OnComponentMeshBound(
              comp_h, "/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01",
              "SK_AlfDefault_C_Body01", EntitySource::World, false, false, store, env),
          "ue54_live_binds_mesh_component");

    std::vector<RuntimeCommand> cmds;
    Check(store.SetToggleGroupState("Alf_CustomUI", 0, 1, EventSource::Keyboard, env, cmds),
          "ue54_live_set_outer_state_1");
    rt.ApplyCommands(cmds, store, env);
    Check(cap.shown_sections.count(2) == 1 && cap.shown_sections[2] == false &&
              cap.shown_sections[3] == true && cap.shown_sections[5] == true &&
              cap.last_show_section_index_arg == -1,
          "ue54_live_reflected_show_material_section_hides_2_with_index_none");

    // 5) Zero-flicker guard via ProcessEvent intercept! Game tries to force section 2 visible -> rewritten to false!
    struct ShowSecParams { int32_t mat_id; int32_t sec_idx; uint8_t b_show; uint8_t pad[3]; int32_t lod; };
    ShowSecParams game_show{2, 2, 1, {}, 0};
    Check(!bridge.OnPreProcessEvent(comp_obj, fn_show_sec, &game_show, lctx),
          "ue54_zero_flicker_passes_call_with_rewritten_param");
    Check(game_show.b_show == 0, "ue54_zero_flicker_rewrote_bShow_to_false");

    // Unmanaged section 0 passes through untouched!
    ShowSecParams game_show_unmanaged{0, 0, 1, {}, 0};
    bridge.OnPreProcessEvent(comp_obj, fn_show_sec, &game_show_unmanaged, lctx);
    Check(game_show_unmanaged.b_show == 1, "ue54_zero_flicker_allows_unmanaged_section");

    // Combat-end ShowAllMaterialSections -> post-hook immediately re-hides section 2!
    cap.shown_sections.clear();
    bridge.OnPostProcessEvent(comp_obj, fn_show_all, nullptr, lctx);
    Check(cap.shown_sections.count(2) == 1 && cap.shown_sections[2] == false,
          "ue54_post_show_all_reapplies_hidden_section_0_frames");

    // 6) Mount UMG widget + Way A WidgetTree scan + Way B BFL_SpfApi ProcessEvent intercept!
    const UeWidgetHandle wh = bridge.CreateUserWidget("/Game/ModContent/Alf/UI/WBP_AlfCustomPage.WBP_AlfCustomPage_C");
    Check(wh == reinterpret_cast<UeWidgetHandle>(widget_obj), "ue54_create_user_widget_via_wbl");
    bridge.MountViewportWidget(wh, 99999, UiInputMode::Modal);
    Check(mounted_via_viewport, "ue54_mounts_via_viewport_client_hook");
    Check(bridge.BindChildControl(wh, "Btn_Coat") && bridge.BindChildControl(wh, "Slider_Bust"),
          "ue54_widget_tree_binds_btn_and_slider");

    // Way B: Author Blueprint calls BFL_SpfApi::SpfSetParam("Alf_CustomUI", "$morph_bust", 0.77)
    struct BflSetParamBuf { UeFString mod_id; UeFString var_name; double value; };
    OwnedUeFString s_mod("Alf_CustomUI");
    OwnedUeFString s_var("$morph_bust");
    BflSetParamBuf bfl_buf{s_mod.View(), s_var.View(), 0.77};
    Check(bridge.OnPreProcessEvent(bfl_cdo, fn_bfl_set, &bfl_buf, lctx),
          "ue54_bfl_spf_api_intercepted_and_short_circuited");
    const int bust_idx = p_custom.FindVar("$morph_bust");
    Check(std::fabs(store.FindState("Alf_CustomUI")->effective[bust_idx] - 0.77) < 1e-6 &&
              cap.last_morph_name == "Morph_Bust" && std::fabs(cap.last_morph_val - 0.77f) < 1e-4f,
          "ue54_bfl_set_param_updates_store_and_reflected_morph_target");

    // Verify SyncChildControl calls reflected USlider::SetValue(0.77f) + CallWidgetOnParamChanged works!
    bridge.SyncChildControl(wh, "Slider_Bust", 0.77, {});
    Check(std::fabs(cap.last_slider_set_val - 0.77f) < 1e-4f, "ue54_sync_child_control_calls_slider_set_value");
    bridge.CallWidgetOnParamChanged(wh, "$morph_bust", 0.77);
    Check(cap.last_umg_param_var == "$morph_bust" && std::fabs(cap.last_umg_param_val - 0.77) < 1e-6,
          "ue54_call_widget_on_param_changed_marshals_fstring_and_double");

    // 7) Verify SpfLogger writes structured file cleanly
    const auto tmp_log = (std::filesystem::temp_directory_path() / "spf_test_log.txt").u8string();
    SpfLogger::Instance().Initialize(tmp_log, LogLevel::Info);
    SpfLogger::Instance().Log(LogLevel::Debug, "TEST", "filtered_out");
    SpfLogger::Instance().Log(LogLevel::Info, "TEST", "hello_spf_log");
    SpfLogger::Instance().Shutdown();
    std::error_code ec;
    Check(std::filesystem::file_size(std::filesystem::u8path(tmp_log), ec) > 0 && !ec, "spf_logger_writes_file");
    std::filesystem::remove(std::filesystem::u8path(tmp_log), ec);

    g_pe_cap = nullptr;
}

void TestHardeningHotPathGcAndAob() {
    // 1) Read-only AOB pattern scanner (RIP-relative positive & negative disp + direct function match) + 4-tier cascade
    std::vector<uint8_t> fake_img(4096, 0x90);
    // Place RIP-relative `mov rax, [rip + disp]` at offset 0x200 pointing to target at offset 0x600 (disp = +0x3F9)
    const size_t mov_off = 0x200;
    const size_t target_off = 0x600;
    const int32_t pos_disp = static_cast<int32_t>(target_off - (mov_off + 7));
    fake_img[mov_off + 0] = 0x48;
    fake_img[mov_off + 1] = 0x8B;
    fake_img[mov_off + 2] = 0x05;
    std::memcpy(fake_img.data() + mov_off + 3, &pos_disp, 4);
    fake_img[mov_off + 7] = 0x48;
    fake_img[mov_off + 8] = 0x85;
    fake_img[mov_off + 9] = 0xC0;

    // Place RIP-relative `lea rcx, [rip + neg_disp]` at offset 0x500 pointing BACKWARDS to offset 0x120
    const size_t lea_off = 0x500;
    const size_t back_target_off = 0x120;
    const int32_t neg_disp = static_cast<int32_t>(static_cast<int64_t>(back_target_off) - static_cast<int64_t>(lea_off + 7));
    fake_img[lea_off + 0] = 0x48;
    fake_img[lea_off + 1] = 0x8D;
    fake_img[lea_off + 2] = 0x0D;
    std::memcpy(fake_img.data() + lea_off + 3, &neg_disp, 4);
    fake_img[lea_off + 7] = 0xE8;

    // Place direct ProcessEvent prologue at offset 0x880
    const size_t pe_off = 0x880;
    const uint8_t pe_bytes[] = {0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x48, 0x8D, 0xAC, 0x24, 0x10, 0xFE, 0xFF, 0xFF};
    std::memcpy(fake_img.data() + pe_off, pe_bytes, sizeof(pe_bytes));

    const uintptr_t img_base = reinterpret_cast<uintptr_t>(fake_img.data());
    AobPatternSpec pat_pos{"48 8B 05 ? ? ? ? 48 85 C0", 3, 7};
    AobPatternSpec pat_neg{"48 8D 0D ?? ?? ?? ?? E8", 3, 7};
    AobPatternSpec pat_pe{"40 55 56 57 41 54 41 56 48 8D AC 24 ? ? ? ?", -1, 0};

    Check(ScanReadOnlyAobPattern(fake_img.data(), fake_img.size(), pat_pos) == img_base + target_off,
          "aob_rip_positive_displacement_resolved");
    Check(ScanReadOnlyAobPattern(fake_img.data(), fake_img.size(), pat_neg) == img_base + back_target_off,
          "aob_rip_negative_displacement_resolved");
    Check(ScanReadOnlyAobPattern(fake_img.data(), fake_img.size(), pat_pe) == img_base + pe_off,
          "aob_direct_prologue_resolved");

    // Verify 4-tier priority: External Loader (Tier 1) > RVA (Tier 2) > AOB (Tier 3)
    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    prof.rva_gobjects = 0x444; // Tier 2 explicit RVA should beat Tier 3 AOB!
    prof.pat_gobjects = pat_pos;
    prof.pat_gnames = pat_neg; // Tier 3 AOB fills when RVA == 0
    prof.pat_process_event = pat_pe;

    Ue54SymbolTable syms;
    void* ext_world = reinterpret_cast<void*>(static_cast<uintptr_t>(0xDEADBEEFULL));
    syms.gworld_ptr = reinterpret_cast<void**>(ext_world); // Tier 1 pre-bound external symbol!
    prof.rva_gworld = 0x777;

    Ue54ReflectionReader reader;
    reader.Configure(prof, syms);
    reader.ResolveSymbolsFromModuleImage(img_base, fake_img.size());
    Check(reinterpret_cast<void*>(reader.Symbols().gworld_ptr) == ext_world,
          "symbol_tier1_external_beats_rva");
    Check(reinterpret_cast<uintptr_t>(reader.Symbols().gobjects) == img_base + 0x444,
          "symbol_tier2_rva_beats_aob");
    Check(reinterpret_cast<uintptr_t>(reader.Symbols().gnames) == img_base + back_target_off,
          "symbol_tier3_aob_resolves_gnames");
    Check(reinterpret_cast<uintptr_t>(reader.Symbols().process_event) == img_base + pe_off,
          "symbol_tier3_aob_resolves_process_event");

    // 2) Byte-accurate FUObjectArray GC safety test (Garbage flag + SerialNumber recycling!)
    FakeUe54Memory mem;
    void* gobj_array = mem.AllocBlob(0x40);
    void* chunk0 = mem.AllocBlob(64 * prof.fuobject_item_size);
    void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
    chunk_table[0] = chunk0;
    FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunk_table);
    FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, 64);

    auto register_gobj = [&](void* obj, int32_t idx, int32_t serial, uint32_t flags = 0) {
        FakeUe54Memory::Put<int32_t>(obj, prof.uobj_internal_index, idx);
        uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
        FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, obj);
        FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, flags);
        FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, serial);
    };

    void* cls_slider = mem.MakeObject(prof, nullptr, nullptr, "USlider");
    void* p_sl_val = mem.MakeProp(prof, "InValue", 0, 4);
    void* fn_sl_set = mem.MakeFunction(prof, cls_slider, "SetValue", p_sl_val, 4);
    FakeUe54Memory::Put<void*>(cls_slider, prof.ustruct_children, fn_sl_set);

    void* widget_obj = mem.MakeObject(prof, nullptr, nullptr, "WBP_GcTest");
    void* widget_tree = mem.MakeObject(prof, nullptr, widget_obj, "WidgetTree");
    void* slider_obj = mem.MakeObject(prof, cls_slider, widget_tree, "Slider_Bust");
    void* btn_obj = mem.MakeObject(prof, nullptr, widget_tree, "Btn_Coat");
    register_gobj(cls_slider, 1, 5003);
    register_gobj(fn_sl_set, 2, 5004);
    register_gobj(widget_obj, 5, 5001);
    register_gobj(widget_tree, 6, 5002);
    register_gobj(slider_obj, 7, 1001);
    register_gobj(btn_obj, 8, 2001);

    std::vector<void*> all_w = {slider_obj, btn_obj};
    UeTArray<void*> arr{all_w.data(), 2, 2};
    FakeUe54Memory::Put<void*>(widget_obj, prof.user_widget_tree, widget_tree);
    FakeUe54Memory::Put<UeTArray<void*>>(widget_tree, prof.widget_tree_all_widgets, arr);

    mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 64);

    SpfUe54LiveBridge bridge;
    Ue54SymbolTable bsyms;
    bsyms.gobjects = gobj_array;
    bsyms.gnames = &mem.name_pool;
    bsyms.process_event = &FakeProcessEvent;
    bridge.Configure(prof, bsyms);

    LivePeCapture cap;
    cap.mem = &mem;
    cap.prof = prof;
    cap.refl = &bridge.Reflection();
    g_pe_cap = &cap;

    const UeWidgetHandle wh = reinterpret_cast<UeWidgetHandle>(widget_obj);
    Check(bridge.BindChildControl(wh, "Slider_Bust") && bridge.BindChildControl(wh, "Btn_Coat"),
          "gc_test_bound_slider_and_button");
    bridge.SyncChildControl(wh, "Slider_Bust", 0.55, {});
    Check(std::fabs(cap.last_slider_set_val - 0.55f) < 1e-4f, "gc_test_live_slider_syncs_ok");

    // Simulate UE GC marking Slider_Bust as EInternalObjectFlags::Garbage (0x20000000)!
    register_gobj(slider_obj, 7, 1001, prof.garbage_flags_mask);
    cap.last_slider_set_val = -9.0f;
    bridge.SyncChildControl(wh, "Slider_Bust", 0.99, {});
    Check(cap.last_slider_set_val < 0.0f && bridge.StaleGcEvictions() >= 1,
          "gc_marked_slider_safely_skipped_and_evicted");

    // Simulate UE recycling slot 8 (Btn_Coat) with a bumped SerialNumber (2001 -> 2002)!
    register_gobj(btn_obj, 8, 2002, 0);
    const size_t purged = bridge.PurgeStaleCaches();
    Check(purged >= 1, "gc_serial_mismatch_purged_by_purge_stale_caches");

    // 3) O(1) Zero-Allocation ProcessEvent Hot-Path Stress Test: 50,000 unrelated UE calls!
    std::vector<void*> dummy_funcs;
    for (int i = 0; i < 16; ++i) {
        dummy_funcs.push_back(mem.MakeFunction(prof, nullptr, "GameTickFunc_" + std::to_string(i), nullptr, 0));
    }
    SpfStateStore store;
    SpfUeRuntime rt;
    SpfUiOrchestrator orch;
    GlobalConfig cfg = GlobalConfig::Defaults();
    LiveBridgeContext lctx{store, rt, orch, cfg};

    const uint64_t cold_before = bridge.ColdClassifications();
    const uint64_t skips_before = bridge.FastPathSkips();
    for (int i = 0; i < 50000; ++i) {
        bridge.OnPreProcessEvent(widget_obj, dummy_funcs[static_cast<size_t>(i & 15)], nullptr, lctx);
    }
    Check(bridge.ColdClassifications() - cold_before == 16,
          "hotpath_50k_pe_calls_only_16_cold_classifications");
    Check(bridge.FastPathSkips() - skips_before == 50000,
          "hotpath_50k_pe_calls_all_fast_skipped");

    g_pe_cap = nullptr;
}

void TestUe54SelfVerifyAndPerClassVTableHook() {
    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();

    // 1) Self-verification MUST reject a bogus GNames whose FName(0) != "None"!
    {
        FakeUe54Memory bad_mem;
        // Overwrite entry 0 ("None") with garbage "XXXX"
        bad_mem.name_block0[2] = 'X';
        bad_mem.name_block0[3] = 'X';
        SpfUe54LiveBridge bad_bridge;
        Ue54SymbolTable bad_syms;
        bad_syms.gnames = &bad_mem.name_pool;
        bad_bridge.Configure(prof, bad_syms);
        SpfUe54ClassVTableHooker hooker;
        Ue54DiscoveredCdos cdos;
        const auto rep = hooker.VerifyAndDiscover(bad_bridge, cdos);
        Check(!rep.gnames_valid && bad_bridge.Reflection().Symbols().gnames == nullptr,
              "self_verify_rejects_corrupt_gnames");
    }

    // 2) Valid GUObjectArray + GNames -> single-pass CDO discovery + auto ProcessEvent from vtable[77]!
    FakeUe54Memory mem;
    void* gobj_array = mem.AllocBlob(0x40);
    void* chunk0 = mem.AllocBlob(64 * prof.fuobject_item_size);
    void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
    chunk_table[0] = chunk0;
    FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunk_table);
    FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, 64);

    auto reg_obj = [&](void* obj, int32_t idx, int32_t serial) {
        FakeUe54Memory::Put<int32_t>(obj, prof.uobj_internal_index, idx);
        uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
        FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, obj);
        FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0);
        FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, serial);
    };

    // Separate per-class vtables (80 slots each, slot 77 = FakeProcessEvent)
    void* vt_skinned[80]{};
    void* vt_bfl[80]{};
    void* vt_button[80]{};
    void* vt_audio[80]{};
    vt_skinned[prof.vtable_process_event] = reinterpret_cast<void*>(&FakeProcessEvent);
    vt_bfl[prof.vtable_process_event] = reinterpret_cast<void*>(&FakeProcessEvent);
    vt_button[prof.vtable_process_event] = reinterpret_cast<void*>(&FakeProcessEvent);
    vt_audio[prof.vtable_process_event] = reinterpret_cast<void*>(&FakeProcessEvent);

    void* cls_skinned = mem.MakeObject(prof, nullptr, nullptr, "USkinnedMeshComponent");
    void* cls_bfl = mem.MakeObject(prof, nullptr, nullptr, "BFL_SpfApi_C");

    // ShowMaterialSection & BFL_SpfApi::SpfSetParam UFunctions
    void* p_show_lod = mem.MakeProp(prof, "LODIndex", 12, 4);
    void* p_show_b = mem.MakeProp(prof, "bShow", 8, 1, 0x80ULL, p_show_lod);
    void* p_show_sec = mem.MakeProp(prof, "SectionIndex", 4, 4, 0x80ULL, p_show_b);
    void* p_show_mat = mem.MakeProp(prof, "MaterialID", 0, 4, 0x80ULL, p_show_sec);
    void* fn_show_sec = mem.MakeFunction(prof, cls_skinned, "ShowMaterialSection", p_show_mat, 16);
    FakeUe54Memory::Put<void*>(cls_skinned, prof.ustruct_children, fn_show_sec);

    void* p_bfl_val = mem.MakeProp(prof, "Value", 32, 8);
    void* p_bfl_var = mem.MakeProp(prof, "VarName", 16, sizeof(UeFString), 0x80ULL, p_bfl_val);
    void* p_bfl_mod = mem.MakeProp(prof, "ModId", 0, sizeof(UeFString), 0x80ULL, p_bfl_var);
    void* fn_bfl_set = mem.MakeFunction(prof, cls_bfl, "SpfSetParam", p_bfl_mod, 40);
    FakeUe54Memory::Put<void*>(cls_bfl, prof.ustruct_children, fn_bfl_set);

    void* cdo_skinned = mem.MakeObject(prof, cls_skinned, nullptr, "Default__SkinnedMeshComponent");
    void* cdo_bfl = mem.MakeObject(prof, cls_bfl, nullptr, "Default__BFL_SpfApi_C");
    void* cdo_button = mem.MakeObject(prof, nullptr, nullptr, "Default__Button");
    void* cdo_audio = mem.MakeObject(prof, nullptr, nullptr, "Default__AudioComponent");
    void* live_mesh = mem.MakeObject(prof, cls_skinned, nullptr, "AlfMeshComp");
    FakeUe54Memory::Put<void*>(cdo_skinned, prof.uobj_vtable, vt_skinned);
    FakeUe54Memory::Put<void*>(live_mesh, prof.uobj_vtable, vt_skinned);
    FakeUe54Memory::Put<void*>(cdo_bfl, prof.uobj_vtable, vt_bfl);
    FakeUe54Memory::Put<void*>(cdo_button, prof.uobj_vtable, vt_button);
    FakeUe54Memory::Put<void*>(cdo_audio, prof.uobj_vtable, vt_audio);

    reg_obj(cdo_skinned, 1, 101);
    reg_obj(cdo_bfl, 2, 102);
    reg_obj(cdo_button, 3, 103);
    reg_obj(cdo_audio, 4, 104);
    reg_obj(live_mesh, 5, 105);

    mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 64);

    SpfUe54LiveBridge bridge;
    Ue54SymbolTable syms;
    syms.gobjects = gobj_array;
    syms.gnames = &mem.name_pool;
    // Intentionally leave syms.process_event == nullptr to verify auto-resolution from CDO vtable[77]!
    bridge.Configure(prof, syms);

    SpfUe54ClassVTableHooker hooker;
    Ue54DiscoveredCdos cdos;
    const auto rep = hooker.VerifyAndDiscover(bridge, cdos);
    Check(rep.gnames_valid && rep.gobjects_valid && rep.discovered_target_cdos == 3 && rep.process_event_resolved,
          "vtable_hooker_verifies_discovers_3_cdos_and_resolves_pe");
    Check(bridge.Reflection().Symbols().process_event == &FakeProcessEvent,
          "vtable_hooker_auto_resolved_process_event_from_vtable");

    // 3) Install per-class vtable hooks: ONLY target 3 vtables patched; AudioComponent untouched (0 ns!)
    IniDocument d_custom;
    ModProgram p_custom;
    Check(ParseIniFile("examples/Alf_CustomUI/mod.ini", d_custom) &&
              CompileModProgramFromIni(d_custom, "examples/Alf_CustomUI", p_custom),
          "vtable_hook_compile_alf_custom");
    SpfStateStore store;
    store.PublishGeneration({p_custom});
    GlobalConfig cfg = GlobalConfig::Defaults();
    SpfUeRuntime rt;
    rt.SetBackend(&bridge);
    SpfUiOrchestrator orch;
    LiveBridgeContext lctx{store, rt, orch, cfg};

    LivePeCapture cap;
    cap.mem = &mem;
    cap.prof = prof;
    cap.refl = &bridge.Reflection();
    g_pe_cap = &cap;

    const size_t n_hooks = hooker.InstallHooksForDiscoveredCdos(cdos, &bridge, &lctx);
    Check(n_hooks == 3 && hooker.HookedVTableCount() == 3, "vtable_hooker_installed_3_target_vtables");
    Check(vt_audio[prof.vtable_process_event] == reinterpret_cast<void*>(&FakeProcessEvent),
          "vtable_hooker_leaves_unrelated_audio_vtable_untouched");
    Check(vt_skinned[prof.vtable_process_event] != reinterpret_cast<void*>(&FakeProcessEvent),
          "vtable_hooker_patched_skinned_mesh_vtable");

    // Bind Alf mesh & hide section 2 (state=1)
    ExprEvalContext env;
    const UeComponentHandle mesh_h = reinterpret_cast<UeComponentHandle>(live_mesh);
    rt.OnComponentMeshBound(
        mesh_h, "/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01",
        "SK_AlfDefault_C_Body01", EntitySource::World, false, false, store, env);
    std::vector<RuntimeCommand> cmds;
    store.SetToggleGroupState("Alf_CustomUI", 0, 1, EventSource::Keyboard, env, cmds);
    rt.ApplyCommands(cmds, store, env);

    // Call live_mesh's vtable[77] directly (simulating game UE virtual call!) -> zero-flicker rewrites bShow=0!
    struct ShowSecParams { int32_t mat_id; int32_t sec_idx; uint8_t b_show; uint8_t pad[3]; int32_t lod; };
    ShowSecParams game_try{2, 2, 1, {}, 0};
    auto skinned_pe = reinterpret_cast<UeProcessEventFn>(vt_skinned[prof.vtable_process_event]);
    skinned_pe(live_mesh, fn_show_sec, &game_try);
    Check(game_try.b_show == 0 && cap.shown_sections[2] == false,
          "vtable_hook_transparently_guards_show_material_section");

    // Call cdo_bfl's vtable[77] directly -> updates store AND short-circuits original SpfSetParam stub!
    cap.call_log.clear();
    struct BflSetParamBuf { UeFString mod_id; UeFString var_name; double value; };
    OwnedUeFString s_mod("Alf_CustomUI");
    OwnedUeFString s_var("$morph_bust");
    BflSetParamBuf bfl_buf{s_mod.View(), s_var.View(), 0.88};
    auto bfl_pe = reinterpret_cast<UeProcessEventFn>(vt_bfl[prof.vtable_process_event]);
    bfl_pe(cdo_bfl, fn_bfl_set, &bfl_buf);
    const int bust_idx = p_custom.FindVar("$morph_bust");
    bool stub_was_called = false;
    for (const auto& fn : cap.call_log) {
        if (EqualsIgnoreCase(fn, "SpfSetParam")) stub_was_called = true;
    }
    Check(std::fabs(store.FindState("Alf_CustomUI")->effective[bust_idx] - 0.88) < 1e-6 && !stub_was_called,
          "vtable_hook_intercepts_bfl_and_short_circuits_stub");

    // 4) UninstallAll restores every single vtable slot byte-for-byte!
    hooker.UninstallAll();
    Check(hooker.HookedVTableCount() == 0 &&
              vt_skinned[prof.vtable_process_event] == reinterpret_cast<void*>(&FakeProcessEvent) &&
              vt_bfl[prof.vtable_process_event] == reinterpret_cast<void*>(&FakeProcessEvent) &&
              vt_button[prof.vtable_process_event] == reinterpret_cast<void*>(&FakeProcessEvent),
          "vtable_hooker_uninstall_restores_all_vtables");

    g_pe_cap = nullptr;
}

void TestZeroConfigAutoDiscovery() {
    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();

    // Build a synthetic image buffer with ZERO PE headers, decoy data, a genuine FNamePool ("None"+"ByteProperty"),
    // and a genuine FChunkedFixedUObjectArray containing Default__SkinnedMeshComponent!
    FakeUe54Memory mem;
    mem.AllocName("ByteProperty"); // Ensures entry 0 = "None" (at +0, len 4) and entry 1 = "ByteProperty" (at +6, len 12)!
    void* vt_skinned[80]{};
    vt_skinned[prof.vtable_process_event] = reinterpret_cast<void*>(&FakeProcessEvent);
    void* cdo_skinned = mem.MakeObject(prof, nullptr, nullptr, "Default__SkinnedMeshComponent");
    FakeUe54Memory::Put<void*>(cdo_skinned, prof.uobj_vtable, vt_skinned);
    FakeUe54Memory::Put<int32_t>(cdo_skinned, prof.uobj_internal_index, 1);

    void* chunk0 = mem.AllocBlob(16 * prof.fuobject_item_size);
    uint8_t* item1 = static_cast<uint8_t*>(chunk0) + prof.fuobject_item_size;
    FakeUe54Memory::Put<void*>(item1, prof.fuobject_item_object, cdo_skinned);
    FakeUe54Memory::Put<uint32_t>(item1, prof.fuobject_item_flags, 0);
    FakeUe54Memory::Put<int32_t>(item1, prof.fuobject_item_serial, 777);
    void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(4 * sizeof(void*)));
    chunk_table[0] = chunk0;

    // Construct a synthetic 8 KB data buffer with decoy noise + real FNamePool at +0x300 + real FUObjectArray at +0x900
    std::vector<uint8_t> data_buf(8192, 0xCC);
    const size_t gnames_off = 0x300;
    const size_t gobj_off = 0x900;
    std::memset(data_buf.data() + gnames_off, 0, 0x40);
    FakeUe54Memory::Put<uint32_t>(data_buf.data() + gnames_off, 0x08, 0u);    // CurrentBlock = 0
    FakeUe54Memory::Put<uint32_t>(data_buf.data() + gnames_off, 0x0C, 0x40u); // CurrentByteCursor = 64
    FakeUe54Memory::Put<uint8_t*>(data_buf.data() + gnames_off, 0x10, mem.name_block0.data());

    std::memset(data_buf.data() + gobj_off, 0, 0x40);
    FakeUe54Memory::Put<void**>(data_buf.data() + gobj_off, prof.gobjects_objects_ptr, chunk_table);
    FakeUe54Memory::Put<int32_t>(data_buf.data() + gobj_off, prof.gobjects_num_elements - 4, 65536); // MaxElements
    FakeUe54Memory::Put<int32_t>(data_buf.data() + gobj_off, prof.gobjects_num_elements, 4);         // NumElements
    FakeUe54Memory::Put<int32_t>(data_buf.data() + gobj_off, prof.gobjects_num_elements + 4, 1);     // MaxChunks
    FakeUe54Memory::Put<int32_t>(data_buf.data() + gobj_off, prof.gobjects_num_elements + 8, 1);     // NumChunks

    // 1) Multi-match AOB disambiguation: 1st match points to decoy at +0x100, 2nd match points to real FNamePool at +0x300!
    const size_t lea1_off = 0x40;
    const size_t lea2_off = 0x80;
    const int32_t d_decoy = static_cast<int32_t>(0x100 - (lea1_off + 7));
    const int32_t d_real = static_cast<int32_t>(gnames_off - (lea2_off + 7));
    const uint8_t lea_op[3] = {0x48, 0x8D, 0x0D};
    std::memcpy(data_buf.data() + lea1_off, lea_op, 3);
    std::memcpy(data_buf.data() + lea1_off + 3, &d_decoy, 4);
    data_buf[lea1_off + 7] = 0xE8;
    std::memcpy(data_buf.data() + lea2_off, lea_op, 3);
    std::memcpy(data_buf.data() + lea2_off + 3, &d_real, 4);
    data_buf[lea2_off + 7] = 0xE8;

    AobPatternSpec multi_pat{"48 8D 0D ? ? ? ? E8", 3, 7};
    const uintptr_t expected_gnames = reinterpret_cast<uintptr_t>(data_buf.data() + gnames_off);
    const uintptr_t verified_hit = ScanReadOnlyAobPatternVerified(
        data_buf.data(), data_buf.size(), multi_pat,
        [&](uintptr_t cand) { return cand == expected_gnames; });
    Check(verified_hit == expected_gnames, "multi_match_aob_skips_decoy_and_hits_verified_target");

    // 2) ZERO-RVA, ZERO-AOB Tier 4 compiler-independent structural scan!
    // Wipe our test lea opcodes so NO AOB pattern matches -> forces pure Tier 4 structural .data scan!
    std::memset(data_buf.data() + lea1_off, 0xCC, 16);
    std::memset(data_buf.data() + lea2_off, 0xCC, 16);

    SpfUe54LiveBridge bridge;
    Ue54SymbolTable empty_syms{}; // ALL nullptr!
    bridge.Configure(prof, empty_syms);
    Check(!bridge.IsReady(), "zero_config_starts_not_ready");

    SpfUe54ClassVTableHooker hooker;
    Check(hooker.AutoDiscoverSymbolsInImage(bridge, reinterpret_cast<uintptr_t>(data_buf.data()), data_buf.size()),
          "tier4_structural_scan_discovers_gnames_and_gobjects_with_zero_rvas");
    Check(bridge.Reflection().Symbols().gnames == data_buf.data() + gnames_off,
          "tier4_exact_gnames_address");
    Check(bridge.Reflection().Symbols().gobjects == data_buf.data() + gobj_off,
          "tier4_exact_gobjects_address");

    Ue54DiscoveredCdos cdos;
    const auto rep = hooker.VerifyAndDiscover(bridge, cdos);
    Check(rep.gnames_valid && rep.gobjects_valid && rep.process_event_resolved &&
              cdos.skinned_mesh_cdo == cdo_skinned && bridge.IsReady(),
          "tier4_zero_config_end_to_end_live_bridge_ready");
}

void TestAbiCalibrationAndLiveMeshDiscovery() {
    // 1) Simulate UE 5.4 Shipping compact 8-byte FFieldVariant (next=0x18, name=0x20, elem=0x34, flags=0x38, off=0x44)
    //    while passing a default 16-byte profile into VerifyAndDiscover -> MUST auto-calibrate!
    Ue54OffsetsProfile compact_prof = Ue54OffsetsProfile::Defaults();
    compact_prof.ffield_next = 0x18;
    compact_prof.ffield_name = 0x20;
    compact_prof.fprop_element_size = 0x34;
    compact_prof.fprop_flags = 0x38;
    compact_prof.fprop_offset_internal = 0x44;

    FakeUe54Memory mem;
    void* gobj_array = mem.AllocBlob(0x40);
    void* chunk0 = mem.AllocBlob(60000 * compact_prof.fuobject_item_size);
    void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
    chunk_table[0] = chunk0;
    FakeUe54Memory::Put<void*>(gobj_array, compact_prof.gobjects_objects_ptr, chunk_table);
    FakeUe54Memory::Put<int32_t>(gobj_array, compact_prof.gobjects_num_elements, 32);

    auto reg_obj = [&](void* obj, int32_t idx, int32_t serial, uint32_t flags = 0) {
        FakeUe54Memory::Put<int32_t>(obj, compact_prof.uobj_internal_index, idx);
        uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * compact_prof.fuobject_item_size;
        FakeUe54Memory::Put<void*>(item, compact_prof.fuobject_item_object, obj);
        FakeUe54Memory::Put<uint32_t>(item, compact_prof.fuobject_item_flags, flags);
        FakeUe54Memory::Put<int32_t>(item, compact_prof.fuobject_item_serial, serial);
    };

    void* vt_skinned[80]{};
    void* vt_skeletal[80]{};
    void* vt_custom_sp[80]{};
    void* vt_uw[80]{};
    vt_skinned[compact_prof.vtable_process_event] = reinterpret_cast<void*>(&FakeProcessEvent);
    vt_skeletal[compact_prof.vtable_process_event] = reinterpret_cast<void*>(&FakeProcessEvent);
    vt_custom_sp[compact_prof.vtable_process_event] = reinterpret_cast<void*>(&FakeProcessEvent);
    vt_uw[compact_prof.vtable_process_event] = reinterpret_cast<void*>(&FakeProcessEvent);

    // Build classes with compact 8-byte FProperty metadata (SkinnedAsset=0x268, WidgetTree=0x1E0, AllWidgets=0x48, GameViewport=0xAC0)
    void* cls_skinned = mem.MakeObject(compact_prof, nullptr, nullptr, "SkinnedMeshComponent");
    void* cls_skeletal = mem.MakeObject(compact_prof, nullptr, nullptr, "SkeletalMeshComponent");
    void* cls_custom_sp = mem.MakeObject(compact_prof, nullptr, nullptr, "SPSkeletalMeshComponent");
    void* cls_uw = mem.MakeObject(compact_prof, nullptr, nullptr, "UserWidget");
    void* cls_wt = mem.MakeObject(compact_prof, nullptr, nullptr, "WidgetTree");
    void* cls_ge = mem.MakeObject(compact_prof, nullptr, nullptr, "GameEngine");
    FakeUe54Memory::Put<void*>(cls_skeletal, compact_prof.ustruct_super, cls_skinned);
    FakeUe54Memory::Put<void*>(cls_custom_sp, compact_prof.ustruct_super, cls_skeletal);

    void* p_show_lod = mem.MakeProp(compact_prof, "LODIndex", 12, 4);
    void* p_show_b = mem.MakeProp(compact_prof, "bShow", 8, 1, 0x80ULL, p_show_lod);
    void* p_show_sec = mem.MakeProp(compact_prof, "SectionIndex", 4, 4, 0x80ULL, p_show_b);
    void* p_show_mat = mem.MakeProp(compact_prof, "MaterialID", 0, 4, 0x80ULL, p_show_sec);
    void* fn_show = mem.MakeFunction(compact_prof, cls_skinned, "ShowMaterialSection", p_show_mat, 16);
    FakeUe54Memory::Put<void*>(cls_skinned, compact_prof.ustruct_children, fn_show);

    void* prop_sk_asset = mem.MakeProp(compact_prof, "SkinnedAsset", 0x268, 8, 0ULL);
    FakeUe54Memory::Put<void*>(cls_skinned, compact_prof.ustruct_child_properties, prop_sk_asset);
    void* prop_wtree = mem.MakeProp(compact_prof, "WidgetTree", 0x1E0, 8, 0ULL);
    FakeUe54Memory::Put<void*>(cls_uw, compact_prof.ustruct_child_properties, prop_wtree);
    void* prop_allw = mem.MakeProp(compact_prof, "AllWidgets", 0x48, 16, 0ULL);
    FakeUe54Memory::Put<void*>(cls_wt, compact_prof.ustruct_child_properties, prop_allw);
    void* prop_gv = mem.MakeProp(compact_prof, "GameViewport", 0xAC0, 8, 0ULL);
    FakeUe54Memory::Put<void*>(cls_ge, compact_prof.ustruct_child_properties, prop_gv);

    void* cdo_skinned = mem.MakeObject(compact_prof, cls_skinned, nullptr, "Default__SkinnedMeshComponent");
    void* cdo_skeletal = mem.MakeObject(compact_prof, cls_skeletal, nullptr, "Default__SkeletalMeshComponent");
    void* cdo_uw = mem.MakeObject(compact_prof, cls_uw, nullptr, "Default__UserWidget");
    void* cdo_wt = mem.MakeObject(compact_prof, cls_wt, nullptr, "Default__WidgetTree");
    void* cdo_ge = mem.MakeObject(compact_prof, cls_ge, nullptr, "Default__GameEngine");
    FakeUe54Memory::Put<void*>(cdo_skinned, compact_prof.uobj_vtable, vt_skinned);
    FakeUe54Memory::Put<void*>(cdo_skeletal, compact_prof.uobj_vtable, vt_skeletal);
    FakeUe54Memory::Put<void*>(cdo_uw, compact_prof.uobj_vtable, vt_uw);

    // Live Alf skeletal mesh asset + 3 components:
    //   1) Player USkeletalMeshComponent (live!)
    //   2) NPC custom C++ subclass USPSkeletalMeshComponent (live!)
    //   3) Archetype template component with RF_ArchetypeObject (0x20) -> MUST be skipped!
    void* pkg_alf = mem.MakeObject(compact_prof, nullptr, nullptr,
                                   "/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01");
    void* asset_alf = mem.MakeObject(compact_prof, nullptr, pkg_alf, "SK_AlfDefault_C_Body01");
    void* actor_player = mem.MakeObject(compact_prof, nullptr, nullptr, "BP_Hero_Alf_C_0");
    void* actor_npc = mem.MakeObject(compact_prof, nullptr, nullptr, "NPC_Plot_Alf_01");

    void* comp_player = mem.AllocBlob(0x300);
    FakeUe54Memory::Put<void*>(comp_player, compact_prof.uobj_vtable, vt_skeletal);
    FakeUe54Memory::Put<void*>(comp_player, compact_prof.uobj_class, cls_skeletal);
    FakeUe54Memory::Put<UeFName>(comp_player, compact_prof.uobj_name, mem.AllocName("CharacterMesh0"));
    FakeUe54Memory::Put<void*>(comp_player, compact_prof.uobj_outer, actor_player);
    FakeUe54Memory::Put<void*>(comp_player, 0x268, asset_alf);

    void* comp_npc_sub = mem.AllocBlob(0x300);
    FakeUe54Memory::Put<void*>(comp_npc_sub, compact_prof.uobj_vtable, vt_custom_sp);
    FakeUe54Memory::Put<void*>(comp_npc_sub, compact_prof.uobj_class, cls_custom_sp);
    FakeUe54Memory::Put<UeFName>(comp_npc_sub, compact_prof.uobj_name, mem.AllocName("SPCustomMesh"));
    FakeUe54Memory::Put<void*>(comp_npc_sub, compact_prof.uobj_outer, actor_npc);
    FakeUe54Memory::Put<void*>(comp_npc_sub, 0x268, asset_alf);

    void* comp_archetype = mem.AllocBlob(0x300);
    FakeUe54Memory::Put<void*>(comp_archetype, compact_prof.uobj_vtable, vt_skeletal);
    FakeUe54Memory::Put<uint32_t>(comp_archetype, compact_prof.uobj_flags, 0x20u); // RF_ArchetypeObject!
    FakeUe54Memory::Put<void*>(comp_archetype, compact_prof.uobj_class, cls_skeletal);
    FakeUe54Memory::Put<UeFName>(comp_archetype, compact_prof.uobj_name, mem.AllocName("CharacterMesh0_GEN_VARIABLE"));
    FakeUe54Memory::Put<void*>(comp_archetype, 0x268, asset_alf);

    reg_obj(cdo_skinned, 1, 101);
    reg_obj(cdo_skeletal, 2, 102);
    reg_obj(cdo_uw, 3, 103);
    reg_obj(cdo_wt, 4, 104);
    reg_obj(cdo_ge, 5, 105);
    reg_obj(asset_alf, 6, 106);
    reg_obj(comp_player, 7, 107);
    reg_obj(comp_npc_sub, 8, 108);
    reg_obj(comp_archetype, 9, 109);

    mem.RegisterReflectionMetadataInGObjects(compact_prof, gobj_array, 60000);

    SpfUe54LiveBridge bridge;
    Ue54SymbolTable syms;
    syms.gobjects = gobj_array;
    syms.gnames = &mem.name_pool;
    // Deliberately start with default 16-byte FFieldVariant profile (next=0x20, off=0x4C) to prove auto-calibration!
    bridge.Configure(Ue54OffsetsProfile::Defaults(), syms);

    SpfUe54ClassVTableHooker hooker;
    Ue54DiscoveredCdos cdos;
    const auto rep = hooker.VerifyAndDiscover(bridge, cdos);
    const auto& cal = bridge.Reflection().Profile();
    Check(rep.gnames_valid && rep.gobjects_valid && rep.process_event_resolved, "abi_cal_verify_ok");
    Check(cal.ffield_next == 0x18 && cal.ffield_name == 0x20 && cal.fprop_offset_internal == 0x44,
          "abi_cal_detected_ue54_compact_8b_ffield");
    Check(cal.skinned_mesh_asset == 0x268 && cal.user_widget_tree == 0x1E0 &&
              cal.widget_tree_all_widgets == 0x48 && cal.engine_game_viewport == 0xAC0,
          "abi_cal_reflected_all_4_dynamic_fproperty_offsets");

    // 2) Live incremental discovery binds Player + custom C++ subclass NPC, skips Archetype, syncs state!
    IniDocument d_custom;
    ModProgram p_custom;
    Check(ParseIniFile("examples/Alf_CustomUI/mod.ini", d_custom) &&
              CompileModProgramFromIni(d_custom, "examples/Alf_CustomUI", p_custom),
          "live_disc_compile_alf");
    SpfStateStore store;
    store.PublishGeneration({p_custom});
    ExprEvalContext env;
    std::vector<RuntimeCommand> dummy_cmds;
    store.SetToggleGroupState("Alf_CustomUI", 0, 1, EventSource::Panel, env, dummy_cmds); // Hide MaterialID 2!

    GlobalConfig cfg = GlobalConfig::Defaults();
    SpfUeRuntime rt;
    rt.SetBackend(&bridge);
    SpfUiOrchestrator orch;
    LiveBridgeContext lctx{store, rt, orch, cfg};
    hooker.InstallHooksForDiscoveredCdos(cdos, &bridge, &lctx);

    LivePeCapture cap;
    cap.mem = &mem;
    cap.prof = cal;
    cap.refl = &bridge.Reflection();
    g_pe_cap = &cap;

    const size_t bound1 = hooker.TickLiveComponentDiscovery(bridge, cdos, rt, store, env);
    const auto counts1 = rt.CollectEntityCounts();
    Check(bound1 == 2 && hooker.TrackedLiveComponentCount() == 2,
          "live_disc_bound_player_and_cpp_subclass_and_skipped_archetype");
    Check(counts1.count("Alf_CustomUI") == 1 && counts1.at("Alf_CustomUI").world_count == 1 &&
              counts1.at("Alf_CustomUI").cutscene_count == 1,
          "live_disc_classified_world_and_plot_npc");
    Check(cap.shown_sections.count(2) == 1 && cap.shown_sections[2] == false &&
              cap.last_show_section_index_arg == -1,
          "live_disc_pushed_initial_hide_state_with_index_none");
    Check(vt_custom_sp[cal.vtable_process_event] != reinterpret_cast<void*>(&FakeProcessEvent),
          "live_disc_auto_hooked_custom_cpp_subclass_vtable");

    // 3) Simulate GC marking comp_npc_sub as Garbage -> evicted automatically on next tick!
    reg_obj(comp_npc_sub, 8, 108, cal.garbage_flags_mask);
    hooker.TickLiveComponentDiscovery(bridge, cdos, rt, store, env);
    Check(hooker.TrackedLiveComponentCount() == 1, "live_disc_evicts_gc_marked_component");

    // A map change must not walk the entire object table in one GameThread event.
    // The last slot still needs to bind without another map change or lifecycle notification.
    FakeUe54Memory::Put<int32_t>(gobj_array, cal.gobjects_num_elements, 60000);
    reg_obj(comp_npc_sub, 59999, 208);
    hooker.TickLiveComponentDiscovery(bridge, cdos, rt, store, env, true, 1000);
    Check(hooker.TrackedLiveComponentCount() == 1, "map_recovery_first_tick_is_bounded");
    for (int i = 1; i <= 16; ++i) {
        hooker.TickLiveComponentDiscovery(bridge, cdos, rt, store, env, false, 1000 + i * 16);
    }
    Check(hooker.TrackedLiveComponentCount() == 2, "map_recovery_reaches_last_slot");

    hooker.UninstallAll();
    Check(vt_custom_sp[cal.vtable_process_event] == reinterpret_cast<void*>(&FakeProcessEvent),
          "live_disc_uninstall_restores_custom_subclass_vtable");
    g_pe_cap = nullptr;
}

struct M2PeCapture {
    Ue54ReflectionReader* refl = nullptr;
    void* fake_mid = nullptr;
    std::unordered_map<void*, void*> comp_to_mid;
    void* fake_pp_inst = nullptr;
    std::vector<std::tuple<void*, int, bool>> show_sec_calls;
    std::vector<std::tuple<void*, int, void*>> set_mat_calls;
    std::vector<std::tuple<void*, std::string, void*>> set_tex_calls;
    std::vector<std::tuple<void*, std::string, float>> set_scalar_calls;
    std::vector<std::tuple<void*, std::string, float>> set_morph_calls;
    std::string last_scalar_name;
    float last_scalar_val = -1.0f;
    std::string last_vec_name;
    std::array<float, 4> last_vec_val = {0.f, 0.f, 0.f, 0.f};
    int last_set_mat_slot = -1;
    void* last_set_mat_ptr = nullptr;
    int reset_dynamics_calls = 0;
};

M2PeCapture* g_m2_cap = nullptr;

void __fastcall M2FakeProcessEvent(void* obj, void* ufunc, void* params) {
    if (!g_m2_cap || !g_m2_cap->refl || !ufunc) return;
    const std::string fn = g_m2_cap->refl->GetObjectName(ufunc);
    const auto plist = g_m2_cap->refl->EnumerateFunctionParams(ufunc);
    if (EqualsIgnoreCase(fn, "ShowMaterialSection") && params) {
        int mat_id = -1;
        bool show = true;
        for (const auto& pr : plist) {
            if (EqualsIgnoreCase(pr.name, "MaterialID")) mat_id = static_cast<int>(Ue54ReflectionReader::ReadIntParam(params, pr));
            if (EqualsIgnoreCase(pr.name, "bShow")) show = Ue54ReflectionReader::ReadBoolParam(params, pr);
        }
        g_m2_cap->show_sec_calls.emplace_back(obj, mat_id, show);
    } else if (EqualsIgnoreCase(fn, "CreateDynamicMaterialInstance") && params) {
        void* ret_mid = g_m2_cap->fake_mid;
        if (auto it = g_m2_cap->comp_to_mid.find(obj); it != g_m2_cap->comp_to_mid.end()) ret_mid = it->second;
        for (const auto& pr : plist) {
            if (pr.is_return_param) Ue54ReflectionReader::WritePtrParam(params, pr, ret_mid);
        }
    } else if (EqualsIgnoreCase(fn, "SetTextureParameterValue") && params) {
        std::string pname;
        void* tex = nullptr;
        for (const auto& pr : plist) {
            if (EqualsIgnoreCase(pr.name, "ParameterName"))
                pname = Ue54ReflectionReader::ReadStringOrNameParam(params, pr, *g_m2_cap->refl);
            if (EqualsIgnoreCase(pr.name, "Value"))
                tex = Ue54ReflectionReader::ReadPtrParam(params, pr);
        }
        g_m2_cap->set_tex_calls.emplace_back(obj, pname, tex);
    } else if (EqualsIgnoreCase(fn, "SetScalarParameterValue") && params) {
        for (const auto& pr : plist) {
            if (EqualsIgnoreCase(pr.name, "ParameterName"))
                g_m2_cap->last_scalar_name = Ue54ReflectionReader::ReadStringOrNameParam(params, pr, *g_m2_cap->refl);
            if (EqualsIgnoreCase(pr.name, "Value"))
                g_m2_cap->last_scalar_val = static_cast<float>(Ue54ReflectionReader::ReadFloatOrDoubleParam(params, pr));
        }
        g_m2_cap->set_scalar_calls.emplace_back(obj, g_m2_cap->last_scalar_name, g_m2_cap->last_scalar_val);
    } else if (EqualsIgnoreCase(fn, "SetVectorParameterValue") && params) {
        for (const auto& pr : plist) {
            if (EqualsIgnoreCase(pr.name, "ParameterName"))
                g_m2_cap->last_vec_name = Ue54ReflectionReader::ReadStringOrNameParam(params, pr, *g_m2_cap->refl);
            if (EqualsIgnoreCase(pr.name, "Value"))
                std::memcpy(g_m2_cap->last_vec_val.data(), static_cast<const uint8_t*>(params) + pr.offset, sizeof(float) * 4);
        }
    } else if (EqualsIgnoreCase(fn, "SetMaterial") && params) {
        for (const auto& pr : plist) {
            if (EqualsIgnoreCase(pr.name, "ElementIndex"))
                g_m2_cap->last_set_mat_slot = static_cast<int>(Ue54ReflectionReader::ReadIntParam(params, pr));
            if (EqualsIgnoreCase(pr.name, "Material"))
                g_m2_cap->last_set_mat_ptr = Ue54ReflectionReader::ReadPtrParam(params, pr);
        }
        g_m2_cap->set_mat_calls.emplace_back(obj, g_m2_cap->last_set_mat_slot, g_m2_cap->last_set_mat_ptr);
    } else if (EqualsIgnoreCase(fn, "SetMorphTarget") && params) {
        std::string mname;
        float mval = 0.0f;
        for (const auto& pr : plist) {
            if (EqualsIgnoreCase(pr.name, "MorphTargetName"))
                mname = Ue54ReflectionReader::ReadStringOrNameParam(params, pr, *g_m2_cap->refl);
            if (EqualsIgnoreCase(pr.name, "Value"))
                mval = static_cast<float>(Ue54ReflectionReader::ReadFloatOrDoubleParam(params, pr));
        }
        g_m2_cap->set_morph_calls.emplace_back(obj, mname, mval);
    } else if (EqualsIgnoreCase(fn, "GetNumMaterials") && params) {
        for (const auto& pr : plist) {
            if (pr.is_return_param) Ue54ReflectionReader::WriteIntParam(params, pr, 2);
        }
    } else if (EqualsIgnoreCase(fn, "GetMaterial") && params) {
        int idx = 0;
        for (const auto& pr : plist) {
            if (EqualsIgnoreCase(pr.name, "ElementIndex")) idx = static_cast<int>(Ue54ReflectionReader::ReadIntParam(params, pr));
        }
        void* ret = nullptr;
        if (idx == 1) {
            if (auto it = g_m2_cap->comp_to_mid.find(obj); it != g_m2_cap->comp_to_mid.end()) ret = it->second;
            else ret = g_m2_cap->fake_mid;
        }
        for (const auto& pr : plist) {
            if (pr.is_return_param) Ue54ReflectionReader::WritePtrParam(params, pr, ret);
        }
    } else if (EqualsIgnoreCase(fn, "GetPostProcessInstance") && params) {
        for (const auto& pr : plist) {
            if (pr.is_return_param) Ue54ReflectionReader::WritePtrParam(params, pr, g_m2_cap->fake_pp_inst);
        }
    } else if (EqualsIgnoreCase(fn, "ResetDynamics")) {
        ++g_m2_cap->reset_dynamics_calls;
    }
}

void TestMilestone2StateIniMaterialPhysicsPdaAndPakObserver() {
    // 1) Atomic state.ini round-trip (params + key overrides + PanelPersistedMemory) & legacy state.json compat
    {
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniFile("examples/Alf_Deluxe/mod.ini", doc) &&
                  CompileModProgramFromIni(doc, "examples/Alf_Deluxe", prog),
              "m2_compile_alf_for_state_ini");
        SpfStateStore st1;
        st1.PublishGeneration({prog});
        ExprEvalContext env;
        std::vector<RuntimeCommand> cmds;
        st1.SetToggleGroupState("Alf_Deluxe", 0, 2, EventSource::Panel, env, cmds);
        st1.SetKeyOverride("Alf_Deluxe", "group:outer", ParseKeyBinding("NumPad9", "Alt"));

        PanelPersistedMemory pm;
        pm.has_geometry = true;
        pm.pos_x = 240;
        pm.pos_y = 140;
        pm.width = 1024;
        pm.height = 680;
        pm.light_theme = true;
        pm.only_live_chars = true;
        pm.selected_mod_id = "Alf_Deluxe";
        pm.selected_inner_tab = "parameters";
        st1.SetPanelMemory(pm);

        const std::string ini_path = "build\\tests\\test_m2_state.ini";
        Check(st1.SavePersistedState(ini_path), "m2_save_state_ini_atomic");

        // Verify saved file is pure INI (not JSON)
        std::ifstream ifs(ini_path);
        std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        ifs.close();
        Check(raw.find("[Panel]") != std::string::npos && raw.find("[State.alf_deluxe]") != std::string::npos &&
                  raw.find("selected_tab=parameters") != std::string::npos,
              "m2_state_ini_is_clean_ini_format");

        SpfStateStore st2;
        Check(st2.LoadPersistedState(ini_path), "m2_load_state_ini");
        st2.PublishGeneration({prog});
        const auto& pm2 = st2.PanelMemory();
        Check(pm2.has_geometry && pm2.pos_x == 240 && pm2.pos_y == 140 && pm2.width == 1024 && pm2.height == 680 &&
                  pm2.light_theme && pm2.only_live_chars && pm2.selected_mod_id == "Alf_Deluxe" &&
                  pm2.selected_inner_tab == "parameters",
              "m2_state_ini_roundtrips_panel_memory");
        Check(std::fabs(st2.FindState("Alf_Deluxe")->configured[prog.toggle_groups[0].param_index] - 2.0) < 1e-6 &&
                  st2.GetEffectiveKeyBinding("Alf_Deluxe", "group:outer", {}).vk == 0x69,
              "m2_state_ini_roundtrips_params_and_key_overrides");

        std::error_code ec;
        std::filesystem::remove(ini_path, ec);

        // Legacy JSON state files are rejected cleanly (pure state.ini only)
        const std::string legacy_json = "build\\tests\\test_m2_legacy_state.json";
        WriteTextFileAtomic(legacy_json, R"({"format":1,"mods":{"alf_deluxe":{"params":{"$group_outer":1}}}})");
        SpfStateStore st3;
        Check(!st3.LoadPersistedState(legacy_json), "m2_rejects_legacy_state_json");
        std::filesystem::remove(legacy_json, ec);
    }

    // 2) ToggleUiStyle::Auto default + [MaterialOverride*] functional logic mod compilation & evaluation
    {
        IniDocument d_auto;
        ModProgram p_auto;
        Check(ParseIniText(
                  "[Mod]\nformat=1\nid=AutoUiMod\nname=AutoUI\n"
                  "[TargetMesh]\nmeshes=/Game/SK_Auto\n"
                  "[ToggleGroupTop]\nmanaged=1\nstate.0.label=On\nstate.1.label=Off\nstate.1.hide=1\n",
                  "auto.ini", d_auto) &&
                  CompileModProgramFromIni(d_auto, ".", p_auto),
              "m2_compile_auto_style_mod");
        Check(p_auto.toggle_groups.size() == 1 && p_auto.toggle_groups[0].ui_style == ToggleUiStyle::Auto,
              "m2_omitted_ui_style_defaults_to_auto");

        IniDocument d_mat;
        ModProgram p_mat;
        Check(ParseIniFile("examples/SPF_Global_MaterialWetGloss/mod.ini", d_mat) &&
                  CompileModProgramFromIni(d_mat, "examples/SPF_Global_MaterialWetGloss", p_mat),
              "m2_compile_global_material_wet_gloss_example");
        Check(p_mat.material_overrides.size() == 2 && p_mat.material_overrides[0].slot_index == 0 &&
                  p_mat.material_overrides[1].slot_index == 1,
              "m2_material_override_expands_multi_slots");

        SpfStateStore st;
        st.PublishGeneration({p_auto, p_mat});
        ExprEvalContext env;
        std::vector<RuntimeCommand> cmds;
        const int en_idx = p_mat.FindVar("$enabled");
        Check(st.SetParameterValue("SPF_Global_MaterialWetGloss", en_idx, 1.0, EventSource::Panel, env, cmds),
              "m2_enable_global_material_override");
        bool has_mat_dirty = false;
        for (const auto& c : cmds) if (c.kind == RuntimeCommand::Kind::MaterialsDirty) has_mat_dirty = true;
        Check(has_mat_dirty, "m2_material_override_emits_materials_dirty");

        SectionAppearanceState app;
        st.EvaluateGlobalMaterialOverrides(env, "AutoUiMod", app);
        Check(app.mat_scalars.size() == 2 && app.mat_vectors.size() == 2 &&
                  app.mat_scalars[0].param_name == "Roughness" &&
                  std::fabs(app.mat_scalars[0].value - 0.35) < 1e-4 &&
                  app.mat_vectors[0].param_name == "BaseColorTint" &&
                  std::fabs(app.mat_vectors[0].rgba[0] - 1.0f) < 1e-4f,
              "m2_global_material_override_evaluates_scalars_and_vectors");
    }

    // 3) Live binary FNamePool reverse MakeFName (ZERO custom_find_name!), Material Vector/Asset,
    //    Live Native KawaiiPhysics Reflection+Restore, Live PDA_ModConfig Reflection, & Third-Party Pak Observer/Mirror!
    {
        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        // Use Silver Palace's verified compact 8-byte FFieldVariant layout!
        prof.ffield_next = 0x18;
        prof.ffield_name = 0x20;
        prof.fprop_element_size = 0x34;
        prof.fprop_flags = 0x38;
        prof.fprop_offset_internal = 0x44;
        prof.skinned_mesh_asset = 0x268;

        FakeUe54Memory mem;
        void* gobj_array = mem.AllocBlob(0x40);
        void* chunk0 = mem.AllocBlob(128 * prof.fuobject_item_size);
        void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
        chunk_table[0] = chunk0;
        FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunk_table);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements - 4, static_cast<int32_t>(prof.gobjects_chunk_size));
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, 0);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements + 4, 1);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements + 8, 1);

        int32_t next_idx = 0;
        auto reg_obj = [&](void* o) {
            const int32_t idx = next_idx++;
            FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
            uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
            FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
            FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
            FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 200 + idx);
            FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, next_idx);
            return idx;
        };

        auto make_fcls = [&](const std::string& name) {
            void* fc = mem.AllocBlob(0x20);
            FakeUe54Memory::Put<UeFName>(fc, 0, mem.AllocName(name));
            return fc;
        };
        void* fcls_struct = make_fcls("StructProperty");
        void* fcls_array = make_fcls("ArrayProperty");
        void* fcls_str = make_fcls("StrProperty");
        void* fcls_name = make_fcls("NameProperty");
        void* fcls_float = make_fcls("FloatProperty");

        auto make_typed_prop = [&](const std::string& name, void* fcls, uint32_t off, int32_t esz,
                                   void* payload_ptr, void* next = nullptr) {
            void* fp = mem.MakeProp(prof, name, off, esz, 0x0ULL, next);
            FakeUe54Memory::Put<void*>(fp, prof.ffield_class, fcls);
            if (payload_ptr) {
                FakeUe54Memory::Put<void*>(fp, prof.fprop_offset_internal + 0x2Cu, payload_ptr);
            }
            return fp;
        };

        // Pre-populate FNamePool with material parameter names BEFORE testing live MakeFName!
        const UeFName fn_wetness_expected = mem.AllocName("Wetness");
        const UeFName fn_tint_expected = mem.AllocName("SkinTint");
        const UeFName fn_breast_l = mem.AllocName("breast_l");

        void* pkg_faessy = mem.MakeObject(prof, nullptr, nullptr, "/Game/ArtRes/CharRes/Hero/Faessy/Default/Role/Meshes/Combat");
        void* pkg_mat = mem.MakeObject(prof, nullptr, nullptr, "/Game/Mat");
        void* cls_cls = mem.MakeObject(prof, nullptr, nullptr, "Class");
        void* cls_wbgc = mem.MakeObject(prof, nullptr, nullptr, "WidgetBlueprintGeneratedClass");
        void* cls_skinned = mem.MakeObject(prof, cls_cls, nullptr, "SkinnedMeshComponent");
        void* cls_mid = mem.MakeObject(prof, cls_cls, nullptr, "MaterialInstanceDynamic");
        void* cls_mat = mem.MakeObject(prof, cls_cls, nullptr, "MaterialInstanceConstant");
        void* mat_wet = mem.MakeObject(prof, cls_mat, pkg_mat, "MI_WetSkin");
        void* sk_faessy = mem.MakeObject(prof, nullptr, pkg_faessy, "SK_FaessyDefault_C_Body01");
        void* wbp_faessy_cls = mem.MakeObject(prof, cls_wbgc, pkg_faessy, "WBP_Faessy_C");
        reg_obj(cls_cls);
        reg_obj(cls_wbgc);
        reg_obj(cls_skinned);
        reg_obj(cls_mid);
        reg_obj(mat_wet);
        reg_obj(sk_faessy);
        reg_obj(wbp_faessy_cls);

        // Attach USkinnedMeshComponent functions (ShowMaterialSection, ShowAllMaterialSections,
        // CreateDynamicMaterialInstance, SetMaterial, GetPostProcessInstance)
        void* p_sh_lod = mem.MakeProp(prof, "LODIndex", 12, 4);
        void* p_sh_b = mem.MakeProp(prof, "bShow", 8, 1, 0x80ULL, p_sh_lod);
        void* p_sh_sec = mem.MakeProp(prof, "SectionIndex", 4, 4, 0x80ULL, p_sh_b);
        void* p_sh_mat = mem.MakeProp(prof, "MaterialID", 0, 4, 0x80ULL, p_sh_sec);
        void* fn_show_sec = mem.MakeFunction(prof, cls_skinned, "ShowMaterialSection", p_sh_mat, 16);
        void* fn_show_all = mem.MakeFunction(prof, cls_skinned, "ShowAllMaterialSections", nullptr, 0, fn_show_sec);

        void* p_cdmi_ret = mem.MakeProp(prof, "ReturnValue", 8, 8, 0x480ULL);
        void* p_cdmi_idx = mem.MakeProp(prof, "ElementIndex", 0, 4, 0x80ULL, p_cdmi_ret);
        void* fn_cdmi = mem.MakeFunction(prof, cls_skinned, "CreateDynamicMaterialInstance", p_cdmi_idx, 16, fn_show_all);

        void* p_sm_mat = mem.MakeProp(prof, "Material", 8, 8, 0x80ULL);
        void* p_sm_idx = mem.MakeProp(prof, "ElementIndex", 0, 4, 0x80ULL, p_sm_mat);
        void* fn_set_mat = mem.MakeFunction(prof, cls_skinned, "SetMaterial", p_sm_idx, 16, fn_cdmi);

        void* p_gpp_ret = mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL);
        void* fn_get_pp = mem.MakeFunction(prof, cls_skinned, "GetPostProcessInstance", p_gpp_ret, 8, fn_set_mat);
        FakeUe54Memory::Put<void*>(cls_skinned, prof.ustruct_children, fn_get_pp);

        // Attach MID functions: SetScalarParameterValue, SetVectorParameterValue
        void* p_sc_val = mem.MakeProp(prof, "Value", 8, 4, 0x80ULL);
        void* p_sc_nm = mem.MakeProp(prof, "ParameterName", 0, 8, 0x80ULL, p_sc_val);
        void* fn_set_sc = mem.MakeFunction(prof, cls_mid, "SetScalarParameterValue", p_sc_nm, 16);

        void* p_vc_val = mem.MakeProp(prof, "Value", 8, 16, 0x80ULL);
        void* p_vc_nm = mem.MakeProp(prof, "ParameterName", 0, 8, 0x80ULL, p_vc_val);
        void* fn_set_vc = mem.MakeFunction(prof, cls_mid, "SetVectorParameterValue", p_vc_nm, 24, fn_set_sc);
        FakeUe54Memory::Put<void*>(cls_mid, prof.ustruct_children, fn_set_vc);

        // Attach live reflected PostProcessAnimInstance with FAnimNode_KawaiiPhysics!
        void* st_bone_ref = mem.MakeObject(prof, nullptr, nullptr, "BoneReference");
        void* p_br_name = make_typed_prop("BoneName", fcls_name, 0x00, 8, nullptr);
        FakeUe54Memory::Put<void*>(st_bone_ref, prof.ustruct_child_properties, p_br_name);

        void* st_kp_settings = mem.MakeObject(prof, nullptr, nullptr, "KawaiiPhysicsSettings");
        void* p_ks_rad = make_typed_prop("Radius", fcls_float, 0x10, 4, nullptr);
        void* p_ks_stf = make_typed_prop("Stiffness", fcls_float, 0x0C, 4, nullptr, p_ks_rad);
        void* p_ks_wdr = make_typed_prop("WorldDampingRotation", fcls_float, 0x08, 4, nullptr, p_ks_stf);
        void* p_ks_wdl = make_typed_prop("WorldDampingLocation", fcls_float, 0x04, 4, nullptr, p_ks_wdr);
        void* p_ks_dmp = make_typed_prop("Damping", fcls_float, 0x00, 4, nullptr, p_ks_wdl);
        FakeUe54Memory::Put<void*>(st_kp_settings, prof.ustruct_child_properties, p_ks_dmp);

        void* st_kawaii = mem.MakeObject(prof, nullptr, nullptr, "AnimNode_KawaiiPhysics");
        void* p_kp_lim = make_typed_prop("LimitAngle", fcls_float, 0x24, 4, nullptr);
        void* p_kp_ps = make_typed_prop("PhysicsSettings", fcls_struct, 0x10, 0x14, st_kp_settings, p_kp_lim);
        void* p_kp_rb = make_typed_prop("RootBone", fcls_struct, 0x00, 0x10, st_bone_ref, p_kp_ps);
        FakeUe54Memory::Put<void*>(st_kawaii, prof.ustruct_child_properties, p_kp_rb);

        void* cls_pabp = mem.MakeObject(prof, cls_cls, nullptr, "SP_PABP_Faessy_C");
        void* p_node_kp = make_typed_prop("AnimGraphNode_KawaiiPhysics_BreastL", fcls_struct, 0x100, 0x40, st_kawaii);
        FakeUe54Memory::Put<void*>(cls_pabp, prof.ustruct_child_properties, p_node_kp);
        void* p_rd_tp = mem.MakeProp(prof, "InTeleportType", 0, 1, 0x80ULL);
        void* fn_reset_dyn = mem.MakeFunction(prof, cls_pabp, "ResetDynamics", p_rd_tp, 4);
        FakeUe54Memory::Put<void*>(cls_pabp, prof.ustruct_children, fn_reset_dyn);

        void* pp_inst = mem.MakeObject(prof, cls_pabp, nullptr, "SP_PABP_Inst", 0x200);
        reg_obj(pp_inst);
        // Write initial KawaiiPhysics values: RootBone="breast_l", Damping=0.10, WDL=0.80, WDR=0.80, Stiffness=0.05, Radius=3.0, LimitAngle=15.0
        FakeUe54Memory::Put<UeFName>(pp_inst, 0x100 + 0x00, fn_breast_l);
        FakeUe54Memory::Put<float>(pp_inst, 0x100 + 0x10 + 0x00, 0.10f);
        FakeUe54Memory::Put<float>(pp_inst, 0x100 + 0x10 + 0x04, 0.80f);
        FakeUe54Memory::Put<float>(pp_inst, 0x100 + 0x10 + 0x08, 0.80f);
        FakeUe54Memory::Put<float>(pp_inst, 0x100 + 0x10 + 0x0C, 0.05f);
        FakeUe54Memory::Put<float>(pp_inst, 0x100 + 0x10 + 0x10, 3.00f);
        FakeUe54Memory::Put<float>(pp_inst, 0x100 + 0x24, 15.0f);

        // Build a fake UE Blueprint-compiled PDA_ModConfig (with GUID-suffixed struct property names!)
        void* st_pda_state = mem.MakeObject(prof, nullptr, nullptr, "S_ModToggleState");
        void* p_st_hide = make_typed_prop("HideSlots_9_ABCD", fcls_array, 0x10, sizeof(UeTArray<int32_t>), nullptr);
        void* p_st_name = make_typed_prop("StateName_3_ABCD", fcls_str, 0x00, sizeof(UeFString), nullptr, p_st_hide);
        FakeUe54Memory::Put<void*>(st_pda_state, prof.ustruct_child_properties, p_st_name);

        void* p_st_inner = make_typed_prop("States", fcls_struct, 0, 0x20, st_pda_state);
        void* st_pda_grp = mem.MakeObject(prof, nullptr, nullptr, "S_ModToggleGroup");
        void* p_gr_states = make_typed_prop("States_11_EF01", fcls_array, 0x30, sizeof(UeTArray<uint8_t>), p_st_inner);
        void* p_gr_key = make_typed_prop("Hotkey_7_EF01", fcls_str, 0x20, sizeof(UeFString), nullptr, p_gr_states);
        void* p_gr_lbl = make_typed_prop("GroupName_5_EF01", fcls_str, 0x10, sizeof(UeFString), nullptr, p_gr_key);
        void* p_gr_id = make_typed_prop("GroupId_2_EF01", fcls_str, 0x00, sizeof(UeFString), nullptr, p_gr_lbl);
        FakeUe54Memory::Put<void*>(st_pda_grp, prof.ustruct_child_properties, p_gr_id);

        void* p_gr_inner = make_typed_prop("ToggleGroups", fcls_struct, 0, 0x40, st_pda_grp);
        void* cls_pda = mem.MakeObject(prof, cls_cls, nullptr, "PDA_ModConfig_C");
        void* p_pda_grps = make_typed_prop("ToggleGroups", fcls_array, 0x60, sizeof(UeTArray<uint8_t>), p_gr_inner);
        void* p_pda_mesh = make_typed_prop("TargetMeshPath", fcls_str, 0x50, sizeof(UeFString), nullptr, p_pda_grps);
        void* p_pda_dn = make_typed_prop("DisplayName", fcls_str, 0x40, sizeof(UeFString), nullptr, p_pda_mesh);
        void* p_pda_id = make_typed_prop("ModId", fcls_str, 0x30, sizeof(UeFString), nullptr, p_pda_dn);
        FakeUe54Memory::Put<void*>(cls_pda, prof.ustruct_child_properties, p_pda_id);

        void* pda_ashley = mem.MakeObject(prof, cls_pda, nullptr, "PDA_ModConfig_Ashley", 0x100);
        reg_obj(pda_ashley);
        OwnedUeFString s_pda_id("Ashley_Default_Toggle");
        OwnedUeFString s_pda_dn("Ashley Default");
        OwnedUeFString s_pda_mesh("/Game/ArtRes/CharRes/Hero/Ashley/SK_AshleyDefault");
        OwnedUeFString s_gr_id("coat");
        OwnedUeFString s_gr_lbl("Coat");
        OwnedUeFString s_gr_key("NumPad1");
        OwnedUeFString s_st0("Show");
        OwnedUeFString s_st1("Hide");
        int32_t hide_slots_arr[1] = {4};
        struct FakePdaStateMem { UeFString name; UeTArray<int32_t> hide; };
        FakePdaStateMem pda_states[2] = {
            {s_st0.View(), {nullptr, 0, 0}},
            {s_st1.View(), {hide_slots_arr, 1, 1}},
        };
        struct FakePdaGrpMem { UeFString gid; UeFString gname; UeFString key; UeTArray<uint8_t> states; };
        FakePdaGrpMem pda_grps[1] = {
            {s_gr_id.View(), s_gr_lbl.View(), s_gr_key.View(), {reinterpret_cast<uint8_t*>(pda_states), 2, 2}},
        };
        FakeUe54Memory::Put<UeFString>(pda_ashley, 0x30, s_pda_id.View());
        FakeUe54Memory::Put<UeFString>(pda_ashley, 0x40, s_pda_dn.View());
        FakeUe54Memory::Put<UeFString>(pda_ashley, 0x50, s_pda_mesh.View());
        FakeUe54Memory::Put<UeTArray<uint8_t>>(pda_ashley, 0x60, {reinterpret_cast<uint8_t*>(pda_grps), 1, 1});

        // Build CDO + 3 live unmanaged components sharing SK_FaessyDefault_C_Body01 (Player + NPC + Late Cutscene NPC!)
        static void* vt_sk[100]{};
        vt_sk[prof.vtable_process_event] = reinterpret_cast<void*>(&M2FakeProcessEvent);
        void* sk_cdo = mem.MakeObject(prof, cls_skinned, nullptr, "Default__SkinnedMeshComponent", 0x300);
        FakeUe54Memory::Put<void*>(sk_cdo, prof.uobj_vtable, vt_sk);
        reg_obj(sk_cdo);

        void* mid_obj = mem.MakeObject(prof, cls_mid, nullptr, "MID_Slot0");
        reg_obj(mid_obj);

        auto make_faessy_comp = [&](const std::string& nm) {
            void* c = mem.MakeObject(prof, cls_skinned, nullptr, nm, 0x300);
            FakeUe54Memory::Put<void*>(c, prof.uobj_vtable, vt_sk);
            FakeUe54Memory::Put<void*>(c, prof.skinned_mesh_asset, sk_faessy);
            reg_obj(c);
            return c;
        };
        void* comp_a = make_faessy_comp("FaessyPlayerComp");
        void* comp_b = make_faessy_comp("FaessyNpcNoPpabpComp");

        mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 128);

        // Configure live bridge with ZERO custom_find_name — forces REAL binary FNamePool reverse MakeFName!
        SpfUe54LiveBridge bridge;
        Ue54SymbolTable syms;
        syms.gnames = &mem.name_pool;
        syms.gobjects = gobj_array;
        syms.process_event = &M2FakeProcessEvent;
        bridge.Configure(prof, syms);

        M2PeCapture cap;
        cap.refl = &bridge.Reflection();
        cap.fake_mid = mid_obj;
        cap.fake_pp_inst = pp_inst;
        g_m2_cap = &cap;

        // 3a) Verify live GNames reverse MakeFName (without custom_find_name!)
        Check(bridge.Reflection().MakeFName("Wetness") == fn_wetness_expected &&
                  bridge.Reflection().MakeFName("skintint") == fn_tint_expected,
              "m2_live_gnames_reverse_make_fname_case_insensitive");

        // 3b) Verify SetMaterialScalarParam, SetMaterialVectorParam, and SetMaterialAsset (via GUObjectArray fallback!)
        const UeComponentHandle ch_a = reinterpret_cast<UeComponentHandle>(comp_a);
        bridge.SetMaterialScalarParam(ch_a, 0, "Wetness", 0.72f);
        Check(cap.last_scalar_name == "Wetness" && std::fabs(cap.last_scalar_val - 0.72f) < 1e-4f,
              "m2_live_material_scalar_param_uses_gnames_reverse_fname");
        bridge.SetMaterialVectorParam(ch_a, 0, "SkinTint", 1.0f, 0.85f, 0.80f, 1.0f);
        Check(cap.last_vec_name == "SkinTint" && std::fabs(cap.last_vec_val[1] - 0.85f) < 1e-4f &&
                  std::fabs(cap.last_vec_val[2] - 0.80f) < 1e-4f,
              "m2_live_material_vector_param_marshals_linear_color");
        bridge.SetMaterialAsset(ch_a, 1, "/Game/Mat/MI_WetSkin");
        Check(cap.last_set_mat_slot == 1 && cap.last_set_mat_ptr == mat_wet,
              "m2_live_material_asset_swap_resolves_via_gobjects");

        // 3c) Verify live native KawaiiPhysics FProperty reflection + Override + Restore + ResetDynamics!
        const UeNativePhysicsNodeHandle kp_h = bridge.FindExistingNativePhysicsNode(ch_a, "breast_l");
        Check(kp_h != 0, "m2_live_finds_existing_kawaii_physics_node_on_pp_inst");
        UeNativePhysicsSettings ns;
        ns.damping = 0.04f;
        ns.stiffness = 0.32f;
        ns.world_damping = 0.45f;
        ns.radius = 4.5f;
        ns.limit_angle = 28.0f;
        bridge.OverrideNativePhysicsSettings(ch_a, kp_h, ns);
        auto rd_f = [&](uint32_t off) {
            float v = 0.f;
            std::memcpy(&v, static_cast<const uint8_t*>(pp_inst) + off, sizeof(float));
            return v;
        };
        Check(std::fabs(rd_f(0x110) - 0.04f) < 1e-4f && std::fabs(rd_f(0x11C) - 0.32f) < 1e-4f &&
                  std::fabs(rd_f(0x124) - 28.0f) < 1e-4f,
              "m2_live_overrides_kawaii_physics_settings_in_memory");
        bridge.ResetNativePhysicsNode(kp_h);
        Check(cap.reset_dynamics_calls == 1, "m2_live_reset_native_physics_invokes_reset_dynamics");
        bridge.RestoreNativePhysicsNode(ch_a, kp_h);
        Check(std::fabs(rd_f(0x110) - 0.10f) < 1e-4f && std::fabs(rd_f(0x11C) - 0.05f) < 1e-4f &&
                  std::fabs(rd_f(0x124) - 15.0f) < 1e-4f,
              "m2_live_restores_original_kawaii_physics_settings");

        // 3d) Verify Material Editor on-demand all-meshes snapshot & pooled mesh revalidation!
        SpfUe54ClassVTableHooker hooker;
        SpfStateStore empty_store;
        SpfUeRuntime rt;
        rt.SetBackend(&bridge);
        ExprEvalContext env;

        Ue54DiscoveredCdos cdos;
        cdos.skinned_mesh_cdo = sk_cdo;
        hooker.InstallHooksForDiscoveredCdos(cdos, &bridge, nullptr);

        // Default mods_only=true returns empty when no SPF mod is loaded; manual all-meshes snapshot lists both live meshes!
        const auto all_live = hooker.CollectLiveMeshEntries(bridge, rt, false);
        Check(hooker.CollectLiveMeshEntries(bridge, rt, true).empty() && all_live.size() == 2,
              "material_list_defaults_to_mods_with_manual_all_fallback");

        const std::string faessy_path = all_live.empty() ? std::string{} : all_live[0].asset_path;
        void* other_mesh = mem.MakeObject(prof, nullptr, pkg_faessy, "SK_Other");
        reg_obj(other_mesh);
        FakeUe54Memory::Put<void*>(comp_b, prof.skinned_mesh_asset, other_mesh);
        Check(!faessy_path.empty() && hooker.IsLiveMeshInstance(bridge, ch_a, faessy_path) &&
              !hooker.IsLiveMeshInstance(bridge, reinterpret_cast<UeComponentHandle>(comp_b), faessy_path),
              "material_edit_refuses_pooled_mesh_before_discovery");
        hooker.UninstallAll();

        g_m2_cap = nullptr;
    }
}

void TestPurePakDiskScannerAndTextureMaterialObservers() {
    // 1) Core protocol: [ToggleGroup*] state.N.material / state.N.texture + [MaterialOverride*] texture.<Param>=
    {
        IniDocument doc;
        ModProgram prog;
        const char* ini_src =
            "[Mod]\nformat=1\nid=TexSwapChar\nname=TexSwap\n"
            "[TargetMesh]\nmeshes=/Game/Char/SK_TexChar\n"
            "[ToggleGroupTex]\nid=skin_tex\nlabel=皮肤贴图\ndefault=0\n"
            "state.0.label=默认\n"
            "state.0.texture=0:BaseMap=/Game/Tex/T_Default\n"
            "state.0.material=1:/Game/Mat/MI_Default\n"
            "state.1.label=变体\n"
            "state.1.texture=0:BaseMap=/Game/Tex/T_Alt\n"
            "state.1.material=1:/Game/Mat/MI_Alt\n"
            "[MaterialOverrideWet]\nslot=2\ntexture.WetMask=/Game/Tex/T_WetMask\n";
        Check(ParseIniText(ini_src, "texswap.ini", doc) && CompileModProgramFromIni(doc, ".", prog),
              "pak_tex_compile_toggle_and_override");

        SpfStateStore st;
        st.PublishGeneration({prog});
        ExprEvalContext env;
        SectionAppearanceState app0;
        Check(st.EvaluateAppearance("TexSwapChar", env, app0) &&
                  app0.mat_textures.size() == 2 &&
                  app0.mat_textures[0].slot_index == 0 && app0.mat_textures[0].param_name == "BaseMap" &&
                  app0.mat_textures[0].texture_ue_path == "/Game/Tex/T_Default" &&
                  app0.mat_textures[1].slot_index == 2 && app0.mat_textures[1].param_name == "WetMask" &&
                  app0.mat_assets.size() == 1 && app0.mat_assets[0].material_ue_path == "/Game/Mat/MI_Default",
              "pak_tex_eval_state0_textures_and_material");

        std::vector<RuntimeCommand> cmds;
        st.CycleToggleGroup("TexSwapChar", 0, EventSource::Panel, env, cmds);
        SectionAppearanceState app1;
        Check(st.EvaluateAppearance("TexSwapChar", env, app1) &&
                  app1.mat_textures[0].texture_ue_path == "/Game/Tex/T_Alt" &&
                  app1.mat_assets[0].material_ue_path == "/Game/Mat/MI_Alt",
              "pak_tex_cycle_updates_texture_and_material");
    }

    // 2) Direct Disk UE 5.4 IoStore (.utoc/.ucas) + Zen Package NameMap Parser (self-contained portable fixture!)
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            const size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
        };
        auto push_u64 = [](std::vector<uint8_t>& b, uint64_t v) {
            const size_t o = b.size(); b.resize(o + 8); std::memcpy(b.data() + o, &v, 8);
        };
        auto push_u16be = [](std::vector<uint8_t>& b, uint16_t v) {
            b.push_back(static_cast<uint8_t>(v >> 8)); b.push_back(static_cast<uint8_t>(v & 0xFFu));
        };
        auto push_fstr = [&](std::vector<uint8_t>& b, const std::string& s) {
            push_u32(b, static_cast<uint32_t>(s.size() + 1));
            b.insert(b.end(), s.begin(), s.end());
            b.push_back(0);
        };

        // Build minimal Zen Package for WBP_TexPanel.uasset with NameMap containing SetTextureParameterValue!
        std::vector<uint8_t> zen_wbp;
        {
            const std::vector<std::string> names = {"None", "WBP_TexPanel", "SetTextureParameterValue", "SetMaterial"};
            std::vector<uint8_t> body;
            push_u32(body, static_cast<uint32_t>(names.size()));
            uint32_t str_bytes = 0;
            for (const auto& n : names) str_bytes += static_cast<uint32_t>(n.size());
            push_u32(body, str_bytes);
            push_u64(body, 0xC1640000ULL);
            for (size_t i = 0; i < names.size(); ++i) push_u64(body, static_cast<uint64_t>(i + 1));
            for (const auto& n : names) push_u16be(body, static_cast<uint16_t>(n.size()));
            for (const auto& n : names) body.insert(body.end(), n.begin(), n.end());

            const uint32_t hdr_sz = 52u + static_cast<uint32_t>(body.size());
            push_u32(zen_wbp, 0); // bHasVersioningInfo=0
            push_u32(zen_wbp, hdr_sz);
            push_u64(zen_wbp, 1); // PackageName
            push_u32(zen_wbp, 0);
            push_u32(zen_wbp, hdr_sz);
            for (int i = 0; i < 7; ++i) push_u32(zen_wbp, 0);
            zen_wbp.insert(zen_wbp.end(), body.begin(), body.end());
            zen_wbp.resize(zen_wbp.size() + 16, 0);
        }

        // Build minimal IoStore v7 .utoc + .ucas holding SK_DemoBody.uasset, WBP_TexPanel.uasset, T_DemoAlt.uasset
        const std::filesystem::path tmp_dir = std::filesystem::path("bin") / "test_iostore_fixture";
        std::error_code ec;
        std::filesystem::create_directories(tmp_dir, ec);
        const std::filesystem::path ucas_p = tmp_dir / "Demo_P.ucas";
        const std::filesystem::path utoc_p = tmp_dir / "Demo_P.utoc";
        {
            std::ofstream uofs(ucas_p, std::ios::binary);
            uofs.write(reinterpret_cast<const char*>(zen_wbp.data()), static_cast<std::streamsize>(zen_wbp.size()));
        }

        // DirectoryIndex: mount "../../../SilverPalace/Content/", 1 root dir with 3 files
        std::vector<uint8_t> dir_idx;
        push_fstr(dir_idx, "../../../SilverPalace/Content/");
        push_u32(dir_idx, 1); // 1 dir entry (root)
        push_u32(dir_idx, 0xFFFFFFFFu); // name
        push_u32(dir_idx, 0xFFFFFFFFu); // first_child
        push_u32(dir_idx, 0xFFFFFFFFu); // next_sibling
        push_u32(dir_idx, 0);           // first_file
        push_u32(dir_idx, 3); // 3 files
        // File 0: SK_DemoBody.uasset (chunk 1), next=1
        push_u32(dir_idx, 0); push_u32(dir_idx, 1); push_u32(dir_idx, 1);
        // File 1: WBP_TexPanel.uasset (chunk 0 -> zen_wbp!), next=2
        push_u32(dir_idx, 1); push_u32(dir_idx, 2); push_u32(dir_idx, 0);
        // File 2: T_DemoAlt.uasset (chunk 2), next=NONE
        push_u32(dir_idx, 2); push_u32(dir_idx, 0xFFFFFFFFu); push_u32(dir_idx, 2);
        push_u32(dir_idx, 3); // 3 strings
        push_fstr(dir_idx, "SK_DemoBody.uasset");
        push_fstr(dir_idx, "WBP_TexPanel.uasset");
        push_fstr(dir_idx, "T_DemoAlt.uasset");

        std::vector<uint8_t> toc(144, 0);
        static constexpr char kMagic[16] = {'-', '=', '=', '-', '-', '=', '=', '-', '-', '=', '=', '-', '-', '=', '=', '-'};
        std::memcpy(toc.data(), kMagic, 16);
        toc[16] = 7; // v7
        auto put32 = [&](size_t off, uint32_t v) { std::memcpy(toc.data() + off, &v, 4); };
        put32(20, 144); // hdr_sz
        put32(24, 3);   // entry_cnt
        put32(28, 1);   // blk_cnt
        put32(32, 12);  // blk_sz
        put32(36, 0);   // comp_cnt
        put32(40, 32);  // comp_len
        put32(44, 65536); // comp_blk_sz
        put32(48, static_cast<uint32_t>(dir_idx.size())); // dir_sz
        toc[80] = 0x01; // indexed, unencrypted

        // 3 FIoChunkId (36 bytes) + 3 FIoOffsetAndLength (30 bytes: chunk 0 = (0, zen_wbp.size()))
        toc.resize(toc.size() + 36, 0);
        auto push_offlen = [&](uint64_t co, uint64_t cl) {
            for (int k = 4; k >= 0; --k) toc.push_back(static_cast<uint8_t>((co >> (k * 8)) & 0xFFu));
            for (int k = 4; k >= 0; --k) toc.push_back(static_cast<uint8_t>((cl >> (k * 8)) & 0xFFu));
        };
        push_offlen(0, zen_wbp.size());
        push_offlen(0, 0);
        push_offlen(0, 0);

        // 1 CompBlock (12 bytes): offset=0, csz=zen_wbp.size(), usz=zen_wbp.size(), method=0
        const uint32_t bsz = static_cast<uint32_t>(zen_wbp.size());
        uint8_t cb[12]{};
        cb[5] = static_cast<uint8_t>(bsz & 0xFFu);
        cb[6] = static_cast<uint8_t>((bsz >> 8) & 0xFFu);
        cb[7] = static_cast<uint8_t>((bsz >> 16) & 0xFFu);
        cb[8] = cb[5]; cb[9] = cb[6]; cb[10] = cb[7]; cb[11] = 0;
        toc.insert(toc.end(), cb, cb + 12);
        toc.insert(toc.end(), dir_idx.begin(), dir_idx.end());

        {
            std::ofstream tofs(utoc_p, std::ios::binary);
            tofs.write(reinterpret_cast<const char*>(toc.data()), static_cast<std::streamsize>(toc.size()));
        }

        DiscoveredPakArchiveInfo info;
        Check(InspectIoStoreUtocArchive(utoc_p.u8string(), tmp_dir.u8string(), "test_iostore_fixture", info),
              "iostore_scanner_parses_portable_utoc_fixture");
        Check(info.skeletal_mesh_paths.size() == 1 && info.skeletal_mesh_paths[0] == "/Game/SK_DemoBody" &&
                  info.wbp_class_paths.size() == 1 && info.wbp_class_paths[0] == "/Game/WBP_TexPanel.WBP_TexPanel_C" &&
                  info.texture_asset_paths.size() == 1 && info.texture_asset_paths[0] == "/Game/T_DemoAlt",
              "iostore_scanner_extracts_sk_wbp_and_textures");
        bool saw_tex_mech = false, saw_mat_mech = false;
        for (const auto& m : info.detected_mechanisms) {
            if (m == "贴图切换") saw_tex_mech = true;
            if (m == "材质替换") saw_mat_mech = true;
        }
        Check(saw_tex_mech && saw_mat_mech, "iostore_scanner_detects_texture_and_material_mechanisms_from_zen_namemap");
        std::filesystem::remove_all(tmp_dir, ec);
    }
}

struct PhaseAPeState {
    Ue54ReflectionReader* refl = nullptr;
    void* owner_actor = nullptr;
    void* spawned_sk_child = nullptr;
    void* spawned_ng_child = nullptr;
    void* assigned_mesh = nullptr;
    void* assigned_ns = nullptr;
    std::string attached_bone;
    bool leader_pose_called = false;
    bool play_anim_called = false;
    float last_play_rate = 1.0f;
    bool niagara_activated = false;
    double rel_loc[3] = {0, 0, 0};
};

PhaseAPeState* g_pa_state = nullptr;

void __fastcall PhaseAFakeProcessEvent(void* /*obj*/, void* ufunc, void* params) {
    if (!g_pa_state || !g_pa_state->refl || !ufunc) return;
    const std::string fn = g_pa_state->refl->GetObjectName(ufunc);
    const auto plist = g_pa_state->refl->EnumerateFunctionParams(ufunc);
    if (EqualsIgnoreCase(fn, "GetOwner") && params) {
        for (const auto& p : plist) if (p.is_return_param) Ue54ReflectionReader::WritePtrParam(params, p, g_pa_state->owner_actor);
    } else if (EqualsIgnoreCase(fn, "AddComponentByClass") && params) {
        void* cls = nullptr;
        for (const auto& p : plist) if (EqualsIgnoreCase(p.name, "Class")) cls = Ue54ReflectionReader::ReadPtrParam(params, p);
        const std::string cname = cls ? g_pa_state->refl->GetObjectName(cls) : std::string{};
        void* ret = (cname.find("Niagara") != std::string::npos) ? g_pa_state->spawned_ng_child : g_pa_state->spawned_sk_child;
        for (const auto& p : plist) if (p.is_return_param) Ue54ReflectionReader::WritePtrParam(params, p, ret);
    } else if (EqualsIgnoreCase(fn, "SetSkeletalMeshAsset") && params) {
        for (const auto& p : plist) if (EqualsIgnoreCase(p.name, "NewMesh")) g_pa_state->assigned_mesh = Ue54ReflectionReader::ReadPtrParam(params, p);
    } else if (EqualsIgnoreCase(fn, "K2_AttachToComponent") && params) {
        for (const auto& p : plist) if (EqualsIgnoreCase(p.name, "SocketName")) g_pa_state->attached_bone = Ue54ReflectionReader::ReadStringOrNameParam(params, p, *g_pa_state->refl);
    } else if (EqualsIgnoreCase(fn, "K2_SetRelativeLocation") && params) {
        for (const auto& p : plist) if (EqualsIgnoreCase(p.name, "NewLocation") && p.element_size >= 24)
            std::memcpy(g_pa_state->rel_loc, static_cast<const uint8_t*>(params) + p.offset, 24);
    } else if (EqualsIgnoreCase(fn, "SetLeaderPoseComponent")) {
        g_pa_state->leader_pose_called = true;
    } else if (EqualsIgnoreCase(fn, "PlayAnimation")) {
        g_pa_state->play_anim_called = true;
    } else if (EqualsIgnoreCase(fn, "SetPlayRate") && params) {
        for (const auto& p : plist) if (EqualsIgnoreCase(p.name, "Rate"))
            g_pa_state->last_play_rate = static_cast<float>(Ue54ReflectionReader::ReadFloatOrDoubleParam(params, p));
    } else if (EqualsIgnoreCase(fn, "SetAsset") && params) {
        for (const auto& p : plist) if (EqualsIgnoreCase(p.name, "InAsset")) g_pa_state->assigned_ns = Ue54ReflectionReader::ReadPtrParam(params, p);
    } else if (EqualsIgnoreCase(fn, "Activate")) {
        g_pa_state->niagara_activated = true;
    } else if (EqualsIgnoreCase(fn, "GetSocketLocation") && params) {
        // Return bone world position (100, 200, 300) as UE 5.4 LWC double[3]
        const double loc[3] = {100.0, 200.0, 300.0};
        for (const auto& p : plist) if (p.is_return_param && p.element_size >= 24)
            std::memcpy(static_cast<uint8_t*>(params) + p.offset, loc, 24);
    } else if (EqualsIgnoreCase(fn, "ProjectWorldLocationToScreen") && params) {
        double wl[3]{};
        for (const auto& p : plist) if (EqualsIgnoreCase(p.name, "WorldLocation") && p.element_size >= 24)
            std::memcpy(wl, static_cast<const uint8_t*>(params) + p.offset, 24);
        // Simple orthographic camera: 5 px per cm around (100,204,300) -> screen (500, 400)
        const double sx = 500.0 + (wl[0] - 100.0) * 5.0;
        const double sy = 400.0 - (wl[2] - 300.0) * 5.0;
        const double sp[2] = {sx, sy};
        for (const auto& p : plist) {
            if (EqualsIgnoreCase(p.name, "ScreenLocation") && p.element_size >= 16)
                std::memcpy(static_cast<uint8_t*>(params) + p.offset, sp, 16);
            else if (p.is_return_param)
                Ue54ReflectionReader::WriteBoolParam(params, p, true);
        }
    }
}

void TestPhaseAMiminoSectionsCurveAnimsAttachAnd3dInteract() {
    // 1) Compile & test examples/Mimino_Showcase/mod.ini:
    //    multi-condition [Section*], parallel variable-speed curve [Animation*], [Attach*] speed_variable, [Interact*] + [Spring*]
    {
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniFile("examples/Mimino_Showcase/mod.ini", doc) &&
                  CompileModProgramFromIni(doc, "examples/Mimino_Showcase", prog),
              "phaseA_compile_mimino_showcase");
        Check(prog.section_rules.size() == 3 && prog.animations.size() == 3 &&
                  prog.animations[0].HasCurveTracks() && prog.animations[1].HasCurveTracks() &&
                  prog.attachments.size() == 3 && prog.interacts.size() == 1 && prog.springs.size() == 1 &&
                  prog.anim_vars.size() == 2,
              "phaseA_mimino_showcase_all_blocks_compiled");

        SpfStateStore store;
        store.PublishGeneration({prog});
        ExprEvalContext env;
        SectionAppearanceState app0;
        store.EvaluateAppearance("Mimino_Showcase", env, app0);
        // Initially switch_anim=0, stockings=0 -> sections 0,1 visible; 2 hidden; 3 hidden
        Check(app0.section_visible[0] && app0.section_visible[1] &&
                  !app0.section_visible[2] && !app0.section_visible[3] &&
                  !app0.attachment_visible["SpinPropL"] &&
                  std::fabs(app0.attachment_speed["SpinPropL"] - 0.8) < 1e-4,
              "phaseA_section_multi_cond_initial_state");

        // Enable $switch_anim = 1 -> section 0,1 hide, section 2 shows, attachment becomes visible, curve anims start!
        std::vector<RuntimeCommand> cmds;
        const int sw_anim = prog.FindVar("$switch_anim");
        const int sw_stock = prog.FindVar("$stockings");
        const int spd_var = prog.FindVar("$anim_speed");
        Check(store.SetParameterValue("Mimino_Showcase", sw_anim, 1.0, EventSource::Panel, env, cmds),
              "phaseA_enable_switch_anim");
        SectionAppearanceState app1;
        store.EvaluateAppearance("Mimino_Showcase", env, app1);
        Check(!app1.section_visible[0] && !app1.section_visible[1] && app1.section_visible[2] &&
                  app1.attachment_visible["SpinPropL"],
              "phaseA_section_multi_cond_after_switch_anim");

        // Step parallel curve animations at 2x speed ($anim_speed = 2.0):
        // At dt=0.46875s * 2.0 = 0.9375s -> u = 0.9375 / 1.875 = 0.5 -> ToyLoop key=1.0, LightL pulse=1.0!
        store.SetParameterValue("Mimino_Showcase", spd_var, 2.0, EventSource::Panel, env, cmds);
        cmds.clear();
        store.StepCurveAnimations(0.46875, env, cmds);
        SectionAppearanceState app_curve;
        store.EvaluateAppearance("Mimino_Showcase", env, app_curve);
        Check(!cmds.empty() &&
                  std::fabs(app_curve.morph_values["Toy_Suction"] - 1.0) < 1e-3 &&
                  std::fabs(app_curve.morph_values["Light_Pulse_L"] - 1.0) < 1e-3,
              "phaseA_parallel_curve_anims_step_with_speed_variable");

        // Turn off $switch_anim = 0 -> curve animation gate closes and restores user's base morph value (0.0)!
        store.SetParameterValue("Mimino_Showcase", sw_anim, 0.0, EventSource::Panel, env, cmds);
        store.StepCurveAnimations(0.016, env, cmds);
        SectionAppearanceState app_off;
        store.EvaluateAppearance("Mimino_Showcase", env, app_off);
        Check(std::fabs(app_off.morph_values["Toy_Suction"] - 0.0) < 1e-3,
              "phaseA_curve_anim_when_gate_restores_base_morph");

        // Switch stockings = 1 -> section 0,1,2 all hidden, section 3 visible!
        store.SetParameterValue("Mimino_Showcase", sw_stock, 1.0, EventSource::Panel, env, cmds);
        SectionAppearanceState app_st;
        store.EvaluateAppearance("Mimino_Showcase", env, app_st);
        Check(!app_st.section_visible[0] && !app_st.section_visible[2] && app_st.section_visible[3],
              "phaseA_section_compound_and_boolean_stockings");
    }

    // 2) Live UE 5.4 reflected SpawnAndAttachMesh + SetAttachmentPlayRate + SpawnAndAttachNiagara + ProjectBoneToScreen
    //    + SpfUeRuntime::TickPointerInteracts (hover capture -> press rule -> drag spring/morph/material -> release rebound!)
    {
        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        prof.ffield_next = 0x18;
        prof.ffield_name = 0x20;
        prof.fprop_element_size = 0x34;
        prof.fprop_flags = 0x38;
        prof.fprop_offset_internal = 0x44;
        prof.skinned_mesh_asset = 0x268;

        FakeUe54Memory mem;
        void* gobj_array = mem.AllocBlob(0x40);
        void* chunk0 = mem.AllocBlob(128 * prof.fuobject_item_size);
        void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
        chunk_table[0] = chunk0;
        FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunk_table);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements - 4, static_cast<int32_t>(prof.gobjects_chunk_size));
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, 0);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements + 4, 1);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements + 8, 1);

        int32_t next_idx = 0;
        auto reg_obj = [&](void* o) {
            const int32_t idx = next_idx++;
            FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
            uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
            FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
            FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
            FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 400 + idx);
            FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, next_idx);
        };

        mem.AllocName("spine_03");
        mem.AllocName("breast_l");
        mem.AllocName("Chest_Squeeze_L");
        mem.AllocName("BlushAmount");

        void* pkg_prop = mem.MakeObject(prof, nullptr, nullptr, "/Game/ModAssets/Props/SK_SpinProp_L");
        void* pkg_anim = mem.MakeObject(prof, nullptr, nullptr, "/Game/ModAssets/Props/A_SpinLoop");
        void* pkg_ns = mem.MakeObject(prof, nullptr, nullptr, "/Game/ModAssets/VFX/NS_Sparkle");
        void* cls_cls = mem.MakeObject(prof, nullptr, nullptr, "Class");
        void* cls_actor = mem.MakeObject(prof, cls_cls, nullptr, "Actor");
        void* cls_sk = mem.MakeObject(prof, cls_cls, nullptr, "SkeletalMeshComponent");
        void* cls_nc = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraComponent");
        void* cls_pc = mem.MakeObject(prof, cls_cls, nullptr, "SPPlayerController");
        void* mesh_prop = mem.MakeObject(prof, nullptr, pkg_prop, "SK_SpinProp_L");
        void* anim_prop = mem.MakeObject(prof, nullptr, pkg_anim, "A_SpinLoop");
        void* ns_asset = mem.MakeObject(prof, nullptr, pkg_ns, "NS_Sparkle");
        void* actor_obj = mem.MakeObject(prof, cls_actor, nullptr, "HeroActor");
        void* parent_comp = mem.MakeObject(prof, cls_sk, actor_obj, "ParentMeshComp");
        void* child_sk = mem.MakeObject(prof, cls_sk, actor_obj, "ChildPropComp");
        void* child_ng = mem.MakeObject(prof, cls_nc, actor_obj, "ChildNiagaraComp");
        void* pc_obj = mem.MakeObject(prof, cls_pc, nullptr, "SPPlayerController_0");
        for (void* o : {cls_cls, cls_actor, cls_sk, cls_nc, cls_pc, mesh_prop, anim_prop, ns_asset,
                        actor_obj, parent_comp, child_sk, child_ng, pc_obj}) {
            reg_obj(o);
        }

        // Attach Actor::AddComponentByClass
        void* p_ac_ret = mem.MakeProp(prof, "ReturnValue", 112, 8, 0x480ULL);
        void* p_ac_tr = mem.MakeProp(prof, "RelativeTransform", 16, 96, 0x80ULL, p_ac_ret);
        void* p_ac_cls = mem.MakeProp(prof, "Class", 0, 8, 0x80ULL, p_ac_tr);
        void* fn_add_comp = mem.MakeFunction(prof, cls_actor, "AddComponentByClass", p_ac_cls, 128);
        FakeUe54Memory::Put<void*>(cls_actor, prof.ustruct_children, fn_add_comp);

        // Attach SkeletalMeshComponent UFunctions
        void* p_go_ret = mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL);
        void* fn_get_owner = mem.MakeFunction(prof, cls_sk, "GetOwner", p_go_ret, 8);
        void* p_ssm_m = mem.MakeProp(prof, "NewMesh", 0, 8, 0x80ULL);
        void* fn_ssm = mem.MakeFunction(prof, cls_sk, "SetSkeletalMeshAsset", p_ssm_m, 8, fn_get_owner);
        void* p_att_sock = mem.MakeProp(prof, "SocketName", 8, 8, 0x80ULL);
        void* p_att_par = mem.MakeProp(prof, "Parent", 0, 8, 0x80ULL, p_att_sock);
        void* fn_att = mem.MakeFunction(prof, cls_sk, "K2_AttachToComponent", p_att_par, 24, fn_ssm);
        void* p_rloc = mem.MakeProp(prof, "NewLocation", 0, 24, 0x80ULL);
        void* fn_rloc = mem.MakeFunction(prof, cls_sk, "K2_SetRelativeLocation", p_rloc, 24, fn_att);
        void* p_lp = mem.MakeProp(prof, "NewLeaderBoneComponent", 0, 8, 0x80ULL);
        void* fn_lp = mem.MakeFunction(prof, cls_sk, "SetLeaderPoseComponent", p_lp, 16, fn_rloc);
        void* p_pa = mem.MakeProp(prof, "NewAnimToPlay", 0, 8, 0x80ULL);
        void* fn_pa = mem.MakeFunction(prof, cls_sk, "PlayAnimation", p_pa, 16, fn_lp);
        void* p_pr = mem.MakeProp(prof, "Rate", 0, 4, 0x80ULL);
        void* fn_pr = mem.MakeFunction(prof, cls_sk, "SetPlayRate", p_pr, 8, fn_pa);
        void* p_gsl_ret = mem.MakeProp(prof, "ReturnValue", 8, 24, 0x480ULL);
        void* p_gsl_nm = mem.MakeProp(prof, "InSocketName", 0, 8, 0x80ULL, p_gsl_ret);
        void* fn_gsl = mem.MakeFunction(prof, cls_sk, "GetSocketLocation", p_gsl_nm, 32, fn_pr);
        FakeUe54Memory::Put<void*>(cls_sk, prof.ustruct_children, fn_gsl);

        // Attach NiagaraComponent UFunctions
        void* p_ns_in = mem.MakeProp(prof, "InAsset", 0, 8, 0x80ULL);
        void* fn_ns_set = mem.MakeFunction(prof, cls_nc, "SetAsset", p_ns_in, 16);
        void* p_ns_act = mem.MakeProp(prof, "bReset", 0, 1, 0x80ULL);
        void* fn_ns_act = mem.MakeFunction(prof, cls_nc, "Activate", p_ns_act, 8, fn_ns_set);
        FakeUe54Memory::Put<void*>(cls_nc, prof.ustruct_children, fn_ns_act);

        // Attach PlayerController::ProjectWorldLocationToScreen (LWC double FVector + FVector2D!)
        void* p_pw_ret = mem.MakeProp(prof, "ReturnValue", 48, 1, 0x480ULL);
        void* p_pw_scr = mem.MakeProp(prof, "ScreenLocation", 24, 16, 0x180ULL, p_pw_ret);
        void* p_pw_wld = mem.MakeProp(prof, "WorldLocation", 0, 24, 0x80ULL, p_pw_scr);
        void* fn_proj = mem.MakeFunction(prof, cls_pc, "ProjectWorldLocationToScreen", p_pw_wld, 56);
        FakeUe54Memory::Put<void*>(cls_pc, prof.ustruct_children, fn_proj);

        mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 128);

        SpfUe54LiveBridge bridge;
        Ue54SymbolTable syms;
        syms.gnames = &mem.name_pool;
        syms.gobjects = gobj_array;
        syms.process_event = &PhaseAFakeProcessEvent;
        bridge.Configure(prof, syms);

        PhaseAPeState st_pe;
        st_pe.refl = &bridge.Reflection();
        st_pe.owner_actor = actor_obj;
        st_pe.spawned_sk_child = child_sk;
        st_pe.spawned_ng_child = child_ng;
        g_pa_state = &st_pe;

        const UeComponentHandle parent_h = reinterpret_cast<UeComponentHandle>(parent_comp);
        const std::array<float, 9> off = {0.f, 12.f, 5.f, 0.f, 0.f, 0.f, 1.f, 1.f, 1.f};
        const UeComponentHandle spawned_sk = bridge.SpawnAndAttachMesh(
            parent_h, "/Game/ModAssets/Props/SK_SpinProp_L", "spine_03", true, off,
            "/Game/ModAssets/Props/A_SpinLoop", "");
        bridge.SetAttachmentPlayRate(spawned_sk, 1.75f);
        Check(spawned_sk == reinterpret_cast<UeComponentHandle>(child_sk) &&
                  st_pe.assigned_mesh == mesh_prop &&
                  st_pe.attached_bone == "spine_03" &&
                  std::fabs(st_pe.rel_loc[1] - 12.0) < 1e-4 &&
                  st_pe.leader_pose_called && st_pe.play_anim_called &&
                  std::fabs(st_pe.last_play_rate - 1.75f) < 1e-4f,
              "phaseA_live_spawn_and_attach_mesh_with_play_rate");

        const UeComponentHandle spawned_ng = bridge.SpawnAndAttachNiagara(
            parent_h, "/Game/ModAssets/VFX/NS_Sparkle", "spine_03", off);
        Check(spawned_ng == reinterpret_cast<UeComponentHandle>(child_ng) &&
                  st_pe.assigned_ns == ns_asset && st_pe.niagara_activated,
              "phaseA_live_spawn_and_attach_niagara");

        // Test live ProjectBoneToScreen (LWC 24B FVector + 16B FVector2D + perspective px_per_cm!)
        BoneScreenProjection proj;
        Check(bridge.ProjectBoneToScreen(parent_h, "breast_l", {0.f, 4.f, 0.f}, proj) &&
                  proj.valid && std::fabs(proj.screen_x - 500.0f) < 1e-3f &&
                  std::fabs(proj.screen_y - 400.0f) < 1e-3f &&
                  std::fabs(proj.pixels_per_cm - 5.0f) < 1e-3f,
              "phaseA_live_project_bone_to_screen_lwc");

        // Test full SpfUeRuntime::TickPointerInteracts with Mimino_Showcase!
        IniDocument doc;
        ModProgram prog;
        ParseIniFile("examples/Mimino_Showcase/mod.ini", doc);
        CompileModProgramFromIni(doc, "examples/Mimino_Showcase", prog);
        SpfStateStore store;
        store.PublishGeneration({prog});

        SpfUeRuntime rt;
        rt.SetBackend(&bridge);
        ExprEvalContext env;
        Check(rt.OnComponentMeshBound(
                  parent_h, "/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01",
                  "SK_AlfDefault_C_Body01", EntitySource::World, false, false, store, env),
              "phaseA_bind_mimino_component");

        // Frame 1: Hover over breast_l (screen 500, 400) with cursor visible -> returns LMB capture mask (1)!
        MouseInputSnapshot ms;
        ms.x = 505.0; ms.y = 402.0; ms.cursor_visible = true; ms.over_viewport = true; ms.lmb = false;
        env.mouse = &ms;
        std::vector<RuntimeCommand> icmds;
        const uint8_t cap_hover = rt.TickPointerInteracts(ms, true, store, env, icmds);
        Check(cap_hover == 1u && store.FindState("Mimino_Showcase")->interact_states[0].hovered,
              "phaseA_3d_interact_hover_returns_lmb_capture_mask");

        // Frame 2: Press LMB -> fires RuleOnChestPress ($happy = 1)!
        ms.lmb = true;
        rt.TickPointerInteracts(ms, true, store, env, icmds);
        const int happy_idx = prog.FindVar("$happy");
        Check(store.FindState("Mimino_Showcase")->interact_states[0].dragging &&
                  std::fabs(store.FindState("Mimino_Showcase")->effective[static_cast<size_t>(happy_idx)] - 1.0) < 1e-4,
              "phaseA_3d_interact_press_fires_rule_and_begins_drag");

        // Frame 3+: Drag +25px right (= +5 cm) and step springs -> ratio > 0, stroke > 0, Chest_Squeeze_L morph > 0, $blush > 0!
        ms.x = 530.0;
        for (int f = 0; f < 15; ++f) {
            rt.TickPointerInteracts(ms, true, store, env, icmds);
            store.StepSpringsAndInteracts(0.016, env, &icmds);
        }
        SectionAppearanceState app_drag;
        store.EvaluateAppearance("Mimino_Showcase", env, app_drag);
        const auto& ist_drag = store.FindState("Mimino_Showcase")->interact_states[0];
        Check(ist_drag.ratio > 0.35f && ist_drag.stroke > 3.0f &&
                  app_drag.morph_values["Chest_Squeeze_L"] > 0.3 &&
                  !app_drag.mat_scalars.empty() && app_drag.mat_scalars[0].param_name == "BlushAmount" &&
                  app_drag.mat_scalars[0].value > 0.05,
              "phaseA_3d_drag_drives_morph_spring_and_material_blush");

        // Release LMB -> drag ends, capture mask clears, spring smoothly rebounds back toward 0!
        ms.lmb = false;
        rt.TickPointerInteracts(ms, true, store, env, icmds);
        Check(!store.FindState("Mimino_Showcase")->interact_states[0].dragging,
              "phaseA_3d_interact_release_clears_drag");
        // Move cursor away and step rebound
        ms.x = 50.0; ms.y = 50.0;
        const uint8_t cap_away = rt.TickPointerInteracts(ms, true, store, env, icmds);
        for (int f = 0; f < 60; ++f) store.StepSpringsAndInteracts(0.016, env, &icmds);
        Check(cap_away == 0u && store.FindState("Mimino_Showcase")->interact_states[0].ratio < 0.05f,
              "phaseA_3d_interact_spring_rebounds_cleanly_to_zero");

        g_pa_state = nullptr;
    }
}

struct PhaseBPeState {
    const Ue54ReflectionReader* refl = nullptr;
    void* owner_actor = nullptr;
    void* spawned_sm_child = nullptr;
    void* spawned_ng_child = nullptr;
    void* main_anim_inst = nullptr;
    void* pp_anim_inst = nullptr;
    void* dyn_montage_obj = nullptr;

    void* assigned_sm = nullptr;
    std::string sm_attached_bone;
    std::string last_ng_float_name;
    float last_ng_float_val = 0.0f;
    std::string last_ng_vec_name;
    double last_ng_vec[3]{};
    std::string last_ng_color_name;
    float last_ng_color[4]{};

    bool single_node_play_called = false;
    bool montage_play_called = false;
    bool dyn_montage_called = false;
    std::string dyn_slot_name;
    float dyn_play_rate = 0.0f;
    int dyn_loop_count = 0;
    bool montage_stop_called = false;
    void* montage_stopped_ptr = nullptr;
    float montage_stop_blend = 0.0f;

    void* override_ppabp_cls = reinterpret_cast<void*>(0x1);
    int override_ppabp_calls = 0;
    bool disable_ppabp_state = true;
    int set_disable_ppabp_calls = 0;
};

PhaseBPeState* g_pb_state = nullptr;

void __fastcall PhaseBFakeProcessEvent(void* uobj, void* ufunc, void* params) {
    if (!g_pb_state || !g_pb_state->refl || !ufunc) return;
    const std::string fn = g_pb_state->refl->GetObjectName(ufunc);
    const auto ps = g_pb_state->refl->EnumerateFunctionParams(ufunc);
    auto write_ret_ptr = [&](void* ptr) {
        for (const auto& p : ps) {
            if (p.is_return_param) { Ue54ReflectionReader::WritePtrParam(params, p, ptr); break; }
        }
    };
    if (fn == "GetOwner") {
        write_ret_ptr(g_pb_state->owner_actor);
    } else if (fn == "AddComponentByClass") {
        void* cls = nullptr;
        for (const auto& p : ps) {
            if (p.name == "Class") cls = Ue54ReflectionReader::ReadPtrParam(params, p);
        }
        const std::string cname = cls ? g_pb_state->refl->GetObjectName(cls) : std::string{};
        write_ret_ptr(cname.find("Niagara") != std::string::npos
                          ? g_pb_state->spawned_ng_child
                          : g_pb_state->spawned_sm_child);
    } else if (fn == "SetStaticMesh") {
        for (const auto& p : ps) {
            if (p.name == "NewMesh") g_pb_state->assigned_sm = Ue54ReflectionReader::ReadPtrParam(params, p);
        }
    } else if (fn == "K2_AttachToComponent") {
        for (const auto& p : ps) {
            if (p.name == "SocketName") {
                UeFName sn{};
                std::memcpy(&sn, static_cast<const uint8_t*>(params) + p.offset, sizeof(UeFName));
                g_pb_state->sm_attached_bone = g_pb_state->refl->ResolveFName(sn);
            }
        }
    } else if (fn == "SetVariableFloat") {
        for (const auto& p : ps) {
            if (p.name == "InVariableName") g_pb_state->last_ng_float_name = Ue54ReflectionReader::ReadStringOrNameParam(params, p, *g_pb_state->refl);
            else if (p.name == "InValue") g_pb_state->last_ng_float_val = static_cast<float>(Ue54ReflectionReader::ReadFloatOrDoubleParam(params, p));
        }
    } else if (fn == "SetVariableVec3") {
        for (const auto& p : ps) {
            if (p.name == "InVariableName") g_pb_state->last_ng_vec_name = Ue54ReflectionReader::ReadStringOrNameParam(params, p, *g_pb_state->refl);
            else if (p.name == "InValue" && p.element_size >= 24) {
                std::memcpy(g_pb_state->last_ng_vec, static_cast<const uint8_t*>(params) + p.offset, 24);
            }
        }
    } else if (fn == "SetVariableLinearColor") {
        for (const auto& p : ps) {
            if (p.name == "InVariableName") g_pb_state->last_ng_color_name = Ue54ReflectionReader::ReadStringOrNameParam(params, p, *g_pb_state->refl);
            else if (p.name == "InValue" && p.element_size >= 16) {
                std::memcpy(g_pb_state->last_ng_color, static_cast<const uint8_t*>(params) + p.offset, 16);
            }
        }
    } else if (fn == "GetAnimInstance") {
        write_ret_ptr(g_pb_state->main_anim_inst);
    } else if (fn == "GetPostProcessInstance") {
        write_ret_ptr(g_pb_state->pp_anim_inst);
    } else if (fn == "PlayAnimation") {
        g_pb_state->single_node_play_called = true;
    } else if (fn == "Montage_Play") {
        g_pb_state->montage_play_called = true;
    } else if (fn == "PlaySlotAnimationAsDynamicMontage") {
        g_pb_state->dyn_montage_called = true;
        for (const auto& p : ps) {
            if (p.name == "SlotNodeName") {
                UeFName sn{};
                std::memcpy(&sn, static_cast<const uint8_t*>(params) + p.offset, sizeof(UeFName));
                g_pb_state->dyn_slot_name = g_pb_state->refl->ResolveFName(sn);
            } else if (p.name == "InPlayRate") {
                g_pb_state->dyn_play_rate = static_cast<float>(Ue54ReflectionReader::ReadFloatOrDoubleParam(params, p));
            } else if (p.name == "LoopCount") {
                g_pb_state->dyn_loop_count = static_cast<int>(Ue54ReflectionReader::ReadIntParam(params, p));
            }
        }
        write_ret_ptr(g_pb_state->dyn_montage_obj);
    } else if (fn == "Montage_Stop") {
        g_pb_state->montage_stop_called = true;
        for (const auto& p : ps) {
            if (p.name == "Montage") g_pb_state->montage_stopped_ptr = Ue54ReflectionReader::ReadPtrParam(params, p);
            else if (p.name == "InBlendOutTime") g_pb_state->montage_stop_blend = static_cast<float>(Ue54ReflectionReader::ReadFloatOrDoubleParam(params, p));
        }
    } else if (fn == "SetOverridePostProcessAnimBP") {
        ++g_pb_state->override_ppabp_calls;
        for (const auto& p : ps) {
            if (p.name == "InPostProcessAnimBlueprint") {
                g_pb_state->override_ppabp_cls = Ue54ReflectionReader::ReadPtrParam(params, p);
            }
        }
    } else if (fn == "GetDisablePostProcessBlueprint") {
        for (const auto& p : ps) {
            if (p.is_return_param) Ue54ReflectionReader::WriteBoolParam(params, p, g_pb_state->disable_ppabp_state);
        }
    } else if (fn == "SetDisablePostProcessBlueprint") {
        ++g_pb_state->set_disable_ppabp_calls;
        for (const auto& p : ps) {
            if (p.name == "bInDisablePostProcess") {
                g_pb_state->disable_ppabp_state = Ue54ReflectionReader::ReadBoolParam(params, p);
            }
        }
    }
    (void)uobj;
}

void TestPhaseBUeNativeAnimVarMontagePpabpStaticMeshNiagaraAndDormantPhysics() {
    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    prof.ffield_next = 0x18;
    prof.ffield_name = 0x20;
    prof.fprop_element_size = 0x34;
    prof.fprop_flags = 0x38;
    prof.fprop_offset_internal = 0x44;
    prof.skinned_mesh_asset = 0x268;

    FakeUe54Memory mem;
    void* gobj_array = mem.AllocBlob(0x40);
    void* chunk0 = mem.AllocBlob(128 * prof.fuobject_item_size);
    void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
    chunk_table[0] = chunk0;
    FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunk_table);
    FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements - 4, static_cast<int32_t>(prof.gobjects_chunk_size));
    FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, 0);
    FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements + 4, 1);
    FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements + 8, 1);

    int32_t next_idx = 0;
    auto reg_obj = [&](void* o) {
        const int32_t idx = next_idx++;
        FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
        uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
        FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
        FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
        FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 600 + idx);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, next_idx);
    };

    auto make_field_cls = [&](const char* name) -> void* {
        void* fc = mem.AllocBlob(0x20);
        FakeUe54Memory::Put<UeFName>(fc, 0x00, mem.AllocName(name));
        return fc;
    };
    void* fcls_float = make_field_cls("FloatProperty");
    void* fcls_double = make_field_cls("DoubleProperty");
    void* fcls_bool = make_field_cls("BoolProperty");
    void* fcls_struct = make_field_cls("StructProperty");
    void* fcls_name = make_field_cls("NameProperty");

    auto make_typed_prop = [&](const char* name, void* field_cls, uint32_t off, int32_t elem_sz,
                               void* sub_payload, void* next = nullptr) -> void* {
        void* p = mem.MakeProp(prof, name, off, elem_sz, 0x80ULL, next);
        FakeUe54Memory::Put<void*>(p, 0x08, field_cls);
        if (sub_payload) {
            FakeUe54Memory::Put<void*>(p, prof.fprop_offset_internal + 0x2Cu, sub_payload);
        }
        return p;
    };

    const UeFName fn_breast_r = mem.AllocName("breast_r");
    mem.AllocName("head");
    mem.AllocName("spine_03");
    mem.AllocName("UpperBody");
    mem.AllocName("User.Intensity");
    mem.AllocName("User.DragOffset");
    mem.AllocName("User.Tint");

    void* pkg_sm = mem.MakeObject(prof, nullptr, nullptr, "/Game/ModAssets/Props/SM_Crown");
    void* pkg_ns = mem.MakeObject(prof, nullptr, nullptr, "/Game/ModAssets/VFX/NS_Aura");
    void* pkg_an = mem.MakeObject(prof, nullptr, nullptr, "/Game/ModAssets/Anims/A_EmoteWave");
    void* pkg_pp = mem.MakeObject(prof, nullptr, nullptr, "/Game/ModAssets/Phys/ABP_ModPP");

    void* cls_cls = mem.MakeObject(prof, nullptr, nullptr, "Class");
    void* cls_actor = mem.MakeObject(prof, cls_cls, nullptr, "Actor");
    void* cls_sk = mem.MakeObject(prof, cls_cls, nullptr, "SkeletalMeshComponent");
    void* cls_smc = mem.MakeObject(prof, cls_cls, nullptr, "StaticMeshComponent");
    void* cls_nc = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraComponent");
    void* cls_anim_seq = mem.MakeObject(prof, cls_cls, nullptr, "AnimSequence");
    void* cls_montage = mem.MakeObject(prof, cls_cls, nullptr, "AnimMontage");
    void* cls_mod_pp = mem.MakeObject(prof, cls_cls, pkg_pp, "ABP_ModPP_C");

    void* sm_asset = mem.MakeObject(prof, nullptr, pkg_sm, "SM_Crown");
    void* ns_asset = mem.MakeObject(prof, nullptr, pkg_ns, "NS_Aura");
    void* anim_seq_asset = mem.MakeObject(prof, cls_anim_seq, pkg_an, "A_EmoteWave");
    void* dyn_montage_obj = mem.MakeObject(prof, cls_montage, nullptr, "DynamicMontage_0");
    void* actor_obj = mem.MakeObject(prof, cls_actor, nullptr, "HeroActorB");
    void* parent_comp = mem.MakeObject(prof, cls_sk, actor_obj, "ParentBodyB");
    void* child_sm = mem.MakeObject(prof, cls_smc, actor_obj, "ChildCrownSM");
    void* child_ng = mem.MakeObject(prof, cls_nc, actor_obj, "ChildAuraNG");

    // Build MainAnimInstance with Montage_Play / PlaySlotAnimationAsDynamicMontage / Montage_Stop + Bool/Double AnimVars
    void* cls_main_ai = mem.MakeObject(prof, cls_cls, nullptr, "ABP_AlfMain_C");
    void* p_ai_bool = make_typed_prop("bCustomReady", fcls_bool, 0x120, 1, nullptr);
    void* p_ai_dbl = make_typed_prop("SpfChestPullAlpha", fcls_double, 0x110, 8, nullptr, p_ai_bool);
    FakeUe54Memory::Put<void*>(cls_main_ai, prof.ustruct_child_properties, p_ai_dbl);

    void* p_mp_rate = mem.MakeProp(prof, "InPlayRate", 8, 4, 0x80ULL);
    void* p_mp_m = mem.MakeProp(prof, "MontageToPlay", 0, 8, 0x80ULL, p_mp_rate);
    void* fn_mp = mem.MakeFunction(prof, cls_main_ai, "Montage_Play", p_mp_m, 16);
    void* p_dm_ret = mem.MakeProp(prof, "ReturnValue", 40, 8, 0x480ULL);
    void* p_dm_loop = mem.MakeProp(prof, "LoopCount", 32, 4, 0x80ULL, p_dm_ret);
    void* p_dm_rate = mem.MakeProp(prof, "InPlayRate", 28, 4, 0x80ULL, p_dm_loop);
    void* p_dm_bo = mem.MakeProp(prof, "BlendOutTime", 24, 4, 0x80ULL, p_dm_rate);
    void* p_dm_bi = mem.MakeProp(prof, "BlendInTime", 20, 4, 0x80ULL, p_dm_bo);
    void* p_dm_slot = mem.MakeProp(prof, "SlotNodeName", 8, 8, 0x80ULL, p_dm_bi);
    void* p_dm_asset = mem.MakeProp(prof, "Asset", 0, 8, 0x80ULL, p_dm_slot);
    void* fn_dm = mem.MakeFunction(prof, cls_main_ai, "PlaySlotAnimationAsDynamicMontage", p_dm_asset, 48, fn_mp);
    void* p_ms_m = mem.MakeProp(prof, "Montage", 8, 8, 0x80ULL);
    void* p_ms_bo = mem.MakeProp(prof, "InBlendOutTime", 0, 4, 0x80ULL, p_ms_m);
    void* fn_ms = mem.MakeFunction(prof, cls_main_ai, "Montage_Stop", p_ms_bo, 16, fn_dm);
    FakeUe54Memory::Put<void*>(cls_main_ai, prof.ustruct_children, fn_ms);
    void* main_ai_obj = mem.MakeObject(prof, cls_main_ai, parent_comp, "ABP_AlfMain_Inst", 0x180);

    // Build PostProcessAnimInstance with:
    //   1) FloatProperty SpfChestPullAlpha & LWC 24-byte StructProperty SpfChestPullOffset
    //   2) Dormant FAnimNode_KawaiiPhysics (Alpha = 0.0f!) on breast_r
    void* st_vec = mem.MakeObject(prof, nullptr, nullptr, "Vector");
    void* st_bone_ref = mem.MakeObject(prof, nullptr, nullptr, "BoneReference");
    void* p_br_name = make_typed_prop("BoneName", fcls_name, 0x00, 8, nullptr);
    FakeUe54Memory::Put<void*>(st_bone_ref, prof.ustruct_child_properties, p_br_name);

    void* st_kp_settings = mem.MakeObject(prof, nullptr, nullptr, "KawaiiPhysicsSettings");
    void* p_ks_dmp = make_typed_prop("Damping", fcls_float, 0x00, 4, nullptr);
    FakeUe54Memory::Put<void*>(st_kp_settings, prof.ustruct_child_properties, p_ks_dmp);

    void* st_kawaii = mem.MakeObject(prof, nullptr, nullptr, "AnimNode_KawaiiPhysics");
    void* p_kp_alpha = make_typed_prop("Alpha", fcls_float, 0x28, 4, nullptr);
    void* p_kp_ps = make_typed_prop("PhysicsSettings", fcls_struct, 0x10, 0x14, st_kp_settings, p_kp_alpha);
    void* p_kp_rb = make_typed_prop("RootBone", fcls_struct, 0x00, 0x10, st_bone_ref, p_kp_ps);
    FakeUe54Memory::Put<void*>(st_kawaii, prof.ustruct_child_properties, p_kp_rb);

    void* cls_pp_ai = mem.MakeObject(prof, cls_cls, nullptr, "SP_PABP_Alf_C");
    void* p_pp_kp = make_typed_prop("AnimGraphNode_KawaiiPhysics_BreastR", fcls_struct, 0x140, 0x40, st_kawaii);
    void* p_pp_vec = make_typed_prop("SpfChestPullOffset", fcls_struct, 0x110, 24, st_vec, p_pp_kp);
    void* p_pp_flt = make_typed_prop("SpfChestPullAlpha", fcls_float, 0x100, 4, nullptr, p_pp_vec);
    FakeUe54Memory::Put<void*>(cls_pp_ai, prof.ustruct_child_properties, p_pp_flt);
    void* pp_ai_obj = mem.MakeObject(prof, cls_pp_ai, parent_comp, "SP_PABP_Alf_Inst", 0x200);
    FakeUe54Memory::Put<UeFName>(pp_ai_obj, 0x140 + 0x00, fn_breast_r);
    FakeUe54Memory::Put<float>(pp_ai_obj, 0x140 + 0x10, 0.15f);
    FakeUe54Memory::Put<float>(pp_ai_obj, 0x140 + 0x28, 0.0f); // Dormant Alpha = 0.0f!

    for (void* o : {cls_cls, cls_actor, cls_sk, cls_smc, cls_nc, cls_anim_seq, cls_montage, cls_mod_pp,
                    sm_asset, ns_asset, anim_seq_asset, dyn_montage_obj, actor_obj, parent_comp,
                    child_sm, child_ng, cls_main_ai, main_ai_obj, cls_pp_ai, pp_ai_obj}) {
        reg_obj(o);
    }

    // Wire Actor::AddComponentByClass
    void* p_ac_ret = mem.MakeProp(prof, "ReturnValue", 112, 8, 0x480ULL);
    void* p_ac_tr = mem.MakeProp(prof, "RelativeTransform", 16, 96, 0x80ULL, p_ac_ret);
    void* p_ac_cls = mem.MakeProp(prof, "Class", 0, 8, 0x80ULL, p_ac_tr);
    void* fn_add_comp = mem.MakeFunction(prof, cls_actor, "AddComponentByClass", p_ac_cls, 128);
    FakeUe54Memory::Put<void*>(cls_actor, prof.ustruct_children, fn_add_comp);

    // Wire StaticMeshComponent::SetStaticMesh + K2_AttachToComponent
    void* p_sm_m = mem.MakeProp(prof, "NewMesh", 0, 8, 0x80ULL);
    void* fn_sm_set = mem.MakeFunction(prof, cls_smc, "SetStaticMesh", p_sm_m, 8);
    void* p_sm_sock = mem.MakeProp(prof, "SocketName", 8, 8, 0x80ULL);
    void* p_sm_par = mem.MakeProp(prof, "Parent", 0, 8, 0x80ULL, p_sm_sock);
    void* fn_sm_att = mem.MakeFunction(prof, cls_smc, "K2_AttachToComponent", p_sm_par, 24, fn_sm_set);
    FakeUe54Memory::Put<void*>(cls_smc, prof.ustruct_children, fn_sm_att);

    // Wire NiagaraComponent::SetAsset / Activate / SetVariableFloat / SetVariableVec3 / SetVariableLinearColor
    void* p_ns_in = mem.MakeProp(prof, "InAsset", 0, 8, 0x80ULL);
    void* fn_ns_set = mem.MakeFunction(prof, cls_nc, "SetAsset", p_ns_in, 16);
    void* p_ns_act = mem.MakeProp(prof, "bReset", 0, 1, 0x80ULL);
    void* fn_ns_act = mem.MakeFunction(prof, cls_nc, "Activate", p_ns_act, 8, fn_ns_set);
    void* p_nf_val = mem.MakeProp(prof, "InValue", 8, 4, 0x80ULL);
    void* p_nf_nm = mem.MakeProp(prof, "InVariableName", 0, 8, 0x80ULL, p_nf_val);
    void* fn_nf = mem.MakeFunction(prof, cls_nc, "SetVariableFloat", p_nf_nm, 16, fn_ns_act);
    void* p_nv_val = mem.MakeProp(prof, "InValue", 8, 24, 0x80ULL);
    void* p_nv_nm = mem.MakeProp(prof, "InVariableName", 0, 8, 0x80ULL, p_nv_val);
    void* fn_nv = mem.MakeFunction(prof, cls_nc, "SetVariableVec3", p_nv_nm, 32, fn_nf);
    void* p_nc_val = mem.MakeProp(prof, "InValue", 8, 16, 0x80ULL);
    void* p_nc_nm = mem.MakeProp(prof, "InVariableName", 0, 8, 0x80ULL, p_nc_val);
    void* fn_nc = mem.MakeFunction(prof, cls_nc, "SetVariableLinearColor", p_nc_nm, 24, fn_nv);
    FakeUe54Memory::Put<void*>(cls_nc, prof.ustruct_children, fn_nc);

    // Wire SkeletalMeshComponent UFunctions
    void* p_go_ret = mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL);
    void* fn_go = mem.MakeFunction(prof, cls_sk, "GetOwner", p_go_ret, 8);
    void* p_ga_ret = mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL);
    void* fn_ga = mem.MakeFunction(prof, cls_sk, "GetAnimInstance", p_ga_ret, 8, fn_go);
    void* p_gp_ret = mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL);
    void* fn_gp = mem.MakeFunction(prof, cls_sk, "GetPostProcessInstance", p_gp_ret, 8, fn_ga);
    void* p_pa = mem.MakeProp(prof, "NewAnimToPlay", 0, 8, 0x80ULL);
    void* fn_pa = mem.MakeFunction(prof, cls_sk, "PlayAnimation", p_pa, 16, fn_gp);
    void* p_op_re = mem.MakeProp(prof, "ReinitAnimInstances", 8, 1, 0x80ULL);
    void* p_op_cl = mem.MakeProp(prof, "InPostProcessAnimBlueprint", 0, 8, 0x80ULL, p_op_re);
    void* fn_op = mem.MakeFunction(prof, cls_sk, "SetOverridePostProcessAnimBP", p_op_cl, 16, fn_pa);
    void* p_gd_ret = mem.MakeProp(prof, "ReturnValue", 0, 1, 0x480ULL);
    void* fn_gd = mem.MakeFunction(prof, cls_sk, "GetDisablePostProcessBlueprint", p_gd_ret, 4, fn_op);
    void* p_sd_b = mem.MakeProp(prof, "bInDisablePostProcess", 0, 1, 0x80ULL);
    void* fn_sd = mem.MakeFunction(prof, cls_sk, "SetDisablePostProcessBlueprint", p_sd_b, 4, fn_gd);
    FakeUe54Memory::Put<void*>(cls_sk, prof.ustruct_children, fn_sd);

    mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 128);

    SpfUe54LiveBridge bridge;
    Ue54SymbolTable syms;
    syms.gnames = &mem.name_pool;
    syms.gobjects = gobj_array;
    syms.process_event = &PhaseBFakeProcessEvent;
    bridge.Configure(prof, syms);

    PhaseBPeState st_pe;
    st_pe.refl = &bridge.Reflection();
    st_pe.owner_actor = actor_obj;
    st_pe.spawned_sm_child = child_sm;
    st_pe.spawned_ng_child = child_ng;
    st_pe.main_anim_inst = main_ai_obj;
    st_pe.pp_anim_inst = pp_ai_obj;
    st_pe.dyn_montage_obj = dyn_montage_obj;
    g_pb_state = &st_pe;

    const UeComponentHandle parent_h = reinterpret_cast<UeComponentHandle>(parent_comp);

    // 1) [AnimVar*] compilation, cutscene gating, and live reflected FProperty write (float, double, bool, LWC 24B FVector)!
    {
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniFile("examples/Mimino_Showcase/mod.ini", doc) &&
                  CompileModProgramFromIni(doc, "examples/Mimino_Showcase", prog) &&
                  prog.anim_vars.size() == 2,
              "phaseB_mimino_showcase_compiles_anim_vars_static_mesh_niagara_slot");

        SpfStateStore store;
        store.PublishGeneration({prog});
        auto* ist = store.FindMutableInteractState("Mimino_Showcase", "ChestL");
        ist->ratio = 0.72f;
        ist->smooth_offset = {1.5f, -2.0f, 3.25f};

        ExprEvalContext env_world;
        env_world.target_source = "world";
        SectionAppearanceState app_w;
        store.EvaluateAppearance("Mimino_Showcase", env_world, app_w);
        Check(std::fabs(app_w.anim_vars["SpfChestPullAlpha"] - 0.72) < 1e-3 &&
                  std::fabs(app_w.anim_vec_vars["SpfChestPullOffset"][2] - 3.25f) < 1e-3,
              "phaseB_anim_var_evaluates_in_world");

        // Cutscene guard: when=target.source != "cutscene" drops AnimVar alpha & vector cleanly to 0!
        ExprEvalContext env_cut;
        env_cut.target_source = "cutscene";
        SectionAppearanceState app_c;
        store.EvaluateAppearance("Mimino_Showcase", env_cut, app_c);
        Check(std::fabs(app_c.anim_vars["SpfChestPullAlpha"]) < 1e-6 &&
                  std::fabs(app_c.anim_vec_vars["SpfChestPullOffset"][0]) < 1e-6 &&
                  std::fabs(app_c.anim_vec_vars["SpfChestPullOffset"][2]) < 1e-6,
              "phaseB_anim_var_auto_zeros_in_cutscene");

        // Live reflected write into BOTH PostProcessAnimInstance (float + LWC double[3]) and MainAnimInstance (double + bool)!
        bridge.SetAnimInstanceScalarProperty(parent_h, "SpfChestPullAlpha", 0.72);
        bridge.SetAnimInstanceScalarProperty(parent_h, "bCustomReady", 1.0);
        bridge.SetAnimInstanceVectorProperty(parent_h, "SpfChestPullOffset", 1.5f, -2.0f, 3.25f);
        float pp_flt = 0.0f;
        double pp_vec[3]{};
        double main_dbl = 0.0;
        uint8_t main_bool = 0;
        std::memcpy(&pp_flt, static_cast<const uint8_t*>(pp_ai_obj) + 0x100, 4);
        std::memcpy(pp_vec, static_cast<const uint8_t*>(pp_ai_obj) + 0x110, 24);
        std::memcpy(&main_dbl, static_cast<const uint8_t*>(main_ai_obj) + 0x110, 8);
        std::memcpy(&main_bool, static_cast<const uint8_t*>(main_ai_obj) + 0x120, 1);
        Check(std::fabs(pp_flt - 0.72f) < 1e-4f && std::fabs(main_dbl - 0.72) < 1e-6 &&
                  main_bool == 1 &&
                  std::fabs(pp_vec[0] - 1.5) < 1e-6 && std::fabs(pp_vec[1] + 2.0) < 1e-6 &&
                  std::fabs(pp_vec[2] - 3.25) < 1e-6,
              "phaseB_live_anim_var_reflection_writes_float_double_bool_lwc_vec3");
    }

    // 2) Native StaticMeshComponent attach + Niagara User.* parameter push (auto-prefixes "User.")!
    {
        const std::array<float, 9> off = {0.f, 0.f, 12.f, 0.f, 0.f, 0.f, 1.f, 1.f, 1.f};
        const UeComponentHandle sm_h = bridge.SpawnAndAttachStaticMesh(
            parent_h, "/Game/ModAssets/Props/SM_Crown", "head", off);
        Check(sm_h == reinterpret_cast<UeComponentHandle>(child_sm) &&
                  st_pe.assigned_sm == sm_asset && st_pe.sm_attached_bone == "head",
              "phaseB_live_spawn_and_attach_static_mesh");

        const UeComponentHandle ng_h = bridge.SpawnAndAttachNiagara(
            parent_h, "/Game/ModAssets/VFX/NS_Aura", "spine_03", off);
        bridge.SetNiagaraScalarParam(ng_h, "Intensity", 2.5f);
        bridge.SetNiagaraVectorParam(ng_h, "DragOffset", 1.0f, 2.0f, 3.0f);
        bridge.SetNiagaraColorParam(ng_h, "User.Tint", 1.0f, 0.35f, 0.55f, 0.8f);
        Check(st_pe.last_ng_float_name == "User.Intensity" && std::fabs(st_pe.last_ng_float_val - 2.5f) < 1e-4f &&
                  st_pe.last_ng_vec_name == "User.DragOffset" && std::fabs(st_pe.last_ng_vec[2] - 3.0) < 1e-5 &&
                  st_pe.last_ng_color_name == "User.Tint" && std::fabs(st_pe.last_ng_color[3] - 0.8f) < 1e-4f,
              "phaseB_live_niagara_user_params_auto_prefix_and_lwc_vec3");
    }

    // 3) Main-character animation plays via PlaySlotAnimationAsDynamicMontage + Montage_Stop
    //    (NEVER calls PlayAnimation SingleNode!) and respects cutscene guard!
    {
        IniDocument doc;
        ModProgram prog;
        ParseIniFile("examples/Mimino_Showcase/mod.ini", doc);
        CompileModProgramFromIni(doc, "examples/Mimino_Showcase", prog);
        SpfStateStore store;
        store.PublishGeneration({prog});
        SpfUeRuntime rt;
        rt.SetBackend(&bridge);
        ExprEvalContext env;

        // Bind a Cutscene component first -> PlayAnim MUST NOT fire on Cutscene when allow_in_cutscene=false!
        rt.OnComponentMeshBound(
            parent_h, "/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01",
            "SK_AlfDefault_C_Body01", EntitySource::Cutscene, false, false, store, env);
        std::vector<RuntimeCommand> pcmds = {
            {RuntimeCommand::Kind::PlayAnim, "Mimino_Showcase", "EmoteWave", 0.0, EventSource::Panel}};
        rt.ApplyCommands(pcmds, store, env);
        Check(!st_pe.dyn_montage_called && !st_pe.single_node_play_called,
              "phaseB_cutscene_guard_blocks_character_emote_montage");

        // Re-bind as World character -> plays via PlaySlotAnimationAsDynamicMontage on UpperBody, never SingleNode!
        rt.OnComponentMeshBound(
            parent_h, "/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01",
            "SK_AlfDefault_C_Body01", EntitySource::World, false, false, store, env);
        rt.ApplyCommands(pcmds, store, env);
        Check(st_pe.dyn_montage_called && !st_pe.single_node_play_called &&
                  st_pe.dyn_slot_name == "UpperBody" && st_pe.dyn_loop_count == 1,
              "phaseB_character_anim_uses_dynamic_montage_slot_not_single_node");

        std::vector<RuntimeCommand> scmds = {
            {RuntimeCommand::Kind::StopAnim, "Mimino_Showcase", "EmoteWave", 0.0, EventSource::Panel}};
        rt.ApplyCommands(scmds, store, env);
        Check(st_pe.montage_stop_called && st_pe.montage_stopped_ptr == dyn_montage_obj &&
                  std::fabs(st_pe.montage_stop_blend - 0.25f) < 1e-4f,
              "phaseB_character_anim_stop_blends_out_cached_montage");
    }

    // 4) Native SetOverridePostProcessAnimBP + SetDisablePostProcessBlueprint restore + dormant KawaiiPhysics Alpha activation!
    {
        const UeAnimInstanceHandle ov_h = bridge.CreateSecondaryAnimInstance(
            parent_h, "/Game/ModAssets/Phys/ABP_ModPP.ABP_ModPP_C");
        bridge.SetDisablePostProcessBlueprint(parent_h, false);
        Check(ov_h == reinterpret_cast<UeAnimInstanceHandle>(cls_mod_pp) &&
                  st_pe.override_ppabp_cls == cls_mod_pp && !st_pe.disable_ppabp_state,
              "phaseB_native_override_ppabp_and_enable_flag");

        bridge.DestroySecondaryAnimInstance(parent_h, ov_h);
        Check(st_pe.override_ppabp_cls == nullptr && st_pe.disable_ppabp_state == true,
              "phaseB_destroy_ppabp_clears_override_and_restores_disable_flag");

        // Vanilla Float KawaiiPhysics node (Alpha=0.0f):
        // (a) When has_alpha=false (alpha= omitted), original Alpha=0.0f is preserved while damping applies!
        // (b) When has_alpha=true (alpha=1.0 explicitly specified), Alpha is lifted to 1.0f -> restored to 0.0f on restore!
        const UeNativePhysicsNodeHandle kp_h = bridge.FindExistingNativePhysicsNode(parent_h, "breast_r");
        UeNativePhysicsSettings nset;
        nset.damping = 0.35f;
        bridge.OverrideNativePhysicsSettings(parent_h, kp_h, nset);
        float alpha_preserved = -1.0f, damp_active = 0.0f;
        std::memcpy(&damp_active, static_cast<const uint8_t*>(pp_ai_obj) + 0x140 + 0x10, 4);
        std::memcpy(&alpha_preserved, static_cast<const uint8_t*>(pp_ai_obj) + 0x140 + 0x28, 4);
        Check(kp_h != 0 && std::fabs(damp_active - 0.35f) < 1e-4f && std::fabs(alpha_preserved - 0.0f) < 1e-4f,
              "phaseB_kawaii_omitted_alpha_preserves_vanilla_float_alpha");

        nset.has_alpha = true;
        nset.alpha = 1.0f;
        bridge.OverrideNativePhysicsSettings(parent_h, kp_h, nset);
        float alpha_active = 0.0f;
        std::memcpy(&alpha_active, static_cast<const uint8_t*>(pp_ai_obj) + 0x140 + 0x28, 4);
        Check(std::fabs(alpha_active - 1.0f) < 1e-4f,
              "phaseB_explicit_kawaii_alpha_lifted_to_1_on_override");

        bridge.RestoreNativePhysicsNode(parent_h, kp_h);
        float alpha_restored = 1.0f, damp_restored = 0.0f;
        std::memcpy(&damp_restored, static_cast<const uint8_t*>(pp_ai_obj) + 0x140 + 0x10, 4);
        std::memcpy(&alpha_restored, static_cast<const uint8_t*>(pp_ai_obj) + 0x140 + 0x28, 4);
        Check(std::fabs(damp_restored - 0.15f) < 1e-4f && std::fabs(alpha_restored - 0.0f) < 1e-4f,
              "phaseB_dormant_kawaii_alpha_restored_to_0");
    }

    g_pb_state = nullptr;
}

struct P0P1PeState {
    const Ue54ReflectionReader* refl = nullptr;
    void* unloaded_sm_asset = nullptr;
    void* unloaded_pp_class = nullptr;
    void* player_pawn = nullptr;
    void* view_target = nullptr;
    void* main_anim_inst = nullptr;
    void* pp_anim_inst = nullptr;

    std::string last_soft_path;
    int ksl_load_obj_calls = 0;
    int ksl_load_cls_calls = 0;
    int show_sec_calls = 0;
};

P0P1PeState* g_p0_state = nullptr;

void __fastcall P0P1FakeProcessEvent(void* /*uobj*/, void* ufunc, void* params) {
    if (!g_p0_state || !g_p0_state->refl || !ufunc) return;
    const std::string fn = g_p0_state->refl->GetObjectName(ufunc);
    const auto ps = g_p0_state->refl->EnumerateFunctionParams(ufunc);

    auto write_ret_ptr = [&](void* ptr) {
        for (const auto& p : ps) {
            if (p.is_return_param) { Ue54ReflectionReader::WritePtrParam(params, p, ptr); break; }
        }
    };

    if (fn == "MakeSoftObjectPath" || fn == "MakeSoftClassPath") {
        std::string path_s;
        for (const auto& p : ps) {
            if (!p.is_return_param && p.name == "PathString") {
                path_s = Ue54ReflectionReader::ReadStringOrNameParam(params, p, *g_p0_state->refl);
            }
        }
        g_p0_state->last_soft_path = path_s;
        // Encode a small tag into the returned 24B FSoftObjectPath blob (1 = sm, 2 = pp_cls, 0 = missing)
        uint32_t tag = 0;
        if (path_s == "/Game/ModAssets/Props/SM_UnloadedCrown.SM_UnloadedCrown") tag = 1;
        else if (path_s == "/Game/ModAssets/Phys/ABP_UnloadedPP.ABP_UnloadedPP_C") tag = 2;
        for (const auto& p : ps) {
            if (p.is_return_param && p.element_size >= 4) {
                std::memcpy(static_cast<uint8_t*>(params) + p.offset, &tag, 4);
                break;
            }
        }
    } else if (fn == "Conv_SoftObjPathToSoftObjRef" || fn == "Conv_SoftClassPathToSoftClassRef") {
        uint32_t tag = 0;
        for (const auto& p : ps) {
            if (!p.is_return_param && p.element_size >= 4) {
                std::memcpy(&tag, static_cast<const uint8_t*>(params) + p.offset, 4);
            } else if (p.is_return_param && p.element_size >= 4) {
                std::memcpy(static_cast<uint8_t*>(params) + p.offset, &tag, 4);
            }
        }
    } else if (fn == "LoadAsset_Blocking") {
        ++g_p0_state->ksl_load_obj_calls;
        uint32_t tag = 0;
        for (const auto& p : ps) {
            if (!p.is_return_param && p.element_size >= 4) {
                std::memcpy(&tag, static_cast<const uint8_t*>(params) + p.offset, 4);
            }
        }
        write_ret_ptr(tag == 1 ? g_p0_state->unloaded_sm_asset : nullptr);
    } else if (fn == "LoadClassAsset_Blocking") {
        ++g_p0_state->ksl_load_cls_calls;
        uint32_t tag = 0;
        for (const auto& p : ps) {
            if (!p.is_return_param && p.element_size >= 4) {
                std::memcpy(&tag, static_cast<const uint8_t*>(params) + p.offset, 4);
            }
        }
        write_ret_ptr(tag == 2 ? g_p0_state->unloaded_pp_class : nullptr);
    } else if (fn == "GetAnimInstance") {
        write_ret_ptr(g_p0_state->main_anim_inst);
    } else if (fn == "GetPostProcessInstance") {
        write_ret_ptr(g_p0_state->pp_anim_inst);
    } else if (fn == "K2_GetPawn") {
        write_ret_ptr(g_p0_state->player_pawn);
    } else if (fn == "GetViewTarget") {
        write_ret_ptr(g_p0_state->view_target);
    } else if (fn == "ShowMaterialSection") {
        ++g_p0_state->show_sec_calls;
    }
}

void TestP0P1AssetLoaderReflectionCacheDirtyMaskAndLiveContext() {
    // Part A: DirtyMask + Diff-Only ApplyComponentState (60Hz curve ticks do 0 section/physics calls!)
    {
        struct CountingBackend : public MockUeBackend {
            int sec_calls = 0;
            int morph_calls = 0;
            int phys_find_calls = 0;
            int bone_path_calls = 0;
            void SetMaterialSectionVisible(UeComponentHandle c, int lod, int sec, bool vis) override {
                ++sec_calls;
                MockUeBackend::SetMaterialSectionVisible(c, lod, sec, vis);
            }
            void SetMorphTargetWeight(UeComponentHandle c, const std::string& name, float w) override {
                ++morph_calls;
                MockUeBackend::SetMorphTargetWeight(c, name, w);
            }
            std::vector<std::string> GetComponentBonePaths(UeComponentHandle c) const override {
                const_cast<CountingBackend*>(this)->bone_path_calls++;
                return MockUeBackend::GetComponentBonePaths(c);
            }
            UeNativePhysicsNodeHandle FindExistingNativePhysicsNode(UeComponentHandle c, const std::string& b) override {
                ++phys_find_calls;
                return MockUeBackend::FindExistingNativePhysicsNode(c, b);
            }
        };

        const char* ini_txt = R"(
[Mod]
format=1
id=PerfDiffMod
name=PerfDiffMod
type=mod

[TargetMesh]
meshes=/Game/Hero/SK_Perf

[ToggleGroupCoat]
id=coat
label=Coat
managed=1, 2
state.0.label=On
state.0.hide=
state.1.label=Off
state.1.hide=1

[MorphWave]
channel=Wave
default=0.0
min=0.0
max=1.0

[MorphStatic]
channel=Static
default=0.25
min=0.0
max=1.0

[AnimationWave]
mode=morph
duration=1.0
loop=true
auto=true
track.0=$morph_wave
track.0.wave=sine(0.0, 1.0)

[PhysicsProfileSoft]
damping=0.2

[RulePhys]
target=game.character.bones
match=*breast*
do=simulate Soft
)";
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniText(ini_txt, "PerfDiffMod/mod.ini", doc) &&
                  CompileModProgramFromIni(doc, "PerfDiffMod", prog),
              "p0_dirty_mask_compile_mod");

        SpfStateStore store;
        store.PublishGeneration({prog});
        CountingBackend cb;
        cb.bone_paths[0xABCD] = {"root/spine_03/breast_l"};
        SpfUeRuntime rt;
        rt.SetBackend(&cb);
        ExprEvalContext env;
        rt.OnComponentMeshBound(0xABCD, "/Game/Hero/SK_Perf", "SK_Perf", EntitySource::World, false, true, store, env);

        const int init_sec = cb.sec_calls;
        const int init_phys = cb.phys_find_calls;
        const int init_bones = cb.bone_path_calls;
        cb.morph_calls = 0;

        // Step 60Hz curve animation 10 frames: Wave_Morph changes, Static_Morph & sections & physics do NOT!
        for (int f = 0; f < 10; ++f) {
            std::vector<RuntimeCommand> fcmds;
            store.StepCurveAnimations(0.016, env, fcmds);
            rt.ApplyCommands(fcmds, store, env);
        }
        Check(cb.sec_calls == init_sec && cb.phys_find_calls == init_phys &&
                  cb.bone_path_calls == init_bones && cb.morph_calls == 10,
              "p0_60hz_curve_tick_zero_redundant_section_physics_and_static_morph_calls");
    }

    // Part B: Live UE 5.4 KismetSystemLibrary asset loading + negative cache + zero-PE AnimVar cache
    //         + On-Demand Frame-0 bind + K2_GetPawn/GetViewTarget live cutscene context!
    {
        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        prof.ffield_next = 0x18;
        prof.ffield_name = 0x20;
        prof.fprop_element_size = 0x34;
        prof.fprop_flags = 0x38;
        prof.fprop_offset_internal = 0x44;
        prof.skinned_mesh_asset = 0x268;

        FakeUe54Memory mem;
        void* gobj_array = mem.AllocBlob(0x40);
        void* chunk0 = mem.AllocBlob(128 * prof.fuobject_item_size);
        void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
        chunk_table[0] = chunk0;
        FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunk_table);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements - 4, static_cast<int32_t>(prof.gobjects_chunk_size));
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, 0);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements + 4, 1);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements + 8, 1);

        int32_t next_idx = 0;
        auto reg_obj = [&](void* o) {
            const int32_t idx = next_idx++;
            FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
            uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
            FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
            FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
            FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 800 + idx);
            FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, next_idx);
        };

        auto make_field_cls = [&](const char* name) -> void* {
            void* fc = mem.AllocBlob(0x20);
            FakeUe54Memory::Put<UeFName>(fc, 0x00, mem.AllocName(name));
            return fc;
        };
        void* fcls_float = make_field_cls("FloatProperty");
        void* fcls_struct = make_field_cls("StructProperty");

        auto make_typed_prop = [&](const char* name, void* field_cls, uint32_t off, int32_t elem_sz,
                                   void* sub_payload, void* next = nullptr) -> void* {
            void* p = mem.MakeProp(prof, name, off, elem_sz, 0x80ULL, next);
            FakeUe54Memory::Put<void*>(p, 0x08, field_cls);
            if (sub_payload) {
                FakeUe54Memory::Put<void*>(p, prof.fprop_offset_internal + 0x2Cu, sub_payload);
            }
            return p;
        };

        void* cls_cls = mem.MakeObject(prof, nullptr, nullptr, "Class");
        void* cls_ksl = mem.MakeObject(prof, cls_cls, nullptr, "KismetSystemLibrary");
        void* cls_pc = mem.MakeObject(prof, cls_cls, nullptr, "SPPlayerController");
        void* cls_pawn = mem.MakeObject(prof, cls_cls, nullptr, "SPHeroCharacter");
        void* cls_cine = mem.MakeObject(prof, cls_cls, nullptr, "CineCameraActor");
        void* cls_sk = mem.MakeObject(prof, cls_cls, nullptr, "SkeletalMeshComponent");
        void* cls_ai = mem.MakeObject(prof, cls_cls, nullptr, "ABP_Cached_C");

        void* ksl_cdo = mem.MakeObject(prof, cls_ksl, nullptr, "Default__KismetSystemLibrary");
        void* pc_obj = mem.MakeObject(prof, cls_pc, nullptr, "SPPlayerController_0");
        // Intentionally name the PlayerPawn with "NPC" to verify K2_GetPawn() overrides string heuristic!
        void* player_pawn = mem.MakeObject(prof, cls_pawn, nullptr, "NPC_DisguisedPlayerPawn");
        void* cine_cam = mem.MakeObject(prof, cls_cine, nullptr, "CineCameraActor_Story01");
        void* sk_cdo = mem.MakeObject(prof, cls_sk, nullptr, "Default__SkeletalMeshComponent");
        void* pkg_alf = mem.MakeObject(prof, nullptr, nullptr, "/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01");
        void* sk_alf_asset = mem.MakeObject(prof, nullptr, pkg_alf, "SK_AlfDefault_C_Body01");

        // Unloaded assets NOT registered in GUObjectArray yet (simulates Pak-only assets loaded via Kismet!)
        void* unloaded_sm = mem.MakeObject(prof, nullptr, nullptr, "SM_UnloadedCrown");
        void* unloaded_pp = mem.MakeObject(prof, cls_cls, nullptr, "ABP_UnloadedPP_C");

        // Live component owned by player_pawn with shared vtable of sk_cdo
        void* fake_sk_vt[8]{};
        FakeUe54Memory::Put<void*>(sk_cdo, prof.uobj_vtable, fake_sk_vt);
        void* live_comp = mem.MakeObject(prof, cls_sk, player_pawn, "BodyMeshComp", 0x300);
        FakeUe54Memory::Put<void*>(live_comp, prof.uobj_vtable, fake_sk_vt);
        FakeUe54Memory::Put<void*>(live_comp, prof.skinned_mesh_asset, sk_alf_asset);

        // AnimInstance with FloatProperty + LWC 24B FVector
        void* st_vec = mem.MakeObject(prof, nullptr, nullptr, "Vector");
        void* p_ai_vec = make_typed_prop("SpfOffset", fcls_struct, 0x110, 24, st_vec);
        void* p_ai_flt = make_typed_prop("SpfAlpha", fcls_float, 0x100, 4, nullptr, p_ai_vec);
        FakeUe54Memory::Put<void*>(cls_ai, prof.ustruct_child_properties, p_ai_flt);
        void* ai_obj = mem.MakeObject(prof, cls_ai, live_comp, "ABP_Cached_Inst", 0x180);

        // Register live objects in GUObjectArray (note: unloaded_sm & unloaded_pp are NOT scanned from GUObjectArray!)
        for (void* o : {cls_cls, cls_ksl, cls_pc, cls_pawn, cls_cine, cls_sk, cls_ai,
                        ksl_cdo, pc_obj, player_pawn, cine_cam, sk_cdo, pkg_alf, sk_alf_asset, live_comp, ai_obj}) {
            reg_obj(o);
        }
        // Mark unloaded assets with valid index/serial once "loaded" by Kismet
        reg_obj(unloaded_sm);
        reg_obj(unloaded_pp);

        // Wire KismetSystemLibrary UFunctions
        void* p_mso_ret = mem.MakeProp(prof, "ReturnValue", 16, 24, 0x480ULL);
        void* p_mso_str = mem.MakeProp(prof, "PathString", 0, sizeof(UeFString), 0x80ULL, p_mso_ret);
        void* fn_mso = mem.MakeFunction(prof, cls_ksl, "MakeSoftObjectPath", p_mso_str, 48);
        void* p_cso_ret = mem.MakeProp(prof, "ReturnValue", 24, 32, 0x480ULL);
        void* p_cso_in = mem.MakeProp(prof, "SoftObjectPath", 0, 24, 0x80ULL, p_cso_ret);
        void* fn_cso = mem.MakeFunction(prof, cls_ksl, "Conv_SoftObjPathToSoftObjRef", p_cso_in, 64, fn_mso);
        void* p_la_ret = mem.MakeProp(prof, "ReturnValue", 32, 8, 0x480ULL);
        void* p_la_in = mem.MakeProp(prof, "Asset", 0, 32, 0x80ULL, p_la_ret);
        void* fn_la = mem.MakeFunction(prof, cls_ksl, "LoadAsset_Blocking", p_la_in, 48, fn_cso);

        void* p_msc_ret = mem.MakeProp(prof, "ReturnValue", 16, 24, 0x480ULL);
        void* p_msc_str = mem.MakeProp(prof, "PathString", 0, sizeof(UeFString), 0x80ULL, p_msc_ret);
        void* fn_msc = mem.MakeFunction(prof, cls_ksl, "MakeSoftClassPath", p_msc_str, 48, fn_la);
        void* p_csc_ret = mem.MakeProp(prof, "ReturnValue", 24, 32, 0x480ULL);
        void* p_csc_in = mem.MakeProp(prof, "SoftClassPath", 0, 24, 0x80ULL, p_csc_ret);
        void* fn_csc = mem.MakeFunction(prof, cls_ksl, "Conv_SoftClassPathToSoftClassRef", p_csc_in, 64, fn_msc);
        void* p_lc_ret = mem.MakeProp(prof, "ReturnValue", 32, 8, 0x480ULL);
        void* p_lc_in = mem.MakeProp(prof, "AssetClass", 0, 32, 0x80ULL, p_lc_ret);
        void* fn_lc = mem.MakeFunction(prof, cls_ksl, "LoadClassAsset_Blocking", p_lc_in, 48, fn_csc);
        FakeUe54Memory::Put<void*>(cls_ksl, prof.ustruct_children, fn_lc);

        // Wire PlayerController::K2_GetPawn & GetViewTarget
        void* p_gp_ret = mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL);
        void* fn_get_pawn = mem.MakeFunction(prof, cls_pc, "K2_GetPawn", p_gp_ret, 8);
        void* p_vt_ret = mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL);
        void* fn_get_vt = mem.MakeFunction(prof, cls_pc, "GetViewTarget", p_vt_ret, 8, fn_get_pawn);
        FakeUe54Memory::Put<void*>(cls_pc, prof.ustruct_children, fn_get_vt);

        // Wire SkeletalMeshComponent::GetAnimInstance / GetPostProcessInstance / ShowMaterialSection
        void* p_ga_ret = mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL);
        void* fn_ga = mem.MakeFunction(prof, cls_sk, "GetAnimInstance", p_ga_ret, 8);
        void* p_gpp_ret = mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL);
        void* fn_gpp = mem.MakeFunction(prof, cls_sk, "GetPostProcessInstance", p_gpp_ret, 8, fn_ga);
        void* p_sh_lod = mem.MakeProp(prof, "LODIndex", 12, 4, 0x80ULL);
        void* p_sh_b = mem.MakeProp(prof, "bShow", 8, 1, 0x80ULL, p_sh_lod);
        void* p_sh_sec = mem.MakeProp(prof, "SectionIndex", 4, 4, 0x80ULL, p_sh_b);
        void* p_sh_mat = mem.MakeProp(prof, "MaterialID", 0, 4, 0x80ULL, p_sh_sec);
        void* fn_show_sec = mem.MakeFunction(prof, cls_sk, "ShowMaterialSection", p_sh_mat, 16, fn_gpp);
        FakeUe54Memory::Put<void*>(cls_sk, prof.ustruct_children, fn_show_sec);

        mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 128);

        SpfUe54LiveBridge bridge;
        Ue54SymbolTable syms;
        syms.gnames = &mem.name_pool;
        syms.gobjects = gobj_array;
        syms.process_event = &P0P1FakeProcessEvent; // NO static_find_object / static_load_object!
        bridge.Configure(prof, syms);

        P0P1PeState st;
        st.refl = &bridge.Reflection();
        st.unloaded_sm_asset = unloaded_sm;
        st.unloaded_pp_class = unloaded_pp;
        st.player_pawn = player_pawn;
        st.view_target = player_pawn;
        st.main_anim_inst = ai_obj;
        st.pp_anim_inst = nullptr;
        g_p0_state = &st;

        // 1) Zero-RVA KismetSystemLibrary asset & class loading + weak cache + negative cache!
        void* loaded1 = bridge.ResolveAssetPath("/Game/ModAssets/Props/SM_UnloadedCrown", false);
        void* loaded1_again = bridge.ResolveAssetPath("/Game/ModAssets/Props/SM_UnloadedCrown", false);
        void* loaded_cls = bridge.ResolveAssetPath("/Game/ModAssets/Phys/ABP_UnloadedPP", true);
        Check(loaded1 == unloaded_sm && loaded1_again == unloaded_sm &&
                  st.ksl_load_obj_calls == 1 && loaded_cls == unloaded_pp && st.ksl_load_cls_calls == 1,
              "p0_kismet_zero_rva_asset_and_class_loader_with_weak_cache");

        // Negative cache: missing path calls Kismet once, then 0 times until ClearNegativeAssetCache()!
        const int calls_before_miss = st.ksl_load_obj_calls;
        void* miss1 = bridge.ResolveAssetPath("/Game/Missing/NoSuchAsset", false);
        const int calls_after_miss1 = st.ksl_load_obj_calls;
        void* miss2 = bridge.ResolveAssetPath("/Game/Missing/NoSuchAsset", false);
        const int calls_after_miss2 = st.ksl_load_obj_calls;
        Check(miss1 == nullptr && miss2 == nullptr &&
                  calls_after_miss1 == calls_before_miss + 1 &&
                  calls_after_miss2 == calls_after_miss1,
              "p0_negative_asset_cache_prevents_repeated_stalls");

        bridge.ClearNegativeAssetCache();
        bridge.ResolveAssetPath("/Game/Missing/NoSuchAsset", false);
        Check(st.ksl_load_obj_calls == calls_after_miss2 + 1,
              "p0_f10_clear_negative_cache_retries_load");

        // 2) Zero-ProcessEvent cached AnimVar direct memory writes!
        const UeComponentHandle comp_h = reinterpret_cast<UeComponentHandle>(live_comp);
        bridge.SetAnimInstanceScalarProperty(comp_h, "SpfAlpha", 0.25);
        bridge.SetAnimInstanceVectorProperty(comp_h, "SpfOffset", 1.f, 2.f, 3.f);
        const uint64_t pe_after_warmup = bridge.ProcessEventCallsIssued();
        for (int i = 0; i < 100; ++i) {
            bridge.SetAnimInstanceScalarProperty(comp_h, "SpfAlpha", 0.91);
            bridge.SetAnimInstanceVectorProperty(comp_h, "SpfOffset", 4.f, 5.f, 6.f);
        }
        float out_a = 0.0f;
        double out_v[3]{};
        std::memcpy(&out_a, static_cast<const uint8_t*>(ai_obj) + 0x100, 4);
        std::memcpy(out_v, static_cast<const uint8_t*>(ai_obj) + 0x110, 24);
        Check(bridge.ProcessEventCallsIssued() == pe_after_warmup &&
                  std::fabs(out_a - 0.91f) < 1e-4f && std::fabs(out_v[2] - 6.0) < 1e-6,
              "p0_anim_var_hot_path_zero_process_event_direct_memory_writes");

        // 3) Live UE 5.4 QueryLiveGameContext (K2_GetPawn + GetViewTarget -> CineCameraActor cutscene detection!)
        bool in_cut = true;
        void* pawn_out = nullptr;
        bridge.QueryLiveGameContext(in_cut, pawn_out, true);
        Check(!in_cut && pawn_out == player_pawn, "p1_live_context_gameplay_pawn_not_cutscene");

        st.view_target = cine_cam;
        bridge.QueryLiveGameContext(in_cut, pawn_out, true);
        Check(in_cut && pawn_out == player_pawn, "p1_live_context_cine_camera_detects_cutscene");

        // 4) On-Demand Frame-0 lazy bind inside OnPreProcessEvent (even BEFORE TickLiveComponentDiscovery runs!)
        IniDocument d_alf;
        ModProgram p_alf;
        ParseIniFile("examples/Alf_CustomUI/mod.ini", d_alf);
        CompileModProgramFromIni(d_alf, "examples/Alf_CustomUI", p_alf);
        SpfStateStore store;
        store.PublishGeneration({p_alf});
        ExprEvalContext env;
        std::vector<RuntimeCommand> tcmds;
        // Set state 1 so section 2 is hidden!
        store.SetToggleGroupState("Alf_CustomUI", 0, 1, EventSource::Panel, env, tcmds);

        SpfUeRuntime rt;
        rt.SetBackend(&bridge);
        SpfUiOrchestrator orch;
        GlobalConfig cfg = GlobalConfig::Defaults();
        LiveBridgeContext lctx{store, rt, orch, cfg};

        SpfUe54ClassVTableHooker hooker;
        Ue54DiscoveredCdos cdos;
        cdos.skeletal_mesh_cdo = sk_cdo;
        bridge.SetOnDemandBindCallback([&](void* c) {
            return hooker.TryBindSingleComponentOnDemand(c, bridge, cdos, rt, store, env);
        });

        // Component is NOT bound yet; game immediately calls ShowMaterialSection(mat=2, bShow=true)!
        Check(!rt.IsComponentManaged(comp_h), "p0_on_demand_comp_initially_unbound");
        struct ShowSecBuf { int32_t mat_id; int32_t sec_idx; uint8_t b_show; uint8_t pad[3]; int32_t lod; };
        ShowSecBuf sbuf{2, -1, 1, {}, 0};
        bridge.OnPreProcessEvent(live_comp, fn_show_sec, &sbuf, lctx);
        const auto counts = rt.CollectEntityCounts();
        Check(rt.IsComponentManaged(comp_h) && sbuf.b_show == 0 &&
                  counts.count("Alf_CustomUI") == 1 && counts.at("Alf_CustomUI").world_count == 1,
              "p0_on_demand_frame0_bind_rewrites_show_and_classifies_player_pawn_as_world");

        g_p0_state = nullptr;
    }
}

void TestMapSwitchDriftHealOnScreenHotkeysAndF11Reset() {
    class DriftAndVisibilityBackend : public MockUeBackend {
    public:
        bool support_query_section = true;
        bool support_on_screen = true;
        std::unordered_map<UeComponentHandle, bool> on_screen_map;
        std::unordered_set<UeComponentHandle> immutable_empty_lodinfo_comps;
        std::unordered_map<UeComponentHandle, std::unordered_map<std::string, double>> anim_scalars;
        std::unordered_map<UeComponentHandle, std::unordered_map<std::string, std::array<float, 3>>> anim_vecs;
        int sec_writes = 0;
        int ppabp_destroyed = 0;

        void SetMaterialSectionVisible(UeComponentHandle comp, int lod, int section_index, bool visible) override {
            ++sec_writes;
            if (immutable_empty_lodinfo_comps.count(comp) > 0) {
                // Simulates an unregistered template whose LODInfo is empty (ShowMaterialSection is a silent no-op!)
                sections[comp][section_index] = true;
                return;
            }
            MockUeBackend::SetMaterialSectionVisible(comp, lod, section_index, visible);
        }
        bool QueryMaterialSectionVisible(UeComponentHandle comp, int /*lod*/, int section_index, bool& out_visible) override {
            if (!support_query_section) return false;
            auto cit = sections.find(comp);
            if (cit == sections.end()) {
                out_visible = true;
                return true;
            }
            auto sit = cit->second.find(section_index);
            out_visible = (sit == cit->second.end()) ? true : sit->second;
            return true;
        }
        bool IsComponentOnScreen(UeComponentHandle comp, EntitySource /*source*/, bool& out_on_screen) override {
            if (!support_on_screen) return false;
            auto it = on_screen_map.find(comp);
            out_on_screen = (it != on_screen_map.end()) ? it->second : false;
            return true;
        }
        void SetAnimInstanceScalarProperty(UeComponentHandle comp, const std::string& prop_name, double value) override {
            anim_scalars[comp][prop_name] = value;
        }
        void SetAnimInstanceVectorProperty(UeComponentHandle comp, const std::string& prop_name, float x, float y, float z) override {
            anim_vecs[comp][prop_name] = {x, y, z};
        }
        void DestroySecondaryAnimInstance(UeComponentHandle comp, UeAnimInstanceHandle inst) override {
            ++ppabp_destroyed;
            MockUeBackend::DestroySecondaryAnimInstance(comp, inst);
        }
    };

    const char* kMuninIni = R"(
[Mod]
format=1
id=Munin_Mod
name=Munin

[TargetMesh]
meshes=/Game/Hero/SK_Munin

[ToggleGroupTop]
id=top
label=Top
key=NumPadOne
managed=10, 11
default=1
state.0.label=Show
state.0.hide=
state.1.label=Hide
state.1.hide=10, 11

[MorphChest]
channel=ChestScale
default=0.65
min=0.0
max=1.0

[AnimVarBounce]
property=SpfBounce
value=0.8

[AnimVarOffset]
property=SpfOffset
vector=1.0, 2.0, 3.0

[PhysicsLayerExtra]
id=extra_pp
ppabp=/Game/Custom/ABP_Extra_PP.ABP_Extra_PP_C
)";

    const char* kAlfIni = R"(
[Mod]
format=1
id=Alf_Mod
name=Alf

[TargetMesh]
meshes=/Game/Hero/SK_Alf

[ToggleGroupSkirt]
id=skirt
label=Skirt
key=NumPadOne
managed=3, 4
default=1
state.0.label=Show
state.0.hide=
state.1.label=Hide
state.1.hide=3, 4
)";

    IniDocument d_munin, d_alf;
    ModProgram p_munin, p_alf;
    Check(ParseIniText(kMuninIni, "Munin_Mod/mod.ini", d_munin) &&
              CompileModProgramFromIni(d_munin, "Munin_Mod", p_munin),
          "drift_compile_munin");
    Check(ParseIniText(kAlfIni, "Alf_Mod/mod.ini", d_alf) &&
              CompileModProgramFromIni(d_alf, "Alf_Mod", p_alf),
          "drift_compile_alf");

    SpfStateStore store;
    store.PublishGeneration({p_munin, p_alf});
    auto get_var = [&](const std::string& mid, const std::string& vname) -> double {
        const auto* prog = store.FindProgram(mid);
        const auto* st = store.FindState(mid);
        if (!prog || !st) return -999.0;
        auto it = prog->var_to_index.find(ToLowerAscii(vname));
        if (it == prog->var_to_index.end()) return -999.0;
        return st->effective[static_cast<size_t>(it->second)];
    };

    DriftAndVisibilityBackend backend;
    SpfUeRuntime rt;
    rt.SetBackend(&backend);
    ExprEvalContext env;

    const UeComponentHandle c_munin = 0x5001;
    const UeComponentHandle c_alf = 0x5002;
    const UeComponentHandle c_unreg = 0x5003;

    Check(rt.OnComponentMeshBound(c_munin, "/Game/Hero/SK_Munin", "SK_Munin", EntitySource::World, false, false, store, env, true, 1000),
          "drift_bind_munin");
    Check(rt.OnComponentMeshBound(c_alf, "/Game/Hero/SK_Alf", "SK_Alf", EntitySource::World, false, false, store, env, false, 1000),
          "drift_bind_alf");
    // Complete the scheduled post-registration phase before exercising F11.
    Check(rt.HasPendingPhysicsRetry() && backend.anim_inst_names.empty(), "drift_author_layer_deferred");
    rt.VerifyAndHealLatePhysics(store, env);
    Check(!backend.anim_inst_names.empty(), "drift_author_layer_ready_before_pause");
    Check(backend.sections[c_munin][10] == false && backend.sections[c_munin][11] == false, "drift_munin_initially_hidden");

    // 1) Simulate silent UE map-switch / AllocateTransformData LODInfo wipe on Munin!
    backend.sections[c_munin][10] = true;
    backend.sections[c_munin][11] = true;
    const size_t healed1 = rt.VerifyAndHealSectionVisibility(store, env, 1100); // Freshly bound (<4s) -> checked immediately
    Check(healed1 == 1 && backend.sections[c_munin][10] == false && backend.sections[c_munin][11] == false &&
              rt.TotalSectionHeals() == 1,
          "drift_map_switch_wipe_healed_immediately");

    // Second check right after with no drift -> 0 heals!
    const size_t healed2 = rt.VerifyAndHealSectionVisibility(store, env, 1150);
    Check(healed2 == 0, "drift_no_false_heals_when_clean");

    // Simulate SetSkeletalMesh post-event reset on Alf!
    backend.sections[c_alf][3] = true;
    backend.sections[c_alf][4] = true;
    rt.OnGameSkeletalMeshReset(c_alf, store, env);
    Check(backend.sections[c_alf][3] == false && backend.sections[c_alf][4] == false,
          "drift_set_skeletal_mesh_reset_heals_frame0");

    // Unregistered template with permanently empty LODInfo backs off to 600ms after 5 drifts
    backend.immutable_empty_lodinfo_comps.insert(c_unreg);
    Check(rt.OnComponentMeshBound(c_unreg, "/Game/Hero/SK_Alf", "SK_Alf", EntitySource::Npc, false, false, store, env, false, 2000),
          "drift_bind_unreg_template");
    for (uint64_t t = 2050; t <= 2250; t += 50) {
        rt.VerifyAndHealSectionVisibility(store, env, t); // 5 consecutive drifts -> enters 600ms backoff
    }
    const int writes_before_backoff = backend.sec_writes;
    Check(rt.VerifyAndHealSectionVisibility(store, env, 2400) == 0 && backend.sec_writes == writes_before_backoff,
          "drift_unregistered_template_respects_600ms_backoff");
    rt.OnComponentUnregistered(c_unreg);

    // 2) On-screen ONLY hotkey filtering (never scramble off-screen party members!)
    SpfInputRouter router;
    router.SetGlobalConfig(GlobalConfig::Defaults()); // default: hotkey_conflict_policy = all_active
    router.SetWindowFocused(true);

    // Case A: Only Munin on-screen, Alf off-screen -> NumPad1 toggles ONLY Munin!
    backend.on_screen_map[c_munin] = true;
    backend.on_screen_map[c_alf] = false;
    std::unordered_set<std::string> on_screen, pref_world;
    std::vector<std::string> off_screen;
    Check(rt.CollectOnScreenActiveModIds(on_screen, pref_world, &off_screen), "onscreen_supported");
    Check(on_screen.size() == 1 && on_screen.count("Munin_Mod") == 1 &&
              off_screen.size() == 1 && off_screen[0] == "Alf_Mod",
          "onscreen_only_munin_visible");
    auto kr1 = router.OnKeyEvent(ParseVirtualKeyName("NumPadOne"), true, kModNone, store, env, &on_screen, &pref_world);
    router.OnKeyEvent(ParseVirtualKeyName("NumPadOne"), false, kModNone, store, env, &on_screen, &pref_world);
    Check(kr1.consumed && !kr1.commands.empty() &&
              get_var("Munin_Mod", "$group_top") == 0.0 &&
              get_var("Alf_Mod", "$group_skirt") == 1.0,
          "onscreen_hotkey_toggles_only_munin_leaves_offscreen_alf_intact");

    // Case B: ZERO modded characters on-screen -> NumPad1 toggles NOTHING!
    backend.on_screen_map[c_munin] = false;
    backend.on_screen_map[c_alf] = false;
    Check(rt.CollectOnScreenActiveModIds(on_screen, pref_world, &off_screen), "onscreen_zero_supported");
    Check(on_screen.empty() && off_screen.size() == 2, "onscreen_zero_list");
    auto kr2 = router.OnKeyEvent(ParseVirtualKeyName("NumPadOne"), true, kModNone, store, env, &on_screen, &pref_world);
    router.OnKeyEvent(ParseVirtualKeyName("NumPadOne"), false, kModNone, store, env, &on_screen, &pref_world);
    Check(!kr2.consumed && kr2.commands.empty() &&
              get_var("Munin_Mod", "$group_top") == 0.0 &&
              get_var("Alf_Mod", "$group_skirt") == 1.0,
          "onscreen_zero_targets_skips_hotkey_completely");

    // Case C: BOTH Munin (is_player_pawn=true) & Alf (is_player_pawn=false) on-screen -> default all_active toggles BOTH!
    backend.on_screen_map[c_munin] = true;
    backend.on_screen_map[c_alf] = true;
    Check(rt.CollectOnScreenActiveModIds(on_screen, pref_world, &off_screen), "onscreen_both_supported");
    Check(on_screen.size() == 2 && pref_world.size() == 1 && pref_world.count("Munin_Mod") == 1,
          "onscreen_both_prefers_controlled_player_pawn");
    auto kr3 = router.OnKeyEvent(ParseVirtualKeyName("NumPadOne"), true, kModNone, store, env, &on_screen, &pref_world);
    router.OnKeyEvent(ParseVirtualKeyName("NumPadOne"), false, kModNone, store, env, &on_screen, &pref_world);
    Check(kr3.consumed &&
              get_var("Munin_Mod", "$group_top") == 1.0 &&
              get_var("Alf_Mod", "$group_skirt") == 0.0,
          "onscreen_both_all_active_toggles_all_onscreen_mods");

    // Case D: Red Vine Gambit / NPC solo on-screen (Munin off-screen, Alf on-screen) -> toggles ONLY Alf!
    backend.on_screen_map[c_munin] = false;
    backend.on_screen_map[c_alf] = true;
    Check(rt.CollectOnScreenActiveModIds(on_screen, pref_world, &off_screen), "onscreen_alf_only_supported");
    auto kr4 = router.OnKeyEvent(ParseVirtualKeyName("NumPadOne"), true, kModNone, store, env, &on_screen, &pref_world);
    router.OnKeyEvent(ParseVirtualKeyName("NumPadOne"), false, kModNone, store, env, &on_screen, &pref_world);
    Check(kr4.consumed &&
              get_var("Munin_Mod", "$group_top") == 1.0 &&
              get_var("Alf_Mod", "$group_skirt") == 1.0,
          "onscreen_solo_alf_toggled_cleanly");

    // 3) F11 Global Pause full reset (Sections + Morphs + AnimVars + Secondary PPABP!)
    Check(std::fabs(backend.morphs[c_munin]["ChestScale"] - 0.65f) < 1e-4f &&
              std::fabs(backend.anim_scalars[c_munin]["SpfBounce"] - 0.8) < 1e-4,
          "f11_pre_pause_morph_and_animvar_active");
    store.SetGlobalPaused(true);
    rt.ResyncAllComponents(store, env);
    Check(backend.sections[c_munin][10] == true && backend.sections[c_munin][11] == true &&
              std::fabs(backend.morphs[c_munin]["ChestScale"]) < 1e-4f &&
              std::fabs(backend.anim_scalars[c_munin]["SpfBounce"]) < 1e-4 &&
              std::fabs(backend.anim_vecs[c_munin]["SpfOffset"][0]) < 1e-4f &&
              backend.ppabp_destroyed >= 1,
          "f11_pause_restores_sections_zeros_morphs_animvars_and_clears_ppabp");
    store.SetGlobalPaused(false);
    rt.ResyncAllComponents(store, env);
    Check(backend.sections[c_munin][10] == false &&
              std::fabs(backend.morphs[c_munin]["ChestScale"] - 0.65f) < 1e-4f &&
              std::fabs(backend.anim_scalars[c_munin]["SpfBounce"] - 0.8) < 1e-4,
          "f11_unpause_reapplies_full_appearance");
}

struct LifecycleTestState {
    int orig_on_reg_calls = 0;
    int orig_on_unreg_calls = 0;
    int orig_set_skinned_calls = 0;
    int show_sec_calls = 0;
    int last_mat_id = -1;
    bool last_show = true;
    uint32_t skinned_asset_off = 0x200;
};
LifecycleTestState* g_lc_state = nullptr;

void __fastcall FakeOrigOnRegister(void* /*self*/) {
    if (g_lc_state) ++g_lc_state->orig_on_reg_calls;
}
void __fastcall FakeOrigOnUnregister(void* /*self*/) {
    if (g_lc_state) ++g_lc_state->orig_on_unreg_calls;
}
void __fastcall FakeOrigSetSkinned(void* self, void* new_mesh, bool /*b_reinit*/) {
    if (g_lc_state) {
        ++g_lc_state->orig_set_skinned_calls;
        FakeUe54Memory::Put<void*>(self, g_lc_state->skinned_asset_off, new_mesh);
    }
}
void __fastcall FakeLifecyclePE(void* /*uobj*/, void* /*ufunc*/, void* params) {
    if (!g_lc_state || !params) return;
    // ShowMaterialSection(MaterialID@0, SectionIndex@4, bShow@8, LODIndex@12)
    int32_t mat_id = 0;
    uint8_t b_show = 1;
    std::memcpy(&mat_id, params, 4);
    std::memcpy(&b_show, static_cast<const uint8_t*>(params) + 8, 1);
    ++g_lc_state->show_sec_calls;
    g_lc_state->last_mat_id = mat_id;
    g_lc_state->last_show = (b_show != 0);
}

void TestZeroPollingLifecycleVTableHooksAndEventDrivenRuntime() {
    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    prof.ffield_next = 0x18;
    prof.ffield_name = 0x20;
    prof.fprop_element_size = 0x34;
    prof.fprop_flags = 0x38;
    prof.fprop_offset_internal = 0x44;
    prof.vtable_process_event = 77;
    prof.skinned_mesh_asset = 0x200;

    FakeUe54Memory mem;
    void* gobjects = mem.AllocBlob(0x40);
    void* chunk_buf = mem.AllocBlob(128 * prof.fuobject_item_size);
    void** chunks_arr = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
    chunks_arr[0] = chunk_buf;
    FakeUe54Memory::Put<void*>(gobjects, prof.gobjects_objects_ptr, chunks_arr);
    FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements - 4, static_cast<int32_t>(prof.gobjects_chunk_size));
    FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements, 0);
    FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements + 4, 1);
    FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements + 8, 1);

    int32_t next_idx = 0;
    auto reg_obj = [&](void* o) {
        const int32_t idx = next_idx++;
        FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
        uint8_t* item = static_cast<uint8_t*>(chunk_buf) + static_cast<size_t>(idx) * prof.fuobject_item_size;
        FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
        FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
        FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, idx + 100);
        FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements, next_idx);
    };

    // Real x64 machine-code stubs matching UE 5.4 Shipping codegen!
    alignas(16) uint8_t stub_empty_void[8] = {0xC3, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC}; // ret
    alignas(16) uint8_t stub_ret_false[8]  = {0x32, 0xC0, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC}; // xor al,al; ret
    alignas(16) uint8_t stub_ret_true[8]   = {0xB0, 0x01, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC}; // mov al,1; ret
    alignas(16) uint8_t stub_nonempty_a[8] = {0x48, 0x83, 0xEC, 0x28, 0x48, 0x83, 0xC4, 0x28};
    alignas(16) uint8_t stub_nonempty_b[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x5B, 0xC3};
    alignas(16) uint8_t stub_nonempty_c[8] = {0x40, 0x55, 0x48, 0x83, 0xEC, 0x20, 0x5D, 0xC3};
    alignas(16) uint8_t stub_nonempty_d[8] = {0x40, 0x56, 0x48, 0x83, 0xEC, 0x20, 0x5E, 0xC3};
    alignas(16) uint8_t stub_nonempty_e[8] = {0x40, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x5F, 0xC3};
    alignas(16) uint8_t stub_nonempty_f[8] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0xC3, 0xCC, 0xCC};

    // Fake x64 UFunction thunks:
    //   execActivate -> call qword ptr [rax + 82*8]  (disp32 = 0x290)
    //   execSetSkinnedAssetAndUpdate -> call qword ptr [rax + 140*8] (disp32 = 0x460)
    constexpr uint32_t kVActivate = 82;
    constexpr uint32_t kVOnReg = 90;
    constexpr uint32_t kVOnUnreg = 91;
    constexpr uint32_t kVSetSkinned = 140;
    alignas(16) uint8_t thunk_activate[16] = {
        0x48, 0x8B, 0x01, 0xFF, 0x90, 0, 0, 0, 0, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC};
    const uint32_t disp_act = kVActivate * 8u;
    std::memcpy(thunk_activate + 5, &disp_act, 4);

    alignas(16) uint8_t thunk_set_skinned[16] = {
        0x48, 0x8B, 0x01, 0xFF, 0x90, 0, 0, 0, 0, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC};
    const uint32_t disp_ss = kVSetSkinned * 8u;
    std::memcpy(thunk_set_skinned + 5, &disp_ss, 4);

    // Build vtables for ActorComponent, SkinnedMeshComponent, SkeletalMeshComponent, and custom SPSkeletalMeshComponent
    void* vt_actor[180]{};
    void* vt_skinned[180]{};
    void* vt_skeletal[180]{};
    void* vt_custom[180]{};
    for (int i = 0; i < 180; ++i) {
        vt_actor[i] = stub_nonempty_a;
        vt_skinned[i] = stub_nonempty_a;
        vt_skeletal[i] = stub_nonempty_a;
        vt_custom[i] = stub_nonempty_a;
    }
    vt_actor[77] = vt_skinned[77] = vt_skeletal[77] = vt_custom[77] = reinterpret_cast<void*>(&FakeLifecyclePE);
    vt_actor[kVActivate] = stub_nonempty_b;

    // 5-slot UE 5.4 lockstep fingerprint at kVOnReg (90..94):
    vt_actor[kVOnReg] = stub_nonempty_b;
    vt_skinned[kVOnReg] = stub_nonempty_c;
    vt_skeletal[kVOnReg] = reinterpret_cast<void*>(&FakeOrigOnRegister);
    vt_custom[kVOnReg] = reinterpret_cast<void*>(&FakeOrigOnRegister);

    vt_actor[kVOnUnreg] = stub_nonempty_d;
    vt_skinned[kVOnUnreg] = stub_nonempty_e;
    vt_skeletal[kVOnUnreg] = reinterpret_cast<void*>(&FakeOrigOnUnregister);
    vt_custom[kVOnUnreg] = reinterpret_cast<void*>(&FakeOrigOnUnregister);

    vt_actor[kVOnReg + 2] = stub_empty_void;   // UActorComponent::PrecachePSOs() {}
    vt_skinned[kVOnReg + 2] = stub_nonempty_f; // UPrimitiveComponent::PrecachePSOs() override
    vt_skeletal[kVOnReg + 2] = stub_nonempty_f;
    vt_custom[kVOnReg + 2] = stub_nonempty_f;

    vt_actor[kVOnReg + 3] = stub_ret_false;    // UActorComponent::ShouldCreateRenderState() { return false; }
    vt_skinned[kVOnReg + 3] = stub_ret_true;   // USceneComponent::ShouldCreateRenderState() { return true; }
    vt_skeletal[kVOnReg + 3] = stub_ret_true;
    vt_custom[kVOnReg + 3] = stub_ret_true;

    vt_actor[kVOnReg + 4] = stub_nonempty_a;
    vt_skinned[kVOnReg + 4] = stub_nonempty_f; // CreateRenderState_Concurrent override
    vt_skeletal[kVOnReg + 4] = stub_nonempty_f;
    vt_custom[kVOnReg + 4] = stub_nonempty_f;

    vt_skinned[kVSetSkinned] = stub_nonempty_c;
    vt_skeletal[kVSetSkinned] = reinterpret_cast<void*>(&FakeOrigSetSkinned);
    vt_custom[kVSetSkinned] = reinterpret_cast<void*>(&FakeOrigSetSkinned);

    // Create UClass hierarchy: ActorComponent -> SkinnedMeshComponent -> SkeletalMeshComponent -> SPSkeletalMeshComponent
    void* cls_cls = mem.MakeObject(prof, nullptr, nullptr, "Class");
    void* cls_actor = mem.MakeObject(prof, cls_cls, nullptr, "ActorComponent");
    void* cls_sk = mem.MakeObject(prof, cls_cls, nullptr, "SkinnedMeshComponent");
    FakeUe54Memory::Put<void*>(cls_sk, prof.ustruct_super, cls_actor);
    void* cls_skel = mem.MakeObject(prof, cls_cls, nullptr, "SkeletalMeshComponent");
    FakeUe54Memory::Put<void*>(cls_skel, prof.ustruct_super, cls_sk);
    void* cls_custom = mem.MakeObject(prof, cls_cls, nullptr, "SPSkeletalMeshComponent");
    FakeUe54Memory::Put<void*>(cls_custom, prof.ustruct_super, cls_skel);

    // Attach Activate & SetSkinnedAssetAndUpdate & ShowMaterialSection UFunctions
    void* fn_act = mem.MakeFunction(prof, cls_actor, "Activate", nullptr, 0);
    FakeUe54Memory::Put<void*>(fn_act, prof.ufunc_native_ptr, thunk_activate);
    FakeUe54Memory::Put<void*>(cls_actor, prof.ustruct_children, fn_act);

    void* p_sh_lod = mem.MakeProp(prof, "LODIndex", 12, 4, 0x80ULL);
    void* p_sh_b = mem.MakeProp(prof, "bShow", 8, 1, 0x80ULL, p_sh_lod);
    void* p_sh_sec = mem.MakeProp(prof, "SectionIndex", 4, 4, 0x80ULL, p_sh_b);
    void* p_sh_mat = mem.MakeProp(prof, "MaterialID", 0, 4, 0x80ULL, p_sh_sec);
    void* fn_show_sec = mem.MakeFunction(prof, cls_sk, "ShowMaterialSection", p_sh_mat, 16);
    void* fn_set_sk = mem.MakeFunction(prof, cls_sk, "SetSkinnedAssetAndUpdate", nullptr, 16, fn_show_sec);
    FakeUe54Memory::Put<void*>(fn_set_sk, prof.ufunc_native_ptr, thunk_set_skinned);
    FakeUe54Memory::Put<void*>(cls_sk, prof.ustruct_children, fn_set_sk);

    // Create CDOs (including game-custom subclass CDO!)
    void* cdo_actor = mem.MakeObject(prof, cls_actor, nullptr, "Default__ActorComponent");
    void* cdo_sk = mem.MakeObject(prof, cls_sk, nullptr, "Default__SkinnedMeshComponent");
    void* cdo_skel = mem.MakeObject(prof, cls_skel, nullptr, "Default__SkeletalMeshComponent");
    void* cdo_custom = mem.MakeObject(prof, cls_custom, nullptr, "Default__SPSkeletalMeshComponent");
    FakeUe54Memory::Put<void*>(cdo_actor, prof.uobj_vtable, vt_actor);
    FakeUe54Memory::Put<void*>(cdo_sk, prof.uobj_vtable, vt_skinned);
    FakeUe54Memory::Put<void*>(cdo_skel, prof.uobj_vtable, vt_skeletal);
    FakeUe54Memory::Put<void*>(cdo_custom, prof.uobj_vtable, vt_custom);

    // Mesh assets
    void* pkg_hero = mem.MakeObject(prof, nullptr, nullptr, "/Game/Hero/SK_ZeroPoll");
    void* sk_hero_asset = mem.MakeObject(prof, nullptr, pkg_hero, "SK_ZeroPoll");
    void* hero_actor = mem.MakeObject(prof, cls_cls, nullptr, "BP_Hero_RedVine");

    for (void* o : {cls_cls, cls_actor, cls_sk, cls_skel, cls_custom,
                    cdo_actor, cdo_sk, cdo_skel, cdo_custom, pkg_hero, sk_hero_asset, hero_actor}) {
        reg_obj(o);
    }

    mem.RegisterReflectionMetadataInGObjects(prof, gobjects, 128, &next_idx);

    Ue54SymbolTable syms;
    syms.gnames = &mem.name_pool;
    syms.gobjects = gobjects;
    syms.process_event = &FakeLifecyclePE;

    SpfUe54LiveBridge bridge;
    bridge.Configure(prof, syms);

    const char* kZeroPollIni = R"(
[Mod]
format=1
id=ZeroPollMod
name=ZeroPoll

[TargetMesh]
meshes=/Game/Hero/SK_ZeroPoll

[ToggleGroupCoat]
id=coat
label=Coat
managed=7
default=1
state.0.label=Show
state.0.hide=
state.1.label=Hide
state.1.hide=7
)";
    IniDocument doc;
    ModProgram prog;
    Check(ParseIniText(kZeroPollIni, "ZeroPoll/mod.ini", doc) && CompileModProgramFromIni(doc, "ZeroPoll", prog),
          "lc_compile_mod");
    SpfStateStore store;
    store.PublishGeneration({prog});
    SpfUeRuntime rt;
    rt.SetBackend(&bridge);
    SpfUiOrchestrator ui_orch;
    GlobalConfig cfg = GlobalConfig::Defaults();
    std::recursive_mutex rt_mu;
    LiveBridgeContext lctx{store, rt, ui_orch, cfg, &rt_mu};

    SpfUe54ClassVTableHooker hooker;
    hooker.SetCustomMemoryOps(
        [](const void* addr, size_t) { return addr != nullptr; },
        [](void** vt, size_t idx, void* rep, void** out_orig) {
            if (!vt) return false;
            if (out_orig) *out_orig = vt[idx];
            vt[idx] = rep;
            return true;
        });

    Ue54DiscoveredCdos cdos;
    const auto rep = hooker.VerifyAndDiscover(bridge, cdos);
    const bool lc_ok = rep.gobjects_valid && cdos.vtable_on_register == kVOnReg &&
                       cdos.vtable_on_unregister == kVOnUnreg &&
                       cdos.vtable_set_skinned_asset_and_update == kVSetSkinned &&
                       cdos.skinned_subclass_cdos.size() >= 3;
    if (!lc_ok) {
        std::printf("  [DIAG lc] gobj=%d on_reg=%u on_unreg=%u set_sk=%u sub=%zu\n",
                    rep.gobjects_valid ? 1 : 0, cdos.vtable_on_register, cdos.vtable_on_unregister,
                    cdos.vtable_set_skinned_asset_and_update, cdos.skinned_subclass_cdos.size());
    }
    Check(lc_ok, "lc_auto_calibrated_on_register_on_unregister_set_skinned_and_subclasses");

    hooker.InstallHooksForDiscoveredCdos(cdos, &bridge, &lctx);
    Check(hooker.HasFullLifecycleHooks() && hooker.HasSetSkinnedAssetHook() &&
              hooker.LifecycleHookedVTableCount() == 3,
          "lc_installed_lifecycle_hooks_on_all_mesh_vtables");

    // Spawn a BRAND NEW custom-subclass component AFTER hooks installed — NEVER call TickLiveComponentDiscovery!
    LifecycleTestState lc_state;
    lc_state.skinned_asset_off = prof.skinned_mesh_asset;
    g_lc_state = &lc_state;

    void* new_comp = mem.MakeObject(prof, cls_custom, hero_actor, "BodyMesh_NewMode", 0x300);
    FakeUe54Memory::Put<void*>(new_comp, prof.uobj_vtable, vt_custom);
    FakeUe54Memory::Put<void*>(new_comp, prof.skinned_mesh_asset, sk_hero_asset);
    reg_obj(new_comp);
    const UeComponentHandle comp_h = reinterpret_cast<UeComponentHandle>(new_comp);

    // 1) Engine calls OnRegister() -> Frame-0 bind + hidden section applied with ZERO GUObjectArray scan!
    using OnRegFn = void(__fastcall*)(void*);
    reinterpret_cast<OnRegFn>(vt_custom[kVOnReg])(new_comp);
    Check(lc_state.orig_on_reg_calls == 1 && rt.IsComponentManaged(comp_h) &&
              hooker.TrackedLiveComponentCount() == 1 && hooker.OnRegisterEvents() == 1 &&
              lc_state.show_sec_calls >= 1 && lc_state.last_mat_id == 7 && lc_state.last_show == false,
          "lc_on_register_binds_and_hides_frame0_with_zero_polling");

    // 2) Engine calls SetSkinnedAssetAndUpdate(new_mesh, true) -> immediately re-applies Frame-0 appearance!
    const int prev_show_calls = lc_state.show_sec_calls;
    using SetSkFn = void(__fastcall*)(void*, void*, bool);
    reinterpret_cast<SetSkFn>(vt_custom[kVSetSkinned])(new_comp, sk_hero_asset, true);
    Check(lc_state.orig_set_skinned_calls == 1 && hooker.SetSkinnedAssetEvents() == 1 &&
              lc_state.show_sec_calls > prev_show_calls,
          "lc_set_skinned_asset_reapplies_frame0_immediately");

    // 2b) Back-to-back OnRegister(<50ms) for the exact same component & asset debounces duplicate reapply!
    const int calls_after_set = lc_state.show_sec_calls;
    reinterpret_cast<OnRegFn>(vt_custom[kVOnReg])(new_comp);
    Check(lc_state.orig_on_reg_calls == 2 && lc_state.show_sec_calls == calls_after_set,
          "lc_immediate_on_register_after_set_skinned_debounces_duplicate_reapply");

    // 3) Engine calls OnUnregister() -> immediately unregisters component & evicts caches in O(1)!
    using OnUnregFn = void(__fastcall*)(void*);
    reinterpret_cast<OnUnregFn>(vt_custom[kVOnUnreg])(new_comp);
    Check(lc_state.orig_on_unreg_calls == 1 && !rt.IsComponentManaged(comp_h) &&
              hooker.TrackedLiveComponentCount() == 0 && hooker.OnUnregisterEvents() == 1,
          "lc_on_unregister_cleans_up_immediately_o1");

    // 3b) Lock-free Positive Mod Short-Name Whitelist (1st-sight skip!) + FName verdict cache + ABA GC-reuse safety!
    {
        void* npc_pkg = mem.MakeObject(prof, nullptr, nullptr, "/Game/CharRes/NPC/SK_CityCrowd_01", 0x60);
        void* sk_npc_asset = mem.MakeObject(prof, nullptr, npc_pkg, "SK_CityCrowd_01", 0x80);
        reg_obj(npc_pkg);
        reg_obj(sk_npc_asset);

        void* npc_comp1 = mem.MakeObject(prof, cls_custom, hero_actor, "CrowdMesh_1", 0x300);
        void* npc_comp2 = mem.MakeObject(prof, cls_custom, hero_actor, "CrowdMesh_2", 0x300);
        FakeUe54Memory::Put<void*>(npc_comp1, prof.uobj_vtable, vt_custom);
        FakeUe54Memory::Put<void*>(npc_comp1, prof.skinned_mesh_asset, sk_npc_asset);
        FakeUe54Memory::Put<void*>(npc_comp2, prof.uobj_vtable, vt_custom);
        FakeUe54Memory::Put<void*>(npc_comp2, prof.skinned_mesh_asset, sk_npc_asset);
        reg_obj(npc_comp1);
        reg_obj(npc_comp2);

        Check(hooker.IsModWhitelistActive() &&
                  hooker.ShouldFastSkipAssetLockFree(sk_npc_asset) &&
                  hooker.ShouldFastSkipPreHookAssetLockFree(sk_npc_asset),
              "lc_positive_mod_whitelist_rejects_unmodded_npc_on_first_sight");

        // VERY FIRST sight of unmodded NPC asset skips OnRegister lock-free (ZERO OnRegisterEvents increase!)
        const uint64_t reg_ev_0 = hooker.OnRegisterEvents();
        const uint64_t reg_skip_0 = hooker.OnRegisterFastSkips();
        const uint64_t pre_skip_0 = hooker.PreHookFastSkips();
        reinterpret_cast<OnRegFn>(vt_custom[kVOnReg])(npc_comp1);
        Check(hooker.OnRegisterEvents() == reg_ev_0 &&
                  hooker.OnRegisterFastSkips() == reg_skip_0 + 1 &&
                  hooker.PreHookFastSkips() >= pre_skip_0 + 1 &&
                  hooker.TrackedLiveComponentCount() == 0 &&
                  hooker.CollectLiveMeshEntries(bridge, rt, true, false).empty(),
              "lc_unmodded_npc_first_sight_fast_skipped_and_excluded_from_mods_only_inspector");

        // Second sight hits L1 FName::ComparisonIndex verdict cache and skips OnRegister / SetSkinned / OnUnregister!
        const uint64_t reg_ev_before = hooker.OnRegisterEvents();
        const uint64_t unreg_ev_before = hooker.OnUnregisterEvents();
        const uint64_t set_ev_before = hooker.SetSkinnedAssetEvents();
        const uint64_t reg_skip_before = hooker.OnRegisterFastSkips();
        const uint64_t unreg_skip_before = hooker.OnUnregisterFastSkips();
        const uint64_t set_skip_before = hooker.SetSkinnedFastSkips();
        const uint64_t pre_skip_before = hooker.PreHookFastSkips();

        reinterpret_cast<OnRegFn>(vt_custom[kVOnReg])(npc_comp2);
        reinterpret_cast<SetSkFn>(vt_custom[kVSetSkinned])(npc_comp2, sk_npc_asset, true);
        reinterpret_cast<OnUnregFn>(vt_custom[kVOnUnreg])(npc_comp2);

        Check(hooker.OnRegisterEvents() == reg_ev_before &&
                  hooker.OnUnregisterEvents() == unreg_ev_before &&
                  hooker.SetSkinnedAssetEvents() == set_ev_before &&
                  hooker.OnRegisterFastSkips() == reg_skip_before + 1 &&
                  hooker.SetSkinnedFastSkips() == set_skip_before + 1 &&
                  hooker.OnUnregisterFastSkips() == unreg_skip_before + 1 &&
                  hooker.PreHookFastSkips() >= pre_skip_before + 2,
              "lc_lock_free_whitelist_fast_skips_all_lifecycle_hooks");

        // InvalidateNegativeAssetCache() bumps both epochs in O(1) without breaking positive whitelist!
        hooker.InvalidateNegativeAssetCache();
        Check(!hooker.IsRejectedAssetLockFree(sk_npc_asset) &&
                  hooker.ShouldFastSkipAssetLockFree(sk_npc_asset),
              "lc_invalidate_cache_bumps_epoch_and_keeps_whitelist_valid");

        // Simulate UE GC reusing the EXACT same pointer with a modded FName ("SK_ZeroPoll"):
        // live FName changes -> whitelist immediately returns false (NOT skipped) and binds cleanly!
        const UeFName hero_fname = *reinterpret_cast<const UeFName*>(
            reinterpret_cast<const uint8_t*>(sk_hero_asset) + prof.uobj_name);
        void* hero_outer = *reinterpret_cast<void* const*>(
            reinterpret_cast<const uint8_t*>(sk_hero_asset) + prof.uobj_outer);
        FakeUe54Memory::Put<UeFName>(sk_npc_asset, prof.uobj_name, hero_fname);
        FakeUe54Memory::Put<void*>(sk_npc_asset, prof.uobj_outer, hero_outer);
        reg_obj(sk_npc_asset);

        Check(!hooker.ShouldFastSkipAssetLockFree(sk_npc_asset), "lc_whitelist_aba_fname_mismatch_misses");
        const UeComponentHandle npc2_h = reinterpret_cast<UeComponentHandle>(npc_comp2);
        reinterpret_cast<OnRegFn>(vt_custom[kVOnReg])(npc_comp2);
        Check(rt.IsComponentManaged(npc2_h) && hooker.TrackedLiveComponentCount() == 1,
              "lc_aba_reused_address_with_modded_fname_binds_cleanly");
        reinterpret_cast<OnUnregFn>(vt_custom[kVOnUnreg])(npc_comp2);
        Check(!rt.IsComponentManaged(npc2_h) && hooker.TrackedLiveComponentCount() == 0,
              "lc_aba_bound_component_unregisters_cleanly");
    }

    // 4) UninstallAll cleanly restores all lifecycle & PE vtable pointers!
    hooker.UninstallAll();
    Check(vt_custom[kVOnReg] == reinterpret_cast<void*>(&FakeOrigOnRegister) &&
              vt_custom[kVOnUnreg] == reinterpret_cast<void*>(&FakeOrigOnUnregister) &&
              vt_custom[kVSetSkinned] == reinterpret_cast<void*>(&FakeOrigSetSkinned) &&
              vt_custom[77] == reinterpret_cast<void*>(&FakeLifecyclePE),
          "lc_uninstall_restores_all_vtable_slots_cleanly");

    // 5) Verify zero-idle state helpers (SerializePersistedState + AnyActiveSpringOrInteract + HasBoundPointerConsumer)
    Check(!store.AnyActiveSpringOrInteract() && !rt.HasBoundPointerConsumer(store) &&
              store.SerializePersistedState().find("[Meta]") != std::string::npos,
          "lc_idle_helpers_and_async_state_serialization");

    g_lc_state = nullptr;
}

struct AlfTestPeState {
    void* widget = nullptr;
    void* pp = nullptr;
    void* target = nullptr;
    bool mounted = false;
    bool disabled = false;
    int created = 0;
    int photo_mode = 0;
    int opened = 0;
    int pp_writes = 0;
    const Ue54ReflectionReader* refl = nullptr;
    bool was_recently_rendered = false;
    bool is_visible = true;
    bool owner_hidden = false;
    std::vector<std::tuple<void*, int32_t, void*>> set_mat_calls;
    std::vector<std::tuple<void*, std::string, float>> set_scalar_calls;
    std::unordered_map<void*, void*> comp_to_mid;
};

AlfTestPeState* g_alf_pe = nullptr;

void __fastcall AlfTestFakePE(void* uobj, void* ufunc, void* params) {
    if (!g_alf_pe || !g_alf_pe->refl || !ufunc) return;
    const std::string fn = g_alf_pe->refl->GetObjectName(ufunc);
    const auto ps = g_alf_pe->refl->EnumerateFunctionParams(ufunc);
    auto& state = *g_alf_pe;
    if (fn == "Create" || fn == "GetPostProcessInstance") {
        if (fn == "Create") ++state.created;
        for (const auto& p : ps) if (p.is_return_param)
            Ue54ReflectionReader::WritePtrParam(params, p, fn == "Create" ? state.widget : state.pp);
    } else if (fn == "IsInViewport" || fn == "GetDisablePostProcessBlueprint") {
        for (const auto& p : ps) if (p.is_return_param)
            Ue54ReflectionReader::WriteBoolParam(params, p, fn == "IsInViewport" ? state.mounted : state.disabled);
    } else if (fn == "SetDisablePostProcessBlueprint") {
        ++state.pp_writes;
        state.disabled = Ue54ReflectionReader::ReadBoolParam(params, ps.front());
    } else if (fn == "SetObjectPropertyByName" || fn == "SetIntPropertyByName") {
        void* obj = Ue54ReflectionReader::ReadPtrParam(params, ps[0]);
        const auto name = Ue54ReflectionReader::ReadStringOrNameParam(params, ps[1], *state.refl);
        uint32_t off = 0;
        if (obj && state.refl->FindPropertyOffset(obj, name, off)) {
            if (fn == "SetObjectPropertyByName") {
                state.target = Ue54ReflectionReader::ReadPtrParam(params, ps[2]);
                FakeUe54Memory::Put<void*>(obj, off, state.target);
            } else {
                int v = static_cast<int>(Ue54ReflectionReader::ReadIntParam(params, ps[2]));
                if (name == "PhotoModeOn") state.photo_mode = v;
                FakeUe54Memory::Put<int>(obj, off, v);
            }
        }
    } else if (fn == "AddToViewport") {
        state.mounted = state.target != nullptr;
    } else if (fn == "RemoveFromParent" || fn == "ClosePanel" || fn == "ForceRemove") {
        state.mounted = false;
    } else if (fn == "OpenFromTab" && state.mounted) {
        ++state.opened;
    } else if (fn == "IsVisible") {
        for (const auto& p : ps) if (p.is_return_param) Ue54ReflectionReader::WriteBoolParam(params, p, g_alf_pe->is_visible);
    } else if (fn == "IsHidden") {
        for (const auto& p : ps) if (p.is_return_param) Ue54ReflectionReader::WriteBoolParam(params, p, g_alf_pe->owner_hidden);
    } else if (fn == "WasRecentlyRendered") {
        for (const auto& p : ps) if (p.is_return_param) Ue54ReflectionReader::WriteBoolParam(params, p, g_alf_pe->was_recently_rendered);
    } else if (fn == "SetMaterial") {
        int32_t slot = -1;
        void* mat = nullptr;
        for (const auto& p : ps) {
            if (p.name == "ElementIndex") slot = static_cast<int32_t>(Ue54ReflectionReader::ReadIntParam(params, p));
            else if (p.name == "Material") mat = Ue54ReflectionReader::ReadPtrParam(params, p);
        }
        g_alf_pe->set_mat_calls.emplace_back(uobj, slot, mat);
    } else if (fn == "CreateDynamicMaterialInstance") {
        void* mid = g_alf_pe->comp_to_mid.count(uobj) ? g_alf_pe->comp_to_mid[uobj] : nullptr;
        for (const auto& p : ps) if (p.is_return_param) Ue54ReflectionReader::WritePtrParam(params, p, mid);
    } else if (fn == "SetScalarParameterValue") {
        std::string pname;
        float val = 0.0f;
        for (const auto& p : ps) {
            if (p.name == "ParameterName") pname = Ue54ReflectionReader::ReadStringOrNameParam(params, p, *g_alf_pe->refl);
            else if (p.name == "Value") val = static_cast<float>(Ue54ReflectionReader::ReadFloatOrDoubleParam(params, p));
        }
        g_alf_pe->set_scalar_calls.emplace_back(uobj, pname, val);
    }
}

void TestHitLogicRefinementsAndAlfAtelierCompat() {
    // 1) Two-pass SpfStateStore::MatchMesh: exact full UE path strictly beats colliding short_name!
    {
        IniDocument doc_short, doc_exact;
        ModProgram prog_short, prog_exact;
        const char* kShortIni =
            "[Mod]\nformat=1\nid=ShortMod\nname=Short\n"
            "[TargetMesh]\nmesh_names=SK_SharedBody\n"
            "[ToggleGroupA]\nid=a\nlabel=A\nmanaged=0\ndefault=0\nstate.0.label=Show\nstate.0.hide=\nstate.1.label=Hide\nstate.1.hide=0\n";
        const char* kExactIni =
            "[Mod]\nformat=1\nid=ExactMod\nname=Exact\n"
            "[TargetMesh]\nmeshes=/Game/Hero/Alpha/SK_SharedBody\n"
            "[ToggleGroupA]\nid=a\nlabel=A\nmanaged=0\ndefault=0\nstate.0.label=Show\nstate.0.hide=\nstate.1.label=Hide\nstate.1.hide=0\n";
        Check(ParseIniText(kShortIni, "short.ini", doc_short) && CompileModProgramFromIni(doc_short, "short", prog_short) &&
                  ParseIniText(kExactIni, "exact.ini", doc_exact) && CompileModProgramFromIni(doc_exact, "exact", prog_exact),
              "hit_compile_two_pass_mods");

        SpfStateStore st;
        st.PublishGeneration({prog_short, prog_exact});

        const auto m_exact = st.MatchMesh("/Game/Hero/Alpha/SK_SharedBody", "SK_SharedBody");
        Check(m_exact.size() == 1 && m_exact[0]->mod_id == "ExactMod",
              "hit_two_pass_exact_path_beats_short_name");

        const auto m_fallback = st.MatchMesh("/Game/Npc/Beta/SK_SharedBody", "SK_SharedBody");
        Check(m_fallback.size() == 1 && m_fallback[0]->mod_id == "ShortMod",
              "hit_two_pass_short_name_fallback_when_no_exact_match");
    }

    // 2) decode_vcall_from_ufunc picks LAST validated virtual call + O(1) asset cache + strict IsComponentOnScreen + AlfAtelier MID/Slider mirror
    {
        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        prof.ffield_next = 0x18;
        prof.ffield_name = 0x20;
        prof.fprop_element_size = 0x34;
        prof.fprop_flags = 0x38;
        prof.fprop_offset_internal = 0x44;
        prof.skinned_mesh_asset = 0x268;

        FakeUe54Memory mem;
        void* gobjects = mem.AllocBlob(0x40);
        void* chunk0 = mem.AllocBlob(128 * prof.fuobject_item_size);
        void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
        chunk_table[0] = chunk0;
        FakeUe54Memory::Put<void*>(gobjects, prof.gobjects_objects_ptr, chunk_table);
        FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements - 4, static_cast<int32_t>(prof.gobjects_chunk_size));
        FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements, 0);
        FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements + 4, 1);
        FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements + 8, 1);

        int32_t next_idx = 0;
        auto reg_obj = [&](void* o) {
            const int32_t idx = next_idx++;
            FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
            uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
            FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
            FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0);
            FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, idx + 500);
            FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements, next_idx);
        };

        // Thunk with an earlier helper call (slot 75) followed by REAL SetSkinnedAssetAndUpdate (slot 142) followed by 0xCC padding + bogus slot 145!
        constexpr uint32_t kEarlierHelperSlot = 75;
        constexpr uint32_t kRealSetSkinnedSlot = 142;
        constexpr uint32_t kAfterPaddingSlot = 145;
        alignas(16) uint8_t thunk_multi[32]{};
        // call [rax + 75*8]
        thunk_multi[0] = 0xFF; thunk_multi[1] = 0x90;
        uint32_t d1 = kEarlierHelperSlot * 8u; std::memcpy(thunk_multi + 2, &d1, 4);
        // call [rax + 142*8]
        thunk_multi[6] = 0xFF; thunk_multi[7] = 0x90;
        uint32_t d2 = kRealSetSkinnedSlot * 8u; std::memcpy(thunk_multi + 8, &d2, 4);
        // ret; int3; int3; (inter-function padding!)
        thunk_multi[12] = 0xC3; thunk_multi[13] = 0xCC; thunk_multi[14] = 0xCC;
        // Next function in .text: call [rax + 145*8] -> MUST NOT be picked!
        thunk_multi[15] = 0xFF; thunk_multi[16] = 0x90;
        uint32_t d3 = kAfterPaddingSlot * 8u; std::memcpy(thunk_multi + 17, &d3, 4);

        static uint8_t stub_a[8] = {0x90, 0x90, 0xC3};
        static uint8_t stub_b[8] = {0x48, 0x89, 0xC8, 0xC3};
        static uint8_t stub_c[8] = {0x48, 0x85, 0xC9, 0xC3};

        void* vt_sk[160]{};
        void* vt_skel[160]{};
        void* vt_mid[160]{};
        for (int i = 0; i < 160; ++i) { vt_sk[i] = stub_a; vt_skel[i] = stub_a; vt_mid[i] = stub_a; }
        vt_sk[77] = vt_skel[77] = vt_mid[77] = reinterpret_cast<void*>(&AlfTestFakePE);
        vt_sk[kEarlierHelperSlot] = stub_b; vt_skel[kEarlierHelperSlot] = stub_c;
        vt_sk[kRealSetSkinnedSlot] = stub_b; vt_skel[kRealSetSkinnedSlot] = stub_c;
        vt_sk[kAfterPaddingSlot] = stub_b; vt_skel[kAfterPaddingSlot] = stub_c;

        void* cls_cls = mem.MakeObject(prof, nullptr, nullptr, "Class");
        void* cls_sk = mem.MakeObject(prof, cls_cls, nullptr, "SkinnedMeshComponent");
        void* cls_skel = mem.MakeObject(prof, cls_cls, nullptr, "SkeletalMeshComponent");
        FakeUe54Memory::Put<void*>(cls_skel, prof.ustruct_super, cls_sk);
        void* cls_mid = mem.MakeObject(prof, cls_cls, nullptr, "MaterialInstanceDynamic");
        void* cls_mi = mem.MakeObject(prof, cls_cls, nullptr, "MaterialInstanceConstant");
        void* cls_actor = mem.MakeObject(prof, cls_cls, nullptr, "BP_PreviewActor");

        // Parent FProperty on MaterialInstanceDynamic at offset 0x60!
        void* p_mid_parent = mem.MakeProp(prof, "Parent", 0x60, 8, 0);
        FakeUe54Memory::Put<void*>(cls_mid, prof.ustruct_child_properties, p_mid_parent);

        // Functions on SkinnedMeshComponent: SetSkinnedAssetAndUpdate, ShowMaterialSection, IsVisible, WasRecentlyRendered, SetMaterial, CreateDynamicMaterialInstance
        void* p_vis_ret = mem.MakeProp(prof, "ReturnValue", 0, 1, 0x480ULL);
        void* fn_is_vis = mem.MakeFunction(prof, cls_sk, "IsVisible", p_vis_ret, 8);
        void* p_rec_ret = mem.MakeProp(prof, "ReturnValue", 4, 1, 0x480ULL);
        void* p_rec_tol = mem.MakeProp(prof, "Tolerance", 0, 4, 0x80ULL, p_rec_ret);
        void* fn_was_rec = mem.MakeFunction(prof, cls_sk, "WasRecentlyRendered", p_rec_tol, 8, fn_is_vis);
        void* p_sm_mat = mem.MakeProp(prof, "Material", 8, 8, 0x80ULL);
        void* p_sm_idx = mem.MakeProp(prof, "ElementIndex", 0, 4, 0x80ULL, p_sm_mat);
        void* fn_set_mat = mem.MakeFunction(prof, cls_sk, "SetMaterial", p_sm_idx, 16, fn_was_rec);
        void* p_cdmi_ret = mem.MakeProp(prof, "ReturnValue", 16, 8, 0x480ULL);
        void* p_cdmi_src = mem.MakeProp(prof, "SourceMaterial", 8, 8, 0x80ULL, p_cdmi_ret);
        void* p_cdmi_idx = mem.MakeProp(prof, "ElementIndex", 0, 4, 0x80ULL, p_cdmi_src);
        void* fn_cdmi = mem.MakeFunction(prof, cls_sk, "CreateDynamicMaterialInstance", p_cdmi_idx, 24, fn_set_mat);
        void* p_sh_b = mem.MakeProp(prof, "bShow", 4, 1, 0x80ULL);
        void* p_sh_m = mem.MakeProp(prof, "MaterialID", 0, 4, 0x80ULL, p_sh_b);
        void* fn_show = mem.MakeFunction(prof, cls_sk, "ShowMaterialSection", p_sh_m, 8, fn_cdmi);
        void* fn_set_sk = mem.MakeFunction(prof, cls_sk, "SetSkinnedAssetAndUpdate", nullptr, 16, fn_show);
        FakeUe54Memory::Put<void*>(fn_set_sk, prof.ufunc_native_ptr, thunk_multi);
        FakeUe54Memory::Put<void*>(cls_sk, prof.ustruct_children, fn_set_sk);

        void* p_hid_ret = mem.MakeProp(prof, "ReturnValue", 0, 1, 0x480ULL);
        void* fn_is_hid = mem.MakeFunction(prof, cls_actor, "IsHidden", p_hid_ret, 8);
        FakeUe54Memory::Put<void*>(cls_actor, prof.ustruct_children, fn_is_hid);

        void* p_sc_val = mem.MakeProp(prof, "Value", 8, 4, 0x80ULL);
        void* p_sc_nm = mem.MakeProp(prof, "ParameterName", 0, 8, 0x80ULL, p_sc_val);
        void* fn_set_sc = mem.MakeFunction(prof, cls_mid, "SetScalarParameterValue", p_sc_nm, 16);
        FakeUe54Memory::Put<void*>(cls_mid, prof.ustruct_children, fn_set_sc);

        void* cdo_sk = mem.MakeObject(prof, cls_sk, nullptr, "Default__SkinnedMeshComponent");
        void* cdo_skel = mem.MakeObject(prof, cls_skel, nullptr, "Default__SkeletalMeshComponent");
        void* cdo_mid = mem.MakeObject(prof, cls_mid, nullptr, "Default__MaterialInstanceDynamic");
        FakeUe54Memory::Put<void*>(cdo_sk, prof.uobj_vtable, vt_sk);
        FakeUe54Memory::Put<void*>(cdo_skel, prof.uobj_vtable, vt_skel);
        FakeUe54Memory::Put<void*>(cdo_mid, prof.uobj_vtable, vt_mid);

        // Assets: unmodded weapon mesh, Alf mesh, Knit MI, Trans MI
        void* pkg_wpn = mem.MakeObject(prof, nullptr, nullptr, "/Game/Weapons/SK_Sword01");
        void* sk_wpn = mem.MakeObject(prof, nullptr, pkg_wpn, "SK_Sword01");
        void* pkg_alf = mem.MakeObject(prof, nullptr, nullptr, "/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01");
        void* sk_alf = mem.MakeObject(prof, nullptr, pkg_alf, "SK_AlfDefault_C_Body01");
        void* pkg_knit = mem.MakeObject(prof, nullptr, nullptr, "/Game/Mods/AlfAtelier/Materials/MI_AlfAtelier_FullSilk_Knit");
        void* mi_knit = mem.MakeObject(prof, cls_mi, pkg_knit, "MI_AlfAtelier_FullSilk_Knit");
        void* pkg_trans = mem.MakeObject(prof, nullptr, nullptr, "/Game/Mods/AlfAtelier/Materials/MI_AlfAtelier_FullSilk_Trans");
        void* mi_trans = mem.MakeObject(prof, cls_mi, pkg_trans, "MI_AlfAtelier_FullSilk_Trans");

        void* preview_actor = mem.MakeObject(prof, cls_actor, nullptr, "BP_CharShow_Alf");
        for (void* o : {cls_cls, cls_sk, cls_skel, cls_mid, cls_mi, cls_actor,
                        cdo_sk, cdo_skel, cdo_mid, pkg_wpn, sk_wpn, pkg_alf, sk_alf,
                        pkg_knit, mi_knit, pkg_trans, mi_trans, preview_actor}) {
            reg_obj(o);
        }

        const UeFName fn_sheer = mem.AllocName("Opacity Translucent Value");

        mem.RegisterReflectionMetadataInGObjects(prof, gobjects, 128, &next_idx);

        Ue54SymbolTable syms;
        syms.gnames = &mem.name_pool;
        syms.gobjects = gobjects;
        syms.process_event = &AlfTestFakePE;

        SpfUe54LiveBridge bridge;
        bridge.Configure(prof, syms);
        AlfTestPeState pe_state;
        pe_state.refl = &bridge.Reflection();
        g_alf_pe = &pe_state;

        SpfUe54ClassVTableHooker hooker;
        hooker.SetCustomMemoryOps([](const void* p, size_t) { return p != nullptr; }, nullptr);
        Ue54DiscoveredCdos cdos;
        hooker.VerifyAndDiscover(bridge, cdos);
        Check(cdos.vtable_set_skinned_asset_and_update == kRealSetSkinnedSlot,
              "hit_decode_vcall_picks_last_valid_slot_before_int3_padding");

        // Strict IsComponentOnScreen: WasRecentlyRendered==false MUST return false even for EntitySource::Ui!
        void* ui_comp = mem.MakeObject(prof, cls_skel, preview_actor, "UiHiddenPreviewMesh", 0x300);
        FakeUe54Memory::Put<void*>(ui_comp, prof.uobj_vtable, vt_skel);
        FakeUe54Memory::Put<void*>(ui_comp, prof.skinned_mesh_asset, sk_wpn);
        reg_obj(ui_comp);
        pe_state.is_visible = true;
        pe_state.owner_hidden = false;
        pe_state.was_recently_rendered = false;
        bool on_scr = true;
        Check(bridge.IsComponentOnScreen(reinterpret_cast<UeComponentHandle>(ui_comp), EntitySource::Ui, on_scr) && !on_scr,
              "hit_on_screen_trusts_was_recently_rendered_strictly_for_ui");

        // O(1) USkinnedAsset* cache hit test on repeated unmodded weapons + generation invalidation!
        SpfStateStore st;
        st.PublishGeneration({});
        SpfUeRuntime rt;
        rt.SetBackend(&bridge);
        SpfUiOrchestrator orch;
        GlobalConfig cfg = GlobalConfig::Defaults();
        LiveBridgeContext lctx{st, rt, orch, cfg};
        ExprEvalContext env;

        void* wpn1 = mem.MakeObject(prof, cls_skel, nullptr, "Wpn1", 0x300);
        void* wpn2 = mem.MakeObject(prof, cls_skel, nullptr, "Wpn2", 0x300);
        void* wpn3 = mem.MakeObject(prof, cls_skel, nullptr, "Wpn3", 0x300);
        for (void* w : {wpn1, wpn2, wpn3}) {
            FakeUe54Memory::Put<void*>(w, prof.uobj_vtable, vt_skel);
            FakeUe54Memory::Put<void*>(w, prof.skinned_mesh_asset, sk_wpn);
            reg_obj(w);
        }
        hooker.TryBindSingleComponentOnDemand(wpn1, bridge, cdos, rt, st, env);
        hooker.TryBindSingleComponentOnDemand(wpn2, bridge, cdos, rt, st, env);
        hooker.TryBindSingleComponentOnDemand(wpn3, bridge, cdos, rt, st, env);
        Check(hooker.AssetCacheHits() >= 2, "hit_asset_info_cache_hits_on_repeated_unmodded_meshes");

        // Generation bump (F10 reload) invalidates asset_info_cache_ cleanly!
        const uint64_t hits_before_reload = hooker.AssetCacheHits();
        st.PublishGeneration({});
        hooker.TryBindSingleComponentOnDemand(wpn1, bridge, cdos, rt, st, env);
        Check(hooker.AssetCacheHits() == hits_before_reload, "hit_asset_info_cache_invalidates_on_generation_change");

        g_alf_pe = nullptr;
    }

    // 3) Root-level loose AuroraMods/*.utoc scanning + UE 5.4 Global-NameMap CallFunc_* mechanism detection + zero PDA_PlotActor false-positive
    {
        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            const size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
        };
        auto push_u64 = [](std::vector<uint8_t>& b, uint64_t v) {
            const size_t o = b.size(); b.resize(o + 8); std::memcpy(b.data() + o, &v, 8);
        };
        auto push_u16be = [](std::vector<uint8_t>& b, uint16_t v) {
            b.push_back(static_cast<uint8_t>(v >> 8)); b.push_back(static_cast<uint8_t>(v & 0xFFu));
        };
        auto push_fstr = [&](std::vector<uint8_t>& b, const std::string& s) {
            push_u32(b, static_cast<uint32_t>(s.size() + 1));
            b.insert(b.end(), s.begin(), s.end());
            b.push_back(0);
        };

        // Zen NameMap mirroring AlfAtelier ABP_AlfAtelier (CallFunc_* local names + BaseMap, bare engine names in global.utoc)
        std::vector<uint8_t> zen_abp;
        {
            const std::vector<std::string> names = {
                "None", "ABP_AlfAtelier",
                "CallFunc_IsMaterialSectionShown_ReturnValue",
                "CallFunc_CreateDynamicMaterialInstance_ReturnValue",
                "CallFunc_SetScalarParameterValue_Value_ImplicitCast",
                "BaseMap",
            };
            std::vector<uint8_t> body;
            push_u32(body, static_cast<uint32_t>(names.size()));
            uint32_t str_bytes = 0;
            for (const auto& n : names) str_bytes += static_cast<uint32_t>(n.size());
            push_u32(body, str_bytes);
            push_u64(body, 0xC1640000ULL);
            for (size_t i = 0; i < names.size(); ++i) push_u64(body, static_cast<uint64_t>(i + 1));
            for (const auto& n : names) push_u16be(body, static_cast<uint16_t>(n.size()));
            for (const auto& n : names) body.insert(body.end(), n.begin(), n.end());

            const uint32_t hdr_sz = 52u + static_cast<uint32_t>(body.size());
            push_u32(zen_abp, 0);
            push_u32(zen_abp, hdr_sz);
            push_u64(zen_abp, 1);
            push_u32(zen_abp, 0);
            push_u32(zen_abp, hdr_sz);
            for (int i = 0; i < 7; ++i) push_u32(zen_abp, 0);
            zen_abp.insert(zen_abp.end(), body.begin(), body.end());
            zen_abp.resize(zen_abp.size() + 16, 0);
        }

        const std::filesystem::path tmp_root = std::filesystem::path("bin") / "test_loose_alf_mods";
        std::error_code ec;
        std::filesystem::remove_all(tmp_root, ec);
        std::filesystem::create_directories(tmp_root, ec);
        const std::filesystem::path ucas_p = tmp_root / "pakchunk95001-AlfAtelier-WindowsClient_95001_P.ucas";
        const std::filesystem::path utoc_p = tmp_root / "pakchunk95001-AlfAtelier-WindowsClient_95001_P.utoc";
        {
            std::ofstream uofs(ucas_p, std::ios::binary);
            uofs.write(reinterpret_cast<const char*>(zen_abp.data()), static_cast<std::streamsize>(zen_abp.size()));
        }

        std::vector<uint8_t> dir_idx;
        push_fstr(dir_idx, "../../../SilverPalace/Content/");
        push_u32(dir_idx, 1);
        push_u32(dir_idx, 0xFFFFFFFFu);
        push_u32(dir_idx, 0xFFFFFFFFu);
        push_u32(dir_idx, 0xFFFFFFFFu);
        push_u32(dir_idx, 0);
        const std::vector<std::pair<std::string, uint32_t>> fnames = {
            {"SK_AlfDefault_C_Body01.uasset", 1u},
            {"ABP_AlfAtelier.uasset", 0u},
            {"WBP_AlfAtelier.uasset", 2u},
            {"T_AlfAtelier_FullSilkKnit_Sheer.uasset", 3u},
            {"T_AlfAtelier_FullSilkKnit_Opaque.uasset", 4u},
            {"PDA_PlotActor_Avatar_Alf_01.uasset", 5u},
        };
        push_u32(dir_idx, static_cast<uint32_t>(fnames.size()));
        for (uint32_t i = 0; i < fnames.size(); ++i) {
            push_u32(dir_idx, i);
            push_u32(dir_idx, (i + 1u < fnames.size()) ? (i + 1u) : 0xFFFFFFFFu);
            push_u32(dir_idx, fnames[i].second);
        }
        push_u32(dir_idx, static_cast<uint32_t>(fnames.size()));
        for (const auto& [fn, _] : fnames) push_fstr(dir_idx, fn);

        std::vector<uint8_t> toc(144, 0);
        static constexpr char kMagic[16] = {'-', '=', '=', '-', '-', '=', '=', '-', '-', '=', '=', '-', '-', '=', '=', '-'};
        std::memcpy(toc.data(), kMagic, 16);
        toc[16] = 7;
        auto put32 = [&](size_t off, uint32_t v) { std::memcpy(toc.data() + off, &v, 4); };
        put32(20, 144);
        put32(24, static_cast<uint32_t>(fnames.size()));
        put32(28, 1);
        put32(32, 12);
        put32(36, 0);
        put32(40, 32);
        put32(44, 65536);
        put32(48, static_cast<uint32_t>(dir_idx.size()));
        toc[80] = 0x01;
        toc.resize(toc.size() + fnames.size() * 12u, 0);
        auto push_offlen = [&](uint64_t co, uint64_t cl) {
            for (int k = 4; k >= 0; --k) toc.push_back(static_cast<uint8_t>((co >> (k * 8)) & 0xFFu));
            for (int k = 4; k >= 0; --k) toc.push_back(static_cast<uint8_t>((cl >> (k * 8)) & 0xFFu));
        };
        push_offlen(0, zen_abp.size());
        for (size_t i = 1; i < fnames.size(); ++i) push_offlen(0, 0);

        const uint32_t bsz = static_cast<uint32_t>(zen_abp.size());
        uint8_t cb[12]{};
        cb[5] = static_cast<uint8_t>(bsz & 0xFFu);
        cb[6] = static_cast<uint8_t>((bsz >> 8) & 0xFFu);
        cb[7] = static_cast<uint8_t>((bsz >> 16) & 0xFFu);
        cb[8] = cb[5]; cb[9] = cb[6]; cb[10] = cb[7];
        toc.insert(toc.end(), cb, cb + 12);
        toc.insert(toc.end(), dir_idx.begin(), dir_idx.end());
        {
            std::ofstream tofs(utoc_p, std::ios::binary);
            tofs.write(reinterpret_cast<const char*>(toc.data()), static_cast<std::streamsize>(toc.size()));
        }

        const auto scanned = ScanAuroraModsPurePaks(tmp_root.u8string());
        auto has_mech = [&](const DiscoveredPakArchiveInfo& info, const std::string& m) {
            for (const auto& x : info.detected_mechanisms) if (x == m) return true;
            return false;
        };
        Check(scanned.size() == 1 && scanned[0].folder_name == "AlfAtelier" && scanned[0].mod_dir.empty() &&
                  scanned[0].skeletal_mesh_paths.size() == 1 &&
                  scanned[0].wbp_class_paths.size() == 1 &&
                  has_mech(scanned[0], "材质显隐") && has_mech(scanned[0], "材质替换") &&
                  has_mech(scanned[0], "贴图切换") && has_mech(scanned[0], "材质参数"),
              "alf_compat_loose_utoc_scan_detects_all_4_mechanisms_and_ignores_plot_pda");

        std::filesystem::remove_all(tmp_root, ec);
    }
}

struct CustomUiSdkPeState {
    const Ue54ReflectionReader* refl = nullptr;
    void* created_widget = nullptr;
    void* last_create_owning_pc = nullptr;
    int game_and_ui_calls = 0;
    int ui_only_calls = 0;
    int game_only_calls = 0;
    bool last_hide_cursor_capture = true;
    int bfl_orig_pe_calls = 0;
};

CustomUiSdkPeState* g_sdk_pe = nullptr;

void __fastcall CustomUiSdkFakePE(void* /*uobj*/, void* ufunc, void* params) {
    if (!g_sdk_pe || !g_sdk_pe->refl || !ufunc) return;
    const std::string fn = g_sdk_pe->refl->GetObjectName(ufunc);
    const auto ps = g_sdk_pe->refl->EnumerateFunctionParams(ufunc);
    if (fn == "Create") {
        for (const auto& p : ps) {
            if (p.name == "OwningPlayer") g_sdk_pe->last_create_owning_pc = Ue54ReflectionReader::ReadPtrParam(params, p);
            else if (p.is_return_param) Ue54ReflectionReader::WritePtrParam(params, p, g_sdk_pe->created_widget);
        }
    } else if (fn == "SetInputMode_GameAndUIEx") {
        ++g_sdk_pe->game_and_ui_calls;
        for (const auto& p : ps) {
            if (p.name == "bHideCursorDuringCapture") g_sdk_pe->last_hide_cursor_capture = Ue54ReflectionReader::ReadBoolParam(params, p);
        }
    } else if (fn == "SetInputMode_UIOnlyEx") {
        ++g_sdk_pe->ui_only_calls;
    } else if (fn == "SetInputMode_GameOnly") {
        ++g_sdk_pe->game_only_calls;
    } else if (fn == "SpfSetParam") {
        ++g_sdk_pe->bfl_orig_pe_calls;
    }
}

void TestCustomUmgCursorModeAndLazyBflSpfApiHook() {
    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    prof.ffield_next = 0x18;
    prof.ffield_name = 0x20;
    prof.fprop_element_size = 0x34;
    prof.fprop_flags = 0x38;
    prof.fprop_offset_internal = 0x44;
    prof.skinned_mesh_asset = 0x268;

    FakeUe54Memory mem;
    void* gobjects = mem.AllocBlob(0x40);
    void* chunk0 = mem.AllocBlob(128 * prof.fuobject_item_size);
    void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
    chunk_table[0] = chunk0;
    FakeUe54Memory::Put<void*>(gobjects, prof.gobjects_objects_ptr, chunk_table);
    FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements - 4, static_cast<int32_t>(prof.gobjects_chunk_size));
    FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements, 0);
    FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements + 4, 1);
    FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements + 8, 1);

    int32_t next_idx = 0;
    auto reg_obj = [&](void* o) {
        const int32_t idx = next_idx++;
        FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
        uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
        FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
        FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0);
        FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, idx + 800);
        FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements, next_idx);
    };

    void* vt_wbl[90]{};
    void* vt_pc[90]{};
    void* vt_bfl[90]{};
    vt_wbl[77] = vt_pc[77] = vt_bfl[77] = reinterpret_cast<void*>(&CustomUiSdkFakePE);

    void* cls_cls = mem.MakeObject(prof, nullptr, nullptr, "Class");
    void* cls_wbl = mem.MakeObject(prof, cls_cls, nullptr, "WidgetBlueprintLibrary");
    void* cls_pc = mem.MakeObject(prof, cls_cls, nullptr, "PlayerController");
    void* cls_world = mem.MakeObject(prof, cls_cls, nullptr, "World");
    void* pkg_wbp = mem.MakeObject(prof, nullptr, nullptr, "/Game/Mods/Author/WBP_AuthorPanel");
    void* cls_wbp = mem.MakeObject(prof, cls_cls, pkg_wbp, "WBP_AuthorPanel_C");

    // Authentic UE 5.4 bitfield FBoolProperty for PlayerController::bShowMouseCursor (offset 0x100, bit 2 = 0x04)
    void* p_show_cursor = mem.MakeProp(prof, "bShowMouseCursor", 0x100, 4, 0);
    const uint32_t pay = prof.fprop_offset_internal + 0x2Cu;
    FakeUe54Memory::Put<uint8_t>(p_show_cursor, pay + 0u, 4u);    // FieldSize
    FakeUe54Memory::Put<uint8_t>(p_show_cursor, pay + 1u, 0u);    // ByteOffset
    FakeUe54Memory::Put<uint8_t>(p_show_cursor, pay + 2u, 0x04u); // ByteMask
    FakeUe54Memory::Put<uint8_t>(p_show_cursor, pay + 3u, 0x04u); // FieldMask
    FakeUe54Memory::Put<void*>(cls_pc, prof.ustruct_child_properties, p_show_cursor);
    void* p_pawn_ret = mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL);
    void* fn_get_pawn = mem.MakeFunction(prof, cls_pc, "K2_GetPawn", p_pawn_ret, 8);
    FakeUe54Memory::Put<void*>(cls_pc, prof.ustruct_children, fn_get_pawn);

    // WidgetBlueprintLibrary UFunctions: Create, SetInputMode_GameAndUIEx, SetInputMode_UIOnlyEx, SetInputMode_GameOnly
    void* p_go_pc = mem.MakeProp(prof, "PlayerController", 0, 8, 0x80ULL);
    void* fn_go = mem.MakeFunction(prof, cls_wbl, "SetInputMode_GameOnly", p_go_pc, 16);

    void* p_uo_pc = mem.MakeProp(prof, "PlayerController", 0, 8, 0x80ULL);
    void* fn_uo = mem.MakeFunction(prof, cls_wbl, "SetInputMode_UIOnlyEx", p_uo_pc, 24, fn_go);

    void* p_gu_hide = mem.MakeProp(prof, "bHideCursorDuringCapture", 20, 1, 0x80ULL);
    void* p_gu_lock = mem.MakeProp(prof, "InMouseLockMode", 16, 1, 0x80ULL, p_gu_hide);
    void* p_gu_foc = mem.MakeProp(prof, "InWidgetToFocus", 8, 8, 0x80ULL, p_gu_lock);
    void* p_gu_pc = mem.MakeProp(prof, "PlayerController", 0, 8, 0x80ULL, p_gu_foc);
    void* fn_gu = mem.MakeFunction(prof, cls_wbl, "SetInputMode_GameAndUIEx", p_gu_pc, 24, fn_uo);

    void* p_cr_ret = mem.MakeProp(prof, "ReturnValue", 24, 8, 0x480ULL);
    void* p_cr_pc = mem.MakeProp(prof, "OwningPlayer", 16, 8, 0x80ULL, p_cr_ret);
    void* p_cr_wt = mem.MakeProp(prof, "WidgetType", 8, 8, 0x80ULL, p_cr_pc);
    void* p_cr_wc = mem.MakeProp(prof, "WorldContextObject", 0, 8, 0x80ULL, p_cr_wt);
    void* fn_cr = mem.MakeFunction(prof, cls_wbl, "Create", p_cr_wc, 32, fn_gu);
    FakeUe54Memory::Put<void*>(cls_wbl, prof.ustruct_children, fn_cr);

    void* cdo_wbl = mem.MakeObject(prof, cls_wbl, nullptr, "Default__WidgetBlueprintLibrary");
    void* cdo_pc = mem.MakeObject(prof, cls_pc, nullptr, "Default__PlayerController");
    void* cdo_world = mem.MakeObject(prof, cls_world, nullptr, "Default__World");
    FakeUe54Memory::Put<void*>(cdo_wbl, prof.uobj_vtable, vt_wbl);
    FakeUe54Memory::Put<void*>(cdo_pc, prof.uobj_vtable, vt_pc);
    FakeUe54Memory::Put<uint32_t>(cdo_pc, prof.uobj_flags, 0x10u); // RF_ClassDefaultObject
    FakeUe54Memory::Put<uint32_t>(cdo_world, prof.uobj_flags, 0x10u);

    void* live_world = mem.MakeObject(prof, cls_world, nullptr, "PlayWorld");
    void* live_pc = mem.MakeObject(prof, cls_pc, live_world, "PlayerController_0", 0x180);
    FakeUe54Memory::Put<void*>(live_pc, prof.uobj_vtable, vt_pc);
    FakeUe54Memory::Put<uint8_t>(live_pc, 0x100, 0xA1u); // Adjacent bits set, bit 2 (bShowMouseCursor) = 0
    void* fake_widget = mem.MakeObject(prof, cls_wbp, live_pc, "WBP_AuthorPanel_Instance");

    for (void* o : {cls_cls, cls_wbl, cls_pc, cls_world, pkg_wbp, cls_wbp,
                    cdo_wbl, cdo_pc, cdo_world, live_world, live_pc, fake_widget}) {
        reg_obj(o);
    }

    mem.RegisterReflectionMetadataInGObjects(prof, gobjects, 128, &next_idx);

    Ue54SymbolTable syms;
    syms.gnames = &mem.name_pool;
    syms.gobjects = gobjects;
    syms.process_event = &CustomUiSdkFakePE;

    SpfUe54LiveBridge bridge;
    bridge.Configure(prof, syms);
    CustomUiSdkPeState pe;
    pe.refl = &bridge.Reflection();
    pe.created_widget = fake_widget;
    g_sdk_pe = &pe;

    const char* kAuthorIni =
        "[Mod]\nformat=1\nid=AuthorMod\nname=Author\n"
        "[ParameterSheer]\nvariable=$sheer\ntype=float\nmin=0\nmax=1\ndefault=0.35\n";
    IniDocument doc;
    ModProgram prog;
    Check(ParseIniText(kAuthorIni, "author.ini", doc) && CompileModProgramFromIni(doc, "author", prog),
          "sdk_compile_author_mod");
    SpfStateStore st;
    st.PublishGeneration({prog});
    SpfUeRuntime rt;
    rt.SetBackend(&bridge);
    SpfUiOrchestrator orch;
    GlobalConfig cfg = GlobalConfig::Defaults();
    LiveBridgeContext lctx{st, rt, orch, cfg};

    SpfUe54ClassVTableHooker hooker;
    hooker.SetCustomMemoryOps(
        [](const void* p, size_t) { return p != nullptr; },
        [](void** vt, size_t idx, void* rep, void** out_orig) {
            if (!vt) return false;
            if (out_orig) *out_orig = vt[idx];
            vt[idx] = rep;
            return true;
        });

    Ue54DiscoveredCdos cdos;
    hooker.VerifyAndDiscover(bridge, cdos);
    Check(cdos.bfl_spf_api_cdo == nullptr, "sdk_bfl_not_loaded_at_startup");
    hooker.InstallHooksForDiscoveredCdos(cdos, &bridge, &lctx);
    bridge.SetOnWidgetCreatedCallback([&]() { hooker.EnsureBflSpfApiHooked(bridge); });

    // 1) SetCursorAndInputMode: Cursor -> bit 2 set cleanly without clobbering 0xA1; Modal -> UIOnly; None -> restored + GameOnly!
    bridge.SetCursorAndInputMode(UiInputMode::Cursor);
    uint8_t bits_cursor = 0;
    std::memcpy(&bits_cursor, static_cast<const uint8_t*>(live_pc) + 0x100, 1);
    Check(bits_cursor == 0xA5u && pe.game_and_ui_calls == 1 && !pe.last_hide_cursor_capture,
          "sdk_cursor_mode_sets_bitfield_cleanly_and_calls_game_and_ui");

    bridge.SetCursorAndInputMode(UiInputMode::Modal);
    Check(pe.ui_only_calls == 1, "sdk_modal_mode_calls_ui_only");

    bridge.SetCursorAndInputMode(UiInputMode::None);
    uint8_t bits_restored = 0;
    std::memcpy(&bits_restored, static_cast<const uint8_t*>(live_pc) + 0x100, 1);
    Check(bits_restored == 0xA1u && pe.game_only_calls == 1,
          "sdk_none_mode_restores_bitfield_and_calls_game_only");

    // 2) If game ALREADY had cursor shown (0xA5), opening & closing overlay preserves 0xA5 and skips GameOnly!
    FakeUe54Memory::Put<uint8_t>(live_pc, 0x100, 0xA5u);
    pe.game_only_calls = 0;
    bridge.SetCursorAndInputMode(UiInputMode::Cursor);
    bridge.SetCursorAndInputMode(UiInputMode::None);
    uint8_t bits_game_owned = 0;
    std::memcpy(&bits_game_owned, static_cast<const uint8_t*>(live_pc) + 0x100, 1);
    Check(bits_game_owned == 0xA5u && pe.game_only_calls == 0,
          "sdk_preserves_game_owned_cursor_on_close");

    // 3) Lazy-loaded BFL_SpfApi appears when author WBP package loads -> CreateUserWidget triggers EnsureBflSpfApiHooked!
    void* cls_bfl = mem.MakeObject(prof, cls_cls, nullptr, "BFL_SpfApi_C");
    void* p_bfl_val = mem.MakeProp(prof, "Value", 32, 4, 0x80ULL);
    void* p_bfl_var = mem.MakeProp(prof, "VarName", 16, 16, 0x80ULL, p_bfl_val);
    void* p_bfl_mod = mem.MakeProp(prof, "ModId", 0, 16, 0x80ULL, p_bfl_var);
    void* fn_set_param = mem.MakeFunction(prof, cls_bfl, "SpfSetParam", p_bfl_mod, 40);
    FakeUe54Memory::Put<void*>(cls_bfl, prof.ustruct_children, fn_set_param);
    void* cdo_bfl = mem.MakeObject(prof, cls_bfl, nullptr, "Default__BFL_SpfApi_C");
    FakeUe54Memory::Put<void*>(cdo_bfl, prof.uobj_vtable, vt_bfl);
    reg_obj(cls_bfl);
    reg_obj(cdo_bfl);
    reg_obj(fn_set_param);

    const UeWidgetHandle wh = bridge.CreateUserWidget("/Game/Mods/Author/WBP_AuthorPanel.WBP_AuthorPanel_C");
    Check(wh == reinterpret_cast<UeWidgetHandle>(fake_widget) &&
              pe.last_create_owning_pc == live_pc &&
              vt_bfl[77] != reinterpret_cast<void*>(&CustomUiSdkFakePE),
          "sdk_create_widget_passes_owning_pc_and_hooks_lazy_bfl_spf_api");

    // Invoke SpfSetParam("AuthorMod", "$sheer", 0.85f) through hooked BFL_SpfApi vtable!
    OwnedUeFString s_mod("AuthorMod");
    OwnedUeFString s_var("$sheer");
    struct SetParamBuf { UeFString mod_id; UeFString var_name; float value; };
    SetParamBuf spb{s_mod.View(), s_var.View(), 0.85f};
    reinterpret_cast<UeProcessEventFn>(vt_bfl[77])(cdo_bfl, fn_set_param, &spb);
    const auto* st_after = st.FindState("AuthorMod");
    const int sheer_idx = prog.FindVar("$sheer");
    Check(st_after != nullptr && sheer_idx >= 0 &&
              std::fabs(st_after->effective[static_cast<size_t>(sheer_idx)] - 0.85) < 1e-3 &&
              pe.bfl_orig_pe_calls == 0,
          "sdk_lazy_hooked_bfl_spf_api_intercepts_and_updates_store");

    hooker.UninstallAll();
    g_sdk_pe = nullptr;
}

struct VmHookTestState {
    const Ue54ReflectionReader* refl = nullptr;
    void* existing_mid_slot0 = nullptr;
    void* created_mid = nullptr;
    int cdmi_orig_calls = 0;
    int show_sec_orig_calls = 0;
    int32_t last_show_mat_id = -1;
    bool last_show_bshow = true;
    int32_t last_show_lod = -1;
    std::vector<std::tuple<void*, int32_t, bool>> mirrored_show_calls;
    std::vector<std::tuple<void*, int32_t, void*>> mirrored_mat_calls;
    std::vector<std::tuple<void*, std::string, float>> mirrored_scalar_calls;
    std::unordered_map<void*, void*> comp_to_mid;
};

VmHookTestState* g_vm_st = nullptr;

// Fake UE 5.4 FFrame matching exact Win64 layout: FOutputDevice(0x10) + Node(0x10) + Object(0x18) + Code(0x20) + Locals(0x28)
struct FakeUe54FFrame {
    void* vtable = nullptr;
    uint8_t outdev_flags[8]{};
    void* node = nullptr;
    void* object = nullptr;
    uint8_t* code = nullptr;
    void* locals = nullptr;
};

// Minimal GNatives opcodes for live Blueprint VM stepping (EX_IntConst, EX_FloatConst, EX_True, EX_False, EX_ObjConst, EX_NameConst, EX_StrConst)
void __fastcall VmOpInt32(void*, void* stack, void* res) {
    auto* f = static_cast<FakeUe54FFrame*>(stack);
    int32_t v = 0;
    std::memcpy(&v, f->code, 4);
    f->code += 4;
    if (res) std::memcpy(res, &v, 4);
}
void __fastcall VmOpFloat(void*, void* stack, void* res) {
    auto* f = static_cast<FakeUe54FFrame*>(stack);
    float v = 0.0f;
    std::memcpy(&v, f->code, 4);
    f->code += 4;
    if (res) std::memcpy(res, &v, 4);
}
void __fastcall VmOpTrue(void*, void*, void* res) {
    // Authentic UE 5.4 EX_True writes 4-byte uint32 = 1!
    uint32_t v = 1u;
    if (res) std::memcpy(res, &v, 4);
}
void __fastcall VmOpFalse(void*, void*, void* res) {
    uint32_t v = 0u;
    if (res) std::memcpy(res, &v, 4);
}
void __fastcall VmOpPtr(void*, void* stack, void* res) {
    auto* f = static_cast<FakeUe54FFrame*>(stack);
    void* p = nullptr;
    std::memcpy(&p, f->code, 8);
    f->code += 8;
    if (res) std::memcpy(res, &p, 8);
}
void __fastcall VmOpName(void*, void* stack, void* res) {
    auto* f = static_cast<FakeUe54FFrame*>(stack);
    UeFName n{};
    std::memcpy(&n, f->code, sizeof(UeFName));
    f->code += sizeof(UeFName);
    if (res) std::memcpy(res, &n, sizeof(UeFName));
}
void __fastcall VmOpFStr(void*, void* stack, void* res) {
    auto* f = static_cast<FakeUe54FFrame*>(stack);
    UeFString s{};
    std::memcpy(&s, f->code, sizeof(UeFString));
    f->code += sizeof(UeFString);
    if (res) std::memcpy(res, &s, sizeof(UeFString));
}
void __fastcall VmOpNop(void*, void*, void*) {}

// Original UFunction::Func stubs invoked by FakeVmProcessEvent (Code == nullptr)
void __fastcall VmOrigExecShowSec(void* ctx, void* stack, void*) {
    auto* f = static_cast<FakeUe54FFrame*>(stack);
    if (!g_vm_st || !f || !f->locals) return;
    int32_t mat = 0, lod = 0;
    uint8_t bshow = 0;
    std::memcpy(&mat, static_cast<uint8_t*>(f->locals) + 0, 4);
    std::memcpy(&bshow, static_cast<uint8_t*>(f->locals) + 8, 1);
    std::memcpy(&lod, static_cast<uint8_t*>(f->locals) + 12, 4);
    ++g_vm_st->show_sec_orig_calls;
    g_vm_st->last_show_mat_id = mat;
    g_vm_st->last_show_bshow = (bshow != 0);
    g_vm_st->last_show_lod = lod;
    g_vm_st->mirrored_show_calls.emplace_back(ctx, mat, bshow != 0);
}
void __fastcall VmOrigExecSetMat(void* ctx, void* stack, void*) {
    auto* f = static_cast<FakeUe54FFrame*>(stack);
    if (!g_vm_st || !f || !f->locals) return;
    int32_t idx = 0;
    void* mat = nullptr;
    std::memcpy(&idx, static_cast<uint8_t*>(f->locals) + 0, 4);
    std::memcpy(&mat, static_cast<uint8_t*>(f->locals) + 8, 8);
    g_vm_st->mirrored_mat_calls.emplace_back(ctx, idx, mat);
}
void __fastcall VmOrigExecCdmi(void* ctx, void* stack, void* res) {
    auto* f = static_cast<FakeUe54FFrame*>(stack);
    if (!g_vm_st) return;
    ++g_vm_st->cdmi_orig_calls;
    void* out_mid = g_vm_st->comp_to_mid.count(ctx) ? g_vm_st->comp_to_mid[ctx] : g_vm_st->created_mid;
    if (res) std::memcpy(res, &out_mid, 8);
    if (f && f->locals) std::memcpy(static_cast<uint8_t*>(f->locals) + 24, &out_mid, 8);
}
void __fastcall VmOrigExecSetScalar(void* ctx, void* stack, void*) {
    auto* f = static_cast<FakeUe54FFrame*>(stack);
    if (!g_vm_st || !g_vm_st->refl || !f || !f->locals) return;
    UeFName pn{};
    float val = 0.0f;
    std::memcpy(&pn, static_cast<uint8_t*>(f->locals) + 0, sizeof(UeFName));
    std::memcpy(&val, static_cast<uint8_t*>(f->locals) + 8, 4);
    g_vm_st->mirrored_scalar_calls.emplace_back(ctx, g_vm_st->refl->ResolveFName(pn), val);
}
void __fastcall VmOrigExecMorph(void*, void*, void*) {}

void __fastcall FakeVmProcessEvent(void* obj, void* ufunc, void* params) {
    if (!g_vm_st || !g_vm_st->refl || !ufunc) return;
    const std::string fn = g_vm_st->refl->GetObjectName(ufunc);
    if (fn == "GetMaterial") {
        void* ret = g_vm_st->existing_mid_slot0;
        const auto ps = g_vm_st->refl->EnumerateFunctionParams(ufunc);
        for (const auto& p : ps) if (p.is_return_param) Ue54ReflectionReader::WritePtrParam(params, p, ret);
        return;
    }
    if (fn == "GetNumLODs") {
        const auto ps = g_vm_st->refl->EnumerateFunctionParams(ufunc);
        for (const auto& p : ps) if (p.is_return_param) Ue54ReflectionReader::WriteIntParam(params, p, 1);
        return;
    }
    // Authentic UE 5.4 ProcessEvent -> UFunction::Invoke(obj, NewStack(Code=nullptr, Locals=params), ret_addr)
    const uint32_t nptr_off = g_vm_st->refl->Profile().ufunc_native_ptr;
    UeNativeFuncPtr nfn = nullptr;
    std::memcpy(&nfn, static_cast<const uint8_t*>(ufunc) + nptr_off, sizeof(void*));
    if (!nfn) return;
    FakeUe54FFrame frame{};
    frame.node = ufunc;
    frame.object = obj;
    frame.code = nullptr;
    frame.locals = params;
    void* ret_addr = nullptr;
    const auto ps = g_vm_st->refl->EnumerateFunctionParams(ufunc);
    for (const auto& p : ps) {
        if (p.is_return_param) {
            ret_addr = static_cast<uint8_t*>(params) + p.offset;
            break;
        }
    }
    nfn(obj, &frame, ret_addr);
}

alignas(16) UeNativeFuncPtr g_test_gnatives[256]{};

void TestBlueprintVmUFunctionExecHooksAndMidReuse() {
    // Populate 256-entry fake GNatives table with >= 7 distinct valid executable function pointers!
    for (int i = 0; i < 256; ++i) g_test_gnatives[i] = &VmOpNop;
    g_test_gnatives[0x00] = &VmOpPtr;
    g_test_gnatives[0x01] = &VmOpName;
    g_test_gnatives[0x16] = &VmOpNop;
    g_test_gnatives[0x1D] = &VmOpInt32;  // EX_IntConst
    g_test_gnatives[0x1E] = &VmOpFloat;  // EX_FloatConst
    g_test_gnatives[0x1F] = &VmOpFStr;   // EX_StringConst
    g_test_gnatives[0x20] = &VmOpPtr;    // EX_ObjectConst
    g_test_gnatives[0x21] = &VmOpName;   // EX_NameConst
    g_test_gnatives[0x25] = &VmOpInt32;  // EX_IntZero (distinct from 0x26)
    g_test_gnatives[0x26] = &VmOpFloat;  // EX_IntOne
    g_test_gnatives[0x27] = &VmOpTrue;   // EX_True
    g_test_gnatives[0x28] = &VmOpFalse;  // EX_False
    g_test_gnatives[0x2A] = &VmOpFStr;

    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    prof.ffield_next = 0x18;
    prof.ffield_name = 0x20;
    prof.fprop_element_size = 0x34;
    prof.fprop_flags = 0x38;
    prof.fprop_offset_internal = 0x44;
    prof.skinned_mesh_asset = 0x268;

    FakeUe54Memory mem;
    void* gobjects = mem.AllocBlob(0x40);
    void* chunk0 = mem.AllocBlob(128 * prof.fuobject_item_size);
    void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
    chunk_table[0] = chunk0;
    FakeUe54Memory::Put<void*>(gobjects, prof.gobjects_objects_ptr, chunk_table);
    FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements - 4, static_cast<int32_t>(prof.gobjects_chunk_size));
    FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements, 0);
    FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements + 4, 1);
    FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements + 8, 1);

    int32_t next_idx = 0;
    auto reg_obj = [&](void* o) {
        const int32_t idx = next_idx++;
        FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
        uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
        FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
        FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0);
        FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, idx + 900);
        FakeUe54Memory::Put<int32_t>(gobjects, prof.gobjects_num_elements, next_idx);
    };

    // Build an executable RWX page right next to g_test_gnatives (or use static RW stub? No: LEA RIP+disp32 needs <=2GB!)
    // Allocate a tiny static buffer in the same DLL/EXE .data segment as g_test_gnatives so RIP-relative disp32 is guaranteed within +-2GB!
    static alignas(16) uint8_t s_fake_ltcg_thunk[64]{};
    {
        // Encode: 48 8D 05 <disp32> (lea rax, [rip + disp32] -> &g_test_gnatives) + C3
        const intptr_t delta = reinterpret_cast<intptr_t>(&g_test_gnatives[0]) -
                               reinterpret_cast<intptr_t>(s_fake_ltcg_thunk + 7);
        s_fake_ltcg_thunk[0] = 0x48;
        s_fake_ltcg_thunk[1] = 0x8D;
        s_fake_ltcg_thunk[2] = 0x05;
        const int32_t disp = static_cast<int32_t>(delta);
        std::memcpy(s_fake_ltcg_thunk + 3, &disp, 4);
        s_fake_ltcg_thunk[7] = 0xC3;
    }

    void* vt_sk[90]{};
    void* vt_mid[90]{};
    void* vt_bfl[90]{};
    vt_sk[77] = vt_mid[77] = vt_bfl[77] = reinterpret_cast<void*>(&FakeVmProcessEvent);

    void* cls_cls = mem.MakeObject(prof, nullptr, nullptr, "Class");
    void* cls_sk = mem.MakeObject(prof, cls_cls, nullptr, "SkinnedMeshComponent");
    void* cls_mid = mem.MakeObject(prof, cls_cls, nullptr, "MaterialInstanceDynamic");
    void* cls_mi = mem.MakeObject(prof, cls_cls, nullptr, "MaterialInstanceConstant");
    void* cls_bfl = mem.MakeObject(prof, cls_cls, nullptr, "BFL_SpfApi_C");

    // FFieldClass stub for BoolProperty so EnumerateFunctionParams sets info.is_bool = true!
    void* fcls_bool = mem.AllocBlob(0x10);
    FakeUe54Memory::Put<UeFName>(fcls_bool, 0, mem.AllocName("BoolProperty"));
    void* p_mid_parent = mem.MakeProp(prof, "Parent", 0x60, 8, 0);
    FakeUe54Memory::Put<void*>(cls_mid, prof.ustruct_child_properties, p_mid_parent);

    // UFunctions on SkinnedMeshComponent
    void* p_gm_ret = mem.MakeProp(prof, "ReturnValue", 8, 8, 0x480ULL);
    void* p_gm_idx = mem.MakeProp(prof, "ElementIndex", 0, 4, 0x80ULL, p_gm_ret);
    void* fn_get_mat = mem.MakeFunction(prof, cls_sk, "GetMaterial", p_gm_idx, 16);

    void* p_lod_ret = mem.MakeProp(prof, "ReturnValue", 0, 4, 0x480ULL);
    void* fn_num_lods = mem.MakeFunction(prof, cls_sk, "GetNumLODs", p_lod_ret, 4, fn_get_mat);

    void* p_mp_val = mem.MakeProp(prof, "Value", 8, 4, 0x80ULL);
    void* p_mp_nm = mem.MakeProp(prof, "MorphTargetName", 0, 8, 0x80ULL, p_mp_val);
    void* fn_morph = mem.MakeFunction(prof, cls_sk, "SetMorphTarget", p_mp_nm, 16, fn_num_lods);
    FakeUe54Memory::Put<void*>(fn_morph, prof.ufunc_native_ptr, reinterpret_cast<void*>(&VmOrigExecMorph));

    void* p_cdmi_ret = mem.MakeProp(prof, "ReturnValue", 24, 8, 0x480ULL);
    void* p_cdmi_nm = mem.MakeProp(prof, "OptionalName", 16, 8, 0x80ULL, p_cdmi_ret);
    void* p_cdmi_src = mem.MakeProp(prof, "SourceMaterial", 8, 8, 0x80ULL, p_cdmi_nm);
    void* p_cdmi_idx = mem.MakeProp(prof, "ElementIndex", 0, 4, 0x80ULL, p_cdmi_src);
    void* fn_cdmi = mem.MakeFunction(prof, cls_sk, "CreateDynamicMaterialInstance", p_cdmi_idx, 32, fn_morph);
    FakeUe54Memory::Put<void*>(fn_cdmi, prof.ufunc_native_ptr, reinterpret_cast<void*>(&VmOrigExecCdmi));

    void* p_sm_mat = mem.MakeProp(prof, "Material", 8, 8, 0x80ULL);
    void* p_sm_idx = mem.MakeProp(prof, "ElementIndex", 0, 4, 0x80ULL, p_sm_mat);
    void* fn_set_mat = mem.MakeFunction(prof, cls_sk, "SetMaterial", p_sm_idx, 16, fn_cdmi);
    FakeUe54Memory::Put<void*>(fn_set_mat, prof.ufunc_native_ptr, reinterpret_cast<void*>(&VmOrigExecSetMat));

    void* p_sh_lod = mem.MakeProp(prof, "LODIndex", 12, 4, 0x80ULL);
    void* p_sh_b = mem.MakeProp(prof, "bShow", 8, 1, 0x80ULL, p_sh_lod);
    FakeUe54Memory::Put<void*>(p_sh_b, prof.ffield_class, fcls_bool);
    void* p_sh_sec = mem.MakeProp(prof, "SectionIndex", 4, 4, 0x80ULL, p_sh_b);
    void* p_sh_mat = mem.MakeProp(prof, "MaterialID", 0, 4, 0x80ULL, p_sh_sec);
    void* fn_show_sec = mem.MakeFunction(prof, cls_sk, "ShowMaterialSection", p_sh_mat, 16, fn_set_mat);
    // Point ShowMaterialSection initially to LTCG thunk containing LEA GNatives for calibration, then swap orig_func after VerifyAndDiscover!
    FakeUe54Memory::Put<void*>(fn_show_sec, prof.ufunc_native_ptr, s_fake_ltcg_thunk);
    FakeUe54Memory::Put<void*>(cls_sk, prof.ustruct_children, fn_show_sec);

    // UFunctions on MaterialInstanceDynamic
    void* p_sc_val = mem.MakeProp(prof, "Value", 8, 4, 0x80ULL);
    void* p_sc_nm = mem.MakeProp(prof, "ParameterName", 0, 8, 0x80ULL, p_sc_val);
    void* fn_set_sc = mem.MakeFunction(prof, cls_mid, "SetScalarParameterValue", p_sc_nm, 16);
    FakeUe54Memory::Put<void*>(fn_set_sc, prof.ufunc_native_ptr, reinterpret_cast<void*>(&VmOrigExecSetScalar));
    FakeUe54Memory::Put<void*>(cls_mid, prof.ustruct_children, fn_set_sc);

    // UFunction on BFL_SpfApi (initially NO FUNC_Native flag — pure Blueprint!)
    void* p_bfl_val = mem.MakeProp(prof, "Value", 32, 4, 0x80ULL);
    void* p_bfl_var = mem.MakeProp(prof, "VarName", 16, 16, 0x80ULL, p_bfl_val);
    void* p_bfl_mod = mem.MakeProp(prof, "ModId", 0, 16, 0x80ULL, p_bfl_var);
    void* fn_bfl_set = mem.MakeFunction(prof, cls_bfl, "SpfSetParam", p_bfl_mod, 40);
    FakeUe54Memory::Put<uint32_t>(fn_bfl_set, prof.ufunc_flags, 0x04020001u); // BlueprintCallable, NO FUNC_Native (0x400)!
    FakeUe54Memory::Put<void*>(cls_bfl, prof.ustruct_children, fn_bfl_set);

    void* cdo_sk = mem.MakeObject(prof, cls_sk, nullptr, "Default__SkinnedMeshComponent");
    void* cdo_mid = mem.MakeObject(prof, cls_mid, nullptr, "Default__MaterialInstanceDynamic");
    void* cdo_bfl = mem.MakeObject(prof, cls_bfl, nullptr, "Default__BFL_SpfApi_C");
    FakeUe54Memory::Put<void*>(cdo_sk, prof.uobj_vtable, vt_sk);
    FakeUe54Memory::Put<void*>(cdo_mid, prof.uobj_vtable, vt_mid);
    FakeUe54Memory::Put<void*>(cdo_bfl, prof.uobj_vtable, vt_bfl);

    void* pkg_m = mem.MakeObject(prof, nullptr, nullptr, "/Game/Hero/SK_ManagedHero");
    void* sk_managed = mem.MakeObject(prof, nullptr, pkg_m, "SK_ManagedHero");
    void* pkg_u = mem.MakeObject(prof, nullptr, nullptr, "/Game/Hero/SK_ThirdPartyAlf");
    void* sk_unmanaged = mem.MakeObject(prof, nullptr, pkg_u, "SK_ThirdPartyAlf");
    void* pkg_mk = mem.MakeObject(prof, nullptr, nullptr, "/Game/Mods/Alf/MI_Knit");
    void* mi_knit = mem.MakeObject(prof, cls_mi, pkg_mk, "MI_Knit");
    void* pkg_mt = mem.MakeObject(prof, nullptr, nullptr, "/Game/Mods/Alf/MI_Trans");
    void* mi_trans = mem.MakeObject(prof, cls_mi, pkg_mt, "MI_Trans");

    for (void* o : {cls_cls, cls_sk, cls_mid, cls_mi, cls_bfl, cdo_sk, cdo_mid, cdo_bfl,
                    pkg_m, sk_managed, pkg_u, sk_unmanaged, pkg_mk, mi_knit, pkg_mt, mi_trans}) {
        reg_obj(o);
    }

    mem.RegisterReflectionMetadataInGObjects(prof, gobjects, 128, &next_idx);

    Ue54SymbolTable syms;
    syms.gnames = &mem.name_pool;
    syms.gobjects = gobjects;
    syms.process_event = &FakeVmProcessEvent;

    SpfUe54LiveBridge bridge;
    bridge.Configure(prof, syms);
    VmHookTestState vm_st;
    vm_st.refl = &bridge.Reflection();
    g_vm_st = &vm_st;

    const char* kVmIni =
        "[Mod]\nformat=1\nid=VmMod\nname=VmMod\n"
        "[TargetMesh]\nmeshes=/Game/Hero/SK_ManagedHero\n"
        "[ToggleGroupCoat]\nid=coat\nlabel=Coat\nmanaged=3\ndefault=1\n"
        "state.0.label=Show\nstate.0.hide=\nstate.1.label=Hide\nstate.1.hide=3\n"
        "[ParameterSheer]\nvariable=$sheer\ntype=float\nmin=0\nmax=1\ndefault=0.2\n";
    IniDocument doc;
    ModProgram prog;
    Check(ParseIniText(kVmIni, "vm.ini", doc) && CompileModProgramFromIni(doc, "vm", prog), "vm_compile_mod");
    SpfStateStore st;
    st.PublishGeneration({prog});
    SpfUeRuntime rt;
    rt.SetBackend(&bridge);
    SpfUiOrchestrator orch;
    GlobalConfig cfg = GlobalConfig::Defaults();
    LiveBridgeContext lctx{st, rt, orch, cfg};
    ExprEvalContext env;

    SpfUe54ClassVTableHooker hooker;
    hooker.SetCustomMemoryOps(
        [](const void* p, size_t) { return p != nullptr; },
        [](void** vt, size_t idx, void* rep, void** out_orig) {
            if (!vt) return false;
            if (out_orig) *out_orig = vt[idx];
            vt[idx] = rep;
            return true;
        });

    Ue54DiscoveredCdos cdos;
    hooker.VerifyAndDiscover(bridge, cdos);
    Check(cdos.gnatives_table == &g_test_gnatives[0], "vm_auto_calibrated_gnatives_table_strategy2");

    // A delayed VM retry must reuse the already verified classes. Simulate an unavailable
    // object table to detect accidental repetition of the startup discovery pass.
    Ue54DiscoveredCdos pending_vm = cdos;
    pending_vm.fframe_step_fn = nullptr;
    pending_vm.gnatives_table = nullptr;
    hooker.InstallHooksForDiscoveredCdos(pending_vm, &bridge, &lctx);
    bridge.Reflection().MutableSymbols().gobjects = nullptr;
    hooker.TryLateCalibrateDeferredHooks(bridge, &lctx);
    Check(hooker.HasScriptStepHook(), "vm_retry_uses_verified_classes_without_object_sweep");
    bridge.Reflection().MutableSymbols().gobjects = gobjects;
    hooker.UninstallAll();

    // Restore real executable VmOrigExecShowSec before installing UFunction::Func hooks
    FakeUe54Memory::Put<void*>(fn_show_sec, prof.ufunc_native_ptr, reinterpret_cast<void*>(&VmOrigExecShowSec));
    hooker.InstallHooksForDiscoveredCdos(cdos, &bridge, &lctx);
    Check(hooker.HasScriptStepHook() && hooker.HookedUFuncExecCount() >= 4,
          "vm_installed_ufunction_exec_hooks_including_bfl_spf_api");

    // Verify FUNC_Native (0x400) was injected onto BFL_SpfApi::SpfSetParam!
    uint32_t bfl_flags_hooked = 0;
    std::memcpy(&bfl_flags_hooked, static_cast<uint8_t*>(fn_bfl_set) + prof.ufunc_flags, 4);
    Check((bfl_flags_hooked & 0x00000400u) != 0, "vm_bfl_spf_api_received_func_native_flag");

    // Setup live components: 1 managed hero, 2 unmanaged third-party Alf (world + Red Vine Gambit)
    void* comp_managed = mem.MakeObject(prof, cls_sk, nullptr, "ManagedComp", 0x300);
    void* comp_alf_w = mem.MakeObject(prof, cls_sk, nullptr, "AlfWorld", 0x300);
    void* comp_alf_r = mem.MakeObject(prof, cls_sk, nullptr, "AlfRedVine", 0x300);
    FakeUe54Memory::Put<void*>(comp_managed, prof.uobj_vtable, vt_sk);
    FakeUe54Memory::Put<void*>(comp_managed, prof.skinned_mesh_asset, sk_managed);
    FakeUe54Memory::Put<void*>(comp_alf_w, prof.uobj_vtable, vt_sk);
    FakeUe54Memory::Put<void*>(comp_alf_w, prof.skinned_mesh_asset, sk_unmanaged);
    FakeUe54Memory::Put<void*>(comp_alf_r, prof.uobj_vtable, vt_sk);
    FakeUe54Memory::Put<void*>(comp_alf_r, prof.skinned_mesh_asset, sk_unmanaged);
    void* mid_w = mem.MakeObject(prof, cls_mid, comp_alf_w, "MidWorld", 0x80);
    void* mid_pre = mem.MakeObject(prof, cls_mid, nullptr, "KismetPreAttachMid", 0x80); // Outer=null (KismetMaterialLibrary!)
    void* mid_r = mem.MakeObject(prof, cls_mid, comp_alf_r, "MidRedVine", 0x80);
    FakeUe54Memory::Put<void*>(mid_pre, 0x60, mi_knit);
    for (void* m : {mid_w, mid_pre, mid_r}) FakeUe54Memory::Put<void*>(m, prof.uobj_vtable, vt_mid);
    for (void* o : {comp_managed, comp_alf_w, comp_alf_r, mid_w, mid_pre, mid_r}) reg_obj(o);
    vm_st.created_mid = mid_w;
    vm_st.comp_to_mid[comp_alf_r] = mid_r;

    hooker.TryBindSingleComponentOnDemand(comp_managed, bridge, cdos, rt, st, env);

    auto invoke_bp_ufunc = [&](void* target_obj, void* ufunc, std::vector<uint8_t>& bytecode, void* out_res = nullptr) {
        bytecode.push_back(0x16); // EX_EndFunctionParms
        FakeUe54FFrame f{};
        f.node = ufunc;
        f.object = target_obj;
        f.code = bytecode.data();
        f.locals = nullptr;
        UeNativeFuncPtr fn_ptr = nullptr;
        std::memcpy(&fn_ptr, static_cast<uint8_t*>(ufunc) + prof.ufunc_native_ptr, sizeof(void*));
        fn_ptr(target_obj, &f, out_res);
    };
    auto emit_i32 = [](std::vector<uint8_t>& bc, int32_t v) {
        bc.push_back(0x1D);
        const size_t o = bc.size(); bc.resize(o + 4); std::memcpy(bc.data() + o, &v, 4);
    };
    auto emit_f32 = [](std::vector<uint8_t>& bc, float v) {
        bc.push_back(0x1E);
        const size_t o = bc.size(); bc.resize(o + 4); std::memcpy(bc.data() + o, &v, 4);
    };
    auto emit_fstr = [](std::vector<uint8_t>& bc, const UeFString& s) {
        bc.push_back(0x1F);
        const size_t o = bc.size(); bc.resize(o + sizeof(UeFString)); std::memcpy(bc.data() + o, &s, sizeof(UeFString));
    };

    // 1) Blueprint VM calls ShowMaterialSection(3, -1, TRUE, 0) on managed hero WITHOUT ProcessEvent!
    //    Zero-flicker guard MUST flip bShow->false AND 4-byte EX_True MUST NOT clobber LODIndex=0!
    {
        std::vector<uint8_t> bc;
        emit_i32(bc, 3);
        emit_i32(bc, -1);
        bc.push_back(0x27); // EX_True (writes 4-byte uint32!)
        emit_i32(bc, 0);
        vm_st.show_sec_orig_calls = 0;
        invoke_bp_ufunc(comp_managed, fn_show_sec, bc);
        Check(vm_st.show_sec_orig_calls == 1 && vm_st.last_show_mat_id == 3 &&
                  vm_st.last_show_bshow == false && vm_st.last_show_lod == 0 &&
                  hooker.UFuncExecHits() >= 1,
              "vm_bp_show_material_section_filtered_zero_flicker_without_process_event");
    }

    // 2) Blueprint VM calls BFL_SpfApi::SpfSetParam("VmMod", "$sheer", 0.9f) -> intercepted directly WITHOUT ProcessEvent!
    {
        OwnedUeFString s_mod("VmMod");
        OwnedUeFString s_var("$sheer");
        std::vector<uint8_t> bc;
        emit_fstr(bc, s_mod.View());
        emit_fstr(bc, s_var.View());
        emit_f32(bc, 0.9f);
        invoke_bp_ufunc(cdo_bfl, fn_bfl_set, bc);
        const auto* vst = st.FindState("VmMod");
        const int sidx = prog.FindVar("$sheer");
        Check(vst != nullptr && sidx >= 0 && std::fabs(vst->effective[static_cast<size_t>(sidx)] - 0.9) < 1e-3,
              "vm_bp_bfl_spf_api_direct_exec_updates_store");
    }

    // 6) GetOrCreateMid reuses existing MaterialInstanceDynamic from GetMaterial(0) without calling CDMI!
    {
        vm_st.existing_mid_slot0 = mid_w;
        vm_st.cdmi_orig_calls = 0;
        bridge.SetMaterialScalarParam(reinterpret_cast<UeComponentHandle>(comp_alf_w), 0, "Gloss", 0.42f);
        Check(vm_st.cdmi_orig_calls == 0, "vm_get_or_create_mid_reuses_existing_mid_no_clobber");
    }

    // 7) UninstallAll cleanly restores all UFunction::Func pointers and BFL_SpfApi FunctionFlags!
    hooker.UninstallAll();
    uint32_t bfl_flags_after = 0;
    std::memcpy(&bfl_flags_after, static_cast<uint8_t*>(fn_bfl_set) + prof.ufunc_flags, 4);
    void* show_fn_after = nullptr;
    std::memcpy(&show_fn_after, static_cast<uint8_t*>(fn_show_sec) + prof.ufunc_native_ptr, sizeof(void*));
    Check((bfl_flags_after & 0x00000400u) == 0 && show_fn_after == reinterpret_cast<void*>(&VmOrigExecShowSec),
          "vm_uninstall_restores_ufunction_exec_and_flags");

    g_vm_st = nullptr;
}

void TestAuroraDisabledModsAndCfgCalibrators() {
    // 1) Aurora disabled-mod folder detection (.pak.disabled with .ucas/.utoc/mod.ini still present)
    namespace fs = std::filesystem;
    const fs::path tmp_root = fs::temp_directory_path() / L"spf_test_aurora_disabled_mods";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);

    const fs::path dir_disabled = tmp_root / L"Alf_Toggle";
    const fs::path dir_enabled = tmp_root / L"AlfAtelier";
    const fs::path dir_logic = tmp_root / L"PureLogicMod";
    const fs::path dir_prefixed = tmp_root / L"DISABLED_OldMod";
    fs::create_directories(dir_disabled, ec);
    fs::create_directories(dir_enabled, ec);
    fs::create_directories(dir_logic, ec);
    fs::create_directories(dir_prefixed, ec);

    auto touch_file = [](const fs::path& p) {
        std::ofstream f(p, std::ios::binary);
        f << "dummy";
    };
    touch_file(dir_disabled / L"Alf_Toggle_9999_P.pak.disabled");
    touch_file(dir_disabled / L"Alf_Toggle_9999_P.ucas");
    touch_file(dir_disabled / L"Alf_Toggle_9999_P.utoc");
    touch_file(dir_disabled / L"mod.ini");

    touch_file(dir_enabled / L"pakchunk95001-AlfAtelier-WindowsClient_95001_P.pak");
    touch_file(dir_enabled / L"pakchunk95001-AlfAtelier-WindowsClient_95001_P.utoc");

    touch_file(dir_logic / L"mod.ini");
    touch_file(dir_prefixed / L"mod.ini");

    Check(IsAuroraModFolderDisabled(dir_disabled.u8string()), "aurora_pak_disabled_folder_detected");
    Check(!IsAuroraModFolderDisabled(dir_enabled.u8string()), "aurora_active_pak_folder_enabled");
    Check(!IsAuroraModFolderDisabled(dir_logic.u8string()), "aurora_pure_logic_ini_folder_enabled");
    Check(IsAuroraModFolderDisabled(dir_prefixed.u8string()), "aurora_disabled_prefix_folder_detected");
    fs::remove_all(tmp_root, ec);

    // 2) CFG two-step vtable load (`mov r10, [rax + disp32]; call r10`) + ICF-folded empty PrecachePSOs
    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    prof.vtable_process_event = 77;
    prof.ufunc_native_ptr = 0xD8;

    FakeUe54Memory mem;
    auto make_cls = [&](const char* nm, void* super, void* meta_cls) {
        void* c = mem.MakeObject(prof, meta_cls, nullptr, nm, 0x100);
        if (super) FakeUe54Memory::Put<void*>(c, prof.ustruct_super, super);
        return c;
    };
    void* cls_cls = make_cls("Class", nullptr, nullptr);
    void* cls_actor = make_cls("ActorComponent", nullptr, cls_cls);
    void* cls_scene = make_cls("SceneComponent", cls_actor, cls_cls);
    void* cls_prim = make_cls("PrimitiveComponent", cls_scene, cls_cls);
    void* cls_sk = make_cls("SkinnedMeshComponent", cls_prim, cls_cls);
    void* cls_skeletal = make_cls("SkeletalMeshComponent", cls_sk, cls_cls);
    void* cls_btn = make_cls("Button", nullptr, cls_cls);

    void* cdo_actor = mem.MakeObject(prof, cls_actor, nullptr, "Default__ActorComponent", 0x100);
    void* cdo_scene = mem.MakeObject(prof, cls_scene, nullptr, "Default__SceneComponent", 0x100);
    void* cdo_prim = mem.MakeObject(prof, cls_prim, nullptr, "Default__PrimitiveComponent", 0x100);
    void* cdo_sk = mem.MakeObject(prof, cls_sk, nullptr, "Default__SkinnedMeshComponent", 0x100);
    void* cdo_skeletal = mem.MakeObject(prof, cls_skeletal, nullptr, "Default__SkeletalMeshComponent", 0x100);
    void* cdo_btn = mem.MakeObject(prof, cls_btn, nullptr, "Default__Button", 0x100);

    static uint8_t stub_ret_empty[8] = {0xC3};
    static uint8_t stub_ret_false_rax[8] = {0x48, 0x33, 0xC0, 0xC3}; // xor rax, rax; ret
    static uint8_t stub_ret_true_eax[8] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3};
    static uint8_t stub_a[8] = {0x55, 0x48, 0x89, 0xE5, 0x5D, 0xC3};
    static uint8_t stub_b[8] = {0x53, 0x48, 0x89, 0xE5, 0x5B, 0xC3};
    static uint8_t stub_c[8] = {0x56, 0x48, 0x89, 0xE5, 0x5E, 0xC3};
    static uint8_t stub_d[8] = {0x57, 0x48, 0x89, 0xE5, 0x5F, 0xC3};
    static uint8_t stub_e[8] = {0x41, 0x54, 0x41, 0x5C, 0xC3};

    // CFG two-step thunk: Activate -> slot 104 (disp = 0x340): 4C 8B 90 40 03 00 00 (mov r10,[rax+0x340]); 41 FF D2 (call r10); C3
    static uint8_t thunk_act_cfg[32] = {
        0x48, 0x8B, 0x01, 0x4C, 0x8B, 0x90, 0x40, 0x03, 0x00, 0x00, 0x41, 0xFF, 0xD2, 0xC3, 0xCC, 0xCC
    };
    // CFG two-step thunk: SetSkinnedAssetAndUpdate -> slot 162 (disp = 0x510): 48 8B 80 10 05 00 00; FF D0; C3
    static uint8_t thunk_setsk_cfg[32] = {
        0x48, 0x8B, 0x01, 0x48, 0x8B, 0x80, 0x10, 0x05, 0x00, 0x00, 0xFF, 0xD0, 0xC3, 0xCC, 0xCC
    };

    static void* vt_actor[200]{};
    static void* vt_scene[200]{};
    static void* vt_prim[200]{};
    static void* vt_sk[200]{};
    static void* vt_skeletal[200]{};
    static void* vt_btn[200]{};
    for (int i = 0; i < 200; ++i) {
        vt_actor[i] = vt_scene[i] = vt_prim[i] = vt_sk[i] = vt_skeletal[i] = vt_btn[i] = stub_ret_empty;
    }
    vt_actor[104] = vt_scene[104] = vt_prim[104] = vt_sk[104] = vt_skeletal[104] = stub_a; // Activate
    // OnRegister=128, OnUnregister=129, PrecachePSOs=130 (ICF-folded empty on BOTH Actor & Skinned!), ShouldCreateRenderState=131, CreateRenderState_Concurrent=132
    vt_actor[128] = stub_a; vt_scene[128] = stub_b; vt_prim[128] = stub_c; vt_sk[128] = stub_d; vt_skeletal[128] = stub_e;
    vt_actor[129] = stub_a; vt_scene[129] = stub_b; vt_prim[129] = stub_c; vt_sk[129] = stub_d; vt_skeletal[129] = stub_e;
    vt_actor[130] = vt_scene[130] = vt_prim[130] = vt_sk[130] = vt_skeletal[130] = stub_ret_empty; // ICF-folded empty PrecachePSOs!
    vt_actor[131] = stub_ret_false_rax;
    vt_scene[131] = vt_prim[131] = vt_sk[131] = vt_skeletal[131] = stub_ret_true_eax;
    vt_actor[132] = vt_scene[132] = stub_a;
    vt_prim[132] = stub_b;
    vt_sk[132] = vt_skeletal[132] = stub_c;
    // SetSkinnedAssetAndUpdate = 162
    vt_sk[162] = stub_a;
    vt_skeletal[162] = stub_b;

    FakeUe54Memory::Put<void*>(cdo_actor, prof.uobj_vtable, vt_actor);
    FakeUe54Memory::Put<void*>(cdo_scene, prof.uobj_vtable, vt_scene);
    FakeUe54Memory::Put<void*>(cdo_prim, prof.uobj_vtable, vt_prim);
    FakeUe54Memory::Put<void*>(cdo_sk, prof.uobj_vtable, vt_sk);
    FakeUe54Memory::Put<void*>(cdo_skeletal, prof.uobj_vtable, vt_skeletal);
    FakeUe54Memory::Put<void*>(cdo_btn, prof.uobj_vtable, vt_btn);

    void* fn_act = mem.MakeFunction(prof, cls_actor, "Activate", nullptr, 4, nullptr);
    FakeUe54Memory::Put<void*>(fn_act, prof.ufunc_native_ptr, thunk_act_cfg);
    FakeUe54Memory::Put<void*>(cls_actor, prof.ustruct_children, fn_act);

    void* fn_setsk = mem.MakeFunction(prof, cls_sk, "SetSkinnedAssetAndUpdate", nullptr, 16, nullptr);
    FakeUe54Memory::Put<void*>(fn_setsk, prof.ufunc_native_ptr, thunk_setsk_cfg);
    FakeUe54Memory::Put<void*>(cls_sk, prof.ustruct_children, fn_setsk);

    std::vector<uint8_t> gobj_items;
    gobj_items.reserve(128 * prof.fuobject_item_size);
    auto reg_obj = [&](void* o) {
        const int32_t idx = static_cast<int32_t>(gobj_items.size() / prof.fuobject_item_size);
        FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
        const size_t off = gobj_items.size();
        gobj_items.resize(off + prof.fuobject_item_size, 0);
        FakeUe54Memory::Put<void*>(gobj_items.data() + off, prof.fuobject_item_object, o);
        FakeUe54Memory::Put<int32_t>(gobj_items.data() + off, prof.fuobject_item_serial, idx + 1);
    };
    for (void* o : {cls_cls, cls_actor, cls_scene, cls_prim, cls_sk, cls_skeletal, cls_btn,
                    cdo_actor, cdo_scene, cdo_prim, cdo_sk, cdo_skeletal, cdo_btn}) {
        reg_obj(o);
    }
    uint8_t* chunk_ptrs[1] = {gobj_items.data()};
    std::vector<uint8_t> gobjects_buf(0x40, 0);
    FakeUe54Memory::Put<uint8_t**>(gobjects_buf.data(), prof.gobjects_objects_ptr, chunk_ptrs);
    FakeUe54Memory::Put<int32_t>(gobjects_buf.data(), prof.gobjects_num_elements, static_cast<int32_t>(gobj_items.size() / prof.fuobject_item_size));

    Ue54SymbolTable syms;
    syms.gnames = &mem.name_pool;
    syms.gobjects = gobjects_buf.data();
    syms.process_event = &FakeVmProcessEvent;

    SpfUe54LiveBridge bridge;
    bridge.Configure(prof, syms);
    SpfUe54ClassVTableHooker hooker;
    Ue54DiscoveredCdos cdos;
    hooker.VerifyAndDiscover(bridge, cdos);
    Check(cdos.vtable_on_register == 128u && cdos.vtable_on_unregister == 129u &&
              cdos.vtable_set_skinned_asset_and_update == 162u,
          "cfg_two_step_vcall_and_icf_empty_precache_psos_calibrated");
}

struct NativeDetourTestState {
    Ue54ReflectionReader* refl = nullptr;
    void* fn_show_sec = nullptr;
    void* fn_show_all = nullptr;
    std::unordered_map<void*, std::unordered_map<int32_t, bool>> hidden_slots; // comp -> (mat_id -> is_hidden)
    std::unordered_map<void*, std::tuple<bool, bool, bool>> comp_vis; // comp -> (is_vis, owner_hidden, recent)
    volatile uint64_t step_hits = 0;
    volatile uint64_t show_sec_hits = 0;
    volatile uint64_t show_all_hits = 0;
    void* mock_slot_mat = nullptr;
};
NativeDetourTestState* g_nd_st = nullptr;

// Real MSVC /O2 compiled x64 mock mirroring USkinnedMeshComponent::ShowMaterialSection
__declspec(noinline) void __fastcall MockRealShowMaterialSection(
    void* comp,
    int32_t material_id,
    int32_t section_index,
    bool b_show,
    int32_t lod_index) {
    (void)section_index;
    (void)lod_index;
    if (!g_nd_st || !comp) return;
    g_nd_st->show_sec_hits = g_nd_st->show_sec_hits + 1;
    if (material_id >= 0) {
        g_nd_st->hidden_slots[comp][material_id] = !b_show;
    }
}

// Real MSVC /O2 compiled x64 mock mirroring USkinnedMeshComponent::ShowAllMaterialSections
__declspec(noinline) void __fastcall MockRealShowAllMaterialSections(void* comp, int32_t lod_index) {
    (void)lod_index;
    if (!g_nd_st || !comp) return;
    g_nd_st->show_all_hits = g_nd_st->show_all_hits + 1;
    auto& hm = g_nd_st->hidden_slots[comp];
    for (auto& kv : hm) kv.second = false;
}

// Real MSVC /O2 compiled x64 mock mirroring FFrame::Step
__declspec(noinline) void __fastcall MockRealFFrameStep(void* stack, void* obj, void* dest) {
    (void)obj;
    if (!g_nd_st || !stack || !dest) return;
    g_nd_st->step_hits = g_nd_st->step_hits + 1;
    auto** code_slot = reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(stack) + 0x20);
    uint8_t* c = *code_slot;
    const uint8_t op = *c++;
    if (op == 0x1D) { // EX_IntConst
        int32_t v = 0;
        std::memcpy(&v, c, 4);
        c += 4;
        std::memcpy(dest, &v, 4);
    } else if (op == 0x27) { // EX_True
        uint32_t v = 1;
        std::memcpy(dest, &v, 4);
    } else if (op == 0x28) { // EX_False
        uint32_t v = 0;
        std::memcpy(dest, &v, 4);
    }
    *code_slot = c;
}

// Real MSVC /O2 compiled x64 mock mirroring FFrame::StepExplicitProperty (called when Stack.Code == nullptr!)
__declspec(noinline) void __fastcall MockRealStepExplicitProperty(void* stack, void* dest, size_t prop_off, size_t prop_sz) {
    if (!stack || !dest) return;
    uint8_t* locals = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(stack) + 0x28);
    if (!locals) return;
    if (prop_sz == 1) {
        uint32_t v = locals[prop_off] ? 1u : 0u;
        std::memcpy(dest, &v, 4);
    } else {
        std::memcpy(dest, locals + prop_off, prop_sz);
    }
}

// Real MSVC /O2 compiled x64 UE 5.4 DEFINE_FUNCTION(USkinnedMeshComponent::execShowMaterialSection)
// Mirrors exact UE 5.4 FFrame::StepCompiledIn (4x if(Code) Step() else StepExplicitProperty() + P_FINISH + native call!)
__declspec(noinline) void __fastcall MockRealExecShowMaterialSection(void* context, void* stack, void* result) {
    (void)result;
    auto** code_slot = reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(stack) + 0x20);
    void* stack_obj = *reinterpret_cast<void**>(static_cast<uint8_t*>(stack) + 0x18);
    int32_t mat_id = 0, sec_idx = -1, lod_idx = 0;
    uint32_t b_show32 = 0;
    if (*code_slot) MockRealFFrameStep(stack, stack_obj, &mat_id);
    else MockRealStepExplicitProperty(stack, &mat_id, 0, 4);
    if (*code_slot) MockRealFFrameStep(stack, stack_obj, &sec_idx);
    else MockRealStepExplicitProperty(stack, &sec_idx, 4, 4);
    if (*code_slot) MockRealFFrameStep(stack, stack_obj, &b_show32);
    else MockRealStepExplicitProperty(stack, &b_show32, 8, 1);
    if (*code_slot) MockRealFFrameStep(stack, stack_obj, &lod_idx);
    else MockRealStepExplicitProperty(stack, &lod_idx, 12, 4);
    *code_slot += !!(*code_slot); // P_FINISH
    MockRealShowMaterialSection(context, mat_id, sec_idx, b_show32 != 0, lod_idx);
}

// Real MSVC /O2 compiled x64 UE 5.4 DEFINE_FUNCTION(USkinnedMeshComponent::execShowAllMaterialSections)
__declspec(noinline) void __fastcall MockRealExecShowAllMaterialSections(void* context, void* stack, void* result) {
    (void)result;
    auto** code_slot = reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(stack) + 0x20);
    void* stack_obj = *reinterpret_cast<void**>(static_cast<uint8_t*>(stack) + 0x18);
    int32_t lod_idx = 0;
    if (*code_slot) MockRealFFrameStep(stack, stack_obj, &lod_idx);
    else MockRealStepExplicitProperty(stack, &lod_idx, 0, 4);
    *code_slot += !!(*code_slot); // P_FINISH
    MockRealShowAllMaterialSections(context, lod_idx);
}

void __fastcall NativeDetourFakeProcessEvent(void* obj, void* ufunc, void* params) {
    if (!g_nd_st || !g_nd_st->refl || !obj || !ufunc) return;
    const std::string fn = g_nd_st->refl->GetObjectName(ufunc);
    if (fn == "ShowMaterialSection" || fn == "ShowAllMaterialSections") {
        // Mirror UObject::ProcessEvent -> UFunction::Func(obj, NewStack{Code=nullptr, Locals=params}, nullptr)
        alignas(16) uint8_t fake_stack[0x40]{};
        std::memcpy(fake_stack + 0x18, &obj, sizeof(void*));
        std::memcpy(fake_stack + 0x28, &params, sizeof(void*));
        const auto& prof = g_nd_st->refl->Profile();
        UeNativeFuncPtr fn_ptr = nullptr;
        std::memcpy(&fn_ptr, static_cast<const uint8_t*>(ufunc) + prof.ufunc_native_ptr, sizeof(void*));
        if (fn_ptr) fn_ptr(obj, fake_stack, nullptr);
        return;
    }
    if (fn == "IsMaterialSectionShown" && params) {
        int32_t mat_id = 0;
        std::memcpy(&mat_id, params, 4);
        bool hidden = false;
        if (auto it = g_nd_st->hidden_slots.find(obj); it != g_nd_st->hidden_slots.end()) {
            if (auto sit = it->second.find(mat_id); sit != it->second.end()) hidden = sit->second;
        }
        static_cast<uint8_t*>(params)[8] = hidden ? 0u : 1u;
        return;
    }
    if (fn == "GetNumLODs" && params) {
        int32_t n = 1;
        std::memcpy(params, &n, 4);
        return;
    }
    if (fn == "IsVisible" && params) {
        bool v = true;
        if (auto it = g_nd_st->comp_vis.find(obj); it != g_nd_st->comp_vis.end()) v = std::get<0>(it->second);
        static_cast<uint8_t*>(params)[0] = v ? 1u : 0u;
        return;
    }
    if (fn == "GetOwner" && params) {
        void* outer = const_cast<void*>(g_nd_st->refl->GetObjectOuter(obj));
        std::memcpy(params, &outer, sizeof(void*));
        return;
    }
    if (fn == "IsHidden" && params) {
        // Query whether any component owned by `obj` is marked owner_hidden
        bool hid = false;
        for (const auto& [comp_p, tup] : g_nd_st->comp_vis) {
            if (g_nd_st->refl->GetObjectOuter(comp_p) == obj) {
                hid = std::get<1>(tup);
                break;
            }
        }
        static_cast<uint8_t*>(params)[0] = hid ? 1u : 0u;
        return;
    }
    if (fn == "WasRecentlyRendered" && params) {
        bool rec = false;
        if (auto it = g_nd_st->comp_vis.find(obj); it != g_nd_st->comp_vis.end()) rec = std::get<2>(it->second);
        static_cast<uint8_t*>(params)[4] = rec ? 1u : 0u;
        return;
    }
    if (fn == "GetMaterial" && params) {
        void* m = g_nd_st->mock_slot_mat;
        std::memcpy(static_cast<uint8_t*>(params) + 8, &m, sizeof(void*));
        return;
    }
    if (fn == "SetMaterial" && params) {
        return;
    }
}

void TestNativeCppDetourAndFormationRegression() {
    // 1) Disassemble REAL MSVC /O2 compiled x64 execShowMaterialSection & execShowAllMaterialSections
    //    (including 4x StepCompiledIn -> Step + StepExplicitProperty cross-exclusion, both WITH and WITHOUT fframe_step_addr!)
    auto always_read = [](const void* p, size_t) { return p != nullptr; };
    auto always_exec = [](const void* p) { return p != nullptr; };
    const auto r_show = ResolveNativeCalleeFromUeExecThunk(
        reinterpret_cast<const void*>(&MockRealExecShowMaterialSection),
        reinterpret_cast<uintptr_t>(&MockRealFFrameStep),
        0, 0, always_read, always_exec);
    const auto r_all = ResolveNativeCalleeFromUeExecThunk(
        reinterpret_cast<const void*>(&MockRealExecShowAllMaterialSections),
        reinterpret_cast<uintptr_t>(&MockRealFFrameStep),
        0, 0, always_read, always_exec, r_show.repeated_helper_addrs);
    const auto r_show_nostep = ResolveNativeCalleeFromUeExecThunk(
        reinterpret_cast<const void*>(&MockRealExecShowMaterialSection),
        0, 0, 0, always_read, always_exec);
    const auto r_all_nostep = ResolveNativeCalleeFromUeExecThunk(
        reinterpret_cast<const void*>(&MockRealExecShowAllMaterialSections),
        0, 0, 0, always_read, always_exec, r_show_nostep.repeated_helper_addrs);
    Check(r_show.callee_addr == reinterpret_cast<uintptr_t>(&MockRealShowMaterialSection) && r_show.saw_p_finish,
          "x64_disasm_resolves_real_compiled_show_material_section");
    Check(r_all.callee_addr == reinterpret_cast<uintptr_t>(&MockRealShowAllMaterialSections) && r_all.saw_p_finish,
          "x64_disasm_resolves_real_compiled_show_all_material_sections");
    Check(r_show_nostep.callee_addr == reinterpret_cast<uintptr_t>(&MockRealShowMaterialSection) &&
              r_all_nostep.callee_addr == reinterpret_cast<uintptr_t>(&MockRealShowAllMaterialSections),
          "x64_disasm_resolves_both_even_without_fframe_step_addr");

    // 2) Full Silver Palace Formation (T / SPPresentalRole) End-to-End Regression Test:
    //    - Native C++ SPAvatarPart_SkeletalMesh calling ShowMaterialSection(10, -1, true, 0) AFTER SetSkeletalMesh
    //    - Both SPF-managed (Munin_Toggle) and third-party observed (AlfAtelier) on SPPresentalRole
    //    - Formation SPPresentalRole classification (EntitySource::Ui) + WasRecentlyRendered==false hotkey fallback!
    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    prof.vtable_process_event = 77;
    prof.ufunc_native_ptr = 0xD8;
    prof.skinned_mesh_asset = 0x200;

    FakeUe54Memory mem;
    auto make_cls = [&](const char* nm, void* super, void* meta_cls) {
        void* c = mem.MakeObject(prof, meta_cls, nullptr, nm, 0x100);
        if (super) FakeUe54Memory::Put<void*>(c, prof.ustruct_super, super);
        return c;
    };
    void* cls_cls = make_cls("Class", nullptr, nullptr);
    void* cls_sk = make_cls("SkinnedMeshComponent", nullptr, cls_cls);
    void* cls_skeletal = make_cls("SkeletalMeshComponent", cls_sk, cls_cls);
    void* cls_sp_char = make_cls("SPCharacter", nullptr, cls_cls);
    void* cls_presental = make_cls("SPPresentalRole", cls_sp_char, cls_cls);
    void* cls_mesh = make_cls("SkeletalMesh", nullptr, cls_cls);

    // UFunctions on SkinnedMeshComponent
    void* p_lod = mem.MakeProp(prof, "LODIndex", 12, 4, 0x80ULL);
    void* p_show = mem.MakeProp(prof, "bShow", 8, 1, 0x80ULL, p_lod, "BoolProperty");
    void* p_sec = mem.MakeProp(prof, "SectionIndex", 4, 4, 0x80ULL, p_show);
    void* p_mat = mem.MakeProp(prof, "MaterialID", 0, 4, 0x80ULL, p_sec);
    void* fn_show_sec = mem.MakeFunction(prof, cls_sk, "ShowMaterialSection", p_mat, 16, nullptr);
    FakeUe54Memory::Put<uint32_t>(fn_show_sec, prof.ufunc_flags, 0x00000400u);
    FakeUe54Memory::Put<void*>(fn_show_sec, prof.ufunc_native_ptr, reinterpret_cast<void*>(&MockRealExecShowMaterialSection));

    void* p_all_lod = mem.MakeProp(prof, "LODIndex", 0, 4, 0x80ULL);
    void* fn_show_all = mem.MakeFunction(prof, cls_sk, "ShowAllMaterialSections", p_all_lod, 4, fn_show_sec);
    FakeUe54Memory::Put<uint32_t>(fn_show_all, prof.ufunc_flags, 0x00000400u);
    FakeUe54Memory::Put<void*>(fn_show_all, prof.ufunc_native_ptr, reinterpret_cast<void*>(&MockRealExecShowAllMaterialSections));

    void* p_ish_ret = mem.MakeProp(prof, "ReturnValue", 8, 1, 0x80ULL | 0x400ULL, nullptr, "BoolProperty");
    void* p_ish_lod = mem.MakeProp(prof, "LODIndex", 4, 4, 0x80ULL, p_ish_ret);
    void* p_ish_mat = mem.MakeProp(prof, "MaterialID", 0, 4, 0x80ULL, p_ish_lod);
    void* fn_is_shown = mem.MakeFunction(prof, cls_sk, "IsMaterialSectionShown", p_ish_mat, 12, fn_show_all);

    void* p_lods_ret = mem.MakeProp(prof, "ReturnValue", 0, 4, 0x80ULL | 0x400ULL);
    void* fn_num_lods = mem.MakeFunction(prof, cls_sk, "GetNumLODs", p_lods_ret, 4, fn_is_shown);

    void* p_vis_ret = mem.MakeProp(prof, "ReturnValue", 0, 1, 0x80ULL | 0x400ULL, nullptr, "BoolProperty");
    void* fn_is_vis = mem.MakeFunction(prof, cls_sk, "IsVisible", p_vis_ret, 1, fn_num_lods);

    void* p_own_ret = mem.MakeProp(prof, "ReturnValue", 0, 8, 0x80ULL | 0x400ULL, nullptr, "ObjectProperty");
    void* fn_get_own = mem.MakeFunction(prof, cls_sk, "GetOwner", p_own_ret, 8, fn_is_vis);

    void* p_rec_ret = mem.MakeProp(prof, "ReturnValue", 4, 1, 0x80ULL | 0x400ULL, nullptr, "BoolProperty");
    void* p_rec_tol = mem.MakeProp(prof, "Tolerance", 0, 4, 0x80ULL, p_rec_ret, "FloatProperty");
    void* fn_recent = mem.MakeFunction(prof, cls_sk, "WasRecentlyRendered", p_rec_tol, 8, fn_get_own);
    FakeUe54Memory::Put<void*>(cls_sk, prof.ustruct_children, fn_recent);

    void* p_hid_ret = mem.MakeProp(prof, "ReturnValue", 0, 1, 0x80ULL | 0x400ULL, nullptr, "BoolProperty");
    void* fn_is_hid = mem.MakeFunction(prof, cls_sp_char, "IsHidden", p_hid_ret, 1, nullptr);
    FakeUe54Memory::Put<void*>(cls_sp_char, prof.ustruct_children, fn_is_hid);

    static void* vt_sk[100]{};
    static void* vt_skeletal[100]{};
    static void* vt_actor[100]{};
    vt_sk[prof.vtable_process_event] = reinterpret_cast<void*>(&NativeDetourFakeProcessEvent);
    vt_skeletal[prof.vtable_process_event] = reinterpret_cast<void*>(&NativeDetourFakeProcessEvent);
    vt_actor[prof.vtable_process_event] = reinterpret_cast<void*>(&NativeDetourFakeProcessEvent);

    void* cdo_sk = mem.MakeObject(prof, cls_sk, nullptr, "Default__SkinnedMeshComponent", 0x240);
    void* cdo_skeletal = mem.MakeObject(prof, cls_skeletal, nullptr, "Default__SkeletalMeshComponent", 0x240);
    FakeUe54Memory::Put<void*>(cdo_sk, prof.uobj_vtable, vt_sk);
    FakeUe54Memory::Put<void*>(cdo_skeletal, prof.uobj_vtable, vt_skeletal);

    void* pkg_munin = mem.MakeObject(prof, nullptr, nullptr, "/Game/ArtRes/CharRes/Hero/Munin/Default/Role/Meshes/Combat/SK_MuninDefault_C_Body01");
    void* mesh_munin = mem.MakeObject(prof, cls_mesh, pkg_munin, "SK_MuninDefault_C_Body01");
    void* pkg_alf = mem.MakeObject(prof, nullptr, nullptr, "/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01");
    void* mesh_alf = mem.MakeObject(prof, cls_mesh, pkg_alf, "SK_AlfDefault_C_Body01");
    void* pkg_ash = mem.MakeObject(prof, nullptr, nullptr, "/Game/ArtRes/CharRes/Hero/Ashley/Default/Role/Meshes/Combat/SK_AshleyDefault_C_Body01");
    void* mesh_ash = mem.MakeObject(prof, cls_mesh, pkg_ash, "SK_AshleyDefault_C_Body01");

    void* act_munin_world = mem.MakeObject(prof, cls_sp_char, nullptr, "SPCharacter_Munin_1001_0");
    void* act_munin_pres = mem.MakeObject(prof, cls_presental, nullptr, "SPCharacter_Munin_1001_1");
    void* act_alf_world = mem.MakeObject(prof, cls_sp_char, nullptr, "SPCharacter_Alf_1004_0");
    void* act_alf_pres = mem.MakeObject(prof, cls_presental, nullptr, "SPCharacter_Alf_1004_1");
    void* act_ash_pres = mem.MakeObject(prof, cls_presental, nullptr, "SPCharacter_Ashley_1002_1");
    for (void* a : {act_munin_world, act_munin_pres, act_alf_world, act_alf_pres, act_ash_pres}) {
        FakeUe54Memory::Put<void*>(a, prof.uobj_vtable, vt_actor);
    }

    auto make_comp = [&](void* outer, const char* name, void* mesh) {
        void* c = mem.MakeObject(prof, cls_skeletal, outer, name, 0x240);
        FakeUe54Memory::Put<void*>(c, prof.uobj_vtable, vt_skeletal);
        FakeUe54Memory::Put<void*>(c, prof.skinned_mesh_asset, mesh);
        return c;
    };
    void* comp_munin_world = make_comp(act_munin_world, "CharacterMesh0", mesh_munin);
    void* comp_munin_pres = make_comp(act_munin_pres, "CharacterMesh0", mesh_munin);
    void* comp_alf_world = make_comp(act_alf_world, "CharacterMesh0", mesh_alf);
    void* comp_alf_pres = make_comp(act_alf_pres, "CharacterMesh0", mesh_alf);
    void* comp_ash_pres = make_comp(act_ash_pres, "CharacterMesh0", mesh_ash);

    std::vector<uint8_t> gobj_items;
    gobj_items.reserve(128 * prof.fuobject_item_size);
    auto reg_obj = [&](void* o) {
        const int32_t idx = static_cast<int32_t>(gobj_items.size() / prof.fuobject_item_size);
        FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
        const size_t off = gobj_items.size();
        gobj_items.resize(off + prof.fuobject_item_size, 0);
        FakeUe54Memory::Put<void*>(gobj_items.data() + off, prof.fuobject_item_object, o);
        FakeUe54Memory::Put<int32_t>(gobj_items.data() + off, prof.fuobject_item_serial, idx + 1);
    };
    for (void* o : {cls_cls, cls_sk, cls_skeletal, cls_sp_char, cls_presental, cls_mesh,
                    cdo_sk, cdo_skeletal, pkg_munin, mesh_munin, pkg_alf, mesh_alf, pkg_ash, mesh_ash,
                    act_munin_world, act_munin_pres, act_alf_world, act_alf_pres, act_ash_pres,
                    comp_munin_world, comp_munin_pres, comp_alf_world, comp_alf_pres, comp_ash_pres}) {
        reg_obj(o);
    }
    for (void* fn : mem.created_functions) reg_obj(fn);
    uint8_t* chunk_ptrs[1] = {gobj_items.data()};
    std::vector<uint8_t> gobjects_buf(0x40, 0);
    FakeUe54Memory::Put<uint8_t**>(gobjects_buf.data(), prof.gobjects_objects_ptr, chunk_ptrs);
    FakeUe54Memory::Put<int32_t>(gobjects_buf.data(), prof.gobjects_num_elements, static_cast<int32_t>(gobj_items.size() / prof.fuobject_item_size));

    SpfStateStore store;
    {
        std::vector<ModProgram> progs;
        auto add_mod = [&](const std::string& ini_text) {
            IniDocument doc;
            ModProgram p;
            Check(ParseIniText(ini_text, "test.ini", doc) && CompileModProgramFromIni(doc, ".", p), "nd_compile_mod");
            progs.push_back(std::move(p));
        };
        add_mod(
            "[Mod]\nformat=1\nid=Munin_Toggle\nname=Munin\ntype=mod\n"
            "[TargetMesh]\nmeshes=/Game/ArtRes/CharRes/Hero/Munin/Default/Role/Meshes/Combat/SK_MuninDefault_C_Body01\n"
            "[ToggleGroupClothes]\nid=clothes\nkey=NumPadOne\ndefault=1\nmanaged=10, 11\n"
            "state.0.label=Show\nstate.0.hide=\nstate.1.label=Hide\nstate.1.hide=10, 11\n");
        add_mod(
            "[Mod]\nformat=1\nid=Ashley_Default_Toggle\nname=Ashley\ntype=mod\n"
            "[TargetMesh]\nmeshes=/Game/ArtRes/CharRes/Hero/Ashley/Default/Role/Meshes/Combat/SK_AshleyDefault_C_Body01\n"
            "[ToggleGroupArmor]\nid=armor\nkey=NumPadOne\ndefault=0\nmanaged=9\n"
            "state.0.label=Show\nstate.0.hide=\nstate.1.label=Hide\nstate.1.hide=9\n");
        store.PublishGeneration(std::move(progs));
    }

    Ue54SymbolTable syms;
    syms.gnames = &mem.name_pool;
    syms.gobjects = gobjects_buf.data();
    syms.process_event = &NativeDetourFakeProcessEvent;
    SpfUe54LiveBridge bridge;
    bridge.Configure(prof, syms);

    NativeDetourTestState nd_st;
    nd_st.refl = &bridge.Reflection();
    nd_st.fn_show_sec = fn_show_sec;
    nd_st.fn_show_all = fn_show_all;
    g_nd_st = &nd_st;

    SpfUeRuntime rt;
    rt.SetBackend(&bridge);
    SpfUiOrchestrator orch;
    GlobalConfig cfg = GlobalConfig::Defaults();
    LiveBridgeContext lctx{store, rt, orch, cfg};
    ExprEvalContext env;

    SpfUe54ClassVTableHooker hooker;

    Ue54DiscoveredCdos cdos;
    cdos.skinned_mesh_cdo = cdo_sk;
    cdos.skeletal_mesh_cdo = cdo_skeletal;
    cdos.fframe_step_fn = &MockRealFFrameStep;
    int calibration_wakes = 0;
    hooker.SetCalibrationWake([&]() { ++calibration_wakes; });
    hooker.InstallHooksForDiscoveredCdos(cdos, &bridge, &lctx);
    Check(calibration_wakes == 1 && !hooker.HasNativeShowMaterialSectionHook(),
          "calibration_deferred_out_of_registration");
    hooker.TryLateCalibrateNativeShowHooks(bridge, &lctx);
    Check(calibration_wakes == 2 && hooker.HasNativeShowMaterialSectionHook() &&
          !hooker.HasNativeShowAllSectionsHook(), "one_calibration_stage_per_event");
    hooker.TryLateCalibrateNativeShowHooks(bridge, &lctx);
    Check(calibration_wakes == 2, "calibration_idle_after_second_stage");
    Check(hooker.HasNativeShowMaterialSectionHook(), "nd_native_cpp_show_section_detour_installed_and_verified");
    Check(hooker.HasNativeShowAllSectionsHook(), "nd_native_cpp_show_all_detour_installed");
    Check(hooker.HookedVTableCount() == 0, "nd_zero_mesh_process_event_vtable_hooks_installed");

    // Bind overworld components first
    hooker.TryBindSingleComponentOnDemand(comp_munin_world, bridge, cdos, rt, store, env, 1000);
    Check(nd_st.hidden_slots[comp_munin_world][10] && nd_st.hidden_slots[comp_munin_world][11],
          "nd_munin_world_frame0_hides_slots_10_11");

    // Simulate Blueprint VM calling ShowMaterialSection(10, -1, true, 0) on managed Munin ->
    // DetourShowMaterialSection handles BOTH Blueprint & C++ callers from ONE single source of truth (zero double decode)!
    {
        uint8_t bp_code[32]{};
        size_t o = 0;
        auto push_i32 = [&](int32_t v) { bp_code[o++] = 0x1D; std::memcpy(bp_code + o, &v, 4); o += 4; };
        push_i32(10);    // MaterialID = 10
        push_i32(-1);    // SectionIndex = -1
        bp_code[o++] = 0x27; // EX_True (bShow = true)
        push_i32(0);     // LODIndex = 0
        bp_code[o++] = 0x16; // EX_EndFunctionParms
        alignas(16) uint8_t bp_stack[0x40]{};
        uint8_t* code_ptr = bp_code;
        std::memcpy(bp_stack + 0x18, &comp_munin_world, sizeof(void*));
        std::memcpy(bp_stack + 0x20, &code_ptr, sizeof(void*));
        UeNativeFuncPtr hooked_exec = nullptr;
        std::memcpy(&hooked_exec, static_cast<const uint8_t*>(fn_show_sec) + prof.ufunc_native_ptr, sizeof(void*));
        const uint64_t steps_before = nd_st.step_hits;
        hooked_exec(comp_munin_world, bp_stack, nullptr);
        // UE's own execShowMaterialSection ran MockRealFFrameStep exactly 4 times (NOT 8x double-decoded!)
        Check(nd_st.hidden_slots[comp_munin_world][10] && (nd_st.step_hits - steps_before) == 4u,
              "nd_bp_vm_managed_show_section_routed_via_5line_tagger_single_source_of_truth");
    }

    // Now simulate pressing T (Formation!): SPPresentalRole actors spawn for Munin and Ashley!
    hooker.TryBindSingleComponentOnDemand(comp_munin_pres, bridge, cdos, rt, store, env, 2000);
    hooker.TryBindSingleComponentOnDemand(comp_ash_pres, bridge, cdos, rt, store, env, 2000);

    const auto counts = rt.CollectEntityCounts();
    Check(counts.count("Munin_Toggle") > 0 && counts.at("Munin_Toggle").ui_count == 1 && counts.at("Munin_Toggle").world_count == 1,
          "nd_sppresentalrole_classified_as_entity_source_ui");
    Check(nd_st.hidden_slots[comp_munin_pres][10] && nd_st.hidden_slots[comp_munin_pres][11],
          "nd_formation_munin_frame0_hides_slots_10_11");

    // CRITICAL: Simulate Silver Palace pure C++ SPAvatarPart_SkeletalMesh calling ShowMaterialSection(..., true, 0)
    // DIRECTLY in C++ right after SetSkeletalMesh (bypassing ProcessEvent and UFunction::Func)!
    MockRealShowMaterialSection(comp_munin_pres, 10, -1, true, 0);
    MockRealShowMaterialSection(comp_munin_pres, 11, -1, true, 0);

    Check(nd_st.hidden_slots[comp_munin_pres][10] && nd_st.hidden_slots[comp_munin_pres][11],
          "nd_direct_cpp_show_section_blocked_on_formation_munin_zero_flicker");
    Check(hooker.NativeShowSectionGuardHits() >= 2u, "nd_native_cpp_guard_hits_counted");

    // Direct C++ ShowAllMaterialSections(0) must also be immediately healed on Munin!
    MockRealShowAllMaterialSections(comp_munin_pres, 0);
    Check(nd_st.hidden_slots[comp_munin_pres][10] && nd_st.hidden_slots[comp_munin_pres][11],
          "nd_direct_cpp_show_all_immediately_re_hides_formation_munin");

    // Formation (T) hotkey test: overworld Munin hidden, Formation Munin vis=1/hid=0/recent=0, Ashley hidden!
    nd_st.comp_vis[comp_munin_world] = {true, true, false};  // owner_hidden = true
    nd_st.comp_vis[comp_munin_pres] = {true, false, false};  // visible in Formation UI, WasRecentlyRendered=false!
    nd_st.comp_vis[comp_ash_pres] = {false, false, false};   // not on stage

    std::unordered_set<std::string> active, pref;
    std::vector<std::string> off;
    Check(rt.CollectOnScreenActiveModIds(active, pref, &off), "nd_formation_onscreen_supported");
    Check(active.count("Munin_Toggle") == 1 && active.count("Ashley_Default_Toggle") == 0,
          "nd_formation_hotkey_activates_visible_sppresentalrole_when_recent_false");

    SpfInputRouter router;
    router.SetGlobalConfig(cfg);
    router.SetWindowFocused(true);
    const auto k_res = router.OnKeyEvent(0x61 /* VK_NUMPAD1 */, true, kModNone, store, env, &active, &pref);
    Check(k_res.consumed && !k_res.commands.empty(), "nd_formation_numpad1_dispatches_munin_toggle");
    rt.ApplyCommands(k_res.commands, store, env);
    Check(!nd_st.hidden_slots[comp_munin_pres][10] && !nd_st.hidden_slots[comp_munin_pres][11],
          "nd_formation_numpad1_immediately_toggles_munin_clothes_visible");

    // Overworld gameplay strict check: when world Munin has recent=true, offscreen unhidden Ashley preview (recent=false) is EXCLUDED!
    nd_st.comp_vis[comp_munin_world] = {true, false, true};  // on-screen in overworld
    nd_st.comp_vis[comp_munin_pres] = {true, false, false};  // pooled UI actor
    nd_st.comp_vis[comp_ash_pres] = {true, false, false};    // unhidden underground preview actor
    Check(rt.CollectOnScreenActiveModIds(active, pref, &off), "nd_overworld_onscreen_supported");
    Check(active.count("Munin_Toggle") == 1 && active.count("Ashley_Default_Toggle") == 0,
          "nd_overworld_strict_recent_still_excludes_offscreen_preview");

    // Regression: FindLoadedObjectByPathOrName(require_class=true) resolves AnimBlueprintGeneratedClass
    // AND pooled PlotActor component swapping SkinnedAsset (Munin -> Ashley) evicts stale per-component caches!
    {
        void* cls_abp_gen_type = mem.MakeObject(prof, cls_cls, nullptr, "AnimBlueprintGeneratedClass");
        void* pkg_abp_custom = mem.MakeObject(prof, nullptr, nullptr, "/Game/ModContent/Rosy/Anim/ABP_Rosy_Interact_PP");
        void* cls_abp_custom = mem.MakeObject(prof, cls_abp_gen_type, pkg_abp_custom, "ABP_Rosy_Interact_PP_C");
        void* comp_other = make_comp(act_munin_pres, "OtherMesh", mesh_ash);
        void* comp_pool = make_comp(act_munin_pres, "PooledPlotMesh", mesh_munin);
        void* pkg_mi = mem.MakeObject(prof, nullptr, nullptr, "/Game/ArtRes/CharRes/Hero/Munin/MI_Munin");
        void* mat_orig = mem.MakeObject(prof, cls_cls, pkg_mi, "MI_Munin");
        void* p_gm_ret = mem.MakeProp(prof, "ReturnValue", 8, 8, 0x80ULL | 0x400ULL, nullptr, "ObjectProperty");
        void* p_gm_idx = mem.MakeProp(prof, "ElementIndex", 0, 4, 0x80ULL, p_gm_ret);
        void* fn_get_mat = mem.MakeFunction(prof, cls_sk, "GetMaterial", p_gm_idx, 16, fn_recent);
        void* p_sm_mat = mem.MakeProp(prof, "Material", 8, 8, 0x80ULL, nullptr, "ObjectProperty");
        void* p_sm_idx = mem.MakeProp(prof, "ElementIndex", 0, 4, 0x80ULL, p_sm_mat);
        void* fn_set_mat = mem.MakeFunction(prof, cls_sk, "SetMaterial", p_sm_idx, 16, fn_get_mat);
        FakeUe54Memory::Put<void*>(cls_sk, prof.ustruct_children, fn_set_mat);
        for (void* o : {cls_abp_gen_type, pkg_abp_custom, cls_abp_custom, comp_other, comp_pool, pkg_mi, mat_orig, fn_get_mat, fn_set_mat}) reg_obj(o);
        chunk_ptrs[0] = gobj_items.data();
        FakeUe54Memory::Put<int32_t>(gobjects_buf.data(), prof.gobjects_num_elements, static_cast<int32_t>(gobj_items.size() / prof.fuobject_item_size));

        Check(bridge.Reflection().FindLoadedObjectByPathOrName(
                  "/Game/ModContent/Rosy/Anim/ABP_Rosy_Interact_PP.ABP_Rosy_Interact_PP_C", true) == cls_abp_custom,
              "find_loaded_object_resolves_anim_blueprint_generated_class");

        hooker.TryBindSingleComponentOnDemand(comp_pool, bridge, cdos, rt, store, env, 1300);
        nd_st.mock_slot_mat = mat_orig;
        bridge.SetMaterialAsset(reinterpret_cast<UeComponentHandle>(comp_pool), 0, "/Game/ArtRes/CharRes/Hero/Munin/MI_Munin");
        Check(bridge.HasAnySavedSlotMaterialsFast() &&
                  bridge.HasSavedSlotMaterialForCompFast(comp_pool) &&
                  !bridge.HasSavedSlotMaterialForCompFast(comp_other),
              "pooled_plot_actor_saved_slot_material_bloom_isolated_to_edited_component");
        // Re-binding the SAME SkinnedAsset must preserve saved_slot_materials_!
        hooker.TryBindSingleComponentOnDemand(comp_pool, bridge, cdos, rt, store, env, 1320);
        Check(bridge.HasSavedSlotMaterialForCompFast(comp_pool),
              "pooled_plot_actor_same_asset_rebind_preserves_saved_slot_materials");
        // Swapping to a DIFFERENT SkinnedAsset (Munin -> Ashley) MUST evict Munin's saved_slot_materials_!
        FakeUe54Memory::Put<void*>(comp_pool, prof.skinned_mesh_asset, mesh_ash);
        hooker.TryBindSingleComponentOnDemand(comp_pool, bridge, cdos, rt, store, env, 1350);
        Check(!bridge.HasAnySavedSlotMaterialsFast() &&
                  !bridge.HasSavedSlotMaterialForCompFast(comp_pool) &&
                  rt.IsComponentManaged(reinterpret_cast<UeComponentHandle>(comp_pool)),
              "pooled_plot_actor_asset_swap_evicts_old_character_caches_and_rebinds_cleanly");
        nd_st.mock_slot_mat = nullptr;
    }

    // Clean UninstallAll restores original bytes of MockRealShowMaterialSection!
    hooker.UninstallAll();
    Check(!hooker.HasNativeShowMaterialSectionHook() && !hooker.HasNativeShowAllSectionsHook(),
          "nd_uninstall_cleanly_removes_x64_detours");
    MockRealShowMaterialSection(comp_munin_pres, 10, -1, false, 0);
    Check(nd_st.hidden_slots[comp_munin_pres][10], "nd_unhooked_direct_cpp_call_works_normally");

    g_nd_st = nullptr;
}

void TestPrebakedDdsDeferredIconsZeroAllocFNameAndDebounce() {
    // ------------------------------------------------------------------------
    // 1) Pre-baked .dds parser (DX10 BC7_SRGB->UNORM, legacy RGBA8, truncated reject)
    //    + SpfResourceManager .dds-first & deferred off-lock FlushPendingLoads
    // ------------------------------------------------------------------------
    const auto tmp_dir = std::filesystem::temp_directory_path() / "spf_test_dds_deferred";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir / "icons", ec);

    auto put_u32 = [](std::vector<uint8_t>& buf, size_t off, uint32_t v) {
        std::memcpy(buf.data() + off, &v, sizeof(v));
    };

    // Helper: write a DX10 BC7_UNORM_SRGB (99) 8x8 2-mip .dds (mip0: 2x2 blocks = 64B, mip1: 1x1 block = 16B)
    auto write_bc7_dds = [&](const std::filesystem::path& path, bool truncate) {
        std::vector<uint8_t> dds(4 + 124 + 20 + 80, 0);
        put_u32(dds, 0, 0x20534444u); // "DDS "
        put_u32(dds, 4 + 0, 124u);    // dwSize
        put_u32(dds, 4 + 8, 8u);      // dwHeight
        put_u32(dds, 4 + 12, 8u);     // dwWidth
        put_u32(dds, 4 + 24, 2u);     // dwMipMapCount
        put_u32(dds, 4 + 72, 32u);    // ddspf.dwSize
        put_u32(dds, 4 + 76, 0x4u);   // DDPF_FOURCC
        put_u32(dds, 4 + 80, 0x30315844u); // "DX10"
        put_u32(dds, 128 + 0, 99u);   // DXGI_FORMAT_BC7_UNORM_SRGB
        put_u32(dds, 128 + 4, 3u);    // D3D11_RESOURCE_DIMENSION_TEXTURE2D
        put_u32(dds, 128 + 12, 1u);   // arraySize = 1
        for (size_t i = 0; i < 80; ++i) dds[148 + i] = static_cast<uint8_t>(i & 0xFFu);
        if (truncate) dds.resize(148 + 40);
        std::ofstream ofs(path, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(dds.data()), static_cast<std::streamsize>(dds.size()));
    };

    // Helper: write a legacy 32-bit RGBA8 4x4 2-mip .dds (mip0: 64B, mip1: 16B)
    auto write_rgba8_dds = [&](const std::filesystem::path& path) {
        std::vector<uint8_t> dds(4 + 124 + 80, 0);
        put_u32(dds, 0, 0x20534444u);
        put_u32(dds, 4 + 0, 124u);
        put_u32(dds, 4 + 8, 4u);
        put_u32(dds, 4 + 12, 4u);
        put_u32(dds, 4 + 24, 2u);
        put_u32(dds, 4 + 72, 32u);
        put_u32(dds, 4 + 76, 0x41u); // DDPF_RGB | DDPF_ALPHAPIXELS
        put_u32(dds, 4 + 84, 32u);
        put_u32(dds, 4 + 88, 0x000000FFu);
        put_u32(dds, 4 + 92, 0x0000FF00u);
        put_u32(dds, 4 + 96, 0x00FF0000u);
        put_u32(dds, 4 + 100, 0xFF000000u);
        std::ofstream ofs(path, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(dds.data()), static_cast<std::streamsize>(dds.size()));
    };

    const auto bc7_path = tmp_dir / "icons" / "badge.dds";
    const auto trunc_path = tmp_dir / "icons" / "broken.dds";
    const auto rgba_path = tmp_dir / "icons" / "legacy.dds";
    write_bc7_dds(bc7_path, false);
    write_bc7_dds(trunc_path, true);
    write_rgba8_dds(rgba_path);

    PrebakedDdsTexture dds_bc7;
    Check(LoadPrebakedDdsFile(bc7_path.string(), dds_bc7) && dds_bc7.Valid() &&
              dds_bc7.dxgi_format == 98u && dds_bc7.mip_count == 2u &&
              dds_bc7.mips[0].row_pitch == 32u && dds_bc7.mips[0].data_size == 64u &&
              dds_bc7.mips[1].row_pitch == 16u && dds_bc7.mips[1].data_size == 16u,
          "dds_dx10_bc7_srgb_normalized_to_unorm_with_exact_2_mips");

    PrebakedDdsTexture dds_rgba;
    Check(LoadPrebakedDdsFile(rgba_path.string(), dds_rgba) && dds_rgba.Valid() &&
              dds_rgba.dxgi_format == 28u && dds_rgba.mip_count == 2u && dds_rgba.payload.size() == 80u,
          "dds_legacy_rgba8_2_mips_parsed_cleanly");

    PrebakedDdsTexture dds_trunc;
    Check(!LoadPrebakedDdsFile(trunc_path.string(), dds_trunc), "dds_truncated_payload_rejected");

    struct DdsMockUploader final : IGpuTextureUploader {
        uint64_t next_id = 500;
        int rgba_uploads = 0;
        int dds_uploads = 0;
        int releases = 0;
        bool UploadRgba8(const DecodedRgbaImage& img, GpuTextureHandle& out) override {
            ++rgba_uploads;
            out = {next_id++, img.width, img.height};
            return true;
        }
        bool UploadPrebakedDds(const PrebakedDdsTexture& dds, GpuTextureHandle& out) override {
            ++dds_uploads;
            out = {next_id++, dds.width, dds.height};
            return true;
        }
        void ReleaseTexture(const GpuTextureHandle&) override { ++releases; }
    } dds_up;

    SpfResourceManager rm;
    rm.SetGpuUploader(&dds_up);
    rm.SetDeferredLoadMode(true);
    // Cache miss under deferred mode must do ZERO disk/GPU I/O and enqueue 1 pending item!
    Check(rm.AcquireIcon("icons/badge.dds", tmp_dir.string(), 1) == nullptr &&
              rm.PendingLoadCount() == 1u && dds_up.dds_uploads == 0 && dds_up.rgba_uploads == 0,
          "deferred_icon_mode_does_zero_io_on_cache_miss");
    // Sibling .dds preference when referencing .png path whose .dds twin exists on disk!
    Check(rm.AcquireIcon("icons/legacy.png", tmp_dir.string(), 1) == nullptr &&
              rm.PendingLoadCount() == 2u,
          "deferred_icon_mode_enqueues_png_sibling_dds_candidate");
    const size_t flushed = rm.FlushPendingLoads(1);
    Check(flushed == 2u && rm.PendingLoadCount() == 0u &&
              dds_up.dds_uploads == 2 && dds_up.rgba_uploads == 0,
          "deferred_flush_uploads_both_via_direct_dds_with_zero_wic");
    const auto* got_badge = rm.AcquireIcon("icons/badge.dds", tmp_dir.string(), 1);
    const auto* got_sib = rm.AcquireIcon("icons/legacy.png", tmp_dir.string(), 1);
    Check(got_badge != nullptr && got_badge->source == IconResolutionSource::ExternalModDds &&
              got_sib != nullptr && got_sib->source == IconResolutionSource::ExternalModDds,
          "deferred_icons_hit_cache_with_external_mod_dds_source");
    rm.ReleaseAll();
    Check(dds_up.releases == 2, "dds_textures_released_cleanly");
    std::filesystem::remove_all(tmp_dir, ec);

    // ------------------------------------------------------------------------
    // 2) Zero-alloc in-place FNamePool scan (ANSI, Wide, Numbered, Incremental Neg-Cache)
    // ------------------------------------------------------------------------
    std::vector<uint8_t> fname_block(0x4000, 0);
    struct FakeFNamePool {
        uint8_t lock_pad[8]{};
        uint32_t current_block = 0;
        uint32_t current_cursor = 0;
        uint8_t* blocks[8]{};
    } fake_pool{};
    fake_pool.blocks[0] = fname_block.data();

    auto append_ansi = [&](std::string_view s) -> int32_t {
        const uint32_t off = fake_pool.current_cursor;
        const uint16_t hdr = static_cast<uint16_t>(s.size() << 6);
        std::memcpy(fname_block.data() + off, &hdr, 2);
        std::memcpy(fname_block.data() + off + 2, s.data(), s.size());
        fake_pool.current_cursor = (off + 2u + static_cast<uint32_t>(s.size()) + 1u) & ~1u;
        return static_cast<int32_t>(off >> 1);
    };
    auto append_wide = [&](std::wstring_view ws) -> int32_t {
        const uint32_t off = fake_pool.current_cursor;
        const uint16_t hdr = static_cast<uint16_t>((ws.size() << 6) | 1u);
        std::memcpy(fname_block.data() + off, &hdr, 2);
        std::memcpy(fname_block.data() + off + 2, ws.data(), ws.size() * sizeof(wchar_t));
        fake_pool.current_cursor = (off + 2u + static_cast<uint32_t>(ws.size() * 2u) + 1u) & ~1u;
        return static_cast<int32_t>(off >> 1);
    };

    append_ansi("None");
    for (int i = 0; i < 64; ++i) append_ansi("FillerPoolEntry_" + std::to_string(i));
    const int32_t idx_show = append_ansi("ShowMaterialSection");
    const int32_t idx_wide = append_wide(L"WideParamName");
    const int32_t idx_param = append_ansi("Param");

    Ue54ReflectionReader refl;
    Ue54SymbolTable syms{};
    syms.gnames = &fake_pool;
    refl.Configure(Ue54OffsetsProfile::Defaults(), syms);

    const UeFName fn_show = refl.MakeFName("showmaterialsection");
    const UeFName fn_wide = refl.MakeFName("wideparamname");
    const UeFName fn_num = refl.MakeFName("Param_3");
    const UeFName fn_miss = refl.MakeFName("AppendedLater");
    Check(fn_show.comparison_index == idx_show && fn_show.number == 0,
          "zero_alloc_fname_ansi_case_insensitive_match");
    Check(fn_wide.comparison_index == idx_wide && fn_wide.number == 0,
          "zero_alloc_fname_wide_entry_match");
    Check(fn_num.comparison_index == idx_param && fn_num.number == 4,
          "zero_alloc_fname_numbered_suffix_match");
    Check(fn_miss.IsNone(), "zero_alloc_fname_missing_returns_none");

    // Append a new name to FNamePool -> incremental delta scan must find it even after negative cache!
    const int32_t idx_later = append_ansi("AppendedLater");
    const UeFName fn_later = refl.MakeFName("AppendedLater");
    Check(fn_later.comparison_index == idx_later && fn_later.number == 0,
          "zero_alloc_fname_incremental_delta_finds_newly_appended_name");

    // ------------------------------------------------------------------------
    // 3) Atomic X64Detour when stolen prologue > 8 bytes (E9 near-jmp + single 8B atomic exchange)
    // ------------------------------------------------------------------------
    static std::atomic<int> s_detour_hits{0};
    using StubFn = int(__fastcall*)(int, int);
    static StubFn s_tramp = nullptr;
    auto detour_fn = [](int a, int b) -> int {
        s_detour_hits.fetch_add(1, std::memory_order_relaxed);
        return s_tramp(a, b) + 100;
    };
    void* stub_mem = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    Check(stub_mem != nullptr, "atomic_detour_stub_alloc_ok");
    if (stub_mem) {
        // Two 6-byte+ instructions (total stolen >= 10B > 8B):
        //   48 81 C1 01 00 00 00  (add rcx, 1)  [7 bytes]
        //   48 81 C2 02 00 00 00  (add rdx, 2)  [7 bytes]
        //   8D 04 11              (lea eax, [rcx+rdx])
        //   C3                    (ret)
        const uint8_t code[] = {
            0x48, 0x81, 0xC1, 0x01, 0x00, 0x00, 0x00,
            0x48, 0x81, 0xC2, 0x02, 0x00, 0x00, 0x00,
            0x8D, 0x04, 0x11,
            0xC3
        };
        std::memcpy(stub_mem, code, sizeof(code));
        FlushInstructionCache(GetCurrentProcess(), stub_mem, sizeof(code));
        auto stub_call = reinterpret_cast<StubFn>(stub_mem);
        Check(stub_call(10, 20) == 33, "atomic_detour_stub_baseline_33");

        X64Detour dt;
        void* tramp = nullptr;
        std::string derr;
        Check(dt.Install(stub_mem, reinterpret_cast<void*>(static_cast<StubFn>(detour_fn)), &tramp, &derr),
              "atomic_detour_install_succeeds_for_wide_prologue");
        s_tramp = reinterpret_cast<StubFn>(tramp);
        Check(stub_call(10, 20) == 133 && s_detour_hits.load() == 1,
              "atomic_detour_intercepts_and_runs_trampoline_cleanly");
        dt.Uninstall();
        Check(std::memcmp(stub_mem, code, sizeof(code)) == 0 && stub_call(10, 20) == 33,
              "atomic_detour_uninstall_restores_exact_bytes");
        VirtualFree(stub_mem, 0, MEM_RELEASE);
    }

    // ------------------------------------------------------------------------
    // 4) "scenario" Cutscene classification (SPCharacter_MuninScenario_10011_0)
    // ------------------------------------------------------------------------
    {
        FakeUe54Memory mem;
        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        prof.skinned_mesh_asset = 0x200;
        Ue54SymbolTable s2{};
        s2.gnames = &mem.name_pool;
        s2.process_event = &NativeDetourFakeProcessEvent;
        std::vector<uint8_t> gobj_buf(0x40, 0);
        std::vector<uint8_t> gobj_items(16 * prof.fuobject_item_size, 0);
        uint8_t* chunk_ptrs[1] = {gobj_items.data()};
        FakeUe54Memory::Put<uint8_t**>(gobj_buf.data(), prof.gobjects_objects_ptr, chunk_ptrs);
        FakeUe54Memory::Put<int32_t>(gobj_buf.data(), prof.gobjects_num_elements, 0);
        s2.gobjects = gobj_buf.data();

        SpfUe54LiveBridge b2;
        b2.Configure(prof, s2);
        void* cls_cls = mem.MakeObject(prof, nullptr, nullptr, "Class");
        void* cls_sk = mem.MakeObject(prof, cls_cls, nullptr, "SkeletalMeshComponent");
        void* cls_sc = mem.MakeObject(prof, cls_cls, nullptr, "SPCharacter_MuninScenario_C");
        void* cls_mesh = mem.MakeObject(prof, cls_cls, nullptr, "SkeletalMesh");
        void* cdo_sk = mem.MakeObject(prof, cls_sk, nullptr, "Default__SkeletalMeshComponent", 0x240);
        void* act_sc = mem.MakeObject(prof, cls_sc, nullptr, "SPCharacter_MuninScenario_10011_0");
        void* pkg_m = mem.MakeObject(prof, nullptr, nullptr, "/Game/ArtRes/CharRes/Hero/Munin/Default/SK_MuninDefault_C_Body01");
        void* mesh_m = mem.MakeObject(prof, cls_mesh, pkg_m, "SK_MuninDefault_C_Body01");
        void* comp_sc = mem.MakeObject(prof, cls_sk, act_sc, "CharacterMesh0", 0x240);
        static void* vt_sc[16]{};
        FakeUe54Memory::Put<void*>(cdo_sk, prof.uobj_vtable, vt_sc);
        FakeUe54Memory::Put<void*>(comp_sc, prof.uobj_vtable, vt_sc);
        FakeUe54Memory::Put<void*>(comp_sc, prof.skinned_mesh_asset, mesh_m);
        int32_t next_idx = 0;
        auto reg = [&](void* o) {
            const int32_t idx = next_idx++;
            FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
            uint8_t* item = gobj_items.data() + static_cast<size_t>(idx) * prof.fuobject_item_size;
            FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
            FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 10 + idx);
            FakeUe54Memory::Put<int32_t>(gobj_buf.data(), prof.gobjects_num_elements, next_idx);
        };
        reg(cls_cls); reg(cls_sk); reg(cls_sc); reg(cls_mesh);
        reg(cdo_sk); reg(act_sc); reg(pkg_m); reg(mesh_m); reg(comp_sc);

        IniDocument doc;
        ModProgram prog;
        ParseIniText(
            "[Mod]\nformat=1\nid=Munin_Sc\nname=M\ntype=mod\n"
            "[TargetMesh]\nmeshes=/Game/ArtRes/CharRes/Hero/Munin/Default/SK_MuninDefault_C_Body01\n",
            "scenario.ini", doc);
        CompileModProgramFromIni(doc, "", prog);
        SpfStateStore st2;
        st2.PublishGeneration({prog});
        SpfUeRuntime rt2;
        rt2.SetBackend(&b2);
        Ue54DiscoveredCdos cdos2{};
        cdos2.skeletal_mesh_cdo = cdo_sk;
        SpfUe54ClassVTableHooker hk2;
        ExprEvalContext env2;
        Check(hk2.TryBindSingleComponentOnDemand(comp_sc, b2, cdos2, rt2, st2, env2, 1000u),
              "scenario_character_binds_cleanly");
        const auto cnts = rt2.CollectEntityCounts();
        auto cit = cnts.find("Munin_Sc");
        Check(cit != cnts.end() && cit->second.cutscene_count == 1 && cit->second.world_count == 0,
              "scenario_character_classified_as_cutscene_not_world");
    }

    // ------------------------------------------------------------------------
    // 5) Event-driven APlayerController::ClientSetViewTarget cutscene hook (0 polling!)
    //    + Native Detour ProcessEvent deduplication guard
    // ------------------------------------------------------------------------
    {
        struct CutsceneHookState {
            const Ue54ReflectionReader* refl = nullptr;
            void* pc = nullptr;
            void* pawn = nullptr;
            void* active_view_target = nullptr;
            int orig_exec_calls = 0;
        };
        static CutsceneHookState* g_cut_st = nullptr;
        auto fake_pe = [](void* obj, void* ufunc, void* params) {
            if (!g_cut_st || !g_cut_st->refl || !ufunc || !params) return;
            const std::string fn = g_cut_st->refl->GetObjectName(ufunc);
            if (EqualsIgnoreCase(fn, "K2_GetPawn") && obj == g_cut_st->pc) {
                std::memcpy(params, &g_cut_st->pawn, sizeof(void*));
            } else if (EqualsIgnoreCase(fn, "GetViewTarget") && obj == g_cut_st->pc) {
                std::memcpy(params, &g_cut_st->active_view_target, sizeof(void*));
            }
        };
        auto fake_orig_set_vt = [](void* /*ctx*/, void* /*stack*/, void* /*res*/) {
            if (g_cut_st) ++g_cut_st->orig_exec_calls;
        };

        FakeUe54Memory mem;
        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        std::vector<uint8_t> gobj_buf(0x40, 0);
        std::vector<uint8_t> gobj_items(32 * prof.fuobject_item_size, 0);
        uint8_t* chunk_ptrs[1] = {gobj_items.data()};
        FakeUe54Memory::Put<uint8_t**>(gobj_buf.data(), prof.gobjects_objects_ptr, chunk_ptrs);
        FakeUe54Memory::Put<int32_t>(gobj_buf.data(), prof.gobjects_num_elements, 0);

        void* cls_cls = mem.MakeObject(prof, nullptr, nullptr, "Class");
        void* cls_pc = mem.MakeObject(prof, cls_cls, nullptr, "PlayerController");
        void* cls_pawn = mem.MakeObject(prof, cls_cls, nullptr, "SPCharacter_Player_C");
        void* cls_cine = mem.MakeObject(prof, cls_cls, nullptr, "CineCameraActor");

        void* p_pawn_ret = mem.MakeProp(prof, "ReturnValue", 0, 8, 0x80ULL | 0x400ULL, nullptr, "ObjectProperty");
        void* fn_get_pawn = mem.MakeFunction(prof, cls_pc, "K2_GetPawn", p_pawn_ret, 8, nullptr);
        void* p_vt_ret = mem.MakeProp(prof, "ReturnValue", 0, 8, 0x80ULL | 0x400ULL, nullptr, "ObjectProperty");
        void* fn_get_vt = mem.MakeFunction(prof, cls_pc, "GetViewTarget", p_vt_ret, 8, fn_get_pawn);
        void* fn_set_vt = mem.MakeFunction(prof, cls_pc, "ClientSetViewTarget", nullptr, 0, fn_get_vt);
        FakeUe54Memory::Put<UeNativeFuncPtr>(fn_set_vt, prof.ufunc_native_ptr, fake_orig_set_vt);
        FakeUe54Memory::Put<void*>(cls_pc, prof.ustruct_children, fn_set_vt);

        void* cdo_pc = mem.MakeObject(prof, cls_pc, nullptr, "Default__PlayerController");
        FakeUe54Memory::Put<uint32_t>(cdo_pc, prof.uobj_flags, 0x10u); // RF_ClassDefaultObject
        void* live_pc = mem.MakeObject(prof, cls_pc, nullptr, "SPPlayerController_0");
        void* live_pawn = mem.MakeObject(prof, cls_pawn, nullptr, "SPCharacter_Hero_0");
        void* live_cine = mem.MakeObject(prof, cls_cine, nullptr, "CineCameraActor_Plot01");

        int32_t next_idx = 0;
        auto reg = [&](void* o) {
            const int32_t idx = next_idx++;
            FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
            uint8_t* item = gobj_items.data() + static_cast<size_t>(idx) * prof.fuobject_item_size;
            FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
            FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 20 + idx);
            FakeUe54Memory::Put<int32_t>(gobj_buf.data(), prof.gobjects_num_elements, next_idx);
        };
        reg(cls_cls); reg(cls_pc); reg(cls_pawn); reg(cls_cine);
        reg(cdo_pc); reg(live_pc); reg(live_pawn); reg(live_cine);

        mem.RegisterReflectionMetadataInGObjects(prof, gobj_buf.data(), 32);

        Ue54SymbolTable s3{};
        s3.gnames = &mem.name_pool;
        s3.gobjects = gobj_buf.data();
        s3.process_event = fake_pe;

        SpfUe54LiveBridge b3;
        b3.Configure(prof, s3);
        b3.SetPlayerControllerClass(cls_pc);

        CutsceneHookState cut_st{&b3.Reflection(), live_pc, live_pawn, live_pawn, 0};
        g_cut_st = &cut_st;

        SpfStateStore st3;
        SpfUeRuntime rt3;
        SpfUiOrchestrator orch3;
        GlobalConfig cfg3 = GlobalConfig::Defaults();
        LiveBridgeContext lctx3{st3, rt3, orch3, cfg3, nullptr};
        Ue54DiscoveredCdos cdos3{};
        cdos3.player_controller_cdo = cdo_pc;

        SpfUe54ClassVTableHooker hk3;
        std::vector<bool> observed_cutscene_transitions;
        hk3.SetContextChangeCallback([&](bool in_cut) {
            observed_cutscene_transitions.push_back(in_cut);
        });
        hk3.InstallHooksForDiscoveredCdos(cdos3, &b3, &lctx3);

        UeNativeFuncPtr hooked_set_vt = nullptr;
        std::memcpy(&hooked_set_vt, static_cast<const uint8_t*>(fn_set_vt) + prof.ufunc_native_ptr, sizeof(void*));
        Check(hooked_set_vt != nullptr && hooked_set_vt != static_cast<UeNativeFuncPtr>(fake_orig_set_vt),
              "event_cutscene_client_set_view_target_hooked");

        // Switch camera to CineCameraActor -> event-driven callback fires with in_cutscene=true (ZERO polling!)
        cut_st.active_view_target = live_cine;
        hooked_set_vt(live_pc, nullptr, nullptr);
        // Switch camera back to player pawn -> callback fires with in_cutscene=false!
        cut_st.active_view_target = live_pawn;
        hooked_set_vt(live_pc, nullptr, nullptr);

        Check(cut_st.orig_exec_calls == 2 && hk3.ContextNotifyHits() == 2u &&
                  observed_cutscene_transitions.size() == 2u &&
                  observed_cutscene_transitions[0] == true &&
                  observed_cutscene_transitions[1] == false,
              "event_cutscene_hook_notifies_enter_and_exit_with_zero_polling");

        // Verify NativeShowDetoursActive suppresses duplicate ProcessEvent handling for ShowMaterialSection!
        void* fn_show_dummy = mem.MakeFunction(prof, cls_pc, "ShowMaterialSection", nullptr, 0, nullptr);
        b3.SetNativeShowDetoursActive(true, true);
        const uint64_t skips_before = b3.FastPathSkips();
        b3.OnPreProcessEvent(live_pawn, fn_show_dummy, nullptr, lctx3);
        Check(b3.FastPathSkips() == skips_before + 1u,
              "native_detour_active_skips_duplicate_pe_show_material_section");

        hk3.UninstallAll();
        g_cut_st = nullptr;
    }
}

void TestNativeNodesAndMaterialEditorSystem() {
    // Rich mock backend supporting multi-LOD KawaiiPhysics nodes, CDO unlock/restore,
    // live material slot introspection, translucent MID opacity swap, and slot restore.
    class RichPhysicsAndMaterialBackend : public MockUeBackend {
    public:
        std::unordered_map<UeComponentHandle, std::unordered_map<std::string, std::vector<UeNativePhysicsNodeHandle>>> multi_phys_nodes;
        std::unordered_map<UeComponentHandle, bool> unlockable_cdo_comps;
        std::unordered_map<UeComponentHandle, void*> ppabp_ptrs;
        int restore_unlocked_cdo_calls = 0;
        int reinit_ppabp_calls = 0;
        int restore_disable_ppabp_calls = 0;

        bool HasLivePostProcessAnimInstance(UeComponentHandle comp) const override {
            auto it = ppabp_ptrs.find(comp);
            return (it == ppabp_ptrs.end()) ? true : (it->second != nullptr);
        }
        void* GetPostProcessAnimInstancePtr(UeComponentHandle comp) const override {
            auto it = ppabp_ptrs.find(comp);
            return (it == ppabp_ptrs.end()) ? reinterpret_cast<void*>(0xAA00) : it->second;
        }
        bool ReinitPostProcessAnimInstance(UeComponentHandle comp) override {
            ++reinit_ppabp_calls;
            // Simulate UE spawning a brand-new PostProcessAnimInstance from the patched CDO
            // (ExcludeBones no longer contains cloth_1_l/r on subsequent passes!).
            if (comp == 0xB102) {
                unlockable_cdo_comps[comp] = false;
                ppabp_ptrs[comp] = reinterpret_cast<void*>(0xAB02);
                multi_phys_nodes[comp]["cloth_1_l"] = {0xD020};
                multi_phys_nodes[comp]["cloth_1_r"] = {0xD020};
            }
            return true;
        }
        void RestoreDisablePostProcessBlueprint(UeComponentHandle) override {
            ++restore_disable_ppabp_calls;
        }

        std::unordered_map<UeComponentHandle, std::vector<UeMaterialSlotInfo>> comp_materials;
        struct OpacityCall {
            float opacity = 1.0f;
            bool translucent = false;
            std::string parent_path;
            std::string param_name;
        };
        std::unordered_map<UeComponentHandle, std::unordered_map<int, OpacityCall>> opacity_calls;
        std::unordered_map<UeComponentHandle, std::unordered_set<int>> restored_slots;

        std::vector<UeNativePhysicsNodeHandle> FindExistingNativePhysicsNodes(
            UeComponentHandle comp,
            const std::string& bone_name,
            const std::string& /*parent_bone_name*/,
            bool unlock_excluded_on_cdo,
            bool* out_unlocked_cdo) override {
            if (out_unlocked_cdo) *out_unlocked_cdo = false;
            if (unlock_excluded_on_cdo && unlockable_cdo_comps[comp]) {
                if (out_unlocked_cdo) *out_unlocked_cdo = true;
            }
            auto cit = multi_phys_nodes.find(comp);
            if (cit == multi_phys_nodes.end()) return {};
            auto bit = cit->second.find(bone_name);
            if (bit == cit->second.end()) return {};
            return bit->second;
        }
        void RestoreUnlockedExcludedPhysicsBones() override {
            ++restore_unlocked_cdo_calls;
        }
        bool InspectComponentMaterials(UeComponentHandle comp, std::vector<UeMaterialSlotInfo>& out_slots) override {
            auto it = comp_materials.find(comp);
            if (it == comp_materials.end()) return false;
            out_slots = it->second;
            return !out_slots.empty();
        }
        bool SetMaterialSlotOpacity(
            UeComponentHandle comp,
            int slot_index,
            float opacity,
            bool use_translucent_swap,
            const std::string& translucent_parent_path,
            const std::string& opacity_scalar_name) override {
            opacity_calls[comp][slot_index] = {opacity, use_translucent_swap, translucent_parent_path, opacity_scalar_name};
            restored_slots[comp].erase(slot_index);
            return true;
        }
        bool RestoreMaterialSlot(UeComponentHandle comp, int slot_index) override {
            restored_slots[comp].insert(slot_index);
            opacity_calls[comp].erase(slot_index);
            return true;
        }
    };

    // 1) Compile a synthetic node profile and the shipped material rules.
    IniDocument phys_doc, mat_doc;
    ModProgram phys_prog, mat_prog;
    Check(ParseIniText(kNativeNodeFixture, "cloth.ini", phys_doc), "v2_parse_global_cloth_ini");
    Check(CompileModProgramFromIni(phys_doc, "test", phys_prog), "v2_compile_global_cloth_ini");
    Check(ParseIniFile("examples\\SPF_Global_MaterialOverride\\mod.ini", mat_doc), "v2_parse_global_material_ini");
    Check(CompileModProgramFromIni(mat_doc, "examples\\SPF_Global_MaterialOverride", mat_prog), "v2_compile_global_material_ini");
    Check(phys_prog.kind == ModKind::LogicMod && mat_prog.kind == ModKind::LogicMod, "both_global_inis_are_logic_mods");

    SpfStateStore store;
    const auto rep = store.PublishGeneration({phys_prog, mat_prog});
    Check(rep.loaded_mods == 2 && rep.failed_mods == 0, "publish_both_global_logic_inis");

    // Verify INI-driven material inspector defaults (ZERO C++ hardcoding!)
    std::string def_parent, def_param;
    store.GetMaterialInspectorDefaults(def_parent, def_param);
    Check(def_parent.find("MIT_CharacterPBR_Translucent_OffOutline_TwoSide_Separate") != std::string::npos &&
              def_param == "Opacity Translucent Value",
          "material_inspector_defaults_loaded_from_ini");

    RichPhysicsAndMaterialBackend backend;
    SpfUeRuntime rt;
    rt.SetBackend(&backend);

    auto unrestricted = GlobalConfig::Defaults();
    Check(unrestricted.material_mods_only, "material_scope_defaults_to_mods");
    unrestricted.material_mods_only = false;
    rt.SetGlobalConfig(unrestricted);
    // 2) Setup realistic Silver Palace characters:
    //    - Gratia (World): cloth_1_l/r across 4 LOD KawaiiPhysics nodes + ribbon/Wp_Cloth negative exclusions!
    //    - Alf (World): cloth_1_l/r with CDO ExcludeBones unlockable!
    //    - Cynthia: ONLY Wp_Cloth weapon socket (zero cloth bones)!
    const UeComponentHandle comp_gratia = 0xB101;
    const UeComponentHandle comp_alf = 0xB102;
    const UeComponentHandle comp_cynthia = 0xB103;

    backend.bone_paths[comp_gratia] = {
        "root/pelvis/spine_01/spine_02/spine_03/cloth_1_l",
        "root/pelvis/spine_01/spine_02/spine_03/cloth_1_r",
        "root/pelvis/spine_01/spine_02/spine_03/dyn_cloth_ribbon_01_l",
        "root/pelvis/spine_01/spine_02/spine_03/cloth_bow_01",
        "root/pelvis/spine_01/spine_02/spine_03/Wp_Cloth",
    };
    backend.multi_phys_nodes[comp_gratia]["cloth_1_l"] = {0xD001, 0xD002};
    backend.multi_phys_nodes[comp_gratia]["cloth_1_r"] = {0xD003, 0xD004};

    backend.bone_paths[comp_alf] = {
        "root/pelvis/spine_01/spine_02/spine_03/cloth_1_l",
        "root/pelvis/spine_01/spine_02/spine_03/cloth_1_r",
    };
    backend.unlockable_cdo_comps[comp_alf] = true;
    backend.multi_phys_nodes[comp_alf]["cloth_1_l"] = {0xD010};
    backend.multi_phys_nodes[comp_alf]["cloth_1_r"] = {0xD010};

    backend.bone_paths[comp_cynthia] = {
        "root/pelvis/spine_01/spine_02/spine_03/Wp_Cloth",
    };

    auto make_slot = [](int idx, const char* sname, const char* mname, const char* mpath, const char* ppath) {
        UeMaterialSlotInfo si;
        si.slot_index = idx;
        si.slot_name = sname;
        si.material_name = mname;
        si.material_path = mpath;
        si.parent_path = ppath;
        si.blend_mode = "Opaque";
        return si;
    };
    backend.comp_materials[comp_alf] = {
        make_slot(0, "Skin_Slot", "MI_AlfDefault_C_Skin01", "/Game/Hero/Alf/MI_AlfDefault_C_Skin01", "/Game/MasterMaterial/MIT_Skin"),
        make_slot(1, "Body_Cloth", "MI_AlfDefault_C_Body01_B02", "/Game/Hero/Alf/MI_AlfDefault_C_Body01_B02", "/Game/MasterMaterial/MIT_CharacterPBR"),
        make_slot(2, "Face_Slot", "MI_AlfDefault_C_Face01", "/Game/Hero/Alf/MI_AlfDefault_C_Face01", "/Game/MasterMaterial/MIT_Face"),
        make_slot(3, "Stockings", "MI_AlfDefault_C_Pantyhose01", "/Game/Hero/Alf/MI_AlfDefault_C_Pantyhose01", "/Game/MasterMaterial/MIT_Pantyhose"),
    };

    ExprEvalContext env;
    Check(rt.OnComponentMeshBound(comp_gratia, "/Game/ArtRes/CharRes/Hero/Gratia/SK_GratiaDefault_C_Body01",
                                  "SK_GratiaDefault_C_Body01", EntitySource::World, false, true, store, env),
          "v2_bind_gratia_global_only");
    Check(rt.OnComponentMeshBound(comp_alf, "/Game/ArtRes/CharRes/Hero/Alf/SK_AlfDefault_C_Body01",
                                  "SK_AlfDefault_C_Body01", EntitySource::World, false, true, store, env),
          "v2_bind_alf_global_only");
    Check(rt.OnComponentMeshBound(comp_cynthia, "/Game/ArtRes/CharRes/Hero/Cynthia/SK_CynthiaDefault_C_Body01",
                                  "SK_CynthiaDefault_C_Body01", EntitySource::World, false, true, store, env),
          "v2_bind_cynthia_global_only");

    // CRITICAL Third-Party Pure-Pak Coexistence Guard:
    // Global-rule-only components MUST be tracked (IsComponentTracked=true) but NOT mod-managed (IsComponentManaged=false)!
    Check(rt.IsComponentTracked(comp_alf) && !rt.IsComponentManaged(comp_alf),
          "global_rule_only_comp_is_not_mod_managed");

    // Gratia: ALL 4 LOD KawaiiPhysics nodes overridden, ribbon/bow/Wp_Cloth excluded!
    Check(backend.overridden_phys.count(0xD001) == 1 && backend.overridden_phys.count(0xD002) == 1 &&
              backend.overridden_phys.count(0xD003) == 1 && backend.overridden_phys.count(0xD004) == 1,
          "gratia_all_4_lod_kawaii_nodes_overridden");
    Check(backend.overridden_phys[0xD001].override_alpha &&
              std::fabs(backend.overridden_phys[0xD001].alpha - 1.0f) < 1e-4f &&
              std::fabs(backend.overridden_phys[0xD001].world_damping_rot - 0.60f) < 1e-4f &&
              std::fabs(backend.overridden_phys[0xD001].limit_angle - 18.0f) < 1e-4f,
          "gratia_kawaii_v2_fields_applied");

    // Diagnostics verify exact matched bones (2 for Gratia, 2 + unlocked_cdo for Alf, 0 for Cynthia!)
    const auto diags = rt.CollectPhysicsDiagnostics();
    bool saw_gratia = false, saw_alf = false, saw_cynthia = false;
    for (const auto& d : diags) {
        if (d.component == comp_gratia) {
            saw_gratia = (d.matched_bones.size() == 2 && d.overridden_node_count == 4 && !d.unlocked_excluded_cdo);
        } else if (d.component == comp_alf) {
            saw_alf = (d.matched_bones.size() == 2 && d.overridden_node_count == 1 && d.unlocked_excluded_cdo);
        } else if (d.component == comp_cynthia) {
            saw_cynthia = true;
        }
    }
    Check(saw_gratia && saw_alf && !saw_cynthia, "physics_diagnostics_exact_coverage_and_exclusions");

    // The test action emits PhysicsDirty & updates all LOD nodes + gravity_z!
    std::vector<RuntimeCommand> cmds;
    Check(store.ExecuteAction("TestCloth", 0, EventSource::Panel, env, cmds),
          "execute_cloth_tuning_action");
    bool emitted_phys_dirty = false;
    for (const auto& c : cmds) {
        if (c.kind == RuntimeCommand::Kind::PhysicsDirty) emitted_phys_dirty = true;
    }
    Check(emitted_phys_dirty, "action_preset_emits_physics_dirty");
    rt.ApplyCommands(cmds, store, env);
    Check(std::fabs(backend.overridden_phys[0xD002].damping - 0.06f) < 1e-4f &&
              std::fabs(backend.overridden_phys[0xD002].limit_angle - 28.0f) < 1e-4f &&
              backend.overridden_phys[0xD002].has_gravity_z &&
              std::fabs(backend.overridden_phys[0xD002].gravity_z - 20.0f) < 1e-4f,
          "test_action_updates_all_lod_nodes_and_gravity");

    // Alf immediate live hot-rebuild on CDO unlock: ReinitPostProcessAnimInstance ran ONCE and bound fresh node 0xD020!
    Check(backend.reinit_ppabp_calls == 1 && backend.overridden_phys.count(0xD020) == 1 &&
              backend.overridden_phys.count(0xD010) == 0,
          "alf_cdo_unlock_hot_rebuilds_live_ppabp_immediately");
    // Force-enable PPABP guard active while $force=true!
    Check(rt.ShouldKeepPostProcessAnimEnabled(comp_gratia) && backend.disable_ppabp_calls >= 1 && !backend.last_disable_ppabp,
          "force_enable_ppabp_keeps_formation_ui_lod_physics_alive");

    // Late PPABP creation + C++ InitAnim recreation catchup (zero steady-state polling!):
    const UeComponentHandle comp_late = 0xB104;
    backend.bone_paths[comp_late] = {
        "root/pelvis/spine_01/spine_02/spine_03/cloth_1_l",
        "root/pelvis/spine_01/spine_02/spine_03/cloth_1_r",
    };
    backend.ppabp_ptrs[comp_late] = nullptr; // PPABP NOT created yet during OnRegister!
    Check(rt.OnComponentMeshBound(comp_late, "/Game/ArtRes/CharRes/Hero/Rosy/SK_RosyDefault_C_Body01",
                                  "SK_RosyDefault_C_Body01", EntitySource::Ui, false, false, store, env),
          "late_ppabp_comp_binds");
    Check(rt.HasPendingPhysicsRetry(), "late_ppabp_marks_pending_retry");

    // Now UE creates PPABP lazily -> 1-shot VerifyAndHealLatePhysics catches it!
    backend.ppabp_ptrs[comp_late] = reinterpret_cast<void*>(0xAC01);
    backend.multi_phys_nodes[comp_late]["cloth_1_l"] = {0xD051};
    backend.multi_phys_nodes[comp_late]["cloth_1_r"] = {0xD052};
    Check(rt.VerifyAndHealLatePhysics(store, env) >= 1 &&
              backend.overridden_phys.count(0xD051) == 1 &&
              backend.overridden_phys.count(0xD052) == 1 &&
              !rt.HasPendingPhysicsRetry(),
          "late_ppabp_creation_caught_and_overridden");

    // Now UE recreates PPABP (new AnimInstance pointer + new node handles) -> OnPostProcessAnimChanged re-applies!
    backend.ppabp_ptrs[comp_late] = reinterpret_cast<void*>(0xAC02);
    backend.multi_phys_nodes[comp_late]["cloth_1_l"] = {0xD061};
    backend.multi_phys_nodes[comp_late]["cloth_1_r"] = {0xD062};
    rt.OnPostProcessAnimChanged(comp_late, store, env);
    Check(backend.overridden_phys.count(0xD061) == 1 && backend.overridden_phys.count(0xD062) == 1,
          "recreated_ppabp_immediately_reapplies_physics");

    // Cutscene physics toggle: default $cutscene=true keeps physics active in cutscene; false disables it!
    ExprEvalContext cut_env = env;
    cut_env.game_in_cutscene = true;
    Check(!store.EvaluateActiveNativePhysicsRules(cut_env, "").empty(),
          "cutscene_physics_enabled_by_default");
    const int cut_idx = phys_prog.FindVar("$cutscene");
    std::vector<RuntimeCommand> cut_cmds;
    Check(cut_idx >= 0 && store.SetParameterValue("TestCloth", cut_idx, 0.0, EventSource::Panel, cut_env, cut_cmds),
          "toggle_cutscene_physics_off");
    Check(store.EvaluateActiveNativePhysicsRules(cut_env, "").empty(),
          "cutscene_physics_respects_user_off_toggle");
    store.SetParameterValue("TestCloth", cut_idx, 1.0, EventSource::Panel, env, cut_cmds);

    // Disabling $unlock triggers RestoreUnlockedExcludedPhysicsBones() + live reinit back to vanilla!
    cmds.clear();
    const int unlock_idx = phys_prog.FindVar("$unlock");
    const int reinit_before_restore = backend.reinit_ppabp_calls;
    Check(unlock_idx >= 0 && store.SetParameterValue("TestCloth", unlock_idx, 0.0, EventSource::Panel, env, cmds),
          "disable_unlock_excluded_param");
    rt.ApplyCommands(cmds, store, env);
    Check(backend.restore_unlocked_cdo_calls >= 1 && backend.reinit_ppabp_calls > reinit_before_restore,
          "disabling_unlock_excluded_restores_cdo_bones_and_reinits_live_comp");

    // Disabling $force restores original bDisablePostProcessBlueprint!
    const int force_idx = phys_prog.FindVar("$force");
    cmds.clear();
    Check(force_idx >= 0 && store.SetParameterValue("TestCloth", force_idx, 0.0, EventSource::Panel, env, cmds),
          "disable_force_enable_ppabp_param");
    rt.ApplyCommands(cmds, store, env);
    Check(backend.restore_disable_ppabp_calls >= 1 && !rt.ShouldKeepPostProcessAnimEnabled(comp_gratia),
          "disabling_force_enable_restores_original_ppabp_disable_flag");

    // A global material pack respects material_mods_only=true (only SPF mods) vs false (all characters).
    {
        IniDocument alf_ini;
        ModProgram alf_mod;
        Check(ParseIniText("[Mod]\nformat=1\nid=MatTargetAlf\nname=Alf\n[TargetMesh]\nmeshes=/Game/Hero/Alf/SK_AlfDefault_C_Body01\n",
                           "alf_mat.ini", alf_ini) &&
                  CompileModProgramFromIni(alf_ini, "test", alf_mod),
              "material_target_alf_mod");
        SpfStateStore material_only;
        material_only.PublishGeneration({alf_mod, mat_prog});
        RichPhysicsAndMaterialBackend isolated;
        isolated.comp_materials[comp_alf] = backend.comp_materials[comp_alf];
        SpfUeRuntime material_runtime;
        material_runtime.SetBackend(&isolated);
        Check(!material_runtime.OnComponentMeshBound(0xB100, "/Game/Hero/SK_Vanilla", "SK_Vanilla",
            EntitySource::World, false, false, material_only, env), "unmodded_outside_default_material_scope");
        Check(material_runtime.OnComponentMeshBound(comp_alf, "/Game/Hero/Alf/SK_AlfDefault_C_Body01",
            "SK_AlfDefault_C_Body01", EntitySource::World, false, true, material_only, env),
              "managed_mod_binds_in_material_only_mode");
        Check(!material_only.HasPhysicsRules() && isolated.overridden_phys.empty() &&
              !material_runtime.HasPendingPhysicsRetry() && isolated.opacity_calls.empty(),
              "no_pack_no_physics_or_material_writes_on_spawn");
        std::vector<RuntimeCommand> edits;
        material_only.ExecuteAction("SPF_Global_MaterialOverride", 2, EventSource::Panel, env, edits);
        material_runtime.ApplyCommands(edits, material_only, env);
        Check(isolated.opacity_calls[comp_alf].count(1) == 1, "material_toggle_works_without_physics_pack");
        material_runtime.SetGlobalConfig(unrestricted);
        Check(material_runtime.OnComponentMeshBound(0xB100, "/Game/Hero/SK_Vanilla", "SK_Vanilla",
            EntitySource::World, false, false, material_only, env), "explicit_all_characters_opt_in");
        material_runtime.SetGlobalConfig(GlobalConfig::Defaults());
        material_runtime.ResyncAllComponents(material_only, env);
        Check(!material_runtime.IsComponentTracked(0xB100) && material_runtime.IsComponentTracked(comp_alf),
              "restore_mod_scope_drops_only_vanilla_targets");
    }

    // 3) Global Material Override: ActionPresetSheerCloth (index 2) -> ONLY slots 1 (Body01) & 3 (Pantyhose) get 60% translucent!
    //    Skin (slot 0) and Face (slot 2) are NEVER touched!
    cmds.clear();
    Check(store.ExecuteAction("SPF_Global_MaterialOverride", 2, EventSource::Panel, env, cmds),
          "execute_material_preset_sheer_cloth");
    bool emitted_mat_dirty = false;
    for (const auto& c : cmds) {
        if (c.kind == RuntimeCommand::Kind::MaterialsDirty) emitted_mat_dirty = true;
    }
    Check(emitted_mat_dirty, "material_action_preset_emits_materials_dirty");
    rt.ApplyCommands(cmds, store, env);

    const auto& alf_ops = backend.opacity_calls[comp_alf];
    Check(alf_ops.count(0) == 0 && alf_ops.count(2) == 0 &&
              alf_ops.count(1) == 1 && alf_ops.count(3) == 1 &&
              std::fabs(alf_ops.at(1).opacity - 0.60f) < 1e-4f &&
              alf_ops.at(1).translucent &&
              alf_ops.at(1).parent_path.find("MIT_CharacterPBR_Translucent_OffOutline_TwoSide_Separate") != std::string::npos,
          "global_sheer_cloth_targets_only_clothing_and_pantyhose_spares_skin_and_face");

    // ActionPresetGlossSkin (index 1) -> drives real M_Skin/M_CharacterPBR gloss on Skin (slot 0) + Clothing (slots 1, 3), still spares Face (slot 2)!
    cmds.clear();
    Check(store.ExecuteAction("SPF_Global_MaterialOverride", 1, EventSource::Panel, env, cmds),
          "execute_material_preset_gloss_skin");
    rt.ApplyCommands(cmds, store, env);
    Check(std::fabs(backend.scalars[comp_alf]["0:Roughness"] - 0.22f) < 1e-4f &&
              std::fabs(backend.scalars[comp_alf]["0:Specular"] - 0.85f) < 1e-4f &&
              std::fabs(backend.scalars[comp_alf]["1:Roughness Max"] - 0.45f) < 1e-4f &&
              backend.scalars[comp_alf].count("2:Roughness") == 0 &&
              backend.scalars[comp_alf].count("2:Roughness Max") == 0,
          "global_gloss_skin_drives_skin_and_cloth_spares_face");

    // ActionPresetOff (index 0) -> cleanly calls RestoreMaterialSlot on all previously touched slots (0, 1, 3)!
    cmds.clear();
    Check(store.ExecuteAction("SPF_Global_MaterialOverride", 0, EventSource::Panel, env, cmds),
          "execute_material_preset_off");
    rt.ApplyCommands(cmds, store, env);
    Check(backend.restored_slots[comp_alf].count(0) == 1 &&
              backend.restored_slots[comp_alf].count(1) == 1 &&
              backend.restored_slots[comp_alf].count(3) == 1,
          "global_material_off_restores_all_modified_slots");
}

void TestRedVineMapTransitionUafAndPropFilter() {
    // 1) REAL VirtualAlloc -> VirtualFree unmapped-page UAF crash-proof regression test!
    //    Reproduces the exact Red Vine Gambit LoadMap/CollectGarbage crash (reading freed comp + 0xC).
    FakeUe54Memory mem;
    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    prof.skinned_mesh_asset = 0x200;

    std::vector<uint8_t> gobj_buf(0x40, 0);
    std::vector<uint8_t> gobj_items(32 * prof.fuobject_item_size, 0);
    uint8_t* chunk_ptrs[1] = {gobj_items.data()};
    FakeUe54Memory::Put<uint8_t**>(gobj_buf.data(), prof.gobjects_objects_ptr, chunk_ptrs);
    FakeUe54Memory::Put<int32_t>(gobj_buf.data(), prof.gobjects_num_elements, 0);

    void* cls_cls = mem.MakeObject(prof, nullptr, nullptr, "Class");
    void* cls_sk = mem.MakeObject(prof, cls_cls, nullptr, "SkeletalMeshComponent");
    void* cls_mesh = mem.MakeObject(prof, cls_cls, nullptr, "SkeletalMesh");
    void* cdo_sk = mem.MakeObject(prof, cls_sk, nullptr, "Default__SkeletalMeshComponent", 0x240);
    void* pkg_hero = mem.MakeObject(prof, nullptr, nullptr, "/Game/ArtRes/CharRes/Hero/Gratia/SK_GratiaDefault_C_Body01");
    void* mesh_hero = mem.MakeObject(prof, cls_mesh, pkg_hero, "SK_GratiaDefault_C_Body01");
    void* pkg_wp = mem.MakeObject(prof, nullptr, nullptr, "/Game/ArtRes/Weapon/SK_WP_Sword_01");
    void* mesh_wp = mem.MakeObject(prof, cls_mesh, pkg_wp, "SK_WP_Sword_01");
    void* pkg_prop = mem.MakeObject(prof, nullptr, nullptr, "/Game/ArtRes/Scene/Prop/SK_Prop_Door");
    void* mesh_prop = mem.MakeObject(prof, cls_mesh, pkg_prop, "SK_Prop_Door");

    // Allocate a real Windows virtual page for the component so we can VirtualFree it to simulate GC page unmap!
    void* raw_page_comp = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    Check(raw_page_comp != nullptr, "uaf_test_virtual_alloc_ok");
    static void* vt_sk[16]{};
    FakeUe54Memory::Put<void*>(cdo_sk, prof.uobj_vtable, vt_sk);
    FakeUe54Memory::Put<void*>(raw_page_comp, prof.uobj_vtable, vt_sk);
    FakeUe54Memory::Put<void*>(raw_page_comp, prof.uobj_class, cls_sk);
    FakeUe54Memory::Put<void*>(raw_page_comp, prof.skinned_mesh_asset, mesh_hero);

    void* comp_wp = mem.MakeObject(prof, cls_sk, nullptr, "WeaponMesh0", 0x240);
    FakeUe54Memory::Put<void*>(comp_wp, prof.uobj_vtable, vt_sk);
    FakeUe54Memory::Put<void*>(comp_wp, prof.skinned_mesh_asset, mesh_wp);

    void* comp_prop = mem.MakeObject(prof, cls_sk, nullptr, "DoorMesh0", 0x240);
    FakeUe54Memory::Put<void*>(comp_prop, prof.uobj_vtable, vt_sk);
    FakeUe54Memory::Put<void*>(comp_prop, prof.skinned_mesh_asset, mesh_prop);

    int32_t next_idx = 0;
    auto reg = [&](void* o) -> int32_t {
        const int32_t idx = next_idx++;
        FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
        uint8_t* item = gobj_items.data() + static_cast<size_t>(idx) * prof.fuobject_item_size;
        FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
        FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 100 + idx);
        FakeUe54Memory::Put<int32_t>(gobj_buf.data(), prof.gobjects_num_elements, next_idx);
        return idx;
    };
    reg(cls_cls); reg(cls_sk); reg(cls_mesh); reg(cdo_sk);
    reg(pkg_hero); reg(mesh_hero); reg(pkg_wp); reg(mesh_wp); reg(pkg_prop); reg(mesh_prop);
    const int32_t freed_comp_idx = reg(raw_page_comp);
    reg(comp_wp); reg(comp_prop);

    Ue54SymbolTable syms{};
    syms.gnames = &mem.name_pool;
    syms.gobjects = gobj_buf.data();
    syms.process_event = &NativeDetourFakeProcessEvent;

    SpfUe54LiveBridge bridge;
    bridge.Configure(prof, syms);

    IniDocument pdoc;
    ModProgram pprog;
    Check(ParseIniText(kNativeNodeFixture, "cloth.ini", pdoc) &&
              CompileModProgramFromIni(pdoc, "test", pprog),
          "uaf_test_compile_cloth_physics");
    SpfStateStore store;
    store.PublishGeneration({pprog});

    SpfUeRuntime rt;
    rt.SetBackend(&bridge);

    Ue54DiscoveredCdos cdos{};
    cdos.skeletal_mesh_cdo = cdo_sk;
    SpfUe54ClassVTableHooker hk;
    ExprEvalContext env;

    // Weapons & Scene Props MUST be rejected from tracked_comps_ even with a global node rule active (prevents 457-prop bloat)!
    hk.TryBindSingleComponentOnDemand(comp_wp, bridge, cdos, rt, store, env, 1000u);
    hk.TryBindSingleComponentOnDemand(comp_prop, bridge, cdos, rt, store, env, 1000u);
    Check(hk.TrackedLiveComponentCount() == 0 && rt.RegisteredComponentCount() == 0,
          "global_rules_skip_weapons_and_scene_props");

    // Hero skeletal mesh binds cleanly!
    hk.TryBindSingleComponentOnDemand(raw_page_comp, bridge, cdos, rt, store, env, 1000u);
    const UeComponentHandle freed_h = reinterpret_cast<UeComponentHandle>(raw_page_comp);
    Check(hk.TrackedLiveComponentCount() == 1 && rt.RegisteredComponentCount() == 1 &&
              bridge.IsComponentAlive(freed_h),
          "hero_mesh_binds_for_global_rules");

    // NOW SIMULATE RED VINE GAMBIT MAP UNLOAD + GC + WINDOWS PAGE DECOMMIT!
    // 1) Mark GUObjectArray slot empty & bump serial;
    // 2) VirtualFree(raw_page_comp) so raw_page_comp + 0xC is a genuine UNMAPPED faulting address!
    uint8_t* freed_item = gobj_items.data() + static_cast<size_t>(freed_comp_idx) * prof.fuobject_item_size;
    FakeUe54Memory::Put<void*>(freed_item, prof.fuobject_item_object, nullptr);
    FakeUe54Memory::Put<int32_t>(freed_item, prof.fuobject_item_serial, 999);
    Check(VirtualFree(raw_page_comp, 0, MEM_RELEASE) != 0, "uaf_test_virtual_free_ok");

    // Every single liveness, physics heal, resync, and prune path MUST survive the unmapped page with ZERO crash!
    Check(!bridge.Reflection().IsObjectAlive(raw_page_comp), "seh_is_object_alive_survives_unmapped_page");
    Check(!bridge.IsComponentAlive(freed_h), "weak_is_component_alive_survives_unmapped_page");
    bridge.SetDisablePostProcessBlueprint(freed_h, false);
    rt.VerifyAndHealLatePhysics(store, env);
    Check(rt.RegisteredComponentCount() == 0, "verify_late_physics_auto_prunes_gc_dead_component");
    rt.ResyncAllComponents(store, env);
    Check(hk.PruneDeadTrackedComponents(bridge, rt) == 1 && hk.TrackedLiveComponentCount() == 0,
          "hooker_prune_dead_cleans_tracked_comps_on_map_transition");

    // 2) Verify bounded physics retry cap (max 3 attempts) & zero retries on non-cloth skeletons!
    class NoPpabpBackend : public MockUeBackend {
    public:
        bool HasLivePostProcessAnimInstance(UeComponentHandle) const override { return false; }
        void* GetPostProcessAnimInstancePtr(UeComponentHandle) const override { return nullptr; }
    };
    NoPpabpBackend np_backend;
    SpfUeRuntime np_rt;
    np_rt.SetBackend(&np_backend);

    // Non-cloth skeleton -> 0 SetDisablePostProcessBlueprint calls AND 0 pending retries!
    const UeComponentHandle comp_male = 0xE101;
    np_backend.bone_paths[comp_male] = {"root/pelvis/spine_03/Wp_Cloth"};
    np_rt.OnComponentMeshBound(comp_male, "/Game/ArtRes/CharRes/Hero/Hugin/SK_Hugin", "SK_Hugin",
                               EntitySource::World, false, false, store, env);
    Check(np_backend.disable_ppabp_calls == 0 && !np_rt.HasPendingPhysicsRetry(),
          "non_cloth_skeleton_never_forces_ppabp_or_retries");

    // Matching skeleton with cloth bones but missing PPABP -> retries at most 3 times then stops cleanly!
    const UeComponentHandle comp_missing_pp = 0xE102;
    np_backend.bone_paths[comp_missing_pp] = {"root/pelvis/spine_03/cloth_1_l", "root/pelvis/spine_03/cloth_1_r"};
    np_rt.OnComponentMeshBound(comp_missing_pp, "/Game/ArtRes/CharRes/Hero/Test/SK_TestFem", "SK_TestFem",
                               EntitySource::World, false, false, store, env);
    Check(np_rt.HasPendingPhysicsRetry(), "matching_missing_ppabp_queues_bounded_retry");
    for (int i = 0; i < 4; ++i) np_rt.VerifyAndHealLatePhysics(store, env);
    Check(!np_rt.HasPendingPhysicsRetry(), "matching_missing_ppabp_stops_after_bounded_retries");
}

struct DeepAuditPeState {
    Ue54ReflectionReader* refl = nullptr;
    void* anim_inst_to_return = nullptr;
    std::vector<UeFName> bone_fnames;
    int32_t num_lods = 3;
    int get_disable_calls = 0;
    int set_disable_calls = 0;
    bool cur_disable_val = false;
};
DeepAuditPeState* g_deep_audit_pe = nullptr;

void __fastcall DeepAuditProcessEvent(void* /*obj*/, void* ufunc, void* params) {
    if (!g_deep_audit_pe || !g_deep_audit_pe->refl || !ufunc || !params) return;
    const std::string fn = g_deep_audit_pe->refl->GetObjectName(ufunc);
    const auto plist = g_deep_audit_pe->refl->EnumerateFunctionParams(ufunc);
    if (EqualsIgnoreCase(fn, "GetPostProcessInstance")) {
        for (const auto& p : plist) {
            if (p.is_return_param) Ue54ReflectionReader::WritePtrParam(params, p, g_deep_audit_pe->anim_inst_to_return);
        }
    } else if (EqualsIgnoreCase(fn, "GetNumBones")) {
        for (const auto& p : plist) {
            if (p.is_return_param) Ue54ReflectionReader::WriteIntParam(params, p, static_cast<int64_t>(g_deep_audit_pe->bone_fnames.size()));
        }
    } else if (EqualsIgnoreCase(fn, "GetBoneName")) {
        int32_t idx = -1;
        for (const auto& p : plist) {
            if (!p.is_return_param && EqualsIgnoreCase(p.name, "BoneIndex")) {
                idx = static_cast<int32_t>(Ue54ReflectionReader::ReadIntParam(params, p));
            }
        }
        UeFName out{};
        if (idx >= 0 && idx < static_cast<int32_t>(g_deep_audit_pe->bone_fnames.size())) {
            out = g_deep_audit_pe->bone_fnames[static_cast<size_t>(idx)];
        }
        for (const auto& p : plist) {
            if (p.is_return_param) std::memcpy(static_cast<uint8_t*>(params) + p.offset, &out, sizeof(UeFName));
        }
    } else if (EqualsIgnoreCase(fn, "GetParentBone")) {
        UeFName none{};
        for (const auto& p : plist) {
            if (p.is_return_param) std::memcpy(static_cast<uint8_t*>(params) + p.offset, &none, sizeof(UeFName));
        }
    } else if (EqualsIgnoreCase(fn, "GetNumLODs")) {
        for (const auto& p : plist) {
            if (p.is_return_param) Ue54ReflectionReader::WriteIntParam(params, p, g_deep_audit_pe->num_lods);
        }
    } else if (EqualsIgnoreCase(fn, "GetDisablePostProcessBlueprint")) {
        ++g_deep_audit_pe->get_disable_calls;
        for (const auto& p : plist) {
            if (p.is_return_param) Ue54ReflectionReader::WriteBoolParam(params, p, g_deep_audit_pe->cur_disable_val);
        }
    } else if (EqualsIgnoreCase(fn, "SetDisablePostProcessBlueprint")) {
        ++g_deep_audit_pe->set_disable_calls;
        for (const auto& p : plist) {
            if (!p.is_return_param) g_deep_audit_pe->cur_disable_val = Ue54ReflectionReader::ReadBoolParam(params, p);
        }
    }
}

void TestDeepAuditStabilityRegressions() {
    // 1) Zero re-entrant InitAnim(true) / SetDisablePostProcessBlueprint inside OnComponentMeshBound (OnRegister),
    //    AND zero re-entrant UE ProcessEvent inside OnComponentUnregistered(comp, /*in_ue_lifecycle_hook=*/true),
    //    AND O(1) non_matching_physics_comps_ skip on male/hair meshes!
    class AuditMockBackend : public MockUeBackend {
    public:
        std::unordered_map<UeComponentHandle, bool> unlockable_cdo;
        std::unordered_map<UeComponentHandle, std::unordered_map<std::string, std::vector<UeNativePhysicsNodeHandle>>> multi_nodes;
        int reinit_calls = 0;
        int restore_disable_calls = 0;
        mutable std::unordered_map<UeComponentHandle, int> get_ppabp_ptr_calls_by_comp;

        bool HasLivePostProcessAnimInstance(UeComponentHandle) const override { return true; }
        void* GetPostProcessAnimInstancePtr(UeComponentHandle comp) const override {
            ++get_ppabp_ptr_calls_by_comp[comp];
            return reinterpret_cast<void*>(0xAA01);
        }
        std::vector<UeNativePhysicsNodeHandle> FindExistingNativePhysicsNodes(
            UeComponentHandle comp, const std::string& bone_name, const std::string&,
            bool unlock_excluded_on_cdo, bool* out_unlocked_cdo) override {
            if (out_unlocked_cdo) *out_unlocked_cdo = false;
            if (unlock_excluded_on_cdo && unlockable_cdo[comp]) {
                if (out_unlocked_cdo) *out_unlocked_cdo = true;
                return {0xF010};
            }
            if (auto cit = multi_nodes.find(comp); cit != multi_nodes.end()) {
                if (auto bit = cit->second.find(bone_name); bit != cit->second.end()) return bit->second;
            }
            return {};
        }
        bool ReinitPostProcessAnimInstance(UeComponentHandle comp) override {
            ++reinit_calls;
            unlockable_cdo[comp] = false;
            multi_nodes[comp]["cloth_1_l"] = {0xF020};
            multi_nodes[comp]["cloth_1_r"] = {0xF020};
            return true;
        }
        void RestoreDisablePostProcessBlueprint(UeComponentHandle comp) override {
            ++restore_disable_calls;
            MockUeBackend::RestoreDisablePostProcessBlueprint(comp);
        }
    };

    IniDocument pdoc;
    ModProgram pprog;
    Check(ParseIniText(kNativeNodeFixture, "cloth.ini", pdoc) &&
              CompileModProgramFromIni(pdoc, "test", pprog),
          "deep_audit_compile_cloth_ini");
    SpfStateStore store;
    store.PublishGeneration({pprog});

    AuditMockBackend mb;
    SpfUeRuntime rt;
    rt.SetBackend(&mb);
    ExprEvalContext env;

    const UeComponentHandle comp_alf = 0xF101;
    mb.bone_paths[comp_alf] = {"root/pelvis/spine_03/cloth_1_l", "root/pelvis/spine_03/cloth_1_r"};
    mb.unlockable_cdo[comp_alf] = true;

    const UeComponentHandle comp_male = 0xF102;
    mb.bone_paths[comp_male] = {"root/pelvis/spine_03/clavicle_l"};

    // OnComponentMeshBound runs inside OnRegister/SetSkinnedAssetAndUpdate: MUST NOT call Reinit or SetDisable synchronously!
    Check(rt.OnComponentMeshBound(comp_alf, "/Game/ArtRes/CharRes/Hero/Alf/SK_AlfDefault_Body",
                                  "SK_AlfDefault_Body", EntitySource::World, false, false, store, env),
          "deep_audit_alf_binds");
    Check(mb.reinit_calls == 0 && mb.disable_ppabp_calls == 0 && rt.HasPendingPhysicsRetry(),
          "deep_audit_no_reentrant_initanim_inside_onregister");

    // Clean GameThread tick via VerifyAndHealLatePhysics executes BOTH deferred calls ONCE and binds fresh 0xF020!
    Check(rt.VerifyAndHealLatePhysics(store, env) >= 1 &&
              mb.reinit_calls == 1 && mb.disable_ppabp_calls == 1 &&
              mb.overridden_phys.count(0xF020) == 1 && mb.overridden_phys.count(0xF010) == 0 &&
              !rt.HasPendingPhysicsRetry(),
          "deep_audit_deferred_cdo_reinit_and_force_ppabp_run_on_clean_tick");

    // Non-cloth skeleton (unmatched) cached in non_matching_physics_comps_ -> 0 GetPostProcessAnimInstancePtr calls!
    rt.OnComponentMeshBound(comp_male, "/Game/ArtRes/CharRes/Hero/Hugin/SK_Hugin",
                            "SK_Hugin", EntitySource::World, false, false, store, env);
    rt.VerifyAndHealLatePhysics(store, env);
    rt.VerifyAndHealLatePhysics(store, env);
    Check(mb.get_ppabp_ptr_calls_by_comp[comp_male] == 0, "deep_audit_non_cloth_skeleton_zero_ppabp_queries");

    // Lifecycle hook OnUnregister (in_ue_lifecycle_hook=true) MUST NOT invoke RestoreDisablePostProcessBlueprint via ProcessEvent!
    const int rst_before = mb.restore_disable_calls;
    rt.OnComponentUnregistered(comp_alf, true);
    Check(mb.restore_disable_calls == rst_before && !rt.IsComponentTracked(comp_alf),
          "deep_audit_onunregister_hook_never_calls_reentrant_process_event");

    // 2) Live UE5.4 reflection bridge tests:
    //    - InvalidateComponentAnimCache MUST NOT erase component_weaks_ (address reuse still caught!)
    //    - native_phys_backups_ MUST refresh anim_inst_weak when UE Binned3 reuses AnimInstance address!
    //    - bone_paths_cache_ & asset_num_lods_cache_ MUST invalidate on USkeletalMesh* address reuse (SerialNumber bump)!
    //    - SetDisablePostProcessBlueprint skips redundant ProcessEvent when already equal!
    FakeUe54Memory mem;
    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    prof.skinned_mesh_asset = 0x200;

    std::vector<uint8_t> gobj_buf(0x40, 0);
    std::vector<uint8_t> gobj_items(128 * prof.fuobject_item_size, 0);
    uint8_t* chunk_ptrs[1] = {gobj_items.data()};
    FakeUe54Memory::Put<uint8_t**>(gobj_buf.data(), prof.gobjects_objects_ptr, chunk_ptrs);
    FakeUe54Memory::Put<int32_t>(gobj_buf.data(), prof.gobjects_num_elements, 0);

    int32_t next_idx = 0;
    auto reg_gobj = [&](void* o, int32_t serial) -> int32_t {
        const int32_t idx = next_idx++;
        FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
        uint8_t* item = gobj_items.data() + static_cast<size_t>(idx) * prof.fuobject_item_size;
        FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
        FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, serial);
        FakeUe54Memory::Put<int32_t>(gobj_buf.data(), prof.gobjects_num_elements, next_idx);
        return idx;
    };

    void* cls_cls = mem.MakeObject(prof, nullptr, nullptr, "Class");
    void* cls_sk = mem.MakeObject(prof, cls_cls, nullptr, "SkeletalMeshComponent");
    void* cls_mesh = mem.MakeObject(prof, cls_cls, nullptr, "SkeletalMesh");
    void* cls_anim = mem.MakeObject(prof, cls_cls, nullptr, "SP_PABP_Test_C");
    void* st_kawaii = mem.MakeObject(prof, cls_cls, nullptr, "AnimNode_KawaiiPhysics");
    void* st_phys = mem.MakeObject(prof, cls_cls, nullptr, "KawaiiPhysicsSettings");
    void* st_boneref = mem.MakeObject(prof, cls_cls, nullptr, "BoneReference");

    // Reflected USkeletalMeshComponent functions
    void* fn_get_pp = mem.MakeFunction(prof, cls_sk, "GetPostProcessInstance",
                                       mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL), 8);
    void* fn_num_bones = mem.MakeFunction(prof, cls_sk, "GetNumBones",
                                          mem.MakeProp(prof, "ReturnValue", 0, 4, 0x480ULL), 4, fn_get_pp);
    void* p_gb_ret = mem.MakeProp(prof, "ReturnValue", 8, sizeof(UeFName), 0x480ULL);
    void* p_gb_idx = mem.MakeProp(prof, "BoneIndex", 0, 4, 0x80ULL, p_gb_ret);
    void* fn_get_bone = mem.MakeFunction(prof, cls_sk, "GetBoneName", p_gb_idx, 16, fn_num_bones);
    void* p_gp_ret = mem.MakeProp(prof, "ReturnValue", 8, sizeof(UeFName), 0x480ULL);
    void* p_gp_nm = mem.MakeProp(prof, "BoneName", 0, sizeof(UeFName), 0x80ULL, p_gp_ret);
    void* fn_get_par = mem.MakeFunction(prof, cls_sk, "GetParentBone", p_gp_nm, 16, fn_get_bone);
    void* fn_num_lods = mem.MakeFunction(prof, cls_sk, "GetNumLODs",
                                         mem.MakeProp(prof, "ReturnValue", 0, 4, 0x480ULL), 4, fn_get_par);
    void* fn_get_dis = mem.MakeFunction(prof, cls_sk, "GetDisablePostProcessBlueprint",
                                        mem.MakeProp(prof, "ReturnValue", 0, 1, 0x480ULL), 4, fn_num_lods);
    void* fn_set_dis = mem.MakeFunction(prof, cls_sk, "SetDisablePostProcessBlueprint",
                                        mem.MakeProp(prof, "bInDisablePostProcess", 0, 1, 0x80ULL), 4, fn_get_dis);
    void* fn_set_ov = mem.MakeFunction(prof, cls_sk, "SetOverridePostProcessAnimBP", nullptr, 0, fn_set_dis);
    FakeUe54Memory::Put<void*>(cls_sk, prof.ustruct_children, fn_set_ov);

    // Reflected KawaiiPhysics struct layout on cls_anim:
    //   st_boneref.BoneName @ +0x00
    //   st_phys.Damping @ +0x00
    //   st_kawaii.RootBone (BoneReference) @ +0x00, PhysicsSettings (KawaiiPhysicsSettings) @ +0x10
    //   cls_anim.AnimGraphNode_KawaiiPhysics (AnimNode_KawaiiPhysics) @ +0x80
    void* p_bn = mem.MakeProp(prof, "BoneName", 0x00, sizeof(UeFName), 0, nullptr, "NameProperty");
    FakeUe54Memory::Put<void*>(st_boneref, prof.ustruct_child_properties, p_bn);

    void* p_damp = mem.MakeProp(prof, "Damping", 0x00, 4, 0, nullptr, "FloatProperty");
    FakeUe54Memory::Put<void*>(st_phys, prof.ustruct_child_properties, p_damp);

    const uint32_t sub_off = prof.fprop_offset_internal + 0x2C; // PropertySubclassPayloadOffset() for defaults (0x4C + 0x2C = 0x78 -> wait, let's check!)
    (void)sub_off;

    SpfUe54LiveBridge bridge;
    Ue54SymbolTable syms{};
    syms.gnames = &mem.name_pool;
    syms.gobjects = gobj_buf.data();
    syms.process_event = &DeepAuditProcessEvent;
    bridge.Configure(prof, syms);
    const uint32_t payload_off = bridge.Reflection().PropertySubclassPayloadOffset();

    void* p_ps = mem.MakeProp(prof, "PhysicsSettings", 0x10, 0x20, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(p_ps, payload_off, st_phys);
    void* p_rb = mem.MakeProp(prof, "RootBone", 0x00, 0x10, 0, p_ps, "StructProperty");
    FakeUe54Memory::Put<void*>(p_rb, payload_off, st_boneref);
    FakeUe54Memory::Put<void*>(st_kawaii, prof.ustruct_child_properties, p_rb);

    void* p_node = mem.MakeProp(prof, "AnimGraphNode_KawaiiPhysics", 0x80, 0x40, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(p_node, payload_off, st_kawaii);
    FakeUe54Memory::Put<void*>(cls_anim, prof.ustruct_child_properties, p_node);

    void* comp_obj = mem.MakeObject(prof, cls_sk, nullptr, "LiveHeroComp", 0x240);
    void* mesh_obj = mem.MakeObject(prof, cls_mesh, nullptr, "SK_HeroBody", 0x80);
    void* anim_obj = mem.MakeObject(prof, cls_anim, comp_obj, "PPABP_Inst", 0x200);
    FakeUe54Memory::Put<void*>(comp_obj, prof.skinned_mesh_asset, mesh_obj);
    const UeFName fn_cloth_l = mem.AllocName("cloth_1_l");
    const UeFName fn_root = mem.AllocName("root");
    FakeUe54Memory::Put<UeFName>(static_cast<uint8_t*>(anim_obj) + 0x80, 0x00, fn_cloth_l);
    FakeUe54Memory::Put<float>(static_cast<uint8_t*>(anim_obj) + 0x90, 0x00, 0.25f);

    reg_gobj(cls_cls, 1); reg_gobj(cls_sk, 2); reg_gobj(cls_mesh, 3);
    reg_gobj(cls_anim, 4); reg_gobj(st_kawaii, 5); reg_gobj(st_phys, 6); reg_gobj(st_boneref, 7);
    const int32_t comp_idx = reg_gobj(comp_obj, 101);
    const int32_t mesh_idx = reg_gobj(mesh_obj, 102);
    const int32_t anim_idx = reg_gobj(anim_obj, 103);
    mem.RegisterReflectionMetadataInGObjects(prof, gobj_buf.data(), 128);

    DeepAuditPeState pe_state{};
    pe_state.refl = &bridge.Reflection();
    pe_state.anim_inst_to_return = anim_obj;
    pe_state.bone_fnames = {fn_root, fn_cloth_l};
    pe_state.num_lods = 4;
    pe_state.cur_disable_val = false;
    g_deep_audit_pe = &pe_state;

    const UeComponentHandle comp_h = reinterpret_cast<UeComponentHandle>(comp_obj);
    bridge.RegisterTrackedComponent(comp_h);
    Check(bridge.IsComponentAlive(comp_h), "deep_audit_comp_registered_alive");

    // SetDisablePostProcessBlueprint(false) when already false MUST skip redundant SetDisablePostProcessBlueprint ProcessEvent!
    bridge.SetDisablePostProcessBlueprint(comp_h, false);
    Check(pe_state.get_disable_calls == 1 && pe_state.set_disable_calls == 0,
          "deep_audit_skip_redundant_set_disable_ppabp");

    // Trigger OnPostProcessEvent(SetOverridePostProcessAnimBP) -> calls InvalidateComponentAnimCache!
    // component_weaks_ MUST still be intact so bumping comp_obj serial detects address reuse!
    SpfUiOrchestrator dummy_ui;
    GlobalConfig dummy_cfg = GlobalConfig::Defaults();
    LiveBridgeContext lctx{store, rt, dummy_ui, dummy_cfg, nullptr};
    bridge.OnPostProcessEvent(comp_obj, fn_set_ov, nullptr, lctx);
    Check(bridge.IsComponentAlive(comp_h), "deep_audit_invalidate_anim_cache_preserves_live_weak");

    // Test bone_paths_cache_ & asset_num_lods_cache_ address reuse (same mesh_obj address, bumped serial!)
    const auto bones1 = bridge.GetComponentBonePaths(comp_h);
    const int32_t lods1 = bridge.CachedNumLodsForComponent(comp_h);
    Check(bones1.size() == 2 && lods1 == 4, "deep_audit_caches_populate_initial_mesh");

    // Simulate UE unloading mesh_obj and allocating a DIFFERENT mesh at the exact same address (serial 102 -> 202)!
    FakeUe54Memory::Put<int32_t>(gobj_items.data() + static_cast<size_t>(mesh_idx) * prof.fuobject_item_size,
                                 prof.fuobject_item_serial, 202);
    pe_state.bone_fnames = {fn_root};
    pe_state.num_lods = 2;
    const auto bones2 = bridge.GetComponentBonePaths(comp_h);
    const int32_t lods2 = bridge.CachedNumLodsForComponent(comp_h);
    Check(bones2.size() == 1 && bones2[0] == "root" && lods2 == 2,
          "deep_audit_mesh_address_reuse_invalidates_bone_and_lod_caches");

    // Test native_phys_backups_ address reuse (same anim_obj address, bumped serial!)
    const auto nodes1 = bridge.FindExistingNativePhysicsNodes(comp_h, "cloth_1_l", "", false, nullptr);
    Check(nodes1.size() == 1, "deep_audit_find_kawaii_node_gen1");
    UeNativePhysicsSettings st1{};
    st1.damping = 0.06f;
    bridge.OverrideNativePhysicsSettings(comp_h, nodes1[0], st1);
    float d_val = 0.0f;
    std::memcpy(&d_val, static_cast<uint8_t*>(anim_obj) + 0x90, sizeof(float));
    Check(std::fabs(d_val - 0.06f) < 1e-4f, "deep_audit_kawaii_override_gen1_applied");

    // Simulate GC + Binned3 allocator reusing exact same anim_obj address (serial 103 -> 303, reset Damping=0.25f)!
    FakeUe54Memory::Put<int32_t>(gobj_items.data() + static_cast<size_t>(anim_idx) * prof.fuobject_item_size,
                                 prof.fuobject_item_serial, 303);
    FakeUe54Memory::Put<float>(static_cast<uint8_t*>(anim_obj) + 0x90, 0x00, 0.25f);
    const auto nodes2 = bridge.FindExistingNativePhysicsNodes(comp_h, "cloth_1_l", "", false, nullptr);
    Check(nodes2.size() == 1 && nodes2[0] == nodes1[0], "deep_audit_find_kawaii_node_reused_addr_gen2");
    UeNativePhysicsSettings st2{};
    st2.damping = 0.08f;
    bridge.OverrideNativePhysicsSettings(comp_h, nodes2[0], st2);
    std::memcpy(&d_val, static_cast<uint8_t*>(anim_obj) + 0x90, sizeof(float));
    Check(std::fabs(d_val - 0.08f) < 1e-4f, "deep_audit_kawaii_override_gen2_survives_address_reuse");

    // Now bump comp_obj serial (101 -> 401): because InvalidateComponentAnimCache did NOT erase component_weaks_,
    // IsComponentAlive(comp_h) MUST detect the stale serial and return false!
    FakeUe54Memory::Put<int32_t>(gobj_items.data() + static_cast<size_t>(comp_idx) * prof.fuobject_item_size,
                                 prof.fuobject_item_serial, 401);
    Check(!bridge.IsComponentAlive(comp_h), "deep_audit_comp_address_reuse_rejected_after_anim_invalidation");

    // PurgeStaleCaches MUST evict dead bone_paths / lods / anim backups cleanly!
    FakeUe54Memory::Put<void*>(gobj_items.data() + static_cast<size_t>(mesh_idx) * prof.fuobject_item_size,
                               prof.fuobject_item_object, nullptr);
    FakeUe54Memory::Put<void*>(gobj_items.data() + static_cast<size_t>(anim_idx) * prof.fuobject_item_size,
                               prof.fuobject_item_object, nullptr);
    Check(bridge.PurgeStaleCaches() >= 3u, "deep_audit_purge_stale_caches_evicts_weak_entries");

    g_deep_audit_pe = nullptr;
}

struct PerfRegState {
    Ue54ReflectionReader* refl = nullptr;
    std::unordered_map<void*, void*> comp_to_ppabp;
    void* cloth_bone_comp = nullptr;
    UeFName fn_spine3{};
    UeFName fn_cloth_l{};
    int get_num_materials_calls = 0;
    int get_num_bones_calls = 0;
    int orig_scalar_exec_calls = 0;
    int orig_morph_exec_calls = 0;
    int orig_set_mat_exec_calls = 0;
    int orig_disable_pp_exec_calls = 0;
};
PerfRegState* g_perf_reg_st = nullptr;

void __fastcall PerfRegProcessEvent(void* uobj, void* ufunc, void* params) {
    if (!g_perf_reg_st || !g_perf_reg_st->refl || !uobj || !ufunc) return;
    const std::string fn = g_perf_reg_st->refl->GetObjectName(ufunc);
    const auto plist = g_perf_reg_st->refl->EnumerateFunctionParams(ufunc);
    if (EqualsIgnoreCase(fn, "GetPostProcessInstance") && params) {
        void* pp = nullptr;
        if (auto it = g_perf_reg_st->comp_to_ppabp.find(uobj); it != g_perf_reg_st->comp_to_ppabp.end()) {
            pp = it->second;
        }
        for (const auto& p : plist) if (p.is_return_param) Ue54ReflectionReader::WritePtrParam(params, p, pp);
    } else if (EqualsIgnoreCase(fn, "GetNumMaterials") && params) {
        ++g_perf_reg_st->get_num_materials_calls;
        for (const auto& p : plist) if (p.is_return_param) Ue54ReflectionReader::WriteIntParam(params, p, 2);
    } else if (EqualsIgnoreCase(fn, "GetNumBones") && params) {
        ++g_perf_reg_st->get_num_bones_calls;
        const int32_t nb = (uobj == g_perf_reg_st->cloth_bone_comp) ? 2 : 0;
        for (const auto& p : plist) if (p.is_return_param) Ue54ReflectionReader::WriteIntParam(params, p, nb);
    } else if (EqualsIgnoreCase(fn, "GetBoneName") && params) {
        int32_t bi = 0;
        for (const auto& p : plist) if (!p.is_return_param) bi = static_cast<int32_t>(Ue54ReflectionReader::ReadIntParam(params, p));
        const UeFName bn = (bi == 1) ? g_perf_reg_st->fn_cloth_l : g_perf_reg_st->fn_spine3;
        for (const auto& p : plist) if (p.is_return_param) std::memcpy(static_cast<uint8_t*>(params) + p.offset, &bn, sizeof(UeFName));
    } else if (EqualsIgnoreCase(fn, "GetParentBone") && params) {
        UeFName in_bn{};
        for (const auto& p : plist) if (!p.is_return_param) std::memcpy(&in_bn, static_cast<const uint8_t*>(params) + p.offset, sizeof(UeFName));
        const UeFName par = (in_bn.comparison_index == g_perf_reg_st->fn_cloth_l.comparison_index) ? g_perf_reg_st->fn_spine3 : UeFName{};
        for (const auto& p : plist) if (p.is_return_param) std::memcpy(static_cast<uint8_t*>(params) + p.offset, &par, sizeof(UeFName));
    }
}

void __fastcall PerfOrigExecScalar(void*, void*, void*) {
    if (g_perf_reg_st) ++g_perf_reg_st->orig_scalar_exec_calls;
}
void __fastcall PerfOrigExecMorph(void*, void*, void*) {
    if (g_perf_reg_st) ++g_perf_reg_st->orig_morph_exec_calls;
}
void __fastcall PerfOrigExecSetMat(void*, void*, void*) {
    if (g_perf_reg_st) ++g_perf_reg_st->orig_set_mat_exec_calls;
}
void __fastcall PerfOrigExecDisablePp(void*, void*, void*) {
    if (g_perf_reg_st) ++g_perf_reg_st->orig_disable_pp_exec_calls;
}
void __fastcall PerfOrigOnRegister(void*) {}
void __fastcall PerfDummyStepFrame(void*, void*, void*) {}

void TestZeroScanPerformanceAndFastSkipRegressions() {
    FakeUe54Memory mem;
    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    prof.skinned_mesh_asset = 0x200;
    prof.uclass_cdo = UINT32_MAX; // Must be auto-calibrated by VerifyAndDiscover!

    // Setup GUObjectArray with 2 chunks (chunk[0] live, total num_elements=6000 > 4096 so Strategy 3 scan is disabled!)
    std::vector<uint8_t> gobj_buf(0x40, 0);
    std::vector<uint8_t> gobj_chunk0(65536u * prof.fuobject_item_size, 0);
    uint8_t* chunk_ptrs[1] = {gobj_chunk0.data()};
    FakeUe54Memory::Put<uint8_t**>(gobj_buf.data(), prof.gobjects_objects_ptr, chunk_ptrs);

    int32_t next_idx = 0;
    auto reg_gobj = [&](void* o) {
        const int32_t idx = next_idx++;
        FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
        uint8_t* item = gobj_chunk0.data() + static_cast<size_t>(idx) * prof.fuobject_item_size;
        FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
        FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0);
        FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 500 + idx);
        FakeUe54Memory::Put<int32_t>(gobj_buf.data(), prof.gobjects_num_elements, next_idx);
    };

    void* pkg_game = mem.MakeObject(prof, nullptr, nullptr, "/Game/ArtRes/CharRes/NPC/TownMan", 0x80);
    void* pkg_hero = mem.MakeObject(prof, nullptr, nullptr, "/Game/ArtRes/CharRes/Hero/Alf", 0x80);
    void* pkg_prop = mem.MakeObject(prof, nullptr, nullptr, "/Game/ArtRes/Prop/Door", 0x80);
    void* cls_cls = mem.MakeObject(prof, nullptr, nullptr, "Class", 0x200);
    void* cls_sk = mem.MakeObject(prof, cls_cls, nullptr, "SkinnedMeshComponent", 0x200);
    void* cls_skel = mem.MakeObject(prof, cls_cls, nullptr, "SkeletalMeshComponent", 0x200);
    FakeUe54Memory::Put<void*>(cls_skel, prof.ustruct_super, cls_sk);
    void* cls_mid = mem.MakeObject(prof, cls_cls, nullptr, "MaterialInstanceDynamic", 0x200);
    void* cls_widget = mem.MakeObject(prof, cls_cls, nullptr, "UserWidget", 0x200);
    void* cls_asset = mem.MakeObject(prof, cls_cls, nullptr, "SkeletalMesh", 0x100);
    void* cls_mat = mem.MakeObject(prof, cls_cls, nullptr, "MaterialInstanceConstant", 0x100);

    // Non-physics PPABP class (0 KawaiiPhysics / AnimDynamics fields)
    void* cls_empty_pp = mem.MakeObject(prof, cls_cls, nullptr, "ABP_NpcIdle_PP_C", 0x200);
    void* empty_pp_inst = mem.MakeObject(prof, cls_empty_pp, nullptr, "ABP_NpcIdle_PP_Inst", 0x200);

    // Alf-style KawaiiPhysics PPABP class with ExcludeBones=["neck_01","cloth_1_l"] on its CDO at UClass+0x118!
    void* st_boneref = mem.MakeObject(prof, cls_cls, nullptr, "BoneReference", 0x100);
    void* st_kawaii = mem.MakeObject(prof, cls_cls, nullptr, "AnimNode_KawaiiPhysics", 0x100);
    void* cls_alf_pp = mem.MakeObject(prof, cls_cls, nullptr, "ABP_Alf_PP_C", 0x200);
    void* alf_pp_cdo = mem.MakeObject(prof, cls_alf_pp, pkg_hero, "Default__ABP_Alf_PP_C", 0x200);
    void* alf_pp_inst = mem.MakeObject(prof, cls_alf_pp, nullptr, "ABP_Alf_PP_Inst", 0x200);

    Ue54SymbolTable syms{};
    syms.gnames = &mem.name_pool;
    syms.gobjects = gobj_buf.data();
    syms.process_event = &PerfRegProcessEvent;

    SpfUe54LiveBridge bridge;
    bridge.Configure(prof, syms);
    const uint32_t payload_off = bridge.Reflection().PropertySubclassPayloadOffset();

    void* f_br_name = mem.MakeProp(prof, "BoneName", 0x00, 8, 0, nullptr, "NameProperty");
    FakeUe54Memory::Put<void*>(st_boneref, prof.ustruct_child_properties, f_br_name);

    void* f_rb = mem.MakeProp(prof, "RootBone", 0x00, 16, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_rb, payload_off, st_boneref);
    void* f_ex_inner = mem.MakeProp(prof, "ExcludeBones_Inner", 0x00, 16, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_ex_inner, payload_off, st_boneref);
    void* f_ex = mem.MakeProp(prof, "ExcludeBones", 0x20, 16, 0, f_rb, "ArrayProperty");
    FakeUe54Memory::Put<uint32_t>(f_ex, payload_off + 0u, 0u); // UE 5.4 EArrayPropertyFlags::None
    FakeUe54Memory::Put<void*>(f_ex, payload_off + 8u, f_ex_inner); // UE 5.4 FArrayProperty::Inner
    FakeUe54Memory::Put<void*>(st_kawaii, prof.ustruct_child_properties, f_ex);

    void* f_kp_node = mem.MakeProp(prof, "AnimGraphNode_KawaiiPhysics", 0x80, 0x60, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_kp_node, payload_off, st_kawaii);
    FakeUe54Memory::Put<void*>(cls_alf_pp, prof.ustruct_child_properties, f_kp_node);

    const UeFName fn_spine3 = mem.AllocName("spine_03");
    const UeFName fn_neck = mem.AllocName("neck_01");
    const UeFName fn_cloth_l = mem.AllocName("cloth_1_l");
    struct FakeBoneRef { UeFName name; int32_t idx; int32_t pad; };
    FakeBoneRef cdo_excl[2] = {{fn_neck, 0, 0}, {fn_cloth_l, 1, 0}};
    FakeBoneRef inst_excl[2] = {{fn_neck, 0, 0}, {fn_cloth_l, 1, 0}};
    FakeUe54Memory::Put<UeFName>(static_cast<uint8_t*>(alf_pp_cdo) + 0x80, 0x00, fn_spine3);
    FakeUe54Memory::Put<void*>(static_cast<uint8_t*>(alf_pp_cdo) + 0x80, 0x20, cdo_excl);
    FakeUe54Memory::Put<int32_t>(static_cast<uint8_t*>(alf_pp_cdo) + 0x80, 0x28, 2);
    FakeUe54Memory::Put<int32_t>(static_cast<uint8_t*>(alf_pp_cdo) + 0x80, 0x2C, 2);
    FakeUe54Memory::Put<UeFName>(static_cast<uint8_t*>(alf_pp_inst) + 0x80, 0x00, fn_spine3);
    FakeUe54Memory::Put<void*>(static_cast<uint8_t*>(alf_pp_inst) + 0x80, 0x20, inst_excl);
    FakeUe54Memory::Put<int32_t>(static_cast<uint8_t*>(alf_pp_inst) + 0x80, 0x28, 2);
    FakeUe54Memory::Put<int32_t>(static_cast<uint8_t*>(alf_pp_inst) + 0x80, 0x2C, 2);

    // Wire SkinnedAsset FProperty + UFunctions on cls_sk / cls_skel / cls_mid
    void* f_sk_asset = mem.MakeProp(prof, "SkinnedAsset", prof.skinned_mesh_asset, 8, 0, nullptr, "ObjectProperty");
    FakeUe54Memory::Put<void*>(cls_sk, prof.ustruct_child_properties, f_sk_asset);

    void* p_gpp_ret = mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL, nullptr, "ObjectProperty");
    void* fn_gpp = mem.MakeFunction(prof, cls_sk, "GetPostProcessInstance", p_gpp_ret, 8);
    void* p_gnm_ret = mem.MakeProp(prof, "ReturnValue", 0, 4, 0x480ULL, nullptr, "IntProperty");
    void* fn_gnm = mem.MakeFunction(prof, cls_sk, "GetNumMaterials", p_gnm_ret, 4, fn_gpp);
    void* p_gnb_ret = mem.MakeProp(prof, "ReturnValue", 0, 4, 0x480ULL, nullptr, "IntProperty");
    void* fn_gnb = mem.MakeFunction(prof, cls_sk, "GetNumBones", p_gnb_ret, 4, fn_gnm);
    void* p_gbn_ret = mem.MakeProp(prof, "ReturnValue", 8, sizeof(UeFName), 0x480ULL, nullptr, "NameProperty");
    void* p_gbn_idx = mem.MakeProp(prof, "BoneIndex", 0, 4, 0x80ULL, p_gbn_ret, "IntProperty");
    void* fn_gbn = mem.MakeFunction(prof, cls_sk, "GetBoneName", p_gbn_idx, 16, fn_gnb);
    void* p_gpb_ret = mem.MakeProp(prof, "ReturnValue", 8, sizeof(UeFName), 0x480ULL, nullptr, "NameProperty");
    void* p_gpb_nm = mem.MakeProp(prof, "BoneName", 0, sizeof(UeFName), 0x80ULL, p_gpb_ret, "NameProperty");
    void* fn_gpb = mem.MakeFunction(prof, cls_sk, "GetParentBone", p_gpb_nm, 16, fn_gbn);
    void* p_sm_idx = mem.MakeProp(prof, "ElementIndex", 0, 4, 0x80ULL, nullptr, "IntProperty");
    void* p_sm_mat = mem.MakeProp(prof, "Material", 8, 8, 0x80ULL, p_sm_idx, "ObjectProperty");
    void* fn_set_mat = mem.MakeFunction(prof, cls_sk, "SetMaterial", p_sm_mat, 16, fn_gpb);
    FakeUe54Memory::Put<void*>(fn_set_mat, prof.ufunc_native_ptr, reinterpret_cast<void*>(&PerfOrigExecSetMat));
    FakeUe54Memory::Put<void*>(cls_sk, prof.ustruct_children, fn_set_mat);

    void* p_mp_n = mem.MakeProp(prof, "MorphTargetName", 0, 8, 0x80ULL, nullptr, "NameProperty");
    void* p_mp_v = mem.MakeProp(prof, "Value", 8, 4, 0x80ULL, p_mp_n, "FloatProperty");
    void* fn_morph = mem.MakeFunction(prof, cls_skel, "SetMorphTarget", p_mp_v, 16);
    FakeUe54Memory::Put<void*>(fn_morph, prof.ufunc_native_ptr, reinterpret_cast<void*>(&PerfOrigExecMorph));
    void* p_dp_b = mem.MakeProp(prof, "bInDisable", 0, 1, 0x80ULL, nullptr, "BoolProperty");
    void* fn_disable_pp = mem.MakeFunction(prof, cls_skel, "SetDisablePostProcessBlueprint", p_dp_b, 4, fn_morph);
    FakeUe54Memory::Put<void*>(fn_disable_pp, prof.ufunc_native_ptr, reinterpret_cast<void*>(&PerfOrigExecDisablePp));
    FakeUe54Memory::Put<void*>(cls_skel, prof.ustruct_children, fn_disable_pp);

    void* p_sc_n = mem.MakeProp(prof, "ParameterName", 0, 8, 0x80ULL, nullptr, "NameProperty");
    void* p_sc_v = mem.MakeProp(prof, "Value", 8, 4, 0x80ULL, p_sc_n, "FloatProperty");
    void* fn_set_sc = mem.MakeFunction(prof, cls_mid, "SetScalarParameterValue", p_sc_v, 16);
    FakeUe54Memory::Put<void*>(fn_set_sc, prof.ufunc_native_ptr, reinterpret_cast<void*>(&PerfOrigExecScalar));
    FakeUe54Memory::Put<void*>(cls_mid, prof.ustruct_children, fn_set_sc);

    void* vt_sk[128]{};
    void* vt_skel[128]{};
    void* vt_mid[128]{};
    vt_sk[80] = reinterpret_cast<void*>(&PerfOrigOnRegister);
    vt_skel[80] = reinterpret_cast<void*>(&PerfOrigOnRegister);

    void* cdo_sk = mem.MakeObject(prof, cls_sk, nullptr, "Default__SkinnedMeshComponent", 0x300);
    void* cdo_skel = mem.MakeObject(prof, cls_skel, nullptr, "Default__SkeletalMeshComponent", 0x300);
    void* cdo_mid = mem.MakeObject(prof, cls_mid, nullptr, "Default__MaterialInstanceDynamic", 0x100);
    FakeUe54Memory::Put<void*>(cdo_sk, prof.uobj_vtable, vt_sk);
    FakeUe54Memory::Put<void*>(cdo_skel, prof.uobj_vtable, vt_skel);
    FakeUe54Memory::Put<void*>(cdo_mid, prof.uobj_vtable, vt_mid);

    // Populate UClass::ClassDefaultObject at offset 0x118 on all classes!
    constexpr uint32_t kTestCdoOff = 0x118u;
    FakeUe54Memory::Put<void*>(cls_sk, kTestCdoOff, cdo_sk);
    FakeUe54Memory::Put<void*>(cls_skel, kTestCdoOff, cdo_skel);
    FakeUe54Memory::Put<void*>(cls_mid, kTestCdoOff, cdo_mid);
    FakeUe54Memory::Put<void*>(cls_alf_pp, kTestCdoOff, alf_pp_cdo);

    void* sk_alf_body = mem.MakeObject(prof, cls_asset, pkg_hero, "SK_AlfDefault_C_Body01", 0x80);
    void* sk_npc_hair = mem.MakeObject(prof, cls_asset, pkg_game, "SK_TownMan_Hair01", 0x80);
    void* sk_npc_body = mem.MakeObject(prof, cls_asset, pkg_game, "SK_TownMan_Body01", 0x80);
    void* sk_prop_door = mem.MakeObject(prof, cls_asset, pkg_prop, "SK_Prop_Door01", 0x80);
    void* mi_vanilla = mem.MakeObject(prof, cls_mat, pkg_game, "MI_NpcFlash", 0x80);

    void* comp_alf = mem.MakeObject(prof, cls_skel, nullptr, "AlfComp", 0x300);
    void* comp_npc_hair = mem.MakeObject(prof, cls_skel, nullptr, "NpcHairComp", 0x300);
    void* comp_npc_body = mem.MakeObject(prof, cls_skel, nullptr, "NpcBodyComp", 0x300);
    void* comp_prop = mem.MakeObject(prof, cls_skel, nullptr, "PropDoorComp", 0x300);
    void* hud_widget = mem.MakeObject(prof, cls_widget, nullptr, "WBP_HudMinimap", 0x80);
    void* mid_hud = mem.MakeObject(prof, cls_mid, hud_widget, "MID_HudMinimap", 0x80);
    void* mid_kismet_hud = mem.MakeObject(prof, cls_mid, nullptr, "MID_KismetWeather", 0x80);

    FakeUe54Memory::Put<void*>(comp_alf, prof.uobj_vtable, vt_skel);
    FakeUe54Memory::Put<void*>(comp_alf, prof.skinned_mesh_asset, sk_alf_body);
    FakeUe54Memory::Put<void*>(comp_npc_hair, prof.uobj_vtable, vt_skel);
    FakeUe54Memory::Put<void*>(comp_npc_hair, prof.skinned_mesh_asset, sk_npc_hair);
    FakeUe54Memory::Put<void*>(comp_npc_body, prof.uobj_vtable, vt_skel);
    FakeUe54Memory::Put<void*>(comp_npc_body, prof.skinned_mesh_asset, sk_npc_body);
    FakeUe54Memory::Put<void*>(comp_prop, prof.uobj_vtable, vt_skel);
    FakeUe54Memory::Put<void*>(comp_prop, prof.skinned_mesh_asset, sk_prop_door);
    FakeUe54Memory::Put<void*>(mid_hud, prof.uobj_vtable, vt_mid);
    FakeUe54Memory::Put<void*>(mid_kismet_hud, prof.uobj_vtable, vt_mid);

    for (void* o : {pkg_game, pkg_hero, pkg_prop, cls_cls, cls_sk, cls_skel, cls_mid, cls_widget, cls_asset, cls_mat,
                    cls_empty_pp, empty_pp_inst, st_boneref, st_kawaii, cls_alf_pp, alf_pp_cdo, alf_pp_inst,
                    cdo_sk, cdo_skel, cdo_mid, sk_alf_body, sk_npc_hair, sk_npc_body, sk_prop_door, mi_vanilla,
                    comp_alf, comp_npc_hair, comp_npc_body, comp_prop, hud_widget, mid_hud, mid_kismet_hud}) {
        reg_gobj(o);
    }
    mem.RegisterReflectionMetadataInGObjects(prof, gobj_buf.data(), 65536, &next_idx);

    PerfRegState st{};
    st.refl = &bridge.Reflection();
    st.comp_to_ppabp[comp_alf] = alf_pp_inst;
    st.comp_to_ppabp[comp_npc_body] = empty_pp_inst;
    st.comp_to_ppabp[comp_npc_hair] = empty_pp_inst;
    g_perf_reg_st = &st;

    SpfUe54ClassVTableHooker hooker;
    hooker.SetCustomMemoryOps([](const void* p, size_t) { return p != nullptr; }, nullptr);
    Ue54DiscoveredCdos cdos;
    hooker.VerifyAndDiscover(bridge, cdos);
    // 1) Verify UClass::ClassDefaultObject auto-calibrated to 0x118!
    Check(bridge.Reflection().Profile().uclass_cdo == kTestCdoOff, "perf_uclass_cdo_offset_auto_calibrated");

    // Pump gobjects num_elements > 4096 to GUARANTEE Strategy 3 scan fallback is disabled!
    FakeUe54Memory::Put<int32_t>(gobj_buf.data(), prof.gobjects_num_elements, 6000);
    bool unlocked_cdo = false;
    const auto alf_nodes = bridge.FindExistingNativePhysicsNodes(
        reinterpret_cast<UeComponentHandle>(comp_alf), "cloth_1_l", "spine_03", true, &unlocked_cdo);
    Check(unlocked_cdo && alf_nodes.size() == 1 && cdo_excl[1].name.comparison_index == 0,
          "perf_o1_uclass_cdo_unlock_zero_gobjects_scan");

    // 2) Verify HasAnyNativePhysicsNodes + SyncNativePhysicsRules skips GetComponentBonePaths (0 bone queries!)
    //    on NPC body whose PPABP has zero KawaiiPhysics nodes!
    IniDocument pdoc;
    ModProgram pprog;
    Check(ParseIniText(kNativeNodeFixture, "cloth.ini", pdoc) &&
              CompileModProgramFromIni(pdoc, "test", pprog),
          "perf_compile_global_cloth_ini");
    SpfStateStore store;
    store.PublishGeneration({pprog});
    SpfUeRuntime rt;
    rt.SetBackend(&bridge);
    SpfUiOrchestrator orch;
    GlobalConfig cfg = GlobalConfig::Defaults();
    LiveBridgeContext lctx{store, rt, orch, cfg, nullptr};
    ExprEvalContext env;

    Check(!bridge.HasAnyNativePhysicsNodes(reinterpret_cast<UeComponentHandle>(comp_npc_body)),
          "perf_empty_ppabp_reports_no_native_physics_nodes");
    Check(bridge.HasAnyNativePhysicsNodes(reinterpret_cast<UeComponentHandle>(comp_alf)),
          "perf_kawaii_ppabp_reports_has_native_physics_nodes");

    st.get_num_bones_calls = 0;
    const uint64_t bq_before = bridge.BoneQueryCount();
    hooker.TryBindSingleComponentOnDemand(comp_npc_body, bridge, cdos, rt, store, env);
    Check(bridge.BoneQueryCount() == bq_before && st.get_num_bones_calls == 0,
          "perf_non_physics_ppabp_zero_bone_queries");

    // 3) Verify NPC non-body parts (hair) are excluded from tracked_comps_ while Alf body binds!
    hooker.TryBindSingleComponentOnDemand(comp_npc_hair, bridge, cdos, rt, store, env);
    Check(!rt.IsComponentTracked(reinterpret_cast<UeComponentHandle>(comp_npc_hair)),
          "perf_npc_hair_excluded_from_global_tracked_comps");

    // 4) Verify 3ns fast-skip in DispatchHookedUFunctionExec for untracked PPABP AND zero overhead on MID/Morph (not hooked)!
    cdos.fframe_step_fn = reinterpret_cast<UeFrameStepFn>(&PerfDummyStepFrame);
    cdos.vtable_on_register = 80;
    hooker.TryBindSingleComponentOnDemand(comp_alf, bridge, cdos, rt, store, env);
    hooker.InstallHooksForDiscoveredCdos(cdos, &bridge, &lctx);

    auto call_hooked_ufunc = [&](void* target_obj, void* ufunc, void* params_locals) {
        FakeUe54FFrame f{};
        f.node = ufunc;
        f.object = target_obj;
        f.code = nullptr; // Path A (tests fast-skip BEFORE Path A/B dispatch!)
        f.locals = params_locals;
        UeNativeFuncPtr fn_ptr = nullptr;
        std::memcpy(&fn_ptr, static_cast<uint8_t*>(ufunc) + prof.ufunc_native_ptr, sizeof(void*));
        fn_ptr(target_obj, &f, nullptr);
    };

    // 4a) MID SetScalarParameterValue & SkeletalMesh SetMorphTarget are NOT hooked at all (0 ns overhead!)
    const UeFName fn_glow = mem.AllocName("Glow");
    struct ScParams { UeFName name; float val; };
    ScParams sc_p{fn_glow, 0.5f};
    st.orig_scalar_exec_calls = 0;
    for (int i = 0; i < 10; ++i) call_hooked_ufunc(mid_hud, fn_set_sc, &sc_p);
    Check(st.orig_scalar_exec_calls == 10 && hooker.UFuncExecHits() == 0,
          "perf_mid_scalar_not_hooked_zero_overhead");

    struct MorphParams { UeFName name; float val; };
    MorphParams mp_p{mem.AllocName("Blink"), 0.8f};
    st.orig_morph_exec_calls = 0;
    for (int i = 0; i < 10; ++i) call_hooked_ufunc(comp_npc_body, fn_morph, &mp_p);
    Check(st.orig_morph_exec_calls == 10 && hooker.UFuncExecHits() == 0,
          "perf_morph_target_not_hooked_zero_overhead");

    // 4b) Untracked prop SetDisablePostProcessBlueprint: 10/10 3ns fast-skips (0 UFuncExecHits)!
    uint8_t dp_p[4]{1, 0, 0, 0};
    st.orig_disable_pp_exec_calls = 0;
    const uint64_t skip_before_pp = hooker.UFuncFastSkips();
    const uint64_t exec_before_pp = hooker.UFuncExecHits();
    for (int i = 0; i < 10; ++i) call_hooked_ufunc(comp_prop, fn_disable_pp, dp_p);
    Check(st.orig_disable_pp_exec_calls == 10 &&
              (hooker.UFuncFastSkips() - skip_before_pp) == 10 &&
              hooker.UFuncExecHits() == exec_before_pp,
          "perf_untracked_anim_pp_100pct_3ns_fast_skip");

    // 6) Verify unrelated prop OnRegister does NOT trigger on_lifecycle_change_cb_() even when another comp has pending retry!
    //    Bind comp_alf with no PPABP temporarily so rt.HasPendingPhysicsRetry() == true!
    void* comp_waiting = mem.MakeObject(prof, cls_skel, nullptr, "WaitingHero", 0x300);
    void* sk_waiting_body = mem.MakeObject(prof, cls_asset, pkg_hero, "SK_WaitingHero_C_Body01", 0x80);
    FakeUe54Memory::Put<void*>(comp_waiting, prof.uobj_vtable, vt_skel);
    FakeUe54Memory::Put<void*>(comp_waiting, prof.skinned_mesh_asset, sk_waiting_body);
    reg_gobj(sk_waiting_body);
    reg_gobj(comp_waiting);
    st.comp_to_ppabp[comp_waiting] = nullptr;
    st.cloth_bone_comp = comp_waiting;
    st.fn_spine3 = fn_spine3;
    st.fn_cloth_l = fn_cloth_l;
    rt.OnComponentMeshBound(
        reinterpret_cast<UeComponentHandle>(comp_waiting),
        "/Game/ArtRes/CharRes/Hero/Alf/SK_WaitingHero_C_Body01", "SK_WaitingHero_C_Body01",
        EntitySource::World, false, false, store, env);
    Check(rt.HasPendingPhysicsRetry(), "perf_setup_pending_physics_retry_active");

    int prop_lifecycle_cb_calls = 0;
    hooker.SetLifecycleChangeCallback([&]() { ++prop_lifecycle_cb_calls; });
    using OnRegFn = void(__fastcall*)(void*);
    auto* hooked_on_reg = reinterpret_cast<OnRegFn>(vt_skel[80]);
    for (int i = 0; i < 10; ++i) hooked_on_reg(comp_prop);
    Check(prop_lifecycle_cb_calls == 0, "perf_unrelated_prop_onregister_zero_retry_storm");

    hooker.UninstallAll();
    g_perf_reg_st = nullptr;
}

// Exercise the same published programs, key routing and frame gates as the host.
void TestAuthorRuntimeLifecycle() {
    struct AuthorBackend final : MockUeBackend {
        std::unordered_map<UeComponentHandle, float> x;
        std::unordered_map<UeComponentHandle, double> weights;
        std::unordered_set<UeComponentHandle> playing, stopped;
        bool ProjectBoneToScreen(UeComponentHandle c, const std::string&, const Vec3f&, BoneScreenProjection& p) override {
            p.valid = true;
            p.screen_x = c == 1 ? 100.f : 500.f;
            p.screen_y = 200.f;
            p.pixels_per_cm = 4;
            return true;
        }
        void SetAnimInstanceVectorProperty(UeComponentHandle c, const std::string&, float v, float, float) override {
            x[c] = v;
        }
        void SetAnimInstanceScalarProperty(UeComponentHandle c, const std::string& name, double w) override {
            if (name == "SpfHandWeight") weights[c] = w;
        }
        void PlayAnimationAsset(UeComponentHandle c, const std::string&, AnimPlayMode, bool, float) override {
            playing.insert(c);
        }
        void StopAnimationAsset(UeComponentHandle c, const std::string&) override { stopped.insert(c); }
    };
    struct Fixture {
        AuthorBackend backend;
        SpfStateStore store;
        SpfUeRuntime rt;
        MouseInputSnapshot mouse;
        ExprEvalContext env;
        std::vector<RuntimeCommand> cmds;
        Fixture(const ModProgram& prog) {
            store.PublishGeneration({prog});
            rt.SetBackend(&backend);
            GlobalConfig cfg = GlobalConfig::Defaults();
            cfg.sync_ui_preview_with_world = false;
            rt.SetGlobalConfig(cfg);
            env.mouse = &mouse;
            env.game_dt = 0.016;
            mouse.x = 100;
            mouse.y = 200;
            mouse.over_viewport = mouse.cursor_visible = true;
        }
        void Bind(UeComponentHandle comp, EntitySource source = EntitySource::World, bool pose = false) {
            Check(rt.OnComponentMeshBound(comp, "/Game/Example/Hero/SK_ActorBody", "SK_ActorBody",
                                          source, pose, false, store, env), "actor_fixture_bound");
        }
        void Frame() {
            const bool active = store.AnyActiveSpringOrInteract();
            if (rt.HasBoundPointerConsumer(store)) rt.TickPointerInteracts(mouse, true, store, env, cmds);
            if (active || rt.IsPointerDragging()) store.StepSpringsAndInteracts(env.game_dt, env, &cmds);
            if (!cmds.empty()) rt.ApplyCommands(cmds, store, env);
            cmds.clear();
        }
        void Drag() {
            Frame();
            mouse.lmb = true;
            Frame();
            Check(rt.IsPointerDragging(), "author_drag_captured");
            mouse.x += 20;
            for (int i = 0; i < 20; ++i) Frame();
        }
    };
    auto compile = [](const std::string& suffix) {
        IniDocument doc;
        ModProgram p;
        const std::string header = "[Mod]\nformat=1\nid=Actor\nname=Actor\ntype=mod\ncontrols=ini\n"
                                   "[TargetBody]\nmeshes=/Game/Example/Hero/SK_ActorBody\n";
        Check(ParseIniText(header + suffix, "actor.ini", doc) && CompileModProgramFromIni(doc, "Actor", p),
              "author_test_ini_valid");
        return p;
    };
    IniDocument doc;
    ModProgram hand;
    Check(ParseIniFile("examples/Hand_Interaction/mod.ini", doc) &&
          CompileModProgramFromIni(doc, "examples/Hand_Interaction", hand), "hand_template_valid");
    {
        Fixture f(hand);
        f.Bind(1);
        f.Drag();
        f.rt.OnComponentUnregistered(1, true);
        f.mouse.lmb = false;
        for (int i = 0; i < 600; ++i) f.Frame();
        Check(!f.rt.IsPointerDragging() && !f.store.AnyActiveSpringOrInteract() &&
              !f.rt.HasBoundPointerConsumer(f.store), "destroy_last_drag_target_goes_idle");
        f.Bind(1);
        Check(std::fabs(f.backend.x[1]) < 0.001, "reused_pointer_has_no_drag");
        f.mouse.x = 100;
        f.Drag();
        f.store.SetGlobalPaused(true);
        f.rt.ResyncAllComponents(f.store, f.env);
        f.store.SetGlobalPaused(false);
        f.rt.ResyncAllComponents(f.store, f.env);
        f.mouse.lmb = false;
        f.Frame();
        Check(!f.rt.IsPointerDragging() && !f.store.AnyActiveSpringOrInteract() &&
              f.backend.x[1] == 0, "f11_mid_drag_does_not_resume_stale_input");
    }
    {
        Fixture f(hand);
        f.Bind(1);
        f.Bind(2, EntitySource::Npc);
        f.Bind(3, EntitySource::Ui);
        f.Bind(4, EntitySource::Cutscene);
        f.Bind(5, EntitySource::World, true);
        f.Drag();
        Check(f.backend.x[1] > 4 && f.backend.x[2] == 0, "drag_only_writes_hit_actor");
        f.backend.weights[1] = 0;
        f.rt.OnPostProcessAnimChanged(1, f.store, f.env);
        Check(f.backend.weights[1] > 0.1, "anim_instance_recreation_replays_vars_without_profile");
        f.rt.ResyncAllComponents(f.store, f.env);
        Check(f.backend.x[1] > 4 && f.backend.weights[1] > 0.1 && f.backend.x[2] == 0 &&
              f.backend.weights[2] == 0, "only_hit_actor_receives_drag_and_spring_even_on_resync");
        f.mouse.lmb = false;
        f.Frame();
        f.mouse.x = 500;
        f.Drag();
        Check(f.backend.x[2] > 4 && f.backend.x[1] == 0 && f.backend.weights[1] == 0,
              "handoff_resets_previous_actor");
        f.env.game_in_cutscene = true;
        f.Frame();
        Check(!f.rt.IsPointerDragging(), "cutscene_cancels_disabled_interaction");
        f.env.game_in_cutscene = false;
        SpfInputRouter router;
        const auto result = router.OnKeyEvent(VK_F7, true, kModCtrl, f.store, f.env);
        Check(result.consumed && result.commands.size() == 1, "hand_ctrl_f7");
        f.rt.ApplyCommands(result.commands, f.store, f.env);
        Check(f.backend.playing == std::unordered_set<UeComponentHandle>{1, 2},
              "play_respects_ui_sync_poseable_and_cutscene");
        f.backend.playing.clear();
        f.env.game_in_cutscene = true;
        f.rt.ResyncAllComponents(f.store, f.env);
        Check(f.backend.stopped == std::unordered_set<UeComponentHandle>{1, 2},
              "cutscene_stops_only_owned_blocked_actions");
        f.rt.ApplyCommands(result.commands, f.store, f.env);
        Check(f.backend.playing.empty(), "global_cutscene_blocks_world_play");
        f.env.game_in_cutscene = false;
        f.backend.stopped.clear();
        f.rt.ApplyCommands({{RuntimeCommand::Kind::StopAnim, hand.mod_id, hand.animations[0].id}}, f.store, f.env);
        Check(f.backend.stopped.empty(), "ignore_stop_without_ownership");
    }
    {
        Fixture f(compile("[PhysicsHand]\nppabp=/Game/ABP_A.ABP_A_C\n"));
        f.Bind(1);
        f.store.SetGlobalPaused(true);
        f.rt.ResyncAllComponents(f.store, f.env);
        Check(!f.rt.HasPendingPhysicsRetry() && f.backend.next_anim_inst == 0x5000 &&
              !f.rt.VerifyAndHealLatePhysics(f.store, f.env), "pause_cancels_first_mount_before_ue_call");
    }
    {
        const auto p = compile("[ParameterManual]\nvariable=$manual\ntype=float\ndefault=0\nmin=0\nmax=2\npublic=true\n"
                               "[SpringSmooth]\nvariable=$smooth\ninput=$manual\ninitial=0\nmin=0\nmax=1\n"
                               "stiffness=120\ndamping=20\n");
        Fixture f(p);
        f.Bind(1);
        const auto& sp = f.store.FindState(p.mod_id)->spring_states.at(0);
        f.store.SetParameterValue(p.mod_id, p.FindVar("$manual"), 1, EventSource::Panel, f.env, f.cmds);
        Check(f.store.AnyActiveSpringOrInteract(), "slider_wakes_sleeping_spring");
        for (int i = 0; i < 600; ++i) f.Frame();
        Check(std::fabs(sp.value - 1) < 1e-4 && !f.store.AnyActiveSpringOrInteract(), "slider_spring_converges");
        f.store.SetParameterValue(p.mod_id, p.FindVar("$manual"), 2, EventSource::Panel, f.env, f.cmds);
        f.store.StepSpringsAndInteracts(0.016, f.env);
        for (int i = 0; i < 600; ++i) f.Frame();
        Check(sp.value == 1 && !f.store.AnyActiveSpringOrInteract(), "spring_sleeps_after_clamp");
    }
    {
        Fixture f(compile("[PhysicsHand]\nppabp=/Game/ABP_A.ABP_A_C\nphase=post\n"));
        f.Bind(1);
        f.rt.VerifyAndHealLatePhysics(f.store, f.env);
        Check(f.backend.anim_inst_names.size() == 1 && f.backend.anim_inst_names.begin()->second == "/Game/ABP_A.ABP_A_C",
              "author_ppabp_initial_mount");
        const auto fresh = compile("[PhysicsHand]\nppabp=/Game/ABP_B.ABP_B_C\nphase=post\n");
        f.store.PublishGeneration({fresh});
        f.rt.ResyncAllComponents(f.store, f.env);
        f.Bind(1);
        Check(f.backend.anim_inst_names.size() == 1 &&
              f.backend.anim_inst_names.begin()->second == fresh.physics_layers[0].ppabp_path,
              "f10_replaces_same_count_ppabp");
        const auto created = f.backend.next_anim_inst;
        f.rt.ResyncAllComponents(f.store, f.env);
        Check(created == f.backend.next_anim_inst, "unchanged_ppabp_no_recreation");
        f.store.SetGlobalPaused(true);
        f.rt.ResyncAllComponents(f.store, f.env);
        f.rt.VerifyAndHealLatePhysics(f.store, f.env);
        Check(f.backend.anim_inst_names.empty() && !f.rt.HasPendingPhysicsRetry(), "pause_before_deferred_rebind");
        f.store.SetGlobalPaused(false);
        f.rt.ResyncAllComponents(f.store, f.env);
        Check(f.backend.anim_inst_names.size() == 1, "resume_restores_single_post_layer");
    }
    {
        Fixture f(compile("[PhysicsFirst]\nppabp=/Game/One.One_C\n[PhysicsSecond]\nppabp=/Game/Two.Two_C\n"));
        f.Bind(1);
        f.rt.VerifyAndHealLatePhysics(f.store, f.env);
        Check(f.backend.anim_inst_names.size() == 1 && f.backend.anim_inst_names.begin()->second == "/Game/Two.Two_C",
              "one_override_slot_last_active_wins");
        f.store.PublishGeneration({compile("[PhysicsFirst]\nppabp=/Game/One.One_C\n[PhysicsSecond]\nppabp=/Game/Two.Two_C\nwhen=false\n")});
        f.rt.ResyncAllComponents(f.store, f.env);
        Check(f.backend.anim_inst_names.size() == 1 && f.backend.anim_inst_names.begin()->second == "/Game/One.One_C",
              "disabled_post_layer_falls_back_to_first");
    }
}

struct DragSpace3dPeState {
    const Ue54ReflectionReader* refl = nullptr;
    double bone_q[4] = {0.0, 0.0, 0.0, 1.0};
    double bone_t[3] = {100.0, 200.0, 300.0};
    double comp_q[4] = {0.0, 0.0, 0.0, 1.0};
    double comp_t[3] = {0.0, 0.0, 0.0};
    // 0 = front camera (looking along -Y: screen X = +world X, screen Y = -world Z)
    // 1 = side camera (looking along -X: screen X = +world Y, screen Y = -world Z)
    int camera_mode = 0;
};

DragSpace3dPeState* g_ds3d_state = nullptr;

void __fastcall DragSpace3dFakeProcessEvent(void* /*obj*/, void* ufunc, void* params) {
    if (!g_ds3d_state || !g_ds3d_state->refl || !ufunc || !params) return;
    const std::string fn = g_ds3d_state->refl->GetObjectName(ufunc);
    const auto plist = g_ds3d_state->refl->EnumerateFunctionParams(ufunc);
    if (EqualsIgnoreCase(fn, "GetSocketTransform")) {
        std::string sock;
        for (const auto& p : plist) {
            if (EqualsIgnoreCase(p.name, "InSocketName")) {
                sock = Ue54ReflectionReader::ReadStringOrNameParam(params, p, *g_ds3d_state->refl);
            }
        }
        const bool is_comp = sock.empty() || EqualsIgnoreCase(sock, "None");
        const double* q = is_comp ? g_ds3d_state->comp_q : g_ds3d_state->bone_q;
        const double* t = is_comp ? g_ds3d_state->comp_t : g_ds3d_state->bone_t;
        const double tr[12] = {q[0], q[1], q[2], q[3], t[0], t[1], t[2], 0.0, 1.0, 1.0, 1.0, 0.0};
        for (const auto& p : plist) {
            if (p.is_return_param && p.element_size >= 96) {
                std::memcpy(static_cast<uint8_t*>(params) + p.offset, tr, sizeof(tr));
            }
        }
    } else if (EqualsIgnoreCase(fn, "ProjectWorldLocationToScreen")) {
        double wl[3]{};
        for (const auto& p : plist) {
            if (EqualsIgnoreCase(p.name, "WorldLocation") && p.element_size >= 24) {
                std::memcpy(wl, static_cast<const uint8_t*>(params) + p.offset, 24);
            }
        }
        double sx = 0.0, sy = 0.0;
        if (g_ds3d_state->camera_mode == 0) {
            // Front camera: +X -> +5 px/cm right, +Z -> -5 px/cm up
            sx = 500.0 + (wl[0] - 100.0) * 5.0;
            sy = 400.0 - (wl[2] - 300.0) * 5.0;
        } else {
            // Side camera: +Y -> +5 px/cm right, +Z -> -5 px/cm up
            sx = 500.0 + (wl[1] - 200.0) * 5.0;
            sy = 400.0 - (wl[2] - 300.0) * 5.0;
        }
        const double sp[2] = {sx, sy};
        for (const auto& p : plist) {
            if (EqualsIgnoreCase(p.name, "ScreenLocation") && p.element_size >= 16) {
                std::memcpy(static_cast<uint8_t*>(params) + p.offset, sp, 16);
            } else if (p.is_return_param) {
                Ue54ReflectionReader::WriteBoolParam(params, p, true);
            }
        }
    }
}

void Test3dDragSpaceBoneOffsetAndCurveAnimSync() {
    // 1) Test bone-local offset rotation + true 3D drag_space=actor (side view -> raw_y != 0!) + drag_space=bone (22-deg tilted dildo!)
    {
        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        prof.ffield_next = 0x18;
        prof.ffield_name = 0x20;
        prof.fprop_element_size = 0x34;
        prof.fprop_flags = 0x38;
        prof.fprop_offset_internal = 0x44;
        prof.skinned_mesh_asset = 0x268;

        FakeUe54Memory mem;
        void* gobj_array = mem.AllocBlob(0x40);
        void* chunk0 = mem.AllocBlob(128 * prof.fuobject_item_size);
        void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
        chunk_table[0] = chunk0;
        FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunk_table);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements - 4, static_cast<int32_t>(prof.gobjects_chunk_size));
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, 0);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements + 4, 1);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements + 8, 1);

        int32_t next_idx = 0;
        auto reg_obj = [&](void* o) {
            const int32_t idx = next_idx++;
            FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
            uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
            FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
            FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
            FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 700 + idx);
            FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, next_idx);
        };

        mem.AllocName("None");
        mem.AllocName("Bone_Dildo_01");
        mem.AllocName("Breast_Soft_R");

        void* cls_cls = mem.MakeObject(prof, nullptr, nullptr, "Class");
        void* cls_sk = mem.MakeObject(prof, cls_cls, nullptr, "SkeletalMeshComponent");
        void* cls_pc = mem.MakeObject(prof, cls_cls, nullptr, "SPPlayerController");
        void* comp = mem.MakeObject(prof, cls_sk, nullptr, "RosyMeshComp");
        void* pc = mem.MakeObject(prof, cls_pc, nullptr, "SPPlayerController_0");
        for (void* o : {cls_cls, cls_sk, cls_pc, comp, pc}) reg_obj(o);

        // SkeletalMeshComponent::GetSocketTransform(InSocketName, TransformSpace) -> FTransform (96B LWC)
        void* p_gst_ret = mem.MakeProp(prof, "ReturnValue", 16, 96, 0x480ULL);
        void* p_gst_sp = mem.MakeProp(prof, "TransformSpace", 8, 1, 0x80ULL, p_gst_ret);
        void* p_gst_nm = mem.MakeProp(prof, "InSocketName", 0, 8, 0x80ULL, p_gst_sp);
        void* fn_gst = mem.MakeFunction(prof, cls_sk, "GetSocketTransform", p_gst_nm, 112);
        FakeUe54Memory::Put<void*>(cls_sk, prof.ustruct_children, fn_gst);

        // PlayerController::ProjectWorldLocationToScreen
        void* p_pw_ret = mem.MakeProp(prof, "ReturnValue", 48, 1, 0x480ULL);
        void* p_pw_scr = mem.MakeProp(prof, "ScreenLocation", 24, 16, 0x180ULL, p_pw_ret);
        void* p_pw_wld = mem.MakeProp(prof, "WorldLocation", 0, 24, 0x80ULL, p_pw_scr);
        void* fn_proj = mem.MakeFunction(prof, cls_pc, "ProjectWorldLocationToScreen", p_pw_wld, 56);
        FakeUe54Memory::Put<void*>(cls_pc, prof.ustruct_children, fn_proj);

        mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 128);

        SpfUe54LiveBridge bridge;
        Ue54SymbolTable syms;
        syms.gnames = &mem.name_pool;
        syms.gobjects = gobj_array;
        syms.process_event = &DragSpace3dFakeProcessEvent;
        bridge.Configure(prof, syms);

        DragSpace3dPeState st_pe;
        st_pe.refl = &bridge.Reflection();
        g_ds3d_state = &st_pe;

        const UeComponentHandle comp_h = reinterpret_cast<UeComponentHandle>(comp);

        // 1a) Bone rotated +90 deg around Z: local offset (0, 10, 0) MUST map to world (-10, 0, 0)!
        constexpr double kHalfSqrt2 = 0.7071067811865475244;
        st_pe.bone_q[0] = 0.0; st_pe.bone_q[1] = 0.0; st_pe.bone_q[2] = kHalfSqrt2; st_pe.bone_q[3] = kHalfSqrt2;
        st_pe.camera_mode = 0;
        BoneScreenProjection proj_rot;
        Check(bridge.ProjectBoneToScreenInSpace(comp_h, "Breast_Soft_R", {0.f, 10.f, 0.f}, "bone", proj_rot) &&
                  proj_rot.valid && proj_rot.has_basis &&
                  std::fabs(proj_rot.world_pos.x - 90.0f) < 1e-3f &&
                  std::fabs(proj_rot.world_pos.y - 200.0f) < 1e-3f &&
                  std::fabs(proj_rot.world_pos.z - 300.0f) < 1e-3f &&
                  std::fabs(proj_rot.screen_x - 450.0f) < 1e-3f,
              "3d_drag_bone_local_offset_rotates_with_bone_quaternion");

        // 1b) Side camera looking along -X: drag_space=actor MUST produce non-zero raw_y (pushing along actor +Y)!
        st_pe.bone_q[0] = 0.0; st_pe.bone_q[1] = 0.0; st_pe.bone_q[2] = 0.0; st_pe.bone_q[3] = 1.0;
        st_pe.comp_q[0] = 0.0; st_pe.comp_q[1] = 0.0; st_pe.comp_q[2] = 0.0; st_pe.comp_q[3] = 1.0;
        st_pe.camera_mode = 1; // Side view: screen X = +world Y (5 px/cm), screen Y = -world Z (5 px/cm)

        IniDocument doc;
        ModProgram prog;
        const std::string ini_txt =
            "[Mod]\nformat=1\nid=Rosy3DTest\nname=Rosy3D\ntype=mod\ncontrols=ini\n"
            "[TargetBody]\nmeshes=/Game/Rosy/SK_Rosy\n"
            "[ParameterAnimDepth]\nvariable=$anim_depth\ntype=float\ndefault=0\nmin=-1\nmax=2\n"
            "[ParameterAnimPlaying]\nvariable=$anim_playing\ntype=float\ndefault=0\nmin=0\nmax=1\n"
            "[ParameterDildoActive]\nvariable=$dildo_active\ntype=bool\ndefault=0\n"
            "[SectionDildo]\nsections=9\nvisible=($dildo_active > 0.5) || ($anim_playing > 0.5)\n"
            "[AnimationDildoAuto]\nlabel=AutoPiston\nmode=morph\nduration=2.0\nloop=true\n"
            "track.0=$anim_depth\ntrack.0.keys=0:0, 0.5:1.0, 1.0:0\n"
            "track.1=$anim_playing\ntrack.1.keys=0:1.0, 1.0:1.0\n"
            "[InteractBreastR]\nbone=Breast_Soft_R\nradius=6\nbutton=left\ndrag_space=actor\nmax_distance=10\npriority=15\n"
            "[InteractDildo]\nbone=Bone_Dildo_01\nradius=6\nbutton=left\ndrag_space=bone\nmax_distance=12\npriority=25\n"
            "enabled=($dildo_active > 0.5) || ($anim_playing > 0.5)\n"
            "[RuleDildoGrab]\non=interact.press(Dildo)\ndo=\n    $dildo_active=1\n    stop DildoAuto\n"
            "[SpringDildoDepth]\nvariable=$depth_out\ninput=max($anim_depth, clamp(interact.Dildo.z / 8.0, 0, 1))\n"
            "stiffness=220\ndamping=16\nmin=0\nmax=1.5\n"
            "[SpringWave1]\nvariable=$wave1\ninput=$depth_out\nstiffness=160\ndamping=12\nmin=0\nmax=1.5\n"
            "[AnimVarDepth]\nproperty=SpfDildoDepth\nvalue=$depth_out\n";
        const bool compiled_ok = ParseIniText(ini_txt, "rosy_3d_test.ini", doc) && CompileModProgramFromIni(doc, "Rosy3DTest", prog);
        Check(compiled_ok, "3d_drag_rosy_test_ini_compiled");
        if (!compiled_ok) { g_ds3d_state = nullptr; return; }

        SpfStateStore store;
        store.PublishGeneration({prog});
        SpfUeRuntime rt;
        rt.SetBackend(&bridge);
        ExprEvalContext env;
        Check(rt.OnComponentMeshBound(comp_h, "/Game/Rosy/SK_Rosy", "SK_Rosy", EntitySource::World, false, false, store, env),
              "3d_drag_rosy_component_bound");

        // Drag Breast_Soft_R in side camera +25px right (= +5cm along actor +Y) and -15px up (= +3cm along actor +Z)!
        MouseInputSnapshot ms;
        ms.x = 500.0; ms.y = 400.0; ms.cursor_visible = true; ms.over_viewport = true; ms.lmb = true;
        env.mouse = &ms;
        std::vector<RuntimeCommand> cmds;
        rt.TickPointerInteracts(ms, true, store, env, cmds);
        ms.x = 525.0; ms.y = 385.0;
        rt.TickPointerInteracts(ms, true, store, env, cmds);
        const auto& bist = store.FindState("Rosy3DTest")->interact_states[0];
        Check(std::fabs(bist.raw_offset.x) < 1e-3f &&
                  std::fabs(bist.raw_offset.y - 5.0f) < 1e-3f &&
                  std::fabs(bist.raw_offset.z - 3.0f) < 1e-3f,
              "3d_drag_actor_side_camera_produces_exact_y_and_z_cm");

        // Release BreastR
        ms.lmb = false;
        rt.TickPointerInteracts(ms, true, store, env, cmds);

        // 1c) Now tilt Bone_Dildo_01 by 22 deg around X (in Y-Z plane of side camera!) and start curve animation!
        const double rad = 22.0 * 3.14159265358979323846 / 180.0;
        st_pe.bone_q[0] = std::sin(rad * 0.5);
        st_pe.bone_q[1] = 0.0;
        st_pe.bone_q[2] = 0.0;
        st_pe.bone_q[3] = std::cos(rad * 0.5);

        cmds.clear();
        Check(store.SetAnimationPlaying("Rosy3DTest", "DildoAuto", true, true, &cmds, EventSource::Keyboard),
              "curve_anim_dildo_auto_started");
        store.StepCurveAnimations(0.5, env, cmds);
        // Step springs so chained SpringDildoDepth -> SpringWave1 wake up!
        for (int f = 0; f < 30; ++f) store.StepSpringsAndInteracts(0.016, env, &cmds);
        SectionAppearanceState app_anim;
        store.EvaluateAppearance("Rosy3DTest", env, app_anim);
        const int wave1_idx = prog.FindVar("$wave1");
        Check(app_anim.section_visible[9] && app_anim.anim_vars["SpfDildoDepth"] > 0.35 &&
                  store.FindState("Rosy3DTest")->effective[static_cast<size_t>(wave1_idx)] > 0.2,
              "curve_anim_shows_dildo_section_and_drives_chained_springs");

        // Now press LMB on Bone_Dildo_01 -> RuleDildoGrab runs `stop DildoAuto` + `$dildo_active=1`,
        // AND dragging along the 22-deg tilted bone +Z axis (world dir (0, -sin22, cos22) -> screen (-5*sin22, -5*cos22))
        // MUST yield pure bone-local +Z = +6cm with near-zero local X and Y!
        cmds.clear();
        ms.x = 500.0; ms.y = 400.0; ms.lmb = true;
        rt.TickPointerInteracts(ms, true, store, env, cmds);
        Check(!store.AnyActiveCurveAnimation(),
              "interact_press_rule_stops_curve_animation_synchronously");

        // Drag 6 cm purely along the tilted bone's local +Z axis:
        // Rotate (0,0,1) by +22 deg around X -> (0, -sin(22), cos(22)); in side camera screen = (+5*wy, -5*wz)
        ms.x = 500.0 + (-std::sin(rad) * 6.0) * 5.0;
        ms.y = 400.0 - (std::cos(rad) * 6.0) * 5.0;
        rt.TickPointerInteracts(ms, true, store, env, cmds);
        const auto& dist = store.FindState("Rosy3DTest")->interact_states[1];
        Check(std::fabs(dist.raw_offset.x) < 1e-3f &&
                  std::fabs(dist.raw_offset.y) < 1e-3f &&
                  std::fabs(dist.raw_offset.z - 6.0f) < 1e-3f,
              "3d_drag_bone_space_tilted_22deg_maps_exact_local_z_axis");

        // Release and verify stopping curve anim when $dildo_active=0 emits SectionsDirty & hides section 9!
        ms.lmb = false;
        rt.TickPointerInteracts(ms, true, store, env, cmds);
        store.SetParameterValue("Rosy3DTest", prog.FindVar("$dildo_active"), 0.0, EventSource::Keyboard, env, cmds);
        store.SetAnimationPlaying("Rosy3DTest", "DildoAuto", true, true, &cmds, EventSource::Keyboard);
        store.StepCurveAnimations(0.5, env, cmds);
        cmds.clear();
        store.SetAnimationPlaying("Rosy3DTest", "DildoAuto", false, true, &cmds, EventSource::Keyboard);
        bool saw_sec_dirty = false;
        for (const auto& c : cmds) {
            if (c.kind == RuntimeCommand::Kind::SectionsDirty) saw_sec_dirty = true;
        }
        SectionAppearanceState app_stopped;
        store.EvaluateAppearance("Rosy3DTest", env, app_stopped);
        Check(saw_sec_dirty && !app_stopped.section_visible[9] && store.AnyActiveSpringOrInteract(),
              "curve_anim_stop_emits_sections_dirty_hides_dildo_and_wakes_rebound_springs");

        g_ds3d_state = nullptr;
    }

    // 2) Full end-to-end verification of examples/Rosy_Interact/mod.ini:
    //    parenthesis-aware vector expressions, 8s loop curve -> 13 chained springs -> 6 morphs -> 39 AnimVars!
    {
        IniDocument rdoc;
        ModProgram rprog;
        const bool r_ok = ParseIniFile("examples/Rosy_Interact/mod.ini", rdoc) &&
                          CompileModProgramFromIni(rdoc, "examples/Rosy_Interact", rprog);
        Check(r_ok && rprog.interacts.size() == 5 && rprog.springs.size() == 13 &&
                  rprog.morph_bindings.size() == 6 && rprog.anim_vars.size() == 39 &&
                  rprog.animations.size() == 1 && rprog.section_rules.size() == 1,
              "rosy_interact_example_compiles_all_zones_springs_morphs_and_animvars");
        if (r_ok) {
            SpfStateStore rstore;
            rstore.PublishGeneration({rprog});
            ExprEvalContext renv;
            renv.target_source = "world";
            std::vector<RuntimeCommand> rcmds;
            // Execute ActionToggleAutoCycle -> enables $pendant_active and starts PendantAuto 8s curve!
            Check(rstore.ExecuteAction(rprog.mod_id, 0, EventSource::Keyboard, renv, rcmds) &&
                      rstore.AnyActiveCurveAnimation(),
                  "rosy_interact_toggle_action_starts_auto_cycle_curve");
            // Advance to peak (~6.0s -> u=0.75 where normalized depth == 1.0!) and step 13 chained springs!
            for (int f = 0; f < 375; ++f) {
                rstore.StepCurveAnimations(0.016, renv, rcmds);
                rstore.StepSpringsAndInteracts(0.016, renv, &rcmds);
            }
            SectionAppearanceState rapp;
            rstore.EvaluateAppearance(rprog.mod_id, renv, rapp);
            Check(rapp.section_visible[2] &&
                      rapp.morph_values["RibbonOpen"] > 0.7 &&
                      rapp.anim_vars["SpfInteractAlpha"] > 0.99 &&
                      rapp.anim_vec_vars["SpfPendantPos"][1] < -2.0f &&
                      rapp.anim_vec_vars["SpfHemWave2LPos"][1] < -0.2f &&
                      rapp.anim_vec_vars["SpfSashPos"][1] > 0.3f,
                  "rosy_interact_curve_drives_pendant_ribbon_sash_and_hem_waves");

            // Cutscene safety: SpfInteractAlpha MUST drop to 0.0 in cutscene!
            ExprEvalContext cut_env = renv;
            cut_env.game_in_cutscene = true;
            SectionAppearanceState capp;
            rstore.EvaluateAppearance(rprog.mod_id, cut_env, capp);
            Check(std::fabs(capp.anim_vars["SpfInteractAlpha"]) < 1e-6 &&
                      std::fabs(capp.anim_vars["SpfSpringAlpha"]) < 1e-6,
                  "rosy_interact_cutscene_zeros_interact_and_spring_alpha");

            // Toggle off -> stops curve anim, hides Pendant section 2, springs rebound to 0 and go idle!
            rcmds.clear();
            rstore.ExecuteAction(rprog.mod_id, 0, EventSource::Keyboard, renv, rcmds);
            for (int f = 0; f < 400; ++f) {
                rstore.StepSpringsAndInteracts(0.016, renv, &rcmds);
            }
            SectionAppearanceState off_app;
            rstore.EvaluateAppearance(rprog.mod_id, renv, off_app);
            Check(!rstore.AnyActiveCurveAnimation() && !off_app.section_visible[2] &&
                      !rstore.AnyActiveSpringOrInteract() &&
                      std::fabs(off_app.morph_values["RibbonOpen"]) < 1e-3,
                  "rosy_interact_stop_hides_pendant_rebounds_all_13_springs_and_sleeps_idle");
        }
    }
}

void TestUnifiedKawaiiPhysicsAndPpabpGuard() {
    // 1) [Physics*] defaults allow_when_disabled=true; [PhysicsProfile*] parses wind_scale/enable_wind/teleport_distance;
    //    [Rule*] parses tag= wildcards for KawaiiPhysicsTag targeting!
    const std::string ini = R"(
[Mod]
format=1
id=UnifiedKawaiiMod
name=Unified Kawaii Test
controls=ini

[TargetMesh]
meshes=/Game/ArtRes/CharRes/Hero/Rosy/SK_Rosy_Hair

[ParameterSkirtWind]
variable=$skirt_wind
type=float
default=2.5
min=0.0
max=10.0
public=true

[ParameterSkirtState]
variable=$group_skirt
type=int
default=0
min=0
max=1

[PhysicsUnifiedPP]
ppabp=/Game/ModContent/UnifiedKawaiiMod/Anim/ABP_UnifiedKawaiiMod_PP.ABP_UnifiedKawaiiMod_PP_C
phase=post

[PhysicsProfileSkirt]
backend=kawaii
damping=0.14
stiffness=0.18
world_damping=0.65
preview_world_damping=0.35
limit_angle=28.0
wind_scale=$skirt_wind
enable_wind=1
teleport_distance=420.0

[PhysicsProfileSkirtGated]
backend=kawaii
damping=0.14
stiffness=0.18
alpha=((($group_skirt == 0) != 0) * (1.0))

[RuleSkirtTag]
scope=mod
target=game.character.bones
tag=Spf.Skirt*
do=simulate Skirt

[RuleSkirtGatedTag]
scope=mod
target=game.character.bones
tag=Spf.Gated*
do=simulate SkirtGated
)";

    SpfStateStore store;
    IniDocument doc;
    ModProgram prog;
    Check(ParseIniText(ini, "test", doc) && CompileModProgramFromIni(doc, "", prog), "unified_kawaii_ini_compiles");
    Check(prog.physics_layers.size() == 1 && !prog.physics_layers[0].allow_when_disabled,
          "physics_layer_defaults_allow_when_disabled_false_respecting_game");
    Check(prog.physics_profiles.size() == 2 && !prog.physics_profiles[0].override_alpha &&
              !prog.physics_profiles[0].has_alpha_expr && prog.physics_profiles[1].has_alpha_expr,
          "physics_profile_tracks_has_alpha_and_defaults_override_alpha_false");
    Check(prog.rules.size() == 2 && prog.rules[0].kawaii_tag_patterns.size() == 1 &&
              prog.rules[0].kawaii_tag_patterns[0] == "Spf.Skirt*",
          "rule_parses_kawaii_tag_pattern");
    store.PublishGeneration({prog});

    ExprEvalContext env;
    const auto active = store.EvaluateActiveNativePhysicsRules(env, "UnifiedKawaiiMod");
    // Note: rules are sorted by (priority desc, mod_id asc, rule_id asc) -> RuleSkirtGatedTag < RuleSkirtTag
    const ResolvedNativePhysicsRule* r_skirt = nullptr;
    const ResolvedNativePhysicsRule* r_gated = nullptr;
    for (const auto& r : active) {
        if (r.profile_id == "Skirt") r_skirt = &r;
        if (r.profile_id == "SkirtGated") r_gated = &r;
    }
    Check(r_skirt != nullptr && r_gated != nullptr &&
              !r_skirt->allow_when_disabled && !r_skirt->override_alpha && !r_skirt->has_alpha &&
              r_skirt->has_wind_scale && std::fabs(r_skirt->wind_scale - 2.5) < 1e-4 &&
              r_skirt->has_enable_wind && r_skirt->enable_wind &&
              r_skirt->has_teleport_distance && std::fabs(r_skirt->teleport_distance - 420.0) < 1e-4 &&
              r_gated->has_alpha && std::fabs(r_gated->alpha - 1.0) < 1e-4,
          "physics_profile_evaluates_has_alpha_wind_teleport_and_game_respecting_defaults");

    // Verify when-gated alpha expression actively evaluates to 0.0 (rule stays active!) when outfit part is hidden
    std::vector<RuntimeCommand> cmds;
    Check(store.SetParameterValue("UnifiedKawaiiMod", 1, 1.0, EventSource::Keyboard, env, cmds),
          "set_group_skirt_hidden_succeeds");
    const auto active_hidden = store.EvaluateActiveNativePhysicsRules(env, "UnifiedKawaiiMod");
    const ResolvedNativePhysicsRule* r_gated_hidden = nullptr;
    for (const auto& r : active_hidden) {
        if (r.profile_id == "SkirtGated") r_gated_hidden = &r;
    }
    Check(r_gated_hidden != nullptr && r_gated_hidden->has_alpha && std::fabs(r_gated_hidden->alpha - 0.0) < 1e-6,
          "when_gated_kawaii_alpha_actively_drives_zero_when_hidden");

    // 2) Mock backend: verify (a) non-body mesh SK_Rosy_Hair is NOT rejected for mod/tag rule,
    //    (b) default allow_when_disabled=false mounts author PPABP + triggers ResetAuthorDynamics WITHOUT
    //    forcibly calling SetDisablePostProcessBlueprint(false), (c) when game wipes OverridePostProcessAnimBP,
    //    NeedsLatePhysicsResync re-mounts and resets dynamics cleanly!
    class KawaiiGuardMockBackend : public IUeEngineBackend {
    public:
        int mount_calls = 0;
        int reset_calls = 0;
        int disable_false_calls = 0;
        bool ppabp_active = false;
        UeAnimInstanceHandle mounted_cls = 0;
        UeNativePhysicsSettings last_settings{};
        int tag_override_calls = 0;

        void SetMaterialSectionVisible(UeComponentHandle, int, int, bool) override {}
        void SetMorphTargetWeight(UeComponentHandle, const std::string&, float) override {}
        void SetMaterialScalarParam(UeComponentHandle, int, const std::string&, float) override {}
        UeComponentHandle SpawnAndAttachMesh(
            UeComponentHandle, const std::string&, const std::string&, bool,
            const std::array<float, 9>&, const std::string&, const std::string&) override { return 0; }
        void SetAttachmentVisible(UeComponentHandle, bool) override {}
        void DestroyAttachment(UeComponentHandle) override {}
        void PlayAnimationAsset(UeComponentHandle, const std::string&, AnimPlayMode, bool, float) override {}
        void StopAnimationAsset(UeComponentHandle, const std::string&) override {}

        UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle, const std::string&) override {
            ++mount_calls;
            mounted_cls = 0x55550001ULL;
            ppabp_active = true;
            return mounted_cls;
        }
        void DestroySecondaryAnimInstance(UeComponentHandle, UeAnimInstanceHandle) override {
            ppabp_active = false;
            mounted_cls = 0;
        }
        void ResetSecondaryDynamics(UeAnimInstanceHandle) override { ++reset_calls; }
        void ResetAuthorDynamics(UeComponentHandle, UeAnimInstanceHandle) override { ++reset_calls; }
        void SetDisablePostProcessBlueprint(UeComponentHandle, bool disable) override {
            if (!disable) ++disable_false_calls;
        }
        void* GetPostProcessAnimInstancePtr(UeComponentHandle) const override {
            return ppabp_active ? reinterpret_cast<void*>(0x66660001ULL) : nullptr;
        }
        bool HasLivePostProcessAnimInstance(UeComponentHandle) const override { return ppabp_active; }
        bool HasAnyNativePhysicsNodes(UeComponentHandle) const override { return ppabp_active; }
        bool IsAuthorPpabpActiveOnComponent(UeComponentHandle, UeAnimInstanceHandle expected_cls) const override {
            return ppabp_active && mounted_cls == expected_cls;
        }
        std::vector<UeNativePhysicsNodeHandle> FindExistingNativePhysicsNodesByTag(
            UeComponentHandle, const std::vector<std::string>& tags) override {
            if (ppabp_active && !tags.empty() && tags[0] == "Spf.Skirt*") {
                return {0x77770001ULL};
            }
            return {};
        }
        void OverrideNativePhysicsSettings(
            UeComponentHandle, UeNativePhysicsNodeHandle, const UeNativePhysicsSettings& s) override {
            last_settings = s;
            ++tag_override_calls;
        }
    };

    KawaiiGuardMockBackend mock;
    SpfUeRuntime rt;
    rt.SetBackend(&mock);
    const UeComponentHandle comp = 0x99990001ULL;
    rt.OnComponentMeshBound(
        comp, "/Game/ArtRes/CharRes/Hero/Rosy/SK_Rosy_Hair", "SK_Rosy_Hair",
        EntitySource::Ui, false, false, store, env, false, 1000u);
    // Clean tick mounts deferred author PPABP + resets dynamics + applies tag physics WITHOUT forcing game disable flag!
    rt.VerifyAndHealLatePhysics(store, env);
    Check(mock.mount_calls == 1 && mock.reset_calls == 1 && mock.disable_false_calls == 0 &&
              !rt.ShouldKeepPostProcessAnimEnabled(comp),
          "author_ppabp_mounts_and_respects_game_disable_flag_by_default");
    Check(mock.tag_override_calls >= 1 && !mock.last_settings.override_alpha && !mock.last_settings.has_alpha &&
              std::fabs(mock.last_settings.world_damping - 0.35f) < 1e-4f &&
              mock.last_settings.has_wind_scale && std::fabs(mock.last_settings.wind_scale - 2.5f) < 1e-4f &&
              mock.last_settings.has_enable_wind && mock.last_settings.enable_wind,
          "kawaii_tag_rule_overrides_hair_mesh_with_preview_damping_and_wind");

    // Simulate scene transition wiping OverridePostProcessAnimBP -> OnPostProcessAnimChanged + heal re-mounts & resets dynamics!
    mock.ppabp_active = false;
    rt.OnPostProcessAnimChanged(comp, store, env);
    rt.VerifyAndHealLatePhysics(store, env);
    Check(mock.mount_calls == 2 && mock.reset_calls == 2 && mock.ppabp_active,
          "wiped_author_ppabp_is_automatically_remounted_with_reset_dynamics");
}

void TestPhase0HardeningAndMorphTargetSkinCache() {
    // ------------------------------------------------------------------------
    // 1) UE 5.4 GC flags (Garbage=1<<21, Unreachable=1<<28, PendingConstruction=1<<31,
    //    RF_BeginDestroyed=0x8000, RF_FinishDestroyed=0x10000, RF_MirroredGarbage=0x40000000)
    //    + legacy INI garbage_flags_mask auto-upgrade + zero-serial ABA class/name defense!
    // ------------------------------------------------------------------------
    {
        const std::filesystem::path tmp_ini = std::filesystem::temp_directory_path() / "spf_phase0_offsets_upgrade.ini";
        {
            std::ofstream ofs(tmp_ini, std::ios::binary);
            ofs << "[Offsets]\ngarbage_flags_mask=0x20000000\n";
        }
        Ue54OffsetsProfile upgraded = Ue54OffsetsProfile::Defaults();
        Check(LoadUe54OffsetsProfile(tmp_ini.u8string(), upgraded) &&
                  (upgraded.garbage_flags_mask & 0x00200000u) != 0 &&
                  (upgraded.garbage_flags_mask & 0x10000000u) != 0 &&
                  (upgraded.garbage_flags_mask & 0x80000000u) != 0,
              "phase0_legacy_garbage_mask_ini_auto_upgrades_to_ue54_bits");
        std::error_code ec;
        std::filesystem::remove(tmp_ini, ec);

        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        FakeUe54Memory mem;
        void* gobj_array = mem.AllocBlob(0x40);
        void* chunk0 = mem.AllocBlob(32 * prof.fuobject_item_size);
        void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
        chunk_table[0] = chunk0;
        FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunk_table);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, 8);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_chunks, 1);

        auto put_item = [&](int32_t idx, void* obj, uint32_t iflags, int32_t serial) {
            if (obj) FakeUe54Memory::Put<int32_t>(obj, prof.uobj_internal_index, idx);
            uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
            FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, obj);
            FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, iflags);
            FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, serial);
        };

        void* cls_a = mem.MakeObject(prof, nullptr, nullptr, "ClassA");
        void* cls_b = mem.MakeObject(prof, nullptr, nullptr, "ClassB");
        void* obj_live = mem.MakeObject(prof, cls_a, nullptr, "ObjLive");
        void* obj_garb = mem.MakeObject(prof, cls_a, nullptr, "ObjGarbage");
        void* obj_unreach = mem.MakeObject(prof, cls_a, nullptr, "ObjUnreach");
        void* obj_pend = mem.MakeObject(prof, cls_a, nullptr, "ObjPendingCtor");
        void* obj_dead_rf = mem.MakeObject(prof, cls_a, nullptr, "ObjBeginDestroyed");
        void* obj_aba = mem.MakeObject(prof, cls_a, nullptr, "ObjAbaOriginal");
        FakeUe54Memory::Put<uint32_t>(obj_dead_rf, prof.uobj_flags, 0x00008000u); // RF_BeginDestroyed

        put_item(0, cls_a, 0u, 1);
        put_item(1, cls_b, 0u, 2);
        put_item(2, obj_live, 0u, 10);
        put_item(3, obj_garb, 0x00200000u, 11);       // EInternalObjectFlags::Garbage (UE 5.4!)
        put_item(4, obj_unreach, 0x10000000u, 12);    // EInternalObjectFlags::Unreachable
        put_item(5, obj_pend, 0x80000000u, 13);       // EInternalObjectFlags::PendingConstruction
        put_item(6, obj_dead_rf, 0u, 14);             // RF_BeginDestroyed on UObjectBase::ObjectFlags
        put_item(7, obj_aba, 0u, 0);                  // Serial == 0 (never had weak ptr allocated by UE!)

        Ue54ReflectionReader refl;
        Ue54SymbolTable syms;
        syms.gnames = &mem.name_pool;
        syms.gobjects = gobj_array;
        refl.Configure(prof, syms);

        Check(refl.IsObjectAlive(obj_live), "phase0_gc_live_object_passes");
        Check(!refl.IsObjectAlive(obj_garb), "phase0_gc_ue54_garbage_bit21_rejected");
        Check(!refl.IsObjectAlive(obj_unreach), "phase0_gc_unreachable_bit28_rejected");
        Check(!refl.IsObjectAlive(obj_pend), "phase0_gc_pending_construction_bit31_rejected");
        Check(!refl.IsObjectAlive(obj_dead_rf), "phase0_gc_rf_begin_destroyed_rejected");

        // Zero-serial ABA defense: recycle exact same address + slot with a different class -> ResolveWeak MUST reject!
        const UeWeakObjectHandle aba_weak = refl.MakeWeak(obj_aba);
        Check(refl.ResolveWeak(aba_weak) == obj_aba, "phase0_zero_serial_weak_resolves_before_recycle");
        FakeUe54Memory::Put<void*>(obj_aba, prof.uobj_class, cls_b);
        Check(refl.ResolveWeak(aba_weak) == nullptr, "phase0_zero_serial_aba_class_mismatch_rejected");
        FakeUe54Memory::Put<void*>(obj_aba, prof.uobj_class, cls_a);
        FakeUe54Memory::Put<UeFName>(obj_aba, prof.uobj_name, mem.AllocName("ObjAbaRecycled"));
        Check(refl.ResolveWeak(aba_weak) == nullptr, "phase0_zero_serial_aba_name_mismatch_rejected");

        // UE 5.4 FName::SplitNameWithCheck semantics: base-10 non-leading-zero "bone_10" -> number=11,
        // while leading-zero "bone_010" is NOT split (never aliases "bone_10"!).
        const UeFName fn_bone_base = mem.AllocName("bone");
        const UeFName fn_bone_10 = refl.MakeFName("bone_10");
        const UeFName fn_bone_010 = refl.MakeFName("bone_010");
        Check(fn_bone_10.comparison_index == fn_bone_base.comparison_index && fn_bone_10.number == 11 &&
                  fn_bone_010.IsNone(),
              "phase0_make_fname_leading_zero_parses_base10_not_octal");
    }

    // ------------------------------------------------------------------------
    // 2) OwnedUeFString("") invariant + FBoolProperty bitfield preservation + BflSpfApi StructProperty safety
    // ------------------------------------------------------------------------
    {
        OwnedUeFString empty_s("");
        Check(empty_s.View().data == nullptr && empty_s.View().num == 0 && empty_s.View().max == 0,
              "phase0_owned_fstring_empty_uses_ue_null_invariant");
        OwnedUeFString non_empty("SPF");
        Check(non_empty.View().data != nullptr && non_empty.View().num == 4 && non_empty.View().max == 4 &&
                  non_empty.View().data[3] == L'\0' && non_empty.View().ToUtf8() == "SPF",
              "phase0_owned_fstring_nonempty_null_terminated");

        // Packed FBoolProperty bitfield write must preserve all 7 sibling bits!
        ReflectedParamInfo bf{};
        bf.offset = 4;
        bf.element_size = 1;
        bf.is_bool = true;
        bf.kind = ReflectedParamKind::Bool;
        bf.bool_byte_offset = 1;
        bf.bool_byte_mask = 0x08u;
        bf.bool_field_mask = 0x08u;
        uint8_t buf[8]{};
        buf[5] = 0xA5u; // bit 3 is 0, sibling bits 0,2,5,7 are 1
        Check(!Ue54ReflectionReader::ReadBoolParam(buf, bf), "phase0_bitfield_read_false");
        Ue54ReflectionReader::WriteBoolParam(buf, bf, true);
        Check(buf[5] == 0xADu && Ue54ReflectionReader::ReadBoolParam(buf, bf),
              "phase0_bitfield_write_true_preserves_siblings");
        Ue54ReflectionReader::WriteBoolParam(buf, bf, false);
        Check(buf[5] == 0xA5u && !Ue54ReflectionReader::ReadBoolParam(buf, bf),
              "phase0_bitfield_write_false_preserves_siblings");

        // ReadStringOrNameParam must refuse StructProperty (e.g. FVector whose raw float bytes look like garbage pointers!)
        ReflectedParamInfo vec_p{};
        vec_p.offset = 0;
        vec_p.element_size = 24;
        vec_p.kind = ReflectedParamKind::Struct;
        struct FakeVec { double x, y, z; } fv{1.25, 2.5, 3.75};
        Ue54ReflectionReader dummy_refl;
        Check(Ue54ReflectionReader::ReadStringOrNameParam(&fv, vec_p, dummy_refl).empty(),
              "phase0_read_string_rejects_struct_property_no_bad_deref");
    }

    // ------------------------------------------------------------------------
    // 3) SpfUiOrchestrator::OnMapTransition + IsWidgetAlive self-heal & ImGui unlock
    //    + SpfInputRouter::OnKeyEvent full VM rule (if/else + transition)
    //    + IoStore 64-bit integer overflow & INT32_MIN rejection
    // ------------------------------------------------------------------------
    {
        struct KillableUmgBackend final : IUeUmgBackend {
            UeWidgetHandle next_h = 0x7001;
            std::unordered_set<UeWidgetHandle> alive;
            bool allow_create = true;
            UeWidgetHandle CreateUserWidget(const std::string&) override {
                if (!allow_create) return 0;
                const UeWidgetHandle h = next_h++;
                alive.insert(h);
                return h;
            }
            bool IsWidgetAlive(UeWidgetHandle w) const override { return alive.count(w) != 0; }
            void DestroyUserWidget(UeWidgetHandle w) override { alive.erase(w); }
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

        IniDocument sh_doc;
        ModProgram sh_prog;
        Check(ParseIniFile("examples\\SPF_Shell_ModHub\\mod.ini", sh_doc) &&
                  CompileModProgramFromIni(sh_doc, "examples\\SPF_Shell_ModHub", sh_prog),
              "phase0_shell_mod_loaded");
        SpfStateStore st;
        st.PublishGeneration({sh_prog});
        KillableUmgBackend umg;
        SpfUiOrchestrator orch;
        orch.SetUmgBackend(&umg);
        GlobalConfig cfg = GlobalConfig::Defaults();
        cfg.ui_frontend = "auto";
        ExprEvalContext env;
        orch.OnGenerationPublished(st, cfg, {}, env);
        Check(orch.IsUsingNativeUmgShell(), "phase0_umg_shell_initially_alive");

        // Simulate UE LoadMap destroying the shell UUserWidget!
        umg.alive.clear();
        Check(!orch.IsUsingNativeUmgShell(), "phase0_umg_dead_shell_unlocks_imgui_fallback");
        orch.OnMapTransition(st, cfg, {}, env);
        Check(orch.IsUsingNativeUmgShell(), "phase0_umg_map_transition_heals_and_recreates_shell");

        // If map transition happens while creation fails, ImGui fallback remains cleanly unlocked!
        umg.alive.clear();
        umg.allow_create = false;
        orch.OnMapTransition(st, cfg, {}, env);
        Check(!orch.IsUsingNativeUmgShell(), "phase0_umg_failed_recreate_keeps_imgui_fallback_open");

        // Full VM execution inside SpfInputRouter::OnKeyEvent on=key.press rule!
        IniDocument rdoc;
        ModProgram rprog;
        const char* rini =
            "[Mod]\nformat=1\nid=VmRuleKey\nname=VmRuleKey\ntype=logic\n"
            "[ParameterFlag]\nvariable=$flag\ntype=bool\ndefault=false\n"
            "[TransitionFade]\nseconds=0.4\n"
            "[RuleToggleF6]\non=key.press(F6)\ndo=\n"
            "    if $flag == 0\n"
            "        $flag = 1\n"
            "        transition Fade\n"
            "    else\n"
            "        $flag = 0\n"
            "    endif\n";
        Check(ParseIniText(rini, "rulekey.ini", rdoc) && CompileModProgramFromIni(rdoc, ".", rprog),
              "phase0_compile_vm_key_rule");
        SpfStateStore rst;
        rst.PublishGeneration({rprog});
        SpfInputRouter router;
        router.SetGlobalConfig(cfg);
        router.SetWindowFocused(true);
        const auto kr1 = router.OnKeyEvent(VK_F6, true, kModNone, rst, env);
        bool saw_trans = false;
        for (const auto& c : kr1.commands) {
            if (c.kind == RuntimeCommand::Kind::RunTransition) saw_trans = true;
        }
        const int fidx = rprog.FindVar("$flag");
        Check(kr1.consumed && saw_trans && fidx >= 0 &&
                  std::fabs(rst.FindState("VmRuleKey")->effective[static_cast<size_t>(fidx)] - 1.0) < 1e-6,
              "phase0_on_key_event_executes_full_vm_if_else_and_transition");
        router.OnKeyEvent(VK_F6, false, kModNone, rst, env);
        const auto kr2 = router.OnKeyEvent(VK_F6, true, kModNone, rst, env);
        Check(kr2.consumed && std::fabs(rst.FindState("VmRuleKey")->effective[static_cast<size_t>(fidx)]) < 1e-6,
              "phase0_on_key_event_else_branch_toggles_back");

        // Malformed .utoc with 0xFFFFFFFF entry_cnt (64-bit integer overflow guard!) -> safely returns false!
        const std::filesystem::path bad_utoc = std::filesystem::temp_directory_path() / "spf_phase0_overflow.utoc";
        {
            std::vector<uint8_t> toc(144, 0);
            static constexpr char kMagic[16] = {'-', '=', '=', '-', '-', '=', '=', '-', '-', '=', '=', '-', '-', '=', '=', '-'};
            std::memcpy(toc.data(), kMagic, 16);
            toc[16] = 7;
            auto put32 = [&](size_t off, uint32_t v) { std::memcpy(toc.data() + off, &v, 4); };
            put32(20, 144);
            put32(24, 0x3FFFFFFFu); // entry_cnt * 12 would overflow 32-bit!
            put32(28, 1);
            put32(32, 12);
            put32(48, 32);
            toc[80] = 0x01;
            std::ofstream ofs(bad_utoc, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(toc.data()), static_cast<std::streamsize>(toc.size()));
        }
        DiscoveredPakArchiveInfo bad_info;
        Check(!InspectIoStoreUtocArchive(bad_utoc.u8string(), "", "bad", bad_info),
              "phase0_iostore_rejects_malformed_overflow_utoc");
        std::error_code ec_rm;
        std::filesystem::remove(bad_utoc, ec_rm);
    }

    // ------------------------------------------------------------------------
    // 4) Zero-Dedicated-Material MorphTarget GPU SkinCache + UMaterial::bUsedWithMorphTargets unlock & restore!
    // ------------------------------------------------------------------------
    {
        struct MorphCompatPeState {
            const Ue54ReflectionReader* refl = nullptr;
            void* slot0_mat = nullptr;
            int get_num_mats_calls = 0;
            int set_morph_calls = 0;
            std::string last_morph_name;
            float last_morph_weight = 0.0f;
        };
        static MorphCompatPeState* g_mc_st = nullptr;
        auto mc_pe = +[](void* /*uobj*/, void* ufunc, void* params) {
            if (!g_mc_st || !g_mc_st->refl || !ufunc || !params) return;
            const std::string fn = g_mc_st->refl->GetObjectName(ufunc);
            const auto ps = g_mc_st->refl->EnumerateFunctionParams(ufunc);
            if (EqualsIgnoreCase(fn, "GetNumMaterials")) {
                ++g_mc_st->get_num_mats_calls;
                for (const auto& p : ps) {
                    if (p.is_return_param) Ue54ReflectionReader::WriteIntParam(params, p, 1);
                }
            } else if (EqualsIgnoreCase(fn, "GetMaterial")) {
                for (const auto& p : ps) {
                    if (p.is_return_param) Ue54ReflectionReader::WritePtrParam(params, p, g_mc_st->slot0_mat);
                }
            } else if (EqualsIgnoreCase(fn, "SetMorphTarget")) {
                ++g_mc_st->set_morph_calls;
                for (const auto& p : ps) {
                    if (EqualsIgnoreCase(p.name, "MorphTargetName")) {
                        g_mc_st->last_morph_name = Ue54ReflectionReader::ReadStringOrNameParam(params, p, *g_mc_st->refl);
                    } else if (EqualsIgnoreCase(p.name, "Value")) {
                        g_mc_st->last_morph_weight = static_cast<float>(Ue54ReflectionReader::ReadFloatOrDoubleParam(params, p));
                    }
                }
            }
        };

        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        prof.ffield_next = 0x18;
        prof.ffield_name = 0x20;
        prof.fprop_element_size = 0x34;
        prof.fprop_flags = 0x38;
        prof.fprop_offset_internal = 0x44;
        prof.skinned_mesh_asset = 0x268;

        FakeUe54Memory mem;
        void* gobj_array = mem.AllocBlob(0x40);
        void* chunk0 = mem.AllocBlob(64 * prof.fuobject_item_size);
        void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
        chunk_table[0] = chunk0;
        FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunk_table);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_chunks, 1);
        int32_t next_idx = 0;
        auto reg_obj = [&](void* o) {
            const int32_t idx = next_idx++;
            FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
            uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
            FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
            FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
            FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 700 + idx);
            FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, next_idx);
        };

        mem.AllocName("Bust_Expand");
        const uint32_t payload_off = prof.fprop_offset_internal + 0x2Cu;

        // Build FSkeletalMeshLODInfo struct with SkinCacheUsage (1-byte enum at +0x10 inside 0x40-byte struct)
        void* st_lod_info = mem.MakeObject(prof, nullptr, nullptr, "SkeletalMeshLODInfo");
        void* prop_lod_scu = mem.MakeProp(prof, "SkinCacheUsage", 0x10, 1, 0, nullptr, "EnumProperty");
        FakeUe54Memory::Put<void*>(st_lod_info, prof.ustruct_child_properties, prop_lod_scu);

        // Build USkeletalMesh class with LODInfo: TArray<FSkeletalMeshLODInfo> at +0x80
        void* cls_skel_mesh = mem.MakeObject(prof, nullptr, nullptr, "SkeletalMesh");
        void* prop_lod_inner = mem.MakeProp(prof, "LODInfo_Inner", 0, 0x40, 0, nullptr, "StructProperty");
        FakeUe54Memory::Put<void*>(prop_lod_inner, payload_off, st_lod_info);
        void* prop_lod_arr = mem.MakeProp(prof, "LODInfo", 0x80, 16, 0, nullptr, "ArrayProperty");
        FakeUe54Memory::Put<uint32_t>(prop_lod_arr, payload_off + 0u, 0u); // UE 5.4 EArrayPropertyFlags::None
        FakeUe54Memory::Put<void*>(prop_lod_arr, payload_off + 8u, prop_lod_inner); // UE 5.4 FArrayProperty::Inner
        FakeUe54Memory::Put<void*>(cls_skel_mesh, prof.ustruct_child_properties, prop_lod_arr);

        // Build UMaterial class with packed bitfield bUsedWithMorphTargets at +0x90 (byte_off=0, mask=0x08)
        void* cls_mat = mem.MakeObject(prof, nullptr, nullptr, "Material");
        void* prop_mt = mem.MakeProp(prof, "bUsedWithMorphTargets", 0x90, 1, 0, nullptr, "BoolProperty");
        FakeUe54Memory::Put<uint8_t>(prop_mt, payload_off + 0u, 1u);    // FieldSize
        FakeUe54Memory::Put<uint8_t>(prop_mt, payload_off + 1u, 0u);    // ByteOffset
        FakeUe54Memory::Put<uint8_t>(prop_mt, payload_off + 2u, 0x08u); // ByteMask
        FakeUe54Memory::Put<uint8_t>(prop_mt, payload_off + 3u, 0x08u); // FieldMask
        FakeUe54Memory::Put<void*>(cls_mat, prof.ustruct_child_properties, prop_mt);

        // Build Silver Palace FMaterialInstanceBasePropertyOverrides struct (bOverride_UsageFlags +0x04, UsageFlags +0x08)
        void* st_bpo = mem.MakeObject(prof, nullptr, nullptr, "MaterialInstanceBasePropertyOverrides");
        void* prop_uf = mem.MakeProp(prof, "UsageFlags", 0x08, 4, 0, nullptr, "UInt32Property");
        void* prop_ov_uf = mem.MakeProp(prof, "bOverride_UsageFlags", 0x04, 4, 0, prop_uf, "UInt32Property");
        FakeUe54Memory::Put<void*>(st_bpo, prof.ustruct_child_properties, prop_ov_uf);

        // Build UMaterialInstanceConstant class with Parent pointer at +0x60 & BasePropertyOverrides at +0x80
        void* cls_mic = mem.MakeObject(prof, nullptr, nullptr, "MaterialInstanceConstant");
        void* prop_bpo = mem.MakeProp(prof, "BasePropertyOverrides", 0x80, 0x10, 0, nullptr, "StructProperty");
        FakeUe54Memory::Put<void*>(prop_bpo, payload_off, st_bpo);
        void* prop_parent = mem.MakeProp(prof, "Parent", 0x60, 8, 0, prop_bpo, "ObjectProperty");
        FakeUe54Memory::Put<void*>(cls_mic, prof.ustruct_child_properties, prop_parent);

        // Build USkeletalMeshComponent class with SkinCacheUsage TArray<uint8> at +0x280 + GetNumMaterials/GetMaterial/SetMorphTarget
        void* cls_comp = mem.MakeObject(prof, nullptr, nullptr, "SkeletalMeshComponent");
        void* prop_comp_scu = mem.MakeProp(prof, "SkinCacheUsage", 0x280, 16, 0, nullptr, "ArrayProperty");
        FakeUe54Memory::Put<void*>(cls_comp, prof.ustruct_child_properties, prop_comp_scu);

        void* p_gnm_ret = mem.MakeProp(prof, "ReturnValue", 0, 4, 0x480ULL, nullptr, "IntProperty");
        void* fn_gnm = mem.MakeFunction(prof, cls_comp, "GetNumMaterials", p_gnm_ret, 4);
        void* p_gm_ret = mem.MakeProp(prof, "ReturnValue", 8, 8, 0x480ULL, nullptr, "ObjectProperty");
        void* p_gm_idx = mem.MakeProp(prof, "ElementIndex", 0, 4, 0x80ULL, p_gm_ret, "IntProperty");
        void* fn_gm = mem.MakeFunction(prof, cls_comp, "GetMaterial", p_gm_idx, 16, fn_gnm);
        void* p_mp_val = mem.MakeProp(prof, "Value", 8, 4, 0x80ULL, nullptr, "FloatProperty");
        void* p_mp_nm = mem.MakeProp(prof, "MorphTargetName", 0, 8, 0x80ULL, p_mp_val, "NameProperty");
        void* fn_morph = mem.MakeFunction(prof, cls_comp, "SetMorphTarget", p_mp_nm, 16, fn_gm);
        FakeUe54Memory::Put<void*>(cls_comp, prof.ustruct_children, fn_morph);

        // Instantiate Silver Palace vanilla M_Skin (bUsedWithMorphTargets=0, sibling bits=0xD5) -> MIT_Skin -> MI_Rosy_Skin
        // Both MIT_Skin and MI_Rosy_Skin carry Silver Palace's BasePropertyOverrides.UsageFlags=0x01000001 (bit 5 = 0).
        void* base_m_skin = mem.MakeObject(prof, cls_mat, nullptr, "M_Skin", 0x100);
        FakeUe54Memory::Put<uint8_t>(base_m_skin, 0x90, 0xD5u); // bit 3 = 0, sibling usage bits intact
        void* mit_skin = mem.MakeObject(prof, cls_mic, nullptr, "MIT_Skin", 0x100);
        FakeUe54Memory::Put<void*>(mit_skin, 0x60, base_m_skin);
        FakeUe54Memory::Put<uint32_t>(mit_skin, 0x80 + 0x04, 0u);
        FakeUe54Memory::Put<uint32_t>(mit_skin, 0x80 + 0x08, 0x01000001u);
        void* mi_rosy_skin = mem.MakeObject(prof, cls_mic, nullptr, "MI_Rosy_Skin", 0x100);
        FakeUe54Memory::Put<void*>(mi_rosy_skin, 0x60, mit_skin);
        FakeUe54Memory::Put<uint32_t>(mi_rosy_skin, 0x80 + 0x04, 0u);
        FakeUe54Memory::Put<uint32_t>(mi_rosy_skin, 0x80 + 0x08, 0x01000001u);

        // Instantiate USkeletalMesh with 2 LODInfo entries (both Auto=0)
        void* lod_arr_mem = mem.AllocBlob(2 * 0x40);
        FakeUe54Memory::Put<uint8_t>(lod_arr_mem, 0x00 + 0x10, 0u); // LOD0 = ESkinCacheUsage::Auto
        FakeUe54Memory::Put<uint8_t>(lod_arr_mem, 0x40 + 0x10, 0u); // LOD1 = ESkinCacheUsage::Auto
        void* sk_rosy = mem.MakeObject(prof, cls_skel_mesh, nullptr, "SK_RosyDefault_C_Body01", 0x100);
        UeTArray<uint8_t> lod_tarr{static_cast<uint8_t*>(lod_arr_mem), 2, 2};
        FakeUe54Memory::Put<UeTArray<uint8_t>>(sk_rosy, 0x80, lod_tarr);

        // Instantiate USkeletalMeshComponent with component SkinCacheUsage[0] = Disabled (255)
        uint8_t* comp_scu_mem = static_cast<uint8_t*>(mem.AllocBlob(16));
        comp_scu_mem[0] = 255u; // ESkinCacheUsage::Disabled
        void* comp = mem.MakeObject(prof, cls_comp, nullptr, "RosyBodyComp", 0x300);
        FakeUe54Memory::Put<void*>(comp, prof.skinned_mesh_asset, sk_rosy);
        UeTArray<uint8_t> comp_scu_tarr{comp_scu_mem, 1, 1};
        FakeUe54Memory::Put<UeTArray<uint8_t>>(comp, 0x280, comp_scu_tarr);

        for (void* o : {st_lod_info, st_bpo, cls_skel_mesh, cls_mat, cls_mic, cls_comp, base_m_skin, mit_skin, mi_rosy_skin, sk_rosy, comp}) {
            reg_obj(o);
        }
        mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 64);

        SpfUe54LiveBridge bridge;
        Ue54SymbolTable syms;
        syms.gnames = &mem.name_pool;
        syms.gobjects = gobj_array;
        syms.process_event = mc_pe;
        bridge.Configure(prof, syms);

        MorphCompatPeState mc_st{};
        mc_st.refl = &bridge.Reflection();
        mc_st.slot0_mat = mi_rosy_skin;
        g_mc_st = &mc_st;

        const UeComponentHandle ch = reinterpret_cast<UeComponentHandle>(comp);
        bridge.RegisterTrackedComponent(ch);

        // 4a) First non-zero SetMorphTargetWeight automatically enables GPU SkinCache + unlocks MI chain UsageFlags + M_Skin bit 3!
        bridge.SetMorphTargetWeight(ch, "Bust_Expand", 0.75f);
        const uint8_t lod0_after = *(static_cast<uint8_t*>(lod_arr_mem) + 0x10);
        const uint8_t lod1_after = *(static_cast<uint8_t*>(lod_arr_mem) + 0x50);
        const uint8_t mat_byte_after = *(static_cast<uint8_t*>(base_m_skin) + 0x90);
        const uint32_t mi_uf_after = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_rosy_skin) + 0x88);
        const uint32_t mi_ov_after = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_rosy_skin) + 0x84);
        const uint32_t mit_uf_after = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mit_skin) + 0x88);
        const uint32_t mit_ov_after = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mit_skin) + 0x84);
        Check(lod0_after == 1u && lod1_after == 1u && comp_scu_mem[0] == 1u,
              "morph_compat_enables_gpu_skincache_on_all_lods_and_component");
        Check(mat_byte_after == 0xDDu,
              "morph_compat_unlocks_base_umaterial_bit_preserving_all_sibling_usage_flags");
        Check(mi_uf_after == 0x01000021u && mi_ov_after == 0u &&
                  mit_uf_after == 0x01000021u && mit_ov_after == 0u,
              "morph_compat_unlocks_silverpalace_mi_chain_usage_flags_preserving_siblings");
        Check(mc_st.set_morph_calls == 1 && mc_st.last_morph_name == "Bust_Expand" &&
                  std::fabs(mc_st.last_morph_weight - 0.75f) < 1e-4f,
              "morph_compat_still_dispatches_set_morph_target");

        // 4b) Second call hits O(1) morph_compat_ready_comps_ cache (zero redundant GetNumMaterials calls!)
        const int gnm_before = mc_st.get_num_mats_calls;
        bridge.SetMorphTargetWeight(ch, "Bust_Expand", 0.40f);
        Check(mc_st.get_num_mats_calls == gnm_before && mc_st.set_morph_calls == 2,
              "morph_compat_second_call_uses_o1_cache_zero_extra_pe");

        // 4c) RestoreMorphTargetCompatMemoryOnly cleanly restores all modified bytes, MI UsageFlags & bitfield!
        bridge.RestoreMorphTargetCompatMemoryOnly();
        const uint8_t lod0_restored = *(static_cast<uint8_t*>(lod_arr_mem) + 0x10);
        const uint8_t lod1_restored = *(static_cast<uint8_t*>(lod_arr_mem) + 0x50);
        const uint8_t mat_byte_restored = *(static_cast<uint8_t*>(base_m_skin) + 0x90);
        const uint32_t mi_uf_restored = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_rosy_skin) + 0x88);
        const uint32_t mi_ov_restored = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_rosy_skin) + 0x84);
        const uint32_t mit_uf_restored = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mit_skin) + 0x88);
        const uint32_t mit_ov_restored = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mit_skin) + 0x84);
        Check(lod0_restored == 0u && lod1_restored == 0u && comp_scu_mem[0] == 255u &&
                  mat_byte_restored == 0xD5u &&
                  mi_uf_restored == 0x01000001u && mi_ov_restored == 0u &&
                  mit_uf_restored == 0x01000001u && mit_ov_restored == 0u,
              "morph_compat_memory_only_restore_reverts_lods_comp_mi_usage_and_umaterial_bitfield");

        g_mc_st = nullptr;
    }
}

static void* g_phase2_pp_inst = nullptr;
static void Phase2TestProcessEvent(void* /*obj*/, void* /*ufunc*/, void* params) {
    if (params && g_phase2_pp_inst) {
        std::memcpy(params, &g_phase2_pp_inst, sizeof(void*));
    }
}

void TestPhase2RefSkeletonBitfieldsAndCdoSafeRestore() {
    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    prof.skinned_mesh_asset = 0x5A0u;
    prof.uclass_cdo = 0x118u;
    FakeUe54Memory mem;

    std::vector<uint8_t> gobj_buf(0x40, 0);
    std::vector<uint8_t> gobj_chunk0(4096u * prof.fuobject_item_size, 0);
    uint8_t* chunk_ptrs[1] = {gobj_chunk0.data()};
    FakeUe54Memory::Put<uint8_t**>(gobj_buf.data(), prof.gobjects_objects_ptr, chunk_ptrs);
    FakeUe54Memory::Put<int32_t>(gobj_buf.data(), prof.gobjects_num_chunks, 1);

    int32_t next_idx = 0;
    auto reg_gobj = [&](void* o) {
        const int32_t idx = next_idx++;
        FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
        uint8_t* item = gobj_chunk0.data() + static_cast<size_t>(idx) * prof.fuobject_item_size;
        FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
        FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0);
        FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 700 + idx);
        FakeUe54Memory::Put<int32_t>(gobj_buf.data(), prof.gobjects_num_elements, next_idx);
    };

    void* cls_cls = mem.MakeObject(prof, nullptr, nullptr, "Class", 0x200);
    FakeUe54Memory::Put<void*>(cls_cls, prof.uobj_class, cls_cls);
    void* pkg_hero = mem.MakeObject(prof, cls_cls, nullptr, "/Game/Character/Hero", 0x80);
    void* cls_sk = mem.MakeObject(prof, cls_cls, nullptr, "SkinnedMeshComponent", 0x200);
    void* cls_mesh = mem.MakeObject(prof, cls_cls, nullptr, "SkeletalMesh", 0x200);

    // 1) Pure-memory FReferenceSkeleton::FinalRefBoneInfo reader (0 ProcessEvent!)
    void* f_mt = mem.MakeProp(prof, "MorphTargets", 0x80, 16, 0, nullptr, "ArrayProperty");
    void* f_pp = mem.MakeProp(prof, "PostProcessAnimBlueprint", 0x160, 8, 0, f_mt, "ObjectProperty");
    FakeUe54Memory::Put<void*>(cls_mesh, prof.ustruct_child_properties, f_pp);

    struct RawMeshBoneInfo { UeFName name; int32_t parent_idx; };
    struct RawTArrayHdr { const void* data; int32_t num; int32_t max_n; };
    const UeFName fn_root = mem.AllocName("root");
    const UeFName fn_pelvis = mem.AllocName("pelvis");
    const UeFName fn_spine3 = mem.AllocName("spine_03");
    const UeFName fn_breast_l = mem.AllocName("breast_l");
    alignas(16) RawMeshBoneInfo bones[4] = {
        {fn_root, -1},
        {fn_pelvis, 0},
        {fn_spine3, 1},
        {fn_breast_l, 2},
    };
    alignas(16) uint8_t dummy_poses[4 * 96]{};
    void* mesh_asset = mem.MakeObject(prof, cls_mesh, pkg_hero, "SK_Phase2_Hero", 0x200);
    // Lay out FReferenceSkeleton at +0x98 (right after MorphTargets(0x80..0x90) + 8B RenderCommandFence(0x90..0x98))
    const RawTArrayHdr raw_info{bones, 4, 4};
    const RawTArrayHdr raw_pose{dummy_poses, 4, 4};
    const RawTArrayHdr fin_info{bones, 4, 4};
    const RawTArrayHdr fin_pose{dummy_poses, 4, 4};
    FakeUe54Memory::Put<RawTArrayHdr>(mesh_asset, 0x98, raw_info);
    FakeUe54Memory::Put<RawTArrayHdr>(mesh_asset, 0xA8, raw_pose);
    FakeUe54Memory::Put<RawTArrayHdr>(mesh_asset, 0xB8, fin_info);
    FakeUe54Memory::Put<RawTArrayHdr>(mesh_asset, 0xC8, fin_pose);

    void* comp_obj = mem.MakeObject(prof, cls_sk, pkg_hero, "HeroMeshComp", 0x700);
    FakeUe54Memory::Put<void*>(comp_obj, prof.skinned_mesh_asset, mesh_asset);

    // 2) KawaiiPhysics bitfield-safe FBoolProperty & CDO-reallocated ExcludeBones test
    void* st_boneref = mem.MakeObject(prof, cls_cls, nullptr, "BoneReference", 0x100);
    void* st_kawaii = mem.MakeObject(prof, cls_cls, nullptr, "AnimNode_KawaiiPhysics", 0x100);
    void* cls_pp = mem.MakeObject(prof, cls_cls, nullptr, "ABP_Phase2_PP_C", 0x200);
    void* pp_cdo = mem.MakeObject(prof, cls_pp, pkg_hero, "Default__ABP_Phase2_PP_C", 0x200);
    void* pp_inst = mem.MakeObject(prof, cls_pp, nullptr, "ABP_Phase2_PP_Inst", 0x200);
    FakeUe54Memory::Put<void*>(cls_pp, prof.uclass_cdo, pp_cdo);

    void* p_gpp_ret = mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL, nullptr, "ObjectProperty");
    void* fn_gpp = mem.MakeFunction(prof, cls_sk, "GetPostProcessInstance", p_gpp_ret, 8);
    FakeUe54Memory::Put<void*>(cls_sk, prof.ustruct_children, fn_gpp);

    for (void* o : {cls_cls, pkg_hero, cls_sk, cls_mesh, mesh_asset, comp_obj,
                    st_boneref, st_kawaii, cls_pp, pp_cdo, pp_inst, fn_gpp}) {
        reg_gobj(o);
    }

    Ue54SymbolTable syms{};
    syms.gnames = &mem.name_pool;
    syms.gobjects = gobj_buf.data();
    syms.process_event = nullptr; // Explicitly NULL: proves pure-memory RefSkeleton needs 0 ProcessEvent!

    SpfUe54LiveBridge bridge;
    bridge.Configure(prof, syms);
    const uint32_t pay = bridge.Reflection().PropertySubclassPayloadOffset();

    // Verify pure-memory RefSkeleton bone paths with 0 ProcessEvents
    const auto comp_h = reinterpret_cast<UeComponentHandle>(comp_obj);
    bridge.RegisterTrackedComponent(comp_h);
    const auto bone_paths = bridge.GetComponentBonePaths(comp_h);
    Check(bone_paths.size() == 4 &&
              bone_paths[0] == "root" &&
              bone_paths[1] == "root/pelvis" &&
              bone_paths[2] == "root/pelvis/spine_03" &&
              bone_paths[3] == "root/pelvis/spine_03/breast_l" &&
              bridge.BoneQueryCount() == 0,
          "phase2_pure_memory_refskeleton_zero_processevent");

    // Map-reload regression test: a SECOND USkeletalMesh asset sharing the SAME cached USkeletalMesh UClass*
    // hits ref_skel_layout_cache_[cls] while missing mesh_bone_fnames_cache_[mesh_asset_2].
    // Previously this locked non-recursive cache_mu_ recursively and threw std::system_error (0xe06d7363)!
    void* mesh_asset_2 = mem.MakeObject(prof, cls_mesh, pkg_hero, "SK_Phase2_Hero_Reloaded", 0x200);
    FakeUe54Memory::Put<RawTArrayHdr>(mesh_asset_2, 0x98, raw_info);
    FakeUe54Memory::Put<RawTArrayHdr>(mesh_asset_2, 0xA8, raw_pose);
    FakeUe54Memory::Put<RawTArrayHdr>(mesh_asset_2, 0xB8, fin_info);
    FakeUe54Memory::Put<RawTArrayHdr>(mesh_asset_2, 0xC8, fin_pose);
    void* comp_obj_2 = mem.MakeObject(prof, cls_sk, pkg_hero, "HeroMeshComp_Reloaded", 0x700);
    FakeUe54Memory::Put<void*>(comp_obj_2, prof.skinned_mesh_asset, mesh_asset_2);
    reg_gobj(mesh_asset_2);
    reg_gobj(comp_obj_2);
    const auto comp_h_2 = reinterpret_cast<UeComponentHandle>(comp_obj_2);
    bridge.RegisterTrackedComponent(comp_h_2);
    const auto bone_paths_2 = bridge.GetComponentBonePaths(comp_h_2);
    Check(bone_paths_2.size() == 4 &&
              bone_paths_2[3] == "root/pelvis/spine_03/breast_l" &&
              bridge.BoneQueryCount() == 0,
          "v1_refskeleton_cached_layout_second_mesh_no_deadlock");

    // Enable GetPostProcessInstance callback for the KawaiiPhysics bitfield & CDO tests
    g_phase2_pp_inst = pp_inst;
    syms.process_event = &Phase2TestProcessEvent;
    bridge.Configure(prof, syms);
    bridge.RegisterTrackedComponent(comp_h);

    // Wire KawaiiPhysics properties with packed FBoolProperty bitfields sharing byte +0x30:
    //   bUpdatePhysicsSettingsInGame -> bit 2 (mask 0x04)
    //   bEnableWind                  -> bit 5 (mask 0x20)
    void* f_br_name = mem.MakeProp(prof, "BoneName", 0x00, 8, 0, nullptr, "NameProperty");
    FakeUe54Memory::Put<void*>(st_boneref, prof.ustruct_child_properties, f_br_name);

    void* f_rb = mem.MakeProp(prof, "RootBone", 0x00, 16, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_rb, pay, st_boneref);
    void* f_ex_inner = mem.MakeProp(prof, "ExcludeBones_Inner", 0x00, 16, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_ex_inner, pay, st_boneref);
    void* f_ex = mem.MakeProp(prof, "ExcludeBones", 0x10, 16, 0, f_rb, "ArrayProperty");
    FakeUe54Memory::Put<uint32_t>(f_ex, pay + 0u, 0u); // UE 5.4 EArrayPropertyFlags::None
    FakeUe54Memory::Put<void*>(f_ex, pay + 8u, f_ex_inner); // UE 5.4 FArrayProperty::Inner
    void* f_damp = mem.MakeProp(prof, "Damping", 0x20, 4, 0, f_ex, "FloatProperty");
    void* f_uig = mem.MakeProp(prof, "bUpdatePhysicsSettingsInGame", 0x30, 1, 0, f_damp, "BoolProperty");
    FakeUe54Memory::Put<uint8_t>(f_uig, pay + 0u, 1u);    // FieldSize
    FakeUe54Memory::Put<uint8_t>(f_uig, pay + 1u, 0u);    // ByteOffset
    FakeUe54Memory::Put<uint8_t>(f_uig, pay + 2u, 0x04u); // ByteMask (bit 2)
    FakeUe54Memory::Put<uint8_t>(f_uig, pay + 3u, 0x04u); // FieldMask (bit 2)
    void* f_wind = mem.MakeProp(prof, "bEnableWind", 0x30, 1, 0, f_uig, "BoolProperty");
    FakeUe54Memory::Put<uint8_t>(f_wind, pay + 0u, 1u);
    FakeUe54Memory::Put<uint8_t>(f_wind, pay + 1u, 0u);
    FakeUe54Memory::Put<uint8_t>(f_wind, pay + 2u, 0x20u); // ByteMask (bit 5)
    FakeUe54Memory::Put<uint8_t>(f_wind, pay + 3u, 0x20u); // FieldMask (bit 5)
    FakeUe54Memory::Put<void*>(st_kawaii, prof.ustruct_child_properties, f_wind);

    void* f_kp = mem.MakeProp(prof, "AnimGraphNode_KawaiiPhysics", 0x80, 0x60, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_kp, pay, st_kawaii);
    FakeUe54Memory::Put<void*>(cls_pp, prof.ustruct_child_properties, f_kp);

    const UeFName fn_neck = mem.AllocName("neck_01");
    const UeFName fn_cloth_l = mem.AllocName("cloth_1_l");
    struct FakeBoneRef { UeFName name; int32_t idx; int32_t pad; };
    FakeBoneRef cdo_excl_old[2] = {{fn_neck, 0, 0}, {fn_cloth_l, 1, 0}};
    FakeBoneRef inst_excl[2] = {{fn_neck, 0, 0}, {fn_cloth_l, 1, 0}};
    FakeUe54Memory::Put<UeFName>(static_cast<uint8_t*>(pp_cdo) + 0x80, 0x00, fn_spine3);
    FakeUe54Memory::Put<void*>(static_cast<uint8_t*>(pp_cdo) + 0x80, 0x10, cdo_excl_old);
    FakeUe54Memory::Put<int32_t>(static_cast<uint8_t*>(pp_cdo) + 0x80, 0x18, 2);
    FakeUe54Memory::Put<int32_t>(static_cast<uint8_t*>(pp_cdo) + 0x80, 0x1C, 2);
    FakeUe54Memory::Put<UeFName>(static_cast<uint8_t*>(pp_inst) + 0x80, 0x00, fn_spine3);
    FakeUe54Memory::Put<void*>(static_cast<uint8_t*>(pp_inst) + 0x80, 0x10, inst_excl);
    FakeUe54Memory::Put<int32_t>(static_cast<uint8_t*>(pp_inst) + 0x80, 0x18, 2);
    FakeUe54Memory::Put<int32_t>(static_cast<uint8_t*>(pp_inst) + 0x80, 0x1C, 2);

    // Initialize shared bitfield byte to 0x89 (bits 0, 3, 7 set; bit 2 = 0, bit 5 = 0)
    FakeUe54Memory::Put<uint8_t>(static_cast<uint8_t*>(pp_inst) + 0x80, 0x30, 0x89u);
    FakeUe54Memory::Put<float>(static_cast<uint8_t*>(pp_inst) + 0x80, 0x20, 0.25f);

    bool unlocked_cdo = false;
    const auto nodes = bridge.FindExistingNativePhysicsNodes(comp_h, "cloth_1_l", "spine_03", true, &unlocked_cdo);
    Check(unlocked_cdo && nodes.size() == 1 && cdo_excl_old[1].name.comparison_index == 0,
          "phase2_cdo_exclude_unlocked");

    // Override physics with enable_wind=true: must set ONLY bit 2 (0x04) and bit 5 (0x20), keeping 0x89 siblings!
    UeNativePhysicsSettings ns{};
    ns.damping = 0.08f;
    ns.has_enable_wind = true;
    ns.enable_wind = true;
    bridge.OverrideNativePhysicsSettings(comp_h, nodes[0], ns);
    uint8_t bf_after = 0;
    std::memcpy(&bf_after, static_cast<uint8_t*>(pp_inst) + 0x80 + 0x30, 1);
    Check(bf_after == 0xADu, "phase2_bitfield_write_preserves_all_sibling_bits");

    // Restore physics node: must restore bit 2 and bit 5 back to 0 while keeping 0x89 siblings intact!
    bridge.RestoreNativePhysicsNode(comp_h, nodes[0]);
    uint8_t bf_restored = 0;
    std::memcpy(&bf_restored, static_cast<uint8_t*>(pp_inst) + 0x80 + 0x30, 1);
    Check(bf_restored == 0x89u, "phase2_bitfield_restore_preserves_all_sibling_bits");

    // Simulate CDO TArray reallocation before restore: move ExcludeBones to a new buffer and poison old buffer!
    FakeBoneRef cdo_excl_new[2] = {{fn_neck, 0, 0}, {{0, 0}, 1, 0}};
    cdo_excl_old[1].name = UeFName{0xDEAD, 0};
    FakeUe54Memory::Put<void*>(static_cast<uint8_t*>(pp_cdo) + 0x80, 0x10, cdo_excl_new);
    bridge.RestoreUnlockedExcludedPhysicsBonesMemoryOnly();
    Check(cdo_excl_new[1].name.comparison_index == fn_cloth_l.comparison_index &&
              cdo_excl_old[1].name.comparison_index == 0xDEAD,
          "phase2_cdo_restore_re_resolves_tarray_data_no_dangling_write");
}

void TestUe54ArrayPropertyAbiAndMaterialSlotReflection() {
    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    prof.ffield_next = 0x18;
    prof.ffield_name = 0x20;
    prof.fprop_element_size = 0x34;
    prof.fprop_flags = 0x38;
    prof.fprop_offset_internal = 0x44;
    prof.skinned_mesh_asset = 0x268;

    FakeUe54Memory mem;
    void* gobj_array = mem.AllocBlob(0x40);
    void* chunk0 = mem.AllocBlob(64 * prof.fuobject_item_size);
    void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
    chunk_table[0] = chunk0;
    FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunk_table);
    FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_chunks, 1);
    int32_t next_idx = 0;
    auto reg_obj = [&](void* obj) {
        const int32_t idx = next_idx++;
        FakeUe54Memory::Put<int32_t>(obj, prof.uobj_internal_index, idx);
        uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
        FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, obj);
        FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
        FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 800 + idx);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, next_idx);
    };
    const uint32_t pay = prof.fprop_offset_internal + 0x2Cu;

    // 1) Verify authentic UE 5.4 FArrayProperty (+0 ArrayFlags + non-zero heap padding, +8 Inner)
    //    AND legacy UE 5.0-5.2 fallback (+0 Inner, +8 nullptr).
    void* f_inner_54 = mem.MakeProp(prof, "Inner54", 0, 16, 0, nullptr, "StructProperty");
    void* f_arr_54 = mem.MakeProp(prof, "Arr54", 0, 16, 0, nullptr, "ArrayProperty");
    FakeUe54Memory::Put<uint32_t>(f_arr_54, pay + 0u, 1u);          // EArrayPropertyFlags::UsesMemoryImageAllocator
    FakeUe54Memory::Put<uint32_t>(f_arr_54, pay + 4u, 0x00007FFCu); // Non-zero padding bytes
    FakeUe54Memory::Put<void*>(f_arr_54, pay + 8u, f_inner_54);     // FArrayProperty::Inner

    void* f_inner_50 = mem.MakeProp(prof, "Inner50", 0, 16, 0, nullptr, "StructProperty");
    void* f_arr_50 = mem.MakeProp(prof, "Arr50", 0, 16, 0, nullptr, "ArrayProperty");
    FakeUe54Memory::Put<void*>(f_arr_50, pay + 0u, f_inner_50);
    FakeUe54Memory::Put<void*>(f_arr_50, pay + 8u, nullptr);

    // 2) Verify InspectComponentMaterials reads real MaterialSlotName + ScalarParameterValues under UE 5.4 FArrayProperty!
    void* st_mat_param_info = mem.MakeObject(prof, nullptr, nullptr, "MaterialParameterInfo");
    void* f_mpi_name = mem.MakeProp(prof, "Name", 0x00, 8, 0, nullptr, "NameProperty");
    FakeUe54Memory::Put<void*>(st_mat_param_info, prof.ustruct_child_properties, f_mpi_name);

    void* st_scalar_pv = mem.MakeObject(prof, nullptr, nullptr, "ScalarParameterValue");
    void* f_spv_val = mem.MakeProp(prof, "ParameterValue", 0x10, 4, 0, nullptr, "FloatProperty");
    void* f_spv_pi = mem.MakeProp(prof, "ParameterInfo", 0x00, 16, 0, f_spv_val, "StructProperty");
    FakeUe54Memory::Put<void*>(f_spv_pi, pay, st_mat_param_info);
    FakeUe54Memory::Put<void*>(st_scalar_pv, prof.ustruct_child_properties, f_spv_pi);

    void* cls_mic = mem.MakeObject(prof, nullptr, nullptr, "MaterialInstanceConstant");
    void* f_spv_inner = mem.MakeProp(prof, "ScalarParameterValues_Inner", 0, 0x20, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_spv_inner, pay, st_scalar_pv);
    void* f_spv_arr = mem.MakeProp(prof, "ScalarParameterValues", 0x70, 16, 0, nullptr, "ArrayProperty");
    FakeUe54Memory::Put<uint32_t>(f_spv_arr, pay + 0u, 0u);
    FakeUe54Memory::Put<void*>(f_spv_arr, pay + 8u, f_spv_inner);
    FakeUe54Memory::Put<void*>(cls_mic, prof.ustruct_child_properties, f_spv_arr);

    void* st_skel_mat = mem.MakeObject(prof, nullptr, nullptr, "SkeletalMaterial");
    void* f_sm_slot = mem.MakeProp(prof, "MaterialSlotName", 0x08, 8, 0, nullptr, "NameProperty");
    void* f_sm_iface = mem.MakeProp(prof, "MaterialInterface", 0x00, 8, 0, f_sm_slot, "ObjectProperty");
    FakeUe54Memory::Put<void*>(st_skel_mat, prof.ustruct_child_properties, f_sm_iface);

    void* cls_sk = mem.MakeObject(prof, nullptr, nullptr, "SkeletalMesh");
    void* f_mats_inner = mem.MakeProp(prof, "Materials_Inner", 0, 0x20, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_mats_inner, pay, st_skel_mat);
    void* f_mats_arr = mem.MakeProp(prof, "Materials", 0x90, 16, 0, nullptr, "ArrayProperty");
    FakeUe54Memory::Put<uint32_t>(f_mats_arr, pay + 0u, 0u);
    FakeUe54Memory::Put<void*>(f_mats_arr, pay + 8u, f_mats_inner);
    FakeUe54Memory::Put<void*>(cls_sk, prof.ustruct_child_properties, f_mats_arr);

    void* cls_comp = mem.MakeObject(prof, nullptr, nullptr, "SkeletalMeshComponent");
    void* p_gnm_ret = mem.MakeProp(prof, "ReturnValue", 0, 4, 0x480ULL, nullptr, "IntProperty");
    void* fn_gnm = mem.MakeFunction(prof, cls_comp, "GetNumMaterials", p_gnm_ret, 4);
    void* p_gm_ret = mem.MakeProp(prof, "ReturnValue", 8, 8, 0x480ULL, nullptr, "ObjectProperty");
    void* p_gm_idx = mem.MakeProp(prof, "ElementIndex", 0, 4, 0x80ULL, p_gm_ret, "IntProperty");
    void* fn_gm = mem.MakeFunction(prof, cls_comp, "GetMaterial", p_gm_idx, 16, fn_gnm);
    FakeUe54Memory::Put<void*>(cls_comp, prof.ustruct_children, fn_gm);

    void* mi_skin = mem.MakeObject(prof, cls_mic, nullptr, "MI_RosyDefault_C_Skin01_A", 0x100);
    void* spv_buf = mem.AllocBlob(0x20);
    FakeUe54Memory::Put<UeFName>(spv_buf, 0x00, mem.AllocName("Outline Width"));
    FakeUe54Memory::Put<float>(spv_buf, 0x10, 1.25f);
    UeTArray<uint8_t> spv_tarr{static_cast<uint8_t*>(spv_buf), 1, 1};
    FakeUe54Memory::Put<UeTArray<uint8_t>>(mi_skin, 0x70, spv_tarr);

    void* sk_mats_buf = mem.AllocBlob(0x20);
    FakeUe54Memory::Put<void*>(sk_mats_buf, 0x00, mi_skin);
    FakeUe54Memory::Put<UeFName>(sk_mats_buf, 0x08, mem.AllocName("Rosy_Skin_Slot"));
    void* sk_rosy = mem.MakeObject(prof, cls_sk, nullptr, "SK_RosyDefault_C_Body01", 0x100);
    UeTArray<uint8_t> sk_mats_tarr{static_cast<uint8_t*>(sk_mats_buf), 1, 1};
    FakeUe54Memory::Put<UeTArray<uint8_t>>(sk_rosy, 0x90, sk_mats_tarr);

    void* comp = mem.MakeObject(prof, cls_comp, nullptr, "RosyComp", 0x300);
    FakeUe54Memory::Put<void*>(comp, prof.skinned_mesh_asset, sk_rosy);

    for (void* o : {st_mat_param_info, st_scalar_pv, cls_mic, st_skel_mat, cls_sk, cls_comp, mi_skin, sk_rosy, comp}) {
        reg_obj(o);
    }
    mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 64);

    struct MatSlotPeState {
        const Ue54ReflectionReader* refl = nullptr;
        void* mi_skin = nullptr;
    };
    static MatSlotPeState* s_ms = nullptr;
    auto ms_pe = [](void*, void* ufunc, void* parms) {
        if (!s_ms || !ufunc || !parms) return;
        const std::string fn = s_ms->refl->GetObjectName(ufunc);
        if (fn == "GetNumMaterials") {
            FakeUe54Memory::Put<int32_t>(parms, 0, 1);
        } else if (fn == "GetMaterial") {
            FakeUe54Memory::Put<void*>(parms, 8, s_ms->mi_skin);
        }
    };

    SpfUe54LiveBridge bridge;
    Ue54SymbolTable syms;
    syms.gnames = &mem.name_pool;
    syms.gobjects = gobj_array;
    syms.process_event = ms_pe;
    bridge.Configure(prof, syms);

    Check(bridge.Reflection().GetArrayPropertyInner(f_arr_54) == f_inner_54,
          "ue54_array_property_inner_reads_offset_plus_8_ignoring_flags_and_padding");
    Check(bridge.Reflection().GetArrayPropertyInner(f_arr_50) == f_inner_50,
          "ue54_array_property_inner_keeps_legacy_plus_0_fallback");

    MatSlotPeState ms_st{&bridge.Reflection(), mi_skin};
    s_ms = &ms_st;
    const UeComponentHandle comp_h = reinterpret_cast<UeComponentHandle>(comp);
    bridge.RegisterTrackedComponent(comp_h);

    std::vector<UeMaterialSlotInfo> slots;
    const bool inspected = bridge.InspectComponentMaterials(comp_h, slots);
    s_ms = nullptr;

    Check(inspected && slots.size() == 1u, "ue54_array_fix_inspect_materials_succeeds");
    Check(!slots.empty() && slots[0].slot_name == "Rosy_Skin_Slot",
          "ue54_array_fix_reads_real_material_slot_name_not_slot_0");
    Check(!slots.empty() && slots[0].scalars.size() == 1u &&
              slots[0].scalars[0].name == "Outline Width" &&
              std::fabs(slots[0].scalars[0].value - 1.25f) < 1e-4f,
          "ue54_array_fix_reads_mi_scalar_parameter_values");

    // 3) Verify SpfUeRuntime::OnComponentMeshBound proactively enables MorphTarget compat on Frame 0
    //    when a matched mod declares [Morph*] (so SkinCache is enabled before first morph/AnimBP curve!).
    struct MorphBindProbeBackend final : IUeEngineBackend {
        int compat_calls = 0;
        UeComponentHandle last_compat_comp = 0;
        void EnsureMorphTargetCompatible(UeComponentHandle c) override {
            ++compat_calls;
            last_compat_comp = c;
        }
        void SetMaterialSectionVisible(UeComponentHandle, int, int, bool) override {}
        void SetMorphTargetWeight(UeComponentHandle, const std::string&, float) override {}
        void SetMaterialScalarParam(UeComponentHandle, int, const std::string&, float) override {}
        UeComponentHandle SpawnAndAttachMesh(
            UeComponentHandle, const std::string&, const std::string&, bool,
            const std::array<float, 9>&, const std::string&, const std::string&) override { return 0; }
        void SetAttachmentVisible(UeComponentHandle, bool) override {}
        void DestroyAttachment(UeComponentHandle) override {}
        void PlayAnimationAsset(UeComponentHandle, const std::string&, AnimPlayMode, bool, float) override {}
        void StopAnimationAsset(UeComponentHandle, const std::string&) override {}
        UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle, const std::string&) override { return 0; }
        void DestroySecondaryAnimInstance(UeComponentHandle, UeAnimInstanceHandle) override {}
        void ResetSecondaryDynamics(UeAnimInstanceHandle) override {}
    };

    const char* morph_mod_ini = R"(
[Mod]
format=1
id=Rosy_MorphBindTest
name=Rosy Morph Bind Test

[TargetMesh]
meshes=/Game/Characters/Hero/Rosy/SK_RosyDefault_C_Body01

[MorphBust]
channel=Bust_Expand
default=0.0
min=0.0
max=1.0
)";
    IniDocument mdoc;
    ModProgram prog;
    Check(ParseIniText(morph_mod_ini, "rosy_morph.ini", mdoc), "ue54_morph_bind_parse_ok");
    Check(CompileModProgramFromIni(mdoc, "", prog), "ue54_morph_bind_compile_ok");
    SpfStateStore store;
    store.PublishGeneration({prog});

    MorphBindProbeBackend probe;
    SpfUeRuntime runtime;
    runtime.SetBackend(&probe);
    ExprEvalContext env;
    const bool bound = runtime.OnComponentMeshBound(
        0xCAFE0001ULL,
        "/Game/Characters/Hero/Rosy/SK_RosyDefault_C_Body01",
        "SK_RosyDefault_C_Body01",
        EntitySource::World,
        false, true, store, env, true, 100);
    Check(bound && probe.compat_calls == 1 && probe.last_compat_comp == 0xCAFE0001ULL,
          "ue54_on_component_mesh_bound_proactively_enables_morph_compat");
}

void TestCustomSlotProfileIniRoundTripOpacityToggleAndAuthorPresetCapture() {
    // 1) External game_profile.ini loading (update-proof: zero offline character dictionary, versioned defaults + AntiFade)
    GameProfileConfig gprof;
    Check(LoadGameProfileConfig("config\\game_profile.ini", gprof), "ext_game_profile_ini_loaded");
    Check(gprof.profile_version >= 2 && gprof.character_names.empty() &&
              !gprof.translucent_parents.empty() && !gprof.opacity_param.empty() &&
              !gprof.anti_fade.field_rules.empty() && !gprof.anti_fade.mpc_scalars.empty(),
          "ext_game_profile_has_versioned_material_and_antifade_defaults");

    // 2) Passive third-party Pak ShowMaterialSection / ShowAllMaterialSections author preset capture
    {
        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        prof.skinned_mesh_asset = 0x268;
        FakeUe54Memory mem;
        void* gobj_array = mem.AllocBlob(0x40);
        void* chunk0 = mem.AllocBlob(32 * prof.fuobject_item_size);
        void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
        chunk_table[0] = chunk0;
        FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunk_table);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_chunks, 1);
        int32_t idx = 0;
        auto reg_obj = [&](void* o) {
            const int32_t i = idx++;
            FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, i);
            uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(i) * prof.fuobject_item_size;
            FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
            FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
            FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 900 + i);
            FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, idx);
        };
        void* pkg = mem.MakeObject(prof, nullptr, nullptr, "/Game/Characters/Hero/Rosy/SK_RosyDefault_C_Body01");
        void* mesh = mem.MakeObject(prof, nullptr, pkg, "SK_RosyDefault_C_Body01");
        void* comp = mem.MakeObject(prof, nullptr, nullptr, "ThirdPartyRosyComp", 0x300);
        FakeUe54Memory::Put<void*>(comp, prof.skinned_mesh_asset, mesh);
        for (void* o : {pkg, mesh, comp}) reg_obj(o);

        SpfUe54LiveBridge bridge;
        Ue54SymbolTable syms;
        syms.gnames = &mem.name_pool;
        syms.gobjects = gobj_array;
        bridge.Configure(prof, syms);

        // Author Blueprint hotkey #1: hides slots 1 & 3 within 5ms -> single atomic preset
        bridge.ObserveExternalShowMaterialSection(comp, 1, false, 0, 1000);
        bridge.ObserveExternalShowMaterialSection(comp, 3, false, 0, 1005);
        // Author Blueprint hotkey #2 (400ms later): also hides slot 5 -> second unique preset
        bridge.ObserveExternalShowMaterialSection(comp, 5, false, 0, 1400);
        // Duplicate repeat of hotkey #2 (400ms later): must deduplicate!
        bridge.ObserveExternalShowMaterialSection(comp, 5, false, 0, 1800);
        // Author Blueprint reset: ShowAllMaterialSections -> third unique preset ("全部显示")
        bridge.ObserveExternalShowAllMaterialSections(comp, 0, 2200);

        const auto captured = bridge.QueryObservedAuthorPresets("/Game/Characters/Hero/Rosy/SK_RosyDefault_C_Body01");
        Check(captured.size() == 3u, "third_party_author_presets_batched_and_deduplicated");
        Check(captured.size() == 3u &&
                  captured[0].hidden_slots == std::vector<int>({1, 3}) &&
                  captured[1].hidden_slots == std::vector<int>({1, 3, 5}) &&
                  captured[2].hidden_slots.empty(),
              "third_party_author_presets_exact_slot_masks");
    }

    // 3) CustomMeshProfileDraft -> Serialize INI -> Compile -> ToggleGroup opacity + restore -> Load round-trip!
    CustomMeshProfileDraft draft;
    draft.mod_id = "SPF_Profile_SK_RosyDefault_C_Body01";
    draft.display_name = "红蔷薇 · 槽位控制";
    draft.asset_path = "/Game/Characters/Hero/Rosy/SK_RosyDefault_C_Body01";
    draft.short_name = "SK_RosyDefault_C_Body01";
    draft.preset_cycle_key = ParseKeyBinding("NumPad1");
    draft.baseline_visibility[7] = false; // Unmanaged baseline hidden slot
    draft.baseline_visibility[1] = false; // Managed by ToggleGroup -> must NOT clash in SectionBaselineHidden!
    draft.baseline_material[4].has_opacity = true;
    draft.baseline_material[4].opacity = 0.6f;
    draft.baseline_material[4].translucent_mode = true;
    draft.baseline_material[4].scalars["Roughness"] = 0.25f;
    draft.presets = {
        {"全部显示", {}, {}, true},
        {"作者预设 1", {1, 3}, {}, true},
        {"半透形态", {1}, {{2, 0.4f, true}}, false},
    };
    draft.slot_groups = {
        {"coat", "外套", {1, 3}, ParseKeyBinding("NumPad2"), false, 0.35f, true},
        {"sheer", "丝袜半透", {5}, ParseKeyBinding("Ctrl+NumPad3"), true, 0.35f, true},
    };

    const std::string ini_text = SerializeCustomMeshProfileIni(
        draft, gprof.translucent_parents.front(), gprof.opacity_param);
    IniDocument doc;
    ModProgram prog;
    Check(ParseIniText(ini_text, "custom_profile.ini", doc), "custom_profile_ini_parse_ok");
    Check(CompileModProgramFromIni(doc, "", prog), "custom_profile_ini_compile_ok");
    Check(prog.kind == ModKind::CharacterMod && prog.toggle_groups.size() == 3u,
          "custom_profile_compiles_as_character_mod_with_3_toggle_groups");

    // Verify ToggleGroup opacity state application + clean RestoreMaterialSlot when switching back to state 0!
    struct OpacityRestoreProbe final : IUeEngineBackend {
        std::unordered_map<int, bool> vis;
        std::unordered_map<int, float> opacities;
        int restore_calls = 0;
        int last_restored_slot = -1;
        void SetMaterialSectionVisible(UeComponentHandle, int, int sec, bool v) override { vis[sec] = v; }
        void SetMorphTargetWeight(UeComponentHandle, const std::string&, float) override {}
        void SetMaterialScalarParam(UeComponentHandle, int, const std::string&, float) override {}
        bool SetMaterialSlotOpacity(UeComponentHandle, int slot, float op, bool, const std::string&, const std::string&) override {
            opacities[slot] = op;
            return true;
        }
        bool RestoreMaterialSlot(UeComponentHandle, int slot) override {
            ++restore_calls;
            last_restored_slot = slot;
            opacities.erase(slot);
            return true;
        }
        UeComponentHandle SpawnAndAttachMesh(
            UeComponentHandle, const std::string&, const std::string&, bool,
            const std::array<float, 9>&, const std::string&, const std::string&) override { return 0; }
        void SetAttachmentVisible(UeComponentHandle, bool) override {}
        void DestroyAttachment(UeComponentHandle) override {}
        void PlayAnimationAsset(UeComponentHandle, const std::string&, AnimPlayMode, bool, float) override {}
        void StopAnimationAsset(UeComponentHandle, const std::string&) override {}
        UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle, const std::string&) override { return 0; }
        void DestroySecondaryAnimInstance(UeComponentHandle, UeAnimInstanceHandle) override {}
        void ResetSecondaryDynamics(UeAnimInstanceHandle) override {}
    };

    SpfStateStore store;
    store.SetMaterialDefaults(gprof.translucent_parents.front(), gprof.opacity_param);
    store.PublishGeneration({prog});
    OpacityRestoreProbe probe;
    SpfUeRuntime rt;
    rt.SetBackend(&probe);
    ExprEvalContext env;
    const UeComponentHandle ch = 0xBEEF0001ULL;
    Check(rt.OnComponentMeshBound(ch, draft.asset_path, draft.short_name, EntitySource::World, false, true, store, env, true, 10),
          "custom_profile_binds_target_mesh");
    Check(probe.vis[7] == false && std::fabs(probe.opacities[4] - 0.6f) < 1e-4f,
          "custom_profile_applies_baseline_hidden_and_opacity");

    // Cycle group 2 ("丝袜半透", slot 5 -> opacity 0.35) then cycle back to state 0 (restores slot 5!)
    std::vector<RuntimeCommand> cmds;
    Check(store.CycleToggleGroup(prog.mod_id, 2, EventSource::Keyboard, env, cmds), "cycle_opacity_group_on");
    rt.ApplyCommands(cmds, store, env);
    Check(std::fabs(probe.opacities[5] - 0.35f) < 1e-4f, "toggle_group_opacity_applied_slot5");
    cmds.clear();
    Check(store.CycleToggleGroup(prog.mod_id, 2, EventSource::Keyboard, env, cmds), "cycle_opacity_group_off");
    rt.ApplyCommands(cmds, store, env);
    Check(probe.restore_calls >= 1 && probe.last_restored_slot == 5 && probe.opacities.count(5) == 0,
          "toggle_group_opacity_restores_slot5_cleanly_on_return");

    // Verify lossless INI disk round-trip via LoadCustomMeshProfileFromIni!
    const std::string tmp_ini = "build\\tests\\_test_custom_mesh_profile.ini";
    Check(WriteTextFileAtomic(tmp_ini, ini_text), "custom_profile_write_tmp");
    CustomMeshProfileDraft loaded;
    Check(LoadCustomMeshProfileFromIni(tmp_ini, loaded), "custom_profile_load_roundtrip");
    std::error_code rem_ec;
    std::filesystem::remove(tmp_ini, rem_ec);
    Check(loaded.presets.size() == 3u && loaded.slot_groups.size() == 2u &&
              loaded.preset_cycle_key == ParseKeyBinding("NumPad1") &&
              loaded.slot_groups[0].hotkey == ParseKeyBinding("NumPad2") &&
              loaded.slot_groups[1].toggle_opacity &&
              loaded.slot_groups[1].hotkey == ParseKeyBinding("Ctrl+NumPad3") &&
              loaded.baseline_visibility.count(7) > 0 && !loaded.baseline_visibility[7] &&
              loaded.baseline_visibility.count(1) == 0 &&
              loaded.baseline_material.count(4) > 0 &&
              std::fabs(loaded.baseline_material[4].opacity - 0.6f) < 1e-3f &&
              std::fabs(loaded.baseline_material[4].scalars["Roughness"] - 0.25f) < 1e-3f,
          "custom_profile_ini_roundtrip_preserves_all_presets_groups_keys_vis_opacity_scalars");
}

struct MorphAuditPeState {
    Ue54ReflectionReader* refl = nullptr;
    void* slot0_mat = nullptr;
    void* slot1_mat = nullptr;
    void* slot2_mat = nullptr;
    void* pp_inst = nullptr;
    int set_morph_calls = 0;
    int get_morph_calls = 0;
    UeFName last_morph_fn{};
    float last_morph_weight = -1.0f;
    bool last_remove_zero = false;
    int link_layer_calls = 0;
    int unlink_layer_calls = 0;
    int get_socket_transform_calls = 0;
    UeFName last_socket_fn{};
    std::unordered_map<int32_t, float> live_morph_curves;
};
static MorphAuditPeState* g_morph_audit_st = nullptr;

static void MorphAuditProcessEvent(void* /*obj*/, void* ufunc, void* params) {
    auto* st = g_morph_audit_st;
    if (!st || !st->refl || !ufunc) return;
    const std::string fn = st->refl->GetObjectName(ufunc);
    if (fn == "GetNumMaterials" && params) {
        const int32_t n = st->slot2_mat ? 3 : 2;
        std::memcpy(params, &n, 4);
    } else if (fn == "GetMaterial" && params) {
        int32_t idx = 0;
        std::memcpy(&idx, params, 4);
        void* mat = (idx == 0) ? st->slot0_mat : ((idx == 1) ? st->slot1_mat : ((idx == 2) ? st->slot2_mat : nullptr));
        std::memcpy(static_cast<uint8_t*>(params) + 8, &mat, sizeof(void*));
    } else if (fn == "SetMorphTarget" && params) {
        ++st->set_morph_calls;
        UeFName mfn{};
        float val = 0.0f;
        uint8_t rem = 0;
        std::memcpy(&mfn, params, sizeof(UeFName));
        std::memcpy(&val, static_cast<uint8_t*>(params) + 8, sizeof(float));
        std::memcpy(&rem, static_cast<uint8_t*>(params) + 12, 1);
        st->last_morph_fn = mfn;
        st->last_morph_weight = val;
        st->last_remove_zero = (rem != 0);
        if (st->last_remove_zero && std::fabs(val) <= 1e-5f) {
            st->live_morph_curves.erase(mfn.comparison_index);
        } else {
            st->live_morph_curves[mfn.comparison_index] = val;
        }
    } else if (fn == "GetMorphTarget" && params) {
        ++st->get_morph_calls;
        UeFName mfn{};
        std::memcpy(&mfn, params, sizeof(UeFName));
        float out_v = 0.0f;
        if (auto it = st->live_morph_curves.find(mfn.comparison_index); it != st->live_morph_curves.end()) {
            out_v = it->second;
        }
        std::memcpy(static_cast<uint8_t*>(params) + 8, &out_v, sizeof(float));
    } else if (fn == "GetPostProcessInstance" && params) {
        std::memcpy(params, &st->pp_inst, sizeof(void*));
    } else if (fn == "LinkAnimClassLayers") {
        ++st->link_layer_calls;
    } else if (fn == "UnlinkAnimClassLayers") {
        ++st->unlink_layer_calls;
    } else if (fn == "GetSocketTransform" && params) {
        ++st->get_socket_transform_calls;
        std::memcpy(&st->last_socket_fn, params, sizeof(UeFName));
        // Write valid double FTransform at +16 (identity rotation, translation (10,20,30))
        double tr[12] = {0.0, 0.0, 0.0, 1.0, 10.0, 20.0, 30.0, 0.0, 1.0, 1.0, 1.0, 0.0};
        std::memcpy(static_cast<uint8_t*>(params) + 16, tr, sizeof(tr));
    }
}

void TestMorphZeroScanUsageFlagsPpabpAdoptAndRosyNum89() {
    // 1) UE 5.4 LiveBridge audit:
    //    - Child mod MI (UsageFlags=0, bOverride=0) inherits parent UsageFlags (0x01000001) + sets 0x20 -> 0x01000021
    //      while keeping bOverride_UsageFlags == 0!
    //    - Explicit-override MI (bOverride=0x01, UsageFlags=0x01) gets UsageFlags=0x01000021 & bOverride=0x21!
    //    - Component bDisableMorphTarget=1 is cleared preserving sibling bits & restored cleanly!
    //    - Direct USkeletalMesh::MorphTargets resolves exact UMorphTarget FName (zero GNames scan),
    //      passes bRemoveZeroWeight=true on 0.0f, skips non-existent morphs (0 ProcessEvents)!
    //    - Direct FReferenceSkeleton resolves Bone_Dildo_01 FName in ProjectBoneToScreenInSpace!
    //    - CreateSecondaryAnimInstance adopts already-active baked PPABP with 0 LinkAnimClassLayers
    //      and DestroySecondaryAnimInstance issues 0 UnlinkAnimClassLayers!
    {
        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        prof.skinned_mesh_asset = 0x240u;
        FakeUe54Memory mem;

        const size_t item_sz = prof.fuobject_item_size;
        void* gobj_chunk = mem.AllocBlob(128 * item_sz);
        void** chunk_table = static_cast<void**>(mem.AllocBlob(sizeof(void*) * 2));
        chunk_table[0] = gobj_chunk;
        void* gobj_array = mem.AllocBlob(0x40);
        FakeUe54Memory::Put<void**>(gobj_array, prof.gobjects_objects_ptr, chunk_table);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_chunks, 1);

        int32_t next_idx = 0;
        auto reg_obj = [&](void* o) {
            const int32_t idx = next_idx++;
            FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
            uint8_t* item = static_cast<uint8_t*>(gobj_chunk) + static_cast<size_t>(idx) * item_sz;
            FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
            FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
            FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 2000 + idx);
            FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, next_idx);
        };

        const uint32_t payload_off = prof.fprop_offset_internal + 0x2Cu;
        void* cls_class = mem.MakeObject(prof, nullptr, nullptr, "Class", 0x100);
        FakeUe54Memory::Put<void*>(cls_class, prof.uobj_class, cls_class);

        // FSkeletalMeshLODInfo struct with SkinCacheUsage
        void* st_lod = mem.MakeObject(prof, nullptr, nullptr, "SkeletalMeshLODInfo");
        void* p_lod_scu = mem.MakeProp(prof, "SkinCacheUsage", 0x10, 1, 0, nullptr, "EnumProperty");
        FakeUe54Memory::Put<void*>(st_lod, prof.ustruct_child_properties, p_lod_scu);

        // USkeletalMesh class with LODInfo (+0x80), MorphTargets (+0xA0), PostProcessAnimBlueprint (+0x160)
        void* cls_skmesh = mem.MakeObject(prof, nullptr, nullptr, "SkeletalMesh");
        void* p_lod_inner = mem.MakeProp(prof, "LODInfo_Inner", 0, 0x40, 0, nullptr, "StructProperty");
        FakeUe54Memory::Put<void*>(p_lod_inner, payload_off, st_lod);
        void* p_lod_arr = mem.MakeProp(prof, "LODInfo", 0x80, 16, 0, nullptr, "ArrayProperty");
        FakeUe54Memory::Put<uint32_t>(p_lod_arr, payload_off + 0u, 0u);
        FakeUe54Memory::Put<void*>(p_lod_arr, payload_off + 8u, p_lod_inner);

        void* p_mt_inner = mem.MakeProp(prof, "MorphTargets_Inner", 0, 8, 0, nullptr, "ObjectProperty");
        void* p_mt_arr = mem.MakeProp(prof, "MorphTargets", 0xA0, 16, 0, p_lod_arr, "ArrayProperty");
        FakeUe54Memory::Put<uint32_t>(p_mt_arr, payload_off + 0u, 0u);
        FakeUe54Memory::Put<void*>(p_mt_arr, payload_off + 8u, p_mt_inner);
        void* p_pp_bp = mem.MakeProp(prof, "PostProcessAnimBlueprint", 0x160, 8, 0, p_mt_arr, "ObjectProperty");
        FakeUe54Memory::Put<void*>(cls_skmesh, prof.ustruct_child_properties, p_pp_bp);

        // UMaterial + SilverPalace BasePropertyOverrides + UMaterialInstanceConstant + UMaterialInstanceDynamic
        void* cls_mat = mem.MakeObject(prof, nullptr, nullptr, "Material");
        void* p_used_mt = mem.MakeProp(prof, "bUsedWithMorphTargets", 0x90, 1, 0, nullptr, "BoolProperty");
        FakeUe54Memory::Put<uint8_t>(p_used_mt, payload_off + 0u, 1u);
        FakeUe54Memory::Put<uint8_t>(p_used_mt, payload_off + 1u, 0u);
        FakeUe54Memory::Put<uint8_t>(p_used_mt, payload_off + 2u, 0x08u);
        FakeUe54Memory::Put<uint8_t>(p_used_mt, payload_off + 3u, 0x08u);
        void* p_used_sk = mem.MakeProp(prof, "bUsedWithSkeletalMesh", 0x90, 1, 0, p_used_mt, "BoolProperty");
        FakeUe54Memory::Put<uint8_t>(p_used_sk, payload_off + 0u, 1u);
        FakeUe54Memory::Put<uint8_t>(p_used_sk, payload_off + 1u, 0u);
        FakeUe54Memory::Put<uint8_t>(p_used_sk, payload_off + 2u, 0x01u);
        FakeUe54Memory::Put<uint8_t>(p_used_sk, payload_off + 3u, 0x01u);
        void* p_used_sm = mem.MakeProp(prof, "bUsedWithStaticMesh", 0x90, 1, 0, p_used_sk, "BoolProperty");
        FakeUe54Memory::Put<uint8_t>(p_used_sm, payload_off + 0u, 1u);
        FakeUe54Memory::Put<uint8_t>(p_used_sm, payload_off + 1u, 0u);
        FakeUe54Memory::Put<uint8_t>(p_used_sm, payload_off + 2u, 0x10u);
        FakeUe54Memory::Put<uint8_t>(p_used_sm, payload_off + 3u, 0x10u);
        void* p_uwarn = mem.MakeProp(prof, "UsageFlagWarnings", 0xA0, 4, 0, p_used_sm, "UInt32Property");
        FakeUe54Memory::Put<void*>(cls_mat, prof.ustruct_child_properties, p_uwarn);
        FakeUe54Memory::Put<int32_t>(cls_mat, prof.ustruct_properties_size, 0xC0);

        void* st_bpo = mem.MakeObject(prof, nullptr, nullptr, "MaterialInstanceBasePropertyOverrides");
        void* p_uf = mem.MakeProp(prof, "UsageFlags", 0x08, 4, 0, nullptr, "UInt32Property");
        void* p_ov = mem.MakeProp(prof, "bOverride_UsageFlags", 0x04, 4, 0, p_uf, "UInt32Property");
        FakeUe54Memory::Put<void*>(st_bpo, prof.ustruct_child_properties, p_ov);
        FakeUe54Memory::Put<int32_t>(st_bpo, prof.ustruct_properties_size, 0x10);

        // Realistic UE 5.4 UMaterialInstance layout:
        //   +0x60: Parent
        //   +0x70: bOverrideSubsurfaceProfile (Window 1 start)
        //   +0x74: decoy 4-byte bool/enum word (0x01000001 on Skin, 0x01000000 on Gems!)
        //   +0x80: NON-UPROPERTY cached uint32 UsageFlags (populated by UpdateOverridableBaseProperties!)
        //   +0x90: ScalarParameterValues (Window 1 end)
        //   +0xB0: BasePropertyOverrides (size 0x10: +0xB4 bOverride_UsageFlags, +0xB8 UsageFlags)
        //   +0xD0: StaticParametersRuntime (Window 2 end)
        void* cls_mic = mem.MakeObject(prof, nullptr, nullptr, "MaterialInstanceConstant");
        void* p_sp_rt = mem.MakeProp(prof, "StaticParametersRuntime", 0xD0, 16, 0, nullptr, "StructProperty");
        void* p_bpo = mem.MakeProp(prof, "BasePropertyOverrides", 0xB0, 0x10, 0, p_sp_rt, "StructProperty");
        FakeUe54Memory::Put<void*>(p_bpo, payload_off, st_bpo);
        void* p_sc_arr = mem.MakeProp(prof, "ScalarParameterValues", 0x90, 16, 0, p_bpo, "ArrayProperty");
        void* p_ov_ssp = mem.MakeProp(prof, "bOverrideSubsurfaceProfile", 0x70, 1, 0, p_sc_arr, "BoolProperty");
        void* p_parent = mem.MakeProp(prof, "Parent", 0x60, 8, 0, p_ov_ssp, "ObjectProperty");
        FakeUe54Memory::Put<void*>(cls_mic, prof.ustruct_child_properties, p_parent);
        FakeUe54Memory::Put<int32_t>(cls_mic, prof.ustruct_properties_size, 0x100);

        // UMaterialInstanceDynamic subclass inheriting exact same UMaterialInstance layout
        void* cls_mid = mem.MakeObject(prof, nullptr, nullptr, "MaterialInstanceDynamic");
        FakeUe54Memory::Put<void*>(cls_mid, prof.ustruct_super, cls_mic);
        FakeUe54Memory::Put<int32_t>(cls_mid, prof.ustruct_properties_size, 0x110);

        // USkeletalMeshComponent class with SkinCacheUsage (+0x280) + bDisableMorphTarget (+0x2A0 bit 2 = 0x04)
        void* cls_comp = mem.MakeObject(prof, nullptr, nullptr, "SkeletalMeshComponent");
        void* p_cscu = mem.MakeProp(prof, "SkinCacheUsage", 0x280, 16, 0, nullptr, "ArrayProperty");
        void* p_dmt = mem.MakeProp(prof, "bDisableMorphTarget", 0x2A0, 1, 0, p_cscu, "BoolProperty");
        FakeUe54Memory::Put<uint8_t>(p_dmt, payload_off + 0u, 1u);
        FakeUe54Memory::Put<uint8_t>(p_dmt, payload_off + 1u, 0u);
        FakeUe54Memory::Put<uint8_t>(p_dmt, payload_off + 2u, 0x04u);
        FakeUe54Memory::Put<uint8_t>(p_dmt, payload_off + 3u, 0x04u);
        FakeUe54Memory::Put<void*>(cls_comp, prof.ustruct_child_properties, p_dmt);

        // Functions on USkeletalMeshComponent (NO SetOverridePostProcessAnimBP, matching Silver Palace!)
        void* p_gnm_r = mem.MakeProp(prof, "ReturnValue", 0, 4, 0x480ULL, nullptr, "IntProperty");
        void* fn_gnm = mem.MakeFunction(prof, cls_comp, "GetNumMaterials", p_gnm_r, 4);
        void* p_gm_r = mem.MakeProp(prof, "ReturnValue", 8, 8, 0x480ULL, nullptr, "ObjectProperty");
        void* p_gm_i = mem.MakeProp(prof, "ElementIndex", 0, 4, 0x80ULL, p_gm_r, "IntProperty");
        void* fn_gm = mem.MakeFunction(prof, cls_comp, "GetMaterial", p_gm_i, 16, fn_gnm);
        void* p_sm_rz = mem.MakeProp(prof, "bRemoveZeroWeight", 12, 1, 0x80ULL, nullptr, "BoolProperty");
        void* p_sm_v = mem.MakeProp(prof, "Value", 8, 4, 0x80ULL, p_sm_rz, "FloatProperty");
        void* p_sm_n = mem.MakeProp(prof, "MorphTargetName", 0, 8, 0x80ULL, p_sm_v, "NameProperty");
        void* fn_sm = mem.MakeFunction(prof, cls_comp, "SetMorphTarget", p_sm_n, 16, fn_gm);
        void* p_gmv_r = mem.MakeProp(prof, "ReturnValue", 8, 4, 0x480ULL, nullptr, "FloatProperty");
        void* p_gmv_n = mem.MakeProp(prof, "MorphTargetName", 0, 8, 0x80ULL, p_gmv_r, "NameProperty");
        void* fn_gmv = mem.MakeFunction(prof, cls_comp, "GetMorphTarget", p_gmv_n, 16, fn_sm);
        void* p_gpp_r = mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL, nullptr, "ObjectProperty");
        void* fn_gpp = mem.MakeFunction(prof, cls_comp, "GetPostProcessInstance", p_gpp_r, 8, fn_gmv);
        void* p_lnk_c = mem.MakeProp(prof, "InClass", 0, 8, 0x80ULL, nullptr, "ClassProperty");
        void* fn_lnk = mem.MakeFunction(prof, cls_comp, "LinkAnimClassLayers", p_lnk_c, 8, fn_gpp);
        void* p_ulnk_c = mem.MakeProp(prof, "InClass", 0, 8, 0x80ULL, nullptr, "ClassProperty");
        void* fn_ulnk = mem.MakeFunction(prof, cls_comp, "UnlinkAnimClassLayers", p_ulnk_c, 8, fn_lnk);
        void* p_gst_r = mem.MakeProp(prof, "ReturnValue", 16, 96, 0x480ULL, nullptr, "StructProperty");
        void* p_gst_s = mem.MakeProp(prof, "TransformSpace", 8, 1, 0x80ULL, p_gst_r, "ByteProperty");
        void* p_gst_n = mem.MakeProp(prof, "InSocketName", 0, 8, 0x80ULL, p_gst_s, "NameProperty");
        void* fn_gst = mem.MakeFunction(prof, cls_comp, "GetSocketTransform", p_gst_n, 112, fn_ulnk);
        FakeUe54Memory::Put<void*>(cls_comp, prof.ustruct_children, fn_gst);

        // Material chains:
        //   Slot 0: MI_rosy_interact_10_Skin01_A (bpo=0, ov=0, cached_uf=0x01000001)
        //        -> MI_RosyDefault_C_Skin01_A (bpo=0x01000001, ov=0, cached_uf=0x01000001, decoy@+0x74=0x01000001)
        //        -> M_Skin (bUsedWithMorphTargets=0, UsageFlagWarnings=0x20)
        //   Slot 1: MI_ExplicitOv (bpo=0x01, ov=0x01, cached_uf=0x01) -> M_Skin
        //   Slot 2: MI_RosyDefault_C_Body01_A01 (bpo=0x01000001, cached_uf=0x01000001)
        //        -> MIT_CharacterPBR_CharacterGems (stale cooked bpo=0x01400001, ov=0, runtime cached_uf=0x01000001 inherited from M_Skin!)
        //        -> M_Skin (mirrors exact live Silver Palace spf.log layout with BlendMode=1 decoy at +0x7C!)
        void* m_skin = mem.MakeObject(prof, cls_mat, nullptr, "M_Skin", 0x100);
        FakeUe54Memory::Put<uint8_t>(m_skin, 0x90, 0xD5u); // bit0=1(Skel), bit3=0(Morph), bit4=1(Static)
        FakeUe54Memory::Put<uint32_t>(m_skin, 0xA0, 0x20u); // Prior MATUSAGE_MorphTargets warning cached!

        void* mi_parent = mem.MakeObject(prof, cls_mic, nullptr, "MI_RosyDefault_C_Skin01_A", 0x100);
        FakeUe54Memory::Put<void*>(mi_parent, 0x60, m_skin);
        FakeUe54Memory::Put<uint32_t>(mi_parent, 0x74, 0x01000001u); // Decoy 4-bool word!
        FakeUe54Memory::Put<uint32_t>(mi_parent, 0x7C, 0x00000001u); // BlendMode=BLEND_Masked decoy!
        FakeUe54Memory::Put<uint32_t>(mi_parent, 0x80, 0x01000001u); // True non-UPROPERTY CachedUsageFlags!
        FakeUe54Memory::Put<uint32_t>(mi_parent, 0xB4, 0u);
        FakeUe54Memory::Put<uint32_t>(mi_parent, 0xB8, 0x01000001u);

        void* mi_child = mem.MakeObject(prof, cls_mic, nullptr, "MI_rosy_interact_10_Skin01_A", 0x100);
        FakeUe54Memory::Put<void*>(mi_child, 0x60, mi_parent);
        FakeUe54Memory::Put<uint32_t>(mi_child, 0x74, 0x01000001u);
        FakeUe54Memory::Put<uint32_t>(mi_child, 0x7C, 0x00000001u);
        FakeUe54Memory::Put<uint32_t>(mi_child, 0x80, 0x01000001u); // Inherited at PostLoad
        FakeUe54Memory::Put<uint32_t>(mi_child, 0xB4, 0u);
        FakeUe54Memory::Put<uint32_t>(mi_child, 0xB8, 0u); // Stock UE5 cooked child MI!

        void* mi_ov = mem.MakeObject(prof, cls_mic, nullptr, "MI_ExplicitOv", 0x100);
        FakeUe54Memory::Put<void*>(mi_ov, 0x60, m_skin);
        FakeUe54Memory::Put<uint32_t>(mi_ov, 0x7C, 0x00000001u);
        FakeUe54Memory::Put<uint32_t>(mi_ov, 0x80, 0x01u);
        FakeUe54Memory::Put<uint32_t>(mi_ov, 0xB4, 0x01u); // Explicit non-zero bOverride_UsageFlags!
        FakeUe54Memory::Put<uint32_t>(mi_ov, 0xB8, 0x01u);

        void* mi_gems = mem.MakeObject(prof, cls_mic, nullptr, "MIT_CharacterPBR_CharacterGems", 0x100);
        FakeUe54Memory::Put<void*>(mi_gems, 0x60, m_skin);
        FakeUe54Memory::Put<uint32_t>(mi_gems, 0x74, 0x01000000u); // Breaks decoy match!
        FakeUe54Memory::Put<uint32_t>(mi_gems, 0x7C, 0x00000001u);
        FakeUe54Memory::Put<uint32_t>(mi_gems, 0x80, 0x01000001u); // Inherited from M_Skin despite stale cooked bpo=0x01400001!
        FakeUe54Memory::Put<uint32_t>(mi_gems, 0xB4, 0u);
        FakeUe54Memory::Put<uint32_t>(mi_gems, 0xB8, 0x01400001u);

        void* mi_body_a01 = mem.MakeObject(prof, cls_mic, nullptr, "MI_RosyDefault_C_Body01_A01", 0x100);
        FakeUe54Memory::Put<void*>(mi_body_a01, 0x60, mi_gems);
        FakeUe54Memory::Put<uint32_t>(mi_body_a01, 0x74, 0x01000000u);
        FakeUe54Memory::Put<uint32_t>(mi_body_a01, 0x7C, 0x00000001u);
        FakeUe54Memory::Put<uint32_t>(mi_body_a01, 0x80, 0x01000001u); // Exact live Silver Palace spf.log state!
        FakeUe54Memory::Put<uint32_t>(mi_body_a01, 0xB4, 0u);
        FakeUe54Memory::Put<uint32_t>(mi_body_a01, 0xB8, 0x01000001u);

        // Late-created UMaterialInstanceDynamic swapped into Slot 0 AFTER initial OnRegister bind!
        void* late_mid = mem.MakeObject(prof, cls_mid, nullptr, "MaterialInstanceDynamic_99", 0x110);
        FakeUe54Memory::Put<void*>(late_mid, 0x60, mi_child);
        FakeUe54Memory::Put<uint32_t>(late_mid, 0x74, 0x01000001u);
        FakeUe54Memory::Put<uint32_t>(late_mid, 0x80, 0x01000001u); // Unpatched cached UsageFlags!
        FakeUe54Memory::Put<uint32_t>(late_mid, 0xB4, 0u);
        FakeUe54Memory::Put<uint32_t>(late_mid, 0xB8, 0u);

        // Baked PPABP class & live instance
        void* pkg_pp = mem.MakeObject(prof, cls_class, nullptr, "/Game/SPF/Rosy/ABP_Rosy_Interact_PP", 0x80);
        void* cls_pp = mem.MakeObject(prof, cls_class, pkg_pp, "ABP_Rosy_Interact_PP_C", 0x100);
        void* pp_inst = mem.MakeObject(prof, cls_pp, nullptr, "ABP_Rosy_Interact_PP_Inst", 0x100);

        // UMorphTarget objects on USkeletalMesh::MorphTargets
        void* cls_mt = mem.MakeObject(prof, nullptr, nullptr, "MorphTarget", 0x80);
        void* mt_vag = mem.MakeObject(prof, cls_mt, nullptr, "VaginaOpen", 0x80);
        void* mt_anus = mem.MakeObject(prof, cls_mt, nullptr, "AnusOpen", 0x80);
        void** mt_arr_mem = static_cast<void**>(mem.AllocBlob(sizeof(void*) * 2));
        mt_arr_mem[0] = mt_vag;
        mt_arr_mem[1] = mt_anus;

        // FReferenceSkeleton at +0xB8 (between MorphTargets +0xA0 and PostProcessAnimBlueprint +0x160)
        struct RawMeshBoneInfo { UeFName name; int32_t parent_idx; };
        struct RawTArrayHdr { const void* data; int32_t num; int32_t max_n; };
        const UeFName fn_root = mem.AllocName("root");
        const UeFName fn_pelvis = mem.AllocName("pelvis");
        const UeFName fn_dildo = mem.AllocName("Bone_Dildo_01");
        alignas(16) RawMeshBoneInfo bones[3] = {
            {fn_root, -1},
            {fn_pelvis, 0},
            {fn_dildo, 1},
        };
        alignas(16) uint8_t dummy_poses[3 * 96]{};

        void* lod_mem = mem.AllocBlob(0x40);
        FakeUe54Memory::Put<uint8_t>(lod_mem, 0x10, 0u);
        void* sk_rosy = mem.MakeObject(prof, cls_skmesh, nullptr, "SK_RosyDefault_C_Body01", 0x200);
        FakeUe54Memory::Put<UeTArray<uint8_t>>(sk_rosy, 0x80, {static_cast<uint8_t*>(lod_mem), 1, 1});
        FakeUe54Memory::Put<UeTArray<void*>>(sk_rosy, 0xA0, {mt_arr_mem, 2, 2});
        FakeUe54Memory::Put<RawTArrayHdr>(sk_rosy, 0xB8, {bones, 3, 3});
        FakeUe54Memory::Put<RawTArrayHdr>(sk_rosy, 0xC8, {dummy_poses, 3, 3});
        FakeUe54Memory::Put<RawTArrayHdr>(sk_rosy, 0xD8, {bones, 3, 3});
        FakeUe54Memory::Put<RawTArrayHdr>(sk_rosy, 0xE8, {dummy_poses, 3, 3});
        FakeUe54Memory::Put<void*>(sk_rosy, 0x160, cls_pp);

        // Component with bDisableMorphTarget = 1 (0x04) + sibling bits 0xB2 -> 0xB6
        void* comp = mem.MakeObject(prof, cls_comp, nullptr, "RosyAuditComp", 0x300);
        FakeUe54Memory::Put<void*>(comp, prof.skinned_mesh_asset, sk_rosy);
        FakeUe54Memory::Put<uint8_t>(comp, 0x2A0, 0xB6u);

        for (void* o : {cls_class, st_lod, cls_skmesh, cls_mat, st_bpo, cls_mic, cls_mid, cls_comp, m_skin,
                        mi_parent, mi_child, mi_ov, mi_gems, mi_body_a01, late_mid, pkg_pp, cls_pp, pp_inst,
                        cls_mt, mt_vag, mt_anus, sk_rosy, comp}) {
            reg_obj(o);
        }
        mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 128);

        SpfUe54LiveBridge bridge;
        Ue54SymbolTable syms{};
        syms.gnames = &mem.name_pool;
        syms.gobjects = gobj_array;
        syms.process_event = &MorphAuditProcessEvent;
        bridge.Configure(prof, syms);

        MorphAuditPeState st{};
        st.refl = &bridge.Reflection();
        st.slot0_mat = mi_child;
        st.slot1_mat = mi_ov;
        st.slot2_mat = mi_body_a01;
        st.pp_inst = pp_inst;
        g_morph_audit_st = &st;

        const UeComponentHandle ch = reinterpret_cast<UeComponentHandle>(comp);
        bridge.RegisterTrackedComponent(ch);

        // 1a) Initial bind (OnRegister) discovers non-UPROPERTY CachedUsageFlags (+0x80, rejecting +0x74 decoy!)
        //     and unlocks BasePropertyOverrides.UsageFlags, CachedUsageFlags, bUsedWithMorphTargets, UsageFlagWarnings!
        bridge.EnsureMorphTargetCompatible(ch);
        const uint32_t child_uf = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_child) + 0xB8);
        const uint32_t child_ov = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_child) + 0xB4);
        const uint32_t child_cuf = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_child) + 0x80);
        const uint32_t parent_decoy = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_parent) + 0x74);
        const uint32_t parent_cuf = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_parent) + 0x80);
        const uint32_t ov_uf = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_ov) + 0xB8);
        const uint32_t ov_ov = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_ov) + 0xB4);
        const uint32_t ov_cuf = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_ov) + 0x80);
        const uint32_t gems_cuf = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_gems) + 0x80);
        const uint32_t base_warn_after = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m_skin) + 0xA0);
        const uint8_t comp_dmt_after = *(static_cast<uint8_t*>(comp) + 0x2A0);
        Check(child_uf == 0x01000021u && child_ov == 0u && child_cuf == 0x01000021u &&
                  parent_cuf == 0x01000021u && gems_cuf == 0x01400021u && parent_decoy == 0x01000001u,
              "morph_audit_cached_usage_flags_autodiscovered_rejects_decoy_and_unlocks_chain");
        Check(ov_uf == 0x01000021u && ov_ov == 0x21u && ov_cuf == 0x01000021u && base_warn_after == 0u,
              "morph_audit_explicit_override_mi_and_usage_warnings_unlocked");
        Check(comp_dmt_after == 0xB2u,
              "morph_audit_clears_bDisableMorphTarget_preserving_sibling_bitfield");

        // 1a-2) Simulate Silver Palace swapping Slot 0 to a brand-new UMaterialInstanceDynamic AFTER OnRegister!
        //       First non-zero SetMorphTargetWeight MUST re-check live slots and unlock late_mid's CachedUsageFlags!
        st.slot0_mat = late_mid;
        bridge.SetMorphTargetWeight(ch, "VaginaOpen", 0.65f);
        const uint32_t mid_bpo = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(late_mid) + 0xB8);
        const uint32_t mid_cuf = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(late_mid) + 0x80);
        const uint32_t mid_decoy = *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(late_mid) + 0x74);
        const UeFName expected_vag_fn = bridge.Reflection().GetObjectFName(mt_vag);
        Check(mid_bpo == 0x01000021u && mid_cuf == 0x01000021u && mid_decoy == 0x01000001u,
              "morph_audit_late_mid_unlocked_on_first_nonzero_morph_write");
        Check(st.set_morph_calls == 1 && st.get_morph_calls == 1 &&
                  st.last_morph_fn.comparison_index == expected_vag_fn.comparison_index &&
                  std::fabs(st.last_morph_weight - 0.65f) < 1e-4f && !st.last_remove_zero,
              "morph_audit_direct_mesh_morph_fname_and_first_call_readback");

        // 1b) Returning to 0.0f passes bRemoveZeroWeight=true; missing morph issues 0 ProcessEvent calls!
        bridge.SetMorphTargetWeight(ch, "VaginaOpen", 0.0f);
        Check(st.set_morph_calls == 2 && st.last_remove_zero && st.live_morph_curves.empty(),
              "morph_audit_zero_weight_sets_bRemoveZeroWeight_true");
        bridge.SetMorphTargetWeight(ch, "NonExistentMorph", 0.5f);
        Check(st.set_morph_calls == 2,
              "morph_audit_missing_morph_on_mesh_skips_gnames_scan_and_pe");

        // 1c) RestoreMorphTargetCompatMemoryOnly reverts child MI, CachedUsageFlags, late MID, UsageFlagWarnings & bDisableMorphTarget!
        bridge.RestoreMorphTargetCompatMemoryOnly();
        Check(*reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_child) + 0xB8) == 0u &&
                  *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_child) + 0xB4) == 0u &&
                  *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_child) + 0x80) == 0x01000001u &&
                  *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_parent) + 0x80) == 0x01000001u &&
                  *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_gems) + 0x80) == 0x01000001u &&
                  *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_parent) + 0x7C) == 0x00000001u &&
                  *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(late_mid) + 0x80) == 0x01000001u &&
                  *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(late_mid) + 0xB8) == 0u &&
                  *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_ov) + 0xB8) == 0x01u &&
                  *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_ov) + 0xB4) == 0x01u &&
                  *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mi_ov) + 0x80) == 0x01u &&
                  *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m_skin) + 0xA0) == 0x20u &&
                  *(static_cast<uint8_t*>(comp) + 0x2A0) == 0xB6u,
              "morph_audit_memory_restore_reverts_child_mi_cached_uf_late_mid_and_bDisableMorphTarget");

        // 1d) Direct RefSkeleton Bone_Dildo_01 FName resolution in ProjectBoneToScreenInSpace!
        BoneScreenProjection proj{};
        bridge.ProjectBoneToScreenInSpace(ch, "Bone_Dildo_01", {0.0f, 4.5f, 0.0f}, "bone", proj);
        Check(st.get_socket_transform_calls == 1 &&
                  st.last_socket_fn.comparison_index == fn_dildo.comparison_index,
              "morph_audit_refskeleton_bone_fname_zero_gnames_scan");

        // 1e) CreateSecondaryAnimInstance adopts already-active baked PPABP with 0 LinkAnimClassLayers!
        const UeAnimInstanceHandle hpp = bridge.CreateSecondaryAnimInstance(
            ch, "/Game/SPF/Rosy/ABP_Rosy_Interact_PP.ABP_Rosy_Interact_PP_C");
        Check(hpp == reinterpret_cast<UeAnimInstanceHandle>(cls_pp) && st.link_layer_calls == 0,
              "morph_audit_ppabp_fast_adoption_skips_link_anim_class_layers");
        bridge.DestroySecondaryAnimInstance(ch, hpp);
        Check(st.unlink_layer_calls == 0,
              "morph_audit_destroy_adopted_ppabp_skips_unlink_anim_class_layers");

        g_morph_audit_st = nullptr;
    }

    // 2) Full Rosy_Interact NumPad 8 & NumPad 9 simulation:
    //    - Fresh bind skips 0.0f morph writes (0 SetMorphTargetWeight calls!)
    //    - NumPad 8 shows Slot 18, hides Slot 15, steps SpringDildoDepth -> VaginaOpen > 0.25 & SpfDildoPos!
    //    - NumPad 9 sets $anim_playing == 1.0 IMMEDIATELY on frame 0 (before any tick!) and is idempotent;
    //      immediate double-tap NumPad 9 stops cleanly; active auto-piston drives VaginaOpen & SpfDildoPos!
    {
        const std::string rosy_ini = R"(
[Mod]
id=rosy_audit
name=Rosy Audit
type=mod

[TargetMesh]
meshes=/Game/ArtRes/CharRes/Hero/Rosy/Default/Role/Meshes/Combat/SK_RosyDefault_C_Body01

[ParameterInteractEnabled]
variable=$interact_enabled
type=bool
default=true

[ParameterDildoActive]
variable=$dildo_active
type=bool
default=false

[ParameterAutoSpeed]
variable=$auto_speed
type=float
default=1.0
min=0.2
max=3.0

[ParameterAnimDepth]
variable=$anim_depth
type=float
default=0.0
min=0.0
max=1.2

[ParameterAnimPlaying]
variable=$anim_playing
type=float
default=0.0
min=0.0
max=1.0

[ActionToggleDildo]
code=
    if (($dildo_active > 0.5) || ($anim_playing > 0.5))
        stop DildoAuto
        $dildo_active = 0
    else
        $dildo_active = 1
    endif

[KeyToggleDildo]
key=NumPad8
trigger=press
action=ToggleDildo

[ActionToggleAutoPiston]
code=
    if ($anim_playing > 0.5)
        stop DildoAuto
        $dildo_active = 0
    else
        $dildo_active = 1
        play DildoAuto
    endif

[KeyToggleAutoPiston]
key=NumPad9
trigger=press
action=ToggleAutoPiston

[SectionDildo]
sections=18
visible=$interact_enabled && (($dildo_active > 0.5) || ($anim_playing > 0.5))

[SectionPanty]
sections=15
visible=!($interact_enabled && (($dildo_active > 0.5) || ($anim_playing > 0.5)))

[AnimationDildoAuto]
mode=morph
duration=8.0
speed_variable=$auto_speed
loop=true
when=$interact_enabled
track.0=$anim_depth
track.0.keys=0.0:0.0, 0.1:0.5, 0.5:0.9, 1.0:0.0
track.1=$anim_playing
track.1.keys=0.0:1.0, 1.0:1.0

[ParameterDepthSignal]
variable=$depth_signal
value=lerp(0.35 * ($dildo_active > 0.5), $anim_depth, $anim_playing > 0.5)

[SpringDildoDepth]
variable=$depth_out
input=$depth_signal
stiffness=240
damping=17
initial=0.0
min=0.0
max=1.25

[MorphVaginaOpen]
channel=VaginaOpen
value=clamp($depth_out * 0.78, 0.0, 1.0)

[MorphAnusOpen]
channel=AnusOpen
value=clamp(max(0.0, $depth_out - 0.55) * 0.45, 0.0, 1.0)

[AnimVarDildoPos]
property=SpfDildoPos
when=$interact_enabled && (($dildo_active > 0.5) || ($anim_playing > 0.5))
vector=0.0, 7.1 - $depth_out * 12.1, 0.0
)";

        IniDocument doc;
        ModProgram prog;
        Check(ParseIniText(rosy_ini, "rosy_audit.ini", doc), "rosy_num89_parse_ok");
        Check(CompileModProgramFromIni(doc, "", prog), "rosy_num89_compile_ok");

        SpfStateStore store;
        store.PublishGeneration({prog});
        const int ap_idx = prog.FindVar("$anim_playing");
        Check(ap_idx >= 0, "rosy_num89_has_anim_playing_var");

        struct RosyNum89Probe final : IUeEngineBackend {
            int morph_calls = 0;
            std::unordered_map<UeComponentHandle, std::unordered_map<int, bool>> section_vis;
            std::unordered_map<UeComponentHandle, std::unordered_map<std::string, float>> morph_weights;
            std::unordered_map<UeComponentHandle, std::unordered_map<std::string, std::array<float, 3>>> anim_vec_props;
            void SetMaterialSectionVisible(UeComponentHandle c, int, int sec, bool v) override {
                section_vis[c][sec] = v;
            }
            void SetMorphTargetWeight(UeComponentHandle c, const std::string& m, float w) override {
                ++morph_calls;
                morph_weights[c][m] = w;
            }
            void SetMaterialScalarParam(UeComponentHandle, int, const std::string&, float) override {}
            void SetAnimInstanceVectorProperty(
                UeComponentHandle c, const std::string& p, float x, float y, float z) override {
                anim_vec_props[c][p] = {x, y, z};
            }
            UeComponentHandle SpawnAndAttachMesh(
                UeComponentHandle, const std::string&, const std::string&, bool,
                const std::array<float, 9>&, const std::string&, const std::string&) override { return 0; }
            void SetAttachmentVisible(UeComponentHandle, bool) override {}
            void DestroyAttachment(UeComponentHandle) override {}
            void PlayAnimationAsset(UeComponentHandle, const std::string&, AnimPlayMode, bool, float) override {}
            void StopAnimationAsset(UeComponentHandle, const std::string&) override {}
            UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle, const std::string&) override { return 0; }
            void DestroySecondaryAnimInstance(UeComponentHandle, UeAnimInstanceHandle) override {}
            void ResetSecondaryDynamics(UeAnimInstanceHandle) override {}
        };

        RosyNum89Probe backend;
        SpfUeRuntime rt;
        rt.SetBackend(&backend);
        ExprEvalContext env{};

        const UeComponentHandle comp = 0x558900ULL;
        Check(rt.OnComponentMeshBound(
                  comp, "/Game/ArtRes/CharRes/Hero/Rosy/Default/Role/Meshes/Combat/SK_RosyDefault_C_Body01",
                  "SK_RosyDefault_C_Body01", EntitySource::World, false, false, store, env, true, 10),
              "rosy_num89_bind_ok");

        // Fresh bind must issue ZERO SetMorphTargetWeight calls when all morphs default to 0.0!
        Check(backend.morph_calls == 0 &&
                  !backend.section_vis[comp][18] && backend.section_vis[comp][15],
              "rosy_num89_fresh_bind_zero_morph_writes_and_default_sections");

        auto read_anim_playing = [&]() -> double {
            const auto* st = store.FindState("rosy_audit");
            return (st && ap_idx >= 0 && static_cast<size_t>(ap_idx) < st->effective.size())
                       ? st->effective[static_cast<size_t>(ap_idx)]
                       : -1.0;
        };

        SpfInputRouter router;
        router.SetWindowFocused(true);

        // NumPad 8 press #1 -> show Slot 18, hide Slot 15, spring drives VaginaOpen > 0.24!
        auto r1 = router.OnKeyEvent(0x68, true, 0, store, env);
        router.OnKeyEvent(0x68, false, 0, store, env);
        rt.ApplyCommands(r1.commands, store, env);
        Check(backend.section_vis[comp][18] && !backend.section_vis[comp][15],
              "rosy_num89_num8_press1_toggles_dildo_and_panty");
        std::vector<RuntimeCommand> step_cmds;
        for (int f = 0; f < 40; ++f) {
            step_cmds.clear();
            store.StepSpringsAndInteracts(1.0 / 60.0, env, &step_cmds);
            rt.ApplyCommands(step_cmds, store, env);
        }
        Check(backend.morph_weights[comp]["VaginaOpen"] > 0.24f &&
                  backend.anim_vec_props[comp]["SpfDildoPos"][1] < 4.0f,
              "rosy_num89_num8_spring_drives_vagina_morph_and_dildo_pos");

        // NumPad 8 press #2 -> hides Slot 18, restores Slot 15, morph decays back to 0!
        auto r2 = router.OnKeyEvent(0x68, true, 0, store, env);
        router.OnKeyEvent(0x68, false, 0, store, env);
        rt.ApplyCommands(r2.commands, store, env);
        Check(!backend.section_vis[comp][18] && backend.section_vis[comp][15],
              "rosy_num89_num8_press2_stows_dildo");
        for (int f = 0; f < 80; ++f) {
            step_cmds.clear();
            store.StepSpringsAndInteracts(1.0 / 60.0, env, &step_cmds);
            rt.ApplyCommands(step_cmds, store, env);
        }
        Check(backend.morph_weights[comp]["VaginaOpen"] < 0.02f,
              "rosy_num89_num8_press2_decays_vagina_morph_to_zero");

        // NumPad 9 press #1 -> $anim_playing == 1.0 IMMEDIATELY on frame 0 (0 ticks elapsed!)
        auto r3 = router.OnKeyEvent(0x69, true, 0, store, env);
        router.OnKeyEvent(0x69, false, 0, store, env);
        Check(read_anim_playing() > 0.99,
              "rosy_num89_num9_sets_anim_playing_immediately_on_frame0");
        // Verify idempotent duplicate SetAnimationPlaying(true) produces zero extra dirty cmds!
        std::vector<RuntimeCommand> dup_cmds;
        store.SetAnimationPlaying("rosy_audit", "DildoAuto", true, false, &dup_cmds, EventSource::Keyboard);
        Check(dup_cmds.empty(), "rosy_num89_play_anim_frame0_sampling_is_idempotent");
        rt.ApplyCommands(r3.commands, store, env);
        Check(backend.section_vis[comp][18] && !backend.section_vis[comp][15],
              "rosy_num89_num9_press1_shows_dildo");

        // Immediate second NumPad 9 press (0 ticks later!) sees $anim_playing > 0.5 and stops cleanly!
        auto r4 = router.OnKeyEvent(0x69, true, 0, store, env);
        router.OnKeyEvent(0x69, false, 0, store, env);
        rt.ApplyCommands(r4.commands, store, env);
        Check(read_anim_playing() < 0.01 && !backend.section_vis[comp][18],
              "rosy_num89_immediate_double_tap_num9_stops_cleanly");

        // Press NumPad 9 again and step curve + springs for 1.5s -> drives VaginaOpen > 0.35!
        auto r5 = router.OnKeyEvent(0x69, true, 0, store, env);
        router.OnKeyEvent(0x69, false, 0, store, env);
        rt.ApplyCommands(r5.commands, store, env);
        for (int f = 0; f < 90; ++f) {
            step_cmds.clear();
            store.StepCurveAnimations(1.0 / 60.0, env, step_cmds);
            store.StepSpringsAndInteracts(1.0 / 60.0, env, &step_cmds);
            rt.ApplyCommands(step_cmds, store, env);
        }
        Check(backend.morph_weights[comp]["VaginaOpen"] > 0.35f &&
                  backend.anim_vec_props[comp]["SpfDildoPos"][1] < 2.0f,
              "rosy_num89_auto_piston_drives_morph_and_anim_var");
    }
}

void TestPpabpLateSpawnAnimCacheAndLiveSlotGuard() {
    // 1) Stock UE 5.4 baked PPABP with PostProcessAnimInstance == nullptr (e.g. SceneNPCActor):
    //    - Initial AnimVar write caches main_ai while PostProcessAnimInstance is null (has_pp=false).
    //    - CreateSecondaryAnimInstance invokes SetAnimationMode(0, true) when baked_matches_mesh && pp==nullptr.
    //    - Subsequent AnimVar write sees the live PostProcessAnimInstance pointer change in O(1) (NO permanent lockout!)
    //      and writes SpfInteractAlpha directly into the newly spawned PPABP!
    {
        FakeUe54Memory mem;
        Ue54OffsetsProfile prof{};
        prof.skinned_mesh_asset = 0x100;

        const size_t item_sz = prof.fuobject_item_size;
        void* gobj_chunk = mem.AllocBlob(128 * item_sz);
        void** chunk_table = static_cast<void**>(mem.AllocBlob(sizeof(void*) * 2));
        chunk_table[0] = gobj_chunk;
        void* gobj_array = mem.AllocBlob(0x40);
        FakeUe54Memory::Put<void**>(gobj_array, prof.gobjects_objects_ptr, chunk_table);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_chunks, 1);

        int32_t next_idx = 0;
        auto reg_obj = [&](void* o) {
            const int32_t idx = next_idx++;
            FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
            uint8_t* item = static_cast<uint8_t*>(gobj_chunk) + static_cast<size_t>(idx) * item_sz;
            FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
            FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
            FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 3000 + idx);
            FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, next_idx);
        };

        void* cls_class = mem.MakeObject(prof, nullptr, nullptr, "Class", 0x100);
        FakeUe54Memory::Put<void*>(cls_class, prof.uobj_class, cls_class);
        void* cls_comp = mem.MakeObject(prof, cls_class, nullptr, "SkeletalMeshComponent", 0x120);
        void* cls_skmesh = mem.MakeObject(prof, cls_class, nullptr, "SkeletalMesh", 0x120);
        void* cls_main_ai = mem.MakeObject(prof, cls_class, nullptr, "ABP_PlotActor_Simple_C", 0x120);
        void* pkg_pp = mem.MakeObject(prof, cls_class, nullptr, "/Game/SPF/Rosy/ABP_Rosy_Interact_PP", 0x80);
        void* cls_pp = mem.MakeObject(prof, cls_class, pkg_pp, "ABP_Rosy_Interact_PP_C", 0x120);

        // Reflect PostProcessAnimInstance (+0x120), AnimScriptInstance (+0x128), AnimationMode (+0x130),
        // Silver Palace's bNeedInitPostProcessAnimInstance (+0x131 native bool), LinkedInstances (+0x140 TArray),
        // and LeaderPoseComponent (+0x150 TWeakObjectPtr)!
        const uint32_t pay = prof.fprop_offset_internal + 0x2Cu;
        void* p_leader_pose = mem.MakeProp(prof, "LeaderPoseComponent", 0x150, 8, 0, nullptr, "WeakObjectProperty");
        void* p_linked_insts = mem.MakeProp(prof, "LinkedInstances", 0x140, 16, 0, p_leader_pose, "ArrayProperty");
        void* p_need_init_pp = mem.MakeProp(prof, "bNeedInitPostProcessAnimInstance", 0x131, 1, 0, p_linked_insts, "BoolProperty");
        FakeUe54Memory::Put<uint8_t>(p_need_init_pp, pay + 0u, 1u);
        FakeUe54Memory::Put<uint8_t>(p_need_init_pp, pay + 1u, 0u);
        FakeUe54Memory::Put<uint8_t>(p_need_init_pp, pay + 2u, 0x01u);
        FakeUe54Memory::Put<uint8_t>(p_need_init_pp, pay + 3u, 0xFFu);
        void* p_anim_mode = mem.MakeProp(prof, "AnimationMode", 0x130, 1, 0, p_need_init_pp, "ByteProperty");
        void* p_main_inst = mem.MakeProp(prof, "AnimScriptInstance", 0x128, 8, 0, p_anim_mode, "ObjectProperty");
        void* p_pp_inst = mem.MakeProp(prof, "PostProcessAnimInstance", 0x120, 8, 0, p_main_inst, "ObjectProperty");
        FakeUe54Memory::Put<void*>(cls_comp, prof.ustruct_child_properties, p_pp_inst);

        // Reflect PostProcessAnimBlueprint (+0x80) on SkeletalMesh
        void* p_baked_pp = mem.MakeProp(prof, "PostProcessAnimBlueprint", 0x80, 8, 0, nullptr, "ObjectProperty");
        FakeUe54Memory::Put<void*>(cls_skmesh, prof.ustruct_child_properties, p_baked_pp);

        // Reflect SpfInteractAlpha (DoubleProperty at +0x60) ONLY on cls_pp (NOT on main_ai!)
        void* p_alpha = mem.MakeProp(prof, "SpfInteractAlpha", 0x60, 8, 0, nullptr, "DoubleProperty");
        FakeUe54Memory::Put<void*>(cls_pp, prof.ustruct_child_properties, p_alpha);

        // Reflected UFunctions on cls_comp (NOTE: NO SetOverridePostProcessAnimBP!)
        void* fn_get_pp = mem.MakeFunction(
            prof, cls_comp, "GetPostProcessInstance",
            mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL, nullptr, "ObjectProperty"), 8, nullptr);
        void* fn_get_main = mem.MakeFunction(
            prof, cls_comp, "GetAnimInstance",
            mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL, nullptr, "ObjectProperty"), 8, fn_get_pp);
        void* fn_get_dpp = mem.MakeFunction(
            prof, cls_comp, "GetDisablePostProcessBlueprint",
            mem.MakeProp(prof, "ReturnValue", 0, 1, 0x480ULL, nullptr, "BoolProperty"), 1, fn_get_main);
        void* fn_set_dpp = mem.MakeFunction(
            prof, cls_comp, "SetDisablePostProcessBlueprint",
            mem.MakeProp(prof, "bInDisablePostProcess", 0, 1, 0x80ULL, nullptr, "BoolProperty"), 1, fn_get_dpp);
        void* fn_get_mode = mem.MakeFunction(
            prof, cls_comp, "GetAnimationMode",
            mem.MakeProp(prof, "ReturnValue", 0, 1, 0x480ULL, nullptr, "ByteProperty"), 1, fn_set_dpp);
        void* p_sm_force = mem.MakeProp(prof, "bForceInitAnimScriptInstance", 1, 1, 0x80ULL, nullptr, "BoolProperty");
        void* p_sm_mode = mem.MakeProp(prof, "InAnimationMode", 0, 1, 0x80ULL, p_sm_force, "ByteProperty");
        void* fn_set_mode = mem.MakeFunction(prof, cls_comp, "SetAnimationMode", p_sm_mode, 2, fn_get_mode);
        FakeUe54Memory::Put<void*>(cls_comp, prof.ustruct_children, fn_set_mode);

        void* pkg_mesh = mem.MakeObject(prof, cls_class, nullptr, "/Game/Chars/SK_Rosy_LatePP", 0x80);
        void* sk_mesh = mem.MakeObject(prof, cls_skmesh, pkg_mesh, "SK_Rosy_LatePP", 0x100);
        FakeUe54Memory::Put<void*>(sk_mesh, 0x80, cls_pp);
        void* pkg_unmatched = mem.MakeObject(prof, cls_class, nullptr, "/Game/Chars/SK_TownNpc_Other", 0x80);
        void* sk_unmatched = mem.MakeObject(prof, cls_skmesh, pkg_unmatched, "SK_TownNpc_Other", 0x100);
        FakeUe54Memory::Put<void*>(sk_unmatched, 0x80, nullptr);
        void* main_ai = mem.MakeObject(prof, cls_main_ai, nullptr, "PlotAnim_Inst", 0x100);
        void* pp_inst = mem.MakeObject(prof, cls_pp, nullptr, "RosyInteractPP_Inst", 0x100);
        FakeUe54Memory::Put<double>(pp_inst, 0x60, 0.0);

        void* comp = mem.MakeObject(prof, cls_comp, nullptr, "SceneNPCComp", 0x180);
        FakeUe54Memory::Put<void*>(comp, prof.skinned_mesh_asset, sk_mesh);
        FakeUe54Memory::Put<void*>(comp, 0x120, nullptr); // PostProcessAnimInstance starts NULL!
        FakeUe54Memory::Put<void*>(comp, 0x128, main_ai);
        FakeUe54Memory::Put<uint8_t>(comp, 0x130, 0u);
        FakeUe54Memory::Put<uint8_t>(comp, 0x131, 0u);   // Silver Palace SceneNPCActor starts with bNeedInitPostProcessAnimInstance = false!
        FakeUe54Memory::Put<int32_t>(comp, 0x148, 0);    // LinkedInstances.Num() = 0
        FakeUe54Memory::Put<int32_t>(comp, 0x150, -1);   // LeaderPoseComponent.ObjectIndex = INDEX_NONE
        FakeUe54Memory::Put<int32_t>(comp, 0x154, 0);    // LeaderPoseComponent.ObjectSerialNumber = 0

        for (void* o : {cls_class, cls_comp, cls_skmesh, cls_main_ai, pkg_pp, cls_pp,
                        pkg_mesh, sk_mesh, pkg_unmatched, sk_unmatched, main_ai, pp_inst, comp}) {
            reg_obj(o);
        }
        mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 128);

        struct LocalCtx {
            void* fn_get_pp = nullptr;
            void* fn_get_main = nullptr;
            void* fn_get_dpp = nullptr;
            void* fn_set_dpp = nullptr;
            void* fn_get_mode = nullptr;
            void* fn_set_mode = nullptr;
            void* comp = nullptr;
            void* main_ai = nullptr;
            void* pp_inst_to_spawn = nullptr;
            bool disable_pp = true;
            int set_mode_calls = 0;
        };
        static LocalCtx* s_ctx = nullptr;
        LocalCtx lctx{fn_get_pp, fn_get_main, fn_get_dpp, fn_set_dpp, fn_get_mode, fn_set_mode,
                      comp, main_ai, pp_inst, true, 0};
        s_ctx = &lctx;

        auto pe = [](void* obj, void* ufunc, void* params) {
            if (!s_ctx || obj != s_ctx->comp || !params) return;
            if (ufunc == s_ctx->fn_get_pp) {
                void* cur_pp = *reinterpret_cast<void**>(static_cast<uint8_t*>(obj) + 0x120);
                *reinterpret_cast<void**>(params) = cur_pp;
            } else if (ufunc == s_ctx->fn_get_main) {
                *reinterpret_cast<void**>(params) = s_ctx->main_ai;
            } else if (ufunc == s_ctx->fn_get_dpp) {
                *static_cast<uint8_t*>(params) = s_ctx->disable_pp ? 1u : 0u;
            } else if (ufunc == s_ctx->fn_set_dpp) {
                s_ctx->disable_pp = (*static_cast<const uint8_t*>(params) != 0u);
            } else if (ufunc == s_ctx->fn_get_mode) {
                *static_cast<uint8_t*>(params) = *static_cast<const uint8_t*>(static_cast<const uint8_t*>(obj) + 0x130);
            } else if (ufunc == s_ctx->fn_set_mode) {
                ++s_ctx->set_mode_calls;
                const uint8_t mode = static_cast<const uint8_t*>(params)[0];
                const bool force = static_cast<const uint8_t*>(params)[1] != 0u;
                const bool need_init_pp = (*static_cast<const uint8_t*>(static_cast<const uint8_t*>(obj) + 0x131) != 0u);
                if (mode == 0u && force && !s_ctx->disable_pp && need_init_pp) {
                    *reinterpret_cast<void**>(static_cast<uint8_t*>(obj) + 0x120) = s_ctx->pp_inst_to_spawn;
                }
            }
        };

        SpfUe54LiveBridge bridge;
        Ue54SymbolTable syms{};
        syms.gnames = &mem.name_pool;
        syms.gobjects = gobj_array;
        syms.process_event = pe;
        bridge.Configure(prof, syms);
        const auto ch = reinterpret_cast<UeComponentHandle>(comp);
        bridge.RegisterTrackedComponent(ch);

        // Step A: Write AnimVar BEFORE PPABP spawns -> populates comp_anim_cache_ with has_pp=false!
        bridge.SetAnimInstanceScalarProperty(ch, "SpfInteractAlpha", 0.5);
        Check(*reinterpret_cast<double*>(static_cast<uint8_t*>(pp_inst) + 0x60) == 0.0,
              "late_ppabp_initial_write_before_spawn_misses_null_pp");

        // Step B: Enable PPABP & CreateSecondaryAnimInstance -> unlocks bNeedInitPostProcessAnimInstance=1
        //         and triggers native SetAnimationMode(0, true) -> spawns PPABP on SceneNPCActor!
        bridge.SetDisablePostProcessBlueprint(ch, false);
        const UeAnimInstanceHandle h = bridge.CreateSecondaryAnimInstance(
            ch, "/Game/SPF/Rosy/ABP_Rosy_Interact_PP.ABP_Rosy_Interact_PP_C");
        Check(h == reinterpret_cast<UeAnimInstanceHandle>(cls_pp) && lctx.set_mode_calls == 1 &&
                  *static_cast<const uint8_t*>(static_cast<const uint8_t*>(comp) + 0x131) == 1u &&
                  bridge.IsAuthorPpabpActiveOnComponent(ch, h),
              "late_ppabp_set_animation_mode_instantiates_baked_ppabp");

        // Step C: Even WITHOUT calling InvalidateComponentAnimCache manually, verify O(1) live pointer check!
        FakeUe54Memory::Put<void*>(comp, 0x120, nullptr);
        bridge.SetAnimInstanceScalarProperty(ch, "SpfInteractAlpha", 0.25);
        FakeUe54Memory::Put<void*>(comp, 0x120, pp_inst);
        bridge.SetAnimInstanceScalarProperty(ch, "SpfInteractAlpha", 1.0);
        Check(std::fabs(*reinterpret_cast<double*>(static_cast<uint8_t*>(pp_inst) + 0x60) - 1.0) < 1e-6,
              "late_ppabp_anim_cache_detects_live_pp_pointer_without_lockout");

        // Step D: RestoreDisablePostProcessBlueprint restores bNeedInitPostProcessAnimInstance back to original 0!
        bridge.RestoreDisablePostProcessBlueprint(ch);
        Check(*static_cast<const uint8_t*>(static_cast<const uint8_t*>(comp) + 0x131) == 0u &&
                  !bridge.HasAnySavedNeedInitPpabpFast(),
              "late_ppabp_restore_reverts_need_init_pp_flag");

        // Step E: LinkedInstances safety guard — if a combat hero has active LinkedInstances.Num() > 0,
        //         late SetAnimationMode(0, true) fallback MUST NOT run (prevents wiping combat AnimLayers)!
        FakeUe54Memory::Put<void*>(comp, 0x120, nullptr);
        FakeUe54Memory::Put<uint8_t>(comp, 0x131, 0u);
        FakeUe54Memory::Put<int32_t>(comp, 0x148, 2); // 2 active game LinkedInstances
        lctx.set_mode_calls = 0;
        bridge.SetDisablePostProcessBlueprint(ch, false);
        Check(lctx.set_mode_calls == 0 &&
                  *static_cast<const uint8_t*>(static_cast<const uint8_t*>(comp) + 0x131) == 0u,
              "late_ppabp_linked_instances_guard_prevents_set_animation_mode");

        // Step F: Single-shot guard — even if SetAnimationMode fails to spawn PPABP, repeated calls do NOT spam it!
        FakeUe54Memory::Put<int32_t>(comp, 0x148, 0);
        bridge.EvictComponentCaches(ch);
        bridge.RegisterTrackedComponent(ch);
        lctx.pp_inst_to_spawn = nullptr;
        lctx.set_mode_calls = 0;
        bridge.SetDisablePostProcessBlueprint(ch, false);
        bridge.SetDisablePostProcessBlueprint(ch, false);
        bridge.SetDisablePostProcessBlueprint(ch, false);
        Check(lctx.set_mode_calls == 1, "late_ppabp_single_shot_no_repeated_tpose_spam");
        bridge.RestoreDisablePostProcessBlueprint(ch);
        lctx.pp_inst_to_spawn = pp_inst;

        // Step G: Pre-Hook native init (ZERO SetAnimationMode!) + SceneNPCPool recycle restore (ZERO pool pollution)!
        {
            const std::string pre_ini = R"(
[Mod]
id=rosy_prehook_test
name=RosyPrehookTest
type=mod

[TargetMesh]
meshes=/Game/Chars/SK_Rosy_LatePP

[PhysicsRosyPre]
ppabp=/Game/SPF/Rosy/ABP_Rosy_Interact_PP.ABP_Rosy_Interact_PP_C
phase=post
when=!game.in_cutscene && target.source != "cutscene"
allow_when_disabled=true
)";
            IniDocument doc;
            ModProgram prog;
            Check(ParseIniText(pre_ini, "rosy_prehook_test.ini", doc), "prehook_ppabp_parse_ok");
            Check(CompileModProgramFromIni(doc, "", prog), "prehook_ppabp_compile_ok");
            SpfStateStore store;
            store.PublishGeneration({prog});
            Check(store.HasAuthorPhysicsLayers(), "prehook_store_has_author_physics_layers");

            // Fast-path reject checks (zero runtime_mutex, zero string allocs!):
            // (1) need_init==1 -> reject; (2) LeaderPose active -> reject; (3) no baked PPABP -> reject; (4) valid NPC -> accept!
            FakeUe54Memory::Put<uint8_t>(comp, 0x131, 1u);
            Check(!bridge.PreHookNeedsWorkFast(comp, sk_mesh), "prehook_fast_reject_already_enabled");
            FakeUe54Memory::Put<uint8_t>(comp, 0x131, 0u);
            FakeUe54Memory::Put<int32_t>(comp, 0x150, 5);
            FakeUe54Memory::Put<int32_t>(comp, 0x154, 99);
            Check(!bridge.PreHookNeedsWorkFast(comp, sk_mesh), "prehook_fast_reject_follower_leader_pose");
            FakeUe54Memory::Put<int32_t>(comp, 0x150, -1);
            FakeUe54Memory::Put<int32_t>(comp, 0x154, 0);
            Check(!bridge.PreHookNeedsWorkFast(comp, sk_unmatched), "prehook_fast_reject_null_baked_ppabp");
            Check(bridge.PreHookNeedsWorkFast(comp, sk_mesh), "prehook_fast_accept_scene_npc_with_baked_ppabp");

            // Respect [PhysicsLayer*] when= condition: cutscene source MUST NOT unlock in Pre-Hook!
            ExprEvalContext cut_env;
            cut_env.game_in_cutscene = true;
            cut_env.target_source = "cutscene";
            Check(!bridge.PreHookSyncNeedInitPpabp(comp, sk_mesh, store, cut_env) &&
                      *static_cast<const uint8_t*>(static_cast<const uint8_t*>(comp) + 0x131) == 0u,
                  "prehook_respects_physics_layer_when_condition");

            ExprEvalContext env;
            env.target_source = "npc";
            FakeUe54Memory::Put<void*>(comp, 0x120, nullptr);
            FakeUe54Memory::Put<uint8_t>(comp, 0x131, 0u);
            lctx.set_mode_calls = 0;

            // Pre-Hook BEFORE orig(SetSkeletalMesh(SK_Rosy_LatePP)): unlocks bNeedInitPostProcessAnimInstance=1!
            const bool unlocked = bridge.PreHookSyncNeedInitPpabp(comp, sk_mesh, store, env);
            Check(unlocked && *static_cast<const uint8_t*>(static_cast<const uint8_t*>(comp) + 0x131) == 1u &&
                      bridge.HasAnySavedNeedInitPpabpFast() && lctx.set_mode_calls == 0,
                  "prehook_unlocks_need_init_before_native_initanim");

            // Bloom filter guarantees PreHookNeedsWorkFast returns true for saved comp even when switching to null-PPABP mesh!
            Check(bridge.PreHookNeedsWorkFast(comp, sk_unmatched), "prehook_bloom_allows_pool_recycle_restore");

            // Simulate UE's own InitAnim creating pp_inst natively -> CreateSecondaryAnimInstance fast-adopts with 0 SetAnimationMode!
            FakeUe54Memory::Put<void*>(comp, 0x120, pp_inst);
            const UeAnimInstanceHandle ah = bridge.CreateSecondaryAnimInstance(
                ch, "/Game/SPF/Rosy/ABP_Rosy_Interact_PP.ABP_Rosy_Interact_PP_C");
            Check(ah == reinterpret_cast<UeAnimInstanceHandle>(cls_pp) && lctx.set_mode_calls == 0,
                  "prehook_native_ppabp_fast_adopted_without_set_animation_mode");

            // Simulate live mesh swap cache eviction (Matched A -> Matched B) preserving orig_need_init=false backup!
            bridge.EvictComponentCaches(ch);
            Check(bridge.HasAnySavedNeedInitPpabpFast(), "prehook_live_swap_preserves_orig_need_init_backup");

            // Simulate SceneNPCPool recycling comp onto an unmatched town NPC mesh -> Pre-Hook restores 0 BEFORE orig!
            const bool unlocked_other = bridge.PreHookSyncNeedInitPpabp(comp, sk_unmatched, store, env);
            Check(!unlocked_other &&
                      *static_cast<const uint8_t*>(static_cast<const uint8_t*>(comp) + 0x131) == 0u &&
                      !bridge.HasAnySavedNeedInitPpabpFast(),
                  "prehook_pool_recycle_restores_need_init_zero_pollution");

            // Verify EnsurePostProcessAnimInitializedIfNotDisabled: skips when disable_pp==true, unlocks when disable_pp==false!
            FakeUe54Memory::Put<void*>(comp, 0x120, nullptr);
            FakeUe54Memory::Put<uint8_t>(comp, 0x131, 0u);
            bridge.RegisterTrackedComponent(ch);
            lctx.disable_pp = true;
            lctx.set_mode_calls = 0;
            Check(!bridge.EnsurePostProcessAnimInitializedIfNotDisabled(ch) && lctx.set_mode_calls == 0,
                  "ensure_ppabp_if_not_disabled_respects_disable_pp_true");
            lctx.disable_pp = false;
            Check(bridge.EnsurePostProcessAnimInitializedIfNotDisabled(ch) && lctx.set_mode_calls == 1 &&
                      *static_cast<const uint8_t*>(static_cast<const uint8_t*>(comp) + 0x131) == 1u,
                  "ensure_ppabp_if_not_disabled_unlocks_when_disable_pp_false");

            // Verify DLL_PROCESS_DETACH memory-only restore reverts saved_need_init_pp_ cleanly with 0 ProcessEvents!
            const int pe_before = lctx.set_mode_calls;
            bridge.RestoreSavedNeedInitPpabpMemoryOnly();
            Check(*static_cast<const uint8_t*>(static_cast<const uint8_t*>(comp) + 0x131) == 0u &&
                      !bridge.HasAnySavedNeedInitPpabpFast() && lctx.set_mode_calls == pe_before,
                  "detach_memory_only_restore_reverts_need_init_zero_pe");
        }

        s_ctx = nullptr;
    }

    // 2) VerifyAndHealLatePhysics heals author [Physics*] layers even when NO global [PhysicsProfile] exists,
    //    and OverrideLiveSectionVisibility keeps FilterGameShowMaterialSection in sync with live panel edits!
    {
        const std::string ini = R"(
[Mod]
id=author_pp_only
name=AuthorPPOnly
type=mod

[TargetMesh]
meshes=/Game/Hero/SK_AuthorOnly

[SectionTop]
sections=2
visible=1

[PhysicsInteract]
ppabp=/Game/SPF/Rosy/ABP_Rosy_Interact_PP.ABP_Rosy_Interact_PP_C
allow_when_disabled=true

[AnimVarSpfManaged]
property=SpfManaged
value=1.0
)";
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniText(ini, "author_pp_only.ini", doc), "author_pp_only_parse");
        Check(CompileModProgramFromIni(doc, "", prog), "author_pp_only_compile");
        SpfStateStore store;
        store.PublishGeneration({prog});
        Check(!store.HasPhysicsRules(), "author_pp_only_has_no_global_physics_profiles");

        MockUeBackend backend;
        SpfUeRuntime rt;
        rt.SetBackend(&backend);
        ExprEvalContext env;
        const UeComponentHandle comp = 0x77001;
        backend.ppabp_ptrs[comp] = reinterpret_cast<void*>(0xAA01);
        Check(rt.OnComponentMeshBound(
                  comp, "/Game/Hero/SK_AuthorOnly", "SK_AuthorOnly",
                  EntitySource::Npc, false, false, store, env, false, 100),
              "author_pp_only_bound");
        Check(rt.HasPendingPhysicsRetry(), "author_pp_only_deferred_pending_author_layer");
        const size_t healed = rt.VerifyAndHealLatePhysics(store, env);
        Check(healed >= 1 && backend.anim_inst_names.size() == 1,
              "verify_and_heal_late_physics_runs_author_layers_without_global_rules");
        Check(std::fabs(backend.anim_scalar_props[comp]["SpfManaged"] - 1.0) < 1e-6,
              "dual_mode_spf_managed_written_on_bind");

        // Steady state: unchanged PPABP pointer triggers 0 redundant heals!
        backend.anim_scalar_props[comp].clear();
        const size_t healed_steady = rt.VerifyAndHealLatePhysics(store, env);
        Check(healed_steady == 0 && backend.anim_scalar_props[comp].empty(),
              "author_pp_only_zero_redundant_heals_when_ppabp_unchanged");

        // Simulated UE recreation of the same baked PPABP class (new UAnimInstance* pointer):
        // VerifyAndHealLatePhysics detects pointer swap & immediately re-writes SpfManaged=1.0!
        backend.ppabp_ptrs[comp] = reinterpret_cast<void*>(0xAA02);
        const size_t healed_recreated = rt.VerifyAndHealLatePhysics(store, env);
        Check(healed_recreated >= 1 &&
                  std::fabs(backend.anim_scalar_props[comp]["SpfManaged"] - 1.0) < 1e-6,
              "dual_mode_spf_managed_rewritten_after_ppabp_instance_recreation");

        // Live panel hides slot 2 -> OverrideLiveSectionVisibility updates FilterGameShowMaterialSection!
        rt.OverrideLiveSectionVisibility(comp, 2, false);
        bool io_vis = true;
        const bool allow = rt.FilterGameShowMaterialSection(comp, 2, io_vis);
        Check(!allow && !io_vis, "override_live_section_visibility_updates_zero_flicker_guard");

        // 3) CollectOnScreenActiveModIds skips redundant visibility queries across duplicate cutscene components
        //    once a mod is already confirmed on-screen (preserving pawn_on_screen / world_on_screen priority).
        ComponentVisibilityStatus vis_on;
        vis_on.supported = true;
        vis_on.visible_unhidden = true;
        vis_on.recently_rendered = true;
        backend.visibility_status[comp] = vis_on;
        for (int i = 0; i < 8; ++i) {
            const UeComponentHandle dup = 0x77100 + static_cast<UeComponentHandle>(i);
            backend.visibility_status[dup] = vis_on;
            rt.OnComponentMeshBound(
                dup, "/Game/Hero/SK_AuthorOnly", "SK_AuthorOnly",
                EntitySource::Cutscene, false, false, store, env, false, 101 + i);
        }
        const UeComponentHandle pawn_comp = 0x77200;
        backend.visibility_status[pawn_comp] = vis_on;
        rt.OnComponentMeshBound(
            pawn_comp, "/Game/Hero/SK_AuthorOnly", "SK_AuthorOnly",
            EntitySource::World, true, false, store, env, false, 120);

        backend.visibility_query_count = 0;
        std::unordered_set<std::string> on_screen;
        std::unordered_set<std::string> preferred_world;
        std::vector<std::string> off_screen;
        const bool filtered = rt.CollectOnScreenActiveModIds(on_screen, preferred_world, &off_screen);
        Check(filtered && on_screen.count("author_pp_only") == 1 &&
                  preferred_world.count("author_pp_only") == 1 && off_screen.empty(),
              "on_screen_filter_preserves_world_pawn_priority");
        Check(backend.visibility_query_count <= 2,
              "on_screen_filter_skips_redundant_duplicate_component_queries");
    }
}

void TestStockingInteractivePrimitives() {
    // 1) Author [Mod] interact_enabled=false default + player SetModInteractEnabled override + state.ini persistence
    {
        const std::string ini = R"(
[Mod]
id=opt_out_interact
name=OptOutInteract
type=mod
interact_enabled=false

[TargetMesh]
meshes=/Game/Hero/SK_OptOut

[InteractZone]
bone=thigh_l
radius=8.0
)";
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniText(ini, "opt_out.ini", doc), "opt_out_interact_parse");
        Check(CompileModProgramFromIni(doc, "", prog), "opt_out_interact_compile");
        Check(!prog.interact_enabled_default, "opt_out_interact_author_default_false");

        SpfStateStore store;
        store.PublishGeneration({prog});
        Check(!store.IsModInteractEnabled("opt_out_interact"), "opt_out_interact_starts_disabled");
        Check(!store.AnyPointerConsumer(), "opt_out_interact_zero_pointer_overhead_when_disabled");

        Check(store.SetModInteractEnabled("opt_out_interact", true), "opt_out_interact_enable_override");
        Check(store.IsModInteractEnabled("opt_out_interact") && store.AnyPointerConsumer(),
              "opt_out_interact_enabled_activates_pointer");

        const std::string saved_path = "build\\tests\\test_stocking_optout_state.ini";
        Check(store.SavePersistedState(saved_path), "opt_out_interact_save_state");
        SpfStateStore reloaded;
        Check(reloaded.LoadPersistedState(saved_path), "opt_out_interact_load_state");
        reloaded.PublishGeneration({prog});
        Check(reloaded.IsModInteractEnabled("opt_out_interact") && reloaded.AnyPointerConsumer(),
              "opt_out_interact_persists_user_override");

        std::vector<RuntimeCommand> rcmds;
        reloaded.ResetModToDefaults("opt_out_interact", EventSource::Panel, {}, rcmds);
        Check(!reloaded.IsModInteractEnabled("opt_out_interact") && !reloaded.AnyPointerConsumer(),
              "opt_out_interact_reset_restores_author_default");
        std::remove(saved_path.c_str());
    }

    // 2) Full end-to-end stocking interaction on a HORIZONTAL (seated) leg:
    //    - Overlapping left-button slide + right-button tear on the SAME capsule without starvation
    //    - 3D camera ray-capsule front surface hit (hit_u, hit_angle, local_x/y/z, bone_x/y/z)
    //    - Pose-invariant along/perp/delta_along drag decomposition
    //    - InteractRelease reads non-zero final along/speed before clearing
    //    - [StampBuffer*] multi-hole ring buffer + merge_radius + state.ini persistence + clear_stamps + reset_spring
    {
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniFile("examples\\Stocking_Interactive\\mod.ini", doc), "stocking_example_parse");
        Check(CompileModProgramFromIni(doc, "examples\\Stocking_Interactive", prog), "stocking_example_compile");
        Check(prog.stamp_buffers.size() == 1 && prog.interacts.size() == 2 && prog.interact_enabled_default,
              "stocking_example_has_stamp_buffer_and_dual_interacts");

        class StockingMockBackend : public MockUeBackend {
        public:
            std::unordered_map<std::string, std::array<float, 4>> vec_params;
            // Horizontal seated leg: thigh_l at (0,0,50) -> foot_l at (50,0,50)
            // Screen mapping: 1 cm = 10 px -> screen_x = 100 + world_x * 10, screen_y = 600 - world_z * 10
            bool ProjectBoneToScreenInSpace(
                UeComponentHandle /*comp*/,
                const std::string& bone_name,
                const Vec3f& /*local_offset*/,
                std::string_view /*drag_space*/,
                BoneScreenProjection& out_proj) override {
                const bool is_foot = EqualsIgnoreCase(bone_name, "foot_l");
                const Vec3f wp = is_foot ? Vec3f{50.0f, 0.0f, 50.0f} : Vec3f{0.0f, 0.0f, 50.0f};
                out_proj = {};
                out_proj.world_pos = wp;
                out_proj.screen_x = 100.0f + wp.x * 10.0f;
                out_proj.screen_y = 600.0f - wp.z * 10.0f;
                out_proj.pixels_per_cm = 10.0f;
                out_proj.has_basis = true;
                out_proj.basis_x = {10.0f, 0.0f};
                out_proj.basis_y = {0.0f, 0.0f};
                out_proj.basis_z = {0.0f, -10.0f};
                out_proj.world_axis_x = {1.0f, 0.0f, 0.0f};
                out_proj.world_axis_y = {0.0f, 1.0f, 0.0f};
                out_proj.world_axis_z = {0.0f, 0.0f, 1.0f};
                out_proj.has_bone_frame = true;
                out_proj.bone_origin = wp;
                out_proj.bone_axis_x = {1.0f, 0.0f, 0.0f};
                out_proj.bone_axis_y = {0.0f, 1.0f, 0.0f};
                out_proj.bone_axis_z = {0.0f, 0.0f, 1.0f};
                out_proj.has_comp_frame = true;
                out_proj.comp_origin = {0.0f, 0.0f, 0.0f};
                out_proj.comp_axis_x = {1.0f, 0.0f, 0.0f};
                out_proj.comp_axis_y = {0.0f, 1.0f, 0.0f};
                out_proj.comp_axis_z = {0.0f, 0.0f, 1.0f};
                out_proj.valid = true;
                return true;
            }
            bool DeprojectScreenToWorldRay(float sx, float sy, Vec3f& out_origin, Vec3f& out_dir) override {
                const float wx = (sx - 100.0f) / 10.0f;
                const float wz = (600.0f - sy) / 10.0f;
                out_origin = {wx, -100.0f, wz};
                out_dir = {0.0f, 1.0f, 0.0f};
                return true;
            }
            void SetMaterialVectorParam(
                UeComponentHandle /*comp*/, int slot_index, const std::string& param_name,
                float r, float g, float b, float a) override {
                vec_params[std::to_string(slot_index) + ":" + param_name] = {r, g, b, a};
            }
        };

        SpfStateStore store;
        store.PublishGeneration({prog});
        StockingMockBackend backend;
        SpfUeRuntime rt;
        rt.SetBackend(&backend);
        ExprEvalContext env;
        env.game_dt = 0.016;
        const UeComponentHandle comp = 0x88001;
        Check(rt.OnComponentMeshBound(
                  comp, "/Game/ArtRes/CharRes/Hero/Rosy/Default/Role/Meshes/Combat/SK_RosyDefault_C_Body01",
                  "SK_RosyDefault_C_Body01", EntitySource::World, false, false, store, env, true, 100),
              "stocking_mesh_bound");

        auto pump_mouse = [&](double mx, double my, bool lmb, bool rmb) {
            MouseInputSnapshot ms;
            ms.x = mx;
            ms.y = my;
            ms.lmb = lmb;
            ms.rmb = rmb;
            ms.cursor_visible = true;
            ms.over_viewport = true;
            std::vector<RuntimeCommand> cmds;
            const uint8_t cap = rt.TickPointerInteracts(ms, true, store, env, cmds);
            store.StepSpringsAndInteracts(0.016, env, &cmds);
            rt.ApplyCommands(cmds, store, env);
            return cap;
        };

        // A) Hover near thigh cuff (x=150 -> world_x=5cm -> hit_t=0.10): BOTH left & right buttons captured!
        const uint8_t hover_cap = pump_mouse(150.0, 100.0, false, false);
        Check((hover_cap & 3u) == 3u, "stocking_overlapping_dual_button_capture_both_left_and_right");

        // B) LEFT-DRAG along horizontal leg (+180px = +18.0cm along +X -> $pull_l = 0.40),
        //    proving left-button slide is NOT starved by higher-priority right-button tear!
        pump_mouse(150.0, 100.0, true, false);
        pump_mouse(330.0, 100.0, true, false);
        const auto* ist_slide = store.FindMutableInteractState("Stocking_Interactive", "StockingSlideL");
        Check(ist_slide != nullptr && ist_slide->dragging &&
                  std::fabs(ist_slide->along - 18.0f) < 0.5f && ist_slide->perp < 0.2f &&
                  std::fabs(ist_slide->delta_along - 18.0f) < 0.5f,
              "stocking_horizontal_leg_along_perp_decomposition");
        const int pull_idx = prog.FindVar("$pull_l");
        Check(pull_idx >= 0 && std::fabs(store.FindState("Stocking_Interactive")->configured[static_cast<size_t>(pull_idx)] - 0.4) < 0.05,
              "stocking_left_drag_slides_pull_to_0_4");
        // Release mouse (along=18 < 22 flick threshold): stocking STAYS at 0.40 (does NOT snap back!)
        pump_mouse(330.0, 100.0, false, false);
        Check(std::fabs(store.FindState("Stocking_Interactive")->configured[static_cast<size_t>(pull_idx)] - 0.4) < 0.05,
              "stocking_stays_slid_down_after_release");

        // C) RIGHT-DRAG on covered lower leg (x=400 -> world_x=30cm -> hit_t=0.60, front face y=-8.5cm!)
        //    Pull UP perpendicular to horizontal leg (-60px screen_y -> +6cm world_z -> perp=6cm > 3.5cm!) -> TEAR!
        pump_mouse(400.0, 100.0, false, false);
        pump_mouse(400.0, 100.0, false, true);
        const auto* ist_tear = store.FindMutableInteractState("Stocking_Interactive", "StockingTearL");
        Check(ist_tear != nullptr && std::fabs(ist_tear->local_pos.y - (-8.5f)) < 0.2f &&
                  std::fabs(ist_tear->bone_pos.y - (-8.5f)) < 0.2f &&
                  std::fabs(ist_tear->hit_t - 0.6f) < 0.05f,
              "stocking_3d_ray_hits_front_cylinder_surface_not_centerline");
        pump_mouse(400.0, 60.0, false, true); // perp = 4.0cm -> radius = 0.10 -> triggers stamp + reset_spring!
        Check(std::fabs(backend.scalars[comp]["3:TearCount"] - 1.0f) < 1e-4f,
              "stocking_right_drag_stamps_first_tear_spot");
        const auto tear0 = backend.vec_params["3:TearSpot0"];
        Check(tear0[2] >= 0.03f && std::fabs(tear0[1] - 0.6f) < 0.05f,
              "stocking_tear0_records_exact_hit_t_and_radius");
        // Pull even further perpendicular on SAME spot (within merge_radius=0.08) -> merges & enlarges TearSpot0 (0.10 -> 0.20), count stays 1!
        pump_mouse(400.0, 50.0, false, true); // perp = 5.0cm -> radius = 0.20 > 0.10
        Check(std::fabs(backend.scalars[comp]["3:TearCount"] - 1.0f) < 1e-4f &&
                  backend.vec_params["3:TearSpot0"][2] > tear0[2] + 0.05f,
              "stocking_nearby_tear_merges_and_enlarges_existing_hole");
        pump_mouse(400.0, 50.0, false, false);

        // D) Second distinct tear near ankle (x=520 -> world_x=42cm -> hit_t=0.84) -> creates TearSpot1 (TearCount==2)!
        pump_mouse(520.0, 100.0, false, false);
        pump_mouse(520.0, 100.0, false, true);
        pump_mouse(520.0, 30.0, false, true);
        pump_mouse(520.0, 30.0, false, false);
        Check(std::fabs(backend.scalars[comp]["3:TearCount"] - 2.0f) < 1e-4f &&
                  backend.vec_params["3:TearSpot1"][2] >= 0.03f,
              "stocking_second_distinct_tear_allocates_slot1");

        // E) Persist & reload tear holes across restart!
        const std::string tear_state_path = "build\\tests\\test_stocking_tears_state.ini";
        Check(store.SavePersistedState(tear_state_path), "stocking_save_persisted_tears");
        SpfStateStore reloaded_store;
        Check(reloaded_store.LoadPersistedState(tear_state_path), "stocking_load_persisted_tears");
        reloaded_store.PublishGeneration({prog});
        SectionAppearanceState rep_app;
        Check(reloaded_store.EvaluateAppearance("Stocking_Interactive", env, rep_app), "stocking_eval_reloaded");
        bool saw_count2 = false;
        for (const auto& sc : rep_app.mat_scalars) {
            if (sc.slot_index == 3 && sc.param_name == "TearCount" && std::fabs(sc.value - 2.0) < 1e-4) saw_count2 = true;
        }
        Check(saw_count2, "stocking_reloaded_store_preserves_both_tear_holes");
        std::remove(tear_state_path.c_str());

        // F) Pull stocking from current cuff (hit_t=0.4 -> x=100+20*10=300) fast/far (+27cm -> $pull_l=1.0)
        //    and release -> InteractRelease reads non-zero final along/speed & sets $sock_l_off=true, hiding slot 3!
        pump_mouse(300.0, 100.0, false, false);
        pump_mouse(300.0, 100.0, true, false);
        pump_mouse(570.0, 100.0, true, false);
        pump_mouse(570.0, 100.0, false, false);
        const int off_idx = prog.FindVar("$sock_l_off");
        Check(off_idx >= 0 && store.FindState("Stocking_Interactive")->configured[static_cast<size_t>(off_idx)] > 0.5 &&
                  backend.sections[comp][3] == false,
              "stocking_release_past_threshold_takes_off_and_hides_slot");

        // G) Execute ActionRenewStockings -> clear_stamps all + restores pristine stockings!
        std::vector<RuntimeCommand> renew_cmds;
        Check(store.ExecuteAction("Stocking_Interactive", 0, EventSource::Panel, env, renew_cmds),
              "stocking_execute_renew_action");
        rt.ApplyCommands(renew_cmds, store, env);
        Check(std::fabs(backend.scalars[comp]["3:TearCount"]) < 1e-4f &&
                  backend.vec_params["3:TearSpot0"][2] == 0.0f &&
                  backend.vec_params["3:TearSpot1"][2] == 0.0f &&
                  backend.sections[comp][3] == true,
              "stocking_renew_action_clears_all_tears_and_restores_slot");
    }
}

void TestLayeredAdditiveAnimAndMorphCoexistence() {
    struct AnimRoutingBackend final : MockUeBackend {
        struct PlayCall {
            std::string asset;
            AnimPlayMode mode = AnimPlayMode::Full;
            std::string slot;
            PhysicsPhase phase = PhysicsPhase::Auto;
            bool loop = false;
            float rate = 1.0f;
        };
        std::vector<PlayCall> play_calls;
        std::vector<std::string> stop_calls;

        void PlayCharacterAnimationAsset(
            UeComponentHandle comp,
            const std::string& ue_asset_path,
            AnimPlayMode mode,
            const std::string& slot_name,
            bool loop,
            float rate,
            float,
            float,
            PhysicsPhase phase = PhysicsPhase::Auto,
            const std::string& = {}) override {
            (void)comp;
            play_calls.push_back({ue_asset_path, mode, slot_name, phase, loop, rate});
            played_anims.push_back(ue_asset_path);
        }
        void StopCharacterAnimationAsset(UeComponentHandle, const std::string& ue_asset_path, float) override {
            stop_calls.push_back(ue_asset_path);
        }
    };

    const std::string ini = R"(
[Mod]
format=1
id=LayeredAnimTest
name=LayeredAnimTest
type=mod

[TargetMesh]
meshes=/Game/Hero/SK_LayeredBody

[PhysicsUnified]
ppabp=/Game/ModContent/LayeredAnimTest/Anim/ABP_LayeredAnimTest_PP.ABP_LayeredAnimTest_PP_C
phase=post

[MorphBody]
channel=BreastSize
default=0.0
min=0.0
max=1.0

[AnimationRightHand]
label=Right Hand Layered
asset=/Game/ModContent/LayeredAnimTest/Anims/AS_RightHand
mode=layered_bone
slot=SpfLayer_RightHand
phase=post
root_bones=clavicle_r
loop=true
key=F7

[AnimationBreath]
label=Additive Breath
asset=/Game/ModContent/LayeredAnimTest/Anims/AS_Breath
mode=additive
slot=SpfAdd_Breath
phase=post
loop=true
auto=true
)";
    IniDocument doc;
    ModProgram prog;
    Check(ParseIniText(ini, "layered.ini", doc) && CompileModProgramFromIni(doc, "", prog), "layered_anim_compile");

    SpfStateStore store;
    store.PublishGeneration({prog});
    AnimRoutingBackend backend;
    SpfUeRuntime rt;
    rt.SetBackend(&backend);
    SpfInputRouter input;
    ExprEvalContext env;
    env.target_source = "world";

    const UeComponentHandle comp = 0xCAFE1001ULL;
    Check(rt.OnComponentMeshBound(comp, "/Game/Hero/SK_LayeredBody", "SK_LayeredBody", EntitySource::World,
                                  false, false, store, env, true, 100),
          "layered_anim_mesh_bound");
    // Real lifecycle: SetSkeletalMesh defers PPABP mount to GameThread VerifyAndHealLatePhysics,
    // which mounts ABP_<ModId>_PP and immediately launches auto=true layered/additive animations!
    Check(backend.play_calls.empty(), "layered_auto_anim_waits_for_ppabp_mount");
    rt.VerifyAndHealLatePhysics(store, env);

    // 1) auto=true looping additive anim starts automatically once PPABP mounts with mode=Additive & phase=Post
    bool saw_auto_breath = false;
    for (const auto& pc : backend.play_calls) {
        if (pc.asset == "/Game/ModContent/LayeredAnimTest/Anims/AS_Breath" &&
            pc.mode == AnimPlayMode::Additive && pc.slot == "SpfAdd_Breath" && pc.phase == PhysicsPhase::Post && pc.loop) {
            saw_auto_breath = true;
        }
    }
    Check(saw_auto_breath, "layered_auto_additive_anim_starts_on_bind_with_post_phase");

    // 2) Zero-default morph slider does NOT spam SetMorphTarget (yields cleanly to UAnimSequence morph curves)
    Check(backend.morphs[comp].empty(), "zero_default_morph_does_not_override_anim_curves");

    // 3) Pressing F7 plays layered_bone right-hand anim on SpfLayer_RightHand (phase=post)
    backend.play_calls.clear();
    backend.stop_calls.clear();
    const auto r1 = input.OnKeyEvent(VK_F7, true, 0u, store, env);
    input.OnKeyEvent(VK_F7, false, 0u, store, env);
    Check(r1.consumed && store.IsAnimationPlaying("LayeredAnimTest", 0), "f7_starts_looping_layered_anim");
    rt.ApplyCommands(r1.commands, store, env);
    Check(backend.play_calls.size() == 1 &&
              backend.play_calls[0].mode == AnimPlayMode::LayeredBone &&
              backend.play_calls[0].slot == "SpfLayer_RightHand" &&
              backend.play_calls[0].phase == PhysicsPhase::Post,
          "f7_routes_layered_bone_to_post_slot");

    // 4) Pressing F7 a second time toggles looping anim OFF cleanly (StopAnim)
    const auto r2 = input.OnKeyEvent(VK_F7, true, 0u, store, env);
    input.OnKeyEvent(VK_F7, false, 0u, store, env);
    Check(r2.consumed && !store.IsAnimationPlaying("LayeredAnimTest", 0), "f7_second_press_toggles_looping_anim_off");
    rt.ApplyCommands(r2.commands, store, env);
    Check(backend.stop_calls.size() == 1 &&
              backend.stop_calls[0] == "/Game/ModContent/LayeredAnimTest/Anims/AS_RightHand",
          "f7_second_press_stops_montage_cleanly");
}

void TestUnifiedAnimExpressionSpeedWhenAndIkCoupling() {
    struct UnifiedAnimBackend final : MockUeBackend {
        struct PlayCall {
            std::string asset;
            AnimPlayMode mode = AnimPlayMode::Full;
            std::string slot;
            PhysicsPhase phase = PhysicsPhase::Auto;
            bool loop = false;
            float rate = 1.0f;
        };
        std::vector<PlayCall> play_calls;
        std::vector<std::string> stop_calls;

        void PlayCharacterAnimationAsset(
            UeComponentHandle,
            const std::string& ue_asset_path,
            AnimPlayMode mode,
            const std::string& slot_name,
            bool loop,
            float rate,
            float,
            float,
            PhysicsPhase phase = PhysicsPhase::Auto,
            const std::string& = {}) override {
            play_calls.push_back({ue_asset_path, mode, slot_name, phase, loop, rate});
        }
        void StopCharacterAnimationAsset(UeComponentHandle, const std::string& ue_asset_path, float) override {
            stop_calls.push_back(ue_asset_path);
        }
    };

    const std::string ini = R"(
[Mod]
format=1
id=UnifiedAnimCoupling
name=UnifiedAnimCoupling
type=mod

[TargetMesh]
meshes=/Game/Hero/SK_UnifiedBody

[ParameterAllow]
variable=$allow_action
type=int
default=1
min=0
max=1

[ParameterSpeed]
variable=$hand_speed
type=float
default=1.0
min=0.25
max=4.0

[ParameterBlushBase]
variable=$blush_base
type=float
default=0.2
min=0.0
max=1.0

[PhysicsUnified]
ppabp=/Game/ModContent/UnifiedAnimCoupling/Anim/ABP_Unified_PP.ABP_Unified_PP_C
phase=post

[PhysicsProfileChest]
backend=kawaii
damping=lerp(0.18, 0.08, anim.RightHand.playing)
stiffness=0.2
world_damping=0.7
limit_angle=20.0
radius=2.5

[RulePhysicsChest]
tag=Spf.Chest
do=simulate Chest

[AnimationRightHand]
label=Right Hand Layered
asset=/Game/ModContent/UnifiedAnimCoupling/Anims/AS_RightHand
mode=layered_bone
slot=SpfLayer_RightHand
phase=post
root_bones=clavicle_r
loop=true
speed_variable=$hand_speed
when=$allow_action == 1
key=F7

[AnimVarHandIKAlpha]
property=SpfHandIKAlpha
value=anim.RightHand.playing

[MorphBlush]
channel=Face_Blush
value=clamp($blush_base + anim.RightHand.playing * 0.5, 0.0, 1.0)
)";

    IniDocument doc;
    ModProgram prog;
    Check(ParseIniText(ini, "unified_anim.ini", doc) && CompileModProgramFromIni(doc, "", prog),
          "unified_anim_compile_with_anim_playing_expr");
    Check(prog.has_anim_state_consumers && !prog.has_anim_time_consumers,
          "unified_anim_playing_only_has_zero_per_frame_time_tick");

    SpfStateStore store;
    store.PublishGeneration({prog});
    UnifiedAnimBackend backend;
    SpfUeRuntime rt;
    rt.SetBackend(&backend);
    SpfInputRouter input;
    ExprEvalContext env;
    env.target_source = "world";

    const UeComponentHandle comp = 0xCAFE2002ULL;
    Check(rt.OnComponentMeshBound(comp, "/Game/Hero/SK_UnifiedBody", "SK_UnifiedBody", EntitySource::World,
                                  false, false, store, env, true, 100),
          "unified_anim_mesh_bound");
    rt.VerifyAndHealLatePhysics(store, env);

    // Initial idle state: SpfHandIKAlpha == 0, Blush == 0.2, Chest damping == 0.18, zero curve tick!
    Check(std::fabs(backend.anim_scalar_props[comp]["SpfHandIKAlpha"] - 0.0) < 1e-4,
          "unified_anim_idle_ik_alpha_zero");
    Check(std::fabs(backend.morphs[comp]["Face_Blush"] - 0.2f) < 1e-3f,
          "unified_anim_idle_blush_base");
    Check(!store.AnyActiveCurveAnimation(), "unified_anim_idle_zero_curve_tick");
    {
        const auto rules = store.EvaluateActiveNativePhysicsRules(env, "UnifiedAnimCoupling");
        Check(rules.size() == 1 && std::fabs(rules[0].damping - 0.18) < 1e-4,
              "unified_anim_idle_physics_damping");
    }

    // 1) Press F7 -> anim.RightHand.playing flips to 1.0 -> IK alpha=1.0, Blush=0.7, Chest damping=0.08!
    backend.play_calls.clear();
    backend.stop_calls.clear();
    const auto r_on = input.OnKeyEvent(VK_F7, true, 0u, store, env);
    input.OnKeyEvent(VK_F7, false, 0u, store, env);
    rt.ApplyCommands(r_on.commands, store, env);
    Check(backend.play_calls.size() == 1 && std::fabs(backend.play_calls[0].rate - 1.0f) < 1e-4f,
          "unified_anim_f7_starts_at_1x");
    Check(std::fabs(backend.anim_scalar_props[comp]["SpfHandIKAlpha"] - 1.0) < 1e-4,
          "unified_anim_f7_enables_twoboneik_alpha");
    Check(std::fabs(backend.morphs[comp]["Face_Blush"] - 0.7f) < 1e-3f,
          "unified_anim_f7_blends_morph_with_slider");
    Check(!store.AnyActiveCurveAnimation(), "unified_anim_playing_only_still_zero_per_frame_tick");
    {
        const auto rules = store.EvaluateActiveNativePhysicsRules(env, "UnifiedAnimCoupling");
        Check(rules.size() == 1 && std::fabs(rules[0].damping - 0.08) < 1e-4,
              "unified_anim_f7_updates_physics_damping");
    }

    // 2) Drag $hand_speed -> 2.25 live -> emits AnimationsDirty -> updates skeletal rate to 2.25 without stopping!
    backend.play_calls.clear();
    backend.stop_calls.clear();
    std::vector<RuntimeCommand> cmds;
    const int spd_idx = prog.FindVar("$hand_speed");
    Check(store.SetParameterValue("UnifiedAnimCoupling", spd_idx, 2.25, EventSource::Panel, env, cmds),
          "unified_anim_set_speed_slider");
    rt.ApplyCommands(cmds, store, env);
    Check(backend.play_calls.size() == 1 && std::fabs(backend.play_calls[0].rate - 2.25f) < 1e-4f &&
              backend.stop_calls.empty(),
          "unified_anim_live_speed_slider_updates_rate");

    // 3) Flip $allow_action -> 0 -> when= becomes false -> stops skeletal anim cleanly!
    backend.play_calls.clear();
    backend.stop_calls.clear();
    cmds.clear();
    const int allow_idx = prog.FindVar("$allow_action");
    Check(store.SetParameterValue("UnifiedAnimCoupling", allow_idx, 0.0, EventSource::Panel, env, cmds),
          "unified_anim_disable_when_gate");
    rt.ApplyCommands(cmds, store, env);
    Check(backend.stop_calls.size() == 1 &&
              backend.stop_calls[0] == "/Game/ModContent/UnifiedAnimCoupling/Anims/AS_RightHand",
          "unified_anim_when_false_stops_skeletal");

    // 4) Flip $allow_action -> 1 -> when= becomes true -> resumes skeletal anim at current 2.25x speed!
    backend.play_calls.clear();
    backend.stop_calls.clear();
    cmds.clear();
    Check(store.SetParameterValue("UnifiedAnimCoupling", allow_idx, 1.0, EventSource::Panel, env, cmds),
          "unified_anim_reenable_when_gate");
    rt.ApplyCommands(cmds, store, env);
    Check(backend.play_calls.size() == 1 && std::fabs(backend.play_calls[0].rate - 2.25f) < 1e-4f,
          "unified_anim_when_true_resumes_skeletal_at_live_speed");

    // 5) Second F7 press -> stops anim -> SpfHandIKAlpha=0.0, Blush=0.2, Chest damping=0.18!
    backend.stop_calls.clear();
    const auto r_off = input.OnKeyEvent(VK_F7, true, 0u, store, env);
    input.OnKeyEvent(VK_F7, false, 0u, store, env);
    rt.ApplyCommands(r_off.commands, store, env);
    Check(backend.stop_calls.size() == 1 &&
              std::fabs(backend.anim_scalar_props[comp]["SpfHandIKAlpha"] - 0.0) < 1e-4 &&
              std::fabs(backend.morphs[comp]["Face_Blush"] - 0.2f) < 1e-3f,
          "unified_anim_f7_stop_restores_ik_and_morph");

    // 6) anim.<id>.progress on pure skeletal anim activates timer ONLY when referenced!
    const std::string prog_ini = R"(
[Mod]
format=1
id=AnimProgressTest
name=AnimProgressTest
type=mod

[TargetMesh]
meshes=/Game/Hero/SK_ProgBody

[AnimationWave]
asset=/Game/ModContent/AnimProgressTest/Anims/AS_Wave
mode=additive
slot=SpfAdd_Wave
phase=post
duration=2.0
loop=true

[MorphWave]
channel=Wave_Morph
value=anim.Wave.progress
)";
    IniDocument pdoc;
    ModProgram pprog;
    Check(ParseIniText(prog_ini, "anim_prog.ini", pdoc) && CompileModProgramFromIni(pdoc, "", pprog),
          "unified_anim_progress_compile");
    Check(pprog.has_anim_time_consumers, "unified_anim_progress_marks_time_consumer");
    SpfStateStore pstore;
    pstore.PublishGeneration({pprog});
    Check(!pstore.AnyActiveCurveAnimation(), "unified_anim_progress_idle_when_stopped");
    std::vector<RuntimeCommand> pcmds;
    pstore.SetAnimationPlaying("AnimProgressTest", "Wave", true, true, &pcmds, EventSource::Panel);
    Check(pstore.AnyActiveCurveAnimation(), "unified_anim_progress_active_when_playing");
    pcmds.clear();
    pstore.StepCurveAnimations(0.5, env, pcmds);
    SectionAppearanceState papp;
    pstore.EvaluateAppearance("AnimProgressTest", env, papp);
    Check(!pcmds.empty() && std::fabs(papp.morph_values["Wave_Morph"] - 0.25) < 1e-4,
          "unified_anim_progress_steps_to_quarter_cycle");
}

void TestOptimalArchPhase1To4HardeningAndComposition() {
    const auto tmp_dir = std::filesystem::temp_directory_path() / "spf_phase14_regtest";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    // ---- Phase 1: Atomic write, 6-field zero-serial ABA ResolveWeak, RootSet pin/unpin, AsyncLoading reject ----
    {
        const std::string fpath = (tmp_dir / "atomic_test.ini").u8string();
        Check(WriteTextFileAtomic(fpath, "v1\n"), "p1_atomic_write_v1");
        Check(WriteTextFileAtomic(fpath, "v2_replaced\n"), "p1_atomic_write_replace_v2");
        std::ifstream ifs(std::filesystem::u8path(fpath), std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        Check(content == "v2_replaced\n", "p1_atomic_write_content_matches");
    }
    {
        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        FakeUe54Memory mem;
        void* gobj_array = mem.AllocBlob(0x40);
        void* chunk0 = mem.AllocBlob(32 * prof.fuobject_item_size);
        void** chunk_table = reinterpret_cast<void**>(mem.AllocBlob(8 * sizeof(void*)));
        chunk_table[0] = chunk0;
        FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunk_table);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_chunks, 1);

        void* cls_a = mem.MakeObject(prof, nullptr, nullptr, "ClassA", 0x80);
        void* cls_b = mem.MakeObject(prof, nullptr, nullptr, "ClassB", 0x80);
        void* obj = mem.MakeObject(prof, cls_a, nullptr, "ObjOne", 0x80);
        auto reg_zero_serial = [&](void* o, int32_t idx, uint32_t flags) {
            FakeUe54Memory::Put<int32_t>(o, prof.uobj_internal_index, idx);
            uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
            FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, o);
            FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, flags);
            FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 0); // zero-serial ABA scenario!
            FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, idx + 1);
        };
        reg_zero_serial(cls_a, 0, 0u);
        reg_zero_serial(cls_b, 1, 0u);
        reg_zero_serial(obj, 2, 0u);

        Ue54SymbolTable syms;
        syms.gnames = &mem.name_pool;
        syms.gobjects = gobj_array;
        Ue54ReflectionReader refl;
        refl.Configure(prof, syms);

        const UeWeakObjectHandle w = refl.MakeWeak(obj);
        Check(w.IsSet() && refl.ResolveWeak(w) == obj, "p1_weak_zero_serial_resolves_live");

        // RootSet pin & unpin
        bool was_root = false;
        Check(refl.TryPinObjectRootSet(obj, was_root) && !was_root, "p1_rootset_pin_sets_bit");
        uint32_t flags_after_pin = 0;
        std::memcpy(&flags_after_pin, static_cast<uint8_t*>(chunk0) + 2u * prof.fuobject_item_size + prof.fuobject_item_flags, 4);
        Check((flags_after_pin & (1u << 30)) != 0u, "p1_rootset_bit_30_present");
        Check(refl.TryUnpinObjectRootSet(w), "p1_rootset_unpin_succeeds");
        std::memcpy(&flags_after_pin, static_cast<uint8_t*>(chunk0) + 2u * prof.fuobject_item_size + prof.fuobject_item_flags, 4);
        Check((flags_after_pin & (1u << 30)) == 0u, "p1_rootset_bit_30_cleared");

        // AsyncLoading flag (1<<27) rejects ResolveWeak & IsObjectAlive
        FakeUe54Memory::Put<uint32_t>(static_cast<uint8_t*>(chunk0) + 2u * prof.fuobject_item_size, prof.fuobject_item_flags, (1u << 27));
        Check(refl.ResolveWeak(w) == nullptr && !refl.IsObjectAlive(obj), "p1_async_loading_rejected");
        FakeUe54Memory::Put<uint32_t>(static_cast<uint8_t*>(chunk0) + 2u * prof.fuobject_item_size, prof.fuobject_item_flags, 0u);

        // Zero-serial ABA reuse at SAME pointer address with different ClassPrivate -> MUST reject!
        FakeUe54Memory::Put<void*>(obj, prof.uobj_class, cls_b);
        Check(refl.ResolveWeak(w) == nullptr, "p1_zero_serial_aba_class_mismatch_rejected");
    }

    // ---- Phase 2: Multi-Mod Compositor, Composable 3-Slot PPABP, Exclusive Physics Claim, No-Snap Transition, MPC Priority ----
    {
        struct Phase2Backend final : IUeEngineBackend {
            std::unordered_map<int, bool> vis;
            std::unordered_map<int, std::unordered_map<std::string, float>> scalars;
            int restore_slot_calls = 0;
            std::string active_primary_ppabp;
            std::unordered_map<std::string, std::string> linked_tags;
            std::unordered_map<UeNativePhysicsNodeHandle, float> node_damping;
            std::unordered_map<std::string, float> mpc_scalars;
            std::vector<std::string> played_anims;
            std::vector<std::string> stopped_anims;

            void SetMaterialSectionVisible(UeComponentHandle, int, int sec, bool v) override { vis[sec] = v; }
            void SetMorphTargetWeight(UeComponentHandle, const std::string&, float) override {}
            void SetMaterialScalarParam(UeComponentHandle, int slot, const std::string& p, float v) override {
                scalars[slot][p] = v;
            }
            bool RestoreMaterialSlot(UeComponentHandle, int slot) override {
                ++restore_slot_calls;
                scalars.erase(slot);
                return true;
            }
            bool SetMpcScalarParam(const std::string& mpc, const std::string& p, float v) override {
                mpc_scalars[mpc + ":" + p] = v;
                return true;
            }
            UeComponentHandle SpawnAndAttachMesh(
                UeComponentHandle, const std::string&, const std::string&, bool,
                const std::array<float, 9>&, const std::string&, const std::string&) override { return 0; }
            void SetAttachmentVisible(UeComponentHandle, bool) override {}
            void DestroyAttachment(UeComponentHandle) override {}
            void PlayAnimationAsset(UeComponentHandle, const std::string&, AnimPlayMode, bool, float) override {}
            void StopAnimationAsset(UeComponentHandle, const std::string&) override {}
            void PlayCharacterAnimationAsset(
                UeComponentHandle, const std::string& path, AnimPlayMode, const std::string&,
                bool, float, float, float, PhysicsPhase = PhysicsPhase::Auto,
                const std::string& = {}) override {
                played_anims.push_back(path);
            }
            void StopCharacterAnimationAsset(UeComponentHandle, const std::string& path, float) override {
                stopped_anims.push_back(path);
            }
            UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle, const std::string& path) override {
                active_primary_ppabp = path;
                return 0x5501ULL;
            }
            void DestroySecondaryAnimInstance(UeComponentHandle, UeAnimInstanceHandle) override {
                active_primary_ppabp.clear();
            }
            UeAnimInstanceHandle LinkPostProcessAnimGraphByTag(
                UeComponentHandle, const std::string& tag, const std::string& path) override {
                linked_tags[tag] = path;
                return 0x6601ULL;
            }
            void UnlinkPostProcessAnimGraphByTag(UeComponentHandle, const std::string& tag) override {
                linked_tags.erase(tag);
            }
            void ResetSecondaryDynamics(UeAnimInstanceHandle) override {}
            std::vector<UeNativePhysicsNodeHandle> FindExistingNativePhysicsNodesByTag(
                UeComponentHandle, const std::vector<std::string>& tags) override {
                for (const auto& t : tags) {
                    if (t == "Spf.Breast") return {0x9901ULL};
                }
                return {};
            }
            void OverrideNativePhysicsSettings(
                UeComponentHandle, UeNativePhysicsNodeHandle node, const UeNativePhysicsSettings& s) override {
                node_damping[node] = s.damping;
            }
            void RestoreNativePhysicsNode(UeComponentHandle, UeNativePhysicsNodeHandle node) override {
                node_damping.erase(node);
            }
        };

        const char* mod_a_ini = R"(
[Mod]
format=1
id=ModA_Base
priority=0
[Target]
meshes=/Game/Hero/SK_StackBody
[ParameterHideA]
variable=$hide_a
type=int
default=1
[ParameterMatA]
variable=$mat_a
type=float
default=0.75
[SectionA]
sections=2
visible=$hide_a == 0
[MaterialOverrideA]
slot=0
when=true
scalar.Glow=$mat_a
[PhysicsPrimary]
ppabp=/Game/ModA/ABP_Primary.ABP_Primary_C
priority=10
when=true
[PhysicsProfileLow]
backend=kawaii
damping=0.40
[RulePhysLow]
tag=Spf.Breast
priority=5
do=simulate Low
[MPC_Low]
asset=/Game/MPC_Char
priority=1
scalar.Fade=0.25
[AnimationA]
asset=/Game/ModA/AS_PoseA
slot=DefaultSlot
loop=true
)";
        const char* mod_b_ini = R"(
[Mod]
format=1
id=ModB_Addon
priority=10
[Target]
meshes=/Game/Hero/SK_StackBody
[ParameterUseMatB]
variable=$use_mat_b
type=int
default=1
[ParameterUseAddon]
variable=$use_addon
type=int
default=1
[SectionB]
sections=2
visible=true
[MaterialOverrideB]
slot=0
when=$use_mat_b == 1
scalar.Glow=0.95
[PhysicsAddon]
ppabp=/Game/ModB/ABP_Addon.ABP_Addon_C
link_tag=SpfPostPhysicsAddon
priority=20
when=$use_addon == 1
[PhysicsProfileHigh]
backend=kawaii
damping=0.12
[RulePhysHigh]
tag=Spf.Breast
priority=50
do=simulate High
[MPC_High]
asset=/Game/MPC_Char
priority=10
scalar.Fade=0.90
[AnimationB]
asset=/Game/ModB/AS_PoseB
slot=DefaultSlot
loop=true
)";
        IniDocument da, db;
        ModProgram pa, pb;
        Check(ParseIniText(mod_a_ini, "a.ini", da) && CompileModProgramFromIni(da, "", pa), "p2_mod_a_compile");
        Check(ParseIniText(mod_b_ini, "b.ini", db) && CompileModProgramFromIni(db, "", pb), "p2_mod_b_compile");
        SpfStateStore store;
        store.PublishGeneration({pa, pb});

        Phase2Backend backend;
        SpfUeRuntime rt;
        rt.SetBackend(&backend);
        ExprEvalContext env;
        const UeComponentHandle comp = 0xAA01ULL;
        Check(rt.OnComponentMeshBound(comp, "/Game/Hero/SK_StackBody", "SK_StackBody",
                                      EntitySource::World, false, true, store, env, true, 100),
              "p2_stacked_mods_bound");
        rt.VerifyAndHealLatePhysics(store, env);
        rt.SyncMpcOverrides(store, env, false);

        // Hide-wins across stacked mods (ModA hides sec 2 while ModB says visible=true -> sec 2 stays hidden!)
        Check(backend.vis[2] == false, "p2_stacked_section_hide_wins");
        // Primary PPABP owned by ModA stays intact + ModB links into SpfPostPhysicsAddon!
        Check(backend.active_primary_ppabp == "/Game/ModA/ABP_Primary.ABP_Primary_C" &&
                  backend.linked_tags["SpfPostPhysicsAddon"] == "/Game/ModB/ABP_Addon.ABP_Addon_C",
              "p2_composable_primary_and_link_tag_ppabp");
        // Exclusive native physics node claim: priority=50 (0.12) beats priority=5 (0.40)!
        Check(std::fabs(backend.node_damping[0x9901ULL] - 0.12f) < 1e-4f, "p2_physics_rule_exclusive_priority_claim");
        // MPC priority arbitration: priority=10 (0.90) beats priority=1 (0.25)!
        Check(std::fabs(backend.mpc_scalars["/Game/MPC_Char:Fade"] - 0.90f) < 1e-4f, "p2_mpc_priority_first_claim");
        // Cooperative material slot recomposite: when ModB turns off its override, ModA's Glow=0.75 is preserved!
        Check(std::fabs(backend.scalars[0]["Glow"] - 0.95f) < 1e-4f, "p2_stacked_mat_b_initially_wins");
        std::vector<RuntimeCommand> cmds;
        store.SetParameterValue("ModB_Addon", pb.FindVar("$use_mat_b"), 0.0, EventSource::Panel, env, cmds);
        rt.ApplyCommands(cmds, store, env);
        Check(std::fabs(backend.scalars[0]["Glow"] - 0.75f) < 1e-4f, "p2_cooperative_recomposite_preserves_mod_a");

        // Unlinking addon tag when $use_addon -> 0 preserves ModA primary PPABP!
        cmds.clear();
        store.SetParameterValue("ModB_Addon", pb.FindVar("$use_addon"), 0.0, EventSource::Panel, env, cmds);
        rt.ApplyCommands(cmds, store, env);
        Check(backend.active_primary_ppabp == "/Game/ModA/ABP_Primary.ABP_Primary_C" &&
                  backend.linked_tags.count("SpfPostPhysicsAddon") == 0u,
              "p2_unlink_addon_preserves_primary_ppabp");

        // OwnedAnimation slot preemption: playing ModB on DefaultSlot stops ModA on DefaultSlot!
        cmds.clear();
        cmds.push_back({RuntimeCommand::Kind::PlayAnim, "ModA_Base", "A", 0.0, EventSource::Panel});
        rt.ApplyCommands(cmds, store, env);
        cmds.clear();
        cmds.push_back({RuntimeCommand::Kind::PlayAnim, "ModB_Addon", "B", 0.0, EventSource::Panel});
        rt.ApplyCommands(cmds, store, env);
        Check(!backend.stopped_anims.empty() && backend.stopped_anims.back() == "/Game/ModA/AS_PoseA",
              "p2_owned_anim_slot_preemption");

        // No-snap mid-flight transition reversal
        SpfTransitionRunner tr_runner;
        auto res1 = tr_runner.TriggerSectionTransition(comp, 0, "Dissolve", "Fade", 0.0, 1.0, 1.0, false);
        Check(std::fabs(res1.param_value - 0.0) < 1e-6, "p2_transition_start_zero");
        for (int step_i = 0; step_i < 4; ++step_i) tr_runner.Step(0.1);
        auto res2 = tr_runner.TriggerSectionTransition(comp, 0, "Dissolve", "Fade", 0.0, 1.0, 1.0, true);
        Check(res2.reversed_in_flight && std::fabs(res2.param_value - 0.4) < 1e-3,
              "p2_transition_mid_flight_no_snap_reversal");
    }

    // ---- Phase 3: Multi-Instance Scope, Target Context Exprs, Camera-Depth Interact, Duplicate ModID, 3-Way Persisted Merge, Mode 2 Whitelist ----
    {
        const char* role_ini = R"(
[Mod]
format=1
id=Cinderella_Dual
instance_scope=per_role
[Target]
meshes=/Game/Hero/SK_Cinderella
[ParameterOutfit]
variable=$outfit
type=int
default=0
persist=true
[SectionBossCloak]
sections=1
visible=(target.role == "boss") && (target.actor_name ~= "*Boss*") && ($outfit == 0)
[SectionPlayerCoat]
sections=2
visible=target.is_player && ($outfit == 0)
)";
        IniDocument rd;
        ModProgram rp;
        Check(ParseIniText(role_ini, "role.ini", rd) && CompileModProgramFromIni(rd, "", rp), "p3_role_ini_compile");
        Check(rp.instance_scope == InstanceScope::PerRole, "p3_instance_scope_per_role_parsed");

        // Duplicate mod_id rejection
        SpfStateStore store;
        const auto dup_rep = store.PublishGeneration({rp, rp});
        Check(dup_rep.loaded_mods == 1 && dup_rep.failed_mods == 1 && store.Programs().size() == 1u,
              "p3_duplicate_mod_id_rejected_cleanly");

        // Separate PerRole state: player vs boss on the exact same mesh!
        struct RoleBackend final : IUeEngineBackend {
            std::unordered_map<UeComponentHandle, std::unordered_map<int, bool>> vis;
            void SetMaterialSectionVisible(UeComponentHandle c, int, int sec, bool v) override { vis[c][sec] = v; }
            void SetMorphTargetWeight(UeComponentHandle, const std::string&, float) override {}
            void SetMaterialScalarParam(UeComponentHandle, int, const std::string&, float) override {}
            UeComponentHandle SpawnAndAttachMesh(
                UeComponentHandle, const std::string&, const std::string&, bool,
                const std::array<float, 9>&, const std::string&, const std::string&) override { return 0; }
            void SetAttachmentVisible(UeComponentHandle, bool) override {}
            void DestroyAttachment(UeComponentHandle) override {}
            void PlayAnimationAsset(UeComponentHandle, const std::string&, AnimPlayMode, bool, float) override {}
            void StopAnimationAsset(UeComponentHandle, const std::string&) override {}
            UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle, const std::string&) override { return 0; }
            void DestroySecondaryAnimInstance(UeComponentHandle, UeAnimInstanceHandle) override {}
            void ResetSecondaryDynamics(UeAnimInstanceHandle) override {}
        };
        RoleBackend rb;
        SpfUeRuntime rt;
        rt.SetBackend(&rb);
        ExprEvalContext env;
        const UeComponentHandle c_player = 0xCC01ULL;
        const UeComponentHandle c_boss = 0xCC02ULL;
        rt.OnComponentMeshBound(c_player, "/Game/Hero/SK_Cinderella", "SK_Cinderella",
                                EntitySource::World, false, true, store, env, true, 100, "BP_PlayerCinderella_C_0", 10, 1);
        rt.OnComponentMeshBound(c_boss, "/Game/Hero/SK_Cinderella", "SK_Cinderella",
                                EntitySource::Npc, false, false, store, env, false, 100, "BP_BossCinderella_C_0", 11, 2);
        Check(rb.vis[c_player][2] == true && rb.vis[c_player][1] == false &&
                  rb.vis[c_boss][1] == true && rb.vis[c_boss][2] == false,
              "p3_target_role_and_is_player_expressions");

        // Mutate ONLY "boss" scope -> boss cloak hides while player coat stays visible!
        std::vector<RuntimeCommand> cmds;
        Check(store.SetScopedParameterValue("Cinderella_Dual", "boss", rp.FindVar("$outfit"), 1.0,
                                            EventSource::Panel, env, cmds),
              "p3_set_scoped_param_boss");
        rt.ApplyCommands(cmds, store, env);
        Check(rb.vis[c_boss][1] == false && rb.vis[c_player][2] == true, "p3_per_role_isolation_verified");

        // 3-way hot-reload merge vs persisted_: if user left default untouched, adopt new author default!
        const std::string st_file = (tmp_dir / "state_3way.ini").u8string();
        SpfStateStore st_merge;
        st_merge.PublishGeneration({rp});
        Check(st_merge.SavePersistedState(st_file), "p3_save_persisted_default");
        SpfStateStore st_cold;
        Check(st_cold.LoadPersistedState(st_file), "p3_load_persisted_default");
        st_cold.PublishGeneration({rp});
        ModProgram rp_v2 = rp;
        rp_v2.parameters[static_cast<size_t>(rp_v2.FindVar("$outfit"))].default_value = 2.0;
        st_cold.PublishGeneration({rp_v2});
        const auto* st_after = st_cold.FindState("Cinderella_Dual");
        Check(st_after && std::fabs(st_after->configured[static_cast<size_t>(rp_v2.FindVar("$outfit"))] - 2.0) < 1e-6,
              "p3_three_way_merge_adopts_new_author_default_over_stale_persisted_default");

        // Camera-depth [Interact*] tie-breaking: foreground character wins over background at same screen pixel!
        struct DepthInteractBackend final : IUeEngineBackend {
            void SetMaterialSectionVisible(UeComponentHandle, int, int, bool) override {}
            void SetMorphTargetWeight(UeComponentHandle, const std::string&, float) override {}
            void SetMaterialScalarParam(UeComponentHandle, int, const std::string&, float) override {}
            UeComponentHandle SpawnAndAttachMesh(
                UeComponentHandle, const std::string&, const std::string&, bool,
                const std::array<float, 9>&, const std::string&, const std::string&) override { return 0; }
            void SetAttachmentVisible(UeComponentHandle, bool) override {}
            void DestroyAttachment(UeComponentHandle) override {}
            void PlayAnimationAsset(UeComponentHandle, const std::string&, AnimPlayMode, bool, float) override {}
            void StopAnimationAsset(UeComponentHandle, const std::string&) override {}
            UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle, const std::string&) override { return 0; }
            void DestroySecondaryAnimInstance(UeComponentHandle, UeAnimInstanceHandle) override {}
            void ResetSecondaryDynamics(UeAnimInstanceHandle) override {}
            bool DeprojectScreenToWorldRay(float, float, Vec3f& out_origin, Vec3f& out_dir) override {
                out_origin = {0.0f, 0.0f, 0.0f};
                out_dir = {1.0f, 0.0f, 0.0f};
                return true;
            }
            bool ProjectBoneToScreenInSpace(
                UeComponentHandle c, const std::string&, const Vec3f&, std::string_view,
                BoneScreenProjection& out_proj) override {
                out_proj = BoneScreenProjection{};
                out_proj.valid = true;
                out_proj.screen_x = 500.0f;
                out_proj.screen_y = 400.0f;
                out_proj.pixels_per_cm = 10.0f;
                // Component 0xDD01 is far (x=300cm), 0xDD02 is near (x=100cm)
                out_proj.world_pos = {(c == 0xDD01ULL) ? 300.0f : 100.0f, 0.0f, 0.0f};
                return true;
            }
        };
        const char* depth_ini = R"(
[Mod]
format=1
id=DepthTest
[Target]
meshes=/Game/Hero/SK_Depth
[ParameterWinner]
variable=$winner_is_near
type=int
default=0
[InteractChest]
bone=spine_03
radius=10
button=left
require_cursor=false
[RuleHit]
on=interact.press(Chest)
do=
  if target.actor_name == "NearActor"
    $winner_is_near = 1
  else
    $winner_is_near = 2
  endif
)";
        IniDocument dd;
        ModProgram dp;
        Check(ParseIniText(depth_ini, "depth.ini", dd) && CompileModProgramFromIni(dd, "", dp), "p3_depth_ini_compile");
        SpfStateStore dstore;
        dstore.PublishGeneration({dp});
        DepthInteractBackend dbk;
        SpfUeRuntime drt;
        drt.SetBackend(&dbk);
        drt.OnComponentMeshBound(0xDD01ULL, "/Game/Hero/SK_Depth", "SK_Depth", EntitySource::Npc, false, false,
                                 dstore, env, true, 100, "FarActor");
        drt.OnComponentMeshBound(0xDD02ULL, "/Game/Hero/SK_Depth", "SK_Depth", EntitySource::Npc, false, false,
                                 dstore, env, true, 100, "NearActor");
        MouseInputSnapshot ms{};
        ms.x = 500.0;
        ms.y = 400.0;
        ms.over_viewport = true;
        ms.lmb = false;
        std::vector<RuntimeCommand> dcmds;
        drt.TickPointerInteracts(ms, true, dstore, env, dcmds);
        ms.lmb = true;
        drt.TickPointerInteracts(ms, true, dstore, env, dcmds);
        const auto* dst = dstore.FindState("DepthTest");
        Check(dst && std::fabs(dst->effective[static_cast<size_t>(dp.FindVar("$winner_is_near"))] - 1.0) < 1e-6,
              "p3_interact_camera_depth_tiebreak_prefers_foreground");

        // Mode 2 non-collapsing whitelist under global rules
        const char* glob_ini = R"(
[Mod]
format=1
id=GlobalMatRuleTest
type=logic
[MaterialOverrideAll]
scope=global
slot=0
when=true
scalar.Gloss=0.5
)";
        IniDocument gd;
        ModProgram gp;
        Check(ParseIniText(glob_ini, "glob.ini", gd) && CompileModProgramFromIni(gd, "", gp), "p3_glob_compile");
        SpfStateStore gstore;
        gstore.PublishGeneration({rp, gp});
        SpfUe54ClassVTableHooker hooker;
        hooker.RebuildModTargetWhitelist(gstore, rt);
        Check(hooker.IsModWhitelistActive(), "p3_whitelist_stays_active_in_mode2_with_global_rules");
    }

    // ---- Phase 4: Expr Hardening, Compiler Warnings/Multi-Error, Stocking Fix, Log Rotation, Way B Anim Sync, Utoc Disabled, Conflict Detection ----
    {
        // Safe clamp(5, 10, 0) + scientific notation + exact == vs ~= wildcard
        CompiledExpression ce;
        std::string err;
        double val = 0.0;
        ExprEvalContext ctx;
        ctx.target_actor_name = "BP_BossCinderella_C_0";
        Check(CompileExpression("clamp(5, 10, 0) + 1.5e-2 + 2.5E+1", nullptr, nullptr, ce, err) &&
                  EvalExpression(ce, ctx, val, err) && std::fabs(val - 30.015) < 1e-6,
              "p4_expr_safe_clamp_and_scientific_notation");
        Check(CompileExpression("target.actor_name == \"*Boss*\"", nullptr, nullptr, ce, err) &&
                  EvalExpression(ce, ctx, val, err) && std::fabs(val - 0.0) < 1e-6,
              "p4_expr_eq_is_exact_not_wildcard");
        Check(CompileExpression("target.actor_name ~= \"*Boss*\"", nullptr, nullptr, ce, err) &&
                  EvalExpression(ce, ctx, val, err) && std::fabs(val - 1.0) < 1e-6,
              "p4_expr_tilde_eq_matches_wildcard");
        std::string deep(70, '(');
        deep += "1";
        deep.append(70, ')');
        Check(!CompileExpression(deep, nullptr, nullptr, ce, err), "p4_expr_parser_depth_cap_rejects_deep_nesting");

        // Compiler format/min_spf_version/multi-error/warnings + Stocking_Interactive channel fix
        const char* bad_ver_ini = "[Mod]\nformat=99\nid=BadFmt\n";
        IniDocument bd;
        ModProgram bp;
        Check(ParseIniText(bad_ver_ini, "bf.ini", bd) && !CompileModProgramFromIni(bd, "", bp),
              "p4_compiler_rejects_unsupported_format");
        const char* min_ver_ini = "[Mod]\nformat=1\nid=TooNew\nmin_spf_version=9.9.0\n";
        Check(ParseIniText(min_ver_ini, "mn.ini", bd) && !CompileModProgramFromIni(bd, "", bp),
              "p4_compiler_rejects_future_min_spf_version");
        const char* multi_err_ini = R"(
[Mod]
format=1
id=MultiErr
[MorphBad1]
channel=A
value=$missing_a
[MorphBad2]
channel=B
value=$missing_b
)";
        Check(ParseIniText(multi_err_ini, "me.ini", bd) && !CompileModProgramFromIni(bd, "", bp) &&
                  bp.diagnostics.size() >= 2u,
              "p4_compiler_collects_multiple_errors_in_single_pass");

        const char* warn_ini = R"(
[Mod]
format=1
id=WarnTest
[BogusUnknownSection]
foo=1
[MorphTypo]
morph=RealChannelName
)";
        Check(ParseIniText(warn_ini, "w.ini", bd) && CompileModProgramFromIni(bd, "", bp) &&
                  bp.warnings.size() >= 2u,
              "p4_compiler_emits_non_fatal_warnings_for_unknown_section_and_morph_typo");

        IniDocument stock_doc;
        ModProgram stock_prog;
        Check(ParseIniFile("examples\\Stocking_Interactive\\mod.ini", stock_doc) &&
                  CompileModProgramFromIni(stock_doc, "examples\\Stocking_Interactive", stock_prog) &&
                  !stock_prog.morph_bindings.empty() &&
                  stock_prog.morph_bindings[0].channel == "Sock_Bunch_Ankle_L" &&
                  stock_prog.warnings.empty(),
              "p4_stocking_example_uses_channel_key_with_zero_warnings");

        // Log rotation at small cap creates .previous.log
        const std::string log_path = (tmp_dir / "rot.log").u8string();
        SpfLogger::Instance().Initialize(log_path, LogLevel::Info);
        SpfLogger::Instance().SetMaxFileBytes(256u);
        for (int i = 0; i < 12; ++i) {
            SpfLogger::Instance().Log(LogLevel::Info, "TEST", "Rotation payload line %d ----------------", i);
        }
        SpfLogger::Instance().Shutdown();
        SpfLogger::Instance().SetMaxFileBytes(4u * 1024u * 1024u);
        Check(std::filesystem::exists(tmp_dir / "rot.previous.log") &&
                  std::filesystem::exists(tmp_dir / "rot.log"),
              "p4_logger_rotates_to_previous_log");

        // Way B PlayAnim/StopAnim updates SpfStateStore animation playing state!
        const char* anim_b_ini = R"(
[Mod]
format=1
id=UmgAnimMod
[AnimationPose]
asset=/Game/Test/AS_Pose
loop=true
)";
        IniDocument abdoc;
        ModProgram abprog;
        Check(ParseIniText(anim_b_ini, "ab.ini", abdoc) && CompileModProgramFromIni(abdoc, "", abprog), "p4_umg_anim_compile");
        SpfStateStore abstore;
        abstore.PublishGeneration({abprog});
        SpfUiOrchestrator orch;
        std::vector<RuntimeCommand> abcmds;
        const std::unordered_map<std::string, EntityCountSummary> empty_cnts;
        Check(orch.OnBlueprintApiCall("SpfPlayAnim", "UmgAnimMod", "Pose", "", 0.0, abstore, empty_cnts, ctx, abcmds) &&
                  abstore.IsAnimationPlaying("UmgAnimMod", 0),
              "p4_umg_way_b_play_anim_updates_store_playing_state");
        Check(orch.OnBlueprintApiCall("SpfStopAnim", "UmgAnimMod", "Pose", "", 0.0, abstore, empty_cnts, ctx, abcmds) &&
                  !abstore.IsAnimationPlaying("UmgAnimMod", 0),
              "p4_umg_way_b_stop_anim_clears_store_playing_state");

        // IsAuroraModFolderDisabled handles .utoc-only mods with .pak.disabled sibling
        const auto utoc_dir = tmp_dir / "UtocOnlyActiveMod";
        std::filesystem::create_directories(utoc_dir, ec);
        {
            std::ofstream f1(utoc_dir / "Mod_P.utoc", std::ios::binary); f1 << "x";
            std::ofstream f2(utoc_dir / "Legacy.pak.disabled", std::ios::binary); f2 << "y";
        }
        Check(!IsAuroraModFolderDisabled(utoc_dir.u8string()), "p4_utoc_only_mod_not_misclassified_as_disabled");

        // SpfInputRouter::FindConflicts checks force_asi_panel_key + [Rule*] on=key.press(...)
        const char* hk_ini = R"(
[Mod]
format=1
id=RuleConflictMod
[ParameterX]
variable=$x
default=0
[RuleCtrlIns]
on=key.press(Ctrl+Insert)
do=$x = 1
)";
        IniDocument hkd;
        ModProgram hkp;
        Check(ParseIniText(hk_ini, "hk.ini", hkd) && CompileModProgramFromIni(hkd, "", hkp), "p4_rule_conflict_compile");
        SpfStateStore hkstore;
        hkstore.PublishGeneration({hkp});
        SpfInputRouter hkrouter;
        hkrouter.SetGlobalConfig(GlobalConfig::Defaults());
        const auto hk_conf = hkrouter.FindConflicts(hkstore);
        Check(!hk_conf.empty(), "p4_find_conflicts_detects_rule_and_force_asi_panel_key");
    }

    std::filesystem::remove_all(tmp_dir, ec);
}

void TestThirdPartyPakImportAndConflictSafety() {
    // 1) Distinct Chinese folder names must produce distinct ASCII mod_ids without colliding on SPF_ConvertedMod
    DiscoveredPakArchiveInfo pak_zh_a;
    pak_zh_a.folder_name = "阿芙泳装";
    pak_zh_a.skeletal_mesh_paths = {"/Game/ArtRes/CharRes/Hero/Alf/SK_AlfDefault_C_Body01"};
    pak_zh_a.abp_asset_paths = {
        "/Game/ModHub/Configs/ABP_Bridge_alf_toggle",
        "/Game/ModHub/Core/ABP_ModBridge",
        "/Game/ModHub/Core/ABP_ModPassThrough",
        "/Game/ArtRes/CharRes/Hero/Alf/PPABP_AlfCustom",
    };

    DiscoveredPakArchiveInfo pak_zh_b;
    pak_zh_b.folder_name = "雾宁礼服";
    pak_zh_b.skeletal_mesh_paths = {"/Game/ArtRes/CharRes/Hero/Munin/SK_MuninDefault_C_Body01"};

    SpfConvertOptions imp_opts;
    imp_opts.author = "SPF Imported Pak";
    imp_opts.emit_default_toggle = false;
    imp_opts.enable_discovered_ppabp = true;
    imp_opts.include_wbp_template = false;

    const std::string ini_a = GenerateSpfModIniFromArchive(pak_zh_a, imp_opts);
    const std::string ini_b = GenerateSpfModIniFromArchive(pak_zh_b, imp_opts);

    IniDocument doc_a, doc_b;
    ModProgram prog_a, prog_b;
    Check(ParseIniText(ini_a, "zh_a.ini", doc_a) && CompileModProgramFromIni(doc_a, ".", prog_a) &&
              prog_a.warnings.empty(),
          "tp_pak_chinese_a_compiles_cleanly");
    Check(ParseIniText(ini_b, "zh_b.ini", doc_b) && CompileModProgramFromIni(doc_b, ".", prog_b) &&
              prog_b.warnings.empty(),
          "tp_pak_chinese_b_compiles_cleanly");
    Check(!prog_a.mod_id.empty() && !prog_b.mod_id.empty() && prog_a.mod_id != prog_b.mod_id,
          "tp_pak_chinese_folders_generate_distinct_ids");
    Check(prog_a.toggle_groups.empty() && prog_a.author == "SPF Imported Pak",
          "tp_pak_import_omits_dummy_toggle_group_and_marks_author");
    Check(prog_a.physics_layers.size() == 1 &&
              prog_a.physics_layers[0].ppabp_path == "/Game/ArtRes/CharRes/Hero/Alf/PPABP_AlfCustom.PPABP_AlfCustom_C" &&
              prog_a.physics_layers[0].allow_when_disabled,
          "tp_pak_unlock_ppabp_filters_modhub_bridge_abps_and_mounts_real_physics");

    // 2) CustomMeshProfileDraft in-place round-trip preserves author=SPF Imported Pak, multi-mesh targets, and [PhysicsLayer0]
    CustomMeshProfileDraft draft;
    draft.mod_id = prog_a.mod_id;
    draft.display_name = prog_a.display_name;
    draft.author = "SPF Imported Pak";
    draft.asset_path = "/Game/ArtRes/CharRes/Hero/Alf/SK_AlfDefault_C_Body01";
    draft.short_name = "SK_AlfDefault_C_Body01";
    draft.extra_asset_paths.push_back("/Game/ArtRes/CharRes/Hero/Alf/SK_AlfDefault_C_State01_Body01");
    draft.physics_layers.push_back({"/Game/ArtRes/CharRes/Hero/Alf/PPABP_AlfCustom.PPABP_AlfCustom_C", true});
    draft.baseline_visibility[2] = false;
    CustomSlotGroupEntry grp;
    grp.id = "coat";
    grp.label = "外套";
    grp.slots = {0};
    grp.hotkey = ParseKeyBinding("NumPad1");
    draft.slot_groups.push_back(grp);

    const std::string saved_ini = SerializeCustomMeshProfileIni(draft);
    const std::string tmp_ini = "build\\tests\\test_tp_pak_roundtrip.ini";
    WriteTextFileAtomic(tmp_ini, saved_ini);
    CustomMeshProfileDraft loaded;
    Check(LoadCustomMeshProfileFromIni(tmp_ini, loaded), "tp_pak_draft_roundtrip_loads");
    Check(loaded.author == "SPF Imported Pak" && loaded.extra_asset_paths.size() == 1 &&
              loaded.extra_asset_paths[0] == "/Game/ArtRes/CharRes/Hero/Alf/SK_AlfDefault_C_State01_Body01" &&
              loaded.physics_layers.size() == 1 &&
              loaded.physics_layers[0].ppabp_path == "/Game/ArtRes/CharRes/Hero/Alf/PPABP_AlfCustom.PPABP_AlfCustom_C" &&
              loaded.physics_layers[0].allow_when_disabled &&
              loaded.slot_groups.size() == 1 && loaded.baseline_visibility.count(2) == 1,
          "tp_pak_draft_roundtrip_preserves_author_multimesh_physics_and_slots");

    IniDocument saved_doc;
    ModProgram saved_prog;
    Check(ParseIniText(saved_ini, "saved.ini", saved_doc) && CompileModProgramFromIni(saved_doc, ".", saved_prog) &&
              saved_prog.target_mesh_paths.size() == 2 &&
              saved_prog.physics_layers.size() == 1 && saved_prog.physics_layers[0].allow_when_disabled &&
              saved_prog.toggle_groups.size() == 1,
          "tp_pak_saved_profile_compiles_with_multimesh_physics_and_toggle");

    std::error_code ec;
    std::filesystem::remove(tmp_ini, ec);

    // 3) Runtime coexistence: before user adds slot controls, third-party Pak ShowMaterialSection passes through (returns true);
    //    after user manages slot 0 in SPF, FilterGameShowMaterialSection overrides slot 0 (returns false + io_visible=true)
    //    while unmanaged slot 3 still passes through (returns true)!
    {
        SpfStateStore st;
        st.PublishGeneration({prog_a});
        MockUeBackend mock;
        SpfUeRuntime rt;
        rt.SetBackend(&mock);
        const UeComponentHandle comp = 0x55A1;
        ExprEvalContext env;
        Check(rt.OnComponentMeshBound(
                  comp, "/Game/ArtRes/CharRes/Hero/Alf/SK_AlfDefault_C_Body01",
                  "SK_AlfDefault_C_Body01", EntitySource::World, false, true, st, env, true),
              "tp_pak_binds_imported_component");
        bool v0 = false;
        bool v3 = false;
        Check(rt.FilterGameShowMaterialSection(comp, 0, v0) && !v0,
              "tp_pak_unmanaged_slot_passes_through_before_spf_edits");
        Check(rt.FilterGameShowMaterialSection(comp, 3, v3) && !v3,
              "tp_pak_unmanaged_other_slot_passes_through");

        st.PublishGeneration({saved_prog});
        rt.ResyncAllComponents(st, env);
        // Slot 0 is managed by ToggleGroup (state 0 = shown); slot 2 is baseline hidden; slot 3 is unmanaged.
        bool v0_hide = false;
        bool v2_show = true;
        bool v3_hide = false;
        Check(!rt.FilterGameShowMaterialSection(comp, 0, v0_hide) && v0_hide,
              "tp_pak_managed_slot_blocks_conflicting_third_party_hide");
        Check(!rt.FilterGameShowMaterialSection(comp, 2, v2_show) && !v2_show,
              "tp_pak_baseline_hidden_slot_blocks_conflicting_show");
        Check(rt.FilterGameShowMaterialSection(comp, 3, v3_hide) && !v3_hide,
              "tp_pak_unmanaged_slot3_still_passes_through_after_edits");
    }
}

void TestStutterFreeRememberFNameAndZeroPoolScan() {
    // 1) Verify Ue54ReflectionReader::RememberFName serves both unnumbered and numbered FNames in O(1)
    //    WITHOUT ever scanning FNamePool (tested against an empty zero-cursor FNamePool where any scan fails!).
    {
        alignas(16) uint8_t empty_gnames[0x10 + 8192 * sizeof(void*)]{};
        Ue54ReflectionReader refl;
        Ue54SymbolTable syms;
        syms.gnames = empty_gnames;
        refl.Configure(Ue54OffsetsProfile::Defaults(), syms);

        Check(refl.MakeFName("Opacity Translucent Value").IsNone(),
              "remember_fname_empty_pool_misses_before_remember");

        refl.RememberFName("Opacity Translucent Value", UeFName{4242, 0});
        const UeFName f_op = refl.MakeFName("opacity translucent value");
        Check(f_op.comparison_index == 4242 && f_op.number == 0,
              "remember_fname_serves_unnumbered_name_zero_pool_scan");

        refl.RememberFName("LayerMask_2", UeFName{7777, 3});
        const UeFName f_num = refl.MakeFName("layermask_2");
        const UeFName f_base = refl.MakeFName("LayerMask");
        const UeFName f_num5 = refl.MakeFName("LayerMask_5");
        Check(f_num.comparison_index == 7777 && f_num.number == 3,
              "remember_fname_serves_numbered_name_zero_pool_scan");
        Check(f_base.comparison_index == 7777 && f_base.number == 0,
              "remember_fname_also_caches_base_for_numbered_name");
        Check(f_num5.comparison_index == 7777 && f_num5.number == 6,
              "remember_fname_derives_sibling_numbered_name_zero_pool_scan");
    }

    // 2) Verify SpfUeRuntime::EntityCountRevision increments only on bind/unbind topology mutations.
    {
        const char* ini = R"(
[Mod]
format=1
id=TopoRevTest
name=TopoRevTest
[TargetMesh]
meshes=/Game/Hero/SK_Topo
[ToggleGroupA]
managed=0
state.0.label=On
state.1.label=Off
state.1.hide=0
)";
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniText(ini, "topo.ini", doc) && CompileModProgramFromIni(doc, "", prog),
              "topo_rev_mod_compiles");
        SpfStateStore st;
        st.PublishGeneration({prog});
        MockUeBackend mock;
        SpfUeRuntime rt;
        rt.SetBackend(&mock);
        const uint64_t r0 = rt.EntityCountRevision();
        ExprEvalContext env;
        Check(rt.OnComponentMeshBound(0x9001, "/Game/Hero/SK_Topo", "SK_Topo",
                                      EntitySource::World, false, false, st, env, true),
              "topo_rev_bind_ok");
        const uint64_t r1 = rt.EntityCountRevision();
        Check(r1 > r0, "topo_rev_bumps_on_bind");
        rt.OnComponentUnregistered(0x9001);
        const uint64_t r2 = rt.EntityCountRevision();
        Check(r2 > r1, "topo_rev_bumps_on_unbind");
        rt.OnComponentUnregistered(0x9001); // Removing nonexistent handle must NOT bump revision
        Check(rt.EntityCountRevision() == r2, "topo_rev_stable_on_noop_unbind");
    }
}

struct AntiFadePeCapture {
    Ue54ReflectionReader* refl = nullptr;
    int ignore_dither_calls = 0;
    bool last_ignore_dither = false;
    int64_t last_ignore_reason = -1;
    std::vector<std::string> console_cmds;
    int mpc_set_scalar_calls = 0;
    UeFName last_mpc_param_fn{};
    float last_mpc_scalar_val = -1.0f;
};
AntiFadePeCapture* g_antifade_pe = nullptr;

void __fastcall FakeAntiFadeProcessEvent(void* /*uobj*/, void* ufunc, void* params) {
    if (!g_antifade_pe || !g_antifade_pe->refl || !ufunc || !params) return;
    const std::string fn = g_antifade_pe->refl->GetObjectName(ufunc);
    const auto ps = g_antifade_pe->refl->EnumerateFunctionParams(ufunc);
    if (fn == "SetIgnoreDither") {
        ++g_antifade_pe->ignore_dither_calls;
        for (const auto& p : ps) {
            if (p.name == "In_IgnoreDither") g_antifade_pe->last_ignore_dither = Ue54ReflectionReader::ReadBoolParam(params, p);
            else if (p.name == "Reason") g_antifade_pe->last_ignore_reason = Ue54ReflectionReader::ReadIntParam(params, p);
        }
    } else if (fn == "ExecuteConsoleCommand") {
        for (const auto& p : ps) {
            if (p.name == "Command") {
                g_antifade_pe->console_cmds.push_back(
                    Ue54ReflectionReader::ReadStringOrNameParam(params, p, *g_antifade_pe->refl));
            }
        }
    } else if (fn == "SetScalarParameterValue") {
        ++g_antifade_pe->mpc_set_scalar_calls;
        for (const auto& p : ps) {
            if (p.name == "ParameterName") {
                std::memcpy(&g_antifade_pe->last_mpc_param_fn, static_cast<const uint8_t*>(params) + p.offset, sizeof(UeFName));
            } else if (p.name == "ParameterValue") {
                g_antifade_pe->last_mpc_scalar_val = static_cast<float>(Ue54ReflectionReader::ReadFloatOrDoubleParam(params, p));
            }
        }
    }
}

void TestSilverPalaceNativeAntiFadeAndZeroScanMpc() {
    const Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    FakeUe54Memory mem;

    // Build FUObjectArray with 256 slots
    void* gobj_array = mem.AllocBlob(0x40);
    void* chunk0 = mem.AllocBlob(256u * prof.fuobject_item_size);
    void** chunks = static_cast<void**>(mem.AllocBlob(sizeof(void*) * 2));
    chunks[0] = chunk0;
    FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunks);
    FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_chunks, 1);
    int32_t next_idx = 0;
    auto reg_obj = [&](void* obj) {
        const int32_t idx = next_idx++;
        FakeUe54Memory::Put<int32_t>(obj, prof.uobj_internal_index, idx);
        uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
        FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, obj);
        FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
        FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 7000 + idx);
    };

    const uint32_t pay_off = prof.fprop_offset_internal + 0x2Cu;
    auto make_struct_prop = [&](const std::string& name, uint32_t off, int32_t esz, void* inner_struct, void* next) {
        void* fp = mem.MakeProp(prof, name, off, esz, 0x0ULL, next, "StructProperty");
        FakeUe54Memory::Put<void*>(fp, pay_off, inner_struct);
        return fp;
    };
    auto make_arr_prop = [&](const std::string& name, uint32_t off, void* inner_prop, void* next) {
        void* fp = mem.MakeProp(prof, name, off, 16, 0x0ULL, next, "ArrayProperty");
        FakeUe54Memory::Put<void*>(fp, pay_off, inner_prop);
        return fp;
    };

    // Core classes & CDOs
    void* cls_class = mem.MakeObject(prof, nullptr, nullptr, "Class", 0x100);
    FakeUe54Memory::Put<void*>(cls_class, prof.uobj_class, cls_class);

    // KismetSystemLibrary + ExecuteConsoleCommand(WorldContextObject, Command, SpecificPlayer)
    void* cls_ksl = mem.MakeObject(prof, cls_class, nullptr, "KismetSystemLibrary", 0x100);
    void* p_cmd_pc = mem.MakeProp(prof, "SpecificPlayer", 0x18, 8, 0x80ULL, nullptr, "ObjectProperty");
    void* p_cmd_str = mem.MakeProp(prof, "Command", 0x08, static_cast<int32_t>(sizeof(UeFString)), 0x80ULL, p_cmd_pc, "StrProperty");
    void* p_cmd_w = mem.MakeProp(prof, "WorldContextObject", 0x00, 8, 0x80ULL, p_cmd_str, "ObjectProperty");
    void* fn_exec_cmd = mem.MakeFunction(prof, cls_ksl, "ExecuteConsoleCommand", p_cmd_w, 0x20, nullptr);
    FakeUe54Memory::Put<void*>(cls_ksl, prof.ustruct_children, fn_exec_cmd);
    void* ksl_cdo = mem.MakeObject(prof, cls_ksl, nullptr, "Default__KismetSystemLibrary", 0x60);

    // KismetMaterialLibrary + SetScalarParameterValue(WorldContextObject, Collection, ParameterName, ParameterValue)
    void* cls_kml = mem.MakeObject(prof, cls_class, nullptr, "KismetMaterialLibrary", 0x100);
    void* p_ms_val = mem.MakeProp(prof, "ParameterValue", 0x18, 4, 0x80ULL, nullptr, "FloatProperty");
    void* p_ms_nam = mem.MakeProp(prof, "ParameterName", 0x10, static_cast<int32_t>(sizeof(UeFName)), 0x80ULL, p_ms_val, "NameProperty");
    void* p_ms_col = mem.MakeProp(prof, "Collection", 0x08, 8, 0x80ULL, p_ms_nam, "ObjectProperty");
    void* p_ms_w = mem.MakeProp(prof, "WorldContextObject", 0x00, 8, 0x80ULL, p_ms_col, "ObjectProperty");
    void* fn_set_mpc = mem.MakeFunction(prof, cls_kml, "SetScalarParameterValue", p_ms_w, 0x20, nullptr);
    FakeUe54Memory::Put<void*>(cls_kml, prof.ustruct_children, fn_set_mpc);
    void* kml_cdo = mem.MakeObject(prof, cls_kml, nullptr, "Default__KismetMaterialLibrary", 0x60);

    // UMaterialParameterCollection + FCollectionScalarParameter(ParameterName)
    void* st_mpc_scalar = mem.MakeObject(prof, cls_class, nullptr, "CollectionScalarParameter", 0x100);
    void* fp_mpc_pname = mem.MakeProp(prof, "ParameterName", 0x00, static_cast<int32_t>(sizeof(UeFName)), 0x0ULL, nullptr, "NameProperty");
    FakeUe54Memory::Put<void*>(st_mpc_scalar, prof.ustruct_child_properties, fp_mpc_pname);
    void* cls_mpc = mem.MakeObject(prof, cls_class, nullptr, "MaterialParameterCollection", 0x100);
    void* fp_mpc_inner = make_struct_prop("ScalarParameters", 0x00, 0x20, st_mpc_scalar, nullptr);
    void* fp_mpc_arr = make_arr_prop("ScalarParameters", 0x40, fp_mpc_inner, nullptr);
    FakeUe54Memory::Put<void*>(cls_mpc, prof.ustruct_child_properties, fp_mpc_arr);
    void* pkg_mpc = mem.MakeObject(prof, nullptr, nullptr, "/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Weather", 0x40);
    void* mpc_weather = mem.MakeObject(prof, cls_mpc, pkg_mpc, "MPC_Weather", 0x80);
    void* mpc_scalar_buf = mem.AllocBlob(0x40);
    const UeFName fn_cam_dither_ws = mem.AllocName("CameraDitherRadiusWS");
    FakeUe54Memory::Put<UeFName>(mpc_scalar_buf, 0x00, fn_cam_dither_ws);
    FakeUe54Memory::Put<void*>(mpc_weather, 0x40, mpc_scalar_buf);
    FakeUe54Memory::Put<int32_t>(mpc_weather, 0x48, 1);
    FakeUe54Memory::Put<int32_t>(mpc_weather, 0x4C, 1);

    // 1) SPCameraGameSystem + SetIgnoreDither(bool In_IgnoreDither, uint8 Reason)
    void* cls_cam_sys = mem.MakeObject(prof, cls_class, nullptr, "SPCameraGameSystem", 0x100);
    void* p_reason = mem.MakeProp(prof, "Reason", 0x01, 1, 0x80ULL, nullptr, "EnumProperty");
    void* p_ign = mem.MakeProp(prof, "In_IgnoreDither", 0x00, 1, 0x80ULL, p_reason, "BoolProperty");
    void* fn_ign = mem.MakeFunction(prof, cls_cam_sys, "SetIgnoreDither", p_ign, 0x04, nullptr);
    FakeUe54Memory::Put<void*>(cls_cam_sys, prof.ustruct_children, fn_ign);
    void* obj_cam_sys = mem.MakeObject(prof, cls_cam_sys, nullptr, "SPCameraGameSystem_0", 0x80);

    // 2) RoleManagerConfig + BP_RoleManagerSystem_C : SPRoleManagerSystem
    void* st_dither_ws_cfg = mem.MakeObject(prof, cls_class, nullptr, "CameraDitherRadiusWSConfig", 0x100);
    void* fp_ws_coeff = mem.MakeProp(prof, "DitherRadiusWSDefaultCoefficient", 0x08, 4, 0x0ULL, nullptr, "FloatProperty");
    FakeUe54Memory::Put<void*>(st_dither_ws_cfg, prof.ustruct_child_properties, fp_ws_coeff);
    void* cls_role_cfg = mem.MakeObject(prof, cls_class, nullptr, "RoleManagerConfig", 0x100);
    void* fp_rc4 = make_struct_prop("CameraDitherRadiusWSConfig", 0x50, 0x18, st_dither_ws_cfg, nullptr);
    void* fp_rc3 = mem.MakeProp(prof, "DitherTriggerDistanceDynamicRatio", 0x48, 4, 0x0ULL, fp_rc4, "FloatProperty");
    void* fp_rc2 = mem.MakeProp(prof, "DitherTriggerDistanceMax", 0x44, 4, 0x0ULL, fp_rc3, "FloatProperty");
    void* fp_rc1 = mem.MakeProp(prof, "DitherTriggerDistanceMin", 0x40, 4, 0x0ULL, fp_rc2, "FloatProperty");
    FakeUe54Memory::Put<void*>(cls_role_cfg, prof.ustruct_child_properties, fp_rc1);
    void* obj_role_cfg = mem.MakeObject(prof, cls_role_cfg, nullptr, "DA_RoleManagerConfig", 0x80);
    FakeUe54Memory::Put<float>(obj_role_cfg, 0x40, 150.0f);
    FakeUe54Memory::Put<float>(obj_role_cfg, 0x44, 400.0f);
    FakeUe54Memory::Put<float>(obj_role_cfg, 0x48, 1.3f);
    FakeUe54Memory::Put<float>(obj_role_cfg, 0x58, 1.0f);
    void* cls_role_sys = mem.MakeObject(prof, cls_class, nullptr, "SPRoleManagerSystem", 0x100);
    void* fp_rm_cfg = mem.MakeProp(prof, "RoleManagerConfig", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
    FakeUe54Memory::Put<void*>(cls_role_sys, prof.ustruct_child_properties, fp_rm_cfg);
    void* cls_bp_role_sys = mem.MakeObject(prof, cls_class, nullptr, "BP_RoleManagerSystem_C", 0x100);
    FakeUe54Memory::Put<void*>(cls_bp_role_sys, prof.ustruct_super, cls_role_sys);
    void* obj_role_sys = mem.MakeObject(prof, cls_bp_role_sys, nullptr, "BP_RoleManagerSystem_C_0", 0x80);
    FakeUe54Memory::Put<void*>(obj_role_sys, 0x40, obj_role_cfg);

    // 3) NPCFlowConfig + NPCFlowManager
    void* cls_flow_cfg = mem.MakeObject(prof, cls_class, nullptr, "NPCFlowConfig", 0x100);
    void* fp_f7 = mem.MakeProp(prof, "StopedNPCFadeDelay", 0x58, 4, 0x0ULL, nullptr, "FloatProperty");
    void* fp_f6 = mem.MakeProp(prof, "CollisionFadeRatio", 0x54, 4, 0x0ULL, fp_f7, "FloatProperty");
    void* fp_f5 = mem.MakeProp(prof, "HorseCollisionFadeRadius", 0x50, 4, 0x0ULL, fp_f6, "FloatProperty");
    void* fp_f4 = mem.MakeProp(prof, "CollisionFadeRadius", 0x4C, 4, 0x0ULL, fp_f5, "FloatProperty");
    void* fp_f3 = mem.MakeProp(prof, "CameraHideFadeRatio", 0x48, 4, 0x0ULL, fp_f4, "FloatProperty");
    void* fp_f2 = mem.MakeProp(prof, "CameraHideCheckRadius", 0x44, 4, 0x0ULL, fp_f3, "FloatProperty");
    void* fp_f1 = mem.MakeProp(prof, "CameraAroundCheckRadius", 0x40, 4, 0x0ULL, fp_f2, "FloatProperty");
    FakeUe54Memory::Put<void*>(cls_flow_cfg, prof.ustruct_child_properties, fp_f1);
    void* obj_flow_cfg = mem.MakeObject(prof, cls_flow_cfg, nullptr, "NPCFlowConfig", 0x80);
    FakeUe54Memory::Put<float>(obj_flow_cfg, 0x40, 200.0f);
    FakeUe54Memory::Put<float>(obj_flow_cfg, 0x44, 120.0f);
    FakeUe54Memory::Put<float>(obj_flow_cfg, 0x48, 0.30f);
    FakeUe54Memory::Put<float>(obj_flow_cfg, 0x4C, 80.0f);
    FakeUe54Memory::Put<float>(obj_flow_cfg, 0x50, 110.0f);
    FakeUe54Memory::Put<float>(obj_flow_cfg, 0x54, 0.25f);
    FakeUe54Memory::Put<float>(obj_flow_cfg, 0x58, 3.5f);
    void* cls_flow_mgr = mem.MakeObject(prof, cls_class, nullptr, "NPCFlowManager", 0x100);
    void* fp_fm_cfg = mem.MakeProp(prof, "NPCFlowConfig", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
    FakeUe54Memory::Put<void*>(cls_flow_mgr, prof.ustruct_child_properties, fp_fm_cfg);
    void* obj_flow_mgr = mem.MakeObject(prof, cls_flow_mgr, nullptr, "NPCFlowManager_0", 0x80);
    FakeUe54Memory::Put<void*>(obj_flow_mgr, 0x40, obj_flow_cfg);

    // 4) NPCCrowdConfig + NPCCrowdManager
    void* cls_crowd_cfg = mem.MakeObject(prof, cls_class, nullptr, "NPCCrowdConfig", 0x100);
    void* fp_c2 = mem.MakeProp(prof, "CameraHideFadeTimeDelay", 0x44, 4, 0x0ULL, nullptr, "FloatProperty");
    void* fp_c1 = mem.MakeProp(prof, "CameraHideFadeRatio", 0x40, 4, 0x0ULL, fp_c2, "FloatProperty");
    FakeUe54Memory::Put<void*>(cls_crowd_cfg, prof.ustruct_child_properties, fp_c1);
    void* obj_crowd_cfg = mem.MakeObject(prof, cls_crowd_cfg, nullptr, "DA_NPCCrowdManagerConfig", 0x80);
    FakeUe54Memory::Put<float>(obj_crowd_cfg, 0x40, 0.35f);
    FakeUe54Memory::Put<float>(obj_crowd_cfg, 0x44, 0.5f);
    void* cls_crowd_mgr = mem.MakeObject(prof, cls_class, nullptr, "NPCCrowdManager", 0x100);
    void* fp_cm_cfg = mem.MakeProp(prof, "CrowdConfig", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
    FakeUe54Memory::Put<void*>(cls_crowd_mgr, prof.ustruct_child_properties, fp_cm_cfg);
    void* obj_crowd_mgr = mem.MakeObject(prof, cls_crowd_mgr, nullptr, "NPCCrowdManager_0", 0x80);
    FakeUe54Memory::Put<void*>(obj_crowd_mgr, 0x40, obj_crowd_cfg);

    // 5) ScenarioConfig.DPlayerCollisionData + ScenarioPlayerManager
    void* st_dplayer_col = mem.MakeObject(prof, cls_class, nullptr, "DPlayerCollisionData", 0x100);
    void* fp_dp3 = mem.MakeProp(prof, "Opacity", 0x08, 4, 0x0ULL, nullptr, "FloatProperty");
    void* fp_dp2 = mem.MakeProp(prof, "CollisionFadeRadius", 0x04, 4, 0x0ULL, fp_dp3, "FloatProperty");
    void* fp_dp1 = mem.MakeProp(prof, "HorseCollisionFadeRadius", 0x00, 4, 0x0ULL, fp_dp2, "FloatProperty");
    FakeUe54Memory::Put<void*>(st_dplayer_col, prof.ustruct_child_properties, fp_dp1);
    void* cls_scen_cfg = mem.MakeObject(prof, cls_class, nullptr, "ScenarioConfig", 0x100);
    void* fp_sc_dp = make_struct_prop("DPlayerCollisionData", 0x40, 0x10, st_dplayer_col, nullptr);
    FakeUe54Memory::Put<void*>(cls_scen_cfg, prof.ustruct_child_properties, fp_sc_dp);
    void* obj_scen_cfg = mem.MakeObject(prof, cls_scen_cfg, nullptr, "DA_ScenarioConfig", 0x80);
    FakeUe54Memory::Put<float>(obj_scen_cfg, 0x40, 100.0f);
    FakeUe54Memory::Put<float>(obj_scen_cfg, 0x44, 75.0f);
    FakeUe54Memory::Put<float>(obj_scen_cfg, 0x48, 0.20f);
    void* cls_scen_mgr = mem.MakeObject(prof, cls_class, nullptr, "ScenarioPlayerManager", 0x100);
    void* fp_sm_cfg = mem.MakeProp(prof, "ScenarioConfig", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
    FakeUe54Memory::Put<void*>(cls_scen_mgr, prof.ustruct_child_properties, fp_sm_cfg);
    void* obj_scen_mgr = mem.MakeObject(prof, cls_scen_mgr, nullptr, "ScenarioPlayerManager_0", 0x80);
    FakeUe54Memory::Put<void*>(obj_scen_mgr, 0x40, obj_scen_cfg);

    // SPGameSystemManager -> m_mapGameSystem (6 slots: slot 2 intentionally freed via AllocationFlags!)
    struct FakeMapElem {
        void* key;
        void* val;
        int32_t hash_next;
        int32_t hash_idx;
    };
    auto* map_elems = static_cast<FakeMapElem*>(mem.AllocBlob(sizeof(FakeMapElem) * 6));
    map_elems[0] = {cls_cam_sys, obj_cam_sys, -1, 0};
    map_elems[1] = {cls_role_sys, obj_role_sys, -1, 1};
    map_elems[2] = {reinterpret_cast<void*>(static_cast<uintptr_t>(0xDEADBEEFULL)),
                    reinterpret_cast<void*>(static_cast<uintptr_t>(0xBAD00001ULL)), -1, -1}; // freed slot!
    map_elems[3] = {cls_flow_mgr, obj_flow_mgr, -1, 2};
    map_elems[4] = {cls_crowd_mgr, obj_crowd_mgr, -1, 3};
    map_elems[5] = {cls_scen_mgr, obj_scen_mgr, -1, 4};

    void* cls_gsm = mem.MakeObject(prof, cls_class, nullptr, "SPGameSystemManager", 0x100);
    void* fp_gsm_map = mem.MakeProp(prof, "m_mapGameSystem", 0x40, 0x50, 0x0ULL, nullptr, "MapProperty");
    FakeUe54Memory::Put<void*>(cls_gsm, prof.ustruct_child_properties, fp_gsm_map);
    void* obj_gsm = mem.MakeObject(prof, cls_gsm, nullptr, "SPGameSystemManager_0", 0xC0);
    FakeUe54Memory::Put<void*>(obj_gsm, 0x40 + 0x00, map_elems);
    FakeUe54Memory::Put<int32_t>(obj_gsm, 0x40 + 0x08, 6);    // ArrayNum
    FakeUe54Memory::Put<int32_t>(obj_gsm, 0x40 + 0x0C, 8);    // ArrayMax
    FakeUe54Memory::Put<uint32_t>(obj_gsm, 0x40 + 0x10, 0x3Bu); // bits 0,1,3,4,5 set (bit 2 cleared = freed!)
    FakeUe54Memory::Put<int32_t>(obj_gsm, 0x40 + 0x28, 6);    // NumBits
    FakeUe54Memory::Put<int32_t>(obj_gsm, 0x40 + 0x2C, 128);  // MaxBits

    // SPLuaGameInstance -> GameSystemManager, UWorld -> OwningGameInstance
    void* cls_gi = mem.MakeObject(prof, cls_class, nullptr, "SPLuaGameInstance", 0x100);
    void* fp_gi_gsm = mem.MakeProp(prof, "GameSystemManager", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
    FakeUe54Memory::Put<void*>(cls_gi, prof.ustruct_child_properties, fp_gi_gsm);
    void* obj_gi = mem.MakeObject(prof, cls_gi, nullptr, "BP_SPLuaGameInstanceDev_C_0", 0x80);
    FakeUe54Memory::Put<void*>(obj_gi, 0x40, obj_gsm);

    void* cls_world = mem.MakeObject(prof, cls_class, nullptr, "World", 0x100);
    void* fp_w_gi = mem.MakeProp(prof, "OwningGameInstance", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
    FakeUe54Memory::Put<void*>(cls_world, prof.ustruct_child_properties, fp_w_gi);
    void* obj_world = mem.MakeObject(prof, cls_world, nullptr, "BigWorld", 0x80);
    FakeUe54Memory::Put<void*>(obj_world, 0x40, obj_gi);

    for (void* o : {ksl_cdo, kml_cdo, pkg_mpc, mpc_weather, obj_cam_sys, obj_role_cfg, obj_role_sys,
                    obj_flow_cfg, obj_flow_mgr, obj_crowd_cfg, obj_crowd_mgr, obj_scen_cfg, obj_scen_mgr,
                    obj_gsm, obj_gi, obj_world}) {
        reg_obj(o);
    }
    mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 256, &next_idx);

    SpfUe54LiveBridge bridge;
    Ue54SymbolTable syms;
    syms.gnames = &mem.name_pool;
    syms.gobjects = gobj_array;
    syms.gworld_ptr = &obj_world;
    syms.process_event = &FakeAntiFadeProcessEvent;
    bridge.Configure(prof, syms);
    bridge.CacheKismetLibrary(ksl_cdo);
    bridge.CacheMaterialLibrary(kml_cdo);

    AntiFadePeCapture cap;
    cap.refl = &bridge.Reflection();
    g_antifade_pe = &cap;

    // Enable built-in native anti-fade -> must hit all 6 layers cleanly!
    Check(bridge.ApplyNativeCameraAntiFade(true), "native_antifade_enable_ok");
    Check(cap.ignore_dither_calls == 1 && cap.last_ignore_dither == true && cap.last_ignore_reason == 4,
          "native_antifade_calls_set_ignore_dither_camera_debugger");
    Check(cap.console_cmds.size() == 2 &&
              cap.console_cmds[0] == "r.DitherByCamera 0" &&
              cap.console_cmds[1] == "r.DitherByCamera.TriggerDistance 0",
          "native_antifade_sets_dither_cvars_off");

    auto rd_f = [](void* base, uint32_t off) {
        float v = -999.0f;
        std::memcpy(&v, static_cast<const uint8_t*>(base) + off, sizeof(float));
        return v;
    };
    // RoleManagerConfig patched (even via BP_RoleManagerSystem_C subclass!)
    Check(std::fabs(rd_f(obj_role_cfg, 0x40)) < 1e-4f &&
              std::fabs(rd_f(obj_role_cfg, 0x44)) < 1e-4f &&
              std::fabs(rd_f(obj_role_cfg, 0x48)) < 1e-4f &&
              std::fabs(rd_f(obj_role_cfg, 0x58)) < 1e-4f,
          "native_antifade_patches_role_manager_config");
    // NPCFlowConfig patched (camera fade + collision proximity fade + stopped NPC fade delay)
    Check(std::fabs(rd_f(obj_flow_cfg, 0x40)) < 1e-4f &&
              std::fabs(rd_f(obj_flow_cfg, 0x44)) < 1e-4f &&
              std::fabs(rd_f(obj_flow_cfg, 0x48) - 1.0f) < 1e-4f &&
              std::fabs(rd_f(obj_flow_cfg, 0x4C)) < 1e-4f &&
              std::fabs(rd_f(obj_flow_cfg, 0x50)) < 1e-4f &&
              std::fabs(rd_f(obj_flow_cfg, 0x54) - 1.0f) < 1e-4f &&
              rd_f(obj_flow_cfg, 0x58) >= 999999.0f,
          "native_antifade_patches_npc_flow_config");
    // NPCCrowdConfig patched
    Check(std::fabs(rd_f(obj_crowd_cfg, 0x40) - 1.0f) < 1e-4f &&
              rd_f(obj_crowd_cfg, 0x44) >= 999999.0f,
          "native_antifade_patches_npc_crowd_config");
    // ScenarioConfig.DPlayerCollisionData patched
    Check(std::fabs(rd_f(obj_scen_cfg, 0x40)) < 1e-4f &&
              std::fabs(rd_f(obj_scen_cfg, 0x44)) < 1e-4f &&
              std::fabs(rd_f(obj_scen_cfg, 0x48) - 1.0f) < 1e-4f,
          "native_antifade_patches_scenario_dplayer_collision");

    // Map transition PurgeStaleCaches() MUST preserve live persistent DataAsset float backups!
    bridge.PurgeStaleCaches();

    // Disable built-in native anti-fade -> must restore EVERY SINGLE original value losslessly!
    cap.console_cmds.clear();
    Check(bridge.ApplyNativeCameraAntiFade(false), "native_antifade_disable_restore_ok");
    Check(cap.ignore_dither_calls == 2 && cap.last_ignore_dither == false && cap.last_ignore_reason == 4,
          "native_antifade_restore_clears_ignore_dither");
    Check(cap.console_cmds.size() == 2 &&
              cap.console_cmds[0] == "r.DitherByCamera 1" &&
              cap.console_cmds[1] == "r.DitherByCamera.TriggerDistance 400",
          "native_antifade_restore_resets_dither_cvars");
    Check(std::fabs(rd_f(obj_role_cfg, 0x40) - 150.0f) < 1e-4f &&
              std::fabs(rd_f(obj_role_cfg, 0x44) - 400.0f) < 1e-4f &&
              std::fabs(rd_f(obj_role_cfg, 0x48) - 1.3f) < 1e-4f &&
              std::fabs(rd_f(obj_role_cfg, 0x58) - 1.0f) < 1e-4f,
          "native_antifade_restores_role_manager_config");
    Check(std::fabs(rd_f(obj_flow_cfg, 0x40) - 200.0f) < 1e-4f &&
              std::fabs(rd_f(obj_flow_cfg, 0x44) - 120.0f) < 1e-4f &&
              std::fabs(rd_f(obj_flow_cfg, 0x48) - 0.30f) < 1e-4f &&
              std::fabs(rd_f(obj_flow_cfg, 0x4C) - 80.0f) < 1e-4f &&
              std::fabs(rd_f(obj_flow_cfg, 0x50) - 110.0f) < 1e-4f &&
              std::fabs(rd_f(obj_flow_cfg, 0x54) - 0.25f) < 1e-4f &&
              std::fabs(rd_f(obj_flow_cfg, 0x58) - 3.5f) < 1e-4f,
          "native_antifade_restores_npc_flow_config");
    Check(std::fabs(rd_f(obj_crowd_cfg, 0x40) - 0.35f) < 1e-4f &&
              std::fabs(rd_f(obj_crowd_cfg, 0x44) - 0.5f) < 1e-4f,
          "native_antifade_restores_npc_crowd_config");
    Check(std::fabs(rd_f(obj_scen_cfg, 0x40) - 100.0f) < 1e-4f &&
              std::fabs(rd_f(obj_scen_cfg, 0x44) - 75.0f) < 1e-4f &&
              std::fabs(rd_f(obj_scen_cfg, 0x48) - 0.20f) < 1e-4f,
          "native_antifade_restores_scenario_dplayer_collision");

    // Verify RememberMpcParameterFNames eliminates FNamePool linear scans on first SetMpcScalarParam:
    // Resolve MPC_Weather first (as LoadAsset_Blocking does in-game), then zero out the FNamePool byte cursor
    // so ANY reverse FNamePool scan fails (returns None) while ResolveFName(fn_cam_dither_ws) still works!
    Check(bridge.ResolveAssetPath("/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Weather") == mpc_weather,
          "mpc_weather_resolved_and_cached");
    uint32_t saved_cursor = 0;
    std::memcpy(&saved_cursor, mem.name_pool.header + 0x0C, sizeof(uint32_t));
    const uint32_t zero_cursor = 0;
    std::memcpy(mem.name_pool.header + 0x0C, &zero_cursor, sizeof(uint32_t));
    Check(bridge.Reflection().MakeFName("CameraDitherRadiusWS").IsNone(),
          "mpc_param_not_in_cache_before_remember");
    Check(bridge.SetMpcScalarParam("/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Weather", "CameraDitherRadiusWS", 0.0f),
          "mpc_set_scalar_warms_fnames_zero_pool_scan");
    Check(cap.mpc_set_scalar_calls == 1 &&
              cap.last_mpc_param_fn.comparison_index == fn_cam_dither_ws.comparison_index &&
              std::fabs(cap.last_mpc_scalar_val - 0.0f) < 1e-4f,
          "mpc_set_scalar_dispatched_exact_reflected_fname");
    std::memcpy(mem.name_pool.header + 0x0C, &saved_cursor, sizeof(uint32_t));

    g_antifade_pe = nullptr;
}

void TestUpdateResilienceProfileOverlayDataDrivenAntiFadeAndUStructCalibration() {
    // 1) Versioned game_profile.ini + game_profile.user.ini overlay & data-driven transition compiler
    {
        const std::filesystem::path tmp_dir = "build/tests/tmp_update_resilience_test";
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
        std::filesystem::create_directories(tmp_dir, ec);

        const std::string base_path = (tmp_dir / "game_profile.ini").string();
        const std::string user_path = ComputeUserGameProfilePath(base_path);
        Check(user_path == (tmp_dir / "game_profile.user.ini").string(),
              "update_resilience_user_profile_path_sibling");

        {
            std::ofstream f(base_path);
            f << "[Meta]\nprofile_version=2\n\n"
              << "[MaterialDefaults]\n"
              << "translucent_parent=/Game/Custom/M_CustomTrans\n"
              << "opacity_param=BaseOpacity\n"
              << "morph_usage_bit=16\n\n"
              << "[TransitionDefaults]\n"
              << "dissolve_direct_parent=/Game/Custom/MI_DissolveDirect_V2\n"
              << "dissolve_direct_progress=CustomProgress\n"
              << "dissolve_direct_edge_color=CustomEdge\n"
              << "dissolve_flowmap_parent=/Game/Custom/MI_DissolveFlow_V2\n"
              << "dissolve_flowmap_progress=CustomFlowAmt\n"
              << "dissolve_flowmap_edge_color=CustomFlowEdge\n\n"
              << "[AntiFade]\n"
              << "ignore_dither_system=FutureCamSys\n"
              << "ignore_dither_func=SetIgnoreDither\n"
              << "ignore_dither_reason=7\n"
              << "cvar.0=r.FutureDither|0|1\n"
              << "field.0=FutureNpcMgr|CustomFadeAsset||FadeRadius|0.0\n"
              << "mpc.0=/Game/Future/MPC_CustomFade|CustomFadeDist|0.0|100.0\n";
        }
        {
            std::ofstream uf(user_path);
            uf << "[CharacterNames]\nFutureHero=星见\n\n"
               << "[MaterialDefaults]\nopacity_param=UserOpacityParam\n\n"
               << "[AntiFade]\n"
               << "field.add.0=FutureNpcMgr|CustomFadeAsset||ExtraFadeDelay|999999.0\n"
               << "mpc.add.0=/Game/Future/MPC_Extra|ExtraParam|1.0|0.0\n";
        }

        GameProfileConfig prof;
        std::string err;
        bool user_loaded = false;
        Check(LoadGameProfileWithUserOverlay(base_path, prof, &err, &user_loaded) && user_loaded,
              "update_resilience_loads_base_and_user_overlay");
        Check(prof.profile_version == 2 && prof.morph_usage_bit_override == 16u &&
                  prof.opacity_param == "UserOpacityParam" &&
                  prof.character_names.size() == 1 &&
                  prof.character_names[0].first == "futurehero" &&
                  prof.character_names[0].second == "星见",
              "update_resilience_merges_user_overrides_and_aliases");
        Check(prof.anti_fade.ignore_dither_system == "FutureCamSys" &&
                  prof.anti_fade.ignore_dither_reason == 7 &&
                  prof.anti_fade.cvars.size() == 1 &&
                  prof.anti_fade.field_rules.size() == 2 &&
                  prof.anti_fade.mpc_scalars.size() == 2,
              "update_resilience_merges_incremental_antifade_rules");

        const std::string trans_ini = R"(
[Mod]
format=1
id=CustomTransitionTest
name=Custom Transition Test
controls=ini

[TargetBody]
meshes=/Game/ArtRes/CharRes/Hero/FutureHero/SK_FutureHero_Body

[ToggleGroupCoat]
id=coat
label=Coat
managed=0
default=0
state.0.label=On
state.1.label=Off
state.1.hide=0

[TransitionDirect]
group=coat
mode=dissolve_direct
duration=0.4

[TransitionFlow]
group=coat
mode=dissolve_flowmap
duration=0.5
)";
        IniDocument tdoc;
        ModProgram tprog;
        Check(ParseIniText(trans_ini, "mem", tdoc) &&
                  CompileModProgramFromIni(tdoc, "", tprog, &prof) &&
                  tprog.transitions.size() == 2,
              "update_resilience_compiles_transitions_with_game_profile");
        if (tprog.transitions.size() == 2) {
            Check(tprog.transitions[0].dissolve_parent_path == "/Game/Custom/MI_DissolveDirect_V2" &&
                      tprog.transitions[0].progress_param == "CustomProgress" &&
                      tprog.transitions[0].edge_color_param == "CustomEdge" &&
                      tprog.transitions[1].dissolve_parent_path == "/Game/Custom/MI_DissolveFlow_V2" &&
                      tprog.transitions[1].progress_param == "CustomFlowAmt" &&
                      tprog.transitions[1].edge_color_param == "CustomFlowEdge",
                  "update_resilience_transition_presets_driven_by_game_profile");
        }

        std::filesystem::remove_all(tmp_dir, ec);
    }

    // 2) Data-driven AntiFade on completely renamed game systems + diagnostics dump + safe hot-swap restore
    {
        const Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        FakeUe54Memory mem;

        void* gobj_array = mem.AllocBlob(0x40);
        void* chunk0 = mem.AllocBlob(128u * prof.fuobject_item_size);
        void** chunks = static_cast<void**>(mem.AllocBlob(sizeof(void*) * 2));
        chunks[0] = chunk0;
        FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunks);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_chunks, 1);
        int32_t next_idx = 0;
        auto reg_obj = [&](void* obj) {
            const int32_t idx = next_idx++;
            FakeUe54Memory::Put<int32_t>(obj, prof.uobj_internal_index, idx);
            uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
            FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, obj);
            FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
            FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 9000 + idx);
        };

        void* cls_class = mem.MakeObject(prof, nullptr, nullptr, "Class", 0x100);
        FakeUe54Memory::Put<void*>(cls_class, prof.uobj_class, cls_class);

        void* cls_ksl = mem.MakeObject(prof, cls_class, nullptr, "KismetSystemLibrary", 0x100);
        void* p_cmd_pc = mem.MakeProp(prof, "SpecificPlayer", 0x18, 8, 0x80ULL, nullptr, "ObjectProperty");
        void* p_cmd_str = mem.MakeProp(prof, "Command", 0x08, static_cast<int32_t>(sizeof(UeFString)), 0x80ULL, p_cmd_pc, "StrProperty");
        void* p_cmd_w = mem.MakeProp(prof, "WorldContextObject", 0x00, 8, 0x80ULL, p_cmd_str, "ObjectProperty");
        void* fn_exec_cmd = mem.MakeFunction(prof, cls_ksl, "ExecuteConsoleCommand", p_cmd_w, 0x20, nullptr);
        FakeUe54Memory::Put<void*>(cls_ksl, prof.ustruct_children, fn_exec_cmd);
        void* ksl_cdo = mem.MakeObject(prof, cls_ksl, nullptr, "Default__KismetSystemLibrary", 0x60);

        void* cls_cam_sys = mem.MakeObject(prof, cls_class, nullptr, "FutureCamSys", 0x100);
        void* p_reason = mem.MakeProp(prof, "Reason", 0x01, 1, 0x80ULL, nullptr, "EnumProperty");
        void* p_ign = mem.MakeProp(prof, "In_IgnoreDither", 0x00, 1, 0x80ULL, p_reason, "BoolProperty");
        void* fn_ign = mem.MakeFunction(prof, cls_cam_sys, "SetIgnoreDither", p_ign, 0x04, nullptr);
        FakeUe54Memory::Put<void*>(cls_cam_sys, prof.ustruct_children, fn_ign);
        void* obj_cam_sys = mem.MakeObject(prof, cls_cam_sys, nullptr, "FutureCamSys_0", 0x80);

        void* cls_fade_cfg = mem.MakeObject(prof, cls_class, nullptr, "CustomFadeAssetClass", 0x100);
        void* fp_fr = mem.MakeProp(prof, "FadeRadius", 0x40, 4, 0x0ULL, nullptr, "FloatProperty");
        FakeUe54Memory::Put<void*>(cls_fade_cfg, prof.ustruct_child_properties, fp_fr);
        void* obj_fade_cfg = mem.MakeObject(prof, cls_fade_cfg, nullptr, "DA_CustomFade", 0x80);
        FakeUe54Memory::Put<float>(obj_fade_cfg, 0x40, 250.0f);

        void* cls_npc_mgr = mem.MakeObject(prof, cls_class, nullptr, "FutureNpcMgr", 0x100);
        void* fp_cfg_ptr = mem.MakeProp(prof, "CustomFadeAsset", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
        FakeUe54Memory::Put<void*>(cls_npc_mgr, prof.ustruct_child_properties, fp_cfg_ptr);
        void* obj_npc_mgr = mem.MakeObject(prof, cls_npc_mgr, nullptr, "FutureNpcMgr_0", 0x80);
        FakeUe54Memory::Put<void*>(obj_npc_mgr, 0x40, obj_fade_cfg);

        struct FakeMapElem2 { void* key; void* val; int32_t hash_next; int32_t hash_idx; };
        auto* elems = static_cast<FakeMapElem2*>(mem.AllocBlob(sizeof(FakeMapElem2) * 2));
        elems[0] = {cls_cam_sys, obj_cam_sys, -1, 0};
        elems[1] = {cls_npc_mgr, obj_npc_mgr, -1, 1};

        void* cls_gsm = mem.MakeObject(prof, cls_class, nullptr, "SPGameSystemManager", 0x100);
        void* fp_map = mem.MakeProp(prof, "m_mapGameSystem", 0x40, 0x50, 0x0ULL, nullptr, "MapProperty");
        FakeUe54Memory::Put<void*>(cls_gsm, prof.ustruct_child_properties, fp_map);
        void* obj_gsm = mem.MakeObject(prof, cls_gsm, nullptr, "SPGameSystemManager_0", 0xC0);
        FakeUe54Memory::Put<void*>(obj_gsm, 0x40 + 0x00, elems);
        FakeUe54Memory::Put<int32_t>(obj_gsm, 0x40 + 0x08, 2);
        FakeUe54Memory::Put<int32_t>(obj_gsm, 0x40 + 0x0C, 4);
        FakeUe54Memory::Put<uint32_t>(obj_gsm, 0x40 + 0x10, 0x3u);
        FakeUe54Memory::Put<int32_t>(obj_gsm, 0x40 + 0x28, 2);
        FakeUe54Memory::Put<int32_t>(obj_gsm, 0x40 + 0x2C, 128);

        void* cls_gi = mem.MakeObject(prof, cls_class, nullptr, "SPLuaGameInstance", 0x100);
        void* fp_gsm = mem.MakeProp(prof, "GameSystemManager", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
        FakeUe54Memory::Put<void*>(cls_gi, prof.ustruct_child_properties, fp_gsm);
        void* obj_gi = mem.MakeObject(prof, cls_gi, nullptr, "GameInstance_0", 0x80);
        FakeUe54Memory::Put<void*>(obj_gi, 0x40, obj_gsm);

        void* cls_world = mem.MakeObject(prof, cls_class, nullptr, "World", 0x100);
        void* fp_gi = mem.MakeProp(prof, "OwningGameInstance", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
        FakeUe54Memory::Put<void*>(cls_world, prof.ustruct_child_properties, fp_gi);
        void* obj_world = mem.MakeObject(prof, cls_world, nullptr, "FutureWorld", 0x80);
        FakeUe54Memory::Put<void*>(obj_world, 0x40, obj_gi);

        for (void* o : {ksl_cdo, obj_cam_sys, obj_fade_cfg, obj_npc_mgr, obj_gsm, obj_gi, obj_world}) reg_obj(o);
        mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 128, &next_idx);

        SpfUe54LiveBridge bridge;
        Ue54SymbolTable syms;
        syms.gnames = &mem.name_pool;
        syms.gobjects = gobj_array;
        syms.gworld_ptr = &obj_world;
        syms.process_event = &FakeAntiFadeProcessEvent;
        bridge.Configure(prof, syms);
        bridge.CacheKismetLibrary(ksl_cdo);

        AntiFadeProfileConfig custom_af;
        custom_af.ignore_dither_system = "FutureCamSys";
        custom_af.ignore_dither_func = "SetIgnoreDither";
        custom_af.ignore_dither_reason = 5;
        custom_af.cvars.push_back({"r.FutureDither", "0", "1"});
        custom_af.field_rules.push_back({"FutureNpcMgr", "CustomFadeAsset", "", "FadeRadius", 0.0f});
        bridge.SetAntiFadeProfile(custom_af);

        AntiFadePeCapture cap;
        cap.refl = &bridge.Reflection();
        g_antifade_pe = &cap;

        Check(bridge.ApplyNativeCameraAntiFade(true), "custom_antifade_renamed_system_enable_ok");
        float cur_radius = -1.0f;
        std::memcpy(&cur_radius, static_cast<const uint8_t*>(obj_fade_cfg) + 0x40, sizeof(float));
        Check(std::fabs(cur_radius) < 1e-4f &&
                  cap.ignore_dither_calls == 1 && cap.last_ignore_reason == 5 &&
                  cap.console_cmds.size() == 1 && cap.console_cmds[0] == "r.FutureDither 0",
              "custom_antifade_patches_renamed_system_cvar_and_dither_reason");

        const std::string diag = bridge.BuildUpdateResilienceDiagnostics();
        Check(diag.find("[ABI Calibration & Update Resilience]") != std::string::npos &&
                  diag.find("AntiFade Systems:") != std::string::npos &&
                  diag.find("Live GameSystems (2):") != std::string::npos &&
                  diag.find("FutureCamSys") != std::string::npos &&
                  diag.find("FutureNpcMgr") != std::string::npos,
              "update_resilience_diagnostics_lists_abi_and_live_systems");

        // Hot-swapping profile while active MUST restore old backed-up floats before dropping rules!
        AntiFadeProfileConfig empty_af;
        bridge.SetAntiFadeProfile(empty_af);
        std::memcpy(&cur_radius, static_cast<const uint8_t*>(obj_fade_cfg) + 0x40, sizeof(float));
        Check(std::fabs(cur_radius - 250.0f) < 1e-4f,
              "custom_antifade_hot_swap_profile_restores_previous_patches");

        g_antifade_pe = nullptr;
    }

    // 3) UStruct shifted-offset auto-calibration (SuperStruct=0x50, Children=0x58, ChildProperties=0x60)
    {
        Ue54OffsetsProfile shifted = Ue54OffsetsProfile::Defaults();
        shifted.ustruct_super = 0x50;
        shifted.ustruct_children = 0x58;
        shifted.ustruct_child_properties = 0x60;

        FakeUe54Memory mem;
        void* gobj_array = mem.AllocBlob(0x40);
        void* chunk0 = mem.AllocBlob(128u * shifted.fuobject_item_size);
        void** chunk_table = static_cast<void**>(mem.AllocBlob(2 * sizeof(void*)));
        chunk_table[0] = chunk0;
        FakeUe54Memory::Put<void*>(gobj_array, shifted.gobjects_objects_ptr, chunk_table);
        FakeUe54Memory::Put<int32_t>(gobj_array, shifted.gobjects_num_chunks, 1);

        int32_t next_idx = 0;
        auto reg_obj = [&](void* obj) {
            const int32_t idx = next_idx++;
            FakeUe54Memory::Put<int32_t>(obj, shifted.uobj_internal_index, idx);
            uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * shifted.fuobject_item_size;
            FakeUe54Memory::Put<void*>(item, shifted.fuobject_item_object, obj);
            FakeUe54Memory::Put<uint32_t>(item, shifted.fuobject_item_flags, 0u);
            FakeUe54Memory::Put<int32_t>(item, shifted.fuobject_item_serial, 8000 + idx);
        };

        void* vt[80]{};
        vt[shifted.vtable_process_event] = reinterpret_cast<void*>(&FakeProcessEvent);

        void* cls_uobj = mem.MakeObject(shifted, nullptr, nullptr, "Object", 0x100);
        void* cls_ac = mem.MakeObject(shifted, nullptr, nullptr, "ActorComponent", 0x100);
        void* cls_sc = mem.MakeObject(shifted, nullptr, nullptr, "SceneComponent", 0x100);
        void* cls_pc = mem.MakeObject(shifted, nullptr, nullptr, "PrimitiveComponent", 0x100);
        void* cls_mc = mem.MakeObject(shifted, nullptr, nullptr, "MeshComponent", 0x100);
        void* cls_skinned = mem.MakeObject(shifted, nullptr, nullptr, "SkinnedMeshComponent", 0x100);
        void* cls_skeletal = mem.MakeObject(shifted, nullptr, nullptr, "SkeletalMeshComponent", 0x100);
        void* cls_sp_skel = mem.MakeObject(shifted, nullptr, nullptr, "SPSkeletalMeshComponent", 0x100);
        FakeUe54Memory::Put<void*>(cls_ac, shifted.ustruct_super, cls_uobj);
        FakeUe54Memory::Put<void*>(cls_sc, shifted.ustruct_super, cls_ac);
        FakeUe54Memory::Put<void*>(cls_pc, shifted.ustruct_super, cls_sc);
        FakeUe54Memory::Put<void*>(cls_mc, shifted.ustruct_super, cls_pc);
        FakeUe54Memory::Put<void*>(cls_skinned, shifted.ustruct_super, cls_mc);
        FakeUe54Memory::Put<void*>(cls_skeletal, shifted.ustruct_super, cls_skinned);
        FakeUe54Memory::Put<void*>(cls_sp_skel, shifted.ustruct_super, cls_skeletal);

        void* p_show_b = mem.MakeProp(shifted, "bShow", 8, 1, 0x80ULL, nullptr);
        void* p_show_sec = mem.MakeProp(shifted, "SectionIndex", 4, 4, 0x80ULL, p_show_b);
        void* p_show_mat = mem.MakeProp(shifted, "MaterialID", 0, 4, 0x80ULL, p_show_sec);
        void* fn_show = mem.MakeFunction(shifted, cls_skinned, "ShowMaterialSection", p_show_mat, 12);
        FakeUe54Memory::Put<void*>(cls_skinned, shifted.ustruct_children, fn_show);

        void* prop_sk_asset = mem.MakeProp(shifted, "SkinnedAsset", 0x2A8, 8, 0ULL);
        FakeUe54Memory::Put<void*>(cls_skinned, shifted.ustruct_child_properties, prop_sk_asset);

        void* cdo_skinned = mem.MakeObject(shifted, cls_skinned, nullptr, "Default__SkinnedMeshComponent", 0x80);
        void* cdo_skeletal = mem.MakeObject(shifted, cls_skeletal, nullptr, "Default__SkeletalMeshComponent", 0x80);
        void* cdo_sp_skel = mem.MakeObject(shifted, cls_sp_skel, nullptr, "Default__SPSkeletalMeshComponent", 0x80);
        FakeUe54Memory::Put<void*>(cdo_skinned, shifted.uobj_vtable, vt);
        FakeUe54Memory::Put<void*>(cdo_skeletal, shifted.uobj_vtable, vt);
        FakeUe54Memory::Put<void*>(cdo_sp_skel, shifted.uobj_vtable, vt);

        for (void* o : {cdo_skinned, cdo_skeletal, cdo_sp_skel}) reg_obj(o);
        mem.RegisterReflectionMetadataInGObjects(shifted, gobj_array, 128, &next_idx);

        SpfUe54LiveBridge bridge;
        Ue54SymbolTable syms;
        syms.gobjects = gobj_array;
        syms.gnames = &mem.name_pool;
        // Start with default UE 5.4 UStruct offsets (0x40/0x48/0x50) -> MUST auto-calibrate to 0x50/0x58/0x60!
        bridge.Configure(Ue54OffsetsProfile::Defaults(), syms);

        SpfUe54ClassVTableHooker hooker;
        Ue54DiscoveredCdos cdos;
        const auto rep = hooker.VerifyAndDiscover(bridge, cdos);
        const auto& cal = bridge.Reflection().Profile();
        Check(rep.gnames_valid && rep.gobjects_valid, "ustruct_cal_verify_ok");
        Check(cal.ustruct_super == 0x50 && cal.ustruct_children == 0x58 && cal.ustruct_child_properties == 0x60,
              "ustruct_cal_detected_shifted_super_children_childproperties");
        Check(cal.skinned_mesh_asset == 0x2A8 &&
                  std::find(cdos.skinned_subclass_cdos.begin(), cdos.skinned_subclass_cdos.end(), cdo_sp_skel) !=
                      cdos.skinned_subclass_cdos.end(),
              "ustruct_cal_discovered_subclass_cdo_and_reflected_skinned_asset");
    }
}

struct HideUidPeCapture {
    const Ue54ReflectionReader* refl = nullptr;
    uint32_t vis_off = 0x40;
    int set_vis_calls = 0;
    int get_vis_calls = 0;
    std::vector<std::pair<void*, uint8_t>> history;
};
HideUidPeCapture* g_hide_uid_pe = nullptr;

void FakeHideUidProcessEvent(void* obj, void* ufunc, void* params) {
    if (!g_hide_uid_pe || !g_hide_uid_pe->refl || !obj || !ufunc) return;
    const std::string fn = g_hide_uid_pe->refl->GetObjectName(ufunc);
    if (EqualsIgnoreCase(fn, "SetVisibility") && params) {
        uint8_t v = 0;
        std::memcpy(&v, params, 1);
        std::memcpy(static_cast<uint8_t*>(obj) + g_hide_uid_pe->vis_off, &v, 1);
        ++g_hide_uid_pe->set_vis_calls;
        g_hide_uid_pe->history.emplace_back(obj, v);
    } else if (EqualsIgnoreCase(fn, "GetVisibility") && params) {
        uint8_t v = 0;
        std::memcpy(&v, static_cast<const uint8_t*>(obj) + g_hide_uid_pe->vis_off, 1);
        std::memcpy(params, &v, 1);
        ++g_hide_uid_pe->get_vis_calls;
    }
}

void TestHideUidDataDrivenSuppressionAndRestore() {
    // 1) Verify real config\game_profile.ini [HideUid], user overlay merge, and spf.ini hide_uid round-trip
    {
        GameProfileConfig prod_prof;
        std::string perr;
        Check(LoadGameProfileConfig("config\\game_profile.ini", prod_prof, &perr),
              "hide_uid_loads_production_game_profile");
        Check(prod_prof.profile_version >= 3 && prod_prof.hide_uid.widget_rules.size() == 5,
              "hide_uid_production_profile_has_v3_and_5_default_rules");

        const auto tmp_dir = std::filesystem::temp_directory_path() / "spf_test_hide_uid_cfg";
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
        std::filesystem::create_directories(tmp_dir, ec);
        const std::string base_path = (tmp_dir / "game_profile.ini").string();
        const std::string user_path = ComputeUserGameProfilePath(base_path);
        const std::string spf_ini_path = (tmp_dir / "spf.ini").string();

        {
            std::ofstream bf(base_path);
            bf << "[Meta]\nprofile_version=3\n\n[HideUid]\n"
               << "widget.0=UMG_Common_BottomPlayerInfo_C|Txt_UIDDesc|collapsed\n"
               << "widget.1=UMG_Common_BottomPlayerInfo_C|Img_Line|collapsed\n";
        }
        {
            std::ofstream uf(user_path);
            uf << "[HideUid]\n"
               << "widget.add.0=UMG_Common_BottomPlayerInfo_C|Txt_TestTips|hidden\n"
               << "widget.add.1=UMG_Common_BottomPlayerInfo_C|Img_Line|hidden\n";
        }

        GameProfileConfig merged;
        bool user_loaded = false;
        Check(LoadGameProfileWithUserOverlay(base_path, merged, &perr, &user_loaded) && user_loaded &&
                  merged.hide_uid.widget_rules.size() == 4 &&
                  merged.hide_uid.widget_rules[2].child_widget == "Txt_TestTips" &&
                  merged.hide_uid.widget_rules[2].hidden_visibility == 2u,
              "hide_uid_user_overlay_appends_rules_cleanly");

        GlobalConfig cfg = GlobalConfig::Defaults();
        Check(cfg.hide_uid == true && cfg.disable_camera_fade == true, "hide_uid_and_antifade_default_on");
        cfg.hide_uid = false;
        Check(SaveGlobalConfig(spf_ini_path, cfg), "hide_uid_save_global_config_false_ok");
        GlobalConfig reloaded_false;
        Check(LoadGlobalConfig(spf_ini_path, reloaded_false) && !reloaded_false.hide_uid,
              "hide_uid_global_config_roundtrip_false");
        cfg.hide_uid = true;
        Check(SaveGlobalConfig(spf_ini_path, cfg), "hide_uid_save_global_config_ok");
        GlobalConfig reloaded;
        Check(LoadGlobalConfig(spf_ini_path, reloaded) && reloaded.hide_uid,
              "hide_uid_global_config_roundtrip_true");
        std::filesystem::remove_all(tmp_dir, ec);
    }

    // 2) Full Fake UE 5.4 UMG Hide UID suppression, zero-PE re-assert, Frame-0 Create hook, GC prune & lossless restore
    {
        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        prof.user_widget_tree = 0x80;
        prof.widget_tree_all_widgets = 0x40;
        constexpr uint32_t kVisOff = 0x40;

        FakeUe54Memory mem;
        void* gobj_array = mem.AllocBlob(0x40);
        void* chunk0 = mem.AllocBlob(128u * prof.fuobject_item_size);
        void** chunks = static_cast<void**>(mem.AllocBlob(sizeof(void*) * 2));
        chunks[0] = chunk0;
        FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunks);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_chunks, 1);

        int32_t next_idx = 0;
        auto reg_obj = [&](void* obj) -> int32_t {
            const int32_t idx = next_idx++;
            FakeUe54Memory::Put<int32_t>(obj, prof.uobj_internal_index, idx);
            uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
            FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, obj);
            FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
            FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 6000 + idx);
            FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, next_idx);
            return idx;
        };

        void* cls_class = mem.MakeObject(prof, nullptr, nullptr, "Class", 0x100);
        FakeUe54Memory::Put<void*>(cls_class, prof.uobj_class, cls_class);

        void* cls_widget = mem.MakeObject(prof, cls_class, nullptr, "Widget", 0x100);
        void* fp_vis = mem.MakeProp(prof, "Visibility", kVisOff, 1, 0x0ULL, nullptr, "EnumProperty");
        FakeUe54Memory::Put<void*>(cls_widget, prof.ustruct_child_properties, fp_vis);
        void* p_setvis = mem.MakeProp(prof, "InVisibility", 0, 1, 0x80ULL, nullptr, "EnumProperty");
        void* fn_setvis = mem.MakeFunction(prof, cls_widget, "SetVisibility", p_setvis, 1, nullptr);
        void* p_getvis = mem.MakeProp(prof, "ReturnValue", 0, 1, 0x80ULL | 0x400ULL, nullptr, "EnumProperty");
        void* fn_getvis = mem.MakeFunction(prof, cls_widget, "GetVisibility", p_getvis, 1, fn_setvis);
        FakeUe54Memory::Put<void*>(cls_widget, prof.ustruct_children, fn_getvis);

        void* cls_text = mem.MakeObject(prof, cls_class, nullptr, "TextBlock", 0x100);
        FakeUe54Memory::Put<void*>(cls_text, prof.ustruct_super, cls_widget);

        void* cls_user_widget = mem.MakeObject(prof, cls_class, nullptr, "UserWidget", 0x100);
        FakeUe54Memory::Put<void*>(cls_user_widget, prof.ustruct_super, cls_widget);
        void* fn_add_vp = mem.MakeFunction(prof, cls_user_widget, "AddToViewport", nullptr, 0, nullptr);
        static int s_orig_vp_calls = 0;
        static int s_orig_create_calls = 0;
        static void* s_create_return_widget = nullptr;
        auto orig_vp_fn = [](void*, void*, void*) { ++s_orig_vp_calls; };
        auto orig_create_fn = [](void*, void*, void* res) {
            ++s_orig_create_calls;
            if (res) std::memcpy(res, &s_create_return_widget, sizeof(void*));
        };
        FakeUe54Memory::Put<UeNativeFuncPtr>(fn_add_vp, prof.ufunc_native_ptr, orig_vp_fn);
        FakeUe54Memory::Put<void*>(cls_user_widget, prof.ustruct_children, fn_add_vp);
        void* cdo_user_widget = mem.MakeObject(prof, cls_user_widget, nullptr, "Default__UserWidget", 0xC0);
        FakeUe54Memory::Put<uint32_t>(cdo_user_widget, prof.uobj_flags, 0x10u);

        void* cls_wbl = mem.MakeObject(prof, cls_class, nullptr, "WidgetBlueprintLibrary", 0x100);
        void* fn_wbl_create = mem.MakeFunction(prof, cls_wbl, "Create", nullptr, 0, nullptr);
        FakeUe54Memory::Put<UeNativeFuncPtr>(fn_wbl_create, prof.ufunc_native_ptr, orig_create_fn);
        FakeUe54Memory::Put<void*>(cls_wbl, prof.ustruct_children, fn_wbl_create);
        void* cdo_wbl = mem.MakeObject(prof, cls_wbl, nullptr, "Default__WidgetBlueprintLibrary", 0x80);
        FakeUe54Memory::Put<uint32_t>(cdo_wbl, prof.uobj_flags, 0x10u);

        void* cls_tree = mem.MakeObject(prof, cls_class, nullptr, "WidgetTree", 0x100);

        // Class 1: UMG_Common_BottomPlayerInfo_C with BindWidget ObjectProperties
        void* cls_bottom = mem.MakeObject(prof, cls_class, nullptr, "UMG_Common_BottomPlayerInfo_C", 0x100);
        FakeUe54Memory::Put<void*>(cls_bottom, prof.ustruct_super, cls_user_widget);
        void* fp_already = mem.MakeProp(prof, "Txt_AlreadyHidden", 0xB8, 8, 0x0ULL, nullptr, "ObjectProperty");
        void* fp_line = mem.MakeProp(prof, "Img_Line", 0xB0, 8, 0x0ULL, fp_already, "ObjectProperty");
        void* fp_content = mem.MakeProp(prof, "Txt_UIDContent", 0xA8, 8, 0x0ULL, fp_line, "ObjectProperty");
        void* fp_desc = mem.MakeProp(prof, "Txt_UIDDesc", 0xA0, 8, 0x0ULL, fp_content, "ObjectProperty");
        FakeUe54Memory::Put<void*>(cls_bottom, prof.ustruct_child_properties, fp_desc);

        // Class 2: UMG_Profile_PlayerUID_C (NO BindWidget property -> resolved via WidgetTree->AllWidgets!)
        void* cls_profile_uid = mem.MakeObject(prof, cls_class, nullptr, "UMG_Profile_PlayerUID_C", 0x100);
        FakeUe54Memory::Put<void*>(cls_profile_uid, prof.ustruct_super, cls_user_widget);

        // Class 3: WBP_Profile_Host_C (parent page nesting UMG_Profile_PlayerUID_C in WidgetTree)
        void* cls_profile_host = mem.MakeObject(prof, cls_class, nullptr, "WBP_Profile_Host_C", 0x100);
        FakeUe54Memory::Put<void*>(cls_profile_host, prof.ustruct_super, cls_user_widget);

        // Class 4: UMG_PhotoUI_Share_Content_C (spawned lazily into GObjects tail)
        void* cls_photo_uid = mem.MakeObject(prof, cls_class, nullptr, "UMG_PhotoUI_Share_Content_C", 0x100);
        FakeUe54Memory::Put<void*>(cls_photo_uid, prof.ustruct_super, cls_user_widget);
        void* fp_photo_txt = mem.MakeProp(prof, "SPTextBlock_UID", 0xA0, 8, 0x0ULL, nullptr, "ObjectProperty");
        FakeUe54Memory::Put<void*>(cls_photo_uid, prof.ustruct_child_properties, fp_photo_txt);

        auto make_text = [&](const char* name, uint8_t init_vis) {
            void* w = mem.MakeObject(prof, cls_text, nullptr, name, 0x80);
            FakeUe54Memory::Put<uint8_t>(w, kVisOff, init_vis);
            return w;
        };
        auto read_vis = [&](void* w) -> uint8_t {
            uint8_t v = 0xFFu;
            std::memcpy(&v, static_cast<const uint8_t*>(w) + kVisOff, 1);
            return v;
        };

        void* w_desc = make_text("Txt_UIDDesc", 3u);           // HitTestInvisible
        void* w_content = make_text("Txt_UIDContent", 4u);     // SelfHitTestInvisible
        void* w_line = make_text("Img_Line", 0u);              // Visible
        void* w_signal = make_text("WidgetSwitcher_Signal", 4u);
        void* w_already = make_text("Txt_AlreadyHidden", 1u);  // Already Collapsed by game!
        void* w_bottom = mem.MakeObject(prof, cls_bottom, nullptr, "UMG_Common_BottomPlayerInfo_C_0", 0xE0);
        FakeUe54Memory::Put<void*>(w_bottom, 0xA0, w_desc);
        FakeUe54Memory::Put<void*>(w_bottom, 0xA8, w_content);
        FakeUe54Memory::Put<void*>(w_bottom, 0xB0, w_line);
        FakeUe54Memory::Put<void*>(w_bottom, 0xB8, w_already);
        void* w_bottom_cdo = mem.MakeObject(prof, cls_bottom, nullptr, "Default__UMG_Common_BottomPlayerInfo_C", 0xE0);
        FakeUe54Memory::Put<uint32_t>(w_bottom_cdo, prof.uobj_flags, 0x10u); // RF_ClassDefaultObject (must be skipped!)
        void* w_cdo_desc = make_text("Txt_UIDDesc_CDO", 0u);
        FakeUe54Memory::Put<void*>(w_bottom_cdo, 0xA0, w_cdo_desc);

        for (void* o : {cdo_user_widget, cdo_wbl, w_desc, w_content, w_line, w_signal, w_already,
                        w_bottom, w_bottom_cdo, w_cdo_desc}) {
            reg_obj(o);
        }
        mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 128, &next_idx);

        SpfUe54LiveBridge bridge;
        Ue54SymbolTable syms{};
        syms.gnames = &mem.name_pool;
        syms.gobjects = gobj_array;
        syms.process_event = &FakeHideUidProcessEvent;
        bridge.Configure(prof, syms);
        bridge.SetUserWidgetClass(cls_user_widget);

        HideUidProfileConfig hu_prof = HideUidProfileConfig::Defaults();
        hu_prof.widget_rules.push_back({"UMG_Common_BottomPlayerInfo_C", "Txt_AlreadyHidden", 1u});
        bridge.SetHideUidProfile(hu_prof);

        HideUidPeCapture cap{&bridge.Reflection(), kVisOff, 0, 0, {}};
        g_hide_uid_pe = &cap;

        SpfStateStore store;
        SpfUeRuntime rt;
        rt.SetBackend(&bridge);
        rt.SetHideUidProfile(hu_prof);
        SpfUiOrchestrator orch;
        GlobalConfig cfg = GlobalConfig::Defaults();
        LiveBridgeContext lctx{store, rt, orch, cfg, nullptr};

        Ue54DiscoveredCdos cdos{};
        cdos.user_widget_cdo = cdo_user_widget;
        cdos.widget_bp_lib_cdo = cdo_wbl;
        SpfUe54ClassVTableHooker hooker;
        int matched_cb_hits = 0;
        hooker.SetUidWidgetMatchedCallback([&]() { ++matched_cb_hits; });
        hooker.InstallHooksForDiscoveredCdos(cdos, &bridge, &lctx);

        // Enable Hide UID: hides Txt_UIDDesc, Txt_UIDContent, Img_Line ONLY; skips CDO, ping, and already-collapsed widget!
        rt.ApplyHideUid(true, true);
        Check(read_vis(w_desc) == 1u && read_vis(w_content) == 1u && read_vis(w_line) == 1u,
              "hide_uid_collapses_bottom_uid_children");
        Check(read_vis(w_signal) == 4u && read_vis(w_cdo_desc) == 0u && read_vis(w_already) == 1u &&
                  cap.set_vis_calls == 3,
              "hide_uid_preserves_ping_skips_cdo_and_skips_game_hidden_widget");

        // Re-assert when already collapsed -> ZERO ProcessEvent calls!
        const int calls_before_reassert = cap.set_vis_calls;
        rt.ReassertHideUid(false);
        Check(cap.set_vis_calls == calls_before_reassert,
              "hide_uid_reassert_is_zero_pe_when_unchanged");

        // If game resets Txt_UIDContent back to SelfHitTestInvisible -> re-assert heals it!
        FakeUe54Memory::Put<uint8_t>(w_content, kVisOff, 4u);
        rt.ReassertHideUid(false);
        Check(read_vis(w_content) == 1u && cap.set_vis_calls == calls_before_reassert + 1,
              "hide_uid_reassert_heals_game_visibility_reset");

        // Lazy-spawn UMG_PhotoUI_Share_Content_C (+ its newly loaded UClass) at GObjects tail -> incremental delta scan finds it!
        void* w_photo_txt = make_text("SPTextBlock_UID", 0u);
        void* w_photo = mem.MakeObject(prof, cls_photo_uid, nullptr, "UMG_PhotoUI_Share_Content_C_0", 0xE0);
        FakeUe54Memory::Put<void*>(w_photo, 0xA0, w_photo_txt);
        reg_obj(cls_photo_uid);
        const int32_t photo_txt_idx = reg_obj(w_photo_txt);
        reg_obj(w_photo);
        rt.ReassertHideUid(false);
        Check(read_vis(w_photo_txt) == 1u,
              "hide_uid_incremental_gobjects_delta_suppresses_lazy_photo_uid");

        // Frame-0 WidgetCreateNotify hook: UWidgetBlueprintLibrary::Create returns WBP_Profile_Host_C
        // whose WidgetTree nests UMG_Profile_PlayerUID_C -> Text_UID (resolved via WidgetTree->AllWidgets)!
        void* w_prof_txt = make_text("Text_UID", 3u);
        void* w_prof_uid = mem.MakeObject(prof, cls_profile_uid, nullptr, "UMG_Profile_PlayerUID_C_0", 0xC0);
        void* tree_prof_uid = mem.MakeObject(prof, cls_tree, nullptr, "WidgetTree_ProfUid", 0x80);
        void** prof_uid_arr = static_cast<void**>(mem.AllocBlob(sizeof(void*) * 2));
        prof_uid_arr[0] = w_prof_txt;
        FakeUe54Memory::Put<UeTArray<void*>>(tree_prof_uid, prof.widget_tree_all_widgets, {prof_uid_arr, 1, 2});
        FakeUe54Memory::Put<void*>(w_prof_uid, prof.user_widget_tree, tree_prof_uid);

        void* w_prof_host = mem.MakeObject(prof, cls_profile_host, nullptr, "WBP_Profile_Host_C_0", 0xC0);
        void* tree_host = mem.MakeObject(prof, cls_tree, nullptr, "WidgetTree_Host", 0x80);
        void** host_arr = static_cast<void**>(mem.AllocBlob(sizeof(void*) * 2));
        host_arr[0] = w_prof_uid;
        FakeUe54Memory::Put<UeTArray<void*>>(tree_host, prof.widget_tree_all_widgets, {host_arr, 1, 2});
        FakeUe54Memory::Put<void*>(w_prof_host, prof.user_widget_tree, tree_host);

        for (void* o : {cls_tree, cls_profile_uid, cls_profile_host, w_prof_txt, w_prof_uid, tree_prof_uid, w_prof_host, tree_host}) {
            reg_obj(o);
        }
        s_create_return_widget = w_prof_host;
        UeNativeFuncPtr hooked_create = nullptr;
        std::memcpy(&hooked_create, static_cast<const uint8_t*>(fn_wbl_create) + prof.ufunc_native_ptr, sizeof(void*));
        void* created_out = nullptr;
        hooked_create(cdo_wbl, nullptr, &created_out);
        Check(created_out == w_prof_host && read_vis(w_prof_txt) == 1u && matched_cb_hits == 1,
              "hide_uid_frame0_create_hook_suppresses_nested_widget_tree_uid");

        // Mark photo UID text garbage -> PurgeStaleCaches evicts dead widget while preserving live backups!
        {
            uint8_t* dead_item = static_cast<uint8_t*>(chunk0) +
                                 static_cast<size_t>(photo_txt_idx) * prof.fuobject_item_size;
            FakeUe54Memory::Put<uint32_t>(dead_item, prof.fuobject_item_flags, prof.garbage_flags_mask);
        }
        bridge.PurgeStaleCaches();
        const std::string diag = bridge.BuildUpdateResilienceDiagnostics();
        Check(diag.find("HideUid: active=1") != std::string::npos &&
                  diag.find("UMG_Common_BottomPlayerInfo_C=RESOLVED") != std::string::npos &&
                  diag.find("hidden_widgets=4") != std::string::npos,
              "hide_uid_purge_preserves_live_backups_and_diagnostics_reports_state");

        // Verify WidgetCreateNotify with null return value does NOT crash or trigger a full GUObjectArray rescan,
        // and verify non-UID UUserWidget class caches tree_verdict=1 cleanly after first inspection!
        {
            s_create_return_widget = nullptr;
            void* null_out = nullptr;
            hooked_create(cdo_wbl, nullptr, &null_out);
            Check(null_out == nullptr && matched_cb_hits == 1,
                  "v1_hide_uid_create_null_result_no_rescan");

            void* cls_non_uid = mem.MakeObject(prof, cls_class, nullptr, "UMG_MapMarker_C", 0x100);
            FakeUe54Memory::Put<void*>(cls_non_uid, prof.ustruct_super, cls_user_widget);
            void* w_marker_txt = make_text("Txt_MarkerLabel", 0u);
            void* w_marker_1 = mem.MakeObject(prof, cls_non_uid, nullptr, "UMG_MapMarker_C_0", 0xC0);
            void* tree_m1 = mem.MakeObject(prof, cls_tree, nullptr, "WidgetTree_M1", 0x80);
            void** m1_arr = static_cast<void**>(mem.AllocBlob(sizeof(void*) * 2));
            m1_arr[0] = w_marker_txt;
            FakeUe54Memory::Put<UeTArray<void*>>(tree_m1, prof.widget_tree_all_widgets, {m1_arr, 1, 2});
            FakeUe54Memory::Put<void*>(w_marker_1, prof.user_widget_tree, tree_m1);
            for (void* o : {cls_non_uid, w_marker_txt, w_marker_1, tree_m1}) reg_obj(o);
            s_create_return_widget = w_marker_1;
            void* m1_out = nullptr;
            hooked_create(cdo_wbl, nullptr, &m1_out);
            Check(bridge.IsNonUidWidgetClassFast(w_marker_1),
                  "v1_hide_uid_lockfree_non_uid_class_cache_populated");
            // Second instance of same non-UID class hits O(1) lock-free fast-skip cleanly
            hooked_create(cdo_wbl, nullptr, &m1_out);
            Check(read_vis(w_marker_txt) == 0u && matched_cb_hits == 1,
                  "v1_hide_uid_non_uid_widget_tree_cached_fast_skip");
        }

        // Lossless restore on disable: EVERY live widget restores exact orig_vis; game-hidden widget stays Collapsed!
        rt.ApplyHideUid(false);
        Check(read_vis(w_desc) == 3u && read_vis(w_content) == 4u && read_vis(w_line) == 0u &&
                  read_vis(w_prof_txt) == 3u && read_vis(w_already) == 1u,
              "hide_uid_disable_restores_exact_original_visibility_losslessly");

        // When OFF, WidgetCreateNotify hook fast-skips without suppressing or invoking callback!
        hooked_create(cdo_wbl, nullptr, &created_out);
        Check(read_vis(w_prof_txt) == 3u && matched_cb_hits == 1,
              "hide_uid_create_hook_fast_skips_when_disabled");

        // Profile hot-swap while active restores previous hidden widgets cleanly!
        rt.ApplyHideUid(true, true);
        Check(read_vis(w_desc) == 1u && read_vis(w_content) == 1u, "hide_uid_reenable_ok");
        HideUidProfileConfig empty_hu;
        rt.SetHideUidProfile(empty_hu);
        bridge.SetHideUidProfile(empty_hu);
        Check(read_vis(w_desc) == 3u && read_vis(w_content) == 4u && read_vis(w_line) == 0u,
              "hide_uid_profile_hot_swap_restores_old_widgets");

        // Memory-only emergency restore (DLL_PROCESS_DETACH path): zero ProcessEvent calls!
        rt.SetHideUidProfile(hu_prof);
        bridge.SetHideUidProfile(hu_prof);
        rt.ApplyHideUid(true, true);
        const int calls_before_mem_restore = cap.set_vis_calls;
        bridge.RestoreHideUidMemoryOnly();
        Check(read_vis(w_desc) == 3u && read_vis(w_content) == 4u && read_vis(w_line) == 0u &&
                  cap.set_vis_calls == calls_before_mem_restore,
              "hide_uid_memory_only_restore_writes_exact_orig_vis_with_zero_pe");

        hooker.UninstallAll();
        g_hide_uid_pe = nullptr;
    }
}

struct NiagaraOverrideTestCtx {
    Ue54ReflectionReader* refl = nullptr;
    FakeUe54Memory* mem = nullptr;
    Ue54OffsetsProfile* prof = nullptr;
    void* gobj_array = nullptr;
    void* chunk0 = nullptr;
    int32_t* next_idx = nullptr;

    void* cls_pkg = nullptr;
    void* cls_ns = nullptr;
    void* cls_em = nullptr;
    void* cls_sprite_r = nullptr;
    void* cls_mesh_r = nullptr;
    void* cls_nc = nullptr;
    void* cls_mid = nullptr;
    void* cls_effect_type = nullptr;
    void* cls_script = nullptr;
    void* cls_di_curve = nullptr;
    void* orig_effect_type = nullptr;
    void* orig_mat = nullptr;
    std::vector<void*> cloned_curve_dis;
    void* vtable_ns[64]{};
    void* vtable_mesh_r[64]{};

    uint8_t emitter_ver_guid[16] = {
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
        0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x01
    };

    int create_pkg_calls = 0;
    int load_pkg_calls = 0;
    int realloc_calls = 0;
    int spawn_obj_calls = 0;
    int create_mid_calls = 0;
    int sys_post_load_calls = 0;
    int sys_post_load_saw_fl_zero = 0;
    int mesh_r_post_load_calls = 0;
    int set_var_mat_calls = 0;
    int destroy_comp_calls = 0;
    std::string last_set_var_mat_name;
    void* last_set_var_mat_ptr = nullptr;
    std::vector<void*> spawned_nc_assets;
    std::vector<void*> created_mids;
    std::vector<void*> alloc_ptrs;
    std::unordered_map<void*, std::unordered_map<std::string, void*>> mid_textures;
    std::unordered_map<void*, std::unordered_map<std::string, float>> mid_scalars;
    std::unordered_map<void*, std::unordered_map<std::string, std::array<float, 4>>> mid_colors;
    std::unordered_map<void*, void*> nc_assigned_asset;
    std::vector<void*> cloned_systems;
    std::vector<void*> cloned_pkgs;
};
NiagaraOverrideTestCtx* g_niagara_ov_ctx = nullptr;

int32_t NiagaraTestRegObj(NiagaraOverrideTestCtx* ctx, void* obj) {
    const int32_t idx = (*ctx->next_idx)++;
    FakeUe54Memory::Put<int32_t>(obj, ctx->prof->uobj_internal_index, idx);
    uint8_t* item = static_cast<uint8_t*>(ctx->chunk0) + static_cast<size_t>(idx) * ctx->prof->fuobject_item_size;
    FakeUe54Memory::Put<void*>(item, ctx->prof->fuobject_item_object, obj);
    FakeUe54Memory::Put<uint32_t>(item, ctx->prof->fuobject_item_flags, 0u);
    FakeUe54Memory::Put<int32_t>(item, ctx->prof->fuobject_item_serial, 700 + idx);
    FakeUe54Memory::Put<int32_t>(ctx->gobj_array, ctx->prof->gobjects_num_elements, *ctx->next_idx);
    return idx;
}

void* __fastcall FakeNiagaraRealloc(void* orig, size_t count, uint32_t /*alignment*/) {
    if (!g_niagara_ov_ctx) return nullptr;
    ++g_niagara_ov_ctx->realloc_calls;
    if (count == 0) {
        std::free(orig);
        return nullptr;
    }
    void* p = std::realloc(orig, count);
    if (p) {
        if (orig) {
            auto it = std::find(g_niagara_ov_ctx->alloc_ptrs.begin(), g_niagara_ov_ctx->alloc_ptrs.end(), orig);
            if (it != g_niagara_ov_ctx->alloc_ptrs.end()) *it = p;
            else g_niagara_ov_ctx->alloc_ptrs.push_back(p);
        } else {
            g_niagara_ov_ctx->alloc_ptrs.push_back(p);
        }
    }
    return p;
}

void __fastcall FakeNiagaraSystemPostLoad(void* sys) {
    if (!g_niagara_ov_ctx || !sys) return;
    ++g_niagara_ov_ctx->sys_post_load_calls;
    const uint8_t fl = *reinterpret_cast<const uint8_t*>(static_cast<const uint8_t*>(sys) + 0x61u);
    if (fl == 0u) {
        ++g_niagara_ov_ctx->sys_post_load_saw_fl_zero;
        *reinterpret_cast<uint8_t*>(static_cast<uint8_t*>(sys) + 0x61u) = 1u;
    }
}

void __fastcall FakeNiagaraMeshRendererPostLoad(void* mr) {
    if (!g_niagara_ov_ctx || !mr) return;
    ++g_niagara_ov_ctx->mesh_r_post_load_calls;
}

void* __fastcall FakeNiagaraCreatePackage(const wchar_t* pkg_name) {
    if (!g_niagara_ov_ctx || !pkg_name) return nullptr;
    ++g_niagara_ov_ctx->create_pkg_calls;
    std::string utf8;
    for (const wchar_t* p = pkg_name; *p; ++p) utf8.push_back(static_cast<char>(*p & 0x7Fu));
    void* pkg = g_niagara_ov_ctx->mem->MakeObject(*g_niagara_ov_ctx->prof, g_niagara_ov_ctx->cls_pkg, nullptr, utf8, 0x80);
    NiagaraTestRegObj(g_niagara_ov_ctx, pkg);
    g_niagara_ov_ctx->cloned_pkgs.push_back(pkg);
    return pkg;
}

void* __fastcall FakeNiagaraLoadPackage(
    void* in_outer, const wchar_t* /*pkg_path*/, uint32_t /*flags*/, void* /*reader*/, const void* /*ctx*/) {
    if (!g_niagara_ov_ctx || !in_outer) return nullptr;
    ++g_niagara_ov_ctx->load_pkg_calls;
    auto* c = g_niagara_ov_ctx;

    // Build an independent cloned UNiagaraSystem + Emitter + SpriteRenderer inside in_outer!
    void* cloned_sys = c->mem->MakeObject(*c->prof, c->cls_ns, in_outer, "NS_FallingLeaves", 0x100);
    FakeUe54Memory::Put<void*>(cloned_sys, c->prof->uobj_vtable, c->vtable_ns);
    FakeUe54Memory::Put<void*>(cloned_sys, 0x40, c->orig_effect_type); // EffectType
    FakeUe54Memory::Put<int32_t>(cloned_sys, 0x48, 4);                // PoolPrimeSize = 4
    FakeUe54Memory::Put<uint8_t>(cloned_sys, 0x60, 0u);               // bDumpDebugEmitterInfo
    FakeUe54Memory::Put<uint8_t>(cloned_sys, 0x61, 1u);               // bFullyLoaded = true (post-LoadPackage!)
    FakeUe54Memory::Put<uint8_t>(cloned_sys, 0x62, 1u);               // bRequireCurrentFrameData

    void* cloned_em = c->mem->MakeObject(*c->prof, c->cls_em, cloned_sys, "NE_Leaves", 0xC0);
    void* cloned_sr = c->mem->MakeObject(*c->prof, c->cls_sprite_r, cloned_em, "SpriteRenderer0", 0x100);
    FakeUe54Memory::Put<uint8_t>(cloned_sr, 0x40, 1u);               // bIsEnabled = true
    FakeUe54Memory::Put<void*>(cloned_sr, 0x48, c->orig_mat);        // Material = orig_mat
    const double orig_si[2] = {3.0, 3.0};
    std::memcpy(static_cast<uint8_t*>(cloned_sr) + 0x50, orig_si, sizeof(orig_si)); // SubImageSize = (3, 3)

    // VersionData[0] on cloned_em (element size 0x60: VersionGuid @ +0x00, RendererProperties @ +0x20, GPUComputeScript @ +0x38, SpawnScriptProps.Script @ +0x40)
    void** rp_buf = static_cast<void**>(FakeNiagaraRealloc(nullptr, sizeof(void*) * 1u, alignof(void*)));
    rp_buf[0] = cloned_sr;
    void* cloned_curve_di = c->mem->MakeObject(*c->prof, c->cls_di_curve, cloned_em, "NiagaraDataInterfaceCurve_Wind", 0x90);
    float* lut_buf = static_cast<float*>(c->mem->AllocBlob(sizeof(float) * 4u));
    lut_buf[0] = 2.0f; lut_buf[1] = 4.0f; lut_buf[2] = 6.0f; lut_buf[3] = 8.0f;
    FakeUe54Memory::Put<UeTArray<float>>(cloned_curve_di, 0x40, {lut_buf, 4, 4});
    FakeUe54Memory::Put<UeFName>(cloned_curve_di, 0x50, c->mem->AllocName("WindStrengthCurve"));
    uint8_t* keys_buf = static_cast<uint8_t*>(c->mem->AllocBlob(0x10u * 2u));
    FakeUe54Memory::Put<float>(keys_buf + 0x00, 0x04, 10.0f);
    FakeUe54Memory::Put<float>(keys_buf + 0x10, 0x04, 20.0f);
    FakeUe54Memory::Put<UeTArray<uint8_t>>(cloned_curve_di, 0x60, {keys_buf, 2, 2});

    void* cloned_gpu_sc = c->mem->MakeObject(*c->prof, c->cls_script, cloned_em, "GPUComputeScript_Clone", 0x80);
    void* cloned_spawn_sc = c->mem->MakeObject(*c->prof, c->cls_script, cloned_em, "SpawnScript_Clone", 0x80);
    // Reference the SAME curve DI in BOTH GPUComputeScript and SpawnScript to verify single-scale (no double-scaling!)
    uint8_t* rdi_buf1 = static_cast<uint8_t*>(c->mem->AllocBlob(0x28u));
    FakeUe54Memory::Put<UeFName>(rdi_buf1, 0x00, c->mem->AllocName("WindForce"));
    FakeUe54Memory::Put<void*>(rdi_buf1, 0x18, cloned_curve_di);
    FakeUe54Memory::Put<UeTArray<uint8_t>>(cloned_gpu_sc, 0x40, {rdi_buf1, 1, 1});
    uint8_t* rdi_buf2 = static_cast<uint8_t*>(c->mem->AllocBlob(0x28u));
    FakeUe54Memory::Put<UeFName>(rdi_buf2, 0x00, c->mem->AllocName("WindForce"));
    FakeUe54Memory::Put<void*>(rdi_buf2, 0x18, cloned_curve_di);
    FakeUe54Memory::Put<UeTArray<uint8_t>>(cloned_spawn_sc, 0x40, {rdi_buf2, 1, 1});

    uint8_t* vd_buf = static_cast<uint8_t*>(c->mem->AllocBlob(0x60));
    std::memcpy(vd_buf + 0x00, c->emitter_ver_guid, 16u);
    FakeUe54Memory::Put<UeTArray<void*>>(vd_buf, 0x20, {rp_buf, 1, 1});
    FakeUe54Memory::Put<void*>(vd_buf, 0x38, cloned_gpu_sc);
    FakeUe54Memory::Put<void*>(vd_buf, 0x40, cloned_spawn_sc);
    FakeUe54Memory::Put<UeTArray<uint8_t>>(cloned_em, 0x40, {vd_buf, 1, 1});

    // EmitterHandles[0] on cloned_sys (element size 0x30: VersionedInstance @ +0x00 -> Emitter @ +0x00, Version @ +0x08)
    uint8_t* eh_buf = static_cast<uint8_t*>(c->mem->AllocBlob(0x30));
    FakeUe54Memory::Put<void*>(eh_buf, 0x00, cloned_em);
    std::memcpy(eh_buf + 0x08, c->emitter_ver_guid, 16u);
    FakeUe54Memory::Put<UeTArray<uint8_t>>(cloned_sys, 0x80, {eh_buf, 1, 1});

    NiagaraTestRegObj(c, cloned_sys);
    NiagaraTestRegObj(c, cloned_em);
    NiagaraTestRegObj(c, cloned_sr);
    NiagaraTestRegObj(c, cloned_curve_di);
    NiagaraTestRegObj(c, cloned_gpu_sc);
    NiagaraTestRegObj(c, cloned_spawn_sc);
    c->cloned_curve_dis.push_back(cloned_curve_di);
    c->cloned_systems.push_back(cloned_sys);
    return in_outer;
}

void __fastcall FakeNiagaraOverrideProcessEvent(void* uobj, void* ufunc, void* params) {
    if (!g_niagara_ov_ctx || !g_niagara_ov_ctx->refl || !ufunc) return;
    auto* c = g_niagara_ov_ctx;
    const std::string fn = c->refl->GetObjectName(ufunc);
    const auto plist = c->refl->EnumerateFunctionParams(ufunc);

    if (EqualsIgnoreCase(fn, "GetOwner") && params) {
        void* owner = c->refl->GetObjectOuter(uobj);
        for (const auto& p : plist) if (p.is_return_param) Ue54ReflectionReader::WritePtrParam(params, p, owner);
    } else if (EqualsIgnoreCase(fn, "AddComponentByClass") && params) {
        void* nc = c->mem->MakeObject(*c->prof, c->cls_nc, uobj, "NiagaraComp_" + std::to_string(c->spawned_nc_assets.size()), 0x80);
        NiagaraTestRegObj(c, nc);
        for (const auto& p : plist) if (p.is_return_param) Ue54ReflectionReader::WritePtrParam(params, p, nc);
    } else if (EqualsIgnoreCase(fn, "SetAsset") && params) {
        void* asset = nullptr;
        for (const auto& p : plist) if (EqualsIgnoreCase(p.name, "InAsset")) asset = Ue54ReflectionReader::ReadPtrParam(params, p);
        c->nc_assigned_asset[uobj] = asset;
        c->spawned_nc_assets.push_back(asset);
    } else if (EqualsIgnoreCase(fn, "SetVariableMaterial") && params) {
        ++c->set_var_mat_calls;
        for (const auto& p : plist) {
            if (EqualsIgnoreCase(p.name, "InVariableName")) {
                c->last_set_var_mat_name = Ue54ReflectionReader::ReadStringOrNameParam(params, p, *c->refl);
            } else if (EqualsIgnoreCase(p.name, "Object")) {
                c->last_set_var_mat_ptr = Ue54ReflectionReader::ReadPtrParam(params, p);
            }
        }
    } else if (EqualsIgnoreCase(fn, "K2_DestroyComponent")) {
        ++c->destroy_comp_calls;
    } else if (EqualsIgnoreCase(fn, "CreateDynamicMaterialInstance") && params) {
        ++c->create_mid_calls;
        void* mid = c->mem->MakeObject(*c->prof, c->cls_mid, nullptr, "MID_Niagara_" + std::to_string(c->create_mid_calls), 0x80);
        NiagaraTestRegObj(c, mid);
        c->created_mids.push_back(mid);
        for (const auto& p : plist) if (p.is_return_param) Ue54ReflectionReader::WritePtrParam(params, p, mid);
    } else if (EqualsIgnoreCase(fn, "SetTextureParameterValue") && params) {
        std::string pname;
        void* tptr = nullptr;
        for (const auto& p : plist) {
            if (EqualsIgnoreCase(p.name, "ParameterName")) pname = Ue54ReflectionReader::ReadStringOrNameParam(params, p, *c->refl);
            else if (EqualsIgnoreCase(p.name, "Value")) tptr = Ue54ReflectionReader::ReadPtrParam(params, p);
        }
        c->mid_textures[uobj][pname] = tptr;
    } else if (EqualsIgnoreCase(fn, "SetScalarParameterValue") && params) {
        std::string pname;
        float val = 0.0f;
        for (const auto& p : plist) {
            if (EqualsIgnoreCase(p.name, "ParameterName")) pname = Ue54ReflectionReader::ReadStringOrNameParam(params, p, *c->refl);
            else if (EqualsIgnoreCase(p.name, "Value")) val = static_cast<float>(Ue54ReflectionReader::ReadFloatOrDoubleParam(params, p));
        }
        c->mid_scalars[uobj][pname] = val;
    } else if (EqualsIgnoreCase(fn, "SetVectorParameterValue") && params) {
        std::string pname;
        std::array<float, 4> rgba{0, 0, 0, 0};
        for (const auto& p : plist) {
            if (EqualsIgnoreCase(p.name, "ParameterName")) pname = Ue54ReflectionReader::ReadStringOrNameParam(params, p, *c->refl);
            else if (EqualsIgnoreCase(p.name, "Value")) std::memcpy(rgba.data(), static_cast<const uint8_t*>(params) + p.offset, sizeof(rgba));
        }
        c->mid_colors[uobj][pname] = rgba;
    } else if (EqualsIgnoreCase(fn, "SpawnObject") && params) {
        ++c->spawn_obj_calls;
        void* cls = nullptr;
        void* outer = nullptr;
        for (const auto& p : plist) {
            if (EqualsIgnoreCase(p.name, "ObjectClass")) cls = Ue54ReflectionReader::ReadPtrParam(params, p);
            else if (EqualsIgnoreCase(p.name, "Outer")) outer = Ue54ReflectionReader::ReadPtrParam(params, p);
        }
        void* mr = c->mem->MakeObject(*c->prof, cls ? cls : c->cls_mesh_r, outer, "MeshRenderer_" + std::to_string(c->spawn_obj_calls), 0x120);
        FakeUe54Memory::Put<void*>(mr, c->prof->uobj_vtable, c->vtable_mesh_r);
        FakeUe54Memory::Put<uint8_t>(mr, 0x40, 1u); // bIsEnabled = true
        // Mirror UE 5.4 UNiagaraMeshRendererProperties::InitBindings(): pre-populate Meshes[0] with LODDistanceFactor=1.0f!
        uint8_t* m0 = static_cast<uint8_t*>(FakeNiagaraRealloc(nullptr, 0x30u, 16u));
        std::memset(m0, 0, 0x30u);
        FakeUe54Memory::Put<float>(m0, 0x08, 1.0f); // LODDistanceFactor = 1.0f
        FakeUe54Memory::Put<UeTArray<uint8_t>>(mr, 0x60, {m0, 1, 1});
        // bCastShadows defaults to true (bit 1 of byte @ 0x74)
        FakeUe54Memory::Put<uint8_t>(mr, 0x74, 0x02u);
        NiagaraTestRegObj(c, mr);
        for (const auto& p : plist) if (p.is_return_param) Ue54ReflectionReader::WritePtrParam(params, p, mr);
    }
}

void TestNiagaraTemplateOverrideCompilerAndMockBridge() {
    // 1) Compiler + Validation + Dependency DAG + State Evaluation (Spec §5 Rosy fixtures)
    static const char* kRosyNiagaraIni = R"(
[Mod]
id = RosyPetalTest
name = Rosy Petal Test

[Target]
mesh_names = SK_Rosy_Body

[ParameterGlow]
variable = $petal_glow
type = float
label = Glow
min = 0.0
max = 2.0
default = 0.8

[AttachSkirtPetalsShort]
niagara = /Game/Effect/Niagara/Scene/NS_FallingLeaves.NS_FallingLeaves
bone = pelvis
offset = 0, 0, -18, 0, 0, 0, 1, 1, 1
visible = 1
niagara.clone = true
niagara.clear_effect_type = true
niagara.sub_image = 2, 2
niagara.mat.parent = /Game/Effect/Materials/MI_FX_Petal_Master.MI_FX_Petal_Master
niagara.mat.tex.BaseColor = /Game/Mods/Rosy/T_Petal_D.T_Petal_D
niagara.mat.tex.Mask = /Game/Mods/Rosy/T_Petal_M.T_Petal_M
niagara.mat.scalar.Emissive = $petal_glow * 2.0
niagara.mat.color.Tint = 1.0, 0.2, 0.3, 1.0
niagara.mesh = /Game/Effect/Mesh/SM_FX_Petal_0100.SM_FX_Petal_0100
niagara.mesh_scales = 0.72, 0.90, 1.08
niagara.mesh_cast_shadows = false
niagara.curve_scale.WindForce = 0.25

[AttachSkirtPetalsLong]
niagara = /Game/Effect/Niagara/Scene/NS_FallingLeaves.NS_FallingLeaves
bone = pelvis
visible = 1
niagara.sub_image = 2, 2
niagara.mat.tex.BaseColor = /Game/Mods/Rosy/T_Petal_D.T_Petal_D
niagara.mat.tex.Mask = /Game/Mods/Rosy/T_Petal_M.T_Petal_M
niagara.mat.scalar.Emissive = $petal_glow
niagara.mat.color.Tint = 0.9, 0.1, 0.2, 1.0

[AttachSkirtPetalsHidden]
niagara = /Game/Effect/Niagara/Scene/NS_FallingLeaves.NS_FallingLeaves
bone = pelvis
visible = 0
niagara.curve_scale.*Wind* = 0.5
)";

    IniDocument doc;
    ModProgram prog;
    Check(ParseIniText(kRosyNiagaraIni, "rosy_niagara.ini", doc) &&
              CompileModProgramFromIni(doc, "rosy_dir", prog) && prog.diagnostics.empty(),
          "niagara_ov_rosy_spec_compiles_cleanly");
    Check(prog.attachments.size() == 3u && prog.attachments[0].niagara_override.curve_scales.size() == 1u &&
              std::fabs(prog.attachments[0].niagara_override.curve_scales[0].second - 0.25f) < 1e-4f &&
              prog.attachments[2].niagara_override.clone && prog.attachments[2].niagara_override.curve_scales.size() == 1u,
          "niagara_ov_two_attachments_and_curve_scale_compiled");
    if (prog.attachments.size() < 3u) {
        for (const auto& d : prog.diagnostics) {
            std::printf("  [DIAG] line %d [%s]: %s\n", d.line, d.section.c_str(), d.message.c_str());
        }
        return;
    }

    const auto& a_short = prog.attachments[0];
    const auto& a_long = prog.attachments[1];
    Check(a_short.niagara_override.clone && a_short.niagara_override.clear_effect_type &&
              a_short.niagara_override.has_sub_image &&
              std::fabs(a_short.niagara_override.sub_image[0] - 2.0f) < 1e-4f &&
              std::fabs(a_short.niagara_override.sub_image[1] - 2.0f) < 1e-4f &&
              a_short.niagara_override.mat_textures.size() == 2u &&
              a_short.niagara_override.mat_scalars.size() == 1u &&
              a_short.niagara_override.mat_colors.size() == 1u &&
              a_short.niagara_override.mesh_scales.size() == 3u &&
              std::fabs(a_short.niagara_override.mesh_scales[0] - 0.72f) < 1e-4f &&
              std::fabs(a_short.niagara_override.mesh_scales[2] - 1.08f) < 1e-4f &&
              !a_short.niagara_override.mesh_cast_shadows,
          "niagara_ov_short_mesh_decl_fields_exact");
    // Implicit clone=true and clear_effect_type=true when niagara.clone is omitted but overrides are set!
    Check(a_long.niagara_override.clone && a_long.niagara_override.clear_effect_type &&
              a_long.niagara_override.mesh_path.empty() && a_long.niagara_override.HasMaterialOverride(),
          "niagara_ov_long_implicit_clone_and_clear_effect_type");
    // Dependency DAG: $petal_glow MUST dirty kDomAttachments (bit 4)!
    const int glow_idx = prog.FindVar("$petal_glow");
    Check(glow_idx >= 0 && static_cast<size_t>(glow_idx) < prog.var_to_dirty_domains.size() &&
              (prog.var_to_dirty_domains[static_cast<size_t>(glow_idx)] & (1u << 4)) != 0u,
          "niagara_ov_mat_scalar_expr_registered_in_attachment_dag");

    // Validation diagnostics on malformed values
    static const char* kBadNiagaraIni = R"(
[Mod]
id = BadNiagara
mesh_names = SK_Test

[AttachBad1]
niagara = /Game/FX/NS_Test
niagara.sub_image = 0, 2
niagara.mesh_scales = -1, 0.5
niagara.emitter_index = -2

[AttachBad2]
mesh = /Game/Char/SK_Wing
niagara.mat.tex.BaseColor = /Game/Tex/T_A
)";
    IniDocument bad_doc;
    ModProgram bad_prog;
    Check(ParseIniText(kBadNiagaraIni, "bad_niagara.ini", bad_doc), "niagara_ov_bad_ini_parses");
    CompileModProgramFromIni(bad_doc, "bad_dir", bad_prog);
    Check(!bad_prog.valid && bad_prog.diagnostics.size() >= 4u,
          "niagara_ov_invalid_keys_emit_strict_diagnostics");

    // 2) Full Mock UE 5.4 Live Bridge: Scheme 1 Sprite + Scheme 1 3D Mesh + Cache + Reload Unpin + Scheme 2 Fallback
    FakeUe54Memory mem;
    Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    prof.vtable_post_load = 25u;

    void* gobj_array = mem.AllocBlob(0x40);
    void* chunk0 = mem.AllocBlob(256u * prof.fuobject_item_size);
    void** chunk_tbl = static_cast<void**>(mem.AllocBlob(sizeof(void*) * 4u));
    chunk_tbl[0] = chunk0;
    FakeUe54Memory::Put<void**>(gobj_array, prof.gobjects_objects_ptr, chunk_tbl);
    FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_chunks, 1);
    int32_t next_idx = 0;

    NiagaraOverrideTestCtx ctx{};
    ctx.mem = &mem;
    ctx.prof = &prof;
    ctx.gobj_array = gobj_array;
    ctx.chunk0 = chunk0;
    ctx.next_idx = &next_idx;
    ctx.vtable_ns[prof.vtable_post_load] = reinterpret_cast<void*>(&FakeNiagaraSystemPostLoad);
    ctx.vtable_mesh_r[prof.vtable_post_load] = reinterpret_cast<void*>(&FakeNiagaraMeshRendererPostLoad);

    SpfUe54LiveBridge bridge;
    Ue54SymbolTable syms{};
    syms.gnames = &mem.name_pool;
    syms.gobjects = gobj_array;
    syms.process_event = &FakeNiagaraOverrideProcessEvent;
    syms.create_package = &FakeNiagaraCreatePackage;
    syms.load_package = &FakeNiagaraLoadPackage;
    syms.fmemory_realloc = &FakeNiagaraRealloc;
    bridge.Configure(prof, syms);
    ctx.refl = &bridge.Reflection();
    const uint32_t pay = bridge.Reflection().PropertySubclassPayloadOffset();

    // Classes & structs
    void* cls_cls = mem.MakeObject(prof, nullptr, nullptr, "Class", 0x160);
    ctx.cls_pkg = mem.MakeObject(prof, cls_cls, nullptr, "Package", 0x160);
    ctx.cls_ns = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraSystem", 0x160);
    ctx.cls_em = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraEmitter", 0x160);
    ctx.cls_sprite_r = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraSpriteRendererProperties", 0x160);
    ctx.cls_mesh_r = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraMeshRendererProperties", 0x160);
    ctx.cls_nc = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraComponent", 0x160);
    ctx.cls_mid = mem.MakeObject(prof, cls_cls, nullptr, "MaterialInstanceDynamic", 0x160);
    ctx.cls_effect_type = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraEffectType", 0x160);
    ctx.cls_script = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraScript", 0x160);
    ctx.cls_di_curve = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraDataInterfaceCurve", 0x160);
    void* cls_actor = mem.MakeObject(prof, cls_cls, nullptr, "Actor", 0x160);
    void* cls_sk_comp = mem.MakeObject(prof, cls_cls, nullptr, "SkeletalMeshComponent", 0x160);
    void* cls_kml = mem.MakeObject(prof, cls_cls, nullptr, "KismetMaterialLibrary", 0x160);
    void* cls_gps = mem.MakeObject(prof, cls_cls, nullptr, "GameplayStatics", 0x160);
    void* cls_sm = mem.MakeObject(prof, cls_cls, nullptr, "StaticMesh", 0x160);
    void* cls_tex = mem.MakeObject(prof, cls_cls, nullptr, "Texture2D", 0x160);

    // Reflection structs for Niagara hierarchy
    void* st_eh = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraEmitterHandle", 0x100);
    void* st_vne = mem.MakeObject(prof, cls_cls, nullptr, "VersionedNiagaraEmitter", 0x100);
    void* st_vned = mem.MakeObject(prof, cls_cls, nullptr, "VersionedNiagaraEmitterData", 0x100);
    void* st_nav = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraAssetVersion", 0x100);
    void* st_mrmp = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraMeshRendererMeshProperties", 0x100);
    void* st_mmo = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraMeshMaterialOverride", 0x100);
    void* st_upb = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraUserParameterBinding", 0x100);
    void* st_nvar = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraVariable", 0x100);
    void* st_tdh = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraTypeDefinitionHandle", 0x100);
    void* st_esp = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraEmitterScriptProperties", 0x100);
    void* st_rdi = mem.MakeObject(prof, cls_cls, nullptr, "NiagaraScriptResolvedDataInterfaceInfo", 0x100);
    void* st_rc = mem.MakeObject(prof, cls_cls, nullptr, "RichCurve", 0x100);
    void* st_rck = mem.MakeObject(prof, cls_cls, nullptr, "RichCurveKey", 0x100);

    // Wire FProperty chains
    // FRichCurveKey.Value @ +0x04, FRichCurve.Keys @ +0x00
    FakeUe54Memory::Put<void*>(st_rck, prof.ustruct_child_properties,
                               mem.MakeProp(prof, "Value", 0x04, 4, 0, nullptr, "FloatProperty"));
    void* f_rck_in = mem.MakeProp(prof, "Keys_Inner", 0x00, 0x10, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_rck_in, pay, st_rck);
    void* f_rc_keys = mem.MakeProp(prof, "Keys", 0x00, 16, 0, nullptr, "ArrayProperty");
    FakeUe54Memory::Put<uint32_t>(f_rc_keys, pay, 0u);
    FakeUe54Memory::Put<void*>(f_rc_keys, pay + 8u, f_rck_in);
    FakeUe54Memory::Put<void*>(st_rc, prof.ustruct_child_properties, f_rc_keys);

    // UNiagaraDataInterfaceCurve: ShaderLUT @ +0x40, ExposedName @ +0x50, Curve @ +0x60
    void* f_di_curve = mem.MakeProp(prof, "Curve", 0x60, 16, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_di_curve, pay, st_rc);
    void* f_di_exp = mem.MakeProp(prof, "ExposedName", 0x50, 8, 0, f_di_curve, "NameProperty");
    void* f_di_lut = mem.MakeProp(prof, "ShaderLUT", 0x40, 16, 0, f_di_exp, "ArrayProperty");
    FakeUe54Memory::Put<void*>(ctx.cls_di_curve, prof.ustruct_child_properties, f_di_lut);

    // FNiagaraScriptResolvedDataInterfaceInfo (size 0x28): Name @ +0x00, ResolvedDataInterface @ +0x18
    void* f_rdi_di = mem.MakeProp(prof, "ResolvedDataInterface", 0x18, 8, 0, nullptr, "ObjectProperty");
    void* f_rdi_nm = mem.MakeProp(prof, "Name", 0x00, 8, 0, f_rdi_di, "NameProperty");
    FakeUe54Memory::Put<void*>(st_rdi, prof.ustruct_child_properties, f_rdi_nm);

    // UNiagaraScript.ResolvedDataInterfaces @ +0x40
    void* f_rdi_in = mem.MakeProp(prof, "RDI_Inner", 0x00, 0x28, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_rdi_in, pay, st_rdi);
    void* f_sc_rdi = mem.MakeProp(prof, "ResolvedDataInterfaces", 0x40, 16, 0, nullptr, "ArrayProperty");
    FakeUe54Memory::Put<uint32_t>(f_sc_rdi, pay, 0u);
    FakeUe54Memory::Put<void*>(f_sc_rdi, pay + 8u, f_rdi_in);
    FakeUe54Memory::Put<void*>(ctx.cls_script, prof.ustruct_child_properties, f_sc_rdi);

    // FNiagaraEmitterScriptProperties.Script @ +0x00
    FakeUe54Memory::Put<void*>(st_esp, prof.ustruct_child_properties,
                               mem.MakeProp(prof, "Script", 0x00, 8, 0, nullptr, "ObjectProperty"));
    // FNiagaraTypeDefinitionHandle.RegisteredTypeIndex @ +0x00
    FakeUe54Memory::Put<void*>(st_tdh, prof.ustruct_child_properties,
                               mem.MakeProp(prof, "RegisteredTypeIndex", 0x00, 4, 0, nullptr, "IntProperty"));
    // FNiagaraVariable: Name @ +0x00, TypeDefHandle @ +0x08
    void* f_nv_tdh = mem.MakeProp(prof, "TypeDefHandle", 0x08, 4, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_nv_tdh, pay, st_tdh);
    void* f_nv_name = mem.MakeProp(prof, "Name", 0x00, 8, 0, f_nv_tdh, "NameProperty");
    FakeUe54Memory::Put<void*>(st_nvar, prof.ustruct_child_properties, f_nv_name);
    // FNiagaraUserParameterBinding: Parameter @ +0x00
    void* f_upb_par = mem.MakeProp(prof, "Parameter", 0x00, 16, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_upb_par, pay, st_nvar);
    FakeUe54Memory::Put<void*>(st_upb, prof.ustruct_child_properties, f_upb_par);

    // FNiagaraAssetVersion.VersionGuid @ +0x00 (16B)
    FakeUe54Memory::Put<void*>(st_nav, prof.ustruct_child_properties,
                               mem.MakeProp(prof, "VersionGuid", 0x00, 16, 0, nullptr, "StructProperty"));
    // FVersionedNiagaraEmitterData (size 0x60): Version @ +0x00, RendererProperties @ +0x20, GPUComputeScript @ +0x38, SpawnScriptProps @ +0x40
    void* f_vned_sp = mem.MakeProp(prof, "SpawnScriptProps", 0x40, 16, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_vned_sp, pay, st_esp);
    void* f_vned_gpu = mem.MakeProp(prof, "GPUComputeScript", 0x38, 8, 0, f_vned_sp, "ObjectProperty");
    void* f_vned_rp = mem.MakeProp(prof, "RendererProperties", 0x20, 16, 0, f_vned_gpu, "ArrayProperty");
    void* f_vned_ver = mem.MakeProp(prof, "Version", 0x00, 16, 0, f_vned_rp, "StructProperty");
    FakeUe54Memory::Put<void*>(f_vned_ver, pay, st_nav);
    FakeUe54Memory::Put<void*>(st_vned, prof.ustruct_child_properties, f_vned_ver);
    // UNiagaraEmitter.VersionData @ +0x40 (elem size 0x60)
    void* f_vd_inner = mem.MakeProp(prof, "VersionData_Inner", 0x00, 0x60, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_vd_inner, pay, st_vned);
    void* f_vd = mem.MakeProp(prof, "VersionData", 0x40, 16, 0, nullptr, "ArrayProperty");
    FakeUe54Memory::Put<uint32_t>(f_vd, pay, 0u);
    FakeUe54Memory::Put<void*>(f_vd, pay + 8u, f_vd_inner);
    FakeUe54Memory::Put<void*>(ctx.cls_em, prof.ustruct_child_properties, f_vd);

    // FVersionedNiagaraEmitter: Emitter @ +0x00, Version @ +0x08
    void* f_vne_ver = mem.MakeProp(prof, "Version", 0x08, 16, 0, nullptr, "StructProperty");
    void* f_vne_em = mem.MakeProp(prof, "Emitter", 0x00, 8, 0, f_vne_ver, "ObjectProperty");
    FakeUe54Memory::Put<void*>(st_vne, prof.ustruct_child_properties, f_vne_em);
    // FNiagaraEmitterHandle.VersionedInstance @ +0x00
    void* f_eh_vi = mem.MakeProp(prof, "VersionedInstance", 0x00, 0x20, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_eh_vi, pay, st_vne);
    FakeUe54Memory::Put<void*>(st_eh, prof.ustruct_child_properties, f_eh_vi);

    // UNiagaraSystem: EffectType @ 0x40, PoolPrimeSize @ 0x48, bDumpDebugEmitterInfo @ 0x60, bRequireCurrentFrameData @ 0x62, EmitterHandles @ 0x80
    void* f_eh_inner = mem.MakeProp(prof, "EmitterHandles_Inner", 0x00, 0x30, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_eh_inner, pay, st_eh);
    void* f_eh_arr = mem.MakeProp(prof, "EmitterHandles", 0x80, 16, 0, nullptr, "ArrayProperty");
    FakeUe54Memory::Put<uint32_t>(f_eh_arr, pay, 0u);
    FakeUe54Memory::Put<void*>(f_eh_arr, pay + 8u, f_eh_inner);
    void* f_ns_req = mem.MakeProp(prof, "bRequireCurrentFrameData", 0x62, 1, 0, f_eh_arr, "BoolProperty");
    void* f_ns_dump = mem.MakeProp(prof, "bDumpDebugEmitterInfo", 0x60, 1, 0, f_ns_req, "BoolProperty");
    void* f_ns_pool = mem.MakeProp(prof, "PoolPrimeSize", 0x48, 4, 0, f_ns_dump, "IntProperty");
    void* f_ns_et = mem.MakeProp(prof, "EffectType", 0x40, 8, 0, f_ns_pool, "ObjectProperty");
    FakeUe54Memory::Put<void*>(ctx.cls_ns, prof.ustruct_child_properties, f_ns_et);

    auto make_bool_bit_prop = [&](const char* name, uint32_t off, uint8_t boff, uint8_t bmask, uint8_t fmask, void* next) {
        void* p = mem.MakeProp(prof, name, off, 1, 0, next, "BoolProperty");
        FakeUe54Memory::Put<uint8_t>(p, pay + 0u, 1u);
        FakeUe54Memory::Put<uint8_t>(p, pay + 1u, boff);
        FakeUe54Memory::Put<uint8_t>(p, pay + 2u, bmask);
        FakeUe54Memory::Put<uint8_t>(p, pay + 3u, fmask);
        return p;
    };

    // UNiagaraSpriteRendererProperties: bIsEnabled @ 0x40, Material @ 0x48, SubImageSize @ 0x50 (double[2]), MaterialUserParamBinding @ 0x60
    void* f_sr_mupb = mem.MakeProp(prof, "MaterialUserParamBinding", 0x60, 16, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_sr_mupb, pay, st_upb);
    void* f_sr_si = mem.MakeProp(prof, "SubImageSize", 0x50, 16, 0, f_sr_mupb, "StructProperty");
    void* f_sr_mat = mem.MakeProp(prof, "Material", 0x48, 8, 0, f_sr_si, "ObjectProperty");
    void* f_sr_en = make_bool_bit_prop("bIsEnabled", 0x40, 0u, 1u, 0xFFu, f_sr_mat);
    FakeUe54Memory::Put<void*>(ctx.cls_sprite_r, prof.ustruct_child_properties, f_sr_en);

    // FNiagaraMeshRendererMeshProperties (size 0x30): Mesh @ 0x00, LODDistanceFactor @ 0x08, Scale @ 0x10 (double[3])
    void* f_mrmp_scale = mem.MakeProp(prof, "Scale", 0x10, 24, 0, nullptr, "StructProperty");
    void* f_mrmp_ldf = mem.MakeProp(prof, "LODDistanceFactor", 0x08, 4, 0, f_mrmp_scale, "FloatProperty");
    void* f_mrmp_mesh = mem.MakeProp(prof, "Mesh", 0x00, 8, 0, f_mrmp_ldf, "ObjectProperty");
    FakeUe54Memory::Put<void*>(st_mrmp, prof.ustruct_child_properties, f_mrmp_mesh);

    // FNiagaraMeshMaterialOverride (size 0x20): ExplicitMat @ 0x00, UserParamBinding @ 0x08
    void* f_mmo_upb = mem.MakeProp(prof, "UserParamBinding", 0x08, 16, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_mmo_upb, pay, st_upb);
    void* f_mmo_exp = mem.MakeProp(prof, "ExplicitMat", 0x00, 8, 0, f_mmo_upb, "ObjectProperty");
    FakeUe54Memory::Put<void*>(st_mmo, prof.ustruct_child_properties, f_mmo_exp);

    // UNiagaraMeshRendererProperties: bIsEnabled @ 0x40, OuterEmitterVersion @ 0x48 (16B), Meshes @ 0x60,
    // bOverrideMaterials (bit 0 @ 0x74), bCastShadows (bit 1 @ 0x74), OverrideMaterials @ 0x80, SubImageSize @ 0x90 (16B)
    void* f_mr_si = mem.MakeProp(prof, "SubImageSize", 0x90, 16, 0, nullptr, "StructProperty");
    void* f_mr_om_inner = mem.MakeProp(prof, "OverrideMaterials_Inner", 0x00, 0x20, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_mr_om_inner, pay, st_mmo);
    void* f_mr_om = mem.MakeProp(prof, "OverrideMaterials", 0x80, 16, 0, f_mr_si, "ArrayProperty");
    FakeUe54Memory::Put<uint32_t>(f_mr_om, pay, 0u);
    FakeUe54Memory::Put<void*>(f_mr_om, pay + 8u, f_mr_om_inner);
    void* f_mr_cs = make_bool_bit_prop("bCastShadows", 0x74, 0u, 0x02u, 0x02u, f_mr_om);
    void* f_mr_ov = make_bool_bit_prop("bOverrideMaterials", 0x74, 0u, 0x01u, 0x01u, f_mr_cs);
    void* f_mr_m_inner = mem.MakeProp(prof, "Meshes_Inner", 0x00, 0x30, 0, nullptr, "StructProperty");
    FakeUe54Memory::Put<void*>(f_mr_m_inner, pay, st_mrmp);
    void* f_mr_meshes = mem.MakeProp(prof, "Meshes", 0x60, 16, 0, f_mr_ov, "ArrayProperty");
    FakeUe54Memory::Put<uint32_t>(f_mr_meshes, pay, 0u);
    FakeUe54Memory::Put<void*>(f_mr_meshes, pay + 8u, f_mr_m_inner);
    void* f_mr_oev = mem.MakeProp(prof, "OuterEmitterVersion", 0x48, 16, 0, f_mr_meshes, "StructProperty");
    void* f_mr_en = make_bool_bit_prop("bIsEnabled", 0x40, 0u, 1u, 0xFFu, f_mr_oev);
    FakeUe54Memory::Put<void*>(ctx.cls_mesh_r, prof.ustruct_child_properties, f_mr_en);

    // Wire UFunctions on SkelComp, Actor, NiagaraComponent, MID, KismetMaterialLibrary, GameplayStatics
    FakeUe54Memory::Put<void*>(cls_sk_comp, prof.ustruct_children,
                               mem.MakeFunction(prof, cls_sk_comp, "GetOwner",
                                                mem.MakeProp(prof, "ReturnValue", 0, 8, 0x480ULL), 8));
    void* p_ac_ret = mem.MakeProp(prof, "ReturnValue", 8, 8, 0x480ULL);
    void* p_ac_cls = mem.MakeProp(prof, "Class", 0, 8, 0x80ULL, p_ac_ret);
    FakeUe54Memory::Put<void*>(cls_actor, prof.ustruct_children,
                               mem.MakeFunction(prof, cls_actor, "AddComponentByClass", p_ac_cls, 16));

    void* fn_nc_dest = mem.MakeFunction(prof, ctx.cls_nc, "K2_DestroyComponent",
                                        mem.MakeProp(prof, "Object", 0, 8, 0x80ULL), 8);
    void* fn_nc_deact = mem.MakeFunction(prof, ctx.cls_nc, "Deactivate", nullptr, 0, fn_nc_dest);
    void* fn_nc_act = mem.MakeFunction(prof, ctx.cls_nc, "Activate",
                                       mem.MakeProp(prof, "bReset", 0, 1, 0x80ULL), 4, fn_nc_deact);
    void* fn_nc_vis = mem.MakeFunction(prof, ctx.cls_nc, "SetVisibility",
                                       mem.MakeProp(prof, "bNewVisibility", 0, 1, 0x80ULL), 4, fn_nc_act);
    void* fn_nc_att = mem.MakeFunction(prof, ctx.cls_nc, "K2_AttachToComponent",
                                       mem.MakeProp(prof, "Parent", 0, 8, 0x80ULL), 8, fn_nc_vis);
    void* p_svm_obj = mem.MakeProp(prof, "Object", 8, 8, 0x80ULL);
    void* p_svm_nm = mem.MakeProp(prof, "InVariableName", 0, 8, 0x80ULL, p_svm_obj, "NameProperty");
    void* fn_nc_svm = mem.MakeFunction(prof, ctx.cls_nc, "SetVariableMaterial", p_svm_nm, 16, fn_nc_att);
    void* p_sa_rst = mem.MakeProp(prof, "bResetExistingOverrideParameters", 8, 1, 0x80ULL);
    void* p_sa_in = mem.MakeProp(prof, "InAsset", 0, 8, 0x80ULL, p_sa_rst);
    void* fn_nc_sa = mem.MakeFunction(prof, ctx.cls_nc, "SetAsset", p_sa_in, 16, fn_nc_svm);
    FakeUe54Memory::Put<void*>(ctx.cls_nc, prof.ustruct_children, fn_nc_sa);

    void* p_mid_tv = mem.MakeProp(prof, "Value", 8, 8, 0x80ULL);
    void* p_mid_tn = mem.MakeProp(prof, "ParameterName", 0, 8, 0x80ULL, p_mid_tv, "NameProperty");
    void* fn_mid_tex = mem.MakeFunction(prof, ctx.cls_mid, "SetTextureParameterValue", p_mid_tn, 16);
    void* p_mid_sv = mem.MakeProp(prof, "Value", 8, 4, 0x80ULL, nullptr, "FloatProperty");
    void* p_mid_sn = mem.MakeProp(prof, "ParameterName", 0, 8, 0x80ULL, p_mid_sv, "NameProperty");
    void* fn_mid_sc = mem.MakeFunction(prof, ctx.cls_mid, "SetScalarParameterValue", p_mid_sn, 16, fn_mid_tex);
    void* p_mid_vv = mem.MakeProp(prof, "Value", 8, 16, 0x80ULL);
    void* p_mid_vn = mem.MakeProp(prof, "ParameterName", 0, 8, 0x80ULL, p_mid_vv, "NameProperty");
    void* fn_mid_vec = mem.MakeFunction(prof, ctx.cls_mid, "SetVectorParameterValue", p_mid_vn, 24, fn_mid_sc);
    FakeUe54Memory::Put<void*>(ctx.cls_mid, prof.ustruct_children, fn_mid_vec);

    void* p_kml_ret = mem.MakeProp(prof, "ReturnValue", 16, 8, 0x480ULL);
    void* p_kml_par = mem.MakeProp(prof, "Parent", 8, 8, 0x80ULL, p_kml_ret);
    void* p_kml_w = mem.MakeProp(prof, "WorldContextObject", 0, 8, 0x80ULL, p_kml_par);
    FakeUe54Memory::Put<void*>(cls_kml, prof.ustruct_children,
                               mem.MakeFunction(prof, cls_kml, "CreateDynamicMaterialInstance", p_kml_w, 24));

    void* p_gps_ret = mem.MakeProp(prof, "ReturnValue", 16, 8, 0x480ULL);
    void* p_gps_out = mem.MakeProp(prof, "Outer", 8, 8, 0x80ULL, p_gps_ret);
    void* p_gps_cls = mem.MakeProp(prof, "ObjectClass", 0, 8, 0x80ULL, p_gps_out);
    FakeUe54Memory::Put<void*>(cls_gps, prof.ustruct_children,
                               mem.MakeFunction(prof, cls_gps, "SpawnObject", p_gps_cls, 24));

    // Pre-allocate FNames used in material params and Scheme 2 fallback
    mem.AllocName("BaseColor");
    mem.AllocName("Mask");
    mem.AllocName("Emissive");
    mem.AllocName("Tint");
    mem.AllocName("User.SpfMat0");

    // Live assets & scene objects
    void* cdo_kml = mem.MakeObject(prof, cls_kml, nullptr, "Default__KismetMaterialLibrary", 0x60);
    void* cdo_gps = mem.MakeObject(prof, cls_gps, nullptr, "Default__GameplayStatics", 0x60);
    void* pkg_ns = mem.MakeObject(prof, ctx.cls_pkg, nullptr, "/Game/Effect/Niagara/Scene/NS_FallingLeaves", 0x60);
    void* pkg_mat = mem.MakeObject(prof, ctx.cls_pkg, nullptr, "/Game/Effect/Materials/MI_FX_Petal_Master", 0x60);
    void* pkg_td = mem.MakeObject(prof, ctx.cls_pkg, nullptr, "/Game/Mods/Rosy/T_Petal_D", 0x60);
    void* pkg_tm = mem.MakeObject(prof, ctx.cls_pkg, nullptr, "/Game/Mods/Rosy/T_Petal_M", 0x60);
    void* pkg_sm = mem.MakeObject(prof, ctx.cls_pkg, nullptr, "/Game/Effect/Mesh/SM_FX_Petal_0100", 0x60);

    ctx.orig_effect_type = mem.MakeObject(prof, ctx.cls_effect_type, pkg_ns, "ET_SceneLeaves", 0x60);
    ctx.orig_mat = mem.MakeObject(prof, ctx.cls_mid, pkg_mat, "MI_FX_Petal_Master", 0x60);
    void* tex_d = mem.MakeObject(prof, cls_tex, pkg_td, "T_Petal_D", 0x60);
    void* tex_m = mem.MakeObject(prof, cls_tex, pkg_tm, "T_Petal_M", 0x60);
    void* sm_petal = mem.MakeObject(prof, cls_sm, pkg_sm, "SM_FX_Petal_0100", 0x60);

    void* orig_sys = mem.MakeObject(prof, ctx.cls_ns, pkg_ns, "NS_FallingLeaves", 0x100);
    FakeUe54Memory::Put<void*>(orig_sys, prof.uobj_vtable, ctx.vtable_ns);
    FakeUe54Memory::Put<void*>(orig_sys, 0x40, ctx.orig_effect_type);
    FakeUe54Memory::Put<int32_t>(orig_sys, 0x48, 4);
    FakeUe54Memory::Put<uint8_t>(orig_sys, 0x60, 0u);
    FakeUe54Memory::Put<uint8_t>(orig_sys, 0x61, 1u);
    FakeUe54Memory::Put<uint8_t>(orig_sys, 0x62, 1u);
    void* orig_em = mem.MakeObject(prof, ctx.cls_em, orig_sys, "NE_Leaves_Orig", 0xC0);
    void* orig_sr = mem.MakeObject(prof, ctx.cls_sprite_r, orig_em, "SpriteRenderer_Orig", 0x100);
    FakeUe54Memory::Put<uint8_t>(orig_sr, 0x40, 1u);
    FakeUe54Memory::Put<void*>(orig_sr, 0x48, ctx.orig_mat);
    const double orig_si[2] = {3.0, 3.0};
    std::memcpy(static_cast<uint8_t*>(orig_sr) + 0x50, orig_si, sizeof(orig_si));
    void** orig_rp = static_cast<void**>(mem.AllocBlob(sizeof(void*)));
    orig_rp[0] = orig_sr;
    uint8_t* orig_vd = static_cast<uint8_t*>(mem.AllocBlob(0x60));
    std::memcpy(orig_vd, ctx.emitter_ver_guid, 16u);
    FakeUe54Memory::Put<UeTArray<void*>>(orig_vd, 0x20, {orig_rp, 1, 1});
    FakeUe54Memory::Put<UeTArray<uint8_t>>(orig_em, 0x40, {orig_vd, 1, 1});
    uint8_t* orig_eh = static_cast<uint8_t*>(mem.AllocBlob(0x30));
    FakeUe54Memory::Put<void*>(orig_eh, 0x00, orig_em);
    std::memcpy(orig_eh + 0x08, ctx.emitter_ver_guid, 16u);
    FakeUe54Memory::Put<UeTArray<uint8_t>>(orig_sys, 0x80, {orig_eh, 1, 1});

    void* hero_actor = mem.MakeObject(prof, cls_actor, nullptr, "BP_RosyActor_0", 0x80);
    void* hero_comp = mem.MakeObject(prof, cls_sk_comp, hero_actor, "SK_Rosy_Body", 0x80);
    void* hero_comp2 = mem.MakeObject(prof, cls_sk_comp, hero_actor, "SK_Rosy_Body_Clone", 0x80);

    for (void* o : {cls_cls, ctx.cls_pkg, ctx.cls_ns, ctx.cls_em, ctx.cls_sprite_r, ctx.cls_mesh_r,
                    ctx.cls_nc, ctx.cls_mid, ctx.cls_effect_type, ctx.cls_script, ctx.cls_di_curve,
                    cls_actor, cls_sk_comp, cls_kml, cls_gps, cls_sm, cls_tex, st_eh, st_vne, st_vned,
                    st_nav, st_mrmp, st_mmo, st_upb, st_nvar, st_tdh, st_esp, st_rdi, st_rc, st_rck,
                    cdo_kml, cdo_gps, pkg_ns, pkg_mat, pkg_td, pkg_tm, pkg_sm,
                    ctx.orig_effect_type, ctx.orig_mat, tex_d, tex_m, sm_petal, orig_sys, orig_em,
                    orig_sr, hero_actor, hero_comp, hero_comp2}) {
        NiagaraTestRegObj(&ctx, o);
    }
    mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 256, &next_idx);
    bridge.CacheMaterialLibrary(cdo_kml);
    g_niagara_ov_ctx = &ctx;

    // Bind via SpfStateStore + SpfUeRuntime -> triggers Scheme 1 (both 3D Mesh AND Sprite!)
    SpfStateStore store;
    store.PublishGeneration({prog});
    SpfUeRuntime rt;
    rt.SetBackend(&bridge);
    ExprEvalContext env;
    const UeComponentHandle hc1 = reinterpret_cast<UeComponentHandle>(hero_comp);
    bridge.RegisterTrackedComponent(hc1);
    Check(rt.OnComponentMeshBound(hc1, "/Game/Hero/SK_Rosy_Body", "SK_Rosy_Body",
                                  EntitySource::World, false, false, store, env),
          "niagara_ov_scheme1_rosy_binds");

    // AttachSkirtPetalsHidden has visible=0 -> lazy-spawn MUST skip cloning/spawning it (only 2 visible cloned)!
    Check(ctx.create_pkg_calls == 2 && ctx.load_pkg_calls == 2 && ctx.cloned_systems.size() == 2u,
          "niagara_ov_scheme1_cloned_only_visible_attachments_lazy_spawn");
    // Verify niagara.curve_scale.WindForce=0.25 scaled ShaderLUT + RichCurve Keys ONCE (no double-scaling across GPU+Spawn scripts!)
    if (ctx.cloned_curve_dis.size() >= 2u) {
        const auto lut_short = FakeUe54Memory::Read<UeTArray<float>>(ctx.cloned_curve_dis[0], 0x40);
        const auto keys_short = FakeUe54Memory::Read<UeTArray<uint8_t>>(ctx.cloned_curve_dis[0], 0x60);
        const auto lut_long = FakeUe54Memory::Read<UeTArray<float>>(ctx.cloned_curve_dis[1], 0x40);
        Check(lut_short.num == 4 &&
                  std::fabs(lut_short.data[0] - 0.5f) < 1e-4f &&
                  std::fabs(lut_short.data[3] - 2.0f) < 1e-4f &&
                  std::fabs(FakeUe54Memory::Read<float>(keys_short.data + 0x00, 0x04) - 2.5f) < 1e-4f &&
                  std::fabs(FakeUe54Memory::Read<float>(keys_short.data + 0x10, 0x04) - 5.0f) < 1e-4f &&
                  std::fabs(lut_long.data[0] - 2.0f) < 1e-4f,
              "niagara_ov_curve_scale_multiplies_shader_lut_and_keys_once_isolated");
    }
    Check(ctx.sys_post_load_calls == 2 && ctx.sys_post_load_saw_fl_zero == 2 && ctx.mesh_r_post_load_calls == 1,
          "niagara_ov_scheme1_cleared_bfullyloaded_and_invoked_postload");
    if (ctx.cloned_systems.size() < 2u || ctx.created_mids.size() < 2u) {
        std::printf("  [DIAG] create_pkg=%d load_pkg=%d cloned=%zu mids=%zu spawn_obj=%d sys_pl=%d mr_pl=%d\n",
                    ctx.create_pkg_calls, ctx.load_pkg_calls, ctx.cloned_systems.size(),
                    ctx.created_mids.size(), ctx.spawn_obj_calls, ctx.sys_post_load_calls, ctx.mesh_r_post_load_calls);
        for (void* p : ctx.alloc_ptrs) std::free(p);
        g_niagara_ov_ctx = nullptr;
        return;
    }

    // Verify original official NS_FallingLeaves is 100% UNTOUCHED!
    double orig_si_after[2]{};
    std::memcpy(orig_si_after, static_cast<const uint8_t*>(orig_sr) + 0x50, sizeof(orig_si_after));
    Check(FakeUe54Memory::Read<void*>(orig_sys, 0x40) == ctx.orig_effect_type &&
              FakeUe54Memory::Read<int32_t>(orig_sys, 0x48) == 4 &&
              FakeUe54Memory::Read<void*>(orig_sr, 0x48) == ctx.orig_mat &&
              std::fabs(orig_si_after[0] - 3.0) < 1e-4,
          "niagara_ov_scheme1_original_asset_completely_untouched");

    // Verify Attachment 0 (AttachSkirtPetalsShort — 3D Mesh Upgrade)
    void* cs_short = ctx.cloned_systems[0];
    void* cs_long = ctx.cloned_systems[1];
    Check(FakeUe54Memory::Read<void*>(cs_short, 0x40) == nullptr &&
              FakeUe54Memory::Read<int32_t>(cs_short, 0x48) == 0,
          "niagara_ov_short_cleared_effect_type_and_pool_prime");
    const auto eh_short = FakeUe54Memory::Read<UeTArray<uint8_t>>(cs_short, 0x80);
    void* em_short = FakeUe54Memory::Read<void*>(eh_short.data, 0x00);
    const auto vd_short = FakeUe54Memory::Read<UeTArray<uint8_t>>(em_short, 0x40);
    const auto rp_short = FakeUe54Memory::Read<UeTArray<void*>>(vd_short.data, 0x20);
    Check(rp_short.num == 2, "niagara_ov_short_kept_sprite_renderer_and_appended_mesh_renderer");
    void* sr_short = rp_short.data[0];
    void* mr_short = rp_short.data[1];
    double sr_short_si[2]{};
    std::memcpy(sr_short_si, static_cast<const uint8_t*>(sr_short) + 0x50, sizeof(sr_short_si));
    Check(FakeUe54Memory::Read<uint8_t>(sr_short, 0x40) == 0u &&
              std::fabs(sr_short_si[0] - 2.0) < 1e-4 && std::fabs(sr_short_si[1] - 2.0) < 1e-4,
          "niagara_ov_short_sprite_disabled_and_subimage_synced");
    const auto meshes_arr = FakeUe54Memory::Read<UeTArray<uint8_t>>(mr_short, 0x60);
    Check(meshes_arr.num == 3 &&
              FakeUe54Memory::Read<void*>(meshes_arr.data + 0x00, 0x00) == sm_petal &&
              FakeUe54Memory::Read<void*>(meshes_arr.data + 0x30, 0x00) == sm_petal &&
              FakeUe54Memory::Read<void*>(meshes_arr.data + 0x60, 0x00) == sm_petal &&
              std::fabs(FakeUe54Memory::Read<float>(meshes_arr.data + 0x60, 0x08) - 1.0f) < 1e-4f &&
              std::fabs(FakeUe54Memory::Read<double>(meshes_arr.data + 0x00, 0x10) - 0.72) < 1e-3 &&
              std::fabs(FakeUe54Memory::Read<double>(meshes_arr.data + 0x30, 0x10) - 0.90) < 1e-3 &&
              std::fabs(FakeUe54Memory::Read<double>(meshes_arr.data + 0x60, 0x10) - 1.08) < 1e-3,
          "niagara_ov_short_mesh_renderer_3_scales_and_cloned_defaults");
    const auto om_arr = FakeUe54Memory::Read<UeTArray<uint8_t>>(mr_short, 0x80);
    const uint8_t mr_bits = FakeUe54Memory::Read<uint8_t>(mr_short, 0x74);
    double mr_si[2]{};
    std::memcpy(mr_si, static_cast<const uint8_t*>(mr_short) + 0x90, sizeof(mr_si));
    Check(om_arr.num == 1 && FakeUe54Memory::Read<void*>(om_arr.data, 0x00) == ctx.created_mids[0] &&
              FakeUe54Memory::Read<int32_t>(om_arr.data, 0x10) == -1 &&
              (mr_bits & 0x01u) == 0x01u && (mr_bits & 0x02u) == 0u &&
              std::fabs(mr_si[0] - 2.0) < 1e-4 &&
              std::memcmp(static_cast<const uint8_t*>(mr_short) + 0x48, ctx.emitter_ver_guid, 16u) == 0,
          "niagara_ov_short_override_mat_subimage_cast_shadows_and_outer_ver_guid");

    // Verify Attachment 1 (AttachSkirtPetalsLong — Sprite Override) + MID textures/scalars/colors!
    const auto eh_long = FakeUe54Memory::Read<UeTArray<uint8_t>>(cs_long, 0x80);
    void* em_long = FakeUe54Memory::Read<void*>(eh_long.data, 0x00);
    const auto vd_long = FakeUe54Memory::Read<UeTArray<uint8_t>>(em_long, 0x40);
    const auto rp_long = FakeUe54Memory::Read<UeTArray<void*>>(vd_long.data, 0x20);
    void* sr_long = rp_long.data[0];
    double sr_long_si[2]{};
    std::memcpy(sr_long_si, static_cast<const uint8_t*>(sr_long) + 0x50, sizeof(sr_long_si));
    Check(rp_long.num == 1 && FakeUe54Memory::Read<void*>(sr_long, 0x48) == ctx.created_mids[1] &&
              std::fabs(sr_long_si[0] - 2.0) < 1e-4,
          "niagara_ov_long_sprite_mid_and_subimage_applied");
    Check(ctx.mid_textures[ctx.created_mids[0]]["BaseColor"] == tex_d &&
              ctx.mid_textures[ctx.created_mids[0]]["Mask"] == tex_m &&
              std::fabs(ctx.mid_scalars[ctx.created_mids[0]]["Emissive"] - 1.6f) < 1e-4f &&
              std::fabs(ctx.mid_colors[ctx.created_mids[0]]["Tint"][1] - 0.2f) < 1e-4f &&
              std::fabs(ctx.mid_scalars[ctx.created_mids[1]]["Emissive"] - 0.8f) < 1e-4f,
          "niagara_ov_mid_textures_and_initial_dynamic_scalars_colors_applied");

    // Live slider update propagates immediately to MID scalars via SetNiagaraMidScalarParam!
    std::vector<RuntimeCommand> slider_cmds;
    Check(store.SetParameterValue("RosyPetalTest", glow_idx, 1.5, EventSource::Panel, env, slider_cmds),
          "niagara_ov_set_slider_param_ok");
    rt.ApplyCommands(slider_cmds, store, env);
    Check(std::fabs(ctx.mid_scalars[ctx.created_mids[0]]["Emissive"] - 3.0f) < 1e-4f &&
              std::fabs(ctx.mid_scalars[ctx.created_mids[1]]["Emissive"] - 1.5f) < 1e-4f,
          "niagara_ov_live_slider_updates_mid_scalars");

    // Cache hit: binding a 2nd Rosy component MUST reuse cached cloned systems (0 extra LoadPackage calls!)
    const UeComponentHandle hc2 = reinterpret_cast<UeComponentHandle>(hero_comp2);
    bridge.RegisterTrackedComponent(hc2);
    rt.OnComponentMeshBound(hc2, "/Game/Hero/SK_Rosy_Body", "SK_Rosy_Body",
                            EntitySource::World, false, false, store, env);
    Check(ctx.load_pkg_calls == 2 && ctx.create_mid_calls == 2,
          "niagara_ov_cache_hit_skips_duplicate_load_package");

    // RootSet pinning + Diagnostics + F10 reload cleanup
    auto is_root_pinned = [&](void* o) -> bool {
        const int32_t idx = FakeUe54Memory::Read<int32_t>(o, prof.uobj_internal_index);
        const uint8_t* item = static_cast<const uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
        return (FakeUe54Memory::Read<uint32_t>(item, prof.fuobject_item_flags) & Ue54OffsetsProfile::kInternalRootSetFlag) != 0u;
    };
    Check(is_root_pinned(cs_short) && is_root_pinned(ctx.created_mids[0]) && is_root_pinned(ctx.cloned_pkgs[0]),
          "niagara_ov_cloned_pkg_sys_mid_rootset_pinned");
    const std::string diag = bridge.BuildUpdateResilienceDiagnostics();
    Check(diag.find("NiagaraTemplate: cached=2 bound_mids=4 post_load=vt[25] create_pkg=1 load_pkg=1 realloc=1") != std::string::npos,
          "niagara_ov_diagnostics_reports_symbols_and_cache");

    rt.DestroyAllNiagaraAttachments();
    bridge.ClearNiagaraTemplateCache(true);
    Check(!is_root_pinned(cs_short) && !is_root_pinned(ctx.created_mids[0]) && !is_root_pinned(ctx.cloned_pkgs[0]) &&
              ctx.destroy_comp_calls == 4,
          "niagara_ov_f10_reload_destroys_components_and_unpins_rootset");

    // 2b) Crash-proof rollback guard: if PostLoad fails to flip bFullyLoaded back to 1 (uncached MeshRenderer!),
    //     bridge MUST roll back MeshRenderer cleanly and re-enable SpriteRenderer with CreatedMID!
    {
        auto noop_post_load = +[](void*) {};
        void* prev_pl = ctx.vtable_ns[prof.vtable_post_load];
        ctx.vtable_ns[prof.vtable_post_load] = reinterpret_cast<void*>(noop_post_load);
        const size_t before_cs = ctx.cloned_systems.size();
        const UeComponentHandle nc_rb = bridge.SpawnAndAttachNiagaraEx(hc1, "RosyPetalTest", a_short);
        Check(nc_rb != 0 && ctx.cloned_systems.size() == before_cs + 1u,
              "niagara_ov_rollback_guard_spawns_safely");
        if (ctx.cloned_systems.size() > before_cs) {
            void* cs_rb = ctx.cloned_systems.back();
            const auto eh_rb = FakeUe54Memory::Read<UeTArray<uint8_t>>(cs_rb, 0x80);
            void* em_rb = FakeUe54Memory::Read<void*>(eh_rb.data, 0x00);
            const auto vd_rb = FakeUe54Memory::Read<UeTArray<uint8_t>>(em_rb, 0x40);
            const auto rp_rb = FakeUe54Memory::Read<UeTArray<void*>>(vd_rb.data, 0x20);
            void* sr_rb = rp_rb.data[0];
            Check(rp_rb.num == 1 && FakeUe54Memory::Read<uint8_t>(sr_rb, 0x40) == 1u &&
                      FakeUe54Memory::Read<void*>(sr_rb, 0x48) == ctx.created_mids.back(),
                  "niagara_ov_rollback_guard_pops_uncached_mesh_and_restores_sprite_with_mid");
        }
        bridge.ClearNiagaraTemplateCache(true);
        ctx.vtable_ns[prof.vtable_post_load] = prev_pl;
    }

    // 3) Scheme 2 Automatic Fallback (no CreatePackage / LoadPackage): binds MaterialUserParamBinding + SetVariableMaterial!
    Ue54SymbolTable syms_s2 = syms;
    syms_s2.create_package = nullptr;
    syms_s2.load_package = nullptr;
    SpfUe54LiveBridge bridge_s2;
    bridge_s2.Configure(prof, syms_s2);
    bridge_s2.CacheMaterialLibrary(cdo_kml);
    ctx.refl = &bridge_s2.Reflection();
    ctx.set_var_mat_calls = 0;
    const UeComponentHandle nc_s2 = bridge_s2.SpawnAndAttachNiagaraEx(hc1, "RosyPetalTest", a_long);
    const UeFName bound_fn = FakeUe54Memory::Read<UeFName>(orig_sr, 0x60);
    Check(nc_s2 != 0 && ctx.set_var_mat_calls == 1 &&
              EqualsIgnoreCase(ctx.last_set_var_mat_name, "User.SpfMat0") &&
              ctx.last_set_var_mat_ptr == ctx.created_mids.back() &&
              EqualsIgnoreCase(bridge_s2.Reflection().ResolveFName(bound_fn), "User.SpfMat0"),
          "niagara_ov_scheme2_fallback_binds_user_param_and_pushes_mid");
    bridge_s2.ClearNiagaraTemplateCache(true);

    for (void* p : ctx.alloc_ptrs) std::free(p);
    g_niagara_ov_ctx = nullptr;
}

void TestNiagaraGroundTraceSchemeB() {
    const std::string ini_text = R"(
[Mod]
id=RosyGroundTrace
name=Rosy Ground Trace Test

[Target]
mesh_names=SK_Rosy_Body

[ParameterShow]
variable=$show
type=bool
default=0

[ParameterUlt]
variable=$ult
type=bool
default=0

[AttachSkirtPetals]
niagara=/Game/SPF/Rosy/VFX/NS_Rosy_SkirtPetals.NS_Rosy_SkirtPetals
mount_bone=root
offset=0,0,0
visible=$show > 0.5
niagara.ground_trace=true
niagara.ground_trace_offset=0.0, ($ult > 0.5) ? -56.0 : -25.0, ($ult > 0.5) ? 35.0 : 65.0
niagara.ground_trace_dist=500.0
niagara.ground_trace_interval=0.05
)";

    IniDocument doc;
    Check(ParseIniText(ini_text, "rosy_gt.ini", doc), "gt_parse_ini");
    ModProgram prog;
    Check(CompileModProgramFromIni(doc, "RosyGroundTrace", prog) && prog.attachments.size() == 1u,
          "gt_compile_program");
    const auto& at = prog.attachments[0];
    Check(at.niagara_ground_trace.enabled && at.niagara_ground_trace.has_offset_expr &&
              std::fabs(at.niagara_ground_trace.max_dist - 500.0f) < 1e-3f &&
              std::fabs(at.niagara_ground_trace.interval - 0.05f) < 1e-4f &&
              at.niagara_scalars.empty(),
          "gt_decl_fields_parsed_not_as_scalar_params");

    const int show_idx = prog.FindVar("$show");
    const int ult_idx = prog.FindVar("$ult");
    Check(show_idx >= 0 && ult_idx >= 0 &&
              (prog.var_to_dirty_domains[static_cast<size_t>(ult_idx)] & kDomAttachments) != 0u,
          "gt_offset_expr_wired_into_attachments_dag");

    struct MockGtBackend : IUeEngineBackend {
        int spawn_calls = 0;
        int trace_calls = 0;
        int set_scalar_calls = 0;
        int set_vec_calls = 0;
        int vis_true_calls = 0;
        int vis_false_calls = 0;
        int destroy_calls = 0;
        bool trace_before_first_vis_true = false;
        std::array<float, 3> last_trace_offset{0.0f, 0.0f, 0.0f};
        float last_trace_dist = 0.0f;
        NiagaraGroundTraceResult next_result{true, true, -12.5f, {0.0f, 0.0f, 1.0f}};
        std::unordered_map<std::string, float> pushed_scalars;
        std::unordered_map<std::string, std::array<float, 3>> pushed_vecs;

        bool IsComponentAlive(UeComponentHandle) const override { return true; }
        void SetMaterialSectionVisible(UeComponentHandle, int, int, bool) override {}
        void SetMorphTargetWeight(UeComponentHandle, const std::string&, float) override {}
        void SetMaterialScalarParam(UeComponentHandle, int, const std::string&, float) override {}
        UeComponentHandle SpawnAndAttachMesh(UeComponentHandle, const std::string&, const std::string&, bool,
                                             const std::array<float, 9>&, const std::string&, const std::string&) override { return 0; }
        void SetAttachmentVisible(UeComponentHandle, bool) override {}
        void DestroyAttachment(UeComponentHandle) override {}
        void PlayAnimationAsset(UeComponentHandle, const std::string&, AnimPlayMode, bool, float) override {}
        void StopAnimationAsset(UeComponentHandle, const std::string&) override {}
        UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle, const std::string&) override { return 0; }
        void DestroySecondaryAnimInstance(UeComponentHandle, UeAnimInstanceHandle) override {}
        void ResetSecondaryDynamics(UeAnimInstanceHandle) override {}

        UeComponentHandle SpawnAndAttachNiagaraEx(UeComponentHandle, const std::string&, const AttachmentDecl&) override {
            ++spawn_calls;
            return static_cast<UeComponentHandle>(0x9000u + static_cast<uintptr_t>(spawn_calls));
        }
        void SetNiagaraVisible(UeComponentHandle, bool visible) override {
            if (visible) {
                if (vis_true_calls == 0 && trace_calls > 0) trace_before_first_vis_true = true;
                ++vis_true_calls;
            } else {
                ++vis_false_calls;
            }
        }
        void SetNiagaraScalarParam(UeComponentHandle, const std::string& p, float v) override {
            ++set_scalar_calls;
            pushed_scalars[p] = v;
        }
        void SetNiagaraVectorParam(UeComponentHandle, const std::string& p, float x, float y, float z) override {
            ++set_vec_calls;
            pushed_vecs[p] = {x, y, z};
        }
        void DestroyNiagara(UeComponentHandle) override { ++destroy_calls; }
        bool TraceNiagaraGround(UeComponentHandle, UeComponentHandle,
                                const std::array<float, 3>& local_offset, float max_dist,
                                NiagaraGroundTraceResult& out_result) override {
            ++trace_calls;
            last_trace_offset = local_offset;
            last_trace_dist = max_dist;
            out_result = next_result;
            return true;
        }
    } backend;

    SpfStateStore store;
    store.PublishGeneration({prog});
    SpfUeRuntime rt;
    rt.SetBackend(&backend);
    ExprEvalContext env;
    const UeComponentHandle comp = 0x5001u;

    // 1) Lazy-spawn while hidden: 0 spawns, 0 traces, HasActiveNiagaraGroundTraces() == false
    rt.OnComponentMeshBound(comp, "/Game/Hero/SK_Rosy_Body", "SK_Rosy_Body",
                            EntitySource::World, false, false, store, env);
    rt.StepNiagaraGroundTraces(0.1);
    Check(backend.spawn_calls == 0 && backend.trace_calls == 0 && !rt.HasActiveNiagaraGroundTraces(),
          "gt_lazy_spawn_zero_traces_while_hidden");

    // 2) Turn visible: spawns, traces immediately BEFORE SetNiagaraVisible(true), pushes all 3 User params!
    std::vector<RuntimeCommand> cmds;
    store.SetParameterValue("RosyGroundTrace", show_idx, 1.0, EventSource::Panel, env, cmds);
    rt.ApplyCommands(cmds, store, env);
    Check(backend.spawn_calls == 1 && backend.trace_calls == 1 && backend.trace_before_first_vis_true &&
              rt.HasActiveNiagaraGroundTraces() &&
              std::fabs(backend.last_trace_offset[1] - (-25.0f)) < 1e-3f &&
              std::fabs(backend.last_trace_offset[2] - 65.0f) < 1e-3f &&
              std::fabs(backend.pushed_scalars["User.SpfHasGround"] - 1.0f) < 1e-4f &&
              std::fabs(backend.pushed_scalars["User.SpfGroundOffsetZ"] - (-12.5f)) < 1e-4f &&
              std::fabs(backend.pushed_vecs["User.SpfGroundNormal"][2] - 1.0f) < 1e-4f,
          "gt_initial_trace_runs_before_activate_and_pushes_params");

    // 3) Interval gating (0.02s < 0.05s => 0 traces) & 0.25cm deadband dedup when standing still!
    const int sc_before = backend.set_scalar_calls;
    const int vc_before = backend.set_vec_calls;
    rt.StepNiagaraGroundTraces(0.02);
    Check(backend.trace_calls == 1, "gt_interval_skips_early_tick");
    backend.next_result.ground_offset_z = -12.6f; // delta 0.10cm <= 0.25cm deadband
    rt.StepNiagaraGroundTraces(0.035);
    Check(backend.trace_calls == 2 && backend.set_scalar_calls == sc_before && backend.set_vec_calls == vc_before,
          "gt_deadband_dedup_skips_redundant_pushes");

    // 4) Step onto stairs/slope -> pushes new OffsetZ + Normal
    backend.next_result = {true, true, -18.0f, {0.1f, 0.0f, 0.994987f}};
    rt.StepNiagaraGroundTraces(0.05);
    Check(backend.trace_calls == 3 &&
              std::fabs(backend.pushed_scalars["User.SpfGroundOffsetZ"] - (-18.0f)) < 1e-4f &&
              std::fabs(backend.pushed_vecs["User.SpfGroundNormal"][0] - 0.1f) < 1e-4f,
          "gt_slope_update_pushes_offset_and_normal");

    // 5) Balcony / cliff edge (no ground hit) -> pushes User.SpfHasGround = 0.0!
    backend.next_result = {true, false, 0.0f, {0.0f, 0.0f, 1.0f}};
    rt.StepNiagaraGroundTraces(0.05);
    Check(backend.trace_calls == 4 && std::fabs(backend.pushed_scalars["User.SpfHasGround"] - 0.0f) < 1e-4f,
          "gt_cliff_miss_sets_has_ground_zero");

    // 6) Dynamic offset switch ($ult=1: short skirt -> long skirt) immediately updates offset & re-traces!
    cmds.clear();
    backend.next_result = {true, true, -2.0f, {0.0f, 0.0f, 1.0f}};
    store.SetParameterValue("RosyGroundTrace", ult_idx, 1.0, EventSource::Panel, env, cmds);
    rt.ApplyCommands(cmds, store, env);
    Check(backend.trace_calls == 5 &&
              std::fabs(backend.last_trace_offset[1] - (-56.0f)) < 1e-3f &&
              std::fabs(backend.last_trace_offset[2] - 35.0f) < 1e-3f &&
              std::fabs(backend.pushed_scalars["User.SpfHasGround"] - 1.0f) < 1e-4f,
          "gt_ult_switch_updates_dynamic_offset_and_retraces");

    // 7) Hide attachment -> HasActiveNiagaraGroundTraces() == false, 0 traces
    cmds.clear();
    store.SetParameterValue("RosyGroundTrace", show_idx, 0.0, EventSource::Panel, env, cmds);
    rt.ApplyCommands(cmds, store, env);
    rt.StepNiagaraGroundTraces(0.2);
    Check(!rt.HasActiveNiagaraGroundTraces() && backend.trace_calls == 5,
          "gt_hidden_attachment_disables_ground_trace_tick");
}

void TestBatch1ArchitectureFixes() {
    const std::string char_ini = R"(
[Mod]
id=HeroModA
name=Hero Mod A

[Target]
mesh_names=SK_Hero_A

[ParameterGlow]
variable=$glow
type=float
default=1.0
min=0.0
max=2.0

[MaterialOverrideSlot1]
slot=1
scalar.Tint=$glow

[AttachPetals]
niagara=/Game/FX/NS_Petals.NS_Petals
mount_bone=root
visible=1
niagara.ground_trace=true

[PhysicsLayerMain]
ppabp=/Game/Phys/ABP_HeroA_PP.ABP_HeroA_PP_C
when=1
)";
    const std::string global_mat_ini = R"(
[Mod]
id=GlobalMatMod
name=Global Mat Mod
kind=logic

[ParameterOn]
variable=$on
type=bool
default=1

[MaterialOverrideGlobalSlot1]
scope=global
slot=1
when=$on > 0.5
scalar.Roughness=0.25
)";
    const std::string hero_b_ini = R"(
[Mod]
id=HeroModB
name=Hero Mod B

[Target]
mesh_names=SK_Hero_B

[SectionDummy]
section=0
visible=1
)";

    IniDocument d1, d2, d3;
    ModProgram p1, p2, p3;
    Check(ParseIniText(char_ini, "a.ini", d1) && CompileModProgramFromIni(d1, "HeroModA", p1) &&
              ParseIniText(global_mat_ini, "g.ini", d2) && CompileModProgramFromIni(d2, "GlobalMatMod", p2) &&
              ParseIniText(hero_b_ini, "b.ini", d3) && CompileModProgramFromIni(d3, "HeroModB", p3),
          "b1_compile_fixtures");

    struct MockBatch1Backend : IUeEngineBackend {
        std::unordered_map<int, std::unordered_map<std::string, float>> live_mat_scalars;
        int restore_slot_calls = 0;
        std::vector<int> restored_slots;
        int niagara_vis_true = 0;
        int niagara_vis_false = 0;
        int destroy_niagara_calls = 0;
        int destroy_ppabp_calls = 0;
        int antifade_invalidate_calls = 0;
        int mpc_scalar_calls = 0;
        UeComponentHandle next_child = 0x7000u;

        bool IsComponentAlive(UeComponentHandle) const override { return true; }
        void SetMaterialSectionVisible(UeComponentHandle, int, int, bool) override {}
        void SetMorphTargetWeight(UeComponentHandle, const std::string&, float) override {}
        void SetMaterialScalarParam(UeComponentHandle, int slot, const std::string& p, float v) override {
            live_mat_scalars[slot][p] = v;
        }
        bool RestoreMaterialSlot(UeComponentHandle, int slot) override {
            ++restore_slot_calls;
            restored_slots.push_back(slot);
            live_mat_scalars.erase(slot);
            return true;
        }
        UeComponentHandle SpawnAndAttachMesh(UeComponentHandle, const std::string&, const std::string&, bool,
                                             const std::array<float, 9>&, const std::string&, const std::string&) override { return 0; }
        void SetAttachmentVisible(UeComponentHandle, bool) override {}
        void DestroyAttachment(UeComponentHandle) override {}
        UeComponentHandle SpawnAndAttachNiagaraEx(UeComponentHandle, const std::string&, const AttachmentDecl&) override {
            return ++next_child;
        }
        void SetNiagaraVisible(UeComponentHandle, bool v) override {
            if (v) ++niagara_vis_true;
            else ++niagara_vis_false;
        }
        void DestroyNiagara(UeComponentHandle) override { ++destroy_niagara_calls; }
        void PlayAnimationAsset(UeComponentHandle, const std::string&, AnimPlayMode, bool, float) override {}
        void StopAnimationAsset(UeComponentHandle, const std::string&) override {}
        UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle, const std::string&) override { return 0xAA01u; }
        void DestroySecondaryAnimInstance(UeComponentHandle, UeAnimInstanceHandle) override { ++destroy_ppabp_calls; }
        void ResetSecondaryDynamics(UeAnimInstanceHandle) override {}
        void InvalidateAntiFadeMpcCache() override { ++antifade_invalidate_calls; }
        bool SetMpcScalarParam(const std::string&, const std::string&, float) override {
            ++mpc_scalar_calls;
            return true;
        }
    } backend;

    SpfStateStore store;
    store.PublishGeneration({p1, p2, p3});
    SpfUeRuntime rt;
    rt.SetBackend(&backend);
    ExprEvalContext env;
    const UeComponentHandle comp = 0x6001u;

    // 1) Bind HeroModA + GlobalMatMod on slot 1 -> toggle GlobalMatMod OFF -> ONLY CharacterMod Tint survives!
    rt.OnComponentMeshBound(comp, "/Game/Hero/SK_Hero_A", "SK_Hero_A",
                            EntitySource::World, false, false, store, env);
    Check(backend.live_mat_scalars[1].count("Tint") == 1u &&
              backend.live_mat_scalars[1].count("Roughness") == 1u,
          "b1_both_char_and_global_mat_applied_on_slot1");

    const int on_idx = p2.FindVar("$on");
    std::vector<RuntimeCommand> cmds;
    store.SetParameterValue("GlobalMatMod", on_idx, 0.0, EventSource::Panel, env, cmds);
    rt.ApplyCommands(cmds, store, env);
    Check(backend.live_mat_scalars[1].count("Tint") == 1u &&
              backend.live_mat_scalars[1].count("Roughness") == 0u,
          "b1_global_mat_toggle_off_does_not_stick_in_char_mod_cache");

    // 2) F11 Global Pause: restores CharacterMod slot 1, hides Niagara & resets rec.visible=false;
    //    F11 Unpause: MUST re-show Niagara attachment (niagara_vis_true increments!)
    const int vis_true_before_pause = backend.niagara_vis_true;
    store.SetGlobalPaused(true);
    rt.ResyncAllComponents(store, env);
    Check(backend.live_mat_scalars.empty() && backend.niagara_vis_false >= 1 &&
              !rt.HasActiveNiagaraGroundTraces(),
          "b1_f11_pause_restores_char_materials_and_hides_niagara");

    store.SetGlobalPaused(false);
    rt.ResyncAllComponents(store, env);
    Check(backend.niagara_vis_true == vis_true_before_pause + 1 &&
              backend.live_mat_scalars[1].count("Tint") == 1u &&
              rt.HasActiveNiagaraGroundTraces(),
          "b1_f11_unpause_reshows_niagara_and_restores_ground_trace");

    // Mount primary author PPABP via VerifyAndHealLatePhysics so pooled swap cleanup can be verified too
    rt.VerifyAndHealLatePhysics(store, env);

    // 3) Pooled mesh swap (HeroModA -> HeroModB on same comp inside lifecycle hook):
    //    Old Niagara attachment & PPABP are deferred and cleanly destroyed/restored on DrainDeferredLifecycleCleanups()!
    rt.OnComponentMeshBound(comp, "/Game/Hero/SK_Hero_B", "SK_Hero_B",
                            EntitySource::World, false, false, store, env);
    Check(rt.HasDeferredLifecycleCleanups() && backend.destroy_niagara_calls == 0 && backend.destroy_ppabp_calls == 0,
          "b1_pooled_swap_defers_attachment_and_ppabp_cleanup");
    rt.DrainDeferredLifecycleCleanups();
    Check(!rt.HasDeferredLifecycleCleanups() && backend.destroy_niagara_calls == 1 && backend.destroy_ppabp_calls == 1,
          "b1_drain_deferred_cleanups_destroys_old_niagara_and_restores_ppabp");

    // 4) Anti-Dither forced reassert invalidates MPC cache before rewriting MPC scalars
    rt.ApplyCameraAntiFade(true, false);
    const int inv_before = backend.antifade_invalidate_calls;
    rt.ApplyCameraAntiFade(true, true);
    Check(backend.antifade_invalidate_calls == inv_before + 1,
          "b1_antifade_force_reassert_invalidates_mpc_cache");

    // 5) Overlay-focused global hotkeys (F10 / F11) work when focused_==false if allow_unfocused_global==true,
    //    while mod gameplay hotkeys stay blocked!
    SpfInputRouter router;
    router.SetWindowFocused(false);
    router.SetPanelOpen(true);
    const auto r_blocked = router.OnKeyEvent(0x79, true, 0, store, env, nullptr, nullptr, false);
    router.OnKeyEvent(0x79, false, 0, store, env, nullptr, nullptr, false);
    const auto r_overlay_f10 = router.OnKeyEvent(0x79, true, 0, store, env, nullptr, nullptr, true);
    router.OnKeyEvent(0x79, false, 0, store, env, nullptr, nullptr, true);
    const auto r_overlay_f11 = router.OnKeyEvent(0x7A, true, 0, store, env, nullptr, nullptr, true);
    Check(!r_blocked.reload_controls_requested &&
              r_overlay_f10.reload_controls_requested &&
              r_overlay_f11.toggle_global_pause_requested,
          "b1_overlay_forwarded_f10_f11_pass_when_game_unfocused");

    // 6) Semicolon (VK_OEM_1 / 0xBA) hotkey formats as "Semicolon" (not raw ';') and survives INI save/reload!
    {
        const KeyBindingSpec semi_spec = ParseKeyBinding(";");
        Check(semi_spec.vk == 0xBAu &&
                  semi_spec.display_name == "Semicolon",
              "v1_semicolon_formats_without_comment_char");
        GlobalConfig semi_cfg = GlobalConfig::Defaults();
        semi_cfg.toggle_panel_key = semi_spec;
        const auto tmp_semi = std::filesystem::temp_directory_path() / "spf_test_v1_semi.ini";
        Check(SaveGlobalConfig(tmp_semi.u8string(), semi_cfg), "v1_semicolon_save_ok");
        GlobalConfig semi_reloaded;
        Check(LoadGlobalConfig(tmp_semi.u8string(), semi_reloaded) &&
                  semi_reloaded.toggle_panel_key.vk == 0xBAu &&
                  semi_reloaded.toggle_panel_key.display_name == "Semicolon",
              "v1_semicolon_roundtrip_survives_ini_comment_parser");
        std::error_code ec;
        std::filesystem::remove(tmp_semi, ec);
    }

    // 7) AOB scanner skips PAGE_NOACCESS pages cleanly via VirtualQuery without crashing!
    {
        uint8_t* mem = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, 0x3000u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (mem) {
            // Page 0: readable noise, Page 1: PAGE_NOACCESS encrypted gap, Page 2: target signature!
            std::memset(mem, 0x90, 0x3000u);
            const uint8_t sig[6] = {0x48, 0x8B, 0x05, 0xDE, 0xAD, 0xBE};
            std::memcpy(mem + 0x2040u, sig, sizeof(sig));
            DWORD old_prot = 0;
            VirtualProtect(mem + 0x1000u, 0x1000u, PAGE_NOACCESS, &old_prot);
            AobPatternSpec spec;
            spec.pattern = "48 8B 05 DE AD BE";
            const uintptr_t hit = ScanReadOnlyAobPattern(mem, 0x3000u, spec);
            Check(hit == reinterpret_cast<uintptr_t>(mem + 0x2040u),
                  "v1_aob_scanner_skips_page_noaccess_without_crash");
            VirtualProtect(mem + 0x1000u, 0x1000u, PAGE_READWRITE, &old_prot);
            VirtualFree(mem, 0, MEM_RELEASE);
        }
    }
}

static int g_detour_test_hook_hits = 0;
static int g_detour_test_orig_hits = 0;
using DetourTestFn = int(__fastcall*)(int);
static DetourTestFn g_detour_test_tramp = nullptr;

__declspec(noinline) static int __fastcall DetourTestTargetFn(int x) {
    // Pad with enough instructions for a 14-byte x64 absolute detour prologue.
    volatile int acc = x + 10;
    acc += (x * 2);
    acc += 7;
    ++g_detour_test_orig_hits;
    return acc;
}

static int __fastcall DetourTestHookFn(int x) {
    ++g_detour_test_hook_hits;
    return g_detour_test_tramp ? (g_detour_test_tramp(x) + 1000) : -1;
}

static int g_fw_orig_exec_calls = 0;
static void __fastcall FakeFirewallUFuncExec(void*, void*, void*) {
    ++g_fw_orig_exec_calls;
}

void TestUe4ssGradeStabilityAndPerfHardening() {
    // 1) InvokeWithSeh: catches hardware AVs while allowing C++ exceptions to unwind destructors cleanly!
    {
        uint32_t av_code = 0;
        volatile int sink = 0;
        const bool av_ok = ue54_internal::InvokeWithSeh([&]() {
            volatile int* bad = reinterpret_cast<volatile int*>(0x1000ULL);
            sink = *bad;
        }, &av_code);
        (void)sink;
        Check(!av_ok && av_code == EXCEPTION_ACCESS_VIOLATION,
              "hardening_seh_catches_hardware_av");

        bool dtor_ran = false;
        bool cpp_caught = false;
        struct UnwindProbe {
            bool* flag;
            ~UnwindProbe() { *flag = true; }
        };
        try {
            (void)ue54_internal::InvokeWithSeh([&]() {
                UnwindProbe probe{&dtor_ran};
                throw std::runtime_error("cpp_unwind_check");
            });
        } catch (const std::runtime_error& e) {
            cpp_caught = (std::string(e.what()) == "cpp_unwind_check");
        }
        Check(cpp_caught && dtor_ran,
              "hardening_seh_preserves_cpp_exception_raii_unwind");
    }

    // 2) SafeAtomicPatchU32Raw: CAS patches only requested bits & rejects invalid/unaligned pointers
    {
        alignas(4) uint32_t word = 0x12340005u;
        uint32_t prev = 0;
        const bool ok = ue54_internal::SafeAtomicPatchU32Raw(&word, 0x00000001u, 0x00000020u, &prev);
        Check(ok && prev == 0x12340005u && word == 0x12340024u,
              "hardening_atomic_patch_u32_preserves_neighbor_bits");
        const bool bad_null = ue54_internal::SafeAtomicPatchU32Raw(nullptr, 0u, 1u);
        const bool bad_unaligned = ue54_internal::SafeAtomicPatchU32Raw(
            reinterpret_cast<uint8_t*>(&word) + 1u, 0u, 1u);
        Check(!bad_null && !bad_unaligned,
              "hardening_atomic_patch_u32_rejects_bad_ptrs");
    }

    // 3) X64Detour two-phase UnpatchTarget() -> ReleaseTrampoline()
    {
        g_detour_test_hook_hits = 0;
        g_detour_test_orig_hits = 0;
        g_detour_test_tramp = nullptr;
        X64Detour det;
        void* tramp = nullptr;
        std::string err;
        const bool installed = det.Install(
            reinterpret_cast<void*>(&DetourTestTargetFn),
            reinterpret_cast<void*>(&DetourTestHookFn),
            &tramp,
            &err);
        Check(installed && det.IsInstalled() && tramp != nullptr, "hardening_detour_install_ok");
        if (installed) {
            g_detour_test_tramp = reinterpret_cast<DetourTestFn>(tramp);
            const int r1 = DetourTestTargetFn(5);
            Check(r1 == (5 + 10 + 10 + 7 + 1000) && g_detour_test_hook_hits == 1 && g_detour_test_orig_hits == 1,
                  "hardening_detour_intercepts_and_chains_trampoline");

            // Phase 1: UnpatchTarget restores target prologue while trampoline remains live & executable!
            det.UnpatchTarget();
            const int r2 = DetourTestTargetFn(5);
            const int r_tramp = g_detour_test_tramp(5);
            Check(r2 == 32 && r_tramp == 32 && g_detour_test_hook_hits == 1 && g_detour_test_orig_hits == 3,
                  "hardening_detour_unpatch_target_keeps_trampoline_live_for_drain");

            // Phase 2: ReleaseTrampoline releases executable slab cleanly
            det.ReleaseTrampoline();
            g_detour_test_tramp = nullptr;
            Check(!det.IsInstalled() && det.Trampoline() == nullptr,
                  "hardening_detour_release_trampoline_clean");
        }

        // 3b) Multi-plugin X64Detour coexistence:
        //     - If another plugin (UE4SS/EFF/MinHook) overwrites target bytes AFTER SPF, UnpatchTarget()
        //       MUST return false and preserve the other plugin's bytes!
        //     - If another plugin ALREADY installed a 14-byte `FF 25 00 00 00 00 <abs64>` jump at target,
        //       SPF chains cleanly over it into the downstream plugin!
        {
            uint8_t* stub = static_cast<uint8_t*>(
                VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
            Check(stub != nullptr, "compat_detour_stub_alloc");
            if (stub) {
                // Build a clean 16-byte function: mov eax, ecx; add eax, 42; ret
                uint8_t fn_bytes[] = {
                    0x8B, 0xC1,                   // mov eax, ecx
                    0x83, 0xC0, 0x2A,             // add eax, 42
                    0x90, 0x90, 0x90, 0x90, 0x90, // padding
                    0x90, 0x90, 0x90, 0x90, 0x90,
                    0xC3                          // ret
                };
                std::memcpy(stub, fn_bytes, sizeof(fn_bytes));
                FlushInstructionCache(GetCurrentProcess(), stub, sizeof(fn_bytes));

                X64Detour det_a;
                void* tramp_a = nullptr;
                std::string err_a;
                Check(det_a.Install(stub, reinterpret_cast<void*>(&DetourTestHookFn), &tramp_a, &err_a),
                      "compat_detour_a_installed");
                // Simulate sibling plugin overwriting stub[0..4] after SPF!
                uint8_t fake_sibling[5] = {0xE9, 0x11, 0x22, 0x33, 0x44};
                std::memcpy(stub, fake_sibling, sizeof(fake_sibling));
                const bool unpatched = det_a.UnpatchTarget();
                Check(!unpatched && std::memcmp(stub, fake_sibling, sizeof(fake_sibling)) == 0,
                      "compat_detour_unpatch_preserves_downstream_plugin_bytes");
                det_a.ReleaseTrampoline(); // Safe here since stub is synthetic test memory we own

                // Now place a 14-byte absolute jump `FF 25 00 00 00 00 <DetourTestTargetFn>` at stub+256
                // simulating a pre-existing PolyHook/MinHook plugin, and chain SPF on top!
                uint8_t* pre_hooked = stub + 256;
                pre_hooked[0] = 0xFF;
                pre_hooked[1] = 0x25;
                std::memset(pre_hooked + 2, 0, 4);
                const uint64_t tgt_addr = reinterpret_cast<uint64_t>(&DetourTestTargetFn);
                std::memcpy(pre_hooked + 6, &tgt_addr, 8);
                FlushInstructionCache(GetCurrentProcess(), pre_hooked, 16);

                g_detour_test_hook_hits = 0;
                g_detour_test_orig_hits = 0;
                g_detour_test_tramp = nullptr;
                X64Detour det_b;
                void* tramp_b = nullptr;
                std::string err_b;
                const bool chained_ok = det_b.Install(
                    pre_hooked, reinterpret_cast<void*>(&DetourTestHookFn), &tramp_b, &err_b);
                Check(chained_ok && tramp_b != nullptr, "compat_detour_chains_over_14b_abs_jmp");
                if (chained_ok) {
                    g_detour_test_tramp = reinterpret_cast<DetourTestFn>(tramp_b);
                    const auto call_pre = reinterpret_cast<DetourTestFn>(pre_hooked);
                    const int rc = call_pre(5);
                    Check(rc == (5 + 10 + 10 + 7 + 1000) && g_detour_test_hook_hits == 1 && g_detour_test_orig_hits == 1,
                          "compat_detour_14b_chain_executes_both_hooks");
                    det_b.Uninstall();
                    g_detour_test_tramp = nullptr;
                }
                VirtualFree(stub, 0, MEM_RELEASE);
            }
        }
    }

    // 4) Hook C++ exception firewall + Non-GameThread bypass + nanosecond telemetry
    {
        FakeUe54Memory mem;
        Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        void* gobj_array = mem.AllocBlob(0x40);
        void* chunks[1]{};
        void* chunk0 = mem.AllocBlob(static_cast<size_t>(prof.fuobject_item_size) * 32u);
        chunks[0] = chunk0;
        FakeUe54Memory::Put<void*>(gobj_array, 0x00, chunks);
        FakeUe54Memory::Put<int32_t>(gobj_array, 0x10, 32);
        int32_t num_objs = 0;
        auto reg_obj = [&](void* obj) {
            uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(num_objs) * prof.fuobject_item_size;
            FakeUe54Memory::Put<void*>(item, 0x00, obj);
            FakeUe54Memory::Put<int32_t>(item, 0x08, 0);
            FakeUe54Memory::Put<int32_t>(item, 0x10, 100 + num_objs);
            FakeUe54Memory::Put<int32_t>(obj, prof.uobj_internal_index, num_objs);
            ++num_objs;
            FakeUe54Memory::Put<int32_t>(gobj_array, 0x14, num_objs);
        };

        void* cls_class = mem.MakeObject(prof, nullptr, nullptr, "Class", 0x100);
        FakeUe54Memory::Put<void*>(cls_class, prof.uobj_class, cls_class);
        void* cls_pc = mem.MakeObject(prof, cls_class, nullptr, "PlayerController", 0x120);
        void* fn_restart = mem.MakeFunction(prof, cls_pc, "ClientRestart", nullptr, 0, nullptr);
        FakeUe54Memory::Put<UeNativeFuncPtr>(fn_restart, prof.ufunc_native_ptr, &FakeFirewallUFuncExec);
        FakeUe54Memory::Put<void*>(cls_pc, prof.ustruct_children, fn_restart);
        void* cdo_pc = mem.MakeObject(prof, cls_pc, nullptr, "Default__PlayerController", 0x100);
        FakeUe54Memory::Put<uint32_t>(cdo_pc, prof.uobj_flags, 0x10u);
        void* live_pc = mem.MakeObject(prof, cls_pc, nullptr, "PlayerController_0", 0x100);
        for (void* o : {cls_class, cls_pc, fn_restart, cdo_pc, live_pc}) reg_obj(o);

        SpfUe54LiveBridge bridge;
        Ue54SymbolTable syms{};
        syms.gnames = &mem.name_pool;
        syms.gobjects = gobj_array;
        syms.process_event = reinterpret_cast<UeProcessEventFn>(static_cast<uintptr_t>(0x12340000ULL));
        bridge.Configure(prof, syms);
        SpfUe54ClassVTableHooker hooker;
        Ue54DiscoveredCdos cdos{};
        cdos.player_controller_cdo = cdo_pc;
        SpfStateStore store;
        SpfUeRuntime rt;
        SpfUiOrchestrator orch;
        GlobalConfig cfg = GlobalConfig::Defaults();
        std::recursive_mutex rt_mu;
        LiveBridgeContext lctx{store, rt, orch, cfg, &rt_mu};
        int cb_hits = 0;
        hooker.SetContextChangeCallback([&](bool) {
            ++cb_hits;
            throw std::runtime_error("simulated_callback_failure");
        });
        hooker.InstallHooksForDiscoveredCdos(cdos, &bridge, &lctx);

        UeNativeFuncPtr hooked_exec = nullptr;
        std::memcpy(&hooked_exec, static_cast<const uint8_t*>(fn_restart) + prof.ufunc_native_ptr, sizeof(hooked_exec));
        Check(hooked_exec != nullptr && hooked_exec != &FakeFirewallUFuncExec,
              "hardening_firewall_ufunc_hook_installed");

        // 4a) On GameThread: throwing callback is caught by C++ firewall & orig UE Exec STILL runs!
        g_fw_orig_exec_calls = 0;
        hooker.SetGameThreadId(GetCurrentThreadId());
        bool escaped = false;
        try {
            hooked_exec(live_pc, nullptr, nullptr);
        } catch (...) {
            escaped = true;
        }
        Check(!escaped && g_fw_orig_exec_calls == 1 && cb_hits == 1 && hooker.TotalHookNs() > 0,
              "hardening_hook_cpp_firewall_contains_exception_and_runs_orig");

        // 4b) Off GameThread (AsyncLoadingThread simulation): SPF callback bypassed, orig UE Exec STILL runs!
        hooker.SetGameThreadId(GetCurrentThreadId() + 12345u);
        hooked_exec(live_pc, nullptr, nullptr);
        Check(g_fw_orig_exec_calls == 2 && cb_hits == 1,
              "hardening_non_gamethread_bypasses_spf_and_chains_orig");

        // 4c) Multi-plugin UFunction::Func CAS teardown safety: if UE4SS/EFF wraps UFunction::Func on top
        //     of SPF before UninstallAll(), SPF MUST leave the sibling pointer intact and forward to orig!
        static UeNativeFuncPtr s_sib_next_exec = nullptr;
        static int s_sib_exec_hits = 0;
        s_sib_next_exec = hooked_exec;
        s_sib_exec_hits = 0;
        auto sib_ufunc_wrapper = [](void* ctx, void* stk, void* res) {
            ++s_sib_exec_hits;
            if (s_sib_next_exec) s_sib_next_exec(ctx, stk, res);
        };
        const UeNativeFuncPtr sib_ptr = static_cast<UeNativeFuncPtr>(sib_ufunc_wrapper);
        FakeUe54Memory::Put<UeNativeFuncPtr>(fn_restart, prof.ufunc_native_ptr, sib_ptr);
        hooker.SetGameThreadId(0u);
        hooker.UninstallAll();
        UeNativeFuncPtr after_uninstall = nullptr;
        std::memcpy(&after_uninstall, static_cast<const uint8_t*>(fn_restart) + prof.ufunc_native_ptr, sizeof(after_uninstall));
        Check(after_uninstall == sib_ptr, "compat_ufunc_uninstall_preserves_downstream_plugin_hook");
        if (after_uninstall) after_uninstall(live_pc, nullptr, nullptr);
        Check(s_sib_exec_hits == 1 && g_fw_orig_exec_calls == 3 && cb_hits == 1,
              "compat_ufunc_retired_stub_forwards_cleanly_to_orig");
    }

    // 5) hf=0 True-Idle Gates: unbound CharacterMod, auto+when=false, spring rest-snap, continuous+when=false MPC, dead Niagara trace
    {
        IniDocument d_idle;
        Check(ParseIniText(R"(
[Mod]
id = IdleTestHero
name = IdleTestHero

[Target]
mesh_names = SK_IdleHero_C_Body01

[ParameterFlag]
variable = $flag
type = bool
default = 0

[ParameterSmile]
variable = $smile
type = float
default = 0.0

[AnimationAutoGated]
auto = true
loop = true
duration = 1.0
when = $flag == 1
track.0 = $smile
track.0.keys = 0.0:0.0, 1.0:1.0

[MPCGatedMpc]
asset = /Game/MPC_Test
continuous = true
when = $flag == 1
scalar.Pulse = 1.0

[AttachPetal]
niagara = /Game/VFX/NS_Test.NS_Test
mount_bone = root
visible = 1
niagara.ground_trace = true
niagara.ground_trace_interval = 0.05
)", "idle_test.ini", d_idle), "hardening_idle_mod_parse");
        ModProgram prog;
        Check(CompileModProgramFromIni(d_idle, "idle_dir", prog), "hardening_idle_mod_compile");

        SpfStateStore store;
        store.PublishGeneration({prog});
        ExprEvalContext env;
        std::unordered_set<std::string> empty_bound;
        std::unordered_set<std::string> hero_bound{"IdleTestHero"};

        // 5a) auto=true with when=false -> NEVER wakes 60Hz!
        Check(!store.AnyActiveCurveAnimation(&hero_bound, &env),
              "hardening_hf0_auto_anim_gated_by_when_expr");
        // Enable $flag -> auto=true with when=true wakes ONLY when bound, NOT when unbound!
        std::vector<RuntimeCommand> cmds;
        store.SetParameterValue("IdleTestHero", prog.FindVar("$flag"), 1.0, EventSource::Panel, env, cmds);
        Check(!store.AnyActiveCurveAnimation(&empty_bound, &env) &&
                  store.AnyActiveCurveAnimation(&hero_bound, &env),
              "hardening_hf0_unbound_character_mod_anim_never_wakes");

        // 5b) continuous=true MPC gated by when_expr!
        Check(store.HasActiveContinuousMpcOverrides(env),
              "hardening_hf0_continuous_mpc_active_when_true");
        store.SetParameterValue("IdleTestHero", prog.FindVar("$flag"), 0.0, EventSource::Panel, env, cmds);
        Check(!store.HasActiveContinuousMpcOverrides(env),
              "hardening_hf0_continuous_mpc_idle_when_false");

        // 5c) ImplicitSpring1D snaps cleanly to rest target & AnyActiveSpringOrInteract returns false!
        ImplicitSpring1D sp;
        sp.value = 0.50005;
        sp.velocity = 0.00005;
        sp.Step(0.5, 160.0, 24.0, 0.016);
        Check(sp.value == 0.5 && sp.velocity == 0.0 && sp.last_target == 0.5,
              "hardening_hf0_spring_snaps_to_rest_deadband");
        Check(!store.AnyActiveSpringOrInteract(&hero_bound),
              "hardening_hf0_settled_spring_is_idle");

        // 5d) Dead Niagara ground-trace parent is pruned on StepNiagaraGroundTraces -> stops periodic wake!
        struct TracePruneBackend final : IUeEngineBackend {
            bool alive = true;
            int traces = 0;
            bool IsComponentAlive(UeComponentHandle) const override { return alive; }
            void SetMaterialSectionVisible(UeComponentHandle, int, int, bool) override {}
            void SetMorphTargetWeight(UeComponentHandle, const std::string&, float) override {}
            void SetMaterialScalarParam(UeComponentHandle, int, const std::string&, float) override {}
            UeComponentHandle SpawnAndAttachMesh(UeComponentHandle, const std::string&, const std::string&, bool,
                                                 const std::array<float, 9>&, const std::string&, const std::string&) override { return 0; }
            void SetAttachmentVisible(UeComponentHandle, bool) override {}
            void DestroyAttachment(UeComponentHandle) override {}
            UeComponentHandle SpawnAndAttachNiagaraEx(UeComponentHandle, const std::string&, const AttachmentDecl&) override {
                return 0x9901u;
            }
            bool TraceNiagaraGround(UeComponentHandle, UeComponentHandle,
                                    const std::array<float, 3>&, float,
                                    NiagaraGroundTraceResult& out_res) override {
                ++traces;
                out_res = {true, true, 0.0f, {0.0f, 0.0f, 1.0f}};
                return true;
            }
            void PlayAnimationAsset(UeComponentHandle, const std::string&, AnimPlayMode, bool, float) override {}
            void StopAnimationAsset(UeComponentHandle, const std::string&) override {}
            UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle, const std::string&) override { return 0; }
            void DestroySecondaryAnimInstance(UeComponentHandle, UeAnimInstanceHandle) override {}
            void ResetSecondaryDynamics(UeAnimInstanceHandle) override {}
        } tb;
        SpfUeRuntime rt;
        rt.SetBackend(&tb);
        rt.OnComponentMeshBound(0x7001u, "/Game/Idle/SK_IdleHero_C_Body01", "SK_IdleHero_C_Body01",
                                EntitySource::World, false, false, store, env);
        Check(rt.HasActiveNiagaraGroundTraces(), "hardening_hf0_ground_trace_active_while_alive");
        const int traces_before = tb.traces;
        tb.alive = false;
        rt.StepNiagaraGroundTraces(0.1);
        Check(!rt.HasActiveNiagaraGroundTraces() && tb.traces == traces_before,
              "hardening_hf0_dead_niagara_parent_pruned_stops_traces");
    }

    // 6) ABA GC Serial Reuse Detection in OnComponentMeshBound
    {
        IniDocument d_aba;
        Check(ParseIniText(R"(
[Mod]
id = AbaHero
name = AbaHero

[Target]
mesh_names = SK_AbaHero_C_Body01

[MaterialOverrideSlot0]
slot = 0
scalar.Tint = 0.75
)", "aba_hero.ini", d_aba), "hardening_aba_mod_parse");
        ModProgram prog;
        Check(CompileModProgramFromIni(d_aba, "aba_dir", prog), "hardening_aba_mod_compile");

        struct AbaBackend final : IUeEngineBackend {
            int scalar_apply_calls = 0;
            int unreg_calls = 0;
            bool IsComponentAlive(UeComponentHandle) const override { return true; }
            void UnregisterTrackedComponent(UeComponentHandle) override { ++unreg_calls; }
            void SetMaterialSectionVisible(UeComponentHandle, int, int, bool) override {}
            void SetMorphTargetWeight(UeComponentHandle, const std::string&, float) override {}
            void SetMaterialScalarParam(UeComponentHandle, int, const std::string&, float) override {
                ++scalar_apply_calls;
            }
            UeComponentHandle SpawnAndAttachMesh(UeComponentHandle, const std::string&, const std::string&, bool,
                                                 const std::array<float, 9>&, const std::string&, const std::string&) override { return 0; }
            void SetAttachmentVisible(UeComponentHandle, bool) override {}
            void DestroyAttachment(UeComponentHandle) override {}
            void PlayAnimationAsset(UeComponentHandle, const std::string&, AnimPlayMode, bool, float) override {}
            void StopAnimationAsset(UeComponentHandle, const std::string&) override {}
            UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle, const std::string&) override { return 0; }
            void DestroySecondaryAnimInstance(UeComponentHandle, UeAnimInstanceHandle) override {}
            void ResetSecondaryDynamics(UeAnimInstanceHandle) override {}
        } ab;

        SpfStateStore store;
        store.PublishGeneration({prog});
        SpfUeRuntime rt;
        rt.SetBackend(&ab);
        ExprEvalContext env;
        const UeComponentHandle comp = 0x8001u;

        // First bind: index 42, serial 100 -> applies scalar once, no prior unreg
        rt.OnComponentMeshBound(comp, "/Game/Aba/SK_AbaHero_C_Body01", "SK_AbaHero_C_Body01",
                                EntitySource::World, false, false, store, env, false, 0, {}, 42, 100);
        Check(ab.scalar_apply_calls == 1 && ab.unreg_calls == 0, "hardening_aba_initial_bind_applied");

        // Same pointer, same mesh, SAME serial 100 -> does NOT treat as ABA recycled (no teardown/eviction)
        rt.OnComponentMeshBound(comp, "/Game/Aba/SK_AbaHero_C_Body01", "SK_AbaHero_C_Body01",
                                EntitySource::World, false, false, store, env, false, 0, {}, 42, 100);
        Check(ab.unreg_calls == 0, "hardening_aba_same_serial_keeps_live_binding");

        // Same pointer, same mesh, NEW serial 101 (UE GC recycled slot at identical address!) -> MUST evict & re-apply!
        rt.OnComponentMeshBound(comp, "/Game/Aba/SK_AbaHero_C_Body01", "SK_AbaHero_C_Body01",
                                EntitySource::World, false, false, store, env, false, 0, {}, 42, 101);
        Check(ab.unreg_calls == 1 && ab.scalar_apply_calls >= 2,
              "hardening_aba_new_serial_evicts_stale_cache_and_reapplies");
    }
}

struct AntiFadeFallbackPeCapture {
    Ue54ReflectionReader* refl = nullptr;
    int ignore_dither_calls = 0;
    bool last_ignore_dither = false;
    int64_t last_ignore_reason = -1;
    int dither_opt_calls = 0;
    std::unordered_map<void*, uint8_t> dither_opt_last;
    uint32_t dither_opt_field_off = 0x58u;
    int mpc_set_scalar_calls = 0;
    std::unordered_map<std::string, float> mpc_values;
};
AntiFadeFallbackPeCapture* g_af_fb_pe = nullptr;

void __fastcall FakeAntiFadeFallbackProcessEvent(void* uobj, void* ufunc, void* params) {
    if (!g_af_fb_pe || !g_af_fb_pe->refl || !ufunc || !params) return;
    const std::string fn = g_af_fb_pe->refl->GetObjectName(ufunc);
    const auto ps = g_af_fb_pe->refl->EnumerateFunctionParams(ufunc);
    if (fn == "SetIgnoreDither") {
        ++g_af_fb_pe->ignore_dither_calls;
        for (const auto& p : ps) {
            if (p.name == "In_IgnoreDither") g_af_fb_pe->last_ignore_dither = Ue54ReflectionReader::ReadBoolParam(params, p);
            else if (p.name == "Reason") g_af_fb_pe->last_ignore_reason = Ue54ReflectionReader::ReadIntParam(params, p);
        }
    } else if (fn == "SetDitherByCameraOption") {
        ++g_af_fb_pe->dither_opt_calls;
        for (const auto& p : ps) {
            if (p.name == "NewOption") {
                const uint8_t v = static_cast<uint8_t>(Ue54ReflectionReader::ReadIntParam(params, p) & 0xFF);
                g_af_fb_pe->dither_opt_last[uobj] = v;
                if (uobj) {
                    std::memcpy(static_cast<uint8_t*>(uobj) + g_af_fb_pe->dither_opt_field_off, &v, 1u);
                }
            }
        }
    } else if (fn == "SetScalarParameterValue") {
        ++g_af_fb_pe->mpc_set_scalar_calls;
        std::string pname;
        float pval = -999.0f;
        for (const auto& p : ps) {
            if (p.name == "ParameterName") {
                UeFName fn_p{};
                std::memcpy(&fn_p, static_cast<const uint8_t*>(params) + p.offset, sizeof(UeFName));
                pname = g_af_fb_pe->refl->ResolveFName(fn_p);
            } else if (p.name == "ParameterValue") {
                pval = static_cast<float>(Ue54ReflectionReader::ReadFloatOrDoubleParam(params, p));
            }
        }
        if (!pname.empty()) g_af_fb_pe->mpc_values[pname] = pval;
    }
}

void TestAntiFadeResilientFallbacksAndPrimitiveDitherOpt() {
    const Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
    FakeUe54Memory mem;

    void* gobj_array = mem.AllocBlob(0x40);
    void* chunk0 = mem.AllocBlob(256u * prof.fuobject_item_size);
    void** chunks = static_cast<void**>(mem.AllocBlob(sizeof(void*) * 2));
    chunks[0] = chunk0;
    FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunks);
    FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_chunks, 1);
    int32_t next_idx = 0;
    auto reg_obj = [&](void* obj) {
        const int32_t idx = next_idx++;
        FakeUe54Memory::Put<int32_t>(obj, prof.uobj_internal_index, idx);
        uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
        FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, obj);
        FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
        FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 9000 + idx);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, next_idx);
    };

    const uint32_t pay_off = prof.fprop_offset_internal + 0x2Cu;
    auto make_struct_prop = [&](const std::string& name, uint32_t off, int32_t esz, void* inner_struct, void* next) {
        void* fp = mem.MakeProp(prof, name, off, esz, 0x0ULL, next, "StructProperty");
        FakeUe54Memory::Put<void*>(fp, pay_off, inner_struct);
        return fp;
    };
    auto make_arr_prop = [&](const std::string& name, uint32_t off, void* inner_prop, void* next) {
        void* fp = mem.MakeProp(prof, name, off, 16, 0x0ULL, next, "ArrayProperty");
        FakeUe54Memory::Put<void*>(fp, pay_off, inner_prop);
        return fp;
    };

    void* cls_class = mem.MakeObject(prof, nullptr, nullptr, "Class", 0x100);
    FakeUe54Memory::Put<void*>(cls_class, prof.uobj_class, cls_class);

    // KismetMaterialLibrary + MPC_Weather & MPC_Weather_Local
    void* cls_kml = mem.MakeObject(prof, cls_class, nullptr, "KismetMaterialLibrary", 0x100);
    void* p_ms_val = mem.MakeProp(prof, "ParameterValue", 0x18, 4, 0x80ULL, nullptr, "FloatProperty");
    void* p_ms_nam = mem.MakeProp(prof, "ParameterName", 0x10, static_cast<int32_t>(sizeof(UeFName)), 0x80ULL, p_ms_val, "NameProperty");
    void* p_ms_col = mem.MakeProp(prof, "Collection", 0x08, 8, 0x80ULL, p_ms_nam, "ObjectProperty");
    void* p_ms_w = mem.MakeProp(prof, "WorldContextObject", 0x00, 8, 0x80ULL, p_ms_col, "ObjectProperty");
    void* fn_set_mpc = mem.MakeFunction(prof, cls_kml, "SetScalarParameterValue", p_ms_w, 0x20, nullptr);
    FakeUe54Memory::Put<void*>(cls_kml, prof.ustruct_children, fn_set_mpc);
    void* kml_cdo = mem.MakeObject(prof, cls_kml, nullptr, "Default__KismetMaterialLibrary", 0x60);

    void* st_mpc_scalar = mem.MakeObject(prof, cls_class, nullptr, "CollectionScalarParameter", 0x100);
    void* fp_mpc_pname = mem.MakeProp(prof, "ParameterName", 0x00, static_cast<int32_t>(sizeof(UeFName)), 0x0ULL, nullptr, "NameProperty");
    FakeUe54Memory::Put<void*>(st_mpc_scalar, prof.ustruct_child_properties, fp_mpc_pname);
    void* cls_mpc = mem.MakeObject(prof, cls_class, nullptr, "MaterialParameterCollection", 0x100);
    void* fp_mpc_inner = make_struct_prop("ScalarParameters", 0x00, 0x20, st_mpc_scalar, nullptr);
    void* fp_mpc_arr = make_arr_prop("ScalarParameters", 0x40, fp_mpc_inner, nullptr);
    FakeUe54Memory::Put<void*>(cls_mpc, prof.ustruct_child_properties, fp_mpc_arr);

    auto make_mpc = [&](const std::string& pkg_path, const std::string& obj_name, const std::vector<std::string>& params) {
        void* pkg = mem.MakeObject(prof, nullptr, nullptr, pkg_path, 0x40);
        void* mpc = mem.MakeObject(prof, cls_mpc, pkg, obj_name, 0x80);
        void* buf = mem.AllocBlob(0x20u * std::max<size_t>(1u, params.size()));
        for (size_t i = 0; i < params.size(); ++i) {
            FakeUe54Memory::Put<UeFName>(buf, static_cast<uint32_t>(i * 0x20u), mem.AllocName(params[i]));
        }
        FakeUe54Memory::Put<void*>(mpc, 0x40, buf);
        FakeUe54Memory::Put<int32_t>(mpc, 0x48, static_cast<int32_t>(params.size()));
        FakeUe54Memory::Put<int32_t>(mpc, 0x4C, static_cast<int32_t>(params.size()));
        reg_obj(pkg);
        reg_obj(mpc);
        return mpc;
    };
    make_mpc("/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Weather", "MPC_Weather", {"CameraDitherRadiusWS"});
    make_mpc("/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Weather_Local", "MPC_Weather_Local",
             {"DitherByCameraDistance", "CameraDitherRange"});

    // World <- Level <- SPPlayerController (NO GWorld, NO GEngine -> tests PC Outer UWorld fallback + PC->GameSystemManager!)
    void* cls_world = mem.MakeObject(prof, cls_class, nullptr, "World", 0x100);
    void* fp_w_gi = mem.MakeProp(prof, "OwningGameInstance", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
    FakeUe54Memory::Put<void*>(cls_world, prof.ustruct_child_properties, fp_w_gi);
    void* cls_level = mem.MakeObject(prof, cls_class, nullptr, "Level", 0x100);
    void* obj_world = mem.MakeObject(prof, cls_world, nullptr, "BigWorld_Fallback", 0x80); // OwningGameInstance == nullptr!
    void* obj_level = mem.MakeObject(prof, cls_level, obj_world, "PersistentLevel", 0x60);

    // AActor -> RootComponent, USceneComponent -> AttachChildren, UPrimitiveComponent -> DitherByCameraOption + SetDitherByCameraOption
    void* cls_scene = mem.MakeObject(prof, cls_class, nullptr, "SceneComponent", 0x100);
    void* fp_attach_children = mem.MakeProp(prof, "AttachChildren", 0x40, 16, 0x0ULL, nullptr, "ArrayProperty");
    FakeUe54Memory::Put<void*>(cls_scene, prof.ustruct_child_properties, fp_attach_children);

    void* cls_prim = mem.MakeObject(prof, cls_class, nullptr, "PrimitiveComponent", 0x100);
    FakeUe54Memory::Put<void*>(cls_prim, prof.ustruct_super, cls_scene);
    void* fp_dither_opt = mem.MakeProp(prof, "DitherByCameraOption", 0x58, 1, 0x0ULL, nullptr, "EnumProperty");
    FakeUe54Memory::Put<void*>(cls_prim, prof.ustruct_child_properties, fp_dither_opt);
    void* p_new_opt = mem.MakeProp(prof, "NewOption", 0x00, 1, 0x80ULL, nullptr, "EnumProperty");
    void* fn_set_dither_opt = mem.MakeFunction(prof, cls_prim, "SetDitherByCameraOption", p_new_opt, 0x04, nullptr);
    FakeUe54Memory::Put<void*>(cls_prim, prof.ustruct_children, fn_set_dither_opt);

    void* cls_skel = mem.MakeObject(prof, cls_class, nullptr, "SkeletalMeshComponent", 0x100);
    FakeUe54Memory::Put<void*>(cls_skel, prof.ustruct_super, cls_prim);

    void* cls_actor = mem.MakeObject(prof, cls_class, nullptr, "Actor", 0x100);
    void* fp_root_comp = mem.MakeProp(prof, "RootComponent", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
    FakeUe54Memory::Put<void*>(cls_actor, prof.ustruct_child_properties, fp_root_comp);

    // PlayerPawn with Root(Capsule Prim) -> [BodyMesh(Skel), SpringArm(Scene, non-Prim!), HeadMesh(Skel) -> [HairMesh(Skel)]]
    void* obj_pawn = mem.MakeObject(prof, cls_actor, obj_level, "BP_RosyPawn_0", 0x80);
    void* comp_root = mem.MakeObject(prof, cls_prim, obj_pawn, "CapsuleRoot", 0x80);
    void* comp_body = mem.MakeObject(prof, cls_skel, obj_pawn, "BodyMesh", 0x80);
    void* comp_spring = mem.MakeObject(prof, cls_scene, obj_pawn, "SpringArm", 0x80);
    void* comp_head = mem.MakeObject(prof, cls_skel, obj_pawn, "HeadMesh", 0x80);
    void* comp_hair = mem.MakeObject(prof, cls_skel, obj_pawn, "HairMesh", 0x80);
    FakeUe54Memory::Put<uint8_t>(comp_root, 0x58, 0u);  // FollowMesh
    FakeUe54Memory::Put<uint8_t>(comp_body, 0x58, 1u);  // ForceOn
    FakeUe54Memory::Put<uint8_t>(comp_head, 0x58, 0u);  // FollowMesh
    FakeUe54Memory::Put<uint8_t>(comp_hair, 0x58, 1u);  // ForceOn
    FakeUe54Memory::Put<void*>(obj_pawn, 0x40, comp_root);

    void** root_kids = static_cast<void**>(mem.AllocBlob(sizeof(void*) * 3));
    root_kids[0] = comp_body;
    root_kids[1] = comp_spring;
    root_kids[2] = comp_head;
    FakeUe54Memory::Put<void*>(comp_root, 0x40, root_kids);
    FakeUe54Memory::Put<int32_t>(comp_root, 0x48, 3);
    FakeUe54Memory::Put<int32_t>(comp_root, 0x4C, 3);

    void** head_kids = static_cast<void**>(mem.AllocBlob(sizeof(void*) * 1));
    head_kids[0] = comp_hair;
    FakeUe54Memory::Put<void*>(comp_head, 0x40, head_kids);
    FakeUe54Memory::Put<int32_t>(comp_head, 0x48, 1);
    FakeUe54Memory::Put<int32_t>(comp_head, 0x4C, 1);

    // SPPlayerController (has Pawn + direct GameSystemManager!)
    void* cls_pc = mem.MakeObject(prof, cls_class, nullptr, "SPPlayerController", 0x100);
    void* fp_pc_gsm = mem.MakeProp(prof, "GameSystemManager", 0x48, 8, 0x0ULL, nullptr, "ObjectProperty");
    void* fp_pc_pawn = mem.MakeProp(prof, "Pawn", 0x40, 8, 0x0ULL, fp_pc_gsm, "ObjectProperty");
    FakeUe54Memory::Put<void*>(cls_pc, prof.ustruct_child_properties, fp_pc_pawn);
    void* obj_pc = mem.MakeObject(prof, cls_pc, obj_level, "SPPlayerController_0", 0x80);
    FakeUe54Memory::Put<void*>(obj_pc, 0x40, obj_pawn);

    // SPCameraGameSystem + RoleManagerConfig + BP_RoleManagerSystem_C (with Default__ CDOs for Tier 3!)
    void* cls_cam_sys = mem.MakeObject(prof, cls_class, nullptr, "SPCameraGameSystem", 0x100);
    void* p_reason = mem.MakeProp(prof, "Reason", 0x01, 1, 0x80ULL, nullptr, "EnumProperty");
    void* p_ign = mem.MakeProp(prof, "In_IgnoreDither", 0x00, 1, 0x80ULL, p_reason, "BoolProperty");
    void* fn_ign = mem.MakeFunction(prof, cls_cam_sys, "SetIgnoreDither", p_ign, 0x04, nullptr);
    FakeUe54Memory::Put<void*>(cls_cam_sys, prof.ustruct_children, fn_ign);
    void* cdo_cam_sys = mem.MakeObject(prof, cls_cam_sys, nullptr, "Default__SPCameraGameSystem", 0x60);
    FakeUe54Memory::Put<uint32_t>(cdo_cam_sys, prof.uobj_flags, 0x10u);
    void* obj_cam_sys = mem.MakeObject(prof, cls_cam_sys, nullptr, "SPCameraGameSystem_0", 0x80);

    void* cls_role_cfg = mem.MakeObject(prof, cls_class, nullptr, "RoleManagerConfig", 0x100);
    void* fp_rc1 = mem.MakeProp(prof, "DitherTriggerDistanceMin", 0x40, 4, 0x0ULL, nullptr, "FloatProperty");
    FakeUe54Memory::Put<void*>(cls_role_cfg, prof.ustruct_child_properties, fp_rc1);
    void* obj_role_cfg = mem.MakeObject(prof, cls_role_cfg, nullptr, "DA_RoleManagerConfig", 0x80);
    FakeUe54Memory::Put<float>(obj_role_cfg, 0x40, 150.0f);

    void* cls_role_sys = mem.MakeObject(prof, cls_class, nullptr, "SPRoleManagerSystem", 0x100);
    void* fp_rm_cfg = mem.MakeProp(prof, "RoleManagerConfig", 0x40, 8, 0x0ULL, nullptr, "ObjectProperty");
    FakeUe54Memory::Put<void*>(cls_role_sys, prof.ustruct_child_properties, fp_rm_cfg);
    void* cdo_role_sys = mem.MakeObject(prof, cls_role_sys, nullptr, "Default__SPRoleManagerSystem", 0x60);
    FakeUe54Memory::Put<uint32_t>(cdo_role_sys, prof.uobj_flags, 0x10u);
    void* cls_bp_role_sys = mem.MakeObject(prof, cls_class, nullptr, "BP_RoleManagerSystem_C", 0x100);
    FakeUe54Memory::Put<void*>(cls_bp_role_sys, prof.ustruct_super, cls_role_sys);
    void* obj_role_sys = mem.MakeObject(prof, cls_bp_role_sys, nullptr, "BP_RoleManagerSystem_C_0", 0x80);
    FakeUe54Memory::Put<void*>(obj_role_sys, 0x40, obj_role_cfg);

    // SPGameSystemManager attached ONLY to SPPlayerController (world->OwningGameInstance is null!)
    struct FakeMapElem {
        void* key;
        void* val;
        int32_t hash_next;
        int32_t hash_idx;
    };
    auto* map_elems = static_cast<FakeMapElem*>(mem.AllocBlob(sizeof(FakeMapElem) * 2));
    map_elems[0] = {cls_cam_sys, obj_cam_sys, -1, 0};
    map_elems[1] = {cls_role_sys, obj_role_sys, -1, 1};
    void* cls_gsm = mem.MakeObject(prof, cls_class, nullptr, "SPGameSystemManager", 0x100);
    void* fp_gsm_map = mem.MakeProp(prof, "m_mapGameSystem", 0x40, 0x50, 0x0ULL, nullptr, "MapProperty");
    FakeUe54Memory::Put<void*>(cls_gsm, prof.ustruct_child_properties, fp_gsm_map);
    void* obj_gsm = mem.MakeObject(prof, cls_gsm, nullptr, "SPGameSystemManager_0", 0xC0);
    FakeUe54Memory::Put<void*>(obj_gsm, 0x40 + 0x00, map_elems);
    FakeUe54Memory::Put<int32_t>(obj_gsm, 0x40 + 0x08, 1); // Start with ONLY SPCameraGameSystem; SPRoleManagerSystem spawns late!
    FakeUe54Memory::Put<int32_t>(obj_gsm, 0x40 + 0x0C, 2);
    FakeUe54Memory::Put<uint32_t>(obj_gsm, 0x40 + 0x10, 0x01u);
    FakeUe54Memory::Put<int32_t>(obj_gsm, 0x40 + 0x28, 1);
    FakeUe54Memory::Put<int32_t>(obj_gsm, 0x40 + 0x2C, 128);
    FakeUe54Memory::Put<void*>(obj_pc, 0x48, obj_gsm);

    for (void* o : {kml_cdo, obj_world, obj_level, obj_pawn, comp_root, comp_body, comp_spring, comp_head, comp_hair,
                    obj_pc, cdo_cam_sys, obj_cam_sys, obj_role_cfg, cdo_role_sys, obj_gsm}) {
        reg_obj(o);
    }
    mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 256, &next_idx);

    SpfUe54LiveBridge bridge;
    Ue54SymbolTable syms{};
    syms.gnames = &mem.name_pool;
    syms.gobjects = gobj_array;
    // Deliberately leave gworld_ptr == nullptr and gengine_ptr == nullptr!
    syms.process_event = &FakeAntiFadeFallbackProcessEvent;
    bridge.Configure(prof, syms);
    bridge.SetPlayerControllerClass(cls_pc);
    bridge.SetWorldClass(cls_world);
    bridge.SetPrimitiveComponentClass(cls_prim);
    bridge.CacheMaterialLibrary(kml_cdo);
    bridge.NotifyLivePlayerController(obj_pc);

    AntiFadeFallbackPeCapture cap;
    cap.refl = &bridge.Reflection();
    g_af_fb_pe = &cap;

    bool in_cut = false;
    void* live_pawn = nullptr;
    bridge.QueryLiveGameContext(in_cut, live_pawn, true);
    Check(live_pawn == obj_pawn, "antifade_fb_query_context_caches_player_pawn");

    // 1) Enable via SpfUeRuntime:
    //    - Finds UWorld via pc->Outer(Level)->Outer(World) (no GWorld/GEngine!)
    //    - Finds SPGameSystemManager via pc->GameSystemManager (no OwningGameInstance!)
    //    - Calls SetIgnoreDither(true, 4) + SetDitherByCameraOption(2) on Root, Body, Head, Hair (skips SpringArm!)
    //    - Pushes MPC_Weather.CameraDitherRadiusWS=0 and MPC_Weather_Local.CameraDitherRange=0
    SpfUeRuntime rt;
    rt.SetBackend(&bridge);
    rt.ApplyCameraAntiFade(true);

    auto rd_u8 = [](void* base, uint32_t off) {
        uint8_t v = 0xFFu;
        std::memcpy(&v, static_cast<const uint8_t*>(base) + off, 1u);
        return v;
    };
    auto rd_f = [](void* base, uint32_t off) {
        float v = -999.0f;
        std::memcpy(&v, static_cast<const uint8_t*>(base) + off, 4u);
        return v;
    };
    Check(cap.ignore_dither_calls == 1 && cap.last_ignore_dither == true && cap.last_ignore_reason == 4,
          "antifade_fb_pc_gsm_discovered_camera_system_and_reason_4");
    Check(cap.dither_opt_calls == 4 &&
              rd_u8(comp_root, 0x58) == 2u && rd_u8(comp_body, 0x58) == 2u &&
              rd_u8(comp_head, 0x58) == 2u && rd_u8(comp_hair, 0x58) == 2u &&
              cap.dither_opt_last.count(comp_spring) == 0,
          "antifade_fb_dither_opt_force_off_on_pawn_attach_tree_skips_non_primitive");
    Check(cap.mpc_set_scalar_calls >= 3 &&
              std::fabs(cap.mpc_values["CameraDitherRadiusWS"]) < 1e-4f &&
              std::fabs(cap.mpc_values["CameraDitherRange"]) < 1e-4f,
          "antifade_fb_pc_outer_world_enables_mpc_push_including_camera_dither_range");

    // 2) Steady-state ReassertCameraAntiFade() MUST emit 0 extra MPC calls and 0 extra SetDitherByCameraOption calls!
    cap.mpc_set_scalar_calls = 0;
    cap.dither_opt_calls = 0;
    rt.ReassertCameraAntiFade();
    Check(cap.mpc_set_scalar_calls == 0 && cap.dither_opt_calls == 0,
          "antifade_fb_steady_state_reassert_zero_extra_mpc_and_dither_opt");

    // 3) Simulate game reverting Hair's DitherByCameraOption back to 1 -> Reassert heals ONLY Hair!
    FakeUe54Memory::Put<uint8_t>(comp_hair, 0x58, 1u);
    rt.ReassertCameraAntiFade();
    Check(cap.dither_opt_calls == 1 && rd_u8(comp_hair, 0x58) == 2u,
          "antifade_fb_reassert_heals_reverted_dither_opt");

    // 4) Late-spawn SPRoleManagerSystem into GSM -> Reassert patches RoleManagerConfig AND auto re-pushes MPCs!
    reg_obj(cls_bp_role_sys);
    reg_obj(obj_role_sys);
    FakeUe54Memory::Put<int32_t>(obj_gsm, 0x40 + 0x08, 2);
    FakeUe54Memory::Put<uint32_t>(obj_gsm, 0x40 + 0x10, 0x03u);
    FakeUe54Memory::Put<int32_t>(obj_gsm, 0x40 + 0x28, 2);
    cap.mpc_set_scalar_calls = 0;
    rt.ReassertCameraAntiFade();
    Check(std::fabs(rd_f(obj_role_cfg, 0x40)) < 1e-4f && cap.mpc_set_scalar_calls >= 3,
          "antifade_fb_late_role_manager_patches_config_and_reapplies_mpcs");
    // Immediately following steady-state re-assert is back to 0 extra MPC calls!
    cap.mpc_set_scalar_calls = 0;
    rt.ReassertCameraAntiFade();
    Check(cap.mpc_set_scalar_calls == 0, "antifade_fb_post_late_role_manager_back_to_zero_extra_mpc");

    // 5) Lossless disable restore returns exact original DitherByCameraOption (0, 1, 0, 1) and RoleManagerConfig!
    rt.ApplyCameraAntiFade(false);
    Check(rd_u8(comp_root, 0x58) == 0u && rd_u8(comp_body, 0x58) == 1u &&
              rd_u8(comp_head, 0x58) == 0u && rd_u8(comp_hair, 0x58) == 1u &&
              std::fabs(rd_f(obj_role_cfg, 0x40) - 150.0f) < 1e-4f,
          "antifade_fb_disable_restores_dither_opt_and_role_config");

    // 6) Tier 3 pointer-only GUObjectArray fallback: disconnect PC->GameSystemManager completely and use a fresh bridge!
    FakeUe54Memory::Put<void*>(obj_pc, 0x48, nullptr);
    SpfUe54LiveBridge gobj_bridge;
    gobj_bridge.Configure(prof, syms);
    gobj_bridge.SetPlayerControllerClass(cls_pc);
    gobj_bridge.SetWorldClass(cls_world);
    gobj_bridge.SetPrimitiveComponentClass(cls_prim);
    gobj_bridge.NotifyLivePlayerController(obj_pc);
    bool dummy_cut = false;
    void* dummy_pawn = nullptr;
    gobj_bridge.QueryLiveGameContext(dummy_cut, dummy_pawn, true);

    cap.ignore_dither_calls = 0;
    Check(gobj_bridge.ApplyNativeCameraAntiFade(true), "antifade_fb_tier3_gobj_fallback_enables");
    Check(cap.ignore_dither_calls == 1 &&
              std::fabs(rd_f(obj_role_cfg, 0x40)) < 1e-4f &&
              rd_u8(comp_body, 0x58) == 2u && rd_u8(comp_hair, 0x58) == 2u,
          "antifade_fb_tier3_gobj_fallback_finds_cam_role_subclass_and_dither_opt");

    // Memory-only shutdown restore restores BOTH float configs AND DitherByCameraOption bytes without UE calls!
    gobj_bridge.RestoreAntiFadeMemoryOnly();
    Check(std::fabs(rd_f(obj_role_cfg, 0x40) - 150.0f) < 1e-4f &&
              rd_u8(comp_root, 0x58) == 0u && rd_u8(comp_body, 0x58) == 1u &&
              rd_u8(comp_head, 0x58) == 0u && rd_u8(comp_hair, 0x58) == 1u,
          "antifade_fb_memory_only_restore_restores_dither_opt_and_floats");

    g_af_fb_pe = nullptr;
}

void TestPooledHiddenActorAutoSleepAndWakeup() {
    // 1) Verify SpfUe54LiveBridge::IsComponentHiddenFast reads bVisible, bHiddenInGame, and Actor::bHidden
    //    directly with ZERO ProcessEvents, and safely ignores non-AActor outers (UPackage)!
    {
        const Ue54OffsetsProfile prof = Ue54OffsetsProfile::Defaults();
        FakeUe54Memory mem;

        void* gobj_array = mem.AllocBlob(0x40);
        void* chunk0 = mem.AllocBlob(64u * prof.fuobject_item_size);
        void** chunks = static_cast<void**>(mem.AllocBlob(sizeof(void*) * 2));
        chunks[0] = chunk0;
        FakeUe54Memory::Put<void*>(gobj_array, prof.gobjects_objects_ptr, chunks);
        FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_chunks, 1);
        int32_t next_idx = 0;
        auto reg_obj = [&](void* obj) {
            const int32_t idx = next_idx++;
            FakeUe54Memory::Put<int32_t>(obj, prof.uobj_internal_index, idx);
            uint8_t* item = static_cast<uint8_t*>(chunk0) + static_cast<size_t>(idx) * prof.fuobject_item_size;
            FakeUe54Memory::Put<void*>(item, prof.fuobject_item_object, obj);
            FakeUe54Memory::Put<uint32_t>(item, prof.fuobject_item_flags, 0u);
            FakeUe54Memory::Put<int32_t>(item, prof.fuobject_item_serial, 9500 + idx);
            FakeUe54Memory::Put<int32_t>(gobj_array, prof.gobjects_num_elements, next_idx);
        };

        const uint32_t pay_off = prof.fprop_offset_internal + 0x2Cu;
        auto make_bool_bit_prop = [&](const std::string& name, uint32_t off, uint8_t bit_mask, void* next) {
            void* fp = mem.MakeProp(prof, name, off, 1, 0x0ULL, next, "BoolProperty");
            FakeUe54Memory::Put<uint8_t>(fp, pay_off + 0u, 1u);       // FieldSize
            FakeUe54Memory::Put<uint8_t>(fp, pay_off + 1u, 0u);       // ByteOffset
            FakeUe54Memory::Put<uint8_t>(fp, pay_off + 2u, bit_mask); // ByteMask
            FakeUe54Memory::Put<uint8_t>(fp, pay_off + 3u, bit_mask); // FieldMask
            return fp;
        };

        void* cls_class = mem.MakeObject(prof, nullptr, nullptr, "Class", 0x100);
        FakeUe54Memory::Put<void*>(cls_class, prof.uobj_class, cls_class);

        void* cls_pkg = mem.MakeObject(prof, cls_class, nullptr, "Package", 0x100);
        void* cls_actor = mem.MakeObject(prof, cls_class, nullptr, "Actor", 0x100);
        void* fp_actor_hid = make_bool_bit_prop("bHidden", 0x48, 0x04u, nullptr);
        FakeUe54Memory::Put<void*>(cls_actor, prof.ustruct_child_properties, fp_actor_hid);

        void* cls_ult_actor = mem.MakeObject(prof, cls_class, nullptr, "BP_RosyDefault_Ultimate_C", 0x100);
        FakeUe54Memory::Put<void*>(cls_ult_actor, prof.ustruct_super, cls_actor);

        void* cls_scene = mem.MakeObject(prof, cls_class, nullptr, "SceneComponent", 0x100);
        void* fp_hig = make_bool_bit_prop("bHiddenInGame", 0x40, 0x02u, nullptr);
        void* fp_vis = make_bool_bit_prop("bVisible", 0x40, 0x01u, fp_hig);
        FakeUe54Memory::Put<void*>(cls_scene, prof.ustruct_child_properties, fp_vis);

        void* cls_skel = mem.MakeObject(prof, cls_class, nullptr, "SkeletalMeshComponent", 0x100);
        FakeUe54Memory::Put<void*>(cls_skel, prof.ustruct_super, cls_scene);

        void* obj_ult_actor = mem.MakeObject(prof, cls_ult_actor, nullptr, "BP_RosyDefault_Ultimate_C_1", 0x80);
        void* comp_ult = mem.MakeObject(prof, cls_skel, obj_ult_actor, "BodyMesh_Ult", 0x80);
        // Non-AActor outer (UPackage) with bit 0x04 set at 0x48 — MUST NOT falsely count as Actor::bHidden!
        void* obj_pkg = mem.MakeObject(prof, cls_pkg, nullptr, "/Engine/Transient", 0x80);
        FakeUe54Memory::Put<uint8_t>(obj_pkg, 0x48, 0x04u);
        void* comp_pkg_outer = mem.MakeObject(prof, cls_skel, obj_pkg, "TransientMesh", 0x80);

        // Initially visible: bVisible=1, bHiddenInGame=0, Actor::bHidden=0
        FakeUe54Memory::Put<uint8_t>(comp_ult, 0x40, 0x01u);
        FakeUe54Memory::Put<uint8_t>(obj_ult_actor, 0x48, 0x00u);
        FakeUe54Memory::Put<uint8_t>(comp_pkg_outer, 0x40, 0x01u);

        for (void* o : {obj_ult_actor, comp_ult, obj_pkg, comp_pkg_outer}) reg_obj(o);
        mem.RegisterReflectionMetadataInGObjects(prof, gobj_array, 64, &next_idx);

        SpfUe54LiveBridge bridge;
        Ue54SymbolTable syms{};
        syms.gnames = &mem.name_pool;
        syms.gobjects = gobj_array;
        // Deliberately nullptr process_event to prove IsComponentHiddenFast uses ZERO ProcessEvents!
        syms.process_event = nullptr;
        bridge.Configure(prof, syms);

        const auto h_ult = reinterpret_cast<UeComponentHandle>(comp_ult);
        const auto h_pkg = reinterpret_cast<UeComponentHandle>(comp_pkg_outer);
        bridge.RegisterTrackedComponent(h_ult);
        bridge.RegisterTrackedComponent(h_pkg);

        Check(!bridge.IsComponentHiddenFast(h_ult), "pooled_hide_fast_visible_initially");
        // 1A) SceneComponent::bVisible == false
        FakeUe54Memory::Put<uint8_t>(comp_ult, 0x40, 0x00u);
        Check(bridge.IsComponentHiddenFast(h_ult), "pooled_hide_fast_detects_bvisible_false");
        // 1B) SceneComponent::bHiddenInGame == true
        FakeUe54Memory::Put<uint8_t>(comp_ult, 0x40, 0x03u); // bVisible=1, bHiddenInGame=1
        Check(bridge.IsComponentHiddenFast(h_ult), "pooled_hide_fast_detects_bhidden_in_game");
        // 1C) Actor::bHidden == true
        FakeUe54Memory::Put<uint8_t>(comp_ult, 0x40, 0x01u); // bVisible=1, bHiddenInGame=0
        FakeUe54Memory::Put<uint8_t>(obj_ult_actor, 0x48, 0x04u); // Actor::bHidden=1
        Check(bridge.IsComponentHiddenFast(h_ult), "pooled_hide_fast_detects_actor_bhidden");
        // 1D) Non-AActor outer (UPackage) is NEVER falsely read at Actor::bHidden offset!
        Check(!bridge.IsComponentHiddenFast(h_pkg), "pooled_hide_fast_ignores_non_actor_outer");
        // 1E) Restored to visible
        FakeUe54Memory::Put<uint8_t>(obj_ult_actor, 0x48, 0x00u);
        Check(!bridge.IsComponentHiddenFast(h_ult), "pooled_hide_fast_returns_visible_on_unhide");
    }

    // 2) End-to-end SpfUeRuntime pooled-actor auto-sleep & seamless wake-up for 60Hz Morphs + 20Hz Niagara Ground Traces
    {
        struct SleepMockBackend final : public IUeEngineBackend {
            std::unordered_map<UeComponentHandle, bool> hidden_map;
            std::unordered_map<UeComponentHandle, int> morph_calls;
            std::unordered_map<UeComponentHandle, float> last_morph;
            std::unordered_map<UeComponentHandle, int> trace_calls;
            std::unordered_map<UeComponentHandle, bool> niagara_vis;
            std::unordered_map<UeComponentHandle, int> niagara_vis_calls;
            int niagara_spawns = 0;
            UeComponentHandle next_child = 0x9000u;

            bool IsComponentAlive(UeComponentHandle) const override { return true; }
            bool IsComponentHiddenFast(UeComponentHandle comp) const override {
                auto it = hidden_map.find(comp);
                return it != hidden_map.end() && it->second;
            }
            void SetMaterialSectionVisible(UeComponentHandle, int, int, bool) override {}
            void SetMorphTargetWeight(UeComponentHandle comp, const std::string&, float w) override {
                ++morph_calls[comp];
                last_morph[comp] = w;
            }
            void SetMaterialScalarParam(UeComponentHandle, int, const std::string&, float) override {}
            UeComponentHandle SpawnAndAttachMesh(
                UeComponentHandle, const std::string&, const std::string&, bool,
                const std::array<float, 9>&, const std::string&, const std::string&) override { return 0; }
            void SetAttachmentVisible(UeComponentHandle, bool) override {}
            void DestroyAttachment(UeComponentHandle) override {}
            void PlayAnimationAsset(UeComponentHandle, const std::string&, AnimPlayMode, bool, float) override {}
            void StopAnimationAsset(UeComponentHandle, const std::string&) override {}
            UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle, const std::string&) override { return 0; }
            void DestroySecondaryAnimInstance(UeComponentHandle, UeAnimInstanceHandle) override {}
            void ResetSecondaryDynamics(UeAnimInstanceHandle) override {}
            UeComponentHandle SpawnAndAttachNiagaraEx(
                UeComponentHandle, const std::string&, const AttachmentDecl&) override {
                ++niagara_spawns;
                return ++next_child;
            }
            void SetNiagaraVisible(UeComponentHandle child, bool vis) override {
                niagara_vis[child] = vis;
                ++niagara_vis_calls[child];
            }
            bool TraceNiagaraGround(
                UeComponentHandle parent_comp, UeComponentHandle,
                const std::array<float, 3>&, float, NiagaraGroundTraceResult& out_res) override {
                ++trace_calls[parent_comp];
                out_res.traced = true;
                out_res.has_ground = true;
                out_res.ground_offset_z = -85.0f;
                return true;
            }
        };

        const std::string ini = R"(
[Mod]
format=1
id=rosy_sleep_test
name=Rosy Sleep
type=mod
[TargetBody]
meshes=/Game/Hero/SK_Rosy_Body
[ToggleGroupSkirt]
id=skirt
label=Skirt
key=NumPadTwo
managed=4
state.0.label=Show
state.0.hide=
state.1.label=Hide
state.1.hide=4
[ParameterDrive]
variable=$drive
type=float
default=0.1
min=0.0
max=1.0
[MorphVagina]
channel=VaginaOpen
value=$drive
[AttachPetals]
niagara=/Game/SPF/Rosy/VFX/NS_Rosy_SkirtPetals.NS_Rosy_SkirtPetals
visible=$group_skirt < 0.5
niagara.ground_trace=true
niagara.ground_trace_interval=0.05
)";
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniText(ini, "rosy_sleep.ini", doc) && CompileModProgramFromIni(doc, "", prog),
              "pooled_sleep_ini_compiles");

        SpfStateStore store;
        store.PublishGeneration({prog});
        SleepMockBackend bk;
        SpfUeRuntime rt;
        rt.SetBackend(&bk);
        ExprEvalContext env;

        const UeComponentHandle comp_world = 0x1001u;
        const UeComponentHandle comp_ult = 0x2002u;
        bk.hidden_map[comp_world] = false;
        bk.hidden_map[comp_ult] = false; // Visible during active Ultimate cast!

        Check(rt.OnComponentMeshBound(comp_world, "/Game/Hero/SK_Rosy_Body", "SK_Rosy_Body",
                                      EntitySource::World, false, false, store, env, true),
              "pooled_sleep_world_binds");
        Check(rt.OnComponentMeshBound(comp_ult, "/Game/Hero/SK_Rosy_Body", "SK_Rosy_Body",
                                      EntitySource::World, false, false, store, env, false),
              "pooled_sleep_ult_binds_visible_plays_vfx");
        const UeComponentHandle child_world = 0x9001u;
        const UeComponentHandle child_ult = 0x9002u;
        Check(bk.niagara_spawns == 2 && bk.niagara_vis[child_world] && bk.niagara_vis[child_ult],
              "pooled_sleep_both_visible_spawn_and_play_niagara");

        // Ultimate finishes -> game hides comp_ult back into actor pool!
        bk.hidden_map[comp_ult] = true;
        bk.morph_calls.clear();
        bk.trace_calls.clear();
        rt.ResetTickPerfBreakdown();

        // Simulate 10 continuous 60Hz ticks + 20Hz ground traces while comp_ult is hidden in pool:
        std::vector<RuntimeCommand> cmds;
        const int drive_idx = prog.FindVar("$drive");
        for (int i = 1; i <= 10; ++i) {
            cmds.clear();
            store.SetParameterValue("rosy_sleep_test", drive_idx, 0.1 + 0.08 * i, EventSource::Panel, env, cmds);
            rt.ApplyCommands(cmds, store, env, true); // skip_hidden_continuous = true!
            rt.StepNiagaraGroundTraces(0.05);
        }
        size_t vis_c = 0, hid_c = 0, npause_c = 0;
        rt.CollectComponentVisibilitySummary(vis_c, hid_c, npause_c);
        Check(bk.morph_calls[comp_world] == 10 && bk.morph_calls[comp_ult] == 0,
              "pooled_sleep_hidden_ult_skips_60hz_morphs_while_world_runs");
        Check(bk.trace_calls[comp_world] == 10 && bk.trace_calls[comp_ult] == 0 && !bk.niagara_vis[child_ult],
              "pooled_sleep_hidden_ult_pauses_niagara_and_skips_20hz_traces");
        Check(vis_c == 1 && hid_c == 1 && npause_c == 1 && rt.TickPerfBreakdown().hidden_skips >= 20u,
              "pooled_sleep_visibility_summary_and_perf_breakdown_accurate");

        // User casts 2nd Ultimate -> game unhides comp_ult!
        // Must wake Niagara (0 new spawns!), run fresh trace, and flush latest $drive=0.90 on Frame 0!
        bk.hidden_map[comp_ult] = false;
        const int spawns_before = bk.niagara_spawns;
        rt.StepNiagaraGroundTraces(0.05);
        Check(bk.niagara_spawns == spawns_before && bk.niagara_vis[child_ult] && bk.trace_calls[comp_ult] == 1,
              "pooled_sleep_ult_unhide_wakes_niagara_and_traces_zero_respawn");

        cmds.clear();
        store.SetParameterValue("rosy_sleep_test", drive_idx, 0.92, EventSource::Panel, env, cmds);
        rt.ApplyCommands(cmds, store, env, true);
        Check(bk.morph_calls[comp_ult] == 1 && std::fabs(bk.last_morph[comp_ult] - 0.92f) < 1e-4f,
              "pooled_sleep_ult_unhide_flushes_deferred_morph_immediately");
    }
}

void TestEmbeddedSeedPackBootstrapAndUpgrade() {
    const std::filesystem::path tmp_dir = "build/tests/tmp_embedded_seed_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);

    // 1) Fresh first-time init extracts all 33 files (configs + 29 DDS icons + default logic pack)
    EmbeddedSeedReport rep1;
    Check(EnsureEmbeddedSeedPack(tmp_dir.string(), &rep1) && rep1.fresh_init && rep1.decompressed &&
              rep1.failed == 0 && rep1.extracted >= 33 && rep1.upgraded == 0,
          "embedded_seed_fresh_extracts_all_files");
    Check(std::filesystem::is_regular_file(tmp_dir / "spf.ini", ec) &&
              std::filesystem::is_regular_file(tmp_dir / "game_profile.ini", ec) &&
              std::filesystem::is_regular_file(tmp_dir / "ue54_offsets.ini", ec) &&
              std::filesystem::is_regular_file(tmp_dir / "assets/icons/builtin/IC_Mod_Coat.dds", ec) &&
              std::filesystem::is_regular_file(tmp_dir / "logic/SPF_Global_MaterialOverride/mod.ini", ec),
          "embedded_seed_expected_files_exist");

    // 2) User customizes spf.ini, creates game_profile.user.ini, and deletes optional default logic pack
    {
        std::ofstream f(tmp_dir / "spf.ini", std::ios::app);
        f << "\n; USER_CUSTOM_MARKER\n";
    }
    {
        std::ofstream uf(tmp_dir / "game_profile.user.ini");
        uf << "[CharacterNames]\nCustomTest=UserAlias\n";
    }
    std::filesystem::remove(tmp_dir / "logic/SPF_Global_MaterialOverride/mod.ini", ec);

    // Steady-state second run takes ZERO-decomp fast path, preserves user edits AND deletion of logic pack!
    EmbeddedSeedReport rep2;
    Check(EnsureEmbeddedSeedPack(tmp_dir.string(), &rep2) && !rep2.fresh_init && !rep2.decompressed &&
              rep2.extracted == 0 && rep2.upgraded == 0 && rep2.skipped == rep2.total_entries,
          "embedded_seed_steady_state_zero_decomp_fast_path");
    Check(!std::filesystem::exists(tmp_dir / "logic/SPF_Global_MaterialOverride/mod.ini", ec),
          "embedded_seed_respects_user_deleted_logic_pack");

    // 3) Outdated disk game_profile.ini (v2 < embedded v4) auto-upgrades while preserving spf.ini & user overlay
    {
        std::ofstream pf(tmp_dir / "game_profile.ini", std::ios::trunc);
        pf << "[Meta]\nprofile_version=2\n";
    }
    EmbeddedSeedReport rep3;
    Check(EnsureEmbeddedSeedPack(tmp_dir.string(), &rep3) && rep3.decompressed &&
              rep3.upgraded == 1 && rep3.extracted == 0 && rep3.failed == 0,
          "embedded_seed_auto_upgrades_older_game_profile");
    {
        GameProfileConfig prof;
        std::string err;
        bool user_loaded = false;
        Check(LoadGameProfileWithUserOverlay((tmp_dir / "game_profile.ini").string(), prof, &err, &user_loaded) &&
                  static_cast<uint32_t>(prof.profile_version) == GetEmbeddedSeedProfileVersion() && user_loaded,
              "embedded_seed_upgraded_profile_loads_with_user_overlay");
        std::ifstream sf(tmp_dir / "spf.ini");
        const std::string spf_txt((std::istreambuf_iterator<char>(sf)), std::istreambuf_iterator<char>());
        Check(spf_txt.find("USER_CUSTOM_MARKER") != std::string::npos,
              "embedded_seed_upgrade_preserves_user_spf_ini");
    }

    // 4) Newer disk game_profile.ini (v99) is preserved, while a single deleted icon self-heals
    {
        std::ofstream pf(tmp_dir / "game_profile.ini", std::ios::trunc);
        pf << "[Meta]\nprofile_version=99\n";
    }
    std::filesystem::remove(tmp_dir / "assets/icons/builtin/IC_Mod_Coat.dds", ec);
    EmbeddedSeedReport rep4;
    Check(EnsureEmbeddedSeedPack(tmp_dir.string(), &rep4) && rep4.decompressed &&
              rep4.extracted == 1 && rep4.upgraded == 0 && rep4.failed == 0 &&
              std::filesystem::is_regular_file(tmp_dir / "assets/icons/builtin/IC_Mod_Coat.dds", ec),
          "embedded_seed_heals_missing_icon_and_preserves_newer_profile");

    // 5) Legacy v2.0.0 logic/SPF_Global_MaterialOverride/mod.ini upgrades in-place to embedded v2.2.0
    {
        std::ofstream lf(tmp_dir / "logic/SPF_Global_MaterialOverride/mod.ini", std::ios::trunc);
        lf << "[Mod]\nformat=1\nid=SPF_Global_MaterialOverride\nname=旧版\nversion=2.0.0\ntype=logic\n";
    }
    EmbeddedSeedReport rep5;
    Check(EnsureEmbeddedSeedPack(tmp_dir.string(), &rep5) && rep5.decompressed &&
              rep5.upgraded == 1 && rep5.extracted == 0 && rep5.failed == 0,
          "embedded_seed_auto_upgrades_legacy_builtin_logic_mod");
    {
        IniDocument ldoc;
        ModProgram lprog;
        Check(ParseIniFile((tmp_dir / "logic/SPF_Global_MaterialOverride/mod.ini").string(), ldoc) &&
                  CompileModProgramFromIni(ldoc, (tmp_dir / "logic/SPF_Global_MaterialOverride").string(), lprog) &&
                  lprog.display_name_i18n.Find("en") != nullptr &&
                  lprog.display_name_i18n.Find("ja") != nullptr &&
                  lprog.display_name_i18n.Find("ko") != nullptr &&
                  lprog.display_name_i18n.Find("ru") != nullptr,
              "embedded_seed_upgraded_builtin_logic_has_6_languages");
    }

    std::filesystem::remove_all(tmp_dir, ec);
}

void TestMultiLanguageI18nGlossaryAndExtensions() {
    // 1) All 6 built-in UI language tables must have 100% matching printf format specifiers
    std::string fmt_err;
    Check(ValidateBuiltinUiFormatSpecifiers(&fmt_err), "i18n_builtin_ui_format_specifiers_match");

    // 2) GlobalConfig multi-language & panel settings round-trip
    const std::filesystem::path tmp_dir = "build/tests/tmp_i18n_ext_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir / "i18n", ec);
    {
        GlobalConfig cfg = GlobalConfig::Defaults();
        cfg.language = "ja";
        cfg.auto_translate_mod_labels = false;
        cfg.show_entity_badges = false;
        cfg.show_header_quick_controls = false;
        cfg.show_footer_bar = false;
        cfg.hotkey_conflict_policy = "world_first";
        cfg.auto_hot_reload = false;
        const std::string cfg_path = (tmp_dir / "spf.ini").string();
        GlobalConfig loaded;
        Check(SaveGlobalConfig(cfg_path, cfg) && LoadGlobalConfig(cfg_path, loaded) &&
                  loaded.language == "ja" && !loaded.auto_translate_mod_labels &&
                  !loaded.show_entity_badges && !loaded.show_header_quick_controls &&
                  !loaded.show_footer_bar && loaded.hotkey_conflict_policy == "world_first" &&
                  !loaded.auto_hot_reload,
              "i18n_global_config_settings_roundtrip");

        cfg.language = "auto";
        Check(SaveGlobalConfig(cfg_path, cfg) && LoadGlobalConfig(cfg_path, loaded) &&
                  loaded.language == "auto",
              "i18n_global_config_auto_language_roundtrip");
    }

    // 3) Built-in SPF_Global_MaterialOverride ships all 6 languages
    {
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniFile("examples/SPF_Global_MaterialOverride/mod.ini", doc) &&
                  CompileModProgramFromIni(doc, "examples/SPF_Global_MaterialOverride", prog),
              "i18n_compile_global_material_override_6lang");
        bool all_langs_ok = prog.display_name_i18n.Find("zh-tw") && prog.display_name_i18n.Find("en") &&
                            prog.display_name_i18n.Find("ja") && prog.display_name_i18n.Find("ko") &&
                            prog.display_name_i18n.Find("ru");
        for (const auto& p : prog.parameters) {
            if (!p.is_public) continue;
            if (!p.label_i18n.Find("en") || !p.label_i18n.Find("ja") ||
                !p.label_i18n.Find("ko") || !p.label_i18n.Find("ru") || !p.label_i18n.Find("zh-tw")) {
                all_langs_ok = false;
                break;
            }
        }
        for (const auto& a : prog.actions) {
            if (!a.is_public) continue;
            if (!a.label_i18n.Find("en") || !a.label_i18n.Find("ja") ||
                !a.label_i18n.Find("ko") || !a.label_i18n.Find("ru") || !a.label_i18n.Find("zh-tw")) {
                all_langs_ok = false;
                break;
            }
        }
        Check(all_langs_ok, "i18n_global_material_override_full_6lang_coverage");
    }

    // 4) Plan A: Bidirectional offline Mod glossary + composite phrases + strict confidence gate
    {
        bool auto_flag = false;
        Check(TranslateRawModLabel("外套", "en", nullptr, &auto_flag) == "Coat" && auto_flag,
              "i18n_glossary_zh_to_en_coat");
        Check(TranslateRawModLabel("外套", "ja", nullptr, &auto_flag) == "コート" && auto_flag,
              "i18n_glossary_zh_to_ja_coat");
        Check(TranslateRawModLabel("外套", "ko", nullptr, &auto_flag) == "코트" && auto_flag,
              "i18n_glossary_zh_to_ko_coat");
        Check(TranslateRawModLabel("外套", "ru", nullptr, &auto_flag) == "Пальто" && auto_flag,
              "i18n_glossary_zh_to_ru_coat");
        Check(TranslateRawModLabel("Black Stockings", "zh", nullptr, &auto_flag) == "黑丝" && auto_flag,
              "i18n_glossary_en_to_zh_stockings");
        Check(TranslateRawModLabel("Black Stockings", "zh-tw", nullptr, &auto_flag) == "黑絲" && auto_flag,
              "i18n_glossary_en_to_zhtw_stockings");
        Check(TranslateRawModLabel("スカート", "zh", nullptr, &auto_flag) == "裙子" && auto_flag,
              "i18n_glossary_ja_to_zh_skirt");
        Check(TranslateRawModLabel("코트", "en", nullptr, &auto_flag) == "Coat" && auto_flag,
              "i18n_glossary_ko_to_en_coat");
        Check(TranslateRawModLabel("裙摆透明度", "en", nullptr, &auto_flag) == "Skirt Hem Opacity" && auto_flag,
              "i18n_glossary_composite_zh_to_en");
        Check(TranslateRawModLabel("隐藏槽位 2", "en", nullptr, &auto_flag) == "Hide Slot 2" && auto_flag,
              "i18n_template_hide_slot_en");
        Check(TranslateRawModLabel("隐藏槽位 2", "ja", nullptr, &auto_flag) == "スロット 2 を非表示" && auto_flag,
              "i18n_template_hide_slot_ja");
        Check(TranslateRawModLabel("作者预设 1 (隐藏 2, 3)", "en", nullptr, &auto_flag) == "Author Preset 1 (Hide 2, 3)" && auto_flag,
              "i18n_template_author_preset_en");
        Check(TranslateRawModLabel("Rosy · 槽位控制", "en", nullptr, &auto_flag) == "Rosy · Slot Controls" && auto_flag,
              "i18n_delimited_segment_mixed_proper_name");
        // Strict confidence gate: poetic/untranslatable names MUST stay untouched (never mangled!)
        Check(TranslateRawModLabel("星尘咏叹调", "en", nullptr, &auto_flag) == "星尘咏叹调" && !auto_flag,
              "i18n_confidence_gate_preserves_unmatched_zh");
        Check(TranslateRawModLabel("Crimson Aria", "zh", nullptr, &auto_flag) == "Crimson Aria" && !auto_flag,
              "i18n_confidence_gate_preserves_unmatched_en");
    }

    // 5) Language Extensibility: custom _SPF\i18n\ui.es.ini + glossary.user.ini + per-mod DemoExtMod.es.ini
    {
        {
            std::ofstream uf(tmp_dir / "i18n/ui.es.ini");
            uf << "[Language]\ncode=es\nname=Español\nshort=ES\nfallback=en\n\n"
               << "[UI]\nSettings=Ajustes\nCharacters=Personajes\n";
        }
        {
            std::ofstream gf(tmp_dir / "glossary.user.ini");
            gf << "[Glossary]\nt1=zh:白银之城 | en:Silver Palace | es:Palacio de Plata\n\n"
               << "[Override.es]\n外套=Abrigo\n";
        }
        {
            std::ofstream mf(tmp_dir / "i18n/DemoExtMod.es.ini");
            mf << "[Mod]\nname=Vestido de Rosa\n\n[ToggleGroupCoat]\nlabel=Abrigo Real\nstate.0.label=Normal\n";
        }

        ReloadExternalI18nExtensions(tmp_dir.string());
        const auto ext = GetExternalI18nSnapshot();
        const auto langs = ListAvailableLanguages(ext.get());
        bool found_es = false;
        for (const auto& l : langs) {
            if (l.code == "es" && l.native_name == "Español" && l.short_tag == "ES" && !l.builtin) {
                found_es = true;
            }
        }
        Check(found_es, "i18n_ext_discovers_custom_ui_language_pack");
        Check(std::string(TranslateUiText("es", "设置", "Settings", ext.get())) == "Ajustes" &&
                  std::string(TranslateUiText("es", "快捷键", "Hotkeys", ext.get())) == "Hotkeys",
              "i18n_ext_ui_override_and_fallback");
        bool ext_auto = false;
        Check(TranslateRawModLabel("白银之城", "es", ext.get(), &ext_auto) == "Palacio de Plata" && ext_auto &&
                  TranslateRawModLabel("外套", "es", ext.get(), &ext_auto) == "Abrigo" && ext_auto,
              "i18n_ext_user_glossary_and_override");

        const char* demo_ini =
            "[Mod]\nformat=1\nid=DemoExtMod\nname=红蔷薇礼服\ntype=mod\n"
            "[TargetBody]\nmeshes=/Game/Hero/Rosy/SK_Rosy\n"
            "[ToggleGroupCoat]\nid=coat\nlabel=外套\nmanaged=0\nstate.0.label=默认\nstate.1.label=隐藏\nstate.1.hide=0\n";
        IniDocument ddoc;
        ModProgram dprog;
        Check(ParseIniText(demo_ini, "demo.ini", ddoc) && CompileModProgramFromIni(ddoc, "", dprog) &&
                  ApplyExternalModTranslations(dprog, tmp_dir.string()) == 1,
              "i18n_ext_per_mod_translation_pack_applied");
        Check(ResolveLocalizedModText(dprog.display_name, &dprog.display_name_i18n, "es", true, ext.get()) == "Vestido de Rosa" &&
                  ResolveLocalizedModText(dprog.toggle_groups[0].label, &dprog.toggle_groups[0].label_i18n, "es", true, ext.get()) == "Abrigo Real",
              "i18n_ext_per_mod_override_takes_priority");

        ReloadExternalI18nExtensions({});
    }

    std::filesystem::remove_all(tmp_dir, ec);
}

void TestNativeActionAndFacialExpressionSystem() {
    // 1) Compiler validation: component=, section=, stop_on_release=, sync_anim=
    {
        const char* valid_ini = R"(
[Mod]
format=1
id=FacialActionCompileTest
name=FacialActionCompileTest
type=mod

[TargetMesh]
meshes=/Game/ArtRes/CharRes/Hero/Rosy/SK_RosyDefault_C_Body01

[MorphFaceSmile]
component=face
channel=Face_Smile
default=0.0
min=0.0
max=1.0

[MorphHeadBlink]
component=head
channel=Face_Blink
default=0.0

[MorphHairFluff]
component=hair
channel=Hair_Fluff
default=0.25

[AnimVarFaceWeight]
component=face
property=SpfFaceWeight
value=$morph_face_smile

[AnimationFaceSmile]
component=face
asset=/Game/ArtRes/AnimRes/Hero/Rosy/PlotEdit/Facial/AN_Plot_Rosy_ES_Smile
slot=DefaultSlot
loop=true
blend_in=0.15
blend_out=0.2

[AnimationWave]
component=body
asset=/Game/Mods/Rosy/AM_Wave
slot=DefaultUpperBody
section=Loop
key=F7
modifier=Alt
stop_on_release=true
sync_anim=FaceSmile, AnimationFaceSmile
loop=true
)";
        IniDocument doc;
        ModProgram prog;
        Check(ParseIniText(valid_ini, "facial_valid.ini", doc) && CompileModProgramFromIni(doc, "", prog),
              "facial_action_valid_ini_compiles");
        Check(prog.morph_bindings.size() == 3 &&
                  prog.morph_bindings[0].target_component == MeshComponentTarget::Face &&
                  prog.morph_bindings[1].target_component == MeshComponentTarget::Face &&
                  prog.morph_bindings[2].target_component == MeshComponentTarget::Hair,
              "facial_action_morph_component_targets_parsed");
        Check(prog.anim_vars.size() == 1 &&
                  prog.anim_vars[0].target_component == MeshComponentTarget::Face,
              "facial_action_animvar_component_target_parsed");
        Check(prog.animations.size() == 2 &&
                  prog.animations[0].target_component == MeshComponentTarget::Face &&
                  prog.animations[1].target_component == MeshComponentTarget::Body &&
                  prog.animations[1].section_name == "Loop" &&
                  prog.animations[1].stop_on_release &&
                  prog.animations[1].sync_anims.size() == 1 &&
                  EqualsIgnoreCase(prog.animations[1].sync_anims[0], "FaceSmile"),
              "facial_action_anim_fields_and_dedup_sync_parsed");
        bool has_hold_kb = false;
        for (const auto& kb : prog.key_bindings) {
            if (kb.anim_index == 1 && kb.trigger == KeyTriggerType::Hold) has_hold_kb = true;
        }
        Check(has_hold_kb, "facial_action_stop_on_release_registers_hold_trigger");
    }

    // 2) Negative compiler diagnostics: invalid component, unknown sync_anim, self-referencing sync_anim
    {
        auto expect_compile_fail = [](const char* ini_txt, const char* substr, const char* test_name) {
            IniDocument d;
            ModProgram p;
            const bool ok = ParseIniText(ini_txt, "bad.ini", d) && CompileModProgramFromIni(d, "", p);
            bool found_msg = false;
            for (const auto& diag : p.diagnostics) {
                if (diag.message.find(substr) != std::string::npos) found_msg = true;
            }
            Check(!ok && found_msg, test_name);
        };
        expect_compile_fail(
            "[Mod]\nformat=1\nid=BadComp1\nname=BadComp1\ntype=mod\n"
            "[MorphA]\ncomponent=shoulder\nchannel=A\n",
            "Invalid component target", "facial_action_rejects_invalid_morph_component");
        expect_compile_fail(
            "[Mod]\nformat=1\nid=BadComp2\nname=BadComp2\ntype=mod\n"
            "[AnimVarA]\ncomponent=wing\nproperty=P\nvalue=1.0\n",
            "Invalid component target", "facial_action_rejects_invalid_animvar_component");
        expect_compile_fail(
            "[Mod]\nformat=1\nid=BadComp3\nname=BadComp3\ntype=mod\n"
            "[AnimationA]\ncomponent=foot\nasset=/Game/A\n",
            "Invalid component target", "facial_action_rejects_invalid_anim_component");
        expect_compile_fail(
            "[Mod]\nformat=1\nid=BadSync1\nname=BadSync1\ntype=mod\n"
            "[AnimationA]\nasset=/Game/A\nsync_anim=DoesNotExist\n",
            "Unknown animation referenced in sync_anim", "facial_action_rejects_unknown_sync_anim");
        expect_compile_fail(
            "[Mod]\nformat=1\nid=BadSync2\nname=BadSync2\ntype=mod\n"
            "[AnimationA]\nasset=/Game/A\nsync_anim=A\n",
            "cannot reference itself", "facial_action_rejects_self_sync_anim");
    }

    // 3) Full runtime simulation: Sibling Face/Hair routing, Slot isolation, Montage section,
    //    Hold press/release (modifier-released-first), Cycle-safe sync_anim, LeaderPose fallback,
    //    ToggleGroup expression switching, F11 pause restore & Body unregister cleanup!
    constexpr UeComponentHandle kBody = 0x9001ULL;
    constexpr UeComponentHandle kFace = 0x9002ULL;
    constexpr UeComponentHandle kHair = 0x9003ULL;
    struct FacialMockBackend : public IUeEngineBackend {
        bool face_has_anim_inst = true;
        struct PlayEv {
            UeComponentHandle comp = 0;
            std::string asset;
            std::string slot;
            std::string section;
            bool loop = false;
        };
        struct StopEv {
            UeComponentHandle comp = 0;
            std::string asset;
        };
        std::vector<PlayEv> plays;
        std::vector<StopEv> stops;
        std::unordered_map<UeComponentHandle, std::unordered_map<std::string, float>> morphs;
        std::unordered_map<UeComponentHandle, std::unordered_map<std::string, double>> anim_vars;

        UeComponentHandle ResolveSiblingMeshComponent(UeComponentHandle parent_comp, MeshComponentTarget target) override {
            if (parent_comp != kBody) return (target == MeshComponentTarget::Body) ? parent_comp : 0;
            if (target == MeshComponentTarget::Face) return kFace;
            if (target == MeshComponentTarget::Hair) return kHair;
            return kBody;
        }
        bool HasLiveAnimInstance(UeComponentHandle comp) const override {
            if (comp == kFace) return face_has_anim_inst;
            return true;
        }
        void SetMaterialSectionVisible(UeComponentHandle, int, int, bool) override {}
        void SetMorphTargetWeight(UeComponentHandle comp, const std::string& morph_name, float weight) override {
            morphs[comp][morph_name] = weight;
        }
        void SetMaterialScalarParam(UeComponentHandle, int, const std::string&, float) override {}
        void SetAnimInstanceScalarProperty(UeComponentHandle comp, const std::string& prop_name, double value) override {
            anim_vars[comp][prop_name] = value;
        }
        UeComponentHandle SpawnAndAttachMesh(
            UeComponentHandle, const std::string&, const std::string&, bool,
            const std::array<float, 9>&, const std::string&, const std::string&) override { return 0; }
        void SetAttachmentVisible(UeComponentHandle, bool) override {}
        void DestroyAttachment(UeComponentHandle) override {}
        void PlayAnimationAsset(UeComponentHandle, const std::string&, AnimPlayMode, bool, float) override {}
        void StopAnimationAsset(UeComponentHandle, const std::string&) override {}
        void PlayCharacterAnimationAsset(
            UeComponentHandle comp, const std::string& ue_asset_path, AnimPlayMode,
            const std::string& slot_name, bool loop, float, float, float,
            PhysicsPhase = PhysicsPhase::Auto, const std::string& section_name = {}) override {
            plays.push_back({comp, ue_asset_path, slot_name, section_name, loop});
        }
        void StopCharacterAnimationAsset(UeComponentHandle comp, const std::string& ue_asset_path, float) override {
            stops.push_back({comp, ue_asset_path});
        }
        UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle, const std::string&) override { return 0; }
        void DestroySecondaryAnimInstance(UeComponentHandle, UeAnimInstanceHandle) override {}
        void ResetSecondaryDynamics(UeAnimInstanceHandle) override {}
    };

    const char* rt_ini = R"(
[Mod]
format=1
id=RosyExprRuntimeTest
name=RosyExprRuntimeTest
type=mod

[TargetMesh]
meshes=/Game/ArtRes/CharRes/Hero/Rosy/SK_RosyDefault_C_Body01

[ToggleGroupExpr]
id=expr
label=表情
state.0.label=默认
state.1.label=微笑
state.2.label=害羞

[MorphFaceBlush]
component=face
channel=Face_Blush
default=0.4

[MorphHairBangs]
component=hair
channel=Hair_Bangs
default=0.3

[AnimVarFaceAlpha]
component=face
property=SpfFaceAlpha
value=$morph_face_blush

[AnimationExprSmile]
component=face
asset=/Game/ArtRes/AnimRes/Hero/Rosy/PlotEdit/Facial/AN_Plot_Rosy_ES_Smile
slot=DefaultSlot
loop=true
auto=true
when=$group_expr == 1

[AnimationExprShy]
component=face
asset=/Game/ArtRes/AnimRes/Hero/Rosy/PlotEdit/Facial/AN_Plot_Rosy_ES_Shy
slot=DefaultSlot
loop=true
auto=true
when=$group_expr == 2

[AnimationHoldWave]
component=body
asset=/Game/Mods/Rosy/AM_Wave
slot=DefaultSlot
section=WaveLoop
key=F7
modifier=Alt
stop_on_release=true
sync_anim=WaveFace
loop=true

[AnimationWaveFace]
component=face
asset=/Game/ArtRes/AnimRes/Hero/Rosy/PlotEdit/Facial/AN_Plot_Rosy_ES_Laugh
slot=DefaultSlot
loop=true

[AnimationCycleA]
component=body
asset=/Game/Mods/Rosy/AM_CycleA
slot=DefaultUpperBody
sync_anim=CycleB
loop=true

[AnimationCycleB]
component=face
asset=/Game/ArtRes/AnimRes/Hero/Rosy/PlotEdit/Facial/AN_Plot_Rosy_EA_Blink
slot=DefaultUpperBody
sync_anim=CycleA
loop=true
)";
    IniDocument rdoc;
    ModProgram rprog;
    Check(ParseIniText(rt_ini, "rosy_expr_rt.ini", rdoc) && CompileModProgramFromIni(rdoc, "", rprog),
          "facial_rt_ini_compiles");

    SpfStateStore store;
    store.PublishGeneration({rprog});
    FacialMockBackend backend;
    SpfUeRuntime rt;
    rt.SetBackend(&backend);
    ExprEvalContext env;

    // Bind Body mesh -> Frame 0 applies Face/Hair morphs & Face AnimVar to sibling handles!
    Check(rt.OnComponentMeshBound(
              kBody,
              "/Game/ArtRes/CharRes/Hero/Rosy/SK_RosyDefault_C_Body01",
              "SK_RosyDefault_C_Body01", EntitySource::World, false, false, store, env, true),
          "facial_rt_body_bound");
    Check(std::fabs(backend.morphs[kFace]["Face_Blush"] - 0.4f) < 1e-3f &&
              std::fabs(backend.morphs[kHair]["Hair_Bangs"] - 0.3f) < 1e-3f &&
              std::fabs(backend.anim_vars[kFace]["SpfFaceAlpha"] - 0.4) < 1e-3 &&
              backend.morphs[kBody].empty(),
          "facial_rt_sibling_morphs_and_animvar_routed_to_face_and_hair");
    Check(backend.plays.empty(), "facial_rt_no_expr_played_when_group_is_0");

    // 3a) Hold-to-play (Alt+F7): press starts Body AM_Wave (section=WaveLoop) + synced Face AN_Plot_Rosy_ES_Laugh
    //     Both use slot=DefaultSlot on DIFFERENT components (Body vs Face) -> ZERO slot preemption!
    SpfInputRouter router;
    const std::unordered_set<std::string> active_mods = {"RosyExprRuntimeTest"};
    const auto down_res = router.OnKeyEvent(VK_F7, true, kModAlt, store, env, &active_mods);
    Check(down_res.consumed && !down_res.commands.empty(), "facial_rt_hold_key_down_consumed");
    rt.ApplyCommands(down_res.commands, store, env);
    Check(backend.plays.size() == 2 && backend.stops.empty() &&
              backend.plays[0].comp == kBody &&
              backend.plays[0].asset == "/Game/Mods/Rosy/AM_Wave" &&
              backend.plays[0].section == "WaveLoop" &&
              backend.plays[1].comp == kFace &&
              backend.plays[1].asset == "/Game/ArtRes/AnimRes/Hero/Rosy/PlotEdit/Facial/AN_Plot_Rosy_ES_Laugh",
          "facial_rt_hold_press_plays_body_with_section_and_synced_face_without_slot_conflict");

    // Release Alt BEFORE releasing F7 (modifier-released-first!) -> STILL stops BOTH Body and Face cleanly!
    backend.plays.clear();
    backend.stops.clear();
    const auto up_res = router.OnKeyEvent(VK_F7, false, kModNone, store, env, &active_mods);
    Check(up_res.consumed && !up_res.commands.empty(), "facial_rt_hold_release_alt_first_consumed");
    rt.ApplyCommands(up_res.commands, store, env);
    Check(backend.stops.size() == 2 &&
              backend.stops[0].comp == kBody &&
              backend.stops[1].comp == kFace,
          "facial_rt_hold_release_stops_both_body_and_face");

    // 3b) Cycle-safe sync_anim (CycleA <-> CycleB) terminates cleanly on Play and Stop
    backend.plays.clear();
    backend.stops.clear();
    std::vector<RuntimeCommand> cyc_cmds;
    store.SetAnimationPlaying("RosyExprRuntimeTest", "CycleA", true, false, &cyc_cmds);
    cyc_cmds.push_back({RuntimeCommand::Kind::PlayAnim, "RosyExprRuntimeTest", "CycleA", 0.0, EventSource::Panel});
    rt.ApplyCommands(cyc_cmds, store, env);
    Check(backend.plays.size() == 2 &&
              backend.plays[0].comp == kBody &&
              backend.plays[1].comp == kFace,
          "facial_rt_cycle_sync_play_terminates_and_plays_both");
    cyc_cmds.clear();
    store.SetAnimationPlaying("RosyExprRuntimeTest", "CycleA", false, true, &cyc_cmds);
    cyc_cmds.push_back({RuntimeCommand::Kind::StopAnim, "RosyExprRuntimeTest", "CycleA", 0.0, EventSource::Panel});
    rt.ApplyCommands(cyc_cmds, store, env);
    Check(backend.stops.size() == 2, "facial_rt_cycle_sync_stop_terminates_and_stops_both");

    // 3c) ToggleGroup expression switching (0 -> 1 Smile -> 2 Shy -> 0 off)
    backend.plays.clear();
    backend.stops.clear();
    std::vector<RuntimeCommand> expr_cmds;
    Check(store.SetToggleGroupState("RosyExprRuntimeTest", 0, 1, EventSource::Panel, env, expr_cmds),
          "facial_rt_expr_set_1");
    rt.ApplyCommands(expr_cmds, store, env);
    Check(backend.plays.size() == 1 && backend.plays[0].comp == kFace &&
              backend.plays[0].asset.find("ES_Smile") != std::string::npos,
          "facial_rt_expr_1_plays_smile_on_face");

    backend.plays.clear();
    backend.stops.clear();
    expr_cmds.clear();
    store.SetToggleGroupState("RosyExprRuntimeTest", 0, 2, EventSource::Panel, env, expr_cmds);
    rt.ApplyCommands(expr_cmds, store, env);
    Check(backend.stops.size() == 1 && backend.stops[0].comp == kFace &&
              backend.stops[0].asset.find("ES_Smile") != std::string::npos &&
              backend.plays.size() == 1 && backend.plays[0].comp == kFace &&
              backend.plays[0].asset.find("ES_Shy") != std::string::npos,
          "facial_rt_expr_2_stops_smile_and_plays_shy_on_face");

    // 3d) F11 Global Pause cleanly stops Face anim and zeroes Face/Hair morphs & Face AnimVar!
    backend.stops.clear();
    store.SetGlobalPaused(true);
    rt.ResyncAllComponents(store, env);
    Check(backend.stops.size() == 1 && backend.stops[0].comp == kFace &&
              std::fabs(backend.morphs[kFace]["Face_Blush"]) < 1e-4f &&
              std::fabs(backend.morphs[kHair]["Hair_Bangs"]) < 1e-4f &&
              std::fabs(backend.anim_vars[kFace]["SpfFaceAlpha"]) < 1e-4,
          "facial_rt_f11_pause_stops_face_anim_and_zeroes_sibling_morphs_and_animvars");

    // 3e) LeaderPose fallback: Face has NO own AnimInstance -> Face anim & AnimVar fall back to Body,
    //     while Face Morphs STILL write directly to Face component!
    store.SetGlobalPaused(false);
    backend.face_has_anim_inst = false;
    backend.plays.clear();
    backend.morphs.clear();
    backend.anim_vars.clear();
    // F11 unpause automatically restores auto_play expression state (no manual PlayAnim needed!)
    rt.ResyncAllComponents(store, env);
    Check(backend.plays.size() == 1 && backend.plays[0].comp == kBody &&
              backend.plays[0].asset.find("ES_Shy") != std::string::npos &&
              std::fabs(backend.morphs[kFace]["Face_Blush"] - 0.4f) < 1e-3f &&
              std::fabs(backend.anim_vars[kBody]["SpfFaceAlpha"] - 0.4) < 1e-3,
          "facial_rt_leaderpose_fallback_plays_anim_on_body_while_keeping_morph_on_face");

    // 3f) Body unregister cleanly stops active anim and zeroes Face morphs!
    backend.face_has_anim_inst = true;
    backend.stops.clear();
    rt.OnComponentUnregistered(kBody, false);
    Check(backend.stops.size() == 1 &&
              std::fabs(backend.morphs[kFace]["Face_Blush"]) < 1e-4f,
          "facial_rt_unregister_stops_anim_and_zeroes_face_morphs");

    // 4) Pre-release audit regressions:
    //    - Multi-section Montage (same asset, different sections) MUST NOT self-kill & MUST hand off in-place!
    //    - Live costume swap (in_ue_lifecycle_hook=true) MUST defer sibling Face anim/morph cleanup & drain cleanly!
    //    - sync_anim= MUST respect parent when= gate!
    //    - F11 unpause MUST restore unconditional sync_anim companion & recompute anim.*.playing consumers!
    //    - stop_on_release=true (Hold) MUST release cleanly on panel open, focus loss, and off-screen!
    {
        const char* kAuditIni = R"(
[Mod]
format=1
id=AuditAnimMod
name=AuditAnimMod

[TargetMesh]
meshes=/Game/Char/SK_AuditBody

[ParameterPose]
variable=$pose
type=int
default=1
min=0
max=2

[ParameterCombat]
variable=$combat
type=bool
default=0

[ParameterDerivedAnimFlag]
variable=$derived_flag
type=float
value=anim.SyncFace.playing

[AnimationPoseA]
id=PoseA
asset=/Game/Anim/AM_SharedPoses
section=PoseA
loop=true
auto=true
when=$pose == 1

[AnimationPoseB]
id=PoseB
asset=/Game/Anim/AM_SharedPoses
section=PoseB
loop=true
auto=true
when=$pose == 2

[AnimationGatedParent]
id=GatedParent
asset=/Game/Anim/AM_CombatBody
when=$combat == 1
sync_anim=GatedFace

[AnimationGatedFace]
id=GatedFace
component=face
asset=/Game/Anim/AS_CombatFace
loop=true

[AnimationAutoRoot]
id=AutoRoot
asset=/Game/Anim/AM_AutoIdle
slot=SpfAutoSlot
loop=true
auto=true
sync_anim=SyncFace

[AnimationSyncFace]
id=SyncFace
component=face
asset=/Game/Anim/AS_SyncFace
slot=SpfFaceSlot
loop=true

[AnimationHoldEmote]
id=HoldEmote
asset=/Game/Anim/AM_HoldWave
slot=SpfHoldSlot
key=H
stop_on_release=true

[MorphFaceTest]
component=face
channel=Face_Smile
default=0.75
)";
        IniDocument adoc;
        ModProgram aprog;
        Check(ParseIniText(kAuditIni, "AuditAnimMod/mod.ini", adoc) &&
                  CompileModProgramFromIni(adoc, "AuditAnimMod", aprog),
              "audit_anim_compile_ok");
        SpfStateStore astore;
        astore.PublishGeneration({aprog});
        SpfUeRuntime art;
        art.SetBackend(&backend);
        backend.plays.clear();
        backend.stops.clear();
        backend.morphs.clear();
        backend.face_has_anim_inst = true;

        // 4a) Multi-section Montage: PoseA plays on initial bind and MUST NOT be killed by inactive PoseB!
        Check(art.OnComponentMeshBound(kBody, "/Game/Char/SK_AuditBody", "SK_AuditBody",
                                       EntitySource::World, false, false, astore, env, true),
              "audit_anim_bind_ok");
        bool pose_a_played = false;
        for (const auto& p : backend.plays) {
            if (p.asset == "/Game/Anim/AM_SharedPoses" && p.section == "PoseA") pose_a_played = true;
        }
        bool shared_stopped = false;
        for (const auto& s : backend.stops) {
            if (s.asset == "/Game/Anim/AM_SharedPoses") shared_stopped = true;
        }
        Check(pose_a_played && !shared_stopped, "audit_multisection_pose_a_not_killed_by_pose_b");

        // 4b) Switching $pose 1 -> 2 hands off to PoseB in-place WITHOUT calling StopCharacterAnimationAsset!
        const int pose_idx = aprog.var_to_index.at("$pose");
        backend.plays.clear();
        backend.stops.clear();
        std::vector<RuntimeCommand> acmds;
        astore.SetParameterValue("AuditAnimMod", pose_idx, 2.0, EventSource::Panel, env, acmds);
        art.ApplyCommands(acmds, astore, env);
        bool pose_b_played = false;
        for (const auto& p : backend.plays) {
            if (p.asset == "/Game/Anim/AM_SharedPoses" && p.section == "PoseB") pose_b_played = true;
        }
        shared_stopped = false;
        for (const auto& s : backend.stops) {
            if (s.asset == "/Game/Anim/AM_SharedPoses") shared_stopped = true;
        }
        Check(pose_b_played && !shared_stopped, "audit_multisection_handoff_inplace_without_stop");

        // 4c) Setting $pose = 0 cleanly stops the shared Montage
        backend.stops.clear();
        acmds.clear();
        astore.SetParameterValue("AuditAnimMod", pose_idx, 0.0, EventSource::Panel, env, acmds);
        art.ApplyCommands(acmds, astore, env);
        shared_stopped = false;
        for (const auto& s : backend.stops) {
            if (s.asset == "/Game/Anim/AM_SharedPoses") shared_stopped = true;
        }
        Check(shared_stopped, "audit_multisection_stops_cleanly_when_none_active");

        // 4d) sync_anim= respects parent's when= gate ($combat == 0 -> GatedFace MUST NOT start!)
        backend.plays.clear();
        acmds.clear();
        astore.SetAnimationPlaying("AuditAnimMod", "GatedParent", true, false, &acmds, EventSource::Panel);
        acmds.push_back({RuntimeCommand::Kind::PlayAnim, "AuditAnimMod", "GatedParent", 0.0, EventSource::Panel});
        art.ApplyCommands(acmds, astore, env);
        bool gated_face_played = false;
        for (const auto& p : backend.plays) {
            if (p.asset == "/Game/Anim/AS_CombatFace") gated_face_played = true;
        }
        const int gface_idx = aprog.anim_to_index.at("gatedface");
        Check(!gated_face_played && !astore.IsAnimationPlaying("AuditAnimMod", gface_idx),
              "audit_sync_anim_respects_parent_when_gate");

        // 4e) F11 pause/unpause restores unconditional sync_anim companion & recomputes derived anim.*.playing!
        const int sface_idx = aprog.anim_to_index.at("syncface");
        const auto* ast_before = astore.FindState("AuditAnimMod");
        const int dflag_idx = aprog.var_to_index.at("$derived_flag");
        Check(ast_before && astore.IsAnimationPlaying("AuditAnimMod", sface_idx) &&
                  std::fabs(ast_before->effective[static_cast<size_t>(dflag_idx)] - 1.0) < 1e-4,
              "audit_f11_initial_sync_anim_and_derived_flag");
        astore.SetGlobalPaused(true);
        Check(!astore.IsAnimationPlaying("AuditAnimMod", sface_idx) &&
                  std::fabs(astore.FindState("AuditAnimMod")->effective[static_cast<size_t>(dflag_idx)]) < 1e-4,
              "audit_f11_pause_clears_sync_anim_and_derived_flag");
        astore.SetGlobalPaused(false);
        Check(astore.IsAnimationPlaying("AuditAnimMod", sface_idx) &&
                  std::fabs(astore.FindState("AuditAnimMod")->effective[static_cast<size_t>(dflag_idx)] - 1.0) < 1e-4,
              "audit_f11_unpause_restores_sync_anim_and_derived_flag");

        // 4f) Hold (stop_on_release=true) releases cleanly even if panel opens or character goes off-screen!
        SpfInputRouter arouter;
        arouter.SetGlobalConfig(GlobalConfig::Defaults());
        std::unordered_set<std::string> on_screen = {"AuditAnimMod"};
        std::unordered_set<std::string> empty_screen;
        const int hold_idx = aprog.anim_to_index.at("holdemote");
        auto press_res = arouter.OnKeyEvent('H', true, 0, astore, env, &on_screen, &on_screen);
        Check(press_res.consumed && astore.IsAnimationPlaying("AuditAnimMod", hold_idx) &&
                  arouter.HasActiveHoldForVk('H'),
              "audit_hold_press_starts_and_tracks");
        // Now open panel + character walks off-screen BEFORE key release
        arouter.SetPanelOpen(true);
        auto rel_res = arouter.OnKeyEvent('H', false, 0, astore, env, &empty_screen, &empty_screen);
        Check(rel_res.consumed && !astore.IsAnimationPlaying("AuditAnimMod", hold_idx) &&
                  !arouter.HasAnyActiveHold(),
              "audit_hold_release_succeeds_even_with_panel_open_and_offscreen");
        // Focus loss mid-hold also releases via ConsumeFocusLostHoldReleases
        arouter.SetPanelOpen(false);
        arouter.OnKeyEvent('H', true, 0, astore, env, &on_screen, &on_screen);
        Check(astore.IsAnimationPlaying("AuditAnimMod", hold_idx), "audit_hold_repress_ok");
        arouter.SetWindowFocused(false);
        std::vector<RuntimeCommand> focus_cmds;
        arouter.ConsumeFocusLostHoldReleases(astore, focus_cmds);
        Check(!astore.IsAnimationPlaying("AuditAnimMod", hold_idx) && !arouter.HasAnyActiveHold() &&
                  !focus_cmds.empty(),
              "audit_hold_focus_loss_releases_animation");

        // 4g) Live costume swap (in_ue_lifecycle_hook=true) defers sibling Face anim stop & morph zero,
        //     and DrainDeferredLifecycleCleanups executes both on the next clean tick!
        backend.stops.clear();
        Check(std::fabs(backend.morphs[kFace]["Face_Smile"] - 0.75f) < 1e-3f, "audit_sibling_morph_set");
        art.OnComponentUnregistered(kBody, /*in_ue_lifecycle_hook=*/true);
        Check(art.HasDeferredLifecycleCleanups() && backend.stops.empty() &&
                  std::fabs(backend.morphs[kFace]["Face_Smile"] - 0.75f) < 1e-3f,
              "audit_lifecycle_hook_defers_sibling_cleanup");
        art.DrainDeferredLifecycleCleanups();
        bool face_anim_stopped = false;
        for (const auto& s : backend.stops) {
            if (s.comp == kFace && s.asset == "/Game/Anim/AS_SyncFace") face_anim_stopped = true;
        }
        Check(!art.HasDeferredLifecycleCleanups() && face_anim_stopped &&
                  std::fabs(backend.morphs[kFace]["Face_Smile"]) < 1e-4f,
              "audit_deferred_drain_stops_sibling_anim_and_zeroes_morph");
    }
}

void RunTestGuarded(const char* name, void (*fn)()) {
    __try {
        fn();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        std::printf("[CRASH] %s code=0x%08lX\n", name, static_cast<unsigned long>(GetExceptionCode()));
        std::fflush(stdout);
        ++g_fail;
    }
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
#define SPF_RUN_TEST(fn) RunTestGuarded(#fn, &fn)
    SPF_RUN_TEST(TestPhase0HardeningAndMorphTargetSkinCache);
    SPF_RUN_TEST(TestAuthorRuntimeLifecycle);
    SPF_RUN_TEST(TestExpressionVm);
    SPF_RUN_TEST(TestExamplesAndStateStore);
    SPF_RUN_TEST(TestTransactionalActionAndCycles);
    SPF_RUN_TEST(TestInputRouterAndConflicts);
    SPF_RUN_TEST(TestUeAdapterAnimChainAndLegacyPda);
    SPF_RUN_TEST(TestExternalResourceManager);
    SPF_RUN_TEST(TestTransitionCompositorAndRapidReversal);
    SPF_RUN_TEST(TestSpringAnd3dInteractMathAndZeroIdleCost);
    SPF_RUN_TEST(TestGlobalNativePhysicsBridgeAndNiagara);
    SPF_RUN_TEST(TestUiOrchestratorAndCustomUmg);
    SPF_RUN_TEST(TestUe54AbiAndLiveBridge);
    SPF_RUN_TEST(TestHardeningHotPathGcAndAob);
    SPF_RUN_TEST(TestUe54SelfVerifyAndPerClassVTableHook);
    SPF_RUN_TEST(TestZeroConfigAutoDiscovery);
    SPF_RUN_TEST(TestAbiCalibrationAndLiveMeshDiscovery);
    SPF_RUN_TEST(TestMilestone2StateIniMaterialPhysicsPdaAndPakObserver);
    SPF_RUN_TEST(TestPurePakDiskScannerAndTextureMaterialObservers);
    SPF_RUN_TEST(TestPhaseAMiminoSectionsCurveAnimsAttachAnd3dInteract);
    SPF_RUN_TEST(TestPhaseBUeNativeAnimVarMontagePpabpStaticMeshNiagaraAndDormantPhysics);
    SPF_RUN_TEST(TestP0P1AssetLoaderReflectionCacheDirtyMaskAndLiveContext);
    SPF_RUN_TEST(TestMapSwitchDriftHealOnScreenHotkeysAndF11Reset);
    SPF_RUN_TEST(TestZeroPollingLifecycleVTableHooksAndEventDrivenRuntime);
    SPF_RUN_TEST(TestHitLogicRefinementsAndAlfAtelierCompat);
    SPF_RUN_TEST(TestCustomUmgCursorModeAndLazyBflSpfApiHook);
    SPF_RUN_TEST(TestBlueprintVmUFunctionExecHooksAndMidReuse);
    SPF_RUN_TEST(TestAuroraDisabledModsAndCfgCalibrators);
    SPF_RUN_TEST(TestNativeCppDetourAndFormationRegression);
    SPF_RUN_TEST(TestPrebakedDdsDeferredIconsZeroAllocFNameAndDebounce);
    SPF_RUN_TEST(TestNativeNodesAndMaterialEditorSystem);
    SPF_RUN_TEST(TestRedVineMapTransitionUafAndPropFilter);
    SPF_RUN_TEST(TestDeepAuditStabilityRegressions);
    SPF_RUN_TEST(TestZeroScanPerformanceAndFastSkipRegressions);
    SPF_RUN_TEST(Test3dDragSpaceBoneOffsetAndCurveAnimSync);
    SPF_RUN_TEST(TestUnifiedKawaiiPhysicsAndPpabpGuard);
    SPF_RUN_TEST(TestPhase2RefSkeletonBitfieldsAndCdoSafeRestore);
    SPF_RUN_TEST(TestUe54ArrayPropertyAbiAndMaterialSlotReflection);
    SPF_RUN_TEST(TestCustomSlotProfileIniRoundTripOpacityToggleAndAuthorPresetCapture);
    SPF_RUN_TEST(TestMorphZeroScanUsageFlagsPpabpAdoptAndRosyNum89);
    SPF_RUN_TEST(TestPpabpLateSpawnAnimCacheAndLiveSlotGuard);
    SPF_RUN_TEST(TestStockingInteractivePrimitives);
    SPF_RUN_TEST(TestLayeredAdditiveAnimAndMorphCoexistence);
    SPF_RUN_TEST(TestUnifiedAnimExpressionSpeedWhenAndIkCoupling);
    SPF_RUN_TEST(TestOptimalArchPhase1To4HardeningAndComposition);
    SPF_RUN_TEST(TestThirdPartyPakImportAndConflictSafety);
    SPF_RUN_TEST(TestStutterFreeRememberFNameAndZeroPoolScan);
    SPF_RUN_TEST(TestSilverPalaceNativeAntiFadeAndZeroScanMpc);
    SPF_RUN_TEST(TestUpdateResilienceProfileOverlayDataDrivenAntiFadeAndUStructCalibration);
    SPF_RUN_TEST(TestHideUidDataDrivenSuppressionAndRestore);
    SPF_RUN_TEST(TestNiagaraTemplateOverrideCompilerAndMockBridge);
    SPF_RUN_TEST(TestNiagaraGroundTraceSchemeB);
    SPF_RUN_TEST(TestBatch1ArchitectureFixes);
    SPF_RUN_TEST(TestUe4ssGradeStabilityAndPerfHardening);
    SPF_RUN_TEST(TestAntiFadeResilientFallbacksAndPrimitiveDitherOpt);
    SPF_RUN_TEST(TestPooledHiddenActorAutoSleepAndWakeup);
    SPF_RUN_TEST(TestEmbeddedSeedPackBootstrapAndUpgrade);
    SPF_RUN_TEST(TestMultiLanguageI18nGlossaryAndExtensions);
    SPF_RUN_TEST(TestNativeActionAndFacialExpressionSystem);
#undef SPF_RUN_TEST

    std::printf("[SPF Core Tests] PASS=%d  FAIL=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
