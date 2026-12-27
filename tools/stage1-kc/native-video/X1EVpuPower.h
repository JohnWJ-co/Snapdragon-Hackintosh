/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * X1EVpuPower.h — switches the video block off a few seconds after the last session, and for a system sleep with whatever is open.
 *
 * The firmware stores its state in its own memory (HFI POWER_COLLAPSE), the secure firmware stops the remote processor
 * (SCM BOOT SET_REMOTE_STATE), then both power domains go off, as Linux iris does it for runtime suspend. Coming back needs no new
 * authentication of the image and no SYS_INIT, and sessions go on where they were.
 *
 * After AcerVideoSleep.h by arc (nwjq/Snapdragon-Hackintosh, branch acer/sfa14-11), here for every board and tied to the sleep
 * switches of the deep sleep work.
 */
#pragma once

#include <kern/thread_call.h>

namespace x1e_vpu33 {
namespace power {

constexpr unsigned kMaxErrors = 3u;    /* then the block stays on between sessions */
constexpr unsigned kSettleMs  = 1000u;

struct Stats {
    unsigned entries, exits, errors, reloads, resumeMs;
    uint32_t ctrl, wfi;
    enum Phase { Running, RemoteStopped, Off, Restarting } phase;
    const char *skip;
};
static Stats stats;
static thread_call_t idleCall;

static bool closed(bool open)
{
    for (unsigned i = 0; i < kMaxSessions; ++i) {
        const EncSession &s = gVpu.sess[i];
        if ((s.active && !open) || s.inFlight || s.quarantined) return false;
    }
    for (unsigned i = 0; i < kMaxDecSessions; ++i)
        if (gDecSess[i] && ((gDecSess[i]->active && !open) || gDecSess[i]->quarantined)) return false;
    return true;
}

static bool drained()
{
    const auto *table = reinterpret_cast<volatile X1EHfiQueueTable *>(gVpu.qctx.base_va);
    if (!table) return false;
    for (unsigned i = X1E_HFI_Q_CMD; i <= X1E_HFI_Q_MSG; ++i)
        if (table->q_hdr[i].read_idx != table->q_hdr[i].write_idx) return false;
    return true;
}

static bool idle()
{
    stats.ctrl = gVpu.vpu.rd32(X1E_VPU_CTRL_STATUS);
    stats.wfi = gVpu.vpu.rd32(X1E_VPU_TZ_CPU_STATUS);
    return (stats.wfi & 1u) && !(stats.ctrl & X1E_VPU_CTRL_ERR_MASK);
}

static bool prepare()
{
    if (!idle()) return false;
    if (stats.ctrl & X1E_VPU_CTRL_PC_READY) return true;
    if (!(stats.ctrl & X1E_VPU_CTRL_IDLE_MSG)) return false;

    uint8_t packet[128] = {};
    X1EHfiBuilder b;
    x1e_hfi_msg_begin(&b, packet, sizeof(packet), 0, gVpu.hdrId++);
    x1e_hfi_msg_add(&b, X1E_HFI_CMD_POWER_COLLAPSE, X1E_HFI_HOST_FLAG_NONE,
                    X1E_HFI_PAYLOAD_NONE, X1E_HFI_PORT_NONE, gVpu.pktId++, nullptr, 0);
    if (sendHfiMsgLocked(packet, x1e_hfi_msg_finish(&b))) return false;
    for (unsigned i = 0; i < 20u; ++i) {
        IODelay(250);
        if (idle() && (stats.ctrl & X1E_VPU_CTRL_PC_READY)) return true;
    }
    return false;
}

/* The firmware keeps its sessions in memory. Take what it still finishes until it has nothing left to do. Nobody can give it more
 * while the lock is held, and prepare() then has it store the rest. */
static bool settle()
{
    for (unsigned ms = 0, refused = 0; ms < kSettleMs && refused < 3u; ++ms) {
        (void)drainHfiMsgToMailboxesLocked();
        for (unsigned i = 0; i < kMaxDecSessions; ++i)
            if (gDecSess[i] && gDecSess[i]->active) (void)decPumpOnceLocked(*gDecSess[i], 0u);
        if (drained() && idle() && (stats.ctrl & (X1E_VPU_CTRL_PC_READY | X1E_VPU_CTRL_IDLE_MSG))) {
            if (prepare()) return true;
            ++refused;
        }
        IOSleep(1);
    }
    return false;
}

/* SCM BOOT SET_REMOTE_STATE, remote 0 (video). */
static int remote(bool resume)
{
    const ScmResult r = scmCall4(0x01u, 0x0au, qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_VAL, 0), resume ? 1u : 0u, 0, 0, 0);
    return r.x0 ? static_cast<int>(r.x0) : static_cast<int32_t>(r.x1);
}

/* The context bank belongs to the apps SMMU, not to the video block. A sleep that took its supply leaves it blank. */
static bool smmuKept()
{
    const uint32_t cb = (gVpu.smmuPages + gVpu.smmuBank) * gVpu.smmuPgSz;
    return (gVpu.smmu.rd32(cb) & 1u) && gVpu.smmu.rd32(cb + 0x20u) == static_cast<uint32_t>(gVpu.l1Pa & 0xFFFFFFFFu);
}

static int reconnect()
{
    if (!bringUpClocksWithFallback()) return -5;
    if (!smmuKept()) {
        IOLog("[x1e-vpu33] the SMMU forgot context bank %u, setting it up again\n", gVpu.smmuBank);
        gVpu.smmuReady = false;
        if (!setupAppsSmmu()) return -12;
    }
    if (stats.phase != Stats::Restarting) {
        const int rc = remote(true);
        if (rc) return rc;
        stats.phase = Stats::Restarting;
    }
    /* The firmware retains the HFI rings. Reconnect, without a new SYS_INIT. */
    const int rc = triggerCtrlInitLocked();
    if (rc) return rc;
    gVpu.fwBooted = gVpu.sysReady = true;
    gVpu.lastErr = 0;
    gVpu.stage = 20;
    gVpu.systemSuspended = gVpu.idleOff = false;
    strlcpy(gVpu.detail, "READY again", sizeof(gVpu.detail));
    stats.phase = Stats::Running;
    if (stats.exits != stats.entries) ++stats.exits; /* not after an entry that was rolled back */
    return 0;
}

static int restore()
{
    const int rc = reconnect();
    if (!rc || !gVpu.clocksUp) return rc; /* without clocks there is nothing to talk to, the next session tries again */
    IOLog("[x1e-vpu33] the firmware does not come back, rc=%d, loading it again\n", rc);
    gVpu.systemSuspended = gVpu.idleOff = false;
    stats.phase = Stats::Running;
    ++stats.reloads;
    if (stats.exits != stats.entries) ++stats.exits;
    /* If this fails as well, the next session starts the block from nothing, like the first one after boot. */
    return resetVpuHardwareLocked(true);
}

static void failed(const char *what, int rc)
{
    if (++stats.errors <= kMaxErrors)
        IOLog("[x1e-vpu33] %s failed, rc=%d, %u since boot%s\n", what, rc, stats.errors,
              stats.errors == kMaxErrors ? ", the block stays on from now on" : "");
}

/* Between sessions the block just goes off. Before a system sleep it has to, with whatever is open. Returns 0 with a reason in
 * stats.skip if it has to stay on. */
static int suspend(bool system)
{
    stats.skip = nullptr;
    if (stats.errors >= kMaxErrors || !gVpu.sysReady || !gVpu.fwAuthed || !gVpu.fwBooted || !gVpu.ctrlInited || !gVpu.ucMapped ||
        !gVpu.smmuReady || !gVpu.clocksUp || gVpu.sysErrCode || !gVpu.vpu.va) {
        stats.skip = "state";
        return 0;
    }
    if (!closed(system)) {
        stats.skip = "session";
        return 0;
    }
    if (!(system ? settle() : drained() && prepare())) {
        stats.skip = "firmware";
        return 0;
    }
    const int rc = remote(false);
    if (rc) return rc;
    stats.phase = Stats::RemoteStopped;
    gVpu.systemSuspended = true;
    gVpu.sysReady = false;
    const bool off = powerOffVpuLocked(nullptr, nullptr);
    gVpu.clocksUp = gVpu.ctrlInited = gVpu.fwBooted = false;
    gVpu.mvs0Mhz = 0u;
    if (!off) {
        const int recover = restore();
        return recover ? recover : -5;
    }
    stats.phase = Stats::Off;
    ++stats.entries;
    return 0;
}

static bool systemSleeping()
{
    X1EPlatformShared *shared = x1ePlatformShared();
    return shared && __atomic_load_n(&shared->systemSleeping, __ATOMIC_ACQUIRE);
}

static void idleArm()
{
    const uint32_t ms = __atomic_load_n(&gVideoIdleMs, __ATOMIC_RELAXED);
    if (!idleCall || !ms) return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    thread_call_enter_delayed(idleCall, deadline);
}

static void idleOff(thread_call_param_t, thread_call_param_t)
{
    EngineState *p = __atomic_load_n(&gVpuPtr, __ATOMIC_ACQUIRE);
    if (!p || !p->lock || systemSleeping()) return;
    if (!IOLockTryLock(p->lock)) {
        idleArm();
        return;
    }
    /* An open session arms this again when it closes. */
    if (stats.phase == Stats::Running && p->clocksUp && __atomic_load_n(&gVideoIdleMs, __ATOMIC_RELAXED)) {
        const int rc = suspend(false);
        if (rc) failed("power off", rc);
        if (stats.phase == Stats::Off) {
            strlcpy(p->detail, "OFF until the next session", sizeof(p->detail));
            p->idleOff = true;
        }
    }
    IOLockUnlock(p->lock);
}

} /* namespace power */

