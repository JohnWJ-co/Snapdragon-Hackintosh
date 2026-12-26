#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the playback guards from X1EAudioEngine.h against fake buses and completions."""
import os
from pathlib import Path
import subprocess
import tempfile

engine = Path(__file__).with_name("X1EAudioEngine.h").read_text(encoding="utf-8")


def check(name, begin, end, before, after):
    start = engine.index(begin)
    code = engine[start:engine.index(end, start)]
    with tempfile.TemporaryDirectory() as temp:
        src = Path(temp) / (name + ".cpp")
        src.write_text(before + code + after, encoding="utf-8")
        exe = Path(temp) / (name + (".exe" if os.name == "nt" else ""))
        subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O1",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I" + str(Path(__file__).resolve().parent),
                        str(src), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True, timeout=10)


check("latch", "static bool clearStoppedPaLatches()", "// Capture only documented", r"""
#include <cstdint>
#include <cassert>
#include <cstdio>
#include <vector>
#include <cstring>
static unsigned IOs,drop,failNum,failMask;
static bool live;
static uint32_t link=0x14;
static bool x1eAudioGlinkIsUp(){return live;}
static uint32_t rd32(uintptr_t,uint32_t){return link;}
static void IOSleep(int){}
static std::vector<int> ops;
struct SwrMaster {
 struct {uintptr_t va=1;} mmio;
 uint8_t gain[3]{},en[3]{},err[3]{},ctl[3]{};
 bool readReg(unsigned d,unsigned reg,uint8_t *out){
  assert(live);
  ++IOs;
  if(drop==IOs) live=false;
  if(IOs==failNum) return false;
  assert(reg==0x34b1||reg==0x3430||reg==0x3438||reg==0x3431);
  *out=reg==0x34b1?gain[d]:reg==0x3430?en[d]:reg==0x3438?err[d]:ctl[d];
  return true;
 }
 bool writeReg(unsigned d,unsigned reg,uint8_t x){
  assert(live && reg==0x3431 && !(en[d]&1) && !(gain[d]&1));
  ++IOs;
  if(drop==IOs) live=false;
  if(IOs==failNum || (!(x&16) && (failMask&1)))return false;
  assert((x&~16)==(ctl[d]&~16));
  ops.push_back(x);
  if((ctl[d]&16)&&!(x&16)&&!(failMask&2))err[d]=0;
  ctl[d]=x;return true;
 }
};
struct Eng {
 bool ampsReady=true,spkRunning=false,speakersActive=false,paUnknown=false;
 uint32_t paAckCount=0,paAckLast=0,paAckPending=0,ctrlReq=0,doutState=0,diagValid=15;
 uint32_t ampState[4]{},ampDiag[4]{},ampOtpId[4]{};
 SwrMaster swr0,swr2;
 bool outputFenced=false;
} gEng;
static SwrMaster& dev(unsigned i) {return i<2?gEng.swr0:gEng.swr2;}
static void sampleAmplifiers(){
 for(unsigned i=0;i<4;++i){
   gEng.ampDiag[i]=(gEng.ampOtpId[i]<<24) | ((uint32_t)dev(i).err[1+(i&1)]<<16);
 }
}
static void init(unsigned mask){
 live=true;ops.clear();failNum=drop=IOs=failMask=0;link=0x14;gEng={};
 for(unsigned i=0;i<4;++i){
  gEng.ampState[i]=0x80000008|((1+(i&1))<<8);
  gEng.ampOtpId[i]=5;dev(i).ctl[1+(i&1)]=0x25;
  if(mask&(1u<<i))dev(i).err[1+(i&1)]=2;
 }
}
""", r"""
int main(){
 for(unsigned mask=0;mask<16;++mask){
  init(mask);assert(clearStoppedPaLatches());
  assert(gEng.paAckPending==mask && gEng.paAckLast==mask);
  assert(ops.size()==2*__builtin_popcount(mask));
  for(unsigned i=0;i<4;++i)assert(!dev(i).err[1+(i&1)] && dev(i).ctl[1+(i&1)]==0x25);
  if(mask)assert(!clearStoppedPaLatches());
 }
 unsigned all=IOs;
 for(unsigned i=1;i<=all;++i){
  init(15);failNum=i;assert(!clearStoppedPaLatches());
  init(15);drop=i;assert(!clearStoppedPaLatches());
 }
 for(unsigned i=0;i<4;++i){
  init(1);gEng.ampState[i]|=2;assert(!clearStoppedPaLatches()&&ops.empty());
  init(1);dev(i).gain[1+(i&1)]=1;assert(!clearStoppedPaLatches()&&ops.empty());
  init(1);dev(i).err[1+(i&1)]=3;assert(!clearStoppedPaLatches()&&ops.empty());
  init(15);gEng.ampOtpId[i]=12;assert(!clearStoppedPaLatches()&&ops.empty());
 }
 init(15);gEng.speakersActive=true;assert(!clearStoppedPaLatches()&&ops.empty());
 init(15);gEng.spkRunning=true;assert(!clearStoppedPaLatches()&&ops.empty());
 init(15);gEng.diagValid=7;assert(!clearStoppedPaLatches()&&ops.empty());
 init(15);link=0;assert(!clearStoppedPaLatches()&&ops.empty());
 init(15);gEng.doutState=1;assert(!clearStoppedPaLatches()&&ops.empty());
 init(15);gEng.ctrlReq=4;assert(!clearStoppedPaLatches()&&ops.empty());
 init(1);failMask=2;assert(!clearStoppedPaLatches());
 init(1);failMask=1;assert(!clearStoppedPaLatches());
 dev(0).err[1]=0;failMask=0;
 assert(!clearStoppedPaLatches());
 printf("PASS 16 masks, 2x%u I/O failures or link changes, invalid device, PA, controls, sticky error and interrupted reset\n",all);
}
""")

