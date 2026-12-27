// SPDX-License-Identifier: MIT
// c++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined test_klog_ring.cpp -o /tmp/t && /tmp/t
#include "X1EKlogRing.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace x1eklog;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static std::string text(const std::vector<uint8_t> &disk)
{
    Header h;
    CHECK(decode(disk.data(), (uint32_t)disk.size(), &h));
    Span s[2];
    std::string r;
    for (unsigned i = 0, n = orderedSpans(h, s); i < n; i++)
        r.append((const char *)disk.data() + kHdrBytes + s[i].first, s[i].count);
    return r;
}

// Logs random lines, writes only the dirty blocks, and compares the disk with the full history after every write.
static void replay(uint32_t total, uint32_t block, unsigned seed)
{
    const uint32_t cap = total - kHdrBytes, overlap = block;
    std::vector<uint8_t> ram(total), disk(total, 0xAA);
    std::string all;
    uint32_t pos = 0, last = 0, seq = 0;
    bool full = true;
    srand(seed);
    for (int step = 0; step < 4000; step++) {
        const unsigned n = (unsigned)rand() % (step % 50 == 0 ? cap * 2 : 200);
        for (unsigned i = 0; i < n; i++) {
            const char c = (char)('!' + rand() % 90);
            ram[kHdrBytes + pos % cap] = (uint8_t)c;
            pos++;
            all.push_back(c);
        }
        encode(ram.data(), {++seq, pos, cap, kResumed, 7, 0x1122334455ull});
        Span s[2];
        unsigned k = full ? 1 : dirtyBlocks(last, pos, cap, overlap, block, s);
        if (full) s[0] = {0, total / block};
        full = false;
        for (unsigned i = 0; i < k; i++) {
            CHECK((uint64_t)(s[i].first + s[i].count) * block <= total);
            memcpy(&disk[(size_t)s[i].first * block], &ram[(size_t)s[i].first * block], (size_t)s[i].count * block);
        }
        memcpy(disk.data(), ram.data(), block);
        last = pos;
        CHECK(disk == ram);
        CHECK(text(disk) == (all.size() > cap ? all.substr(all.size() - cap) : all));
    }
}

int main()
{
    replay(64 * 1024, 512, 1);
    replay(64 * 1024, 4096, 2);
    replay(512 * 1024, 4096, 3);

    // A character stored late by another CPU, just below the last position, is picked up by the next write.
    Span s[2];
    CHECK(dirtyBlocks(100000, 100001, 512 * 1024 - 64, 4096, 512, s) == 1);
    CHECK(s[0].first * 512u <= 64 + 100000 - 4096 && (s[0].first + s[0].count) * 512u >= 64 + 100001);
    CHECK(s[0].count <= 10);
    CHECK(dirtyBlocks(0, 0, 1000, 512, 512, s) == 0);

    // Written by an older kernel: the state bytes are zero, and nothing is kept aside.
    std::vector<uint8_t> raw(8192, 0);
    Header h;
    CHECK(!decode(raw.data(), 8192, &h));
    encode(raw.data(), {5, 10, 8192 - 64, kRunning, 0, 0});
    CHECK(decode(raw.data(), 8192, &h) && !worthKeeping(h) && h.pos == 10 && h.wallSecs == 0);
    encode(raw.data(), {5, 10, 8192 - 64, kSleeping, 3, 0x1122334455ull});
    CHECK(decode(raw.data(), 8192, &h) && worthKeeping(h) && h.sleeps == 3 && h.wallSecs == 0x1122334455ull);
    encode(raw.data(), {5, 10, 8192 - 64, kEntering, 3, 1});
    CHECK(decode(raw.data(), 8192, &h) && worthKeeping(h));
    // A torn or foreign header must not make the reader run past the buffer.
    put32(raw.data() + 16, 8192);
    CHECK(!decode(raw.data(), 8192, &h));
    put32(raw.data() + 16, 0);
    CHECK(!decode(raw.data(), 8192, &h));
    puts("PASS klog ring");
}
