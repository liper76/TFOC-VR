#!/bin/bash
# swing.sh <speed m/s> : a right-hand horizontal slash right->left in front of the chest (sword), velocity set to match
S=${1:-3}
P="/c/Games/Transformers - War for Cybertron/_vrmod/tools/mockxr/mockxr_pose.txt"
old=$(cat "$P" 2>/dev/null); [ -n "$old" ] || old='head 0 0 0 0 0'
ph() { { printf '%s\n' "$old"; printf '%s\n' "$@"; } > "$P"; }
for x in 0.45 0.30 0.15 0.00 -0.15 -0.30 -0.45; do
  ph "right_aim_pose $x -0.35 -0.45 40 -10 0" "vel_right -$S 0 -0.6"; sleep 0.03
done
ph "right_aim_pose -0.45 -0.35 -0.45 40 -10 0"; sleep 0.2
printf '%s\n' "$old" > "$P"
