// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bare-metal X1E80100 built-in Ethernet stand-in (en0), adapted from xnulinux's XnuEthernet /
// DroidVMEthernet (BSD-2-Clause-Patent).
//
// Why this is required for WindowServer: IOTimeSyncClockManager reads the TimeSync clock ID
// once at start from a built-in IOEthernetInterface's MAC address. Without an IOBuiltin
// IOEthernetInterface, IOTimeSyncClockManager never registers, clocksyncd blocks forever,
// and WindowServer's QuartzCore (TSDClockManager.shared) deadlocks on its main thread before
// ever opening IOMobileFramebuffer.
//
// Stage 5 W5: once the WCN7850 radio is up, X1EWifi attaches (callPlatformFunction "x1e-wifi-attach",
// native-wifi/X1EWifiEthernet.h; the idea follows UniXNU sheng's ShengEthernet.cpp, BSD-2-Clause-Patent,
// Copyright (c) 2026, UniXNU contributors) and en0 carries the Wi-Fi frames: output goes to the radio's transmit
// queue, received frames enter the ifnet, the link follows the 802.1X port, and en0 takes the radio's MAC (DHCP and
// ARP must use the address the access point knows). Before that, frames are dropped and the link stays up.
//
// Stage 5 W6: en0 is also macOS's Wi-Fi port, so airportd (the menu-bar Wi-Fi menu, Control Center, System Settings) drives
// the radio. Ported from UniXNU sheng package/ShengEthernet.cpp (commit 993f6bd, BSD-2-Clause-Patent, Copyright (c) 2026,
// UniXNU contributors): the controller carries IOClassNameOverride = "IO80211Controller" (IOObjectConformsTo reads it, and
// SystemConfiguration classifies the port by that test), the interface has the Wi-Fi subfamily and an 802.11 medium, and
// airportd's Apple80211 requests (user client type 0, or the SIOCGA80211 / SIOCSA80211 ioctls) go to X1EWifi's handler
// (native-wifi/X1EApple80211.cpp). NativeSandboxGrantProcess names the daemons whose sandbox profiles allow only
// IO80211Family's own user client class (our kernel's IOUserClient.cpp native_sandbox_grant).
// Stage 5 AirDrop (A2): when x1e-awdl=1 (or awdl=1), en0 also advertises APPLE80211_CAP_AWDL (bit 32) and handles
// VIRTUAL_IF_CREATE/DELETE while a second X1EEthernet instance (fIsAwdl = true) publishes awdl0 (IFEF_AWDL) with
// IOUserClient shared-memory event pipe (selectors 2/3/4/5 & clientMemoryForType 1/2), ported from UniXNU sheng
// package/ShengEthernet.cpp (BSD-2-Clause-Patent, Copyright (c) 2026, UniXNU contributors).
#ifndef X1E_LAA_PREFIX
#error "X1E_LAA_PREFIX (locally administered MAC prefix, config/machine.env X1E_MAC_PREFIX) must be set"
#endif
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#define __PRIVATE_SPI__
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOOutputQueue.h>
#pragma clang diagnostic pop
#include <mach/kmod.h>
#include <kern/clock.h>
#include <net/ethernet.h>
#include <net/kpi_interface.h>
#include <sys/errno.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include "../native-wifi/X1EWifiEthernet.h"
#include "../native-wifi/X1EWifiQuality.h"
#include "../native-wifi/WifiAwdlIoucRing.h"

// kpi_interface.h's KERNEL_PRIVATE setter (Private.exports; com.apple.kpi.private is already a dependency).
extern "C" errno_t ifnet_set_link_quality(ifnet_t interface, int quality);

namespace {
constexpr UInt64 kLinkSpeed = 1000 * 1000000ULL;
constexpr uint32_t kSubfamilyWifi = 3; // IFNET_SUBFAMILY_WIFI (bsd/net/kpi_interface.h, private)
constexpr uint32_t kA80211CardCaps = 12u;
constexpr uint32_t kA80211VirtualIfCreate = 94u;
constexpr uint32_t kA80211VirtualIfDelete = 95u;
constexpr uint32_t kA80211GatewayAddr = 450u;
constexpr uint32_t kA80211VirtRoleAwdl = 6u;
constexpr uint32_t kA80211CapsExtBytes = 23u;
// XNU extended interface flags required on awdl0 (IFEF_LOCALNET_PRIVATE | IFEF_IPV6_ND6ALT |
// IFEF_RESTRICTED_RECV | IFEF_AWDL | IFEF_NOACKPRI).
constexpr uint32_t kAwdlIfefFlags = 0x003e0000u;

struct x1e_apple80211req_wire {
    char req_if_name[16];
    int32_t req_type;
    int32_t req_val;
    uint32_t req_len;
    uint32_t req_kernel;
    user_addr_t req_data;
};
static_assert(sizeof(x1e_apple80211req_wire) == 40 &&
              __builtin_offsetof(x1e_apple80211req_wire, req_data) == 32,
              "apple80211req wire layout");
static_assert(sizeof(sheng_awdl_iouc_event_meta) == 0x30u, "IO80211 event pipe metadata header size");
static_assert(sizeof(sheng_awdl_iouc_ring_state) == 8u, "IO80211 event pipe ring state size");

// The Wi-Fi port's request handlers (X1EApple80211.cpp), set when X1EWifi attaches.
int (*volatile gWifiRequest)(unsigned long, void *) = nullptr;
int (*volatile gWifiKernelRequest)(unsigned long, void *, void *, uint32_t) = nullptr;
// The AWDL port's request handlers (X1EWifiAwdl.cpp), set when X1EWifi attaches to awdl0.
int (*volatile gAwdlRequest)(unsigned long, void *) = nullptr;
int (*volatile gAwdlKernelRequest)(unsigned long, void *, void *, uint32_t) = nullptr;
volatile bool gAwdlEnabled = false;
}

// The instance sizes of the macOS 27.2.1 (26B131) collection's classes (their OSMetaClass constructors, read from kc27.bin,
// 2026-12-05): the subclasses below are allocated with the SDK headers' sizes, which must be the same.
static_assert(sizeof(IOEthernetController) == 0x118, "IOEthernetController as the collection has it");
static_assert(sizeof(IOEthernetInterface) == 0x148, "IOEthernetInterface as the collection has it");

