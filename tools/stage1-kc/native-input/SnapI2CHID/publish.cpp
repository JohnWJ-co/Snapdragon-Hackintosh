/* SPDX-License-Identifier: MIT */
/* SnapI2CHIDBus: publishing the HID services, gated HID requests, stop and teardown. Part of SnapI2CHID.cpp's
 * translation unit, included there in order; not compiled on its own. */

void SnapI2CHIDBus::publishCall(thread_call_param_t owner, thread_call_param_t)
{
    SnapI2CHIDBus *self = static_cast<SnapI2CHIDBus *>(owner);
    self->publish();
    __atomic_store_n(&self->fPublishing, 0u, __ATOMIC_RELEASE);
    self->release();                        /* step()'s reference */
}

void SnapI2CHIDBus::publish()
{
    SnapI2CHIDKeyboard *kbd;
    SnapI2CHIDDevice *hid;
    SnapI2CHIDMultitouch *mt = nullptr;
    bool ptp;

    if (fStopping)
        return;
    /* The event services first: they do not depend on the IOHIDDevice. The keyboard service
     * only for the A16 keyboard's layout (input report 54 of 9 bytes); the pointer service
     * whenever the report descriptor has a relative mouse collection or the device took the
     * Precision Touchpad switch (which runs here, before polling starts). */
    ptp = enablePrecisionTouchpad();
    {
        struct hid_pointer_layout layout;
        int lr = hid_pointer_layout(fDev->rdesc, fDev->rdesc_len, &layout);
        SnapI2CHIDPointer *ptr = lr == HID_POINTER_OK || ptp ? OSTypeAlloc(SnapI2CHIDPointer) : nullptr;
        if (lr != HID_POINTER_OK && !ptp) {
            IOLog(LOG_PREFIX "addr 0x%02x: no pointer service (%s)\n", fCfg.address,
                  lr == HID_POINTER_NO_MOUSE ? "no relative mouse collection" : "malformed descriptor");
        } else if (ptr && ptr->initWithBus(this, lr == HID_POINTER_OK ? &layout : nullptr, ptp ? &fPtp : nullptr) &&
                   ptr->attach(this) && ptr->start(this)) {
            if (!(ptr->getState() & kIOServiceRegisteredState))
                ptr->registerService();
            if (lr == HID_POINTER_OK)
                IOLog(LOG_PREFIX "pointer event service started: %s, primary 1/2, report %u (%u bytes), %u buttons, "
                      "x %u y %u wheel %u pan %u bits, %s mode, state 0x%x\n", ptr->getMetaClass()->getClassName(),
                      layout.report_id, layout.report_bytes, layout.buttons, layout.x.size, layout.y.size,
                      layout.wheel.size, layout.pan.size, ptp ? "touchpad" : "mouse", (unsigned)ptr->getState());
            else
                IOLog(LOG_PREFIX "pointer event service started: %s, primary 1/2, touchpad mode only, state 0x%x\n",
                      ptr->getMetaClass()->getClassName(), (unsigned)ptr->getState());
            fPointerStarted = ptr;
        } else {
            IOLog(LOG_PREFIX "pointer event service start failed\n");
            if (ptr) {
                ptr->detach(this);
                OSSafeReleaseNULL(ptr);
            }
        }
    }
    if (hid_rdesc_report_bytes(&fDev->rinfo, HID_REPORT_INPUT, HID_KBD_REPORT_KEYS) != HID_KBD_KEYS_BYTES)
        kbd = nullptr;
    else
        kbd = OSTypeAlloc(SnapI2CHIDKeyboard);
    if (!kbd) {
        /* not this device's layout */
    } else if (kbd->initWithBus(this) && kbd->attach(this)) {
        if (kbd->start(this)) {
            if (!(kbd->getState() & kIOServiceRegisteredState))
                kbd->registerService();
            IOLog(LOG_PREFIX "keyboard event service started: %s, primary %u/%u, transport I2C, state 0x%x\n",
                  kbd->getMetaClass()->getClassName(), 1u, 6u, (unsigned)kbd->getState());
            fKeyboardStarted = kbd;              /* keeps the allocation's reference */
        } else {
            IOLog(LOG_PREFIX "keyboard event service start failed\n");
            kbd->detach(this);
            OSSafeReleaseNULL(kbd);
        }
    } else {
        IOLog(LOG_PREFIX "cannot create the keyboard event service\n");
        OSSafeReleaseNULL(kbd);
    }
    /* Touchscreen (Digitizer 0x0D / Touch Screen 0x04, e.g., Goodix 27C6:0123 on Yoga Slim 7x I2C9):
     * publish our own absolute-pointer IOHIDEventService directly without a raw IOHIDDevice so
     * touches immediately drive the cursor and clicks on macOS WindowServer. */
    bool isTouchscreen = false;
    if (!ptp) {
        for (uint32_t ai = 0; ai < fDev->rinfo.napps; ai++) {
            if (fDev->rinfo.apps[ai].page == 0x0Du && fDev->rinfo.apps[ai].usage == 0x04u) {
                isTouchscreen = true;
                break;
            }
        }
    }
    /* x1e-touch-native=1 (2026-12-08): publish the touch screen as its own raw IOHIDDevice (the Goodix descriptor: 10 finger
     * collections + contact count) so Apple's HID event driver makes digitizer events, and mark it as the built-in display's
     * touch screen for WindowServer / BackBoardHIDTouchEventProcessor (DisplayIntegrated, DeviceUsagePairs 0x0D/0x04, displayUUID).
     * Default 0 keeps SnapI2CHIDTouchscreen (one contact, absolute pointer). */
    uint32_t touchNative = 0;
    (void)PE_parse_boot_argn("x1e-touch-native", &touchNative, sizeof(touchNative));
    bool touchRaw = false;
    if (isTouchscreen && touchNative) {
        touchRaw = true;
        isTouchscreen = false;
    }
    if (isTouchscreen) {
        SnapI2CHIDTouchscreen *ts = OSTypeAlloc(SnapI2CHIDTouchscreen);
        if (ts && ts->initWithBus(this, 29440u, 18400u) && ts->attach(this) && ts->start(this)) {
            if (!(ts->getState() & kIOServiceRegisteredState))
                ts->registerService();
            IOLog(LOG_PREFIX "touchscreen event service started: %s, VID:PID %04x:%04x, bounds 29440x18400, state 0x%x\n",
                  ts->getMetaClass()->getClassName(), fDev->desc.vendor_id, fDev->desc.product_id, (unsigned)ts->getState());
            fTouchscreenStarted = ts;
        } else {
            IOLog(LOG_PREFIX "touchscreen event service start failed\n");
            if (ts) {
                ts->detach(this);
                OSSafeReleaseNULL(ts);
            }
            isTouchscreen = false;
        }
    }
    /* Y2: a touchpad in Precision Touchpad mode gets no IOHIDDevice. Its reports are Touch Pad
     * digitizer frames: a generic HID event driver (DriverKit's AppleUserHIDEventService, which
     * matches any 13/x interface once its server runs) makes no pointer motion from them, and our
     * pointer would yield to it (installed-fresh-desktop-20261021-v2: dead touchpad). Without the
     * device nothing can match; the pointer service stays the touchpad's only event service. */
    if (ptp) {
        hid = nullptr;
        IOLog(LOG_PREFIX "addr 0x%02x: raw HID device not published: the precision touchpad is served by the "
              "pointer event service only\n", fCfg.address);
        mt = publishMultitouch();
    } else if (isTouchscreen) {
        hid = nullptr;
        IOLog(LOG_PREFIX "addr 0x%02x: raw HID device not published: touchscreen is served by SnapI2CHIDTouchscreen\n",
              fCfg.address);
    } else {
        hid = OSTypeAlloc(SnapI2CHIDDevice);
    }
    const bool hidInit = hid && hid->initWithBus(this);
    if (hidInit && touchRaw) {
        /* WindowServer binds a digitizer to the display whose UUID equals the service's "displayUUID" (idea from the tablet ports'
         * notes: WSHIDDisplayEventListener::handle_digitizer_added). Copy XnuDisplay's IOMFBUUID if it is already registered; never
         * block here (4.80 waited 60 s for a match that never came, stalling this bus's start and the boot). XnuDisplay derives the
         * UUID from the panel size ("44726F69-6456-4D00-0000-%012x", serial = w << 16 | h), so fall back to the same value for the
         * 2944x1840 panel. */
        char uuid[64] = "";
        const char *uuidSrc = "XnuDisplay";
        if (OSDictionary *m = IOService::serviceMatching("XnuDisplay")) {
            if (IOService *d = IOService::copyMatchingService(m)) {
                if (OSString *u = OSDynamicCast(OSString, d->getProperty("IOMFBUUID")))
                    strlcpy(uuid, u->getCStringNoCopy(), sizeof(uuid));
                d->release();
            }
            m->release();
        }
        if (!uuid[0]) {
            snprintf(uuid, sizeof(uuid), "44726F69-6456-4D00-0000-%012x", (2944u << 16) | 1840u);
            uuidSrc = "panel-size fallback";
        }
        /* x1e-touch-native=2 (4.82): re-packed reports with In Range / Touch Valid / Untouch (touch-native.h, after
         * UniXNU-xiaomipad8pro's PianoTouch); =1 passes the Goodix descriptor and reports through unchanged (4.81). */
        const bool synth = touchNative >= 2 && hid->enableTouchSynth();
        hid->setProperty("DisplayIntegrated", kOSBooleanTrue);
        hid->setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
        if (uuid[0])
            hid->setProperty("displayUUID", uuid);
        IOLog(LOG_PREFIX "addr 0x%02x: touch screen as raw HID device (x1e-touch-native=%u, %s), displayUUID=%s (%s)\n",
              fCfg.address, touchNative, synth ? "re-packed slots" : "Goodix pass-through", uuid, uuidSrc);
        /* 4.83: WindowServer's handle_digitizer_added reads displayUUID from the *event service* (4.82 on the target: "digitizer
         * service has no usable displayUUID property; treating as no digitizer added", and the AppleUserHIDEventService above the
         * device had none). Copy it there in the first-publish notification, before the HID event system reads the service, as
         * UniXNU-xiaomipad8pro's PianoTouch::eventServicePublished does (BSD-2-Clause-Patent, idea re-written). */
        if (!fEventNotifier) {
            if (OSDictionary *m = IOService::serviceMatching("IOHIDEventService")) {
                fEventNotifier = IOService::addMatchingNotification(gIOFirstPublishNotification, m, eventServicePublished, this, hid);
                m->release();
            }
        }
    }
    if (hid && (!hidInit || !hid->attach(this))) {
        IOLog(LOG_PREFIX "cannot create the HID device\n");
        OSSafeReleaseNULL(hid);
    } else if (hid && !hid->start(this)) {
        IOLog(LOG_PREFIX "IOHIDDevice start failed\n");
        hid->detach(this);
        OSSafeReleaseNULL(hid);
    } else if (hid && !(hid->getState() & kIOServiceRegisteredState)) {
        /* IOHIDDevice::start publishes the device; make sure matching runs. */
        hid->registerService();
    }
    fGate->runAction(gatedRun, hid, mt);
}

