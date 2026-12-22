// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared by the R1 worker and the host test with simulated register access.
static bool disabled = false;
static uint64_t nowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}
struct Track {
    // 0 reset, 1 waiting for open CC, 2 settling, 3 open, 4 USB attach,
    // 5 matched Pin D transition. Consume it once even on lock contention.
    unsigned phase = 0, ori = 0;
    uint64_t gen = 0, started = 0;
    uint32_t idleEpoch = 0;
    bool update(const Snapshot &p, uint64_t ms, uint32_t epoch)
    {
        if (!phase)
            phase = 1;
        if (!p.valid || p.port || p.hpd || !p.generation || ms < started || p.mux >= 4 || p.mux == 2) {
            phase = 0;
            return false;
        }
        if (p.open && p.orientation == 2 && (!p.svid || p.svid == 0xff01 || p.svid == 0xff00) && !p.mux &&
            !p.ext && !p.pin) {
            if (phase == 1 || gen != p.generation || epoch != idleEpoch || !epoch) {
                phase = 2;
                started = ms;
                gen = p.generation;
                idleEpoch = epoch;
                return false;
            }
            if (phase == 2 && ms - started >= 1250u)
                phase = 3;
            return false;
        }
        if (p.open) {
            phase = 0;
            return false;
        }
        if (phase == 1)
            return false;
        if (!epoch || idleEpoch != epoch) {
            phase = 0;
            return false;
        }
        if (phase == 3 && p.mux == 1 && p.generation == gen + 1 && p.orientation <= 1 && !p.pin && !p.ext) {
            phase = 4;
            ori = p.orientation;
            gen = p.generation;
            started = ms;
            return false;
        }
        if (phase == 4 && p.orientation == ori && ms - started <= 900u) {
            if (p.mux == 1 && p.generation == gen)
                return false;
            if (p.mux == 3 && p.generation == gen + 1 && p.pin == 4 && p.ext == 4 && p.svid == 0xff01 &&
                ms - started >= 350u) {
                phase = 5;
                gen = p.generation;
                return true;
            }
        }
        phase = 0;
        return false;
    }
};
static Track track{};
static unsigned trackState;
// The complete P0 USB3 + DP handoff profile. These are byte registers
// replicated on read. Only the Type-C selector is allowed to vary.
static constexpr uint32_t controls[] = {
    kQmpComOff + kComPhyModeCtrl,     kQmpComOff + kComTypecCtrl,         kQmpComOff + kComResetOvrdCtrl,
    kQmpComOff + kComSwReset,         kQmpComOff + kComPowerDownCtrl,     kQmpComOff + kComSwiCtrl,
    kQmpUsb3PcsOff + kPcsSwReset,     kQmpUsb3PcsOff + kPcsPowerDownCtrl, kQmpUsb3PcsOff + kPcsStartCtrl,
    kQmpPcsAonOff + kPcsAonUsb4Clamp, kQmpUsb4PcsOff + kPcsSwReset,       kQmpUsb4PcsOff + kPcsPowerDownCtrl,
    kQmpUsb4PcsOff + kPcsStartCtrl};
