"""为独立构建生成带有视频帧生命周期保护的 Metal 前端。"""

import argparse
from pathlib import Path


def order_surface_callbacks(text):
    """Keep adjacent IOSurface handoffs ordered on the built-in callback queue."""
    marker = "    uint64_t _issuedSubmitSeq;"
    text = replace_once(text, marker, """    uint64_t _surfaceWriterSeq;
    uint64_t _surfaceWriterFence;
""" + marker)

    # Reuse the commit-time range scan. Segmented buffers never participate.
    marker = "    uint64_t _committedDirectWriteId;"
    text = replace_once(text, marker, "    BOOL _writesDirectSurface;\n" + marker)
    marker = """        collectEntries(_curBatchShadowSyncs);
        for (const NMV2DirectAccessRecord &d : _curBatchDirectAccesses) {
            if (d.isWrite && d.range.byteExtent > 0ULL) writeRanges.push_back(d.range);
        }"""
    text = replace_once(text, marker, """        collectEntries(_curBatchShadowSyncs);
        for (const NMV2DirectAccessRecord &d : _curBatchDirectAccesses) {
            if (!d.isWrite || !d.range.byteExtent) continue;
            writeRanges.push_back(d.range);
            if (d.range.iosurfaceId || d.range.fallbackSurfPtr) _writesDirectSurface = YES;
        }""")

    marker = "- (void)_executeCommitOnSubmitQueue {"
    text = replace_once(text, marker, marker + """
    // Inline and worker submits hold the same per-queue execution token.
    // Every submission consumes the preceding record, even on failure.
    uint64_t precedingFence = 0;
    if (_queue && _queue->_surfaceWriterFence) {
        if (_submitSeq > 1 && _queue->_surfaceWriterSeq == _submitSeq - 1)
            precedingFence = _queue->_surfaceWriterFence;
        _queue->_surfaceWriterSeq = 0;
        _queue->_surfaceWriterFence = 0;
    }""")

    marker = """    BOOL needSchedDrainer = NO;
    NMV2_LOCK(self) {
        _resolvedCallbackQueue = cbQ;"""
    text = replace_once(text, marker, """    static const bool orderSurfaces = [] {
        const char *opt = getenv("NATIVE_METAL_SURFACE_CALLBACK");
        return !opt || *opt != '0';
    }();
    uint64_t callbackFence = 0;
""" + marker + """
        // A separate empty buffer can publish the preceding surface from a
        // scheduled handler. Even an empty batch has its own CP_NOP fence.
        if ((_writesDirectSurface || precedingFence) && orderSurfaces &&
            _queue && _submitSeq && cbQ && cbQ == _queue->_callbackQueue &&
            !_queue->_rtCallbackExecutor && !hasAnyPresent && !hasExistingError &&
            commitRc == NM_V2_OK && st && st->_dev && submittedFence &&
            !tailReservationsHeld && !tailExplicitShadowSyncs.count && !segs.count &&
            !_hasEventWaits && !_pendingEventSignals.count && !waits.count) {
            if (!_scheduledHandlers.count && _writesDirectSurface) {
                _queue->_surfaceWriterSeq = _submitSeq;
                _queue->_surfaceWriterFence = submittedFence;
            } else if (_scheduledHandlers.count && precedingFence && !_hasGpuCommands &&
                       tailDirectAccesses.empty() && !tailDeferredUboCopies.count &&
                       !_diagDrawCount && !_diagDispatchCount) {
                callbackFence = precedingFence;
            }
        }""")
    marker = """        [self _markSubmitDoneWithQueue:cbQ];
        [self _runScheduledDrainerOnQueue:cbQ];"""
    text = replace_once(text, marker, """        [self _markSubmitDoneWithQueue:cbQ];
        [self _runScheduledDrainerOnQueue:cbQ afterFence:callbackFence];""")
    text = replace_once(text, "[self _runScheduledDrainerOnQueue:cbQ];",
                       "[self _runScheduledDrainerOnQueue:cbQ afterFence:0];")
    marker = """- (void)_runScheduledDrainerOnQueue:(dispatch_queue_t)cbQ {
    void (^runBlock)(void) = ^{"""
    text = replace_once(text, marker, """- (void)_runScheduledDrainerOnQueue:(dispatch_queue_t)cbQ afterFence:(uint64_t)producer {
    void (^runBlock)(void) = ^{
        // Only the private FIFO callback queue waits. Keep submit, completion
        // and resource retirement independent, including on timeout or fault.
        if (producer) {
            NMV2DeviceState *state = self->_deviceState ?: nm_v2_state(self->_device);
            const int32_t rc = state && state->_dev
                ? nm_v2_wait_fence(state->_dev, producer, nm_v2_fence_wait_timeout_ns())
                : NM_V2_ERR_BACKEND;
            static const bool trace = [] {
                const char *opt = getenv("NATIVE_METAL_SURFACE_TRACE");
                return opt && *opt == '1';
            }();
            if (rc != NM_V2_OK || trace)
                nm_v2_diag_logf("SURFWAIT f=%llu rc=%d", (unsigned long long)producer, (int)rc);
        }""")
    # Draining moves the handlers to a local array before invoking them.
    marker = """                         _scheduledHandlers.count == 0 &&
                         _pendingEventSignals.count == 0 &&"""
    return replace_once(text, marker, """                         _scheduledHandlers.count == 0 &&
                         !_schedDispatchInFlight && !_schedDrainerActive &&
                         _pendingEventSignals.count == 0 &&""")


def streamline_submissions(text):
    """Keep the internal submission wait independent of callback delivery."""
    # Adapt UniXNU/NativeMetal 21deec45 to v59's existing condition and flags.
    # Both the handler and no-handler paths publish _submitDone under _waitCond.
    marker = """    [self waitUntilScheduled];
    return ([self status] != MTLCommandBufferStatusError);"""
    text = replace_once(text, marker, """    // The SPI promises submission. Public waitUntilScheduled still waits
    // for the scheduled handlers, including deferred surface notifications.
    [self _ensureSubmittedIfOnSubmitQueue];
    [_waitCond lock];
    while (!_submitDone) [_waitCond wait];
    [_waitCond unlock];
    return ([self status] != MTLCommandBufferStatusError);""")

    # The dictionary getter already allocates under the command-buffer lock.
    # Initialize each optional array at its sole insertion site under that lock.
    text = replace_once(text, "    cb->_userDictionary = [[NSMutableDictionary alloc] init];\n", "")
    for name, value in (("_scheduledHandlers", "copied"),
                        ("_completedHandlers", "copied"),
                        ("_presentedDrawables", "pending")):
        text = replace_once(text, f"    cb->{name} = [[NSMutableArray alloc] init];\n", "")
        insert = f"        [{name} addObject:{value}];"
        text = replace_once(text, insert,
                            f"        if (!{name}) {name} = [[NSMutableArray alloc] init];\n" + insert)

    # Reuse the strong device state already captured when the buffer was made.
    text = replace_once(text, "NMV2DeviceState *commitSt = nm_v2_state(_device);",
                        "NMV2DeviceState *commitSt = cb->_deviceState ?: nm_v2_state(_device);")
    marker = "    if (runInline) {\n        NMV2DeviceState *st = nm_v2_state(_device);"
    text = replace_once(text, marker, "    if (runInline) {\n        NMV2DeviceState *st = commitSt;")
    for following in ("    uint64_t submittedFence = 0;", "    if (st && st->_dev) {\n        uint8_t expected = 1u;"):
        text = replace_once(text, "    NMV2DeviceState *st = nm_v2_state(_device);\n" + following,
                            "    NMV2DeviceState *st = _deviceState ?: nm_v2_state(_device);\n" + following)
    return text


