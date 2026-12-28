#!/bin/bash
# Builds hvref.c in a new temporary folder on the reference Apple Silicon Mac (set MAC=user@host), runs it once and deletes the folder.
# usage: MAC=user@host run-m1.sh [output file]
set -euo pipefail
OUT=$(realpath -m "${1:-/dev/null}")
cd "$(dirname "$0")"; H="${MAC:?set MAC (reference Apple Silicon Mac SSH host)}"; O=(-o BatchMode=yes -o ConnectTimeout=8)
d=$(ssh "${O[@]}" "$H" 'mktemp -d /tmp/x1e-hvref.XXXXXX'); case "$d" in /tmp/x1e-hvref.*) ;; *) echo "no temporary folder"; exit 1 ;; esac
trap 'ssh "${O[@]}" "$H" "rm -rf $d"' EXIT
scp -q "${O[@]}" hvref.c hv.entitlements "$H:$d/"
ssh "${O[@]}" "$H" "cd $d && clang -O2 -Wall -o hvref hvref.c -framework Hypervisor && codesign -s - --entitlements hv.entitlements -f hvref 2>/dev/null && sw_vers -productVersion && perl -e 'alarm 60; exec @ARGV' ./hvref" | tee "$OUT"
