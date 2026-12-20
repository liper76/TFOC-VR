# TFOC-VR

[![Latest Release](https://img.shields.io/github/v/release/liper76/TFOC-VR?style=flat-square&color=blue)](https://github.com/liper76/TFOC-VR/releases/latest)
[![Platform](https://img.shields.io/badge/platform-Windows%20PC%20%7C%20OpenXR-0078D6?style=flat-square)](https://github.com/liper76/TFOC-VR/releases/latest)
[![Game](https://img.shields.io/badge/game-Transformers%3A%20Fall%20of%20Cybertron-E65100?style=flat-square)](https://github.com/liper76/TFOC-VR)

A full **6-DoF PC VR + Crossplay Multiplayer** mod for **Transformers: Fall of Cybertron** (Steam, 2012), originally ported from [TWFC-VR](https://github.com/liper76/TWFC-VR) and expanded with Boneworks-style full-body physics, Giant VR combat, live 3D VR Menu Hangar & Character Creator, Forearm T.E.C.H. Wrist HUD, Steam Spacewar / LAN multiplayer, 3D proximity voice chat, Remote VR IK, and **Boss Mode 1v4**.

**[Download Latest Release (v0.4.0)](https://github.com/liper76/TFOC-VR/releases/latest)** · **[Русская версия (Russian)](README.ru.md)**

## Status

The **entire campaign (Chapter I through L09 Credits)** has been played and refined on **Meta Quest 3** (Virtual Desktop / OpenXR) alongside automated off-screen **MockXR** test suites across Grimlock / T-Rex, Bruticus, Vehicles / Flyers, Escalation, Multiplayer, and Boss Mode 1v4.

---

## Installation (Two Separate Installers)

Neither installer modifies your original `Binaries\TFOC.exe` — your stock flatscreen Steam installation stays completely untouched.

### 1. Full VR Edition — `TFOC-VR-Setup.exe`
- Installs into `BinariesVR\` next to `Binaries\`.
- Includes full stereo 6-DoF VR, IK, live 3D Menu Hangar & VR Character Creator, 360° VR Menu Rooms (`ark_hangar`, `ark_bridge`, `cybertron_deck`), isolated OpenXR startup probe (`tfocvr_xrprobe.exe`), **Multiplayer + Voice/Text Chat**, and **Boss Mode 1v4**.
- Optional **All-DLC Unlocker** (preserves MP XP progression and backs up original `Coalesced.ini` / `Coalesced.int`).
- Writes `Launch VR.bat` / `Запуск VR.bat`, guides, `VR controls.png` / `VR управление.png`, and a Desktop shortcut (**Transformers FOC VR**).
- **Requirements:** Steam (logged in, running), an OpenXR runtime (`SteamVR`, `Virtual Desktop`, `Meta Quest Link`, etc.), and a Steam copy of TFOC (`Binaries\TFOC.exe`).

### 2. Multiplayer Companion (Non-VR PC Players) — `TFOC-VR-Multiplayer-Setup.exe`
- Installs into an isolated `BinariesMP\` folder next to `Binaries\` (leaves both `Binaries\` and `BinariesVR\` untouched).
- **No VR headset or OpenXR required.** Runs natively at your monitor resolution with standard mouse, keyboard, and Alt+Tab behavior (`Enabled=0`, `AlwaysFocused=0`, `-flat`).
- Lets flatscreen PC friends:
  - Open the **F9 Server Browser / Host Overlay** (Steam Spacewar `480` lobbies, LAN, Direct IP, Steam friend invites).
  - Host or join **Boss Mode 1v4 (VR Bruticus vs. 4 Hunters)**, Escalation, and PvP (including **19 ported WFC maps**).
  - Use **3D proximity voice chat** and **All/Team text chat (`T`/`Y`)** with custom nicknames.
  - See VR players' live head, arm, hand, finger, and weapon movements in third person (**Remote VR IK**).
- Writes `Launch Multiplayer.bat` / `Запуск Мультиплеера.bat`, instructions, and a Desktop shortcut (**Transformers FOC Multiplayer**).

> **Note:** Both installers bundle `tfocvr_steam_bridge.exe` inside `steam_bridge\` and copy your local `Steam_api.dll` automatically so Steam Spacewar (`AppID 480`) matchmaking works out of the box.

---

## Features

- **Full VR Campaign & Cutscene Adaptation**
  - Seamless 1P cutscenes with smooth Titanfall 2 VR-style head tracking, instant VR IK handoff on exit, zero stray dash/somersault inputs, and automatic suppression of redundant PC control-confirm popups.
  - **Physical interactions:** grip-only campaign levers (no accidental `X` trigger), hand-held fuses, det-packs, mounted/Metroplex/ship turrets (unified reticle + power HUD, right-stick banking on ship turrets, locked cutscene turrets protected from accidental exit), and **Jazz's haptic/SFX grappling hook** (zero weapon-aim hijack).
- **6-DoF Body IK, Forearm T.E.C.H. & Physics**
  - `ArmFit` + one-click **T-Pose auto-calibration**, default proportional slim arms (`ArmWidth=0.75`), finger tracking on free hands, real crouch (`CrouchLegs`) + right-stick smooth crouch, wall/ledge climbing (including mid-jump), and Alyx-style hand wall collisions.
  - **Forearm T.E.C.H. Wrist HUD:** auto-fitted to each character's forearm surface using authentic in-game gadget `Texture2D` icons and translucent holo-glass tooltips.
  - **Per-poly 3D surface grabbing:** grab crates, debris, ammo, medkits, weapons, and fuses right at their real mesh surface (with held-item rotation tracking and remote force-pull).
  - Live body/IK preview inside Pause and Teletraan-1 menus.
- **Weapons, Comfort & VR Juice**
  - Rigid weapon anchoring (zero recoil jitter), barrel-synced muzzle flashes & weapon upgrade attachments, dynamic-barrel animation preservation (A-4 Pulsar Cannon), two-handed virtual gunstock (`Gunstock`), `PhysicalAim` auto-zoom, physical sniper `Scope` lens, **Holo Weapon Glove** & filled `ItemThumb*` wheel icons, and zero-flash Empty Hand mode.
  - Dynamic `NearClip` skybox precision (eliminates distant haze/skybox Z-shimmering), **experimental `TransformMode=3` (`1P Cockpit`)** alongside modes `0/1/2`, high-fall bass landing thud, frequency-sculpted damage haptics, reload bolt-lock click, and **L09 sword clash hit-stop + SFX**.
- **Giants & Vehicles**
  - **Grimlock:** Energon sword slashing, high-speed thrust **impale** (skewer enemies on the blade & club others), dual-hand enemy/canister grab & throw, execution finisher on `B`, 1P T-Rex view (`TRexFirstPerson`).
  - **Bruticus:** wrist-aligned flamethrower, full-scale **Vortex rotor shield** (`LT` only), 2-step holographic **Ground-Slam**, heavy stomp-kick, hidden 1P shoulder clutter, and heavy/giant-enemy grab protection (no accidentally lifting giant spiders/bosses).
  - **L09 Optimus vs. Megatron Sword Duel:** 1P forearm energy shield (de-shrunk & tilted outward), clash hit-stop, and impaling disabled for fair dueling.
  - **Vehicles & Flyers:** first-person cockpit seats + chase option, `ImmersiveVehicle` pitch/roll tilt, and **multi-weapon vehicle wheel** (`B` hold on 2+ weapon vehicles like Vortex).
- **Live 3D Menus, VR Character Creator & DLC Unlocker**
  - Live 3D `UI_CustomCharacter_m` Hangar main menu & Teletraan-1 VR Character Creator with miniature/1:1 pinch scaling and 360° VR Menu Room domes.
  - Progression-safe **All-DLC Unlocker** (keeps stock MP XP progression and backs up original files).
- **Crossplay Multiplayer, Voice & Boss Mode 1v4**
  - Runtime `IpDrv.TcpNetDriver` switch (`NetUseTcpDriver=1`), Steam Spacewar `480` lobby browser + P2P UDP tunnel, LAN broadcast + Direct IP, **Remote VR IK**, **3D proximity voice chat** (chest radio PTT), **All/Team text chat (`T`/`Y`)**, custom nicknames with RU/EN VR keyboard, **19 ported WFC MP/Escalation maps**, and **Boss Mode 1v4** (VR Bruticus vs. 4 Hunters).

---

## Controls & Bindings

![Transformers: Fall of Cybertron VR Controls](_vrmod/docs/controls_en.png)

### Primary Controller Mapping

| Control | Standard Gameplay | Giants / Vehicles / Special | Menus / UI |
|---|---|---|---|
| **Left Stick** | Move (head or controller dir) | Vehicles: drive / steer | Navigate UI |
| **Left Stick Click (`L3`)** | Transform (Robot ↔ Vehicle / T-Rex) | Bruticus: Heavy Stomp-Kick | Recenter 3D Menu Screen |
| **Right Stick** | Snap or Smooth Turn · Up/Down: Smooth Crouch | Vehicles: Up/Down swaps weapon · Ship turrets: bank left/right | Scroll Scaleform lists |
| **Right Stick Click (`R3`)** | Dash (`Left Shoulder` tap along head) | Grimlock / Bruticus: Heavy Stomp-Kick · Cutscene QTE: Melee | — |
| **Right Trigger (`RT`)** | Fire weapon (aims along right controller) | Confirm Bruticus Ground-Slam · Grimlock: Stomp-Kick | Laser Click UI |
| **Left Trigger (`LT`)** | Fine Aim (ADS) | Vehicles: Boost · Bruticus: Vortex Rotor Shield (`LT` only) · Grimlock: Shield Block · Arm T.E.C.H. / Call Strike | — |
| **`A`** | Jump / Jet Hover | Confirm / Call Orbital Strike (with Designator held) | Confirm (`A`) |
| **`B` (Tap)** | Main Ability (`RB`) | Grimlock: Execution Finisher · Bruticus: 2-step Holographic Ground-Slam · Vehicles/Duel: `RB` | Back (`B`) |
| **`B` (Hold `0.35s`)** | Open Holo Weapon Glove / Weapon Wheel (right hand) | Multi-weapon vehicles: Weapon Wheel · Grimlock robot: Weapon Wheel · Hold in cutscenes: Skip | — |
| **`X`** | Use / Reload / Interact | Dismount non-locked Turret | UI action (`X`) |
| **`Y`** | Game `B` (Interact / Descend) · Hold: Skip Cutscene | Bruticus: Cancel Holographic Ground-Slam · Final Duel: QTE Finisher | Swap / Alt (`Y`) |
| **Left Grip** | Foregrip (2-hand hold) · Wall Climb (incl. mid-jump) · **Forearm T.E.C.H. Wrist HUD** · Hip Designator · Levers · Pull/Use | Giants: Physical Grab & Throw (enemies / canisters / debris) | `LB` (when menu captures pad) |
| **Right Grip** | Empty hand: Physical Grab/Throw, Pull, Turret, Use (`X`) | Grimlock Sword / T-Rex / Final Duel: Melee (`B`) · Giants: Grab & Throw | `RB` (when menu captures pad) |
| **Chest Radio Grip** | Hold grip at chest for 3D proximity voice chat PTT (MP) | — | — |
| **`Menu`** | Tap: Pause · Hold `0.6s`: Back / Objective Focus | Pause / Resume | Close VR Settings / Back |

### Shortcuts, Gestures & PC Flatscreen Keys

| Combo / Key | Action |
|---|---|
| **`Menu + A`** | Open / close in-headset **VR Settings & Online Multiplayer** menu |
| **`Menu + B`** | Toggle **Gun Grip Calibration** (or **Vehicle / T-Rex Seat Calibration** when transformed) |
| **`Menu + Left Stick ← / →`** | Quick trigger Offensive / Defensive T.E.C.H. |
| **`Menu + R3`** | Backup / QTE Melee |
| **Physical Punch / Sword Swing** | Swing left (or empty right) hand forward for Boneworks contact melee; thrust/slash with Grimlock's sword to impale |
| **Two-Hand Gun Raise** | Raise a two-handed weapon to eye level for automatic **Physical ADS** (`PhysicalAim=1`) |
| **Chest-Spread Gesture** | Squeeze and spread both grips outward to transform |
| **`F9`** *(PC monitor / Flatscreen Companion)* | Open / close the **Server Browser, Host & Boss Mode 1v4** overlay (`Esc` closes) |
| **`T` / `Y`** *(PC keyboard, MP)* | Open **All** / **Team** text chat |

---

## Settings & Logs

- All runtime options can be edited live inside the headset via **`Menu + A`** or manually in `BinariesVR\tfocvr.ini` (or `BinariesMP\tfocvr.ini` for non-VR multiplayer).
- Launch flags supported on `TFOC.exe`: `-flat` or `-novr` (or `TFOCVR_FLAT=1`) forces flatscreen companion mode cleanly.
- If anything misbehaves, check or attach `BinariesVR\tfocvr.log` (or `BinariesVR\tfocvr_headset.log` for the previous headset run, `BinariesMP\tfocvr.log` for flatscreen MP).

## Repository Layout

| Path | Description |
|---|---|
| `_vrmod\src\` | Mod C++ sources (`xinput1_3.dll`, `tfocvr_steam_bridge.exe`, `tfocvr_xrprobe.exe`, MSVC x86) |
| `_vrmod\build.bat` | Compiles DLL, Steam bridge & OpenXR probe and deploys to `BinariesVR\` |
| `_vrmod\installer\` | Builds both `TFOC-VR-Setup.exe` & `TFOC-VR-Multiplayer-Setup.exe` into `_vrmod\dist\` |
| `_vrmod\assets\vr_icons\` | Runtime VR controller & action icon PNGs |
| `_vrmod\docs\` | Controller diagram assets (`controllers_photo.png`, `controls_en.png`, `controls_ru.png`) |
| `_vrmod\sdk\` | Multiplayer Modding SDK (Blender add-on, CLI packer, example mods) |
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
