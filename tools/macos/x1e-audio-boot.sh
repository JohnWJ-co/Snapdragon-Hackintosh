#!/bin/sh
# Load the full ADSP firmware and start AudioReach. Skipped in the safe entry.
# Replacing the firmware drops every USB port once, so do it as early as possible: after an automatic login it takes a mounted
# stick away ("disk not ejected properly") and the wired network just as network extensions start (measured).
log(){ echo "$(date '+%F %T') $*"; }
case " $(sysctl -n kern.bootargs) " in *" x1e-native-metal=1 "*) ;; *) log "skipped: not a native GPU boot"; exit 0;; esac
i=0; until pgrep -x WindowServer >/dev/null && sysctl -n debug.x1e_adsp_pas_status >/dev/null 2>&1 && ioreg -r -c AppleSmartBattery -d 1 | grep -q AppleSmartBattery; do
  i=$((i+1)); [ $i -lt 300 ] || { log "FAILED: battery service not ready"; exit 1; }; sleep 0.2; done
wait_for(){ # sysctl, wanted pattern, failure pattern, tries (0.5 s each)
  n=0; while [ $n -lt "$4" ]; do s=$(sysctl -n "$1"); echo "$s" | grep -qE "$2" && return 0
    echo "$s" | grep -qE "$3" && return 1; n=$((n+1)); sleep 0.5; done; return 1; }
if ! sysctl -n debug.x1e_adsp_pas_status | grep -q '^st=12 '; then
  sysctl -w debug.x1e_adsp_pas=2 >/dev/null || { log "FAILED: ADSP trigger"; exit 1; }
  wait_for debug.x1e_adsp_pas_status '^st=12 run=0' 'run=0 err=-?[1-9]' 40 || { log "FAILED: ADSP $(echo "$s" | cut -c1-200)"; exit 1; }
  sleep 5
fi
if ! sysctl -n debug.x1e_audio_status | grep -q ' st=70 '; then
  sysctl -w debug.x1e_audio_ctrl=50 >/dev/null || { log "FAILED: audio trigger"; exit 1; }
  wait_for debug.x1e_audio_status ' st=70 ' ' st=-' 40 || { log "FAILED: audio $(echo "$s" | cut -c1-200)"; exit 1; }
  launchctl kickstart -k system/com.apple.audio.coreaudiod
fi
log "audio ready"
