#!/bin/bash
# vrfight.sh [m] [rounds] [fire ms]: shoots the nearest enemy (AI pawn of team 1) within <m> metres (default 40) with
# vraim.sh (CLOSE=<m> walks nearer first), again and again until none is left or after <rounds> (default 12). Prints each target and the player's health.
T="$(dirname "$0")"
R=${1:-40}; MAX=${2:-12}; MS=${3:-1500}
for i in $(seq 1 "$MAX"); do
    list=$(bash "$T/vrcmd.sh" "near $R AiPawn 16" 30 | grep "near:")
    target=""
    for p in $(echo "$list" | grep -vE "health (-|0$)" | grep -o "Tn[A-Za-z]*AiPawn_[0-9]*"); do
        t=$(bash "$T/vrcmd.sh" "props $p CachedTeamNum" 20 | sed -n 's/.*CachedTeamNum ByteProperty = //p' | head -1)
        [ "$t" = 1 ] && { target=$p; break; }
    done
    [ -n "$target" ] || { echo "no enemy within $R m"; bash "$T/vraim.sh" --reset >/dev/null; exit 0; }
    echo "round $i: $(echo "$list" | grep "$target " | cut -c16-130)"
    # CLOSE=<m>: a target farther than that is walked at first (2 vrdrive pushes): far ones hide behind cover
    d=$(echo "$list" | grep "$target " | awk '{print $3}' | head -1)
    if [ -n "$CLOSE" ] && awk -v d="$d" -v c="$CLOSE" 'BEGIN { exit !(d > c) }'; then
        xy=$(bash "$T/vrcmd.sh" "props $target Location" 20 | sed -n 's/.*Actor\.Location StructProperty = (\([-0-9.e+]*\) \([-0-9.e+]*\) .*/ /p' | head -1)
        [ -n "$xy" ] && bash "$T/vrdrive.sh" $xy "$CLOSE" 2 | grep -E "step" | tail -1
    fi
    bash "$T/vraim.sh" "$target" "$MS" | grep -E "kismet|died" | grep -v muted | cut -c1-200
    bash "$T/vrcmd.sh" "state" 20 | grep -oE "health [0-9]+" | head -1
done
bash "$T/vraim.sh" --reset >/dev/null
echo "enemies left after $MAX rounds"
