#!/usr/bin/env python3
"""Fetches the log that a test kernel with x1e-nlog=2 left on the lab target's SSD, over SSH to its Windows. Reads only.
usage: fetch-log.py [output file]            or, for a 512 KiB copy that is already here:  fetch-log.py --raw <copy> [output file]
The address is in the kernel's osfmk/arm/x1e_nlog.h (patches/xnu-el2/0003-monitor.patch). WIN_IP as in target.sh."""
import base64, os, pathlib, struct, subprocess as sp, sys
LBA, SIZE, PAGE = 1996313600, 128 * 4096, 4096; TEXT = SIZE - PAGE

def parse(d):
    """(header, text); text is what the ring still holds, oldest first."""
    if len(d) != SIZE: raise ValueError(f"{len(d)} bytes instead of {SIZE}")
    if d[:8] != b"X1ELOG02": raise ValueError("no log there: " + ("the place is empty" if not any(d) else repr(d[:8])))
    boots, sequence, length, capacity, finished = struct.unpack_from("<IIQII", d, 8); build = d[32:96].split(b"\0")[0].decode(errors="replace")
    if capacity != TEXT: raise ValueError("another layout")
    body = d[PAGE:]; at = length % TEXT; text = body[:length] if length <= TEXT else body[at:] + body[:at]
    return {"log": boots, "writes": sequence, "bytes": length, "ended with a restart": bool(finished), "kernel": build, "start lost": length > TEXT}, text.decode("utf-8", "replace")

def fetch():
    c = f"""$ProgressPreference='SilentlyContinue';$s=[IO.File]::Open('\\\\.\\PhysicalDrive0','Open','Read','ReadWrite');$b=New-Object byte[] {SIZE};$s.Position=[int64]{LBA * 512};$n=$s.Read($b,0,$b.Length);$s.Close();if($n -ne $b.Length){{exit 1}};[Convert]::ToBase64String($b)"""
    ip = os.environ.get("WIN_IP") or sys.exit("set WIN_IP (target Windows IP)")
    user = os.environ.get("WIN_USER", "Administrator")
    key = pathlib.Path(os.environ.get("X1E_LAB_KEY", str(pathlib.Path.home() / ".ssh/id_ed25519")))
    r = sp.run(["ssh", "-i", key, "-o", "IdentitiesOnly=yes", "-o", "ConnectTimeout=8", "-o", "BatchMode=yes", f"{user}@{ip}",
                "powershell -NoProfile -EncodedCommand " + base64.b64encode(c.encode("utf-16le")).decode()], stdout=sp.PIPE, stderr=sp.DEVNULL, timeout=90)
    if r.returncode: sys.exit("could not read the target's disk")
    return base64.b64decode(b"".join(r.stdout.split()))

if __name__ == "__main__":
    a = sys.argv[1:]; raw = pathlib.Path(a[1]).read_bytes() if a[:1] == ["--raw"] else fetch(); out = a[2:3] if a[:1] == ["--raw"] else a[:1]
    try: head, text = parse(raw)
    except ValueError as e: sys.exit(str(e))
    print(", ".join(f"{k}: {v}" for k, v in head.items()), file=sys.stderr)
    if out: pathlib.Path(out[0]).write_text(text)
    else: print(text)