def replace_once(source, marker, replacement):
    if source.count(marker) != 1:
        raise ValueError(f"Metal 源码版本不匹配，未找到唯一位置 {marker[:70]!r}")
    return source.replace(marker, replacement, 1)


def prepare(source, output):
    if source.resolve() == output.resolve():
        raise ValueError("请使用独立输出目录")
    text = source.read_text()
    if "IOSurfaceIncrementUseCount(" in text:
        raise ValueError("前端已管理 IOSurface 使用计数，请先核对生命周期")
    text = order_surface_callbacks(text)
    text = streamline_submissions(text)
    marker = "    uintptr_t _retainedRecent[64];"
    text = replace_once(text, marker, marker + "\n    id _x1eVideoLease;\n    BOOL _x1eHasMultiPlane;\n    BOOL _x1eInlineSafeWaitsAtCommit;")
    marker = "    cb->_retainedRecent[idx] = p;\n    [cb->_retainedObjects addObject:obj];"
    text = replace_once(text, marker, """    cb->_retainedRecent[idx] = p;
    [cb->_retainedObjects addObject:obj];
    if (__builtin_expect(!cb->_x1eHasMultiPlane, 1)) {
        static Class const sTexCls = [NMV2Texture class];
        static Class const sBufCls = [NMV2Buffer class];
        const Class oCls = object_getClass(obj);
        IOSurfaceRef srf = nullptr;
        if (oCls == sTexCls) {
            __unsafe_unretained NMV2Texture *t = (NMV2Texture *)obj;
            for (unsigned d = 0; t && d < 8; ++d) {
                srf = t->_iosurface;
                if (!srf && t->_parentBuffer) srf = t->_parentBuffer->_iosurface;
                if (srf) break;
                t = t->_parentTexture;
            }
        } else if (oCls == sBufCls) {
            srf = ((NMV2Buffer *)obj)->_iosurface;
        }
        if (srf && IOSurfaceGetPlaneCount(srf) >= 2)
            cb->_x1eHasMultiPlane = YES;
    }""")
    marker = "static inline BOOL nm_v2_ws_ring0_only_enabled(void) {\n    static std::atomic<uint64_t> sLastNs{0ULL};\n    static std::atomic<uint32_t> sEn{1u};\n    const uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);"
    text = replace_once(text, marker, """static inline BOOL nm_v2_ws_ring0_only_enabled(void) {
    static std::atomic<uint64_t> sLastNs{0ULL};
    static std::atomic<uint32_t> sEn{1u};
    static thread_local uint32_t sTick = 0u;
    if ((sTick++ & 63u) != 0u && sLastNs.load(std::memory_order_relaxed) != 0ULL)
        return sEn.load(std::memory_order_relaxed) != 0u;
    const uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);""")
    marker = "static inline BOOL nm_v2_x1e_pass_ts_take_shot(void) {\n    if (!nm_v2_is_window_server_proc()) return NO;\n    static std::atomic<uint64_t> sLastNs{0ULL};\n    static std::atomic<int> sLastTok{0};\n    const uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);"
    text = replace_once(text, marker, """static inline BOOL nm_v2_x1e_pass_ts_take_shot(void) {
    if (!nm_v2_is_window_server_proc()) return NO;
    static std::atomic<uint64_t> sLastNs{0ULL};
    static std::atomic<int> sLastTok{0};
    static thread_local uint32_t sTick = 0u;
    if ((sTick++ & 63u) != 0u && sLastNs.load(std::memory_order_relaxed) != 0ULL)
        return NO;
    const uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);""")
    marker = "@implementation NMV2CommandBuffer\n"
    text = replace_once(text, marker, """
@interface X1EVideoLease : NSObject {
@public
    std::vector<IOSurfaceRef> surfaces;
}
@end

@implementation X1EVideoLease
- (void)dealloc {
    for (IOSurfaceRef surface : surfaces) {
        IOSurfaceDecrementUseCount(surface);
        CFRelease(surface);
    }
}
@end

static X1EVideoLease *x1e_video_lease(NSArray *objects) NS_RETURNS_RETAINED {
    static Class const textureClass = [NMV2Texture class];
    static Class const bufferClass = [NMV2Buffer class];
    X1EVideoLease *lease = nil;
    for (__unsafe_unretained id object in objects) {
        IOSurfaceRef surface = nullptr;
        const Class type = object_getClass(object);
        if (type == textureClass) {
            __unsafe_unretained NMV2Texture *texture = (NMV2Texture *)object;
            for (unsigned depth = 0; texture && depth < 8; ++depth) {
                surface = texture->_iosurface;
                if (!surface && texture->_parentBuffer) surface = texture->_parentBuffer->_iosurface;
                if (surface) break;
                texture = texture->_parentTexture;
            }
        } else if (type == bufferClass) {
            surface = ((NMV2Buffer *)object)->_iosurface;
        }
        if (!surface || IOSurfaceGetPlaneCount(surface) < 2) continue;
        if (!lease) lease = [X1EVideoLease new];
        if (!lease) break;
        auto &held = lease->surfaces;
        if (std::find(held.begin(), held.end(), surface) != held.end()) continue;
        held.push_back(surface);
        CFRetain(surface);
        IOSurfaceIncrementUseCount(surface);
    }
    return lease;
}

// 5.37: 异步影子写回登记表。每个尚未完成写回的影子 CB 登记其涉及 IOSurface 的“整面”范围；
// 后续 CB 在提交线程上若触及重叠范围（直接访问 / 影子根 / 影子 present），先等对应写回完成，
// 保持与 5.36 同步路径一致的可见性，并避免写回的 CPU cache scope 反过来等待后续 CB 的 lease。
struct X1EPendingShadowRetire {
    uint64_t id;
    std::vector<NMV2PhysRange> ranges;
};
static std::atomic<uint32_t> gX1EPendingRetireCount{0u};
static NSCondition *x1e_retire_cond(void) {
    static NSCondition *cond = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ cond = [[NSCondition alloc] init]; });
    return cond;
}
static std::vector<X1EPendingShadowRetire> &x1e_retire_list(void) {
    static std::vector<X1EPendingShadowRetire> *list = new std::vector<X1EPendingShadowRetire>();
    return *list;
}
static NMV2PhysRange x1e_whole_surface_range(NMV2IoSurfaceShadowRoot *r) {
    NMV2PhysRange w = r->_physRange;
    const uint64_t rel = w.relOffset;
    uint64_t total = rel + w.byteExtent;
    if (r->_iosurface) {
        const uint64_t alloc = (uint64_t)IOSurfaceGetAllocSize(r->_iosurface);
        if (alloc > total) total = alloc;
    }
    if (w.cpuBaseAddr != 0ULL && w.cpuBaseAddr >= rel) w.cpuBaseAddr -= rel;
    if (w.vmObjectId != 0ULL) {
        if (w.vmObjectOffset >= rel) w.vmObjectOffset -= rel;
        else w.vmObjectId = 0ULL;
    }
    w.relOffset = 0ULL;
    w.byteExtent = total;
    return w;
}
static uint64_t x1e_retire_register(std::vector<NMV2PhysRange> &&ranges) {
    static uint64_t sNextId = 0ULL;
    NSCondition *cond = x1e_retire_cond();
    [cond lock];
    const uint64_t rid = ++sNextId;
    x1e_retire_list().push_back(X1EPendingShadowRetire{rid, std::move(ranges)});
    gX1EPendingRetireCount.fetch_add(1u, std::memory_order_acq_rel);
    [cond unlock];
    return rid;
}
static void x1e_retire_unregister(uint64_t rid) {
    NSCondition *cond = x1e_retire_cond();
    [cond lock];
    auto &list = x1e_retire_list();
    for (size_t i = 0; i < list.size(); ++i) {
        if (list[i].id == rid) {
            list.erase(list.begin() + (ptrdiff_t)i);
            gX1EPendingRetireCount.fetch_sub(1u, std::memory_order_acq_rel);
            break;
        }
    }
    [cond broadcast];
    [cond unlock];
}
static void x1e_retire_wait_overlapping(const std::vector<NMV2PhysRange> &mine, BOOL waitAll) {
    if (!waitAll && mine.empty()) return;
    static std::atomic<uint64_t> sWaits{0ULL};
    NSCondition *cond = x1e_retire_cond();
    BOOL waited = NO;
    [cond lock];
    for (;;) {
        BOOL hit = NO;
        for (const X1EPendingShadowRetire &p : x1e_retire_list()) {
            if (waitAll) { hit = YES; break; }
            for (const NMV2PhysRange &a : p.ranges) {
                for (const NMV2PhysRange &b : mine) {
                    if (nm_v2_phys_ranges_may_overlap(a, b)) { hit = YES; break; }
                }
                if (hit) break;
            }
            if (hit) break;
        }
        if (!hit) break;
        waited = YES;
        [cond wait];
    }
    [cond unlock];
    if (waited) sWaits.fetch_add(1ULL, std::memory_order_relaxed);
}

// 5.37: 完成执行器上按 FIFO 等待异步写回；正常情况下写回在 GPU 完成后几毫秒内结束。
// 若 250 ms 内未完成（例如跨队列 CB 的 lease 需要排在本块之后的完成回调才能释放），
// 把本块重新排到执行器队尾让出，保证活性，绝不永久阻塞 rt-completion。
static std::atomic<uint64_t> gX1ERetireYields{0ULL};
static void x1e_complete_after_retire(NMV2DeviceState *st, dispatch_semaphore_t done, dispatch_block_t complete) {
    [st _dispatchCompletion:^{
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 250LL * NSEC_PER_MSEC)) != 0) {
            const uint64_t n = gX1ERetireYields.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
            if (n == 1ULL || (n & 63ULL) == 0ULL) {
                nm_v2_diag_logf("x1e async shadow retire: completion yield #%llu", (unsigned long long)n);
            }
            x1e_complete_after_retire(st, done, complete);
            return;
        }
        complete();
    }];
}

""" + marker)
    marker = "        auto collectEntries = [&](NSArray<NMV2ShadowSyncEntry *> *list) {"
    text = replace_once(text, marker, """
        if (protectVideo && _x1eHasMultiPlane && (_hasGpuCommands || _segments.count))
            _x1eVideoLease = x1e_video_lease(_retainedObjects);
""" + marker)
    marker = "    _commitRegState = 1u;\n    [_waitCond unlock];"
    text = replace_once(text, marker, marker + """
    static const bool protectVideo =
        access("/Library/GPUBundles/NativeAdrenoMetal.novideolease", F_OK) != 0;""")
    marker = "        _completing = YES;\n        _gpuEndTime = nowSec;"
    text = replace_once(text, marker, marker + """
        if (!fenceRetired && _x1eVideoLease)
            [_retainedObjects addObject:_x1eVideoLease];""")
    marker = "    // Signal encoded events whether or not the command buffer succeeded"
    text = replace_once(text, marker, "    _x1eVideoLease = nil;\n" + marker)

    # Inline fast-path for WindowServer CBs whose encodeWaitForEvent values are already signaled.
    # Evaluates event readiness BEFORE acquiring _queueCond to preserve strict lock hierarchy.
    marker = "    const BOOL hasDirectShadowOverlap = [cb _hasAnyDirectShadowOverlapForDeviceState:commitSt];\n"
    text = replace_once(text, marker, marker + """
    static const bool allowSatisfiedWaitInline =
        access("/Library/GPUBundles/NativeAdrenoMetal.noinlinewait", F_OK) != 0;
    BOOL cbInlineSafeWaits = NO;
    if (allowSatisfiedWaitInline && preferInline && !hasDirectShadowOverlap &&
        ![self _isOnSubmitQueue]) {
        BOOL hasCpuBlitSeg = NO;
        BOOL hasWaits = NO;
        NMV2_LOCK(cb) {
            hasWaits = cb->_hasEventWaits;
            for (NMV2CmdSegment *seg in cb->_segments) {
                if (seg && seg->_kind == kNMV2SegCpuBlit) {
                    hasCpuBlitSeg = YES;
                    break;
                }
            }
        }
        if (hasWaits && !hasCpuBlitSeg && !nm_v2_cb_has_unsatisfied_event_wait(cb)) {
            cbInlineSafeWaits = YES;
        }
    }
""")
    marker = "            cb->_hasShadowAtCommit = hasShadow;\n"
    text = replace_once(text, marker, marker + """            cb->_x1eInlineSafeWaitsAtCommit = (cbInlineSafeWaits && !hasShadow);
""")
    marker = "                    if (item->_waitFlagAtCommit || item->_hasSegmentsAtCommit || item->_hasShadowAtCommit) {"
    text = replace_once(text, marker, """                    const BOOL blockedByWork =
                        item->_hasShadowAtCommit ||
                        ((item->_waitFlagAtCommit || item->_hasSegmentsAtCommit) && !item->_x1eInlineSafeWaitsAtCommit);
                    if (blockedByWork) {""")

    # 5.37: 提交线程上的重叠守卫（见登记表注释）。只有触及仍在异步写回中的 IOSurface 的 CB 才等待。
    marker = "    // Share one monotonic wait budget across all segments + tail wait of this command buffer.\n"
    text = replace_once(text, marker, """    if (gX1EPendingRetireCount.load(std::memory_order_acquire) != 0u) {
        std::vector<NMV2PhysRange> x1eMine;
        BOOL x1eWaitAll = (tailDeferredUboCopies.count > 0);
        for (const NMV2DirectAccessRecord &d : tailDirectAccesses) x1eMine.push_back(d.range);
        for (NMV2ShadowSyncEntry *e in tailExplicitShadowSyncs) {
            if (e && e->_root) x1eMine.push_back(e->_root->_physRange);
        }
        for (NMV2CmdSegment *seg in segs) {
            if (!seg) continue;
            if (seg->_kind == kNMV2SegCpuBlit || seg->_deferredUboCopies.count > 0) x1eWaitAll = YES;
            for (const NMV2DirectAccessRecord &d : seg->_directAccesses) x1eMine.push_back(d.range);
            for (NMV2ShadowSyncEntry *e in seg->_shadowSyncs) {
                if (e && e->_root) x1eMine.push_back(e->_root->_physRange);
            }
        }
        NMV2_LOCK(self) {
            for (NMV2PendingPresent *p in _presentedDrawables) {
                if (!p || !p->_texture) continue;
                if (p->_texture->_iosurfaceShadowRoot) x1eMine.push_back(p->_texture->_iosurfaceShadowRoot->_physRange);
                if (p->_texture->_plane1ShadowRoot) x1eMine.push_back(p->_texture->_plane1ShadowRoot->_physRange);
            }
        }
        x1e_retire_wait_overlapping(x1eMine, x1eWaitAll);
    }
""" + marker)

    # 5.37: 影子根（非 64B 对齐 IOSurface）CB 的“等 GPU 完成 + 写回 + 释放预约”从串行提交线程挪到
    # 独立串行 retire 队列，提交线程不再阻塞在 nm_v2_wait_fence 上（5.36 采样中 rt-submit 18/83）。
    # 顺序保证：
    #   1) 完成回调仍在此刻按 FIFO 投递到 completion 执行器，回调里先等 retire 信号量，再 _completeWithWaitCode，
    #      所以 present / completedHandler / 事件信号的先后与原来一致，且全部发生在写回之后；
    #   2) 预约（_reserved）与直接访问 lease 一直持有到 retire 完成，后续触及同一影子根的 CB 在
    #      _acquireShadowReservationsForEntries 里等待（原有互斥语义），无关 CB 照常提交；
    #   3) retire 队列只等待 GPU fence 与 _shadowCond，不依赖提交线程或 completion 执行器，无环。
    # 零重启回退开关：/Library/GPUBundles/NativeAdrenoMetal.noasyncshadow
    marker = "    if (needSyncRetire) {\n        int32_t finalRc = commitRc;\n        BOOL allRetired = allSubmittedFencesRetired;\n"
    text = replace_once(text, marker, """    static const bool x1eAsyncShadowRetire =
        access("/Library/GPUBundles/NativeAdrenoMetal.noasyncshadow", F_OK) != 0;
    if (needSyncRetire && x1eAsyncShadowRetire && submittedFence != 0 && st && st->_dev &&
        st->_completionQueue) {
        static dispatch_queue_t sX1EShadowRetireQ = nil;
        static dispatch_once_t sX1EShadowRetireOnce;
        dispatch_once(&sX1EShadowRetireOnce, ^{
            dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
                DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
            sX1EShadowRetireQ = dispatch_queue_create("org.x1e.NativeAdrenoMetalV2.shadow-retire", attr);
        });
        static std::atomic<uint64_t> sX1EAsyncRetireCount{0ULL};
        const uint64_t asyncN = sX1EAsyncRetireCount.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
        if (asyncN == 1ULL || asyncN == 64ULL || (asyncN & 4095ULL) == 0ULL) {
            nm_v2_diag_logf("x1e async shadow retire #%llu fence=%llu resHeld=%d shadowPresent=%d",
                            (unsigned long long)asyncN, (unsigned long long)submittedFence,
                            (int)tailReservationsHeld, (int)hasShadowedPresent);
        }
        dispatch_semaphore_t retireDone = dispatch_semaphore_create(0);
        __block int32_t asyncFinalRc = commitRc;
        __block BOOL asyncAllRetired = allSubmittedFencesRetired;
        const uint64_t asyncFence = submittedFence;
        const uint64_t asyncDeadlineNs = sharedWaitDeadlineNs;
        const uint64_t asyncLeaseId = tailDirectLeaseId;
        const BOOL asyncResHeld = tailReservationsHeld;
        const BOOL asyncAllSegRetired = allSubmittedFencesRetired;
        const int32_t asyncCommitRc = commitRc;
        NSArray<NMV2ShadowSyncEntry *> *asyncTailSyncs = mergedTailShadowSyncs;
        NMV2DeviceState *asyncSt = st;
        std::vector<NMV2PhysRange> retireRanges;
        for (NMV2ShadowSyncEntry *e in mergedTailShadowSyncs) {
            if (e && e->_root) retireRanges.push_back(x1e_whole_surface_range(e->_root));
        }
        NMV2_LOCK(self) {
            for (NMV2PendingPresent *p in _presentedDrawables) {
                if (!p || !p->_texture) continue;
                if (p->_texture->_iosurfaceShadowRoot)
                    retireRanges.push_back(x1e_whole_surface_range(p->_texture->_iosurfaceShadowRoot));
                if (p->_texture->_plane1ShadowRoot)
                    retireRanges.push_back(x1e_whole_surface_range(p->_texture->_plane1ShadowRoot));
            }
        }
        const uint64_t retireId = x1e_retire_register(std::move(retireRanges));
        tailDirectLeaseId = 0ULL;
        tailReservationsHeld = NO;
        dispatch_async(sX1EShadowRetireQ, ^{
            int32_t finalRc = asyncCommitRc;
            BOOL allRetired = asyncAllSegRetired;
            if (asyncSt->_dev) {
                const uint64_t now = nm_v2_uptime_ns();
                const uint64_t left = (now < asyncDeadlineNs) ? (asyncDeadlineNs - now) : 1ULL;
                const int32_t wrc = nm_v2_wait_fence(asyncSt->_dev, asyncFence, left);
                const BOOL tailRetired = (wrc == NM_V2_OK);
                allRetired = (asyncAllSegRetired && tailRetired);
                finalRc = (wrc == NM_V2_ERR_TIMEOUT)
                    ? NM_V2_ERR_TIMEOUT
                    : ((asyncCommitRc != NM_V2_OK) ? asyncCommitRc : wrc);
            } else {
                allRetired = NO;
                finalRc = NM_V2_ERR_BACKEND;
            }
            if (asyncLeaseId != 0ULL) {
                [asyncSt _retireOrDeferDirectLease:asyncLeaseId
                                          waitCode:finalRc
                                      fenceRetired:allRetired
                                             fence:asyncFence];
            }
            if (asyncResHeld && asyncTailSyncs.count > 0) {
                NSError *wbErr = nil;
                const BOOL wbOk = [asyncSt _finalizeShadowEntriesAfterRetire:asyncTailSyncs
                                                                   commitOk:tailCommitOk
                                                               fenceRetired:allRetired
                                                                   outError:&wbErr];
                if (finalRc == NM_V2_OK && tailCommitOk && allRetired && !wbOk) {
                    finalRc = wbErr ? (int32_t)wbErr.code : NM_V2_ERR_BACKEND;
                    if (wbErr) {
                        NMV2_LOCK(self) {
                            if (!_error) _error = wbErr;
                        }
                    }
                }
            }
            NSArray<NMV2IoSurfaceShadowRoot *> *committedWrites = nil;
            uint64_t committedDirectWriteId = 0ULL;
            NMV2_LOCK(self) {
                committedWrites = _committedShadowWriteRoots;
                _committedShadowWriteRoots = nil;
                committedDirectWriteId = _committedDirectWriteId;
                _committedDirectWriteId = 0ULL;
            }
            if (committedWrites.count > 0 || committedDirectWriteId != 0ULL) {
                [asyncSt _finishCommittedShadowWrites:committedWrites
                               committedDirectWriteId:committedDirectWriteId];
            }
            asyncFinalRc = finalRc;
            asyncAllRetired = allRetired;
            x1e_retire_unregister(retireId);
            dispatch_semaphore_signal(retireDone);
        });
        x1e_complete_after_retire(st, retireDone, ^{
            [self _completeWithWaitCode:asyncFinalRc
                           fenceRetired:asyncAllRetired
                            deviceState:asyncSt
                        tailShadowSyncs:nil
                   tailReservationsHeld:NO
                           tailCommitOk:tailCommitOk
                      tailDirectLeaseId:0ULL];
        });
    } else if (needSyncRetire) {
        int32_t finalRc = commitRc;
        BOOL allRetired = allSubmittedFencesRetired;
""")
    mtlb_marker = """    if (st != NM_AIR_OK || !funcs || count == 0) {
        if (funcs) nm_air_metallib_free_functions(funcs);
        if (error) {
            *error = nm_make_error(NM_V2_ERR_UNSUPPORTED,
                                   [NSString stringWithFormat:@"nm_air_metallib_list_functions failed (status=%d)", (int)st]);
        }
        return nil;
    }
    NMV2Library *lib = [[NMV2Library alloc] init];
    lib->_device = (id<MTLDevice>)self;
    lib->_metallibData = compactData;
    lib->_functions = [[NSMutableDictionary alloc] initWithCapacity:count];
    for (uint32_t i = 0; i < count; ++i) {
        NSString *fnName = [NSString stringWithUTF8String:funcs[i].name];
        if (!fnName || fnName.length == 0) continue;
        NMV2Function *fn = [[NMV2Function alloc] init];
        fn->_device = (id<MTLDevice>)self;
        fn->_name = fnName;
        fn->_metallibData = lib->_metallibData;
        switch (funcs[i].stage) {
            case NM_AIR_STAGE_VERTEX:   fn->_functionType = MTLFunctionTypeVertex; break;
            case NM_AIR_STAGE_FRAGMENT: fn->_functionType = MTLFunctionTypeFragment; break;
            case NM_AIR_STAGE_COMPUTE:  fn->_functionType = MTLFunctionTypeKernel; break;
            default:                    fn->_functionType = MTLFunctionTypeVisible; break;
        }
        memcpy(fn->_bitCodeHash, funcs[i].sha256, 32);
        lib->_functions[fnName] = fn;
    }
    nm_air_metallib_free_functions(funcs);
    if (lib->_functions.count == 0) {
        if (error) *error = nm_make_error(NM_V2_ERR_UNSUPPORTED, @"metallib contained zero valid functions");
        return nil;
    }
    return lib;"""
    text = replace_once(text, mtlb_marker, """    if (st != NM_AIR_OK || (count > 0 && !funcs)) {
        if (funcs) nm_air_metallib_free_functions(funcs);
        if (error) {
            *error = nm_make_error(NM_V2_ERR_UNSUPPORTED,
                                   [NSString stringWithFormat:@"nm_air_metallib_list_functions failed (status=%d)", (int)st]);
        }
        return nil;
    }
    NMV2Library *lib = [[NMV2Library alloc] init];
    lib->_device = (id<MTLDevice>)self;
    lib->_metallibData = compactData;
    lib->_functions = [[NSMutableDictionary alloc] initWithCapacity:count];
    for (uint32_t i = 0; i < count; ++i) {
        NSString *fnName = [NSString stringWithUTF8String:funcs[i].name];
        if (!fnName || fnName.length == 0) continue;
        NMV2Function *fn = [[NMV2Function alloc] init];
        fn->_device = (id<MTLDevice>)self;
        fn->_name = fnName;
        fn->_metallibData = lib->_metallibData;
        switch (funcs[i].stage) {
            case NM_AIR_STAGE_VERTEX:   fn->_functionType = MTLFunctionTypeVertex; break;
            case NM_AIR_STAGE_FRAGMENT: fn->_functionType = MTLFunctionTypeFragment; break;
            case NM_AIR_STAGE_COMPUTE:  fn->_functionType = MTLFunctionTypeKernel; break;
            default:                    fn->_functionType = MTLFunctionTypeVisible; break;
        }
        memcpy(fn->_bitCodeHash, funcs[i].sha256, 32);
        lib->_functions[fnName] = fn;
    }
    if (funcs) nm_air_metallib_free_functions(funcs);
    return lib;""")
    dev_marker = "@implementation NativeAdrenoMetalDevice\n\n- (instancetype)initWithAcceleratorPort:(io_service_t)port {"
    text = replace_once(text, dev_marker, """#include "X1ENpuOffload.hpp"
static bool nm_v2_x1e_cmdbuf_clean(id cmdBuf) {
    if (!cmdBuf || ![cmdBuf isKindOfClass:[NMV2CommandBuffer class]]) return false;
    return !((NMV2CommandBuffer *)cmdBuf)->_hasGpuCommands;
}

@implementation NativeAdrenoMetalDevice

- (instancetype)initWithAcceleratorPort:(io_service_t)port {
    x1e_metal_npu::x1e_npu_offload_install_once(nm_v2_x1e_cmdbuf_clean);""")
    text = air_compiler_pool(text)
    output.write_text(text)

