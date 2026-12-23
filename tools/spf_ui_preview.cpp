#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "assets/spf_resource_manager.h"
#include "core/spf_config.h"
#include "core/spf_ini_parser.h"
#include "core/spf_input_router.h"
#include "core/spf_mod_program.h"
#include "core/spf_state_store.h"
#include "entry/spf_dx12_overlay.h"
#include "imgui.h"
#include "imgui_impl_win32.h"
#include "ue/spf_ue_runtime.h"
#include "ui/spf_ui_panel.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wincodec.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

using namespace spf;

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWideLocal(const std::string& s) {
    if (s.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring w(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), len);
    return w;
}

std::filesystem::path DetectSpfRootDir() {
    std::error_code ec;
    const auto cwd = std::filesystem::current_path(ec);
    if (!ec && std::filesystem::is_directory(cwd / L"assets" / L"icons" / L"builtin", ec)) {
        return cwd;
    }
    wchar_t exe_buf[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe_buf, MAX_PATH) > 0) {
        const auto exe_dir = std::filesystem::path(exe_buf).parent_path();
        if (std::filesystem::is_directory(exe_dir / L"assets" / L"icons" / L"builtin", ec)) {
            return exe_dir;
        }
        const auto parent = exe_dir.parent_path();
        if (std::filesystem::is_directory(parent / L"assets" / L"icons" / L"builtin", ec)) {
            return parent;
        }
    }
    return cwd;
}

bool SaveRgbaToPngWic(const std::wstring& path, uint32_t width, uint32_t height, const std::vector<uint8_t>& rgba) {
    if (width == 0 || height == 0 || rgba.size() < static_cast<size_t>(width) * height * 4) return false;
    const HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_owned = SUCCEEDED(hr_com);

    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* encoder = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    bool ok = false;

    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->CreateStream(&stream)) &&
        SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
        SUCCEEDED(encoder->Initialize(stream, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) &&
        SUCCEEDED(frame->Initialize(nullptr)) &&
        SUCCEEDED(frame->SetSize(width, height))) {
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
        if (SUCCEEDED(frame->SetPixelFormat(&fmt))) {
            // Convert RGBA -> BGRA for WIC PNG encoder
            std::vector<uint8_t> bgra(rgba.size());
            for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
                bgra[i + 0] = rgba[i + 2];
                bgra[i + 1] = rgba[i + 1];
                bgra[i + 2] = rgba[i + 0];
                bgra[i + 3] = 255;
            }
            if (SUCCEEDED(frame->WritePixels(height, width * 4, static_cast<UINT>(bgra.size()), bgra.data())) &&
                SUCCEEDED(frame->Commit()) &&
                SUCCEEDED(encoder->Commit())) {
                ok = true;
            }
        }
    }

    if (frame) frame->Release();
    if (encoder) encoder->Release();
    if (stream) stream->Release();
    if (factory) factory->Release();
    if (com_owned) CoUninitialize();
    return ok;
}

