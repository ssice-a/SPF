"""
Non-destructive UE 5.4 Editor helper: duplicate existing ModHub WBP assets from
`/Game/ModHub/Core/` into `/Game/SPF/Shell/` so you can strip old scanning/logic nodes
and cook a 100% pure-visual `SPF_Shell_ModHub_P.pak` without touching original ModHub V9 assets.

Usage:
  UnrealEditor-Cmd.exe <Project.uproject> -NullRHI -run=pythonscript -script=ue_prepare_shell_modhub.py
"""

import unreal

SRC_DIR = "/Game/ModHub/Core"
DST_DIR = "/Game/SPF/Shell"

SHELL_ASSETS = [
    ("WBP_ModHub", "WBP_SpfShell_ModHub"),
    ("WBP_ModTabButton", "WBP_SpfShell_ModTabButton"),
    ("WBP_ModTabContent", "WBP_SpfShell_ModTabContent"),
    ("WBP_ToggleGroupRow", "WBP_SpfShell_ToggleGroupRow"),
    ("WBP_MorphSliderRow", "WBP_SpfShell_MorphSliderRow"),
    ("WBP_AnimEntryRow", "WBP_SpfShell_AnimEntryRow"),
]


def main():
    unreal.EditorAssetLibrary.make_directory(DST_DIR)
    copied = 0
    for src_name, dst_name in SHELL_ASSETS:
        src_path = f"{SRC_DIR}/{src_name}"
        dst_path = f"{DST_DIR}/{dst_name}"
        if not unreal.EditorAssetLibrary.does_asset_exist(src_path):
            unreal.log_warning(f"[SPF Shell] Source asset missing, skipped: {src_path}")
            continue
        if unreal.EditorAssetLibrary.does_asset_exist(dst_path):
            unreal.log(f"[SPF Shell] Target already exists, preserved: {dst_path}")
            continue
        if unreal.EditorAssetLibrary.duplicate_asset(src_path, dst_path):
            copied += 1
            unreal.log(f"[SPF Shell] Duplicated {src_path} -> {dst_path}")
        else:
            unreal.log_error(f"[SPF Shell] Failed to duplicate {src_path} -> {dst_path}")

    unreal.log(
        f"[SPF Shell] Done (copied={copied}). Original {SRC_DIR} was NOT modified. "
        "Next: wire SpfShellSetVisible / SpfShellRefreshMods / SpfShellMountTabContent / "
        "SpfShellSyncStandardModView + BFL_SpfApi calls per docs/umg-author-guide.md."
    )


if __name__ == "__main__":
    main()