// IONetworkInterface::setInterfaceSubType(uint32_t) is in the collection's IONetworkingFamily but not in the SDK header.
extern "C" void x1e_set_interface_subtype(IONetworkInterface *interface, uint32_t subtype)
    __asm__("__ZN18IONetworkInterface19setInterfaceSubTypeEj");

class X1EWifiUserClient;
namespace {
IOLock *volatile gAwdlEventPipeLock = nullptr;
X1EWifiUserClient *gAwdlEventPipeClients = nullptr;

IOLock *awdlEventPipeLock()
{
    IOLock *lock = __atomic_load_n(&gAwdlEventPipeLock, __ATOMIC_ACQUIRE);
    if (!lock) {
        IOLock *created = IOLockAlloc();
        IOLock *expected = nullptr;
        if (created && !__atomic_compare_exchange_n(&gAwdlEventPipeLock, &expected, created, false,
                                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            IOLockFree(created);
        }
        lock = __atomic_load_n(&gAwdlEventPipeLock, __ATOMIC_ACQUIRE);
    }
    return lock;
}
} // namespace

// airportd / wifip2pd connection (IOServiceOpen type 0):
//   0 / 6  Apple80211 request (supports 0x3c30 and 0x3c030 wire buffers)
//   1      requests go through this connection (1)
//   2      async registration for awdl0 IOUC shared-memory event pipe
//   3      initialize awdl0 shared-memory event pipe (ringBuffer + ringState)
//   4      halt awdl0 event pipe and release async notification port
//   5      events through this pipe (0 on en0 -> KEV socket; 1 on awdl0 -> IOUC pipe)
//   7      DriverKit driver (0)
class X1EWifiUserClient : public IOUserClient {
    OSDeclareDefaultStructors(X1EWifiUserClient)
    enum {
        kInputSizeSmall = 0x3c30, kRequestAtSmall = 0x3c08, kDataMaxSmall = 0x3c00,
        kInputSizeLarge = 0x3c030, kRequestAtLarge = 0x3c008, kDataMaxLarge = 0x3c000,
        kDataAt = 8
    };
    bool fAdministrator = false;
    bool fIsAwdl = false;
    IOBufferMemoryDescriptor *fEventRingBuffer = nullptr;
    IOBufferMemoryDescriptor *fEventRingState = nullptr;
    OSAsyncReference64 fEventAsyncRef = {};
    bool fEventHaveAsyncRef = false;
    bool fEventPipeRegistered = false;
    uint16_t fEventSeq = 0;
    X1EWifiUserClient *fEventPipeNext = nullptr;

public:
    void setIsAwdl(bool value) { fIsAwdl = value; }
    X1EWifiUserClient *nextEventPipeClient() const { return fEventPipeNext; }

    bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override
    {
        if (!IOUserClient::initWithTask(owningTask, securityID, type))
            return false;
        fAdministrator = clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
        return true;
    }
    void haltEventPipe()
    {
        OSAsyncReference64 oldRef = {};
        bool releaseOld = false;
        IOLock *lock = __atomic_load_n(&gAwdlEventPipeLock, __ATOMIC_ACQUIRE);
        if (lock) {
            IOLockLock(lock);
            if (fEventPipeRegistered) {
                for (X1EWifiUserClient **cur = &gAwdlEventPipeClients; *cur; cur = &(*cur)->fEventPipeNext) {
                    if (*cur == this) {
                        *cur = fEventPipeNext;
                        break;
                    }
                }
                fEventPipeNext = nullptr;
                fEventPipeRegistered = false;
            }
            if (fEventHaveAsyncRef) {
                memcpy(oldRef, fEventAsyncRef, sizeof(oldRef));
                memset(fEventAsyncRef, 0, sizeof(fEventAsyncRef));
                fEventHaveAsyncRef = false;
                releaseOld = true;
            }
            IOLockUnlock(lock);
        }
        if (releaseOld)
            releaseAsyncReference64(oldRef);
    }
    IOReturn initEventPipe()
    {
        if (!fIsAwdl)
            return kIOReturnUnsupported;
        IOLock *lock = awdlEventPipeLock();
        if (!lock)
            return kIOReturnNoMemory;
        IOBufferMemoryDescriptor *ring = nullptr;
        IOBufferMemoryDescriptor *state = nullptr;
        IOLockLock(lock);
        const bool needAlloc = !fEventRingBuffer || !fEventRingState;
        IOLockUnlock(lock);
        if (needAlloc) {
            const IOOptionBits memOpts = static_cast<IOOptionBits>(kIODirectionInOut) |
                                         static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
            ring = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task, memOpts, SHENG_AWDL_IOUC_RING_BYTES, 16384ULL);
            state = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task, memOpts, SHENG_AWDL_IOUC_STATE_BYTES, 16384ULL);
            if (!ring || !state) {
                OSSafeReleaseNULL(ring);
                OSSafeReleaseNULL(state);
                return kIOReturnNoMemory;
            }
        }
        IOLockLock(lock);
        if (!fEventRingBuffer && ring) {
            fEventRingBuffer = ring;
            ring = nullptr;
        }
        if (!fEventRingState && state) {
            fEventRingState = state;
            state = nullptr;
        }
        if (fEventRingBuffer)
            memset(fEventRingBuffer->getBytesNoCopy(), 0, fEventRingBuffer->getLength());
        if (fEventRingState)
            memset(fEventRingState->getBytesNoCopy(), 0, fEventRingState->getLength());
        fEventSeq = 0;
        if (!fEventPipeRegistered) {
            fEventPipeNext = gAwdlEventPipeClients;
            gAwdlEventPipeClients = this;
            fEventPipeRegistered = true;
        }
        IOLockUnlock(lock);
        OSSafeReleaseNULL(ring);
        OSSafeReleaseNULL(state);
        return kIOReturnSuccess;
    }
    IOReturn registerEventAsync(IOExternalMethodArguments *args)
    {
        if (!fIsAwdl)
            return kIOReturnUnsupported;
        if (!args || !args->asyncReference || args->asyncWakePort == MACH_PORT_NULL)
            return kIOReturnBadArgument;
        IOLock *lock = awdlEventPipeLock();
        if (!lock)
            return kIOReturnNoMemory;
        OSAsyncReference64 nextRef = {};
        const uint32_t count = args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count;
        memcpy(nextRef, args->asyncReference, count * sizeof(io_user_reference_t));
        OSAsyncReference64 oldRef = {};
        bool releaseOld = false;
        IOLockLock(lock);
        if (fEventHaveAsyncRef) {
            memcpy(oldRef, fEventAsyncRef, sizeof(oldRef));
            releaseOld = true;
        }
        memcpy(fEventAsyncRef, nextRef, sizeof(fEventAsyncRef));
        fEventHaveAsyncRef = true;
        if (!fEventPipeRegistered && fEventRingBuffer && fEventRingState) {
            fEventPipeNext = gAwdlEventPipeClients;
            gAwdlEventPipeClients = this;
            fEventPipeRegistered = true;
        }
        IOLockUnlock(lock);
        if (releaseOld)
            releaseAsyncReference64(oldRef);
        return kIOReturnSuccess;
    }
    void pushAwdlEventLocked(uint32_t code, const void *payload, size_t length, uint64_t sec, uint64_t usec)
    {
        if (!fEventRingBuffer || !fEventRingState)
            return;
        uint8_t *ring = static_cast<uint8_t *>(fEventRingBuffer->getBytesNoCopy());
        auto *state = static_cast<volatile sheng_awdl_iouc_ring_state *>(fEventRingState->getBytesNoCopy());
        if (!ring || !state)
            return;
        if (sheng_awdl_iouc_ring_write(ring, static_cast<uint32_t>(fEventRingBuffer->getLength()),
                                       state, &fEventSeq, code, "awdl0", payload, length, sec, usec) &&
            fEventHaveAsyncRef) {
            sendAsyncResult64WithOptions(fEventAsyncRef, kIOReturnSuccess, nullptr, 0, kIOUserNotifyOptionCanDrop);
        }
    }
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override
    {
        if (!fIsAwdl || !options || !memory)
            return kIOReturnUnsupported;
        IOLock *lock = __atomic_load_n(&gAwdlEventPipeLock, __ATOMIC_ACQUIRE);
        if (!lock)
            return kIOReturnNotReady;
        IOReturn rc = kIOReturnBadArgument;
        IOLockLock(lock);
        if (type == 1 && fEventRingBuffer) {
            *options = kIOMapReadOnly;
            fEventRingBuffer->retain();
            *memory = fEventRingBuffer;
            rc = kIOReturnSuccess;
        } else if (type == 2 && fEventRingState) {
            *options = 0;
            fEventRingState->retain();
            *memory = fEventRingState;
            rc = kIOReturnSuccess;
        }
        IOLockUnlock(lock);
        return rc;
    }
    IOReturn clientClose() override
    {
        haltEventPipe();
        terminate();
        return kIOReturnSuccess;
    }
    void free() override
    {
        haltEventPipe();
        OSSafeReleaseNULL(fEventRingBuffer);
        OSSafeReleaseNULL(fEventRingState);
        IOUserClient::free();
    }
    static IOReturn answerByte(IOExternalMethodArguments *args, uint8_t value)
    {
        if (!args->structureOutput || args->structureOutputSize < 1)
            return kIOReturnBadArgument;
        *static_cast<uint8_t *>(args->structureOutput) = value;
        args->structureOutputSize = 1;
        return kIOReturnSuccess;
    }
    IOReturn request(IOExternalMethodArguments *args)
    {
        int (*handler)(unsigned long, void *, void *, uint32_t) = fIsAwdl ? gAwdlKernelRequest : gWifiKernelRequest;
        if (!handler)
            return kIOReturnNotReady;
        uint32_t inputSize = 0;
        if (IOMemoryDescriptor *in = args->structureInputDescriptor) {
            const uint64_t len = in->getLength();
            if (len == kInputSizeSmall || len == kInputSizeLarge)
                inputSize = static_cast<uint32_t>(len);
        } else if (args->structureInput &&
                   (args->structureInputSize == kInputSizeSmall || args->structureInputSize == kInputSizeLarge)) {
            inputSize = args->structureInputSize;
        }
        if (!inputSize)
            return kIOReturnBadArgument;
        const uint32_t requestAt = (inputSize == kInputSizeLarge) ? kRequestAtLarge : kRequestAtSmall;
        const uint32_t dataMax = (inputSize == kInputSizeLarge) ? kDataMaxLarge : kDataMaxSmall;
        uint8_t *input = static_cast<uint8_t *>(IOMallocData(inputSize));
        if (!input)
            return kIOReturnNoMemory;
        IOReturn result = kIOReturnBadArgument;
        bool have = false;
        if (IOMemoryDescriptor *in = args->structureInputDescriptor) {
            // The caller's pages are wired for the copy (readBytes of an unprepared descriptor panics).
            if (in->prepare() == kIOReturnSuccess) {
                have = in->readBytes(0, input, inputSize) == inputSize;
                in->complete();
            }
        } else if (args->structureInput) {
            memcpy(input, args->structureInput, inputSize);
            have = true;
        }
        if (have) {
            uint32_t code, sent, length;
            memcpy(&code, input, 4);
            memcpy(&sent, input + 4, 4);
            memcpy(&length, input + requestAt + 24, 4);
            const bool set = code == X1E_SIOCSA80211;
            const uint32_t room = args->structureOutputDescriptor ? args->structureOutputDescriptorSize : args->structureOutputSize;
            if (!length) {
                if (set)
                    length = sent;
                else if (room > 4)
                    length = room < dataMax ? room : dataMax;
                memcpy(input + requestAt + 24, &length, 4);
            }
            if ((set || code == X1E_SIOCGA80211) && length <= dataMax && sent <= dataMax) {
                if (set && !fAdministrator) {
                    result = kIOReturnNotPrivileged;
                } else {
                    if (sent < length)
                        memset(input + kDataAt + sent, 0, length - sent);
                    int32_t reqType = 0;
                    memcpy(&reqType, input + requestAt + 16, 4);
                    if (!fIsAwdl && gAwdlEnabled && set && reqType == static_cast<int32_t>(kA80211VirtualIfCreate)) {
                        uint32_t role = 0;
                        if (length >= 16)
                            memcpy(&role, input + kDataAt + 12, 4);
                        else
                            memcpy(&role, input + requestAt + 20, 4);
                        result = (role == kA80211VirtRoleAwdl) ? 0 : EOPNOTSUPP;
                    } else if (!fIsAwdl && gAwdlEnabled && set &&
                               (reqType == static_cast<int32_t>(kA80211VirtualIfDelete) ||
                                reqType == static_cast<int32_t>(kA80211GatewayAddr))) {
                        result = 0;
                    } else {
                        result = static_cast<IOReturn>(handler(code, input + requestAt, input + kDataAt, length));
                        if (!result && !set && !fIsAwdl && gAwdlEnabled && reqType == static_cast<int32_t>(kA80211CardCaps)) {
                            uint32_t capsLen = 0;
                            memcpy(&capsLen, input + requestAt + 24, 4);
                            if (capsLen > dataMax)
                                capsLen = dataMax;
                            if (capsLen < kA80211CapsExtBytes && room >= kA80211CapsExtBytes) {
                                memset(input + kDataAt + capsLen, 0, kA80211CapsExtBytes - capsLen);
                                capsLen = kA80211CapsExtBytes;
                                memcpy(input + requestAt + 24, &capsLen, 4);
                            }
                            if (capsLen >= 5)
                                input[kDataAt + 4] |= 0x01u;                       // bit 32: APPLE80211_CAP_AWDL
                            if (capsLen >= 10)
                                input[kDataAt + 9] &= static_cast<uint8_t>(~0x01u); // bit 72: NAN stays off
                        }
                    }
                    if (!result && !set) {
                        uint32_t value;
                        memcpy(&value, input + requestAt + 20, 4);
                        memcpy(&length, input + requestAt + 24, 4);
                        if (length > dataMax)
                            length = dataMax;
                        const void *from = length ? static_cast<const void *>(input + kDataAt) : &value;
                        const uint32_t bytes = length ? length : 4;
                        if (IOMemoryDescriptor *out = args->structureOutputDescriptor) {
                            const uint32_t n = bytes < args->structureOutputDescriptorSize ? bytes : args->structureOutputDescriptorSize;
                            if (out->prepare() != kIOReturnSuccess) {
                                result = kIOReturnVMError;
                            } else {
                                if (out->writeBytes(0, from, n) != n)
                                    result = kIOReturnVMError;
                                else
                                    args->structureOutputDescriptorSize = n;
                                out->complete();
                            }
                        } else if (args->structureOutput) {
                            const uint32_t n = bytes < args->structureOutputSize ? bytes : args->structureOutputSize;
                            memcpy(args->structureOutput, from, n);
                            args->structureOutputSize = n;
                        }
                    }
                }
            }
        }
        IOFreeData(input, inputSize);
        return result;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *,
                            void *) override
    {
        switch (selector) {
        case 0:
        case 6: return request(args);
        case 1: return answerByte(args, 1);
        case 2: return registerEventAsync(args);
        case 3: return initEventPipe();
        case 4:
            if (!fIsAwdl)
                return kIOReturnUnsupported;
            haltEventPipe();
            return kIOReturnSuccess;
        case 5: return answerByte(args, fIsAwdl ? 1 : 0);
        case 7: return answerByte(args, 0);
        default: return kIOReturnUnsupported;
        }
    }
};
OSDefineMetaClassAndStructors(X1EWifiUserClient, IOUserClient)