IOReturn SnapI2CHIDBus::gatedRun(OSObject *owner, void *hid, void *mt, void *, void *)
{
    SnapI2CHIDBus *self = static_cast<SnapI2CHIDBus *>(owner);
    self->fHID = static_cast<SnapI2CHIDDevice *>(hid);   /* keeps publishCall's reference */
    self->fMT = static_cast<SnapI2CHIDMultitouch *>(mt); /* likewise */
    self->fRawPublished = hid != nullptr;
    self->fKeyboard = self->fKeyboardStarted;
    self->fPointer = self->fPointerStarted;
    self->fTouchscreen = self->fTouchscreenStarted;
    int runRes;
    {
        GeniBusLockGuard busGuard;
        runRes = i2c_hid_run(self->fDev);
    }
    if (runRes == I2C_HID_R_OK && !__atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE)) {
        self->noteState();
        self->syncIrqMode(self->ioNowUs(self));
        self->publishIrqTelemetry(true);
        self->fTimer->setTimeoutUS(self->fIrqActive ? 1u : self->fCfg.poll_us);
    }
    return kIOReturnSuccess;
}

/* Execute I2C-HID output / feature requests directly under leaf gGeniBusLock without
 * entering fGate->runAction() / fWorkLoop. IOHIDDevice::setReport()/getReport() are
 * invoked by IOHIDFamily / DriverKit while holding external HID locks; acquiring WL_i
 * here previously ABBA-deadlocked against step() -> handleReportWithTime(). */
