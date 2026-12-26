// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EPowerContract.h: X1E80100 原生驱动统一电源契约（参考 UniXNU-piano PianoPowerContract.h 洁净室实现）。
// 职责：
//   1. 为每个原生驱动提供统一的 2 态（kOff / kOn）IOPMrootDomain 电源树挂载辅助函数 x1ePowerJoin()；
//   2. 提供与内核解耦的 x1eCancelSystemSleep() 接口（通过 IOPMrootDomain::callPlatformFunction("x1e-sleep-cancel")），
//      驱动在 kOff 或 PreSleep 遇到致命硬件异常时可安全取消本次系统挂起，避免带病入睡引发醒后死机；
//   3. 维护 X1EPlatformShared::sleepQuiesceMask 静默位图，便于内核与诊断 sysctl 追踪各外设休眠就绪状态。

#pragma once

#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

#include "X1EPlatformShared.h"

namespace x1epower {

// Boot value of a power-saving path that only matters during system sleep: `passed`, the value that passed on the Yoga Slim 7x, when
// the kernel was started with x1e-sleep=1, otherwise 0. The boot-arg of the path itself still overrides it.
inline uint32_t sleepDefault(uint32_t passed)
{
    uint32_t on = 0u;
    return PE_parse_boot_argn("x1e-sleep", &on, sizeof(on)) && on != 0u ? passed : 0u;
}

// 统一 2 态电源序号：0=已静默休眠（kOff），1=正常工作（kOn）
enum : unsigned long {
    kOff = 0,
    kOn = 1,
    kStateCount = 2,
};

// 各驱动在 X1EPlatformShared::sleepQuiesceMask 中的位定义
enum : uint32_t {
    kQuiesceDisplay = 1u << 0,
    kQuiesceGpu     = 1u << 1,
    kQuiesceWifi    = 1u << 2,
    kQuiesceBt      = 1u << 3,
    kQuiesceUsb     = 1u << 4,
    kQuiesceNvme    = 1u << 5,
    kQuiesceAudio   = 1u << 6,
    kQuiesceHid     = 1u << 7,
};

inline IOPMPowerState *powerStates()
{
    static IOPMPowerState states[kStateCount] = {
        { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    return states;
}

// 在驱动 start() 硬件就绪后调用，正式挂入 IOPMrootDomain 电源树
inline IOReturn join(IOService *driver)
{
    if (!driver)
        return kIOReturnBadArgument;
    driver->PMinit();
    if (IOPlatformExpert *plat = IOService::getPlatform()) {
        plat->PMRegisterDevice(driver->getProvider(), driver);
    }
    IOReturn r = driver->registerPowerDriver(driver, powerStates(), kStateCount);
    if (r == kIOReturnSuccess) {
        driver->changePowerStateTo(kOn);
    }
    return r;
}

// 通过 IOPMrootDomain 平台函数取消正在进行的系统挂起（无硬符号链接依赖，老内核安全返回 kIOReturnUnsupported）
inline IOReturn cancelSystemSleep(const char *who, const char *why)
{
    IOService *root = IOService::getPMRootDomain();
    if (!root)
        return kIOReturnNotReady;
    return root->callPlatformFunction("x1e-sleep-cancel", false,
                                      const_cast<char *>(who ? who : "unknown"),
                                      const_cast<char *>(why ? why : "unspecified"),
                                      nullptr, nullptr);
}

// 标记或清除本驱动在共享静默位图中的状态位
inline void markQuiesced(uint32_t bit, bool quiesced)
{
    X1EPlatformShared *shared = x1ePlatformShared();
    if (!shared)
        return;
    if (quiesced) {
        __atomic_fetch_or(&shared->sleepQuiesceMask, bit, __ATOMIC_RELEASE);
    } else {
        __atomic_fetch_and(&shared->sleepQuiesceMask, ~bit, __ATOMIC_RELEASE);
    }
}

} // namespace x1epower