// en0 / awdl0 as Wi-Fi / AWDL interfaces: Apple80211 ioctls and user client type 0 go to the radio; everything else stays the family's.
class X1EWifiInterface : public IOEthernetInterface {
    OSDeclareDefaultStructors(X1EWifiInterface)

public:
    bool fIsAwdl = false;

    const char *getNamePrefix() const override { return fIsAwdl ? "awdl" : "en"; }

    SInt32 performCommand(IONetworkController *controller, unsigned long cmd, void *arg0, void *arg1) override
    {
        if (cmd == X1E_SIOCSA80211 || cmd == X1E_SIOCGA80211) {
            int (*request)(unsigned long, void *) = fIsAwdl ? gAwdlRequest : gWifiRequest;
            if (!request || !arg1)
                return ENXIO; // before the radio attached: no device
            if (!fIsAwdl && gAwdlEnabled) {
                x1e_apple80211req_wire *rq = static_cast<x1e_apple80211req_wire *>(arg1);
                if (cmd == X1E_SIOCSA80211 && rq->req_type == static_cast<int32_t>(kA80211VirtualIfCreate)) {
                    uint32_t role = static_cast<uint32_t>(rq->req_val);
                    if (rq->req_data && rq->req_len >= 16) {
                        if (copyin(rq->req_data + 12, &role, sizeof(role)) != 0)
                            return EFAULT;
                    }
                    return (role == kA80211VirtRoleAwdl) ? 0 : EOPNOTSUPP;
                }
                if (cmd == X1E_SIOCSA80211 &&
                    (rq->req_type == static_cast<int32_t>(kA80211VirtualIfDelete) ||
                     rq->req_type == static_cast<int32_t>(kA80211GatewayAddr))) {
                    return 0;
                }
                if (cmd == X1E_SIOCGA80211 && rq->req_type == static_cast<int32_t>(kA80211CardCaps)) {
                    const uint32_t userCap = rq->req_len;
                    const SInt32 rc = request(cmd, arg1);
                    if (rc == 0 && rq->req_data && userCap >= 5) {
                        uint8_t caps[kA80211CapsExtBytes] = {};
                        const uint32_t have = rq->req_len < sizeof(caps) ? rq->req_len : static_cast<uint32_t>(sizeof(caps));
                        const uint32_t want = userCap >= sizeof(caps) ? static_cast<uint32_t>(sizeof(caps))
                                                                      : (have < userCap ? have : userCap);
                        if (have > 0 && copyin(rq->req_data, caps, have) == 0) {
                            caps[4] |= 0x01u;
                            caps[9] &= static_cast<uint8_t>(~0x01u);
                            if (copyout(caps, rq->req_data, want) == 0)
                                rq->req_len = want;
                        }
                    }
                    return rc;
                }
            }
            return request(cmd, arg1);
        }
        return IOEthernetInterface::performCommand(controller, cmd, arg0, arg1);
    }
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override
    {
        if (type != 0)
            return IOEthernetInterface::newUserClient(owningTask, securityID, type, handler);
        if (!(fIsAwdl ? gAwdlKernelRequest : gWifiKernelRequest))
            return kIOReturnNotReady;
        X1EWifiUserClient *client = OSTypeAlloc(X1EWifiUserClient);
        if (!client || !client->initWithTask(owningTask, securityID, type)) {
            OSSafeReleaseNULL(client);
            return kIOReturnNoMemory;
        }
        client->setIsAwdl(fIsAwdl);
        if (!client->attach(this)) {
            client->release();
            return kIOReturnError;
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnError;
        }
        static unsigned opened;
        if (opened++ < 16)
            IOLog("[x1e-net] %s: Apple80211 user client opened\n", fIsAwdl ? "awdl0" : "en0");
        *handler = client;
        return kIOReturnSuccess;
    }
    // The Wi-Fi subfamily (the framework lists the Ethernet-family interfaces whose SIOCGIFTYPE says Wi-Fi); the family
    // takes it between init and the attach. Named once the network stack attached it: airportd/wifip2pd look the service up by it.
    IOReturn attachToDataLinkLayer(IOOptionBits options, void *parameter) override
    {
        x1e_set_interface_subtype(this, kSubfamilyWifi);
        const IOReturn result = IOEthernetInterface::attachToDataLinkLayer(options, parameter);
        if (result == kIOReturnSuccess) {
            char name[16];
            snprintf(name, sizeof name, "%s%u", getNamePrefix(), getUnitNumber());
            setProperty("IOInterfaceName", name);
            if (fIsAwdl) {
                ifnet_t ifp = getIfnet();
                if (!ifp) {
                    IOLog("[x1e-net] %s getIfnet() returned null\n", name);
                } else {
                    const errno_t err = ifnet_set_eflags(ifp, kAwdlIfefFlags, kAwdlIfefFlags);
                    if (err != 0) {
                        IOLog("[x1e-net] %s ifnet_set_eflags(%#x) failed (%d)\n", name, kAwdlIfefFlags, err);
                    }
                }
            }
        }
        return result;
    }
};
OSDefineMetaClassAndStructors(X1EWifiInterface, IOEthernetInterface)

