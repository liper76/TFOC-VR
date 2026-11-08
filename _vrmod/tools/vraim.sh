#!/bin/bash
# vraim.sh <actor> [fire ms]: MockXR aims the head and the right hand at an actor - the body faces it (face), the
# pose file gets the pitch (head + right_aim_pose); then, with a time given, taps RT for that long. vraim.sh --reset: level.
T="$(dirname "$0")"
P="/c/Games/Transformers - War for Cybertron/_vrmod/tools/mockxr/mockxr_pose.txt"
if [ "$1" = "--reset" ]; then printf 'head 0 0 0 0 0\n' > "$P" || exit $?; echo "pose level"; exit 0; fi
[ -n "$1" ] || { echo "usage: vraim.sh <actor> [fire ms] | --reset"; exit 1; }
out=$(bash "$T/vrcmd.sh" "state; props $1 Location" 30)
status=$?; if [ "$status" -ne 0 ]; then printf '%s\n' "$out"; exit "$status"; fi
me=$(echo "$out" | sed -n 's/.*state: at \([-0-9.]*\) \([-0-9.]*\) \([-0-9.]*\),.*/\1 \2 \3/p' | head -1)
it=$(echo "$out" | sed -n 's/.*Actor\.Location StructProperty = (\([-0-9.e+]*\) \([-0-9.e+]*\) \([-0-9.e+]*\) |.*/\1 \2 \3/p' | head -1)
[ -n "$me" ] && [ -n "$it" ] || { echo "no place for the player or $1"; echo "$out" | tail -5; exit 1; }
# (the eyes are about 1.5 m above the pawn's centre: 150 units)
pitch=$(awk -v a="$me" -v b="$it" 'BEGIN { split(a, p); split(b, q); dx = q[1] - p[1]; dy = q[2] - p[2];
    dz = q[3] - p[3] - 150; printf "%.1f", atan2(dz, sqrt(dx * dx + dy * dy)) * 57.29578 }')
printf 'head 0 0 0 0 %s\nright_aim_pose 0.2 -0.3 -0.3 0 %s 0\n' "$pitch" "$pitch" > "$P" || exit $?
echo "aim at $1 ($it) from $me: pitch $pitch"
# fire: RT taps (press RT 150 = 150 ms down + 100 ms up), so semi-automatic guns (the heavy pistol) shoot each tap too
if [ -n "$2" ]; then taps=$(( ($2 + 249) / 250 )); fire=$(for _ in $(seq 1 "$taps"); do printf 'press RT 150; '; done)
    out=$(bash "$T/vrcmd.sh" "face $1; wait 300; $fire" 60)
else out=$(bash "$T/vrcmd.sh" "face $1" 30); fi
status=$?
if [ "$status" -ne 0 ]; then printf '%s\n' "$out"; exit "$status"; fi
printf '%s\n' "$out" | grep -E "kismet|health|died|face|camera" || :