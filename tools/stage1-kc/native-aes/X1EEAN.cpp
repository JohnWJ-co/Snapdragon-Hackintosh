// SPDX-License-Identifier: APSL-2.0
// Bare-metal X1E80100 in-memory EAN adaptation of xnulinux's XnuEAN (APSL-2.0).
// Provides an in-memory AppleNVMeEAN backing store for AppleVirtualPlatformXART and
// publishes AppleVirtualPlatformSealedRegisters after AppleKeyStore starts, enabling
// AppleVPKeyStore and AppleVPCredentialManager without a hosted Linux keystore file.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <kern/thread.h>
#include <libkern/OSByteOrder.h>
#include <mach/kmod.h>
#include <ptrauth.h>

extern "C" uint64_t xnuKvtophys(vm_offset_t va) __asm("_kvtophys");
extern "C" void xnuPhysWriteWord(uint64_t paddr, unsigned int data) __asm("_ml_phys_write_word_64");
extern "C" void xnuInvalidateIcache(vm_offset_t va, size_t length) __asm("_InvalidatePoU_IcacheRegion");

extern "C" void appleEanGetSize(void) __asm("__ZN12AppleNVMeEAN10eanGetSizeEj");
extern "C" void appleEanRead(void) __asm("__ZN12AppleNVMeEAN7eanReadEjPvj");
extern "C" void appleEanWrite(void) __asm("__ZN12AppleNVMeEAN8eanWriteEjPvj");
extern "C" void appleEanSwap(void) __asm("__ZN12AppleNVMeEAN7eanSwapEjj");
extern "C" void appleSealedRegisterUpdate(void) __asm("__ZN35AppleVirtualPlatformSealedRegisters20sealedRegisterUpdateEPKhyS1_m");

namespace {
constexpr uint32_t kMaxEntries = 16, kMaxBlob = 64 * 1024;
struct Entry { uint32_t key, length; uint8_t *data; };
Entry gEntries[kMaxEntries];
IOLock *gLock;

Entry *find(uint32_t key)
{
    for (auto &e : gEntries)
        if (e.data && e.key == key)
            return &e;
    return nullptr;
}
}

extern "C" uint32_t x1e_ean_get_size(void *, uint32_t key)
{
    IOLockLock(gLock);
    Entry *e = find(key);
    uint32_t size = e ? e->length : 0;
    IOLockUnlock(gLock);
    return size;
}

extern "C" IOReturn x1e_ean_read(void *, uint32_t key, void *buffer, uint32_t length)
{
    IOLockLock(gLock);
    Entry *e = find(key);
    IOReturn result = kIOReturnNotFound;
    if (e && buffer) {
        memcpy(buffer, e->data, length < e->length ? length : e->length);
        result = kIOReturnSuccess;
    }
    IOLockUnlock(gLock);
    return result;
}

extern "C" IOReturn x1e_ean_write(void *, uint32_t key, void *buffer, uint32_t length)
{
    if (length > kMaxBlob || (length && !buffer))
        return kIOReturnBadArgument;
    uint8_t *copy = (uint8_t *)IOMallocData(length ? length : 1);
    if (!copy)
        return kIOReturnNoMemory;
    if (length)
        memcpy(copy, buffer, length);
    IOLockLock(gLock);
    Entry *e = find(key);
    if (!e)
        for (auto &slot : gEntries)
            if (!slot.data) {
                e = &slot;
                break;
            }
    IOReturn result = kIOReturnNoSpace;
    if (e) {
        if (e->data)
            IOFreeData(e->data, e->length ? e->length : 1);
        e->key = key;
        e->length = length;
        e->data = copy;
        copy = nullptr;
        result = kIOReturnSuccess;
    }
    IOLockUnlock(gLock);
    if (copy)
        IOFreeData(copy, length ? length : 1);
    return result;
}

extern "C" IOReturn x1e_ean_swap(void *, uint32_t a, uint32_t b)
{
    IOLockLock(gLock);
    Entry *ea = find(a), *eb = find(b);
    if (ea)
        ea->key = b;
    if (eb)
        eb->key = a;
    IOLockUnlock(gLock);
    return kIOReturnSuccess;
}

extern "C" uint32_t x1e_sealed_register_update(void *, const uint8_t *, uint64_t, const uint8_t *, size_t length)
{
    return length <= 512;
}

