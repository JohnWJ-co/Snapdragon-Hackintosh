#!/bin/bash
# Builds DarwinBoot-EL2.efi from the pinned DarwinBoot commit plus patches/efi/el2. Local only.
# Uses the EDK2 tree that tools/build-unixnu-efi.sh prepared; writes only below build/el2-efi.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd); PIN=28bf7ae
E=$ROOT/build/edk2-env/mu_basecore; O=$ROOT/build/el2-efi; S=$O/src; W=$O/work
[ -x "$E/BaseTools/Source/C/bin/GenFw" ] || { echo "run tools/build-unixnu-efi.sh once first"; exit 1; }
rm -rf "$S"; mkdir -p "$S/DarwinBoot" "$S/package" "$W/Conf"
git -C "$ROOT/refs/UniXNU_DarwinBoot" archive $PIN | tar -x -C "$S/DarwinBoot"
git -C "$ROOT/refs/UniXNU_UniXNU" archive HEAD package | tar -x -C "$S"
for p in "$ROOT"/patches/efi/el2/*.patch; do patch -s -p1 --fuzz=0 -d "$S/DarwinBoot" -i "$p"; done
export WORKSPACE=$W PACKAGES_PATH=$S/package:$S/DarwinBoot:$E EDK_TOOLS_PATH=$E/BaseTools CONF_PATH=$W/Conf PYTHON_COMMAND=python3 CLANG_BIN=/usr/bin/
export PATH=$EDK_TOOLS_PATH/BinWrappers/PosixLike:$EDK_TOOLS_PATH/Source/C/bin:$PATH
for f in target tools_def build_rule; do cp -f "$EDK_TOOLS_PATH/Conf/$f.template" "$W/Conf/$f.txt"; done
build -p DarwinBootPkg/DarwinBoot.dsc -m DarwinBootPkg/Driver/DarwinBootEl2.inf -a AARCH64 -b RELEASE -t CLANGPDB -n "$(nproc)" > "$O/build.log" 2>&1 || { tail -40 "$O/build.log"; exit 1; }
cp -f "$W/build/DarwinBoot/RELEASE_CLANGPDB/AARCH64/DarwinBootEl2.efi" "$O/darwinboot-el2.efi"
sha256sum "$O/darwinboot-el2.efi"
