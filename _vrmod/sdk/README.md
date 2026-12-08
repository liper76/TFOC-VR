# TFOC-VR Multiplayer Modding SDK

Official modding SDK for **Transformers: Fall of Cybertron VR Multiplayer** (VR & Flatscreen `-flat`).
Build custom **3D Maps from Blender**, **Custom Game Modes**, and **3D Character Bone Attachments** with automatic multiplayer sync (`TVRS`), FNV-1a content hashing, and Server Browser `[MOD:<id>]` badges.

## Quick Start
1. **Blender Add-on (3.0 – 4.x)**: Install `blender/tfoc_vr_blender_addon.py` (`Edit -> Preferences -> Add-ons`), press `N` -> `TFOC-VR SDK`, click `Setup TFOC Scale & References` (`1m = 200 UU`), place `SPAWN_*` / `BOSS_*` / `JUMPPAD_*` / `PICKUP_HEALTH_*` / `PICKUP_AMMO_*` / `COLLIDER_*` markers, assign PNG/BMP textures with UVs, and click `Export TFOC-VR Mod`.
2. **CLI Toolkit** (Python 3 stdlib, zero pip installs):
   - `tfoc-sdk.bat init <map|mode|character> <mod_id> [--out DIR]`
   - `tfoc-sdk.bat import-obj <file.obj> --id <mod_id> --type <map|character> [--scale 200]`
   - `tfoc-sdk.bat validate <mod_dir>` (validates manifest, meshes, textures, and prints exact FNV-1a hash matching runtime)
   - `tfoc-sdk.bat pack <mod_dir>` -> produces `<mod_id>.tfocmod`
   - `tfoc-sdk.bat install <file.tfocmod>` -> safely extracts to `BinariesVR\Mods\`
   - `tfoc-sdk.bat list-chassis` -> lists 17 playable TFOC cooked chassis
3. **Examples**: `examples/cybertron_sky_arena`, `examples/lowgrav_instagib`, and `examples/cyber_crown_titan`.
4. **In-Game Debug Commands** (`BinariesVR\tfocvr_cmd.txt`): `sdk status`, `sdk list`, `sdk refresh`, `sdk load <id>`, `sdk tp`, `sdk unload`.
5. **Full Russian Guide**: See [GUIDE_RU.md](GUIDE_RU.md).
