#!/bin/bash
# 45 s of random save states, loads, resets and reloads for each seed, then a clean exit.
# usage: stress.sh <core> <game> <seed>...    PARSER=disabled turns the parser thread off
cd "$(dirname "$0")" || exit 1; core=$1; g=$2; shift 2; t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
for s; do ( mkdir "$t/$s.d"; r=$(timeout -k 5 120 ./dcbench "$core" "$g" -d "$t/$s.d" -n 100 -X "$s" -o reicast_vblank_pacing=enabled \
 -o "reicast_threaded_parsing=${PARSER:-enabled}" 2>&1 | grep STRESS); echo "seed $s: ${r:-FAILED}" ) & done | sort | tee "$t/r"; ! grep -q FAILED "$t/r"
