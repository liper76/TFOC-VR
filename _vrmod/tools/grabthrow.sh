#!/bin/bash
# grabthrow.sh <hand> [throw speed m/s] : hand forward + grip (grab), wind back, throw forward (with MockXR vel) and release
H=${1:-left}; S=${2:-6.5}; X=-0.35; [ "$H" = right ] && X=0.35
P="/c/Games/Transformers - War for Cybertron/_vrmod/tools/mockxr/mockxr_pose.txt"
old=$(cat "$P" 2>/dev/null); [ -n "$old" ] || old='head 0 0 0 0 0'
ph() { { printf '%s\n' "$old"; printf '%s\n' "$@"; } > "$P"; }
GY=${GY:--0.45}
ph "${H}_aim_pose $X $GY -0.62 0 -20 0"; sleep 0.3
ph "${H}_aim_pose $X $GY -0.62 0 -20 0" "${H}_grip 1"; sleep 0.6
for z in -0.45 -0.25 -0.05 0.15 0.25; do ph "${H}_aim_pose $X -0.30 $z 0 0 0" "${H}_grip 1" "vel_${H} 0 0.3 2.5"; sleep 0.08; done
ph "${H}_aim_pose $X -0.25 0.25 0 0 0" "${H}_grip 1"; sleep 0.3
for z in 0.10 -0.10 -0.30 -0.50; do ph "${H}_aim_pose $X -0.15 $z 0 0 0" "${H}_grip 1" "vel_${H} 0 1.2 -$S"; sleep 0.03; done
ph "${H}_aim_pose $X -0.10 -0.68 0 0 0" "vel_${H} 0 1.0 -$S"; sleep 0.05
ph "${H}_aim_pose $X -0.10 -0.68 0 0 0"; sleep 0.4
printf '%s\n' "$old" > "$P"
