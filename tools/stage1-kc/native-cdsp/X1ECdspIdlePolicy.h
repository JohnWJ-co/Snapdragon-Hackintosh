/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1ECdspIdlePolicy.h: Clean-room adaptive idle polling backoff policy for
 * X1ECdspService GLINK poller thread (eliminates 200 Hz / 5 ms idle wakeups
 * when no foreground CDSP/NPU RPC is in flight).
 */

#ifndef X1E_CDSP_IDLE_POLICY_H
#define X1E_CDSP_IDLE_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X1E_CDSP_IDLE_IRQ_SWEEP_MS  500u
#define X1E_CDSP_IDLE_POLL_MIN_MS   5u
#define X1E_CDSP_IDLE_POLL_MAX_MS   100u

/*
 * Return the idle wait duration (in milliseconds) for glinkPollerThread when
 * activeForeground == 0 and the latest GLINK poll drained no packets.
 *
 * - When hardware IPCC SPI interrupts are active and healthy (irq_active),
 *   incoming CDSP packets wake the thread immediately via cdspIpccIrqHandler()
 *   -> kickPoller(), and foreground invokes wake it via kickPoller(). Use a
 *   500 ms (2 Hz) safety sweep instead of 5 ms (200 Hz).
 * - When falling back to polling (!irq_active), back off exponentially from
 *   5 ms -> 10 -> 20 -> 40 -> 80 -> 100 ms so sustained idle drops from 200 Hz
 *   to 10 Hz while keeping instant wake on kickPoller().
 */
static inline uint32_t x1e_cdsp_idle_wait_ms(bool irq_active, uint32_t idle_iters)
{
    if (irq_active)
        return X1E_CDSP_IDLE_IRQ_SWEEP_MS;

    uint32_t shift = (idle_iters < 5u) ? idle_iters : 5u;
    uint32_t ms = X1E_CDSP_IDLE_POLL_MIN_MS << shift;
    if (ms > X1E_CDSP_IDLE_POLL_MAX_MS)
        ms = X1E_CDSP_IDLE_POLL_MAX_MS;
    return ms;
}

#ifdef __cplusplus
}
#endif

#endif /* X1E_CDSP_IDLE_POLICY_H */
