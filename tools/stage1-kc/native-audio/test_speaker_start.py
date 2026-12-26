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

check("playback", "static void haltOutput()", "static void startInputPath()", r"""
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
