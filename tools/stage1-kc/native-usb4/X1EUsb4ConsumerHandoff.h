/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4ConsumerHandoff.h: P0.2 真实消费者交接协议（纯 C++17，无内核依赖，仅供离线模型与未来集成规格）。
 *
 * 覆盖 5 方消费者（Display / Xhci / Usb3Pipe / Pcie0 / SleepGuard）和 4 种端口状态：
 *   - BootExcluded   : 启动期已排除 xHCI/DP，可复用既有双端启动保留契约
 *   - RegisteredIdle : 已注册到 AppleUSBXHCI / DP 但当前空闲（无热停机后端时严禁热接管）
 *   - UsbActive      : 有活跃 USB 设备传输或 U3 守护活动（严禁热接管）
 *   - DpActive       : 有活跃 DP 输出或 PS8830/QMP 处于 DP 路径（严禁热接管）
 *
 * 绑定同一组 (port, ticket, panGeneration, epoch)。任何插拔、同向重插、超时、ADSP 重启、
 * 系统入睡均立即撤销旧票；无法确认停止或恢复时进入 Quarantined，禁止谎报已恢复。
 */
#pragma once

#include <stdint.h>

namespace x1e_usb4::handoff {

enum class PortOccupancy : uint8_t {
    BootExcluded = 0,
    RegisteredIdle = 1,
    UsbActive = 2,
    DpActive = 3,
};

enum class Consumer : uint8_t {
    Display = 0,    // XnuDisplay / Dp0State / PS8830 / QMP
    Xhci = 1,       // X1EUsbManager / AppleUSBXHCI / usbU3GuardianThread
    Usb3Pipe = 2,   // USB3 PIPE 分支 (0x39068) 与共享源 (0x39070)
    Pcie0 = 3,      // 独立 PCIe0 分支 (0x52010[25], 0xa0044)
    SleepGuard = 4, // x1eSystemSleepWakeHandler / cycleWorker 排空守卫
    Count = 5,
};

enum class Phase : uint8_t {
    Available = 0,
    Draining = 1,
    Owned = 2,
    Retiring = 3,
    Quarantined = 4,
};

enum class Decision : uint8_t {
    Ok = 0,
    HotTakeoverRefused = 1,
    Busy = 2,
    WrongPort = 3,
    StaleTicket = 4,
    StaleGeneration = 5,
    StaleEpoch = 6,
    DrainTimeout = 7,
    ConsumerRefused = 8,
    ConsumerSleeping = 9,
    RestoreUnconfirmed = 10,
    Quarantined = 11,
};

struct Token {
    uint8_t port = 0;
    uint64_t ticket = 0;
    uint64_t panGeneration = 0;
    uint64_t epoch = 0;

    bool matches(const Token &o) const
    {
        return ticket && o.ticket && port == o.port && ticket == o.ticket &&
               panGeneration == o.panGeneration && epoch == o.epoch;
    }
};

struct ConsumerAck {
    Token token{};
    bool paused = false;
    bool drained = false;
    bool restoreAuthorized = false;
    bool restored = false;
    bool asleep = false;
    bool timedOut = false;
};

struct RequestResult {
    Decision decision = Decision::Busy;
    Token token{};
};

class ConsumerCoordinator {
public:
    static constexpr unsigned kConsumerCount = static_cast<unsigned>(Consumer::Count);
    // 固定安全排空顺序：先守卫睡眠，再暂停外设/显示/USB3 PIPE/PCIe0
    static constexpr Consumer kDrainOrder[kConsumerCount] = {
        Consumer::SleepGuard,
        Consumer::Display,
        Consumer::Xhci,
        Consumer::Usb3Pipe,
        Consumer::Pcie0,
    };

    explicit ConsumerCoordinator(uint8_t allowedPort = 0u) : allowedPort_(allowedPort) {}

