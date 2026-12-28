#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")"
tmp=$(mktemp -d)
cleanup() {
    rm -f "$tmp/cdsp.o" "$tmp/rpc.o" "$tmp/host" "$tmp/compare" "$tmp/idle" "$tmp/host.o" "$tmp/idle.o" "$tmp/compare.o"
    rm -f "$tmp/glink.o" "$tmp/sleep.o" "$tmp/sleep"
    rmdir "$tmp"
}
trap cleanup EXIT
cdsp=../../stage1-kc/native-cdsp
display=../../stage1-kc/native-display
flags=(-g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all -I"$cdsp" -I"$display")
clang "${flags[@]}" -c "$cdsp/X1ECdspCore.c" -o "$tmp/cdsp.o"
clang "${flags[@]}" -c "$display/X1EFastRpcCore.c" -o "$tmp/rpc.o"
# Separate compilation keeps Darwin debug info in the temporary object files.
run_cpp() {
    local name=$1 src=$2
    shift 2
    clang++ -std=c++17 "${flags[@]}" -c "$src" -o "$tmp/$name.o"
    clang++ "${flags[@]}" "$tmp/$name.o" "$@" -o "$tmp/$name"
    "$tmp/$name"
}
run_cpp host "$cdsp/test_cdsp_host.cpp" "$tmp/cdsp.o" "$tmp/rpc.o"
run_cpp idle "$cdsp/test_cdsp_idle_policy.cpp"
clang "${flags[@]}" -c "$display/QcomGlink.c" -o "$tmp/glink.o"
run_cpp sleep "$cdsp/test_cdsp_sleep.cpp" "$tmp/glink.o" -pthread
run_cpp compare test_compare.cpp
python3 test_measure.py
python3 test_boot.py
