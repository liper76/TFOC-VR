# TFOC-VR

A PC VR + Crossplay Multiplayer mod for **Transformers: Fall of Cybertron** (Steam, 2012), originally ported from [TWFC-VR](https://github.com/liper76/TWFC-VR) and expanded with full-body physics, Giant VR mechanics, 360° VR Menu Rooms, Steam Spacewar/LAN multiplayer, Remote VR IK, and **Boss Mode 1v4**.

[Русская версия (Russian)](README.ru.md)

## Status

Verified across Meta Quest 3 headset sessions and automated off-screen OpenXR (`MockXR`) test suites across Campaign, Grimlock/T-Rex, Bruticus, Vehicles/Flyers, Escalation, and Multiplayer Boss Mode. Full end-to-end VR campaign playthrough is still in progress.

---

## Installation (Two Separate Installers)

Neither installer touches your original `Binaries\TFOC.exe` or vanilla game files — your stock flatscreen Steam installation stays intact.

### 1. VR Edition (for VR Players) — `TFOC-VR-Setup.exe`
- Installs into `BinariesVR\` next to `Binaries\`.
- Includes full stereo 6-DoF VR, IK, 360° VR Menu Rooms (`ark_hangar`, `ark_bridge`, `cybertron_deck`), **Multiplayer**, and **Boss Mode 1v4**.
- Writes `Launch VR.bat` / `Запуск VR.bat`, guides, `VR controls.png` / `VR управление.png`, and a Desktop shortcut (**Transformers FOC VR**).
- **Requirements:** Steam (logged in, running), an OpenXR runtime (`SteamVR`, `Virtual Desktop`, `Meta Quest Link`, etc.), and Steam copy of TFOC (`Binaries\TFOC.exe`).

### 2. Multiplayer Companion (for Non-VR PC Players) — `TFOC-VR-Multiplayer-Setup.exe`
- Installs into an isolated `BinariesMP\` folder next to `Binaries\` (leaves both `Binaries\` and `BinariesVR\` untouched).
- **No VR headset or OpenXR required.** Runs natively at your monitor resolution with normal mouse, keyboard, and Alt+Tab behavior (`Enabled=0`, `AlwaysFocused=0`, launched with `-flat`).
- Enables flatscreen PC friends to:
  - Open the **F9 Server Browser / Host Overlay** (Steam Spacewar `480` lobbies, LAN, Direct IP, Steam friend invites).
  - Host or join **Boss Mode 1v4 (VR Bruticus vs. 4 Hunters)**, Escalation, and PvP without editing `Coalesced.ini`.
  - See VR players' live head, arm, hand, finger, and weapon movements in third person (**Remote VR IK**).
- Writes `Launch Multiplayer.bat` / `Запуск Мультиплеера.bat`, instructions, and a Desktop shortcut (**Transformers FOC Multiplayer**).

> **Note:** Both builds include `tfocvr_steam_bridge.exe` inside `steam_bridge\` and copy your local `Steam_api.dll` automatically during installation so Steam Spacewar (`AppID 480`) matchmaking works out of the box.

---

## Features

- **Stereo Rendering & VR UI**
  - `StereoPerFrame` + `SingleThreadRender` per-eye frame lock, `RightViewState` motion-clean eye buffers, zero close-DOF/motion-blur smear.
  - **360° VR Menu Rooms** (Ark Hangar / Ark Bridge / Cybertron Deck cubemap domes + 6-DoF Cybertronian podium) with curved 16:9 menu screens and right-hand laser clicking.
  - Split HUD layers (head-tracked panel, world markers, weapon-aligned reticle/scope, readable subtitles) plus live Quest/Index/Oculus button glyphs & Russian/English prompt rewriting.
- **6-DoF Body IK & Boneworks Locomotion**
  - `ArmFit` + one-click **T-Pose auto-calibration**, finger tracking on free hands, `CrouchLegs` real crouch + right-stick smooth crouch, wall/ledge physical climbing (`physClimb`), Alyx-style hand wall collisions, and tightened wall approach cylinder (`TightWallApproach`).
- **Weapons & Physical Interactions**
  - Rigid weapon anchoring (immune to gun recoil/ADS animation jitter), 2-handed virtual gunstock (`Gunstock`), `PhysicalAim` (raise two-handed weapon to eyes to auto-zoom), **Holo Weapon Glove** & classic **Weapon Wheel**, physical sniper `Scope` lens, belt T.E.C.H. grenade pockets, hip Orbital Designator, mounted turrets, interactive levers, fuses, and hand-placed det-packs.
- **Giants & Vehicles**
  - **Grimlock:** Energon sword slash, high-speed thrust **impale** (stick enemies on the blade & club other enemies with them), dual-hand enemy/canister grab & throw, execution finisher on `B`, 1P T-Rex view (`TRexFirstPerson`).
  - **Bruticus:** Wrist-aligned flamethrower, Vortex rotor shield guard (raise arm or hold `LT`), 2-step holographic **Ground-Slam**, heavy stomp-kick, dual-hand enemy/debris rip & throw.
  - **Vehicles & Flyers:** First-person cockpit seats + chase option, `ImmersiveVehicle` pitch/roll camera tilt (cars/planes/T-Rex/Vortex), boost steering assist.
- **Multiplayer & Boss Mode 1v4**
  - Runtime `IpDrv.TcpNetDriver` switch (`NetUseTcpDriver=1`), Steam Spacewar `480` lobby browser + P2P UDP tunnel, LAN broadcast + Direct IP, **Remote VR IK** synced to both VR and flatscreen PC clients, and custom **Boss Mode 1v4** (VR Bruticus vs. 4 Hunters with HUD strip, jump-pads, and configurable match timer/HP/shield).

---

## Controls & Bindings

![Transformers: Fall of Cybertron VR Controls](_vrmod/docs/controls_en.png)

### Primary Controller Mapping

| Control | Standard Gameplay | Giants / Vehicles / Special | Menus / UI |
|---|---|---|---|
| **Left Stick** | Move (head or controller dir) | Vehicles: drive / steer | Navigate UI |
| **Left Stick Click (`L3`)** | Transform (Robot ↔ Vehicle / T-Rex) | Bruticus: Heavy Stomp-Kick | Recenter 3D Menu Screen |
| **Right Stick** | Snap or Smooth Turn · Up/Down: Smooth Crouch | Vehicles: Up/Down swaps weapon (`StickCrouch=0` on foot swaps weapon too) | Scroll Scaleform lists |
| **Right Stick Click (`R3`)** | Dash (`Left Shoulder` tap along head) | Grimlock / Bruticus: Heavy Stomp-Kick · Cutscene QTE: Melee | — |
| **Right Trigger (`RT`)** | Fire weapon (aims along right controller) | Confirm Bruticus Ground-Slam · Grimlock: Stomp-Kick | Laser Click UI |
| **Left Trigger (`LT`)** | Fine Aim (ADS) | Vehicles: Boost · Bruticus / Grimlock: Block / Shield · Arm T.E.C.H. / Call Strike | — |
| **`A`** | Jump / Jet Hover | Confirm / Call Orbital Strike (with Designator held) | Confirm (`A`) |
| **`B` (Tap)** | Main Ability (`RB`) | Grimlock: Execution Finisher · Bruticus: 2-step Holographic Ground-Slam · Vehicles/Duel: `RB` | Back (`B`) |
| **`B` (Hold `0.35s`)** | Open Holo Weapon Glove / Weapon Wheel (right hand) | Grimlock robot: Weapon Wheel (`Y` held on Sword) · Hold in cutscenes: Skip | — |
| **`X`** | Use / Reload / Interact | Dismount Turret | UI action (`X`) |
| **`Y`** | Game `B` (Interact / Descend) · Hold: Left Wheel (optional) or Skip Cutscene | Bruticus: Cancel Holographic Ground-Slam · Final Duel: QTE Finisher | Swap / Alt (`Y`) |
| **Left Grip** | Foregrip (2-hand hold) · Wall Climb · Belt T.E.C.H. pockets · Hip Designator · Pull/Use | Giants: Physical Grab & Throw (enemies / canisters / debris) · Levers / Fuses / Det-packs | `LB` (when menu captures pad) |
| **Right Grip** | Empty hand: Physical Grab/Throw, Pull, Turret, Use (`X`) | Grimlock Sword / T-Rex / Final Duel: Melee (`B`) · Bruticus: Raise right arm for Rotor Shield | `RB` (when menu captures pad) |
| **`Menu`** | Tap: Pause · Hold `0.6s`: Back / Objective Focus | Pause / Resume | Close VR Settings / Back |

### Shortcuts, Gestures & PC Flatscreen Keys

| Combo / Key | Action |
|---|---|
| **`Menu + A`** | Open / close in-headset **VR Settings & Online Multiplayer** menu |
| **`Menu + B`** | Toggle **Gun Grip Calibration** (or **Vehicle / T-Rex Seat Calibration** when transformed) |
| **`Menu + Left Stick ← / →`** | Quick trigger Offensive / Defensive T.E.C.H. without reaching for belt pockets |
| **`Menu + R3`** | Backup / QTE Melee |
| **Physical Punch / Sword Swing** | Swing left (or empty right) hand forward for Boneworks contact melee; thrust/slash with Grimlock's sword to impale |
| **Two-Hand Gun Raise** | Raise a two-handed weapon to eye level for automatic **Physical ADS** (`PhysicalAim=1`) |
| **Chest-Spread Gesture** | Squeeze and spread both grips outward to transform |
| **`F9`** *(PC monitor / Flatscreen Companion)* | Open / close the **Server Browser, Host & Boss Mode 1v4** overlay (`Esc` also closes) |

---

## Settings & Logs

- All runtime options can be edited live inside the headset via **`Menu + A`** or manually in `BinariesVR\tfocvr.ini` (or `BinariesMP\tfocvr.ini` for non-VR multiplayer).
- Launch flags supported on `TFOC.exe`: `-flat` or `-novr` (or `TFOCVR_FLAT=1`) forces flatscreen companion mode cleanly.
- If anything misbehaves, check or attach `BinariesVR\tfocvr.log` (or `BinariesVR\tfocvr_headset.log` for the previous headset run, `BinariesMP\tfocvr.log` for flatscreen MP).

## Repository Layout

| Path | Description |
|---|---|
| `_vrmod\src\` | Mod C++ sources (`xinput1_3.dll` + `tfocvr_steam_bridge.exe`, MSVC x86) |
| `_vrmod\build.bat` | Compiles DLL & Steam bridge and deploys to `BinariesVR\` |
| `_vrmod\installer\` | Builds both `TFOC-VR-Setup.exe` & `TFOC-VR-Multiplayer-Setup.exe` into `_vrmod\dist\` |
| `_vrmod\docs\` | Controller render & generated `controls_en.png` / `controls_ru.png` diagrams |
| `_vrmod\tools\` | MockXR test scripts, off-screen runner, memory inspection utilities |
| `BinariesVR\dgVoodoo.conf` | Pre-tuned dgVoodoo configuration used by VR mode |

## Building from Source

1. Requires Visual Studio 2022 Build Tools (x86 MSVC), Windows SDK, and `.NET Framework 4` (`csc.exe`, ships with Windows), plus OpenXR SDK & MinHook headers (`TOOLS` env var in `_vrmod\build.bat`).
2. Build binaries:
   ```bat
   _vrmod\build.bat
   ```
3. Build both installers (`_vrmod\dist\TFOC-VR-Setup.exe` & `_vrmod\dist\TFOC-VR-Multiplayer-Setup.exe`):
   ```bat
   _vrmod\installer\build_installer.bat
   ```

## Credits

- **dgVoodoo 2** by Dege
- **MinHook** by Tsuda Kageyu
- **OpenXR SDK** by The Khronos Group
- Based on [TWFC-VR](https://github.com/liper76/TWFC-VR). *Transformers: Fall of Cybertron* is © Hasbro / Activision; this repository contains **zero game assets or copyrighted binaries**.
