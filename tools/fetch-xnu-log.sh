#!/usr/bin/env bash
# 读取 X1ENVMeBlock 写在 iSC 分区尾部的 512 KiB 内核日志环（magic "X1ELOG01"），解码成纯文本。
# 用法（在 Yoga 的 Linux 上，macOS 起不来时最有用）：
#   sudo tools/fetch-xnu-log.sh [输出文件] [磁盘设备，默认 /dev/nvme0n1]
#   sudo KEPT=1 tools/fetch-xnu-log.sh ...   读后 512 KiB：最近一次停在睡眠中或刚唤醒时的那份日志
# 日志环位置取自 config/machine.env 的 X1E_NVME_LOG_RING_LBA（512 字节扇区）。只读，不写盘。
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ENV_FILE="${X1E_MACHINE_ENV:-$ROOT/config/machine.env}"
[ -f "$ENV_FILE" ] || { echo "缺少 $ENV_FILE" >&2; exit 1; }
# shellcheck disable=SC1090
source "$ENV_FILE"
OUT="${1:-xnu-klog-$(date +%Y%m%d-%H%M%S).txt}"
DISK="${2:-/dev/nvme0n1}"
: "${X1E_NVME_LOG_RING_LBA:?config/machine.env 未设置 X1E_NVME_LOG_RING_LBA}"

dd if="$DISK" bs=512 skip="$((X1E_NVME_LOG_RING_LBA + ${KEPT:+1024}+0))" count=1024 status=none of="$OUT.raw"
python3 - "$OUT.raw" "$OUT" <<'PY'
import struct, sys
raw = open(sys.argv[1], "rb").read()
magic, seq, pos, cap, wrapped = struct.unpack_from("<8sIIII", raw, 0)
if magic != b"X1ELOG01":
    sys.exit(f"bad magic {magic!r}: no log flushed yet, or X1E_NVME_LOG_RING_LBA is wrong")
body = raw[64:64 + cap]
text = body[pos % cap:] + body[:pos % cap] if (wrapped or pos > cap) else body[:pos]
clean = text.replace(b"\r", b"").replace(b"\x00", b"")
open(sys.argv[2], "wb").write(clean)
print(f"OK seq={seq} pos={pos} cap={cap} wrapped={wrapped} -> {sys.argv[2]} ({len(clean.splitlines())} lines)")
PY
rm -f "$OUT.raw"
