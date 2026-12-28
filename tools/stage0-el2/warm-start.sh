#!/bin/bash
# One approved warm restart: checks battery/mains/live menu, writes the menu for <mode>, checks it and the one-shot, then restarts Windows (never shuts down).
# usage: warm-start.sh control|el2
# TARGET=<another target.sh> and MANIFEST=<its manifest.txt> do the same for another step (absolute paths).
set -euo pipefail
cd "$(dirname "$0")"; case "${1:-}" in control|el2) ;; *) sed -n 2,4p "$0"; exit 2 ;; esac
clean() { grep -v -E '^<Objs|^#< CLIXML' || true; }
MANIFEST_FILE="${MANIFEST:-../../build/el2-e1a-stage/manifest.txt}"
TARGET_SH="${TARGET:-./target.sh}"
IP="${WIN_IP:?set WIN_IP (target Windows IP)}"
WIN_USER="${WIN_USER:-Administrator}"
KEY="${X1E_LAB_KEY:-$HOME/.ssh/id_ed25519}"
O=(-i "$KEY" -o IdentitiesOnly=yes -o ConnectTimeout=8 -o BatchMode=yes)

live=$(awk '$2 == "live.toml" { print $1 }' "$MANIFEST_FILE")
want=$(awk -v f="$1.toml" '$2 == f { print $1 }' "$MANIFEST_FILE")
[ -n "$live" ] && [ -n "$want" ] || { echo "missing menu hashes in $MANIFEST_FILE"; exit 1; }

pre=$(timeout 40 "$TARGET_SH" status | clean); echo "$pre" | head -6
grep -q "^menu $live" <<< "$pre" || { echo "UNEXPECTED live menu (want $live), aborting"; exit 1; }
grep -q '^one-shot pending: False' <<< "$pre" || { echo "one-shot already pending, aborting"; exit 1; }
grep -q 'on mains: True' <<< "$pre" || { echo "NOT on mains power, aborting"; exit 1; }

timeout 100 "$TARGET_SH" "$1" | clean
s=$(timeout 40 "$TARGET_SH" status | clean); echo "$s" | head -6
grep -q "^menu $want" <<< "$s" && grep -q '^one-shot pending: True' <<< "$s" && grep -q 'on mains: True' <<< "$s" || { echo "NOT READY, not restarting"; exit 1; }

# Only restart (/r), never shut down (/s) or sleep.
timeout 30 ssh "${O[@]}" "$WIN_USER@$IP" "powershell -NoProfile -Command \"shutdown /r /t 5\"" 2>&1 | iconv -f gbk -t utf-8 -c | clean
for i in {1..30}; do
    sleep 1
    ping -c1 -W1 "$IP" > /dev/null && n=0 || n=$((${n:-0} + 1))
    [ "$n" -ge 3 ] && { echo "restarting (off the network) at $(date +%T)"; exit 0; }
done
echo "still answering ping"; exit 1
