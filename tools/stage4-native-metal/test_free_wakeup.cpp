// Host test: c++ -std=c++17 -Wall -Werror test_free_wakeup.cpp -o /tmp/t && /tmp/t
#include "X1EFreeWakeup.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>

#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)
static bool near(double a, double b) { return std::fabs(a - b) < 1e-9; }

// Updates of `work` seconds, started the way SkyLight uses the answer.
static double rate(double refresh, double work)
{
    double start = 100.0;
    int updates = 0;
    for (; start < 102.0; ++updates) {
        const double done = start + work;
        const double grid = (std::floor(done / refresh) + 1.0) * refresh;
        const double answer = x1e_wake::next(grid, done, start, refresh) + x1e_wake::updaterDelay;
        start = start < answer - 1.25 * refresh ? done : std::fmax(answer, done);
    }
    return updates / (start - 100.0);
}

int main()
{
    using namespace x1e_wake;
    const double f = 1.0 / 120.0;
    CHECK(near(next(0.0, 5.0, 4.999, f), 0.0));              // no grid
    CHECK(near(next(5.01, 5.0, 0.0, f), 5.01));              // nothing drawn yet
    CHECK(near(next(5.01, 5.0, 4.999, 0.0), 5.01));          // unknown rate
    CHECK(near(next(5.01, 5.0, 3.9, f), 5.01));              // idle
    CHECK(near(next(5.01, 5.0, 5.001, f), 5.01));            // start after now
    CHECK(near(next(5.01, 5.0, 4.998, f), 4.998 + f - updaterDelay));
    CHECK(near(next(5.003, 5.0, 4.998, f), 5.003));          // the grid is earlier
    CHECK(near(next(5.01, 5.0, 4.991, f), 4.991 + 1.25 * f + 0.001));
    CHECK(near(next(5.01, 5.0, 4.98, f), 5.0));
    CHECK(4.991 < next(5.01, 5.0, 4.991, f) + updaterDelay - 1.25 * f);   // SkyLight updates at once
    CHECK(near(startOf(5.0, 4.999), 4.999) && near(startOf(5.0, 4.99), 5.0) && near(startOf(5.0, 0.0), 5.0));
    CHECK(near(refreshOf(200000, 24e6), f) && near(refreshOf(8333333, 24e6), 0.008333333));   // ticks, nanoseconds
    CHECK(near(refreshOf(266667, 24e6), 266667 / 24e6) && refreshOf(0, 24e6) == 0.0 && refreshOf(~0ull, 24e6) == 0.0);
    CHECK(refreshOf(1, 24e6) == 0.0 && near(refreshOf(8333333, 1e9), 0.008333333) && refreshOf(200000, 0.0) == 0.0);
    CHECK(validHz(119.73) && validHz(90) && !validHz(0) && !validHz(1000) && !validHz(NAN));

    CHECK(rate(f, 0.009) > 110.0);                           // a late update is followed at once
    CHECK(rate(f, 0.004) < 121.5 && rate(1.0 / 90.0, 0.004) < 91.5);   // each display keeps its own rate

    Table<2> t;
    int a, b, c;
    Display *x = t.find(&a), *y = t.find(&b);
    CHECK(x && y && x != y && t.find(&a) == x && !t.find(&c) && !t.find(nullptr));
    std::puts("free wakeup: ok");
}