class X1EEthernet : public IOEthernetController {
    OSDeclareDefaultStructors(X1EEthernet)

    IOEthernetInterface *fInterface = nullptr;
    IONetworkMedium *fMedium = nullptr;
    IOEthernetAddress fAddress = {{X1E_LAA_PREFIX, 0x00, 0x01}}; // locally administered "X1E"
    bool fIsAwdl = false;
    bool fEnabled = false;

    static IOReturn gatedLink(OSObject *owner, void *up, void *, void *, void *);
    static IOReturn gatedAddress(OSObject *owner, void *mac, void *, void *, void *);
    static IOReturn gatedAwdlLink(OSObject *owner, void *up, void *, void *, void *);
    static void wifiInput(const uint8_t *eth, size_t length);
    static void wifiInputPacket(void *context, size_t length, x1e_wifi_packet_reader reader);
    static void wifiInputFlush();
    static void wifiLink(int up);
    static void wifiQuality(bool stationUp, int dbm);
    static IOReturn gatedQuality(OSObject *owner, void *sample, void *, void *, void *);
    int fLastQuality = -3;
    static void wifiAddress(const uint8_t mac[6]);
    static void awdlLink(int up);
    static ifnet_t awdlIfnet(void);
    static bool awdlMac(uint8_t out[6]);
    static void awdlPostEvent(uint32_t code, const void *payload, size_t length);

public:
    void setIsAwdl(bool value) { fIsAwdl = value; }
    ifnet_t bsdIfnet() const { return fInterface ? fInterface->getIfnet() : nullptr; }
    void copyAddress(uint8_t out[6]) const { memcpy(out, fAddress.bytes, 6); }

    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn getHardwareAddress(IOEthernetAddress *address) override;
    IOReturn setHardwareAddress(const IOEthernetAddress *address) override;
    IOReturn enable(IONetworkInterface *interface) override;
    IOReturn disable(IONetworkInterface *interface) override;
    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }
    IONetworkInterface *createInterface() override
    {
        X1EWifiInterface *made = OSTypeAlloc(X1EWifiInterface);
        if (made) {
            made->fIsAwdl = fIsAwdl;
            if (!made->init(this))
                OSSafeReleaseNULL(made);
        }
        return made;
    }
    UInt32 outputPacket(mbuf_t packet, void *param) override;
    IOReturn setPromiscuousMode(bool /*active*/) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool /*active*/) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress * /*addresses*/, UInt32 /*count*/) override { return kIOReturnSuccess; }
    using IOEthernetController::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *name, bool waitForFunction, void *p1, void *p2, void *p3,
                                  void *p4) override;
};

OSDefineMetaClassAndStructors(X1EEthernet, IOEthernetController)

namespace {
X1EEthernet *gEth = nullptr;
X1EEthernet *gAwdlEth = nullptr;
int (*volatile gWifiOutput)(mbuf_t) = nullptr;
int (*volatile gAwdlOutput)(mbuf_t) = nullptr;
volatile bool gWifiAttached = false;
volatile bool gWifiLink = false;
volatile bool gAwdlLink = false;
uint32_t gRxFrames = 0, gRxNoBuf = 0, gTxFrames = 0, gTxRefused = 0; // approximate counters (log only)
uint32_t gRxBatchPackets = 0, gRxBatchBytes = 0, gRxBatchErrors = 0; // W7: batched ifnet RX stats (worker thread only)

void deriveAwdlMac(uint8_t out[6])
{
    uint64_t seed = 0;
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    if (id && id->getLength() >= sizeof(seed))
        memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
    OSSafeReleaseNULL(chosen);
    if (seed) {
        uint64_t h = 0xcbf29ce484222325ULL;
        for (unsigned i = 0; i < 8u; ++i)
            h = (h ^ ((seed >> (8u * i)) & 0xffu)) * 0x100000001b3ULL;
        for (unsigned i = 0; i < 6u; ++i)
            out[i] = static_cast<uint8_t>(h >> (8u * i));
        out[0] = static_cast<uint8_t>(((out[0] ^ 0x04u) & 0xfcu) | 0x02u);
    } else {
        static const uint8_t kFallbackAwdl[6] = {0x06u, 0x58u, 0x31u, 0x45u, 0x00u, 0x01u};
        memcpy(out, kFallbackAwdl, 6);
    }
}
}