    Phase phase() const { return phase_; }
    const Token &activeToken() const { return active_; }
    uint64_t epoch() const { return epoch_; }
    uint64_t lastTicket() const { return nextTicket_; }
    bool consumerDrained(Consumer c) const { return drained_[static_cast<unsigned>(c)]; }
    bool consumerRestored(Consumer c) const { return restored_[static_cast<unsigned>(c)]; }
    bool canRecover() const
    {
        return (phase_ == Phase::Draining || phase_ == Phase::Owned || phase_ == Phase::Retiring) &&
               !asleep_ && restorePermittedMask_ == allMask();
    }

    // 启动保留与热接管分离：无热停机后端时，仅 BootExcluded 可开启交接。
    RequestResult begin(uint8_t port, PortOccupancy occupancy, uint64_t panGeneration,
                        bool hotBackendReady, uint64_t nowUs, uint64_t drainDeadlineUs)
    {
        if (phase_ == Phase::Quarantined) return {Decision::Quarantined, {}};
        if (phase_ != Phase::Available) return {Decision::Busy, {}};
        if (port != allowedPort_) return {Decision::WrongPort, {}};
        if (!panGeneration || asleep_) {
            return {asleep_ ? Decision::ConsumerSleeping : Decision::StaleGeneration, {}};
        }
        if (occupancy != PortOccupancy::BootExcluded && !hotBackendReady) {
            return {Decision::HotTakeoverRefused, {}};
        }
        if (drainDeadlineUs <= nowUs) return {Decision::DrainTimeout, {}};
        if (nextTicket_ == UINT64_MAX || epoch_ == UINT64_MAX) return {Decision::Busy, {}};

        active_ = {port, ++nextTicket_, panGeneration, ++epoch_};
        occupancy_ = occupancy;
        deadlineUs_ = drainDeadlineUs;
        phase_ = Phase::Draining;
        restorePermittedMask_ = 0u;
        for (unsigned i = 0; i < kConsumerCount; ++i) {
            drained_[i] = false;
            restored_[i] = false;
        }
        return {Decision::Ok, active_};
    }

    Decision ackDrain(Consumer c, const ConsumerAck &ack, uint64_t nowUs)
    {
        if (phase_ == Phase::Quarantined) return Decision::Quarantined;
        if (phase_ != Phase::Draining) return Decision::StaleTicket;
        if (ack.token.port != active_.port) return Decision::WrongPort;
        if (ack.token.ticket != active_.ticket) return Decision::StaleTicket;
        if (ack.token.panGeneration != active_.panGeneration) {
            revoke();
            return Decision::StaleGeneration;
        }
        if (ack.token.epoch != active_.epoch) {
            revoke();
            return Decision::StaleEpoch;
        }
        if (ack.asleep || asleep_) {
            asleep_ = true;
            revoke();
            return Decision::ConsumerSleeping;
        }
        if (ack.timedOut || nowUs >= deadlineUs_) {
            revoke();
            return Decision::DrainTimeout;
        }
        // 严格要求按固定排空顺序逐方确认，禁止跳过前驱消费者。
        const unsigned idx = static_cast<unsigned>(c);
        for (unsigned i = 0; i < kConsumerCount; ++i) {
            if (kDrainOrder[i] == c) break;
            if (!drained_[static_cast<unsigned>(kDrainOrder[i])]) {
                revoke();
                return Decision::ConsumerRefused;
            }
        }
        if (!ack.paused || !ack.drained || !ack.restoreAuthorized) {
            revoke();
            return Decision::ConsumerRefused;
        }
        drained_[idx] = true;
        restorePermittedMask_ |= (1u << idx);
        if (allDrained()) phase_ = Phase::Owned;
        return Decision::Ok;
    }

    bool mayOperate(const Token &t, uint64_t currentPanGen) const
    {
        return phase_ == Phase::Owned && !asleep_ && active_.matches(t) &&
               currentPanGen == active_.panGeneration && restorePermittedMask_ == allMask();
    }

