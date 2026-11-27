# VR input through MockXR

MockXR re-reads `$M/mockxr_pose.txt` whenever its time changes. The file *is* the player's body: whatever lines it holds
are the headset and controllers this frame. Its rest state is the single line `head 0 0 0 0 0`; always keep a `head`
line in it (without one MockXR sweeps the head slowly). `vrstop.sh` resets it.

## Lines

| Line | Meaning |
|---|---|
| `head x y z yaw pitch [roll]` | the headset |
| `left_aim_pose` / `right_aim_pose x y z yaw pitch roll` | a controller (`<hand>_grip_pose` follows it unless given) |
| `<hand>_grip 1`, `<hand>_trigger 1` | grip, trigger (float) |
| `button_a`, `button_b`, `button_x`, `button_y`, `menu`, `<hand>_stick_click`, `<hand>_trigger_touch`, `<hand>_thumb_touch` + ` 1` | buttons (bool) |
| `left_stick x y`, `right_stick x y` | sticks |
| `vel_left` / `vel_right x y z` | hand velocity, m/s |

Frame: OpenXR local space round the standing head (`head 0 0 0 0 0`) - metres, x right, y up, **-z forward**;
degrees, yaw + = left, pitch + = up. `right_aim_pose 0.30 -0.35 -0.45 0 0 0` is a hand at the chest, reaching
forward. Real metres here are scaled by the character's world scale (uu per real metre) in game, so a giant's arm
reaches far more uu than a normal robot's - see [giants.md](giants.md).

Swings, thrusts and throws read their speed from `vel_<hand>`, so a motion is a run of poses ~30 ms apart, each
written with the matching `vel_` line, and a last pose without it (see `thrust.sh`, `swing.sh`, `grabthrow.sh`).

## Two ways to feed it

- `bash vrpose.sh "<line>; <line>" <ms> [vrcmd cmds]` adds the lines for <ms>, then puts the file back as it was,
  *then* runs the vrcmd commands. Good for taps and short holds (a use prompt, B tap, a menu).
- For a held pose you measure while it is held (a grab, an impale, an aim), write the file yourself - vrpose has
  already released the pose when its commands run. The pattern from `grabat.sh`:
  ```bash
  P="$M/mockxr_pose.txt"; old=$(cat "$P"); [ -n "$old" ] || old='head 0 0 0 0 0'
  ph() { { printf '%s\n' "$old"; printf '%s\n' "$@"; } > "$P"; }
  ph "left_aim_pose -0.3 -0.2 -0.6 0 -20 0"; sleep 0.3          # reach
  ph "left_aim_pose -0.3 -0.2 -0.6 0 -20 0" "left_grip 1"; sleep 0.5   # close the hand there
  # ... read the log / vrcmd state / take a dump while it is held ...
  printf '%s\n' "$old" > "$P"                                   # always put it back
  ```

## VR bindings (vr.cpp)

- right grip (or left grip away from the body) = use (X) / pulls a pickup - a missed left grip far from the body
  sends X too, which can fire a nearby use prompt
- B tap = ability (sent on release), held 0.35 s = weapon wheel; Y = the game's B
- right stick click = LB; right stick up/down = previous/next weapon
- a hand swing (`vel_right`) = melee
- left grip at the body = grenade, at the head = defensive equipment
- in menus / the store: plain pad (grips = bumpers); B closes the Teletraan store
- vehicles steer towards the right hand's aim: keep `right_aim_pose 0.2 -0.3 -0.3 0 0 0` while driving
