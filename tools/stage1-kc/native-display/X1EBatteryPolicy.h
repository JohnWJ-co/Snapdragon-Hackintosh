// SPDX-License-Identifier: MIT
// Pure battery rate/time policy for the X1E AppleSmartBattery publisher.
// Host-tested without IOKit; X1EGopDisplay.cpp and X1EBattery.h consume it.
#pragma once
#include <stdint.h>

namespace x1e_batt_policy {

static constexpr uint32_t kUnknownTime = 0xFFFFFFFFu;
static constexpr uint32_t kUnknownMinutes = 65535u;
static constexpr uint32_t kMaxMinutes = 65534u;
static constexpr uint32_t kMaxSeconds = kMaxMinutes * 60u;
static constexpr uint32_t kMinValidVoltageMv = 3000u;
static constexpr uint32_t kEmaWindow = 8u;

struct RateSample {
    bool valid = false;
    bool negative = false;
    int32_t milliamps = 0;
};

// Battmgr status.rate is a signed 32-bit value; 0xFFFFFFFF and INT32_MIN are
// invalid sentinels, never currents. powerUnit 0 = mWh/mW (convert mW->mA via
// pack voltage), 1 = mAh/mA. Sign is negative when discharging OR the
// signed rate is negative, so negative discharge samples cannot flip positive.
static inline RateSample decodeRate(uint32_t rawRate, uint32_t powerUnit,
                                     uint32_t voltageMv, bool discharging)
{
    RateSample out;
    if (rawRate == 0xFFFFFFFFu || rawRate == 0x80000000u || powerUnit > 1u) return out;
    const int32_t signedRate = static_cast<int32_t>(rawRate);

    if (signedRate == 0) {
        out.valid = true;
        return out;
    }

    const uint64_t magnitude = signedRate < 0
        ? static_cast<uint64_t>(-static_cast<int64_t>(signedRate))
        : static_cast<uint64_t>(signedRate);
    uint64_t milliamps = magnitude;
    if (powerUnit == 0u) {
        if (voltageMv < kMinValidVoltageMv || voltageMv == 0xFFFFFFFFu) return out;
        milliamps = (magnitude * 1000ULL) / voltageMv;
    }

    out.valid = true;
    out.negative = (milliamps != 0ULL) && (discharging || signedRate < 0);
    out.milliamps = out.negative
        ? -static_cast<int32_t>(milliamps)
        : static_cast<int32_t>(milliamps);
    return out;
}

// Bounded EMA of recent nonzero current samples. A zero sample invalidates the
// average (no divide-by-zero, no stale estimate), and a sign change resets it
// immediately so charge/discharge transitions do not linger near 0 mA.
struct Estimator {
    int32_t avgMa = 0;
    bool valid = false;
    uint32_t samples = 0;
};

static inline void estimatorReset(Estimator &e)
{
    e.avgMa = 0;
    e.valid = false;
    e.samples = 0;
}

static inline void estimatorObserve(Estimator &e, int32_t amperageMa)
{
    if (amperageMa == 0) {
        estimatorReset(e);
        return;
    }
    if (!e.valid || ((amperageMa > 0) != (e.avgMa > 0))) {
        e.avgMa = amperageMa;
        e.valid = true;
        e.samples = 1;
        return;
    }
    const int64_t delta = static_cast<int64_t>(amperageMa) - e.avgMa;
    e.avgMa += static_cast<int32_t>(delta / kEmaWindow);
    if (e.samples != 0xFFFFFFFFu) ++e.samples;
}

// BAT_STATUS and the two time replies arrive independently. A late reply for
// one direction must not extend the lifetime of the other.
struct TimeReply {
    uint32_t seconds = kUnknownTime;
    uint64_t deadline = 0;

    void update(uint32_t value, uint64_t expires) {
        seconds = value == 0u ? kUnknownTime : value;
        deadline = seconds == kUnknownTime ? 0u : expires;
    }

