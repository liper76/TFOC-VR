#!/usr/bin/env python3
"""
TFOC-VR Multiplayer Modding SDK CLI Toolkit (Python 3 stdlib, zero external deps).
Commands:
  init <map|mode|character> <mod_id> [--out DIR]
  import-obj <input.obj> --id <mod_id> --type <map|character> [--scale 200] [--out DIR]
  validate <mod_dir>
  pack <mod_dir> [--out file.tfocmod]
  install <file.tfocmod> [--mods-dir BinariesVR/Mods]
  list-chassis
"""
import argparse
import configparser
import os
import shutil
import sys
import zipfile

PLAYABLE_CHASSIS = [
    ("Bruticus", "L09_FinalFight_Bruticus_DSN_m", "TR_Bruticus_ROBO_p"),
    ("Grimlock", "L06_Grimlock_DSN_m", "TR_Grimlock_ROBO_p"),
    ("OptimusPrime", "L02a_Optimus_DSN_m", "TR_OptimusPrime_ROBO_p"),
    ("Megatron", "L07_Megatron_DSN_m", "TR_Megatron_ROBO_p"),
    ("BumbleBee", "L01_Bumblebee_DSN_m", "TR_BumbleBee_ROBO_p"),
    ("Jazz", "L04_Jazz_DSN_m", "TR_Jazz_ROBO_p"),
    ("StarScream", "L05_Starscream_DSN_m", "TR_StarScream_ROBO_p"),
    ("Soundwave", "L08_Soundwave_DSN_m", "TR_Soundwave_ROBO_p"),
    ("Shockwave", "L06_Shockwave_DSN_m", "TR_Shockwave_ROBO_p"),
    ("Swindle", "L03_Swindle_DSN_m", "TR_Swindle_ROBO_p"),
    ("Vortex", "L03_Vortex_DSN_m", "TR_Vortex_ROBO_p"),
    ("Cliffjumper", "L04_Cliffjumper_DSN_m", "TR_Cliffjumper_ROBO_p"),
    ("Jetfire", "L09_Jetfire_DSN_m", "TR_Jetfire_ROBO_p"),
    ("CustomLeader (Titan)", "MP_Base", "TR_CustomLeader_ROBODEF_p"),
    ("CustomSoldier (Destroyer)", "MP_Base", "TR_CustomSoldier_ROBODEF_p"),
    ("CustomScientist", "MP_Base", "TR_CustomScientist_ROBODEF_p"),
    ("CustomScout (Infiltrator)", "MP_Base", "TR_CustomScout_ROBODEF_p"),
]

def fnv1a_file(path: str, seed: int = 2166136261) -> int:
    h = seed
    with open(path, "rb") as f:
        while True:
            chunk = f.read(4096)
            if not chunk:
                break
            for b in chunk:
                h ^= b
                h = (h * 16777619) & 0xFFFFFFFF
    return h

def cmd_init(args):
    out_dir = os.path.join(args.out, args.mod_id)
    os.makedirs(out_dir, exist_ok=True)
    ini_path = os.path.join(out_dir, "mod.ini")
    if args.type == "map":
        content = f"""[Mod]
Id={args.mod_id}
Type=map
NameRu={args.mod_id} (Карта)
NameEn={args.mod_id} (Map)
Author=Community
Version=1.0

[Map]
BasePkg=MP_Tempest_BASE_m
Mesh=arena.obj
ArenaOffset=16000 31800 2600
ScaleUU=200.0
GravityZ=-2940
KillZ=-1800

[Spawn.0]
Pos=0 0 200

[Collider.0]
Min=-1200 -1200 -40
Max=1200 1200 0
"""
    elif args.type == "mode":
        content = f"""[Mod]
Id={args.mod_id}
Type=mode
NameRu={args.mod_id} (Режим)
NameEn={args.mod_id} (Mode)
Author=Community
Version=1.0

[Mode]
Tag={args.mod_id[:8].upper()}

[Rules]
GravityScale=0.5
SpeedMul=1.25
JumpMul=1.35
DamageMul=2.0
HudBannerRu=КАСТОМНЫЙ РЕЖИМ
HudBannerEn=CUSTOM MODE
"""
    else:
        content = f"""[Mod]
Id={args.mod_id}
Type=character
NameRu={args.mod_id} (Персонаж)
NameEn={args.mod_id} (Character)
Author=Community
Version=1.0

[Character]
Scale=1.0

[Attach.0]
Mesh=attach.obj
Bone=C_Head_XB
Offset=0 0 18
Scale=1.0
"""
    with open(ini_path, "w", encoding="utf-8") as f:
        f.write(content)
    print(f"OK: scaffolded {args.type} mod in {out_dir}")

