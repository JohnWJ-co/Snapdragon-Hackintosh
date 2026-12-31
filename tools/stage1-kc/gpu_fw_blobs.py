#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Embed the local GPU firmware (GMU, SQE, ZAP) as C arrays: gpu_fw_blobs.py <output.c>

Many distributions ship /lib/firmware as .zst only, so <name>.zst is used when <name> is absent. A missing or empty file
stops the build: a kernel collection without this firmware builds fine, then the GPU never starts (issue #154).
The output is regenerated on every run and stays on this machine; firmware is never committed.
"""
import subprocess
import sys
from pathlib import Path

FIRMWARE = (
    ("x1e_gmu_fw", "qcom/gen70500_gmu.bin"),
    ("x1e_sqe_fw", "qcom/gen70500_sqe.fw"),
    ("x1e_zap_fw", "qcom/x1e80100/LENOVO/83ED/qcdxkmsuc8380.mbn"),
)


class FirmwareError(RuntimeError):
    pass


def load(path: Path) -> bytes:
    zst = path.with_name(path.name + ".zst")
    if path.is_file():
        data = path.read_bytes()
    elif zst.is_file():
        try:
            # zstd skips a symbolic link and exits with 1, and distributions link identical firmware files.
            data = subprocess.run(["zstd", "-dc", str(zst.resolve())], check=True, capture_output=True).stdout
        except FileNotFoundError:
            raise FirmwareError(f"{zst} needs the zstd command to decompress it") from None
        except subprocess.CalledProcessError as error:
            raise FirmwareError(f"cannot decompress {zst}: {error.stderr.decode(errors='replace').strip()}") from None
    else:
        raise FirmwareError(f"missing GPU firmware {path} (or {zst.name})")
    if not data:
        raise FirmwareError(f"GPU firmware is empty: {path}")
    return data


def render(root: Path) -> str:
    parts = ["#include <stdint.h>\n"]
    for symbol, name in FIRMWARE:
        data = load(root / name)
        parts.append(f"const uint32_t {symbol}_size = {len(data)}u;\n")
        parts.append(f"const uint8_t {symbol}[] = {{\n")
        for i in range(0, len(data), 16):
            parts.append("  " + ",".join(f"0x{b:02x}" for b in data[i:i + 16]) + ",\n")
        parts.append("};\n")
    return "".join(parts)


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    try:
        text = render(Path("/lib/firmware"))
    except FirmwareError as error:
        print(f"error: {error}\nSee docs/<lang>/install.md, section 1, for where to get it.", file=sys.stderr)
        return 1
    Path(sys.argv[1]).write_text(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
