#!/usr/bin/env bash
# T3-B: EL2 thermal soak runner (10 min 12-core CPU + 10 min CPU+GPU mixed load, 2 s sampling).
# Hard abort threshold: any sample with debug.x1e_tsens_max_mc >= 95000 (95.0 C) immediately kills all load.
# The remote worker runs detached with trap cleanup so SSH disconnects still stop loads and flush logs.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT_CSV="${1:-$ROOT/research/2026-12-28-el2-cpugpu/t3b-thermal-soak.csv}"
CPU_SECS="${CPU_SECS:-600}"
MIX_SECS="${MIX_SECS:-600}"
COOL_SECS="${COOL_SECS:-30}"
SAMPLE_SECS="${SAMPLE_SECS:-2}"
ABORT_MC="${ABORT_MC:-95000}"
GPU_BIN="${GPU_BIN:-}"
KEY="${X1E_LAB_KEY:-$HOME/.ssh/id_ed25519}"
MACOS_HOST="${X1E_MACOS_HOST:?set X1E_MACOS_HOST (e.g. user@host)}"
SSH_OPTS=(-i "$KEY" -o IdentitiesOnly=yes -o ConnectTimeout=8 -o BatchMode=yes)

# Local dry-run syntax check support: --check
if [[ "${1:-}" == "--check" ]]; then
  echo "OK: CPU_SECS=$CPU_SECS MIX_SECS=$MIX_SECS COOL_SECS=$COOL_SECS SAMPLE_SECS=$SAMPLE_SECS ABORT_MC=$ABORT_MC"
  exit 0
fi

REMOTE_DIR="/tmp/x1e-thermal-$$"
ssh "${SSH_OPTS[@]}" "$MACOS_HOST" "rm -rf '$REMOTE_DIR' && mkdir -p '$REMOTE_DIR'"

if [[ -n "$GPU_BIN" && -x "$GPU_BIN" ]]; then
  scp -q "${SSH_OPTS[@]}" "$GPU_BIN" "$MACOS_HOST:$REMOTE_DIR/gpu_load"
  ssh "${SSH_OPTS[@]}" "$MACOS_HOST" "chmod +x '$REMOTE_DIR/gpu_load'"
fi

# Generate self-contained remote runner
REMOTE_SCRIPT="$(mktemp /tmp/x1e-thermal-worker.XXXXXX.sh)"
trap 'rm -f "$REMOTE_SCRIPT"' EXIT
cat > "$REMOTE_SCRIPT" <<EOF
#!/usr/bin/env bash
set -uo pipefail
DIR="$REMOTE_DIR"
CSV="\$DIR/thermal.csv"
STATUS="\$DIR/status"
LOG="\$DIR/worker.log"
CPU_SECS=$CPU_SECS
MIX_SECS=$MIX_SECS
COOL_SECS=$COOL_SECS
SAMPLE_SECS=$SAMPLE_SECS
ABORT_MC=$ABORT_MC

PIDS=()
kill_loads() {
  for p in "\${PIDS[@]:-}"; do
    [ -n "\$p" ] && kill -TERM "\$p" 2>/dev/null || true
  done
  sleep 1
  for p in "\${PIDS[@]:-}"; do
    [ -n "\$p" ] && kill -KILL "\$p" 2>/dev/null || true
  done
  pkill -f "yes > /dev/null" 2>/dev/null || true
  PIDS=()
}
cleanup() {
  kill_loads
  if [ ! -f "\$STATUS" ]; then echo "DONE_UNEXPECTED" > "\$STATUS"; fi
}
trap cleanup EXIT INT TERM HUP

echo "phase,sec,max_mc,tsens,cpufreq_khz,gpu_resets,aborted" > "\$CSV"

sample_once() {
  local phase="\$1" sec="\$2"
  local max_mc tsens cpufreq resets aborted=0
  max_mc=\$(sysctl -n debug.x1e_tsens_max_mc 2>/dev/null || echo -1)
  tsens=\$(sysctl -n debug.x1e_tsens 2>/dev/null | tr ',\n' '; ' || echo "")
  cpufreq=\$(sysctl -n debug.x1e_cpufreq_khz 2>/dev/null | tr ',\n' '; ' || echo "")
  resets=\$(ioreg -l -w0 2>/dev/null | grep -m1 '"X1EGpuResets" = ' | awk -F'= ' '{print \$2}' | tr -dc '0-9' || echo "")
  if [[ "\$max_mc" =~ ^[0-9]+\$ ]] && [ "\$max_mc" -ge "\$ABORT_MC" ]; then
    aborted=1
  fi
  echo "\$phase,\$sec,\$max_mc,\"\$tsens\",\"\$cpufreq\",\$resets,\$aborted" >> "\$CSV"
  if [ "\$aborted" -eq 1 ]; then
    echo "ABORT_THERMAL_\${max_mc}mC phase=\$phase sec=\$sec" | tee -a "\$LOG" > "\$STATUS"
    kill_loads
    return 1
  fi
  return 0
}

