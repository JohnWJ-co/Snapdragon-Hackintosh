#!/usr/bin/env bash
# T3-A: EL2 pixel regression runner (21 .rgba8 images compared against ref-m1max-21, tol=2).
# Pass criterion: >= 19/21 PASS, and any FAIL must be strictly within historical known {04, 13, 17}.
# Survives SSH drop cleanly via trap cleanup.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PROBE="${PROBE_BIN:-$ROOT/build/el2-cpugpu-r1/probes/pixel_regression}"
REF_DIR="${REF_DIR:-$ROOT/research/2026-12-08-perf-b0-gpu-baseline/ref-m1max-21}"
CMP="${ROOT}/tools/stage4-native-metal/probes/compare_pixels.py"
OUT_LOG="${1:-$ROOT/research/2026-12-28-el2-cpugpu/t3a-target-pixels.log}"
KEY="${X1E_LAB_KEY:-$HOME/.ssh/id_ed25519}"
MACOS_HOST="${X1E_MACOS_HOST:?set X1E_MACOS_HOST (e.g. user@host)}"
SSH_OPTS=(-i "$KEY" -o IdentitiesOnly=yes -o ConnectTimeout=8 -o BatchMode=yes)

[[ -x "$PROBE" ]] || { echo "missing probe binary: $PROBE" >&2; exit 2; }
[[ -d "$REF_DIR" ]] || { echo "missing ref dir: $REF_DIR" >&2; exit 2; }
[[ -f "$CMP" ]] || { echo "missing compare script: $CMP" >&2; exit 2; }

LOCAL_TMP="$(mktemp -d /tmp/x1e-pxreg-local.XXXXXX)"
cleanup() { rm -rf "$LOCAL_TMP"; }
trap cleanup EXIT

REMOTE_DIR="/tmp/x1e-pxreg-$$"
ssh "${SSH_OPTS[@]}" "$MACOS_HOST" "rm -rf '$REMOTE_DIR' && mkdir -p '$REMOTE_DIR/out'"
scp -q "${SSH_OPTS[@]}" "$PROBE" "$MACOS_HOST:$REMOTE_DIR/pixel_regression"

# Run with self-cleaning remote wrapper so SSH disconnect cannot leave stray jobs.
ssh "${SSH_OPTS[@]}" "$MACOS_HOST" "bash -lc '
set -euo pipefail
cd \"$REMOTE_DIR\"
chmod +x ./pixel_regression
nohup bash -c \"set -e; ./pixel_regression out > run.log 2>&1; echo DONE > status\" </dev/null >/dev/null 2>&1 &
PID=\$!
for i in \$(seq 1 90); do
  if [ -f status ]; then break; fi
  if ! kill -0 \$PID 2>/dev/null; then break; fi
  sleep 1
done
if kill -0 \$PID 2>/dev/null; then kill -TERM \$PID 2>/dev/null || true; sleep 1; kill -KILL \$PID 2>/dev/null || true; echo TIMEOUT > status; fi
test -f status && cat status
ls out/*.rgba8 | wc -l
'"

mkdir -p "$LOCAL_TMP/out"
scp -q "${SSH_OPTS[@]}" "$MACOS_HOST:$REMOTE_DIR/out/*.rgba8" "$LOCAL_TMP/out/"
scp -q "${SSH_OPTS[@]}" "$MACOS_HOST:$REMOTE_DIR/run.log" "$LOCAL_TMP/run.log" || true
ssh "${SSH_OPTS[@]}" "$MACOS_HOST" "rm -rf '$REMOTE_DIR'" || true

mkdir -p "$(dirname "$OUT_LOG")"
python3 - "$CMP" "$REF_DIR" "$LOCAL_TMP/out" "$OUT_LOG" <<'PY'
import re, subprocess, sys
from pathlib import Path

cmp_py, ref_dir, tgt_dir, out_log = sys.argv[1:5]
proc = subprocess.run([sys.executable, cmp_py, ref_dir, tgt_dir, "2"], capture_output=True, text=True)
report = proc.stdout
if proc.stderr:
    report += "\n" + proc.stderr

passed = []
failed = []
for line in report.splitlines():
    m = re.match(r"^\|\s*`(\d{2})_[^`]+`\s*\|.*\|\s*(PASS|FAIL)\s*\|$", line)
    if m:
        idx, st = m.group(1), m.group(2)
        (passed if st == "PASS" else failed).append(idx)

allowed_fail = {"04", "13", "17"}
unexpected = [x for x in failed if x not in allowed_fail]
verdict = "PASS" if (len(passed) >= 19 and len(passed) + len(failed) == 21 and not unexpected) else "FAIL"
summary = f"\nSUMMARY: verdict={verdict} pass={len(passed)}/21 fail={failed} unexpected_fail={unexpected}\n"
Path(out_log).write_text(report + summary)
print(report + summary)
sys.exit(0 if verdict == "PASS" else 1)
PY
