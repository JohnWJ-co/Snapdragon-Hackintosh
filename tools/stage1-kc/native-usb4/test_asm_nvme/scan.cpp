// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#define X1E_USB4_KERNEL 1
static std::function<void()> tick;
static unsigned polls, afterWrite, probes;
static uint32_t mask;
static void IOSleep(unsigned ms) {
    if (ms == 50) {
        ++polls;
        tick();
    }
}
static void IODelay(unsigned) {}
static void IOLog(const char *, ...) {}
struct Bus {
    uint32_t rtrRd(uint32_t) { return 0; }
    void rtrWr(uint32_t, uint32_t) { assert(!polls); }
};
struct Fake {
    bool va = true, ecam = false;
    std::map<unsigned, unsigned> r;
    unsigned reads = 0, writes = 0;
    bool open(uint64_t, uint32_t) { return true; }
    void close() {}
    uint32_t rd(unsigned o) const {
        auto p = r.find(o);
        if (p == r.end())
            return ecam ? 0xffffffffu : 0;
        if (ecam && probes && o == 0x200010 && p->second == 0xffffffffu)
            return mask;
        return p->second;
    }
    void wr(unsigned o, unsigned v) {
        ++writes;
        if (polls) {
            ++afterWrite;
            assert(ecam && o >= 0x200000 && o < 0x201000);
        }
        if (ecam && o == 0x200010 && v == 0xffffffffu)
            ++probes;
        r[o] = v;
    }
    bool upd(unsigned o, unsigned m, unsigned v) {
        wr(o, (rd(o) & ~m) | (v & m));
        return true;
    }
};
#include "mock.inc"
using namespace x1e_usb4;
static unsigned fixturePort;
struct Test {
    X1EUsb4PcieTunnel t;
    Bus bus{};
    bool live = true;
    int checks = 0;
    std::map<unsigned, unsigned> &cfg = t.cfgWin_.r;
    Test() {
        polls = afterWrite = probes = 0;
        mask = 0xffffc004;
        t.cfg_ = &kPcieTunnelCfgs[fixturePort];
        t.cfgWin_.ecam = true;
        t.dbi_.r[0xf48] = 0x11401;
        t.parf_.r[0x1b0] = 0x111;
        for (unsigned o : {0u, 0x100000u}) {
            cfg[o] = 0x24631b21;
            cfg[o + 8] = 0x06040001;
            cfg[o + 0xc] = 0x10000;
            cfg[o + 0x34] = 0;
        }
        tick = []() {};
    }
    void endpoint(uint32_t cls = 0x01080200) {
        cfg[0x200000] = 0x577210ec;
        cfg[0x200008] = cls;
        cfg[0x20000c] = 0;
        cfg[0x200010] = 4;
        cfg[0x200014] = 0;
        cfg[0x200034] = 0x40;
        cfg[0x200040] = 0x10;
        cfg[0x200050] = 0x440000;
        cfg[0x200048] = 0;
    }
    bool run(unsigned port = fixturePort) {
        return t.stepTrainAndScan(bus, port, [&]() {
            ++checks;
            return live;
        });
    }
    void fail(unsigned count) {
        assert(!run());
        assert(polls == count);
        assert(!afterWrite && !probes);
        assert(t.diag.err == -9 && !t.diag.nvme.found);
        assert(t.cfgWin_.writes == 12);
    }
};
int main() {
    for (fixturePort = 0; fixturePort <= 1; ++fixturePort) {
        const uint32_t base = fixturePort ? 0x50000000u : 0x40000000u;
        assert(kPcieTunnelCfgs[fixturePort].mem32Base == base);
        {
            Test a;
            a.endpoint();
            assert(a.run());
            assert(polls == 0 && probes == 1 && !a.checks);
            assert(a.t.diag.nvme.bar0Phys == base);
        }
        {
            Test a;
            assert(!a.t.stepTrainAndScan(a.bus, fixturePort));
            assert(!polls);
        }
        {
            Test a;
            a.fail(30);
        }
        {
            Test a;
            a.live = false;
            a.fail(0);
        }
        {
            Test a;
            assert(!a.run(1 - fixturePort));
            assert(!polls && !a.checks);
        }
        {
            Test a;
            a.cfg[0] = 0x12341b21;
            a.fail(0);
        }
        {
            Test a;
            a.cfg[0x100008] = 0x06040100;
            a.fail(0);
        }
        {
            Test a;
            a.endpoint(0x03000000);
            a.fail(0);
        }
        {
            Test a;
            a.endpoint();
            mask = 0;
            assert(!a.run() && !polls && probes == 1 && !a.checks);
        }
        for (unsigned n : {1u, 7u, 29u}) {
            Test a;
            tick = [&]() {
                if (polls == n)
                    a.endpoint();
            };
            assert(a.run());
            assert(probes == 1 && polls == n + 1 && afterWrite == 5);
            assert(a.t.diag.scanDevices == 3 && a.t.scannedCount_ == 3 && a.t.diag.nvme.bus == 3);
            assert(a.t.diag.nvme.bar0Phys == base && a.t.diag.nvme.bar0Size == 16384);
            assert(a.t.nextMem_ == base + 0x100000 && a.t.memEnd_ == base + 0x10000000);
            assert(a.t.diag.nvme.pcieLinkSpeed == 4 && a.t.diag.nvme.pcieLinkWidth == 4);
            assert(a.t.cfgWin_.writes == 17);
        }
        {
            Test a;
            tick = [&]() {
                if (polls == 30)
                    a.endpoint();
            };
            a.fail(30);
        }
        {
            Test a;
            tick = [&]() {
                if (polls == 4)
                    a.live = false;
            };
            a.fail(4);
        }
        {
            Test a;
            tick = [&]() {
                if (polls == 2)
                    a.endpoint();
                if (polls == 3)
                    a.live = false;
            };
            a.fail(3);
        }
        {
            Test a;
            tick = [&]() { a.t.parf_.r[0x1b0] = 0x10; };
            a.fail(1);
        }
        {
            Test a;
            tick = [&]() { a.cfg[0x100000] = 0xffffffff; };
            a.fail(1);
        }
        {
            Test a;
            tick = [&]() { a.cfg[0x100018] = 0; };
            a.fail(1);
        }
        {
            Test a;
            tick = [&]() { a.cfg[0x100020] = 0; };
            a.fail(1);
        }
        {
            Test a;
            tick = [&]() {
                a.cfg[0x100020] &= 0xfff0fff0;
                a.endpoint();
            };
            assert(a.run());
        }
        {
            Test a;
            tick = [&]() { a.endpoint(0x03000000); };
            a.fail(1);
        }
        {
            Test a;
            tick = [&]() {
                a.endpoint();
                if (polls == 2)
                    a.cfg[0x200000]++;
            };
            a.fail(2);
        }
        {
            Test a;
            tick = [&]() {
                a.endpoint();
                if (polls == 2)
                    a.cfg[0x200008]++;
            };
            a.fail(2);
        }
        {
            Test a;
            tick = [&]() {
                a.endpoint();
                if (polls == 2)
                    a.cfg[0x200010] = 0xffffffff;
            };
            a.fail(2);
        }
        {
            Test a;
            tick = [&]() {
                a.endpoint();
                a.cfg[0x20000c] = 0x10000;
            };
            a.fail(1);
        }
        {
            Test a;
            tick = [&]() {
                a.endpoint();
                mask = 0xffe00004;
            };
            assert(!a.run());
            assert(probes == 1 && afterWrite == 2 && polls == 2 && a.cfg[0x200010] == 4);
        }
        {
            Test a;
            tick = [&]() {
                if (polls < 5)
                    a.cfg[0x200000] = 0xffff0001;
                else
                    a.endpoint();
            };
            assert(a.run());
            assert(polls == 6 && probes == 1);
        }
        printf("PASS P%u: 27 simulated paths; mem32Base=%#x, initial, bounded wait, live, L0, IDs, "
               "windows, BAR, unplug\n",
               fixturePort, base);
        {
            Test a;
            tick = [&]() {
                a.cfg[0x100020] =
                    computeRootMemWindowReg(kPcieTunnelCfgs[1 - fixturePort].mem32Base, 0x100000);
            };
            a.fail(1);
        }
    }
    {
        Test p2;
        assert(fixturePort == 2);
        p2.fail(0);
        assert(!p2.checks);
    }
    {
        Test p2;
        p2.endpoint();
        assert(p2.run() && !polls && !p2.checks && probes == 1);
    }
    puts("PASS cross-port aperture mismatch P0/P1, P2 normal fast scan and no retries");
}
