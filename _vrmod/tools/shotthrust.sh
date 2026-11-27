#!/bin/bash
# shotthrust.sh <out.png (windows path)> [delay s after start] [hold s] : thrust, then request a MockXR dump mid-hold
OUT=$1; D=${2:-1.3}; HOLD=${3:-2.5}
M="/c/Games/Transformers - War for Cybertron/_vrmod/tools/mockxr"
bash "$(dirname "$0")/thrust.sh" none $HOLD &
sleep $D; touch "$M/mockxr_dump.txt"
bash "/c/Program Files (x86)/Steam/steamapps/common/Transformers Fall of Cybertron/_vrmod/tools/snap.sh" "$OUT" 1000
wait
