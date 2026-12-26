/* SPDX-License-Identifier: MIT */
/* SnapI2CHIDBus: the MMIO and transport hooks, start, the poll loop and its SNAP_I2C_HID_LATENCY scheduling, the
 * state and progress logs, and yielding to an event driver. Part of SnapI2CHID.cpp's translation unit, included
 * there in order; not compiled on its own. */

/* --------------------------------------------------------------- bus ---- */

/* The only MMIO in this file. tools/test-snap-i2c-hid-start.cpp defines these
 * two to its controller model; the kext uses the plain volatile accesses. */
#ifndef SNAP_I2C_HID_MMIO_READ
#define SNAP_I2C_HID_MMIO_READ(base, offset) ((base)[(offset) / 4])
#define SNAP_I2C_HID_MMIO_WRITE(base, offset, value) ((base)[(offset) / 4] = (value))
#endif

uint32_t SnapI2CHIDBus::ioRead32(void *ctx, uint32_t offset)
{
    SnapI2CHIDBus *self = static_cast<SnapI2CHIDBus *>(ctx);
    return SNAP_I2C_HID_MMIO_READ(self->fBase, offset);
}

void SnapI2CHIDBus::ioWrite32(void *ctx, uint32_t offset, uint32_t value)
{
    SnapI2CHIDBus *self = static_cast<SnapI2CHIDBus *>(ctx);
    SNAP_I2C_HID_MMIO_WRITE(self->fBase, offset, value);
}

uint64_t SnapI2CHIDBus::ioNowUs(void *)
{
    uint64_t abs, ns;
    clock_get_uptime(&abs);
    absolutetime_to_nanoseconds(abs, &ns);
    return ns / 1000u;
}

void SnapI2CHIDBus::ioDelayUs(void *, uint32_t us)
{
#if SNAP_I2C_HID_LATENCY
    /* T4: whole milliseconds asleep and the remainder the way the status polls already wait (IODelay below 1 ms):
     * a 52-byte input read waits 1 ms + 193 us, not 2 ms. */
    if (us >= 1000u)
        IOSleep(us / 1000u);
    if (us % 1000u)
        IODelay(us % 1000u);
#else
    /* Transfers wait their nominal wire time (about 1.5 ms for a 64-byte
     * input read): sleep for whole milliseconds, spin only below that. */
    if (us >= 1000u)
        IOSleep((us + 999u) / 1000u);
    else
        IODelay(us);
#endif
}

int SnapI2CHIDBus::attention(void *ctx)
{
    SnapI2CHIDBus *self = static_cast<SnapI2CHIDBus *>(ctx);
    uint32_t level = *self->fAttention & 1u;     /* TLMM GPIO_IN_OUT bit 0: input */
    return self->fAttentionActiveLow ? level == 0u : level == 1u;
}

/* Called from i2c_hid_step() while holding leaf gGeniBusLock: buffer the report
 * locally without touching IOHIDFamily / DriverKit locks. flushPendingReports()
 * delivers queued reports in FIFO order on WL_i after gGeniBusLock is released. */
void SnapI2CHIDBus::deliver(void *ctx, const uint8_t *report, uint32_t len)
{
    SnapI2CHIDBus *self = static_cast<SnapI2CHIDBus *>(ctx);
    /* 休眠/停机阶段立即丢弃，避免队列积压或在睡眠切换期向 IOHIDFamily 派发 */
    if (__atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&self->fSystemSuspended, __ATOMIC_ACQUIRE))
        return;
    if (self->fPendingReports)
        self->fPendingReports->enqueue(report, len);
}

/* The producer claimed the queue inside its transport lock. Copy one report
 * before releasing the slot, then call HID without the shared GENI lock. */
void SnapI2CHIDBus::flushPendingReports()
{
    if (!fPendingReports)
        return;
    SnapHIDReportQueue::Report current;
    for (;;) {
        {
            GeniBusLockGuard busGuard;
            const bool stop = __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) ||
                              __atomic_load_n(&fSystemSuspended, __ATOMIC_ACQUIRE);
            if (!fPendingReports->next(current, stop))
                return;
        }
        const uint8_t *report = current.data;
        const uint32_t len = current.len;
#if X1E_TRACKPAD_TEST
        cancelTrackpadTest();
#endif
        if (fDev && __atomic_load_n(&fDev->state, __ATOMIC_RELAXED) == I2C_HID_S_RUNNING)
            x1eNoteUserInteraction();
        if (fKeyboard)
            fKeyboard->handleReport(report, len);
        if (fPointer)
            fPointer->handleReport(report, len);
        if (fTouchscreen)
            fTouchscreen->handleReport(report, len);
        if (fHID)
            fHID->deliverReport(report, len);
    }
}

bool SnapI2CHIDBus::readU32(const char *key, uint32_t *out, uint32_t count) const
{
    OSData *data = OSDynamicCast(OSData, fProvider->getProperty(key));
    if (!data || data->getLength() != count * sizeof(uint32_t))
        return false;
    const uint8_t *p = static_cast<const uint8_t *>(data->getBytesNoCopy());
    for (uint32_t i = 0; i < count; i++)
        out[i] = (uint32_t)p[4 * i] | (uint32_t)p[4 * i + 1] << 8 |
                 (uint32_t)p[4 * i + 2] << 16 | (uint32_t)p[4 * i + 3] << 24;
    return true;
}

OSString *SnapI2CHIDBus::copyProduct() const
{
    OSData *data = OSDynamicCast(OSData, fProvider->getProperty("snapintosh,hid-product"));
    if (data && data->getLength() > 1 && data->getLength() < 64) {
        char name[64];
        bcopy(data->getBytesNoCopy(), name, data->getLength());
        name[data->getLength() - 1] = 0;
        return OSString::withCString(name);
    }
    return OSString::withCString("I2C HID Device");
}

