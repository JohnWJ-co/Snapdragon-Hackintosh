// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from UniXNU/NativeMetal db624fa (see ../../LICENSE.NativeMetal).
//  runs the exact helper inserted into controller.mm under ARC.
#import <Foundation/Foundation.h>
#import <dispatch/dispatch.h>
#include <mutex>
#include <initializer_list>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static thread_local bool inside = false;
static std::atomic<int> made{0}, dead{0}, reentered{0};
static std::atomic<uintptr_t> firstWinner{0};
static NSUInteger cap=128;
struct Scope {
    std::mutex &m;
    explicit Scope(std::mutex &lock):m(lock){assert(!inside);m.lock();inside=true;}
    ~Scope(){inside=false;m.unlock();}
};
#define NMV2_LOCK(obj) if (Scope scope((obj)->_lock); true)
@interface NMV2DeviceState : NSObject {
@public
    std::mutex _lock;
    NSMutableDictionary<NSString *, id> *_pipelineCache;
    NSMutableOrderedSet<NSString *> *_pipelineOrder;
}
@end
static inline NSUInteger nm_v2_pipeline_cache_max_entries(){return cap;}
//  adapted from UniXNU/NativeMetal ade6b0b (BSD-2-Clause-Patent).
// The order set contains immutable keys only. A missing order set selects
// legacy whole-table eviction. Duplicate publication is suppressed in both modes.
static inline bool nm_v2_use_pipeline_lru(void) {
    static const bool enabled = [] {
        const char *v = getenv("X1E_PSO_LRU");
        return !v || strcmp(v, "0") != 0;
    }();
    return enabled;
}
static id nm_v2_find_pipeline_locked(NMV2DeviceState *st, NSString *key) {
    id hit = st->_pipelineCache[key];
    if (hit && st->_pipelineOrder && ![st->_pipelineOrder.lastObject isEqual:key]) {
        [st->_pipelineOrder removeObject:key];
        [st->_pipelineOrder addObject:key];
    }
    return hit;
}
static id nm_v2_publish_pipeline(NMV2DeviceState *st, NSString *key, id pso) {
    // Deallocating either a displaced pipeline or a losing concurrent build
    // can re-enter slab/BO bookkeeping. Neither may die with the device locked.
    __attribute__((objc_precise_lifetime)) id candidate = pso;
    __attribute__((objc_precise_lifetime)) id displaced = nil;
    id winner = nil;
    NMV2_LOCK(st) {
        winner = nm_v2_find_pipeline_locked(st, key);
        if (!winner) {
            if (st->_pipelineCache.count >= nm_v2_pipeline_cache_max_entries()) {
                NSString *oldest = st->_pipelineOrder.firstObject;
                if (oldest) {
                    displaced = st->_pipelineCache[oldest];
                    [st->_pipelineCache removeObjectForKey:oldest];
                    [st->_pipelineOrder removeObjectAtIndex:0];
                } else {
                    displaced = st->_pipelineCache;
                    st->_pipelineCache = [[NSMutableDictionary alloc] init];
                }
            }
            st->_pipelineCache[key] = candidate;
            [st->_pipelineOrder addObject:key];
            winner = candidate;
        }
    }
    displaced = nil;
    return winner;
}

@implementation NMV2DeviceState
- (instancetype)init {
    if(!(self=[super init]))return nil;
    _pipelineCache = [[NSMutableDictionary alloc] init];
    _pipelineOrder = nm_v2_use_pipeline_lru() ? [[NSMutableOrderedSet alloc] init] : nil;
    return self;
}
- (void)dealloc {
    _pipelineOrder=nil;
    _pipelineCache=nil;
}
@end

