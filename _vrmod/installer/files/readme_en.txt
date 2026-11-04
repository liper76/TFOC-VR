TRANSFORMERS: FALL OF CYBERTRON - VR MOD (early version)
=======================================================

(Русская версия: "VR-мод — инструкция.txt")

INSTALLING
Run TFOC-VR-Setup.exe, check the game folder (the one with Binaries\TFOC.exe) and press Install.
It makes the BinariesVR folder, the launchers, these guides, the controls picture ("VR controls.png")
and a desktop shortcut. Reinstalling keeps your tfocvr.ini unless "Reset settings" is ticked.
The mod is made for the Steam version: keep Steam running (logged in) when you start the VR version
(the installer writes BinariesVR\steam_appid.txt for that).

HOW TO START
1. Start your OpenXR runtime (SteamVR, Virtual Desktop, Oculus/Meta Link...) and connect the headset.
2. Run "Launch VR.bat" from the game folder (or the desktop shortcut "Transformers FOC VR").
3. Menus, the pause screen and movies are shown on a big virtual screen.
   Gameplay switches to full 3D with head tracking, first person, aim with the right controller
   (a ring along the controller's ray shows where the shots go).

The normal non-VR game still starts from Binaries\TFOC.exe. The mod lives in BinariesVR and changes
nothing in Binaries. The game's frame cap is kept on purpose: an uncapped frame rate breaks the vehicles.

CONTROLS (the buttons work like an Xbox gamepad)
  Right controller ........ AIM: the weapon fires where the controller points
  Left stick .............. move; click: transform
  Right stick ............. turn; up / down: previous / next weapon; click: second ability (LB)
  Right trigger ........... fire
  Left trigger ............ precise aim; in vehicle form - boost
  A ....................... jump
  X ....................... use / reload / pick up
  B: short press .......... main ability (RB)
  B: hold 0.35 s .......... WEAPON WHEEL at the right hand: point the hand at a weapon and release B
  Y ....................... the game's B button: interact, skip, descend
  Left hand punch ......... MELEE: punch forward, where you look
  Menu: short press ....... pause;  hold 0.6 s - back
  Menu + A ................ VR SETTINGS in the headset (gameplay): right hand ray + trigger or
                            the left stick and A change a value; Menu closes it
  Left grip at the body ... EQUIPMENT (the game's grenades, d-pad left): squeeze at the belly,
                            throw forward and let go; let go without a throw to put it back
  Left grip at the head ... DEFENSIVE EQUIPMENT (d-pad right)
  Left grip elsewhere,
  right grip .............. USE (X), held: take a weapon lying there, pull a lever, press a button

SETTINGS
  Menu + A in the game, or BinariesVR\tfocvr.ini (made at the first start; comments inside explain
  every value). Both apply at once.

NOT DONE YET (compared with the War for Cybertron VR mod)
  pulling objects to the hand from afar.

PROBLEMS
  Send BinariesVR\tfocvr.log.
