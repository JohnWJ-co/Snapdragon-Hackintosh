#!/bin/bash
# HISTORICAL ARCHIVE ONLY — NOT NEEDED FOR PUBLIC REPRODUCTION.
# This older script references internal research commit 6896c94 (not in the public repo).
# To build the current EL2 V5 monitor (M1 30 GiB + P7-B vIRQ/vTimer), run:
#   bash tools/stage0-el2/build-efi-m1-p7b.sh
#
# Original note: Builds isolated M1 (30 GiB outside-memory) DarwinBoot-EL2 monitor from 6896c94 P2-verified base
# plus patches/efi/el2-m1/0004-monitor-m1-30gib.patch -> build/el2-m1/darwinboot-el2-m1.efi.
# Never touches build/el2-efi/darwinboot-el2.efi (P2 verified 40b4623c...) or patches/efi/el2/.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
E=$ROOT/build/edk2-env/mu_basecore
O=$ROOT/build/el2-m1
S=$O/efi-build-src
W=$O/efi-work
PATCH_OUT=$ROOT/patches/efi/el2-m1/0004-monitor-m1-30gib.patch

[ -x "$E/BaseTools/Source/C/bin/GenFw" ] || { echo "run tools/build-unixnu-efi.sh once first"; exit 1; }
mkdir -p "$(dirname "$PATCH_OUT")"

# Export reproducible M1 incremental patch from build/el2-m1/efi-src/{a,b}
(cd "$O/efi-src" && { diff -urN a b || [ $? = 1 ]; } | sed -E 's/^(---|\+\+\+) ([^\t]+)\t.*/\1 \2/; /^diff -urN/d') > "$PATCH_OUT"
echo "exported $PATCH_OUT ($(wc -l < "$PATCH_OUT") lines)"

# Build strictly from clean archive + P2 patches (6896c94) + M1 patch
rm -rf "$S" "$W"
mkdir -p "$S/DarwinBoot" "$S/package" "$W/Conf"
git -C "$ROOT/refs/UniXNU_DarwinBoot" archive 28bf7ae | tar -x -C "$S/DarwinBoot"
git -C "$ROOT/refs/UniXNU_UniXNU" archive HEAD package | tar -x -C "$S"
patch -s -p1 --fuzz=0 -d "$S/DarwinBoot" < <(git -C "$ROOT" show 6896c94:patches/efi/el2/0001-app.patch)
patch -s -p1 --fuzz=0 -d "$S/DarwinBoot" < <(git -C "$ROOT" show 6896c94:patches/efi/el2/0002-enter.patch)
patch -s -p1 --fuzz=0 -d "$S/DarwinBoot" < <(git -C "$ROOT" show 6896c94:patches/efi/el2/0003-monitor.patch)
patch -s -p1 --fuzz=0 -d "$S/DarwinBoot" -i "$PATCH_OUT"

export WORKSPACE=$W PACKAGES_PATH=$S/package:$S/DarwinBoot:$E EDK_TOOLS_PATH=$E/BaseTools CONF_PATH=$W/Conf PYTHON_COMMAND=python3 CLANG_BIN=/usr/bin/
export PATH=$EDK_TOOLS_PATH/BinWrappers/PosixLike:$EDK_TOOLS_PATH/Source/C/bin:$PATH
for f in target tools_def build_rule; do cp -f "$EDK_TOOLS_PATH/Conf/$f.template" "$W/Conf/$f.txt"; done

build -p DarwinBootPkg/DarwinBoot.dsc -m DarwinBootPkg/Driver/DarwinBootEl2.inf -a AARCH64 -b RELEASE -t CLANGPDB -n "$(nproc)" > "$O/efi-build.log" 2>&1 || { tail -40 "$O/efi-build.log"; exit 1; }
cp -f "$W/build/DarwinBoot/RELEASE_CLANGPDB/AARCH64/DarwinBootEl2.efi" "$O/darwinboot-el2-m1.efi"

# Hard audit: DarwinMonitorEnd <= 0x4000, zero CNTPOFF_EL2, CheckInXnuMem present
MON_OBJ=$(find "$W" -path "*DarwinBootEl2*" -name "Monitor.obj" | head -n 1)
python3 - "$MON_OBJ" <<'PY'
import subprocess as sp, sys
o = sys.argv[1]
nm = sp.check_output(["llvm-nm", o], text=True)
end = [int(l.split()[0], 16) for l in nm.splitlines() if l.endswith("DarwinMonitorEnd")]
assert len(end) == 1 and end[0] <= 0x4000, f"bad DarwinMonitorEnd: {end}"
dis = sp.check_output(["llvm-objdump", "-d", "--mattr=+all", o], text=True)
assert "CNTPOFF" not in dis.upper() and "S3_4_C14_C0_6" not in dis.upper(), "forbidden CNTPOFF_EL2!"
assert "CheckInXnuMem" in nm, "missing CheckInXnuMem!"
print(f"M1 Monitor.obj audit OK: DarwinMonitorEnd={hex(end[0])} <= 0x4000, 0 CNTPOFF_EL2, CheckInXnuMem present")
PY
sha256sum "$O/darwinboot-el2-m1.efi"
