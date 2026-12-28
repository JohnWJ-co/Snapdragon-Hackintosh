/* Clean-room macOS Hypervisor.framework Docker VMM (P5 x1e-docker-vmm).
 * Runs official Docker Engine inside a Linux guest on Apple Silicon (M1 Max validation)
 * using the exact same VirtIO 1.2 device stack & security guards intended for X1E.
 *
 * Security properties:
 *  - Optional --drop-uid/--drop-gid: drops privileges permanently via priv_drop.c
 *    immediately after opening privileged resources, before touching sockets/files.
 *  - Unix domain socket only (mode 0600, stale-owned cleanup only, never TCP 2375).
 *  - virtio-blk uses F_FULLFSYNC and propagates VIRTIO_BLK_S_IOERR.
 *  - virtio-fs confines all operations beneath --share via O_RESOLVE_BENEATH + O_NOFOLLOW.
 *  - -v/--mount outside --share rejected with HTTP 403 Forbidden.
 *  - Dynamic -p binds strictly to 127.0.0.1 and releases immediately on container exit.
 *  - User-mode virtio-net NAT + DNS proxy (zero GPL).
 */
#ifdef X1E_USE_LIBX1EHV
#include "../hvlib/include/Hypervisor/Hypervisor.h"
#define p5_hv_vm_config_release(c)  hv_vm_config_release(c)
#define p5_hv_gic_config_release(c) ((void)(c))
#elif defined(__APPLE__)
#include <Hypervisor/Hypervisor.h>
#include <os/object.h>
#define p5_hv_vm_config_release(c)  os_release(c)
#define p5_hv_gic_config_release(c) os_release(c)
#endif
#include "p5_common.h"
#include "../userspace/fdt.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define RAM_BASE   0x40000000ULL
#define KERN_OFF   0x00200000ULL
#define INITRD_OFF 0x08000000ULL   /* 128 MiB */
#define DTB_OFF    0x10000000ULL   /* 256 MiB (plenty of room for large initrd) */
#define GICD_BASE  0x08000000ULL
#define GICR_BASE  0x080A0000ULL
#define PL011_BASE 0x09000000ULL
#define PL011_IRQ  33U
#define MAX_VCPUS  8U

uint8_t *g_p5_ram = NULL;
uint64_t g_p5_ram_base = RAM_BASE;
uint64_t g_p5_ram_size = 0;

static uint32_t g_ncpus = 2;
static volatile int g_stop = 0;
static volatile int g_sig_shutdown = 0;

static pthread_mutex_t g_uart_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_uart_ibrd, g_uart_fbrd, g_uart_lcrh, g_uart_cr, g_uart_ifls, g_uart_imsc, g_uart_ris;

static void on_signal(int sig) {
    (void)sig;
    g_sig_shutdown = 1;
}

