#!/usr/bin/env python3
"""Scans a kernel's machine code for instructions that would do the wrong thing in EL2. Reads the raw words of the code segments.
usage: scan-kernel.py <kernel Mach-O or collection> [--el1]     --el1: the file is an EL1 kernel, only list what is there.
In a collection every member is scanned, Apple's kexts too; hits in them are named after the member."""
import collections, struct, sys

# Under HCR_EL2.E2H these *_EL1 / *_EL0 names reach the EL2 registers (Arm ARM, "System register redirection").
REDIRECTED = {(3,0,1,0,0):"SCTLR",(3,0,1,0,2):"CPACR",(3,0,2,0,0):"TTBR0",(3,0,2,0,1):"TTBR1",(3,0,2,0,2):"TCR",(3,0,4,0,0):"SPSR",
    (3,0,4,0,1):"ELR",(3,0,5,1,0):"AFSR0",(3,0,5,1,1):"AFSR1",(3,0,5,2,0):"ESR",(3,0,6,0,0):"FAR",(3,0,10,2,0):"MAIR",
    (3,0,10,3,0):"AMAIR",(3,0,12,0,0):"VBAR",(3,0,13,0,1):"CONTEXTIDR",(3,0,14,1,0):"CNTKCTL"}
SAME = {(3,0,13,0,4):"TPIDR_EL1",(3,0,7,4,0):"PAR_EL1",(2,0,0,2,2):"MDSCR_EL1",(3,2,0,0,0):"CSSELR_EL1",(3,1,0,0,0):"CCSIDR_EL1",
    (3,1,0,0,1):"CLIDR_EL1",(3,0,1,0,1):"ACTLR_EL1",(3,0,4,1,0):"SP_EL0",(3,4,4,1,0):"SP_EL1",(3,0,4,2,2):"CurrentEL",(3,0,4,2,0):"SPSel",
    (3,0,4,2,3):"PAN",(3,0,4,2,4):"UAO",(2,0,1,0,4):"OSLAR_EL1",(2,0,1,3,4):"OSDLR_EL1",(3,0,12,1,1):"DISR_EL1"}
# The virtual timer names would reach CNTHV (interrupt 28), which nobody handles; CNTP would reach the kernel's own timer behind its back.
BAD = {(3,3,14,3,0):"CNTV_TVAL_EL0",(3,3,14,3,1):"CNTV_CTL_EL0",(3,3,14,3,2):"CNTV_CVAL_EL0",(3,3,14,2,0):"CNTP_TVAL_EL0",
    (3,3,14,2,1):"CNTP_CTL_EL0",(3,3,14,2,2):"CNTP_CVAL_EL0",(3,4,14,0,6):"CNTPOFF_EL2",(3,4,4,1,0):"SP_EL1"}

# Listed, not refused: set/way cache cleaning is under suspicion for the resets of 2026-12-25 (x1e-setway=, osfmk/arm/x1e_smp_trace.h).
SETWAY = {0xD5087640:"dc isw", 0xD5087A40:"dc csw", 0xD5087E40:"dc cisw"}

def members(d):
    """(name, where its Mach-O header is). A plain kernel is one member; a collection (MH_FILESET, type 12) lists its own."""
    if struct.unpack_from("<I", d, 12)[0] != 12: yield "", 0; return
    off = 32
    for _ in range(struct.unpack_from("<I", d, 16)[0]):
        cmd, size = struct.unpack_from("<II", d, off)
        if cmd == 0x80000035: at, name = struct.unpack_from("<QI", d, off + 16); yield d[off + name:off + size].split(b"\0")[0].decode(), at
        off += size

def segments(d, member="", at=0):
    assert struct.unpack_from("<I", d, at)[0] == 0xFEEDFACF, "not a 64-bit Mach-O"
    off = at + 32
    for _ in range(struct.unpack_from("<I", d, at + 16)[0]):
        cmd, size = struct.unpack_from("<II", d, off)
        if cmd == 0x19:
            for i in range(struct.unpack_from("<I", d, off + 64)[0]):
                s = off + 72 + i * 80; sect = d[s:s+16].rstrip(b"\0").decode(); seg = d[s+16:s+32].rstrip(b"\0").decode()
                addr, n, o = struct.unpack_from("<QQI", d, s + 32); flags = struct.unpack_from("<I", d, s + 64)[0]
                if flags & 0x80000400 and n: yield seg, sect, addr, d[o:o+n], member
        elif cmd == 2 and member in ("", "com.apple.kernel"): symtab.append(struct.unpack_from("<IIII", d, off + 8))
        off += size

