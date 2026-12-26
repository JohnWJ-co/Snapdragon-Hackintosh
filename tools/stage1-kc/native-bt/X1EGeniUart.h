// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EGeniUart: Clean-room polled GENI SE6 UART FIFO + X1E80100 GCC clock driver.
// Register offsets and bit definitions follow Linux qcom-geni-se.h, qcom_geni_serial.c,
// and gcc-x1e80100.c as hardware specifications; all code is original BSD-2-Clause-Patent.

#ifndef X1E_GENI_UART_H
#define X1E_GENI_UART_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Hardware physical addresses on X1E80100 (Yoga Slim 7x DT)
#define X1E_GCC_PHYS           0x00100000ULL
#define X1E_GCC_SIZE           0x00080000u
#define X1E_QUP1_WRAP_PHYS     0x00AC0000ULL
#define X1E_QUP1_WRAP_SIZE     0x00002000u
#define X1E_UART14_PHYS        0x00A98000ULL
#define X1E_UART14_SIZE        0x00004000u
#define X1E_UART14_INTID       838u
#define X1E_QUP1_SMMU_STREAM   0x0123u

// GCC offsets for QUPv3 Wrap1 SE6 (shared vote register 0x52008 with PCIe4!)
#define X1E_GCC_VOTE2          0x52008u
#define X1E_GCC_GPLL0_VOTE     0x52030u
#define X1E_GCC_WRAP1_CORE_2X  (1u << 18)
#define X1E_GCC_WRAP1_CORE     (1u << 19)
#define X1E_GCC_WRAP1_M_AHB    (1u << 20)
#define X1E_GCC_WRAP1_S_AHB    (1u << 21)
#define X1E_GCC_WRAP1_S6       (1u << 28)
#define X1E_GCC_QUP1_SE6_VOTES (X1E_GCC_WRAP1_CORE_2X | X1E_GCC_WRAP1_CORE | \
                                X1E_GCC_WRAP1_M_AHB | X1E_GCC_WRAP1_S_AHB | X1E_GCC_WRAP1_S6)

#define X1E_GCC_CBCR_S6        0x18764u
#define X1E_GCC_RCGR_S6        0x18770u
#define X1E_GCC_CBCR_M_AHB     0x23150u
#define X1E_GCC_CBCR_S_AHB     0x23154u
#define X1E_GCC_CBCR_CORE      0x23158u
#define X1E_GCC_CBCR_CORE_2X   0x23168u

// GENI SE register offsets
#define X1E_GENI_FORCE_DEFAULT     0x020u
#define X1E_GENI_OUTPUT_CTRL       0x024u
#define X1E_GENI_CGC_CTRL          0x028u
#define X1E_GENI_STATUS            0x040u
#define X1E_GENI_SER_M_CLK_CFG     0x048u
#define X1E_GENI_SER_S_CLK_CFG     0x04Cu
#define X1E_GENI_FW_REVISION_RO    0x068u
#define X1E_GENI_CLK_SEL           0x07Cu
#define X1E_UART_LOOPBACK_CFG      0x22Cu
#define X1E_GENI_BYTE_GRAN         0x254u
#define X1E_GENI_DMA_MODE_EN       0x258u
#define X1E_UART_TX_TRANS_CFG      0x25Cu
#define X1E_GENI_TX_PACKING_CFG0   0x260u
#define X1E_GENI_TX_PACKING_CFG1   0x264u
#define X1E_UART_TX_WORD_LEN       0x268u
#define X1E_UART_TX_STOP_BIT_LEN   0x26Cu
#define X1E_UART_TX_TRANS_LEN      0x270u
#define X1E_UART_RX_TRANS_CFG      0x280u
#define X1E_GENI_RX_PACKING_CFG0   0x284u
#define X1E_GENI_RX_PACKING_CFG1   0x288u
#define X1E_UART_RX_WORD_LEN       0x28Cu
#define X1E_UART_RX_STALE_CNT      0x294u
#define X1E_UART_TX_PARITY_CFG     0x2A4u
#define X1E_UART_RX_PARITY_CFG     0x2A8u
#define X1E_UART_MANUAL_RFR        0x2ACu
#define X1E_GENI_M_CMD0            0x600u
#define X1E_GENI_M_CMD_CTRL        0x604u
#define X1E_GENI_M_IRQ_STATUS      0x610u
#define X1E_GENI_M_IRQ_EN          0x614u
#define X1E_GENI_M_IRQ_CLEAR       0x618u
#define X1E_GENI_S_CMD0            0x630u
#define X1E_GENI_S_CMD_CTRL        0x634u
#define X1E_GENI_S_IRQ_STATUS      0x640u
#define X1E_GENI_S_IRQ_EN          0x644u
#define X1E_GENI_S_IRQ_CLEAR       0x648u
#define X1E_GENI_TX_FIFO           0x700u
#define X1E_GENI_RX_FIFO           0x780u
#define X1E_GENI_TX_FIFO_STATUS    0x800u
#define X1E_GENI_RX_FIFO_STATUS    0x804u
#define X1E_GENI_TX_WATERMARK      0x80Cu
#define X1E_GENI_RX_WATERMARK      0x810u
#define X1E_GENI_RX_RFR_WATERMARK  0x814u
#define X1E_GENI_IOS               0x908u
#define X1E_GENI_SE_IRQ_EN         0xE1Cu
#define X1E_GENI_HW_PARAM_0        0xE24u
#define X1E_GENI_HW_PARAM_1        0xE28u
#define X1E_GENI_DMA_TX_IRQ_CLR    0xC44u
#define X1E_GENI_DMA_RX_IRQ_CLR    0xD44u

