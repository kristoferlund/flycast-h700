#!/bin/bash
# Speed of several cores, in turns, from a save state. Run it on the handheld, without the launcher drawing.
# usage: ab.sh <game> <state> <frames> <rounds> <core>...    make a state with: dcbench <core> <game> -n 1701 -S 1700:scene.state
cd "$(dirname "$0")" || exit 1; g=$1 st=$2 N=$3 R=$4; shift 4
for ((r=0; r<R; r++)); do for c; do echo "$c $(./dcbench "$c" "$g" -L "$st" -w 60 -n "$N" 2>&1 | grep RESULT)"; done; done