bool CaptureBackBufferToPng(
    ID3D12Device* device,
    ID3D12CommandQueue* queue,
    IDXGISwapChain3* swap_chain,
    uint32_t backbuffer_idx,
    const std::string& out_png_utf8) {
    if (!device || !queue || !swap_chain || out_png_utf8.empty()) return false;
    ID3D12Resource* bb = nullptr;
    if (FAILED(swap_chain->GetBuffer(backbuffer_idx, IID_PPV_ARGS(&bb))) || !bb) return false;

    const D3D12_RESOURCE_DESC desc = bb->GetDesc();
    const uint32_t w = static_cast<uint32_t>(desc.Width);
    const uint32_t h = static_cast<uint32_t>(desc.Height);
    const UINT64 row_pitch = ((static_cast<UINT64>(w) * 4) + 255) & ~UINT64(255);
    const UINT64 total_bytes = row_pitch * h;

    D3D12_HEAP_PROPERTIES rb_heap{};
    rb_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rb_desc{};
    rb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rb_desc.Width = total_bytes;
    rb_desc.Height = 1;
    rb_desc.DepthOrArraySize = 1;
    rb_desc.MipLevels = 1;
    rb_desc.Format = DXGI_FORMAT_UNKNOWN;
    rb_desc.SampleDesc.Count = 1;
    rb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ID3D12Resource* readback = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    bool ok = false;

    if (ev &&
        SUCCEEDED(device->CreateCommittedResource(&rb_heap, D3D12_HEAP_FLAG_NONE, &rb_desc,
                                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))) &&
        SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) &&
        SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&cl))) &&
        SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        D3D12_RESOURCE_BARRIER b1{};
        b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b1.Transition.pResource = bb;
        b1.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b1.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b1.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cl->ResourceBarrier(1, &b1);

        D3D12_TEXTURE_COPY_LOCATION src_loc{};
        src_loc.pResource = bb;
        src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src_loc.SubresourceIndex = 0;

        D3D12_TEXTURE_COPY_LOCATION dst_loc{};
        dst_loc.pResource = readback;
        dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst_loc.PlacedFootprint.Footprint.Format = desc.Format;
        dst_loc.PlacedFootprint.Footprint.Width = w;
        dst_loc.PlacedFootprint.Footprint.Height = h;
        dst_loc.PlacedFootprint.Footprint.Depth = 1;
        dst_loc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(row_pitch);

        cl->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);

        b1.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b1.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cl->ResourceBarrier(1, &b1);
        cl->Close();

        ID3D12CommandList* lists[] = {cl};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence, 1);
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, 2000);

        uint8_t* mapped = nullptr;
        if (SUCCEEDED(readback->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) && mapped) {
            std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4);
            for (uint32_t y = 0; y < h; ++y) {
                std::memcpy(rgba.data() + static_cast<size_t>(y) * w * 4,
                            mapped + static_cast<size_t>(y) * row_pitch,
                            static_cast<size_t>(w) * 4);
            }
            readback->Unmap(0, nullptr);
            ok = SaveRgbaToPngWic(Utf8ToWideLocal(out_png_utf8), w, h, rgba);
        }
    }

    if (ev) CloseHandle(ev);
    if (fence) fence->Release();
    if (cl) cl->Release();
    if (alloc) alloc->Release();
    if (readback) readback->Release();
    bb->Release();
    return ok;
}

class PreviewMockUeBackend : public IUeEngineBackend {
public:
    struct NativeNodeInfo {
        std::vector<std::string> bones;
        UeNativePhysicsSettings settings;
    };

    std::unordered_map<UeComponentHandle, std::unordered_map<int, bool>> sections;
    std::unordered_map<UeComponentHandle, std::unordered_map<std::string, float>> morphs;
    std::unordered_map<UeComponentHandle, std::unordered_map<std::string, float>> scalars;
    std::unordered_map<UeComponentHandle, std::unordered_map<UeComponentHandle, bool>> attachments;
    std::unordered_map<UeComponentHandle, std::vector<std::string>> bone_paths;
    std::unordered_map<UeNativePhysicsNodeHandle, NativeNodeInfo> native_nodes;
    std::string last_played_anim;
    UeComponentHandle next_attach_handle = 0x7000;
    UeAnimInstanceHandle next_anim_handle = 0x5000;
    UeNativePhysicsNodeHandle next_native_node = 0x8000;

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
        UeComponentHandle parent_comp, const std::string&, const std::string&, bool,
        const std::array<float, 9>&, const std::string&, const std::string&) override {
        const UeComponentHandle h = next_attach_handle++;
        attachments[parent_comp][h] = true;
        return h;
    }
    void SetAttachmentVisible(UeComponentHandle child_comp, bool visible) override {
        for (auto& [_, map] : attachments) {
            auto it = map.find(child_comp);
            if (it != map.end()) it->second = visible;
        }
    }
    void DestroyAttachment(UeComponentHandle child_comp) override {
        for (auto& [_, map] : attachments) map.erase(child_comp);
    }
    void PlayAnimationAsset(UeComponentHandle, const std::string& ue_asset_path, AnimPlayMode, bool, float) override {
        last_played_anim = ue_asset_path;
    }
    void StopAnimationAsset(UeComponentHandle, const std::string&) override {
        last_played_anim.clear();
    }
    UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle, const std::string&) override {
        return next_anim_handle++;
    }
    void DestroySecondaryAnimInstance(UeComponentHandle, UeAnimInstanceHandle) override {}
    void ResetSecondaryDynamics(UeAnimInstanceHandle) override {}

    std::vector<std::string> GetComponentBonePaths(UeComponentHandle comp) const override {
        auto it = bone_paths.find(comp);
        return (it == bone_paths.end()) ? std::vector<std::string>{} : it->second;
    }
    UeNativePhysicsNodeHandle FindExistingNativePhysicsNode(UeComponentHandle comp, const std::string& bone_name) override {
        return static_cast<UeNativePhysicsNodeHandle>(comp ^ std::hash<std::string>{}(bone_name));
    }
    void OverrideNativePhysicsSettings(
        UeComponentHandle,
        UeNativePhysicsNodeHandle existing_node,
        const UeNativePhysicsSettings& settings) override {
        native_nodes[existing_node] = {{}, settings};
    }
    void RestoreNativePhysicsNode(UeComponentHandle, UeNativePhysicsNodeHandle existing_node) override {
        native_nodes.erase(existing_node);
    }
};

