// SPDX-License-Identifier: MIT
// C++17 host regression, no Metal device required.
#include "../X1EThreadgroup.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <thread>

#ifndef X1E_TG_LINK_TEST
x1e_tg::Request *&x1e_tg::current() {
    static thread_local Request *slot = nullptr;
    return slot;
}
#else
extern bool check_air_side(const x1e_tg::Layout &layout);
#endif

int main() {
    using namespace x1e_tg;
    const uint32_t ids[] = {7, 2, 30};
    uint64_t lengths[slots]{};
    lengths[0] = UINT64_MAX; // stale, unreflected
    Layout a{}, b{};
    uint32_t sum = 0, total = 0, offsets[slots]{};
    lengths[7] = 4096;
    lengths[2] = 16;
    lengths[30] = 8192;
    assert(plan(ids, 1, lengths, 0, a, sum) == Plan::Original);
    assert(plan(ids, 3, lengths, 8192, a, sum) == Plan::Original);
    lengths[7] = 6144;
    assert(plan(ids, 3, lengths, 8192, a, sum) == Plan::Exact && sum == 14352);
    assert(pack(a, 32, ids, 3, offsets, total) && total == sum + 32);
    assert(offsets[0] == 32 && offsets[1] == 6176 && offsets[2] == 6192);
    lengths[7] = 5120;
    lengths[2] = 1040;
    assert(plan(ids, 3, lengths, 8192, b, sum) == Plan::Exact && sum == 14352);
    assert(std::memcmp(&a, &b, sizeof(a)) != 0);
    assert(pack(b, 32, ids, 3, offsets, total) && offsets[1] == 5152);
    const uint32_t duplicate[] = {7, 7};
    const uint32_t missing[] = {7, 31};
    assert(!pack(a, 32, duplicate, 2, offsets, total));
    assert(!pack(a, 32, missing, 2, offsets, total));
    assert(!pack(a, 32, ids, 2, offsets, total));
    assert(!pack(a, 32768, ids, 3, offsets, total));
    assert(plan(duplicate, 2, lengths, 0, b, sum) == Plan::Invalid);
    assert(plan(missing, 2, lengths, 0, b, sum) == Plan::Invalid);
    lengths[7] = 16;
    lengths[2] = 32752;
    assert(plan(ids, 2, lengths, 4096, b, sum) == Plan::Exact);
    assert(pack(b, 0, ids, 2, offsets, total) && total == 32768);
    assert(!pack(b, 16, ids, 2, offsets, total));
    for (uint64_t bad : {uint64_t(32768), uint64_t(17), uint64_t(UINT64_MAX)}) {
        lengths[2] = bad;
        assert(plan(ids, 2, lengths, 4096, b, sum) == Plan::Invalid);
    }

    assert(!current());
    Request first{a, false}, nested{};
    {
        Scope outer(first);
        assert(current() == &first);
        { Scope inner(nested); assert(current() == &nested); }
        assert(current() == &first);
        std::thread other([] { assert(!current()); });
        other.join();
#ifdef X1E_TG_LINK_TEST
        assert(check_air_side(a));
#endif
    }
    assert(!current());
    std::puts("PASS dynamic threadgroup selection, exact offsets, limits and request isolation");
}
