#!/bin/bash
# vrfollow.sh [rounds] [steps]: follows the objective - each round reads the objective marker the HUD shows
# (`markers`, "shown TnObjectiveMarkerTypeObjective") and drives there with vrdrive.sh (<steps> pushes, default 8). When the player already stands at
# it (or no new marker comes), it boosts forward (LT + stick for 2.5 s: the BoostDestroy prompts want obstacles rammed).
# Stops after <rounds> (default 6), when no marker is active or when the player has no pawn (dead).
T="$(dirname "$0")"
MAX=${1:-6}; STEPS=${2:-8}
last=""
for i in $(seq 1 "$MAX"); do
    m=$(bash "$T/vrcmd.sh" "markers" 20 | grep "markers: shown TnObjectiveMarkerTypeObjective " | head -1)
    [ -n "$m" ] || { echo "no active marker"; exit 0; }
    name=$(echo "$m" | grep -oE "TnObjectiveMarkerTypeObjective [A-Za-z_0-9]+" | cut -d" " -f2)
    xy=$(echo "$m" | sed -n 's/.* at \([-0-9]*\) \([-0-9]*\) .*/\1 \2/p')
    echo "round $i: $name at $xy"
    if [ "$name" = "$last" ]; then
        echo "same marker: boost at it"
        bash "$T/vrcmd.sh" "face $xy; pad 0 1 0 0 1 0 2500; state" 20 | grep -E "kismet:|state: at" | grep -vE "muted|AiMove|AiShoot" | cut -c1-200
    fi
    bash "$T/vrdrive.sh" $xy 6 "$STEPS" | grep -vE "AiMoveToActor|AiShootAt"
    [ "${PIPESTATUS[0]}" = 2 ] && exit 2
    last=$name
done
