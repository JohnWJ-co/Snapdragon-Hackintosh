/* Clean-room minimal RFC 1951 (DEFLATE) / RFC 1952 (gzip) decompressor. Freestanding, no libc. */
#pragma once
#ifndef X1E_FREESTANDING
#include <stdint.h>
#include <stddef.h>
#endif

struct gz_bits {
    const uint8_t *in;
    size_t len, pos;
    uint64_t buf;
    int n;
};

static inline uint32_t gz_get(struct gz_bits *b, int k) {
    while (b->n < k) {
        if (b->pos >= b->len) return 0;
        b->buf |= (uint64_t)b->in[b->pos++] << b->n;
        b->n += 8;
    }
    uint32_t v = (uint32_t)(b->buf & ((1ULL << k) - 1));
    b->buf >>= k;
    b->n -= k;
    return v;
}

static inline void gz_align(struct gz_bits *b) {
    int drop = b->n & 7;
    b->buf >>= drop;
    b->n -= drop;
}

#define GZ_MAXBITS 15
struct gz_huff {
    int16_t count[GZ_MAXBITS + 1];
    int16_t sym[320];
};

static int gz_build(struct gz_huff *h, const uint8_t *lens, int n) {
    for (int i = 0; i <= GZ_MAXBITS; i++) h->count[i] = 0;
    for (int i = 0; i < n; i++) {
        if (lens[i] > GZ_MAXBITS) return -1;
        h->count[lens[i]]++;
    }
    if (h->count[0] == n) return 0;
    int left = 1;
    for (int i = 1; i <= GZ_MAXBITS; i++) {
        left = (left << 1) - h->count[i];
        if (left < 0) return -1;
    }
    int offs[GZ_MAXBITS + 1];
    offs[1] = 0;
    for (int i = 1; i < GZ_MAXBITS; i++) offs[i + 1] = offs[i] + h->count[i];
    for (int i = 0; i < n; i++) {
        if (lens[i] != 0) h->sym[offs[lens[i]]++] = (int16_t)i;
    }
    return left == 0 ? 0 : 1;
}

static inline int gz_decode(struct gz_bits *b, const struct gz_huff *h) {
    int code = 0, first = 0, idx = 0;
    for (int len = 1; len <= GZ_MAXBITS; len++) {
        if (b->n == 0) {
            if (b->pos >= b->len) return -1;
            b->buf = b->in[b->pos++];
            b->n = 8;
        }
        code |= (int)(b->buf & 1);
        b->buf >>= 1;
        b->n--;
        int c = h->count[len];
        if (code - c < first) return h->sym[idx + (code - first)];
        idx += c;
        first = (first + c) << 1;
        code <<= 1;
    }
    return -1;
}

static int gz_codes(struct gz_bits *b, uint8_t *out, size_t cap, size_t *out_len,
                    const struct gz_huff *lit, const struct gz_huff *dist) {
    static const uint16_t lbase[29] = {
        3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258
    };
    static const uint8_t lext[29] = {
        0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
    };
    static const uint16_t dbase[30] = {
        1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
        1025,1537,2049,3073,4097,6145,8193,12289,16385,24577
    };
    static const uint8_t dext[30] = {
        0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
    };
    for (;;) {
        int s = gz_decode(b, lit);
        if (s < 0) return -1;
        if (s < 256) {
            if (*out_len >= cap) return -2;
            out[(*out_len)++] = (uint8_t)s;
        } else if (s == 256) {
            return 0;
        } else {
            s -= 257;
            if (s >= 29) return -1;
            uint32_t len = lbase[s] + gz_get(b, lext[s]);
            int ds = gz_decode(b, dist);
            if (ds < 0 || ds >= 30) return -1;
            uint32_t d = dbase[ds] + gz_get(b, dext[ds]);
            if (d == 0 || d > *out_len || *out_len + len > cap) return -2;
            for (uint32_t i = 0; i < len; i++) {
                out[*out_len] = out[*out_len - d];
                (*out_len)++;
            }
        }
    }
}