bool SnapI2CHIDBus::start(IOService *provider)
{
    uint32_t address = 0, descReg = 0, vidpid[2] = {0, 0}, att[2], poll = 8000;

    if (!IOService::start(provider))
        return false;
    fProvider = provider;
    if (!readU32("snapintosh,hid-address", &address) || address > 0x7f ||
        !readU32("snapintosh,hid-descriptor-reg", &descReg) || descReg > 0xffff) {
        IOLog(LOG_PREFIX "node lacks hid-address/hid-descriptor-register\n");
        goto fail;
    }
    (void)readU32("snapintosh,hid-vendor-product", vidpid, 2);
    (void)readU32("snapintosh,bus-hz", &fBusHz);
    (void)readU32("snapintosh,poll-us", &poll);
    (void)readU32("snapintosh,irq-policy", &fPolicy);

    /* Map GENI serial-engine page: prefer explicit snapintosh,geni-phys (u64) on X1E80100
     * where /arm-io ranges must remain a single 24-byte GIC entry, else fall back to reg[0]. */
    {
        uint32_t geniPhys32[2] = {0, 0};
        if (readU32("snapintosh,geni-phys", geniPhys32, 2)) {
            IOPhysicalAddress phys = (IOPhysicalAddress)geniPhys32[0] | ((IOPhysicalAddress)geniPhys32[1] << 32);
            IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(phys, GENI_WINDOW_BYTES, kIODirectionInOut);
            if (md) {
                fRegs = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
                md->release();
            }
        } else {
            fRegs = provider->mapDeviceMemoryWithIndex(0);
        }
    }
    if (!fRegs || fRegs->getLength() < GENI_WINDOW_BYTES ||
        (fRegs->getPhysicalAddress() & (GENI_WINDOW_BYTES - 1))) {
        IOLog(LOG_PREFIX "cannot map the serial-engine page\n");
        goto fail;
    }
    fBase = reinterpret_cast<volatile uint32_t *>(fRegs->getVirtualAddress());
    fLocation = (uint32_t)(fRegs->getPhysicalAddress() & 0xffffff00u) | address;
    if (readU32("snapintosh,attention", att, 2)) {
        uint32_t gpioPhys32[2] = {0, 0};
        if (readU32("snapintosh,gpio-phys", gpioPhys32, 2)) {
            IOPhysicalAddress gphys = (IOPhysicalAddress)gpioPhys32[0] | ((IOPhysicalAddress)gpioPhys32[1] << 32);
            fGpioPhys = gphys;
            if (gphys >= kX1ETlmmPhysBase && ((gphys - kX1ETlmmPhysBase) % kX1ETlmmPinStride) == 0) {
                uint64_t pin = (gphys - kX1ETlmmPhysBase) / kX1ETlmmPinStride;
                if (pin < kX1ETlmmNumPins)
                    fGpioPin = (uint32_t)pin;
            }
            IOMemoryDescriptor *gmd = IOMemoryDescriptor::withPhysicalAddress(gphys, 0x1000, kIODirectionInOut);
            if (gmd) {
                fGpio = gmd->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
                gmd->release();
            }
        } else {
            fGpio = provider->mapDeviceMemoryWithIndex(1);
        }
        if (fGpio && !(att[0] & 3u) && att[0] + 4u <= fGpio->getLength()) {
            fAttention = reinterpret_cast<volatile uint32_t *>(fGpio->getVirtualAddress() + att[0]);
            fAttentionActiveLow = att[1] != 0;
            if (fGpioPin < kX1ETlmmNumPins && !x1e_tlmm_is_reserved_pin(fGpioPin)) {
                const volatile uint32_t *gregs = reinterpret_cast<const volatile uint32_t *>(fGpio->getVirtualAddress());
                IOLog(LOG_PREFIX "addr 0x%02x GPIO %u init: CTL=0x%x IO=0x%x INTR_CFG=0x%x INTR_STS=0x%x\n",
                      (uint32_t)address, fGpioPin,
                      gregs[kX1ETlmmRegCtl / 4u], gregs[kX1ETlmmRegInOut / 4u],
                      gregs[kX1ETlmmRegIntrCfg / 4u], gregs[kX1ETlmmRegIntrStatus / 4u]);
            }
        } else {
            IOLog(LOG_PREFIX "attention property without a usable reg[1]; polling the bus\n");
        }
    }

    X1EHidIrqManager::instance().ensureInit();

    fDev = static_cast<struct i2c_hid_dev *>(IOMallocZero(sizeof(*fDev)));
    fPendingReports = static_cast<SnapHIDReportQueue *>(IOMallocZero(sizeof(*fPendingReports)));
    fWorkLoop = IOWorkLoop::workLoop();
    fGate = IOCommandGate::commandGate(this);
    fTimer = IOTimerEventSource::timerEventSource(this, timerAction);
    fIrqSource = IOInterruptEventSource::interruptEventSource(this, irqAction);
    fPublish = thread_call_allocate(publishCall, this);
    if (!fDev || !fPendingReports || !fWorkLoop || !fGate || !fTimer || !fIrqSource || !fPublish ||
        fWorkLoop->addEventSource(fGate) != kIOReturnSuccess ||
        fWorkLoop->addEventSource(fTimer) != kIOReturnSuccess ||
        fWorkLoop->addEventSource(fIrqSource) != kIOReturnSuccess)
        goto fail;
    fIrqSource->enable();

    i2c_hid_default_config(&fCfg, (uint8_t)address, (uint16_t)descReg);
    fCfg.expect_vendor = (uint16_t)vidpid[0];
    fCfg.expect_product = (uint16_t)vidpid[1];
    if (poll >= 1000u && poll <= 100000u)
        fCfg.poll_us = poll;
#if SNAP_I2C_HID_LATENCY
    {   /* T1: snap_i2c_active_us=0 keeps the configured period throughout; anything else at least 2 ms */
        uint32_t active = SNAP_I2C_HID_ACTIVE_POLL_US;
        (void)PE_parse_boot_argn("snap_i2c_active_us", &active, sizeof(active));
        if (active && active < SNAP_I2C_HID_MIN_POLL_US)
            active = SNAP_I2C_HID_MIN_POLL_US;
        fActiveUs = active;
    }
#endif
    fStartUs = ioNowUs(this);
    if (fGate->runAction(gatedStart) != kIOReturnSuccess)
        goto fail;
    registerService();
    fTimer->setTimeoutUS(1);
    return true;
fail:
    releaseAll();
    IOService::stop(provider);
    return false;
}

