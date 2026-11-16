# TFOC-VR

A work-in-progress VR mod for **Transformers: Fall of Cybertron** (Steam, 2012), a port of the
[TWFC-VR](https://github.com/liper76/TWFC-VR) mod for War for Cybertron.

[Русская версия](README.ru.md)

## Status

Tested on a mock OpenXR runtime (MockXR); separate checks were made in a real headset (Meta Quest 3), but a full
campaign playthrough in the headset is still to come.

Working: stereo 3D with head tracking, first person with the body and hands placed by IK, aiming with the right
controller (with an aim ring along its ray), VR controllers mapped to the gamepad, the game's HUD on a panel in front of
you (subtitles on the same panel), menus and movies on a virtual screen, the right hand's weapon wheel (hold B; it always
offers the empty hand, which puts the gun away until a weapon is chosen or the right stick is flicked), the two-handed
hold with a virtual stock (`Gunstock`: 0 off, 1 at the shoulder, 2 at the front hand) and physical aim without a button
(`PhysicalAim`: the gun raised to the face with both hands makes the mod hold LT), the Teletraan-1 store with the plain
pad buttons (a weapon's upgrades: X, the stick picks a node, A buys it, B back to the list), melee by a punch of the left hand (the body holds its pose while the attack plays: the attack animation is
not seen), pulling pickups to a free hand with its grip (checked on an ammo crate and a health pickup), the offensive
equipment (grenades) thrown from the left grip at the body, the defensive one from the left grip at the head, the grips
as the use button, sizes of the arms, legs, hands and the weapon (VR settings menu), crouching for real (the body goes
down, the knees bend), the free hands' fingers following the fingers on the controllers, the vehicle form with a chase
camera (or the driver's seat: `VehicleCamera`) aimed by the right controller or the gaze (`VehicleHeadAim`), boosting
steering towards the aim, scripted scenes with your robot near the camera seen from its head (`CutsceneFirstPerson`; other
cutscenes in 3D around you), walking where the head looks (or where the right controller aims: `MoveByHead`), settings in
`BinariesVR\tfocvr.ini`, and an installer.

The weapon in the hand is rigid: the gun's shape (its "cloud" bones) is taken once, so the game's weapon animations and
fine aiming with LT no longer tilt the barrel.

Not yet ported from TWFC-VR: the grenade shown on the belt.
Fixed turrets work: mount one with the grip (after the level enables it) and it turns with the controller's aim.
The muzzle flash (`MuzzleFlashScale`) is shrunk to the set size once it is found (a short scan while firing).

Menu + A opens the in-headset VR settings.

![Controls](_vrmod/docs/controls_en.png)

## Layout

| Path | What |
|---|---|
| `_vrmod\src\` | mod sources (C++, built with MSVC x86) |
| `_vrmod\build.bat` | builds the DLL and copies it to `BinariesVR\` |
| `_vrmod\installer\` | the setup (`build_installer.bat` → `_vrmod\dist\TFOC-VR-Setup.exe`), launchers and guides |
| `_vrmod\tools\` | research scripts (read-only process memory scans) and the off-screen window helper |
| `_vrmod\HANDOFF.md` | findings and notes for whoever continues |
| `BinariesVR\dgVoodoo.conf` | the dgVoodoo settings the mod relies on |

## Credits

dgVoodoo 2 by Dege. Transformers: Fall of Cybertron is © Hasbro / Activision; this repository holds no game files.
