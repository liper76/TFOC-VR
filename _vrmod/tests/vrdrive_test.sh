#!/bin/bash
set -eu
T=$(cd "$(dirname "$0")/../tools" && pwd)
d=$(mktemp -d)
trap 'rm -f "$d/vrdrive.sh" "$d/vrcmd.sh" "$d/pose" "$d/count" "$d/out"; rmdir "$d"' EXIT
sed "s|^P=.*|P=\"$d/pose\"|" "$T/vrdrive.sh" > "$d/vrdrive.sh"
cat > "$d/vrcmd.sh" <<'FAKE'
n=0; [ ! -f "$D/count" ] || read -r n < "$D/count"
n=$((n+1)); echo "$n" > "$D/count"
if [ "$n" = "${BAD_AT:-0}" ]; then
 [ "${INVALID:-0}" = 1 ] || echo 'state: at 1 2 3, body yaw 0,'
 echo diagnostic
 exit "${FAIL:-7}"
fi
echo 'state: at 1 2 3, body yaw 0,'
FAKE
export D="$d"
check() {
 local expected=$1 calls=$2; shift 2
 rm -f "$d/count"
 local rc=0
 bash "$d/vrdrive.sh" "$@" > "$d/out" 2>&1 || rc=$?
 [ "$rc" = "$expected" ] && [ "$(cat "$d/count")" = "$calls" ] || { cat "$d/out"; echo "expected $expected/$calls got $rc/$(cat "$d/count")"; exit 1; }
}
export BAD_AT=1 FAIL=7 INVALID=0
check 7 1 1 2 4 4
export BAD_AT=0
check 0 1 1 2 4 4
check 4 1 10000 10000 4 1
# First two pushes are stationary, followed by jump and recovery state.
export BAD_AT=3
check 7 3 10000 10000 4 4
export BAD_AT=4
check 7 4 10000 10000 4 4
export FAIL=0 INVALID=1
check 1 4 10000 10000 4 4
# After the jump, the third stationary push triggers backup and its state read.
export BAD_AT=7 FAIL=8 INVALID=0
check 8 7 10000 10000 4 4
echo 'vrdrive tests passed'