IOReturn SnapI2CHIDBus::gatedStart(OSObject *owner, void *, void *, void *, void *)
{
    SnapI2CHIDBus *self = static_cast<SnapI2CHIDBus *>(owner);
    {
        GeniBusLockGuard busGuard;
        const struct geni_i2c_io io = {self, ioRead32, ioWrite32, ioNowUs, ioDelayUs};
        int r = geni_i2c_start(&self->fBus, &io, self->fBusHz, self->fPolicy);
        const struct geni_i2c *b = &self->fBus;
        if (r != GENI_I2C_OK) {
            /* The registers as found, before any write (geni-i2c.h); no further MMIO. */
            IOLog(LOG_PREFIX "controller refused (%s): status 0x%x irq 0x%x irq-en 0x%x tx 0x%x rx 0x%x, "
                  "recovered %u words\n", geni_i2c_result_name(r), b->found_status, b->found_irq,
                  b->found_irq_en, b->found_tx_fifo, b->found_rx_fifo, b->stats.recovered_words);
            return kIOReturnNotReady;
        }
        if (b->recovered)
            IOLog(LOG_PREFIX "recovered a previous run's controller state: status 0x%x irq 0x%x irq-en 0x%x "
                  "tx 0x%x rx 0x%x; discarded %u words, %u cancels, %u aborts\n", b->found_status,
                  b->found_irq, b->found_irq_en, b->found_tx_fifo, b->found_rx_fifo,
                  b->stats.recovered_words, b->stats.cancels, b->stats.aborts);
        if (i2c_hid_begin(self->fDev, &self->fBus, &self->fCfg, deliver, self) != I2C_HID_R_OK) {
            (void)geni_i2c_stop(&self->fBus);
            return kIOReturnBadArgument;
        }
        if (self->fAttention)
            i2c_hid_set_attention(self->fDev, attention, self);
    }
    self->registerSleepHooks();
    IOLog(LOG_PREFIX "addr 0x%02x clock 0x%x scl 0x%x fifo %u/%u policy %u%s\n",
          self->fCfg.address, self->fBus.clock_cfg, self->fBus.scl_counters,
          self->fBus.tx_fifo_words, self->fBus.rx_fifo_words, self->fPolicy,
          self->fAttention ? " attention" : "");
    return kIOReturnSuccess;
}

namespace {
static IOLock *gHidSleepListLock = nullptr;
static SnapI2CHIDBus *gHidBuses[8] = {};
} // namespace

void SnapI2CHIDBus::registerSleepHooks()
{
    if (!gHidSleepListLock)
        gHidSleepListLock = IOLockAlloc();
    if (gHidSleepListLock) IOLockLock(gHidSleepListLock);
    if (fSleepSlot < 0) {
        for (int i = 0; i < 8; i++) {
            if (!gHidBuses[i]) {
                gHidBuses[i] = this;
                fSleepSlot = i;
                break;
            }
        }
    }
    if (gHidSleepListLock) IOLockUnlock(gHidSleepListLock);

    if (X1EPlatformShared *shared = x1ePlatformSharedInit()) {
        __atomic_store_n(&shared->hidPreSleepFn, SnapI2CHIDBus::preSleepAll, __ATOMIC_RELEASE);
        __atomic_store_n(&shared->hidPostWakeFn, SnapI2CHIDBus::postWakeAll, __ATOMIC_RELEASE);
    }
}

void SnapI2CHIDBus::unregisterSleepHooks()
{
    if (fSleepSlot < 0)
        return;
    if (gHidSleepListLock) IOLockLock(gHidSleepListLock);
    if (fSleepSlot >= 0 && fSleepSlot < 8 && gHidBuses[fSleepSlot] == this)
        gHidBuses[fSleepSlot] = nullptr;
    fSleepSlot = -1;
    if (gHidSleepListLock) IOLockUnlock(gHidSleepListLock);
}

static IOReturn snapAttemptGateBounded(IOCommandGate *gate, IOCommandGate::Action action,
                                        uint32_t maxWaitMs, uint32_t *waitedMsOut)
{
    uint32_t waited = 0u;
    IOReturn rc = gate->attemptAction(action);
    while (rc == kIOReturnCannotLock && waited < maxWaitMs) {
        IOSleep(2);
        waited += 2u;
        rc = gate->attemptAction(action);
    }
    if (waitedMsOut)
        *waitedMsOut = waited;
    return rc;
}

IOReturn SnapI2CHIDBus::gatedPreSleep(OSObject *owner, void *, void *, void *, void *)
{
    auto *self = static_cast<SnapI2CHIDBus *>(owner);
#if X1E_TRACKPAD_TEST
    self->cancelTrackpadTest();
#endif
    __atomic_store_n(&self->fSystemSuspended, true, __ATOMIC_RELEASE);
    if (self->fIrqSlot >= 0)
        X1EHidIrqManager::instance().core.disarmSlot(self->fIrqSlot);
    if (self->fTimer)
        self->fTimer->cancelTimeout();
    /* 不在持有 gIOPMWorkLoop + fWorkLoop 时同步触发 releaseKeys()，改为醒后首拍在纯 workLoop 补清 */
    __atomic_store_n(&self->fWakeReleaseKeys, true, __ATOMIC_RELEASE);
    {
        /* 有界叶锁屏障：等待在途 request() 结束 GENI I2C 并排空硬件 FIFO，绝不无限阻塞 PM 线程 */
        GeniBusTryLockGuard busGuard(20u);
        if (busGuard.locked) {
            if (self->fDev && self->fAttention && attention(self)) {
                for (int i = 0; i < 4 && attention(self); i++)
                    (void)i2c_hid_step(self->fDev);
            }
            if (self->fPendingReports) {
                self->fPendingReports->count = 0;
                self->fPendingReports->flushing = false;
            }
        } else {
            IOLog("[x1e-sleep] HID preSleep addr=0x%02x skip drain (bus lock busy)\n", self->fCfg.address);
        }
    }
    return kIOReturnSuccess;
}

