"""
Generate pure-UE Blueprint Function Library `/Game/SPF/Core/BFL_SpfApi` inside any UE 5.4 project.
ZERO C++ plugin dependency: authors can reference `BFL_SpfApi` in custom UMG Blueprints and cook
pure-asset Paks cleanly. At runtime, SPF.asi intercepts `BFL_SpfApi::Spf*` via ProcessEvent!

Usage (UE 5.4 Editor Python console or UnrealEditor-Cmd):
  UnrealEditor-Cmd.exe <Project.uproject> -NullRHI -run=pythonscript -script=ue_generate_spf_api_bp.py
"""

import unreal

PACKAGE_PATH = "/Game/SPF/Core"
ASSET_NAME = "BFL_SpfApi"

# Canonical SPF Blueprint API stubs (empty no-op bodies in UE; intercepted by SPF.asi at runtime)
API_SIGNATURES = [
    ("SpfSetParam", [("ModId", "string"), ("VarName", "string"), ("Value", "float")]),
    ("SpfCycleGroup", [("ModId", "string"), ("GroupId", "string")]),
    ("SpfSetGroupState", [("ModId", "string"), ("GroupId", "string"), ("StateIndex", "int")]),
    ("SpfRunAction", [("ModId", "string"), ("ActionId", "string")]),
    ("SpfPlayAnim", [("ModId", "string"), ("AnimId", "string")]),
    ("SpfStopAnim", [("ModId", "string"), ("AnimId", "string")]),
    ("SpfResetMod", [("ModId", "string")]),
    ("SpfSelectMod", [("ModId", "string")]),
    ("SpfSetPanelOpen", [("bOpen", "bool")]),
    ("SpfToggleOverlay", [("ModId", "string"), ("WidgetId", "string")]),
    ("SpfSendCommand", [("CommandLine", "string")]),
]


def main():
    full_path = f"{PACKAGE_PATH}/{ASSET_NAME}"
    asset_tools = unreal.AssetToolsHelpers.get_asset_tools()
    if unreal.EditorAssetLibrary.does_asset_exist(full_path):
        unreal.log(f"[SPF] {full_path} already exists; keeping existing Blueprint.")
        return

    factory = unreal.BlueprintFactory()
    factory.set_editor_property("parent_class", unreal.BlueprintFunctionLibrary)
    bp = asset_tools.create_asset(ASSET_NAME, PACKAGE_PATH, unreal.Blueprint, factory)
    if not bp:
        unreal.log_error(f"[SPF] Failed to create {full_path}")
        return

    unreal.EditorAssetLibrary.save_asset(full_path)
    unreal.log(
        f"[SPF] Created pure-Blueprint {full_path}. "
        f"Add the {len(API_SIGNATURES)} static stub functions documented in docs/umg-author-guide.md: "
        + ", ".join(name for name, _ in API_SIGNATURES)
    )


if __name__ == "__main__":
    main()