    bool expire(uint64_t now) {
        if (!deadline || now < deadline) return false;
        *this = {};
        return true;
    }
};

struct TimeState {
    Estimator current;
    TimeReply empty;
    TimeReply full;
    uint64_t statusDeadline = 0;

    void observe(int32_t ma, uint64_t now, uint64_t expires, bool changedSource) {
        if (changedSource) *this = {};
        expire(now);
        estimatorObserve(current, ma);
        statusDeadline = expires;
    }

    bool expire(uint64_t now) {
        if (statusDeadline && now >= statusDeadline) {
            *this = {};
            return true;
        }
        const bool expiredEmpty = empty.expire(now);
        const bool expiredFull = full.expire(now);
        return expiredEmpty || expiredFull;
    }
};

struct Inputs {
    bool external = false;
    bool charging = false;
    bool full = false;
    uint32_t curCap = 0;
    uint32_t fullCap = 0;
    uint32_t powerUnit = 1; // 0 = mWh, 1 = mAh
    uint32_t voltageMv = 0;
};

struct Estimate {
    uint32_t tteSec = kUnknownTime;
    uint32_t ttfSec = kUnknownTime;
};

static inline uint32_t secondsToMinutes(uint32_t seconds)
{
    if (seconds == kUnknownTime) return kUnknownMinutes;
    uint64_t minutes = (static_cast<uint64_t>(seconds) + 59ULL) / 60ULL;
    if (minutes > kMaxMinutes) minutes = kMaxMinutes;
    return static_cast<uint32_t>(minutes);
}

// Clamp to kMaxSeconds so a valid estimate never collides with 65535 minutes.
static inline uint32_t secondsForCapacity(uint32_t capacity, int32_t amperageMa,
                                          uint32_t powerUnit, uint32_t voltageMv)
{
    if (!capacity || capacity == 0xFFFFFFFFu || amperageMa == 0 || powerUnit > 1u)
        return kUnknownTime;
    const uint64_t magnitude = amperageMa < 0
        ? static_cast<uint64_t>(-static_cast<int64_t>(amperageMa))
        : static_cast<uint64_t>(amperageMa);

    uint64_t seconds = 0u;
    if (powerUnit == 0u) {
        if (voltageMv < kMinValidVoltageMv || voltageMv == 0xFFFFFFFFu) return kUnknownTime;
        const uint64_t divisor = magnitude * static_cast<uint64_t>(voltageMv);
        seconds = (static_cast<uint64_t>(capacity) * 3600000ULL) / divisor;
    } else {
        seconds = (static_cast<uint64_t>(capacity) * 3600ULL) / magnitude;
    }
    if (seconds == 0u) seconds = 1u;
    if (seconds > kMaxSeconds) seconds = kMaxSeconds;
    return static_cast<uint32_t>(seconds);
}

// Prefer a live firmware time. Keep 0 for a known endpoint (full on AC,
// empty on battery). A charge limit can pause charging below full capacity.
static inline Estimate computeEstimate(const Inputs &in, const TimeState &state)
{
    Estimate out;
    if (!state.statusDeadline) return out;
    if (in.external && in.full) {
        out.ttfSec = 0u;
        return out;
    }
    const int32_t ma = state.current.avgMa;
    if (!in.external && !in.charging) {
        out.tteSec = state.empty.seconds;
        if (in.curCap == 0u) {
            out.tteSec = 0u;
        } else if (out.tteSec == kUnknownTime && ma < 0) {
            out.tteSec = secondsForCapacity(in.curCap, ma, in.powerUnit, in.voltageMv);
        }
    } else if (in.external && in.charging) {
        out.ttfSec = state.full.seconds;
        if (out.ttfSec == kUnknownTime && ma > 0 && in.fullCap != 0u &&
            in.fullCap != 0xFFFFFFFFu && in.curCap != 0xFFFFFFFFu) {
            out.ttfSec = in.fullCap <= in.curCap ? 0u :
                secondsForCapacity(in.fullCap - in.curCap, ma, in.powerUnit, in.voltageMv);
        }
    }
    return out;
}

} // namespace x1e_batt_policy
