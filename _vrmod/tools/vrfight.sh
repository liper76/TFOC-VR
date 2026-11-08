#!/bin/bash
# vrfight.sh [m] [rounds] [fire ms]: shoots the nearest enemy (AI pawn of team 1) within <m> metres (default 40) with
# vraim.sh (CLOSE=<m> walks nearer first), again and again until none is left or after <rounds> (default 12). Prints each target and the player's health.
T="$(dirname "$0")"
R=${1:-40}; MAX=${2:-12}; MS=${3:-1500}
last_target=""; last_health=""; stalled=0
for i in $(seq 1 "$MAX"); do
    command_status=0
    raw=$(bash "$T/vrcmd.sh" "near $R AiPawn 16" 30) || command_status=$?
    list=$(echo "$raw" | grep "near:")
    if [ "$command_status" -ne 0 ] || echo "$raw" | grep -q '(timeout:' || ! echo "$list" | grep -qE 'near: [0-9]+ within'; then
        echo "incomplete nearby response; stopped"
        bash "$T/vraim.sh" --reset >/dev/null
        exit 2
    fi
    if [ -z "$list" ] || echo "$list" | grep -q "near: no player"; then
        echo "no player pawn or missing nearby response; stopped"
        bash "$T/vraim.sh" --reset >/dev/null
        exit 2
    fi
    target=""
    for p in $(echo "$list" | grep -vE "health (-|0$)" | grep -o "Tn[A-Za-z]*AiPawn_[0-9]*"); do
        command_status=0
        team_raw=$(bash "$T/vrcmd.sh" "props $p CachedTeamNum" 20) || command_status=$?
        t=$(echo "$team_raw" | sed -n 's/.*CachedTeamNum ByteProperty = //p' | head -1)
        if [ "$command_status" -ne 0 ] || echo "$team_raw" | grep -q '(timeout:' || ! [[ "$t" =~ ^[0-9]+$ ]]; then
            echo "invalid team response for $p; stopped"
            bash "$T/vraim.sh" --reset >/dev/null
            exit 2
        fi
        [ "$t" = 1 ] && { target=$p; break; }
    done
    [ -n "$target" ] || { echo "no enemy within $R m"; bash "$T/vraim.sh" --reset >/dev/null; exit 0; }
    hp=$(echo "$list" | grep "$target " | sed -n 's/.*health \([0-9]*\).*/\1/p' | head -1)
    if [ "$target" = "$last_target" ] && [ -n "$hp" ] && [ -n "$last_health" ] && [ "$hp" -ge "$last_health" ]; then
        stalled=$((stalled + 1))
    else
        stalled=0
    fi
    if [ "$stalled" -ge 2 ]; then
        echo "no progress: $target health unchanged at $hp after 2 bursts; blocked or empty magazine"
        bash "$T/vraim.sh" --reset >/dev/null
        exit 3
    fi
    last_target=$target; last_health=$hp
    echo "round $i: $(echo "$list" | grep "$target " | cut -c16-130)"
    # CLOSE=<m>: a target farther than that is walked at first (2 vrdrive pushes): far ones hide behind cover
    d=$(echo "$list" | grep "$target " | awk '{print $3}' | head -1)
    if [ -n "$CLOSE" ] && awk -v d="$d" -v c="$CLOSE" 'BEGIN { exit !(d > c) }'; then
        location_status=0
        location_raw=$(bash "$T/vrcmd.sh" "props $target Location" 20) || location_status=$?
        xy=$(echo "$location_raw" | sed -n 's/.*Actor\.Location StructProperty = (\([-0-9.e+]*\) \([-0-9.e+]*\) .*/\1 \2/p' | head -1)
        if [ "$location_status" -ne 0 ] || [ -z "$xy" ]; then
            echo "$location_raw"
            echo "missing target location; stopped"
            bash "$T/vraim.sh" --reset >/dev/null
            exit 2
        fi
        drive_status=0
        drive_raw=$(bash "$T/vrdrive.sh" $xy "$CLOSE" 2) || drive_status=$?
        echo "$drive_raw" | grep -E "step|arrived|not there|no place|no player"
        if [ "$drive_status" -ne 0 ] && [ "$drive_status" -ne 4 ]; then
            echo "$drive_raw"
            bash "$T/vraim.sh" --reset >/dev/null
            exit 2
        fi
    fi
    aim_status=0
    aim_raw=$(bash "$T/vraim.sh" "$target" "$MS") || aim_status=$?
    if [ "$aim_status" -ne 0 ]; then
        echo "$aim_raw"
        echo "aim/fire command failed; stopped"
        bash "$T/vraim.sh" --reset >/dev/null
        exit 2
    fi
    echo "$aim_raw" | grep -E "kismet|died" | grep -v muted | cut -c1-200
    state_status=0
    state_raw=$(bash "$T/vrcmd.sh" "state" 20) || state_status=$?
    if [ "$state_status" -ne 0 ] || ! echo "$state_raw" | grep -qE "health [0-9]+"; then
        echo "$state_raw"
        echo "missing player state after firing; stopped"
        bash "$T/vraim.sh" --reset >/dev/null
        exit 2
    fi
    echo "$state_raw" | grep -oE "health [0-9]+" | head -1
done
bash "$T/vraim.sh" --reset >/dev/null
echo "enemies left after $MAX rounds"
exit 4