static size_t build_p5_fdt(uint8_t *dst, size_t cap, uint64_t ram_base, uint64_t ram_size,
                           uint32_t ncpus, uint64_t initrd_start, uint64_t initrd_end,
                           const char *bootargs) {
    struct fdt_buf f = { .base = dst, .cap = cap, .off = 40 + 16, .str_off = 0 };
    memset(dst, 0, 56);
    uint32_t struct_off = (uint32_t)f.off;

    fdt_begin(&f, "");
    fdt_prop_str(&f, "compatible", "linux,dummy-virt");
    fdt_prop_u32(&f, "#address-cells", 2);
    fdt_prop_u32(&f, "#size-cells", 2);
    fdt_prop_u32(&f, "interrupt-parent", 1);

    fdt_begin(&f, "chosen");
    fdt_prop_str(&f, "bootargs", bootargs);
    fdt_prop_str(&f, "stdout-path", "/pl011@9000000");
    if (initrd_end > initrd_start) {
        fdt_prop_u64(&f, "linux,initrd-start", initrd_start);
        fdt_prop_u64(&f, "linux,initrd-end", initrd_end);
    }
    fdt_end(&f);

    fdt_begin(&f, "memory@40000000");
    fdt_prop_str(&f, "device_type", "memory");
    fdt_prop_reg2(&f, "reg", ram_base, ram_size);
    fdt_end(&f);

    fdt_begin(&f, "cpus");
    fdt_prop_u32(&f, "#address-cells", 1);
    fdt_prop_u32(&f, "#size-cells", 0);
    for (uint32_t i = 0; i < ncpus; i++) {
        char cname[16];
        snprintf(cname, sizeof(cname), "cpu@%u", i);
        fdt_begin(&f, cname);
        fdt_prop_str(&f, "device_type", "cpu");
        fdt_prop_str(&f, "compatible", "arm,armv8");
        fdt_prop_u32(&f, "reg", i);
        fdt_prop_str(&f, "enable-method", "psci");
        fdt_end(&f);
    }
    fdt_end(&f);

    fdt_begin(&f, "psci");
    const char psci_compat[] = "arm,psci-1.0\0arm,psci-0.2";
    fdt_prop(&f, "compatible", psci_compat, sizeof(psci_compat));
    fdt_prop_str(&f, "method", "hvc");
    fdt_end(&f);

    fdt_begin(&f, "timer");
    fdt_prop_str(&f, "compatible", "arm,armv8-timer");
    uint8_t tirq[48];
    uint32_t tv[12] = { 1, 13, 4,  1, 14, 4,  1, 11, 4,  1, 10, 4 };
    for (int i = 0; i < 12; i++) fdt_w32(tirq + i * 4, tv[i]);
    fdt_prop(&f, "interrupts", tirq, sizeof(tirq));
    fdt_prop(&f, "always-on", "", 0);
    fdt_end(&f);

    fdt_begin(&f, "intc@8000000");
    fdt_prop_str(&f, "compatible", "arm,gic-v3");
    fdt_prop_u32(&f, "#interrupt-cells", 3);
    fdt_prop(&f, "interrupt-controller", "", 0);
    fdt_prop_u32(&f, "phandle", 1);
    uint8_t greg[32];
    fdt_w32(greg + 0, 0); fdt_w32(greg + 4, (uint32_t)GICD_BASE); fdt_w32(greg + 8, 0); fdt_w32(greg + 12, 0x10000);
    fdt_w32(greg + 16, 0); fdt_w32(greg + 20, (uint32_t)GICR_BASE); fdt_w32(greg + 24, 0); fdt_w32(greg + 28, 0x200000);
    fdt_prop(&f, "reg", greg, sizeof(greg));
    fdt_end(&f);

    fdt_begin(&f, "apb-pclk");
    fdt_prop_str(&f, "compatible", "fixed-clock");
    fdt_prop_u32(&f, "#clock-cells", 0);
    fdt_prop_u32(&f, "clock-frequency", 24000000);
    fdt_prop_u32(&f, "phandle", 2);
    fdt_end(&f);

    fdt_begin(&f, "pl011@9000000");
    const char ucompat[] = "arm,pl011\0arm,primecell";
    fdt_prop(&f, "compatible", ucompat, sizeof(ucompat));
    fdt_prop_reg2(&f, "reg", PL011_BASE, 0x1000ULL);
    uint8_t uirq[12]; fdt_w32(uirq, 0); fdt_w32(uirq + 4, 1); fdt_w32(uirq + 8, 4);
    fdt_prop(&f, "interrupts", uirq, sizeof(uirq));
    uint8_t uclks[8]; fdt_w32(uclks, 2); fdt_w32(uclks + 4, 2);
    fdt_prop(&f, "clocks", uclks, sizeof(uclks));
    const char ucnames[] = "uartclk\0apb_pclk";
    fdt_prop(&f, "clock-names", ucnames, sizeof(ucnames));
    fdt_end(&f);

    const struct { const char *name; uint64_t base; uint32_t spi; } devs[] = {
        { "virtio_mmio@a000000", P5_VSOCK_BASE, P5_VSOCK_IRQ - 32 },
        { "virtio_mmio@a001000", P5_VBLK_BASE,  P5_VBLK_IRQ  - 32 },
        { "virtio_mmio@a002000", P5_VFS_BASE,   P5_VFS_IRQ   - 32 },
        { "virtio_mmio@a003000", P5_VNET_BASE,  P5_VNET_IRQ  - 32 },
    };
    for (int i = 0; i < 4; i++) {
        fdt_begin(&f, devs[i].name);
        fdt_prop_str(&f, "compatible", "virtio,mmio");
        fdt_prop_reg2(&f, "reg", devs[i].base, 0x1000ULL);
        uint8_t irq[12]; fdt_w32(irq, 0); fdt_w32(irq + 4, devs[i].spi); fdt_w32(irq + 8, 4);
        fdt_prop(&f, "interrupts", irq, sizeof(irq));
        fdt_prop(&f, "dma-coherent", "", 0);
        fdt_end(&f);
    }

    fdt_end(&f);
    fdt_put32(&f, FDT_END);

    uint32_t struct_sz = (uint32_t)(f.off - struct_off);
    uint32_t str_off = (uint32_t)f.off;
    memcpy(dst + str_off, f.strs, f.str_off);
    uint32_t total = str_off + (uint32_t)f.str_off;
    fdt_w32(dst + 0,  0xd00dfeed);
    fdt_w32(dst + 4,  total);
    fdt_w32(dst + 8,  struct_off);
    fdt_w32(dst + 12, str_off);
    fdt_w32(dst + 16, 40);
    fdt_w32(dst + 20, 17);
    fdt_w32(dst + 24, 16);
    fdt_w32(dst + 28, 0);
    fdt_w32(dst + 32, (uint32_t)f.str_off);
    fdt_w32(dst + 36, struct_sz);
    return total;
}