@interface Item : NSObject {
@public
    __weak NMV2DeviceState *_state;
    NSUInteger _label;
}
@end
@implementation Item
- (void)dealloc {
    assert(!inside);
    NMV2DeviceState *state=_state;
    if(state){
        NMV2_LOCK(state){++reentered;}
    }
    ++dead;
}
@end
static Item* item(NMV2DeviceState *state,NSUInteger n){
    Item *v=[Item new];v->_label=n;v->_state=state;++made;return v;
}
static NSString *name(unsigned i){
    return [NSString stringWithFormat:@"gr:%u",i];
}
static id lookup(NMV2DeviceState *st, NSString *k){
    NMV2_LOCK(st){return nm_v2_find_pipeline_locked(st,k);}
    return nil;
}
static void purge(NMV2DeviceState *st,NSUInteger threshold){
    __attribute__((objc_precise_lifetime)) NSMutableDictionary *old=nil;
    NMV2_LOCK(st){
        if(st->_pipelineCache.count>threshold){
            old=st->_pipelineCache;
            st->_pipelineCache=[[NSMutableDictionary alloc] init];
            [st->_pipelineOrder removeAllObjects];
        }
    }
    old=nil;
}
static void check(NMV2DeviceState *st,bool lru){
    NMV2_LOCK(st){
        assert(st->_pipelineCache.count<=cap);
        assert(st->_pipelineOrder.count==(lru?st->_pipelineCache.count:0));
        for(NSString *k in st->_pipelineOrder)assert(st->_pipelineCache[k]!=nil);
    }
}
static void exercise(bool lru){
    NMV2DeviceState *st=[NMV2DeviceState new];
    assert((st->_pipelineOrder!=nil)==lru);
    @autoreleasepool{
        for(unsigned i=0;i<cap;i++)nm_v2_publish_pipeline(st,name(i),item(st,i));
        check(st,lru);
        assert(lookup(st,@"gr:0")!=nil);
        id original=lookup(st,@"gr:0");
        id duplicate=nm_v2_publish_pipeline(st,name(0),item(st,500));
        assert(duplicate==original && ((Item*)duplicate)->_label==0);
        assert(st->_pipelineCache.count==cap);
        nm_v2_publish_pipeline(st,@"cs:0",item(st,700));
        assert(lookup(st,@"gr:1")==nil);
        assert((lookup(st,@"gr:0")!=nil)==lru);
        assert(st->_pipelineCache.count==(lru?cap:1));
        assert(((Item*)lookup(st,@"cs:0"))->_label==700);
        check(st,lru);
        purge(st,64);
        assert(st->_pipelineCache.count==(lru?0:1));
        purge(st,0);
        for(unsigned i=0;i<64;i++)nm_v2_publish_pipeline(st,name(i),item(st,i));
        purge(st,64);
        assert(st->_pipelineCache.count==64);
        purge(st,0);
        check(st,lru);
    }
    firstWinner.store(0);
    dispatch_apply(48,dispatch_get_global_queue(QOS_CLASS_DEFAULT,0),^(size_t i){
        @autoreleasepool{
            Item *winner=nm_v2_publish_pipeline(st,@"cs:same",item(st,i));
            auto ptr=reinterpret_cast<uintptr_t>((__bridge void*)winner);
            uintptr_t zero=0;
            firstWinner.compare_exchange_strong(zero,ptr);
            assert(ptr==firstWinner.load());
        }
    });
    assert(st->_pipelineCache.count==1);check(st,lru);
    dispatch_apply(1200,dispatch_get_global_queue(QOS_CLASS_DEFAULT,0),^(size_t i){
        @autoreleasepool{
            if(i%113==0)purge(st,0);
            else if(i%97==0)purge(st,64);
            else {
                NSString *k=name(unsigned(i%(cap+60)));
                if(!lookup(st,k))nm_v2_publish_pipeline(st,k,item(st,i));
            }
            check(st,lru);
        }
    });
    purge(st,0);check(st,lru);
    nm_v2_publish_pipeline(st,@"gr:shutdown",item(st,0));
}
int main(){
    @autoreleasepool{
        bool lru=nm_v2_use_pipeline_lru();
        for(unsigned n: {128u,256u}){@autoreleasepool{cap=n;exercise(lru);}}
        printf("PASS mode=%s cap=128,256 concurrent winner, eviction, pressure, purge, teardown\n",lru?"lru":"legacy");
    }
    assert(made.load()==dead.load() && reentered.load()>0);
    puts("PASS all objects released outside the lock");
}