IOReturn SnapI2CHIDBus::request(uint32_t kind, uint8_t type, uint8_t id, uint8_t *buf,
                                uint32_t len, uint32_t *got)
{
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&fSystemSuspended, __ATOMIC_ACQUIRE))
        return kIOReturnOffline;
    int result = I2C_HID_R_INVALID;
    bool fatalBusFail = false;
    {
        GeniBusLockGuard busGuard;
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&fSystemSuspended, __ATOMIC_ACQUIRE) ||
            !fDev || !fBus.started)
            return kIOReturnOffline;
        const uint32_t prevState = fDev->state;
        switch (kind) {
        case kRequestOutput:
            result = i2c_hid_send_output(fDev, buf, len);
            break;
        case kRequestSetReport:
            result = i2c_hid_set_report(fDev, type, buf, len);
            break;
        case kRequestGetReport:
            result = i2c_hid_get_report(fDev, type, id, buf, len, got);
            break;
        default:
            result = I2C_HID_R_INVALID;
            break;
        }
        fatalBusFail = (prevState != I2C_HID_S_FAILED && fDev->state == I2C_HID_S_FAILED);
    }
    if (fatalBusFail)
        IOLog(LOG_PREFIX "addr 0x%02x request kind=%u triggered fatal bus failure\n",
              fCfg.address, kind);
    switch (result) {
    case I2C_HID_R_OK: return kIOReturnSuccess;
    case I2C_HID_R_EMPTY: return kIOReturnNotReady;
    case I2C_HID_R_NOT_READY: return kIOReturnNotReady;
    case I2C_HID_R_INVALID: return kIOReturnBadArgument;
    case I2C_HID_R_BAD_RESPONSE: return kIOReturnIOError;
    default: return kIOReturnIOError;
    }
}

