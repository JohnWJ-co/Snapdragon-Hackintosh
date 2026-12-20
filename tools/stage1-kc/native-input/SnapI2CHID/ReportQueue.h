/* SPDX-License-Identifier: MIT */
#pragma once

#include "../i2c-hid.h"
#include <string.h>

/* Zero-initialized once per bus. All operations run under gGeniBusLock.
 * The owner keeps draining across callbacks, including reentrant enqueue. */
struct SnapHIDReportQueue {
    static constexpr uint32_t kCapacity = 32;
    struct Report {
        uint16_t len;
        uint8_t data[I2C_HID_MAX_INPUT];
    };

    Report slots[kCapacity];
    uint32_t head, count, drops;
    bool flushing;

    void enqueue(const uint8_t *data, uint32_t len)
    {
        if (!data || !len || len > I2C_HID_MAX_INPUT)
            return;
        if (count == kCapacity) {
            ++drops;
            return;
        }
        Report &slot = slots[(head + count) % kCapacity];
        slot.len = static_cast<uint16_t>(len);
        memcpy(slot.data, data, len);
        ++count;
    }

    bool beginFlush()
    {
        if (!count || flushing)
            return false;
        flushing = true;
        return true;
    }

    /* Only the owner calls this. Release ownership in the same critical
     * section as the empty check so a racing enqueue always has a consumer. */
    bool next(Report &report, bool stopping)
    {
        if (stopping)
            count = 0;
        if (!count) {
            flushing = false;
            return false;
        }
        const Report &slot = slots[head];
        report.len = slot.len;
        memcpy(report.data, slot.data, slot.len);
        head = (head + 1) % kCapacity;
        --count;
        return true;
    }
};
