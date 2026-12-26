#!/bin/bash
# Bit-exact comparison: the same scripted run on two cores, on one thread. Compares picture and sound every 25 frames.
# usage: check.sh <core A> <core B> <game> [frames]    (needs dcbench next to this script; works with a software renderer)
cd "$(dirname "$0")" || exit 1; g=$3; N=${4:-2000}; t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
one(){ args=(); for ((f=240; f<N; f+=60)); do args+=(-i $f:0x8 -i $((f+6)):0); done; for ((f=1000; f<N; f+=50)); do args+=(-i $f:0x1 -i $((f+6)):0); done
 mkdir "$t/$2.d"; ./dcbench "$1" "$g" -d "$t/$2.d" -n "$N" -H 25 -o reicast_threaded_rendering=disabled "${args[@]}" >"$t/$2" 2>&1; }
one "$1" a & one "$2" b & wait
paste -d' ' <(grep ^hash "$t/a") <(grep ^hash "$t/b") | awk '{n++; v+=$3!=$8; a+=$5!=$10} END{printf "%d samples: %d pictures differ, %d sounds differ\n",n,v,a; exit !n||v||a}'
