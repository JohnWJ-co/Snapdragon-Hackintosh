// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from UniXNU/SoftwareAES NativeAES.cpp at f0a748968973a1eb865d431e358cf1be902dbb11.
// Block-mode dispatcher and NIST self-test. The existing CBC backend and
// X1E device-key policy are unchanged. This fragment is included once.
/*
Copyright (c) 2026, ArmVirtPlatform contributors. All rights reserved.

SPDX-License-Identifier: BSD-2-Clause-Patent

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

Subject to the terms and conditions of this license, each copyright holder
and contributor hereby grants to those receiving rights under this license
a perpetual, worldwide, non-exclusive, no-charge, royalty-free, irrevocable
(except for failure to satisfy the conditions of this license) patent
license to make, have made, use, offer to sell, sell, import, and otherwise
transfer this software, where such license applies only to those patent
claims, already acquired or hereafter acquired, licensable by such copyright
holder or contributor that are necessarily infringed by:

(a) their Contribution(s) (the licensed copyrights of copyright holders and
    non-copyrightable additions of contributors, in source or binary form)
    alone; or

(b) combination of their Contribution(s) with the work of authorship to
    which such Contribution(s) was added by such copyright holder or
    contributor, if, at the time the Contribution is added, such addition
    causes such combination to be necessarily infringed. The patent license
    shall not apply to any other combinations which include the
    Contribution.

Except as expressly stated above, no rights or licenses from any copyright
holder or contributor is granted under this license, whether expressly, by
implication, estoppel or otherwise.

DISCLAIMER

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
*/

static inline bool x1eFillSyntheticDeviceKey(const IOAESKeyData *req, IOAESKeyData *synthetic)
{
  if (!req || !synthetic || req->selector == 0) {
    return false;
  }
  synthetic->bits = (req->bits == 128 || req->bits == 192 || req->bits == 256) ? req->bits : 256;
  synthetic->selector = 0;
  const uint32_t sel = req->selector;
  for (size_t i = 0; i < sizeof(synthetic->bytes); ++i) {
    synthetic->bytes[i] = static_cast<uint8_t>(
        0xA5u ^ (i * 0x3Du) ^ ((sel >> ((i & 3u) * 8u)) & 0xFFu) ^ ((i & 1u) ? 0x08u : 0xA4u));
  }
  return true;
}

// Validate IOAESAccelerator::performAES parameters.
// Returns 0 (kIOReturnSuccess), -1 (kIOReturnBadArgument), or -2 (kIOReturnUnsupported).
// Policy:
//   - When !modesReady (KAT failed): restrict all callers to CBC (op 0/1) with non-null IV.
//   - When modesReady && selector != 0 (synthetic hardware keys such as FairPlayIOKit GID 0x89d / UID):
//     allow CBC (op 0/1) and ECB (op 2/3, nullable IV), while keeping CTR (op 4/5) software-key only.
//   - When modesReady && selector == 0 (caller-provided software keys):
//     allow CBC (0/1), ECB (2/3, nullable IV), and CTR (4/5, non-null IV).
static inline int x1eValidateAesRequest(bool modesReady, uint32_t selector, uint32_t bits,
                                        uint64_t byteCount, bool hasIv, unsigned mode)
{
  if (byteCount == 0 || (byteCount & 15u) != 0) {
    return -1;
  }
  if (bits != 128u && bits != 192u && bits != 256u) {
    return -1;
  }
  if (mode > 5U) {
    return -2;
  }
  if (!modesReady && mode > 1U) {
    return -2;
  }
  if (selector != 0u && mode > 3U) {
    return -2;
  }
  const bool isEcb = (mode == 2U || mode == 3U);
  if (!isEcb && !hasIv) {
    return -1;
  }
  return 0;
}

static int runAES(const unsigned char *input, unsigned char *output, size_t bytes,
                  unsigned char iv[16], const IOAESKeyData &key, unsigned op)
{
  if (op == kX1EAESEncrypt || op == kX1EAESDecrypt) {
    return runAesCbcChunk(input, output, bytes, iv, key, static_cast<IOAESOperation>(op));
  }
  union { aes_encrypt_ctx encrypt; aes_decrypt_ctx decrypt; } context;
  static const unsigned char zeroIV[16] = {};
  int result = 0;
  if (op == 2U) {
    // AES-ECB Encrypt
    result = aes_encrypt_key(key.bytes, key.bits / 8, &context.encrypt);
    for (size_t off = 0; !result && off < bytes; off += 16) {
      result = aes_encrypt_cbc(input + off, zeroIV, 1U, output + off, &context.encrypt);
    }
  } else if (op == 3U) {
    // AES-ECB Decrypt
    result = aes_decrypt_key(key.bytes, key.bits / 8, &context.decrypt);
    for (size_t off = 0; !result && off < bytes; off += 16) {
      result = aes_decrypt_cbc(input + off, zeroIV, 1U, output + off, &context.decrypt);
    }
  } else if (op == 4U || op == 5U) {
    // AES-CTR
    unsigned char ks[16];
    result = aes_encrypt_key(key.bytes, key.bits / 8, &context.encrypt);
    for (size_t off = 0; !result && off < bytes; off += 16) {
      result = aes_encrypt_cbc(iv, zeroIV, 1U, ks, &context.encrypt);
      if (result) break;
      for (size_t i = 0; i < 16; ++i) {
        output[off + i] = static_cast<unsigned char>(input[off + i] ^ ks[i]);
      }
      for (int i = 15; i >= 0; --i) {
        if (++iv[i] != 0) break;
      }
    }
    secureZero(ks, sizeof(ks));
  } else {
    result = -1;
  }
  secureZero(&context, sizeof(context));
  return result;
}

