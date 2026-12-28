/* P2 read-only disk verification tool (no libc, Darwin static arm64).
 * 1. Waits for /dev/rdisk0 (up to 15 s).
 * 2. Verifies writes to /dev/rdisk0 are refused.
 * 3. Reads GPT (LBA 0..33), prints SHA-256 and partition table summary.
 * 4. Finds Apple APFS partition (7C3457EF-0000-11AA-AA11-00306543ECAC) or falls back to partition 5 (QEMU),
 *    hashes 1 MiB slices at offsets 0, 16, 64, 256 MiB (skipping out-of-range slices).
 * 5. Sequentially reads <read_mib> MiB in 1 MiB chunks from target partition start and reports throughput.
 */
#include "e4_common.h"

#define SYS_pread  153
#define SYS_lseek  199
#define O_RDWR_D   2
#define O_RDONLY_D 0
#define CHUNK_SZ   (1024U * 1024U)
#define GPT_BYTES  (34U * 512U)

static int cons = 1;
static uint8_t g_buf[CHUNK_SZ] __attribute__((aligned(4096)));

/* ---- Minimal SHA-256 (FIPS 180-4) ---- */
static const uint32_t K256[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u,
};
static inline uint32_t ror32(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }

struct sha256_ctx {
    uint32_t h[8];
    uint64_t total;
    uint8_t buf[64];
    size_t blen;
};

static void sha256_init(struct sha256_ctx *c) {
    c->h[0] = 0x6a09e667u; c->h[1] = 0xbb67ae85u; c->h[2] = 0x3c6ef372u; c->h[3] = 0xa54ff53au;
    c->h[4] = 0x510e527fu; c->h[5] = 0x9b05688cu; c->h[6] = 0x1f83d9abu; c->h[7] = 0x5be0cd19u;
    c->total = 0; c->blen = 0;
}

static void sha256_block(struct sha256_ctx *c, const uint8_t b[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)b[i*4] << 24) | ((uint32_t)b[i*4+1] << 16) | ((uint32_t)b[i*4+2] << 8) | b[i*4+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror32(w[i-15], 7) ^ ror32(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = ror32(w[i-2], 17) ^ ror32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=c->h[0], d0=c->h[1], e0=c->h[2], d=c->h[3], e=c->h[4], f=c->h[5], g=c->h[6], h=c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + K256[i] + w[i];
        uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        uint32_t maj = (a & d0) ^ (a & e0) ^ (d0 & e0);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1; d = e0; e0 = d0; d0 = a; a = t1 + t2;
    }
    c->h[0]+=a; c->h[1]+=d0; c->h[2]+=e0; c->h[3]+=d; c->h[4]+=e; c->h[5]+=f; c->h[6]+=g; c->h[7]+=h;
}

static void sha256_update(struct sha256_ctx *c, const uint8_t *p, size_t n) {
    c->total += n;
    while (n > 0) {
        size_t take = 64 - c->blen;
        if (take > n) take = n;
        memcpy(c->buf + c->blen, p, take);
        c->blen += take; p += take; n -= take;
        if (c->blen == 64) { sha256_block(c, c->buf); c->blen = 0; }
    }
}

static void sha256_final(struct sha256_ctx *c, uint8_t out[32]) {
    uint64_t bits = c->total * 8ULL;
    uint8_t pad = 0x80;
    sha256_update(c, &pad, 1);
    pad = 0;
    while (c->blen != 56) sha256_update(c, &pad, 1);
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++) lenb[i] = (uint8_t)(bits >> (56 - i * 8));
    sha256_update(c, lenb, 8);
    for (int i = 0; i < 8; i++) {
        out[i*4]   = (uint8_t)(c->h[i] >> 24);
        out[i*4+1] = (uint8_t)(c->h[i] >> 16);
        out[i*4+2] = (uint8_t)(c->h[i] >> 8);
        out[i*4+3] = (uint8_t)(c->h[i]);
    }
}

static void put_sha256(struct line *l, const uint8_t d[32]) {
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32 && l->n + 2 < sizeof(l->s); i++) {
        l->s[l->n++] = hx[d[i] >> 4];
        l->s[l->n++] = hx[d[i] & 15];
    }
}

