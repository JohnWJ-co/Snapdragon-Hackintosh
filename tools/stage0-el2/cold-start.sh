#!/bin/bash
# One approved cold start: writes the menu for <mode>, checks it and the one-shot, then shuts the target down.
# usage: cold-start.sh control|el2     The user starts the machine by hand afterwards.
# TARGET=<another target.sh> and MANIFEST=<its manifest.txt> do the same for another step (absolute paths).
set -euo pipefail
cd "$(dirname "$0")"; case "${1:-}" in control|el2) ;; *) sed -n 2,4p "$0"; exit 2 ;; esac
clean() { grep -v -E '^<Objs|^#< CLIXML' || true; }
want=$(awk -v f="$1.toml" '$2 == f { print $1 }' "${MANIFEST:-../../build/el2-e1a-stage/manifest.txt}")
timeout 100 "${TARGET:-./target.sh}" "$1" | clean
s=$(timeout 40 "${TARGET:-./target.sh}" status | clean); echo "$s" | head -6
grep -q "^menu $want" <<< "$s" && grep -q '^one-shot pending: True' <<< "$s" || { echo "NOT READY, not shutting down"; exit 1; }
timeout 30 "${TARGET:-./target.sh}" off | clean
for i in {1..20}; do sleep 1; ping -c1 -W1 "${WIN_IP:?set WIN_IP (target Windows IP)}" > /dev/null && n=0 || n=$((${n:-0} + 1)); [ "$n" -ge 3 ] && { echo "off the network at $(date +%T)"; exit 0; }; done
echo "still answering ping"; exit 1
