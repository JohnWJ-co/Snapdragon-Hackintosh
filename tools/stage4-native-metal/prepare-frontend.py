"""为独立构建生成带有视频帧生命周期保护的 Metal 前端。"""

import argparse
from pathlib import Path


def dynamic_threadgroup_source(text):
    # Keep one TLS definition in the bundle. Scope restores nested compiles.
    prefix = """#include "X1EThreadgroup.hpp"
namespace x1e_tg {
Request *&current() {
    static thread_local Request *slot = nullptr;
    return slot;
}
}
"""
    cache = "    NSMutableDictionary<NSString *, id> *_tpgSpecCache;"
    text = replace_once(text, cache, """    BOOL _exactTgLayout;
    NSCache<NSData *, id> *_tgVariants;
""" + cache)
    # The v59 disk and seed keys have no dynamic layout field.
    text = replace_once(text, "if (!captureDebug && (cacheDir || airPack || sysCacheDir || seedPack || seedDir)) {",
                        "if (!x1e_tg::current() && !captureDebug && (cacheDir || airPack || sysCacheDir || seedPack || seedDir)) {")
    text = replace_once(text, "hasAirSource && (hasLocalOverride || globalAddrBufferMask != 0u || uboSpecCount > 0u ||",
                        "hasAirSource && (x1e_tg::current() || hasLocalOverride || globalAddrBufferMask != 0u || uboSpecCount > 0u ||")
    text = replace_once(text, "!hasLocalOverride && globalAddrBufferMask == 0u && uboSpecCount == 0u &&",
                        "!x1e_tg::current() && !hasLocalOverride && globalAddrBufferMask == 0u && uboSpecCount == 0u &&")
    update = "        CC_SHA256_Update(&lctx, layoutWords, (CC_LONG)sizeof(layoutWords));"
    text = replace_once(text, update, update + """
        if (auto *request = x1e_tg::current())
            CC_SHA256_Update(&lctx, &request->layout, (CC_LONG)sizeof(request->layout));""")
    text = replace_once(text, "    pso->_isTpgSpecialized = hasLocalOverride;",
                        """    pso->_exactTgLayout = x1e_tg::current() && x1e_tg::current()->applied;
    pso->_isTpgSpecialized = hasLocalOverride;""")
    text = replace_once(text, "        if (_pipeline->_dynTgSlotCount >= 1u) {",
                        "        if (!_pipeline->_exactTgLayout && _pipeline->_dynTgSlotCount >= 1u) {")
    emit = "    if (_lastEmittedComputePso != targetPipe) {"
    text = replace_once(text, emit, """    if (targetPipe && targetPipe->_hasBindingReflection && targetPipe->_dynTgSlotCount > 1u) {
        static_assert(kNMV2MaxComputeBufferSlots == x1e_tg::slots);
        x1e_tg::Key key{};
        uint32_t sum = 0;
        const auto plan = x1e_tg::plan(targetPipe->_dynTgSlots, targetPipe->_dynTgSlotCount,
                                       _threadgroupMemLengths, targetPipe->_sharedSizeBytes,
                                       key.layout, sum);
        if (plan == x1e_tg::Plan::Invalid) {
            NMV2_LOCK(_cmdBuf) {
                if (!_cmdBuf->_error)
                    _cmdBuf->_error = nm_make_error(NM_V2_ERR_INVALID_ARG, @"invalid dynamic threadgroup allocation");
            }
            return;
        }
        if (plan == x1e_tg::Plan::Exact) {
            key.dims[0] = (uint32_t)threadsPerThreadgroup.width;
            key.dims[1] = (uint32_t)threadsPerThreadgroup.height;
            key.dims[2] = (uint32_t)threadsPerThreadgroup.depth;
            key.globalMask = wantGaMask;
            NSData *cacheKey = [NSData dataWithBytes:&key length:sizeof(key)];
            NSCache<NSData *, id> *cache = nil;
            NMV2_LOCK(origPipe) {
                if (!origPipe->_tgVariants) {
                    origPipe->_tgVariants = [NSCache new];
                    origPipe->_tgVariants.countLimit = 16;
                }
                cache = origPipe->_tgVariants;
            }
            NMV2ComputePipelineState *variant = [cache objectForKey:cacheKey];
            if (!variant) {
                NSError *err = nil;
                x1e_tg::Request request{key.layout, false};
                {
                    x1e_tg::Scope scope(request);
                    variant = (NMV2ComputePipelineState *)[(NMV2DeviceMethods *)origPipe->_device
                        _newComputePipelineStateWithFunction:origPipe->_function
                        linkedFunctions:origPipe->_linkedFunctionsDescriptor preloadedLibraries:nil
                        label:origPipe->_label localSizeOverride:key.dims globalAddrBufferMask:wantGaMask
                        uboSpecCount:0u uboSpecSlots:nullptr uboSpecOffsets:nullptr uboSpecValues:nullptr error:&err];
                }
                if (!variant || !variant->_exactTgLayout || variant->_sharedSizeBytes < sum ||
                    variant->_sharedSizeBytes > x1e_tg::limit) {
                    NMV2_LOCK(_cmdBuf) {
                        if (!_cmdBuf->_error)
                            _cmdBuf->_error = err ?: nm_make_error(NM_V2_ERR_INVALID_ARG,
                                                                  @"cannot construct threadgroup memory layout");
                    }
                    return;
                }
                [cache setObject:variant forKey:cacheKey];
            }
            targetPipe = variant;
        }
    }
""" + emit)
    return prefix + text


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
            !_hasEventWaits && !waits.count) {
            // A direct writer can also notify its consumer from this very
            // command buffer. Arm only the private callback/completion pair.
            // Neither worker waits for a Metal event or a client callback.
            if (_pendingEventSignals.count) {
                if (_writesDirectSurface && _scheduledHandlers.count && !st->_useRealtimeExecutors &&
                    !_error && allSubmittedFencesRetired && !hasShadowedPresent && !mergedTailShadowSyncs.count) {
                    for (NMV2PendingEventOp *op in _pendingEventSignals) {
                        if (op && [op->_event isKindOfClass:[NMV2SharedEvent class]]) {
                            callbackFence = submittedFence;
                            x1e_surface::arm(&_surfaceWait);
                            break;
                        }
                    }
                }
            } else if (!_scheduledHandlers.count && _writesDirectSurface) {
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
                ? x1e_surface::wait(&self->_surfaceWait,
                    self->_deviceState == state && self->_fenceValue == producer,
                    nm_v2_fence_wait_timeout_ns(), [&](uint64_t budget) {
                        return nm_v2_wait_fence(state->_dev, producer, budget);
                    })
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


def wait_for_cg_surface_writes(text):
    """Finish CoreGraphics' accelerated IOSurface writes before the CPU can map them.

    QuartzCore's CG contexts only commit and call -waitUntilScheduled; ImageIO
    then calls IOSurfaceLock and reads the pixels. On Apple GPUs that lock waits
    for the GPU, through the accelerator's IOSurfaceDeviceCache. This driver
    does not register one, so the lock returns early and exports lose whatever
    the GPU has not drawn yet. Wait here instead, for that one caller only:
    WindowServer, on-screen drawables and an app's own command buffers keep the
    normal meaning of -waitUntilScheduled. X1E_CG_SURFACE_WAIT=0 turns it off.
    """
    marker = "    BOOL _writesDirectSurface;\n"
    text = replace_once(text, marker, marker + "    BOOL _x1eWritesSurface; // set before _commitRegState becomes 2\n")
    marker = "    if (explicitWrites.count > 0 || !writeRanges.empty()) {\n"
    text = replace_once(text, marker, """    BOOL x1eWritesSurface = explicitWrites.count > 0;
    for (const NMV2PhysRange &r : writeRanges)
        if (r.iosurfaceId || r.fallbackSurfPtr) x1eWritesSurface = YES;
""" + marker)
    text = replace_once(text, """    [_waitCond lock];
    _commitRegState = 2u;
""", """    [_waitCond lock];
    _x1eWritesSurface = x1eWritesSurface;
    _commitRegState = 2u;
""")
    text = replace_once(text, "- (void)waitUntilScheduled {\n", """static bool x1e_cg_surface_wait_caller(const void *pc) {
    static const char *opt = getenv("X1E_CG_SURFACE_WAIT");
    if ((opt && *opt == '0') || nm_v2_is_window_server_proc()) return false;
    Dl_info info;
    return dladdr(pc, &info) && info.dli_fname &&
           strstr(info.dli_fname, "/QuartzCore.framework/") != nullptr;
}
- (void)waitUntilScheduled {
    const void *x1eCaller = __builtin_extract_return_addr(__builtin_return_address(0));
""")
    return replace_once(text, """        if ((reentrant || onPresentQ) ? _submitDone : _scheduledHandlersDone) {
            break;
        }
        [_waitCond wait];
    }
    [_waitCond unlock];
}
- (void)waitUntilCompleted {
""", """        if ((reentrant || onPresentQ) ? _submitDone : _scheduledHandlersDone) {
            x1eFinish = _x1eWritesSurface && !reentrant && !onPresentQ;
            break;
        }
        [_waitCond wait];
    }
    [_waitCond unlock];
    if (x1eFinish && x1e_cg_surface_wait_caller(x1eCaller)) [self waitUntilCompleted];
}
- (void)waitUntilCompleted {
""").replace("""(__bridge void *)st);
    [_waitCond lock];
    for (;;) {
        const BOOL reentrant = [self _isOccupyingCallbackQueueLocked];
        if ((reentrant || onPresentQ) ? _submitDone : _scheduledHandlersDone) {
            x1eFinish""", """(__bridge void *)st);
    BOOL x1eFinish = NO;
    [_waitCond lock];
    for (;;) {
        const BOOL reentrant = [self _isOccupyingCallbackQueueLocked];
        if ((reentrant || onPresentQ) ? _submitDone : _scheduledHandlersDone) {
            x1eFinish""")


def replace_once(source, marker, replacement):
    if source.count(marker) != 1:
        raise ValueError(f"Metal 源码版本不匹配，未找到唯一位置 {marker[:70]!r}")
    return source.replace(marker, replacement, 1)


def compute_mip_writes(text):
    # v59 has no mip descriptor packing. Adapt the texture-view path from
    # UniXNU/NativeMetal 24d1597, without changing ordinary or graphics slices.
    text = '#include "X1EMipWrite.hpp"\n' + text
    limit = "static constexpr uint32_t kNMV2MaxTextureSlots = 128;"
    text = replace_once(text, limit, limit + """
static_assert(kNMV2MaxTextureSlots == x1e_mip::textures);
static_assert(NM_A740_BINDLESS_SLOT_COUNT == x1e_mip::slot(2));
static_assert(NM_A740_SLOT_TEXTURE_BASE == 32);
static_assert(NM_A740_SLOT_ARGBUF_BASE >= x1e_mip::first + x1e_mip::levels);
static_assert(NM_A740_BINDLESS_ARGBUF_SLOT_COUNT == x1e_mip::afterTier1);""")
    pack = "- (BOOL)_packA740Descriptor:(uint32_t[16])outDwords"
    text = replace_once(text, pack + ";", pack + ";\n"
                        "- (BOOL)_packA740DescriptorForMipLevel:(uint32_t)mipLevel outDwords:(uint32_t[16])outDwords;")
    text = replace_once(text, pack + " {", """- (BOOL)_packA740DescriptorForMipLevel:(uint32_t)mipLevel outDwords:(uint32_t[16])outDwords {
    if (!outDwords || !_desc || _res.gpu_va == 0) return NO;
    const uint32_t totalMips = _hwDescMips ? _hwDescMips : (uint32_t)(_desc.mipmapLevelCount ? _desc.mipmapLevelCount : 1);
    if (mipLevel >= totalMips) return NO;
    if (mipLevel == 0u) {
        return [self _packA740Descriptor:outDwords];
    }
    const uint32_t mipW = (_desc.width >> mipLevel) ? (uint32_t)(_desc.width >> mipLevel) : 1u;
    const uint32_t mipH = (_desc.height >> mipLevel) ? (uint32_t)(_desc.height >> mipLevel) : 1u;
    const uint32_t hwSamples = nm_v2_tex_hw_sample_count(self);
    NmA740TextureDescParams p{};
    p.width = mipW;
    p.height = mipH;
    p.depth_or_layers =
        (_desc.textureType == MTLTextureType3D)
            ? (uint32_t)((_desc.depth >> mipLevel) ? (_desc.depth >> mipLevel) : 1u)
            : (uint32_t)nm_v2_total_slices_for_desc(_desc);
    p.mip_levels = 1u;
    p.sample_count = hwSamples;
    p.pixel_format = _nmPixelFormat ? _nmPixelFormat : nm_v2_map_mtl_pixel_format((uint64_t)_desc.pixelFormat);
    p.layout = _layout;
    p.tex_type = nm_v2_map_tex_type(_desc.textureType);
    if (hwSamples == 1u && p.tex_type == NM_A740_TEX_2D_MS) {
        p.tex_type = NM_A740_TEX_2D;
    }
    p.chroma_midpoint_x = 1;
    p.chroma_midpoint_y = 1;
    if (_hasMipLayout) {
        const uint32_t absLevel = (uint32_t)_baseMipLevel + mipLevel;
        if (_baseMipLevel >= _mipLayout.mip_levels || absLevel >= _mipLayout.mip_levels) {
            return NO;
        }
        const uint64_t lvlDelta =
            (uint64_t)_mipLayout.level_offset[absLevel] - (uint64_t)_mipLayout.level_offset[_baseMipLevel];
        p.gpu_va = _res.gpu_va + lvlDelta;
        p.stride_bytes = _mipLayout.level_pitch[absLevel];
        p.array_pitch_bytes =
            (_desc.textureType == MTLTextureType3D && _mipLayout.level_size[absLevel] > 0u && p.depth_or_layers > 0u)
                ? (uint32_t)(_mipLayout.level_size[absLevel] / (uint64_t)p.depth_or_layers)
                : _mipLayout.layer_size_bytes;
    } else {
        return NO;
    }
    return nm_a740_pack_texture_descriptor_ex(&p, _swizzle, 0.0f, outDwords) == NM_EMIT_OK;
}

""" + pack + " {")

    # Function, specialized clone, threadgroup variant, compute pipeline.
    for anchor, extra in (
        ("    BOOL _usesBufferVaTable;", "    x1e_mip::Layout _mipWrites;"),
        ("    fn->_usesBufferVaTable = src->_usesBufferVaTable;", "    fn->_mipWrites = src->_mipWrites;"),
    ):
        if text.count(anchor) != 2:
            raise ValueError(f"Expected two mip layout sites for {anchor}")
        text = text.replace(anchor, anchor + "\n" + extra)
    anchor = "    pso->_usesBufferVaTable = fn->_usesBufferVaTable;"
    text = replace_once(text, anchor, anchor + "\n    pso->_mipWrites = fn->_mipWrites;")

    # Validate the reflection before publishing a compiler or cache result.
    anchor = "        if (fn->_hasAirCompiled) {\n            if (!fn->_airCompiledOwner) nm_air_shader_free(&fn->_airCompiled);"
    text = replace_once(text, anchor, """        x1e_mip::Layout mipWrites{};
        const auto &reflection = compiled.reflection;
        for (uint32_t i = 0; i < reflection.binding_count && reflection.bindings; ++i) {
            const NmAirBinding &b = reflection.bindings[i];
            if (b.kind != x1e_mip::binding) continue;
            if (reflection.stage != NM_AIR_STAGE_COMPUTE || b.desc_set != 0 ||
                b.access != NM_AIR_ACCESS_WRITE ||
                !mipWrites.append(b.metal_index, b.desc_slot, b.buffer_size)) {
                nm_air_shader_free(&compiled);
                if (error) *error = nm_make_error(NM_V2_ERR_UNSUPPORTED, @"invalid compute mip table");
                return NO;
            }
        }

""" + anchor)
    anchor = "        fn->_usesBufferVaTable = NO;"
    text = replace_once(text, anchor, anchor + "\n        fn->_mipWrites = mipWrites;")
    anchor = "            if (b.desc_slot >= NM_A740_SLOT_ARGBUF_BASE) {"
    text = replace_once(text, anchor, """            if (b.kind == x1e_mip::binding) {
                if (b.metal_index < 64u) fn->_rwTexSlotMaskLo |= (1ULL << b.metal_index);
                else fn->_rwTexSlotMaskHi |= (1ULL << (b.metal_index - 64u));
                continue;
            }
""" + anchor)

    # Equal masks can describe different first-use orders.
    anchor = "        CC_SHA256_Update(&ctx, rwTexMasks, (CC_LONG)sizeof(rwTexMasks));"
    text = replace_once(text, anchor, anchor + """
        if (fn->_mipWrites.count) {
            CC_SHA256_Update(&ctx, fn->_mipWrites.base, (CC_LONG)sizeof(fn->_mipWrites.base));
        }""")
    for pipe in ("pso", "targetPipe"):
        anchor = f"_lastCsBindlessPso->_usesBufferVaTable != {pipe}->_usesBufferVaTable ||"
        indent = "        " if pipe == "pso" else "            "
        text = replace_once(text, anchor, anchor + "\n" + indent +
                            f"!_lastCsBindlessPso->_mipWrites.matches({pipe}->_mipWrites) ||")
    anchor = "        (void)nm_v2_cb_desc_arena_slice_fast(_cmdBuf, csPoolBytes, &descPool, &descPoolOff);"
    text = replace_once(text, anchor, """        if (_pipeline->_mipWrites.count) {
            csPoolBytes = std::max(csPoolBytes, (size_t)_pipeline->_mipWrites.end() * NM_A740_BINDLESS_DESC_BYTES);
        }
""" + anchor)
    anchor = "            BOOL texWritable = !_pipeline->_hasBindingReflection"
    return replace_once(text, anchor, """            const uint32_t baseSlot = _pipeline->_mipWrites.base[t];
            if (baseSlot) {
                const uint32_t mips = tex->_hwDescMips ? tex->_hwDescMips : (uint32_t)tex->_desc.mipmapLevelCount;
                if (!mips || (size_t)(baseSlot + x1e_mip::levels) * NM_A740_BINDLESS_DESC_BYTES > csPoolBytes) {
                    NMV2_LOCK(_cmdBuf) {
                        _cmdBuf->_error = nm_make_error(NM_V2_ERR_BACKEND, @"invalid compute mip table bounds");
                    }
                    return NO;
                }
                for (uint32_t m = 0; m < x1e_mip::levels; ++m) {
                    if (m >= mips) {
                        memcpy(slotPtr(baseSlot + m), slotPtr(baseSlot + mips - 1u), NM_A740_BINDLESS_DESC_BYTES);
                    } else if (![tex _packA740DescriptorForMipLevel:m outDwords:slotPtr(baseSlot + m)]) {
                        NMV2_LOCK(_cmdBuf) {
                            _cmdBuf->_error = nm_make_error(NM_V2_ERR_BACKEND,
                                [NSString stringWithFormat:@"cannot pack texture %u mip %u", t, m]);
                        }
                        return NO;
                    }
                }
            }
""" + anchor)


def prepare(source, output):
    if source.resolve() == output.resolve():
        raise ValueError("请使用独立输出目录")
    text = source.read_text()
    if "IOSurfaceIncrementUseCount(" in text:
        raise ValueError("前端已管理 IOSurface 使用计数，请先核对生命周期")
    text = order_surface_callbacks(text)
    text = streamline_submissions(text)
    text = wait_for_cg_surface_writes(text)
    marker = "    uintptr_t _retainedRecent[64];"
    text = replace_once(text, marker, marker + "\n    id _x1eVideoLease;\n    BOOL _x1eHasMultiPlane;\n    BOOL _x1eInlineSafeWaitsAtCommit;")
    fused_marker = "    cb->_retainedRecent[idx] = p;\n    [cb->_retainedObjects addObject:obj];\n    nm_v2_cb_note_gpu_use_obj(cb, obj);"
    if fused_marker in text:
        text = replace_once(text, fused_marker, """    cb->_retainedRecent[idx] = p;
    [cb->_retainedObjects addObject:obj];
    {
        static Class const sTexCls = [NMV2Texture class];
        static Class const sBufCls = [NMV2Buffer class];
        static Class const sHeapCls = [NMV2Heap class];
        const Class oCls = object_getClass(obj);
        std::atomic<uint32_t> *gpuUseCounter = nullptr;
        IOSurfaceRef srf = nullptr;
        if (oCls == sTexCls) {
            __unsafe_unretained NMV2Texture *rootT = (NMV2Texture *)obj;
            for (unsigned d = 0u; d < 16u; ++d) {
                if (!srf) {
                    srf = rootT->_iosurface;
                    if (!srf && rootT->_parentBuffer) srf = rootT->_parentBuffer->_iosurface;
                }
                if (!rootT->_parentTexture) break;
                rootT = rootT->_parentTexture;
            }
            gpuUseCounter = rootT->_parentBuffer ? &rootT->_parentBuffer->_gpuUses : &rootT->_gpuUses;
        } else if (oCls == sBufCls) {
            __unsafe_unretained NMV2Buffer *b = (NMV2Buffer *)obj;
            srf = b->_iosurface;
            gpuUseCounter = &b->_gpuUses;
        } else if (oCls == sHeapCls) {
            gpuUseCounter = &((NMV2Heap *)obj)->_gpuUses;
        }
        if (gpuUseCounter && __builtin_expect(!cb->_gpuUsesBegun, 1)) {
            if (__builtin_expect(cb->_gpuUsesInlineCount < kNMV2GpuUsesInlineCap, 1)) {
                cb->_gpuUsesInline[cb->_gpuUsesInlineCount++] = gpuUseCounter;
            } else {
                cb->_gpuUsesOverflow.push_back(gpuUseCounter);
            }
        }
        if (__builtin_expect(!cb->_x1eHasMultiPlane && srf && IOSurfaceGetPlaneCount(srf) >= 2, 0))
            cb->_x1eHasMultiPlane = YES;
    }""")
    else:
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
        if (!funcs[i].name || !funcs[i].name[0]) continue;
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
        if (!funcs[i].name || !funcs[i].name[0]) continue;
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
    text = sandbox_cache_and_ro_pcm(text)
    text = air_compiler_pool(text)
    text = dynamic_threadgroup_source(text)
    text = compute_mip_writes(text)
    text = approximate_bicubic_with_linear(text)
    text = accept_library_paths_without_scheme(text)
    text = fix_gl_mipmap_and_target_arch(text)
    text = upgrade_gl_bgfx_compat(text)
    # Last, so that nm_x1e_boot_arg_set is defined.
    text += '\n#include "X1EFreeWakeup.hpp"\n'
    output.write_text(text)

def sandbox_cache_and_ro_pcm(text):
    """Enable sandbox-safe Metal pack shader cache, persistent 16 MiB worker, and shared RO-PCM."""
    text = replace_once(
        text,
        '#include "../../cpp/pm4-a740/include/pm4_a740/pm4_a740_cabi.h"\n#include <os/log.h>',
        '#include "../../cpp/pm4-a740/include/pm4_a740/pm4_a740_cabi.h"\n#include "X1EMetalPackCache.hpp"\n#include <os/log.h>',
    )
    text = replace_once(
        text,
        """#if __has_include("../../cpp/air-to-nir/include/air_to_nir/air_cache_cabi.h")
#define NM_V2_HAS_AIR_CACHE 1
#include "../../cpp/air-to-nir/include/air_to_nir/air_cache_cabi.h"
#else""",
        """#if __has_include("air_to_nir/air_cache_cabi.h")
#define NM_V2_HAS_AIR_CACHE 1
#include "air_to_nir/air_cache_cabi.h"
#elif __has_include("../../cpp/air-to-nir/include/air_to_nir/air_cache_cabi.h")
#define NM_V2_HAS_AIR_CACHE 1
#include "../../cpp/air-to-nir/include/air_to_nir/air_cache_cabi.h"
#else""",
    )

    old_start = "#if NM_V2_HAS_AIR_CACHE\nstatic const char *nm_v2_air_cache_dir(void) {"
    old_end = """    return sCacheEnabled ? sCacheDir : nullptr;
}

// Read-only kernel-mounted cross-process system AIR shader cache"""
    i0 = text.index(old_start)
    i1 = text.index(old_end, i0) + len("    return sCacheEnabled ? sCacheDir : nullptr;\n}")
    new_cache_selector = """#if NM_V2_HAS_AIR_CACHE || NM_V2_HAS_AIR_COMPILER || defined(NM_V2_HOST_TEST)
static os_log_t nm_v2_os_log(void);

static const std::string &nm_v2_kern_osversion(void) {
    static std::string *sVer = nullptr;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        sVer = new std::string();
        char buf[128]{};
        size_t len = sizeof(buf) - 1u;
        if (sysctlbyname("kern.osversion", buf, &len, nullptr, 0) == 0 && len > 0u) {
            buf[len] = '\\0';
            sVer->assign(buf);
        } else {
            *sVer = "unknown";
        }
    });
    return *sVer;
}

static const x1e_metal_cache::CacheTarget &nm_v2_select_cache_target(void) {
    static x1e_metal_cache::CacheTarget *sTarget = nullptr;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        sTarget = new x1e_metal_cache::CacheTarget();
        x1e_metal_cache::CacheEnvInputs in{};
        const char *disableEnv = getenv("NATIVE_METAL_DISABLE_DISK_CACHE");
        in.disable_disk_cache = (disableEnv && disableEnv[0] == '1');
        const char *disableRoPcmEnv = getenv("NATIVE_METAL_DISABLE_RO_PCM");
        in.disable_ro_pcm = (disableRoPcmEnv && disableRoPcmEnv[0] == '1');
        const char *dirEnv = getenv("NATIVE_METAL_CACHE_DIR");
        if (dirEnv && dirEnv[0] != '\\0') {
            in.explicit_cache_dir.assign(dirEnv);
        }
        in.euid = geteuid();
        in.uid = getuid();
        in.pid = static_cast<unsigned long>(getpid());
        in.os_version = nm_v2_kern_osversion();

        char darwinCacheBuf[1024] = {0};
        const size_t dcLen = confstr(_CS_DARWIN_USER_CACHE_DIR, darwinCacheBuf, sizeof(darwinCacheBuf));
        if (dcLen > 1 && dcLen <= sizeof(darwinCacheBuf) && darwinCacheBuf[0] != '\\0') {
            in.darwin_cache_dir.assign(darwinCacheBuf);
        }
        NSString *userCaches =
            NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES).firstObject;
        if (userCaches && userCaches.length > 0 && userCaches.fileSystemRepresentation) {
            in.user_caches_dir.assign(userCaches.fileSystemRepresentation);
        }
        NSString *tmp = NSTemporaryDirectory();
        if (tmp && tmp.length > 0 && tmp.fileSystemRepresentation) {
            in.tmp_dir.assign(tmp.fileSystemRepresentation);
        }

        NSBundle *mainBundle = [NSBundle mainBundle];
        NSString *mainBid = mainBundle.bundleIdentifier;
        if (mainBid && mainBid.length > 0 && mainBid.UTF8String) {
            in.main_bundle_id.assign(mainBid.UTF8String);
        }
        NSString *bundlePath = mainBundle.bundlePath;
        if (bundlePath && bundlePath.length > 0 && bundlePath.fileSystemRepresentation) {
            const std::string outerApp =
                x1e_metal_cache::find_outermost_app_bundle_path(bundlePath.fileSystemRepresentation);
            if (!outerApp.empty()) {
                const std::string plistPath = x1e_metal_cache::join_path(outerApp, "Contents/Info.plist");
                NSString *nsPlistPath = [NSString stringWithUTF8String:plistPath.c_str()];
                if (nsPlistPath.length > 0) {
                    NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:nsPlistPath];
                    id outerBid = [info isKindOfClass:[NSDictionary class]] ? info[@"CFBundleIdentifier"] : nil;
                    if ([outerBid isKindOfClass:[NSString class]] && ((NSString *)outerBid).length > 0 &&
                        ((NSString *)outerBid).UTF8String) {
                        in.enclosing_bundle_id.assign(((NSString *)outerBid).UTF8String);
                    }
                }
            }
        }
        if (in.enclosing_bundle_id.empty() && !in.main_bundle_id.empty()) {
            in.enclosing_bundle_id = x1e_metal_cache::derive_enclosing_bundle_id_fallback(in.main_bundle_id);
        }

        *sTarget = x1e_metal_cache::select_cache_target(in);

        const std::string dirLog = (sTarget->mode == x1e_metal_cache::CacheMode::MetalPack)
            ? sTarget->pack_dir
            : (sTarget->air_dir.empty() ? std::string("none") : sTarget->air_dir);
        const std::string mslLog = (sTarget->mode == x1e_metal_cache::CacheMode::MetalPack)
            ? x1e_metal_cache::join_path(sTarget->pack_dir, "libraries0")
            : (sTarget->msl_dir.empty() ? std::string("none") : sTarget->msl_dir);
        const std::string pcmLog = sTarget->pcm_dir.empty() ? std::string("none") : sTarget->pcm_dir;
        const std::string roPcmLog = sTarget->ro_pcm_dir.empty() ? std::string("none") : sTarget->ro_pcm_dir;
        os_log(nm_v2_os_log(),
               "nmv2-cache-init mode=%{public}s dir=%{public}s msl=%{public}s pcm=%{public}s ropcm=%{public}s err=%d",
               sTarget->mode_name(), dirLog.c_str(), mslLog.c_str(), pcmLog.c_str(), roPcmLog.c_str(), sTarget->last_err);
    });
    return *sTarget;
}

static x1e_metal_cache::MetalPackStore *nm_v2_air_pack_store(void) {
    static x1e_metal_cache::MetalPackStore *sStore = nullptr;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const auto &t = nm_v2_select_cache_target();
        if (t.mode == x1e_metal_cache::CacheMode::MetalPack && !t.pack_dir.empty()) {
            sStore = new x1e_metal_cache::MetalPackStore(t.pack_dir, "functions0", /*read_only=*/false);
        }
    });
    return sStore;
}

static x1e_metal_cache::MetalPackStore *nm_v2_msl_pack_store(void) {
    static x1e_metal_cache::MetalPackStore *sStore = nullptr;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const auto &t = nm_v2_select_cache_target();
        if (t.mode == x1e_metal_cache::CacheMode::MetalPack && !t.pack_dir.empty()) {
            sStore = new x1e_metal_cache::MetalPackStore(t.pack_dir, "libraries0", /*read_only=*/false);
        }
    });
    return sStore;
}

static x1e_metal_cache::MetalPackStore *nm_v2_sys_msl_seed_store(void) {
    static x1e_metal_cache::MetalPackStore *sStore = nullptr;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const auto &t = nm_v2_select_cache_target();
        if (t.mode != x1e_metal_cache::CacheMode::Disabled && !t.sys_msl_seed.empty()) {
            sStore = new x1e_metal_cache::MetalPackStore(t.sys_msl_seed, "libraries0", /*read_only=*/true);
        }
    });
    return sStore;
}
#endif

#if NM_V2_HAS_AIR_CACHE
static const char *nm_v2_air_cache_dir(void) {
    const auto &t = nm_v2_select_cache_target();
    return t.air_dir.empty() ? nullptr : t.air_dir.c_str();
}"""
    text = text[:i0] + new_cache_selector + text[i1:]

    # Raise default AIR compiler idle teardown from 10s to 60s
    text = replace_once(
        text,
        """static inline uint64_t nm_v2_air_compiler_idle_teardown_ns(void) {
    const char *env = getenv("NATIVE_METAL_AIR_COMPILER_IDLE_MS");
    if (env && env[0] != '\\0') {
        char *endp = nullptr;
        unsigned long long ms = strtoull(env, &endp, 10);
        if (endp && endp != env && ms >= 10ULL && ms <= 600000ULL) {
            return ms * 1000ULL * 1000ULL;
        }
    }
    return 10000ULL * 1000ULL * 1000ULL;
}""",
        """static inline uint64_t nm_v2_air_compiler_idle_teardown_ns(void) {
    const char *env = getenv("NATIVE_METAL_AIR_COMPILER_IDLE_MS");
    if (env && env[0] != '\\0') {
        char *endp = nullptr;
        unsigned long long ms = strtoull(env, &endp, 10);
        if (endp && endp != env && ms >= 10ULL && ms <= 600000ULL) {
            return ms * 1000ULL * 1000ULL;
        }
    }
    return 60000ULL * 1000ULL * 1000ULL;
}""",
    )

    # Wire MetalPackStore lookup & store in nm_v2_compile_air_function_ex
    text = replace_once(
        text,
        """#if NM_V2_HAS_AIR_CACHE
        const char *cacheDir = nm_v2_air_cache_dir();
        const char *sysCacheDir = nm_v2_system_air_cache_dir();""",
        """#if NM_V2_HAS_AIR_CACHE
        const char *cacheDir = nm_v2_air_cache_dir();
        x1e_metal_cache::MetalPackStore *airPack = nm_v2_air_pack_store();
        const char *sysCacheDir = nm_v2_system_air_cache_dir();""",
    )
    text = replace_once(
        text,
        """        if (!captureDebug && (cacheDir || sysCacheDir || seedPack || seedDir)) {
            if (nm_air_cache_compute_key(cacheChipId, &req, &cacheKey) == NM_AIR_OK) {
                haveKey = true;
            }
        }
        if (haveKey && cacheDir) {""",
        """        if (!captureDebug && (cacheDir || airPack || sysCacheDir || seedPack || seedDir)) {
            if (nm_air_cache_compute_key(cacheChipId, &req, &cacheKey) == NM_AIR_OK) {
                haveKey = true;
            }
        }
        if (haveKey && airPack) {
            std::vector<uint8_t> blob;
            if (airPack->load(cacheKey.bytes, blob)) {
                if (nm_air_cache_decode_blob(blob.data(), blob.size(), cacheChipId, &cacheKey, &compiled) == NM_AIR_CACHE_HIT) {
                    ast = NM_AIR_OK;
                    cacheHit = true;
                    sAirCacheWritableHits.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        }
        if (!cacheHit && haveKey && cacheDir) {""",
    )
    text = replace_once(
        text,
        """                if (ast == NM_AIR_OK && haveKey && cacheDir) {
                    // Persist cold-compiled shaders into writable cacheDir only (never touch read-only seedDir).
                    (void)nm_air_cache_store(cacheDir, &cacheKey, &compiled);
                }""",
        """                if (ast == NM_AIR_OK && haveKey) {
                    if (airPack) {
                        uint8_t *blob = nullptr;
                        size_t blobSize = 0;
                        if (nm_air_cache_encode_blob(&cacheKey, &compiled, &blob, &blobSize) == NM_AIR_CACHE_STORED &&
                            blob && blobSize > 0) {
                            (void)airPack->store(cacheKey.bytes, blob, blobSize);
                            free(blob);
                        }
                    } else if (cacheDir) {
                        // Persist cold-compiled shaders into writable cacheDir only (never touch read-only seedDir).
                        (void)nm_air_cache_store(cacheDir, &cacheKey, &compiled);
                    }
                }""",
    )

    # Persistent reusable 16 MiB stack worker (zero per-call pthread_create, zero __cxa_atexit)
    text = replace_once(
        text,
        """static void *nm_v2_run_block_on_thread(void *block) {
    @autoreleasepool {
        ((__bridge void (^)(void))block)();
    }
    return nullptr;
}

static void nm_v2_on_large_stack(void (^body)(void)) {
    pthread_attr_t attr;
    pthread_t thread;
    if (pthread_attr_init(&attr) != 0) {
        body();
        return;
    }
    const bool made = (pthread_attr_setstacksize(&attr, 16u << 20) == 0) &&
                      (pthread_create(&thread, &attr, nm_v2_run_block_on_thread, (__bridge void *)body) == 0);
    pthread_attr_destroy(&attr);
    if (made) pthread_join(thread, nullptr);
    else body();
}""",
        """static x1e_metal_cache::LargeStackWorker sLargeStackWorker = X1E_LARGE_STACK_WORKER_INIT;

static void nm_v2_run_block_on_worker(void *block) {
    @autoreleasepool {
        ((__bridge void (^)(void))block)();
    }
}

static void nm_v2_on_large_stack(void (^body)(void)) {
    if (!body) return;
    x1e_metal_cache::large_stack_worker_run(&sLargeStackWorker,
                                            nm_v2_run_block_on_worker,
                                            (__bridge void *)body,
                                            16u << 20);
}""",
    )

    # MSL compile args: writable pcm_dir -> read-only shared ro_pcm_dir -> omit -fmodules-cache-path=
    text = replace_once(
        text,
        "static NSString *nm_v2_msl_compile_args(MTLCompileOptions *options, NSString **outCacheKeyArgs) {",
        """static NSString *nm_v2_msl_compile_args_ex(MTLCompileOptions *options,
                                           NSString **outCacheKeyArgs,
                                           BOOL allowRoPcm,
                                           BOOL *outUsedRoPcm) {
    if (outUsedRoPcm) *outUsedRoPcm = NO;""",
    )
    text = replace_once(
        text,
        """    NSString *modCacheDir = [NSTemporaryDirectory() stringByAppendingPathComponent:@"nm-v2-msl-modules"];
    [args addObject:nm_v2_msl_quote_arg([@"-fmodules-cache-path=" stringByAppendingString:modCacheDir])];
    return [args componentsJoinedByString:@" "];
}
#endif

#if NM_V2_HAS_AIR_COMPILER || defined(NM_V2_HOST_TEST)
static const std::string &nm_v2_kern_osversion(void) {
    static std::string sVer;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        char buf[128]{};
        size_t len = sizeof(buf) - 1u;
        if (sysctlbyname("kern.osversion", buf, &len, nullptr, 0) == 0 && len > 0u) {
            buf[len] = '\\0';
            sVer.assign(buf);
        } else {
            sVer = "unknown";
        }
    });
    return sVer;
}""",
        """    const auto &cacheTarget = nm_v2_select_cache_target();
    if (!cacheTarget.pcm_dir.empty()) {
        NSString *modCacheDir = [NSString stringWithUTF8String:cacheTarget.pcm_dir.c_str()];
        if (modCacheDir.length > 0) {
            [args addObject:nm_v2_msl_quote_arg([@"-fmodules-cache-path=" stringByAppendingString:modCacheDir])];
        }
    } else if (allowRoPcm && !cacheTarget.ro_pcm_dir.empty()) {
        NSString *roModDir = [NSString stringWithUTF8String:cacheTarget.ro_pcm_dir.c_str()];
        if (roModDir.length > 0) {
            [args addObject:nm_v2_msl_quote_arg([@"-fmodules-cache-path=" stringByAppendingString:roModDir])];
            if (outUsedRoPcm) *outUsedRoPcm = YES;
        }
    }
    return [args componentsJoinedByString:@" "];
}

static NSString *nm_v2_msl_compile_args(MTLCompileOptions *options, NSString **outCacheKeyArgs) {
    return nm_v2_msl_compile_args_ex(options, outCacheKeyArgs, YES, nullptr);
}
#endif

#if NM_V2_HAS_AIR_COMPILER || defined(NM_V2_HOST_TEST)
// Lightweight read-only discovery of MTLCompiler.framework path (zero dlopen on warm cache hits).
static const std::string &nm_v2_mtlcompiler_path(void) {
    static std::string *sPath = nullptr;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        static const char kFramework[] = "/System/Library/PrivateFrameworks/MTLCompiler.framework";
        static const char kPrefix[] = "/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/";
        std::string found;
        for (uint32_t i = 0, n = _dyld_image_count(); i < n && found.empty(); ++i) {
            const char *imgName = _dyld_get_image_name(i);
            const char *slash = imgName ? strrchr(imgName, '/') : nullptr;
            if (!imgName || !strstr(imgName, "/Metal.framework/") || !slash || strcmp(slash, "/Metal") != 0) continue;
            unsigned long size = 0;
            const char *strings = (const char *)getsectiondata(
                (const struct mach_header_64 *)_dyld_get_image_header(i), "__TEXT", "__cstring", &size);
            for (unsigned long at = 0; strings && at + sizeof(kPrefix) < size;) {
                const char *text = strings + at;
                const size_t len = strnlen(text, size - at);
                if (strncmp(text, kPrefix, sizeof(kPrefix) - 1) == 0 &&
                    len > sizeof(kPrefix) && strcmp(text + len - 12, "/MTLCompiler") == 0) {
                    found.assign(text, len);
                    break;
                }
                at += len + 1;
            }
        }
        if (found.empty() && access((std::string(kFramework) + "/Versions/Current/MTLCompiler").c_str(), R_OK) == 0) {
            found = std::string(kFramework) + "/Versions/Current/MTLCompiler";
        }
        if (found.empty()) {
            unsigned long highest = 0;
            NSArray<NSString *> *entries = [[NSFileManager defaultManager]
                contentsOfDirectoryAtPath:[@(kFramework) stringByAppendingString:@"/Versions"] error:nil];
            for (NSString *entry in entries) {
                const unsigned long ver = strtoul(entry.UTF8String, nullptr, 10);
                if (ver > highest && [entry isEqualToString:[NSString stringWithFormat:@"%lu", ver]]) {
                    highest = ver;
                }
            }
            if (highest > 0) {
                found = std::string(kFramework) + "/Versions/" + std::to_string(highest) + "/MTLCompiler";
            }
        }
        if (found.empty()) {
            found = std::string(kFramework) + "/MTLCompiler";
        }
        sPath = new std::string(std::move(found));
    });
    return *sPath;
}""",
    )

    # MSL cache key + path using X1EMetalPackCache Sha256 & CacheTarget
    text = replace_once(
        text,
        """static NSString *nm_v2_msl_cache_path(NSString *cacheKeyArgs, NSData *sourceUtf8) {
    NSString *tmpDir = NSTemporaryDirectory();
    if (!tmpDir || tmpDir.length == 0 || !sourceUtf8) return nil;
    NSString *cacheDir = [tmpDir stringByAppendingPathComponent:@"nm-v2-msl-cache"];
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    static const char kTag[] = "nm-v2-msl-v2\\0";
    CC_SHA256_Update(&ctx, kTag, (CC_LONG)sizeof(kTag));
    const std::string &osVer = nm_v2_kern_osversion();
    CC_SHA256_Update(&ctx, osVer.c_str(), (CC_LONG)(osVer.size() + 1u));
    if (cacheKeyArgs) {
        const char *a = cacheKeyArgs.UTF8String;
        if (a) CC_SHA256_Update(&ctx, a, (CC_LONG)(strlen(a) + 1));
    }
    CC_SHA256_Update(&ctx, sourceUtf8.bytes, (CC_LONG)sourceUtf8.length);
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    char hex[CC_SHA256_DIGEST_LENGTH * 2 + 1];
    static const char kHex[] = "0123456789abcdef";
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) {
        hex[i * 2] = kHex[digest[i] >> 4];
        hex[i * 2 + 1] = kHex[digest[i] & 0xF];
    }
    hex[CC_SHA256_DIGEST_LENGTH * 2] = '\\0';
    return [cacheDir stringByAppendingPathComponent:[NSString stringWithFormat:@"%s.mtlb", hex]];
}""",
        """static BOOL nm_v2_msl_cache_key(NSString *cacheKeyArgs, NSData *sourceUtf8, uint8_t outDigest[32]) {
    if (!sourceUtf8 || !outDigest) return NO;
    x1e_metal_cache::Sha256 ctx;
    static const char kTag[] = "nm-v2-msl-v3";
    ctx.update(kTag, sizeof(kTag)); // includes NUL
    const std::string &osVer = nm_v2_kern_osversion();
    ctx.update(osVer.c_str(), osVer.size() + 1u);
    const std::string &mtlPath = nm_v2_mtlcompiler_path();
    ctx.update(mtlPath.c_str(), mtlPath.size() + 1u);
    if (cacheKeyArgs) {
        const char *a = cacheKeyArgs.UTF8String;
        if (a) ctx.update(a, strlen(a) + 1u);
    } else {
        const char zero = '\\0';
        ctx.update(&zero, 1u);
    }
    ctx.update(sourceUtf8.bytes, (size_t)sourceUtf8.length);
    ctx.final(outDigest);
    return YES;
}

static NSString *nm_v2_msl_cache_path(NSString *cacheKeyArgs, NSData *sourceUtf8) {
    if (!sourceUtf8) return nil;
    const auto &t = nm_v2_select_cache_target();
    if (t.msl_dir.empty()) return nil;
    uint8_t digest[32]{};
    if (!nm_v2_msl_cache_key(cacheKeyArgs, sourceUtf8, digest)) return nil;
    char hex[65]{};
    x1e_metal_cache::bytes_to_hex32(digest, hex);
    NSString *cacheDir = [NSString stringWithUTF8String:t.msl_dir.c_str()];
    if (!cacheDir || cacheDir.length == 0) return nil;
    return [cacheDir stringByAppendingPathComponent:[NSString stringWithFormat:@"%s.mtlb", hex]];
}""",
    )

    # Wire MSL pack cache + sysMslSeed + 1-shot RO-PCM retry fallback in newLibraryWithSource:
    text = replace_once(
        text,
        """        NSString *cacheKeyArgs = nil;
        NSString *compileArgs = nm_v2_msl_compile_args(options, &cacheKeyArgs);
        NSString *cachePath = nm_v2_msl_cache_path(cacheKeyArgs, srcUtf8);
        if (cachePath.length > 0) {
            // Read non-mmapped from writable TMPDIR to avoid SIGBUS on concurrent replacement.
            NSData *cached = [NSData dataWithContentsOfFile:cachePath options:0 error:nil];
            if (cached) {
                NSError *cacheErr = nil;
                id<MTLLibrary> cachedLib = (cached.length >= 4u && memcmp(cached.bytes, "MTLB", 4) == 0)
                    ? [self _newLibraryFromMetallibNSData:cached error:&cacheErr]
                    : nil;
                if (cachedLib) {
                    if ([cachedLib isKindOfClass:[NMV2Library class]]) {
                        nm_v2_library_adopt_compile_options((NMV2Library *)cachedLib, options);
                    }
                    return cachedLib;
                }
                // Evict corrupt/truncated/poisoned cache entry and fall through to cold compile once.
                (void)unlink(cachePath.UTF8String);
            }
        }
        NSString *warnings = nil;
        NSString *failure = nil;
        const char *optStr = compileArgs.UTF8String ?: "";
        const uint64_t sourceBytes = ((uint64_t)srcUtf8.length + 1ULL + 3ULL) & ~3ULL;
        const uint64_t optionBytes = (uint64_t)strlen(optStr) + 1ULL;
        std::vector<uint8_t> req((size_t)(16ULL + sourceBytes + optionBytes), 0u);
        memcpy(req.data(), &sourceBytes, 8);
        memcpy(req.data() + 8, &optionBytes, 8);
        memcpy(req.data() + 16, srcUtf8.bytes, srcUtf8.length);
        memcpy(req.data() + 16 + sourceBytes, optStr, (size_t)optionBytes);
        NSData *metallib = nm_v2_mtlcompiler_codegen(13u, req, &warnings, &failure);
        if (metallib && metallib.length >= 4u) {
            id<MTLLibrary> lib = [self _newLibraryFromMetallibNSData:metallib error:error];
            if (lib) {
                if ([lib isKindOfClass:[NMV2Library class]]) {
                    nm_v2_library_adopt_compile_options((NMV2Library *)lib, options);
                }
                if (warnings.length > 0) {
                    nm_v2_diag_logf("newLibraryWithSource warnings (in-process MTLCompiler): %.240s",
                                    warnings.UTF8String ?: "");
                }
                // Publish to disk cache strictly AFTER _newLibraryFromMetallibNSData: validates.
                if (memcmp(metallib.bytes, "MTLB", 4) == 0 && cachePath.length > 0) {
                    NSString *dir = [cachePath stringByDeletingLastPathComponent];
                    [[NSFileManager defaultManager] createDirectoryAtPath:dir
                                              withIntermediateDirectories:YES
                                                               attributes:nil
                                                                    error:nil];
                    NSString *tmpFile = [NSString stringWithFormat:@"%@.tmp.%d.%u",
                                         cachePath, (int)getpid(), arc4random()];
                    if ([metallib writeToFile:tmpFile atomically:NO]) {
                        if (rename(tmpFile.UTF8String, cachePath.UTF8String) != 0) {
                            unlink(tmpFile.UTF8String);
                        }
                    }
                }
                return lib;
            }""",
        """        NSString *cacheKeyArgs = nil;
        BOOL usedRoPcm = NO;
        NSString *compileArgs = nm_v2_msl_compile_args_ex(options, &cacheKeyArgs, YES, &usedRoPcm);
        uint8_t mslKey[32]{};
        const BOOL haveMslKey = nm_v2_msl_cache_key(cacheKeyArgs, srcUtf8, mslKey);
        x1e_metal_cache::MetalPackStore *mslPack = nm_v2_msl_pack_store();
        x1e_metal_cache::MetalPackStore *sysMslSeed = nm_v2_sys_msl_seed_store();
        NSString *cachePath = mslPack ? nil : nm_v2_msl_cache_path(cacheKeyArgs, srcUtf8);

        if (haveMslKey && mslPack) {
            std::vector<uint8_t> cachedVec;
            if (mslPack->load(mslKey, cachedVec) &&
                cachedVec.size() >= 4u && memcmp(cachedVec.data(), "MTLB", 4) == 0) {
                NSData *cached = [NSData dataWithBytes:cachedVec.data() length:(NSUInteger)cachedVec.size()];
                NSError *cacheErr = nil;
                id<MTLLibrary> cachedLib = [self _newLibraryFromMetallibNSData:cached error:&cacheErr];
                if (cachedLib) {
                    if ([cachedLib isKindOfClass:[NMV2Library class]]) {
                        nm_v2_library_adopt_compile_options((NMV2Library *)cachedLib, options);
                    }
                    return cachedLib;
                }
            }
        } else if (cachePath.length > 0) {
            // Read non-mmapped from writable cache dir to avoid SIGBUS on concurrent replacement.
            NSData *cached = [NSData dataWithContentsOfFile:cachePath options:0 error:nil];
            if (cached) {
                NSError *cacheErr = nil;
                id<MTLLibrary> cachedLib = (cached.length >= 4u && memcmp(cached.bytes, "MTLB", 4) == 0)
                    ? [self _newLibraryFromMetallibNSData:cached error:&cacheErr]
                    : nil;
                if (cachedLib) {
                    if ([cachedLib isKindOfClass:[NMV2Library class]]) {
                        nm_v2_library_adopt_compile_options((NMV2Library *)cachedLib, options);
                    }
                    return cachedLib;
                }
                // Evict corrupt/truncated/poisoned cache entry and fall through to cold compile once.
                (void)unlink(cachePath.UTF8String);
            }
        }
        // Optional read-only system MSL seed pack (/Library/GPUBundles/NativeAdrenoMetal.cache/msl-v1/libraries0.{data,list}).
        if (haveMslKey && sysMslSeed) {
            std::vector<uint8_t> seedVec;
            if (sysMslSeed->load(mslKey, seedVec) &&
                seedVec.size() >= 4u && memcmp(seedVec.data(), "MTLB", 4) == 0) {
                NSData *seedData = [NSData dataWithBytes:seedVec.data() length:(NSUInteger)seedVec.size()];
                NSError *seedErr = nil;
                id<MTLLibrary> seedLib = [self _newLibraryFromMetallibNSData:seedData error:&seedErr];
                if (seedLib) {
                    if ([seedLib isKindOfClass:[NMV2Library class]]) {
                        nm_v2_library_adopt_compile_options((NMV2Library *)seedLib, options);
                    }
                    return seedLib;
                }
            }
        }
        auto buildReq = [&](NSString *argsStr) -> std::vector<uint8_t> {
            const char *optStr = argsStr.UTF8String ?: "";
            const uint64_t sourceBytes = ((uint64_t)srcUtf8.length + 1ULL + 3ULL) & ~3ULL;
            const uint64_t optionBytes = (uint64_t)strlen(optStr) + 1ULL;
            std::vector<uint8_t> buf((size_t)(16ULL + sourceBytes + optionBytes), 0u);
            memcpy(buf.data(), &sourceBytes, 8);
            memcpy(buf.data() + 8, &optionBytes, 8);
            memcpy(buf.data() + 16, srcUtf8.bytes, srcUtf8.length);
            memcpy(buf.data() + 16 + sourceBytes, optStr, (size_t)optionBytes);
            return buf;
        };
        NSString *warnings = nil;
        NSString *failure = nil;
        NSData *metallib = nm_v2_mtlcompiler_codegen(13u, buildReq(compileArgs), &warnings, &failure);
        // Zero-risk 1-shot retry without -fmodules-cache-path= if an unseeded combo hits EROFS/EPERM in RO PCM.
        if ((!metallib || metallib.length < 4u) && usedRoPcm &&
            !(failure && [failure containsString:@"codegen service unavailable"])) {
            NSString *retryArgs = nm_v2_msl_compile_args_ex(options, nullptr, NO, nullptr);
            warnings = nil;
            failure = nil;
            metallib = nm_v2_mtlcompiler_codegen(13u, buildReq(retryArgs), &warnings, &failure);
        }
        if (metallib && metallib.length >= 4u) {
            id<MTLLibrary> lib = [self _newLibraryFromMetallibNSData:metallib error:error];
            if (lib) {
                if ([lib isKindOfClass:[NMV2Library class]]) {
                    nm_v2_library_adopt_compile_options((NMV2Library *)lib, options);
                }
                if (warnings.length > 0) {
                    nm_v2_diag_logf("newLibraryWithSource warnings (in-process MTLCompiler): %.240s",
                                    warnings.UTF8String ?: "");
                }
                // Publish to disk cache strictly AFTER _newLibraryFromMetallibNSData: validates.
                if (memcmp(metallib.bytes, "MTLB", 4) == 0) {
                    if (haveMslKey && mslPack) {
                        (void)mslPack->store(mslKey,
                                             static_cast<const uint8_t *>(metallib.bytes),
                                             static_cast<size_t>(metallib.length));
                    } else if (cachePath.length > 0) {
                        NSString *dir = [cachePath stringByDeletingLastPathComponent];
                        [[NSFileManager defaultManager] createDirectoryAtPath:dir
                                                  withIntermediateDirectories:YES
                                                                   attributes:nil
                                                                        error:nil];
                        NSString *tmpFile = [NSString stringWithFormat:@"%@.tmp.%d.%u",
                                             cachePath, (int)getpid(), arc4random()];
                        if ([metallib writeToFile:tmpFile atomically:NO]) {
                            if (rename(tmpFile.UTF8String, cachePath.UTF8String) != 0) {
                                unlink(tmpFile.UTF8String);
                            }
                        }
                    }
                }
                return lib;
            }""",
    )
    return text

def air_compiler_pool(text):
    """Enable bounded parallel NmAirCompiler pool and deadlock-free VS || FS compilation."""
    text = replace_once(
        text,
        '#include "X1EMetalPackCache.hpp"\n#include <os/log.h>',
        '#include "X1EMetalPackCache.hpp"\n#include "X1EAirCompilerPool.hpp"\n#include <os/log.h>',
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


def approximate_bicubic_with_linear(text):
    """Approximate SPI bicubic sampler filter (value 2) with LINEAR instead of NEAREST.

    CoreAnimation/Dock Liquid Glass blurs request MTLSamplerMinMagFilter value 2 (SPI cubic).
    Previously the strict `== MTLSamplerMinMagFilterLinear` comparison mapped value 2 to
    NM_A740_FILTER_NEAREST, producing stepped nearest-neighbor scaling artifacts.
    """
    return replace_once(
        text,
        """        // MTLSamplerMinMagFilter has Nearest = 0 and Linear = 1; 2 is the SPI cubic filter.
        if ((NSUInteger)descriptor.minFilter == 2u || (NSUInteger)descriptor.magFilter == 2u) {
            NM_V2_NOTE_UNSUPPORTED("cubic filtering approximated by nearest");
        }
        sp.min_filter = (descriptor.minFilter == MTLSamplerMinMagFilterLinear)
            ? NM_A740_FILTER_LINEAR : NM_A740_FILTER_NEAREST;
        sp.mag_filter = (descriptor.magFilter == MTLSamplerMinMagFilterLinear)
            ? NM_A740_FILTER_LINEAR : NM_A740_FILTER_NEAREST;""",
        """        // MTLSamplerMinMagFilter has Nearest = 0 and Linear = 1; 2 is the SPI cubic filter.
        // Approximate bicubic with bilinear (LINEAR), never NEAREST.
        if ((NSUInteger)descriptor.minFilter == 2u || (NSUInteger)descriptor.magFilter == 2u) {
            NM_V2_NOTE_UNSUPPORTED("cubic filtering approximated by linear");
        }
        sp.min_filter = (descriptor.minFilter != MTLSamplerMinMagFilterNearest)
            ? NM_A740_FILTER_LINEAR : NM_A740_FILTER_NEAREST;
        sp.mag_filter = (descriptor.magFilter != MTLSamplerMinMagFilterNearest)
            ? NM_A740_FILTER_LINEAR : NM_A740_FILTER_NEAREST;""",
    )


def accept_library_paths_without_scheme(text):
    """Load a metallib whose URL is only a path, as Metal does.

    Espresso builds these URLs with +[NSURL URLWithString:] from a plain path, so they have no
    "file" scheme and NSData refuses them. Without its library every GPU fallback layer fails
    with "Failed creating a default shader library", which stops Photos video analysis.
    """
    return replace_once(
        text,
        """        if (error) *error = nm_make_error(NM_V2_ERR_INVALID_ARG, @"metallib URL is nil");
        return nil;
    }
""",
        """        if (error) *error = nm_make_error(NM_V2_ERR_INVALID_ARG, @"metallib URL is nil");
        return nil;
    }
    if (url.scheme.length == 0 && url.path.length > 0) {
        return [self newLibraryWithFile:url.path error:error];
    }
""",
    )


def fix_gl_mipmap_and_target_arch(text):
    """Fix OpenGL glGenerateMipmap CPU abort (#37) and MTLAssetUpgraderD SIGABRT (#38).

    - Issue #37: AppleMetalOpenGLRenderer on macOS 27.3 aborts unconditionally inside
      GLDTextureRec::generateMipmapsWithCPU() if -[MTLTextureSPI canGenerateMipmapLevels]
      returns YES. Match Apple AGXFamilyTexture and return NO so OpenGL-on-Metal takes the
      GPU MTLBlitCommandEncoder -generateMipmapsForTexture: (Adreno 740 A2D blit) path.
    - Issue #38: _MTLDevice -targetDeviceArchitecture returns nil, tripping
      MTLReportFailure("Target device architecture is nil") at line 700 inside
      +[MTLLoader sliceIDForDevice:legacyDriverVersion:airntDriverVersion:] when
      MTLAssetUpgraderD inspects app archives. Return a cached zero-initialized
      MTLTargetDeviceArchitecture (cpuType=0, subType=0, driverVersion=0, versionCombined=0),
      which is numerically identical to nil across all other Metal.framework callers without
      spoofing an Apple GPU architecture.
    """
    text = replace_once(
        text,
        """- (BOOL)canGenerateMipmapLevels {
    const NSUInteger mips = _desc ? (_desc.mipmapLevelCount ? _desc.mipmapLevelCount : 1) : 1;
    return (mips > 1 && _layout == NM_LAYOUT_LINEAR && _hasMipLayout &&
            !nm_v2_is_depth_stencil_format(_nmPixelFormat) &&
            (!_desc || (!nm_v2_is_compressed_mtl_pixel_format(_desc.pixelFormat) && _desc.sampleCount <= 1)));
}""",
        """- (BOOL)canGenerateMipmapLevels {
    // macOS 27.3 AppleMetalOpenGLRenderer's GLDTextureRec::generateMipmapsWithCPU()
    // unconditionally aborts when a texture advertises CPU mipmap generation.
    // Match Apple AGXFamilyTexture and return NO so OpenGL-on-Metal uses
    // MTLBlitCommandEncoder -generateMipmapsForTexture: (Adreno 740 A2D blit).
    return NO;
}""",
    )
    text = replace_once(
        text,
        "- (uint64_t)featureProfile { return 10002; }",
        """- (uint64_t)featureProfile { return 10002; }
// Non-nil zero-initialized MTLTargetDeviceArchitecture prevents SIGABRT in
// +[MTLLoader sliceIDForDevice:legacyDriverVersion:airntDriverVersion:] (line 700)
// during MTLAssetUpgraderD archive/dylib inspection without spoofing an Apple GPU.
- (id)targetDeviceArchitecture {
    static id sArch = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class cls = objc_getClass("MTLTargetDeviceArchitecture");
        if (cls) {
            sArch = [[cls alloc] init];
        }
    });
    return sArch;
}""",
    )
    return text


def upgrade_gl_bgfx_compat(text):
    """AppleMetalOpenGLRenderer / bgfx white-block root-cause fixes:
    1. MTLPixelFormatRGBX* (300..304 / 313..315 / 323..325):
       - Force sampling swizzle alpha=1 (NM_A740_SWIZ_ONE) via nm_v2_effective_hw_swizzle() while
         keeping API-visible tex.swizzle / tex.swizzleKey consistent with Apple AGX (0x05040302).
       - Mask color attachment writeMask &= 7u and remap DST_ALPHA->ONE / ONE_MINUS_DST_ALPHA->ZERO
         when rendering into RGBX* targets.
    2. Real setColorResolveTexture:slice:depthPlane:level:[yInvert:]atIndex: and
       setDepth/StencilResolveTexture:slice:depthPlane:level:[yInvert:] (plus MTLTools ordering
       atIndex:yInvert: and NMV2DeferredRenderCommandEncoder forwarding + parallel encoder ordering),
       handling 1x, single-sample-lowered MSAA, and true HW MSAA with GPU fullscreen-triangle Y-flip
       plus bit-exact row-blit fallback.
    3. Real setDepthStencilWriteDisabled: and setSampleMask: / setSampleCoverage: /
       setSampleCoverageInvert: on BOTH MTLRenderPipelineDescriptor and MTLRenderCommandEncoder /
       NMV2DeferredRenderCommandEncoder, wired to RB_DEPTH_CNTL / RB_STENCILWRMASK / RB_BLEND_CNTL
       via NM_V2_RP_EXT2_HAS_SAMPLE_MASK + ext2.reserved0 (zero ABI size change).
    4. MTLCompileOptions.additionalCompilerArguments passthrough (NSString and NSArray<NSString*>)
       into nm_v2_msl_compile_args_ex (including cacheKeyArgs) + arm64 uint8_t ABI fix for all 3
       sourceLanguage call sites.
    5. Fix NMV2Texture -swizzleKey (returning packed R|G<<8|B<<16|A<<24 instead of 0) and
       newTextureViewWithPixelFormat:textureType:levels:slices:swizzle: for GL_RED/GL_ALPHA/
       GL_LUMINANCE/etc. swizzled views across UBWC_4 (strict same-block UBWC compatibility check),
       TILE6_3, and Linear multi-slice textures.
    """
    # 1. Helper functions right after nm_v2_init_swizzle_from_channels()
    text = replace_once(
        text,
        """static inline void nm_v2_init_swizzle_from_channels(MTLTextureSwizzleChannels ch, uint8_t out[4]) {
    out[0] = nm_v2_map_tex_swizzle(ch.red, NM_A740_SWIZ_RED);
    out[1] = nm_v2_map_tex_swizzle(ch.green, NM_A740_SWIZ_GREEN);
    out[2] = nm_v2_map_tex_swizzle(ch.blue, NM_A740_SWIZ_BLUE);
    out[3] = nm_v2_map_tex_swizzle(ch.alpha, NM_A740_SWIZ_ALPHA);
}""",
        """static inline void nm_v2_init_swizzle_from_channels(MTLTextureSwizzleChannels ch, uint8_t out[4]) {
    out[0] = nm_v2_map_tex_swizzle(ch.red, NM_A740_SWIZ_RED);
    out[1] = nm_v2_map_tex_swizzle(ch.green, NM_A740_SWIZ_GREEN);
    out[2] = nm_v2_map_tex_swizzle(ch.blue, NM_A740_SWIZ_BLUE);
    out[3] = nm_v2_map_tex_swizzle(ch.alpha, NM_A740_SWIZ_ALPHA);
}

#ifndef NM_V2_RP_EXT2_HAS_SAMPLE_MASK
#define NM_V2_RP_EXT2_HAS_SAMPLE_MASK (1u << 12)
#endif

// Apple OpenGL internal padded RGBX formats:
//   300..304: RGBX8Unorm / _sRGB / Snorm / Uint / Sint
//   313..315: RGBX16Uint / Sint / Float
//   323..325: RGBX32Uint / Sint / Float
static inline BOOL nm_v2_is_rgbx_mtl_format(MTLPixelFormat mtlFmt) {
    const uint64_t f = (uint64_t)mtlFmt;
    return (f >= 300ULL && f <= 304ULL) ||
           (f >= 313ULL && f <= 315ULL) ||
           (f >= 323ULL && f <= 325ULL);
}

static inline void nm_v2_effective_hw_swizzle(MTLPixelFormat mtlFmt,
                                              const uint8_t logicalSwiz[4],
                                              uint8_t outHwSwiz[4]) {
    if (nm_v2_is_rgbx_mtl_format(mtlFmt)) {
        static const uint8_t kRgbxBase[4] = {
            NM_A740_SWIZ_RED, NM_A740_SWIZ_GREEN, NM_A740_SWIZ_BLUE, NM_A740_SWIZ_ONE
        };
        for (int c = 0; c < 4; ++c) {
            outHwSwiz[c] = nm_v2_compose_tex_swizzle(logicalSwiz[c], kRgbxBase);
        }
    } else {
        memcpy(outHwSwiz, logicalSwiz, 4);
    }
}

static inline BOOL nm_v2_ubwc_formats_compatible(uint16_t parentFmt, uint16_t viewFmt) {
    if (parentFmt == viewFmt) return YES;
    auto canonical = [](uint16_t f) -> uint16_t {
        switch (f) {
            case NM_FMT_RGBA8_UNORM_SRGB: return NM_FMT_RGBA8_UNORM;
            case NM_FMT_BGRA8_UNORM_SRGB: return NM_FMT_BGRA8_UNORM;
            case NM_FMT_RG8_UNORM_SRGB:   return NM_FMT_RG8_UNORM;
            case NM_FMT_DEPTH32_FLOAT:    return NM_FMT_R32_FLOAT;
            case NM_FMT_DEPTH16_UNORM:    return NM_FMT_R16_UNORM;
            default:                      return f;
        }
    };
    return canonical(parentFmt) == canonical(viewFmt);
}

static inline uint16_t nm_v2_compute_effective_sample_mask(uint32_t sampleCount,
                                                           NSUInteger sampleMask,
                                                           float sampleCoverage,
                                                           BOOL sampleCoverageInvert) {
    const uint32_t sc = (sampleCount == 0u) ? 1u : (sampleCount > 16u ? 16u : sampleCount);
    uint32_t covMask = 0xFFFFu;
    if (sampleCoverage < 1.0f || sampleCoverageInvert) {
        float c = sampleCoverage;
        if (!(c >= 0.0f)) c = 0.0f;
        else if (c > 1.0f) c = 1.0f;
        const uint32_t n = (uint32_t)(c * (float)sc + 0.5f);
        const uint32_t allSamplesMask = (sc >= 16u) ? 0xFFFFu : ((1u << sc) - 1u);
        covMask = (n >= sc) ? allSamplesMask : ((n == 0u) ? 0u : ((1u << n) - 1u));
        if (sampleCoverageInvert) {
            covMask = (~covMask) & allSamplesMask;
        }
    }
    return (uint16_t)((uint32_t)(sampleMask & 0xFFFFu) & covMask);
}

static inline BOOL nm_v2_is_signed_integer_nm_format(uint16_t fmt) {
    switch (fmt) {
        case NM_FMT_R8_SINT:
        case NM_FMT_R16_SINT:
        case NM_FMT_RG8_SINT:
        case NM_FMT_R32_SINT:
        case NM_FMT_RG16_SINT:
        case NM_FMT_RGBA8_SINT:
        case NM_FMT_RG32_SINT:
        case NM_FMT_RGBA16_SINT:
        case NM_FMT_RGBA32_SINT:
            return YES;
        default:
            return NO;
    }
}

static inline BOOL nm_v2_is_unsigned_integer_nm_format(uint16_t fmt) {
    switch (fmt) {
        case NM_FMT_R8_UINT:
        case NM_FMT_R16_UINT:
        case NM_FMT_RG8_UINT:
        case NM_FMT_R32_UINT:
        case NM_FMT_RG16_UINT:
        case NM_FMT_RGBA8_UINT:
        case NM_FMT_RGB10A2_UINT:
        case NM_FMT_RG32_UINT:
        case NM_FMT_RGBA16_UINT:
        case NM_FMT_RGBA32_UINT:
            return YES;
        default:
            return NO;
    }
}

static inline BOOL nm_v2_is_integer_nm_format(uint16_t fmt) {
    return nm_v2_is_unsigned_integer_nm_format(fmt) || nm_v2_is_signed_integer_nm_format(fmt);
}""",
    )

    # 2. Apply RGBX alpha=1 swizzle in BOTH _packA740Descriptor: and _packA740DescriptorForMipLevel:.
    text = replace_once(
        text,
        "    return nm_a740_pack_texture_descriptor_ex(&p, _swizzle, 0.0f, outDwords) == NM_EMIT_OK;",
        """    uint8_t hwSwiz[4]{};
    nm_v2_effective_hw_swizzle(_desc.pixelFormat, _swizzle, hwSwiz);
    return nm_a740_pack_texture_descriptor_ex(&p, hwSwiz, 0.0f, outDwords) == NM_EMIT_OK;""",
    )
    text = replace_once(
        text,
        "    if (nm_a740_pack_texture_descriptor_ex(&p, _swizzle, _minLodClamp, localDesc) != NM_EMIT_OK) {",
        """    uint8_t hwSwiz[4]{};
    nm_v2_effective_hw_swizzle(_desc.pixelFormat, _swizzle, hwSwiz);
    if (nm_a740_pack_texture_descriptor_ex(&p, hwSwiz, _minLodClamp, localDesc) != NM_EMIT_OK) {""",
    )

    # 3. Fix NMV2Texture -swizzleKey to return packed (R | G<<8 | B<<16 | A<<24) matching Apple AGX.
    text = replace_once(
        text,
        "- (uint32_t)swizzleKey { return 0; }",
        """- (uint32_t)swizzleKey {
    const MTLTextureSwizzleChannels s = [self swizzle];
    return ((uint32_t)(s.red & 0xFFu)) |
           ((uint32_t)(s.green & 0xFFu) << 8u) |
           ((uint32_t)(s.blue & 0xFFu) << 16u) |
           ((uint32_t)(s.alpha & 0xFFu) << 24u);
}""",
    )

    # 4. Fix newTextureViewWithPixelFormat:textureType:levels:slices:swizzle: for UBWC_4 / TILE6_3 / Linear
    #    swizzled font/UI views while enforcing strict same-block UBWC format compatibility.
    text = replace_once(
        text,
        """    if (_layout == NM_LAYOUT_UBWC_4) {
        // Contract 7: UBWC_4 views only allow full-surface format/swizzle reinterpret.
        if (levelRange.location != 0 || levelRange.length != parentMips ||
            sliceRange.location != 0 || sliceRange.length != parentSlices) {
            return nil;
        }
    } else if (_layout == NM_LAYOUT_TILED_6_3) {""",
        """    if (_layout == NM_LAYOUT_UBWC_4) {
        // Contract 7 + X1-85 safety: UBWC_4 views allow full-surface swizzle/format reinterpret
        // for UBWC-compatible formats (same format, UNORM<->sRGB, RGBX<->RGBA, D32F<->R32F, D16<->R16).
        // Reject incompatible cross-block UBWC reinterpret (e.g. RG8 16x8 vs R16 16x4) and sub-ranges.
        if (levelRange.location != 0 || levelRange.length != parentMips ||
            sliceRange.location != 0 || sliceRange.length != parentSlices ||
            !nm_v2_ubwc_formats_compatible(parentFmt, viewFmt) ||
            textureType == MTLTextureType1D || textureType == MTLTextureType3D ||
            textureType == MTLTextureTypeTextureBuffer) {
            return nil;
        }
    } else if (_layout == NM_LAYOUT_TILED_6_3) {""",
    )
    text = replace_once(
        text,
        """    } else if (levelRange.location != 0 || sliceRange.location != 0) {
        return nil;
    }""",
        """    } else if (levelRange.location == 0 && sliceRange.location > 0 && _layerSizeBytes > 0u) {
        viewOffset = (uint64_t)sliceRange.location * (uint64_t)_layerSizeBytes;
        viewBytes = (uint64_t)sliceRange.length * (uint64_t)_layerSizeBytes;
        if (viewOffset >= parentRes.size_bytes || viewBytes > parentRes.size_bytes - viewOffset) {
            return nil;
        }
    } else if (levelRange.location != 0 || sliceRange.location != 0) {
        return nil;
    }""",
    )

    # 5. RGBX* Color Attachment writeMask &= 7 + dst-alpha blend factor remap in newRenderPipelineStateWithDescriptor:
    #    Placed AFTER ms.ps_output_half (outside photos/frontend.patch hunk context).
    text = replace_once(
        text,
        """        ms.ps_output_half = isHalf ? 1u : 0u;
        mrtCount = (uint32_t)(i + 1u);""",
        """        ms.ps_output_half = isHalf ? 1u : 0u;
        if (nm_v2_is_rgbx_mtl_format(ca.pixelFormat)) {
            ms.color_write_mask &= 0x7u;
            auto noDstAlpha = [](uint8_t factor) -> uint8_t {
                if (factor == NM_BLEND_DST_ALPHA) return NM_BLEND_ONE;
                if (factor == NM_BLEND_ONE_MINUS_DST_ALPHA || factor == NM_BLEND_SRC_ALPHA_SATURATED) {
                    return NM_BLEND_ZERO;
                }
                return factor;
            };
            ms.src_rgb_factor = noDstAlpha(ms.src_rgb_factor);
            ms.dst_rgb_factor = noDstAlpha(ms.dst_rgb_factor);
            ms.src_alpha_factor = noDstAlpha(ms.src_alpha_factor);
            ms.dst_alpha_factor = noDstAlpha(ms.dst_alpha_factor);
        }
        mrtCount = (uint32_t)(i + 1u);""",
    )

    # 6. Pipeline-level depthStencilWriteDisabled + sampleMask + sampleCoverage + sampleCoverageInvert.
    text = replace_once(
        text,
        """    NMV2StateSegmentSlab *_sdsSlab;      // nm04a Pillar 2: pre-compiled CP_SET_DRAW_STATE group 0 BO
    uint64_t _sdsVa;""",
        """    NMV2StateSegmentSlab *_sdsSlab;      // nm04a Pillar 2: pre-compiled CP_SET_DRAW_STATE group 0 BO
    BOOL _depthStencilWriteDisabled;
    uint16_t _effectiveSampleMask;
    uint64_t _sdsVa;""",
    )
    text = replace_once(
        text,
        """    uint8_t cacheDigest[16]{};
    const uint64_t featureBits =
        (uint64_t)(st->_devInfo.chip_id ? st->_devInfo.chip_id : NM_ADRENO740_CHIP_ID) |
        (1ULL << 32) | (fsFn->_usesDescSet1 ? (1ULL << 33) : 0ULL) |
        (logicOpEnabled ? ((1ULL << 34) | ((uint64_t)(logicOpCode & 0xFu) << 35)) : 0ULL);""",
        """    BOOL depthStencilWriteDisabled = NO;
    NSUInteger psoRawSampleMask = NSUIntegerMax;
    float psoSampleCoverage = 1.0f;
    BOOL psoSampleCoverageInvert = NO;
    {
        const SEL dsDisSel = sel_registerName("isDepthStencilWriteDisabled");
        if ([descriptor respondsToSelector:dsDisSel]) {
            depthStencilWriteDisabled = ((BOOL (*)(id, SEL))objc_msgSend)(descriptor, dsDisSel);
        }
        const SEL smSel = sel_registerName("sampleMask");
        if ([descriptor respondsToSelector:smSel]) {
            psoRawSampleMask = ((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, smSel);
        }
        const SEL scSel = sel_registerName("sampleCoverage");
        if ([descriptor respondsToSelector:scSel]) {
            psoSampleCoverage = ((float (*)(id, SEL))objc_msgSend)(descriptor, scSel);
        }
        const SEL sciSel = sel_registerName("sampleCoverageInvert");
        if ([descriptor respondsToSelector:sciSel]) {
            psoSampleCoverageInvert = ((BOOL (*)(id, SEL))objc_msgSend)(descriptor, sciSel);
        }
    }
    const uint16_t psoEffSampleMask = nm_v2_compute_effective_sample_mask(
        sampleCount, psoRawSampleMask, psoSampleCoverage, psoSampleCoverageInvert);
    uint8_t cacheDigest[16]{};
    const uint64_t featureBits =
        (uint64_t)(st->_devInfo.chip_id ? st->_devInfo.chip_id : NM_ADRENO740_CHIP_ID) |
        (1ULL << 32) | (fsFn->_usesDescSet1 ? (1ULL << 33) : 0ULL) |
        (logicOpEnabled ? ((1ULL << 34) | ((uint64_t)(logicOpCode & 0xFu) << 35)) : 0ULL) |
        (depthStencilWriteDisabled ? (1ULL << 40) : 0ULL) |
        ((psoEffSampleMask != 0xFFFFu) ? ((1ULL << 41) | ((uint64_t)psoEffSampleMask << 42)) : 0ULL);""",
    )
    text = replace_once(
        text,
        """    if (logicOpEnabled) {
        ext2.ext2_flags |= NM_V2_RP_EXT2_LOGIC_OP_ENABLE |
                           ((logicOpCode & 0xFu) << NM_V2_RP_EXT2_LOGIC_OP_SHIFT);
    }
    pso->_ext2 = ext2;""",
        """    if (logicOpEnabled) {
        ext2.ext2_flags |= NM_V2_RP_EXT2_LOGIC_OP_ENABLE |
                           ((logicOpCode & 0xFu) << NM_V2_RP_EXT2_LOGIC_OP_SHIFT);
    }
    if (psoEffSampleMask != 0xFFFFu) {
        ext2.ext2_flags |= NM_V2_RP_EXT2_HAS_SAMPLE_MASK;
        ext2.reserved0 = (uint32_t)psoEffSampleMask;
    }
    pso->_depthStencilWriteDisabled = depthStencilWriteDisabled;
    pso->_effectiveSampleMask = psoEffSampleMask;
    pso->_ext2 = ext2;""",
    )

    # 7. Device-level cached GPU Y-flip resolve PSOs (parallel to _x1eClearPsos).
    text = replace_once(
        text,
        """    id<MTLLibrary> _x1eClearLib;
    BOOL _x1eClearLibFailed;""",
        """    id<MTLLibrary> _x1eClearLib;
    BOOL _x1eClearLibFailed;
    NMV2Lock _x1eYFlipPsoLock;
    id<MTLLibrary> _x1eYFlipLib;
    BOOL _x1eYFlipLibFailed;
    NSMutableDictionary<NSNumber *, id<MTLRenderPipelineState>> *_x1eYFlipColorPsos;""",
    )

    # 8. Extend NMV2SingleSampleResolveCopy with yInvert and add dynamic GL SPI state on NMV2RenderCommandEncoder.
    text = replace_once(
        text,
        """struct NMV2SingleSampleResolveCopy {
    __unsafe_unretained NMV2Texture *src; // retained in _cmdBuf->_retainedObjects
    __unsafe_unretained NMV2Texture *dst; // retained in _cmdBuf->_retainedObjects
    uint32_t width;
    uint32_t height;
    uint32_t layers;
    uint8_t slot;       // 0..7 color, 8 depth, 9 stencil
    uint8_t aspectMask; // 0=color/full, 1=depth, 2=stencil, 3=depth+stencil
    BOOL active;
};""",
        """struct NMV2SingleSampleResolveCopy {
    __unsafe_unretained NMV2Texture *src; // retained in _cmdBuf->_retainedObjects
    __unsafe_unretained NMV2Texture *dst; // retained in _cmdBuf->_retainedObjects
    uint32_t width;
    uint32_t height;
    uint32_t layers;
    uint8_t slot;       // 0..7 color, 8 depth, 9 stencil
    uint8_t aspectMask; // 0=color/full, 1=depth, 2=stencil, 3=depth+stencil
    BOOL active;
    BOOL yInvert = NO;
};""",
    )
    text = replace_once(
        text,
        """    BOOL _depthBiasDirty;
    BOOL _viewportTransformEnabled;
    BOOL _pipelineStateDirty;""",
        """    BOOL _depthBiasDirty;
    BOOL _viewportTransformEnabled;
    BOOL _depthStencilWriteDisabled;
    NSUInteger _sampleMask;
    float _sampleCoverage;
    BOOL _sampleCoverageInvert;
    MTLStoreAction _colorStoreActions[8];
    MTLStoreAction _depthStoreAction;
    MTLStoreAction _stencilStoreAction;
    BOOL _pipelineStateDirty;""",
    )
    text = replace_once(
        text,
        """    enc->_depthClipClamp = 0u;
    enc->_viewportTransformEnabled = YES;
    enc->_depthBiasDirty = NO;""",
        """    enc->_depthClipClamp = 0u;
    enc->_viewportTransformEnabled = YES;
    enc->_depthStencilWriteDisabled = NO;
    enc->_sampleMask = NSUIntegerMax;
    enc->_sampleCoverage = 1.0f;
    enc->_sampleCoverageInvert = NO;
    for (int i = 0; i < 8; ++i) {
        MTLRenderPassColorAttachmentDescriptor *ca = desc ? desc.colorAttachments[i] : nil;
        enc->_colorStoreActions[i] = ca ? ca.storeAction : MTLStoreActionDontCare;
    }
    enc->_depthStoreAction = (desc && desc.depthAttachment) ? desc.depthAttachment.storeAction : MTLStoreActionDontCare;
    enc->_stencilStoreAction = (desc && desc.stencilAttachment) ? desc.stencilAttachment.storeAction : MTLStoreActionDontCare;
    enc->_depthBiasDirty = NO;""",
    )
    text = replace_once(
        text,
        """    _depthClipClamp = 0u;
    _viewportTransformEnabled = YES;
    _depthBiasDirty = YES;""",
        """    _depthClipClamp = 0u;
    _viewportTransformEnabled = YES;
    _depthStencilWriteDisabled = NO;
    _sampleMask = NSUIntegerMax;
    _sampleCoverage = 1.0f;
    _sampleCoverageInvert = NO;
    _depthBiasDirty = YES;""",
    )

    # 9. Wire depthStencilWriteDisabled and sampleMask/sampleCoverage into setRenderPipelineState: & draw flush.
    text = replace_once(
        text,
        """    _pipeline = pso;
    nm_v2_cb_retain_fast(_cmdBuf, pso);
    _pipelineStateDirty = YES;""",
        """    const BOOL prevEffDsDis = (_depthStencilWriteDisabled || (_pipeline && _pipeline->_depthStencilWriteDisabled));
    const BOOL newEffDsDis = (_depthStencilWriteDisabled || pso->_depthStencilWriteDisabled);
    _pipeline = pso;
    nm_v2_cb_retain_fast(_cmdBuf, pso);
    _pipelineStateDirty = YES;
    if (prevEffDsDis != newEffDsDis || newEffDsDis) {
        _depthStencilDirty = YES;
    }""",
    )
    text = replace_once(
        text,
        """    const BOOL pipelineJustChanged = _pipelineStateDirty;
    BOOL needDepthBias = _depthBiasDirty;
    if (_pipelineStateDirty) {
        pipeDesc = _pipeline->_descTemplate;
        pipeDesc.cull_mode = _cullMode;
        pipeDesc.front_facing_cw = _frontFacingCw;
        if (_pipeline->_vsPvtMemBO) nm_v2_cb_retain_fast(_cmdBuf, _pipeline->_vsPvtMemBO);
        if (_pipeline->_fsPvtMemBO) nm_v2_cb_retain_fast(_cmdBuf, _pipeline->_fsPvtMemBO);
        const NmV2ResourceInfo vsPvt = _pipeline->_vsPvtMemBO ? _pipeline->_vsPvtMemBO->_res : NmV2ResourceInfo{};
        const NmV2ResourceInfo fsPvt = _pipeline->_fsPvtMemBO ? _pipeline->_fsPvtMemBO->_res : NmV2ResourceInfo{};
        bnd.flags |= NM_V2_DRAW_BUNDLE_BIND_PIPELINE;
        bnd.fill_mode = _fillMode;
        bnd.pipe_desc = &pipeDesc;
        bnd.mrt_ext = _pipeline->_hasMrtExt ? &_pipeline->_mrtExt : nullptr;
        bnd.linkage_ext = _pipeline->_hasLinkageExt ? &_pipeline->_linkageExt : nullptr;
        bnd.ext2 = _pipeline->_hasExt2 ? &_pipeline->_ext2 : nullptr;
        bnd.vs_pvt_id = vsPvt.token_id;
        bnd.vs_pvt_gen = vsPvt.token_generation;
        bnd.vs_pvt_kind = vsPvt.token_kind;
        bnd.vs_pvt_flags = vsPvt.token_flags;
        bnd.fs_pvt_id = fsPvt.token_id;
        bnd.fs_pvt_gen = fsPvt.token_generation;
        bnd.fs_pvt_kind = fsPvt.token_kind;
        bnd.fs_pvt_flags = fsPvt.token_flags;
        if (_pipeline->_sdsSlab && _pipeline->_sdsVa != 0ULL && _pipeline->_sdsDwords > 0u) {""",
        """    NmV2RenderPipelineExt2 dynExt2{};
    const BOOL pipelineJustChanged = _pipelineStateDirty;
    BOOL needDepthBias = _depthBiasDirty;
    if (_pipelineStateDirty) {
        // Re-emitting PSO resets A6XX_VFD_CNTL_0 to 0 in sysmem_3d; always force vertex input
        // re-emission when the pipeline uses vertex attributes.
        if (_pipeline && _pipeline->_vertexAttrCount > 0) {
            _vertexBuffersDirty = YES;
        }
        pipeDesc = _pipeline->_descTemplate;
        pipeDesc.cull_mode = _cullMode;
        pipeDesc.front_facing_cw = _frontFacingCw;
        if (_pipeline->_vsPvtMemBO) nm_v2_cb_retain_fast(_cmdBuf, _pipeline->_vsPvtMemBO);
        if (_pipeline->_fsPvtMemBO) nm_v2_cb_retain_fast(_cmdBuf, _pipeline->_fsPvtMemBO);
        const NmV2ResourceInfo vsPvt = _pipeline->_vsPvtMemBO ? _pipeline->_vsPvtMemBO->_res : NmV2ResourceInfo{};
        const NmV2ResourceInfo fsPvt = _pipeline->_fsPvtMemBO ? _pipeline->_fsPvtMemBO->_res : NmV2ResourceInfo{};
        bnd.flags |= NM_V2_DRAW_BUNDLE_BIND_PIPELINE;
        bnd.fill_mode = _fillMode;
        bnd.pipe_desc = &pipeDesc;
        bnd.mrt_ext = _pipeline->_hasMrtExt ? &_pipeline->_mrtExt : nullptr;
        bnd.linkage_ext = _pipeline->_hasLinkageExt ? &_pipeline->_linkageExt : nullptr;
        const uint16_t encSampleMask = nm_v2_compute_effective_sample_mask(
            pipeDesc.sample_count ? pipeDesc.sample_count : 1u,
            _sampleMask, _sampleCoverage, _sampleCoverageInvert);
        const uint16_t combinedSampleMask = (uint16_t)(_pipeline->_effectiveSampleMask & encSampleMask);
        const BOOL hasDynamicSampleMaskOverride = (combinedSampleMask != _pipeline->_effectiveSampleMask);
        if (hasDynamicSampleMaskOverride) {
            dynExt2 = _pipeline->_hasExt2 ? _pipeline->_ext2 : NmV2RenderPipelineExt2{};
            dynExt2.ext2_flags |= NM_V2_RP_EXT2_HAS_SAMPLE_MASK;
            dynExt2.reserved0 = (uint32_t)combinedSampleMask;
            bnd.ext2 = &dynExt2;
        } else {
            bnd.ext2 = _pipeline->_hasExt2 ? &_pipeline->_ext2 : nullptr;
        }
        bnd.vs_pvt_id = vsPvt.token_id;
        bnd.vs_pvt_gen = vsPvt.token_generation;
        bnd.vs_pvt_kind = vsPvt.token_kind;
        bnd.vs_pvt_flags = vsPvt.token_flags;
        bnd.fs_pvt_id = fsPvt.token_id;
        bnd.fs_pvt_gen = fsPvt.token_generation;
        bnd.fs_pvt_kind = fsPvt.token_kind;
        bnd.fs_pvt_flags = fsPvt.token_flags;
        if (!hasDynamicSampleMaskOverride &&
            _pipeline->_sdsSlab && _pipeline->_sdsVa != 0ULL && _pipeline->_sdsDwords > 0u) {""",
    )
    text = replace_once(
        text,
        """    if (_depthStencilDirty) {
        bnd.flags |= NM_V2_DRAW_BUNDLE_DEPTH_STENCIL;
        bnd.depth_test_enable = _depthStencil ? _depthStencil->_depthTestEnable : 0u;
        bnd.depth_write_enable = _depthStencil ? _depthStencil->_depthWriteEnable : 0u;
        bnd.depth_compare_func = _depthStencil ? _depthStencil->_depthCompareFunc : NM_COMPARE_ALWAYS;
        bnd.stencil_enable = _depthStencil ? _depthStencil->_stencilEnable : 0u;
        bnd.stencil_front_word = _depthStencil ? _depthStencil->_stencilFrontWord : 0u;
        bnd.stencil_back_word = _depthStencil ? _depthStencil->_stencilBackWord : 0u;
        bnd.stencil_front_read_mask = _depthStencil ? _depthStencil->_stencilFrontReadMask : 0xFFu;
        bnd.stencil_back_read_mask = _depthStencil ? _depthStencil->_stencilBackReadMask : 0xFFu;
        bnd.stencil_front_write_mask = _depthStencil ? _depthStencil->_stencilFrontWriteMask : 0xFFu;
        bnd.stencil_back_write_mask = _depthStencil ? _depthStencil->_stencilBackWriteMask : 0xFFu;
        bnd.stencil_front_ref = _stencilFrontRef;
        bnd.stencil_back_ref = _stencilBackRef;
    }""",
        """    if (_depthStencilDirty) {
        const BOOL effDsWriteDisabled =
            _depthStencilWriteDisabled || (_pipeline && _pipeline->_depthStencilWriteDisabled);
        bnd.flags |= NM_V2_DRAW_BUNDLE_DEPTH_STENCIL;
        bnd.depth_test_enable = _depthStencil ? _depthStencil->_depthTestEnable : 0u;
        bnd.depth_write_enable = effDsWriteDisabled ? 0u : (_depthStencil ? _depthStencil->_depthWriteEnable : 0u);
        bnd.depth_compare_func = _depthStencil ? _depthStencil->_depthCompareFunc : NM_COMPARE_ALWAYS;
        bnd.stencil_enable = _depthStencil ? _depthStencil->_stencilEnable : 0u;
        bnd.stencil_front_word = _depthStencil ? _depthStencil->_stencilFrontWord : 0u;
        bnd.stencil_back_word = _depthStencil ? _depthStencil->_stencilBackWord : 0u;
        bnd.stencil_front_read_mask = _depthStencil ? _depthStencil->_stencilFrontReadMask : 0xFFu;
        bnd.stencil_back_read_mask = _depthStencil ? _depthStencil->_stencilBackReadMask : 0xFFu;
        bnd.stencil_front_write_mask = effDsWriteDisabled ? 0u : (_depthStencil ? _depthStencil->_stencilFrontWriteMask : 0xFFu);
        bnd.stencil_back_write_mask = effDsWriteDisabled ? 0u : (_depthStencil ? _depthStencil->_stencilBackWriteMask : 0xFFu);
        bnd.stencil_front_ref = _stencilFrontRef;
        bnd.stencil_back_ref = _stencilBackRef;
    }""",
    )

    # 10. Update setColorStoreAction / setDepthStoreAction / setStencilStoreAction to track store actions
    #     and support both 1x/single-sample dynamic resolves and HW MSAA + yInvert two-stage resolves.
    text = replace_once(
        text,
        """    const BOOL wantsResolve =
        (mapped == NM_STORE_ACTION_MULTISAMPLE_RESOLVE ||
         mapped == NM_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE);
    BOOL handledSingleSample = NO;
    for (uint32_t ri = 0u; ri < _singleSampleResolveCount; ++ri) {
        if (_singleSampleResolveCopies[ri].slot == (uint8_t)colorAttachmentIndex) {
            _singleSampleResolveCopies[ri].active = wantsResolve;
            if (wantsResolve) {
                mapped = NM_STORE_ACTION_STORE;
            }
            handledSingleSample = YES;
        }
    }""",
        """    _colorStoreActions[colorAttachmentIndex] = storeAction;
    const BOOL wantsResolve =
        (mapped == NM_STORE_ACTION_MULTISAMPLE_RESOLVE ||
         mapped == NM_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE);
    BOOL handledSingleSample = NO;
    for (uint32_t ri = 0u; ri < _singleSampleResolveCount; ++ri) {
        if (_singleSampleResolveCopies[ri].slot == (uint8_t)colorAttachmentIndex) {
            _singleSampleResolveCopies[ri].active = wantsResolve;
            // Only replace MSAA resolve with STORE when copying directly from ctex (1x or single-sample-lowered).
            // When src != ctex (true HW MSAA + yInvert), keep MSAA resolve into scratch tmp1x, then flip in endEncoding.
            if (_singleSampleResolveCopies[ri].src == ctex) {
                if (wantsResolve) {
                    mapped = NM_STORE_ACTION_STORE;
                }
                handledSingleSample = YES;
            }
        }
    }""",
    )
    text = replace_once(
        text,
        """    const BOOL wantsResolve =
        (mapped == NM_STORE_ACTION_MULTISAMPLE_RESOLVE ||
         mapped == NM_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE);
    BOOL handledSingleSample = NO;
    for (uint32_t ri = 0u; ri < _singleSampleResolveCount; ++ri) {
        if (_singleSampleResolveCopies[ri].slot == 8u) {""",
        """    _depthStoreAction = storeAction;
    const BOOL wantsResolve =
        (mapped == NM_STORE_ACTION_MULTISAMPLE_RESOLVE ||
         mapped == NM_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE);
    BOOL handledSingleSample = NO;
    for (uint32_t ri = 0u; ri < _singleSampleResolveCount; ++ri) {
        if (_singleSampleResolveCopies[ri].slot == 8u) {""",
    )
    text = replace_once(
        text,
        """    const BOOL wantsResolve =
        (mapped == NM_STORE_ACTION_MULTISAMPLE_RESOLVE ||
         mapped == NM_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE);
    BOOL handledSingleSample = NO;
    for (uint32_t ri = 0u; ri < _singleSampleResolveCount; ++ri) {
        if (_singleSampleResolveCopies[ri].slot == 9u) {""",
        """    _stencilStoreAction = storeAction;
    const BOOL wantsResolve =
        (mapped == NM_STORE_ACTION_MULTISAMPLE_RESOLVE ||
         mapped == NM_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE);
    BOOL handledSingleSample = NO;
    for (uint32_t ri = 0u; ri < _singleSampleResolveCount; ++ri) {
        if (_singleSampleResolveCopies[ri].slot == 9u) {""",
    )

    # 11. Handle yInvert copies in endEncoding (GPU fullscreen-triangle Y-flip + bit-exact row-blit fallback).
    text = replace_once(
        text,
        """            for (uint32_t j = 0u; j < activeCount; ++j) {
                if (copies[j].src == c.src && copies[j].dst == c.dst) {
                    copies[j].aspectMask |= c.aspectMask;
                    dup = YES;
                    break;
                }
            }""",
        """            for (uint32_t j = 0u; j < activeCount; ++j) {
                if (copies[j].src == c.src && copies[j].dst == c.dst && copies[j].yInvert == c.yInvert) {
                    copies[j].aspectMask |= c.aspectMask;
                    dup = YES;
                    break;
                }
            }""",
    )
    text = replace_once(
        text,
        """                const BOOL singlePlaneD32S8 =
                    (c.src->_nmPixelFormat == NM_FMT_DEPTH32_FLOAT_STENCIL8 &&
                     c.dst->_nmPixelFormat == NM_FMT_DEPTH32_FLOAT_STENCIL8 &&
                     c.src->_layout == NM_LAYOUT_TILED_6_3 && c.dst->_layout == NM_LAYOUT_TILED_6_3 &&
                     (c.aspectMask == 1u || c.aspectMask == 2u));
                if (singlePlaneD32S8) {""",
        """                if (c.yInvert) {
                    if (blit) {
                        [blit endEncoding];
                        blit = nil;
                    }
                    BOOL flippedByGpuPass = NO;
#if NM_V2_HAS_AIR_COMPILER
                    const BOOL isColorYFlip =
                        (c.aspectMask == 0u) &&
                        !nm_v2_is_depth_stencil_format(c.dst->_nmPixelFormat) &&
                        layerCount == 1u &&
                        c.src->_desc && c.dst->_desc &&
                        c.src->_desc.textureType == MTLTextureType2D &&
                        c.dst->_desc.textureType == MTLTextureType2D;
                    if (isColorYFlip) {
                        NMV2DeviceState *devSt = _cmdBuf->_deviceState ?: nm_v2_state(_cmdBuf->_device);
                        id<MTLRenderPipelineState> yflipPso = nil;
                        if (devSt) {
                            NSNumber *fmtKey = @((uint64_t)c.dst->_desc.pixelFormat);
                            BOOL needBuild = NO;
                            NMV2_LOCK_RAW(devSt->_x1eYFlipPsoLock) {
                                yflipPso = devSt->_x1eYFlipColorPsos ? devSt->_x1eYFlipColorPsos[fmtKey] : nil;
                                if (!yflipPso && !devSt->_x1eYFlipLibFailed) needBuild = YES;
                            }
                            if (needBuild) {
                                id<MTLLibrary> ylib = nil;
                                NMV2_LOCK_RAW(devSt->_x1eYFlipPsoLock) { ylib = devSt->_x1eYFlipLib; }
                                if (!ylib) {
                                    static NSString *const kYFlipSrc = @"#include <metal_stdlib>\\n"
                                        "using namespace metal;\\n"
                                        "vertex float4 nm_x1e_yflip_vs(uint vid [[vertex_id]]) {\\n"
                                        "  float2 p = float2((vid == 1) ? 3.0f : -1.0f, (vid == 2) ? 3.0f : -1.0f);\\n"
                                        "  return float4(p, 0.0f, 1.0f);\\n"
                                        "}\\n"
                                        "fragment float4 nm_x1e_yflip_fs(float4 pos [[position]],\\n"
                                        "                                texture2d<float> src [[texture(0)]],\\n"
                                        "                                constant uint &h [[buffer(0)]]) {\\n"
                                        "  uint y = (h > 0u) ? (h - 1u - min((uint)pos.y, h - 1u)) : 0u;\\n"
                                        "  return src.read(uint2((uint)pos.x, y));\\n"
                                        "}\\n"
                                        "fragment uint4 nm_x1e_yflip_uint_fs(float4 pos [[position]],\\n"
                                        "                                    texture2d<uint> src [[texture(0)]],\\n"
                                        "                                    constant uint &h [[buffer(0)]]) {\\n"
                                        "  uint y = (h > 0u) ? (h - 1u - min((uint)pos.y, h - 1u)) : 0u;\\n"
                                        "  return src.read(uint2((uint)pos.x, y));\\n"
                                        "}\\n"
                                        "fragment int4 nm_x1e_yflip_sint_fs(float4 pos [[position]],\\n"
                                        "                                   texture2d<int> src [[texture(0)]],\\n"
                                        "                                   constant uint &h [[buffer(0)]]) {\\n"
                                        "  uint y = (h > 0u) ? (h - 1u - min((uint)pos.y, h - 1u)) : 0u;\\n"
                                        "  return src.read(uint2((uint)pos.x, y));\\n"
                                        "}\\n";
                                    NSError *lerr = nil;
                                    ylib = [(id<MTLDevice>)_cmdBuf->_device newLibraryWithSource:kYFlipSrc options:nil error:&lerr];
                                    NMV2_LOCK_RAW(devSt->_x1eYFlipPsoLock) {
                                        if (ylib) devSt->_x1eYFlipLib = ylib;
                                        else devSt->_x1eYFlipLibFailed = YES;
                                    }
                                }
                                if (ylib) {
                                    NSString *fsName = @"nm_x1e_yflip_fs";
                                    if (nm_v2_is_unsigned_integer_nm_format(c.dst->_nmPixelFormat)) {
                                        fsName = @"nm_x1e_yflip_uint_fs";
                                    } else if (nm_v2_is_signed_integer_nm_format(c.dst->_nmPixelFormat)) {
                                        fsName = @"nm_x1e_yflip_sint_fs";
                                    }
                                    id<MTLFunction> vfn = [ylib newFunctionWithName:@"nm_x1e_yflip_vs"];
                                    id<MTLFunction> ffn = [ylib newFunctionWithName:fsName];
                                    if (vfn && ffn) {
                                        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
                                        rpd.vertexFunction = vfn;
                                        rpd.fragmentFunction = ffn;
                                        rpd.colorAttachments[0].pixelFormat = c.dst->_desc.pixelFormat;
                                        rpd.colorAttachments[0].blendingEnabled = NO;
                                        rpd.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
                                        NSError *perr = nil;
                                        id<MTLRenderPipelineState> built = [(id<MTLDevice>)_cmdBuf->_device newRenderPipelineStateWithDescriptor:rpd error:&perr];
                                        if (built) {
                                            NMV2_LOCK_RAW(devSt->_x1eYFlipPsoLock) {
                                                if (!devSt->_x1eYFlipColorPsos) {
                                                    devSt->_x1eYFlipColorPsos = [[NSMutableDictionary alloc] init];
                                                }
                                                devSt->_x1eYFlipColorPsos[fmtKey] = built;
                                            }
                                            yflipPso = built;
                                        }
                                    }
                                }
                            }
                        }
                        if (yflipPso) {
                            MTLRenderPassDescriptor *yrp = [MTLRenderPassDescriptor renderPassDescriptor];
                            yrp.colorAttachments[0].texture = c.dst;
                            yrp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
                            yrp.colorAttachments[0].storeAction = MTLStoreActionStore;
                            yrp.renderTargetWidth = c.width;
                            yrp.renderTargetHeight = c.height;
                            id<MTLRenderCommandEncoder> yenc = [_cmdBuf renderCommandEncoderWithDescriptor:yrp];
                            if (yenc) {
                                const uint32_t flipH = c.height;
                                [yenc setRenderPipelineState:yflipPso];
                                [yenc setFragmentTexture:c.src atIndex:0];
                                [yenc setFragmentBytes:&flipH length:sizeof(flipH) atIndex:0];
                                [yenc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                                [yenc endEncoding];
                                flippedByGpuPass = YES;
                            }
                        }
                    }
#endif
                    if (!flippedByGpuPass) {
                        id<MTLBlitCommandEncoder> yblit = [_cmdBuf blitCommandEncoder];
                        if (yblit) {
                            const BOOL d32s8Aspect =
                                (c.src->_nmPixelFormat == NM_FMT_DEPTH32_FLOAT_STENCIL8 &&
                                 c.dst->_nmPixelFormat == NM_FMT_DEPTH32_FLOAT_STENCIL8 &&
                                 (c.aspectMask == 1u || c.aspectMask == 2u));
                            for (NSUInteger layer = 0; layer < layerCount; ++layer) {
                                for (uint32_t row = 0u; row < c.height; ++row) {
                                    const NSUInteger dstY = (NSUInteger)(c.height - 1u - row);
                                    if (d32s8Aspect) {
                                        const MTLBlitOption opt = (c.aspectMask == 2u)
                                            ? MTLBlitOptionStencilFromDepthStencil
                                            : MTLBlitOptionDepthFromDepthStencil;
                                        [(NMV2BlitCommandEncoder *)yblit copyFromTexture:c.src
                                                   sourceSlice:layer
                                                   sourceLevel:0
                                                  sourceOrigin:MTLOriginMake(0, row, 0)
                                                    sourceSize:MTLSizeMake(c.width, 1, 1)
                                                     toTexture:c.dst
                                              destinationSlice:layer
                                              destinationLevel:0
                                             destinationOrigin:MTLOriginMake(0, dstY, 0)
                                                       options:opt];
                                    } else {
                                        [yblit copyFromTexture:c.src
                                                   sourceSlice:layer
                                                   sourceLevel:0
                                                  sourceOrigin:MTLOriginMake(0, row, 0)
                                                    sourceSize:MTLSizeMake(c.width, 1, 1)
                                                     toTexture:c.dst
                                              destinationSlice:layer
                                              destinationLevel:0
                                             destinationOrigin:MTLOriginMake(0, dstY, 0)];
                                    }
                                }
                            }
                            [yblit endEncoding];
                        }
                    }
                    continue;
                }
                const BOOL singlePlaneD32S8 =
                    (c.src->_nmPixelFormat == NM_FMT_DEPTH32_FLOAT_STENCIL8 &&
                     c.dst->_nmPixelFormat == NM_FMT_DEPTH32_FLOAT_STENCIL8 &&
                     c.src->_layout == NM_LAYOUT_TILED_6_3 && c.dst->_layout == NM_LAYOUT_TILED_6_3 &&
                     (c.aspectMask == 1u || c.aspectMask == 2u));
                if (singlePlaneD32S8) {""",
    )

    # 11b. Allow sub-rect / row-by-row copyFromTexture on single-sample-lowered Linear MSAA textures
    #      (hwSamples == 1u; only reject true hardware MSAA where sSamples > 1u || dSamples > 1u).
    text = replace_once(
        text,
        """    if (s->_layout != NM_LAYOUT_LINEAR || d->_layout != NM_LAYOUT_LINEAR ||
        (s->_desc && s->_desc.sampleCount > 1) || (d->_desc && d->_desc.sampleCount > 1)) {""",
        """    if (s->_layout != NM_LAYOUT_LINEAR || d->_layout != NM_LAYOUT_LINEAR ||
        sSamples > 1u || dSamples > 1u) {""",
    )

    # 12. Implement real GL SPI resolve / depthStencilWriteDisabled / sampleMask / sampleCoverage on
    #     NMV2RenderCommandEncoder and NMV2DeferredRenderCommandEncoder + Parallel encoder replay ordering.
    text = replace_once(
        text,
        """- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile {
    (void)threadsPerTile;
    [self _recordError:NM_V2_ERR_UNSUPPORTED message:@"tile shaders (dispatchThreadsPerTile) are unsupported"];
}
- (void)setCommandDataCorruptModeSPI:(NSUInteger)mode { (void)mode; }
- (void)setColorResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level atIndex:(NSUInteger)index {
    (void)slice; (void)depthPlane; (void)level; (void)index;
    if (texture) {
        static dispatch_once_t sOnce;
        dispatch_once(&sOnce, ^{
            os_log(nm_v2_os_log(),
                "nmv2-gl-spi: setColorResolveTexture:slice:depthPlane:level:atIndex: called with non-nil texture");
        });
    }
}
- (void)setDepthResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level {
    (void)texture; (void)slice; (void)depthPlane; (void)level;
}
- (void)setStencilResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level {
    (void)texture; (void)slice; (void)depthPlane; (void)level;
}
- (void)setSampleCoverage:(float)coverage { (void)coverage; }
- (void)setSampleCoverageInvert:(BOOL)invert { (void)invert; }
- (void)setSampleCoverage:(float)coverage invert:(BOOL)invert { (void)coverage; (void)invert; }
- (void)setSampleMask:(NSUInteger)mask { (void)mask; }
- (void)setSamplePositions:(const MTLSamplePosition *)positions count:(NSUInteger)count { (void)positions; (void)count; }
- (void)setDepthStencilWriteDisabled:(BOOL)disabled { (void)disabled; }""",
        """- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile {
    (void)threadsPerTile;
    [self _recordError:NM_V2_ERR_UNSUPPORTED message:@"tile shaders (dispatchThreadsPerTile) are unsupported"];
}
- (void)setCommandDataCorruptModeSPI:(NSUInteger)mode { (void)mode; }
- (NMV2Texture *)_resolveSubViewForTexture:(id<MTLTexture>)texture
                                     slice:(NSUInteger)slice
                                depthPlane:(NSUInteger)depthPlane
                                     level:(NSUInteger)level {
    if (!texture || ![(id)texture isKindOfClass:[NMV2Texture class]]) return nil;
    NMV2Texture *rtex = (NMV2Texture *)texture;
    if (!rtex->_desc || rtex->_res.token_id == 0) return nil;
    const uint32_t rSamples = rtex->_desc.sampleCount ? (uint32_t)rtex->_desc.sampleCount : 1u;
    if (rSamples != 1u || rtex->_gpuReadOnly || rtex->_isImmutableGpuRo) return nil;
    if (rtex->_desc.textureType == MTLTextureType3D) {
        if (level > 0 || depthPlane > 0) {
            const NSUInteger lw = (rtex->_desc.width >> level) ? (rtex->_desc.width >> level) : 1;
            const NSUInteger lh = (rtex->_desc.height >> level) ? (rtex->_desc.height >> level) : 1;
            const NSUInteger ld = (rtex->_desc.depth >> level) ? (rtex->_desc.depth >> level) : 1;
            if (depthPlane >= ld) return nil;
            uint64_t lvlOff = 0;
            uint32_t lvlPitch = (uint32_t)rtex->_bytesPerRow;
            if (rtex->_hasMipLayout) {
                const NSUInteger absLvl = rtex->_baseMipLevel + level;
                if (absLvl >= rtex->_mipLayout.mip_levels) return nil;
                lvlOff = rtex->_mipLayout.level_offset[absLvl] - rtex->_mipLayout.level_offset[rtex->_baseMipLevel];
                lvlPitch = rtex->_mipLayout.level_pitch[absLvl];
            } else if (level > 0) {
                return nil;
            }
            const uint64_t sliceStride = [rtex _sliceStrideForMipLevel:level pitch:lvlPitch height:lh];
            const uint64_t planeOff = lvlOff + (uint64_t)depthPlane * sliceStride;
            if (planeOff >= rtex->_res.size_bytes) return nil;
            const uint64_t planeBytes = (sliceStride <= rtex->_res.size_bytes - planeOff)
                ? sliceStride : (rtex->_res.size_bytes - planeOff);
            NmV2Device *rdev = nm_v2_dev_ptr(rtex->_device, rtex->_backendBox);
            NmV2ResourceInfo viewInfo{};
            const uint16_t vfmt = rtex->_nmPixelFormat ? rtex->_nmPixelFormat : nm_v2_map_mtl_pixel_format((uint64_t)rtex->_desc.pixelFormat);
            if (!rdev || nm_v2_resource_create_view_with_layout(
                    rdev, rtex->_res.token_id, rtex->_res.token_generation,
                    rtex->_res.token_kind, rtex->_res.token_flags,
                    NM_RES_TEXTURE_VIEW, rtex->_layout, planeOff, planeBytes,
                    vfmt, (uint32_t)lw, (uint32_t)lh, lvlPitch, &viewInfo) != NM_V2_OK) {
                return nil;
            }
            MTLTextureDescriptor *vdesc = [rtex->_desc copy];
            vdesc.textureType = MTLTextureType2D;
            vdesc.width = lw;
            vdesc.height = lh;
            vdesc.depth = 1;
            vdesc.mipmapLevelCount = 1;
            vdesc.arrayLength = 1;
            NMV2Texture *subTex = [[NMV2Texture alloc] init];
            subTex->_device = rtex->_device;
            subTex->_backendBox = rtex->_backendBox;
            subTex->_parentTexture = rtex;
            subTex->_res = viewInfo;
            subTex->_desc = vdesc;
            subTex->_bytesPerRow = lvlPitch;
            subTex->_bytesPerImage = (NSUInteger)planeBytes;
            subTex->_nmPixelFormat = vfmt;
            subTex->_layout = rtex->_layout;
            subTex->_hwSampleCount = 1u;
            memcpy(subTex->_swizzle, rtex->_swizzle, sizeof(subTex->_swizzle));
            rtex = subTex;
        }
    } else if (level > 0 || slice > 0) {
        id<MTLTexture> subR = [rtex newTextureViewWithPixelFormat:rtex.pixelFormat
                                                      textureType:MTLTextureType2D
                                                           levels:NSMakeRange(level, 1)
                                                           slices:NSMakeRange(slice, 1)];
        if (![subR isKindOfClass:[NMV2Texture class]]) return nil;
        rtex = (NMV2Texture *)subR;
    }
    if (_cmdBuf) nm_v2_cb_retain_fast(_cmdBuf, rtex);
    return rtex;
}
- (void)_upsertDynamicResolveCopySlot:(uint8_t)slot
                           aspectMask:(uint8_t)aspectMask
                                  src:(NMV2Texture *)src
                                  dst:(NMV2Texture *)dst
                                width:(uint32_t)w
                               height:(uint32_t)h
                               active:(BOOL)active
                              yInvert:(BOOL)yInvert {
    for (uint32_t ri = 0u; ri < _singleSampleResolveCount; ++ri) {
        if (_singleSampleResolveCopies[ri].slot == slot) {
            _singleSampleResolveCopies[ri] = NMV2SingleSampleResolveCopy{
                src, dst, w, h, 1u, slot, aspectMask, active, yInvert
            };
            return;
        }
    }
    if (_singleSampleResolveCount < 10u) {
        _singleSampleResolveCopies[_singleSampleResolveCount++] = NMV2SingleSampleResolveCopy{
            src, dst, w, h, 1u, slot, aspectMask, active, yInvert
        };
    }
}
- (void)_clearDynamicResolveCopySlot:(uint8_t)slot {
    for (uint32_t ri = 0u; ri < _singleSampleResolveCount; ++ri) {
        if (_singleSampleResolveCopies[ri].slot == slot) {
            _singleSampleResolveCopies[ri].active = NO;
            _singleSampleResolveCopies[ri].dst = nil;
        }
    }
}
- (void)setColorResolveTexture:(id<MTLTexture>)texture
                         slice:(NSUInteger)slice
                    depthPlane:(NSUInteger)depthPlane
                         level:(NSUInteger)level
                       yInvert:(BOOL)yInvert
                       atIndex:(NSUInteger)index {
    if (_ended || !_cmdBuf || !_cmdBuf->_batch || index >= 8u) return;
    NMV2Texture *ctex = _colorAttachments[index];
    if (!ctex || !ctex->_desc) return;
    if (!texture) {
        _resolveAttachments[index] = nil;
        [self _clearDynamicResolveCopySlot:(uint8_t)index];
        return;
    }
    NMV2Texture *rtex = [self _resolveSubViewForTexture:texture slice:slice depthPlane:depthPlane level:level];
    if (!rtex || rtex == ctex || rtex->_res.token_id == ctex->_res.token_id ||
        rtex->_nmPixelFormat != ctex->_nmPixelFormat ||
        rtex->_desc.width < ctex->_desc.width || rtex->_desc.height < ctex->_desc.height) {
        [self _recordError:NM_V2_ERR_INVALID_ARG message:@"invalid dynamic color resolveTexture"];
        return;
    }
    const uint32_t hwSamples = nm_v2_tex_hw_sample_count(ctex);
    const MTLStoreAction curAct = _colorStoreActions[index];
    const BOOL curWantsResolve =
        (curAct == MTLStoreActionMultisampleResolve || curAct == MTLStoreActionStoreAndMultisampleResolve);
    if (hwSamples > 1u && !yInvert) {
        _resolveAttachments[index] = rtex;
        [self _clearDynamicResolveCopySlot:(uint8_t)index];
        if (curWantsResolve) {
            [self setColorStoreAction:curAct atIndex:index];
        }
    } else if (hwSamples > 1u && yInvert) {
        MTLTextureDescriptor *tmpDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:ctex->_desc.pixelFormat
                                                                                           width:ctex->_desc.width
                                                                                          height:ctex->_desc.height
                                                                                       mipmapped:NO];
        tmpDesc.storageMode = MTLStorageModePrivate;
        tmpDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> tmpObj = [(id<MTLDevice>)_cmdBuf->_device newTextureWithDescriptor:tmpDesc];
        if (![tmpObj isKindOfClass:[NMV2Texture class]]) {
            [self _recordError:NM_V2_ERR_BACKEND message:@"failed to allocate 1x scratch texture for yInvert MSAA resolve"];
            return;
        }
        NMV2Texture *tmp1x = (NMV2Texture *)tmpObj;
        nm_v2_cb_retain_fast(_cmdBuf, tmp1x);
        _resolveAttachments[index] = tmp1x;
        [self _upsertDynamicResolveCopySlot:(uint8_t)index aspectMask:0u
                                        src:tmp1x dst:rtex
                                      width:(uint32_t)ctex->_desc.width
                                     height:(uint32_t)ctex->_desc.height
                                     active:curWantsResolve
                                    yInvert:YES];
        if (curWantsResolve) {
            [self setColorStoreAction:curAct atIndex:index];
        }
    } else {
        _resolveAttachments[index] = rtex;
        [self _upsertDynamicResolveCopySlot:(uint8_t)index aspectMask:0u
                                        src:ctex dst:rtex
                                      width:(uint32_t)ctex->_desc.width
                                     height:(uint32_t)ctex->_desc.height
                                     active:curWantsResolve
                                    yInvert:yInvert];
        if (curWantsResolve) {
            [self setColorStoreAction:curAct atIndex:index];
        }
    }
}
- (void)setColorResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level atIndex:(NSUInteger)index {
    [self setColorResolveTexture:texture slice:slice depthPlane:depthPlane level:level yInvert:NO atIndex:index];
}
- (void)setColorResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level atIndex:(NSUInteger)index yInvert:(BOOL)yInvert {
    [self setColorResolveTexture:texture slice:slice depthPlane:depthPlane level:level yInvert:yInvert atIndex:index];
}
- (void)setDepthResolveTexture:(id<MTLTexture>)texture
                         slice:(NSUInteger)slice
                    depthPlane:(NSUInteger)depthPlane
                         level:(NSUInteger)level
                       yInvert:(BOOL)yInvert {
    if (_ended || !_cmdBuf || !_cmdBuf->_batch || !_depthAttachment || !_depthAttachment->_desc) return;
    if (!texture) {
        [self _clearDynamicResolveCopySlot:8u];
        return;
    }
    if (nm_v2_tex_hw_sample_count(_depthAttachment) > 1u) {
        [self _recordError:NM_V2_ERR_UNSUPPORTED
                   message:@"dynamic depth resolveTexture on hardware MSAA depth attachment is unsupported"];
        return;
    }
    NMV2Texture *rtex = [self _resolveSubViewForTexture:texture slice:slice depthPlane:depthPlane level:level];
    if (!rtex || rtex == _depthAttachment || rtex->_res.token_id == _depthAttachment->_res.token_id ||
        rtex->_nmPixelFormat != _depthAttachment->_nmPixelFormat ||
        rtex->_desc.width < _depthAttachment->_desc.width || rtex->_desc.height < _depthAttachment->_desc.height) {
        [self _recordError:NM_V2_ERR_INVALID_ARG message:@"invalid dynamic depth resolveTexture"];
        return;
    }
    const BOOL curWantsResolve =
        (_depthStoreAction == MTLStoreActionMultisampleResolve ||
         _depthStoreAction == MTLStoreActionStoreAndMultisampleResolve);
    [self _upsertDynamicResolveCopySlot:8u aspectMask:1u
                                    src:_depthAttachment dst:rtex
                                  width:(uint32_t)_depthAttachment->_desc.width
                                 height:(uint32_t)_depthAttachment->_desc.height
                                 active:curWantsResolve
                                yInvert:yInvert];
    if (curWantsResolve) {
        [self setDepthStoreAction:_depthStoreAction];
    }
}
- (void)setDepthResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level {
    [self setDepthResolveTexture:texture slice:slice depthPlane:depthPlane level:level yInvert:NO];
}
- (void)setStencilResolveTexture:(id<MTLTexture>)texture
                           slice:(NSUInteger)slice
                      depthPlane:(NSUInteger)depthPlane
                           level:(NSUInteger)level
                         yInvert:(BOOL)yInvert {
    if (_ended || !_cmdBuf || !_cmdBuf->_batch || !_stencilAttachment || !_stencilAttachment->_desc) return;
    if (!texture) {
        [self _clearDynamicResolveCopySlot:9u];
        return;
    }
    if (nm_v2_tex_hw_sample_count(_stencilAttachment) > 1u) {
        [self _recordError:NM_V2_ERR_UNSUPPORTED
                   message:@"dynamic stencil resolveTexture on hardware MSAA stencil attachment is unsupported"];
        return;
    }
    NMV2Texture *rtex = [self _resolveSubViewForTexture:texture slice:slice depthPlane:depthPlane level:level];
    if (!rtex || rtex == _stencilAttachment || rtex->_res.token_id == _stencilAttachment->_res.token_id ||
        rtex->_nmPixelFormat != _stencilAttachment->_nmPixelFormat ||
        rtex->_desc.width < _stencilAttachment->_desc.width || rtex->_desc.height < _stencilAttachment->_desc.height) {
        [self _recordError:NM_V2_ERR_INVALID_ARG message:@"invalid dynamic stencil resolveTexture"];
        return;
    }
    const BOOL curWantsResolve =
        (_stencilStoreAction == MTLStoreActionMultisampleResolve ||
         _stencilStoreAction == MTLStoreActionStoreAndMultisampleResolve);
    [self _upsertDynamicResolveCopySlot:9u aspectMask:2u
                                    src:_stencilAttachment dst:rtex
                                  width:(uint32_t)_stencilAttachment->_desc.width
                                 height:(uint32_t)_stencilAttachment->_desc.height
                                 active:curWantsResolve
                                yInvert:yInvert];
    if (curWantsResolve) {
        [self setStencilStoreAction:_stencilStoreAction];
    }
}
- (void)setStencilResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level {
    [self setStencilResolveTexture:texture slice:slice depthPlane:depthPlane level:level yInvert:NO];
}
- (void)setSampleCoverage:(float)coverage {
    if (_ended) return;
    if (nm_v2_f32_bits_eq(_sampleCoverage, coverage)) return;
    _sampleCoverage = coverage;
    _pipelineStateDirty = YES;
    if (_pipeline && _pipeline->_vertexAttrCount > 0) _vertexBuffersDirty = YES;
}
- (void)setSampleCoverageInvert:(BOOL)invert {
    if (_ended) return;
    const BOOL b = invert ? YES : NO;
    if (_sampleCoverageInvert == b) return;
    _sampleCoverageInvert = b;
    _pipelineStateDirty = YES;
    if (_pipeline && _pipeline->_vertexAttrCount > 0) _vertexBuffersDirty = YES;
}
- (void)setSampleCoverage:(float)coverage invert:(BOOL)invert {
    if (_ended) return;
    const BOOL b = invert ? YES : NO;
    if (nm_v2_f32_bits_eq(_sampleCoverage, coverage) && _sampleCoverageInvert == b) return;
    _sampleCoverage = coverage;
    _sampleCoverageInvert = b;
    _pipelineStateDirty = YES;
    if (_pipeline && _pipeline->_vertexAttrCount > 0) _vertexBuffersDirty = YES;
}
- (void)setSampleMask:(NSUInteger)mask {
    if (_ended) return;
    if (_sampleMask == mask) return;
    _sampleMask = mask;
    _pipelineStateDirty = YES;
    if (_pipeline && _pipeline->_vertexAttrCount > 0) _vertexBuffersDirty = YES;
}
- (void)setSamplePositions:(const MTLSamplePosition *)positions count:(NSUInteger)count { (void)positions; (void)count; }
- (void)setDepthStencilWriteDisabled:(BOOL)disabled {
    if (_ended) return;
    const BOOL b = disabled ? YES : NO;
    if (_depthStencilWriteDisabled == b) return;
    _depthStencilWriteDisabled = b;
    _depthStencilDirty = YES;
}""",
    )
    text = replace_once(
        text,
        """@interface NMV2DeferredRenderCommandEncoder : NMV2Object <MTLRenderCommandEncoder> {
@public
    id<MTLDevice> _device;
    NSMutableArray<void (^)(NMV2RenderCommandEncoder *)> *_ops;
    BOOL _ended;
}""",
        """@interface NMV2DeferredRenderCommandEncoder : NMV2Object <MTLRenderCommandEncoder> {
@public
    id<MTLDevice> _device;
    NSMutableArray<void (^)(NMV2RenderCommandEncoder *)> *_ops;
    BOOL _ended;
    BOOL _hasDeferredDynamicResolve;
}""",
    )
    text = replace_once(
        text,
        """- (void)setColorResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level atIndex:(NSUInteger)index {
    (void)slice; (void)depthPlane; (void)level; (void)index;
    if (texture) {
        static dispatch_once_t sOnce;
        dispatch_once(&sOnce, ^{
            os_log(nm_v2_os_log(),
                "nmv2-gl-spi: setColorResolveTexture:slice:depthPlane:level:atIndex: called with non-nil texture");
        });
    }
}
- (void)setDepthResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level {
    (void)texture; (void)slice; (void)depthPlane; (void)level;
}
- (void)setStencilResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level {
    (void)texture; (void)slice; (void)depthPlane; (void)level;
}
- (void)setSampleCoverage:(float)coverage { (void)coverage; }
- (void)setSampleCoverageInvert:(BOOL)invert { (void)invert; }
- (void)setSampleCoverage:(float)coverage invert:(BOOL)invert { (void)coverage; (void)invert; }
- (void)setSampleMask:(NSUInteger)mask { (void)mask; }
- (void)setSamplePositions:(const MTLSamplePosition *)positions count:(NSUInteger)count { (void)positions; (void)count; }
- (void)setDepthStencilWriteDisabled:(BOOL)disabled { (void)disabled; }""",
        """- (void)setColorResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level yInvert:(BOOL)yInvert atIndex:(NSUInteger)index {
    if (texture) _hasDeferredDynamicResolve = YES;
    [self _push:^(NMV2RenderCommandEncoder *e) {
        [e setColorResolveTexture:texture slice:slice depthPlane:depthPlane level:level yInvert:yInvert atIndex:index];
    }];
}
- (void)setColorResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level atIndex:(NSUInteger)index {
    [self setColorResolveTexture:texture slice:slice depthPlane:depthPlane level:level yInvert:NO atIndex:index];
}
- (void)setColorResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level atIndex:(NSUInteger)index yInvert:(BOOL)yInvert {
    [self setColorResolveTexture:texture slice:slice depthPlane:depthPlane level:level yInvert:yInvert atIndex:index];
}
- (void)setDepthResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level yInvert:(BOOL)yInvert {
    if (texture) _hasDeferredDynamicResolve = YES;
    [self _push:^(NMV2RenderCommandEncoder *e) {
        [e setDepthResolveTexture:texture slice:slice depthPlane:depthPlane level:level yInvert:yInvert];
    }];
}
- (void)setDepthResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level {
    [self setDepthResolveTexture:texture slice:slice depthPlane:depthPlane level:level yInvert:NO];
}
- (void)setStencilResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level yInvert:(BOOL)yInvert {
    if (texture) _hasDeferredDynamicResolve = YES;
    [self _push:^(NMV2RenderCommandEncoder *e) {
        [e setStencilResolveTexture:texture slice:slice depthPlane:depthPlane level:level yInvert:yInvert];
    }];
}
- (void)setStencilResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level {
    [self setStencilResolveTexture:texture slice:slice depthPlane:depthPlane level:level yInvert:NO];
}
- (void)setSampleCoverage:(float)coverage {
    [self _push:^(NMV2RenderCommandEncoder *e) { [e setSampleCoverage:coverage]; }];
}
- (void)setSampleCoverageInvert:(BOOL)invert {
    [self _push:^(NMV2RenderCommandEncoder *e) { [e setSampleCoverageInvert:invert]; }];
}
- (void)setSampleCoverage:(float)coverage invert:(BOOL)invert {
    [self _push:^(NMV2RenderCommandEncoder *e) { [e setSampleCoverage:coverage invert:invert]; }];
}
- (void)setSampleMask:(NSUInteger)mask {
    [self _push:^(NMV2RenderCommandEncoder *e) { [e setSampleMask:mask]; }];
}
- (void)setSamplePositions:(const MTLSamplePosition *)positions count:(NSUInteger)count { (void)positions; (void)count; }
- (void)setDepthStencilWriteDisabled:(BOOL)disabled {
    [self _push:^(NMV2RenderCommandEncoder *e) { [e setDepthStencilWriteDisabled:disabled]; }];
}""",
    )
    text = replace_once(
        text,
        """    if (!cb || !desc) return;
    NMV2RenderCommandEncoder *realEnc = (NMV2RenderCommandEncoder *)[cb renderCommandEncoderWithDescriptor:desc];
    if (!realEnc) return;
    NSUInteger idx = 0;
    for (NMV2DeferredRenderCommandEncoder *sub in subs) {
        if (idx > 0) {
            [realEnc _resetSubEncoderState];
        }
        [sub _replayInto:realEnc];
        ++idx;
    }
    [realEnc endEncoding];""",
        """    if (!cb || !desc) return;
    // When any deferred sub-encoder dynamically sets a resolve texture while penc has
    // MultisampleResolve/StoreAndMultisampleResolve with nil resolveTexture in desc,
    // open realEnc with MTLStoreActionUnknown for those attachments, replay all sub-encoders
    // (registering dynamic resolve targets), then apply the final pass store actions.
    BOOL anyDynamicResolve = NO;
    for (NMV2DeferredRenderCommandEncoder *sub in subs) {
        if (sub->_hasDeferredDynamicResolve) {
            anyDynamicResolve = YES;
            break;
        }
    }
    MTLRenderPassDescriptor *openDesc = desc;
    uint32_t deferredColorResolveMask = 0u;
    MTLStoreAction deferredColorActions[8]{};
    BOOL deferredDepthResolve = NO;
    MTLStoreAction deferredDepthAction = MTLStoreActionDontCare;
    BOOL deferredStencilResolve = NO;
    MTLStoreAction deferredStencilAction = MTLStoreActionDontCare;
    if (anyDynamicResolve) {
        openDesc = [desc copy];
        for (NSUInteger ci = 0u; ci < 8u; ++ci) {
            MTLRenderPassColorAttachmentDescriptor *ca = openDesc.colorAttachments[ci];
            if (ca && ca.texture && !ca.resolveTexture &&
                (ca.storeAction == MTLStoreActionMultisampleResolve ||
                 ca.storeAction == MTLStoreActionStoreAndMultisampleResolve)) {
                deferredColorResolveMask |= (1u << ci);
                deferredColorActions[ci] = ca.storeAction;
                ca.storeAction = MTLStoreActionUnknown;
            }
        }
        if (openDesc.depthAttachment && openDesc.depthAttachment.texture &&
            !openDesc.depthAttachment.resolveTexture &&
            (openDesc.depthAttachment.storeAction == MTLStoreActionMultisampleResolve ||
             openDesc.depthAttachment.storeAction == MTLStoreActionStoreAndMultisampleResolve)) {
            deferredDepthResolve = YES;
            deferredDepthAction = openDesc.depthAttachment.storeAction;
            openDesc.depthAttachment.storeAction = MTLStoreActionUnknown;
        }
        if (openDesc.stencilAttachment && openDesc.stencilAttachment.texture &&
            !openDesc.stencilAttachment.resolveTexture &&
            (openDesc.stencilAttachment.storeAction == MTLStoreActionMultisampleResolve ||
             openDesc.stencilAttachment.storeAction == MTLStoreActionStoreAndMultisampleResolve)) {
            deferredStencilResolve = YES;
            deferredStencilAction = openDesc.stencilAttachment.storeAction;
            openDesc.stencilAttachment.storeAction = MTLStoreActionUnknown;
        }
    }
    NMV2RenderCommandEncoder *realEnc = (NMV2RenderCommandEncoder *)[cb renderCommandEncoderWithDescriptor:openDesc];
    if (!realEnc) return;
    NSUInteger idx = 0;
    for (NMV2DeferredRenderCommandEncoder *sub in subs) {
        if (idx > 0) {
            [realEnc _resetSubEncoderState];
        }
        [sub _replayInto:realEnc];
        ++idx;
    }
    for (NSUInteger ci = 0u; ci < 8u; ++ci) {
        if ((deferredColorResolveMask & (1u << ci)) != 0u) {
            [realEnc setColorStoreAction:deferredColorActions[ci] atIndex:ci];
        }
    }
    if (deferredDepthResolve) {
        [realEnc setDepthStoreAction:deferredDepthAction];
    }
    if (deferredStencilResolve) {
        [realEnc setStencilStoreAction:deferredStencilAction];
    }
    [realEnc endEncoding];""",
    )

    # 13. MTLCompileOptions.additionalCompilerArguments passthrough (NSString and NSArray<NSString*>)
    #     + fix arm64 ABI cast for ALL 3 sourceLanguage call sites (uint8_t / C16@0:8).
    text = replace_once(
        text,
        """    NSUInteger srcLang = 0;
    const SEL srcLangSel = sel_registerName("sourceLanguage");
    if ([options respondsToSelector:srcLangSel]) {
        srcLang = ((NSUInteger (*)(id, SEL))objc_msgSend)(options, srcLangSel);
    }""",
        """    uint8_t srcLang = 0;
    const SEL srcLangSel = sel_registerName("sourceLanguage");
    if ([options respondsToSelector:srcLangSel]) {
        srcLang = ((uint8_t (*)(id, SEL))objc_msgSend)(options, srcLangSel);
    }""",
    )
    text = replace_once(
        text,
        """    const SEL srcLangSel = sel_registerName("sourceLanguage");
    if ([options respondsToSelector:srcLangSel]) {
        const NSUInteger srcLang = ((NSUInteger (*)(id, SEL))objc_msgSend)(options, srcLangSel);
        if (srcLang != 0) {""",
        """    const SEL srcLangSel = sel_registerName("sourceLanguage");
    if ([options respondsToSelector:srcLangSel]) {
        const uint8_t srcLang = ((uint8_t (*)(id, SEL))objc_msgSend)(options, srcLangSel);
        if (srcLang != 0) {""",
    )
    text = replace_once(
        text,
        """static NSString *nm_v2_msl_compile_args_ex(MTLCompileOptions *options,
                                           NSString **outCacheKeyArgs,
                                           BOOL allowRoPcm,
                                           BOOL *outUsedRoPcm) {
    if (outUsedRoPcm) *outUsedRoPcm = NO;
    NSUInteger srcLang = 0;
    const SEL srcLangSel = sel_registerName("sourceLanguage");
    if (options && [options respondsToSelector:srcLangSel]) {
        srcLang = ((NSUInteger (*)(id, SEL))objc_msgSend)(options, srcLangSel);
    }""",
        """static void nm_v2_append_additional_compiler_args(MTLCompileOptions *options,
                                                  NSMutableArray<NSString *> *args) {
    if (!options || !args) return;
    const SEL addArgsSel = sel_registerName("additionalCompilerArguments");
    if (![options respondsToSelector:addArgsSel]) return;
    id rawAddArgs = ((id (*)(id, SEL))objc_msgSend)(options, addArgsSel);
    if (!rawAddArgs) return;
    if ([rawAddArgs isKindOfClass:[NSString class]]) {
        NSString *trimmed = [(NSString *)rawAddArgs stringByTrimmingCharactersInSet:
            [NSCharacterSet whitespaceAndNewlineCharacterSet]];
        if (trimmed.length > 0) {
            [args addObject:trimmed];
        }
    } else if ([rawAddArgs isKindOfClass:[NSArray class]]) {
        for (id item in (NSArray *)rawAddArgs) {
            if ([item isKindOfClass:[NSString class]]) {
                NSString *trimmed = [(NSString *)item stringByTrimmingCharactersInSet:
                    [NSCharacterSet whitespaceAndNewlineCharacterSet]];
                if (trimmed.length > 0) {
                    [args addObject:trimmed];
                }
            }
        }
    }
}

static NSString *nm_v2_msl_compile_args_ex(MTLCompileOptions *options,
                                           NSString **outCacheKeyArgs,
                                           BOOL allowRoPcm,
                                           BOOL *outUsedRoPcm) {
    if (outUsedRoPcm) *outUsedRoPcm = NO;
    uint8_t srcLang = 0;
    const SEL srcLangSel = sel_registerName("sourceLanguage");
    if (options && [options respondsToSelector:srcLangSel]) {
        srcLang = ((uint8_t (*)(id, SEL))objc_msgSend)(options, srcLangSel);
    }""",
    )
    old_add_args_snippet = """        const SEL addArgsSel = sel_registerName("additionalCompilerArguments");
        if (options && [options respondsToSelector:addArgsSel]) {
            NSString *addArgs = ((id (*)(id, SEL))objc_msgSend)(options, addArgsSel);
            if (addArgs.length > 0) {
                [args addObject:addArgs];
            }
        }"""
    text = replace_once(text, old_add_args_snippet, "        nm_v2_append_additional_compiler_args(options, args);")
    old_add_args_snippet2 = """    const SEL addArgsSel = sel_registerName("additionalCompilerArguments");
    if (options && [options respondsToSelector:addArgsSel]) {
        NSString *addArgs = ((id (*)(id, SEL))objc_msgSend)(options, addArgsSel);
        if (addArgs.length > 0) {
            [args addObject:addArgs];
        }
    }"""
    text = replace_once(text, old_add_args_snippet2, "    nm_v2_append_additional_compiler_args(options, args);")

    # 14. Host-test introspection helpers for sampleMask/VFD dirty & yInvert format dispatch.
    text = replace_once(
        text,
        """extern "C" uint32_t nm_v2_host_test_texture_hw_sample_count(id<MTLTexture> tex) {
    return [(id)tex isKindOfClass:[NMV2Texture class]] ? nm_v2_tex_hw_sample_count((NMV2Texture *)tex) : 0u;
}""",
        """extern "C" uint32_t nm_v2_host_test_texture_hw_sample_count(id<MTLTexture> tex) {
    return [(id)tex isKindOfClass:[NMV2Texture class]] ? nm_v2_tex_hw_sample_count((NMV2Texture *)tex) : 0u;
}

extern "C" BOOL nm_v2_host_test_verify_sample_mask_vbuf_dirty(id<MTLRenderCommandEncoder> encObj) {
    if (![(id)encObj isKindOfClass:[NMV2RenderCommandEncoder class]]) return NO;
    NMV2RenderCommandEncoder *enc = (NMV2RenderCommandEncoder *)encObj;
    NMV2RenderPipelineState *dummyPso = [[NMV2RenderPipelineState alloc] init];
    dummyPso->_vertexAttrCount = 2u;
    NMV2RenderPipelineState *savedPso = enc->_pipeline;
    enc->_pipeline = dummyPso;
    BOOL ok = YES;
    enc->_pipelineStateDirty = NO; enc->_vertexBuffersDirty = NO;
    [(id)enc setSampleMask:0x3u];
    ok = ok && enc->_pipelineStateDirty && enc->_vertexBuffersDirty;
    enc->_pipelineStateDirty = NO; enc->_vertexBuffersDirty = NO;
    [(id)enc setSampleCoverage:0.5f];
    ok = ok && enc->_pipelineStateDirty && enc->_vertexBuffersDirty;
    enc->_pipelineStateDirty = NO; enc->_vertexBuffersDirty = NO;
    [(id)enc setSampleCoverageInvert:YES];
    ok = ok && enc->_pipelineStateDirty && enc->_vertexBuffersDirty;
    enc->_pipelineStateDirty = NO; enc->_vertexBuffersDirty = NO;
    [(id)enc setSampleCoverage:0.75f invert:NO];
    ok = ok && enc->_pipelineStateDirty && enc->_vertexBuffersDirty;
    enc->_pipeline = savedPso;
    enc->_pipelineStateDirty = NO;
    return ok;
}

extern "C" int nm_v2_host_test_yflip_format_class(uint64_t mtlPixelFormat) {
    const uint16_t fmt = nm_v2_map_mtl_pixel_format(mtlPixelFormat);
    if (fmt == 0u || nm_v2_is_depth_stencil_format(fmt)) return -1;
    if (nm_v2_is_unsigned_integer_nm_format(fmt)) return 1;
    if (nm_v2_is_signed_integer_nm_format(fmt)) return 2;
    return 0;
}""",
    )
    return text


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    prepare(args.source, args.output)