struct PreviewApp {
    HWND hwnd = nullptr;
    IDXGIFactory4* factory = nullptr;
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    IDXGISwapChain3* swap_chain = nullptr;
    SpfDx12Overlay overlay;

    std::filesystem::path root_dir;
    GlobalConfig config = GlobalConfig::Defaults();
    SpfStateStore store;
    SpfResourceManager resources;
    SpfInputRouter input_router;
    SpfModHubPanel panel;
    PreviewMockUeBackend ue_backend;
    SpfUeRuntime ue_runtime;
    bool show_inspector = false;
    std::string last_status_banner = "Ready";

    bool resize_pending = false;
    UINT resize_w = 0;
    UINT resize_h = 0;
    bool running = true;

    static constexpr UeComponentHandle kPlayerAlf = 0x1001;
    static constexpr UeComponentHandle kNpcAlf = 0x1002;
    static constexpr UeComponentHandle kUiAlf = 0x1003;
    static constexpr UeComponentHandle kLegacyAshley = 0x1004;

    void LoadDemoModsAndScene() {
        std::vector<ModProgram> progs;
        const std::vector<std::string> example_dirs = {
            "examples\\Alf_Deluxe",
            "examples\\Alf_Interactive",
            "examples\\SPF_Global_MaterialOverride",
        };
        for (const auto& rel : example_dirs) {
            const auto dir = root_dir / rel;
            const auto ini = dir / "mod.ini";
            IniDocument doc;
            ModProgram prog;
            const std::string ini_utf8 = WideToUtf8(ini.wstring());
            const std::string dir_utf8 = WideToUtf8(dir.wstring());
            if (ParseIniFile(ini_utf8, doc) && CompileModProgramFromIni(doc, dir_utf8, prog)) {
                progs.push_back(std::move(prog));
            }
        }

        // Showcase multi-card gallery pack demonstrating all 3 card states side-by-side!
        const char* gallery_ini = R"(
[Mod]
format=1
id=Alf_Wardrobe_Showcase
name=阿芙 · 白银礼服 (全控件展示)
author=UEModStudio
version=1.0.0
sync=alf
icon=clothes
[TargetShowcase]
meshes=/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01
[ToggleGroupCoat]
label=礼服外套
icon=coat
ui.style=card
key=NumPad1
default=0
managed=2
state.0.label=完整
state.0.hide=
state.1.label=脱外套
state.1.hide=2
[ToggleGroupSkirt]
label=蓬蓬裙摆
icon=skirt
ui.style=card
key=NumPad2
default=1
managed=3, 4
state.0.label=长裙
state.0.hide=
state.1.label=去外裙
state.1.hide=3
state.2.label=轻装
state.2.hide=3, 4
[ToggleGroupWings]
label=夜羽双翼
icon=wings
ui.style=card
key=NumPad3
default=2
managed=5, 6
state.0.label=隐藏
state.0.hide=5, 6
state.1.label=半展
state.1.hide=6
state.2.label=完全展开
state.2.hide=
[ToggleGroupRibbon]
label=丝带蝴蝶结
icon=ribbon
ui.style=switch
key=NumPad4
default=1
managed=7
state.0.label=显示
state.0.hide=
state.1.label=隐藏
state.1.hide=7
[ToggleGroupStockings]
label=丝袜款式
icon=stockings
ui.style=pills
key=NumPad5
modifier=Alt
default=1
managed=8, 9
state.0.label=连裤袜
state.0.hide=9
state.1.label=过膝袜
state.1.hide=8
state.2.label=裸足
state.2.hide=8, 9
[MorphBust]
channel=Morph_Bust
label=胸围微调
icon=chest
min=0.0
max=1.0
default=0.35
[MorphWaist]
channel=Morph_Waist
label=腰身收束
icon=body
min=0.0
max=1.0
default=0.20
[AnimationPose]
label=礼服展示姿态
asset=/Game/ModContent/Alf/Anim/AS_Transform.AS_Transform
mode=full
loop=false
rate=1.0
key=NumPad9
modifier=Ctrl
)";
        IniDocument gdoc;
        ModProgram gprog;
        if (ParseIniText(gallery_ini, "showcase.ini", gdoc) && CompileModProgramFromIni(gdoc, "", gprog)) {
            progs.insert(progs.begin(), std::move(gprog));
        }