#define X1E_GENI_PROTO_UART        2u
#define X1E_GENI_RX_RING_SIZE      16384u

// GENI M/S IRQ bit masks (exported for B2 interrupt handling)
#define X1E_GENI_IRQ_CMD_DONE      (1u << 0)
#define X1E_GENI_IRQ_CMD_CANCEL    (1u << 4)
#define X1E_GENI_IRQ_CMD_ABORT     (1u << 5)
#define X1E_GENI_IRQ_RX_WM         (1u << 26)
#define X1E_GENI_IRQ_RX_LAST       (1u << 27)
#define X1E_GENI_IRQ_TX_WM         (1u << 30)

// GENI_SE_IRQ_EN (0xE1C) routing bits
#define X1E_GENI_SE_DMA_RX_IRQ_EN  (1u << 0)
#define X1E_GENI_SE_DMA_TX_IRQ_EN  (1u << 1)
#define X1E_GENI_SE_M_IRQ_EN       (1u << 2)
#define X1E_GENI_SE_S_IRQ_EN       (1u << 3)

struct x1e_geni_uart_io {
    void *ctx;
    uint32_t (*rd_se)(void *ctx, uint32_t off);
    void (*wr_se)(void *ctx, uint32_t off, uint32_t val);
    uint32_t (*rd_gcc)(void *ctx, uint32_t off);
    void (*wr_gcc)(void *ctx, uint32_t off, uint32_t val);
    void (*delay_us)(void *ctx, uint32_t us);
    uint64_t (*now_us)(void *ctx);
};

struct x1e_geni_uart {
    struct x1e_geni_uart_io io;
    uint32_t qup_hw_ver;
    uint32_t fw_rev;
    uint32_t tx_fifo_words;
    uint32_t rx_fifo_words;
    uint32_t oversampling;
    uint32_t baud;
    bool initialized;
    bool rx_running;
    uint8_t rx_ring[X1E_GENI_RX_RING_SIZE];
    uint32_t rx_head;
    uint32_t rx_tail;
    uint64_t tx_bytes;
    uint64_t rx_bytes;
    uint64_t rx_overflows;
    uint8_t rx_trace[64];
    uint32_t rx_trace_len;
    bool rx_trace_en;
};

void x1e_geni_uart_trace_reset(struct x1e_geni_uart *u, bool enable);

int x1e_geni_uart_enable_clocks(struct x1e_geni_uart *u);
int x1e_geni_uart_suspend_clocks(struct x1e_geni_uart *u, uint32_t *vote2_out, uint32_t *cbcr_s6_out);
int x1e_geni_uart_resume_clocks(struct x1e_geni_uart *u);
int x1e_geni_uart_set_baud(struct x1e_geni_uart *u, uint32_t baud);
int x1e_geni_uart_init(struct x1e_geni_uart *u, const struct x1e_geni_uart_io *io,
                       uint32_t qup_hw_ver, uint32_t initial_baud);
void x1e_geni_uart_set_flow(struct x1e_geni_uart *u, bool hw_flow);
int x1e_geni_uart_write(struct x1e_geni_uart *u, const uint8_t *data, size_t len, uint32_t timeout_ms);
size_t x1e_geni_uart_poll_rx(struct x1e_geni_uart *u);
size_t x1e_geni_uart_read(struct x1e_geni_uart *u, uint8_t *out, size_t max_len, uint32_t timeout_ms);
size_t x1e_geni_uart_read_nonblock(struct x1e_geni_uart *u, uint8_t *out, size_t max_len);
void x1e_geni_uart_flush_rx(struct x1e_geni_uart *u);
int x1e_geni_uart_loopback_test(struct x1e_geni_uart *u);
void x1e_geni_uart_set_rx_irq(struct x1e_geni_uart *u, bool enable);
void x1e_geni_uart_isr_mask_and_clear(struct x1e_geni_uart *u, uint32_t *s_irq_out, uint32_t *m_irq_out);
uint32_t x1e_geni_uart_hw_rx_pending(const struct x1e_geni_uart *u);

#ifdef __cplusplus
}
#endif

#endif // X1E_GENI_UART_H
