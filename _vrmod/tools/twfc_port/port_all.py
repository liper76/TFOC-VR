"""
Batch-port all 19 TWFC Multiplayer (13) and Escalation (6) maps (Base PC + DLC1 + DLC2)
into native TFOC Ver 846/181 _BASE_m.xxx + _ART_m.xxx packages in TransGame/CookedPC/.
"""
import os
import sys
import glob

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from upk_io import UPKPackage
from build_map import build_mp_map, build_esc_map

TWFC_ROOT = r'C:\Games\Transformers - War for Cybertron'
DIR_BASE = os.path.join(TWFC_ROOT, 'TransGame', 'CookedPC')
DIR_DLC1 = os.path.join(TWFC_ROOT, 'DLC', 'Definitive DLC', 'DLCMaps')
DIR_DLC2 = os.path.join(TWFC_ROOT, 'DLC', 'Definitive DLC', 'DLCMaps2')

MP_MAPS = [
    # Base PC (8)
    (DIR_BASE, 'MP_IAC_Berth',     'MP_TWFC_Berth',     []),
    (DIR_BASE, 'MP_IAC_Rust',      'MP_TWFC_Rust',      []),
    (DIR_BASE, 'MP_IAC_Seed',      'MP_TWFC_Seed',      ['MP_IAC_Global_Art_m.xxx']),
    (DIR_BASE, 'MP_IAC_Streets',   'MP_TWFC_Streets',   []),
    (DIR_BASE, 'MP_KON_Molten',    'MP_TWFC_Molten',    []),
    (DIR_BASE, 'MP_ORB_Debris',    'MP_TWFC_Debris',    ['MP_ORB_Art_m.xxx']),
    (DIR_BASE, 'MP_UND_Complex',   'MP_TWFC_Complex',   []),
    (DIR_BASE, 'MP_UND_Gorge',     'MP_TWFC_Gorge',     []),
    # DLC 1 (2)
    (DIR_DLC1, 'MP_KON_Fortress',  'MP_TWFC_Fortress',  []),
    (DIR_DLC1, 'MP_ORB_Havoc',     'MP_TWFC_Havoc',     []),
    # DLC 2 (3)
    (DIR_DLC2, 'MP_IAC_Horizon',   'MP_TWFC_Horizon',   []),
    (DIR_DLC2, 'MP_IAC_Metropolis','MP_TWFC_Metropolis',[]),
    (DIR_DLC2, 'MP_KON_Sector',    'MP_TWFC_Sector',    []),
]

ESC_MAPS = [
    # Base PC (2)
    (DIR_BASE, 'MP_ESC_BrokenHope',   'ESC_TWFC_BrokenHope',   []),
    (DIR_BASE, 'MP_ESC_Remnant',      'ESC_TWFC_Remnant',      []),
    # DLC 1 (2)
    (DIR_DLC1, 'MP_ESC_District',     'ESC_TWFC_District',     []),
    (DIR_DLC1, 'MP_ESC_Tranquillity', 'ESC_TWFC_Tranquillity', ['MP_ESC_Tranquillity_Art2_m.xxx']),
    # DLC 2 (2)
    (DIR_DLC2, 'MP_ESC_Pulse',        'ESC_TWFC_Pulse',        ['MP_ESC_Pulse_Left_Art_m.xxx', 'MP_ESC_Pulse_Right_Art_m.xxx']),
    (DIR_DLC2, 'MP_ESC_Static',       'ESC_TWFC_Static',       []),
]


def find_art_files(src_dir: str, src_prefix: str, extra_names):
    arts = []
    # Match case-insensitively: <src_prefix>_ART_m.xxx or <src_prefix>_Art_m.xxx
    for p in glob.glob(os.path.join(src_dir, '*.xxx')):
        bn = os.path.basename(p).lower()
        if bn == f'{src_prefix.lower()}_art_m.xxx':
            arts.append(p)
    for ex in extra_names:
        for p in glob.glob(os.path.join(src_dir, '*.xxx')):
            if os.path.basename(p).lower() == ex.lower() and p not in arts:
                arts.append(p)
    return arts


def detect_autobot_players(base_path: str) -> bool:
    pkg = UPKPackage.load(base_path, load_export_data=False)
    for nm, _ in pkg.names:
        if 'EscalationAutobot' in nm:
            return True
        if 'EscalationDecepticon' in nm:
            return False
    return True


def main():
    ok = 0
    fail = 0
    for src_dir, src_prefix, out_prefix, extras in MP_MAPS:
        base_path = os.path.join(src_dir, f'{src_prefix}_BASE_m.xxx')
        art_paths = find_art_files(src_dir, src_prefix, extras)
        if not os.path.exists(base_path) or not art_paths:
            print(f'ERROR: missing files for {src_prefix}: base={os.path.exists(base_path)}, arts={art_paths}')
            fail += 1
            continue
        try:
            build_mp_map(base_path, art_paths, out_prefix)
            ok += 1
        except Exception as ex:
            print(f'FAIL {out_prefix}: {ex}')
            fail += 1

    for src_dir, src_prefix, out_prefix, extras in ESC_MAPS:
        base_path = os.path.join(src_dir, f'{src_prefix}_BASE_m.xxx')
        art_paths = find_art_files(src_dir, src_prefix, extras)
        if not os.path.exists(base_path) or not art_paths:
            print(f'ERROR: missing files for {src_prefix}: base={os.path.exists(base_path)}, arts={art_paths}')
            fail += 1
            continue
        try:
            ab = detect_autobot_players(base_path)
            build_esc_map(base_path, art_paths, out_prefix, autobot_players=ab)
            ok += 1
        except Exception as ex:
            print(f'FAIL {out_prefix}: {ex}')
            fail += 1

    print(f'=== PORT ALL DONE: ok={ok}, fail={fail} ===')
    sys.exit(0 if fail == 0 else 1)


if __name__ == '__main__':
    main()