        const auto rep = store.PublishGeneration(std::move(progs));
        resources.RefreshOnGeneration(rep.generation);

        const std::vector<std::string> standard_bones = {
            "root/pelvis/spine_01/spine_02/spine_03/breast_l",
            "root/pelvis/spine_01/spine_02/spine_03/breast_r",
            "root/pelvis/spine_01/thigh_l",
        };
        ue_backend.bone_paths[kPlayerAlf] = standard_bones;
        ue_backend.bone_paths[kNpcAlf] = standard_bones;
        ue_backend.bone_paths[kUiAlf] = standard_bones;
        ue_backend.bone_paths[kLegacyAshley] = {
            "root/pelvis/spine_01/spine_02/spine_03/chest_l",
            "root/pelvis/spine_01/spine_02/spine_03/chest_r",
        };

        ExprEvalContext env;
        ue_runtime.OnComponentMeshBound(
            kPlayerAlf,
            "/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01",
            "SK_AlfDefault_C_Body01", EntitySource::World, false, true, store, env);
        ue_runtime.OnComponentMeshBound(
            kNpcAlf,
            "/Game/ArtRes/CharRes/NPC/Class_S/AlfNPC/Role/Meshes/SK_AlfNPC_Body01",
            "SK_AlfNPC_Body01", EntitySource::Npc, false, true, store, env);
        ue_runtime.OnComponentMeshBound(
            kUiAlf,
            "/Game/ArtRes/CharRes/Hero/Alf/Default/Role/Meshes/Combat/SK_AlfDefault_C_Body01",
            "SK_AlfDefault_C_Body01", EntitySource::Ui, false, true, store, env);
        ue_runtime.OnComponentMeshBound(
            kLegacyAshley,
            "/Game/ArtRes/CharRes/Hero/Ashley/SK_Ashley",
            "SK_Ashley", EntitySource::World, false, true, store, env);