IOReturn SnapI2CHIDBus::gatedPostWake(OSObject *owner, void *, void *, void *, void *)
{
    auto *self = static_cast<SnapI2CHIDBus *>(owner);
    /* 避免在 WillPowerOn (仍持 gIOPMWorkLoop) 阶段直接读派发报告；交由 5 ms 后的纯 workLoop step() 统一排空并重挂 IRQ */
    __atomic_store_n(&self->fWakeReleaseKeys, true, __ATOMIC_RELEASE);
    __atomic_store_n(&self->fSystemSuspended, false, __ATOMIC_RELEASE);
    if (self->fTimer && !__atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE))
        self->fTimer->setTimeoutMS(5);
    return kIOReturnSuccess;
}

void SnapI2CHIDBus::preSleepAll()
{
    SnapI2CHIDBus *snap[8] = {};
    if (gHidSleepListLock) IOLockLock(gHidSleepListLock);
    for (int i = 0; i < 8; i++) {
        snap[i] = gHidBuses[i];
        if (snap[i]) snap[i]->retain();
    }
    if (gHidSleepListLock) IOLockUnlock(gHidSleepListLock);

    /* 第一阶段：无锁全局止动，先阻断 deliver() 并静默 TLMM 中断槽，防止等待门锁期间持续重入 */
    for (int i = 0; i < 8; i++) {
        if (snap[i] && !snap[i]->fStopping) {
            __atomic_store_n(&snap[i]->fSystemSuspended, true, __ATOMIC_RELEASE);
            __atomic_store_n(&snap[i]->fWakeReleaseKeys, true, __ATOMIC_RELEASE);
            if (snap[i]->fIrqSlot >= 0)
                X1EHidIrqManager::instance().core.disarmSlot(snap[i]->fIrqSlot);
        }
    }

    /* 第二阶段：有界 attemptAction 收尾，绝不无超时 runAction() 卡死 gIOPMWorkLoop */
    uint32_t totalBuses = 0u, skipped = 0u;
    for (int i = 0; i < 8; i++) {
        if (snap[i]) {
            if (!snap[i]->fStopping && snap[i]->fGate) {
                totalBuses++;
                uint32_t waitedMs = 0u;
                IOReturn rc = snapAttemptGateBounded(snap[i]->fGate, SnapI2CHIDBus::gatedPreSleep, 150u, &waitedMs);
                if (rc != kIOReturnSuccess) {
                    skipped++;
                    IOLog("[x1e-sleep] HID preSleep SKIP addr=0x%02x rc=0x%x waitMs=%u (workLoop busy)\n",
                          snap[i]->fCfg.address, rc, waitedMs);
                } else if (waitedMs > 0u) {
                    IOLog("[x1e-sleep] HID preSleep addr=0x%02x ok after %u ms\n",
                          snap[i]->fCfg.address, waitedMs);
                }
            }
            snap[i]->release();
        }
    }
    IOLog("[x1e-sleep] HID preSleepAll done (buses=%u skipped=%u)\n", totalBuses, skipped);
}

void SnapI2CHIDBus::postWakeAll()
{
    SnapI2CHIDBus *snap[8] = {};
    if (gHidSleepListLock) IOLockLock(gHidSleepListLock);
    for (int i = 0; i < 8; i++) {
        snap[i] = gHidBuses[i];
        if (snap[i]) snap[i]->retain();
    }
    if (gHidSleepListLock) IOLockUnlock(gHidSleepListLock);

    uint32_t totalBuses = 0u, skipped = 0u;
    for (int i = 0; i < 8; i++) {
        if (snap[i]) {
            if (!snap[i]->fStopping && snap[i]->fGate) {
                totalBuses++;
                uint32_t waitedMs = 0u;
                IOReturn rc = snapAttemptGateBounded(snap[i]->fGate, SnapI2CHIDBus::gatedPostWake, 150u, &waitedMs);
                if (rc != kIOReturnSuccess) {
                    skipped++;
                    __atomic_store_n(&snap[i]->fWakeReleaseKeys, true, __ATOMIC_RELEASE);
                    __atomic_store_n(&snap[i]->fSystemSuspended, false, __ATOMIC_RELEASE);
                    IOLog("[x1e-sleep] HID postWake SKIP gate addr=0x%02x rc=0x%x waitMs=%u (async resume)\n",
                          snap[i]->fCfg.address, rc, waitedMs);
                }
            }
            snap[i]->release();
        }
    }
    IOLog("[x1e-sleep] HID postWakeAll done (buses=%u skipped=%u)\n", totalBuses, skipped);
}

void SnapI2CHIDBus::wakeFromIrqCb(void *ctx)
{
    static_cast<SnapI2CHIDBus *>(ctx)->wakeFromIrq();
}

void SnapI2CHIDBus::wakeFromIrq()
{
    if (fIrqSource && !fStopping && !__atomic_load_n(&fSystemSuspended, __ATOMIC_ACQUIRE))
        fIrqSource->interruptOccurred(nullptr, this, 0);
}

void SnapI2CHIDBus::irqAction(OSObject *owner, IOInterruptEventSource *, int)
{
    static_cast<SnapI2CHIDBus *>(owner)->step(true);
}

