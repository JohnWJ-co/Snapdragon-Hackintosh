// Clean-room software IOAESAccelerator kext for Snapdragon X Elite (X1E80100)
// Satisfies AppleImage4 IOResources/IOAESAccelerator dependency on macOS 27 (including nonce key selector 2212)
// using XNU's standard libkern AES-CBC routines, with ECB/CTR for caller-provided keys.

#include "IOAESAcceleratorABI.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <libkern/crypto/aes.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wextern-c-compat"
#include <libkern/crypto/crypto_internal.h>
#pragma clang diagnostic pop
#include <mach/kmod.h>

namespace {

constexpr unsigned kImage4NonceSelector = 2212;
constexpr size_t kChunkBytes = 4096;

void secureZero(void *ptr, size_t len) {
    volatile uint8_t *p = static_cast<volatile uint8_t *>(ptr);
    while (len--) {
        *p++ = 0;
    }
}

bool fillSyntheticDeviceKey(const IOAESKeyData *req, IOAESKeyData *synthetic) {
    if (req->selector == 0) {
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

int runAesCbcChunk(const uint8_t *inBuf, uint8_t *outBuf, size_t len,
                   uint8_t chainIv[16], const IOAESKeyData &key, IOAESOperation op) {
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

} // namespace

#include "X1EBlockModes.hpp"

class X1ESoftwareAES : public IOAESAccelerator {
    OSDeclareDefaultStructors(X1ESoftwareAES)
    bool _modesReady = false;

public:
    bool start(IOService *provider) override;
    IOWorkLoop *getWorkLoop() const override { return IOService::getWorkLoop(); }
    IOReturn callPlatformFunction(const OSSymbol *sym, bool waitForFunction,
                                  void *p1, void *p2, void *p3, void *p4) override {
        return IOService::callPlatformFunction(sym, waitForFunction, p1, p2, p3, p4);
    }
    const char *getAlgorithmName() override { return "AES-CBC"; }
    bool isKeySupported(unsigned /*selector*/) override {
        return true;
    }
    unsigned getSupportedOptions() override { return _modesReady ? 5U : 1U; }

    IOReturn performAES(void *srcAddr, void *dstAddr, task_t task,
                        uint64_t byteCount, IOAESIV *iv,
                        IOAESOperation op, IOAESKeyData *key,
                        IOAESCompletion completion, void *refcon) override;
    IOReturn performAES(IOMemoryDescriptor *srcDesc, IOMemoryDescriptor *dstDesc,
                        uint64_t byteCount, IOAESIV *iv,
                        IOAESOperation op, IOAESKeyData *key,
                        uint64_t srcOffset, uint64_t dstOffset,
                        IOAESCompletion completion, void *refcon) override;
};

OSDefineMetaClassAndStructors(X1ESoftwareAES, IOAESAccelerator)

bool X1ESoftwareAES::start(IOService *provider) {
    if (!g_crypto_funcs || !g_crypto_funcs->ccaes_cbc_encrypt || !g_crypto_funcs->ccaes_cbc_decrypt) {
        IOLog("[x1e-aes] corecrypto CBC callbacks not ready\n");
        return false;
    }
    if (!IOService::start(provider)) {
        return false;
    }
    // Self-test software keys before publishing extra modes. On failure keep
    // the original CBC-only ABI available to existing boot clients.
    _modesReady = x1eBlockModesKAT();
    setProperty("X1EBlockModesSelfTestPassed", _modesReady);
    setProperty("NativeAESSoftwareKeysOnly", true);
    registerService();
    IOLog("[x1e-aes] X1ESoftwareAES registered (AES-CBC + selector %u)\n", kImage4NonceSelector);
    return true;
}

IOReturn X1ESoftwareAES::performAES(IOMemoryDescriptor *srcDesc, IOMemoryDescriptor *dstDesc,
                                    uint64_t byteCount, IOAESIV *iv,
                                    IOAESOperation op, IOAESKeyData *key,
                                    uint64_t srcOffset, uint64_t dstOffset,
                                    IOAESCompletion completion, void *refcon) {
    if (!srcDesc || !dstDesc || !key || byteCount == 0 || (byteCount & 15u) != 0) {
        return kIOReturnBadArgument;
    }
    if (key->bits != 128 && key->bits != 192 && key->bits != 256) {
        return kIOReturnBadArgument;
    }
    // Only explicit software keys use the new modes and nullable IV.
    // Preserve the ABI and supported operations of existing device clients.
    const unsigned mode = static_cast<unsigned>(op);
    if ((!_modesReady || key->selector != 0) && !iv) return kIOReturnBadArgument;
    if (mode > 5U || ((!_modesReady || key->selector != 0) && mode > 1U)) {
        return kIOReturnUnsupported;
    }

    IOAESKeyData localKey{};
    const IOAESKeyData *activeKey = key;
    if (fillSyntheticDeviceKey(key, &localKey)) {
        activeKey = &localKey;
    } else if (key->selector != 0) {
        return kIOReturnUnsupported;
    }

    const IOByteCount srcLen = srcDesc->getLength();
    const IOByteCount dstLen = dstDesc->getLength();
    if (srcOffset > srcLen || byteCount > srcLen - srcOffset ||
        dstOffset > dstLen || byteCount > dstLen - dstOffset) {
        secureZero(&localKey, sizeof(localKey));
        return kIOReturnBadArgument;
    }

    uint8_t *scratch = static_cast<uint8_t *>(IOMalloc(kChunkBytes));
    if (!scratch) {
        secureZero(&localKey, sizeof(localKey));
        return kIOReturnNoMemory;
    }

    IOReturn kr = srcDesc->prepare();
    if (kr != kIOReturnSuccess) {
        IOFree(scratch, kChunkBytes);
        secureZero(&localKey, sizeof(localKey));
        return kr;
    }
    kr = dstDesc->prepare();
    if (kr != kIOReturnSuccess) {
        srcDesc->complete();
        IOFree(scratch, kChunkBytes);
        secureZero(&localKey, sizeof(localKey));
        return kr;
    }

    uint8_t ivState[16] = {};
    if (iv) memcpy(ivState, iv->bytes, sizeof(ivState));

    uint64_t offset = 0;
    while (offset < byteCount) {
        const size_t step = static_cast<size_t>((byteCount - offset > kChunkBytes) ? kChunkBytes : (byteCount - offset));
        if (srcDesc->readBytes(srcOffset + offset, scratch, step) != step ||
            runAES(scratch, scratch, step, ivState, *activeKey, mode) != 0 ||
            dstDesc->writeBytes(dstOffset + offset, scratch, step) != step) {
            kr = kIOReturnIOError;
            break;
        }
        offset += step;
    }

    if (kr == kIOReturnSuccess && iv && (mode < 2U || mode >= 4U)) {
        memcpy(iv->bytes, ivState, sizeof(ivState));
    }

    dstDesc->complete();
    srcDesc->complete();
    secureZero(scratch, kChunkBytes);
    IOFree(scratch, kChunkBytes);
    secureZero(ivState, sizeof(ivState));
    secureZero(&localKey, sizeof(localKey));

    if (completion) {
        completion(refcon, kr);
        return kIOReturnSuccess;
    }
    return kr;
}

IOReturn X1ESoftwareAES::performAES(void *srcAddr, void *dstAddr, task_t task,
                                    uint64_t byteCount, IOAESIV *iv,
                                    IOAESOperation op, IOAESKeyData *key,
                                    IOAESCompletion completion, void *refcon) {
    if (!task || !srcAddr || !dstAddr || byteCount == 0) {
        return kIOReturnBadArgument;
    }
    IOMemoryDescriptor *srcDesc = IOMemoryDescriptor::withAddressRange(
        reinterpret_cast<mach_vm_address_t>(srcAddr), byteCount, kIODirectionOut, task);
    IOMemoryDescriptor *dstDesc = IOMemoryDescriptor::withAddressRange(
        reinterpret_cast<mach_vm_address_t>(dstAddr), byteCount, kIODirectionIn, task);
    if (!srcDesc || !dstDesc) {
        if (srcDesc) srcDesc->release();
        if (dstDesc) dstDesc->release();
        return kIOReturnNoMemory;
    }
    const IOReturn kr = performAES(srcDesc, dstDesc, byteCount, iv, op, key, 0, 0, completion, refcon);
    srcDesc->release();
    dstDesc->release();
    return kr;
}

extern "C" {
kern_return_t x1e_native_aes_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t x1e_native_aes_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