def cmd_import_obj(args):
    out_dir = os.path.join(args.out, args.id)
    os.makedirs(out_dir, exist_ok=True)
    verts, tris = [], 0
    min_b = [1e9, 1e9, 1e9]
    max_b = [-1e9, -1e9, -1e9]
    out_lines = [f"# Imported by tfoc_sdk.py from {os.path.basename(args.input)}\n"]
    with open(args.input, "r", encoding="utf-8", errors="ignore") as f:
        for line in f:
            if line.startswith("v "):
                parts = line.split()
                x, y, z = float(parts[1]), -float(parts[2]), float(parts[3])
                verts.append((x, y, z))
                for i, val in enumerate((x * args.scale, y * args.scale, z * args.scale)):
                    min_b[i] = min(min_b[i], val)
                    max_b[i] = max(max_b[i], val)
                out_lines.append(f"v {x:.4f} {y:.4f} {z:.4f}\n")
            elif line.startswith("vn "):
                parts = line.split()
                if len(parts) >= 4:
                    nx, ny, nz = float(parts[1]), -float(parts[2]), float(parts[3])
                    out_lines.append(f"vn {nx:.4f} {ny:.4f} {nz:.4f}\n")
                else:
                    out_lines.append(line)
            elif line.startswith("vt "):
                out_lines.append(line)
            elif line.startswith("f "):
                toks = line.split()[1:]
                if len(toks) >= 3:
                    for i in range(1, len(toks) - 1):
                        out_lines.append(f"f {toks[0]} {toks[i+1]} {toks[i]}\n")
                        tris += 1
    mesh_name = "arena.obj" if args.type == "map" else "attach.obj"
    obj_out = os.path.join(out_dir, mesh_name)
    with open(obj_out, "w", encoding="utf-8") as f:
        f.writelines(out_lines)
    ini_path = os.path.join(out_dir, "mod.ini")
    if args.type == "map":
        ini = f"""[Mod]
Id={args.id}
Type=map
NameRu={args.id}
NameEn={args.id}
Author=Community
Version=1.0

[Map]
BasePkg={args.base}
Mesh={mesh_name}
ArenaOffset=16000 31800 2600
ScaleUU={args.scale:.1f}
GravityZ=-2940
KillZ=-1800

[Spawn.0]
Pos=0 0 {max_b[2] + 160:.1f}

[Collider.0]
Min={min_b[0]:.1f} {min_b[1]:.1f} {min_b[2]:.1f}
Max={max_b[0]:.1f} {max_b[1]:.1f} {max_b[2]:.1f}
"""
    else:
        ini = f"""[Mod]
Id={args.id}
Type=character
NameRu={args.id}
NameEn={args.id}
Author=Community
Version=1.0

[Character]
Scale=1.0

[Attach.0]
Mesh={mesh_name}
Bone=C_Head_XB
Offset=0 0 0
Scale={args.scale:.1f}
"""
    with open(ini_path, "w", encoding="utf-8") as f:
        f.write(ini)
    h = fnv1a_file(obj_out, fnv1a_file(ini_path))
    print(f"OK: imported {len(verts)} verts, {tris} tris -> {out_dir} (hash={h:08X})")