bool X1EEthernet::start(IOService *provider)
{
    if (fIsAwdl)
        deriveAwdlMac(fAddress.bytes);
    if (!IOEthernetController::start(provider))
        return false;

    OSDictionary *media = OSDictionary::withCapacity(1);
    IONetworkMedium *medium = IONetworkMedium::medium(
        IOMediumType(kIOMediumIEEE80211Auto), kLinkSpeed); // W6: an 802.11 medium (the SIOCGIFMEDIA answer)
    if (!media || !medium || !IONetworkMedium::addMedium(media, medium) || !publishMediumDictionary(media)) {
        OSSafeReleaseNULL(media);
        OSSafeReleaseNULL(medium);
        IOLog("[x1e-net] cannot publish medium\n");
        return false;
    }
    media->release();
    setSelectedMedium(medium);
    setLinkStatus(kIONetworkLinkValid | (fIsAwdl ? 0 : kIONetworkLinkActive), medium, fIsAwdl ? 0 : kLinkSpeed);
    fMedium = medium; // keeps the reference for later link changes

    if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&fInterface), false)) {
        IOLog("[x1e-net] cannot attach IOEthernetInterface\n");
        return false;
    }
    // IOTimeSyncClockManager requires an IOBuiltin IOEthernetInterface before its start.
    setProperty("IOModel", fIsAwdl ? "Qualcomm WCN7850 AWDL" : "Qualcomm WCN7850 Wi-Fi");
    setProperty(kIOBuiltin, true);
    setProperty("IOClassNameOverride", "IO80211Controller"); // W6: macOS takes en0/awdl0 for its Wi-Fi/P2P ports
    fInterface->setProperty(kIOBuiltin, true);
    fInterface->setProperty("IOModel", fIsAwdl ? "Qualcomm WCN7850 AWDL" : "Qualcomm WCN7850 Wi-Fi");
    if (fIsAwdl) {
        fInterface->setProperty("IOClassNameOverride", "IO80211P2PInterface");
        fInterface->setProperty("IO80211VirtualInterfaceRole", "AirLink");
    } else {
        fInterface->setProperty("IO80211InterfaceRole", "Infrastructure");
    }
    fInterface->setProperty(
        "NativeSandboxGrantProcess",
        "airportd,sharingd,wifivelocityd,wifip2pd,rapportd,ControlCenter,SystemUIServer,WiFiAgent,System Settings,configd,symptomsd,nesessionmanager,UserEventAgent");
    fInterface->registerService(kIOServiceSynchronous);

    const uint8_t *m = fAddress.bytes;
    IOLog("[x1e-net] %s (IOBuiltin) published, MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
          fIsAwdl ? "awdl0" : "en0", m[0], m[1], m[2], m[3], m[4], m[5]);

    if (!fIsAwdl) {
        gEth = this;
        publishResource("X1EEthernet");
        uint32_t awdlArg = 0;
        if (!PE_parse_boot_argn("x1e-awdl", &awdlArg, sizeof(awdlArg)))
            PE_parse_boot_argn("awdl", &awdlArg, sizeof(awdlArg));
        if (awdlArg == 1u && !gAwdlEth) {
            X1EEthernet *awdlCtrl = OSTypeAlloc(X1EEthernet);
            bool awdlAttached = false;
            if (awdlCtrl) {
                awdlCtrl->setIsAwdl(true);
                if (awdlCtrl->init(nullptr) && (awdlAttached = awdlCtrl->attach(provider)) && awdlCtrl->start(provider)) {
                    // 不对父 X1EEthernet 调用 registerService()，与 en0 保持一致，避免 IO80211 误匹配未实现 newUserClient 的控制器。
                    awdlCtrl->retain();
                    gAwdlEth = awdlCtrl;
                    gAwdlEnabled = true;
                } else {
                    if (awdlAttached)
                        awdlCtrl->detach(provider);
                    IOLog("[x1e-net] awdl0 controller failed to start\n");
                }
                OSSafeReleaseNULL(awdlCtrl);
            }
        }
    }
    return true;
}

void X1EEthernet::stop(IOService *provider)
{
    if (fInterface) {
        detachInterface(fInterface);
        OSSafeReleaseNULL(fInterface);
    }
    if (fIsAwdl) {
        gAwdlOutput = nullptr;
        gAwdlRequest = nullptr;
        gAwdlKernelRequest = nullptr;
        gAwdlLink = false;
        if (gAwdlEth == this)
            gAwdlEth = nullptr;
    } else {
        gWifiOutput = nullptr;
        gWifiRequest = nullptr;
        gWifiKernelRequest = nullptr;
        gWifiAttached = false;
        gWifiLink = false;
        if (gEth == this)
            gEth = nullptr;
    }
    OSSafeReleaseNULL(fMedium);
    IOEthernetController::stop(provider);
}

IOReturn X1EEthernet::getHardwareAddress(IOEthernetAddress *address)
{
    if (!address)
        return kIOReturnBadArgument;
    *address = fAddress;
    return kIOReturnSuccess;
}

// wifip2pd gives awdl0 a new random address whenever AWDL goes to sleep, and derives the IPv6 address from it. IOEthernetInterface
// calls this on the controller's gate, then sets the ifnet's address itself, but only if this succeeds: the ioctl reports success
// either way, so without it the IPv6 address no longer matched the one on the air and peers could not connect.
IOReturn X1EEthernet::setHardwareAddress(const IOEthernetAddress *address)
{
    if (!fIsAwdl)
        return kIOReturnUnsupported; // en0 has the address of the chip
    if (!address)
        return kIOReturnBadArgument;
    const uint8_t *m = address->bytes;
    if ((m[0] & 1u) || !(m[0] | m[1] | m[2] | m[3] | m[4] | m[5]))
        return kIOReturnBadArgument;
    if (!memcmp(fAddress.bytes, m, 6))
        return kIOReturnSuccess;
    fAddress = *address; // X1EWifiAwdl reads it at the next request
    setProperty(kIOMACAddress, (void *)m, kIOEthernetAddressSize);
    IOLog("[x1e-net] awdl0 takes the address %02x:%02x:%02x:%02x:%02x:%02x\n", m[0], m[1], m[2], m[3], m[4], m[5]);
    return kIOReturnSuccess;
}

