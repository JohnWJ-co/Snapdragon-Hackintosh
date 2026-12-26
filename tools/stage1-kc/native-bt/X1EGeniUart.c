// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EGeniUart: Clean-room polled GENI SE6 UART FIFO + X1E80100 GCC clock driver.

#include "X1EGeniUart.h"
#include <string.h>

#ifdef KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif

// GENI_STATUS bits
#define GENI_M_ACTIVE            (1u << 0)
#define GENI_S_ACTIVE            (1u << 12)

// M/S CMD0 & CTRL
#define GENI_OPCODE_SHIFT        27
#define UART_START_TX            1u
#define UART_START_READ          1u
#define GENI_CMD_ABORT           (1u << 1)
#define GENI_CMD_CANCEL          (1u << 2)

// M/S IRQ bits
#define GENI_IRQ_CMD_DONE        (1u << 0)
#define GENI_IRQ_CMD_CANCEL      (1u << 4)
#define GENI_IRQ_CMD_ABORT       (1u << 5)
#define GENI_IRQ_RX_WM           (1u << 26)
#define GENI_IRQ_RX_LAST         (1u << 27)
#define GENI_IRQ_TX_WM           (1u << 30)

// TX Packing: 4 bytes/word, 8-bit LSB-first
#define GENI_TX_PACKING_4X8_CFG0 0x0004380Eu
#define GENI_TX_PACKING_4X8_CFG1 0x000C3E0Eu
// RX Packing: 1 byte/word, 8-bit LSB-first (every received byte enters RX FIFO immediately)
#define GENI_RX_PACKING_1X8_CFG0 0x0000000Fu
#define GENI_RX_PACKING_1X8_CFG1 0x00000000u

#define UART_CTS_MASK            (1u << 1)
#define UART_MANUAL_RFR_EN       (1u << 31)
#define UART_RFR_NOT_READY       (1u << 1)

static inline uint32_t rd_se(const struct x1e_geni_uart *u, uint32_t off)
{
    return u->io.rd_se(u->io.ctx, off);
}

static inline void wr_se(const struct x1e_geni_uart *u, uint32_t off, uint32_t val)
{
    u->io.wr_se(u->io.ctx, off, val);
}

static inline uint32_t rd_gcc(const struct x1e_geni_uart *u, uint32_t off)
{
    return u->io.rd_gcc(u->io.ctx, off);
}

static inline void wr_gcc(const struct x1e_geni_uart *u, uint32_t off, uint32_t val)
{
    u->io.wr_gcc(u->io.ctx, off, val);
}

static int wait_cbcr_on(const struct x1e_geni_uart *u, uint32_t cbcr_off, bool allow_hwcg)
{
    for (unsigned i = 0; i < 1000; i++) {
        uint32_t v = rd_gcc(u, cbcr_off);
        if (v != 0xFFFFFFFFu && (!(v & (1u << 31)) || (allow_hwcg && (v & (1u << 1)))))
            return 0;
        u->io.delay_us(u->io.ctx, 1);
    }
    return -ETIMEDOUT;
}

static int stop_rx(struct x1e_geni_uart *u)
{
    wr_se(u, X1E_GENI_S_IRQ_EN, 0);
    if (rd_se(u, X1E_GENI_STATUS) & GENI_S_ACTIVE) {
        wr_se(u, X1E_GENI_S_CMD_CTRL, GENI_CMD_CANCEL);
        unsigned i = 0;
        for (; i < 1000; i++) {
            if (!(rd_se(u, X1E_GENI_STATUS) & GENI_S_ACTIVE))
                break;
            u->io.delay_us(u->io.ctx, 10);
        }
        if (rd_se(u, X1E_GENI_STATUS) & GENI_S_ACTIVE) {
            wr_se(u, X1E_GENI_S_CMD_CTRL, GENI_CMD_ABORT);
            for (i = 0; i < 1000; i++) {
                if (!(rd_se(u, X1E_GENI_STATUS) & GENI_S_ACTIVE))
                    break;
                u->io.delay_us(u->io.ctx, 10);
            }
        }
    }
    wr_se(u, X1E_GENI_S_IRQ_CLEAR, 0xFFFFFFFFu);
    u->rx_running = false;
    return (rd_se(u, X1E_GENI_STATUS) & GENI_S_ACTIVE) ? -ETIMEDOUT : 0;
}

