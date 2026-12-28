#!/usr/bin/env python3
"""Builds the E1a probe as a Mach-O kernel plus its device tree: build/el2-e1a/probe.macho[.adt]. Local only.
Run build-efi.sh first: the font comes from the DarwinBoot tree that it unpacks."""
import hashlib, pathlib, re, struct, subprocess as sp
HERE = pathlib.Path(__file__).resolve().parent; ROOT = HERE.parents[1]; OUT = ROOT / "build/el2-e1a"; OUT.mkdir(parents=True, exist_ok=True)
FONT = ROOT / "build/el2-efi/src/DarwinBoot/DarwinBootPkg/Driver"
BASE, CODE = 0xFFFFFFF007004000, 0x1000          # the first page holds the Mach-O header
BUILD = hashlib.sha256(b"".join((HERE / f).read_bytes() for f in ("entry.S", "probe.c", "build_probe.py")) + (FONT / "DiagFont.h").read_bytes()).hexdigest()[:8]
CC = ["clang", "--target=aarch64-none-elf", "-march=armv8.1-a", "-ffreestanding", "-fno-builtin", "-fno-stack-protector", "-fPIC", "-fvisibility=hidden", "-fno-jump-tables",
      "-mgeneral-regs-only", "-mstrict-align", "-O2", "-Wall", "-Wextra", "-Werror", f"-I{FONT}", f'-DBUILD_ID="{BUILD}"']
for s in ("entry.S", "probe.c"):
    o = OUT / (s + ".o"); sp.run([*CC, "-c", HERE / s, "-o", o], check=True)
    # The code runs at an address chosen at boot, so nothing may hold a link-time address.
    bad = re.findall(r"R_AARCH64_(?:ABS64|ADR_GOT\w*|LD64_GOT\w*)", sp.run(["llvm-readelf", "-r", o], check=True, text=True, stdout=sp.PIPE).stdout)
    assert not bad, (s, bad)
(OUT / "link.ld").write_text(f"""ENTRY(_start)
SECTIONS {{ . = {BASE + CODE:#x}; .text : ALIGN(2048) {{ *entry.S.o(.text) *(.text .text.*) }} .rodata : ALIGN(16) {{ *(.rodata*) }}
.data : ALIGN(16) {{ *(.data*) }} .bss : ALIGN(16) {{ *(.bss*) *(COMMON) }} .got : {{ *(.got*) }} ASSERT(SIZEOF(.got) == 0, "GOT")
/DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) }} }}""")
elf = OUT / "probe.elf"
sp.run(["ld.lld", "-T", OUT / "link.ld", "-nostdlib", "-static", OUT / "entry.S.o", OUT / "probe.c.o", "-o", elf], check=True)
sym = {n: int(a, 16) for a, _, n in (l.split() for l in sp.run(["llvm-nm", elf], check=True, text=True, stdout=sp.PIPE).stdout.splitlines())}
assert sym["_start"] == BASE + CODE and sym["vectors"] % 2048 == 0
sp.run(["llvm-objcopy", "-O", "binary", "--set-section-flags", ".bss=alloc,load,contents", elf, OUT / "probe.bin"], check=True)
image = bytearray(CODE) + (OUT / "probe.bin").read_bytes(); image += bytes(-len(image) % 4096)
seg = struct.pack("<II16sQQQQiiII", 0x19, 72, b"__TEXT", BASE, len(image), 0, len(image), 7, 7, 0, 0)
thread = bytearray(288); struct.pack_into("<4I", thread, 0, 5, 288, 6, 68); struct.pack_into("<Q", thread, 272, BASE + CODE)
image[:32] = struct.pack("<8I", 0xFEEDFACF, 0x100000C, 0, 2, 2, len(seg) + len(thread), 0, 0); image[32:32 + 360] = seg + thread
def node(name, props=(), children=()):
    props = [("name", name.encode() + b"\0"), *props]
    return struct.pack("<II", len(props), len(children)) + b"".join(struct.pack("<32sI", k.encode(), len(v)) + v + bytes(-len(v) % 4) for k, v in props) + b"".join(children)
adt = node("device-tree", [("compatible", b"lenovo,yoga-slim7x\0")], [node("chosen", [("darwinboot-memory-size", struct.pack("<Q", 256 << 20))], [node("memory-map")])])
(OUT / "probe.macho").write_bytes(image); (OUT / "probe.macho.adt").write_bytes(adt); (OUT / "build-id").write_text(BUILD + "\n")
print("probe build", BUILD, len(image), "bytes, device tree", len(adt), "bytes")
