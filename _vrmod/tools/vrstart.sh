#!/bin/bash
# vrstart.sh [--no-load] [--from saves_X]: a MockXR test run. Backs up the saves (run_test.ps1), starts BinariesVR\TFOC.exe off screen,
# at the title menu goes to Campaign > Continue (the last checkpoint) and returns once the player is in first person.
# Prints the game's PID and the save backup; both are kept in _vrmod/backup/test_pid and test_saves for vrstop.sh.
# --from saves_X: the game starts on that _vrmod/backup folder's save (test_start_save.ps1); the current saves are
# backed up first and vrstop.sh puts them back (e.g. saves_20261115_192057: L03b, Jazz, for car tests).
G="/c/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron"
L="$G/BinariesVR/tfocvr.log"
C="$G/BinariesVR/tfocvr_cmd.txt"
T="$G/_vrmod/tools"
if tasklist | grep -qi "^TFOC.exe"; then echo "TFOC is already running"; exit 1; fi
mkdir -p "$G/_vrmod/backup"
OUT="$G/_vrmod/backup/test_start.out"
# (output to a file: the game must not inherit this shell's pipes, or the call would last as long as the game)
NOLOAD=""; FROM=""
while [ $# -gt 0 ]; do case "$1" in --no-load) NOLOAD=1;; --from) FROM="$2"; shift;; esac; shift; done
if [ -n "$FROM" ]; then
    powershell -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "$T/test_start_save.ps1")" -From "$FROM" > "$OUT" 2>&1
else
    powershell -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "$T/run_test.ps1")" -NoContinue > "$OUT" 2>&1
fi
cat "$OUT"
PID=$(grep -o 'pid [0-9]*' "$OUT" | grep -o '[0-9]*')
BAK=$(sed -n 's/.*saves backed up to //p' "$OUT" | tr -d '\r')
[ -n "$PID" ] || { echo "no PID"; exit 1; }
echo "$PID" > "$G/_vrmod/backup/test_pid"
# the first run's backup is the clean one: later runs must not replace it
[ -s "$G/_vrmod/backup/test_saves" ] || echo "$BAK" > "$G/_vrmod/backup/test_saves"
echo "clean saves: $(cat "$G/_vrmod/backup/test_saves")"
[ -n "$NOLOAD" ] && exit 0
# the title menu: the Kismet log on once the XR session runs; the front end is open when its Kismet action has run
for i in $(seq 1 90); do sleep 1; grep -q "xr running 1" "$L" 2>/dev/null && break; done
printf 'kismet 1\n' > "$C"
for i in $(seq 1 60); do sleep 1; grep -q "TnSeqAct_OpenFrontEnd" "$L" && break; done
sleep 6
# (the menu remembers Campaign: up = Continue)
printf 'press UP 200\nwait 1000\npress A 200\n' > "$C"
for i in $(seq 1 150); do
    sleep 1
    if grep -q "first person on" "$L"; then echo "in game"; grep "first person on" "$L" | tail -1; exit 0; fi
    tasklist | grep -q "$PID" || { echo "the game ended"; tail -20 "$L"; exit 1; }
done
echo "no first person after 150 s"; tail -15 "$L"; exit 1