static int stop_tx(struct x1e_geni_uart *u)
{
    wr_se(u, X1E_GENI_M_IRQ_EN, 0);
    if (rd_se(u, X1E_GENI_STATUS) & GENI_M_ACTIVE) {
        wr_se(u, X1E_GENI_M_CMD_CTRL, GENI_CMD_CANCEL);
        unsigned i = 0;
        for (; i < 1000; i++) {
            if (!(rd_se(u, X1E_GENI_STATUS) & GENI_M_ACTIVE))
                break;
            u->io.delay_us(u->io.ctx, 10);
        }
        if (rd_se(u, X1E_GENI_STATUS) & GENI_M_ACTIVE) {
            wr_se(u, X1E_GENI_M_CMD_CTRL, GENI_CMD_ABORT);
            for (i = 0; i < 1000; i++) {
                if (!(rd_se(u, X1E_GENI_STATUS) & GENI_M_ACTIVE))
                    break;
                u->io.delay_us(u->io.ctx, 10);
            }
        }
    }
    wr_se(u, X1E_GENI_M_IRQ_CLEAR, 0xFFFFFFFFu);
    return (rd_se(u, X1E_GENI_STATUS) & GENI_M_ACTIVE) ? -ETIMEDOUT : 0;
}

static void start_rx(struct x1e_geni_uart *u)
{
    wr_se(u, X1E_GENI_S_IRQ_EN, 0u);
    wr_se(u, X1E_GENI_S_IRQ_CLEAR, 0xFFFFFFFFu);
    wr_se(u, X1E_GENI_S_CMD0, UART_START_READ << GENI_OPCODE_SHIFT);
    u->rx_running = true;
}

int x1e_geni_uart_enable_clocks(struct x1e_geni_uart *u)
{
    if (!u || !u->io.rd_gcc || !u->io.wr_gcc || !u->io.delay_us)
        return -EINVAL;

    // Shared vote register 0x52008: preserve PCIe4 and all other bits!
    uint32_t vote = rd_gcc(u, X1E_GCC_VOTE2);
    if ((vote & X1E_GCC_QUP1_SE6_VOTES) != X1E_GCC_QUP1_SE6_VOTES) {
        wr_gcc(u, X1E_GCC_VOTE2, vote | X1E_GCC_QUP1_SE6_VOTES);
    }

    int e = wait_cbcr_on(u, X1E_GCC_CBCR_CORE_2X, false);
    if (e) return e;
    e = wait_cbcr_on(u, X1E_GCC_CBCR_CORE, false);
    if (e) return e;
    e = wait_cbcr_on(u, X1E_GCC_CBCR_M_AHB, true);
    if (e) return e;
    e = wait_cbcr_on(u, X1E_GCC_CBCR_S_AHB, true);
    if (e) return e;
    e = wait_cbcr_on(u, X1E_GCC_CBCR_S6, false);
    return e;
}

int x1e_geni_uart_suspend_clocks(struct x1e_geni_uart *u, uint32_t *vote2_out, uint32_t *cbcr_s6_out)
{
    if (!u || !u->io.rd_gcc || !u->io.wr_gcc || !u->io.rd_se || !u->io.wr_se || !u->io.delay_us)
        return -EINVAL;

    /* 先置手动 RFR not-ready 告知 WCN7850 主机即将休眠，再有序取消 SE6 TX/RX 引擎 */
    wr_se(u, X1E_UART_MANUAL_RFR, UART_MANUAL_RFR_EN | UART_RFR_NOT_READY);
    (void)stop_tx(u);
    (void)stop_rx(u);

    /* 仅撤销 SE6 独占时钟 X1E_GCC_WRAP1_S6 (bit 28)，严禁动共享的 WRAP1_CORE/AHB 防止影响 QUP1 SE0 触摸屏 */
    uint32_t vote = rd_gcc(u, X1E_GCC_VOTE2);
    if (vote & X1E_GCC_WRAP1_S6) {
        vote &= ~X1E_GCC_WRAP1_S6;
        wr_gcc(u, X1E_GCC_VOTE2, vote);
    }

    uint32_t cbcr = 0u;
    for (unsigned i = 0; i < 1000u; i++) {
        cbcr = rd_gcc(u, X1E_GCC_CBCR_S6);
        if (cbcr == 0xFFFFFFFFu || (cbcr & (1u << 31)))
            break;
        u->io.delay_us(u->io.ctx, 1);
    }
    if (vote2_out)
        *vote2_out = rd_gcc(u, X1E_GCC_VOTE2);
    if (cbcr_s6_out)
        *cbcr_s6_out = cbcr;
    return 0;
}

