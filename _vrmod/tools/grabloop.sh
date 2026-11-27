#!/bin/bash
# grabloop.sh <hand> <enemy name> [tries] : enemies walk about - read where the enemy is now and grab at once
# (no face step: the hand goes to its bearing), stepping back to GOTO m short of it when it is out of arm's reach.
# WS / EF / EU as grabnear.sh (default Bruticus 897 / 85 / 520); HOLD, HOLD_SHOT, KEEP as grabat.sh.
H=${1:-left}; NAME=$2; N=${3:-6}; WS=${WS:-897}; EF=${EF:-85}; EU=${EU:-520}
T="/c/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/tools"
cd "$T"
for i in $(seq 1 $N); do
  line=$(bash vrcmd.sh "near 40 $NAME 1" 8 2>&1 | grep -E "near: +[0-9.]+ m" | head -1)
  [ -n "$line" ] || { echo "no $NAME"; exit 1; }
  read -r m deg up <<<"$(echo "$line" | awk '{print $3, $5, $7}')"
  pose=$(awk -v m="$m" -v deg="$deg" -v up="$up" -v ws="$WS" -v dz="${DZ:-0}" -v dy="${DY:-0}" -v ef="$EF" -v eu="$EU" -v ns="${NS:-660}" 'BEGIN{
    r=deg*3.14159265/180; d3=m*ns; uu=up*ns; hd=sqrt(d3*d3>uu*uu ? d3*d3-uu*uu : 0);
    f=cos(r)*hd-ef; s=sin(r)*hd; u=uu-eu; x=s/ws; y=u/ws+dy; z=-f/ws+dz; L=sqrt(x*x+y*y+z*z);
    printf "%.2f %.2f %.2f %d", x, y, z, (L<1.7 && f>0.15*ws) ? 1 : 0 }')
  read -r x y z ok <<<"$pose"
  echo "try $i: $NAME $m m $deg deg -> hand $x $y $z (reach ok $ok)"
  if [ "$ok" = 1 ]; then bash "$(dirname "$0")/grabat.sh" "$H" $x $y $z "${HOLD:-1.5}"; exit 0; fi
  bash vrcmd.sh "goto $NAME ${GOTO:-2.6}; wait 300" 12 >/dev/null 2>&1
done
echo "gave up"; exit 1