static void noteIdleLocked()
{
    if (!power::idleCall) power::idleCall = thread_call_allocate(power::idleOff, nullptr);
    power::idleArm();
}

static int powerUpAgainLocked()
{
    if (power::systemSleeping()) return -16;
    const uint64_t start = nowUs();
    const int rc = power::restore();
    power::stats.resumeMs = static_cast<unsigned>((nowUs() - start) / 1000ULL);
    if (rc) power::failed("power on", rc);
    return rc;
}

static inline void prepareForSystemSleep()
{
    EngineState *p = __atomic_load_n(&gVpuPtr, __ATOMIC_ACQUIRE);
    if (!p || !p->lock) return;
    if (power::idleCall) (void)thread_call_cancel_wait(power::idleCall);
    if (__atomic_load_n(&p->sleepMode, __ATOMIC_ACQUIRE) == 0u) return;
    IOLockLock(p->lock);
    __atomic_store_n(&p->sleeping, 1u, __ATOMIC_RELEASE);
    if (power::stats.phase == power::Stats::Running && p->clocksUp) {
        const uint64_t start = nowUs();
        const int rc = power::suspend(true);
        if (rc) power::failed("system sleep", rc);
        if (power::stats.phase == power::Stats::Off) {
            __atomic_add_fetch(&p->sleepOffOk, 1ULL, __ATOMIC_RELAXED);
            __atomic_store_n(&p->lastSleepMs, (nowUs() - start) / 1000ULL, __ATOMIC_RELEASE);
            strlcpy(p->detail, "OFF for the system sleep", sizeof(p->detail));
        } else {
            (void)powerDownForSleepLocked(false); /* without the firmware's help, unless a session is open */
        }
    }
    IOLockUnlock(p->lock);
}

