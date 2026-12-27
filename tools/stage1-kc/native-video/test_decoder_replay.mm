// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS, no VPU or running daemon required. In this directory:
// clang++ -O1 -std=c++20 -fobjc-arc -framework Foundation -framework IOKit
//   -framework CoreMedia -framework CoreVideo -framework VideoToolbox
//   test_decoder_replay.mm -o /tmp/test-decoder && /tmp/test-decoder
#ifdef NDEBUG
#error This test requires assertions
#endif
#include <cassert>
#define main x1e_daemon_main
#include "daemon/x1e_vt_encoderd.mm"
#undef main
#include "X1EVpu33DecFixture.h"

namespace {
enum class Failure { Submit, Poll, Idle, Repeated, Late, Generic, Busy, Reopen, Invalidate };

struct Mock : x1e_vt_dec::IDecBridge {
    Failure failure;
    uint8_t uuid[16]{};
    x1e_vt_dec::DecoderSession session;
    X1EVtVpuDecOpenReq config{};
    uint32_t opens = 0, closes = 0, outputs = 0, cancels = 0, busy = 0;
    int32_t finish = 1;
    int replies[7]{};
    std::atomic<bool> ready{false}, done{false}, reopened{false};
    std::deque<uint64_t> submitted;
    std::vector<uint8_t> initial;
    explicit Mock(Failure f, uint32_t codec = cc("avc1")) : failure(f), session(7, 1, uuid, codec, *this) {}

    void send(WireBuilder w) {
        WireHeader h{};
        assert(parseHeader(w.buf.data(), w.buf.size(), h));
        session.handleMessage(h, w.buf.data(), w.buf.size());
    }

    bool sendToGuest(uint32_t cid, const uint8_t *data, uint32_t n) override {
        WireHeader h{};
        assert(cid == 7 && parseHeader(data, n, h));
        WireParam p{};
        if (h.type == cc("dfrm")) {
            assert(h.request > 0 && h.request <= 6 && ++replies[h.request] == 1);
        } else if (h.type == cc("dfin")) {
            assert(findParam(data, n, cc(",err"), p));
            finish = int32_t(be32(p.value));
            done = true;
        } else if (h.type == cc("Dbuf") || h.type == cc("Demt")) {
            assert(findParam(data, n, cc(",frm"), p));
            const uint64_t token = be64(p.value);
            if (h.type == cc("Demt")) {
                assert(findParam(data, n, cc(",err"), p));
                if (be32(p.value)) ++cancels;
                else assert(token == ++outputs);
            }
            WireBuilder ack(h.type, kFlagReply, uuid, h.request);
            ack.s32(cc(",err"), 0);
            ack.uuid(cc(",uui"), uuid);
            uint32_t sid = 8;
            session.onGuestReply(h, ack.buf.data(), ack.buf.size(), &sid, 1);
        }
        return true;
    }

