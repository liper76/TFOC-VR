#!/bin/bash
set -eu
T=$(cd "$(dirname "$0")/../tools" && pwd)
d=$(mktemp -d)
trap 'rm -f "$d/vrcmd.sh" "$d/out" "$d/BinariesVR/tfocvr.log" "$d/BinariesVR/tfocvr_cmd.txt" "$d/BinariesVR/tfocvr_cmd.txt.tmp"; rmdir "$d/BinariesVR" "$d"' EXIT
mkdir "$d/BinariesVR"
sed "s|^G=.*|G=\"$d\"|" "$T/vrcmd.sh" > "$d/vrcmd.sh"
check() {
 local expected=$1 timeout=$2 rc=0
 bash "$d/vrcmd.sh" state "$timeout" > "$d/out" 2>&1 || rc=$?
 [ "$rc" = "$expected" ] || { cat "$d/out"; echo "expected $expected got $rc"; exit 1; }
}
check 2 0
[ ! -e "$d/BinariesVR/tfocvr_cmd.txt" ]
: > "$d/BinariesVR/tfocvr.log"
check 124 0
grep -q '(timeout:' "$d/out"
rm -f "$d/BinariesVR/tfocvr_cmd.txt"
# Simulate completion only after the command file is published.
(
 for i in $(seq 1 100); do
  if [ -f "$d/BinariesVR/tfocvr_cmd.txt" ]; then
   printf 'state: health 200\ndebug: script done\n' >> "$d/BinariesVR/tfocvr.log"
   exit 0
  fi
  sleep 0.05
 done
 exit 1
) &
worker=$!
check 0 10
wait "$worker"
grep -q 'health 200' "$d/out"
echo 'vrcmd tests passed'