static constexpr unsigned controlCount = sizeof(controls) / sizeof(controls[0]);
static_assert(controlCount == 13);
static bool profile(const uint32_t *r)
{
    const uint32_t ref[13] = {3, 2, 0x15, 0, 1, 0, 0, 1, 3, 1, 1, 0, 0};
    for (unsigned i = 0; i < 13; ++i) {
        const uint32_t actual = r[i];
        if (actual != ref[i] * 0x01010101u && !(i == 1 && actual == 0x03030303u))
            return false;
    }
    return true;
}
static bool active(const Snapshot &p)
{
    return p.generation && p.valid && !p.port && p.orientation < 2u && p.mux == 3u && p.pin == 4u && !p.hpd &&
           p.ext == 4u && p.svid == 0xff01u && !p.open;
}
static bool powered(const uint32_t *r)
{
    for (unsigned i = 0; i < 8; i++)
        if (r[i] == UINT32_MAX)
            return false;
    return (r[0] & 0x80000001u) == 0x80000000u && (r[1] & 0x80000001u) == 0x80000000u &&
           !((r[2] | r[3]) & 0x80000000u) && !((r[4] | r[5] | r[6] | r[7]) & 1u);
}
static unsigned sample(Capture &s, IOService *d, x1e_usb4_r1::R1Context &c, IOService *usb = nullptr)
{
    if (!ready(c))
        return 2;
    if (disabled)
        return 41;
    if (track.phase != 5 || !pan(d, s.port) || !active(s.port) || track.gen != s.port.generation ||
        s.port.orientation != track.ori)
        return 42;
    IO io{};
    if (!io.gcc.open(kGccPhys, kGccSize, true))
        return 4;
    const uint32_t offsets[] = {0x39004, 0x50024, 0x39060, 0x39064, 0x50000, 0x50004,
                                0x5000c, 0x50010, 0x23000, 0x23004, 0x423b4};
    for (unsigned i = 0; i < 11; ++i)
        s.clocks[i] = io.gcc.rd(offsets[i]);
    if (!powered(s.clocks))
        return 5;
    if (!io.root.open(0x0a600000ULL, 0x10000u, true) || !io.qmp.open(kQmpPort0Phys, kQmpSize, false))
        return 6;
    auto stable = [&]() {
        Snapshot p{};
        if (!ready(c) || !pan(d, p) || !active(p) || p.generation != s.port.generation ||
            p.orientation != s.port.orientation)
            return false;
        uint32_t e = 0;
        if (!isIdle(usb, e) || e != track.idleEpoch || nowMs() - track.started > 1000u)
            return false;
        uint32_t g[8]{};
        for (unsigned i = 0; i < 8; ++i)
            g[i] = io.gcc.rd(offsets[i]);
        if (!powered(g))
            return false;
        s.cmd = io.root.rd(0x20u);
        s.sts = io.root.rd(0x24u);
        s.usb2 = io.root.rd(0x420u);
        s.usb3 = io.root.rd(0x430u);
        return (s.cmd & 3u) == 1u && !(s.sts & 0x1805u) && io.root.rd(0xc120u) == 0x33313130u &&
               s.usb2 == 0x0e0002a0u && s.usb3 == 0x0e0002a0u;
    };
    if (!stable())
        return 7;
    for (unsigned i = 0; i < 8; i++) {
        IOSleep(5);
        if (!stable())
            return 21;
    }
    for (unsigned i = 0; i < controlCount; ++i) {
        s.com[i] = io.qmp.rd(controls[i]);
        if (s.com[i] == UINT32_MAX)
            return 8;
    }
    if (!stable())
        return 9;
    for (unsigned i = 0; i < controlCount; ++i)
        if (io.qmp.rd(controls[i]) != s.com[i])
            return 10;
    if (!profile(s.com))
        return 11;
    const unsigned flip = s.port.orientation;
    if ((s.com[1] & 1u) == flip)
        return 44; // Already selected. Leave I2C alone.
    if ((s.clocks[8] | s.clocks[9] | s.clocks[10]) & 0x80000000u)
        return 12;
    if (!io.se.open(0x00b8c000ULL, kGeniI2cSize))
        return 13;
    for (unsigned i = 8; i < 11; ++i)
        if (io.gcc.rd(offsets[i]) & 0x80000000u)
            return 14;
    s.fw = io.i2cRd(kGeniFwRevRoOff);
    s.busy = io.i2cRd(kGeniStatusOff);
    s.ios = io.i2cRd(0x908u);
    s.irq = io.i2cRd(kGeniMIrqStatusOff);
    if (((s.fw >> 8) & 255u) != 3u || (s.busy & 3u) || (s.ios & 3u) != 3u || s.ios == UINT32_MAX ||
        (s.irq & 0x33c03e1fu) || (io.i2cRd(kGeniDmaModeEnOff) & 1u) ||
        (io.i2cRd(kGeniRxFifoStatOff) & 0x1ffffffu) || !stable())
        return 15;
    uint8_t reg = 0, value[3]{};
    // Single I2C register pointer followed by a read. No retimer payload.
    s.result = geniI2cXfer(io, kPs8830Addr, &reg, 1u, value, 3u);
    if (s.result)
        return 16;
    s.ps = (uint32_t(value[0]) << 16) | (uint32_t(value[1]) << 8) | value[2];
    if (!stable())
        return 17;
    if (s.ps != 0x218500u && s.ps != 0x238500u)
        return 22;
    if ((s.com[1] & 1u) != ((s.ps >> 17) & 1u))
        return 43;
    if (flip > 1u || !stable())
        return 24;
    for (unsigned i = 0; i < controlCount; ++i)
        if (io.qmp.rd(controls[i]) != s.com[i])
            return 25;
    const uint8_t target = uint8_t(0x21u | (flip << 1));
    for (unsigned i = 8; i < 11; ++i)
        if (io.gcc.rd(offsets[i]) & 0x80000000u)
            return 30;
    if (io.i2cRd(kGeniStatusOff) & 3u)
        return 31;
    if (io.qmp.rd(kComTypecCtrl) != s.com[1] || !stable())
        return 27;
    // Fail closed after a partial change. A second write or rollback
    // could race link training if the idle epoch has ended.
    disabled = true;
    // Keep the observed shared reset, DP, power, clock and TX/RX choices.
    // The QMP selector is written first, then PS register 0 bit 1 only.
    io.qmp.wr(kComTypecCtrl, 2u | flip);
    s.com[1] = io.qmp.rd(kComTypecCtrl);
    if (s.com[1] != (2u | flip) * 0x1010101u)
        return 28;
    if (!stable())
        return 29;
    uint8_t pkt[2] = {0, target};
    s.result = geniI2cXfer(io, kPs8830Addr, pkt, 2u, nullptr, 0u);
    if (s.result)
        return 32;
    if (!stable())
        return 33;
    s.result = geniI2cXfer(io, kPs8830Addr, &reg, 1u, value, 3u);
    if (s.result)
        return 34;
    s.ps = (uint32_t(value[0]) << 16) | (uint32_t(value[1]) << 8) | value[2];
    if (value[0] != target || value[1] != 0x85 || value[2])
        return 35;
    if (!stable())
        return 36;
    for (unsigned i = 0; i < controlCount; ++i)
        if (io.qmp.rd(controls[i]) != s.com[i])
            return 37;
    disabled = false;
    return 40;
}
static void resetTrack()
{
    track = Track{};
    __atomic_store_n(&trackState, 0u, __ATOMIC_RELEASE);
}
