#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Unit tests for approximating SPI bicubic sampler filter (2) with LINEAR."""

import importlib.util
from pathlib import Path
import sys


def load_prepare_frontend():
    path = Path(__file__).resolve().parent / "prepare-frontend.py"
    spec = importlib.util.spec_from_file_location("prepare_frontend", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def map_filter(mtl_filter: int, patched: bool) -> str:
    if patched:
        return "LINEAR" if mtl_filter != 0 else "NEAREST"
    return "LINEAR" if mtl_filter == 1 else "NEAREST"


def main() -> int:
    mod = load_prepare_frontend()
    assert hasattr(mod, "approximate_bicubic_with_linear"), "missing approximate_bicubic_with_linear()"

    sample = (
        "        // MTLSamplerMinMagFilter has Nearest = 0 and Linear = 1; 2 is the SPI cubic filter.\n"
        "        if ((NSUInteger)descriptor.minFilter == 2u || (NSUInteger)descriptor.magFilter == 2u) {\n"
        '            NM_V2_NOTE_UNSUPPORTED("cubic filtering approximated by nearest");\n'
        "        }\n"
        "        sp.min_filter = (descriptor.minFilter == MTLSamplerMinMagFilterLinear)\n"
        "            ? NM_A740_FILTER_LINEAR : NM_A740_FILTER_NEAREST;\n"
        "        sp.mag_filter = (descriptor.magFilter == MTLSamplerMinMagFilterLinear)\n"
        "            ? NM_A740_FILTER_LINEAR : NM_A740_FILTER_NEAREST;\n"
    )
    out = mod.approximate_bicubic_with_linear(sample)
    assert "cubic filtering approximated by linear" in out
    assert "descriptor.minFilter != MTLSamplerMinMagFilterNearest" in out
    assert "descriptor.magFilter != MTLSamplerMinMagFilterNearest" in out

    # Truth table: Nearest=0, Linear=1, SPI Cubic=2
    assert map_filter(0, True) == "NEAREST"
    assert map_filter(1, True) == "LINEAR"
    assert map_filter(2, True) == "LINEAR"
    assert map_filter(2, False) == "NEAREST"  # pre-fix bug

    print("test_bicubic_linear: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
