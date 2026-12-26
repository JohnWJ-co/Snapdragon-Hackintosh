// Host test: c++ -std=c++17 -fsanitize=address,undefined test_yoga_ec.cpp -o /tmp/test_yoga_ec
// A small model of the GENI I2C controller and of the EC behind it.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace x1e_yoga_ec {
static uint32_t rd32(volatile uint8_t *b, uint32_t off);
static void wr32(volatile uint8_t *b, uint32_t off, uint32_t v);
}
#define X1E_YOGA_EC_TEST_IO
#include "X1EYogaEC.h"

using namespace x1e_yoga_ec;

static unsigned checks;
#define CHECK(v) do { ++checks; if (!(v)) { std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #v); std::exit(1); } } while (0)

struct Sim {
    uint32_t fw = 0x00020001u, status = 0, irq = 0, txLen = 0, rxLen = 0, cmd = 0, fifo = 0, delays = 0;
    bool active = false, stuck = false;
    int nackAt = -1, hangAt = -1, transfers = 0; // which transfer fails, counted from 0
    std::vector<uint32_t> writes;                // address << 16 | register << 8 | value
    std::vector<bool> stretched;
    uint32_t reply = 0;
};
static Sim s;
static volatile uint8_t regs[4];

uint32_t x1e_yoga_ec::rd32(volatile uint8_t *, uint32_t off)
{
    switch (off) {
    case kGeniFwRev: return s.fw;
    case kGeniStatus: return (s.active || s.stuck) ? kCmdActive : 0u;
    case kMIrqStatus: return s.irq;
    case kRxFifoStatus: return 1u;
    case kRxFifo: return s.reply;
    default: std::fprintf(stderr, "read %#x\n", off); std::abort();
    }
}

void x1e_yoga_ec::wr32(volatile uint8_t *, uint32_t off, uint32_t v)
{
    switch (off) {
    case kMIrqClear: s.irq &= ~v; break;
    case kTxTransLen: s.txLen = v; break;
    case kRxTransLen: s.rxLen = v; break;
    case kMCmd0: CHECK(!s.active); s.cmd = v; s.active = true; s.fifo = 0; break;
    case kTxFifo: CHECK(s.active); s.fifo = v; break;
    case kMCmdCtrl:
        s.irq |= (v & kCtrlCancel) ? kIrqCmdCancel : kIrqCmdAbort;
        s.active = false;
        break;
    default: std::fprintf(stderr, "write %#x\n", off); std::abort();
    }
}

static void delayUs(uint32_t us)
{
    s.delays += us;
    if (!s.active) return;
    const int n = s.transfers++;
    if (n == s.hangAt) { --s.transfers; return; }
    if (n == s.nackAt) { s.irq |= kIrqNack | kIrqCmdDone; s.active = false; return; }
    const uint32_t addr = (s.cmd >> 9) & 0x7fu;
    if ((s.cmd >> 27) == 1u) {
        CHECK(s.txLen == 2u);
        s.writes.push_back(addr << 16 | (s.fifo & 0xffu) << 8 | ((s.fifo >> 8) & 0xffu));
        s.stretched.push_back(s.cmd & kStopStretch);
    } else {
        CHECK((s.cmd >> 27) == 2u && s.rxLen == 3u);
        s.reply = 0x00u << 24 | 0x0fu << 16 | 0xa0u << 8 | 0x02u;
    }
    s.irq |= kIrqCmdDone;
    s.active = false;
}

int main()
{
    // Going to sleep: screen off, then suspend. Each a complete write with a stop.
    s = {};
    CHECK(notifySleep(regs, delayUs, true) == 0);
    CHECK((s.writes == std::vector<uint32_t>{0x762303u, 0x762301u}));
    CHECK((s.stretched == std::vector<bool>{false, false}));
    CHECK(s.irq == 0 && !s.active);

    // Waking: suspend exit, then screen on.
    s = {};
    CHECK(notifySleep(regs, delayUs, false) == 0);
    CHECK((s.writes == std::vector<uint32_t>{0x762300u, 0x762304u}));

    // The first report is lost: the error is returned and the second still goes out.
    s = {};
    s.nackAt = 0;
    CHECK(notifySleep(regs, delayUs, false) == -4);
    CHECK((s.writes == std::vector<uint32_t>{0x762304u}));
    s = {};
    s.nackAt = 1;
    CHECK(notifySleep(regs, delayUs, false) == -4);
    CHECK((s.writes == std::vector<uint32_t>{0x762300u}));

    // A bus that never answers: bounded, and the controller is left idle.
    s = {};
    s.hangAt = 0;
    CHECK(notify(regs, delayUs, Event::SuspendEnter) == -4);
    CHECK(s.writes.empty() && !s.active && s.delays <= 10000u);

    // Controller without a clock, stuck, or not mapped: nothing is sent.
    s = {};
    s.fw = 0;
    CHECK(notifySleep(regs, delayUs, true) == -2 && s.writes.empty() && s.transfers == 0);
    s = {};
    s.fw = 0xFFFFFFFFu;
    CHECK(notifySleep(regs, delayUs, true) == -2 && s.transfers == 0);
    s = {};
    s.stuck = true;
    CHECK(notifySleep(regs, delayUs, true) == -3 && s.transfers == 0);
    CHECK(notifySleep(nullptr, delayUs, true) == -1);

    // The fan reading is unchanged.
    s = {};
    FanResult f = readFanRpm(regs, delayUs);
    CHECK(f.rc == 0 && f.rpm == 4000u && f.fwRev == 0x00020001u);
    CHECK((s.writes == std::vector<uint32_t>{0x762201u}) && s.stretched[0]);
    s = {};
    s.nackAt = 0;
    CHECK(readFanRpm(regs, delayUs).rc == -4);
    s = {};
    s.nackAt = 1;
    CHECK(readFanRpm(regs, delayUs).rc == -5);
    s = {};
    s.fw = 0;
    CHECK(readFanRpm(regs, delayUs).rc == -2);

    std::printf("PASS yoga ec: %u checks\n", checks);
}
