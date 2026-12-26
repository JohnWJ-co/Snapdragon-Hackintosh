// Host test: c++ -std=c++14 -fsanitize=address,undefined test_usb_sleep.cpp -o /tmp/test_usb_sleep
#include "X1EUsbSleep.hpp"

#include <cstdio>
#include <cstdlib>

static unsigned checks;
#define CHECK(v) do { ++checks; if (!(v)) { std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #v); std::exit(1); } } while (0)

using namespace X1EUsbSleep;

int main()
{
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