        panel.SelectMod("Alf_Wardrobe_Showcase");
        last_status_banner = "Gen #" + std::to_string(rep.generation) + " · " + std::to_string(rep.loaded_mods) + " mods";
    }

    void RenderAtmosphericBackdrop() {
        // Simulated Silver Palace twilight parlor backdrop so the frosted-glass acrylic translucency shines!
        ImDrawList* bg = ImGui::GetBackgroundDrawList();
        const ImVec2 sz = ImGui::GetIO().DisplaySize;
        if (sz.x <= 1.0f || sz.y <= 1.0f) return;

        // Deep Victorian midnight-indigo -> warm burgundy-plum ambient gradient
        bg->AddRectFilledMultiColor(
            ImVec2(0.0f, 0.0f), sz,
            IM_COL32(20, 24, 38, 255),
            IM_COL32(34, 24, 42, 255),
            IM_COL32(28, 22, 26, 255),
            IM_COL32(16, 20, 30, 255));

        // Soft warm chandelier ambient glow behind upper-right & cool moonlight behind lower-left
        for (int i = 5; i >= 1; --i) {
            const float r = static_cast<float>(i) * 95.0f;
            bg->AddCircleFilled(ImVec2(sz.x * 0.78f, sz.y * 0.22f), r, IM_COL32(225, 175, 105, 8));
            bg->AddCircleFilled(ImVec2(sz.x * 0.22f, sz.y * 0.78f), r * 0.9f, IM_COL32(105, 145, 220, 7));
        }

        // Subtle architectural paneling lines in background
        const float step = 96.0f;
        for (float x = step; x < sz.x; x += step) {
            bg->AddLine(ImVec2(x, 0.0f), ImVec2(x, sz.y), IM_COL32(255, 255, 255, 7));
        }
        for (float y = step; y < sz.y; y += step) {
            bg->AddLine(ImVec2(0.0f, y), ImVec2(sz.x, y), IM_COL32(255, 255, 255, 7));
        }
    }

    void ProcessUiEvents(const std::vector<UiPanelEvent>& events, const ExprEvalContext& env_ctx) {
        if (events.empty()) return;
        std::vector<RuntimeCommand> cmds;
        for (const auto& ev : events) {
            switch (ev.kind) {
                case UiPanelEvent::Kind::CycleToggleGroup:
                    store.CycleToggleGroup(ev.mod_id, ev.index, EventSource::Panel, env_ctx, cmds);
                    break;
                case UiPanelEvent::Kind::SetToggleGroupState:
                    store.SetToggleGroupState(ev.mod_id, ev.index, ev.sub_index, EventSource::Panel, env_ctx, cmds);
                    break;
                case UiPanelEvent::Kind::SetParameterValue:
                    store.SetParameterValue(ev.mod_id, ev.index, ev.value, EventSource::Panel, env_ctx, cmds);
                    break;
                case UiPanelEvent::Kind::ExecuteAction:
                    store.ExecuteAction(ev.mod_id, ev.index, EventSource::Panel, env_ctx, cmds);
                    break;
                case UiPanelEvent::Kind::PlayAnim:
                    if (const auto* p = store.FindProgram(ev.mod_id)) {
                        if (ev.index >= 0 && ev.index < static_cast<int>(p->animations.size())) {
                            cmds.push_back({RuntimeCommand::Kind::PlayAnim, ev.mod_id,
                                            p->animations[static_cast<size_t>(ev.index)].id, 0.0, EventSource::Panel});
                        }
                    }
                    break;
                case UiPanelEvent::Kind::StopAnim:
                    if (const auto* p = store.FindProgram(ev.mod_id)) {
                        if (ev.index >= 0 && ev.index < static_cast<int>(p->animations.size())) {
                            cmds.push_back({RuntimeCommand::Kind::StopAnim, ev.mod_id,
                                            p->animations[static_cast<size_t>(ev.index)].id, 0.0, EventSource::Panel});
                        }
                    }
                    break;
                case UiPanelEvent::Kind::ResetMod:
                    store.ResetModToDefaults(ev.mod_id, EventSource::Panel, env_ctx, cmds);
                    break;
                case UiPanelEvent::Kind::ReloadControls:
                    LoadDemoModsAndScene();
                    break;
                case UiPanelEvent::Kind::ToggleGlobalPause:
                    store.SetGlobalPaused(!store.IsGlobalPaused());
                    ue_runtime.ResyncAllComponents(store, env_ctx);
                    last_status_banner = store.IsGlobalPaused() ? "Paused (F11)" : "Active";
                    break;
                case UiPanelEvent::Kind::SetKeyOverride:
                    store.SetKeyOverride(ev.mod_id, ev.binding_id, ev.new_key);
                    break;
                case UiPanelEvent::Kind::SaveGlobalConfig:
                    input_router.SetGlobalConfig(config);
                    ue_runtime.SetGlobalConfig(config);
                    last_status_banner = "Settings applied";
                    break;
            }
        }
        if (!cmds.empty()) {
            ue_runtime.ApplyCommands(cmds, store, env_ctx);
        }
    }

    void RenderCornerDockAndInspector(const ExprEvalContext& env_ctx) {
        const ImVec2 disp = ImGui::GetIO().DisplaySize;
        ImGui::SetNextWindowPos(ImVec2(14.0f, disp.y - 44.0f), ImGuiCond_Always);
        const ImGuiWindowFlags dock_flags =
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f, 4.0f));
        if (ImGui::Begin("##PreviewDock", nullptr, dock_flags)) {
            if (ImGui::SmallButton(show_inspector ? "隐藏 UE 监视器" : "UE 实时监视器")) {
                show_inspector = !show_inspector;
            }
            ImGui::SameLine();
            if (!panel.IsOpen() && ImGui::SmallButton("打开 ModHub (F8)")) {
                panel.SetOpen(true);
                input_router.SetPanelOpen(true);
            }
        }
        ImGui::End();
        ImGui::PopStyleVar();

        if (!show_inspector) return;

        ImGui::SetNextWindowPos(ImVec2(14.0f, 14.0f), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(300.0f, 320.0f), ImGuiCond_FirstUseEver);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.08f, 0.08f, 0.10f, 0.90f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
        if (ImGui::Begin("UE 5.4 运行状态监视器", &show_inspector)) {
            ImGui::TextDisabled("%s · DX12 SRV 图标: %zu", last_status_banner.c_str(), resources.UploadedGpuCount());
            if (ImGui::SmallButton("模拟按 NumPad1 (消融过渡)")) {
                std::vector<RuntimeCommand> cmds;
                store.CycleToggleGroup("Alf_Deluxe", 0, EventSource::Keyboard, env_ctx, cmds);
                ue_runtime.ApplyCommands(cmds, store, env_ctx);
            }
            ImGui::Separator();
            auto draw_phys = [&](const char* label, UeComponentHandle comp) {
                const auto* bindings = ue_runtime.AnimChain().FindNativePhysicsBindings(comp);
                if (!bindings || bindings->empty()) {
                    ImGui::BulletText("%s: 未激活", label);
                } else {
                    const auto& b = bindings->front();
                    ImGui::BulletText("%s: %s (damp=%.2f wd=%.2f)", label, b.profile_id.c_str(),
                                      b.settings.damping, b.settings.world_damping);
                }
            };
            draw_phys("主控阿芙", kPlayerAlf);
            draw_phys("UI 预览 ", kUiAlf);
            draw_phys("阿什莉  ", kLegacyAshley);
            float dissolve = 0.0f;
            for (const auto& [k, v] : ue_backend.scalars[kPlayerAlf]) {
                if (k.find("DissolveAmount") != std::string::npos) dissolve = std::max(dissolve, v);
            }
            ImGui::ProgressBar(dissolve, ImVec2(-1.0f, 14.0f), "Dissolve");
        }
        ImGui::End();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    }

    bool InitD3D12(UINT width, UINT height) {
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;

        HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
        if (FAILED(hr)) {
            IDXGIAdapter* warp = nullptr;
            if (SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) && warp) {
                hr = D3D12CreateDevice(warp, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
                warp->Release();
            }
        }
        if (FAILED(hr) || !device) return false;

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) return false;

        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.BufferCount = 2;
        scd.Width = width;
        scd.Height = height;
        scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scd.SampleDesc.Count = 1;

        IDXGISwapChain1* sc1 = nullptr;
        if (FAILED(factory->CreateSwapChainForHwnd(queue, hwnd, &scd, nullptr, nullptr, &sc1)) || !sc1) {
            return false;
        }
        hr = sc1->QueryInterface(IID_PPV_ARGS(&swap_chain));
        sc1->Release();
        if (FAILED(hr) || !swap_chain) return false;

        if (!overlay.Initialize(swap_chain, queue, hwnd)) return false;
        overlay.LoadExternalFont(config.font_path, 16.0f);
        return true;
    }

    void ShutdownD3D12() {
        resources.ReleaseAll();
        overlay.Shutdown();
        if (swap_chain) { swap_chain->Release(); swap_chain = nullptr; }
        if (queue) { queue->Release(); queue = nullptr; }
        if (device) { device->Release(); device = nullptr; }
        if (factory) { factory->Release(); factory = nullptr; }
    }
};

