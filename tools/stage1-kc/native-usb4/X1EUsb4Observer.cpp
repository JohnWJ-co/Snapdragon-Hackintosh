/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// 专用于右口的观察版。只读两个驱动的内存快照，无 Router、固件或上电入口。
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include "X1EUsb4Reservation.h"

using namespace x1e_usb4;
static_assert(kReservedPort == 2 && kReservedBus == 1, "Port 2 build only");

namespace {
bool registered = false;

IOService *peer(const char *name)
{
    auto *match = IOService::serviceMatching(name);
    if (!match) return nullptr;
    auto *service = IOService::copyMatchingService(match);
    match->release();
    return service;
}

int readObservation SYSCTL_HANDLER_ARGS
{
    auto *display = peer("AppleParavirtDisplay");
    auto *usb = peer("X1EUsbManager");
    auto sample = [display](ReservedPan &pan) {
        return display && !display->isInactive() && display->callPlatformFunction(
            kPanFunction, false, &pan, nullptr, nullptr, nullptr) == kIOReturnSuccess;
    };
    ReservedPan first{}, last{};
    const bool online = sample(first);
    BootState boot = BootState::Unavailable;
    if (!usb || usb->isInactive() || usb->callPlatformFunction(
            kBootFunction, false, &boot, nullptr, nullptr, nullptr) != kIOReturnSuccess)
        boot = BootState::Unavailable;
    const bool stable = online && sample(last) && first.unchanged(last);
    if (usb) usb->release();
    if (display) display->release();
    const auto cable = stable ? last.cable() : Cable{};
    char out[256];
    int n = snprintf(out, sizeof(out),
        "port=2 mode=observe boot_idle=%u stable=%u gen=%llu n=%u word=0x%08x vid=0x%04x "
        "flags=0x%08x candidate_eudo=0x%08x candidate_ps=%02x/%02x/%02x boot_state=%s",
        unsigned(boot == BootState::Idle), unsigned(stable), (unsigned long long)last.generation, last.samples,
        last.word, last.vid, last.ext, cable.eudo, cable.ps8830[0], cable.ps8830[1], cable.ps8830[2],
        bootStateName(boot));
    if (n < 0 || size_t(n) >= sizeof(out)) return EOVERFLOW;
    return SYSCTL_OUT(req, out, size_t(n) + 1);
}
} // namespace

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_usb4_observation,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                  nullptr, 0, readObservation, "A", "Port 2 cached PAN and boot xHCI acknowledgement");

class X1EUsb4 : public IOService {
    OSDeclareDefaultStructors(X1EUsb4)
    bool ownsOid = false;
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};
OSDefineMetaClassAndStructors(X1EUsb4, IOService)

bool X1EUsb4::start(IOService *provider)
{
    uint32_t mask = 0;
    PE_parse_boot_argn("x1e-usb4", &mask, sizeof(mask));
    if (!reserveAtBoot(mask) || !IOService::start(provider)) return false;
    if (__atomic_exchange_n(&registered, true, __ATOMIC_ACQ_REL)) return false;
    ownsOid = true;
    setName("X1EUsb4");
    setProperty("X1EUsb4RawMask", (unsigned long long)mask, 32);
    setProperty("X1EUsb4AllowedMask", 0ULL, 32);
    setProperty("X1EUsb4Port2ReadOnly", true);
    setProperty("X1EUsb4Handoff", "observe-only");
    sysctl_register_oid(&sysctl__debug_x1e_usb4_observation);
    registerService();
    IOLog("[x1e-usb4] Port 2 observer only, no power worker\n");
    return true;
}

void X1EUsb4::stop(IOService *provider)
{
    if (ownsOid) {
        sysctl_unregister_oid(&sysctl__debug_x1e_usb4_observation);
        ownsOid = false;
        __atomic_store_n(&registered, false, __ATOMIC_RELEASE);
    }
    IOService::stop(provider);
}

extern "C" kern_return_t x1e_usb4_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
extern "C" kern_return_t x1e_usb4_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
