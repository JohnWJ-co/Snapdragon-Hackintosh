// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit tests for X1ESoftwareAES / X1EBlockModes.hpp:
// verifies NIST SP800-38A KAT, FairPlayIOKit GID (0x89d) / UID / Image4 (2212) synthetic
// device-key ECB (op=2/3) & CBC (op=0/1) support, nullable IV for ECB, in-place (in==out)
// 0x400-byte round-trips, determinism across reboots, and !modesReady fallback guard.

#include <CommonCrypto/CommonCryptor.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

struct IOAESIV {
    uint8_t bytes[16];
};

struct IOAESKeyData {
    uint32_t bits;
    uint8_t bytes[32];
    uint32_t selector;
};

enum IOAESOperation : uint32_t {
    kX1EAESEncrypt = 0,
    kX1EAESDecrypt = 1,
};

struct aes_encrypt_ctx {
    uint8_t key[32];
    int keyLen;
};

struct aes_decrypt_ctx {
    uint8_t key[32];
    int keyLen;
};

static void secureZero(void *ptr, size_t len)
{
    volatile uint8_t *p = static_cast<volatile uint8_t *>(ptr);
    while (len--) {
        *p++ = 0;
    }
}

static int aes_encrypt_key(const unsigned char *key, int key_len, aes_encrypt_ctx *cx)
{
    if (!key || !cx || (key_len != 16 && key_len != 24 && key_len != 32)) {
        return -1;
    }
    memcpy(cx->key, key, static_cast<size_t>(key_len));
    cx->keyLen = key_len;
    return 0;
}

static int aes_decrypt_key(const unsigned char *key, int key_len, aes_decrypt_ctx *cx)
{
    if (!key || !cx || (key_len != 16 && key_len != 24 && key_len != 32)) {
        return -1;
    }
    memcpy(cx->key, key, static_cast<size_t>(key_len));
    cx->keyLen = key_len;
    return 0;
}

static int aes_encrypt_cbc(const unsigned char *ibuf, const unsigned char *in_iv,
                           unsigned int num_blk, unsigned char *obuf, aes_encrypt_ctx *cx)
{
    size_t outMoved = 0;
    const size_t bytes = static_cast<size_t>(num_blk) * 16u;
    std::vector<uint8_t> tmp(bytes);
    CCCryptorStatus st = CCCrypt(kCCEncrypt, kCCAlgorithmAES, 0,
                                 cx->key, static_cast<size_t>(cx->keyLen),
                                 in_iv, ibuf, bytes, tmp.data(), tmp.size(), &outMoved);
    if (st != kCCSuccess || outMoved != bytes) {
        return -1;
    }
    memcpy(obuf, tmp.data(), bytes);
    return 0;
}

static int aes_decrypt_cbc(const unsigned char *ibuf, const unsigned char *in_iv,
                           unsigned int num_blk, unsigned char *obuf, aes_decrypt_ctx *cx)
{
    size_t outMoved = 0;
    const size_t bytes = static_cast<size_t>(num_blk) * 16u;
    std::vector<uint8_t> tmp(bytes);
    CCCryptorStatus st = CCCrypt(kCCDecrypt, kCCAlgorithmAES, 0,
                                 cx->key, static_cast<size_t>(cx->keyLen),
                                 in_iv, ibuf, bytes, tmp.data(), tmp.size(), &outMoved);
    if (st != kCCSuccess || outMoved != bytes) {
        return -1;
    }
    memcpy(obuf, tmp.data(), bytes);
    return 0;
}

static int runAesCbcChunk(const uint8_t *inBuf, uint8_t *outBuf, size_t len,
                          uint8_t chainIv[16], const IOAESKeyData &key, IOAESOperation op)
{
    uint8_t nextChain[16];
    int rc = 0;
    if (op == kX1EAESDecrypt) {
        memcpy(nextChain, inBuf + len - 16, 16);
        aes_decrypt_ctx decCtx;
        rc = aes_decrypt_key(key.bytes, static_cast<int>(key.bits / 8), &decCtx);
        if (rc == 0) {
            rc = aes_decrypt_cbc(inBuf, chainIv, static_cast<unsigned int>(len / 16), outBuf, &decCtx);
        }
        secureZero(&decCtx, sizeof(decCtx));
    } else {
        aes_encrypt_ctx encCtx;
        rc = aes_encrypt_key(key.bytes, static_cast<int>(key.bits / 8), &encCtx);
        if (rc == 0) {
            rc = aes_encrypt_cbc(inBuf, chainIv, static_cast<unsigned int>(len / 16), outBuf, &encCtx);
            if (rc == 0) {
                memcpy(nextChain, outBuf + len - 16, 16);
            }
        }
        secureZero(&encCtx, sizeof(encCtx));
    }
    if (rc == 0) {
        memcpy(chainIv, nextChain, 16);
    }
    secureZero(nextChain, sizeof(nextChain));
    return rc;
}

