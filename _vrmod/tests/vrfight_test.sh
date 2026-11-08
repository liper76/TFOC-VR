#!/bin/bash
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
FIX=$(mktemp -d)
trap 'rm -f "$FIX/vrfight.sh" "$FIX/vrcmd.sh" "$FIX/vraim.sh" "$FIX/calls" "$FIX/output" "$FIX/vrdrive.sh"; rmdir "$FIX"' EXIT
cp "$ROOT/tools/vrfight.sh" "$FIX/vrfight.sh"
cat > "$FIX/vrcmd.sh" <<'STUB'
case "$1" in
near*)
    if [ "$CASE" = empty ]; then
        echo '[fake] near: 0 within 40 m'; exit
    fi
    echo '[fake] near: 10.0 m +0 deg +0 up 123 TnHtnAiPawn TnHtnAiPawn_1 health 100'
    if [ "$CASE" = near_timeout ]; then echo '(timeout: partial)'; exit; fi
    if [ "$CASE" = near_incomplete ]; then exit; fi
    echo '[fake] near: 1 within 40 m'
    [ "$CASE" != near_failed ] || exit 124;;
*CachedTeamNum*)
    case "$CASE" in
    team_failed) echo 'CachedTeamNum ByteProperty = 1'; exit 2;;
    missing_team) echo 'props: 0 shown';;
    team_timeout) echo 'CachedTeamNum ByteProperty = 1'; echo '(timeout: partial)';;
    bad_team) echo 'CachedTeamNum ByteProperty = unknown';;
    allies) echo 'CachedTeamNum ByteProperty = 0';;
    *) echo 'CachedTeamNum ByteProperty = 1';;
    esac;;
*Location*) echo 'Actor.Location StructProperty = (100 200 300 | test'; [ "$CASE" != location_failed ] || exit 124;;
state) echo 'health 200'; [ "$CASE" != state_failed ] || exit 124;;
esac
STUB
cat > "$FIX/vraim.sh" <<'STUB'
echo "$1" >> "$(dirname "$0")/calls"
if [ "$1" != --reset ] && [ "$CASE" = aim_failed ]; then exit 124; fi
STUB
cat > "$FIX/vrdrive.sh" <<'STUB'
echo 'not there after 2 steps'
[ "$CASE" != drive_failed ] || exit 124
exit 4
STUB
check() {
    export CASE=$1
    expected=$2; fires=$3
    : > "$FIX/calls"
    result=0
    bash "$FIX/vrfight.sh" 40 1 10 > "$FIX/output" 2>&1 || result=$?
    [ "$result" = "$expected" ] || { cat "$FIX/output"; echo "$CASE: wrong exit $result"; exit 1; }
    actual=$(grep -c '^TnHtnAiPawn_1$' "$FIX/calls" || true)
    [ "$actual" = "$fires" ]
    [ "$(tail -1 "$FIX/calls")" = --reset ]
    echo "$CASE: passed (exit $result, bursts $actual)"
}
check near_timeout 2 0
check near_incomplete 2 0
check missing_team 2 0
check team_timeout 2 0
check bad_team 2 0
check empty 0 0
check allies 0 0
check enemy 4 1
check near_failed 2 0
check team_failed 2 0
check aim_failed 2 1
check state_failed 2 1
export CLOSE=5
check location_failed 2 0
check drive_failed 2 0
check drive_exhausted 4 1