int x1e_geni_uart_resume_clocks(struct x1e_geni_uart *u)
{
    if (!u || !u->io.rd_gcc || !u->io.wr_gcc || !u->io.rd_se || !u->io.wr_se || !u->io.delay_us)
        return -EINVAL;

    int e = x1e_geni_uart_enable_clocks(u);
    if (e)
        return e;
    if (u->baud != 0u) {
        e = x1e_geni_uart_set_baud(u, u->baud);
        if (e)
            return e;
    }
    x1e_geni_uart_set_flow(u, true);
    if (!u->rx_running)
        start_rx(u);
    return 0;
}

static int select_rcg_for_baud(uint32_t baud, uint32_t osr, uint32_t *m_out, uint32_t *n_out, uint32_t *clk_div_out)
{
    // Source is P_GCC_GPLL0_OUT_EVEN (300 MHz, parent_map src=6, hid_div=1).
    // For osr=16 (QUP_HW_VER >= 0x20050000): target ser_clk = baud * 16 * clk_div.
    uint32_t m = 0, n = 0, div = 1;
    switch (baud) {
    case 115200:
        m = 384; n = 15625; // 7,372,800 Hz
        div = (osr == 16u) ? 4u : 2u;
        break;
    case 921600:
        m = 768; n = 15625; // 14,745,600 Hz
        div = (osr == 16u) ? 1u : 1u;
        break;
    case 1000000:
        m = 8; n = 75;      // 32,000,000 Hz
        div = (osr == 16u) ? 2u : 1u;
        break;
    case 2000000:
        m = 8; n = 75;      // 32,000,000 Hz
        div = 1u;
        break;
    case 3000000:
        m = 4; n = 25;      // 48,000,000 Hz
        div = 1u;
        break;
    case 3200000:
        m = 64; n = 375;    // 51,200,000 Hz
        div = 1u;
        break;
    default:
        return -EINVAL;
    }
    *m_out = m;
    *n_out = n;
    *clk_div_out = div;
    return 0;
}

