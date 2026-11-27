#!/bin/bash
# grabat.sh <hand> <x> <y> <z> [holdsec] : reach to (x,y,z) (head-relative real meters, -z forward), close the grip,
# lift to chest height, hold, then release. HOLD_SHOT=<C:/path.png> takes a MockXR dump while holding.
H=$1; X=$2; Y=$3; Z=$4; HOLD=${5:-1.0}
P="/c/Games/Transformers - War for Cybertron/_vrmod/tools/mockxr/mockxr_pose.txt"
D="/c/Games/Transformers - War for Cybertron/_vrmod/tools/mockxr"
old=$(cat "$P" 2>/dev/null); [ -n "$old" ] || old='head 0 0 0 0 0'
ph() { { printf '%s\n' "$old"; printf '%s\n' "$@"; } > "$P"; }
ph "${H}_aim_pose $X $Y $Z 0 -20 0"; sleep 0.3
ph "${H}_aim_pose $X $Y $Z 0 -20 0" "${H}_grip 1"; sleep 0.5
LX=${HX:-0.30}; [ "$H" = left ] && LX=-$LX; HY=${HY:--0.35}; HZ=${HZ:--0.45}
ph "${H}_aim_pose $LX $HY $HZ 0 0 0" "${H}_grip 1"; sleep $HOLD
if [ -n "$HOLD_SHOT" ]; then
  bash "/c/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/tools/snap.sh" "$HOLD_SHOT" &
  SP=$!; sleep 0.3; touch "$D/mockxr_dump.txt"; wait $SP 2>/dev/null
fi
[ -n "$KEEP" ] && exit 0
ph "${H}_aim_pose $LX $HY $HZ 0 0 0"; sleep 0.5
printf '%s\n' "$old" > "$P"
