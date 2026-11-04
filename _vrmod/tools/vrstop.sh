#!/bin/bash
# vrstop.sh [--keep-saves]: ends the test run - kills only the test game (its PID from vrstart.sh), puts the clean saves
# back (the first run's backup) and checks them, deletes the MockXR dumps, resets the MockXR pose file.
G="/c/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron"
M="/c/Games/Transformers - War for Cybertron/_vrmod/tools/mockxr"
PID=$(cat "$G/_vrmod/backup/test_pid" 2>/dev/null)
if [ -n "$PID" ] && tasklist | grep -q " $PID "; then taskkill //PID "$PID" //F > /dev/null && echo "killed $PID"; sleep 3; fi
rm -f "$G/_vrmod/backup/test_pid" "$G/BinariesVR/tfocvr_cmd.txt"
if [ "$1" != "--keep-saves" ]; then
    B=$(cat "$G/_vrmod/backup/test_saves" 2>/dev/null | tr -d '\r')
    if [ -n "$B" ] && [ -d "$(cygpath -u "$B")" ]; then
        B=$(cygpath -u "$B")
        cp -r "${B:?}"/. "$G/TransGame/SaveData/" && diff -r "$B" "$G/TransGame/SaveData" && echo "saves restored from $B"
        rm -f "$G/_vrmod/backup/test_saves"
    else
        echo "no clean save backup recorded"
    fi
fi
rm -f "${M:?}"/*.bmp
printf 'head 0 0 0 0 0\nright_aim_pose 0.2 -0.3 -0.3 0 0 0\n' > "$M/mockxr_pose.txt"
git -C "/c/Games/Transformers - War for Cybertron" checkout _vrmod/tools/mockxr/mockxr_pose.txt 2>/dev/null
echo "done"
