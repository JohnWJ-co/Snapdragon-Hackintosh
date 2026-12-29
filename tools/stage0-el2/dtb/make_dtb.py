#!/usr/bin/env python3
"""Cut the Yoga Slim 7x device tree down to what el2boot.efi / E0a needs: CPUs, PSCI, memory,
interrupt controller, timer, and a disabled gpu/zap-shader marker node.
usage: make_dtb.py <slim7x-el2.dtb | x1e80100-lenovo-yoga-slim7x.dtb> <out.dtb>

Accepts either a compiled slim7x-el2.dtb (reproduces the original E0a e0a.dtb byte-for-byte) or
a stock distro x1e80100-lenovo-yoga-slim7x.dtb (produces a semantically equivalent 6462 B DTB with
zap-shader marked disabled).

The Linux E0a kernel has SMMU, regulator, firmware-call and clock drivers built in. They start as soon
as their nodes exist, even with no module loaded, so for this minimal EL2 tree those nodes are omitted."""
import struct, sys

def parse(d):
    magic, total, o_struct, o_str, o_rsv, ver, compat, boot = struct.unpack_from(">8I", d)
    assert magic == 0xD00DFEED and compat <= 17
    rsv, p = [], o_rsv
    while (e := struct.unpack_from(">2Q", d, p)) != (0, 0): rsv.append(e); p += 16
    p, stack, root = o_struct, [], None
    while True:
        tok, = struct.unpack_from(">I", d, p); p += 4
        if tok == 1:
            e = d.index(0, p); node = {"name": d[p:e].decode(), "props": {}, "kids": []}; p = (e + 4) & ~3
            if stack: stack[-1]["kids"].append(node)
            else: root = node
            stack.append(node)
        elif tok == 2: stack.pop()
        elif tok == 3:
            n, s = struct.unpack_from(">2I", d, p); p += 8
            name = d[o_str + s:d.index(0, o_str + s)].decode()
            stack[-1]["props"][name] = d[p:p + n]; p = (p + n + 3) & ~3
        elif tok == 9: return root, rsv, boot
        else: assert tok == 4, tok

def build(root, rsv, boot):
    strings, at, out = bytearray(), {}, bytearray()
    def walk(n):
        out.extend(struct.pack(">I", 1) + n["name"].encode() + b"\0"); out.extend(bytes(-len(out) % 4))
        for k, v in n["props"].items():
            if k not in at: at[k] = len(strings); strings.extend(k.encode() + b"\0")
            out.extend(struct.pack(">3I", 3, len(v), at[k]) + v); out.extend(bytes(-len(out) % 4))
        for c in n["kids"]: walk(c)
        out.extend(struct.pack(">I", 2))
    walk(root); out.extend(struct.pack(">I", 9))
    r = b"".join(struct.pack(">2Q", *e) for e in rsv + [(0, 0)])
    a = 40 + len(r); b = a + len(out)
    return struct.pack(">10I", 0xD00DFEED, b + len(strings), a, b, 40, 17, 16, boot, len(strings), len(out)) + r + out + strings

def kid(n, name): return next(c for c in n["kids"] if c["name"] == name)
def keep(n, names): n["kids"] = [c for c in n["kids"] if c["name"] in names]
def drop(n, *props):
    for p in props: n["props"].pop(p, None)
def nodes(n, path=""):
    yield path or "/", n
    for c in n["kids"]: yield from nodes(c, f"{path}/{c['name']}")

def main(src, dst):
    root, rsv, boot = parse(open(src, "rb").read())
    before = {p: n for p, n in nodes(parse(open(src, "rb").read())[0])}
    keep(root, {"chosen", "cpus", "memory@80000000", "psci", "reserved-memory", "soc@0", "timer"})
    drop(kid(root, "chosen"), "stdout-path")                       # a serial port that is not described any more
    cpus = kid(root, "cpus"); cpus["kids"] = [c for c in cpus["kids"] if c["name"].startswith("cpu")]
    for c in cpus["kids"]: drop(c, "power-domains", "power-domain-names", "#cooling-cells")
    kid(root, "psci")["kids"] = []
    for r in kid(root, "reserved-memory")["kids"]:                 # same ranges, but no driver for them
        if r["props"].get("compatible", b"").startswith(b"qcom,"): drop(r, "compatible", "hwlocks")
    soc = kid(root, "soc@0"); keep(soc, {"interrupt-controller@17000000", "gpu@3d00000"})
    kid(soc, "interrupt-controller@17000000")["kids"] = []         # no devices, so no message interrupts
    gpu = kid(soc, "gpu@3d00000"); zap = kid(gpu, "zap-shader")    # el2boot refuses a tree without this mark
    gpu["props"] = {"compatible": gpu["props"]["compatible"], "status": b"disabled\0"}
    gpu["kids"] = [zap]; zap["props"] = {"status": b"disabled\0"}
    open(dst, "wb").write(build(root, rsv, boot))

    # read it back and check it
    new = {p: n for p, n in nodes(parse(open(dst, "rb").read())[0])}
    assert set(new) <= set(before)
    for p, n in new.items():
        for k, v in n["props"].items(): assert before[p]["props"].get(k) == v or (p, k) in (("/soc@0/gpu@3d00000", "status"), ("/soc@0/gpu@3d00000/zap-shader", "status")), (p, k)
    rng = lambda t: {p: n["props"].get("reg") for p, n in t.items() if p.startswith("/reserved-memory/")}
    assert rng(new) == rng(before) and len(rng(new)) > 30
    handles = {n["props"]["phandle"] for n in new.values() if "phandle" in n["props"]}
    for p, n in new.items():
        for k in ("interrupt-parent", "next-level-cache", "cpu"):
            if k in n["props"]: assert n["props"][k] in handles, (p, k)
    active = sorted({n["props"]["compatible"].split(b"\0")[0].decode() for n in new.values()
                     if "compatible" in n["props"] and n["props"].get("status", b"okay\0") in (b"okay\0", b"ok\0")})
    assert active == ["arm,armv8-timer", "arm,gic-v3", "arm,psci-1.0", "cache", "lenovo,yoga-slim7x", "qcom,oryon", "shared-dma-pool",
                      "simple-bus"], active
    n_cpu = sum(n["props"].get("device_type") == b"cpu\0" for n in new.values())
    assert n_cpu == 12 and new["/timer"]["props"]["interrupts"][36:44] == struct.pack(">2I", 1, 10)   # EL2 physical timer
    print(f"{dst}: {len(new)} of {len(before)} nodes, {n_cpu} CPUs, {len(rng(new))} reserved ranges, active: {', '.join(active)}")

main(*sys.argv[1:])
