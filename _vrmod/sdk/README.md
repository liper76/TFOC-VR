# TFOC-VR Multiplayer Modding SDK

Official modding SDK for **Transformers: Fall of Cybertron VR Multiplayer** (VR & Flatscreen `-flat`).
Build custom **3D Maps from Blender**, **Custom Game Modes**, and **3D Character Attachments** with automatic multiplayer sync (`TVRS`) and Server Browser `[MOD]` badges.

## Quick Start
1. **Blender Add-on**: Install `blender/tfoc_vr_blender_addon.py` in Blender 3.x/4.x (`Edit -> Preferences -> Add-ons`), press `N` -> `TFOC-VR SDK`, click `Setup TFOC Scale & References` (`1m = 200 UU`), place `SPAWN_*` / `JUMPPAD_*` / `COLLIDER_*` markers, and click `Export TFOC-VR Mod`.
2. **CLI Toolkit** (Python 3 stdlib, zero pip installs):
   - `tfoc-sdk.bat init <map|mode|character> <mod_id>`
   - `tfoc-sdk.bat import-obj <file.obj> --id <mod_id> --type <map|character>`
   - `tfoc-sdk.bat validate <mod_dir>`
   - `tfoc-sdk.bat pack <mod_dir>` -> produces `<mod_id>.tfocmod`
   - `tfoc-sdk.bat install <file.tfocmod>` -> extracts to `BinariesVR\Mods\`
   - `tfoc-sdk.bat list-chassis`
3. **Examples**: See `examples/cybertron_sky_arena`, `examples/lowgrav_instagib`, and `examples/cyber_crown_titan`.
4. **Full Russian Guide**: See [GUIDE_RU.md](GUIDE_RU.md).
