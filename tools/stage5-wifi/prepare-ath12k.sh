#!/usr/bin/env bash
# Prepare build/ath12k/src, the Ath12kWifi tree that tools/stage5-wifi/build-ath12k-objs.py and
# tools/stage5-wifi/build-supplicant-macos.sh compile from.
#
# Ath12kWifi (UniXNU, GPL-2.0) is built as an independent component under its own license. This repository
# only carries our changes as a patch against a pinned upstream commit:
#   patches/drivers/Ath12kWifi-x1e-overlay.patch  (AWDL / AirDrop engine, WCN7850 datapath and RX fixes,
#                                                  cfg80211 control, tests; against UniXNU/Ath12kWifi 61c3fac)
#   patches/drivers/Ath12kWifi-x1e-m3-sleep.patch (puts the firmware into MHI M3 and back for system sleep; on top of
#                                                  the overlay)
#   patches/drivers/Ath12kWifi-x1e-awdl-resident.patch (AirDrop: the 2.4 GHz radio stays on channel 6; on top of those)
# The three Ath12kWifi-awdl-*.patch files are applied later by build-ath12k-objs.py, not here.
#
# Usage: tools/stage5-wifi/prepare-ath12k.sh [--force]
#   --force  delete an existing build/ath12k/src first (its deps/ and out/ are rebuilt too)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SRC="$ROOT/build/ath12k/src"
REPO="${ATH12K_REPO:-https://github.com/UniXNU/Ath12kWifi.git}"
BASE=61c3fac122ccfdc54c4adc70eae93c545918928c
PATCHES=("$ROOT/patches/drivers/Ath12kWifi-x1e-overlay.patch" "$ROOT/patches/drivers/Ath12kWifi-x1e-m3-sleep.patch"
  "$ROOT/patches/drivers/Ath12kWifi-x1e-awdl-resident.patch")

if [ -e "$SRC" ]; then
  if [ "${1:-}" = --force ]; then
    rm -rf "$SRC"
  else
    echo "build/ath12k/src already exists; rerun with --force to recreate it" >&2
    exit 1
  fi
fi

mkdir -p "$(dirname "$SRC")"
git clone -q "$REPO" "$SRC"
git -C "$SRC" checkout -q "$BASE"
for patch in "${PATCHES[@]}"; do
  git -C "$SRC" apply --whitespace=nowarn "$patch"
done
chmod +x "$SRC/tools/test-awdl-proto.py" "$SRC/tools/test-p2p-awdl.py" 2>/dev/null || true
echo "$BASE" > "$SRC/.ref-revision"

# Pinned Linux / mac80211 / MHI / wpa_supplicant sources (tools/source-lock.json; the Linux tree comes from the
# GitHub stable mirror because kernel.org often times out; the locked commit is still verified), then the
# generated include trees under out/.
(cd "$SRC" && python3 tools/fetch-sources.py && bash tools/prepare.sh)
echo "build/ath12k/src ready (UniXNU/Ath12kWifi ${BASE:0:7} + X1E overlay)"