/* Decompresses a gzip stream at src[0..src_len] into dst[0..dst_cap]. Returns bytes written, or < 0 on error. */
static int64_t gunzip_mem(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap) {
    if (src_len < 18 || src[0] != 0x1F || src[1] != 0x8B || src[2] != 8) return -1;
    uint8_t flg = src[3];
    size_t pos = 10;
    if (flg & 4) {
        if (pos + 2 > src_len) return -1;
        uint16_t xlen = (uint16_t)(src[pos] | (src[pos + 1] << 8));
        pos += 2 + xlen;
    }
    if (flg & 8) { while (pos < src_len && src[pos]) pos++; pos++; }
    if (flg & 16) { while (pos < src_len && src[pos]) pos++; pos++; }
    if (flg & 2) pos += 2;
    if (pos >= src_len) return -1;

    struct gz_bits b = { .in = src, .len = src_len, .pos = pos, .buf = 0, .n = 0 };
    struct gz_huff lit, dist;
    size_t out_len = 0;
    int last = 0;
    do {
        last = (int)gz_get(&b, 1);
        int type = (int)gz_get(&b, 2);
        if (type == 0) {
            gz_align(&b);
            uint32_t l = gz_get(&b, 16);
            uint32_t nl = gz_get(&b, 16);
            if ((l ^ 0xFFFFU) != nl || out_len + l > dst_cap) return -2;
            while (b.n >= 8 && l > 0) {
                dst[out_len++] = (uint8_t)(b.buf & 0xFF);
                b.buf >>= 8; b.n -= 8; l--;
            }
            if (b.pos + l > b.len) return -1;
            for (uint32_t i = 0; i < l; i++) dst[out_len++] = b.in[b.pos++];
        } else if (type == 1) {
            uint8_t ll[288], dl[32];
            int i = 0;
            for (; i < 144; i++) ll[i] = 8;
            for (; i < 256; i++) ll[i] = 9;
            for (; i < 280; i++) ll[i] = 7;
            for (; i < 288; i++) ll[i] = 8;
            for (i = 0; i < 32; i++) dl[i] = 5;
            if (gz_build(&lit, ll, 288) < 0 || gz_build(&dist, dl, 32) < 0) return -3;
            if (gz_codes(&b, dst, dst_cap, &out_len, &lit, &dist) < 0) return -4;
        } else if (type == 2) {
            static const uint8_t order[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
            int nlen = (int)gz_get(&b, 5) + 257;
            int ndist = (int)gz_get(&b, 5) + 1;
            int ncode = (int)gz_get(&b, 4) + 4;
            if (nlen > 286 || ndist > 30) return -5;
            uint8_t lens[320];
            for (int i = 0; i < 19; i++) lens[i] = 0;
            for (int i = 0; i < ncode; i++) lens[order[i]] = (uint8_t)gz_get(&b, 3);
            if (gz_build(&lit, lens, 19) < 0) return -6;
            int i = 0;
            while (i < nlen + ndist) {
                int s = gz_decode(&b, &lit);
                if (s < 0) return -7;
                if (s < 16) {
                    lens[i++] = (uint8_t)s;
                } else {
                    uint8_t val = 0;
                    int rep = 0;
                    if (s == 16) {
                        if (i == 0) return -8;
                        val = lens[i - 1];
                        rep = 3 + (int)gz_get(&b, 2);
                    } else if (s == 17) {
                        rep = 3 + (int)gz_get(&b, 3);
                    } else {
                        rep = 11 + (int)gz_get(&b, 7);
                    }
                    if (i + rep > nlen + ndist) return -9;
                    while (rep--) lens[i++] = val;
                }
            }
            if (lens[256] == 0) return -10;
            if (gz_build(&lit, lens, nlen) < 0 || gz_build(&dist, lens + nlen, ndist) < 0) return -11;
            if (gz_codes(&b, dst, dst_cap, &out_len, &lit, &dist) < 0) return -12;
        } else {
            return -13;
        }
    } while (!last);
    return (int64_t)out_len;
}