    // 外部事件：插拔、同向重插（gen 变更）、ADSP 重启、入睡、超时。一律撤销旧票。
    void onPanChange(uint64_t newGeneration)
    {
        if (phase_ == Phase::Draining || phase_ == Phase::Owned) {
            if (newGeneration != active_.panGeneration) revoke();
        }
    }
    void onSameDirectionReplug(uint64_t newGeneration) { onPanChange(newGeneration); }
    void onAdspRestart() { revoke(); }
    void onTimeout() { revoke(); }
    void onSystemSleep()
    {
        asleep_ = true;
        revoke();
    }
    void onSystemWake()
    {
        asleep_ = false;
        // 唤醒绝不复活旧票；仍处于 Retiring/Quarantined 的资源须显式核验恢复或隔离。
    }

    Decision revoke()
    {
        if (phase_ == Phase::Quarantined) return Decision::Quarantined;
        if (phase_ == Phase::Draining || phase_ == Phase::Owned) phase_ = Phase::Retiring;
        return Decision::Ok;
    }

    // 逆序确认恢复：只对确实进入过 Draining/Owned 且曾经排空过的消费者要求恢复回执；
    // 若硬件状态未确认停止（dmaStopped/mcuStopped=false）或任一消费者拒绝/失权/入睡，立即隔离。
    Decision ackRestore(Consumer c, const ConsumerAck &ack)
    {
        if (phase_ == Phase::Quarantined) return Decision::Quarantined;
        if (phase_ != Phase::Retiring) return Decision::StaleTicket;
        if (ack.token.port != active_.port) return Decision::WrongPort;
        if (ack.token.ticket != active_.ticket) return Decision::StaleTicket;
        if (ack.token.epoch != active_.epoch) return Decision::StaleEpoch;
        if (ack.asleep || asleep_) {
            asleep_ = true;
            return quarantine();
        }
        const unsigned idx = static_cast<unsigned>(c);
        if (!drained_[idx]) {
            restored_[idx] = true;
            return Decision::Ok;
        }
        if (!ack.restoreAuthorized || !ack.restored) return quarantine();
        restored_[idx] = true;
        return Decision::Ok;
    }

    Decision finish(const Token &t, bool dmaStopped, bool mcuStopped, bool hwRestored)
    {
        if (phase_ == Phase::Quarantined) return Decision::Quarantined;
        if (phase_ != Phase::Retiring) return Decision::StaleTicket;
        if (!active_.matches(t)) return Decision::StaleTicket;
        if (asleep_ || !dmaStopped || !mcuStopped || !hwRestored) return quarantine();
        for (unsigned i = 0; i < kConsumerCount; ++i) {
            if (drained_[i] && !restored_[i]) return quarantine();
        }
        phase_ = Phase::Available;
        active_ = {};
        restorePermittedMask_ = 0u;
        return Decision::Ok;
    }

    PortOccupancy lastOccupancy() const { return occupancy_; }

private:
    static constexpr uint32_t allMask() { return (1u << kConsumerCount) - 1u; }
    bool allDrained() const
    {
        for (bool d : drained_) if (!d) return false;
        return true;
    }
    Decision quarantine()
    {
        phase_ = Phase::Quarantined;
        restorePermittedMask_ = 0u;
        return Decision::Quarantined;
    }

    uint8_t allowedPort_ = 0u;
    PortOccupancy occupancy_ = PortOccupancy::BootExcluded;
    Phase phase_ = Phase::Available;
    Token active_{};
    uint64_t nextTicket_ = 0;
    uint64_t epoch_ = 0;
    uint64_t deadlineUs_ = 0;
    uint32_t restorePermittedMask_ = 0;
    bool drained_[kConsumerCount]{};
    bool restored_[kConsumerCount]{};
    bool asleep_ = false;
};

} // namespace x1e_usb4::handoff