static uint8_t *load_file(const char *path, size_t *out_len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    off_t sz = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);
    if (sz <= 0) { close(fd); return NULL; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { close(fd); return NULL; }
    size_t got = 0;
    while (got < (size_t)sz) {
        ssize_t n = read(fd, buf + got, (size_t)sz - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    *out_len = got;
    return buf;
}

static int decompress_kernel(const uint8_t *src, size_t slen, uint8_t *dst, size_t dcap, size_t *out_len) {
    if (slen > 2 && src[0] == 0x1f && src[1] == 0x8b) {
        z_stream zs;
        memset(&zs, 0, sizeof(zs));
        if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) return -1;
        zs.next_in = (Bytef *)src;
        zs.avail_in = (uInt)slen;
        zs.next_out = dst;
        zs.avail_out = (uInt)dcap;
        int rc = inflate(&zs, Z_FINISH);
        *out_len = zs.total_out;
        inflateEnd(&zs);
        return (rc == Z_STREAM_END) ? 0 : -1;
    }
    if (slen > dcap) return -1;
    memcpy(dst, src, slen);
    *out_len = slen;
    return 0;
}

#if defined(__APPLE__) || defined(X1E_USE_LIBX1EHV)
static hv_vcpu_t g_vcpus[MAX_VCPUS];
static int g_vcpu_started[MAX_VCPUS];
static pthread_t g_vcpu_thr[MAX_VCPUS];
static uint64_t g_vcpu_entry[MAX_VCPUS];
static uint64_t g_vcpu_ctx[MAX_VCPUS];
static pthread_mutex_t g_cpu_mu = PTHREAD_MUTEX_INITIALIZER;

void p5_set_irq(uint32_t spi_intid, bool level) {
    (void)hv_gic_set_spi(spi_intid, level);
}

static void *vcpu_thread(void *arg);

static int start_secondary(uint32_t id, uint64_t entry, uint64_t ctx) {
    if (id == 0 || id >= g_ncpus) return -2;
    pthread_mutex_lock(&g_cpu_mu);
    if (g_vcpu_started[id]) { pthread_mutex_unlock(&g_cpu_mu); return -4; }
    g_vcpu_started[id] = 1;
    g_vcpu_entry[id] = entry;
    g_vcpu_ctx[id] = ctx;
    pthread_mutex_unlock(&g_cpu_mu);
    if (pthread_create(&g_vcpu_thr[id], NULL, vcpu_thread, (void *)(uintptr_t)id) != 0)
        return -1;
    return 0;
}

static uint64_t pl011_read(uint64_t off) {
    pthread_mutex_lock(&g_uart_mu);
    uint64_t v = 0;
    switch (off) {
    case 0x018: v = 0x90; break;
    case 0x024: v = g_uart_ibrd; break;
    case 0x028: v = g_uart_fbrd; break;
    case 0x02c: v = g_uart_lcrh; break;
    case 0x030: v = g_uart_cr; break;
    case 0x034: v = g_uart_ifls; break;
    case 0x038: v = g_uart_imsc; break;
    case 0x03c: v = g_uart_ris; break;
    case 0x040: v = g_uart_ris & g_uart_imsc; break;
    case 0xfe0: v = 0x11; break; case 0xfe4: v = 0x10; break;
    case 0xfe8: v = 0x14; break; case 0xfec: v = 0x00; break;
    case 0xff0: v = 0x0d; break; case 0xff4: v = 0xf0; break;
    case 0xff8: v = 0x05; break; case 0xffc: v = 0xb1; break;
    default: break;
    }
    pthread_mutex_unlock(&g_uart_mu);
    return v;
}

static void pl011_write(uint64_t off, uint64_t val) {
    pthread_mutex_lock(&g_uart_mu);
    switch (off) {
    case 0x000: {
        char ch = (char)(val & 0xff);
        (void)write(STDOUT_FILENO, &ch, 1);
        g_uart_ris |= (1u << 5);
        p5_set_irq(PL011_IRQ, (g_uart_ris & g_uart_imsc) != 0);
        break;
    }
    case 0x024: g_uart_ibrd = (uint32_t)val; break;
    case 0x028: g_uart_fbrd = (uint32_t)val; break;
    case 0x02c: g_uart_lcrh = (uint32_t)val; break;
    case 0x030: g_uart_cr = (uint32_t)val; break;
    case 0x034: g_uart_ifls = (uint32_t)val; break;
    case 0x038:
        g_uart_imsc = (uint32_t)val;
        p5_set_irq(PL011_IRQ, (g_uart_ris & g_uart_imsc) != 0);
        break;
    case 0x044:
        g_uart_ris &= ~(uint32_t)val;
        p5_set_irq(PL011_IRQ, (g_uart_ris & g_uart_imsc) != 0);
        break;
    default: break;
    }
    pthread_mutex_unlock(&g_uart_mu);
}

static void *vcpu_thread(void *arg) {
    uint32_t id = (uint32_t)(uintptr_t)arg;
    hv_vcpu_t vcpu = 0;
    hv_vcpu_exit_t *ex = NULL;
    if (hv_vcpu_create(&vcpu, &ex, NULL) != HV_SUCCESS) {
        fprintf(stderr, "[vmm] hv_vcpu_create(%u) failed\n", id);
        g_stop = 1;
        return NULL;
    }
    g_vcpus[id] = vcpu;
    hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_MPIDR_EL1, 0x80000000ULL | id);
#ifdef X1E_USE_LIBX1EHV
    hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SCTLR_EL1, 0x30D00980ULL);
    hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_CPACR_EL1, 3ULL << 20);
