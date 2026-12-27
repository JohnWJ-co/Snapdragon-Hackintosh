// clang++ -std=c++17 test_dec_slots.cpp -o /tmp/dec-slots && /tmp/dec-slots
#include "X1EDecSlots.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>
using namespace x1e_vpu33;

static constexpr uint32_t MiB = 1u << 20;
using Pieces = std::vector<DecPiece>;
struct Session { DecRoom room; Pieces pieces; std::vector<DecSpan> taken; };

static std::vector<DecSpan> spans(const std::vector<Session> &live, size_t but = ~size_t(0)) {
    std::vector<DecSpan> u;
    for (size_t i = 0; i < live.size(); ++i) for (uint32_t k = 0; i != but && k < live[i].room.count; ++k) u.push_back(live[i].room.span[k]);
    return u;
}
static uint64_t total(const Pieces &p) { uint64_t n = 0; for (auto &x : p) n += uint64_t(x.bytes) * x.count; return n; }

// 留好的地方要真能按顺序取完，取到的都在窗口里，和谁都不重叠。
static void takeAll(std::vector<Session> &live, size_t i, const Pieces &p) {
    for (auto &x : p) for (uint32_t k = 0; x.bytes && k < x.count; ++k) {
        const uint32_t at = live[i].room.take(x.bytes);
        assert(at);
        const DecSpan t{at, at + x.bytes, 0};
        assert((at >= kDecWinBase[0] && uint64_t(at) + x.bytes <= kDecWinEnd[0]) || (at >= kDecWinBase[1] && uint64_t(at) + x.bytes <= kDecWinEnd[1]));
        for (auto &s : live) for (auto &o : s.taken) assert(o.end <= t.base || t.end <= o.base);
        live[i].taken.push_back(t);
    }
}
static bool open(std::vector<Session> &live, const Pieces &p) {
    const auto u = spans(live);
    Session s;
    if (!decReserve(s.room, u.data(), uint32_t(u.size()), p.data(), uint32_t(p.size()), true)) { assert(!s.room.count); return false; }
    s.pieces = p; live.push_back(s); takeAll(live, live.size() - 1, p);
    return true;
}

int main() {
    // 真实大小：输入、第一批工作区、第二批工作区、参考帧、输出位置（MiB）
    const Pieces h8 {{7 * MiB, 2}, {49 * MiB, 1}, {38 * MiB, 1}, {58 * MiB, 1}, {60 * MiB, 1}, {12 * MiB, 8}, {12 * MiB, 12}};     // HEVC 4K 8 位，约 459
    const Pieces h10{{7 * MiB, 2}, {49 * MiB, 1}, {38 * MiB, 1}, {58 * MiB, 1}, {60 * MiB, 1}, {16 * MiB, 8}, {24 * MiB, 12}};     // 10 位，约 635
    const Pieces a8 {{7 * MiB, 2}, {60 * MiB, 1}, {40 * MiB, 1}, {60 * MiB, 1}, {40 * MiB, 1}, {12 * MiB, 11}, {12 * MiB, 12}};    // AV1 4K 8 位，约 490
    const Pieces hd {{7 * MiB, 2}, {25 * MiB, 1}, {33 * MiB, 1}, {3 * MiB, 8}, {3 * MiB, 12}};                                     // 1080p，约 132

    // 一整块连续地址时，10 位的先开，第三路就没地方；现在哪种先后都行。
    std::vector<Pieces> three{h8, h10, a8};
    std::vector<int> order{0, 1, 2};
    do { std::vector<Session> live; for (int i : order) assert(open(live, three[i])); } while (std::next_permutation(order.begin(), order.end()));
    { std::vector<Session> live; for (int i = 0; i < 4; ++i) assert(open(live, h8)); assert(!open(live, h8)); assert(open(live, Pieces{{3 * MiB, 4}})); }
    { std::vector<Session> live; assert(open(live, h10) && open(live, h10) && open(live, h8)); }
    { std::vector<Session> live; for (unsigned i = 0; i < kMaxDecSessions; ++i) assert(open(live, hd)); }
    { std::vector<Session> live; assert(open(live, h8)); assert(live[0].room.count == 1); }    // 空着时仍是一整块
    { DecRoom r; const DecPiece none{0, 3}; assert(decReserve(r, nullptr, 0, &none, 1, true) && !r.count && !r.take(1)); }

    // 随机开关，中途再要更多：不重叠、不出窗口；不许增长时不增长；放不下时原样不动，而且确实没有那么大的空隙。
    std::mt19937 rng(168);
    std::vector<Session> live;
    unsigned opened = 0, refused = 0, grown = 0, split = 0;
    for (int n = 0; n < 60000; ++n) {
        const unsigned what = rng() % 5;
        if (live.size() == kMaxDecSessions || (!live.empty() && what < 2)) { live.erase(live.begin() + rng() % live.size()); continue; }
        Pieces p;
        for (unsigned i = 0, m = 1 + rng() % 6; i < m; ++i) p.push_back({(rng() % 60u) * MiB + (rng() % 256u) * 4096u, 1u + rng() % 12u});
        if (what == 2 && !live.empty()) {
            const size_t i = rng() % live.size();
            const auto u = spans(live, i);
            const DecRoom was = live[i].room;
            const bool ok = decReserve(live[i].room, u.data(), uint32_t(u.size()), p.data(), uint32_t(p.size()), true);
            if (!ok) { for (uint32_t k = 0; k < kDecSpans; ++k) assert(live[i].room.span[k].end == was.span[k].end && live[i].room.span[k].cur == was.span[k].cur); continue; }
            DecRoom again = live[i].room;
            assert(decReserve(again, u.data(), uint32_t(u.size()), p.data(), uint32_t(p.size()), false));
            takeAll(live, i, p); ++grown;
            continue;
        }
        const uint64_t before = total(p);
        if (open(live, p)) { ++opened; split += live.back().room.count > 1; continue; }
        ++refused;
        const auto u = spans(live);
        uint32_t big = 0; for (auto &x : p) big = std::max(big, x.bytes);
        uint64_t used = 0; for (auto &s : u) used += s.end - s.base;
        // 拒绝时剩下的总量不会比要的多出太多：每段空隙最多浪费一个最大的缓冲
        assert(before + uint64_t(big) * (u.size() + kDecWindows + kDecSpans) > 1856ull * MiB - used || u.size() + kDecWindows > kDecSpans);
    }
    printf("decoder placement: %u sessions (%u in more than one stretch), %u grown, no overlap, %u refused for want of room\n", opened, split, grown, refused);
}