static inline void resumeFromSystemSleep()
{
    EngineState *p = __atomic_load_n(&gVpuPtr, __ATOMIC_ACQUIRE);
    if (!p || !p->lock) return;
    IOLockLock(p->lock);
    __atomic_store_n(&p->sleeping, 0u, __ATOMIC_RELEASE);
    if (power::stats.phase != power::Stats::Running && !p->idleOff) {
        const uint64_t start = nowUs();
        const int rc = power::restore();
        power::stats.resumeMs = static_cast<unsigned>((nowUs() - start) / 1000ULL);
        if (rc) power::failed("system wake", rc);
        if (p->systemSuspended) { /* no clocks. The open sessions are lost, the next one tries again. */
            dropSessionsLocked();
            p->idleOff = true;
        }
        IOLockWakeup(p->lock, &p->systemSuspended, false);
    } else if (p->clocksUp) {
        /* The wake set of the RSC may have replaced the vote with the lower one of the boot chain. */
        (void)voteRpmhVideoRails(true);
    }
    IOLockUnlock(p->lock);
    power::idleArm();
}

static inline uint32_t getSleepMode()
{
    EngineState *p = __atomic_load_n(&gVpuPtr, __ATOMIC_ACQUIRE);
    return p ? __atomic_load_n(&p->sleepMode, __ATOMIC_ACQUIRE) : 0u;
}

static inline void setSleepMode(uint32_t mode)
{
    initLock();
    __atomic_store_n(&gVpu.sleepMode, mode ? 1u : 0u, __ATOMIC_RELEASE);
}

static inline void formatSleepStats(char *buf, size_t cap)
{
    EngineState *p = __atomic_load_n(&gVpuPtr, __ATOMIC_ACQUIRE);
    if (!p) {
        snprintf(buf, cap, "mode=1 slp=0 ready=0 clk=0 fw=0 off_ok=0 skip_busy=0 fail=0 last_ms=0");
        return;
    }
    const power::Stats &s = power::stats;
    snprintf(buf, cap,
             "mode=%u slp=%u ready=%u clk=%u fw=%u off_ok=%llu skip_busy=%llu fail=%llu last_ms=%llu"
             " idle=%u off=%u on=%u on_ms=%u err=%u reload=%u skip=%s ctrl=%#x wfi=%#x",
             __atomic_load_n(&p->sleepMode, __ATOMIC_ACQUIRE),
             __atomic_load_n(&p->sleeping, __ATOMIC_ACQUIRE),
             p->sysReady ? 1u : 0u, p->clocksUp ? 1u : 0u, p->fwAuthed ? 1u : 0u,
             static_cast<unsigned long long>(__atomic_load_n(&p->sleepOffOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&p->sleepSkipBusy, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&p->sleepFail, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&p->lastSleepMs, __ATOMIC_RELAXED)),
             p->idleOff ? 1u : 0u, s.entries, s.exits, s.resumeMs, s.errors, s.reloads, s.skip ? s.skip : "-", s.ctrl, s.wfi);
}

} /* namespace x1e_vpu33 */
