#!/bin/bash
# vrdrive.sh <x> <y> [near m] [max steps]: drives (or walks) the player towards a map point in short pushes - faces it,
# stick forward 700 ms, reads the place; when a push gains less than 1 m it backs up and tries 45 degrees to the left
# or right (alternating) for one push - after first trying a running jump (low cover). Stops within <near> m (default 4) or after <max steps> (default 25).
# Prints the place after each push and any kismet lines. Vehicles need a forward right controller in MockXR (the
# vehicle steers towards the right hand's aim): vraim.sh --reset then right_aim_pose straight ahead is written here.
T="$(dirname "$0")"
P="/c/Games/Transformers - War for Cybertron/_vrmod/tools/mockxr/mockxr_pose.txt"
[ -n "$2" ] || { echo "usage: vrdrive.sh <x> <y> [near m] [max steps]"; exit 1; }
X=$1; Y=$2; NEAR=$(awk -v m="${3:-4}" 'BEGIN { print m * 100 }'); MAX=${4:-25}
printf 'head 0 0 0 0 0\nright_aim_pose 0.2 -0.3 -0.3 0 0 0\n' > "$P" || exit $?
where() { echo "$1" | sed -n 's/.*state: at \([-0-9.]*\) \([-0-9.]*\) \([-0-9.]*\),.*/\1 \2 \3/p' | tail -1; }
validate_state() {
    [ -n "$me" ] || { echo "no place"; exit 1; }
    [ "$me" != "0 0 0" ] || { echo "no player pawn (dead?): stopped"; exit 2; }
}
run_command() {
    out=$(bash "$T/vrcmd.sh" "$1" 20)
    status=$?
    if [ "$status" -ne 0 ]; then printf '%s\n' "$out"; exit "$status"; fi
}
last=""; side=45
for i in $(seq 1 "$MAX"); do
    run_command "face $X $Y; stick LY 1 700; state"
    echo "$out" | grep -E "kismet:|died" | grep -v "ran ([0-9]*) \[muted" | cut -c1-200
    me=$(where "$out")
    [ -n "$me" ] || { echo "no place"; exit 1; }
    # no pawn (dead: the "mission failed" menu has the pad - stick and A would pick its items)
    [ "$me" = "0 0 0" ] && { echo "no player pawn (dead?): stopped"; exit 2; }
    d=$(awk -v a="$me" -v x="$X" -v y="$Y" 'BEGIN { split(a, p); printf "%d", sqrt((x - p[1]) ^ 2 + (y - p[2]) ^ 2) }')
    echo "step $i: at $me, $((d / 100)) m to go"
    [ "$d" -le "$NEAR" ] && { echo "arrived"; exit 0; }
    if [ -n "$last" ]; then
        moved=$(awk -v a="$me" -v b="$last" 'BEGIN { split(a, p); split(b, q); printf "%d", sqrt((p[1] - q[1]) ^ 2 + (p[2] - q[2]) ^ 2) }')
        if [ "$moved" -lt 100 ] && [ -z "$jumped" ]; then
            echo "stuck: jump forward"
            run_command "face $X $Y; stick LY 1 300; press A 30; stick LY 1 900"
            echo "$out" | grep -E "kismet:" | cut -c1-200
            jumped=1
            run_command "state"; me=$(where "$out"); validate_state
        elif [ "$moved" -lt 100 ]; then
            jumped=""
            yaw=$(echo "$out" | sed -n 's/.*body yaw \([-0-9.]*\),.*/\1/p' | tail -1)
            turn=$(awk -v y="$yaw" -v s="$side" 'BEGIN { printf "%.0f", y + s }')
            echo "stuck: back up, try ${turn}d"
            run_command "stick LY -1 700; face ${turn}d; stick LY 1 700"
            echo "$out" | grep -E "kismet:" | cut -c1-200
            side=$((-side))
            run_command "state"; me=$(where "$out"); validate_state
        fi
    fi
    last="$me"
done
echo "not there after $MAX steps"

exit 4