int x1e_geni_uart_set_baud(struct x1e_geni_uart *u, uint32_t baud)
{
    if (!u || !u->io.rd_gcc || !u->io.wr_gcc || !u->io.rd_se || !u->io.wr_se)
        return -EINVAL;

    uint32_t m = 0, n = 0, clk_div = 1;
    int e = select_rcg_for_baud(baud, u->oversampling, &m, &n, &clk_div);
    if (e)
        return e;

    const bool was_rx = u->rx_running;
    if (was_rx) {
        e = stop_rx(u);
        if (e)
            return e;
    }

    // Configure gcc_qupv3_wrap1_s6_clk_src at 0x18770
    const uint32_t rcgr = X1E_GCC_RCGR_S6;
    uint32_t dfs = rd_gcc(u, rcgr + 0x14u);
    if (dfs & 1u) {
        wr_gcc(u, rcgr + 0x14u, dfs & ~1u);
        for (unsigned i = 0; i < 1000; i++) {
            if (!(rd_gcc(u, rcgr + 0x14u) & 1u))
                break;
            u->io.delay_us(u->io.ctx, 1);
        }
    }

    wr_gcc(u, rcgr + 0x08u, (rd_gcc(u, rcgr + 0x08u) & ~0xFFFFu) | (m & 0xFFFFu));
    wr_gcc(u, rcgr + 0x0Cu, (rd_gcc(u, rcgr + 0x0Cu) & ~0xFFFFu) | ((~(n - m)) & 0xFFFFu));
    wr_gcc(u, rcgr + 0x10u, (rd_gcc(u, rcgr + 0x10u) & ~0xFFFFu) | ((~n) & 0xFFFFu));

    uint32_t cfg = rd_gcc(u, rcgr + 0x04u);
    // hid_div = 1 (bits 4:0), src_sel = 6 (bits 10:8 = P_GCC_GPLL0_OUT_EVEN), mode = 2 (bits 13:12 = dual-edge)
    cfg = (cfg & ~(0x1Fu | (0x7u << 8) | (0x3u << 12) | (1u << 20))) | 1u | (6u << 8) | (2u << 12);
    wr_gcc(u, rcgr + 0x04u, cfg);
    wr_gcc(u, rcgr + 0x00u, rd_gcc(u, rcgr + 0x00u) | 1u);

    for (unsigned i = 0; i < 1000; i++) {
        if (!(rd_gcc(u, rcgr + 0x00u) & 1u))
            break;
        u->io.delay_us(u->io.ctx, 1);
    }
    if (rd_gcc(u, rcgr + 0x00u) & 1u)
        return -ETIMEDOUT;

    const uint32_t ser_cfg = ((clk_div & 0xFFFu) << 4) | 1u;
    wr_se(u, X1E_GENI_SER_M_CLK_CFG, ser_cfg);
    wr_se(u, X1E_GENI_SER_S_CLK_CFG, ser_cfg);
    wr_se(u, X1E_GENI_CLK_SEL, 0u);
    u->baud = baud;

    if (was_rx)
        start_rx(u);

    return 0;
}

int x1e_geni_uart_init(struct x1e_geni_uart *u, const struct x1e_geni_uart_io *io,
                       uint32_t qup_hw_ver, uint32_t initial_baud)
{
    if (!u || !io || !io->rd_se || !io->wr_se || !io->rd_gcc || !io->wr_gcc || !io->delay_us || !io->now_us)
        return -EINVAL;

    memset(u, 0, sizeof(*u));
    u->io = *io;
    u->qup_hw_ver = qup_hw_ver;
    u->oversampling = (qup_hw_ver >= 0x20050000u) ? 16u : 32u;

    int e = x1e_geni_uart_enable_clocks(u);
    if (e)
        return e;

    u->fw_rev = rd_se(u, X1E_GENI_FW_REVISION_RO);
    const uint32_t proto = (u->fw_rev >> 8) & 0xFFu;
    if (proto != X1E_GENI_PROTO_UART)
        return -ENXIO;

    const uint32_t hw0 = rd_se(u, X1E_GENI_HW_PARAM_0);
    const uint32_t hw1 = rd_se(u, X1E_GENI_HW_PARAM_1);
    u->tx_fifo_words = (hw0 >> 16) & 0x3Fu;
    u->rx_fifo_words = (hw1 >> 16) & 0x3Fu;
    if (u->tx_fifo_words < 4u || u->tx_fifo_words > 64u)
        u->tx_fifo_words = 16u;
    if (u->rx_fifo_words < 4u || u->rx_fifo_words > 64u)
        u->rx_fifo_words = 16u;

    e = stop_tx(u);
    if (e) return e;
    e = stop_rx(u);
    if (e) return e;

    wr_se(u, X1E_GENI_DMA_TX_IRQ_CLR, 0xFFFFFFFFu);
    wr_se(u, X1E_GENI_DMA_RX_IRQ_CLR, 0xFFFFFFFFu);
    wr_se(u, X1E_GENI_CGC_CTRL, rd_se(u, X1E_GENI_CGC_CTRL) | 0x7Fu);
    wr_se(u, X1E_GENI_OUTPUT_CTRL, 0x7Fu);
    wr_se(u, X1E_GENI_FORCE_DEFAULT, 1u);
    wr_se(u, X1E_GENI_DMA_MODE_EN, 0u); // FIFO mode

    wr_se(u, X1E_GENI_TX_PACKING_CFG0, GENI_TX_PACKING_4X8_CFG0);
    wr_se(u, X1E_GENI_TX_PACKING_CFG1, GENI_TX_PACKING_4X8_CFG1);
    wr_se(u, X1E_GENI_RX_PACKING_CFG0, GENI_RX_PACKING_1X8_CFG0);
    wr_se(u, X1E_GENI_RX_PACKING_CFG1, GENI_RX_PACKING_1X8_CFG1);
    wr_se(u, X1E_GENI_BYTE_GRAN, 0u);

    wr_se(u, X1E_UART_TX_WORD_LEN, 8u);
    wr_se(u, X1E_UART_RX_WORD_LEN, 8u);
    wr_se(u, X1E_UART_TX_STOP_BIT_LEN, 0u);
    wr_se(u, X1E_UART_TX_PARITY_CFG, 0u);
    wr_se(u, X1E_UART_RX_PARITY_CFG, 0u);
    wr_se(u, X1E_UART_RX_TRANS_CFG, 0u);
    wr_se(u, X1E_UART_RX_STALE_CNT, 160u); // 10 chars * 16 bits

    wr_se(u, X1E_GENI_TX_WATERMARK, 2u);
    wr_se(u, X1E_GENI_RX_WATERMARK, 1u);
    wr_se(u, X1E_GENI_RX_RFR_WATERMARK, u->rx_fifo_words - 4u);

    x1e_geni_uart_set_flow(u, true);

    e = x1e_geni_uart_set_baud(u, initial_baud ? initial_baud : 115200u);
    if (e)
        return e;

    start_rx(u);
    u->initialized = true;
    return 0;
}

