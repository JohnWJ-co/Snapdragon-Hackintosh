#pragma once

// A root port in U0 does not imply a downstream hub port is awake.
// Only wake the directly attached device during its initial descriptor read.
namespace X1EHubResume {
static constexpr bool suspended(bool ss, uint16_t s, uint16_t change)
{
    // Reject disconnects, resets, over-current and pending changes.
    return !change && (ss ? (s & 0x3ffu) == 0x263u : (s & 0x11fu) == 0x107u);
}
static constexpr bool active(bool ss, uint16_t s)
{
    return ss ? (s & 0x3ffu) == 0x203u : (s & 0x11fu) == 0x103u;
}
static constexpr bool child(uint32_t root, uint32_t loc, uint32_t p, bool ss)
{
    return (root >> 24) >= 1u && (root >> 24) <= 3u && p >= 1u && p <= 15u &&
           (root & 0xffffffu) == (ss ? 0x200000u : 0x100000u) && loc == (root | (p << 16));
}
static uint32_t reports;

static void wake(IOService *port)
{
    if (!port || port->isInactive()) return;
    auto *driver = port->getProvider();
    if (!driver || driver->isInactive()) return;
    auto *hub = OSDynamicCast(IOUSBHostDevice, driver->getProvider());
    if (!hub || hub->isInactive() || usbProperty(hub, "bDeviceClass") != 9u ||
        usbProperty(hub, "kUSBCurrentConfiguration") != 1u || displayHub(hub)) return;
    struct Hold {
        IOService *node;
        explicit Hold(IOService *s) : node(s) { node->retain(); }
        ~Hold() { node->release(); }
    } keepPort(port), keepDriver(driver), keepHub(hub);
    const auto proto = usbProperty(hub, "bDeviceProtocol");
    const auto usb = usbProperty(hub, "bcdUSB");
    if (!((usb >= 0x200 && usb < 0x300 && proto <= 2u) ||
          (usb >= 0x300 && usb < 0x400 && proto == 3u))) return;
    const bool ss = proto == 3u;
    OSObject *obj = port->copyProperty("usb-port-number");
    OSData *data = OSDynamicCast(OSData, obj);
    uint32_t p = 0;
    if (data && data->getLength() == sizeof(p) && data->getBytesNoCopy())
        memcpy(&p, data->getBytesNoCopy(), sizeof(p));
    OSSafeReleaseNULL(obj);
    if (!child(usbProperty(hub, "locationID"), usbProperty(port, "locationID"), p, ss)) return;
    const uint16_t index = static_cast<uint16_t>(p);
    StandardUSB::DeviceRequest get{0xa3, 0, 0, index, 4};
    uint8_t bytes[4] = {};
    uint32_t n = 0;
    auto rc = hub->deviceRequest(hub, get, bytes, n, 100);
    const uint16_t before = bytes[0] | (uint16_t(bytes[1]) << 8);
    const uint16_t change = bytes[2] | (uint16_t(bytes[3]) << 8);
    const bool attempt = !rc && n == 4 && suspended(ss, before, change) &&
        !port->isInactive() && !hub->isInactive() && port->getProvider() == driver &&
        driver->getProvider() == hub;
    uint16_t after = before;
    if (attempt) {
        // USB 3 SET_FEATURE(PORT_LINK_STATE, U0), USB 2 CLEAR_FEATURE(PORT_SUSPEND).
        StandardUSB::DeviceRequest resume{0x23, uint8_t(ss ? 3 : 1), uint16_t(ss ? 5 : 2), index, 0};
        n = 0;
        rc = hub->deviceRequest(hub, resume, static_cast<void *>(nullptr), n, 100);
        if (!rc) {
            IOSleep(ss ? 2 : 25);
            for (unsigned i = 0; i < 4; ++i) {
                if (port->isInactive() || hub->isInactive()) break;
                n = 0;
                rc = hub->deviceRequest(hub, get, bytes, n, 100);
                if (rc || n != 4) break;
                after = bytes[0] | (uint16_t(bytes[1]) << 8);
                if (active(ss, after) || !(after & 1u) || (after & 0x18u)) break;
                if (i < 3) IOSleep(4);
            }
        }
    }
    if (__atomic_fetch_add(&reports, 1u, __ATOMIC_RELAXED) < 48u)
        IOLog("X1EHubResume ss=%u p=%u before=%x change=%x wake=%u after=%x rc=%x\n",
              unsigned(ss), p, unsigned(before), unsigned(change), unsigned(attempt), unsigned(after), unsigned(rc));
}
} // namespace X1EHubResume