PreviewApp* g_app = nullptr;

uint8_t QueryCurrentModifiers() {
    uint8_t mask = kModNone;
    if (GetKeyState(VK_CONTROL) & 0x8000) mask |= kModCtrl;
    if (GetKeyState(VK_MENU) & 0x8000) mask |= kModAlt;
    if (GetKeyState(VK_SHIFT) & 0x8000) mask |= kModShift;
    return mask;
}

LRESULT CALLBACK PreviewWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) {
        return TRUE;
    }
    if (!g_app) return DefWindowProcW(hWnd, msg, wParam, lParam);

    switch (msg) {
        case WM_SIZE:
            if (wParam != SIZE_MINIMIZED) {
                g_app->resize_w = LOWORD(lParam);
                g_app->resize_h = HIWORD(lParam);
                g_app->resize_pending = true;
            }
            return 0;
        case WM_ACTIVATE:
            g_app->input_router.SetWindowFocused(LOWORD(wParam) != WA_INACTIVE);
            return 0;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYUP: {
            const bool pressed = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
            const uint32_t vk = static_cast<uint32_t>(wParam);
            const uint8_t mods = QueryCurrentModifiers();
            if (pressed && g_app->panel.CaptureShortcut(vk, mods)) return 0;
            const bool text_active = ImGui::GetCurrentContext() && ImGui::GetIO().WantTextInput;
            g_app->input_router.SetTextInputActive(text_active);
            ExprEvalContext env;
            const auto active = g_app->ue_runtime.CollectActiveModIds();
            const auto res = g_app->input_router.OnKeyEvent(vk, pressed, mods, g_app->store, env, &active);
            if (res.toggle_panel_requested) {
                g_app->panel.ToggleOpen();
                g_app->input_router.SetPanelOpen(g_app->panel.IsOpen());
            }
            if (res.reload_controls_requested) {
                g_app->LoadDemoModsAndScene();
            }
            if (res.toggle_global_pause_requested) {
                g_app->store.SetGlobalPaused(!g_app->store.IsGlobalPaused());
                g_app->ue_runtime.ResyncAllComponents(g_app->store, env);
            }
            if (!res.commands.empty()) {
                g_app->ue_runtime.ApplyCommands(res.commands, g_app->store, env);
            }
            if (res.consumed) return 0;
            break;
        }
        case WM_DESTROY:
            g_app->running = false;
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

} // namespace

