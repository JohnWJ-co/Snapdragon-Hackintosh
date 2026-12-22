/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// 雷电 / USB4 硬盘盒在 Type-C PAN 就绪前会先以普通 USB 存储枚举；此时若挂载卷，数秒后 USB4 接管端口
// 会把已挂载的卷直接拔掉。本类先占住这类设备的 USB 存储接口，等 USB4 接管（设备自然消失）；
// 确认端口不走 USB4 后放手，让系统的 USB 存储驱动正常匹配。
#pragma once

static constexpr const char *kUsbHoldReleasedKey = "X1EUsb4HoldReleased";

class X1EUsb4UsbHold : public IOService {
    OSDeclareDefaultStructors(X1EUsb4UsbHold)
public:
    IOService *probe(IOService *provider, SInt32 *score) override
    {
        // USB4 未启用 / 自动接管关闭 / 已放手过的设备：不占用
        if (gAllowedMask == 0u || !gAutoEnable || !provider || provider->getProperty(kUsbHoldReleasedKey)) return nullptr;
        return IOService::probe(provider, score);
    }
    bool start(IOService *provider) override
    {
        if (!IOService::start(provider)) return false;
        retain(); // 归 holdThread
        provider->retain();
        fUsb = provider;
        thread_t t = nullptr;
        if (kernel_thread_start(holdThread, this, &t) != KERN_SUCCESS) {
            provider->release();
            fUsb = nullptr;
            release();
            IOService::stop(provider);
            return false;
        }
        thread_deallocate(t);
        IOLog("[x1e-usb4-hold] holding USB storage interface until USB4 decision\n");
        return true;
    }
private:
    static constexpr uint32_t kStepMs = 250u;
    static constexpr uint32_t kMaxHoldMs = 60000u;    // PAN 一直不可用时的上限
    static constexpr uint32_t kSettleMs = 10000u;     // 完整版 ADSP 就绪且没有任何口处于 USB4 的持续时间
    static constexpr uint32_t kSwitchWaitMs = 20000u; // PAN 已是 USB4 却迟迟没有接管的上限
    IOService *fUsb = nullptr;

    // 开机约 30 s 时用户态才把 UEFI 精简版 ADSP 换成完整版；换之前口一直报 mux=1，换完才协商到 USB4
    static bool adspSettled()
    {
        OSDictionary *match = IOService::serviceMatching("AppleParavirtDisplay");
        IOService *disp = match ? IOService::copyMatchingService(match) : nullptr;
        if (match) match->release();
        if (!disp) return false;
        int32_t stage = 0;
        const IOReturn kr = disp->callPlatformFunction("X1EAdspStageV1", false, &stage, nullptr, nullptr, nullptr);
        disp->release();
        return kr != kIOReturnSuccess || stage < 0 || stage >= 12;
    }
    // -1 = 还不能判断（PAN 不可用或 ADSP 未换完）；0 = 没有口处于 USB4；1 = 有口处于 USB4 但还没建链
    static int usb4Pending()
    {
        bool any = false;
        for (uint32_t p = 0u; p < kPortCount; ++p) {
            auto *ctx = gR1Ports[p];
            uint32_t w = 0u, e = 0u;
            if (!ctx || !ctx->queryPanPort(p, w, e)) continue;
            any = true;
            if (x1e_typec_dp::unpackPort(w).mux == 4u && !__atomic_load_n(&ctx->linkActive, __ATOMIC_ACQUIRE)) return 1;
        }
        return (any && adspSettled()) ? 0 : -1;
    }
    static void holdThread(void *arg, wait_result_t)
    {
        auto *self = static_cast<X1EUsb4UsbHold *>(arg);
        thread_set_thread_name(current_thread(), "x1e-usb4-hold");
        uint32_t settled = 0u, pending = 0u, t = 0u;
        for (; t < kMaxHoldMs && !self->isInactive() && !self->fUsb->isInactive(); t += kStepMs) {
            const int st = usb4Pending();
            settled = (st == 0) ? settled + kStepMs : 0u;
            pending = (st == 1) ? pending + kStepMs : pending;
            if (settled >= kSettleMs || pending >= kSwitchWaitMs) break;
            IOSleep(kStepMs);
        }
        IOService *usb = self->fUsb;
        if (self->isInactive() || usb->isInactive()) {
            IOLog("[x1e-usb4-hold] USB interface gone after %u ms (USB4 took over or unplugged)\n", t);
        } else {
            IOLog("[x1e-usb4-hold] no USB4 takeover after %u ms (settled=%u pending=%u), releasing to USB storage\n", t, settled, pending);
            usb->setProperty(kUsbHoldReleasedKey, true);
            self->terminate(kIOServiceSynchronous);
            usb->registerService();
        }
        usb->release();
        self->release();
        thread_terminate(current_thread());
    }
};
OSDefineMetaClassAndStructors(X1EUsb4UsbHold, IOService)