IOReturn SnapI2CHIDBus::gatedStop(OSObject *owner, void *, void *, void *, void *)
{
    SnapI2CHIDBus *self = static_cast<SnapI2CHIDBus *>(owner);
    if (self->fKeyboard)
        self->fKeyboard->releaseKeys();
    if (self->fPointer)
        self->fPointer->releaseButtons();
    self->fKeyboard = nullptr;
    self->fPointer = nullptr;
    self->fTouchscreen = nullptr;
#if X1E_TRACKPAD_TEST
    self->cancelTrackpadTest();
#endif
    self->fMTSchedule.nextCheckUs = ~0ull;
    self->fIrqActive = false;
    if (self->fIrqSlot >= 0) {
        X1EHidIrqManager::instance().unregisterPin(self->fIrqSlot);
        self->fIrqSlot = -1;
    }
    {
        /* Teardown barrier under leaf gGeniBusLock: waits for any in-flight request()
         * to finish before marking fDev/fBus stopped and freeing fDev in releaseAll(). */
        GeniBusLockGuard busGuard;
        if (self->fPendingReports)
            self->fPendingReports->count = 0;
        i2c_hid_stop(self->fDev);
        if (self->fBus.started && !self->fBus.wedged)
            (void)geni_i2c_stop(&self->fBus);    /* restore lengths and IRQ enables */
    }
    return kIOReturnSuccess;
}

