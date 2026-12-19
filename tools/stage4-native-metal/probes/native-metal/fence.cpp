#include "X1ESurfaceFence.hpp"
#include <atomic>
#include <cassert>
#include <thread>
#include <vector>
#include <chrono>
using namespace x1e_surface;
constexpr uint64_t budget=30000000ULL;
static void test(){
    uint32_t word=0;
    int calls=0;
    auto err=[&](uint64_t t){++calls; assert(t<=budget); return -7;};
    auto ok=[&](uint64_t t){++calls; assert(t<=budget); return 0;};
    assert(x1e_surface::wait(&word,true,budget,err)==-7 && state(&word)==Off);
    arm(&word);
    if(std::getenv("X1E_FENCE_COALESCE") && *std::getenv("X1E_FENCE_COALESCE") == '0') {
        assert(state(&word)==Off);
        assert(x1e_surface::wait(&word,true,budget,ok)==0 && x1e_surface::wait(&word,true,budget,err)==-7 && calls==3);
        puts("PASS shared fence off");
        return;
    }
    assert(x1e_surface::wait(&word,false,budget,err)==-7 && state(&word)==Armed);
    assert(x1e_surface::wait(&word,true,budget,ok)==0 && state(&word)==Success);
    assert(x1e_surface::wait(&word,true,budget,err)==0 && calls==3);
    assert(x1e_surface::wait(&word,false,budget,err)==-7 && calls==4);
    assert(x1e_surface::wait(&word,true,0,err)==-7 && calls==5);
    for(int code:{0,-7,-13}) {
        uint32_t local=0;arm(&local);
        unsigned hits=0;
        assert(x1e_surface::wait(&local,true,budget,[&](uint64_t t){assert(t==budget);++hits;return code;})==code);
        assert(x1e_surface::wait(&local,true,budget,[&](uint64_t t){assert(t==budget);++hits;return -15;})==(code ? -15 : 0));
        assert(hits==(code ? 2u : 1u));
    }
     for(int code:{0,-7,-13}) {
        uint32_t local=0;arm(&local);
        std::atomic<bool> in{false},finish{false};
        std::thread a([&]{
            assert(x1e_surface::wait(&local,true,budget,[&](uint64_t t){
                assert(t==budget);in=true;
                auto end=clock_gettime_nsec_np(CLOCK_UPTIME_RAW)+500000000;
                while(state(&local)!=Contended && !finish && clock_gettime_nsec_np(CLOCK_UPTIME_RAW)<end)std::this_thread::yield();
                return code;
            })==code);
        });
        while(!in)std::this_thread::yield();
        int fallback=0;
        auto rc=x1e_surface::wait(&local,true,budget,[&](uint64_t t){
            assert(t>0 && t<=budget); ++fallback; return -11;
        });
        finish=true;
        a.join();
        assert(rc==(fallback ? -11 : 0));
        if(code)assert(fallback==1);
        assert(state(&local)==(code?Failed:Success));
    }
    for(uint64_t t:{1ULL,200000ULL,30000000ULL}) {
        uint32_t local=Running;
        uint64_t left=0;
        assert(x1e_surface::wait(&local,true,t,[&](uint64_t r){left=r;return -22;})==-22);
        assert(left>0 && left<=t && (t==1 || left<t));
    }
    {
        for(int batch=0;batch<32;batch++) {
            uint32_t words[512]{};
            for(auto& w:words)arm(&w);
            std::atomic<unsigned> calls2{0};
            auto actor=[&](){
                for(auto& w:words) {
                    assert(x1e_surface::wait(&w,true,budget,[&](uint64_t t){
                        ++calls2;assert(t>0 && t<=budget);return 0;
                    })==0);
                }
            };
            std::thread a(actor);
            actor();
            a.join();
            for(auto& w:words)assert(state(&w)==Success);
            assert(calls2>=512 && calls2<=1024);
        }
        puts("PASS shared fence stress 16384 independent CB pairs");
    }
    puts("PASS shared fence owner order, matching, per-call failures, timeouts, fallback and reuse");
}
int main(){test();}
