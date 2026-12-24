#!/usr/bin/env python3
"""
SPF Build-Time Static UE5 Schema Validator
Validates SPF's C++ reflection keys, enums, UFunctions, and config/game_profile.ini
directly against SilverPalace.usmap (and optionally SilverPalaceClient-Win64-Shipping.exe)
so property typos, wrong enum values, or game-patch renames are caught BEFORE launch!
"""

import argparse
import glob
import os
import re
import struct
import sys
from pathlib import Path

LEGACY_FALLBACK_PROPS = {
    "FinalRefBoneInfo",           # C++ FReferenceSkeleton non-UPROPERTY fallback
    "Instance_DEPRECATED",        # UE4 AnimNode fallback
    "MasterPoseComponent",        # UE4 fallback for UE5 LeaderPoseComponent
    "OverridePostProcessAnimBP",  # Optional engine fork fallback before PostProcessAnimBlueprint
    "RefSkeleton",                # C++ USkeletalMesh non-UPROPERTY fallback
    "UsageFlagWarnings",          # Optional UMaterial warning mask
}

LEGACY_FALLBACK_FUNCS = {
    "SetOverridePostProcessAnimBP",  # Optional legacy fallback (Shipping adopts baked PPABP)
    "SetLabelText",                  # Optional author Blueprint widget method
}

REQUIRED_EXACT_PROPS = [
    ("Actor", "bHidden", "Bool"),
    ("Actor", "RootComponent", "Object"),
    ("SceneComponent", "bVisible", "Bool"),
    ("SceneComponent", "bHiddenInGame", "Bool"),
    ("SceneComponent", "AttachChildren", "Array<Object>"),
    ("PrimitiveComponent", "DitherByCameraOption", "Enum<Byte,EDitherByCameraOption>"),
    ("SPPlayerController", "GameSystemManager", "Object"),
    ("SPLuaGameInstance", "GameSystemManager", "Object"),
    ("SPGameSystemManager", "m_mapGameSystem", "Map<Object,Object>"),
    ("SPGameSystemManager", "CollectedGameSystem", "Map<Object,Object>"),
    ("GameEngine", "GameInstance", "Object"),
    ("GameViewportClient", "World", "Object"),
    ("GameViewportClient", "GameInstance", "Object"),
    ("World", "OwningGameInstance", "Object"),
]

REQUIRED_EXACT_ENUMS = {
    "EDitherByCameraOption": {0: "FollowMesh", 1: "ForceOn", 2: "ForceOff"},
    "ECameraIgnoreDitherReason": {0: "None", 1: "Dialogue", 2: "GamePlayCameraMode", 4: "CameraDebugger"},
}


