#pragma once

bool XnuDisplay::createExternalHead(IOService *provider)
{
    if (!fDpuSmmuReady || !fDpuMdp || !fDpuCursorReady || !fDpuCtlLock || !fDpuPtVa)
        return false;
    XnuDisplay *display = OSTypeAlloc(XnuDisplay);
    OSDictionary *properties = OSDictionary::withCapacity(8);
    const bool initialized = display && properties && display->init(properties);
    OSSafeReleaseNULL(properties);
    if (!initialized) {
        OSSafeReleaseNULL(display);
        return false;
    }
    display->fPanel = this;
    display->setProperty("IOClass", "AppleParavirtDisplay");
    display->setProperty("IOProviderClass", "AppleParavirtGPU");
    display->setProperty("IOMatchCategory", "X1EExternalDisplay");
    display->setLocation("1");
    const bool attached = display->attach(provider);
    if (!attached || !display->start(provider)) {
        if (attached) display->detach(provider);
        display->release();
        return false;
    }
    __atomic_store_n(&fExternalHead, display, __ATOMIC_RELEASE);
    IOLog("X1EExternal: registered secondary framebuffer\n");
    return true;
}

bool XnuDisplay::startExternalHead(IOService *provider)
{
    fVideo = fPanel->fVideo;
    fVideo.v_baseAddr = 0;
    fVideo.v_width = fRenderWidth = fPanelWidth = 2560u;
    fVideo.v_height = fRenderHeight = fPanelHeight = 1600u;
    fVideo.v_rowBytes = fRenderWidth * 4u;
    fHostMaxHz = fRefreshHz = 144u;
    fDpuMdp = fPanel->fDpuMdp;
    fDpuCb = fPanel->fDpuCb;
    fDpuPtVa = fPanel->fDpuPtVa;
    fDpuCtlLock = fPanel->fDpuCtlLock;
    fDpuCursorVa = fPanel->fDpuCursorVa + 16384u;
    fDpuCursorFmt = fPanel->fDpuCursorFmt;
    fDpuCursorUnpack = fPanel->fDpuCursorUnpack;
    fDpuVigOrigOp = fPanel->fDpuVigOrigOp;
    fDpuVigOrigUbwc = fPanel->fDpuVigOrigUbwc;
    fDpuVigOrigFetch = fPanel->fDpuVigOrigFetch;
    fDpuFlipMode = 2u;
    fDpuSmmuReady = fDpuCursorReady = true;
    fScanoutLock = IOLockAlloc();
    fSwCursor = static_cast<uint32_t *>(IOMalloc(65536u));
    fCopyLock = IOLockAlloc();
    thread_t copier = nullptr;
    const bool started = fCopyLock && fScanoutLock && fSwCursor &&
                         kernel_thread_start(copyThreadMain, this, &copier) == KERN_SUCCESS;
    if (started) {
        thread_precedence_policy_data_t policy = {31};
        thread_policy_set(copier, THREAD_PRECEDENCE_POLICY, reinterpret_cast<thread_policy_t>(&policy),
                          THREAD_PRECEDENCE_POLICY_COUNT);
        thread_deallocate(copier);
        setProperty("SupportRelbufInfoCb", 1ULL, 32);
        if (IOMobileFramebufferLegacy::start(provider)) return true;
        stopCopies();
    } else if (fCopyLock) {
        IOLockFree(fCopyLock);
        fCopyLock = nullptr;
    }
    if (fScanoutLock) IOLockFree(fScanoutLock);
    if (fSwCursor) IOFree(fSwCursor, 65536u);
    return false;
}