check("routes", "static uint32_t rxRouteStatus", "static bool enableSpeakersHardware", r"""
#include <cassert>
#include <cstdio>
#include <cstdint>
static bool online=true;
static unsigned now=0, writes=0,fail=0, lost=0;
static uint32_t reg[4][4096];
struct mapped {uintptr_t va;};
struct State{
 mapped vaMap{1},wsa0Map{2},wsa2Map{3};
 bool speakersActive=false,paUnknown=false,spkRunning=true,ampsReady=true;
 bool outputFenced=false,badPlaybackPeriod=false;
 struct {unsigned count=4;} playback;
 uint32_t ctrlReq=0,writeDone=0,routeOn=0,routeBoot=0,routeReady=0,doutState=0;
}gEng;
struct X1EArAnswer {};
constexpr int kInFlight=4;
bool x1eAudioGlinkIsUp(){return online;}
uint64_t nowMs(){return now;}
uint32_t rd32(uintptr_t p,unsigned o){return reg[p][o];}
void wr32(uintptr_t p,unsigned o,unsigned v){writes++;reg[p][o]=v;}
bool popAnswer(X1EArAnswer&,unsigned n){now+=n; if(lost && now>=lost)online=false; return !fail;}
void handlePeriodAnswer(X1EArAnswer&){gEng.writeDone++;}
void init(){
 online=true; gEng=State{}; writes=now=fail=lost=0;
 reg[1][0]=reg[1][4]=1;reg[1][128]=2;
 for(int i=2;i<=3;i++){
 auto &w=reg[i];w[0]=w[4]=w[8]=w[0x88]=1;
 for(int j=0;j<2;j++){
 auto b=0x400+j*128;
 w[256+j*8]=j+1;w[b]=0x24;w[b+4]=0;w[b+8]=9;w[b+0x4c]=1;w[b+20]=0;
 }}
}
""", r"""
int main(){
 init();assert(primeOutput()&&now==10&&!writes);
 init();gEng.badPlaybackPeriod=true;assert(!primeOutput()&&!writes);
 init();fail=1;assert(!primeOutput()&&now==80);
 init();lost=5;assert(!primeOutput()&&!writes);
 init();gEng.ctrlReq=4;assert(!primeOutput()&&!writes);
 init();gEng.writeDone=UINT32_MAX;assert(primeOutput());
 init();reg[1][0x80]=0;assert(!primeOutput()&&!writes);
 for(int i=2;i<=3;i++) for(int j=0;j<2;j++){
  auto b=0x400+128*j;
  init();reg[i][b]=4;reg[i][b+0x4c]=0;reg[i][256+j*8]=0;
  assert(primeOutput()&&writes==3&&gEng.routeOn&&!gEng.routeReady);
  init();reg[i][b]=0x34;assert(!primeOutput()&&!writes);
  init();reg[i][b+20]=0x10;assert(!primeOutput()&&!writes);
  init();reg[i][b]=4;gEng.doutState=1;assert(!primeOutput()&&!writes);
  init();reg[i][b]=4;gEng.paUnknown=true;assert(!primeOutput()&&!writes);
  init();reg[i][b]=4;gEng.speakersActive=true;assert(!primeOutput()&&!writes);
 }
 puts("PASS ready, timeout, loss, cancel, wrap, FS, 4x mux/clock, mute/gain, DOUT, PA state");
}
""")