def parse_usmap(usmap_path: str):
    data = Path(usmap_path).read_bytes()
    if len(data) < 20:
        raise RuntimeError(f"usmap too small: {len(data)} bytes")
    magic, ver = struct.unpack_from("<HB", data, 0)
    if magic != 0x30C4:
        raise RuntimeError(f"unexpected usmap magic 0x{magic:04X}")
    pos = 3
    if ver >= 1:
        has_ver = struct.unpack_from("<I", data, pos)[0]
        pos += 4
        if has_ver:
            raise RuntimeError("versioned usmap header not yet supported in lightweight parser")
    comp = data[pos]
    pos += 1
    csize, dsize = struct.unpack_from("<II", data, pos)
    pos += 8
    if comp != 0:
        raise RuntimeError(f"compressed usmap (method={comp}) not supported without external decompressor")

    def ru8():
        nonlocal pos
        v = data[pos]
        pos += 1
        return v

    def ru16():
        nonlocal pos
        v = struct.unpack_from("<H", data, pos)[0]
        pos += 2
        return v

    def ru32():
        nonlocal pos
        v = struct.unpack_from("<I", data, pos)[0]
        pos += 4
        return v

    def ri32():
        nonlocal pos
        v = struct.unpack_from("<i", data, pos)[0]
        pos += 4
        return v

    def ri64():
        nonlocal pos
        v = struct.unpack_from("<q", data, pos)[0]
        pos += 8
        return v

    name_cnt = ru32()
    names = []
    for _ in range(name_cnt):
        nlen = ru16() if ver >= 3 else ru8()
        names.append(data[pos:pos + nlen].decode("utf-8", "replace"))
        pos += nlen

    def rname():
        idx = ri32()
        return names[idx] if 0 <= idx < len(names) else f"#{idx}"

    enum_cnt = ru32()
    enums = {}
    for _ in range(enum_cnt):
        ename = rname()
        ecnt = ru16() if ver >= 4 else ru8()
        vals = {}
        for idx in range(ecnt):
            if ver >= 4:
                ev = ri64()
                en = rname()
                vals[ev] = en
            else:
                vals[idx] = rname()
        enums[ename] = vals

    prop_types = {
        0: "Byte", 1: "Bool", 2: "Int", 3: "Float", 4: "Object", 5: "Name",
        6: "Delegate", 7: "Double", 8: "Array", 9: "Struct", 10: "Str",
        11: "Text", 12: "Interface", 13: "MulticastDelegate", 14: "WeakObject",
        15: "LazyObject", 16: "AssetObject", 17: "SoftObject", 18: "UInt64",
        19: "UInt32", 20: "UInt16", 21: "Int64", 22: "Int16", 23: "Int8",
        24: "Map", 25: "Set", 26: "Enum", 27: "FieldPath", 28: "Optional",
        29: "Utf8Str", 30: "AnsiStr",
    }

    def read_prop_type():
        t = ru8()
        tn = prop_types.get(t, f"T{t}")
        if t == 26:
            inner = read_prop_type()
            en = rname()
            return f"Enum<{inner},{en}>"
        if t == 9:
            return f"Struct<{rname()}>"
        if t in (8, 25, 28):
            return f"{tn}<{read_prop_type()}>"
        if t == 24:
            k = read_prop_type()
            v = read_prop_type()
            return f"Map<{k},{v}>"
        return tn

    struct_cnt = ru32()
    structs = {}
    all_props_lower = {}
    for _ in range(struct_cnt):
        sname = rname()
        super_name = rname()
        _prop_cnt = ru16()
        ser_cnt = ru16()
        props = {}
        for _ in range(ser_cnt):
            _sidx = ru16()
            _adim = ru8()
            pname = rname()
            ptype = read_prop_type()
            props[pname] = ptype
            all_props_lower.setdefault(pname.lower(), set()).add((sname, ptype))
        structs[sname] = (super_name, props)
    return enums, structs, all_props_lower


def find_prop_in_hierarchy(structs, cls_name, prop_name):
    cur = cls_name
    for _ in range(24):
        if cur not in structs:
            return None
        sup, props = structs[cur]
        for k, v in props.items():
            if k.lower() == prop_name.lower():
                return v
        if not sup or sup.startswith("#"):
            break
        cur = sup
    return None


def parse_game_profile_ini(ini_path: Path):
    section = ""
    antifade = {"fields": [], "cvars": [], "mpcs": []}
    for raw in ini_path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith(";") or line.startswith("#"):
            continue
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1].strip()
            continue
        if "=" not in line:
            continue
        k, v = [x.strip() for x in line.split("=", 1)]
        if section == "AntiFade":
            kl = k.lower()
            if kl in ("ignore_dither_system", "ignore_dither_func", "ignore_dither_reason"):
                antifade[kl] = v
            elif kl.startswith("field."):
                parts = [p.strip() for p in v.split("|")]
                if len(parts) >= 5:
                    antifade["fields"].append(tuple(parts[:5]))
            elif kl.startswith("cvar."):
                parts = [p.strip() for p in v.split("|")]
                if len(parts) >= 3:
                    antifade["cvars"].append(tuple(parts[:3]))
            elif kl.startswith("mpc."):
                parts = [p.strip() for p in v.split("|")]
                if len(parts) >= 4:
                    antifade["mpcs"].append(tuple(parts[:4]))
    return antifade