void XnuDisplay::setExternalVsync(bool enabled)
{
    const uint32_t bit = __atomic_load_n(&fExternalIrqBit, __ATOMIC_ACQUIRE);
    if (!bit || !fPanel || !fDpuMdp) return;
    enabled = enabled && fDpuVblSource && __atomic_load_n(&gX1EExternalIrq, __ATOMIC_ACQUIRE) &&
              __atomic_load_n(&fPanel->fDpuIrqActive, __ATOMIC_ACQUIRE);
    if (enabled) {
        fDpuMdp[0x18u / 4u] = bit;
        __atomic_store_n(&fDpuIrqTripped, false, __ATOMIC_RELEASE);
        __atomic_store_n(&fDpuIrqActive, true, __ATOMIC_RELEASE);
        fDpuMdp[0x10u / 4u] |= bit;
    } else {
        fDpuMdp[0x10u / 4u] &= ~bit;
        __atomic_store_n(&fDpuIrqActive, false, __ATOMIC_RELEASE);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    setProperty("X1EDpuIrqEnabled", enabled);
}

IOReturn XnuDisplay::externalLinkGated(OSObject *owner, void *state, void *, void *, void *)
{
    auto *display = static_cast<XnuDisplay *>(owner);
    auto *link = static_cast<x1e_typec_dp::Dp0State *>(state);
    if (!display->fPanel) return kIOReturnBadArgument;
    if (!link) {
        __atomic_store_n(&display->fExternalOnline, 0u, __ATOMIC_RELEASE);
        display->setExternalVsync(false);
        __atomic_store_n(&display->fExternalIrqBit, 0u, __ATOMIC_RELEASE);
        display->fDpuPll = false;
        display->hotPlug_notify(0);
        display->setProperty("X1EExternalOnline", false);
        display->setProperty("X1EExternalFetch", false);
        return kIOReturnSuccess;
    }
    const auto &mode = link->mode;
    const uint32_t total = uint32_t(mode.htotal) * mode.vtotal;
    if (!total || !x1e_typec_dp::externalModeFits(mode, link->linkMbps, link->linkLanes) ||
        !(link->activeOptions & x1e_typec_dp::kMirOptDualFetch)) return kIOReturnBadArgument;
    display->fDpuIntfOff = link->hardware().intfBase();
    const bool rates = __atomic_load_n(&gX1EExternalRates, __ATOMIC_ACQUIRE);
    display->fExternalTimings.build(mode, link->edid, link->edidLen, rates ? link->linkMbps : 0u, link->linkLanes);
    display->setExternalPanel(*link);
    display->setExternalTiming(mode);
    display->fHostMaxHz = display->fRefreshHz;
    if (!display->createDisplayAttributes()) return kIOReturnError;
    display->setProperty("IODisplayEDID", link->edid, link->edidLen);
    display->setProperty("X1EExternalOnline", true);
    __atomic_store_n(&display->fExternalOnline, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&display->fExternalIrqBit, link->hardware().underrun << 1u, __ATOMIC_RELEASE);
    display->setExternalVsync(true);
    display->scheduleNextVBL();
    display->hotPlug_notify(1);
    IOLog("X1EExternal: hotplug port=%u %ux%u rate=%u timings=%u sink=%s\n", link->portIndex, mode.hdisplay,
          mode.vdisplay, display->fRefreshHz, display->fTimingCount,
          display->fExternalId.mfg[0] ? display->fExternalId.name : "CYS");
    return kIOReturnSuccess;
}

// Panel size and identity follow the sink. The head is offline here, so neither the copy thread nor the cursor uses them.
void XnuDisplay::setExternalPanel(const x1e_typec_dp::Dp0State &link)
{
    if (x1e_typec_dp::isCysPanel(link.edidSum) ||
        !x1e_typec_dp::externalIdentity(link.edid, link.edidLen, fExternalId)) fExternalId = {};
    IOLockLock(fScanoutLock);
    fVideo.v_width = fRenderWidth = fPanelWidth = link.mode.hdisplay;
    fVideo.v_height = fRenderHeight = fPanelHeight = link.mode.vdisplay;
    fVideo.v_rowBytes = fRenderWidth * 4u;
    fExternalWidth = fExternalHeight = 0;
    fDpuScaledW = fDpuScaledH = 0;
    IOLockUnlock(fScanoutLock);
}

void XnuDisplay::setExternalTiming(const x1e_typec_dp::VideoMode &mode)
{
    fDpuVTotal = mode.vtotal;
    fDpuVStart = mode.vtotal - mode.vdisplay;
    fDpuMilliHz = x1e_typec_dp::modeMilliHz(mode);
    __atomic_store_n(&fExternalFast, x1e_typec_dp::externalIsFast(mode), __ATOMIC_RELEASE);
    fRefreshHz = (fDpuMilliHz + 500u) / 1000u;
    fDpuPll = true;
    fVBLDue = fPrevVblTs = fLastVSyncStamp = 0;
    fPeriodEst.reset();
    setProperty("X1EExternalHz", fRefreshHz, 32);
    setProperty("X1EDpuPanelMilliHz", fDpuMilliHz, 32);
}

IOReturn XnuDisplay::switchExternalRate(uint32_t hz)
{
    using namespace x1e_typec_dp;
    auto *link = __atomic_load_n(&gDp0State, __ATOMIC_ACQUIRE);
    if (!link || !fPanel || !__atomic_load_n(&fExternalOnline, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&gX1EExternalRates, __ATOMIC_ACQUIRE)) return kIOReturnOffline;
    if (!IOLockTryLock(link->lock)) return kIOReturnBusy;
    auto connected = [&]() {
        return link->pipeActive && link->linkTrained && (link->linkMbps == 5400u || link->linkMbps == 8100u) && link->linkLanes == 4u &&
               link->activeOptions == (kDesktopOptions | kMirOptDualFetch) &&
               gX1EDpConnectors.candidate() == link->portIndex &&
               gX1EDpConnectors.changes() == link->generation &&
               desktopPort(gX1EDpConnectors.info(link->portIndex));
    };
    if (!connected() || fDpuIntfOff != link->hardware().intfBase()) {
        IOLockUnlock(link->lock);
        return kIOReturnOffline;
    }
    if (!gX1EWdogLock || !IOLockTryLock(gX1EWdogLock)) {
        IOLockUnlock(link->lock);
        return kIOReturnBusy;
    }
    const bool ownTimer = !__atomic_load_n(&gX1EHwWdogState, __ATOMIC_ACQUIRE);
    if (ownTimer && x1eSetHardwareWatchdogLocked(1)) {
        IOLockUnlock(gX1EWdogLock);
        IOLockUnlock(link->lock);
        return kIOReturnNotReady;
    }
    const auto &hardware = link->hardware();
    const uint32_t previous = fRefreshHz;
    const uint32_t counter = (fDpuIntfOff + x1e_typec_dp::kIntfFrameCount) / 4u;
    setExternalVsync(false);
    fVBL->cancelTimeout();
    IOLockLock(fDpuCtlLock);
    __atomic_fetch_or(&gX1EDp0Mirror, kRetiming, __ATOMIC_RELEASE);
    IOLockUnlock(fDpuCtlLock);
    auto apply = [&](uint32_t target) {
        if (!connected()) return false;
        dp0WriteStateCtrl(hardware, 0x100u);
        IOSleep(32);
        dp0WriteStateCtrl(hardware, 0u);
        IOLockLock(fDpuCtlLock);
        dpuMirrorDisable(fDpuMdp, hardware);
        IOLockUnlock(fDpuCtlLock);
        IOSleep(40);
        char clock[96] = {}, health[96] = {};
        if (!connected() || ctrlDp0TpgLocked(link, true, true, target == 60u ? 0u : target) ||
            dp0PrepDpuSourceLocked(link, clock, sizeof(clock), link->activeOptions) || !connected()) return false;
        dp0WriteStateCtrl(hardware, kDpStateSendVideo);
        IOLockLock(fDpuCtlLock);
        if (link->linkMbps == 8100u) dpuExternalDither(fDpuMdp, link->bpp == 18u);
        dpuRetiming(fDpuMdp, link->mode, hardware);
        __asm__ volatile("dsb sy" ::: "memory");
        IOLockUnlock(fDpuCtlLock);
        link->desktopPrepared = false;
        link->streamReady = true;
        IOSleep(38);
        fDpuMdp[kMdpIntrClear / 4u] = hardware.underrun;
        const uint32_t startFrame = fDpuMdp[counter];
        const uint64_t start = mach_absolute_time();
        IOSleep(125);
        const uint32_t frames = fDpuMdp[counter] - startFrame;
        uint64_t elapsed = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - start, &elapsed);
        const bool healthy = connected() && dp0HealthString(health, sizeof(health), link->linkLanes, hardware);
        const uint32_t underrun = fDpuMdp[kMdpIntrStatus / 4u] & hardware.underrun;
        const uint32_t flush = fDpuMdp[(kMdpCtl1 + kCtlFlush) / 4u] & (kCtlFlushIntf | kCtlFlushPeriph);
        const bool pixels = fDpuMdp[(fDpuIntfOff + 0x180u) / 4u] & fDpuMdp[(kMdpLm2 + 0x310u) / 4u] & 0x200u;
        const bool valid = healthy && !underrun && !flush && pixels &&
                           fDpuMdp[(fDpuIntfOff + kIntfTimingEn) / 4u] && !(fDpuCb[0x58u / 4u] & kDpuSmmuFaultMask) &&
                           validFrameSample(frames, elapsed, target) && connected();
        snprintf(link->status, sizeof(link->status),
                 "extend %s port=%u intf=%u hz=%u bpp=%u pclk=%u frames=%u elapsedUs=%llu under=%u flush=%x pixels=%u %s %s",
                 valid ? "on" : "failed", link->portIndex, hardware.intf, target, link->bpp, link->mode.pclkKhz,
                 frames, (unsigned long long)(elapsed / 1000u), underrun, flush, pixels, health, clock);
        IOLog("X1EExternal: %s\n", link->status);
        return valid;
    };
    const bool changed = apply(hz);
    if (changed || apply(previous)) {
        setExternalTiming(link->mode);
        IOLockLock(fDpuCtlLock);
        __atomic_fetch_and(&gX1EDp0Mirror, ~kRetiming, __ATOMIC_RELEASE);
        IOLockUnlock(fDpuCtlLock);
        setExternalVsync(true);
        flushSwapInfoRing_gated();
        iomfbSetDisplayRefreshProperties(this);
    } else {
        fDpuPll = false;
        __atomic_add_fetch(&gX1EDpRecoveries, 1u, __ATOMIC_RELEASE);
        IOLog("X1EExternal: rate %u failed, requesting guarded reconnect\n", hz);
    }
    scheduleNextVBL();
    int disarmError = 0;
    if (ownTimer) {
        for (unsigned attempt = 0; attempt < 3u; ++attempt) {
            if (attempt) IOSleep(1);
            disarmError = x1eSetHardwareWatchdogLocked(0);
            if (!disarmError) break;
        }
        if (disarmError) {
            const size_t used = strlen(link->status);
            snprintf(link->status + used, sizeof(link->status) - used, " watchdog_disarm_error=%d", disarmError);
            IOLog("X1EExternal: hardware watchdog disarm failed after 3 attempts, error=%d\n", disarmError);
        }
    }
    fPanel->setProperty("X1EDp0Status", link->status);
    IOLockUnlock(gX1EWdogLock);
    IOLockUnlock(link->lock);
    return changed && !disarmError ? kIOReturnSuccess : kIOReturnIOError;
}

