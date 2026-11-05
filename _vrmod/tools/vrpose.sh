#!/bin/bash
# vrpose.sh "<line>; <line>" <ms> [log cmds]: the VR player's own input through MockXR - adds the lines (button_x 1,
# right_grip 1, left_trigger 1, right_stick_click 1, menu 1, left_stick 0 1, vel_right 0 0 -4, ...) to the pose file
# for <ms>, then puts the file back as it was. Unlike vrcmd.sh "press X", this goes through vr.cpp's mapping
# (grip use, B tap / hold, swing melee, menus), so it shows what a headset player can really do.
# With [log cmds] (vrcmd.sh commands, e.g. "wait 3000; state") they run after the input and their log lines print.
T="$(dirname "$0")"
P="/c/Games/Transformers - War for Cybertron/_vrmod/tools/mockxr/mockxr_pose.txt"
[ -n "$1" ] || { echo "usage: vrpose.sh \"<line>; <line>\" [ms] [vrcmd cmds]"; exit 1; }
MS=${2:-400}
old=$(cat "$P" 2>/dev/null)
[ -n "$old" ] || old='head 0 0 0 0 0'
{ printf '%s\n' "$old"; echo "$1" | tr ';' '\n' | sed 's/^ *//; /^$/d'; } > "$P"
sleep "$(awk -v m="$MS" 'BEGIN { printf "%.3f", m / 1000 }')"
printf '%s\n' "$old" > "$P"
echo "input: $1 ($MS ms)"
sleep 0.2
[ -n "$3" ] && bash "$T/vrcmd.sh" "$3" 60
exit 0