#endif
    hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3c5);
    hv_vcpu_set_reg(vcpu, HV_REG_X0, g_vcpu_ctx[id]);
    hv_vcpu_set_reg(vcpu, HV_REG_PC, g_vcpu_entry[id]);

    while (!g_stop) {
        hv_return_t r = hv_vcpu_run(vcpu);
        if (r != HV_SUCCESS) {
            fprintf(stderr, "[vmm] hv_vcpu_run(%u) error 0x%x\n", id, (unsigned)r);
            break;
        }
        if (ex->reason == HV_EXIT_REASON_CANCELED) continue;
        if (ex->reason == HV_EXIT_REASON_VTIMER_ACTIVATED) {
            hv_vcpu_set_vtimer_mask(vcpu, false);
            continue;
        }
        if (ex->reason != HV_EXIT_REASON_EXCEPTION) continue;
        uint64_t esr = ex->exception.syndrome;
        uint64_t ec = (esr >> 26) & 0x3fULL;
        if (ec == 0x16ULL || ec == 0x17ULL) { /* HVC/SMC: PSCI + SMCCC 1.1 */
            uint64_t fn = 0, a1 = 0, a2 = 0, a3 = 0;
            hv_vcpu_get_reg(vcpu, HV_REG_X0, &fn);
            hv_vcpu_get_reg(vcpu, HV_REG_X1, &a1);
            hv_vcpu_get_reg(vcpu, HV_REG_X2, &a2);
            hv_vcpu_get_reg(vcpu, HV_REG_X3, &a3);
            uint32_t fid = (uint32_t)fn;
            int64_t ret = -1;
            if (fid == 0x80000000u) ret = 0x00010001; /* SMCCC_VERSION 1.1 */
            else if (fid == 0x80000001u) ret = -1;    /* SMCCC_ARCH_FEATURES */
            else if (fid == 0x84000000u) ret = 0x00010000; /* PSCI_VERSION 1.0 */
            else if (fid == 0x8400000Au) {
                uint32_t q = (uint32_t)a1;
                ret = (q == 0x84000000u || q == 0x84000002u || q == 0xC4000003u || q == 0x84000003u ||
                       q == 0xC4000004u || q == 0x84000004u || q == 0x84000006u ||
                       q == 0x84000008u || q == 0x84000009u || q == 0xC4000001u || q == 0x80000000u) ? 0 : -1;
            } else if (fid == 0x84000006u) ret = 2; /* MIGRATE_INFO_TYPE: TOS absent */
            else if (fid == 0xC4000001u || fid == 0x84000001u) ret = 0; /* CPU_SUSPEND */
            else if (fid == 0x84000002u) break; /* CPU_OFF */
            else if (fid == 0xC4000003u || fid == 0x84000003u) {
                ret = start_secondary((uint32_t)(a1 & 0xffu), a2, a3);
            } else if (fid == 0xC4000004u || fid == 0x84000004u) {
                uint32_t t = (uint32_t)(a1 & 0xffu);
                ret = (t >= g_ncpus) ? -2 : (g_vcpu_started[t] ? 0 : 1);
            } else if (fid == 0x84000008u || fid == 0x84000009u || fid == 0xC4000012u) {
                fprintf(stderr, "\n[vmm] guest PSCI %s\n", fid == 0x84000008u ? "SYSTEM_OFF" : "SYSTEM_RESET");
                g_stop = 1;
                for (uint32_t k = 0; k < g_ncpus; k++)
                    if (k != id && g_vcpu_started[k]) hv_vcpus_exit(&g_vcpus[k], 1);
                break;
            }
            hv_vcpu_set_reg(vcpu, HV_REG_X0, (uint64_t)ret);
            if (ec == 0x17ULL) {
                uint64_t pc = 0;
                hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
                hv_vcpu_set_reg(vcpu, HV_REG_PC, pc + 4);
            }
            continue;
        }
        if (ec == 0x24ULL) { /* Data Abort: MMIO */
            uint64_t ipa = ex->exception.physical_address;
            uint64_t pc = 0;
            hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
            bool is_w = ((esr >> 6) & 1ULL) != 0;
            uint32_t srt = (uint32_t)((esr >> 16) & 0x1fULL);
            uint64_t wval = 0, rval = 0;
            if (is_w && srt != 31) hv_vcpu_get_reg(vcpu, (hv_reg_t)srt, &wval);

            if (ipa >= PL011_BASE && ipa < PL011_BASE + 0x1000) {
                if (is_w) pl011_write(ipa - PL011_BASE, wval);
                else rval = pl011_read(ipa - PL011_BASE);
            } else if (ipa >= P5_VSOCK_BASE && ipa < P5_VSOCK_BASE + 0x1000) {
                if (is_w) p5_vsock_mmio_write(ipa - P5_VSOCK_BASE, wval);
                else rval = p5_vsock_mmio_read(ipa - P5_VSOCK_BASE);
            } else if (ipa >= P5_VBLK_BASE && ipa < P5_VBLK_BASE + 0x1000) {
                if (is_w) p5_vblk_mmio_write(ipa - P5_VBLK_BASE, wval);
                else rval = p5_vblk_mmio_read(ipa - P5_VBLK_BASE);
            } else if (ipa >= P5_VFS_BASE && ipa < P5_VFS_BASE + 0x1000) {
                if (is_w) p5_vfs_mmio_write(ipa - P5_VFS_BASE, wval);
                else rval = p5_vfs_mmio_read(ipa - P5_VFS_BASE);
            } else if (ipa >= P5_VNET_BASE && ipa < P5_VNET_BASE + 0x1000) {
                if (is_w) p5_net_mmio_write(ipa - P5_VNET_BASE, wval);
                else rval = p5_net_mmio_read(ipa - P5_VNET_BASE);
            }
            if (!is_w && srt != 31) hv_vcpu_set_reg(vcpu, (hv_reg_t)srt, rval);
            hv_vcpu_set_reg(vcpu, HV_REG_PC, pc + 4);
            continue;
        }
        if (ec == 0x18ULL) {
            uint64_t pc = 0;
            hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
            bool is_rd = (esr & 1ULL) != 0;
            uint32_t rt = (uint32_t)((esr >> 5) & 0x1fULL);
            if (is_rd && rt != 31) hv_vcpu_set_reg(vcpu, (hv_reg_t)rt, 0);
            hv_vcpu_set_reg(vcpu, HV_REG_PC, pc + 4);
            continue;
        }
        if (ec == 0x01ULL) { /* WFI/WFE */
            uint64_t pc = 0;
            hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
            hv_vcpu_set_reg(vcpu, HV_REG_PC, pc + 4);
            usleep(100);
            continue;
        }
        uint64_t pc = 0;
        hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
        fprintf(stderr, "[vmm] vCPU %u unexpected EC=0x%llx ESR=0x%llx PC=0x%llx IPA=0x%llx\n",
                id, (unsigned long long)ec, (unsigned long long)esr,
                (unsigned long long)pc, (unsigned long long)ex->exception.physical_address);
        g_stop = 1;
        break;
    }
    hv_vcpu_destroy(vcpu);
    return NULL;
}