def cmd_validate(args):
    ini_path = os.path.join(args.mod_dir, "mod.ini")
    if not os.path.isfile(ini_path):
        print(f"ERROR: missing {ini_path}")
        return 1
    cp = configparser.ConfigParser()
    cp.read(ini_path, encoding="utf-8")
    errors = []
    if "Mod" not in cp or not cp["Mod"].get("Id"):
        errors.append("Missing [Mod] Id")
    mtype = cp["Mod"].get("Type", "")
    if mtype not in ("map", "mode", "character", "pack"):
        errors.append(f"Invalid [Mod] Type: {mtype}")
    h = fnv1a_file(ini_path)
    if mtype == "map":
        mesh = cp.get("Map", "Mesh", fallback="")
        if not mesh or not os.path.isfile(os.path.join(args.mod_dir, mesh)):
            errors.append(f"Missing map mesh: {mesh}")
        else:
            h = fnv1a_file(os.path.join(args.mod_dir, mesh), h)
        tex = cp.get("Map", "Texture", fallback="")
        if tex and not os.path.isfile(os.path.join(args.mod_dir, tex)):
            print(f"WARN: missing map texture: {tex}")
        if "Spawn.0" not in cp:
            errors.append("Map mod requires at least [Spawn.0]")
    if mtype == "character":
        # Match sdk_mods.cpp:266 exactly: hash all Attach.0 .. Attach.31 meshes in order
        for i in range(32):
            sec = f"Attach.{i}"
            if sec not in cp:
                continue
            mesh = cp.get(sec, "Mesh", fallback="")
            if not mesh or not os.path.isfile(os.path.join(args.mod_dir, mesh)):
                errors.append(f"Missing attach mesh [{sec}]: {mesh}")
            else:
                h = fnv1a_file(os.path.join(args.mod_dir, mesh), h)
            tex = cp.get(sec, "Texture", fallback="")
            if tex and not os.path.isfile(os.path.join(args.mod_dir, tex)):
                print(f"WARN: missing attach texture [{sec}]: {tex}")
    if errors:
        for e in errors:
            print("ERROR:", e)
        return 1
    print(f"VALID OK: id={cp['Mod']['Id']} type={mtype} v{cp['Mod'].get('Version','1.0')} hash={h:08X}")
    return 0

def cmd_pack(args):
    if cmd_validate(args) != 0:
        return 1
    cp = configparser.ConfigParser()
    cp.read(os.path.join(args.mod_dir, "mod.ini"), encoding="utf-8")
    mod_id = cp["Mod"]["Id"]
    out_zip = args.out or f"{mod_id}.tfocmod"
    with zipfile.ZipFile(out_zip, "w", zipfile.ZIP_DEFLATED) as zf:
        for root, _, files in os.walk(args.mod_dir):
            for fn in files:
                full = os.path.join(root, fn)
                rel = os.path.join(mod_id, os.path.relpath(full, args.mod_dir))
                zf.write(full, rel)
    print(f"PACKED OK: {out_zip}")
    return 0

def cmd_install(args):
    os.makedirs(args.mods_dir, exist_ok=True)
    mods_root = os.path.abspath(args.mods_dir)
    with zipfile.ZipFile(args.archive, "r") as zf:
        names = zf.namelist()
        if not any(n.replace("\\", "/").lower().endswith("/mod.ini") or n.lower() == "mod.ini" for n in names):
            print(f"ERROR: {args.archive} does not contain mod.ini")
            return 1
        for member in names:
            target = os.path.abspath(os.path.join(mods_root, member))
            if not target.startswith(mods_root + os.sep) and target != mods_root:
                print(f"ERROR: unsafe path in archive: {member}")
                return 1
        zf.extractall(mods_root)
    print(f"INSTALLED OK: {args.archive} -> {args.mods_dir}")
    return 0

def cmd_list_chassis(_args):
    print("Playable TFOC Cooked Chassis:")
    for name, donor, pkg in PLAYABLE_CHASSIS:
        print(f"  - {name:26s} donor={donor:30s} mesh={pkg}")
    return 0

def main():
    ap = argparse.ArgumentParser(description="TFOC-VR Multiplayer Modding SDK CLI")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_init = sub.add_parser("init")
    p_init.add_argument("type", choices=["map", "mode", "character"])
    p_init.add_argument("mod_id")
    p_init.add_argument("--out", default=".")

    p_imp = sub.add_parser("import-obj")
    p_imp.add_argument("input")
    p_imp.add_argument("--id", required=True)
    p_imp.add_argument("--type", choices=["map", "character"], default="map")
    p_imp.add_argument("--scale", type=float, default=200.0)
    p_imp.add_argument("--base", default="MP_Tempest_BASE_m")
    p_imp.add_argument("--out", default=".")

    p_val = sub.add_parser("validate")
    p_val.add_argument("mod_dir")

    p_pack = sub.add_parser("pack")
    p_pack.add_argument("mod_dir")
    p_pack.add_argument("--out", default="")

    p_inst = sub.add_parser("install")
    p_inst.add_argument("archive")
    p_inst.add_argument("--mods-dir", default=r"BinariesVR\Mods")

    sub.add_parser("list-chassis")

    args = ap.parse_args()
    fn = {
        "init": cmd_init,
        "import-obj": cmd_import_obj,
        "validate": cmd_validate,
        "pack": cmd_pack,
        "install": cmd_install,
        "list-chassis": cmd_list_chassis,
    }[args.cmd]
    sys.exit(fn(args) or 0)

if __name__ == "__main__":
    main()
