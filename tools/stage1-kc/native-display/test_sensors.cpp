// SPDX-License-Identifier: MIT
// Host test for the light sensor client in X1ESensors.h: lookup, subscription, and pausing it while the display is off.
// clang++ -std=c++17 -fsanitize=address,undefined test_sensors.cpp QcomQrtr.o -o /tmp/test_sensors
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "X1ESensors.h"

using namespace x1e_sns;

namespace {

struct Wire {
    uint32_t count;
    uint32_t msgIds[64];
    uint64_t suidLo[64];
    int fail;
};

// Reads the SUID and message id back from what goes out on the wire.
int capture(void *ctx, const uint8_t *frame, uint32_t len)
{
    auto *w = static_cast<Wire *>(ctx);
    if (w->fail) return -1;
    const uint8_t *pb = frame + x1e_qrtr::kHeaderBytes + 12u;
    assert(len > x1e_qrtr::kHeaderBytes + 12u + 25u && w->count < 64u);
    assert(pb[0] == 0x0au && pb[1] == 18u && pb[2] == 0x09u);    // field 1: SUID, its first fixed64
    w->suidLo[w->count] = rdLe64(pb + 3);
    assert(pb[20] == 0x15u);                                     // field 2: message id, fixed32
    w->msgIds[w->count++] = rdLe32(pb + 21);
    return 0;
}

void suidEvent(x1e_qrtr::State *q, State *s, const char *type, uint64_t lo, bool present)
{
    uint8_t suid[24], ev[96];
    uint32_t sp = pbPutFixed64(suid, 0, sizeof(suid), 1u, lo);
    sp = pbPutFixed64(suid, sp, sizeof(suid), 2u, lo + 1u);
    uint32_t p = pbPutBytes(ev, 0, sizeof(ev), 1u, type, static_cast<uint32_t>(strlen(type)));
    if (present) p = pbPutBytes(ev, p, sizeof(ev), 2u, suid, sp);
    decodeSuidEvent(q, s, ev, p);
}

} // namespace

int main()
{
    static x1e_qrtr::State q = {};
    static State s = {};
    Wire w = {};
    q.send = capture;
    q.sendCtx = &w;

    // The service is not announced yet: no probe is used up.
    assert(runProbe(&q, &s) == -2 && !s.active && !s.probes);
    q.remote[0].service = x1e_qrtr::kSvcQmiSnsClient;
    q.remote[0].node = 5;
    q.remote[0].port = 77;
    q.remoteCount = 1;

    // The first lookup finds nothing, the second does.
    assert(runProbe(&q, &s) == 0 && s.probes == 1u && w.count == 8u);
    for (uint32_t i = 0; i < w.count; ++i) assert(w.msgIds[i] == kMsgSuidReq && w.suidLo[i] == kSuidLookupWord);
    suidEvent(&q, &s, "ambient_light", 0, false);
    assert(!lightSensorFound(&s));
    setReporting(&q, &s, true);                                  // nothing to configure yet
    assert(w.count == 8u && !s.reporting);
    assert(runProbe(&q, &s) == 0 && s.probes == 2u);

    w.count = 0;
    suidEvent(&q, &s, "ambient_light", 100, true);
    assert(lightSensorFound(&s) && s.reporting && w.count == 1u);
    assert(w.msgIds[0] == kMsgOnChangeCfg && w.suidLo[0] == 100u);
    suidEvent(&q, &s, "color", 200, true);
    assert(w.count == 4u && w.msgIds[1] == kMsgAttrReq && w.msgIds[2] == kMsgOnChangeCfg && w.msgIds[3] == kMsgStreamCfg);

    // Display on: nothing is sent again, however often it is asked for.
    w.count = 0;
    for (int i = 0; i < 100; ++i) setReporting(&q, &s, true);
    assert(!w.count);

    // Display off: both streams stop, once. A send that fails is repeated.
    w.fail = 1;
    setReporting(&q, &s, false);
    assert(s.reporting && !s.pauses);
    w.fail = 0;
    for (int i = 0; i < 100; ++i) setReporting(&q, &s, false);
    assert(w.count == 2u && w.msgIds[0] == kMsgDisableReq && w.msgIds[1] == kMsgDisableReq);
    assert(w.suidLo[0] == 100u && w.suidLo[1] == 200u && !s.reporting && s.pauses == 1u);

    // Display on again.
    w.count = 0;
    w.fail = 1;
    setReporting(&q, &s, true);
    assert(!s.reporting);
    w.fail = 0;
    setReporting(&q, &s, true);
    assert(w.count == 3u && w.msgIds[0] == kMsgOnChangeCfg && w.suidLo[0] == 100u && w.suidLo[1] == 200u && s.reporting);

    // A rebuilt link starts over and keeps the callback.
    s.onAlsSample = [](void *, uint32_t, uint16_t, uint16_t, uint16_t) {};
    forgetSession(&s);
    assert(!s.active && !s.reporting && !s.probes && !lightSensorFound(&s) && s.onAlsSample);
    w.count = 0;
    setReporting(&q, &s, true);
    setReporting(&q, &s, false);
    assert(!w.count);

    char out[512];
    assert(formatStatus(&s, out, sizeof(out)) && strstr(out, "pauses=1"));
    puts("test_sensors: PASS");
    return 0;
}
