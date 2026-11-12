#!/bin/bash
# vrch4.sh: a fresh chapter IV (L03a, Cliffjumper) at the Shore Access Tunnel (the car-sized tunnel into the sewers
# hub, a white-blue half circle round its mouth) - the game must be at the title menu (vrstart.sh --no-load).
# Title -> Campaign -> chapter IV -> the "erases the last checkpoint" warning (the saves are backed up by vrstart and
# restored by vrstop) -> the dropship intro -> the jump (A) -> teleports along the shore (robot form; a vehicle's
# rigid body puts it back) to the tunnel's room, facing the tunnel. Skips the shore's Kismet (Touch volumes), so the
# game's transform lock there stays: it is undone with setbits (_TransformingEnabled). Takes ~4 min: run it in two
# calls if the first times out (it skips what is done).
T="$(dirname "$0")"
LOG="$T/../../BinariesVR/tfocvr.log"
st() { timeout 40 bash "$T/vrcmd.sh" "state" 20 2>/dev/null; }
if ! st | grep -q "L03a_"; then
    for i in $(seq 1 90); do sleep 1; grep -q "xr running 1" "$LOG" 2>/dev/null && break; done
    bash "$T/vrcmd.sh" "kismet 1" 10 >/dev/null 2>&1
    for i in $(seq 1 60); do grep -q "TnSeqAct_OpenFrontEnd" "$LOG" && break; sleep 1; done
    sleep 6
    # Campaign -> chapter select (I highlighted) -> IV -> the warning's Continue
    bash "$T/vrcmd.sh" "press A 200; wait 6000; press RIGHT 200; wait 1500; press RIGHT 200; wait 1500; press RIGHT 200; wait 2500; press A 200; wait 4000; press A 200; wait 500" 30 >/dev/null 2>&1
    for i in $(seq 1 30); do sleep 5; st | grep -q "L03a_" && break; done
fi
st | grep -q "L03a_" || { echo "not in the level"; exit 1; }
# the dropship intro waits for the jump ("PressJump" "L03_InteractText_CliffDive")
if ! grep -q "L03a_EyeOfTheStorm_OBJ2" "$LOG"; then
    for i in $(seq 1 40); do grep -q "L03_InteractText_CliffDive" "$LOG" && break; sleep 3; done
    sleep 2
    for i in 1 2 3; do
        bash "$T/vrcmd.sh" "press A 300" >/dev/null 2>&1
        sleep 8
        grep -q "L03a_EyeOfTheStorm_OBJ2" "$LOG" && break
    done
    for i in $(seq 1 20); do sleep 3; st | grep -q "first person 1, scene 0" && break; done
fi
# along the shore to the tunnel's room (the straight line is blocked), then face the tunnel
bash "$T/vrcmd.sh" "tp -70000 3500 5000; wait 6000; tp -65536 8624 3500; wait 1500; tp -61901 8714 3300; wait 1500; tp -58136 9392 3350; wait 1500; tp -53838 10241 3400; wait 1500; face -85d" 30 >/dev/null 2>&1
PAWN=$(st | grep -o "state: pawn [0-9A-F]*" | awk '{print $3}')
[ -n "$PAWN" ] && bash "$T/vrcmd.sh" "setbits $(printf '%X' $((0x$PAWN + 0x5D0))) 20" >/dev/null 2>&1
bash "$T/vrcmd.sh" "pos" | grep "pos:"