IOReturn X1EEthernet::enable(IONetworkInterface * /*interface*/)
{
    fEnabled = true;
    if (fIsAwdl) {
        const bool up = gAwdlOutput && gAwdlLink;
        setLinkStatus(kIONetworkLinkValid | (up ? kIONetworkLinkActive : 0), fMedium, up ? kLinkSpeed : 0);
    } else {
        const bool up = !gWifiAttached || gWifiLink;
        setLinkStatus(kIONetworkLinkValid | (up ? kIONetworkLinkActive : 0), fMedium, up ? kLinkSpeed : 0);
    }
    return kIOReturnSuccess;
}

IOReturn X1EEthernet::disable(IONetworkInterface * /*interface*/)
{
    fEnabled = false;
    setLinkStatus(kIONetworkLinkValid, fMedium, 0);
    return kIOReturnSuccess;
}

UInt32 X1EEthernet::outputPacket(mbuf_t packet, void * /*param*/)
{
    if (!packet)
        return kIOReturnOutputSuccess;
    if (fIsAwdl) {
        int (*output)(mbuf_t) = gAwdlOutput;
        if (output) {
            (void)output(packet);
            return kIOReturnOutputSuccess;
        }
        ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr;
        if (ifp)
            ifnet_stat_increment_out(ifp, 0, 0, 1);
        freePacket(packet);
        return kIOReturnOutputSuccess;
    }
    const uint32_t len = static_cast<uint32_t>(mbuf_pkthdr_len(packet));
    ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr;
    int (*output)(mbuf_t) = gWifiOutput;
    if (output && output(packet) == 0) {
        gTxFrames++;
        if (ifp)
            ifnet_stat_increment_out(ifp, 1, len, 0);
        return kIOReturnOutputSuccess;
    }
    if (output && gTxRefused++ < 8)
        IOLog("[x1e-net] Wi-Fi refused a %u byte frame (link down or queue full)\n", len);
    if (ifp && output)
        ifnet_stat_increment_out(ifp, 0, 0, 1);
    freePacket(packet);
    return kIOReturnOutputSuccess; // dropped, as a full hardware queue would
}

// ---------------------------------------------------------------- W5/W10: Wi-Fi attachment
namespace {
int flatEthRead(void *context, size_t offset, void *destination, size_t length)
{
    memcpy(destination, static_cast<const uint8_t *>(context) + offset, length);
    return 0;
}
} // namespace

// Ported from UniXNU sheng WifiNet.cpp on_rx_packet (BSD-2-Clause-Patent, Copyright (c) 2026, UniXNU contributors):
// reads directly from Ath12kWifi fragments into mbuf chain, reserving 2 bytes before Ethernet header so IP header is 4-byte aligned.
void X1EEthernet::wifiInputPacket(void *context, size_t length, x1e_wifi_packet_reader reader)
{
    X1EEthernet *self = gEth;
    if (!self || !self->fInterface || !reader || length < ETHER_HDR_LEN || length > 2048)
        return;
    static constexpr size_t kAlign = 2;
    mbuf_t m = self->allocatePacket(UInt32(length + kAlign));
    if (!m) {
        gRxNoBuf++;
        gRxBatchErrors++;
        return;
    }
    size_t done = 0;
    bool first = true;
    for (mbuf_t n = m; n && done < length; n = mbuf_next(n)) {
        const size_t lead = mbuf_leadingspace(n);
        size_t room = mbuf_maxlen(n) - lead;
        if (first) {
            if (room < kAlign + ETHER_HDR_LEN)
                break;
            mbuf_setdata(n, static_cast<uint8_t *>(mbuf_datastart(n)) + lead + kAlign, 0);
            room -= kAlign;
        }
        const size_t take = (length - done < room) ? (length - done) : room;
        if (reader(context, done, mbuf_data(n), take)) {
            done = 0;
            break;
        }
        mbuf_setlen(n, take);
        done += take;
        first = false;
    }
    if (done != length) {
        self->freePacket(m);
        gRxNoBuf++;
        gRxBatchErrors++;
        return;
    }
    mbuf_pkthdr_setlen(m, length);
    gRxFrames++;
    gRxBatchPackets++;
    gRxBatchBytes += static_cast<uint32_t>(length);
    self->fInterface->inputPacket(m, UInt32(length), IONetworkInterface::kInputOptionQueuePacket);
    if (gRxBatchPackets >= 64)
        wifiInputFlush();
}

void X1EEthernet::wifiInput(const uint8_t *eth, size_t length)
{
    if (eth)
        wifiInputPacket(const_cast<uint8_t *>(eth), length, flatEthRead);
}

void X1EEthernet::wifiInputFlush()
{
    if (!gEth || !gEth->fInterface)
        return;
    gEth->fInterface->flushInputQueue();
    if (gRxBatchPackets || gRxBatchErrors) {
        if (ifnet_t ifp = gEth->fInterface->getIfnet())
            ifnet_stat_increment_in(ifp, gRxBatchPackets, gRxBatchBytes, gRxBatchErrors);
        gRxBatchPackets = 0;
        gRxBatchBytes = 0;
        gRxBatchErrors = 0;
    }
}

IOReturn X1EEthernet::gatedLink(OSObject *owner, void *up, void *, void *, void *)
{
    X1EEthernet *self = static_cast<X1EEthernet *>(owner);
    bool on = up != nullptr;
    self->setLinkStatus(kIONetworkLinkValid | (on ? kIONetworkLinkActive : 0), self->fMedium, on ? kLinkSpeed : 0);
    IOLog("[x1e-net] en0 link %s (rx %u, rx-nobuf %u, tx %u, tx-refused %u)\n", on ? "up" : "down", gRxFrames, gRxNoBuf,
          gTxFrames, gTxRefused);
    return kIOReturnSuccess;
}

namespace {
struct X1EWifiSample {
    bool stationUp;
    int dbm;
};
}

