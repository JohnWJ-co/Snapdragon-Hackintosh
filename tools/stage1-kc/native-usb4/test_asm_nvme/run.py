#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the production PCIe scan and cable guard with host-only I/O."""
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
USB4 = HERE.parent


def between(source, start, end):
    if source.count(start) != 1 or source.count(end) != 1:
        raise ValueError(f"Update host fixture boundaries for {start!r}")
    i = source.index(start)
    return source[i:source.index(end, i)]


def run(out):
    # Leave the actual scanner intact. Replace IOKit MMIO with a register map
    # and expose private state in the temporary test copy for fault injection.
    tunnel = (USB4 / "X1EUsb4PcieTunnel.h").read_text(encoding="utf-8")
    mmio = between(tunnel, "struct PcieTunnelMmio {", "class X1EUsb4PcieTunnel {")
    tunnel = tunnel.replace(mmio, "using PcieTunnelMmio = Fake;\n")
    tunnel = tunnel.replace("private:", "public:")
    tunnel = "\n".join(line for line in tunnel.splitlines()
                       if not line.startswith("#include <IOKit/"))
    (out / "mock.inc").write_text(tunnel + "\n", encoding="utf-8")

    kernel = (USB4 / "X1EUsb4R1Kernel.h").read_text(encoding="utf-8")
    guard = between(kernel, "uint64_t cableGen = 0;", "if (pcieTunnel.bringUpAndScan")
    (out / "guard.inc").write_text(guard, encoding="utf-8")
    for name in ("scan", "guard"):
        exe = out / (name + (".exe" if os.name == "nt" else ""))
        subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O1",
                        "-Wall", "-Wextra", "-fno-omit-frame-pointer",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I", str(out), "-I", str(USB4.parent / "native-display"),
                        str(HERE / (name + ".cpp")), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        run(Path(folder))