void x1e_geni_uart_set_flow(struct x1e_geni_uart *u, bool hw_flow)
{
    if (!u || !u->io.wr_se)
        return;
    if (hw_flow) {
        wr_se(u, X1E_UART_TX_TRANS_CFG, 0u);
        wr_se(u, X1E_UART_MANUAL_RFR, 0u);
    } else {
        wr_se(u, X1E_UART_TX_TRANS_CFG, UART_CTS_MASK);
        wr_se(u, X1E_UART_MANUAL_RFR, UART_MANUAL_RFR_EN | UART_RFR_NOT_READY);
    }
}

static void rx_ring_push(struct x1e_geni_uart *u, uint8_t b)
{
    if (u->rx_trace_en && u->rx_trace_len < sizeof(u->rx_trace))
        u->rx_trace[u->rx_trace_len++] = b;
    const uint32_t next = (u->rx_head + 1u) % X1E_GENI_RX_RING_SIZE;
    if (next == u->rx_tail) {
        u->rx_overflows++;
        return;
    }
    u->rx_ring[u->rx_head] = b;
    u->rx_head = next;
    u->rx_bytes++;
}

void x1e_geni_uart_trace_reset(struct x1e_geni_uart *u, bool enable)
{
    if (!u)
        return;
    u->rx_trace_len = 0;
    u->rx_trace_en = enable;
}

size_t x1e_geni_uart_poll_rx(struct x1e_geni_uart *u)
{
    if (!u || !u->io.rd_se)
        return 0;

    size_t total = 0;
    for (;;) {
        const uint32_t s_irq = rd_se(u, X1E_GENI_S_IRQ_STATUS);
        if (s_irq)
            wr_se(u, X1E_GENI_S_IRQ_CLEAR, s_irq);

        const uint32_t st = rd_se(u, X1E_GENI_RX_FIFO_STATUS);
        const uint32_t wc = st & 0x01FFFFFFu;
        if (!wc)
            break;

        for (uint32_t i = 0; i < wc; i++) {
            const uint32_t w = rd_se(u, X1E_GENI_RX_FIFO);
            rx_ring_push(u, (uint8_t)(w & 0xFFu));
            total++;
        }
    }
    return total;
}

