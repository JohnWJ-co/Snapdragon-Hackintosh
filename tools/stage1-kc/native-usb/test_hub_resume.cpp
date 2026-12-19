// Host test: c++ -std=c++14 -fsanitize=address,undefined test_hub_resume.cpp -o /tmp/test_hub_resume
#include <cstring>
#include <cassert>
#include <cstdio>
#include <cstdint>
#define OSDynamicCast(type,value) static_cast<type*>(value)
#define OSSafeReleaseNULL(o) do { if(o)(o)->release(); o=nullptr; }while(0)
#define IOLog(...) do{}while(0)
void IOSleep(int){}
struct OSData { unsigned p=4;unsigned getLength(){return 4;}void *getBytesNoCopy(){return &p;}void release(){} };
using OSObject=OSData;
struct IOService {
 IOService *up=nullptr; unsigned refs=1,loc=0; OSData p; bool gone=false;
 IOService *getProvider(){return up;} bool isInactive(){return gone;} void retain(){refs++;} void release(){refs--;}
 OSObject *copyProperty(const char*){return &p;}
};
namespace StandardUSB {struct DeviceRequest {uint8_t type,cmd;uint16_t val,index,len;};}
bool ss=true;
unsigned usbProperty(IOService *s,const char *k){
 if(!strcmp(k,"bDeviceClass"))return 9;
 if(!strcmp(k,"kUSBCurrentConfiguration"))return 1;
 if(!strcmp(k,"bDeviceProtocol"))return ss?3:1;
 if(!strcmp(k,"bcdUSB"))return ss?0x320:0x210;
 return s->loc;
}
bool displayHub(IOService*){return false;}
struct IOUSBHostDevice:IOService {
 unsigned calls=0,writes=0,st=0,ch=0,nret=4;bool fail=false,stuck=false;
 int deviceRequest(IOService*sender,StandardUSB::DeviceRequest r,void *b,uint32_t&n,uint32_t timeout){
  ++calls;assert(sender==this&&timeout==100&&r.index==4);
  if(r.type==0xa3){
   assert(r.cmd==0&&!r.val&&r.len==4&&b);auto a=(uint8_t*)b;a[0]=st;a[1]=st>>8;a[2]=ch;a[3]=ch>>8;n=nret;return fail?-1:0;
  }
  assert(r.type==0x23&&!b&&!r.len&&r.cmd==(ss?3:1)&&r.val==(ss?5:2));
  ++writes;if(!stuck)st=ss?0x203:0x103;return 0;
 }
};
#include "X1EHubResume.hpp"
int main(){
 unsigned tests=0;
 for(unsigned sup=0;sup<2;sup++){
  ss=sup;IOUSBHostDevice h;IOService d,p;
  d.up=&h;p.up=&d;h.loc=ss?0x01200000:0x01100000;p.loc=h.loc+0x40000;
  for(unsigned i=0;i<65536;i++){
   h.st=i;h.calls=h.writes=0;X1EHubResume::wake(&p);
   bool hit=ss?(i%1024==0x263):((i&0x11f)==0x107);
   assert(h.writes==hit&&h.calls==(hit?3:1)&&h.refs==1&&p.refs==1&&d.refs==1);tests++;
  }
  h.st=ss?0x263:0x107;h.writes=0;
  for(unsigned i=1;i<65536;i++){h.ch=i;X1EHubResume::wake(&p);assert(!h.writes);tests++;}
  h.ch=0;h.fail=true;X1EHubResume::wake(&p);h.fail=false;h.nret=3;X1EHubResume::wake(&p);h.nret=4;
  p.gone=true;X1EHubResume::wake(&p);p.gone=false;p.p.p=5;X1EHubResume::wake(&p);p.p.p=4;
  p.loc++;X1EHubResume::wake(&p);p.loc--;assert(h.writes==0);
  h.stuck=true;h.calls=0;X1EHubResume::wake(&p);assert(h.calls==6&&h.writes==1);
  X1EHubResume::wake(nullptr);X1EHubResume::wake(&d);
 }
 printf("PASS %u status and change cases, both protocols, timeout/short/unrelated/detached and bounded stuck paths\n",tests);
}