check("playback", "static void haltOutput()", "// Same reset and setup as a wake", r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
enum { X1EAudioOutputRunning = 1, X1E_AR_OP_GRAPH_STOP, X1E_AR_OP_GRAPH_PREPARE,
       X1E_AR_OP_GRAPH_START, kPeriodFrames = 480, kRingFrames = 4800,
       kOutCh = 2, kInFlight = 4 };
struct Control { unsigned state = 0; } control;
struct Engine {
    bool spkRunning = false, spkGraphOk = true, outputRejected = false;
    bool outputFenced = false, ampsReady = true, badPlaybackPeriod = false;
    unsigned routeOff = 0, routePre = 0, paGuardFault = 0, paFault = 0;
    int lastErr = 0;
    uint64_t playNext = 0;
    struct { unsigned count = 0; } playback;
    Control *ctl = &control;
    void *outRing = nullptr;
} gEng;
bool goodStart = true, goodStop = true, goodAmp = true;
unsigned starts = 0, stops = 0;
bool x1eAudioGlinkIsUp() { return true; }
bool clearStoppedPaLatches() { return true; }
uint32_t rxRouteStatus(bool) { return 0; }
uint64_t framesNow() { return 480; }
void fillPeriods() { gEng.playback.count = kInFlight; }
bool enableSpeakersHardware() {
    assert(gEng.playback.count == kInFlight && !control.state);
    return goodAmp;
}
bool disableSpeakersHardware() { return true; }
bool spkGraphsCmd(unsigned op) {
    if (op == X1E_AR_OP_GRAPH_STOP) { ++stops; return goodStop; }
    if (op == X1E_AR_OP_GRAPH_START) { ++starts; return goodStart; }
    return true;
}
""", r"""
int main() {
    startOutputPath();
    assert(control.state && gEng.spkRunning);
    stopOutputPath();
    assert(!control.state && stops == 1 && !gEng.playback.count);
    goodStart = false;
    startOutputPath();
    assert(!control.state && stops == 2 && !gEng.spkRunning);
    goodStart = true;
    gEng.outputRejected = false;
    goodAmp = false;
    startOutputPath();
    assert(!control.state && !gEng.spkRunning && stops == 3);
    startOutputPath();
    assert(starts == 3);
    gEng.outputRejected = false;
    goodStop = false;
    startOutputPath();
    assert(gEng.outputFenced && gEng.playback.count == kInFlight);
    gEng.outputRejected = false;
    startOutputPath();
    assert(starts == 4 && stops == 4 && !control.state);
    puts("PASS start/stop, partial start, failure rollback, no retry, DMA fence");
}
""")

# Everything from halting the graph to the per-loop decision, with chips that can
# refuse to start, latch a fault while playing or never confirm a stop.
check("recovery", "static void haltOutput()", "static void startInputPath()", r"""
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "X1ESpeakerRecovery.h"
using namespace x1e_audio;
enum { X1EAudioOutputRunning = 1, X1E_AR_OP_GRAPH_STOP, X1E_AR_OP_GRAPH_PREPARE,
       X1E_AR_OP_GRAPH_START, kPeriodFrames = 480, kRingFrames = 4800,
       kOutCh = 2, kInFlight = 4 };
static uint8_t err[4], err1[4];
static bool busOk = true, link_ = true, stopOk = true, initOk = true;
static unsigned refuse, starts, resets, pulses, reads;
struct SwrMaster {
    unsigned base;
    bool readReg(uint8_t dev, uint16_t reg, uint8_t *out) {
        ++reads;
        const unsigned i = base + dev - 1u;
        assert(i < 4);
        *out = reg == 0x3435 ? (err[i] ? 0x20 : 0x2f) : reg == 0x3438 ? err[i] : err1[i];
        return busOk;
    }
};
struct Control { unsigned state = 0; } control;
struct Engine {
    bool spkRunning = false, spkGraphOk = true, outputRejected = false, speakersActive = false;
    bool outputFenced = false, ampsReady = true, badPlaybackPeriod = false;
    unsigned routeOff = 0, routePre = 0, paGuardFault = 0, paFault = 0;
    unsigned paResets = 0, paChecks = 0, paLost = 0, prmReleased = 0, railsOff = 0;
    unsigned irq0 = 0, irq1 = 0, sta1 = 0;
    int lastErr = 0, stage = 70;
    uint64_t playNext = 0;
    struct { unsigned count = 0; } playback;
    struct { uintptr_t va = 1; } lpiMap;
    uint32_t ampState[4]{}, ampDiag[4]{};
    SpeakerRecovery recovery;
    SwrMaster swr0{0}, swr2{2};
    Control *ctl = &control;
    void *outRing = nullptr;
} gEng;
static void IOLog(const char *, ...) {}
static bool x1eAudioGlinkIsUp() { return link_; }
static unsigned causes;
static void readFaultCauses() { assert(gEng.speakersActive); ++causes; } // before the stop clears them
static bool clearStoppedPaLatches() { return true; }
static uint32_t rxRouteStatus(bool) { return 0; }
static uint64_t framesNow() { return 480; }
static void fillPeriods() { gEng.playback.count = kInFlight; }
static bool enableSpeakersHardware() {
    ++starts;
    if (refuse) { --refuse; memset(err, 2, 4); return false; }
    return gEng.speakersActive = true;
}
static bool disableSpeakersHardware() { gEng.speakersActive = false; return true; }
static bool spkGraphsCmd(unsigned op) { return op != X1E_AR_OP_GRAPH_STOP || stopOk; }
static void pulseSpeakerReset(uintptr_t) { ++pulses; }
static void initWsaAndSwr() {
    assert(pulses == ++resets && !gEng.spkRunning && !gEng.playback.count);
    gEng.stage = 50;
    memset(err, 0, 4); memset(err1, 0, 4);
    if ((gEng.ampsReady = initOk)) gEng.outputRejected = false;
}
""", r"""
static uint64_t now;
static void init() {
    gEng = Engine{}; control = {}; memset(err, 0, 4); memset(err1, 0, 4);
    busOk = link_ = stopOk = initOk = true;
    refuse = starts = resets = pulses = reads = causes = 0; now = 1000;
}
static void run(unsigned ms) { for (uint64_t end = now + ms; now < end; now += 10) serviceOutput(true, now); }
int main() {
    init(); run(60000);
    assert(starts == 1 && !resets && gEng.spkRunning && control.state && gEng.paChecks == 29);
    serviceOutput(false, now);
    assert(!gEng.spkRunning && !control.state);

    init(); refuse = 1; run(190); assert(starts == 1 && !gEng.spkRunning && !resets);
    run(30); assert(starts == 2 && resets == 1 && gEng.spkRunning && gEng.stage == 70 && !err[0]);

    // A chip that never starts: three resets, then quiet until the next request.
    init(); refuse = 1000; run(20000); assert(starts == 4 && resets == 3 && !gEng.spkRunning);
    serviceOutput(false, now); run(20000); assert(starts == 8 && resets == 6);
    init(); initOk = false; refuse = 1; run(20000); assert(starts == 1 && resets == 3 && !gEng.ampsReady);

    for (unsigned i = 0; i < 4; ++i) {
        init(); run(100); err[i] = 2; run(1950); assert(!gEng.paLost && gEng.spkRunning);
        run(100); assert(gEng.paLost == 1 && causes == 1 && !gEng.spkRunning && !control.state);
        assert(gEng.ampDiag[i] == 0x20000u && gEng.ampState[i] == 0x200000u);
        run(300); assert(gEng.spkRunning && resets == 1 && starts == 2);
        init(); run(100); err1[i] = 1; run(4000); assert(gEng.paLost == 1);
    }
    // One bad reading, or a bus that does not answer, is not a fault.
    init(); run(100);
    for (unsigned i = 0; i < 5; ++i) {
        const unsigned checks = gEng.paChecks;
        err[0] = 2; while (gEng.paChecks == checks) run(10);
        err[0] = 0; run(300);
        assert(gEng.paChecks == checks + 2 && !gEng.paLost && gEng.spkRunning);
    }
    init(); run(100); busOk = false; err[0] = 2; run(20000); assert(!gEng.paLost && gEng.spkRunning);
    init(); run(100); err[0] = 2; link_ = false; run(20000); assert(!gEng.paLost);

    // Faults that keep coming back stop after three resets; a steady 30 s starts over.
    init(); for (int i = 0; i < 8; ++i) { run(3000); memset(err, 2, 4); run(5000); }
    assert(resets == 3 && gEng.paLost == 4 && !gEng.spkRunning);
    init(); for (int i = 0; i < 8; ++i) { run(33000); memset(err, 2, 4); run(5000); }
    assert(resets == 8 && gEng.spkRunning);

    // DMA slots stay untouched until the DSP confirms the stop.
    init(); refuse = 1; stopOk = false; run(500);
    assert(gEng.outputFenced && !resets && gEng.playback.count == kInFlight);
    stopOk = true; run(2000); assert(!gEng.outputFenced && resets == 1 && gEng.spkRunning);
    init(); run(100); stopOk = false; serviceOutput(false, now); assert(gEng.outputFenced);
    stopOk = true; run(150); assert(!resets); run(100); assert(resets == 1 && gEng.spkRunning);

    init(); refuse = 1; gEng.prmReleased = 1; run(5000); assert(!resets && !pulses);
    init(); refuse = 1; gEng.railsOff = 1; run(5000); assert(!resets && !pulses);
    init(); refuse = 1; gEng.lpiMap.va = 0; run(5000); assert(!resets && !pulses);
    init(); gEng.spkGraphOk = false; run(5000); assert(!starts && !resets && !gEng.recovery.tries);
    puts("PASS steady playback, retry limits, fault while playing, bus errors, DMA fence, powered-off guards");
}
""")
