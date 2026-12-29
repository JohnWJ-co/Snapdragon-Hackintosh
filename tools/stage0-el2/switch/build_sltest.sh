#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Compile sltest.efi from TravMurav/slbounce sources.
# Automatically uses gnu-efi "-local" crt0/lds when present so the output has a valid PE/COFF header
# (slbounce's upstream Makefile used the non-local pair and produced a headerless file on newer gnu-efi).
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../../.." && pwd)

S="${SLBOUNCE_DIR:-$ROOT/build/slbounce-work}"
OUT="${OUT_DIR:-$ROOT/build/el2-build}"
O="$OUT/obj"
G="$S/external/gnu-efi"

if [ -z "${CROSS_COMPILE+x}" ]; then
  if [ "$(uname -m)" = "aarch64" ]; then
    CROSS_COMPILE=""
  else
    CROSS_COMPILE="aarch64-linux-gnu-"
  fi
fi
CC="${CC:-${CROSS_COMPILE}gcc}"
AS="${AS:-${CROSS_COMPILE}as}"
OBJCOPY="${OBJCOPY:-${CROSS_COMPILE}objcopy}"

if [ ! -f "$S/src/test_main.c" ]; then
  if [ "${FETCH_SLBOUNCE:-0}" = "1" ]; then
    mkdir -p "$(dirname "$S")"
    git clone --recursive https://github.com/TravMurav/slbounce.git "$S"
  else
    echo "ERROR: slbounce sources not found at $S" >&2
    echo "Run one of:" >&2
    echo "  FETCH_SLBOUNCE=1 bash $0" >&2
    echo "  git clone --recursive https://github.com/TravMurav/slbounce.git \"$S\"" >&2
    exit 1
  fi
fi

if [ ! -f "$G/inc/efi.h" ] || [ ! -f "$S/external/arm64-sysreg-lib/include/sysreg/currentel.h" ]; then
  echo "ERROR: slbounce submodules (gnu-efi / arm64-sysreg-lib) are missing under $S/external/" >&2
  echo "Run: git -C \"$S\" submodule update --init --recursive" >&2
  exit 1
fi

if [ ! -f "$G/aarch64/lib/libefi.a" ] || [ ! -f "$G/aarch64/gnuefi/libgnuefi.a" ]; then
  if [ ! -e "$G/inc/elf.h" ]; then
    if [ -f /usr/include/elf.h ]; then
      ln -sf /usr/include/elf.h "$G/inc/elf.h"
    else
      echo "ERROR: /usr/include/elf.h not found (needed to build gnu-efi)" >&2
      exit 1
    fi
  fi
  make -C "$G" CROSS_COMPILE="$CROSS_COMPILE" ARCH=aarch64 lib gnuefi
fi

if [ -f "$G/aarch64/gnuefi/crt0-efi-aarch64-local.o" ] && [ -f "$G/gnuefi/elf_aarch64_efi_local.lds" ]; then
  CRT0="$G/aarch64/gnuefi/crt0-efi-aarch64-local.o"
  LDS="$G/gnuefi/elf_aarch64_efi_local.lds"
elif [ -f "$G/aarch64/gnuefi/crt0-efi-aarch64.o" ] && [ -f "$G/gnuefi/elf_aarch64_efi.lds" ]; then
  CRT0="$G/aarch64/gnuefi/crt0-efi-aarch64.o"
  LDS="$G/gnuefi/elf_aarch64_efi.lds"
else
  echo "ERROR: gnu-efi crt0/lds files missing under $G" >&2
  exit 1
fi

mkdir -p "$O"
CF=(
  -I"$G/inc" -I"$G/inc/aarch64" -I"$G/inc/protocol"
  -I"$S/external/arm64-sysreg-lib/include"
  -I"$S/src/include"
  -fpic -fshort-wchar -fno-stack-protector -ffreestanding
  -DCONFIG_aarch64 -D__MAKEWITH_GNUEFI -DGNU_EFI_USE_MS_ABI -mstrict-align
)

for f in test_main util arch sl; do
  "$CC" "${CF[@]}" -c "$S/src/$f.c" -o "$O/$f.o"
done
"$AS" -c "$S/src/trans.s" -o "$O/trans.o"

"$CC" -Wl,--defsym=EFI_SUBSYSTEM=10 -Wl,--no-wchar-size-warning -s -Wl,-Bsymbolic -nostdlib -shared \
  -L"$G/aarch64/lib" -L"$G/aarch64/gnuefi" "$CRT0" \
  "$O"/{test_main,util,arch,sl,trans}.o \
  -o "$O/sltest.so" -lefi -lgnuefi -T "$LDS"

"$OBJCOPY" -j .text -j .dynamic -j .data -j .reloc -j '.rela*' -j .dynsym -j .rodata -O binary \
  "$O/sltest.so" "$OUT/sltest.efi"

python3 - "$OUT/sltest.efi" <<'PY'
import pathlib, struct, sys
p = pathlib.Path(sys.argv[1])
d = p.read_bytes()
assert len(d) >= 0x100 and d[:2] == b"MZ", f"{p}: missing MZ header"
nt = struct.unpack_from("<I", d, 0x3C)[0]
assert d[nt:nt + 4] == b"PE\x00\x00", f"{p}: missing PE signature"
mach = struct.unpack_from("<H", d, nt + 4)[0]
subsys = struct.unpack_from("<H", d, nt + 24 + 68)[0]
assert mach == 0xAA64, f"{p}: unexpected Machine={hex(mach)} (want 0xAA64)"
assert subsys == 10, f"{p}: unexpected Subsystem={subsys} (want 10 EFI_APPLICATION)"
nsec, optsz = struct.unpack_from("<H", d, nt + 6)[0], struct.unpack_from("<H", d, nt + 20)[0]
for i in range(nsec):
    raw, off = struct.unpack_from("<II", d, nt + 24 + optsz + 40 * i + 16)
    assert off + raw <= len(d), f"{p}: section {i} ends at {off + raw:#x}, past the end of the file ({len(d):#x})"
print(f"PE/COFF check OK: {p} ({len(d)} B, Machine=0x{mach:04x}, Subsystem={subsys})")
PY

sha256sum "$OUT/sltest.efi"
