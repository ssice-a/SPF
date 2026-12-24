"""Export lossless PNG icons from UE 5.4 IC_Mod_*.uasset into external SPF assets.

SPF strictly keeps all art assets outside SPF.asi (DLL), mirroring UE logical asset paths:
  /Game/ModHub/Core/IC_Mod_<Name> -> SPF/assets/icons/builtin/IC_Mod_<Name>.png

Usage:
  1) Inside UnrealEditor-Cmd.exe:
       UnrealEditor-Cmd.exe <Project.uproject> -ExecutePythonScript=extract_modhub_icons.py
  2) Standalone wrapper (auto-invokes UnrealEditor-Cmd.exe):
       python extract_modhub_icons.py <Project.uproject> [dst_dir]
     Environment variables (optional):
       UE54_EDITOR_CMD : path to UnrealEditor-Cmd.exe (defaults to UnrealEditor-Cmd.exe in PATH)
       SPF_UPROJECT    : default .uproject path when omitted on CLI
       SPF_ICON_OUT_DIR: output icon directory (defaults to <repo>/assets/icons/builtin)
"""

from __future__ import annotations

import os
import subprocess
import sys

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.abspath(os.path.join(SCRIPT_DIR, "..", ".."))
DEFAULT_UE_CMD = os.environ.get("UE54_EDITOR_CMD", "UnrealEditor-Cmd.exe")
DEFAULT_UPROJECT = os.environ.get("SPF_UPROJECT", "")
DEFAULT_DST = os.path.join(REPO_ROOT, "assets", "icons", "builtin")


def run_inside_unreal(dst_dir: str) -> int:
    import glob
    import unreal  # type: ignore

    os.makedirs(dst_dir, exist_ok=True)
    content_dir = unreal.Paths.project_content_dir()
    uassets = sorted(glob.glob(os.path.join(content_dir, "ModHub", "Core", "IC_Mod_*.uasset")))
    exported = 0
    for fs_path in uassets:
        name = os.path.splitext(os.path.basename(fs_path))[0]
        obj = unreal.load_asset(f"/Game/ModHub/Core/{name}.{name}")
        if obj is None:
            unreal.log_warning(f"[SPF] Failed to load /Game/ModHub/Core/{name}")
            continue
        out_path = os.path.join(dst_dir, f"{name}.png")
        task = unreal.AssetExportTask()
        task.object = obj
        task.filename = out_path
        task.automated = True
        task.prompt = False
        task.replace_identical = True
        task.exporter = unreal.TextureExporterPNG()
        ok = unreal.Exporter.run_asset_export_task(task)
        if ok and os.path.isfile(out_path):
            exported += 1
            unreal.log(f"[SPF] Exported {out_path} ({os.path.getsize(out_path)} bytes)")
        else:
            unreal.log_error(f"[SPF] Failed exporting {name} -> {out_path}")

    unreal.log(f"[SPF] Total exported icons: {exported}")
    return 0 if exported > 0 else 1


def main() -> int:
    try:
        import unreal  # noqa: F401
        in_unreal = True
    except ImportError:
        in_unreal = False

    if in_unreal:
        dst_dir = os.environ.get("SPF_ICON_OUT_DIR", DEFAULT_DST)
        rc = run_inside_unreal(dst_dir)
        if rc != 0:
            raise RuntimeError("No IC_Mod_* assets exported")
        return 0

    uproject = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_UPROJECT
    if not uproject:
        print(
            "[SPF] Usage: python extract_modhub_icons.py <Path/To/Project.uproject> [dst_dir]\n"
            "      Or set SPF_UPROJECT (and optionally UE54_EDITOR_CMD) environment variables."
        )
        return 1
    dst_dir = sys.argv[2] if len(sys.argv) > 2 else DEFAULT_DST
    env = dict(os.environ)
    env["SPF_ICON_OUT_DIR"] = os.path.abspath(dst_dir)
    cmd = [
        DEFAULT_UE_CMD,
        uproject,
        "-unattended",
        "-nop4",
        "-nosplash",
        "-NullRHI",
        "-run=pythonscript",
        f"-script={os.path.abspath(__file__)}",
    ]
    print("[SPF] Running UE 5.4 lossless PNG export:", " ".join(cmd))
    res = subprocess.run(cmd, env=env)
    return res.returncode


if __name__ == "__main__":
    rc = main()
    if rc != 0:
        sys.exit(rc)
