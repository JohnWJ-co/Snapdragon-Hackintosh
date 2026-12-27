#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")"
tmp=$(mktemp -d)
cleanup() {
    rm -f "$tmp/cdsp.o" "$tmp/rpc.o" "$tmp/host" "$tmp/compare"
    rmdir "$tmp"
}
trap cleanup EXIT
cdsp=../../stage1-kc/native-cdsp
display=../../stage1-kc/native-display
flags=(-g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all -I"$cdsp" -I"$display")
clang "${flags[@]}" -c "$cdsp/X1ECdspCore.c" -o "$tmp/cdsp.o"
clang "${flags[@]}" -c "$display/X1EFastRpcCore.c" -o "$tmp/rpc.o"
clang++ -std=c++17 "${flags[@]}" "$cdsp/test_cdsp_host.cpp" "$tmp/cdsp.o" "$tmp/rpc.o" -o "$tmp/host"
"$tmp/host"
clang++ -std=c++17 "${flags[@]}" test_compare.cpp -o "$tmp/compare"
"$tmp/compare"
python3 test_measure.py
python3 test_boot.py
