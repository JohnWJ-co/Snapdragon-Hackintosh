// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS, no VPU or running daemon required. In this directory:
// clang++ -O1 -std=c++20 -fobjc-arc -framework Foundation -framework IOKit
//   -framework CoreMedia -framework CoreVideo -framework VideoToolbox
//   test_hidden_pictures.mm -o /tmp/test-hidden && /tmp/test-hidden
//
// An AV1 temporal unit or a VP9 superframe can hold hidden reference pictures and the one to show. The VPU reports each of
// them with the token of the unit. The unit must come back once, with its image.
#ifdef NDEBUG
#error This test requires assertions
#endif
#include <cassert>
#define main x1e_daemon_main
#include "daemon/x1e_vt_encoderd.mm"
#undef main

struct HiddenTest : x1e_vt_dec::IDecBridge {
    using Clock = std::chrono::steady_clock;
    const bool av1;
    const unsigned hidden;  // hidden pictures reported before the shown one
    const bool shown;       // the shown picture arrives
    uint8_t uuid[16]{};
    x1e_vt_dec::DecoderSession session;
    std::atomic<bool> done{false};
    std::atomic<uint64_t> queued{0};
    unsigned reported = 0, returned = 0, images = 0, emits = 0;
    Clock::time_point submitted{};
    std::chrono::milliseconds took{0};

    HiddenTest(bool a, unsigned h, bool s) : av1(a), hidden(h), shown(s), session(7, 1, uuid, cc(a ? "av01" : "vp09"), *this) {}

    void send(WireBuilder w) {
        WireHeader h{};
        assert(parseHeader(w.buf.data(), uint32_t(w.buf.size()), h));
        session.handleMessage(h, w.buf.data(), uint32_t(w.buf.size()));
    }
    bool sendToGuest(uint32_t, const uint8_t *data, uint32_t n) override {
        WireHeader h{};
        assert(parseHeader(data, n, h));
        if (h.type != cc("Dbuf") && h.type != cc("Demt")) return true;
        WireParam p{};
        if (h.type == cc("Demt")) {
            assert(findParam(data, n, cc(",err"), p) && !be32(p.value));
            assert(findParam(data, n, cc(",inf"), p));
            ++returned;
            images += !(be32(p.value) & 2u);
            took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - submitted);
            done = true;
        }
        WireBuilder ack(h.type, kFlagReply, uuid, h.request);
        ack.s32(cc(",err"), 0);
        ack.uuid(cc(",uui"), uuid);
        const uint32_t sid = 8;
        session.onGuestReply(h, ack.buf.data(), uint32_t(ack.buf.size()), &sid, 1);
        return true;
    }
    bool decOpen(const X1EVtVpuDecOpenReq &, uint32_t &slot) override { slot = 1; return true; }
    void decClose(uint32_t) override {}
    int decSubmit(uint32_t, const uint8_t *, uint32_t, uint64_t token) override {
        submitted = Clock::now();
        queued = token;
        return 1;
    }
    int decPoll(uint32_t, X1EVtVpuDecPollResp &ev, uint32_t) override {
        if (!queued || reported >= hidden + (shown ? 1u : 0u)) return 0;
        ev.token = queued;
        if (reported++ < hidden) {
            ev.raw_idx = 0xFFFFFFFFu;
            ev.flags = X1E_VPU_DEC_POLL_DROPPED;
            ev.pic_type = X1E_VPU_DEC_PIC_NOSHOW;
        } else {
            ev.raw_idx = 1;
        }
        return 1;
    }
    bool decEmit(uint32_t, uint32_t sid, uint32_t, uint32_t) override { emits += sid == 8; return true; }
    bool decDrain(uint32_t, bool) override { return true; }

    void run(bool wantImage, int minMs, int maxMs) {
        AtomVec fmt;
        fmt.begin(cc(av1 ? "av01" : "vp09"));
        fmt.buf.resize(86);
        put32(fmt.buf.data() + 32, (1280u << 16) | 720u);
        const uint8_t av1C[4] = {0x81, 0x05, 0x0C, 0};
        const uint8_t vpcC[12] = {1, 0, 0, 0, 0, 31, 0x82, 1, 1, 1, 0, 0};
        if (av1) fmt.atom(cc("av1C"), av1C, sizeof av1C);
        else fmt.atom(cc("vpcC"), vpcC, sizeof vpcC);
        fmt.end(0);
        WireBuilder start(cc("dsta"), 0, uuid, 10);
        start.addPara(cc(",fds"), cc("=fds"), fmt.buf.data(), fmt.buf.size());
        send(start);
        // A temporal delimiter and one frame OBU for each picture, or VP9 frames with the index of a superframe behind them. Only
        // the headers are looked at.
        const unsigned count = hidden + (shown || av1 ? 1u : 0u);
        std::vector<uint8_t> unit;
        if (av1) unit = {0x12, 0};
        for (unsigned i = 0; i < count; ++i) {
            const uint8_t obu[] = {0x32, 1, 0x20}, vp9[] = {0x84, 0, 0, 0};
            if (av1) unit.insert(unit.end(), obu, obu + sizeof obu);
            else unit.insert(unit.end(), vp9, vp9 + sizeof vp9);
        }
        if (!av1 && count > 1) {
            const uint8_t marker = uint8_t(0xC0u | (count - 1u));
            unit.push_back(marker);
            unit.insert(unit.end(), count, 4u);
            unit.push_back(marker);
        }
        AtomVec sample;
        sample.begin(cc("sbuf"));
        sample.atom(cc("sdat"), unit.data(), unit.size());
        sample.end(0);
        WireBuilder frame(cc("dfrm"), 0, uuid, 1);
        frame.s64(cc(",frm"), 1);
        frame.u32(cc(",dfl"), 1);
        frame.sampleChunk(cc(",sbf"), sample.buf.data(), sample.buf.size());
        send(frame);
        for (int i = 0; i < 2000 && !done; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        session.stopSession();
        printf("%s, %u hidden, shown %d: returned %u, images %u, %lld ms\n", av1 ? "AV1" : "VP9", hidden, shown, returned,
               images, (long long)took.count());
        assert(returned == 1 && images == (wantImage ? 1u : 0u) && emits == images);
        assert(took.count() >= minMs && took.count() <= maxMs);
    }
};

int main() {
    @autoreleasepool {
        HiddenTest(true, 0, true).run(true, 0, 200);
        HiddenTest(true, 1, true).run(true, 0, 200);
        HiddenTest(true, 3, true).run(true, 0, 200);
        HiddenTest(true, 1, false).run(false, 450, 1000);  // damaged: given up after half a second
        HiddenTest(false, 0, true).run(true, 0, 200);
        HiddenTest(false, 1, true).run(true, 0, 200);      // a superframe
        HiddenTest(false, 2, true).run(true, 0, 200);
        HiddenTest(false, 1, false).run(false, 0, 200);    // a hidden VP9 frame on its own has nothing to wait for
        HiddenTest(false, 2, false).run(false, 0, 200);    // nor has a superframe of hidden ones
        puts("PASS hidden pictures of AV1 temporal units and VP9 superframes");
    }
}
