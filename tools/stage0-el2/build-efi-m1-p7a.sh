#!/bin/bash
# Builds isolated M1+P7-A combined DarwinBoot-EL2 monitor (30 GiB outside memory + VmProtect 0xC6007847 + VmUnregisterVcpu 0xC6007848)
# from clean UniXNU_DarwinBoot + HEAD patches/efi/el2/0001..0003 + patches/efi/el2-m1/0004-monitor-m1-30gib.patch.
# Output strictly isolated to build/el2-m1-p7a/darwinboot-el2-m1-p7a.efi. Never touches any historical EFI binary.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
E=$ROOT/build/edk2-env/mu_basecore
O=$ROOT/build/el2-m1-p7a
S=$O/efi-build-src
W=$O/efi-work

[ -x "$E/BaseTools/Source/C/bin/GenFw" ] || { echo "run tools/build-unixnu-efi.sh once first"; exit 1; }
rm -rf "$S" "$W"
mkdir -p "$S/DarwinBoot" "$S/package" "$W/Conf"
git -C "$ROOT/refs/UniXNU_DarwinBoot" archive 28bf7ae | tar -x -C "$S/DarwinBoot"
git -C "$ROOT/refs/UniXNU_UniXNU" archive HEAD package | tar -x -C "$S"
patch -s -p1 --fuzz=0 -d "$S/DarwinBoot" -i "$ROOT/patches/efi/el2/0001-app.patch"
patch -s -p1 --fuzz=0 -d "$S/DarwinBoot" -i "$ROOT/patches/efi/el2/0002-enter.patch"
patch -s -p1 --fuzz=0 -d "$S/DarwinBoot" -i "$ROOT/patches/efi/el2/0003-monitor.patch"
patch -s -p1 -d "$S/DarwinBoot" -i "$ROOT/patches/efi/el2-m1/0004-monitor-m1-30gib.patch"

export WORKSPACE=$W PACKAGES_PATH=$S/package:$S/DarwinBoot:$E EDK_TOOLS_PATH=$E/BaseTools CONF_PATH=$W/Conf PYTHON_COMMAND=python3 CLANG_BIN=/usr/bin/
export PATH=$EDK_TOOLS_PATH/BinWrappers/PosixLike:$EDK_TOOLS_PATH/Source/C/bin:$PATH
for f in target tools_def build_rule; do cp -f "$EDK_TOOLS_PATH/Conf/$f.template" "$W/Conf/$f.txt"; done

build -p DarwinBootPkg/DarwinBoot.dsc -m DarwinBootPkg/Driver/DarwinBootEl2.inf -a AARCH64 -b RELEASE -t CLANGPDB -n "$(nproc)" > "$O/efi-build.log" 2>&1 || { tail -40 "$O/efi-build.log"; exit 1; }
cp -f "$W/build/DarwinBoot/RELEASE_CLANGPDB/AARCH64/DarwinBootEl2.efi" "$O/darwinboot-el2-m1-p7a.efi"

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
print(f"M1+P7A Monitor.obj audit OK: DarwinMonitorEnd={hex(end[0])} <= 0x4000, 0 CNTPOFF_EL2, CheckInXnuMem+VmProtect+VmUnregisterVcpu present")
PY
sha256sum "$O/darwinboot-el2-m1-p7a.efi"