bool XnuDisplay::flipExternalLocked(uint32_t iova, uint32_t stride, uint32_t fmt, uint32_t unpack,
                                    uint32_t width, uint32_t height)
{
    using namespace x1e_typec_dp;
    const uint32_t options = __atomic_load_n(&gX1EDp0Mirror, __ATOMIC_ACQUIRE);
    if (!__atomic_load_n(&fExternalOnline, __ATOMIC_ACQUIRE) || !options || (options & kRetiming) || !fPanel->fDpuSmmuReady)
        return false;
    if (!(options & kIndependentFetch) || width != fExternalWidth || height != fExternalHeight) {
        if (__atomic_load_n(&fExternalFast, __ATOMIC_ACQUIRE) &&
            !dpuFastSourceFits(width, height, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height))) return false;
        if (!dpuExternalGeometry(fDpuMdp, options, width, height, uint32_t(fVideo.v_width),
                                 uint32_t(fVideo.v_height))) return false;
        fExternalWidth = width;
        fExternalHeight = height;
        dpuExternalCursorLayer(fDpuMdp, options, false);
    }
    programVig01LinearLocked(iova, stride, fmt, unpack);
    __asm__ volatile("dsb sy" ::: "memory");
    fDpuMdp[(kMdpCtl1 + kCtlFlush) / 4u] = mirrorPipeFlush(options);
    __asm__ volatile("dsb sy" ::: "memory");
    __atomic_store_n(&gX1EDp0Mirror, options | kIndependentFetch, __ATOMIC_RELEASE);
    return true;
}
