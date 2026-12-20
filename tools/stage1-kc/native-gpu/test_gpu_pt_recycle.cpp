// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++14 -O2 test_gpu_pt_recycle.cpp -o test_gpu_pt_recycle
#include "X1EGpuPtRecycle.h"
#include "X1EGpuTlbBatch.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>

#ifdef NDEBUG
#error Run the PT tests with assertions enabled.
#endif

using namespace x1e_gpu_pt;
constexpr uint64_t P = kPageSize, B = kBlockSize, G = 1ULL << 30;

template <uint32_t N>
struct Pages {
    uint64_t mem[N][512]{};
    uint32_t used = 1, fences = 0;
    uint64_t l2Blocks = 0;
    int allocPage() { return used < N ? static_cast<int>(used++) : -1; }
    uint64_t *pageVa(int idx) {
        assert(idx >= 0 && static_cast<uint32_t>(idx) < used);
        return mem[idx];
    }
    uint64_t pagePhysAt(int idx) const { return (0x123400ULL + 3ULL * idx) * P; }
    int findPageByPhys(uint64_t pa) const {
        for (uint32_t k = 0; k < used; ++k)
            if (pagePhysAt(k) == pa) return static_cast<int>(k);
        return -1;
    }
    void dsbSy() { ++fences; }
    uint64_t *child(uint64_t e) {
        assert((e & 3) == 3);
        return pageVa(findPageByPhys(e & kAddrMask48));
    }
    uint64_t &slot(uint64_t va) { return child(mem[0][va >> 30])[(va >> 21) & 511]; }
    uint64_t lookup(uint64_t va) {
        if (!mem[0][va >> 30]) return 0;
        const uint64_t e = slot(va);
        if (!e) return 0;
        if ((e & 3) == 1) return (e & kAddrMask48) + (va & kBlockMask);
        return child(e)[(va >> 12) & 511] & kAddrMask48;
    }
};

template <uint32_t N> struct Arena : ClientArena<Pages<N>,N> {
    uint16_t tmpIdle[N]{};
    uint32_t tmpOwner[N]{};
    Arena() { this->idle=tmpIdle;this->owner=tmpOwner; }
};
struct Segs {
    uint64_t base, run;
    bool nextSegment(uint64_t off, uint64_t *pa, uint64_t *len) {
        *pa = base + off;
        *len = run;
        return run != 0;
    }
};

static unsigned syncs;
static bool complete() { ++syncs; return true; }

template <class A>
static bool put(A &a, uint64_t va, uint64_t pa, uint64_t bytes = P, uint64_t run = B) {
    Segs s{pa, run};
    if (!a.prepare(s, va, bytes, true, complete)) return false;
    return mapRange(a, s, va, bytes, true, 3, true, false, true);
}

static void timeout_and_alias() {
    Arena<4> a;
    assert(put(a, 0, G));
    assert(put(a, B, 2 * G));
    a.unmapRange(0, P);
    x1e_gpu::TlbBatchQueue<int> queue;
    int md = 9;
    assert(queue.push(0, P, &md, false));
    const auto old = a.slot(0);
    const auto prev = a.fences;
    Segs s{3 * G, P};
    bool called = false;
    assert(!a.prepare(s, 2 * B, P, true, [&]() {
        called = true;
        assert(a.fences == prev + 1 && a.slot(0) == 0 && a.count == 0);
        assert(a.allocPage() < 0 && a.lookup(B) == 2 * G);
        assert(queue.count == 1 && queue.entries[0].md == &md);
        return false;
    }));
    assert(called && a.slot(0) == old && a.count == 0 && a.fences == prev + 2);
    assert(queue.count == 1 && queue.overlaps(0, P));
    a.slot(3 * B) = old;
    assert(!put(a, 2 * B, 3 * G));
    a.slot(3 * B) = 0;
    assert(!put(a, 2 * B, 3 * G, 2 * B, P)); // needs two L3s, one available
    assert(a.slot(0) == old && !a.lookup(2 * B) && syncs == 0);
    assert(put(a, 2 * B, 3 * G));
    assert(a.slot(2 * B) == old && !a.slot(0) && a.lookup(B) == 2 * G);
    assert(queue.count == 1 && syncs == 1);
    assert(!put(a, 3 * B, 4 * G) && a.lookup(2 * B) == 3 * G);
    assert(put(a, 3 * B, 4 * G, B)); // a block still fits with zero idle pages
    assert(a.l2Blocks == 1 && syncs == 1);
    a.unmapRange(B, P);
    assert(put(a, 4 * B, 5 * G, P));
    assert(a.l2Blocks == 1 && a.lookup(4 * B - P) == 4 * G + B - P);
}

static void boundaries() {
    Arena<6> a;
    for (unsigned j = 0; j < 4; ++j) {
        assert(put(a, j * B, G + j * P));
        a.unmapRange(j * B, P);
    }
    const auto old = a.slot(3 * B);
    assert(put(a, 3 * B, G, 2 * B, P)); // preserve target L3, fragment both slots
    assert(a.slot(3 * B) == old && a.inUse() == 4);
    assert(a.lookup(5 * B - P) == G + 2 * B - P);
    assert(put(a, G, 4 * G, B));
    assert(a.l2Blocks == 1);
    a.unmapRange(G + P, P);
    assert(!a.lookup(G + P) && a.lookup(G) == 4 * G && a.lookup(G + 2 * P) == 4 * G + 2 * P);
    assert(a.l2Blocks == 0 && a.inUse() == 6);
    a.unmapRange(3 * B, 2 * B);
    assert(put(a, G - P, 7 * G - P, 2 * P));
    assert(a.lookup(G - P) == 7 * G - P && a.lookup(G) == 7 * G);
    assert(!put(a, 1ULL << 39, G) && !put(a, G + 1, G));
    Segs invalid{3 * G, 0};
    assert(!a.prepare(invalid, 2 * G, P, true, complete));
}

static void stress() {
    std::unique_ptr<Arena<8192>> a(new Arena<8192>);
    const uint64_t first = 8 * G;
    assert(put(*a, 0, 4 * G, B));
    assert(put(*a, B + 511 * P, 9 * G)); // last leaf must survive every sweep
    const auto before = syncs;
    for (uint32_t k = 0; k < 50000; ++k) {
        const uint64_t va = first + k * B;
        assert(put(*a, va, 10 * G + k * P));
        assert(a->lookup(va) == 10 * G + k * P);
        a->unmapRange(va, P);
        assert(!a->lookup(va));
        assert(a->inUse() <= 8192 && a->lookup(B + 511 * P) == 9 * G);
        assert(a->l2Blocks == 1 && a->lookup(B - P) == 4 * G + B - P);
    }
    assert(syncs > before && a->used == 8192);
    std::printf("50000 sparse maps, peak=%u in_use=%u global_syncs=%u\n",
                a->used, a->inUse(), syncs - before);
}

int main() {
    timeout_and_alias();
    boundaries();
    stress();
    std::puts("client PT recycle PASS");
}
