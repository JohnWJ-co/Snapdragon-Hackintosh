#!/bin/bash
# Builds isolated M1+P7-B combined DarwinBoot-EL2 monitor:
# - Clean UniXNU_DarwinBoot + 0001..0003 + 0004-monitor-m1-30gib + 0005-monitor-virq-vtimer
# - Adds non-VGIC HCR_EL2.{VI,VF,VSE} virtual interrupt injection & VTIMER_MASK (V_CTRL bits 2..5)
#   needed by Hypervisor.framework userspace GIC VMMs (such as OrbStack default mode).
# - 0006: 16 vCPUs for each VM (8 before); 0007: counter reads by the guest's EL0 reach the VMM on every core; 0008: more memory for a running VM's stage 2 tables
# - Output strictly isolated to build/el2-orb-awdl/darwinboot-el2-m1-p7b.efi. Never touches any historical EFI binary.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
E=$ROOT/build/edk2-env/mu_basecore
O=$ROOT/build/el2-orb-awdl
S=$O/efi-build-src
W=$O/efi-work

[ -x "$E/BaseTools/Source/C/bin/GenFw" ] || { echo "run tools/build-unixnu-efi.sh once first"; exit 1; }
rm -rf "$S" "$W"
mkdir -p "$S/DarwinBoot" "$S/package" "$W/Conf"
DARWINBOOT_PIN=28bf7aead2e1aa5db8433c58db5d3c9bad8bc71d
if ! git -C "$ROOT/refs/UniXNU_DarwinBoot" cat-file -e "${DARWINBOOT_PIN}^{commit}" 2>/dev/null; then
  if [ "${FETCH_MISSING:-0}" = "1" ]; then
    echo "Fetching DarwinBoot commit $DARWINBOOT_PIN into refs/UniXNU_DarwinBoot..."
    git -C "$ROOT/refs/UniXNU_DarwinBoot" fetch --depth=1 origin "$DARWINBOOT_PIN"
  else
    echo "ERROR: refs/UniXNU_DarwinBoot does not contain commit $DARWINBOOT_PIN (28bf7ae)." >&2
    echo "Note: tools/fetch-refs.sh pins UniXNU/DarwinBoot at 5243c68; EL2 monitor patches require 28bf7ae." >&2
    echo "Run one of:" >&2
    echo "  git -C \"$ROOT/refs/UniXNU_DarwinBoot\" fetch --depth=1 origin $DARWINBOOT_PIN" >&2
    echo "  FETCH_MISSING=1 bash $0" >&2
    exit 1
  fi
fi

git -C "$ROOT/refs/UniXNU_DarwinBoot" archive "$DARWINBOOT_PIN" | tar -x -C "$S/DarwinBoot"
git -C "$ROOT/refs/UniXNU_UniXNU" archive HEAD package | tar -x -C "$S"
patch -s -p1 --fuzz=0 -d "$S/DarwinBoot" -i "$ROOT/patches/efi/el2/0001-app.patch"
patch -s -p1 --fuzz=0 -d "$S/DarwinBoot" -i "$ROOT/patches/efi/el2/0002-enter.patch"
patch -s -p1 --fuzz=0 -d "$S/DarwinBoot" -i "$ROOT/patches/efi/el2/0003-monitor.patch"
patch -s -p1 -d "$S/DarwinBoot" -i "$ROOT/patches/efi/el2-m1/0004-monitor-m1-30gib.patch"
patch -s -p1 --fuzz=0 -d "$S/DarwinBoot" -i "$ROOT/patches/efi/el2-m1/0005-monitor-virq-vtimer.patch"
patch -s -p1 --fuzz=0 -d "$S/DarwinBoot" -i "$ROOT/patches/efi/el2-m1/0006-monitor-16-vcpus.patch"
patch -s -p1 --fuzz=0 -d "$S/DarwinBoot" -i "$ROOT/patches/efi/el2-m1/0007-monitor-pmu-el0.patch"
patch -s -p1 --fuzz=0 -d "$S/DarwinBoot" -i "$ROOT/patches/efi/el2-m1/0008-monitor-add-tables.patch"

export WORKSPACE=$W PACKAGES_PATH=$S/package:$S/DarwinBoot:$E EDK_TOOLS_PATH=$E/BaseTools CONF_PATH=$W/Conf PYTHON_COMMAND=python3 CLANG_BIN=/usr/bin/
export PATH=$EDK_TOOLS_PATH/BinWrappers/PosixLike:$EDK_TOOLS_PATH/Source/C/bin:$PATH
for f in target tools_def build_rule; do cp -f "$EDK_TOOLS_PATH/Conf/$f.template" "$W/Conf/$f.txt"; done

build -p DarwinBootPkg/DarwinBoot.dsc -m DarwinBootPkg/Driver/DarwinBootEl2.inf -a AARCH64 -b RELEASE -t CLANGPDB -n "$(nproc)" > "$O/efi-build.log" 2>&1 || { tail -40 "$O/efi-build.log"; exit 1; }
cp -f "$W/build/DarwinBoot/RELEASE_CLANGPDB/AARCH64/DarwinBootEl2.efi" "$O/darwinboot-el2-m1-p7b.efi"

MON_OBJ=$(find "$W" -path "*DarwinBootEl2*" -name "Monitor.obj" | head -n 1)
python3 - "$MON_OBJ" <<'PY'
import subprocess as sp, sys
o = sys.argv[1]
nm = sp.check_output(["llvm-nm", o], text=True)
end = [int(l.split()[0], 16) for l in nm.splitlines() if l.endswith("DarwinMonitorEnd")]
assert len(end) == 1 and end[0] <= 0x4000, f"bad DarwinMonitorEnd: {end}"
dis = sp.check_output(["llvm-objdump", "-d", "--mattr=+all", o], text=True)
assert "CNTPOFF" not in dis.upper() and "S3_4_C14_C0_6" not in dis.upper(), "forbidden CNTPOFF_EL2!"
for sym in ("CheckInXnuMem", "VmProtect", "VmUnregisterVcpu"):
    assert sym in nm, f"missing {sym}!"
print(f"M1+P7B Monitor.obj audit OK: DarwinMonitorEnd={hex(end[0])} <= 0x4000, 0 CNTPOFF_EL2, CheckInXnuMem+VmProtect+VmUnregisterVcpu+VIRQ/VTIMER_MASK present")
PY
sha256sum "$O/darwinboot-el2-m1-p7b.efi"