static uint64_t rd64_le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}
static uint32_t rd32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static int mem_eq(const uint8_t *a, const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

static int64_t pread_exact(int fd, uint8_t *buf, size_t len, uint64_t off) {
    size_t got = 0;
    while (got < len) {
        int e = 0;
        int64_t r = darwin_syscall6(SYS_pread, (uint64_t)fd, (uint64_t)(buf + got), len - got, off + got, 0, 0, &e);
        if (r < 0 || e != 0) return -(e ? e : 5);
        if (r == 0) return (int64_t)got;
        got += (size_t)r;
    }
    return (int64_t)got;
}

static void print_hash(const char *label, const uint8_t *data, size_t len) {
    struct sha256_ctx ctx;
    uint8_t dig[32];
    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, dig);
    struct line l = { .n = 0 };
    put(&l, "[p2] P2_HASH "); put(&l, label); put(&l, " "); put_sha256(&l, dig);
    say(cons, &l);
}

__attribute__((used)) static void p2_main(uint64_t *sp) {
    char **argv = (char **)(sp + 1);
    uint64_t read_mib = (sp[0] > 1) ? parse(argv[1]) : 64ULL;
    if (read_mib == 0) read_mib = 64ULL;

    cons = sys_open("/dev/console", O_RDWR_D, 0);
    if (cons < 0) cons = 1;

    struct line l = { .n = 0 };
    put(&l, "[p2] waiting for /dev/rdisk0 (read_mib="); num(&l, read_mib); put(&l, ")"); say(cons, &l);

    int fd = -1;
    for (int i = 0; i < 60; i++) {
        int e = 0;
        int64_t r = darwin_syscall6(SYS_open, (uint64_t)"/dev/rdisk0", O_RDONLY_D, 0, 0, 0, 0, &e);
        if (r >= 0 && e == 0) { fd = (int)r; break; }
        sleep_us(250000);
    }
    if (fd < 0) {
        put(&l, "[p2] ERROR: /dev/rdisk0 did not appear"); say(cons, &l);
        put(&l, "[p2] P2 DISK RESULT: FAIL (no rdisk0)"); say(cons, &l);
        sys_exit(1);
    }

    /* 1. Verify write refusal on raw disk. */
    int wr_refused = 0;
    {
        int e = 0;
        int64_t wfd = darwin_syscall6(SYS_open, (uint64_t)"/dev/rdisk0", O_RDWR_D, 0, 0, 0, 0, &e);
        if (wfd < 0 || e != 0) {
            wr_refused = 1;
            put(&l, "[p2] write-refusal open(O_RDWR) refused errno="); num(&l, (uint64_t)e); say(cons, &l);
        } else {
            int we = 0;
            int64_t wn = darwin_syscall6(SYS_write, (uint64_t)wfd, (uint64_t)g_buf, 4096, 0, 0, 0, &we);
            (void)sys_close((int)wfd);
            if (wn < 0 || we != 0) {
                wr_refused = 1;
                put(&l, "[p2] write-refusal write(4096) refused errno="); num(&l, (uint64_t)we); say(cons, &l);
            } else {
                put(&l, "[p2] ERROR: write to /dev/rdisk0 unexpectedly succeeded!"); say(cons, &l);
            }
        }
    }

    /* 2. Read GPT (LBA 0..33 = 17408 bytes). */
    int64_t got = pread_exact(fd, g_buf, GPT_BYTES, 0);
    if (got != (int64_t)GPT_BYTES) {
        put(&l, "[p2] ERROR: read GPT failed got="); num(&l, (uint64_t)(got < 0 ? -got : got)); say(cons, &l);
        put(&l, "[p2] P2 DISK RESULT: FAIL (gpt read)"); say(cons, &l);
        sys_exit(2);
    }
    print_hash("gpt_0_33", g_buf, GPT_BYTES);

    static const uint8_t kEfiPart[8] = { 'E','F','I',' ','P','A','R','T' };
    static const uint8_t kApfsGuid[16] = {
        0xEF,0x57,0x34,0x7C,0x00,0x00,0xAA,0x11,0xAA,0x11,0x00,0x30,0x65,0x43,0xEC,0xAC
    };
    if (!mem_eq(g_buf + 512, kEfiPart, 8)) {
        put(&l, "[p2] ERROR: bad GPT signature"); say(cons, &l);
        put(&l, "[p2] P2 DISK RESULT: FAIL (gpt sig)"); say(cons, &l);
        sys_exit(3);
    }
    uint32_t nent = rd32_le(g_buf + 512 + 80);
    uint32_t esz = rd32_le(g_buf + 512 + 84);
    if (esz != 128 || nent > 128) nent = 128;

    uint64_t apfs_first = 0, apfs_last = 0;
    uint64_t p5_first = 0, p5_last = 0;
    for (uint32_t i = 0; i < nent; i++) {
        const uint8_t *e = g_buf + 1024 + i * 128;
        uint64_t first = rd64_le(e + 32), last = rd64_le(e + 40);
        if (first == 0 && last == 0) continue;
        put(&l, "[p2] GPT p"); num(&l, i + 1); put(&l, " lba="); num(&l, first); put(&l, ".."); num(&l, last);
        if (mem_eq(e, kApfsGuid, 16)) {
            put(&l, " (APFS)");
            if (apfs_first == 0) { apfs_first = first; apfs_last = last; }
        }
        say(cons, &l);
        if (i == 4) { p5_first = first; p5_last = last; }
    }

    const char *tgt_name = apfs_first ? "apfs" : "p5";
    uint64_t t_first = apfs_first ? apfs_first : p5_first;
    uint64_t t_last = apfs_first ? apfs_last : p5_last;
    if (t_first == 0 || t_last <= t_first) {
        put(&l, "[p2] ERROR: no target partition found"); say(cons, &l);
        put(&l, "[p2] P2 DISK RESULT: FAIL (no target)"); say(cons, &l);
        sys_exit(4);
    }
    uint64_t t_bytes = (t_last - t_first + 1) * 512ULL;
    uint64_t t_base = t_first * 512ULL;
    put(&l, "[p2] target="); put(&l, tgt_name); put(&l, " start_lba="); num(&l, t_first); put(&l, " mib="); num(&l, t_bytes >> 20); say(cons, &l);

    /* 3. Hash 1 MiB slices at fixed offsets. */
    static const uint64_t offs_mib[4] = { 0, 16, 64, 256 };
    static const char *labels_apfs[4] = { "apfs_0m", "apfs_16m", "apfs_64m", "apfs_256m" };
    static const char *labels_p5[4]   = { "p5_0m",   "p5_16m",   "p5_64m",   "p5_256m" };
    int hashes_ok = 1;
    for (int i = 0; i < 4; i++) {
        uint64_t rel = offs_mib[i] * CHUNK_SZ;
        if (rel + CHUNK_SZ > t_bytes) continue;
        int64_t r = pread_exact(fd, g_buf, CHUNK_SZ, t_base + rel);
        if (r != (int64_t)CHUNK_SZ) {
            put(&l, "[p2] ERROR: slice read failed off_mib="); num(&l, offs_mib[i]); say(cons, &l);
            hashes_ok = 0;
            break;
        }
        print_hash(apfs_first ? labels_apfs[i] : labels_p5[i], g_buf, CHUNK_SZ);
    }

    /* 4. Sequential read benchmark (0 errors, 0 timeouts). */
    uint64_t max_mib = t_bytes >> 20;
    if (read_mib > max_mib) read_mib = max_mib;
    uint64_t hz = counter_hz();
    uint64_t t0 = counter();
    int seq_ok = 1;
    uint64_t done_mib = 0;
    for (uint64_t m = 0; m < read_mib; m++) {
        int64_t r = pread_exact(fd, g_buf, CHUNK_SZ, t_base + m * CHUNK_SZ);
        if (r != (int64_t)CHUNK_SZ) {
            put(&l, "[p2] ERROR: seq read failed at mib="); num(&l, m); say(cons, &l);
            seq_ok = 0;
            break;
        }
        done_mib++;
    }
    uint64_t dt_ms = hz ? ((counter() - t0) * 1000ULL / hz) : 0;
    uint64_t mibs = (dt_ms > 0) ? (done_mib * 1000ULL / dt_ms) : 0;
    put(&l, "[p2] seq read done_mib="); num(&l, done_mib); put(&l, " ms="); num(&l, dt_ms); put(&l, " MiB/s="); num(&l, mibs); say(cons, &l);

    (void)sys_close(fd);
    int ok = wr_refused && hashes_ok && seq_ok && (done_mib == read_mib);
    put(&l, "[p2] P2 DISK RESULT: "); put(&l, ok ? "PASS" : "FAIL");
    put(&l, " (wr_refused="); num(&l, (uint64_t)wr_refused);
    put(&l, " hashes="); num(&l, (uint64_t)hashes_ok);
    put(&l, " seq_mib="); num(&l, done_mib); put(&l, ")"); say(cons, &l);
    sys_exit(ok ? 0 : 5);
}
ENTRY("_p2_main")