static void *shutdown_watch_thread(void *arg) {
    (void)arg;
    while (!g_stop) {
        if (g_sig_shutdown) {
            fprintf(stderr, "[vmm] signal received, requesting guest graceful poweroff...\n");
            int vfd = p5_vsock_connect(2377);
            if (vfd >= 0) {
                (void)write(vfd, "POWEROFF\n", 9);
                char ack[16];
                (void)read(vfd, ack, sizeof(ack));
                close(vfd);
            }
            for (int i = 0; i < 150 && !g_stop; i++) usleep(100000);
            if (!g_stop) {
                fprintf(stderr, "[vmm] graceful shutdown timed out, stopping vCPUs\n");
                g_stop = 1;
                for (uint32_t k = 0; k < g_ncpus; k++)
                    if (g_vcpu_started[k]) hv_vcpus_exit(&g_vcpus[k], 1);
            }
            break;
        }
        usleep(100000);
    }
    return NULL;
}
#endif

int main(int argc, char **argv) {
    const char *kern_p = NULL, *ird_p = NULL, *disk_p = NULL, *share_p = NULL, *sock_p = NULL;
    uint32_t mem_mib = 2048;
    int drop_uid = -1, drop_gid = -1;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--kernel") && i + 1 < argc) kern_p = argv[++i];
        else if (!strcmp(argv[i], "--initrd") && i + 1 < argc) ird_p = argv[++i];
        else if (!strcmp(argv[i], "--disk") && i + 1 < argc) disk_p = argv[++i];
        else if (!strcmp(argv[i], "--share") && i + 1 < argc) share_p = argv[++i];
        else if (!strcmp(argv[i], "--sock") && i + 1 < argc) sock_p = argv[++i];
        else if (!strcmp(argv[i], "--cpus") && i + 1 < argc) g_ncpus = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--mem") && i + 1 < argc) mem_mib = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--drop-uid") && i + 1 < argc) drop_uid = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--drop-gid") && i + 1 < argc) drop_gid = atoi(argv[++i]);
    }
    if (!kern_p || !ird_p || !disk_p || !share_p || !sock_p) {
        fprintf(stderr, "usage: %s --kernel Image.gz --initrd initrd.gz --disk disk.img --share dir --sock docker.sock [--cpus N] [--mem MiB]\n", argv[0]);
        return 2;
    }
    if (g_ncpus < 1) g_ncpus = 1;
    if (g_ncpus > MAX_VCPUS) g_ncpus = MAX_VCPUS;

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

