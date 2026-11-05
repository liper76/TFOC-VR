#!/bin/bash
# vrch2.sh: a fresh chapter II (L02a) with the HeavyPistol in the right hand - the game must be at the title menu
# (vrstart.sh --no-load). Title -> Campaign -> chapter II -> the "erases the last checkpoint" warning (the saves are
# backed up by vrstart and restored by vrstop) -> the level -> walk to TnWalkToLocationActor_7776 (the pickup scene)
# -> the right grip takes the gun, as a VR player does. Takes ~2.5 min: run it in two calls if the first times out
# (it skips what is done).
T="$(dirname "$0")"
LOG="$T/../../BinariesVR/tfocvr.log"
st() { timeout 40 bash "$T/vrcmd.sh" "state" 20 2>/dev/null | grep "state: first"; }
if ! st | grep -q "first person 1"; then
    # the title menu as vrstart.sh finds it: the XR session, then the front end's Kismet action, 6 s more
    for i in $(seq 1 90); do sleep 1; grep -q "xr running 1" "$LOG" 2>/dev/null && break; done
    bash "$T/vrcmd.sh" "kismet 1" 10 >/dev/null 2>&1
    for i in $(seq 1 60); do grep -q "TnSeqAct_OpenFrontEnd" "$LOG" && break; sleep 1; done
    sleep 6
    # Campaign (highlighted) -> chapter select (I highlighted) -> II -> the warning's Continue
    bash "$T/vrcmd.sh" "press A 200; wait 6000; press RIGHT 200; wait 2500; press A 200; wait 4000; press A 200; wait 500" 30 >/dev/null 2>&1
    for i in $(seq 1 12); do sleep 5; st | grep -q "first person 1" && break; done
fi
st | grep -q "first person 1" || { echo "not in the level"; exit 1; }
if ! st | grep -q 'in hand "TnWeapon'; then
    bash "$T/vrdrive.sh" -78336 -75264 2 2>&1 | tail -1
    for i in $(seq 1 10); do sleep 3; grep -q "HudText_PickupGun" "$LOG" && break; done
    sleep 1
    bash "$T/vrpose.sh" "right_grip 1" 800 >/dev/null
    sleep 12
fi
st
