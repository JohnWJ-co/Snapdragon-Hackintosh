#!/usr/bin/env bash
# Generate e0a.dtb for el2boot.efi on Lenovo Yoga Slim 7x (83ED / X1E80100).
# Supports either:
#   --base-dtb <path>        precompiled slim7x-el2.dtb or stock x1e80100-lenovo-yoga-slim7x.dtb
#   --kernel-dts-dir <dir>   Linux arch/arm64/boot/dts/qcom directory (preprocesses slim7x-el2.dts + dtc)
#   --output <path>          output DTB path (default: build/el2-e0a/e0a.dtb)
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)

BASE_DTB=""
DTS_DIR=""
OUT="$ROOT/build/el2-e0a/e0a.dtb"

usage() {
  cat <<EOF
Usage: $(basename "$0") [--base-dtb <path> | --kernel-dts-dir <dir>] [--output <path>]

Options:
  --base-dtb <path>        Use an existing slim7x-el2.dtb (byte-exact match) or stock
                           x1e80100-lenovo-yoga-slim7x.dtb as input to make_dtb.py.
  --kernel-dts-dir <dir>   Compile slim7x-el2.dts using Linux DTS headers in <dir>
                           (e.g. /usr/lib/modules/\$(uname -r)/build/arch/arm64/boot/dts/qcom),
                           then trim with make_dtb.py.
  --output <path>          Output DTB path (default: $OUT).
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --base-dtb) BASE_DTB="$2"; shift 2 ;;
    --kernel-dts-dir) DTS_DIR="$2"; shift 2 ;;
    --output) OUT="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "ERROR: unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

if [ -n "$BASE_DTB" ] && [ -n "$DTS_DIR" ]; then
  echo "ERROR: specify only one of --base-dtb or --kernel-dts-dir" >&2
  exit 2
fi

if [ -z "$BASE_DTB" ] && [ -z "$DTS_DIR" ]; then
  K_DTS="/usr/lib/modules/$(uname -r)/build/arch/arm64/boot/dts/qcom"
  if [ -f "$K_DTS/x1e80100-lenovo-yoga-slim7x.dts" ]; then
    DTS_DIR="$K_DTS"
  else
    for cand in /boot/dtbs/*/qcom/x1e80100-lenovo-yoga-slim7x.dtb /usr/lib/modules/*/dtb/qcom/x1e80100-lenovo-yoga-slim7x.dtb; do
      if [ -r "$cand" ]; then
        BASE_DTB="$cand"
        break
      fi
    done
  fi
fi

mkdir -p "$(dirname "$OUT")"

if [ -n "$DTS_DIR" ]; then
  [ -f "$DTS_DIR/x1e80100-lenovo-yoga-slim7x.dts" ] || {
    echo "ERROR: x1e80100-lenovo-yoga-slim7x.dts not found in $DTS_DIR" >&2
    exit 1
  }
  command -v cpp >/dev/null || { echo "ERROR: cpp not found" >&2; exit 1; }
  command -v dtc >/dev/null || { echo "ERROR: dtc not found" >&2; exit 1; }
  TMP_DIR=$(mktemp -d)
  trap 'rm -rf "$TMP_DIR"' EXIT
  INC_ARGS=(-I"$DTS_DIR" -I"$DTS_DIR/..")
  if [ -d "$DTS_DIR/../../../include" ]; then
    INC_ARGS+=(-I"$DTS_DIR/../../../include")
  fi
  if [ -d "$DTS_DIR/../../../../include" ]; then
    INC_ARGS+=(-I"$DTS_DIR/../../../../include")
  fi
  cpp -nostdinc "${INC_ARGS[@]}" -undef -x assembler-with-cpp "$HERE/slim7x-el2.dts" "$TMP_DIR/slim7x-el2.tmp.dts"
  dtc -q -I dts -O dtb -o "$TMP_DIR/slim7x-el2.dtb" "$TMP_DIR/slim7x-el2.tmp.dts"
  python3 "$HERE/make_dtb.py" "$TMP_DIR/slim7x-el2.dtb" "$OUT"
elif [ -n "$BASE_DTB" ]; then
  [ -r "$BASE_DTB" ] || { echo "ERROR: cannot read base DTB: $BASE_DTB" >&2; exit 1; }
  python3 "$HERE/make_dtb.py" "$BASE_DTB" "$OUT"
else
  echo "ERROR: could not auto-detect Yoga Slim 7x DTS or DTB on this system." >&2
  echo "Pass --base-dtb /path/to/x1e80100-lenovo-yoga-slim7x.dtb or --kernel-dts-dir /path/to/arch/arm64/boot/dts/qcom." >&2
  exit 1
fi

sha256sum "$OUT"
