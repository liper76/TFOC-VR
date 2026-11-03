# TFOC-VR

A work-in-progress VR mod for **Transformers: Fall of Cybertron** (Steam, 2012), a port of the
[TWFC-VR](https://github.com/liper76/TWFC-VR) mod for War for Cybertron.

[Русская версия](README.ru.md)

## Status

Early research. The game can be shown on a flat virtual screen in a headset (OpenXR, tested only on a mock runtime); no stereo 3D, head tracking or VR controls yet.

What exists now:
- `BinariesVR\`: a separate copy of the game executable with dgVoodoo (D3D9 → D3D11), so the original `Binaries\` stays untouched;
- `_vrmod\src\`: a minimal `xinput1_3.dll` proxy that writes `BinariesVR\tfocvr.log`, finds the engine's name and object tables and dumps them.

## Layout

| Path | What |
|---|---|
| `_vrmod\src\` | mod sources (C++, built with MSVC x86) |
| `_vrmod\build.bat` | builds the DLL and copies it to `BinariesVR\` |
| `_vrmod\tools\` | research scripts (read-only process memory scans) and the off-screen window helper |
| `_vrmod\HANDOFF.md` | findings and notes for whoever continues |
| `BinariesVR\dgVoodoo.conf` | the dgVoodoo settings the mod relies on |

## Credits

dgVoodoo 2 by Dege. Transformers: Fall of Cybertron is © Hasbro / Activision; this repository holds no game files.