bool SnapI2CHIDBus::eventServicePublished(void *target, void *ref, IOService *service, IONotifier *)
{
    (void)target;
    IOService *device = static_cast<IOService *>(ref);
    for (IOService *p = service ? service->getProvider() : nullptr; p; p = p->getProvider()) {
        if (p != device)
            continue;
        OSString *uuid = OSDynamicCast(OSString, device->getProperty("displayUUID"));
        if (uuid) {
            service->setProperty("displayUUID", uuid);
            service->setProperty("DisplayIntegrated", kOSBooleanTrue);
        }
        IOLog(LOG_PREFIX "touch screen event service %s published: displayUUID %s on it\n",
              service->getMetaClass()->getClassName(),
              OSDynamicCast(OSString, service->getProperty("displayUUID")) ? uuid->getCStringNoCopy() : "(none)");
        break;
    }
    return true;
}

void SnapI2CHIDBus::stop(IOService *provider)
{
    __atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
    unregisterSleepHooks();
    if (fEventNotifier) {
        fEventNotifier->remove();
        fEventNotifier = nullptr;
    }
    if (fTimer)
        fTimer->cancelTimeout();
    if (fPublish && thread_call_cancel(fPublish)) {
        /* Dequeued before it ran: drop the reference step() gave it. */
        __atomic_store_n(&fPublishing, 0u, __ATOMIC_RELEASE);
        release();
    }
    for (uint32_t ms = 0; __atomic_load_n(&fPublishing, __ATOMIC_ACQUIRE); ms++) {
        if (ms == 1000)
            IOLog(LOG_PREFIX "stop is waiting for the HID device's start to return\n");
        IOSleep(1);
    }
    if (fGate && fDev)
        fGate->runAction(gatedStop);
    releaseAll();
    IOService::stop(provider);
}

void SnapI2CHIDBus::releaseAll()
{
    if (fIrqSource)
        fIrqSource->disable();
    if (fWorkLoop && fIrqSource)
        fWorkLoop->removeEventSource(fIrqSource);
    if (fWorkLoop && fTimer)
        fWorkLoop->removeEventSource(fTimer);
    if (fWorkLoop && fGate)
        fWorkLoop->removeEventSource(fGate);
    OSSafeReleaseNULL(fIrqSource);
    OSSafeReleaseNULL(fTimer);
    OSSafeReleaseNULL(fGate);
    OSSafeReleaseNULL(fWorkLoop);
    if (fPublish) {
        thread_call_free(fPublish);
        fPublish = nullptr;
    }
    OSSafeReleaseNULL(fHID);
    OSSafeReleaseNULL(fMT);
    fKeyboard = nullptr;
    OSSafeReleaseNULL(fKeyboardStarted);
    fPointer = nullptr;
    OSSafeReleaseNULL(fPointerStarted);
    fTouchscreen = nullptr;
    OSSafeReleaseNULL(fTouchscreenStarted);
    OSSafeReleaseNULL(fRegs);
    OSSafeReleaseNULL(fGpio);
    fBase = nullptr;
    fAttention = nullptr;
    if (fPendingReports) {
        IOFree(fPendingReports, sizeof(*fPendingReports));
        fPendingReports = nullptr;
    }
    if (fDev) {
        IOFree(fDev, sizeof(*fDev));
        fDev = nullptr;
    }
}

void SnapI2CHIDBus::free()
{
    releaseAll();
    IOService::free();
}
