---
name: tfoc-test
description: Test the TFOC-VR mod (Transformers Fall of Cybertron) in MockXR without a headset or desktop screenshots - build, start the game off screen at a checkpoint, drive the VR player's head, hands and buttons, read the mod's log, take eye dumps, then stop and restore the saves. Use to verify a change in game, reproduce a bug, or measure a giant's (Grimlock / Bruticus) grab, throw or sword hit.
---

# TFOC-VR MockXR test run

Game folder: `/c/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron` (G). Tools in `$G/_vrmod/tools`,
the mod's log `$G/BinariesVR/tfocvr.log`. MockXR (the fake OpenXR runtime) is
`/c/Games/Transformers - War for Cybertron/_vrmod/tools/mockxr` (M): its `mockxr_pose.txt` is the headset and both
controllers, its BMP dumps are what the eyes saw.

**The log is the instrument.** Each test is a tracer: one action, one log line that answers the question in numbers.
When the mod doesn't log the decision you need (why a grip missed, how far the hand was, which bone), add that `Log`
line to the code first, rebuild, then test. Read numbers; take dumps to show a look to the user.

## Run

1. Fingerprint the user's files (from G): `md5sum BinariesVR/tfocvr.ini TransGame/SaveData/LIP.checkpoint0.sav
   TransGame/SaveData/LIP.transprofile`. Step 6 ends with the same three sums.
2. Build first (game closed): from G, `powershell -NoProfile -Command "& '.\_vrmod\build.bat'"` -> BUILD OK, and
   `BinariesVR/xinput1_3.dll` has a fresh time. "BRIDGE DEPLOY FAILED" is expected while the user's Steam bridge runs.
3. `bash vrstart.sh` - backs up the saves, starts BinariesVR\TFOC.exe off screen, Campaign > Continue,
   returns once in first person. `--no-load` stops at the title menu; `--from saves_X` starts on a backed-up save.
4. Go to the scene: `bash vrcmd.sh "switchlevel <Map>; wait 45000" 70`, then
   `bash vrcmd.sh "checkpoint <Checkpoint_N>; wait 30000; god 1; state; near 40 AiPawn 5" 60`.
   `checkpoint list` names a level's checkpoints. Known scenes: [references/giants.md](references/giants.md) (Grimlock, Bruticus).
5. Test with the commands below; drive the VR player per [references/vr-input.md](references/vr-input.md).
6. `bash vrstop.sh` - kills only the test PID, restores the first run's clean saves and diffs them,
   deletes the MockXR dumps, resets the MockXR pose file. Then re-check the step 1 sums.
7. Report results as MockXR only, with the log numbers (and dump PNGs, if taken).

## Debug commands

`bash vrcmd.sh "cmd; cmd; ..." [timeout s] [all]` runs debug commands and prints the log lines written meanwhile.
Put waits inside the command (`wait 30000`) and raise the timeout to match.
- `state` place, yaw, health, view, weapon, objective text ids set by Kismet, the eyes' offset from the pawn
- `near <m> [filter|*filter] [max]` actors by distance, bearing (+ = right), up, class, name, health
- `markers` objective markers
- `goto <actor> [m short]`, `tp x y z`, `step <m> [m right]`, `face <actor|x y|<deg>d>`
- `press X 1200` (X = interact), `stick LY 1 2000` (walk), `press A 200`, `wait <ms>`, `god 1`
- `kismet 1` is on after vrstart: `kismet: ...` lines show what the level scripts run - judge whether an event
  fired by "triggered N" in the log, not "ran" (an op's own activation count)
- `members <Pkg.Class>`, `objs <Class>`, `find <name>`, `dump`, `watch` for engine probing
- `triggers <m>` Kismet events that can still fire nearby (where to go next); `op <name>`, `ops <text>`
  (also remote event names), `opsof <actor>`, `props <obj> [filter]` (an object name, e.g. TnPlayerPawn_10962,
  or a hex address, not a class name; `Location` for pawns), `pos`, `binds`
- `switchlevel <Map>`, `checkpoint <tag|list>`, `playanim <anim>`, `causeevent <name>`
- `bash vrpose.sh "<line>; <line>" <ms> [vrcmd cmds]` feeds the VR player's own controller input through MockXR
  (vr.cpp's VR->pad mapping), so it shows what a headset player can really do - test scenes (use prompts, stores,
  melee) with vrpose, not debug `press`. Lines, bindings and held poses: [references/vr-input.md](references/vr-input.md).
- Interact prompts (e.g. the Teletraan store) need the player in front of the object, facing it (WithinDistance
  500, WithinAngle 45 to the object's +X at 500 units out). A `goto` that leaves you at the side won't open it -
  `tp` to be in front, `face` it, then `right_grip 1` (vrpose) to open it.
- `bash vraim.sh <actor> [fire ms]` aims head + right hand and fires with RT taps (semi-automatic guns fire each
  tap too); `bash vrdrive.sh <x> <y> [m] [steps]`
  drives / walks there (stuck: a running jump, then backing off); `bash vrfight.sh [m] [rounds] [fire ms]`
  shoots the nearest living enemy until none is left (`CLOSE=<m>` walks closer first for a target farther than
  that); `bash vrfollow.sh [rounds]` follows the objective markers. Over cover: `stick LY 1 300; press A 30;
  stick LY 1 1200`. Vehicles steer to the right controller: keep a forward
  `right_aim_pose 0.2 -0.3 -0.3 0 0 0` in the MockXR pose file.
- Never teleport past Touch volumes (chapter I: TriggerVolume_5473 opens the lift hatch) - but `tp` *into* one
  fires it, useful to trigger one on purpose. Enemies are
  CachedTeamNum 1. Full chapter I replay and the pad bindings: HANDOFF.md "Debug commands".
- Chapter II tests load the level via chapter select, not Continue (`vrstart.sh --no-load`, then `vrch2.sh`;
  chapter IV: `vrch4.sh`). The gun courtyard objective is OBJ10 -> OBJ11: the enemies there must be killed to advance.
- `near` filter "Pawn" also matches debris chunks: use "AiPawn". Death menu: UP/DOWN + A ("Начать с последнего
  сохранения"); LEFT/RIGHT on the difficulty line change it.

## Dumps

`bash _vrmod/tools/snap.sh <out.png> [size]` waits for the next MockXR eye dump and converts it with topng.ps1; the
output path must be Windows-style, e.g. `C:/tmp_vr/x.png`. MockXR dumps on its own every 450 frames (~7.5 s); for a
dump *now*, start snap.sh in the background, then `touch "$M/mockxr_dump.txt"` (the next frame dumps and deletes it):
snap.sh waits for a file newer than the newest at its start, so started after the touch it waits a whole cycle or
returns an old view. Delete old BMPs during long runs (GBs per hour). Hitches of ~220 ms every ~7.7 s (~57 ms while
a store is open) are MockXR writing these dumps, a test artifact, not a mod bug.

## Working fast

- A rebuild costs a stop + build + start + level load (~2 min): batch code changes, then run many tries per launch.
- Script a whole action (pose, grip, hold, release) and print only the log lines it caused:
  `n0=$(wc -l < "$LOG")` before, `tail -n +$((n0 + 1)) "$LOG" | grep ...` after (as `grabseek.sh` does).
- Enemies keep walking (`console playersonly` does nothing in this build): read `near` right before each action.
- `goto` leaves your facing as it was: follow it with `face <actor>`.
- A wrong `switchlevel` name drops the game to UI_FrontEnd_m, and the next `switchlevel` from there crashes the
  engine (C0000005): `vrstop.sh` + `vrstart.sh` instead.
- Calls over ~2 min: split them (the vrch scripts skip what is done).
- Far `goto` may find no floor (not streamed in): go to a nearer marker first.

Rules: never touch Binaries\ or _DLSS5_Backup\; never pick "delete checkpoint"; the window stays off screen;
kill only the test PID (the Steam bridge and any other TFOC process are the user's); no desktop screenshots
(MockXR dumps only, BMPs deleted afterwards); results are MockXR only, say so.