int main(int argc, char** argv) {
    int smoke_frames = 0;
    std::string screenshot_path;
    bool start_light = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--smoke-frames" && i + 1 < argc) {
            smoke_frames = std::atoi(argv[++i]);
        } else if (arg == "--screenshot" && i + 1 < argc) {
            screenshot_path = argv[++i];
            if (smoke_frames <= 0) smoke_frames = 3;
        } else if (arg == "--light") {
            start_light = true;
        }
    }

    PreviewApp app;
    g_app = &app;
    app.root_dir = DetectSpfRootDir();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = PreviewWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    wc.lpszClassName = L"SPF_ModHub_DX12_Preview_Class";
    RegisterClassExW(&wc);

    const UINT init_w = 1140;
    const UINT init_h = 780;
    app.hwnd = CreateWindowExW(
        0, wc.lpszClassName,
        L"SPF ModHub Overlay Preview  |  F8 开关面板 · F10 重载 · F11 暂停",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, static_cast<int>(init_w), static_cast<int>(init_h),
        nullptr, nullptr, wc.hInstance, nullptr);
    if (!app.hwnd) {
        std::printf("[FAIL] CreateWindowExW failed\n");
        return 1;
    }

    if (!app.InitD3D12(init_w, init_h)) {
        std::printf("[FAIL] InitD3D12 failed\n");
        DestroyWindow(app.hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    app.resources.SetAssetsRootDir(WideToUtf8((app.root_dir / L"assets").wstring()));
    app.resources.SetGpuUploader(&app.overlay);
    app.input_router.SetGlobalConfig(app.config);
    app.ue_runtime.SetGlobalConfig(app.config);
    app.ue_runtime.SetBackend(&app.ue_backend);
    app.LoadDemoModsAndScene();

    app.panel.SetLightTheme(start_light);
    app.panel.SetOpen(true);
    app.input_router.SetPanelOpen(true);

    if (smoke_frames <= 0) {
        ShowWindow(app.hwnd, SW_SHOWDEFAULT);
        UpdateWindow(app.hwnd);
    }

    const float clear_bg[4] = {0.06f, 0.07f, 0.11f, 1.0f};
    auto prev_time = std::chrono::steady_clock::now();
    int rendered_frames = 0;

    const SpfNavTab smoke_tabs[] = {
        SpfNavTab::CharacterMods,
        SpfNavTab::GlobalLogicMods,
        SpfNavTab::HotkeysOverview,
        SpfNavTab::Settings,
    };

    while (app.running) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) app.running = false;
        }
        if (!app.running) break;

        if (app.resize_pending && app.resize_w > 0 && app.resize_h > 0) {
            app.resize_pending = false;
            app.overlay.OnBeforeResize();
            if (SUCCEEDED(app.swap_chain->ResizeBuffers(0, app.resize_w, app.resize_h, DXGI_FORMAT_UNKNOWN, 0))) {
                app.overlay.OnAfterResize(app.swap_chain);
            }
        }

        const auto now = std::chrono::steady_clock::now();
        double dt = std::chrono::duration<double>(now - prev_time).count();
        prev_time = now;
        if (dt <= 0.0 || dt > 0.1) dt = 1.0 / 60.0;

        ExprEvalContext env;
        env.game_dt = dt;
        app.store.StepSpringsAndInteracts(dt, env);
        app.ue_runtime.StepFrame(dt);

        if (smoke_frames > 0 && screenshot_path.empty()) {
            app.panel.SetActiveNavTab(smoke_tabs[rendered_frames % 4]);
            if (rendered_frames == 1) {
                std::vector<RuntimeCommand> cmds;
                app.store.CycleToggleGroup("Alf_Deluxe", 0, EventSource::Keyboard, env, cmds);
                app.ue_runtime.ApplyCommands(cmds, app.store, env);
            }
        }

        app.overlay.BeginFrame();
        app.RenderAtmosphericBackdrop();
        if (screenshot_path.empty()) {
            app.RenderCornerDockAndInspector(env);
        }

        const auto counts = app.ue_runtime.CollectEntityCounts();
        std::vector<UiPanelEvent> ui_events;
        if (app.panel.IsOpen()) {
            app.panel.Render(app.store, app.resources, app.input_router, app.config, counts, env, ui_events);
        }

        const uint32_t bb_idx = app.swap_chain->GetCurrentBackBufferIndex();
        app.overlay.EndFrameAndRender(app.swap_chain, clear_bg);
        if (!screenshot_path.empty() && rendered_frames + 1 == smoke_frames) {
            app.overlay.WaitForGpuIdle();
            CaptureBackBufferToPng(app.device, app.queue, app.swap_chain, bb_idx, screenshot_path);
        }
        app.swap_chain->Present(smoke_frames > 0 ? 0 : 1, 0);

        app.ProcessUiEvents(ui_events, env);
        ++rendered_frames;

        if (smoke_frames > 0 && rendered_frames >= smoke_frames) {
            break;
        }
    }

    const size_t uploaded = app.resources.UploadedGpuCount();
    app.ShutdownD3D12();
    DestroyWindow(app.hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    g_app = nullptr;

    if (smoke_frames > 0) {
        if (uploaded < 4) {
            std::printf("[FAIL] DX12 preview smoke uploaded too few external PNG icons: %zu\n", uploaded);
            return 1;
        }
        std::printf("[SPF DX12 Preview Smoke] PASS frames=%d external_icons_dx12_srv=%zu\n",
                    rendered_frames, uploaded);
    }
    return 0;
}