#if !defined(__APPLE__) && !defined(X1E_USE_LIBX1EHV)
    fprintf(stderr, "[vmm] this binary uses Hypervisor API (build on macOS arm64)\n");
    return 1;
#else
    /* Create VM first so /dev/x1evm (mode 0600 root) binds to our vm_map BEFORE dropping root. */
    hv_vm_config_t cfg = hv_vm_config_create();
    hv_vm_config_set_ipa_granule(cfg, HV_IPA_GRANULE_4KB);
    if (hv_vm_create(cfg) != HV_SUCCESS) { fprintf(stderr, "[vmm] hv_vm_create failed\n"); return 1; }
    p5_hv_vm_config_release(cfg);

    if (drop_uid >= 0 && drop_gid >= 0) {
        if (x1e_drop_privileges((uid_t)drop_uid, (gid_t)drop_gid) != 0) {
            fprintf(stderr, "[vmm] privilege drop failed\n");
            hv_vm_destroy();
            return 1;
        }
        fprintf(stderr, "[vmm] privileges dropped permanently: uid=%u euid=%u gid=%u egid=%u\n",
                (unsigned)getuid(), (unsigned)geteuid(), (unsigned)getgid(), (unsigned)getegid());
    }

    g_p5_ram_size = (uint64_t)mem_mib * 1024ULL * 1024ULL;
    g_p5_ram = (uint8_t *)mmap(NULL, g_p5_ram_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (g_p5_ram == MAP_FAILED) { perror("mmap"); hv_vm_destroy(); return 1; }

    size_t klen = 0, img_len = 0, ilen = 0;
    uint8_t *kraw = load_file(kern_p, &klen);
    uint8_t *iraw = load_file(ird_p, &ilen);
    if (!kraw || !iraw) { fprintf(stderr, "[vmm] failed to load kernel/initrd\n"); hv_vm_destroy(); return 1; }
    if (decompress_kernel(kraw, klen, g_p5_ram + KERN_OFF, 96ULL * 1024ULL * 1024ULL, &img_len) != 0) {
        fprintf(stderr, "[vmm] kernel decompress failed\n"); hv_vm_destroy(); return 1;
    }
    free(kraw);
    if (ilen > 256ULL * 1024ULL * 1024ULL) { fprintf(stderr, "[vmm] initrd too large\n"); hv_vm_destroy(); return 1; }
    memcpy(g_p5_ram + INITRD_OFF, iraw, ilen);
    free(iraw);
    char bootargs[256];
    snprintf(bootargs, sizeof(bootargs),
             "console=ttyAMA0 earlycon=pl011,0x09000000 random.trust_cpu=on x1e_epoch=%ld rdinit=/init",
             (long)time(NULL));
    size_t dlen = build_p5_fdt(g_p5_ram + DTB_OFF, 0x10000, RAM_BASE, g_p5_ram_size, g_ncpus,
                               RAM_BASE + INITRD_OFF, RAM_BASE + INITRD_OFF + ilen, bootargs);
    fprintf(stderr, "[vmm] loaded kernel=%zu B initrd=%zu B dtb=%zu B ram=%u MiB cpus=%u\n",
            img_len, ilen, dlen, mem_mib, g_ncpus);

    /* Map guest RAM in <= 512 MiB chunks to respect X1E_VM_MAX_MAP_SIZE per ioctl. */
    const uint64_t map_chunk_max = 512ULL * 1024ULL * 1024ULL;
    for (uint64_t off = 0; off < g_p5_ram_size; ) {
        uint64_t chunk = g_p5_ram_size - off;
        if (chunk > map_chunk_max) chunk = map_chunk_max;
        hv_return_t mr = hv_vm_map(g_p5_ram + off, RAM_BASE + off, chunk,
                                   HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
        if (mr != HV_SUCCESS) {
            fprintf(stderr, "[vmm] hv_vm_map off=0x%llx len=0x%llx failed (0x%x)\n",
                    (unsigned long long)off, (unsigned long long)chunk, (unsigned)mr);
            hv_vm_destroy();
            return 1;
        }
        off += chunk;
    }

    hv_gic_config_t gcfg = hv_gic_config_create();
    hv_gic_config_set_distributor_base(gcfg, GICD_BASE);
    hv_gic_config_set_redistributor_base(gcfg, GICR_BASE);
    if (hv_gic_create(gcfg) != HV_SUCCESS) { fprintf(stderr, "[vmm] hv_gic_create failed\n"); hv_vm_destroy(); return 1; }
    p5_hv_gic_config_release(gcfg);

    if (p5_vblk_init(disk_p) != 0) { fprintf(stderr, "[vmm] p5_vblk_init failed\n"); hv_vm_destroy(); return 1; }
    if (p5_vfs_init(share_p) != 0) { fprintf(stderr, "[vmm] p5_vfs_init failed\n"); hv_vm_destroy(); return 1; }
    if (p5_vsock_init() != 0) { fprintf(stderr, "[vmm] p5_vsock_init failed\n"); hv_vm_destroy(); return 1; }
    if (p5_net_init() != 0) { fprintf(stderr, "[vmm] p5_net_init failed\n"); hv_vm_destroy(); return 1; }
    if (p5_proxy_start(sock_p, share_p) != 0) { fprintf(stderr, "[vmm] p5_proxy_start failed\n"); hv_vm_destroy(); return 1; }

    pthread_t sw_thr;
    pthread_create(&sw_thr, NULL, shutdown_watch_thread, NULL);

    g_vcpu_started[0] = 1;
    g_vcpu_entry[0] = RAM_BASE + KERN_OFF;
    g_vcpu_ctx[0] = RAM_BASE + DTB_OFF;
    vcpu_thread((void *)(uintptr_t)0);

    for (uint32_t i = 1; i < g_ncpus; i++) {
        if (g_vcpu_started[i]) pthread_join(g_vcpu_thr[i], NULL);
    }
    g_stop = 1;
    pthread_join(sw_thr, NULL);

    /* Shutdown vsock FIRST so any thread blocked reading a vsock socketpair wakes immediately */
    p5_vsock_shutdown();
    p5_proxy_stop();
    p5_net_shutdown();
    p5_vfs_close();
    p5_vblk_close();
    hv_vm_destroy();
    munmap(g_p5_ram, g_p5_ram_size);
    fprintf(stderr, "[vmm] clean exit\n");
    return 0;
#endif
}