// An active IONetwork link and an Apple80211 RSSI event do not publish
// State:/Network/Interface/en0/LinkQuality. XNU sends the corresponding
// KEV_DL notification on a changed metric and coalesces identical reports.
IOReturn X1EEthernet::gatedQuality(OSObject *owner, void *sample, void *, void *, void *)
{
    auto *self = static_cast<X1EEthernet *>(owner);
    const auto &s = *static_cast<const X1EWifiSample *>(sample);
    ifnet_t ifp = self->bsdIfnet();
    if (!ifp || self->fIsAwdl || !gWifiAttached)
        return kIOReturnNotReady;
    const int quality = x1eWifiQuality(self->fEnabled, gWifiLink, s.stationUp, s.dbm);
    if (ifnet_set_link_quality(ifp, quality) != 0)
        return kIOReturnNotReady;
    if (quality != self->fLastQuality) {
        IOLog("[x1e-net] en0 link quality %d\n", quality);
        self->fLastQuality = quality;
    }
    return kIOReturnSuccess;
}

void X1EEthernet::wifiQuality(bool stationUp, int dbm)
{
    X1EWifiSample s{stationUp, dbm};
    if (gEth && gEth->getCommandGate())
        gEth->getCommandGate()->runAction(gatedQuality, &s);
}

void X1EEthernet::wifiLink(int up)
{
    gWifiLink = up != 0;
    if (gEth && gEth->getCommandGate())
        gEth->getCommandGate()->runAction(gatedLink, up ? reinterpret_cast<void *>(1) : nullptr);
}

IOReturn X1EEthernet::gatedAwdlLink(OSObject *owner, void *up, void *, void *, void *)
{
    X1EEthernet *self = static_cast<X1EEthernet *>(owner);
    const bool on = up != nullptr;
    self->setLinkStatus(kIONetworkLinkValid | (on ? kIONetworkLinkActive : 0), self->fMedium, on ? kLinkSpeed : 0);
    IOLog("[x1e-net] awdl0 link %s\n", on ? "up" : "down");
    return kIOReturnSuccess;
}

void X1EEthernet::awdlLink(int up)
{
    gAwdlLink = up != 0;
    if (gAwdlEth && gAwdlEth->getCommandGate())
        gAwdlEth->getCommandGate()->runAction(gatedAwdlLink, up ? reinterpret_cast<void *>(1) : nullptr);
}

ifnet_t X1EEthernet::awdlIfnet(void)
{
    X1EEthernet *ctrl = gAwdlEth;
    return ctrl ? ctrl->bsdIfnet() : nullptr;
}

bool X1EEthernet::awdlMac(uint8_t out[6])
{
    X1EEthernet *ctrl = gAwdlEth;
    if (!ctrl || !out)
        return false;
    ctrl->copyAddress(out);
    return true;
}

void X1EEthernet::awdlPostEvent(uint32_t code, const void *payload, size_t length)
{
    IOLock *lock = __atomic_load_n(&gAwdlEventPipeLock, __ATOMIC_ACQUIRE);
    if (!lock)
        return;
    clock_sec_t sec = 0;
    clock_usec_t usec = 0;
    clock_get_calendar_microtime(&sec, &usec);
    IOLockLock(lock);
    for (X1EWifiUserClient *c = gAwdlEventPipeClients; c; c = c->nextEventPipeClient()) {
        c->pushAwdlEventLocked(code, payload, length, static_cast<uint64_t>(sec), static_cast<uint64_t>(usec));
    }
    IOLockUnlock(lock);
}

IOReturn X1EEthernet::gatedAddress(OSObject *owner, void *mac, void *, void *, void *)
{
    X1EEthernet *self = static_cast<X1EEthernet *>(owner);
    const uint8_t *m = static_cast<const uint8_t *>(mac);
    if (!memcmp(self->fAddress.bytes, m, 6))
        return kIOReturnSuccess;
    memcpy(self->fAddress.bytes, m, 6);
    ifnet_t ifp = self->fInterface ? self->fInterface->getIfnet() : nullptr;
    errno_t e = ifp ? ifnet_set_lladdr(ifp, m, 6) : ENXIO;
    // The controller's own property, as IONetworkController::publishProperties sets it.
    self->setProperty(kIOMACAddress, (void *)m, kIOEthernetAddressSize);
    IOLog("[x1e-net] en0 takes the Wi-Fi address %02x:%02x:%02x:%02x:%02x:%02x (ifnet_set_lladdr -> %d)\n", m[0], m[1],
          m[2], m[3], m[4], m[5], e);
    return kIOReturnSuccess;
}

void X1EEthernet::wifiAddress(const uint8_t mac[6])
{
    if (gEth && gEth->getCommandGate())
        gEth->getCommandGate()->runAction(gatedAddress, const_cast<uint8_t *>(mac));
}

IOReturn X1EEthernet::callPlatformFunction(const OSSymbol *name, bool waitForFunction, void *p1, void *p2, void *p3,
                                           void *p4)
{
    if (!fIsAwdl && name && name->isEqualTo(kX1EWifiAttachFunction) && p1) {
        X1EWifiEthernetOps *ops = static_cast<X1EWifiEthernetOps *>(p1);
        ops->input = wifiInput;
        ops->inputPacket = wifiInputPacket;
        ops->inputFlush = wifiInputFlush;
        ops->link = wifiLink;
        ops->address = wifiAddress;
        ops->quality = wifiQuality;
        gWifiRequest = ops->request;
        gWifiKernelRequest = ops->kernelRequest;
        gWifiOutput = ops->output;
        gWifiAttached = true;
        // From here the link follows the Wi-Fi port: down until the supplicant authorizes it.
        wifiLink(0);
        IOLog("[x1e-net] Wi-Fi attached to en0\n");
        return kIOReturnSuccess;
    }
    if (fIsAwdl && name && name->isEqualTo(kX1EAwdlAttachFunction) && p1) {
        X1EAwdlEthernetOps *ops = static_cast<X1EAwdlEthernetOps *>(p1);
        ops->link = awdlLink;
        ops->ifnet = awdlIfnet;
        ops->mac = awdlMac;
        ops->postEvent = awdlPostEvent;
        gAwdlRequest = ops->request;
        gAwdlKernelRequest = ops->kernelRequest;
        gAwdlOutput = ops->output;
        awdlLink(0);
        IOLog("[x1e-net] Wi-Fi AWDL attached to awdl0\n");
        return kIOReturnSuccess;
    }
    return IOEthernetController::callPlatformFunction(name, waitForFunction, p1, p2, p3, p4);
}

extern "C" {
kern_return_t x1e_ethernet_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t x1e_ethernet_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