symtab = []; data = open(sys.argv[1], "rb").read(); el1 = "--el1" in sys.argv; code = [c for name, at in members(data) for c in segments(data, name, at)]; owner = [(c[2], c[2] + len(c[3]), c[4]) for c in code if c[4] not in ("", "com.apple.kernel")]; syms = []
if symtab:
    so, n, st, _ = symtab[0]
    for i in range(n):
        x, t, _, _, v = struct.unpack_from("<IBBHQ", data, so + i * 16)
        if not t & 0xE0 and t & 0xE == 0xE: syms.append((v, x))
    syms.sort()
import bisect
def where(a):
    for low, high, name in owner:
        if low <= a < high: return f"{name} {a:#x}"
    i = bisect.bisect_right(syms, (a, 1 << 40)) - 1
    if i < 0: return hex(a)
    p = symtab[0][2] + syms[i][1]; return "%s+0x%x" % (data[p:data.index(b"\0", p)].decode(), a - syms[i][0])
hits = collections.defaultdict(list); regs = collections.Counter(); words = 0
for seg, sect, addr, b, _ in code:
    ws = struct.unpack("<%dI" % (len(b) // 4), b[:len(b) // 4 * 4]); words += len(ws)
    for i, w in enumerate(ws):
        if w & 0xFFE0001F == 0xD4000002: hits["hvc"].append(addr + i * 4)
        elif w & 0xFFE0001F == 0xD4000003: hits["smc"].append(addr + i * 4)
        elif w & 0xFFD00000 == 0xD5100000:
            r = (2 + (w >> 19 & 1), w >> 16 & 7, w >> 12 & 15, w >> 8 & 15, w >> 5 & 7); rd = w >> 21 & 1
            regs[r, rd] += 1
            if r in BAD: hits[("read " if rd else "write ") + BAD[r]].append(addr + i * 4)
        elif w & 0xFFFFFFE0 in SETWAY: hits[SETWAY[w & 0xFFFFFFE0]].append(addr + i * 4)
        elif w & 0xFFF8F01F == 0xD500401F and (w >> 16 & 7, w >> 5 & 7) == (0, 5): hits["msr SPSel"].append(addr + i * 4)
print("%d instructions in %d code sections" % (words, len(code)) + (" of " + ", ".join(sorted({c[4] for c in code})) if owner else ""))
for k in sorted(hits):
    v = hits[k]; print("%-22s %3d  %s" % (k, len(v), ", ".join(where(a) for a in v[:6]) + (" …" if len(v) > 6 else "")))
print("EL2 registers named directly:", ", ".join("S%d_%d_C%d_C%d_%d %s×%d" % (*r, "r" if rd else "w", n) for (r, rd), n in sorted(regs.items()) if r[1] == 4 and r[0] == 3))
other = [("S%d_%d_C%d_C%d_%d" % r, "r" if rd else "w", n) for (r, rd), n in sorted(regs.items())
         if r[0] == 3 and r[1] == 0 and r not in REDIRECTED and r not in SAME and not (r[2] == 0) and not (r[2] == 12 and r[3] >= 8) and not (r[2] == 2 and r[3] in (1, 2, 3)) and not (r[2]==4 and r[3]==6)]
print("other EL1 registers, not redirected:", ", ".join("%s %s×%d" % x for x in other) or "none")
keys = sorted({(r[3] - 1) * 4 + r[4] for (r, rd) in regs if r[:3] == (3, 0, 2) and r[3] in (1, 2, 3) and not rd})
print("pointer authentication key registers written: %d of 10" % len(keys))      # nobody else does it in EL2: runs 1 to 7 of E3 failed over it
if not el1 and keys != list(range(10)): hits["missing key registers"] = []
bad = [k for k in hits if k in ("hvc", "missing key registers") or k.split(" ")[-1] in BAD.values()]
if not el1: print("RESULT:", "ok" if not bad else "look at " + ", ".join(sorted(bad))); sys.exit(bool(bad))