def air_compiler_pool(text):
    """Enable bounded parallel NmAirCompiler pool and deadlock-free VS || FS compilation."""
    text = replace_once(
        text,
        '#include "../../cpp/pm4-a740/include/pm4_a740/pm4_a740_cabi.h"\n#include <os/log.h>',
        '#include "../../cpp/pm4-a740/include/pm4_a740/pm4_a740_cabi.h"\n#include "X1EAirCompilerPool.hpp"\n#include <os/log.h>',
    )
    text = replace_once(
        text,
        "    NMV2Lock _airCompilerLock; // NMV2_AIR_COMPILER_LOCK: held for whole cold compiles, never with `_lock`",
        """#if !NM_V2_HAS_AIR_COMPILER
    NMV2Lock _airCompilerLock; // fallback lock when AIR compiler is compiled out
#endif""",
    )
    text = replace_once(
        text,
        """#if NM_V2_HAS_AIR_COMPILER
    NmAirCompiler *_airCompiler;
    uint64_t _airCompilerLastUseNs;       // guarded by NMV2_AIR_COMPILER_LOCK
    BOOL _airCompilerTeardownPending;     // guarded by NMV2_AIR_COMPILER_LOCK
#endif""",
        """#if NM_V2_HAS_AIR_COMPILER
    x1e_air_pool::AirCompilerPool<NmAirCompiler> _airCompilerPool;
#endif""",
    )
    text = replace_once(
        text,
        """// Serializes nm_air_compile() on the device's single NmAirCompiler. A cold compile takes tens to hundreds of
// milliseconds, so it holds its own lock rather than the device-state lock (`NMV2_LOCK(st)`), which every
// submit (`_diagSubmitCount`), pipeline-cache lookup and pooled transient-BO allocation also takes.
#define NMV2_AIR_COMPILER_LOCK(st) NMV2_LOCK_RAW((st)->_airCompilerLock)""",
        """#if NM_V2_HAS_AIR_COMPILER
// Lock-striped bounded pool of independent NmAirCompiler handles (default 4, env
// NATIVE_METAL_AIR_COMPILER_WORKERS=1..8). Cold compiles run outside both `_lock` and the
// pool mutex so concurrent pipeline creations and VS || FS stages overlap cleanly.
static inline uint32_t nm_v2_air_compiler_workers_from_env(void) {
    return x1e_air_pool::AirCompilerPool<NmAirCompiler>::parseWorkerCount(
        getenv("NATIVE_METAL_AIR_COMPILER_WORKERS"));
}
static bool nm_v2_air_pool_create_cb(uint32_t chipId, NmAirCompiler **outCompiler, void * /*ctx*/) {
    return nm_air_compiler_create(chipId, outCompiler) == NM_AIR_OK && (*outCompiler != nullptr);
}
static void nm_v2_air_pool_destroy_cb(NmAirCompiler *compiler, void * /*ctx*/) {
    if (compiler) nm_air_compiler_destroy(compiler);
}
#else
#define NMV2_AIR_COMPILER_LOCK(st) NMV2_LOCK_RAW((st)->_airCompilerLock)
#endif""",
    )
    text = replace_once(
        text,
        """#if NM_V2_HAS_AIR_COMPILER
    _airCompilerLastUseNs = 0ULL;
    _airCompilerTeardownPending = NO;
#endif""",
        """#if NM_V2_HAS_AIR_COMPILER
    (void)_airCompilerPool.init(nm_v2_air_compiler_workers_from_env(),
                                &nm_v2_air_pool_create_cb,
                                &nm_v2_air_pool_destroy_cb,
                                nullptr);
#endif""",
    )
    text = replace_once(
        text,
        """        BOOL destroyed = NO;
        uint64_t rearmDelayNs = 0ULL;
        NMV2_AIR_COMPILER_LOCK(strongSelf) {
            const uint64_t curNs = nm_v2_uptime_ns();
            const uint64_t lastNs = strongSelf->_airCompilerLastUseNs;
            if (strongSelf->_airCompiler && lastNs != 0ULL && curNs >= lastNs && (curNs - lastNs) < idleNs) {
                rearmDelayNs = idleNs - (curNs - lastNs);
            } else {
                if (strongSelf->_airCompiler) {
                    nm_air_compiler_destroy(strongSelf->_airCompiler);
                    strongSelf->_airCompiler = nullptr;
                    destroyed = YES;
                }
                strongSelf->_airCompilerTeardownPending = NO;
            }
        }
        if (rearmDelayNs > 0ULL) {
            [strongSelf _armAirCompilerTeardownWithDelayNs:rearmDelayNs];
            return;
        }
        if (destroyed) {
            malloc_zone_pressure_relief(nullptr, 0);
        }""",
        """        uint64_t rearmDelayNs = 0ULL;
        const uint32_t destroyed = strongSelf->_airCompilerPool.teardownIdle(
            nm_v2_uptime_ns(), idleNs, &rearmDelayNs);
        if (destroyed > 0u) {
            malloc_zone_pressure_relief(nullptr, 0);
        }
        if (rearmDelayNs > 0ULL) {
            [strongSelf _armAirCompilerTeardownWithDelayNs:rearmDelayNs];
        }""",
    )
    text = replace_once(
        text,
        """#if NM_V2_HAS_AIR_COMPILER
    if (_airCompiler) {
        nm_air_compiler_destroy(_airCompiler);
        _airCompiler = nullptr;
    }
#endif""",
        """#if NM_V2_HAS_AIR_COMPILER
    _airCompilerPool.shutdown();
#endif""",
    )
    text = replace_once(
        text,
        """// Bounded async shader/PSO compile helper: dispatches on the caller's QoS queue (capped at
// USER_INITIATED via nm_v2_async_compile_queue) while capping concurrent compilations to 3 so
// cold-start / AAA streaming compile storms never starve foreground render/submit threads.
static void nm_v2_dispatch_async_compile(dispatch_block_t block) {
    if (!block) return;
    static dispatch_semaphore_t sCompileSem = nil;
    static dispatch_once_t sOnce;
    dispatch_once(&sOnce, ^{
        sCompileSem = dispatch_semaphore_create(3);
    });""",
        """// Bounded async shader/PSO compile helper: dispatches on the caller's QoS queue (capped at
// USER_INITIATED via nm_v2_async_compile_queue) while capping concurrent compilations to 4 so
// all 4 AIR compiler pool slots stay fed without starving foreground render/submit threads.
static void nm_v2_dispatch_async_compile(dispatch_block_t block) {
    if (!block) return;
    static dispatch_semaphore_t sCompileSem = nil;
    static dispatch_once_t sOnce;
    dispatch_once(&sOnce, ^{
        sCompileSem = dispatch_semaphore_create(4);
    });""",
    )
    # Replace BOTH single-compiler acquire blocks in nm_v2_compile_air_function_ex (cached & non-cached #else)
    text = replace_once(
        text,
        """                BOOL needArmTeardown = NO;
                NMV2_AIR_COMPILER_LOCK(st) {
                    if (!st->_airCompiler) {
                        const uint32_t airChipId = st->_devInfo.chip_id ? st->_devInfo.chip_id : NM_AIR_CHIP_ADRENO_740;
                        (void)nm_air_compiler_create(airChipId, &st->_airCompiler);
                    }
                    if (st->_airCompiler) {
                        st->_airCompilerLastUseNs = nm_v2_uptime_ns();
                        ast = nm_air_compile(st->_airCompiler, &req, &compiled);
                        st->_airCompilerLastUseNs = nm_v2_uptime_ns();
                        if (!st->_airCompilerTeardownPending) {
                            st->_airCompilerTeardownPending = YES;
                            needArmTeardown = YES;
                        }
                    } else {
                        ast = NM_AIR_ERR_BACKEND_UNAVAILABLE;
                    }
                }""",
        """                bool needArmTeardown = false;
                const uint32_t airChipId = st->_devInfo.chip_id ? st->_devInfo.chip_id : NM_AIR_CHIP_ADRENO_740;
                auto airLease = st->_airCompilerPool.acquire(airChipId, nm_v2_uptime_ns());
                if (airLease.valid()) {
                    ast = nm_air_compile(airLease.compiler, &req, &compiled);
                    st->_airCompilerPool.release(airLease, nm_v2_uptime_ns(), &needArmTeardown);
                } else {
                    ast = NM_AIR_ERR_BACKEND_UNAVAILABLE;
                }""",
    )
    text = replace_once(
        text,
        """            BOOL needArmTeardown = NO;
            NMV2_AIR_COMPILER_LOCK(st) {
                if (!st->_airCompiler) {
                    const uint32_t airChipId = st->_devInfo.chip_id ? st->_devInfo.chip_id : NM_AIR_CHIP_ADRENO_740;
                    (void)nm_air_compiler_create(airChipId, &st->_airCompiler);
                }
                if (st->_airCompiler) {
                    st->_airCompilerLastUseNs = nm_v2_uptime_ns();
                    ast = nm_air_compile(st->_airCompiler, &req, &compiled);
                    st->_airCompilerLastUseNs = nm_v2_uptime_ns();
                    if (!st->_airCompilerTeardownPending) {
                        st->_airCompilerTeardownPending = YES;
                        needArmTeardown = YES;
                    }
                } else {
                    ast = NM_AIR_ERR_BACKEND_UNAVAILABLE;
                }
            }""",
        """            bool needArmTeardown = false;
            const uint32_t airChipId = st->_devInfo.chip_id ? st->_devInfo.chip_id : NM_AIR_CHIP_ADRENO_740;
            auto airLease = st->_airCompilerPool.acquire(airChipId, nm_v2_uptime_ns());
            if (airLease.valid()) {
                ast = nm_air_compile(airLease.compiler, &req, &compiled);
                st->_airCompilerPool.release(airLease, nm_v2_uptime_ns(), &needArmTeardown);
            } else {
                ast = NM_AIR_ERR_BACKEND_UNAVAILABLE;
            }""",
    )
    # Deadlock-free VS || FS compile overlap in newRenderPipelineStateWithDescriptor:
    text = replace_once(
        text,
        """    const BOOL vsHasAirSource = fnHasAirSource(vsFn);
    if (vsResolvedLinked.count > 0 && vsMissingLinked == 0 && vsHasAirSource) {
        NMV2Function *linkedVs = nm_v2_clone_function_for_compile(vsFn);
        if (!nm_v2_compile_air_function(st, linkedVs, nil, descriptor.vertexLinkedFunctions, error, vsPreloaded)) {
            nm_v2_diag_logf("newRenderPipelineState -> nil (vs linked compile failed vs=%s err=%s)",
                            vsFn->_name.UTF8String ?: "",
                            (error && *error) ? (*error).localizedDescription.UTF8String : "unknown");
            return nil;
        }
        vsFn = linkedVs;
    } else if (vsHasAirSource) {
        // P0-2: Always synchronize via nm_v2_compile_air_function fast-path on shared MTLFunctions.
        if (!nm_v2_compile_air_function(st, vsFn, nil, descriptor.vertexLinkedFunctions, error, vsPreloaded)) {
            nm_v2_oslog_err("newRenderPSO -> nil (vs compile failed vs=%s err=%s)",
                            vsFn->_name.UTF8String ?: "",
                            (error && *error) ? (*error).localizedDescription.UTF8String : "unknown");
            nm_v2_diag_logf("newRenderPipelineState -> nil (vs compile failed vs=%s err=%s)",
                            vsFn->_name.UTF8String ?: "",
                            (error && *error) ? (*error).localizedDescription.UTF8String : "unknown");
            return nil;
        }
    }
    if (!synthesizedEmptyDepthFs) {
        const BOOL fsHasAirSource = fnHasAirSource(fsFn);
        const uint32_t pipelineSamples = (uint32_t)nm_v2_effective_sample_count(descriptor.rasterSampleCount);
        const BOOL needSampleClone = (pipelineSamples == 2u || pipelineSamples == 4u);
        if (((fsResolvedLinked.count > 0 && fsMissingLinked == 0) || needSampleClone) && fsHasAirSource) {
            NMV2Function *specializedFs = nm_v2_clone_function_for_compile(fsFn);
            if (!nm_v2_compile_air_function_ex(st, specializedFs, nil, descriptor.fragmentLinkedFunctions,
                                               NO, YES, nullptr, error, pipelineSamples, fsPreloaded)) {
                nm_v2_diag_logf("newRenderPipelineState -> nil (fs linked/msaa compile failed fs=%s samp=%u err=%s)",
                                fsFn->_name.UTF8String ?: "", pipelineSamples,
                                (error && *error) ? (*error).localizedDescription.UTF8String : "unknown");
                return nil;
            }
            fsFn = specializedFs;
        } else if (fsHasAirSource) {
            if (!nm_v2_compile_air_function_ex(st, fsFn, nil, descriptor.fragmentLinkedFunctions,
                                               NO, YES, nullptr, error, 1u, fsPreloaded)) {
                nm_v2_oslog_err("newRenderPSO -> nil (fs compile failed fs=%s err=%s)",
                                fsFn->_name.UTF8String ?: "",
                                (error && *error) ? (*error).localizedDescription.UTF8String : "unknown");
                nm_v2_diag_logf("newRenderPipelineState -> nil (fs compile failed fs=%s err=%s)",
                                fsFn->_name.UTF8String ?: "",
                                (error && *error) ? (*error).localizedDescription.UTF8String : "unknown");
                return nil;
            }
        }
    }""",
        """    const BOOL vsHasAirSource = fnHasAirSource(vsFn);
    const BOOL vsNeedLinkedClone = (vsResolvedLinked.count > 0 && vsMissingLinked == 0);
    const BOOL fsHasAirSource = (!synthesizedEmptyDepthFs) ? fnHasAirSource(fsFn) : NO;
    const uint32_t pipelineSamples = (!synthesizedEmptyDepthFs)
        ? (uint32_t)nm_v2_effective_sample_count(descriptor.rasterSampleCount)
        : 1u;
    const BOOL needSampleClone = (!synthesizedEmptyDepthFs) && (pipelineSamples == 2u || pipelineSamples == 4u);
    const BOOL fsNeedSpecialClone = (!synthesizedEmptyDepthFs) &&
        ((fsResolvedLinked.count > 0 && fsMissingLinked == 0) || needSampleClone);

    auto fnNeedsColdCompile = [](NMV2Function *fn, BOOL needsClone) -> BOOL {
        if (!fn) return NO;
        if (needsClone) return YES;
        BOOL alreadyCompiled = NO;
        NMV2_LOCK(fn) {
            alreadyCompiled = (fn->_hasAirCompiled && fn->_ir3Bytecode && fn->_ir3Bytecode.length > 0);
        }
        return !alreadyCompiled;
    };

    BOOL stagesCompiled = NO;
    if (vsHasAirSource && fsHasAirSource &&
        st->_airCompilerPool.maxWorkers() > 1u &&
        fnNeedsColdCompile(vsFn, vsNeedLinkedClone) &&
        fnNeedsColdCompile(fsFn, fsNeedSpecialClone)) {
        NMV2Function *vsTarget = vsNeedLinkedClone ? nm_v2_clone_function_for_compile(vsFn) : vsFn;
        NMV2Function *fsTarget = fsNeedSpecialClone ? nm_v2_clone_function_for_compile(fsFn) : fsFn;
        if (vsTarget != fsTarget) {
            const uint32_t fsSamples = fsNeedSpecialClone ? pipelineSamples : 1u;
            MTLLinkedFunctions *fsLinked = descriptor.fragmentLinkedFunctions;
            __block BOOL fsOk = NO;
            __block NSError *fsErr = nil;
            dispatch_group_t grp = dispatch_group_create();
            // Dispatch FS directly onto nm_v2_async_compile_queue() (NEVER via sCompileSem) so
            // overlapping VS || FS inside bounded async PSO compiles is strictly deadlock-free.
            dispatch_group_async(grp, nm_v2_async_compile_queue(), ^{
                @autoreleasepool {
                    NSError *localErr = nil;
                    fsOk = nm_v2_compile_air_function_ex(st, fsTarget, nil, fsLinked,
                                                         NO, YES, nullptr, &localErr, fsSamples, fsPreloaded);
                    fsErr = localErr;
                }
            });
            NSError *vsErr = nil;
            const BOOL vsOk = nm_v2_compile_air_function(st, vsTarget, nil, descriptor.vertexLinkedFunctions,
                                                         &vsErr, vsPreloaded);
            dispatch_group_wait(grp, DISPATCH_TIME_FOREVER);
            if (!vsOk) {
                if (error) *error = vsErr;
                if (vsNeedLinkedClone) {
                    nm_v2_diag_logf("newRenderPipelineState -> nil (vs linked compile failed vs=%s err=%s)",
                                    vsFn->_name.UTF8String ?: "",
                                    vsErr ? vsErr.localizedDescription.UTF8String : "unknown");
                } else {
                    nm_v2_oslog_err("newRenderPSO -> nil (vs compile failed vs=%s err=%s)",
                                    vsFn->_name.UTF8String ?: "",
                                    vsErr ? vsErr.localizedDescription.UTF8String : "unknown");
                    nm_v2_diag_logf("newRenderPipelineState -> nil (vs compile failed vs=%s err=%s)",
                                    vsFn->_name.UTF8String ?: "",
                                    vsErr ? vsErr.localizedDescription.UTF8String : "unknown");
                }
                return nil;
            }
            if (!fsOk) {
                if (error) *error = fsErr;
                if (fsNeedSpecialClone) {
                    nm_v2_diag_logf("newRenderPipelineState -> nil (fs linked/msaa compile failed fs=%s samp=%u err=%s)",
                                    fsFn->_name.UTF8String ?: "", pipelineSamples,
                                    fsErr ? fsErr.localizedDescription.UTF8String : "unknown");
                } else {
                    nm_v2_oslog_err("newRenderPSO -> nil (fs compile failed fs=%s err=%s)",
                                    fsFn->_name.UTF8String ?: "",
                                    fsErr ? fsErr.localizedDescription.UTF8String : "unknown");
                    nm_v2_diag_logf("newRenderPipelineState -> nil (fs compile failed fs=%s err=%s)",
                                    fsFn->_name.UTF8String ?: "",
                                    fsErr ? fsErr.localizedDescription.UTF8String : "unknown");
                }
                return nil;
            }
            vsFn = vsTarget;
            fsFn = fsTarget;
            stagesCompiled = YES;
        }
    }

    if (!stagesCompiled) {
        if (vsNeedLinkedClone && vsHasAirSource) {
            NMV2Function *linkedVs = nm_v2_clone_function_for_compile(vsFn);
            if (!nm_v2_compile_air_function(st, linkedVs, nil, descriptor.vertexLinkedFunctions, error, vsPreloaded)) {
                nm_v2_diag_logf("newRenderPipelineState -> nil (vs linked compile failed vs=%s err=%s)",
                                vsFn->_name.UTF8String ?: "",
                                (error && *error) ? (*error).localizedDescription.UTF8String : "unknown");
                return nil;
            }
            vsFn = linkedVs;
        } else if (vsHasAirSource) {
            // P0-2: Always synchronize via nm_v2_compile_air_function fast-path on shared MTLFunctions.
            if (!nm_v2_compile_air_function(st, vsFn, nil, descriptor.vertexLinkedFunctions, error, vsPreloaded)) {
                nm_v2_oslog_err("newRenderPSO -> nil (vs compile failed vs=%s err=%s)",
                                vsFn->_name.UTF8String ?: "",
                                (error && *error) ? (*error).localizedDescription.UTF8String : "unknown");
                nm_v2_diag_logf("newRenderPipelineState -> nil (vs compile failed vs=%s err=%s)",
                                vsFn->_name.UTF8String ?: "",
                                (error && *error) ? (*error).localizedDescription.UTF8String : "unknown");
                return nil;
            }
        }
        if (!synthesizedEmptyDepthFs) {
            if (fsNeedSpecialClone && fsHasAirSource) {
                NMV2Function *specializedFs = nm_v2_clone_function_for_compile(fsFn);
                if (!nm_v2_compile_air_function_ex(st, specializedFs, nil, descriptor.fragmentLinkedFunctions,
                                                   NO, YES, nullptr, error, pipelineSamples, fsPreloaded)) {
                    nm_v2_diag_logf("newRenderPipelineState -> nil (fs linked/msaa compile failed fs=%s samp=%u err=%s)",
                                    fsFn->_name.UTF8String ?: "", pipelineSamples,
                                    (error && *error) ? (*error).localizedDescription.UTF8String : "unknown");
                    return nil;
                }
                fsFn = specializedFs;
            } else if (fsHasAirSource) {
                if (!nm_v2_compile_air_function_ex(st, fsFn, nil, descriptor.fragmentLinkedFunctions,
                                                   NO, YES, nullptr, error, 1u, fsPreloaded)) {
                    nm_v2_oslog_err("newRenderPSO -> nil (fs compile failed fs=%s err=%s)",
                                    fsFn->_name.UTF8String ?: "",
                                    (error && *error) ? (*error).localizedDescription.UTF8String : "unknown");
                    nm_v2_diag_logf("newRenderPipelineState -> nil (fs compile failed fs=%s err=%s)",
                                    fsFn->_name.UTF8String ?: "",
                                    (error && *error) ? (*error).localizedDescription.UTF8String : "unknown");
                    return nil;
                }
            }
        }
    }""",
    )
    # NM_V2_HOST_TEST helpers
    text = replace_once(
        text,
        """    NMV2_AIR_COMPILER_LOCK(st) {
        if (acquired) acquired();
        usleep(holdUs);
    }""",
        """#if NM_V2_HAS_AIR_COMPILER
    st->_airCompilerPool.holdAllSlots([&]() {
        if (acquired) acquired();
        usleep(holdUs);
    });
#else
    NMV2_AIR_COMPILER_LOCK(st) {
        if (acquired) acquired();
        usleep(holdUs);
    }
#endif""",
    )
    text = replace_once(
        text,
        """#if NM_V2_HAS_AIR_COMPILER
    BOOL alive = NO;
    NMV2_AIR_COMPILER_LOCK(st) {
        alive = (st->_airCompiler != nullptr);
    }
    return alive;
#else""",
        """#if NM_V2_HAS_AIR_COMPILER
    return st->_airCompilerPool.hasAnyAlive() ? YES : NO;
#else""",
    )
    text = replace_once(
        text,
        """#if NM_V2_HAS_AIR_COMPILER
    BOOL alive = NO;
    BOOL needArmTeardown = NO;
    NMV2_AIR_COMPILER_LOCK(st) {
        if (!st->_airCompiler) {
            const uint32_t airChipId = st->_devInfo.chip_id ? st->_devInfo.chip_id : NM_AIR_CHIP_ADRENO_740;
            (void)nm_air_compiler_create(airChipId, &st->_airCompiler);
        }
        if (st->_airCompiler) {
            st->_airCompilerLastUseNs = nm_v2_uptime_ns();
            if (!st->_airCompilerTeardownPending) {
                st->_airCompilerTeardownPending = YES;
                needArmTeardown = YES;
            }
            alive = YES;
        }
    }
    if (needArmTeardown) {
        [st _armAirCompilerTeardownWithDelayNs:nm_v2_air_compiler_idle_teardown_ns()];
    }
    return alive;
#else""",
        """#if NM_V2_HAS_AIR_COMPILER
    bool needArmTeardown = false;
    const uint32_t airChipId = st->_devInfo.chip_id ? st->_devInfo.chip_id : NM_AIR_CHIP_ADRENO_740;
    const bool alive = st->_airCompilerPool.touch(airChipId, nm_v2_uptime_ns(), &needArmTeardown);
    if (needArmTeardown) {
        [st _armAirCompilerTeardownWithDelayNs:nm_v2_air_compiler_idle_teardown_ns()];
    }
    return alive ? YES : NO;
#else""",
    )
    return text


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    prepare(args.source, args.output)
