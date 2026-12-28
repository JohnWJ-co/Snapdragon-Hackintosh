#!/bin/bash
# Waits up to 20 minutes (or as many tries of about 6 s as TRIES says) until the target has really started Windows again, then prints its state. Read only.
# An open SSH port is not enough: it can answer for a moment while Windows is still shutting down.
# Done means: a full status came back, and the one-shot start has been used.
cd "$(dirname "$0")"
for ((i = 0; i < ${TRIES:-200}; i++)); do
    if timeout 2 bash -c "</dev/tcp/${WIN_IP:?set WIN_IP (target Windows IP)}/22" 2> /dev/null; then
        s=$(timeout 40 "${TARGET:-./target.sh}" status 2> /dev/null | grep -v -E '^<Objs|^#< CLIXML' | head -6)
        if grep -q '^one-shot pending: False' <<< "$s" && grep -q '^windows up since' <<< "$s"; then echo "Windows is back at $(date +%T)"; echo "$s"; exit 0; fi
        echo "$(date +%T) port open, but not a finished start: $(tr '\n' ';' <<< "$s" | cut -c1-200)"
    fi
    sleep 5
done
echo "no answer until $(date +%T)"; exit 1