// The platform stand-in used by yzddmr6/onepluspad-2pro-macos (79fa7fe)
// documents this read-only MobileGestalt service contract. X1E uses an
// independent IOResources match and only its existing empty ADT record.
class AppleDiagnosticDataAccessReadOnly : public IOService {
    OSDeclareDefaultStructors(AppleDiagnosticDataAccessReadOnly)
public:
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(AppleDiagnosticDataAccessReadOnly, IOService)

bool AppleDiagnosticDataAccessReadOnly::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;

    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen)
        return false;
    OSObject *record = chosen->copyProperty("syscfg-v2-data");
    chosen->release();

    // build_x1e_adt.py supplies 24 erased bytes. Never expose a board's
    // populated SysCfg if another boot source provides a different value.
    OSData *data = OSDynamicCast(OSData, record);
    constexpr unsigned kEmptySize = 24;
    const uint8_t *bytes = data && data->getLength() == kEmptySize
        ? static_cast<const uint8_t *>(data->getBytesNoCopy()) : nullptr;
    bool empty = bytes != nullptr;
    for (unsigned i = 0; empty && i < kEmptySize; ++i)
        empty = bytes[i] == 0xff;

    const bool ready = empty && setProperty("AppleDiagnosticDataSysCfg", data);
    OSSafeReleaseNULL(record);
    if (!ready)
        return false;
    registerService();
    return true;
}

class X1EEAN : public IOService {
    OSDeclareDefaultStructors(X1EEAN)
    IOService *fEan = nullptr, *fSealed = nullptr;
    static bool redirect(void (*from)(void), const void *to, const char *what);
    static void publishSealedRegisters(void *self, wait_result_t);

public:
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(X1EEAN, IOService)

bool X1EEAN::redirect(void (*from)(void), const void *to, const char *what)
{
    uintptr_t src = (uintptr_t)ptrauth_strip((void *)from, ptrauth_key_function_pointer);
    uintptr_t dst = (uintptr_t)ptrauth_strip((void *)to, ptrauth_key_function_pointer);
    intptr_t delta = (intptr_t)(dst - src);
    if (delta & 3 || delta >= (1 << 27) || delta < -(1 << 27)) {
        IOLog("[x1e-ean] %s out of branch range (%p -> %p)\n", what, (void *)src, (void *)dst);
        return false;
    }
    uint64_t pa = xnuKvtophys(src);
    if (!pa)
        return false;
    xnuPhysWriteWord(pa, 0x14000000u | (((uint32_t)(delta >> 2)) & 0x03ffffffu));
    xnuInvalidateIcache(src, 4);
    return true;
}

bool X1EEAN::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    gLock = IOLockAlloc();
    if (!gLock)
        return false;
    if (!redirect(appleEanGetSize, (const void *)&x1e_ean_get_size, "eanGetSize") ||
        !redirect(appleEanRead, (const void *)&x1e_ean_read, "eanRead") ||
        !redirect(appleEanWrite, (const void *)&x1e_ean_write, "eanWrite") ||
        !redirect(appleEanSwap, (const void *)&x1e_ean_swap, "eanSwap"))
        return false;

    OSObject *object = OSMetaClass::allocClassWithName("AppleNVMeEAN");
    fEan = OSDynamicCast(IOService, object);
    if (!fEan || !fEan->init(nullptr) || !fEan->attach(this)) {
        IOLog("[x1e-ean] cannot make AppleNVMeEAN (%p)\n", object);
        OSSafeReleaseNULL(object);
        fEan = nullptr;
        return false;
    }
    fEan->registerService();

    if (redirect(appleSealedRegisterUpdate, (const void *)&x1e_sealed_register_update, "sealedRegisterUpdate")) {
        thread_t thread;
        retain();
        if (kernel_thread_start(&X1EEAN::publishSealedRegisters, this, &thread) == KERN_SUCCESS)
            thread_deallocate(thread);
        else
            release();
    }
    registerService();
    IOLog("[x1e-ean] AppleNVMeEAN registered (in-memory bare-metal EAN)\n");
    return true;
}

void X1EEAN::publishSealedRegisters(void *arg, wait_result_t)
{
    X1EEAN *self = (X1EEAN *)arg;
    OSDictionary *match = IOService::serviceMatching("AppleKeyStore");
    IOService *aks = match ? IOService::waitForMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    OSSafeReleaseNULL(aks);
    OSObject *sealed = OSMetaClass::allocClassWithName("AppleVirtualPlatformSealedRegisters");
    self->fSealed = OSDynamicCast(IOService, sealed);
    if (self->fSealed && self->fSealed->init(nullptr) && self->fSealed->attach(self)) {
        self->fSealed->registerService();
        IOLog("[x1e-ean] AppleVirtualPlatformSealedRegisters registered (after AppleKeyStore)\n");
    } else {
        IOLog("[x1e-ean] cannot make AppleVirtualPlatformSealedRegisters (%p)\n", sealed);
        OSSafeReleaseNULL(sealed);
        self->fSealed = nullptr;
    }
    self->release();
    thread_terminate(current_thread());
}

extern "C" {
kern_return_t x1e_ean_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t x1e_ean_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
