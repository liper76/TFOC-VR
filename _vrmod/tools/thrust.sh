#!/bin/bash
# thrust.sh [action] [hold s] [speed m/s] : right-hand straight thrust forward (-z) along the blade, hold, then
#   action: none | fling | pull | floor | wait6 ; restores the pose file at the end
A=${1:-none}; HOLD=${2:-1.0}; S=${3:-3.3}
X=${X:-0.25}; Y=${Y:--0.30}; YAW=${YAW:-0}; PIT=${PIT:-0}
P="/c/Games/Transformers - War for Cybertron/_vrmod/tools/mockxr/mockxr_pose.txt"
old=$(cat "$P" 2>/dev/null); [ -n "$old" ] || old='head 0 0 0 0 0'
ph() { { printf '%s\n' "$old"; printf '%s\n' "$@"; } > "$P"; }
ph "right_aim_pose $X $Y -0.10 $YAW $PIT 0"; sleep 0.4
for z in -0.10 -0.20 -0.30 -0.40 -0.50 -0.60 -0.70; do
  ph "right_aim_pose $X $Y $z $YAW $PIT 0" "vel_right 0 0 -$S"; sleep 0.03
done
ph "right_aim_pose $X $Y -0.70 $YAW $PIT 0"; sleep $HOLD
case $A in
  fling) for x in 0.25 0.12 0.00 -0.12 -0.24 -0.36 -0.48; do
           ph "right_aim_pose $x $Y -0.70 $YAW $PIT 0" "vel_right -4.2 0 0"; sleep 0.03; done
         ph "right_aim_pose -0.48 $Y -0.70 $YAW $PIT 0"; sleep 0.8 ;;
  pull)  for z in -0.70 -0.62 -0.54 -0.46 -0.38 -0.30 -0.22 -0.14; do
           ph "right_aim_pose $X $Y $z $YAW $PIT 0" "vel_right 0 0 2.4"; sleep 0.03; done
         ph "right_aim_pose $X $Y -0.14 $YAW $PIT 0"; sleep 0.8 ;;
  floor) i=0; for y in -0.30 -0.42 -0.54 -0.66 -0.78 -0.90 -1.02 -1.14; do
           p=$(( -i * 9 )); ph "right_aim_pose $X $y -0.70 $YAW $p 0" "vel_right 0 -3.6 0"; sleep 0.03; i=$((i+1)); done
         ph "right_aim_pose $X -1.14 -0.70 $YAW -63 0"; sleep 0.8 ;;
  wait6) sleep 6.5 ;;
esac
printf '%s\n' "$old" > "$P"