void SnapI2CHIDBus::timerAction(OSObject *owner, IOTimerEventSource *)
{
    static_cast<SnapI2CHIDBus *>(owner)->step(false);
}

void SnapI2CHIDBus::syncIrqMode(uint64_t)
{
    X1EHidIrqManager &mgr = X1EHidIrqManager::instance();
    const int32_t wantMode = __atomic_load_n(&gHidIrqMode, __ATOMIC_RELAXED);
    if (wantMode == fLastSeenMode)
        return;
    fLastSeenMode = wantMode;

    if (wantMode == 2) {
        if (!fGpio || !fIrqSource || fGpioPin >= kX1ETlmmNumPins || x1e_tlmm_is_reserved_pin(fGpioPin)) {
            fIrqActive = false;
            fIrqFallback = "nogpio";
            publishIrqTelemetry(true);
            return;
        }
        if (__atomic_load_n(&mgr.core.stormTripped, __ATOMIC_ACQUIRE)) {
            fIrqActive = false;
            fIrqFallback = "storm";
            publishIrqTelemetry(true);
            return;
        }
        if (fIrqSlot < 0) {
            fIrqSlot = mgr.registerPin(
                fGpioPin,
                reinterpret_cast<volatile uint32_t *>(fGpio->getVirtualAddress()),
                fAttentionActiveLow != 0,
                wakeFromIrqCb,
                this);
        }
        if (fIrqSlot < 0) {
            fIrqActive = false;
            fIrqFallback = "slots";
            publishIrqTelemetry(true);
            return;
        }
        if (__atomic_load_n(&mgr.core.slots[fIrqSlot].fallenBack, __ATOMIC_ACQUIRE)) {
            fIrqActive = false;
            fIrqFallback = "miss";
            publishIrqTelemetry(true);
            return;
        }
        if (!mgr.ensureSpiAttached()) {
            fIrqActive = false;
            fIrqFallback = "attach";
            publishIrqTelemetry(true);
            return;
        }
        fIrqActive = true;
        fIrqFallback = "none";
        IOLog(LOG_PREFIX "addr 0x%02x G6-1 IRQ active: pin=%u slot=%d intid=%u\n",
              fCfg.address, fGpioPin, fIrqSlot, kX1ETlmmSummaryIntid);
        publishIrqTelemetry(true);
    } else {
        if (fIrqActive) {
            fIrqActive = false;
            if (fIrqSlot >= 0)
                mgr.core.disarmSlot(fIrqSlot);
            fIrqFallback = "off";
            IOLog(LOG_PREFIX "addr 0x%02x G6-1 IRQ disabled via mode=%d -> poll\n",
                  fCfg.address, wantMode);
            publishIrqTelemetry(true);
        }
    }
}

void SnapI2CHIDBus::publishIrqTelemetry(bool force)
{
    const uint64_t nowUs = ioNowUs(this);
    if (!force && fLastPropPublishUs && (nowUs - fLastPropPublishUs) < 1000000u)
        return;
    fLastPropPublishUs = nowUs;

    X1EHidIrqManager &mgr = X1EHidIrqManager::instance();
    uint64_t irqs = 0, misses = 0;
    uint32_t cfg = 0;
    if (fIrqSlot >= 0 && fIrqSlot < X1ETlmmIrqCore::kMaxSlots) {
        const auto &s = mgr.core.slots[fIrqSlot];
        irqs = __atomic_load_n(&s.irqCount, __ATOMIC_RELAXED);
        misses = __atomic_load_n(&s.missCount, __ATOMIC_RELAXED);
    }
    if (fGpio && fGpioPin < kX1ETlmmNumPins && !x1e_tlmm_is_reserved_pin(fGpioPin))
        cfg = reinterpret_cast<const volatile uint32_t *>(fGpio->getVirtualAddress())[kX1ETlmmRegIntrCfg / 4u];

    const uint64_t avgUs = fIrqWakes ? (fIrq2StepSumUs / fIrqWakes) : 0;
    char buf[256];
    snprintf(buf, sizeof(buf),
             "mode=%d active=%u pin=%u intid=%u irqs=%llu spur=%llu misses=%llu "
             "timerWakes=%llu fastTicks=%llu reports=%u irq2stepUs=%llu/%llu cfg=0x%x fb=%s",
             __atomic_load_n(&gHidIrqMode, __ATOMIC_RELAXED),
             fIrqActive ? 1u : 0u,
             fGpioPin,
             kX1ETlmmSummaryIntid,
             (unsigned long long)irqs,
             (unsigned long long)mgr.core.spuriousCount,
             (unsigned long long)misses,
             (unsigned long long)fTimerWakes,
             (unsigned long long)fFastTicks,
             fDev ? fDev->stats.reports : 0u,
             (unsigned long long)avgUs,
             (unsigned long long)fIrq2StepMaxUs,
             cfg,
             fIrqFallback ? fIrqFallback : "none");
    setProperty("X1EHidIrq", buf);
    char stepBuf[160];
    snprintf(stepBuf, sizeof(stepBuf),
             "n=%llu maxUs=%llu b250=%llu b500=%llu b1k=%llu b2k=%llu b2k+=%llu",
             (unsigned long long)fStepCount,
             (unsigned long long)fStepMaxUs,
             (unsigned long long)fStepBuckets[0],
             (unsigned long long)fStepBuckets[1],
             (unsigned long long)fStepBuckets[2],
             (unsigned long long)fStepBuckets[3],
             (unsigned long long)fStepBuckets[4]);
    setProperty("X1EHidStepUs", stepBuf);
    if (fPointer && fPtpArmed) {
        const auto &stats = fPointer->fEngine.stats;
        snprintf(buf, sizeof(buf),
                 "stack=0x%x native=%u ptp=%u two=%u three=%u fourPlus=%u releases=%u "
                 "hybridLost=%u bad=%u sent=%u failed=%u fallbackMoves=%u fallbackScrolls=%u",
                 fMT ? fMTStack : 0u, unsigned(fPointer->fHandover && !fPointer->fSuppressed),
                 stats.frames, fPointer->fTwoFrames, fPointer->fThreeFrames, fPointer->fFourFrames,
                 fPointer->fReleases, stats.hybrid_dropped, stats.bad_length,
                 fMT ? fMT->fSent : 0u, fMT ? fMT->fFailures : 0u, fPointer->fMoves, fPointer->fScrolls);
        setProperty("X1ETrackpad", buf);
    }
}