    bool decOpen(const X1EVtVpuDecOpenReq &req, uint32_t &slot) override {
        assert(opens == closes && opens < 2);
        if (++opens == 1) config = req;
        else {
            assert(memcmp(&config, &req, sizeof(req)) == 0);
            if (failure == Failure::Reopen) return false;
            reopened = true;
        }
        slot = opens;
        return true;
    }
    void decClose(uint32_t slot) override {
        assert(slot == ++closes && slot == opens);
        submitted.clear();
        if (failure == Failure::Invalidate && slot == 1)
            send(WireBuilder(cc("dinv"), 0, uuid, 22));
    }
    int decSubmit(uint32_t slot, const uint8_t *au, uint32_t len, uint64_t token) override {
        assert(slot == opens && len > 5);
        if (!ready) return 0;
        if (token == 1) {
            assert(au[4] == 0x67);
            if (initial.empty()) initial.assign(au, au + len);
            else assert(initial == std::vector<uint8_t>(au, au + len));
        }
        if (failure == Failure::Busy && !busy++) return 0;
        if (slot == 1 && failure == Failure::Submit && token == 2) return kDecSystemError;
        submitted.push_back(token);
        return 1;
    }
    int decPoll(uint32_t slot, X1EVtVpuDecPollResp &ev, uint32_t) override {
        if (failure == Failure::Idle && slot == 1 && !ready) return kDecSystemError;
        if (!ready || submitted.empty()) return 0;
        if (failure == Failure::Late && outputs) return kDecSystemError;
        if (failure == Failure::Repeated) return kDecSystemError;
        if (failure == Failure::Generic) return -1;
        if (slot == 1 && failure != Failure::Late && failure != Failure::Busy) {
            if (submitted.size() < 3) return 0;
            return kDecSystemError;
        }
        ev.token = submitted.front();
        submitted.pop_front();
        ev.raw_idx = 1;
        return 1;
    }
    bool decEmit(uint32_t, uint32_t surface, uint32_t, uint32_t) override { return surface == 8; }
    bool decDrain(uint32_t, bool) override { assert(!"drain with pictures on the way"); return false; }
    template <class Before> void play(Before beforeStop) {
        // Convert the existing Annex-B fixture to a format description and sample.
        const uint8_t *au = kX1EDecAvcAu;
        // The 320x240 fixture has SPS[4..26), PPS[30..35) and IDR[38..end).
        assert(au[4] == 0x67 && au[30] == 0x68 && au[38] == 0x65);
        std::vector<uint8_t> avc{1, au[5], au[6], au[7], 255, 225, 0, 22};
        avc.insert(avc.end(), au + 4, au + 26);
        avc.insert(avc.end(), {1, 0, 5});
        avc.insert(avc.end(), au + 30, au + 35);
        AtomVec fmt;
        fmt.begin(cc("avc1"));
        fmt.buf.resize(86);
        put32(fmt.buf.data() + 32, (X1E_DEC_FIX_WIDTH << 16) | X1E_DEC_FIX_HEIGHT);
        fmt.atom(cc("avcC"), avc.data(), avc.size());
        fmt.end(0);
        WireBuilder start(cc("dsta"), 0, uuid, 10);
        start.addPara(cc(",fds"), cc("=fds"), fmt.buf.data(), fmt.buf.size());
        send(start);
        auto wait = [](const std::atomic<bool> &flag) {
            for (int i = 0; i < 2000 && !flag; i++)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            assert(flag);
        };
        if (failure == Failure::Idle) wait(reopened);
        std::vector<uint8_t> slice(4);
        slice.insert(slice.end(), au + 38, au + sizeof(kX1EDecAvcAu));
        put32(slice.data(), slice.size() - 4);
        AtomVec sample;
        sample.begin(cc("sbuf"));
        sample.atom(cc("sdat"), slice.data(), slice.size());
        sample.end(0);
        // Four immediate async replies, one waiting for credit, one synchronous.
        for (uint64_t token = 1; token <= 6; token++) {
            WireBuilder frame(cc("dfrm"), 0, uuid, token);
            frame.s64(cc(",frm"), token);
            frame.u32(cc(",dfl"), token == 6 ? 0 : 1);
            frame.sampleChunk(cc(",sbf"), sample.buf.data(), sample.buf.size());
            send(frame);
        }
        send(WireBuilder(cc("dfin"), 0, uuid, 11));
        ready = true;
        wait(done);
        beforeStop();
        session.stopSession();
    }
    void run() {
        play([] {});
        for (int i = 1; i <= 6; i++) assert(replies[i] == 1);
        bool ok = failure == Failure::Idle || failure == Failure::Poll ||
                  failure == Failure::Submit || failure == Failure::Busy;
        const bool retry = failure == Failure::Idle || failure == Failure::Submit ||
                           failure == Failure::Poll || failure == Failure::Reopen || failure == Failure::Repeated;
        assert(opens == (retry ? 2u : 1u));
        assert(closes == opens - (failure == Failure::Reopen));
        assert(outputs == (ok ? 6u : (failure == Failure::Late ? 1u : 0u)));
        if (ok) assert(!cancels && !finish);
        else assert(cancels && finish == x1e_vt_dec::kVtInvCancelled);
    }
};

// The app is killed with a picture on its way to it. Its acknowledgement never comes, and the thread that
// stops the session is the one that reads the answers of all apps.
struct AppKilled : Mock {
    AppKilled() : Mock(Failure::Busy) { ready = true; }
    std::atomic<bool> shown{false};
    std::chrono::steady_clock::time_point began{};
    bool sendToGuest(uint32_t cid, const uint8_t *data, uint32_t n) override {
        WireHeader h{};
        assert(parseHeader(data, n, h));
        if (h.type != cc("Demt")) return Mock::sendToGuest(cid, data, n);
        shown = true;
        return true;
    }
    bool decOpen(const X1EVtVpuDecOpenReq &, uint32_t &slot) override { slot = ++opens; return true; }
    void run() {
        done = true;
        began = std::chrono::steady_clock::now();
        play([&] {
            for (int i = 0; i < 2000 && !shown; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            assert(shown);
            began = std::chrono::steady_clock::now();
        });
        assert(std::chrono::steady_clock::now() - began < std::chrono::milliseconds(500));
        assert(closes == 1);
    }
};

// AVPlayer finishes a DoNotOutput sample before playback. A subsequent
// temporal unit produces two hidden references and one visible picture.
struct Av1Playback : Mock {
    Av1Playback() : Mock(Failure::Busy, cc("av01")) {}
    unsigned polls = 0, visible = 0, decoded = 0;
    std::atomic<unsigned> emptyPolls{0};
    int decSubmit(uint32_t, const uint8_t *, uint32_t, uint64_t token) override {
        if (!ready) return 0;
        submitted.push_back(token);
        polls = 0;
        return 1;
    }
    int decPoll(uint32_t, X1EVtVpuDecPollResp &ev, uint32_t) override {
        if (submitted.empty()) {
            ++emptyPolls;
            return 0;
        }
        if (++polls == 1) {
            // Mapping the buffers of a 4K stream takes longer than 100 ms.
            if (!decoded) std::this_thread::sleep_for(std::chrono::milliseconds(150));
            return 0;
        }
        ev.token = submitted.front();
        if (ev.token == 2 && polls <= 3) {
            ev.pic_type = X1E_VPU_DEC_PIC_NOSHOW;
            ev.raw_idx = UINT32_MAX;
            ev.flags = X1E_VPU_DEC_POLL_DROPPED;
        } else {
            ev.raw_idx = 1;
            submitted.pop_front();
        }
        return 1;
    }
    bool decDrain(uint32_t, bool) override {
        assert(decoded > 0); // No drain between priming and its completion.
        return true;
    }
    bool decEmit(uint32_t, uint32_t surface, uint32_t, uint32_t) override {
        assert(surface == (decoded++ ? 8u : 0u));
        if (surface) ++visible;
        return true;
    }
    void run() {
        AtomVec fmt;
        fmt.begin(cc("av01"));
        fmt.buf.resize(86);
        put32(fmt.buf.data() + 32, (1920u << 16) | 1080u);
        const uint8_t av1c[] = {0x81, 8, 0x0c, 0};
        fmt.atom(cc("av1C"), av1c, sizeof(av1c));
        fmt.end(0);
        WireBuilder start(cc("dsta"), 0, uuid, 10);
        start.addPara(cc(",fds"), cc("=fds"), fmt.buf.data(), fmt.buf.size());
        send(start);
        for (int token : {1, 2}) {
            ready = false;
            done = false;
            // Only OBU framing is parsed by the daemon.
            const uint8_t data[] = {0x32, 1, 0, 0x32, 1, 0, 0x1a, 1, 0};
            AtomVec sample;
            sample.begin(cc("sbuf"));
            sample.atom(cc("sdat"), data, token == 1 ? 3 : sizeof(data));
            sample.end(0);
            WireBuilder frame(cc("dfrm"), 0, uuid, token);
            frame.s64(cc(",frm"), token);
            frame.u32(cc(",dfl"), token == 1 ? 0xbu : 9u);
            frame.sampleChunk(cc(",sbf"), sample.buf.data(), sample.buf.size());
            send(frame);
            send(WireBuilder(cc("dfin"), 0, uuid, 10 + token));
            ready = true;
            for (int i = 0; i < 2000 && !done; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            assert(done && !finish && replies[token] == 1 && outputs == unsigned(token));
            // Allow the last nonblocking poll. With no pending pictures the
            // next frame (or stopSession) must wake the worker by itself.
            const unsigned before = emptyPolls.load();
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            assert(emptyPolls.load() - before <= 1);
        }
        session.stopSession();
        assert(visible == 1 && !cancels && closes == 1);
    }
};
// After a seek Safari sends the frames since the last key frame, marked DoNotOutput, and waits for the answer to each. The decoder
// must still get four of them at once. The error of a frame that was answered before it failed goes to the next answer.
struct SeekCatchUp : Mock {
    const uint64_t bad;
    explicit SeekCatchUp(uint64_t failing) : Mock(Failure::Busy, cc("av01")), bad(failing) {}
    static constexpr int kFrames = 6;
    std::atomic<int> answers[kFrames + 1]{};
    std::atomic<int> errors{0};
    unsigned hidden = 0, visible = 0;
    size_t deepest = 0;
    bool sendToGuest(uint32_t cid, const uint8_t *data, uint32_t n) override {
        WireHeader h{};
        assert(parseHeader(data, n, h));
        if (h.type == cc("Demt")) {
            WireParam token{}, err{}, inf{};
            assert(findParam(data, n, cc(",frm"), token) && findParam(data, n, cc(",err"), err) && findParam(data, n, cc(",inf"), inf));
            const uint64_t t = be64(token.value);
            errors += be32(err.value) != 0;
            assert(be32(inf.value) == (t == kFrames && !be32(err.value) ? 1u : 3u));
            WireBuilder ack(h.type, kFlagReply, uuid, h.request);
            ack.s32(cc(",err"), 0);
            session.onGuestReply(h, ack.buf.data(), ack.buf.size(), nullptr, 0);
            ++answers[t];
            return true;
        }
        return Mock::sendToGuest(cid, data, n);
    }
    int decSubmit(uint32_t, const uint8_t *, uint32_t, uint64_t token) override {
        submitted.push_back(token);
        deepest = std::max(deepest, submitted.size());
        return 1;
    }
    int decPoll(uint32_t, X1EVtVpuDecPollResp &ev, uint32_t) override {
        if (submitted.empty() || deepest < 4) return 0;
        ev.token = submitted.front();
        submitted.pop_front();
        ev.raw_idx = 1;
        if (ev.token == bad) {
            ev.status = -12909;
            ev.raw_idx = UINT32_MAX;
        }
        return 1;
    }
    bool decDrain(uint32_t, bool) override { return true; }
    bool decEmit(uint32_t, uint32_t surface, uint32_t, uint32_t) override { ++(surface ? visible : hidden); return true; }
    void run() {
        AtomVec fmt;
        fmt.begin(cc("av01"));
        fmt.buf.resize(86);
        put32(fmt.buf.data() + 32, (1920u << 16) | 1080u);
        const uint8_t av1c[] = {0x81, 8, 0x0c, 0};
        fmt.atom(cc("av1C"), av1c, sizeof(av1c));
        fmt.end(0);
        WireBuilder start(cc("dsta"), 0, uuid, 10);
        start.addPara(cc(",fds"), cc("=fds"), fmt.buf.data(), fmt.buf.size());
        send(start);
        for (int token = 1; token <= kFrames; ++token) {
            const uint8_t data[] = {0x32, 1, 0};
            AtomVec sample;
            sample.begin(cc("sbuf"));
            sample.atom(cc("sdat"), data, sizeof(data));
            sample.end(0);
            WireBuilder frame(cc("dfrm"), 0, uuid, token);
            frame.s64(cc(",frm"), token);
            frame.u32(cc(",dfl"), token == kFrames ? 9u : 0xbu);
            frame.sampleChunk(cc(",sbf"), sample.buf.data(), sample.buf.size());
            send(frame);
            for (int i = 0; i < 2000 && !answers[token]; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            assert(answers[token] == 1 && replies[token] == 1);
        }
        send(WireBuilder(cc("dfin"), 0, uuid, 20));
        for (int i = 0; i < 2000 && !done; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        assert(done && !finish);
        session.stopSession();
        for (int token = 1; token <= kFrames; ++token) assert(answers[token] == 1);
        assert(deepest >= 4 && deepest <= 5 && closes == 1 && errors == (bad ? 1 : 0));
        // A failure of the frame before the last leaves nothing to show in its place.
        assert(hidden + visible == (bad ? kFrames - 1u : unsigned(kFrames)) && visible == (bad == kFrames - 1u ? 0u : 1u));
    }
};
// Decoding in place. Frame 1 is written into the guest's surface, 2 is dropped and leaves its place to 3, the decoder cannot write the
// surface of 4 and copies.
struct DirectPlayback : Mock {
    DirectPlayback() : Mock(Failure::Busy, cc("av01")) {}
    unsigned arms = 0, refused = 0, copied = 0, inPlace = 0;
    bool told = false;
    std::deque<int> places;
    int decSubmit(uint32_t, const uint8_t *, uint32_t, uint64_t token) override {
        submitted.push_back(token);
        return 1;
    }
    int decArm(uint32_t surface, uint32_t) override {
        assert(told);
        if (surface && arms == 2) {
            ++refused;
            return -1;
        }
        assert(surface == (arms == 2 ? 0u : 8u));
        places.push_back(3 + arms);
        return 3 + arms++;
    }
    int decPoll(uint32_t, X1EVtVpuDecPollResp &ev, uint32_t) override {
        if (!told) {
            if (submitted.empty()) return 0;
            told = true;
            ev.flags = X1E_VPU_DEC_POLL_TARGETS;
            return 0;
        }
        if (submitted.empty()) return 0;
        assert(!places.empty());
        ev.token = submitted.front();
        submitted.pop_front();
        if (ev.token == 2) {
            ev.raw_idx = UINT32_MAX;
            ev.flags = X1E_VPU_DEC_POLL_DROPPED;
        } else {
            ev.raw_idx = places.front();
            places.pop_front();
        }
        return 1;
    }
    bool decDrain(uint32_t, bool) override { return true; }
    bool decEmit(uint32_t, uint32_t surface, uint32_t, uint32_t raw) override {
        assert(surface == (raw == 5 ? 8u : 0u));
        ++(surface ? copied : inPlace);
        return true;
    }
    void run() {
        AtomVec fmt;
        fmt.begin(cc("av01"));
        fmt.buf.resize(86);
        put32(fmt.buf.data() + 32, (1920u << 16) | 1080u);
        const uint8_t av1c[] = {0x81, 8, 0x0c, 0};
        fmt.atom(cc("av1C"), av1c, sizeof(av1c));
        fmt.end(0);
        WireBuilder start(cc("dsta"), 0, uuid, 10);
        start.addPara(cc(",fds"), cc("=fds"), fmt.buf.data(), fmt.buf.size());
        send(start);
        assert(config.decode_order & X1E_VPU_DEC_ORDER_DIRECT);
        for (int token = 1; token <= 4; ++token) {
            done = false;
            const uint8_t data[] = {0x32, 1, 0};
            AtomVec sample;
            sample.begin(cc("sbuf"));
            sample.atom(cc("sdat"), data, sizeof(data));
            sample.end(0);
            WireBuilder frame(cc("dfrm"), 0, uuid, token);
            frame.s64(cc(",frm"), token);
            frame.u32(cc(",dfl"), 9u);
            frame.sampleChunk(cc(",sbf"), sample.buf.data(), sample.buf.size());
            send(frame);
            send(WireBuilder(cc("dfin"), 0, uuid, 10 + token));
            for (int i = 0; i < 2000 && !done; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            assert(done && !finish && outputs == unsigned(token));
        }
        session.stopSession();
        assert(arms == 3 && refused == 1 && copied == 1 && inPlace == 2 && places.empty() && !cancels && closes == 1);
    }
};
}
int main() {
    @autoreleasepool {
        for (Failure f : {Failure::Submit, Failure::Poll, Failure::Idle, Failure::Repeated,
                          Failure::Late, Failure::Generic, Failure::Busy, Failure::Reopen, Failure::Invalidate}) {
            Mock(f).run();
        }
        const uint8_t av1c[] = {0x81, 12, 0x0c, 0};
        auto checkAv1 = [&](unsigned w, unsigned h, unsigned cw, unsigned ch) {
            x1e_vt_dec::DecStreamConfig cfg{};
            cfg.width = w;
            cfg.height = h;
            assert(x1e_vt_dec::parseAv1CConfig(av1c, sizeof(av1c), cfg));
            assert(cfg.width == w && cfg.height == h && cfg.hfiLevel == 12);
            assert(cfg.codedW == cw && cfg.codedH == ch);
        };
        // Main profile: 8 bits, or 10 with high_bitdepth. Not 12.
        for (uint8_t bits : {0x0c, 0x4c, 0x6c}) {
            const uint8_t config[] = {0x81, 12, bits, 0};
            x1e_vt_dec::DecStreamConfig cfg{};
            cfg.width = 3840;
            cfg.height = 2160;
            assert(x1e_vt_dec::parseAv1CConfig(config, sizeof(config), cfg) == (bits != 0x6c));
            if (bits != 0x6c) assert(cfg.bitDepth == (bits == 0x4c ? 10u : 8u) && cfg.pixelFormatFourcc() == (bits == 0x4c ? cc("x420") : cc("420v")));
        }
        checkAv1(3840, 2160, 3840, 2176);
        checkAv1(1920, 1088, 1920, 1104);
        checkAv1(1920, 1080, 1920, 1088);
        checkAv1(3840, 2176, 3856, 2176);
        checkAv1(4096, 2176, 4096, 2176);
        AppKilled().run();
        Av1Playback().run();
        for (uint64_t failing : {0, 2, 5}) SeekCatchUp(failing).run();
        DirectPlayback().run();
        puts("PASS replay, credits, completion, cancellation, killed app, AV1 priming, hidden references, seeking and decoding in place");
    }
}
