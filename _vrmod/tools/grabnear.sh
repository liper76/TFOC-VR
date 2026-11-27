#!/bin/bash
# grabnear.sh <hand> [name] [holdsec] : face the nearest living AiPawn (or [name]), reach the hand to its location
# (WS = the giant's world scale, uu per real metre; default Grimlock 436) and grab it via grabat.sh.
H=${1:-left}; NAME=$2; HOLD=${3:-1.0}; WS=${WS:-436}
T="/c/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/tools"
cd "$T"
if [ -z "$NAME" ]; then
  NAME=$(bash vrcmd.sh "near ${R:-8} AiPawn 4" 10 2>&1 | grep -E "near: +[0-9.]+ m" | grep -v "health 0" | head -1 | awk '{print $11}')
fi
[ -n "$NAME" ] || { echo "no enemy"; exit 1; }
bash vrcmd.sh "face $NAME; wait 150" 8 >/dev/null 2>&1
line=$(bash vrcmd.sh "near ${R:-8} $NAME 1" 8 2>&1 | grep -E "near: +[0-9.]+ m" | head -1)
read -r m deg up <<<"$(echo "$line" | awk '{print $3, $5, $7}')"
pose=$(awk -v m="$m" -v deg="$deg" -v up="$up" -v ws="$WS" -v dz="${DZ:-0}" -v dy="${DY:-0}" -v ef="${EF:-45}" -v eu="${EU:-335}" -v ns="${NS:-200}" 'BEGIN{
  r=deg*3.14159265/180; d3=m*ns; uu=up*ns; hd=sqrt(d3*d3>uu*uu ? d3*d3-uu*uu : 0); f=cos(r)*hd-ef; s=sin(r)*hd; u=uu-eu;
  printf "%.2f %.2f %.2f", s/ws, u/ws+dy, -f/ws+dz }')
echo "target $NAME ($m m, $deg deg, $up up) -> hand $pose"
bash "$(dirname "$0")/grabat.sh" "$H" $pose "$HOLD"
