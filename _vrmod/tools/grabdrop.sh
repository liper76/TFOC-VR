#!/bin/bash
# grabdrop.sh <hand> : grab in front, lift the hand, hold still, open the hand (no throw velocity)
H=${1:-left}; X=-0.35; [ "$H" = right ] && X=0.35
P="/c/Games/Transformers - War for Cybertron/_vrmod/tools/mockxr/mockxr_pose.txt"
old=$(cat "$P" 2>/dev/null); [ -n "$old" ] || old='head 0 0 0 0 0'
ph() { { printf '%s\n' "$old"; printf '%s\n' "$@"; } > "$P"; }
GY=${GY:--0.45}
ph "${H}_aim_pose $X $GY -0.62 0 -20 0"; sleep 0.3
ph "${H}_aim_pose $X $GY -0.62 0 -20 0" "${H}_grip 1"; sleep 0.6
for y in -0.35 -0.25 -0.15 -0.05; do ph "${H}_aim_pose $X $y -0.55 0 0 0" "${H}_grip 1"; sleep 0.12; done
sleep 0.6
ph "${H}_aim_pose $X -0.05 -0.55 0 0 0"; sleep 0.5
printf '%s\n' "$old" > "$P"
