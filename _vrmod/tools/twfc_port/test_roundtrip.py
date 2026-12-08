"""
Step 1 Round-Trip Proof:
Loads TFOC MP_Launch_BASE_m.xxx + MP_Launch_ART_m.xxx, renames internal streaming
reference MP_Launch_ART_m -> MP_TWFC_TestRT_ART_m, saves both via UPKPackage.save_tfoc()
into TransGame/CookedPC/MP_TWFC_TestRT_*.xxx for MockXR verification.
"""
import os
import sys
from upk_io import UPKPackage

COOKED = r'c:\Program Files (x86)\Steam\steamapps\common\Transformers Fall of Cybertron\TransGame\CookedPC'

def main():
    print('Loading MP_Launch_BASE_m.xxx ...')
    base = UPKPackage.load(os.path.join(COOKED, 'MP_Launch_BASE_m.xxx'))
    # Rename streaming sublevel reference MP_Launch_ART_m -> MP_TWFC_TestRT_ART_m
    renamed = 0
    for i, (n, fl) in enumerate(base.names):
        if n.lower() == 'mp_launch_art_m':
            base.names[i] = ('MP_TWFC_TestRT_ART_m', fl)
            renamed += 1
    print(f'  Renamed {renamed} streaming ref(s) in NameTable')
    out_base = os.path.join(COOKED, 'MP_TWFC_TestRT_BASE_m.xxx')
    base.save_tfoc(out_base, compress=False)
    print(f'  Wrote {out_base} ({os.path.getsize(out_base) // 1024} KB)')

    print('Loading MP_Launch_ART_m.xxx ...')
    art = UPKPackage.load(os.path.join(COOKED, 'MP_Launch_ART_m.xxx'))
    out_art = os.path.join(COOKED, 'MP_TWFC_TestRT_ART_m.xxx')
    art.save_tfoc(out_art, compress=False)
    print(f'  Wrote {out_art} ({os.path.getsize(out_art) // 1024} KB)')

if __name__ == '__main__':
    main()
