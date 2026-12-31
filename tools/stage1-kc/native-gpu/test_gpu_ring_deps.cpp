// SPDX-License-Identifier: BSD-2-Clause-Patent
// clang++ -std=c++17 -O2 test_gpu_ring_deps.cpp -o test_gpu_ring_deps
#include "NativeAdrenoABI.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#ifdef NDEBUG
#error Run the ring tests with assertions enabled.
#endif

static int allocations;
static bool failAlloc;

static void *IOMallocZero(size_t size)
{
    if (failAlloc) return nullptr;
    void *p = calloc(1, size);
    assert(p);
    ++allocations;
    return p;
}

static void IOFree(void *p, size_t)
{
    assert(p && allocations > 0);
    --allocations;
    free(p);
}

#include "X1ERingDeps.h"

namespace {
using namespace x1e_raw;
using Pages = std::vector<uint64_t>;

Map *makeMap(const Pages &pages, State::Spare *reserve = nullptr)
{
    return Map::build(pages.size() * 4096ULL,
        [&](uint64_t offset, uint64_t &pa, uint64_t &bytes) {
            size_t i = offset >> 12, end = i + 1;
            while (end < pages.size() && pages[end] == pages[end - 1] + 1) ++end;
            pa = pages[i] << 12;
            bytes = (end - i) << 12;
            return true;
        }, reserve);
}

void testOverlaps()
{
    // Compare clipped physical views to a page-by-page oracle. Logical pages
    // are not required to be unique or sorted by their physical address.
    std::mt19937 rng(31);
    auto pages = [&]() {
        Pages p;
        for (int i = 0; i < 32; ++i)
            p.push_back(i && rng() % 3 ? p.back() + 1 : 1 + rng() % 128);
        return p;
    };
    for (unsigned i = 0; i < 20000; ++i) {
        Pages a = pages(), b = pages();
        Map *x = makeMap(a), *y = makeMap(b);
        assert(x && y);
        auto pick = [&](Map *m) {
            uint32_t first = rng() % 32;
            uint32_t end = first + 1 + rng() % (32 - first);
            return View{m, first, end};
        };
        View v = pick(x), w = pick(i % 2 ? x : y);
        bool expected = false, unknown = false;
        for (uint32_t j = v.first; j < v.end; ++j)
            for (uint32_t k = w.first; k < w.end; ++k)
                expected |= a[j] == (w.map == x ? a : b)[k];
        uint32_t budget = 10000;
        assert(overlap(v, w, budget, &unknown) == expected && !unknown);
        Reap reap;
        reap.release(x);
        reap.release(y);
    }
}

void testRetirement()
{
    State::Spare reserve[16]{};
    failAlloc = true;
    for (unsigned r = 0; r < 2; ++r) {
        // Both views alias page 5 even though their logical indices differ.
        auto *m = makeMap({5, 6, 70, 5}, reserve);
        assert(m && m->fallback() && !m->injective);
        Ledger<2> ledger;
        Access write{{m, 0, 1}, 0, true};
        Access read{{m, 3, 4}, 1, false};
        Batch writer{&write, 1, nullptr}, reader{&read, 1, nullptr};
        ledger.record(r, writer, 0xffffffffULL);
        ledger.record(r, writer, 0x100000000ULL);
        assert(!ledger.room(r, writer) && ledger.room(r, reader));
        // A full table drops the new entry only: no overwrite, no extra reference.
        const uint32_t refs = m->refs;
        assert(!ledger.record(r, writer, 0x100000001ULL) && m->refs == refs);
        uint64_t target = 0;
        assert(ledger.dependency(r, reader, target) && !target);
        assert(ledger.dependency(r ^ 1, reader, target) && target == 0x100000000ULL);
        Reap reap;
        ledger.retire(r, 0xffffffffu, reap);
        assert(ledger.room(r, writer));
        assert(ledger.dependency(r ^ 1, reader, target) && target == 0x100000000ULL);
        reap.release(m);
        ledger.retire(r, 0, reap);
        assert(m->refs == 0);
    }
    assert(reserve[0].held == 0);
    failAlloc = false;
}

void testConservativeWait()
{
    // Same page mask, disjoint interleaved runs. Distinct successive views
    // exhaust the real production comparison limit without a synthetic knob.
    constexpr uint32_t n = 16384;
    Pages a, b;
    for (uint32_t i = 0; i < n; ++i) {
        a.push_back(128 * i + 1);
        b.push_back(128 * i + 65);
    }
    Map *x = makeMap(a), *y = makeMap(b);
    assert(x && y);
    Ledger<2> ledger;
    Access write{{x, 0, n}, 0, true};
    Access reads[64]{};
    for (uint32_t i = 0; i < 64; ++i)
        reads[i] = {{y, 0, n - i}, i, false};
    Batch reader{reads, 64, nullptr};
    ledger.record(0, {&write, 1, nullptr}, 27);
    bool conservative = false;
    uint64_t target = 0;
    assert(ledger.dependency(1, reader, target, &conservative));
    assert(conservative && target == 27);
    assert(!ledger.dependency(1, reader, target));
    ledger.drain();
    assert(ledger.dependency(1, reader, target, &conservative));
    assert(!conservative && !target);
    Reap reap;
    reap.release(x);
    reap.release(y);
}
} // namespace

int main()
{
    assert(!makeMap({}) && !makeMap({0}));
    testOverlaps();
    testRetirement();
    testConservativeWait();
    assert(allocations == 0);
    puts("PASS 20000 physical views, spare reuse, FIFO wrap and bounded comparison fallback");
}