int x1e_geni_uart_write(struct x1e_geni_uart *u, const uint8_t *data, size_t len, uint32_t timeout_ms)
{
    if (!u || (!data && len))
        return -EINVAL;
    if (!len)
        return 0;

    const uint64_t deadline = u->io.now_us(u->io.ctx) + (uint64_t)timeout_ms * 1000ULL;
    size_t off = 0;

    while (off < len) {
        // Wait for any previous M_ACTIVE to finish
        while (rd_se(u, X1E_GENI_STATUS) & GENI_M_ACTIVE) {
            x1e_geni_uart_poll_rx(u);
            if (u->io.now_us(u->io.ctx) >= deadline)
                return -ETIMEDOUT;
            u->io.delay_us(u->io.ctx, 10);
        }

        size_t chunk = len - off;
        if (chunk > 512u)
            chunk = 512u;

        wr_se(u, X1E_GENI_M_IRQ_CLEAR, 0xFFFFFFFFu);
        wr_se(u, X1E_UART_TX_TRANS_LEN, (uint32_t)chunk);
        wr_se(u, X1E_GENI_M_CMD0, UART_START_TX << GENI_OPCODE_SHIFT);

        size_t pos = 0;
        while (pos < chunk) {
            x1e_geni_uart_poll_rx(u);
            const uint32_t tx_wc = rd_se(u, X1E_GENI_TX_FIFO_STATUS) & 0x0FFFFFFFu;
            if (tx_wc >= u->tx_fifo_words) {
                if (u->io.now_us(u->io.ctx) >= deadline) {
                    (void)stop_tx(u);
                    return -ETIMEDOUT;
                }
                u->io.delay_us(u->io.ctx, 10);
                continue;
            }
            const size_t avail_words = u->tx_fifo_words - tx_wc;
            size_t words_to_write = (chunk - pos + 3u) / 4u;
            if (words_to_write > avail_words)
                words_to_write = avail_words;

            for (size_t w = 0; w < words_to_write && pos < chunk; w++) {
                uint32_t word = 0;
                for (unsigned b = 0; b < 4u && pos < chunk; b++, pos++)
                    word |= ((uint32_t)data[off + pos]) << (8u * b);
                wr_se(u, X1E_GENI_TX_FIFO, word);
            }
        }

        // Wait for M_CMD_DONE and TX FIFO drain
        for (;;) {
            x1e_geni_uart_poll_rx(u);
            const uint32_t m_irq = rd_se(u, X1E_GENI_M_IRQ_STATUS);
            const uint32_t tx_wc = rd_se(u, X1E_GENI_TX_FIFO_STATUS) & 0x0FFFFFFFu;
            const bool m_act = (rd_se(u, X1E_GENI_STATUS) & GENI_M_ACTIVE) != 0;
            if ((m_irq & GENI_IRQ_CMD_DONE) && tx_wc == 0u && !m_act) {
                wr_se(u, X1E_GENI_M_IRQ_CLEAR, m_irq);
                break;
            }
            if (!m_act && tx_wc == 0u) {
                wr_se(u, X1E_GENI_M_IRQ_CLEAR, m_irq);
                break;
            }
            if (u->io.now_us(u->io.ctx) >= deadline) {
                (void)stop_tx(u);
                return -ETIMEDOUT;
            }
            u->io.delay_us(u->io.ctx, 10);
        }

        u->tx_bytes += chunk;
        off += chunk;
    }

    return 0;
}

size_t x1e_geni_uart_read(struct x1e_geni_uart *u, uint8_t *out, size_t max_len, uint32_t timeout_ms)
{
    if (!u || !out || !max_len)
        return 0;

    const uint64_t deadline = u->io.now_us(u->io.ctx) + (uint64_t)timeout_ms * 1000ULL;
    size_t got = 0;

    while (got < max_len) {
        (void)x1e_geni_uart_poll_rx(u);
        while (got < max_len && u->rx_tail != u->rx_head) {
            out[got++] = u->rx_ring[u->rx_tail];
            u->rx_tail = (u->rx_tail + 1u) % X1E_GENI_RX_RING_SIZE;
        }
        if (got >= max_len || u->io.now_us(u->io.ctx) >= deadline)
            break;
        u->io.delay_us(u->io.ctx, 50);
    }
    return got;
}

