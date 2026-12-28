#!/usr/bin/env bash
# Builds clean-room x1epil.efi (T12-A) using the existing EDK2 environment.
# Does NOT touch el2boot.efi, tcblaunch, or DarwinBoot.efi.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
SRC="$ROOT/tools/stage0-el2/x1epil"
E="$ROOT/build/edk2-env/mu_basecore"
O="$ROOT/build/el2-t12"
W="$O/edk2-work"
[ -x "$E/BaseTools/Source/C/bin/GenFw" ] || { echo "missing EDK2 GenFw at $E" >&2; exit 1; }
rm -rf "$W"
mkdir -p "$W/Conf" "$W/X1ePilPkg"
cp -a "$SRC/"* "$W/X1ePilPkg/"
export WORKSPACE="$W"
export PACKAGES_PATH="$W:$E"
export EDK_TOOLS_PATH="$E/BaseTools"
export CONF_PATH="$W/Conf"
export PYTHON_COMMAND=python3
export CLANG_BIN=/usr/bin/
export PATH="$EDK_TOOLS_PATH/BinWrappers/PosixLike:$EDK_TOOLS_PATH/Source/C/bin:$PATH"
for f in target tools_def build_rule; do
  cp -f "$EDK_TOOLS_PATH/Conf/$f.template" "$W/Conf/$f.txt"
done
build -p X1ePilPkg/X1ePil.dsc -m X1ePilPkg/X1ePil.inf -a AARCH64 -b RELEASE -t CLANGPDB -n "$(nproc)" > "$O/build-x1epil.log" 2>&1 || { tail -n 50 "$O/build-x1epil.log"; exit 1; }
cp -f "$W/build/X1ePil/RELEASE_CLANGPDB/AARCH64/X1ePil.efi" "$O/x1epil.efi"
ls -lh "$O/x1epil.efi"
sha256sum "$O/x1epil.efi"