# Phase 1: 12x yes > /dev/null
echo "Starting phase1 cpu (\${CPU_SECS}s)" >> "\$LOG"
for _ in \$(seq 1 12); do
  yes > /dev/null &
  PIDS+=(\$!)
done
t=0
while [ "\$t" -lt "\$CPU_SECS" ]; do
  sleep "\$SAMPLE_SECS"
  t=\$((t + SAMPLE_SECS))
  sample_once "cpu" "\$t" || exit 1
done
kill_loads

# Cool-down between phases
echo "Cooling (\${COOL_SECS}s)" >> "\$LOG"
t=0
while [ "\$t" -lt "\$COOL_SECS" ]; do
  sleep "\$SAMPLE_SECS"
  t=\$((t + SAMPLE_SECS))
  sample_once "cool" "\$t" || exit 1
done

# Phase 2: CPU + GPU mixed load
echo "Starting phase2 mixed (\${MIX_SECS}s)" >> "\$LOG"
for _ in \$(seq 1 10); do
  yes > /dev/null &
  PIDS+=(\$!)
done
if [ -x "\$DIR/gpu_load" ]; then
  (while true; do "\$DIR/gpu_load" "\$DIR/gpu_out" >/dev/null 2>&1 || sleep 1; rm -rf "\$DIR/gpu_out"; done) &
  PIDS+=(\$!)
elif [ -x "/Applications/Geekbench 7.app/Contents/Resources/geekbench_aarch64" ]; then
  echo "INFO: no gpu_load binary provided; using yes*12 fallback for phase2" >> "\$LOG"
  for _ in 1 2; do yes > /dev/null & PIDS+=(\$!); done
fi
t=0
while [ "\$t" -lt "\$MIX_SECS" ]; do
  sleep "\$SAMPLE_SECS"
  t=\$((t + SAMPLE_SECS))
  sample_once "mixed" "\$t" || exit 1
done
kill_loads
echo "PASS_COMPLETED" > "\$STATUS"
echo "Completed all phases cleanly" >> "\$LOG"
EOF

scp -q "${SSH_OPTS[@]}" "$REMOTE_SCRIPT" "$MACOS_HOST:$REMOTE_DIR/worker.sh"
ssh "${SSH_OPTS[@]}" "$MACOS_HOST" "chmod +x '$REMOTE_DIR/worker.sh' && nohup bash '$REMOTE_DIR/worker.sh' </dev/null >/dev/null 2>&1 &"

MAX_WAIT=$((CPU_SECS + COOL_SECS + MIX_SECS + 120))
ELAPSED=0
while [ "$ELAPSED" -lt "$MAX_WAIT" ]; do
  sleep 10
  ELAPSED=$((ELAPSED + 10))
  ST=$(ssh "${SSH_OPTS[@]}" "$MACOS_HOST" "cat '$REMOTE_DIR/status' 2>/dev/null || echo RUNNING" 2>/dev/null || echo "SSH_RETRY")
  if [ "$ST" != "RUNNING" ] && [ "$ST" != "SSH_RETRY" ]; then
    echo "[thermal-soak] finished at ${ELAPSED}s: $ST"
    break
  fi
done

mkdir -p "$(dirname "$OUT_CSV")"
scp -q "${SSH_OPTS[@]}" "$MACOS_HOST:$REMOTE_DIR/thermal.csv" "$OUT_CSV"
scp -q "${SSH_OPTS[@]}" "$MACOS_HOST:$REMOTE_DIR/status" "${OUT_CSV%.csv}.status" || true
ssh "${SSH_OPTS[@]}" "$MACOS_HOST" "rm -rf '$REMOTE_DIR'" || true

python3 - "$OUT_CSV" <<'PY'
import csv, sys
from pathlib import Path

p = Path(sys.argv[1])
rows = list(csv.DictReader(p.open()))
for phase in ("cpu", "cool", "mixed"):
    sub = [r for r in rows if r["phase"] == phase]
    if not sub:
        continue
    temps = [int(r["max_mc"]) for r in sub if r["max_mc"].isdigit()]
    thr = sum(1 for r in sub if "thr=1" in r["tsens"] or "thr=2" in r["tsens"])
    ab = sum(1 for r in sub if r["aborted"] == "1")
    if temps:
        print(f"phase={phase:5s} n={len(sub):3d} max={max(temps)/1000:.1f}C mean={sum(temps)/len(temps)/1000:.2f}C min={min(temps)/1000:.1f}C thr={thr} abort={ab}")
    else:
        print(f"phase={phase:5s} n={len(sub):3d} NO_TEMP_DATA thr={thr} abort={ab}")
PY