#include "X1EBlockModes.hpp"

namespace {

void testNistKat()
{
    assert(x1eBlockModesKAT());
}

void testRequestValidationPolicy()
{
    // FairPlayIOKit GID (0x89d = 2205), UID (0x100), and Image4 nonce (2212) selectors:
    const uint32_t hwSelectors[] = { 0x89du, 0x100u, 2212u };
    for (uint32_t sel : hwSelectors) {
        // CBC (0/1): allowed with IV, rejected without IV
        assert(x1eValidateAesRequest(true, sel, 128u, 0x400u, true, 0u) == 0);
        assert(x1eValidateAesRequest(true, sel, 128u, 0x400u, true, 1u) == 0);
        assert(x1eValidateAesRequest(true, sel, 128u, 0x400u, false, 0u) == -1);
        assert(x1eValidateAesRequest(true, sel, 128u, 0x400u, false, 1u) == -1);

        // ECB (2/3): allowed with OR without IV when modesReady == true
        assert(x1eValidateAesRequest(true, sel, 128u, 0x400u, true, 2u) == 0);
        assert(x1eValidateAesRequest(true, sel, 128u, 0x400u, false, 2u) == 0);
        assert(x1eValidateAesRequest(true, sel, 256u, 0x10u, true, 3u) == 0);
        assert(x1eValidateAesRequest(true, sel, 256u, 0x10u, false, 3u) == 0);

        // CTR (4/5): still unsupported for synthetic device selectors
        assert(x1eValidateAesRequest(true, sel, 128u, 0x400u, true, 4u) == -2);
        assert(x1eValidateAesRequest(true, sel, 128u, 0x400u, true, 5u) == -2);

        // If KAT failed (!modesReady), ECB must fall back to unsupported
        assert(x1eValidateAesRequest(false, sel, 128u, 0x400u, true, 0u) == 0);
        assert(x1eValidateAesRequest(false, sel, 128u, 0x400u, true, 2u) == -2);
        assert(x1eValidateAesRequest(false, sel, 128u, 0x400u, true, 3u) == -2);
    }

    // Software keys (selector == 0): CBC, ECB (nullable IV), CTR (non-null IV)
    assert(x1eValidateAesRequest(true, 0u, 256u, 32u, true, 0u) == 0);
    assert(x1eValidateAesRequest(true, 0u, 256u, 32u, false, 2u) == 0);
    assert(x1eValidateAesRequest(true, 0u, 256u, 32u, false, 3u) == 0);
    assert(x1eValidateAesRequest(true, 0u, 256u, 32u, true, 4u) == 0);
    assert(x1eValidateAesRequest(true, 0u, 256u, 32u, false, 4u) == -1);
    assert(x1eValidateAesRequest(true, 0u, 256u, 32u, true, 6u) == -2);
    assert(x1eValidateAesRequest(false, 0u, 256u, 32u, true, 2u) == -2);

    // Bad lengths & key sizes
    assert(x1eValidateAesRequest(true, 0x89du, 128u, 0u, true, 2u) == -1);
    assert(x1eValidateAesRequest(true, 0x89du, 128u, 15u, true, 2u) == -1);
    assert(x1eValidateAesRequest(true, 0x89du, 64u, 16u, true, 2u) == -1);
}

void testSyntheticDeviceKeyCompatibilityAndDeterminism()
{
    // Verify exact backward compatibility of fillSyntheticDeviceKey for Image4 selector 2212
    // and FairPlayIOKit GID selector 0x89d (2205).
    IOAESKeyData req{};
    req.bits = 128u;
    req.selector = 2212u;
    IOAESKeyData out1{}, out2{};
    assert(x1eFillSyntheticDeviceKey(&req, &out1));
    assert(x1eFillSyntheticDeviceKey(&req, &out2));
    assert(out1.bits == 128u && out1.selector == 0u);
    assert(memcmp(out1.bytes, out2.bytes, sizeof(out1.bytes)) == 0);
    for (size_t i = 0; i < sizeof(out1.bytes); ++i) {
        const uint8_t expected = static_cast<uint8_t>(
            0xA5u ^ (i * 0x3Du) ^ ((2212u >> ((i & 3u) * 8u)) & 0xFFu) ^ ((i & 1u) ? 0x08u : 0xA4u));
        assert(out1.bytes[i] == expected);
    }

    // Distinct selectors must produce distinct keys; selector == 0 returns false
    IOAESKeyData gidReq{};
    gidReq.bits = 128u;
    gidReq.selector = 0x89du;
    IOAESKeyData gidOut{};
    assert(x1eFillSyntheticDeviceKey(&gidReq, &gidOut));
    assert(memcmp(out1.bytes, gidOut.bytes, 16u) != 0);

    IOAESKeyData swReq{};
    swReq.bits = 256u;
    swReq.selector = 0u;
    assert(!x1eFillSyntheticDeviceKey(&swReq, &gidOut));
}

void testFairPlay0x400InPlaceAndOutOfPlaceRoundTrip()
{
    // Exact FairPlayIOKit::generateInFieldSeed / generateSeed workload:
    // 0x400-byte (1024 B) buffers, 128-bit & 256-bit GID (0x89d) and UID (0x100) keys,
    // both CBC (op=0/1) and ECB (op=2/3), tested both out-of-place and in-place (in == out).
    const uint32_t selectors[] = { 0x89du, 0x100u };
    const uint32_t bitSizes[] = { 128u, 192u, 256u };

    std::vector<uint8_t> plain(0x400u);
    for (size_t i = 0; i < plain.size(); ++i) {
        plain[i] = static_cast<uint8_t>((i * 73u + 0x19u) & 0xffu);
    }

    for (uint32_t sel : selectors) {
        for (uint32_t bits : bitSizes) {
            IOAESKeyData req{};
            req.bits = bits;
            req.selector = sel;
            IOAESKeyData synth{};
            assert(x1eFillSyntheticDeviceKey(&req, &synth));

            // 1. ECB out-of-place and in-place (op=2 / op=3)
            std::vector<uint8_t> ct(0x400u);
            std::vector<uint8_t> pt(0x400u);
            uint8_t iv[16] = {};
            assert(runAES(plain.data(), ct.data(), plain.size(), iv, synth, 2u) == 0);
            assert(memcmp(ct.data(), plain.data(), plain.size()) != 0);
            assert(runAES(ct.data(), pt.data(), ct.size(), iv, synth, 3u) == 0);
            assert(memcmp(pt.data(), plain.data(), plain.size()) == 0);

            // In-place ECB (in == out) must match out-of-place ciphertext bit-for-bit
            std::vector<uint8_t> inplace = plain;
            assert(runAES(inplace.data(), inplace.data(), inplace.size(), iv, synth, 2u) == 0);
            assert(memcmp(inplace.data(), ct.data(), ct.size()) == 0);
            assert(runAES(inplace.data(), inplace.data(), inplace.size(), iv, synth, 3u) == 0);
            assert(memcmp(inplace.data(), plain.data(), plain.size()) == 0);

            // 2. CBC out-of-place and in-place (op=0 / op=1)
            uint8_t ivEnc[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
            uint8_t ivDec[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
            assert(runAES(plain.data(), ct.data(), plain.size(), ivEnc, synth, 0u) == 0);
            inplace = plain;
            uint8_t ivInEnc[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
            assert(runAES(inplace.data(), inplace.data(), inplace.size(), ivInEnc, synth, 0u) == 0);
            assert(memcmp(inplace.data(), ct.data(), ct.size()) == 0);
            assert(memcmp(ivInEnc, ivEnc, 16u) == 0);
            assert(runAES(inplace.data(), inplace.data(), inplace.size(), ivDec, synth, 1u) == 0);
            assert(memcmp(inplace.data(), plain.data(), plain.size()) == 0);
            assert(memcmp(ivDec, ivEnc, 16u) == 0);
        }
    }
}

} // namespace

int main()
{
    testNistKat();
    testRequestValidationPolicy();
    testSyntheticDeviceKeyCompatibilityAndDeterminism();
    testFairPlay0x400InPlaceAndOutOfPlaceRoundTrip();
    printf("test_software_aes_host: ALL 4 SUITES PASS\n");
    return 0;
}
