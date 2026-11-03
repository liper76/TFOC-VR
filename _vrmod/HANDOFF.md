# TFOC-VR handoff notes

Port of TWFC-VR (`C:\Games\Transformers - War for Cybertron`, github.com/liper76/TWFC-VR) to Fall of Cybertron.
The TWFC sources (`_vrmod\src\` there) are the reference for the OpenXR renderer, input and the dgVoodoo setup.

## Rules for this folder

- Never touch `Binaries\` or `_DLSS5_Backup\`: they hold the user's own ReShade / DLSS feeder / dgVoodoo setup for normal play.
  Everything of the mod lives in `BinariesVR\` and `_vrmod\`.
- Back up `TransGame\SaveData` before tests (`_vrmod\backup\saves_<time>\`).
- Test runs: start `BinariesVR\TFOC.exe`, then right away
  `powershell -NoProfile -ExecutionPolicy Bypass -File _vrmod\tools\offscreen.ps1` (moves the window to x=-4000).
- Removing the frame cap is known to break vehicles in this game: keep the game tick capped and pace the
  headset from the mod (as TWFC does with xrWaitFrame); test vehicle sections after any timing change.

## The executable

- `TFOC.exe`: 32-bit UE3 licensee build, PE timestamp 1347326875 (2012-09-11), md5 5c17d8024bc3f09b6f312088f9e7e133,
  already large-address-aware, no SteamStub. The mod logs a warning on any other build.
- DYNAMIC_BASE is set (ASLR), so addresses must be relative to the exe base or found by scanning, unlike TWFC's fixed ones.
  So far it has loaded at its preferred base 0x800000 every run.
- Imports: XINPUT1_3 (ordinals 2, 3), d3d9 `Direct3DCreate9`, d3dx9_43, DINPUT8, steam_api, MSVCR100.
- `BinariesVR\steam_appid.txt` (213120) stops `SteamAPI_RestartAppIfNecessary` from relaunching the original exe; Steam must run.
- Config is cooked into `TransGame\Config\PC\Cooked\Coalesced.ini` (no loose ini overrides like TWFC).
- dgVoodoo: `BinariesVR\D3D9.dll` + `dgVoodoo.conf` are copied from TWFC's BinariesVR (not the user's dgVoodoo from `Binaries\`).

## Engine tables (found by `_vrmod\src\engine.cpp` at runtime)

- **GNames** at exe+0x15B1D20: TArray<FNameEntry*>, ansi string at entry+8. ~10k names at start, ~79k at the menu.
- **GObjects** at exe+0x15B1D5C: TArray<UObject*>, ~70k objects at the main menu.
- The UObject header is packed (High Moon change), not the stock UE3 layout:
  - +0x00 vtable; +0x10 almost always the same pointer into .rdata (0x12CC320 RVA);
  - +0x18: low 18 bits = own index + 1 (verified for every object); the upper 14 bits look like a link to a nearby object;
  - +0x14: constant per vtable (so it encodes the class); bits >> 14 give a valid object index + 1 for every object
    (possibly Outer), but the class part is not decoded: neither 13 nor 14 low bits give a consistent class graph;
  - +0x24 is often index * 16;
  - the FName of an object has not been found yet (no field gives unique (outer, name) pairs).
  - Object 2 is the only object whose 13-bit "class" points to itself; vtable RVA 0x1323070 has 4761 instances (likely UClass).
- Next step: decode Name / Class / Outer, e.g. by disassembling a function that formats object names
  (UObject::GetFullName / GetPathName), or by comparing with strings the game prints in its log.

## Dumps

`BinariesVR\tfocvr_names.txt` and `tfocvr_objects.txt` are written at startup and after 60 s; creating
`BinariesVR\tfocvr_dump.txt` asks for a new dump. The objects dump lists index, address, vtable RVA and the first header dwords.

## Not done yet

The GObjects scan has a 180 s limit; on one run the table showed up only after ~120 s (the game loads slowly
while Steam starts), so raise the limit if a run logs "GObjects not found".

## OpenXR output (`_vrmod\src\vr.cpp`): theater screen only

- Hooks IDXGISwapChain::Present / Present1 (dummy D3D11 swapchain + MinHook, from a worker thread); the session is
  created on the first Present with dgVoodoo's D3D11 device; the back buffer is blitted into an OpenXR swapchain and
  shown as a 3 m wide quad 2.5 m ahead (LOCAL space). Mono, no head-tracked camera, no controller input yet.
- While the session runs Present gets sync 0 and xrWaitFrame paces the frames; the game's own cap stays
  (MockXR run: 85-90 fps during the intro videos, 60 fps once the game's cap applied).
- `registry.cpp`: the game's read of `HKCU\Software\Activision\Transformers Fall of Cybertron\ScreenResolution` is
  answered with `Fullscreen:0` (size kept) and its writes of that value are dropped, so the registry never changes.
  Fullscreen made the window impossible to move off screen.
- Testing on MockXR: start the game with `XR_RUNTIME_JSON=C:\Games\Transformers - War for Cybertron\_vrmod\tools\mockxr\mockxr.json`
  in its environment (only that process); MockXR writes `mockxr_<frame>_quad.bmp` every 450 frames or when
  `mockxr_dump.txt` is created next to it. Tested only on MockXR so far, never on a real headset.

## Pitfall: no __try memory probing

dgVoodoo installs a vectored exception handler; an access violation in any thread (the engine scan probing bad
pointers with __try) went to it first once the D3D device existed and hung the game (render thread spinning in
USER32 via the Steam overlay). `engine.cpp` reads through ReadProcessMemory on its own process instead.