void SnapI2CHIDBus::step(bool fromIrq)
{
    uint32_t wake;
    bool flush = false;
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) || __atomic_load_n(&fSystemSuspended, __ATOMIC_ACQUIRE) || !fDev)
        return;
    if (__atomic_exchange_n(&fWakeReleaseKeys, false, __ATOMIC_ACQ_REL)) {
        /* 唤醒首拍在纯 IOWorkLoop 上下文中统一补清按键与指针按钮，绝不牵连 gIOPMWorkLoop */
        if (fKeyboard)
            fKeyboard->releaseKeys();
        if (fPointer)
            fPointer->releaseButtons();
    }
    X1EHidIrqManager &mgr = X1EHidIrqManager::instance();
    const uint64_t stepNowUs = ioNowUs(this);
    if (fromIrq) {
        fIrqWakes++;
        if (fIrqSlot >= 0 && fIrqSlot < X1ETlmmIrqCore::kMaxSlots) {
            const uint64_t lastIrq = __atomic_load_n(&mgr.core.slots[fIrqSlot].lastIrqUs, __ATOMIC_ACQUIRE);
            if (lastIrq && stepNowUs >= lastIrq) {
                const uint64_t d = stepNowUs - lastIrq;
                fIrq2StepLastUs = d;
                fIrq2StepSumUs += d;
                if (d > fIrq2StepMaxUs)
                    fIrq2StepMaxUs = d;
            }
        }
    } else {
        fTimerWakes++;
        if (fIrqActive && fIrqSlot >= 0 &&
            mgr.core.noteWatchdogCheck(fIrqSlot, attention(this) != 0, stepNowUs)) {
            fIrqActive = false;
            fIrqFallback = "miss";
            IOLog(LOG_PREFIX "addr 0x%02x pin=%u IRQ missed 3x -> fallback to poll\n",
                  fCfg.address, fGpioPin);
            publishIrqTelemetry(true);
        }
    }
    if (fIrqActive && __atomic_load_n(&mgr.core.stormTripped, __ATOMIC_ACQUIRE)) {
        fIrqActive = false;
        fIrqFallback = "storm";
        IOLog(LOG_PREFIX "addr 0x%02x pin=%u TLMM storm tripped -> fallback to poll\n",
              fCfg.address, fGpioPin);
        publishIrqTelemetry(true);
    }
    if (fDev->state == I2C_HID_S_RUNNING)
        syncIrqMode(stepNowUs);
#if SNAP_I2C_HID_LATENCY
    const uint64_t startUs = stepNowUs;
    const uint32_t reports = fDev->stats.reports;
    noteWake(startUs);
#endif
    {
        GeniBusLockGuard busGuard;
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) || __atomic_load_n(&fSystemSuspended, __ATOMIC_ACQUIRE))
            return;
        const uint64_t stepT0 = ioNowUs(this);
        wake = i2c_hid_step(fDev);
        if (fIrqActive && fDev->state == I2C_HID_S_RUNNING && wake != I2C_HID_NO_WAKE) {
            for (uint32_t extra = 0; extra < 3u && attention(this); extra++)
                wake = i2c_hid_step(fDev);
        }
        const uint64_t stepT1 = ioNowUs(this);
        if (stepT1 >= stepT0) {
            const uint64_t dtUs = stepT1 - stepT0;
            fStepCount++;
            if (dtUs > fStepMaxUs)
                fStepMaxUs = dtUs;
            if (dtUs < 250u) fStepBuckets[0]++;
            else if (dtUs < 500u) fStepBuckets[1]++;
            else if (dtUs < 1000u) fStepBuckets[2]++;
            else if (dtUs < 2000u) fStepBuckets[3]++;
            else fStepBuckets[4]++;
        }
        if (fPendingReports)
            flush = fPendingReports->beginFlush();
    }
    if (flush)
        flushPendingReports();
#if SNAP_I2C_HID_FNKEYS
    noteRejectedInput();
#endif
    noteState();
    noteProgress();
    notePtpReinit();
    yieldToEventDriver();
    if (fPointer)
        fPointer->tick();                   /* tap release, the lift window, momentum */
    if (fMT)
        fMT->tick();                        /* lifted contacts' last stages, the empty frame (M8) */
#if X1E_TRACKPAD_TEST
    advanceTrackpadTest();
#endif
    if (fDev->state == I2C_HID_S_READY && !fHID) {
        /* IOHIDDevice::start may call back into this driver; run it outside
         * the work loop, then resume polling through gatedRun. The callout
         * holds a reference until it returns. */
        if (!__atomic_load_n(&fPublishing, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&fPublishing, 1u, __ATOMIC_RELEASE);
            retain();
            if (thread_call_enter(fPublish))
                release();                  /* already queued: keep one reference */
        }
        return;
    }
    if (wake != I2C_HID_NO_WAKE) {
        if (fDev->state == I2C_HID_S_RUNNING && fIrqActive) {
            if (fAttention && attention(this)) {
                /* FIFO still asserting attention: drain quickly before re-arming level IRQ. */
                fTimer->setTimeoutUS(500u);
            } else {
                mgr.core.armSlot(fIrqSlot, ioNowUs(this));
                const bool needsFastTick =
                    (fPointer && fPointer->needsTick()) ||
                    (fMT && fMT->needsTick()) ||
                    (fHID && fRegistryLogs < 2);
                if (needsFastTick)
                    fFastTicks++;
                const uint32_t nextUs = x1e_tlmm_decide_timer_us(true, needsFastTick,
                                                                 fCfg.poll_us, kX1EHidIrqWatchdogUs);
                fTimer->setTimeoutUS(nextUs);
            }
        } else {
#if SNAP_I2C_HID_LATENCY
            armNextStep(wake, startUs, reports);
#else
            fTimer->setTimeoutUS(wake ? wake : 1);
#endif
        }
    }
    publishIrqTelemetry(false);
}