def main():
    parser = argparse.ArgumentParser(description="Validate SPF reflection & game_profile.ini against SilverPalace.usmap")
    parser.add_argument("--repo", default=str(Path(__file__).resolve().parents[2]))
    parser.add_argument("--usmap", default=os.environ.get("SPF_USMAP_PATH", r"F:\F-model\SP\SilverPalace.usmap"))
    parser.add_argument(
        "--exe",
        default=os.environ.get(
            "SPF_GAME_EXE",
            r"D:\SilverPalaceLauncherCN\Silver Palace\SilverPalace\Binaries\Win64\SilverPalaceClient-Win64-Shipping.exe",
        ),
    )
    args = parser.parse_args()

    repo = Path(args.repo)
    usmap_path = Path(args.usmap)
    if not usmap_path.is_file():
        print(f"[USMAP VALIDATE SKIP] usmap not found at {usmap_path} (set SPF_USMAP_PATH to enable)")
        return 0

    enums, structs, all_props_lower = parse_usmap(str(usmap_path))
    errors = []
    checks = 0

    # 1. Exact required engine & game properties
    for cls_name, prop_name, expected_type in REQUIRED_EXACT_PROPS:
        checks += 1
        actual = find_prop_in_hierarchy(structs, cls_name, prop_name)
        if actual != expected_type:
            errors.append(f"Required property {cls_name}.{prop_name}: expected {expected_type}, got {actual}")

    # 2. Exact required engine & game enums
    for enum_name, expected_map in REQUIRED_EXACT_ENUMS.items():
        checks += 1
        if enum_name not in enums:
            errors.append(f"Missing enum {enum_name} in usmap")
            continue
        for val, label in expected_map.items():
            checks += 1
            if enums[enum_name].get(val) != label:
                errors.append(f"Enum {enum_name}[{val}]: expected {label}, got {enums[enum_name].get(val)}")

    # 3. Validate config/game_profile.ini [AntiFade] rules + C++ defaults sync
    ini_path = repo / "config" / "game_profile.ini"
    af = parse_game_profile_ini(ini_path)
    checks += 1
    sys_name = af.get("ignore_dither_system", "")
    if sys_name not in structs:
        errors.append(f"game_profile.ini ignore_dither_system={sys_name} not found in usmap")

    checks += 1
    try:
        reason_val = int(af.get("ignore_dither_reason", "0"))
    except ValueError:
        reason_val = -1
    reason_enum = enums.get("ECameraIgnoreDitherReason", {})
    if reason_val <= 0 or reason_val not in reason_enum:
        errors.append(
            f"game_profile.ini ignore_dither_reason={af.get('ignore_dither_reason')} is not an exact bit in ECameraIgnoreDitherReason ({reason_enum})"
        )

    for sys_cls, cfg_prop, struct_prop, field_prop, _target_val in af["fields"]:
        checks += 1
        if sys_cls not in structs:
            errors.append(f"AntiFade field rule system class missing: {sys_cls}")
            continue
        cfg_type = find_prop_in_hierarchy(structs, sys_cls, cfg_prop)
        if cfg_type is None:
            errors.append(f"AntiFade field rule property missing: {sys_cls}.{cfg_prop}")
        if struct_prop:
            checks += 1
            if struct_prop.lower() not in all_props_lower:
                errors.append(f"AntiFade nested struct property missing in usmap: {struct_prop}")
            else:
                st_types = [t for _, t in all_props_lower[struct_prop.lower()] if t.startswith("Struct<")]
                st_matched = False
                for st_t in st_types:
                    inner_st = st_t[len("Struct<"):-1]
                    ft = find_prop_in_hierarchy(structs, inner_st, field_prop)
                    if ft == "Float":
                        st_matched = True
                        break
                if not st_matched:
                    errors.append(f"AntiFade nested float field missing or non-Float: {struct_prop}.{field_prop}")
        else:
            checks += 1
            hits = all_props_lower.get(field_prop.lower(), set())
            if not any(t == "Float" for _, t in hits):
                errors.append(f"AntiFade float field missing or non-Float in usmap: {cfg_prop}.{field_prop}")

    # Verify C++ AntiFadeProfileConfig::Defaults() stays synchronized with config/game_profile.ini
    parser_cpp = (repo / "src" / "core" / "spf_ini_parser.cpp").read_text(encoding="utf-8")
    m_def = re.search(r"AntiFadeProfileConfig::Defaults\(\)\s*\{(.*?)\n\}", parser_cpp, re.S)
    if not m_def:
        errors.append("Could not locate AntiFadeProfileConfig::Defaults() in spf_ini_parser.cpp")
    else:
        body = m_def.group(1)
        checks += 1
        m_r = re.search(r"ignore_dither_reason\s*=\s*(\d+)", body)
        if not m_r or int(m_r.group(1)) != reason_val:
            errors.append(f"C++ AntiFadeProfileConfig::Defaults() ignore_dither_reason != game_profile.ini ({reason_val})")
        checks += 1
        cpp_fields = re.findall(r'\{"[^"]+",\s*"[^"]+",\s*"[^"]*",\s*"[^"]+",\s*[0-9.]+f\}', body)
        if len(cpp_fields) != len(af["fields"]):
            errors.append(
                f"C++ AntiFadeProfileConfig::Defaults() field_rules count ({len(cpp_fields)}) != game_profile.ini ({len(af['fields'])})"
            )
        checks += 1
        cpp_mpcs = re.findall(r'\{"/Game/[^"]+",\s*"[^"]+",\s*[0-9.]+f,\s*[0-9.]+f\}', body)
        if len(cpp_mpcs) != len(af["mpcs"]):
            errors.append(
                f"C++ AntiFadeProfileConfig::Defaults() mpc_scalars count ({len(cpp_mpcs)}) != game_profile.ini ({len(af['mpcs'])})"
            )

    # 4. Validate EVERY C++ FindPropertyOffset / FindPropertyField literal across src/ue/*.{h,cpp}
    src_files = glob.glob(str(repo / "src" / "ue" / "*.cpp")) + glob.glob(str(repo / "src" / "ue" / "*.h"))
    prop_refs = {}
    func_refs = {}
    for sf in src_files:
        txt = Path(sf).read_text(encoding="utf-8", errors="ignore")
        fname = os.path.basename(sf)
        for m in re.finditer(r'FindProperty(?:Offset|Field)\s*\([^,]+,\s*"([^"]+)"', txt):
            prop_refs.setdefault(m.group(1), set()).add(fname)
        for m in re.finditer(r'(?:InvokeReflectedFunction|FindFunction)\s*\([^,]+,\s*"([^"]+)"', txt):
            func_refs.setdefault(m.group(1), set()).add(fname)

    for prop_name, files in sorted(prop_refs.items()):
        checks += 1
        if prop_name in LEGACY_FALLBACK_PROPS:
            continue
        if prop_name.lower() not in all_props_lower:
            errors.append(f"C++ reflected property '{prop_name}' not found in usmap (used in {sorted(files)})")

    # 5. Validate UFunction names against Shipping binary if present
    exe_checked = False
    exe_path = Path(args.exe)
    if exe_path.is_file():
        exe_checked = True
        exe_bytes = exe_path.read_bytes()
        ign_fn = af.get("ignore_dither_func", "")
        if ign_fn:
            checks += 1
            if ign_fn.encode("ascii") not in exe_bytes:
                errors.append(f"game_profile.ini ignore_dither_func '{ign_fn}' not found in Shipping exe")
        for fn_name, files in sorted(func_refs.items()):
            if fn_name.startswith("Spf") or fn_name in LEGACY_FALLBACK_FUNCS:
                continue
            checks += 1
            if fn_name.encode("ascii") not in exe_bytes:
                errors.append(f"C++ reflected UFunction '{fn_name}' not found in Shipping exe (used in {sorted(files)})")

    if errors:
        print(f"[USMAP VALIDATE FAIL] {len(errors)} mismatch(es) across {checks} checks:")
        for e in errors:
            print(f"  - {e}")
        return 1

    print(
        f"[USMAP VALIDATE OK] checks={checks} structs={len(structs)} enums={len(enums)} "
        f"cpp_props={len(prop_refs)} cpp_funcs={len(func_refs)} exe_verified={1 if exe_checked else 0}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
