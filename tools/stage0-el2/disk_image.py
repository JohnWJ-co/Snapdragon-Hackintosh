"""A sparse copy of the lab target's disk as far as the log needs it: size, partition table, the everyday log's mark. For QEMU."""
import os, struct
SIZE, ISC = 1024209543168, bytes.fromhex("6169646900 67AA11AA11 00306543ECAC".replace(" ", "")); LOG, END = 1996313600 * 512, 1996314624 * 512
PARTS = [(2048, 534527, 1), (534528, 796671, 2), (796672, 336687103, 3), (336687104, 345075711, 1), (345077760, 1995288575, 4), (1995288576, 1996314623, 0), (1996314624, 2000409230, 1)]

def make(path, kind="good"):
    """kind: good; moved (partition 6 ends earlier and 7 covers the place); nodaily; dirty; size (another disk); old (an earlier log is there)."""
    parts = list(PARTS)
    if kind == "moved": parts[5:] = [(1995288576, 1996313599, 0), (1996313600, 2000409230, 1)]
    data = {512: b"EFI PART" + struct.pack("<IIIIQQQQ16sQIII", 0x10000, 92, 0, 0, 1, 2000409263, 34, 2000409230, bytes(16), 2, 128, 128, 0),
            1024: b"".join((ISC if t == 0 else bytes([t]) * 16) + bytes([i + 1]) * 16 + struct.pack("<QQQ", a, b, 0) + bytes(72) for i, (a, b, t) in enumerate(parts)),
            LOG - 512 * 1024: b"X1ELOG01" if kind != "nodaily" else b"X1ELOG0?", LOG - 512: b"E" * 512, END: b"F" * 512}
    if kind == "dirty": data[LOG + 1000] = b"somebody else's"
    if kind == "old": data[LOG] = b"X1ELOG02" + struct.pack("<I", 7)
    if kind == "p2":
        p5_base = PARTS[4][0] * 512
        for mib in (0, 16, 64, 256):
            data[p5_base + mib * 1024 * 1024] = (f"X1E-P2-SLICE-{mib:03d}M-".encode() * 65536)[:1024 * 1024]
    if os.path.exists(path): os.unlink(path)
    with open(path, "wb") as f:
        f.truncate(SIZE - (4096 if kind == "size" else 0))
        for at, d in data.items(): f.seek(at); f.write(d)
    return data

def log(path):
    with open(path, "rb") as f: f.seek(LOG); return f.read(END - LOG)

def untouched(path, data):
    """Nothing outside the log's place was written."""
    def expect(at, n):
        b = bytearray(n)
        for a, d in data.items():
            lo, hi = max(a, at), min(a + len(d), at + n)
            if lo < hi: b[lo - at:hi - at] = d[lo - a:hi - a]
        return bytes(b)
    fd = os.open(path, os.O_RDONLY); at, size = 0, os.fstat(fd).st_size
    try:
        while True:
            try: at = os.lseek(fd, at, os.SEEK_DATA)
            except OSError: return True
            end = os.lseek(fd, at, os.SEEK_HOLE)
            while at < end:
                n = min(end - at, 1 << 20, LOG - at if at < LOG else 1 << 20)
                if not LOG <= at < END:
                    if os.pread(fd, n, at) != expect(at, n): return False
                else: n = min(n, END - at)
                at += n
    finally: os.close(fd)