size_t x1e_geni_uart_read_nonblock(struct x1e_geni_uart *u, uint8_t *out, size_t max_len)
{
    if (!u || !out || !max_len)
        return 0;

    (void)x1e_geni_uart_poll_rx(u);
    size_t got = 0;
    while (got < max_len && u->rx_tail != u->rx_head) {
        out[got++] = u->rx_ring[u->rx_tail];
        u->rx_tail = (u->rx_tail + 1u) % X1E_GENI_RX_RING_SIZE;
    }
    return got;
}

void x1e_geni_uart_set_rx_irq(struct x1e_geni_uart *u, bool enable)
{
    if (!u || !u->io.wr_se)
        return;
    if (enable) {
        wr_se(u, X1E_GENI_S_IRQ_CLEAR, 0xFFFFFFFFu);
        wr_se(u, X1E_GENI_S_IRQ_EN, GENI_IRQ_RX_WM | GENI_IRQ_RX_LAST);
        wr_se(u, X1E_GENI_SE_IRQ_EN, X1E_GENI_SE_S_IRQ_EN);
    } else {
        wr_se(u, X1E_GENI_S_IRQ_EN, 0u);
        wr_se(u, X1E_GENI_SE_IRQ_EN, 0u);
        wr_se(u, X1E_GENI_S_IRQ_CLEAR, 0xFFFFFFFFu);
    }
}

void x1e_geni_uart_isr_mask_and_clear(struct x1e_geni_uart *u, uint32_t *s_irq_out, uint32_t *m_irq_out)
{
    if (!u || !u->io.rd_se || !u->io.wr_se)
        return;
    const uint32_t s_irq = rd_se(u, X1E_GENI_S_IRQ_STATUS);
    const uint32_t m_irq = rd_se(u, X1E_GENI_M_IRQ_STATUS);
    wr_se(u, X1E_GENI_S_IRQ_EN, 0u);
    wr_se(u, X1E_GENI_M_IRQ_EN, 0u);
    wr_se(u, X1E_GENI_SE_IRQ_EN, 0u);
    if (s_irq)
        wr_se(u, X1E_GENI_S_IRQ_CLEAR, s_irq);
    if (m_irq)
        wr_se(u, X1E_GENI_M_IRQ_CLEAR, m_irq);
    if (s_irq_out)
        *s_irq_out = s_irq;
    if (m_irq_out)
        *m_irq_out = m_irq;
}

uint32_t x1e_geni_uart_hw_rx_pending(const struct x1e_geni_uart *u)
{
    if (!u || !u->io.rd_se)
        return 0;
    return rd_se(u, X1E_GENI_RX_FIFO_STATUS) & 0x01FFFFFFu;
}

void x1e_geni_uart_flush_rx(struct x1e_geni_uart *u)
{
    if (!u)
        return;
    (void)x1e_geni_uart_poll_rx(u);
    u->rx_head = u->rx_tail = 0;
}

int x1e_geni_uart_loopback_test(struct x1e_geni_uart *u)
{
    static const uint8_t kPattern[16] = {
        0x01, 0x55, 0xAA, 0x00, 0xFF, 0x04, 0x0E, 0x7E,
        0x81, 0x42, 0x24, 0x18, 0x10, 0x20, 0x40, 0x80
    };
    if (!u || !u->initialized)
        return -EINVAL;

    x1e_geni_uart_flush_rx(u);
    wr_se(u, X1E_UART_LOOPBACK_CFG, 3u); // RX_TX_CTS_RTS_SORTED

    int e = x1e_geni_uart_write(u, kPattern, sizeof(kPattern), 100);
    uint8_t rx[16] = {0};
    size_t got = 0;
    if (!e)
        got = x1e_geni_uart_read(u, rx, sizeof(rx), 100);

    wr_se(u, X1E_UART_LOOPBACK_CFG, 0u);
    x1e_geni_uart_flush_rx(u);

    if (e)
        return e;
    if (got != sizeof(kPattern))
        return -EIO;
    if (memcmp(rx, kPattern, sizeof(kPattern)) != 0)
        return -EILSEQ;
    return 0;
}