#if SNAP_I2C_HID_LATENCY
/* T3: how late the timer fired against the time asked for, as a decaying estimate (each sample capped at 2 ms). */
void SnapI2CHIDBus::noteWake(uint64_t startUs)
{
    if (!fArmedForUs)
        return;
    const uint64_t late = startUs > fArmedForUs ? startUs - fArmedForUs : 0;
    fSlopUs = (fSlopUs * 7u + (late < 2000u ? late : 2000u)) / 8u;
    fArmedForUs = 0;
}

/* T1-T3: in RUNNING, the next poll is due one period after this one's deadline (or its start, after a late one). The
 * period is the active one while a report came in the last SNAP_I2C_HID_ACTIVE_HOLD_US, the configured one otherwise.
 * The poll comes at least a quarter period (1 ms minimum) after this step's end. The timer is asked early by the
 * measured lateness, at most min(1 ms, period / 8). Any other state or wake keeps today's relative delay. */
void SnapI2CHIDBus::armNextStep(uint32_t wake, uint64_t startUs, uint32_t reports)
{
    if (fDev->state != I2C_HID_S_RUNNING || wake != fCfg.poll_us || !fActiveUs) {
        fDeadlineUs = 0;
        fTimer->setTimeoutUS(wake ? wake : 1);
        return;
    }
    const uint64_t now = ioNowUs(this);
    if (fDev->stats.reports != reports)
        fLastReportUs = now ? now : 1;
    uint32_t period = fCfg.poll_us;
    if (fLastReportUs && now - fLastReportUs < SNAP_I2C_HID_ACTIVE_HOLD_US && fActiveUs < period) {
        period = fActiveUs;
        fActivePolls++;
    } else {
        fIdlePolls++;
    }
    uint64_t base = fDeadlineUs ? fDeadlineUs : startUs;
    if (base + period <= startUs)
        base = startUs;                                    /* far behind: re-anchor, no burst of catch-up polls */
    uint64_t next = base + period;
    const uint64_t gap = period / 4u > 1000u ? period / 4u : 1000u;
    if (next < now + gap)
        next = now + gap;                                  /* T2 */
    fDeadlineUs = next;
    uint64_t lead = fSlopUs;
    const uint64_t cap = period / 8u < 1000u ? period / 8u : 1000u;
    if (lead > cap)
        lead = cap;                                        /* T3 */
    uint64_t delay = next - now;
    delay = delay > lead ? delay - lead : 1;
    fArmedForUs = now + delay;
    fTimer->setTimeoutUS((uint32_t)delay);
}
#endif

#if SNAP_I2C_HID_FNKEYS
/* The keyboard's Fn-key raw log also names inputs the transport refused, which never reach handleReport: the bytes
 * of the last one (fDev->rejected) whenever the refusal counters moved in this step. Only a bus with a keyboard
 * service can log (the touchpad's has none), and the keyboard only with its raw log on. */
void SnapI2CHIDBus::noteRejectedInput()
{
    const struct i2c_hid_stats *s = &fDev->stats;
    const uint32_t rejected = s->bad_length + s->unknown_id + s->wrong_size;
    if (rejected == fRejectedSeen)
        return;
    fRejectedSeen = rejected;
    if (fKeyboard)
        fKeyboard->noteRejected(fDev->rejected, fDev->rejected_len);
}
#endif

/* One line per state change (about eight in a healthy start), so a stopped
 * guest's console shows how far initialisation got without anyone at the
 * keyboard: the reset acknowledgment's length prefix (00 00 expected), then
 * READY and RUNNING. */
void SnapI2CHIDBus::noteState()
{
    uint32_t previous = fLastState;
    if (fDev->state == fLastState)
        return;
    fLastState = fDev->state;
    IOLog(LOG_PREFIX "addr 0x%02x %s -> %s at %llu ms\n", fCfg.address,
          previous == ~0u ? "start" : i2c_hid_state_name(previous), i2c_hid_state_name(fDev->state),
          (ioNowUs(this) - fStartUs) / 1000u);
    if (previous == I2C_HID_S_RESET_WAIT && fDev->state != I2C_HID_S_FAILED)
        IOLog(LOG_PREFIX "addr 0x%02x reset acknowledged: length prefix %02x %02x after %llu ms, "
              "%u NACK retries, %u early reports, %u bad lengths\n", fCfg.address,
              fDev->inbuf[0], fDev->inbuf[1], (ioNowUs(this) - fDev->reset_at_us) / 1000u,
              fDev->stats.reset_retries, fDev->stats.early_reports, fDev->stats.bad_length);
    if (fDev->state == I2C_HID_S_FAILED)
        IOLog(LOG_PREFIX "addr 0x%02x FAILED in %s: %s (vid:pid %04x:%04x bus %s, status 0x%x tx 0x%x rx 0x%x)\n",
              fCfg.address, i2c_hid_state_name(fDev->failed_in),
              i2c_hid_failure_name(fDev->failure), fDev->desc.vendor_id, fDev->desc.product_id,
              geni_i2c_result_name(fDev->last_result),
              fBus.last_status, fBus.last_tx_fifo, fBus.last_rx_fifo);
    else if (fDev->state == I2C_HID_S_READY || fDev->state == I2C_HID_S_RUNNING)
        IOLog(LOG_PREFIX "addr 0x%02x %s: %04x:%04x report descriptor %u bytes, input %u "
              "(%u declared input reports longer)\n",
              fCfg.address, i2c_hid_state_name(fDev->state), fDev->desc.vendor_id,
              fDev->desc.product_id, fDev->rdesc_len, fDev->desc.max_input, fDev->stats.oversize_inputs);
}

