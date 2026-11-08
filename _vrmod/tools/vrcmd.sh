#!/bin/bash
# vrcmd.sh "<cmd>; <cmd>; ..." [timeout s] [all]: runs debug commands (debug.cpp) in the test game and prints the log
# lines written meanwhile (without the frame / fps noise unless "all"). Examples:
#   vrcmd.sh "state"                      the player: level, place, yaw, health, weapon, objective
#   vrcmd.sh "near 15"                    movable actors within 15 m (bearing: + = right of the body)
#   vrcmd.sh "near 40 Pawn"               ... whose class or name contains Pawn
#   vrcmd.sh "goto TnInteractFuseBox_557 1.5; wait 1000; state"
#   vrcmd.sh "step 3; face 90d; press A 200"
#   vrcmd.sh "wait 5000" 10               just watch the log (kismet: ... lines) for 5 s
G="/c/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron"
L="$G/BinariesVR/tfocvr.log"
C="$G/BinariesVR/tfocvr_cmd.txt"
TO=${2:-60}
[ -r "$L" ] || { echo "no readable game log; command not sent"; exit 2; }
n=$(wc -l < "$L")
if ! { printf '%s\n' "$1" | tr ';' '\n' | sed 's/^ *//' > "$C.tmp" && mv -f "$C.tmp" "$C"; }; then
    echo "could not write game command; stopped"
    exit 2
fi
for i in $(seq 1 $((TO * 4))); do
    sleep 0.25
    tail -n +$((n + 1)) "$L" | grep -q "debug: script done" && break
done
if [ "$3" = "all" ]; then tail -n +$((n + 1)) "$L"
else tail -n +$((n + 1)) "$L" | grep -vE "\] (frame: hitch|fps: |camera: pair |camera: aim hits|watchdog: |camera: Get|  ret \+)"; fi
if ! tail -n +$((n + 1)) "$L" | grep -q "debug: script done"; then
    echo "(timeout: the script is not done)"
    exit 124
fi
exit 0
