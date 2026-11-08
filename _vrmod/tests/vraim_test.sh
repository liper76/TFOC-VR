#!/bin/bash
set -eu
T=$(cd "$(dirname "$0")/../tools" && pwd)
d=$(mktemp -d)
trap 'rm -f "$d/vraim.sh" "$d/vrcmd.sh" "$d/pose" "$d/out" "$d/count"; rmdir "$d"' EXIT
sed "s|^P=.*|P=\"$d/pose\"|" "$T/vraim.sh" > "$d/vraim.sh"
cat > "$d/vrcmd.sh" <<'FAKE'
#!/bin/bash
n=0; [ ! -f "$D/count" ] || read -r n < "$D/count"
n=$((n+1)); echo "$n" > "$D/count"
if [ "$n" = 1 ]; then
 echo 'state: at 1 2 3, test'
 echo 'Actor.Location StructProperty = (4 5 6 | test'
 exit "${FIRST:-0}"
fi
echo 'diagnostic without matching keywords'
exit "${FINAL:-0}"
FAKE
export D="$d"
check() {
 local expected=$1; shift
 local rc=0
 bash "$d/vraim.sh" "$@" > "$d/out" 2>&1 || rc=$?
 [ "$rc" = "$expected" ] || { cat "$d/out"; echo "expected $expected got $rc"; exit 1; }
}
export FIRST=7 FINAL=0
check 7 actor 150
[ ! -f "$d/pose" ]; [ "$(cat "$d/count")" = 1 ]
grep -q 'state: at' "$d/out"
rm -f "$d/count"
export FIRST=0 FINAL=9
check 9 actor 150
grep -q diagnostic "$d/out"
rm -f "$d/count"
export FINAL=0
check 0 actor
rm -f "$d/count" "$d/pose"
# A missing parent makes pose writes fail without touching real pose data.
sed "s|^P=.*|P=\"$d/missing/pose\"|" "$T/vraim.sh" > "$d/vraim.sh"
check 1 actor
[ "$(cat "$d/count")" = 1 ]
check 1 --reset
echo 'vraim tests passed'