/* Progress without a person: polling counters at about 1 s, 10 s and 60 s of
 * RUNNING and then every 10 minutes, and the first few input reports by ID and
 * size only, never their contents. */
void SnapI2CHIDBus::noteProgress()
{
    const struct i2c_hid_stats *s = &fDev->stats;
    if (fDev->state != I2C_HID_S_RUNNING)
        return;
    if (!fRunningAtUs)
        fRunningAtUs = ioNowUs(this);
    noteMultitouch();
    if (fHID && fRegistryLogs < 2) {
        uint64_t at = fRegistryLogs ? 30000000u : 2000000u;
        if (ioNowUs(this) - fRunningAtUs >= at) {
            fHID->logRegistry(fRegistryLogs ? "30 s" : "2 s");
            fRegistryLogs++;
        }
    }
    if (s->reports > fLoggedReports && fLoggedReports < 4) {
        fLoggedReports = s->reports;
        IOLog(LOG_PREFIX "addr 0x%02x input report %u: id %u, %u bytes\n", fCfg.address, s->reports,
              fDev->last_report_len ? fDev->last_report[0] : 0u, fDev->last_report_len);
    }
    if (s->polls < fNextStatsPoll)
        return;
    IOLog(LOG_PREFIX "addr 0x%02x polls %u: empty %u reports %u bogus %u identical %u rejected %u "
          "errors %u nacks %u reinits %u; bus ok %u timeouts %u cancels %u aborts %u\n",
          fCfg.address, s->polls, s->empty, s->reports, s->bogus, s->identical,
          s->bad_length + s->unknown_id + s->wrong_size, s->transfer_errors, s->nacks, s->reinits,
          fBus.stats.ok, fBus.stats.timeouts, fBus.stats.cancels, fBus.stats.aborts);
#if SNAP_I2C_HID_LATENCY
    IOLog(LOG_PREFIX "addr 0x%02x latency: active %u us, %u active and %u idle polls, timer slop %llu us\n",
          fCfg.address, fActiveUs, fActivePolls, fIdlePolls, fSlopUs);
#endif
    noteServices();
    fNextStatsPoll = fNextStatsPoll < 1250u ? 1250u : fNextStatsPoll < 7500u ? 7500u
                   : fNextStatsPoll + 75000u;
}

/* D1: with every polls line (so a console tail has it), who turns this device's reports into
 * events: our services (dispatching or yielded), whether the device's own IOHIDDevice exists, and
 * which event driver holds it open. */
void SnapI2CHIDBus::noteServices()
{
    IOLog(LOG_PREFIX "addr 0x%02x services: keyboard %s, pointer %s%s; raw HID device %s; event drivers open %u%s%s; "
          "multitouch device %s, stack 0x%x\n",
          fCfg.address, fKeyboard ? fKeyboard->state() : "none", fPointer ? fPointer->state() : "none",
          fPointer ? (fPtpArmed ? " (precision touchpad)" : " (mouse mode)") : "",
          fRawPublished ? "published" : "not published", driverOpens(),
          fDriverName[0] ? " last " : "", fDriverName, fMT ? "published" : "none", fMT ? fMTStack : 0u);
}

/* Y1-Y5: an event driver that opened our IOHIDDevice (DriverKit's AppleUserHIDEventService once
 * its server runs, or any kernel HID event driver) dispatches the device's reports itself: our own
 * services yield while it holds the device open and resume when it closes it (its dext exited),
 * so keys are never doubled and never lost. An armed touchpad has no IOHIDDevice (Y2): nothing
 * can take it from our pointer, which no generic driver can replace. Called from handleOpen and
 * handleClose (any thread); yieldToEventDriver applies it on the work loop (step). */
void SnapI2CHIDBus::noteEventDriver(const void *client, const char *cls, bool open)
{
    uintptr_t key = reinterpret_cast<uintptr_t>(client);
    for (uint32_t i = 0; i < kDriverSlots; i++) {
        uintptr_t expected = key;
        if (__atomic_load_n(&fDriverClients[i], __ATOMIC_ACQUIRE) != key)
            continue;
        if (!open)
            __atomic_compare_exchange_n(&fDriverClients[i], &expected, (uintptr_t)0, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE);
        return;                                          /* already held (open twice) or now released */
    }
    if (!open)
        return;
    for (uint32_t i = 0; i < kDriverSlots; i++) {
        uintptr_t expected = 0;
        if (__atomic_compare_exchange_n(&fDriverClients[i], &expected, key, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            break;
    }
    unsigned n = 0;
    for (; cls && cls[n] && n + 1 < sizeof(fDriverName); n++)
        fDriverName[n] = cls[n];
    fDriverName[n] = 0;
}

uint32_t SnapI2CHIDBus::driverOpens() const
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < kDriverSlots; i++)
        n += __atomic_load_n(&fDriverClients[i], __ATOMIC_ACQUIRE) != 0;
    return n;
}

void SnapI2CHIDBus::yieldToEventDriver()
{
    uint32_t opens = driverOpens();
    if ((opens != 0) == (fDriverOpensApplied != 0)) {
        fDriverOpensApplied = opens;
        return;
    }
    fDriverOpensApplied = opens;
    if (opens) {
        if (fKeyboard)
            fKeyboard->suppress(fDriverName);
        if (fPointer)
            fPointer->suppress(fDriverName);
    } else {
        IOLog(LOG_PREFIX "addr 0x%02x: %s closed the HID device; our services dispatch again\n", fCfg.address,
              fDriverName[0] ? fDriverName : "the event driver");
        if (fKeyboard)
            fKeyboard->resume();
        if (fPointer)
            fPointer->resume();
    }
    noteServices();
}
