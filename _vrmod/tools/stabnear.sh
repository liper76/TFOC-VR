#!/bin/bash
# stabnear.sh [action] [hold s] [shot.png] : face the nearest living AiPawn, then a right-hand sword thrust at its
# height with the blade pointed forward (controller pitched down PIT, default -80: Grimlock's blade runs up out of the
# fist). The action (none|fling|pull|floor|wait6) runs after the hold. shot.png (Windows path) = a MockXR dump mid-hold.
A=${1:-none}; HOLD=${2:-2.0}; SHOT=$3; WS=${WS:-436}
T="/c/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/tools"
M="/c/Games/Transformers - War for Cybertron/_vrmod/tools/mockxr"
cd "$T"
NAME=$(bash vrcmd.sh "near 8 AiPawn 4" 10 2>&1 | grep -E "near: +[0-9.]+ m" | grep -v "health 0" | head -1 | awk '{print $11}')
[ -n "$NAME" ] || { echo "no enemy"; exit 1; }
bash vrcmd.sh "face $NAME; wait 150" 8 >/dev/null 2>&1
line=$(bash vrcmd.sh "near 8 $NAME 1" 8 2>&1 | grep -E "near: +[0-9.]+ m" | head -1)
read -r m deg up <<<"$(echo "$line" | awk '{print $3, $5, $7}')"
Y=$(awk -v up="$up" -v ws="$WS" -v dy="${DY:-0.15}" 'BEGIN{ printf "%.2f", (up*200-335)/ws+dy }')
echo "target $NAME ($m m, $deg deg, $up up) -> thrust at y $Y"
if [ -n "$SHOT" ]; then
  ( sleep $(awk -v h="$HOLD" 'BEGIN{print 0.9+h/2}'); bash "$T/snap.sh" "$SHOT" 1000 ) &
  ( sleep $(awk -v h="$HOLD" 'BEGIN{print 1.2+h/2}'); touch "$M/mockxr_dump.txt" ) &
fi
X=${X:-0.10} Y=$Y PIT=${PIT:--80} bash "$(dirname "$0")/thrust.sh" "$A" "$HOLD" "${S:-3.3}"
wait
