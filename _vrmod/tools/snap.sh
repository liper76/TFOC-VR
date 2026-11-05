#!/bin/bash
# snap.sh <out.png> [size]: waits for the next MockXR eye dump and converts it
M="/c/Games/Transformers - War for Cybertron/_vrmod/tools/mockxr"
old=$(ls -t "$M"/*_${3:-eye0}.bmp 2>/dev/null | head -1)
for i in $(seq 1 40); do f=$(ls -t "$M"/*_${3:-eye0}.bmp | head -1); [ "$f" != "$old" ] && break; sleep 0.5; done
sleep 0.5; w=$(cygpath -w "$f")
powershell -NoProfile -Command "& { \$s = Get-Content -Raw '$(cygpath -m "$(dirname "$0")")/topng.ps1'; \$f = [ScriptBlock]::Create(\$s); & \$f '$w' '$1' ${2:-800} }" 2>&1 | head -2
ls -t "${M:?}"/*.bmp | tail -n +11 | while read -r g; do rm -f "$g"; done
echo "snap $f"
