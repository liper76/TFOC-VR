#!/bin/bash
# vr_autotest.sh: Automated VR-player regression suite via MockXR.
# Runs real VR player actions (head/hand poses, grip lever pull, melee swing, hand swap, damage vignette)
# and prints a structured PASS/FAIL report. Always restores original saves via vrstop.sh.
set -u
T="/c/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/tools"
M="/c/Games/Transformers - War for Cybertron/_vrmod/tools/mockxr"
PASS=0
FAIL=0

check() {
    local name="$1"
    local log="$2"
    local pat="$3"
    if echo "$log" | grep -qE "$pat"; then
        echo "[PASS] $name"
        PASS=$((PASS + 1))
    else
        echo "[FAIL] $name (missing: $pat)"
        FAIL=$((FAIL + 1))
    fi
}

echo "=========================================="
echo " TFOC-VR Automated VR Player Test Suite"
echo "=========================================="

# --- SUITE 1: Swindle (Continue save) ---
echo ""
echo "--- Suite 1: IK, Damage Vignette, Melee, Hand Swap ---"
L="/c/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/BinariesVR/tfocvr.log"
if "$T/vrstart.sh" > /tmp/vr_s1_start.log 2>&1; then
    S1=$("$T/vrcmd.sh" "wait 3000; state" 20)
    check "First-person boot & Swindle IK bind-pose" "$S1" "bind ok"
    PAWN=$(echo "$S1" | tr -d '\r' | sed -n 's/.*state: pawn \([0-9A-Fa-f]*\) .*/\1/p' | tail -1)
    for _retry in 1 2 3; do
        [ -n "$PAWN" ] && [ "$PAWN" != "00000000" ] && break
        S1_R=$("$T/vrcmd.sh" "wait 1500; state" 15)
        PAWN=$(echo "$S1_R" | tr -d '\r' | sed -n 's/.*state: pawn \([0-9A-Fa-f]*\) .*/\1/p' | tail -1)
    done
    if [ -z "$PAWN" ] || [ "$PAWN" = "00000000" ]; then PAWN=$(grep "state: pawn " "$L" | tr -d '\r' | grep -v "pawn 00000000" | sed -n 's/.*state: pawn \([0-9A-Fa-f]*\) .*/\1/p' | tail -1); fi

    # Damage hit & low-health eye vignette (while on live pawn)
    if [ -n "$PAWN" ]; then
        ADDR=$(printf "%X" $((0x$PAWN + 0x350)))
        echo "  [info] PAWN=$PAWN health_addr=$ADDR"
        POKE_OUT=$("$T/vrcmd.sh" "poke $ADDR 42200000; wait 1200; poke $ADDR 43480000; wait 800" 15)
        echo "$POKE_OUT" | grep -E "debug:|camera:" | sed 's/^/  [poke] /'
    else
        echo "  [warn] PAWN not found in state output"
    fi

    # Physical VR melee swing via MockXR vel_right
    "$T/vrpose.sh" "vel_right 0 0 -4.5" 300 "wait 500" > /dev/null

    # Hand swap (Y -> game B)
    "$T/vrcmd.sh" "press B 200; wait 1500; press B 200; wait 1500" 20 > /dev/null

    # 3D T.E.C.H. Holograms (both pockets filled -> idle 3D holos -> hover/grab/arm)
    "$T/vrcmd.sh" "tech fake 3; wait 600" 10 > /dev/null
    printf 'head 0 0 0 0 0\nleft_grip_pose -0.22 -0.60 -0.16 0 0 0\nleft_aim_pose -0.22 -0.60 -0.16 0 0 0\nright_aim_pose 0.25 -0.30 -0.35 0 0 0\nleft_grip 1.0\n' > "$M/mockxr_pose.txt"
    "$T/vrcmd.sh" "wait 500" 10 > /dev/null
    printf 'head 0 0 0 0 0\nleft_grip_pose -0.15 -0.25 -0.35 0 0 0\nleft_aim_pose -0.15 -0.25 -0.35 0 0 0\nright_aim_pose 0.25 -0.30 -0.35 0 0 0\nleft_grip 1.0\nleft_trigger 1.0\n' > "$M/mockxr_pose.txt"
    "$T/vrcmd.sh" "wait 600; tech fake 0" 10 > /dev/null
    : > "$M/mockxr_pose.txt"

    LOG1=$(cat "$L")
    check "Damage hit & haptics trigger" "$LOG1" "camera: damage taken"
    check "Eye-level low-health vignette ON" "$LOG1" "low-health eye vignette on"
    check "Eye-level low-health vignette OFF on heal" "$LOG1" "low-health eye vignette off"
    check "Physical VR melee swing detected" "$LOG1" "vr: melee swing"
    check "Left-hand mirror on Y swap" "$LOG1" "mirrored from the right hand"
    check "3D T.E.C.H. hologram renderer active" "$LOG1" "vr: 3D T\.E\.C\.H\. hologram renderer active"
    check "3D T.E.C.H. pocket grab & arm" "$LOG1" "T\.E\.C\.H\..*(armed|taken)"
    check "VR prompt adaptation hooks installed" "$LOG1" "gfx: VR prompt adaptation hooks installed \(SetVariable ok, Invoke ok\)"

    "$T/vrstop.sh" > /dev/null 2>&1
else
    echo "[FAIL] Suite 1 failed to start"
    FAIL=$((FAIL + 1))
    "$T/vrstop.sh" > /dev/null 2>&1
fi

# --- SUITE 2: OBJ06 Pure VR Lever Grab & Pull ---
echo ""
echo "--- Suite 2: Pure VR Lever Grab & Pull (OBJ06) ---"
if "$T/vrstart.sh" --from saves_20261108_221857 > /tmp/vr_s2_start.log 2>&1; then
    "$T/vrcmd.sh" "wait 7000; goto TnInteractLever_4173 1.2; wait 1500" 25 > /dev/null
    printf 'head 0 0 0 0 0\nleft_grip_pose 0.0 -0.35 -0.55 0 0 0\nleft_aim_pose 0.0 -0.35 -0.55 0 0 0\nright_aim_pose 0.2 -0.3 -0.3 0 0 0\nleft_grip 1.0\n' > "$M/mockxr_pose.txt"
    S2_GRAB=$("$T/vrcmd.sh" "wait 2500" 15)
    printf 'head 0 0 0 0 0\nleft_grip_pose 0.0 -0.55 -0.20 0 0 0\nleft_aim_pose 0.0 -0.55 -0.20 0 0 0\nright_aim_pose 0.2 -0.3 -0.3 0 0 0\nleft_grip 1.0\n' > "$M/mockxr_pose.txt"
    S2_PULL=$("$T/vrcmd.sh" "wait 3500" 15)
    S2="$S2_GRAB"$'\n'"$S2_PULL"
    check "Lever grabbed by hand with zero buttons" "$S2" "native pull .* started"
    check "Lever pulled to completion (4/4)" "$S2" "the lever at 4/4"
    check "Post-lever scripted view stays 1st-person" "$S2" "still the player's own eyes"
    "$T/vrstop.sh" > /dev/null 2>&1
else
    echo "[FAIL] Suite 2 failed to start"
    FAIL=$((FAIL + 1))
    "$T/vrstop.sh" > /dev/null 2>&1
fi

echo ""
echo "=========================================="
echo " RESULT: $PASS PASSED, $FAIL FAILED"
echo "=========================================="
[ "$FAIL" -eq 0 ]
