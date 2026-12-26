// Host test: c++ -std=c++14 -fsanitize=address,undefined test_usb_sleep.cpp -o /tmp/test_usb_sleep
#include "X1EUsbSleep.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

static unsigned checks;
#define CHECK(v) do { ++checks; if (!(v)) { std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #v); std::exit(1); } } while (0)

using namespace X1EUsbSleep;

static void testDoor()
{
    MmioDoor d;
    unsigned waits = 0;
    CHECK(d.enter() && d.enter());
    d.leave();

    // One thread is still inside: it is waited for, and if it never leaves the door opens again.
    CHECK(!d.shutFor(5, [&] { ++waits; CHECK(!d.enter()); }));
    CHECK(waits == 5);
    CHECK(d.enter());
    d.leave();

    waits = 0;
    CHECK(d.shutFor(5, [&] { if (++waits == 3) d.leave(); }));
    CHECK(waits == 3);
    CHECK(!d.enter() && !d.enter());
    d.open();
    CHECK(d.enter());
    d.leave();
    CHECK(d.inside == 0 && d.shut == 0);

    // Threads hammer the door while it is shut and opened: nobody is ever inside while the power is off.
    std::atomic<bool> powered{true}, stop{false}, caught{false};
    std::atomic<unsigned> passes{0};
    std::vector<std::thread> pollers;
    for (int i = 0; i < 4; ++i)
        pollers.emplace_back([&] {
            while (!stop) {
                if (!d.enter()) { std::this_thread::yield(); continue; }
                if (!powered) caught = true;
                ++passes;
                if (!powered) caught = true;
                d.leave();
            }
        });
    unsigned nights = 0;
    for (unsigned i = 0; i < 3000; ++i) {
        const unsigned seen = passes;
        while (passes == seen) std::this_thread::yield();
        if (!d.shutFor(100000, [] { std::this_thread::yield(); })) continue;
        ++nights;
        powered = false;
        for (volatile int spin = 0; spin < 200; spin = spin + 1) {}
        powered = true;
        d.open();
    }
    stop = true;
    for (auto &t : pollers) t.join();
    CHECK(!caught);
    CHECK(nights > 2900);
    CHECK(d.inside == 0);
}

int main()
{
    testDoor();
    const uint32_t empty[2] = {0x0e0002a0u, 0x0e0002a0u}, stick[2] = {0x0e0002a0u, 0x0e001263u};
    CHECK(!keepsPower(0x4u, empty, 2));
    CHECK(keepsPower(0x5u, empty, 2));
    CHECK(keepsPower(0x4u, stick, 2));
    CHECK(!keepsPower(0x4u, stick, 1));

    // Boot: no sleep yet, the guardian acts as soon as the controller runs.
    Gate g;
    CHECK(!g.allow(false, false));
    CHECK(g.allow(false, true));
    CHECK(g.allow(false, true));

    // Going to sleep: quiet at once, while the controller still runs and after it has stopped.
    CHECK(!g.allow(true, true));
    for (unsigned i = 0; i < 5000; ++i) CHECK(!g.allow(true, false));

    // Wake: the flag clears before the controller runs. The time it is still stopped does not use up the hold.
    for (unsigned i = 0; i < 5000; ++i) CHECK(!g.allow(false, false));
    unsigned held = 0;
    while (!g.allow(false, true)) {
        ++held;
        CHECK(held <= kWakeHoldPasses);
    }
    CHECK(held == kWakeHoldPasses);
    CHECK(held * kGuardianPassMs == 1000u);
    CHECK(g.allow(false, true));

    // Sleep again during the hold: it starts over.
    CHECK(!g.allow(true, true));
    for (unsigned i = 0; i < kWakeHoldPasses / 2; ++i) CHECK(!g.allow(false, true));
    CHECK(!g.allow(true, false));
    for (unsigned i = 0; i < kWakeHoldPasses; ++i) CHECK(!g.allow(false, true));
    CHECK(g.allow(false, true));

    // A controller reset while awake adds no hold.
    CHECK(!g.allow(false, false));
    CHECK(g.allow(false, true));

    CHECK(runEdge(0x05u, 0x04u) == -1);
    CHECK(runEdge(0x04u, 0x05u) == 1);
    CHECK(runEdge(0x05u, 0x01u) == 0);
    CHECK(runEdge(0x00u, 0x02u) == 0);

    std::printf("PASS usb sleep: %u checks\n", checks);
}
