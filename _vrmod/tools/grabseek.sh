#!/bin/bash
# grabseek.sh <hand> <enemy name> [tries] : like grabloop.sh, but after a miss it reads the grip log's
# "axis F fwd R right U up from the palm" (the nearest body bone axis, in ws = real metres) and moves the hand
# there for the next grip - the way a player corrects a reach. Stops at the first grab ("grabbed ... by its").
# WS / EF / EU / NS as grabloop.sh (default Bruticus 897 / 85 / 520 / 660); HOLD, HOLD_SHOT, KEEP as grabat.sh;
# GOTO = m short to step to when out of reach. OX / OY / OZ (head frame, real m: right / up / back) are added to each
# corrected pose - e.g. OX=0.45 grips 0.45 m right of the bone axis the last miss reported (an air-grip test).
H=${1:-left}; NAME=$2; N=${3:-5}; WS=${WS:-897}; EF=${EF:-85}; EU=${EU:-520}
T="/c/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/tools"
LOG="$T/../../BinariesVR/tfocvr.log"
cd "$T"
cx=; cy=; cz=
for i in $(seq 1 $N); do
  line=$(bash vrcmd.sh "near 40 $NAME 1" 8 2>&1 | grep -E "near: +[0-9.]+ m" | head -1)
  [ -n "$line" ] || { echo "no $NAME"; exit 1; }
  read -r m deg up <<<"$(echo "$line" | awk '{print $3, $5, $7}')"
  read -r x y z ok <<<"$(awk -v m="$m" -v deg="$deg" -v up="$up" -v ws="$WS" -v dz="${DZ:-0}" -v dy="${DY:-0}" -v ef="$EF" -v eu="$EU" -v ns="${NS:-660}" 'BEGIN{
    r=deg*3.14159265/180; d3=m*ns; uu=up*ns; hd=sqrt(d3*d3>uu*uu ? d3*d3-uu*uu : 0);
    f=cos(r)*hd-ef; s=sin(r)*hd; u=uu-eu; x=s/ws; y=u/ws+dy; z=-f/ws+dz; L=sqrt(x*x+y*y+z*z);
    printf "%.2f %.2f %.2f %d", x, y, z, (L<1.7 && f>0.15*ws) ? 1 : 0 }')"
  if [ "$ok" != 1 ]; then
    echo "try $i: $NAME $m m out of reach, stepping closer"
    bash vrcmd.sh "goto $NAME ${GOTO:-2.6}; wait 200; face $NAME; wait 150" 12 >/dev/null 2>&1; cx=; continue
  fi
  [ -n "$cx" ] && { x=$cx; y=$cy; z=$cz; }
  echo "try $i: $NAME $m m $deg deg -> hand $x $y $z"
  n0=$(wc -l < "$LOG")
  KEEP= bash "$(dirname "$0")/grabat.sh" "$H" $x $y $z "${HOLD:-1.5}"
  new=$(tail -n +$((n0 + 1)) "$LOG")
  echo "$new" | grep -E "pull: $H grip at enemy|grabbed .* by its" | cut -c16-260
  echo "$new" | grep -q "grabbed .* by its" && exit 0
  ax=$(echo "$new" | grep -E "pull: $H grip at enemy" | grep -v "bone '-'" | grep -o "axis [-0-9.]* fwd [-0-9.]* right [-0-9.]* up" | head -1)
  [ -n "$ax" ] || { cx=; continue; }
  read -r F R U <<<"$(echo "$ax" | awk '{print $2, $4, $6}')"
  read -r cx cy cz <<<"$(awk -v x="$x" -v y="$y" -v z="$z" -v f="$F" -v r="$R" -v u="$U" -v ox="${OX:-0}" -v oy="${OY:-0}" -v oz="${OZ:-0}" 'BEGIN{printf "%.2f %.2f %.2f", x+r+ox, y+u+oy, z-f+oz}')"
done
echo "gave up"; exit 1
