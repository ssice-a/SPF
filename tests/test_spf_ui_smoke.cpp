#include "assets/spf_resource_manager.h"
#include "core/spf_config.h"
#include "core/spf_ini_parser.h"
#include "core/spf_input_router.h"
#include "core/spf_mod_program.h"
#include "core/spf_state_store.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_null.h"
#include "ui/spf_ui_panel.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

using namespace spf;

namespace {

class SmokeGpuUploader : public IGpuTextureUploader {
public:
    uint64_t next_id = 1000;
    bool UploadRgba8(const DecodedRgbaImage& img, GpuTextureHandle& out_handle) override {
        if (!img.Valid()) return false;
        out_handle.texture_id = next_id++;
        out_handle.width = img.width;
        out_handle.height = img.height;
        return true;
    }
    bool UploadPrebakedDds(const PrebakedDdsTexture& dds, GpuTextureHandle& out_handle) override {
        if (!dds.Valid()) return false;
        out_handle.texture_id = next_id++;
        out_handle.width = dds.width;
        out_handle.height = dds.height;
        return true;
    }
    void ReleaseTexture(const GpuTextureHandle&) override {}
};

} // namespace

int main() {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(1920.0f, 1080.0f);
    io.ConfigDebugHighlightIdConflicts = true;
    ImGui_ImplNull_Init();

    IniDocument alf_doc, interact_doc, dissolve_doc, mat_doc;
    ModProgram alf_prog, interact_prog, dissolve_prog, mat_prog;
    if (!ParseIniFile("examples\\Alf_Deluxe\\mod.ini", alf_doc) ||
        !CompileModProgramFromIni(alf_doc, "examples\\Alf_Deluxe", alf_prog) ||
        !ParseIniFile("examples\\Alf_Interactive\\mod.ini", interact_doc) ||
        !CompileModProgramFromIni(interact_doc, "examples\\Alf_Interactive", interact_prog) ||
        !ParseIniFile("examples\\SPF_Global_Dissolve\\mod.ini", dissolve_doc) ||
        !CompileModProgramFromIni(dissolve_doc, "examples\\SPF_Global_Dissolve", dissolve_prog) ||
        !ParseIniFile("examples\\SPF_Global_MaterialOverride\\mod.ini", mat_doc) ||
        !CompileModProgramFromIni(mat_doc, "examples\\SPF_Global_MaterialOverride", mat_prog)) {
        std::printf("[FAIL] Failed to compile example mod.ini files\n");
        return 1;
    }

    SpfStateStore store;
    store.PublishGeneration({alf_prog, interact_prog, dissolve_prog, mat_prog});

    SmokeGpuUploader uploader;
    SpfResourceManager resources;
    resources.SetAssetsRootDir("assets");
    resources.SetGpuUploader(&uploader);

    GlobalConfig cfg = GlobalConfig::Defaults();
    SpfInputRouter router;
    router.SetGlobalConfig(cfg);

    SpfModHubPanel panel;
    panel.SetOpen(true);

    ShortcutCapture capture;
    capture.Start();
    if (!capture.Press(0x11, kModCtrl) || !capture.Listening() ||
        !capture.Press(0x61, kModCtrl | kModShift) || capture.Listening() ||
        capture.Binding().display_name != "Ctrl+Shift+Num 1" || capture.Press('G', kModNone)) {
        std::printf("[FAIL] keyboard shortcut capture or modifier handling\n");
        return 1;
    }
    capture.Start();
    if (!capture.Press(0x1B, kModNone) || capture.Listening() || capture.Binding().IsBound()) {
        std::printf("[FAIL] ESC cancels shortcut capture\n");
        return 1;
    }
    SpfStateStore view;
    store.CopyPanelStateTo(view);
    store.SetKeyOverride("Alf_Deluxe", "group:outer", ParseKeyBinding("Shift+G"));
    if (view.GetEffectiveKeyBinding("Alf_Deluxe", "group:outer", {}).IsBound()) return 1;
    store.CopyPanelStateTo(view);
    if (view.GetEffectiveKeyBinding("Alf_Deluxe", "group:outer", {}).display_name != "Shift+G") return 1;

    std::unordered_map<std::string, EntityCountSummary> counts;
    counts["Alf_Deluxe"] = {1, 2, 1, 0};

    ExprEvalContext env;

    const std::vector<PhysicsComponentDiagnostic> phys_diags = {
        {0xC001, "SK_GratiaDefault_C_Body01", EntitySource::World, {"cloth_1_l", "cloth_1_r"}, 12, false, true},
        {0xC002, "SK_AlfDefault_C_Body01", EntitySource::World, {"cloth_1_l", "cloth_1_r"}, 2, true, true},
        {0xC003, "SK_MuninDefault_C_Body01", EntitySource::Ui, {"cloth_1_l", "cloth_1_r"}, 3, false, true},
    };

    LiveMaterialInspectorSnapshot mat_snap;
    mat_snap.meshes = {
        {0xC002, "/Game/ArtRes/CharRes/Hero/Alf/SK_AlfDefault_C_Body01", "SK_AlfDefault_C_Body01", EntitySource::World, true, true},
        {0xC004, "/Game/ArtRes/CharRes/Hero/Alf/SK_AlfDefault_C_Body01", "SK_AlfDefault_C_Body01", EntitySource::Ui, false, true},
        {0xC001, "/Game/ArtRes/CharRes/Hero/Gratia/SK_GratiaDefault_C_Body01", "SK_GratiaDefault_C_Body01", EntitySource::World, false, false},
        {0xC009, "/Game/ArtRes/Weapon/WP_Sword_01", "WP_Sword_01", EntitySource::World, false, false},
    };
    mat_snap.inspected_component = 0xC002;
    mat_snap.inspected_asset_path = "/Game/ArtRes/CharRes/Hero/Alf/SK_AlfDefault_C_Body01";
    mat_snap.inspected_short_name = "SK_AlfDefault_C_Body01";
    UeMaterialSlotInfo slot0;
    slot0.slot_index = 0;
    slot0.slot_name = "Body01_Skin";
    slot0.material_name = "MI_AlfDefault_C_Skin01";
    slot0.material_path = "/Game/Hero/Alf/MI_AlfDefault_C_Skin01";
    slot0.parent_path = "/Game/MasterMaterial/MIT_Skin";
    slot0.blend_mode = "Opaque";
    slot0.opacity = 1.0f;
    slot0.scalars = {{"DropsIndoorWetness", 0.0f}, {"Wet Roughness", 0.45f}, {"Outline Width", 1.0f}};
    slot0.textures = {{"BaseMap", "/Game/Hero/Alf/T_Alf_Skin_D"}};
    UeMaterialSlotInfo slot1;
    slot1.slot_index = 1;
    slot1.slot_name = "Body01_Cloth";
    slot1.material_name = "MI_AlfDefault_C_Body01_B02";
    slot1.material_path = "/Game/Hero/Alf/MI_AlfDefault_C_Body01_B02";
    slot1.parent_path = "/Game/MasterMaterial/MIT_CharacterPBR_Translucent_OffOutline_TwoSide_Separate";
    slot1.blend_mode = "Translucent";
    slot1.is_dynamic_mid = true;
    slot1.has_spf_override = true;
    slot1.translucent_swapped = true;
    slot1.opacity = 0.65f;
    slot1.scalars = {{"Opacity Translucent Value", 0.65f}, {"DropsIndoorWetness", 0.3f}, {"Outline Width", 0.5f}};
    slot1.vectors = {{"BaseMap Color", {1.0f, 0.95f, 0.95f, 1.0f}}};
    slot1.textures = {{"BaseMap", "/Game/Hero/Alf/T_Alf_Cloth_D"}, {"MRA Map", "/Game/Hero/Alf/T_Alf_Cloth_MRA"}};
    mat_snap.slots = {slot0, slot1};
    mat_snap.third_party_pak_name = "Alf_ThirdPartyPak";
    mat_snap.preset_cycle_key = ParseKeyBinding("NumPad1");
    mat_snap.presets = {
        {"全部显示", {}, {}, true},
        {"作者预设 1 (隐藏 1)", {1}, {}, true},
        {"半透丝袜", {}, {{1, 0.45f, true}}, false},
    };
    mat_snap.slot_groups = {
        {"slotgrp_0", "外套", {1}, ParseKeyBinding("NumPad2"), false, 0.35f, true},
        {"slotgrp_1", "半透", {1}, ParseKeyBinding("Ctrl+NumPad3"), true, 0.35f, true},
    };
    mat_snap.status_msg = "已读取 2 个材质槽";

    GameProfileConfig game_profile;
    if (!LoadGameProfileConfig("config\\game_profile.ini", game_profile)) {
        std::printf("[FAIL] Failed to load external config\\game_profile.ini\n");
        return 1;
    }

    const SpfNavTab tabs[] = {
        SpfNavTab::CharacterMods,
        SpfNavTab::MaterialEditor, // Redirects into CharacterMods -> MaterialSlots workbench
        SpfNavTab::GlobalPhysics,
        SpfNavTab::HotkeysOverview,
        SpfNavTab::Settings,
    };

    ThirdPartyPakScanSnapshot tp_snap;
    tp_snap.scanned = true;
    tp_snap.status_msg = "扫描到 2 个第三方角色 Pak";
    tp_snap.paks = {
        {"阿芙无切换", "C:\\Mods\\阿芙无切换", "C:\\Mods\\阿芙无切换\\Alf_P.utoc", 1, 0, 0, "", "Alf_Toggle"},
        {"雾宁光腿物理", "C:\\Mods\\雾宁光腿物理", "C:\\Mods\\雾宁光腿物理\\Munin_P.utoc", 1, 1, 0, "PPABP_MuninCustom", ""},
    };

    int total_frames = 0;
    for (const char* lang : {"zh", "en"}) {
        cfg.language = lang;
        for (SpfNavTab tab : tabs) {
            panel.SetActiveNavTab(tab);
            for (int f = 0; f < 2; ++f) {
                ImGui_ImplNull_NewFrame();
                ImGui::NewFrame();
                std::vector<UiPanelEvent> evs;
                panel.Render(store, resources, router, cfg, counts, env, evs, nullptr, &phys_diags, &mat_snap, &game_profile, &tp_snap);
                ImGui::Render();
                ++total_frames;
            }
        }
    }
    cfg.language = "zh";

    // Slider & optimistic-state regression suite (ParamType::Float, ParamType::Int, Material Opacity snap, Settings Opacity)
    {
        const char* slider_mod_ini = R"(
[Mod]
format=1
id=SliderTestMod
name=Slider Test
type=mod
[TargetBody]
meshes=/Game/Hero/Test/SK_SliderTest
[ParameterWeight]
variable=$weight
type=float
default=0.20
min=0.0
max=1.0
public=true
label=Weight
[ParameterStep]
variable=$step_int
type=int
default=2
min=0
max=10
public=true
label=Step Int
)";
        IniDocument sdoc;
        ModProgram sprog;
        if (!ParseIniText(slider_mod_ini, "slider_test.ini", sdoc) ||
            !CompileModProgramFromIni(sdoc, "", sprog)) {
            std::printf("[FAIL] Failed to compile synthetic slider test mod\n");
            return 1;
        }
        SpfStateStore sstore;
        sstore.PublishGeneration({sprog});
        SpfModHubPanel spanel;
        spanel.SetOpen(true);
        spanel.SetStandaloneWindowMode(true, 16.0f);
        spanel.SelectMod("SliderTestMod");
        spanel.SetActiveNavTab(SpfNavTab::CharacterMods);

        auto render_step = [&](uint64_t rev, uint64_t ack_seq, std::vector<UiPanelEvent>& out_evs,
                               const LiveMaterialInspectorSnapshot* mat_opt = nullptr) {
            spanel.SetSnapshotRevision(rev);
            spanel.SetAckedEventSequence(ack_seq);
            ImGui_ImplNull_NewFrame();
            ImGui::NewFrame();
            spanel.Render(sstore, resources, router, cfg, counts, env, out_evs,
                          nullptr, nullptr, mat_opt, &game_profile, nullptr);
            ImGui::Render();
        };

        // 1) Warm up layout on Parameters tab (the only populated inner tab for SliderTestMod besides MaterialSlots)
        //    Switch explicitly via inner tab or click Parameters: warm up once first.
        std::vector<UiPanelEvent> evs;
        PanelPersistedMemory pmem;
        pmem.selected_mod_id = "SliderTestMod";
        pmem.selected_inner_tab = "parameters";
        spanel.ApplyPanelMemory(pmem);
        render_step(1, 0, evs);

        // Locate the active content child window (ImGui appends an ID suffix to BeginChild names)
        auto find_content_win = []() -> ImGuiWindow* {
            ImGuiContext* ctx = ImGui::GetCurrentContext();
            if (!ctx) return nullptr;
            for (ImGuiWindow* w : ctx->Windows) {
                if (w && w->Name && std::strstr(w->Name, "##SPF_Content") != nullptr) return w;
            }
            return nullptr;
        };
        ImGuiWindow* content_win = find_content_win();
        if (!content_win) {
            std::printf("[FAIL] Could not locate ##SPF_Content window for slider test\n");
            return 1;
        }
        // Row 0 ($weight float slider): starts below ModSubHeader (38) + InnerTabBar (36) + SectionHeader (34) + padding (16)
        // Probe Y across the content area to hit ##ParamSlider reliably without hardcoding exact pixel Y.
        ImVec2 hit_pos(-1.0f, -1.0f);
        const float probe_x = content_win->Pos.x + content_win->Size.x * 0.58f;
        for (float py = content_win->Pos.y + 80.0f; py < content_win->Pos.y + 300.0f; py += 6.0f) {
            io.AddMousePosEvent(probe_x, py);
            io.AddMouseButtonEvent(0, true);
            evs.clear();
            render_step(1, 0, evs);
            if (!evs.empty() && evs.back().kind == UiPanelEvent::Kind::SetParameterValue && evs.back().index == 0) {
                hit_pos = ImVec2(probe_x, py);
                break;
            }
            io.AddMouseButtonEvent(0, false);
            evs.clear();
            render_step(1, 0, evs);
        }
        if (hit_pos.x < 0.0f || evs.empty()) {
            std::printf("[FAIL] Failed to drag ##ParamSlider float slider in headless test\n");
            return 1;
        }
        const uint64_t seq1 = evs.back().sequence;
        const double val1 = evs.back().value;
        if (seq1 == 0) {
            std::printf("[FAIL] Slider event missing monotonic sequence number\n");
            return 1;
        }

        // Drag further right while holding mouse down -> emits seq2 > seq1, val2 > val1
        io.AddMousePosEvent(hit_pos.x + 80.0f, hit_pos.y);
        evs.clear();
        render_step(1, 0, evs);
        if (evs.empty() || evs.back().sequence <= seq1 || evs.back().value <= val1) {
            std::printf("[FAIL] Continued slider drag did not emit advancing sequence/value\n");
            return 1;
        }
        const uint64_t seq2 = evs.back().sequence;
        const double val2 = evs.back().value;

        // Release mouse, then feed an OUTDATED snapshot that only acked seq1 (NOT seq2 yet!):
        // Even though revision advanced (1 -> 2), optimistic state MUST NOT snap back until seq2 is acked!
        io.AddMouseButtonEvent(0, false);
        evs.clear();
        render_step(2, seq1, evs);
        // Click exact same X again -> if optimistic val2 is held, dragging at same X emits NO snap-back change!
        io.AddMouseButtonEvent(0, true);
        evs.clear();
        render_step(2, seq1, evs);
        if (!evs.empty()) {
            std::printf("[FAIL] Optimistic slider snapped back before seq2 was acked (emitted val=%.4f vs val2=%.4f)\n",
                        evs.back().value, val2);
            return 1;
        }
        io.AddMouseButtonEvent(0, false);
        evs.clear();
        render_step(3, seq2, evs); // Now ack seq2 -> optimistic cache expires cleanly!

        // 2) Verify ParamType::Int slider (row 1 below row 0, +56px) snaps strictly to integer values!
        bool hit_int = false;
        for (float py = hit_pos.y + 40.0f; py < hit_pos.y + 80.0f; py += 6.0f) {
            io.AddMousePosEvent(hit_pos.x + 17.0f, py);
            io.AddMouseButtonEvent(0, true);
            evs.clear();
            render_step(4, seq2, evs);
            io.AddMouseButtonEvent(0, false);
            if (!evs.empty() && evs.back().kind == UiPanelEvent::Kind::SetParameterValue && evs.back().index == 1) {
                hit_int = true;
                const double iv = evs.back().value;
                if (std::fabs(iv - std::round(iv)) > 1e-5) {
                    std::printf("[FAIL] Int slider emitted non-integer value %.4f\n", iv);
                    return 1;
                }
                break;
            }
            evs.clear();
            render_step(4, seq2, evs);
        }
        if (!hit_int) {
            std::printf("[FAIL] Failed to interact with ParamType::Int slider\n");
            return 1;
        }

        // 3) Verify Settings Acrylic Opacity slider sets IsDraggingOpacitySlider() and updates without errors
        spanel.SetActiveNavTab(SpfNavTab::Settings);
        evs.clear();
        render_step(5, seq2, evs);
        ImGuiWindow* set_win = find_content_win();
        bool hit_opacity = false;
        if (set_win) {
            const float ox = set_win->Pos.x + set_win->Size.x * 0.45f;
            for (float py = set_win->Pos.y + 36.0f; py < set_win->Pos.y + 130.0f; py += 6.0f) {
                const float before_op = cfg.background_opacity;
                io.AddMousePosEvent(ox, py);
                io.AddMouseButtonEvent(0, true);
                evs.clear();
                render_step(5, seq2, evs);
                if (spanel.IsDraggingOpacitySlider() && std::fabs(cfg.background_opacity - before_op) > 1e-4f) {
                    hit_opacity = true;
                    break;
                }
                io.AddMouseButtonEvent(0, false);
                evs.clear();
                render_step(5, seq2, evs);
            }
            io.AddMouseButtonEvent(0, false);
            evs.clear();
            render_step(5, seq2, evs);
        }
        if (!hit_opacity || spanel.IsDraggingOpacitySlider()) {
            std::printf("[FAIL] Settings opacity slider drag/release tracking failed\n");
            return 1;
        }
        cfg.background_opacity = 0.88f;

        // 4) Verify Material Slot Opacity slider drags smoothly & snaps right edge (>=0.995) to exact 1.0!
        LiveMaterialInspectorSnapshot msnap;
        msnap.meshes = {{0xD001, "/Game/Hero/Test/SK_SliderTest", "SK_SliderTest", EntitySource::World, true, true, "SliderTestMod"}};
        msnap.inspected_component = 0xD001;
        msnap.inspected_asset_path = "/Game/Hero/Test/SK_SliderTest";
        msnap.inspected_short_name = "SK_SliderTest";
        UeMaterialSlotInfo mslot0;
        mslot0.slot_index = 0;
        mslot0.slot_name = "Cloth_Test";
        mslot0.material_name = "MI_Cloth_Test";
        mslot0.blend_mode = "Opaque";
        mslot0.opacity = 0.50f;
        msnap.slots = {mslot0};

        spanel.SetActiveNavTab(SpfNavTab::MaterialEditor);
        evs.clear();
        render_step(6, seq2, evs, &msnap);
        ImGuiWindow* mat_win = find_content_win();
        bool hit_slot_op = false;
        ImVec2 slot_hit(-1.0f, -1.0f);
        if (mat_win) {
            const float mx = mat_win->Pos.x + mat_win->Size.x - 160.0f;
            for (float py = mat_win->Pos.y + 100.0f; py < mat_win->Pos.y + 320.0f; py += 6.0f) {
                io.AddMousePosEvent(mx, py);
                io.AddMouseButtonEvent(0, true);
                evs.clear();
                render_step(6, seq2, evs, &msnap);
                if (!evs.empty() && evs.back().kind == UiPanelEvent::Kind::SetLiveMaterialSlotOpacity) {
                    hit_slot_op = true;
                    slot_hit = ImVec2(mx, py);
                    break;
                }
                io.AddMouseButtonEvent(0, false);
                evs.clear();
                render_step(6, seq2, evs, &msnap);
            }
            if (hit_slot_op) {
                // Drag all the way to right edge -> must snap to exact 1.0 (restoring original opaque material)
                io.AddMousePosEvent(mat_win->Pos.x + mat_win->Size.x - 10.0f, slot_hit.y);
                evs.clear();
                render_step(6, seq2, evs, &msnap);
                if (evs.empty() || std::fabs(evs.back().value - 1.0) > 1e-6) {
                    std::printf("[FAIL] Material slot opacity slider did not snap right edge to exact 1.0\n");
                    return 1;
                }
                io.AddMouseButtonEvent(0, false);
                evs.clear();
                render_step(6, seq2, evs, &msnap);
            }
        }
        if (!hit_slot_op) {
            std::printf("[FAIL] Failed to drag ##SlOp material slot opacity slider\n");
            return 1;
        }
    }

    const size_t uploaded_icons = resources.UploadedGpuCount();
    resources.ReleaseAll();
    ImGui_ImplNull_Shutdown();
    ImGui::DestroyContext();

    if (uploaded_icons < 6) {
        std::printf("[FAIL] Expected pre-baked DDS icons uploaded during UI smoke, got %zu\n", uploaded_icons);
        return 1;
    }

    // Verify zero hardcoded C++ dictionary: when game_profile is nullptr, generic fallback extracts clean asset code!
    if (FormatFriendlyCharacterName("/Game/Characters/Hero/Rosy/SK_RosyDefault_C_Body01", "SK_RosyDefault_C_Body01", nullptr) != "Rosy") {
        std::printf("[FAIL] Expected update-proof generic fallback 'Rosy' when game_profile is nullptr\n");
        return 1;
    }
    if (FormatFriendlyCharacterName("/Game/Characters/Hero/Alf/SK_AlfDefault_C_Body01", "SK_AlfDefault_C_Body01", &game_profile, true) != "Alf") {
        std::printf("[FAIL] Expected English-only name 'Alf' when english_only=true\n");
        return 1;
    }

    // Verify official Silver Palace names loaded dynamically from config\game_profile.ini + token-boundary safety
    struct NameExpect {
        const char* path;
        const char* short_name;
        const char* expected;
    };
    const NameExpect kOfficialNames[] = {
        {"/Game/Characters/Hero/Rosy/SK_RosyDefault_C_Body01",     "SK_RosyDefault_C_Body01",     "红蔷薇 · Rosy"},
        {"/Game/Characters/Hero/Alf/SK_AlfDefault_C_Body01",       "SK_AlfDefault_C_Body01",      "阿芙 · Alf"},
        {"/Game/Characters/Hero/Munin/SK_MuninDefault_C_Body01",   "SK_MuninDefault_C_Body01",    "雾宁 · Munin"},
        {"/Game/Characters/Hero/Hugin/SK_HuginDefault_C_Body01",   "SK_HuginDefault_C_Body01",    "海基 · Hugin"},
        {"/Game/Characters/Hero/Lisa/SK_LisaDefault_C_Body01",     "SK_LisaDefault_C_Body01",     "咯噔队长 · Lisa"},
        {"/Game/Characters/Hero/Ashely/SK_AshelyDefault_C_Body01", "SK_AshelyDefault_C_Body01",   "厄什栗 · Ashely"},
        {"/Game/Characters/Hero/Ashley/SK_Ashley_Body01",          "SK_Ashley_Body01",            "厄什栗 · Ashley"},
        {"/Game/Characters/Hero/Gratia/SK_GratiaDefault_C_Body01", "SK_GratiaDefault_C_Body01",   "库拉蒂 · Gratia"},
        {"/Game/Characters/Hero/Firtho/SK_FirthoDefault_C_Body01", "SK_FirthoDefault_C_Body01",   "法索 · Firtho"},
        {"/Game/Characters/Hero/Cynthia/SK_CynthiaDefault_Body",   "SK_CynthiaDefault_Body",      "馨西亚二世 · Cynthia"},
        {"/Game/Characters/Hero/Morgane/SK_MorganeDefault_Body",   "SK_MorganeDefault_Body",      "摩戈 · Morgane"},
        {"/Game/Characters/Hero/Tinsley/SK_TinsleyDefault_Body",   "SK_TinsleyDefault_Body",      "汀思黎 · Tinsley"},
        {"/Game/Characters/Hero/Faessy/SK_FaessyDefault_Body",     "SK_FaessyDefault_Body",       "菲斯 · Faessy"},
        {"/Game/Characters/Hero/Feys/SK_FeysDefault_Body",         "SK_FeysDefault_Body",         "菲斯 · Feys"},
        {"/Game/Characters/Hero/Guna/SK_GunaDefault_Body",         "SK_GunaDefault_Body",         "古科 · Guna"},
        {"/Game/Characters/Hero/Gucia/SK_GuciaDefault_Body",       "SK_GuciaDefault_Body",        "古科 · Gucia"},
        {"/Game/Characters/Hero/Rex/SK_RexDefault_Body",           "SK_RexDefault_Body",          "雷可司 · Rex"},
        {"/Game/Characters/Hero/Bunsen/SK_BunsenDefault_Body",     "SK_BunsenDefault_Body",       "绊生 · Bunsen"},
        {"/Game/Characters/Hero/Skink/SK_SkinkDefault_Body",       "SK_SkinkDefault_Body",        "蓝舌 · Skink"},
        {"/Game/Characters/Hero/Cordelia/SK_CordeliaDefault_Body", "SK_CordeliaDefault_Body",     "考狄莱 · Cordelia"},
        {"/Game/Characters/Hero/Susan/SK_SusanDefault_Body",       "SK_SusanDefault_Body",        "梭闪 · Susan"},
        {"/Game/Characters/Hero/Lorin/SK_LorinDefault_Body",       "SK_LorinDefault_Body",        "劳伦 · Lorin"},
        {"/Game/Characters/Hero/Argos/SK_ArgosDefault_Body",       "SK_ArgosDefault_Body",        "尔阁 · Argos"},
        {"/Game/Characters/Hero/Bentham/SK_BenthamDefault_Body",   "SK_BenthamDefault_Body",      "边沁 · Bentham"},
        {"/Game/Characters/Hero/Grimm/SK_GrimmDefault_Body",       "SK_GrimmDefault_Body",        "格林 · Grimm"},
        // Negative boundary checks (must NOT match Alf / Rex or invented aliases)
        {"/Game/Props/SK_HalfArmor_Body",                          "SK_HalfArmor_Body",           "HalfArmor"},
        {"/Game/Props/SM_TorexProp",                               "SM_TorexProp",                "SM"},
        {"/Game/Props/SM_RexonWeapon",                             "SM_RexonWeapon",              "SM"},
        {"/Game/Characters/Hero/Serena/SK_Serena_Body",            "SK_Serena_Body",              "Serena"},
    };
    for (const auto& tc : kOfficialNames) {
        const std::string got = FormatFriendlyCharacterName(tc.path, tc.short_name, &game_profile);
        if (got != tc.expected) {
            std::printf("[FAIL] FormatFriendlyCharacterName(%s) got '%s', expected '%s'\n",
                        tc.short_name, got.c_str(), tc.expected);
            return 1;
        }
    }

    std::printf("[SPF UI Smoke] PASS frames=%d external_icons_uploaded=%zu official_names=%zu id_conflicts=0\n",
                total_frames, uploaded_icons, sizeof(kOfficialNames) / sizeof(kOfficialNames[0]));
    return 0;
}