// NIST SP800-38A F.2.1/F.2.2 (CBC), F.1.1 (ECB), F.5.1 (CTR), then split/in-place decryption.
static bool x1eBlockModesKAT()
{
  const unsigned char input[64] = {
    0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a,
    0xae,0x2d,0x8a,0x57,0x1e,0x03,0xac,0x9c,0x9e,0xb7,0x6f,0xac,0x45,0xaf,0x8e,0x51,
    0x30,0xc8,0x1c,0x46,0xa3,0x5c,0xe4,0x11,0xe5,0xfb,0xc1,0x19,0x1a,0x0a,0x52,0xef,
    0xf6,0x9f,0x24,0x45,0xdf,0x4f,0x9b,0x17,0xad,0x2b,0x41,0x7b,0xe6,0x6c,0x37,0x10};
  const unsigned char expected[64] = {
    0x76,0x49,0xab,0xac,0x81,0x19,0xb2,0x46,0xce,0xe9,0x8e,0x9b,0x12,0xe9,0x19,0x7d,
    0x50,0x86,0xcb,0x9b,0x50,0x72,0x19,0xee,0x95,0xdb,0x11,0x3a,0x91,0x76,0x78,0xb2,
    0x73,0xbe,0xd6,0xb8,0xe3,0xc1,0x74,0x3b,0x71,0x16,0xe6,0x9e,0x22,0x22,0x95,0x16,
    0x3f,0xf1,0xca,0xa1,0x68,0x1f,0xac,0x09,0x12,0x0e,0xca,0x30,0x75,0x86,0xe1,0xa7};
  const unsigned char ecbExpected[16] = {
    0x3a,0xd7,0x7b,0xb4,0x0d,0x7a,0x36,0x60,0xa8,0x9e,0xca,0xf3,0x24,0x66,0xef,0x97};
  const unsigned char ctrExpected[32] = {
    0x87,0x4d,0x61,0x91,0xb6,0x20,0xe3,0x26,0x1b,0xef,0x68,0x64,0x99,0x0d,0xb6,0xce,
    0x98,0x06,0xf6,0x6b,0x79,0x70,0xfd,0xff,0x86,0x17,0x18,0x7b,0xb9,0xff,0xfd,0xff};
  IOAESKeyData key = {128, {0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,
                           0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c}, 0};
  unsigned char iv[16], output[64];
  for (unsigned i = 0; i < 16; ++i) iv[i] = static_cast<unsigned char>(i);
  bool result = !runAesCbcChunk(input, output, 64, iv, key, kX1EAESEncrypt) && !memcmp(output, expected, 64) &&
                !memcmp(iv, expected + 48, 16);
  for (unsigned i = 0; i < 16; ++i) iv[i] = static_cast<unsigned char>(i);
  result = result && !runAesCbcChunk(output, output, 16, iv, key, kX1EAESDecrypt) &&
           !runAesCbcChunk(output + 16, output + 16, 48, iv, key, kX1EAESDecrypt) && !memcmp(output, input, 64) &&
           !memcmp(iv, expected + 48, 16);
  // ECB and CTR KAT checks (NIST SP800-38A F.1.1 & F.5.1)
  memset(iv, 0, sizeof(iv));
  result = result && !runAES(input, output, 16, iv, key, 2U) && !memcmp(output, ecbExpected, 16) &&
           !runAES(output, output, 16, iv, key, 3U) && !memcmp(output, input, 16);
  const unsigned char ctrInit[16] = {
    0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe,0xff};
  memcpy(iv, ctrInit, 16);
  result = result && !runAES(input, output, 32, iv, key, 4U) && !memcmp(output, ctrExpected, 32);
  memcpy(iv, ctrInit, 16);
  result = result && !runAES(output, output, 32, iv, key, 5U) && !memcmp(output, input, 32);
  const IOAESKeyData wideKeys[2] = {
    {192, {0x8e,0x73,0xb0,0xf7,0xda,0x0e,0x64,0x52,0xc8,0x10,0xf3,0x2b,0x80,0x90,0x79,0xe5,
           0x62,0xf8,0xea,0xd2,0x52,0x2c,0x6b,0x7b}, 0},
    {256, {0x60,0x3d,0xeb,0x10,0x15,0xca,0x71,0xbe,0x2b,0x73,0xae,0xf0,0x85,0x7d,0x77,0x81,
           0x1f,0x35,0x2c,0x07,0x3b,0x61,0x08,0xd7,0x2d,0x98,0x10,0xa3,0x09,0x14,0xdf,0xf4}, 0}};
  const unsigned char wideExpected[2][16] = {
    {0x4f,0x02,0x1d,0xb2,0x43,0xbc,0x63,0x3d,0x71,0x78,0x18,0x3a,0x9f,0xa0,0x71,0xe8},
    {0xf5,0x8c,0x4c,0x04,0xd6,0xe5,0xf1,0xba,0x77,0x9e,0xab,0xfb,0x5f,0x7b,0xfb,0xd6}};
  for (unsigned n = 0; n < 2; ++n) {
    for (unsigned i = 0; i < 16; ++i) iv[i] = static_cast<unsigned char>(i);
    result = result && !runAesCbcChunk(input, output, 16, iv, wideKeys[n], kX1EAESEncrypt) && !memcmp(output, wideExpected[n], 16);
    for (unsigned i = 0; i < 16; ++i) iv[i] = static_cast<unsigned char>(i);
    result = result && !runAesCbcChunk(output, output, 16, iv, wideKeys[n], kX1EAESDecrypt) && !memcmp(output, input, 16);
  }
  secureZero(&key, sizeof(key));
  secureZero(iv, sizeof(iv));
  secureZero(output, sizeof(output));
  return result;
}
