#!/usr/bin/env bash
# Offline numerics check of the CDSP DWConv3x3 kernels under qemu-hexagon-static (no lab needed).
# Usage: tools/cdsp-npu/tests/run-dwconv3-qemu.sh
set -euo pipefail
cd "$(dirname "$0")"
OUT=$(mktemp "${TMPDIR:-/tmp}/x1e-dwconv3.XXXXXXXX")
trap 'rm -f "$OUT"' EXIT
# No CRT here to resolve R_HEX_RELATIVE in static buffer descriptors.
clang --target=hexagon-unknown-linux-musl -mv73 -mhvx -mhvx-length=128b -O2 \
  -ffreestanding -fno-stack-protector -nostdlib -static -fPIC -Wl,-no-pie \
  -ffunction-sections -fdata-sections -fuse-ld=lld -Wl,--gc-sections -Wl,-e,_start \
  -I.. -o "$OUT" dwconv3_qemu.c
qemu-hexagon-static -cpu v73 "$OUT"
