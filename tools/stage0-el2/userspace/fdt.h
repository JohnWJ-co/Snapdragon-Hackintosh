/* Clean-room minimal FDT (Flattened Device Tree v17) builder for ARM64 Linux guests. Freestanding, no libc. */
#pragma once
#ifndef X1E_FREESTANDING
#include <stdint.h>
#include <stddef.h>
#endif

#define FDT_BEGIN_NODE  1U
#define FDT_END_NODE    2U
#define FDT_PROP        3U
#define FDT_END         9U

struct fdt_buf {
    uint8_t *base;
    size_t cap, off, str_off;
    uint8_t strs[512];
};

static inline void fdt_w32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static inline void fdt_put32(struct fdt_buf *f, uint32_t v) {
    if (f->off + 4 <= f->cap) { fdt_w32(f->base + f->off, v); f->off += 4; }
}
static inline void fdt_align4(struct fdt_buf *f) {
    while ((f->off & 3) && f->off < f->cap) f->base[f->off++] = 0;
}
static inline uint32_t fdt_str(struct fdt_buf *f, const char *s) {
    size_t n = 0; while (s[n]) n++;
    for (size_t i = 0; i < f->str_off; ) {
        size_t j = 0;
        while (i + j < f->str_off && f->strs[i + j] == (uint8_t)s[j] && s[j]) j++;
        if (s[j] == 0 && f->strs[i + j] == 0) return (uint32_t)i;
        while (i < f->str_off && f->strs[i]) i++;
        i++;
    }
    uint32_t off = (uint32_t)f->str_off;
    if (f->str_off + n + 1 <= sizeof(f->strs)) {
        for (size_t i = 0; i <= n; i++) f->strs[f->str_off++] = (uint8_t)s[i];
    }
    return off;
}
static inline void fdt_begin(struct fdt_buf *f, const char *name) {
    fdt_put32(f, FDT_BEGIN_NODE);
    size_t i = 0;
    do { if (f->off < f->cap) f->base[f->off++] = (uint8_t)name[i]; } while (name[i++]);
    fdt_align4(f);
}
static inline void fdt_end(struct fdt_buf *f) { fdt_put32(f, FDT_END_NODE); }
static inline void fdt_prop(struct fdt_buf *f, const char *name, const void *val, uint32_t len) {
    fdt_put32(f, FDT_PROP);
    fdt_put32(f, len);
    fdt_put32(f, fdt_str(f, name));
    const uint8_t *p = (const uint8_t *)val;
    for (uint32_t i = 0; i < len && f->off < f->cap; i++) f->base[f->off++] = p[i];
    fdt_align4(f);
}
static inline void fdt_prop_u32(struct fdt_buf *f, const char *name, uint32_t v) {
    uint8_t b[4]; fdt_w32(b, v); fdt_prop(f, name, b, 4);
}
static inline void fdt_prop_u64(struct fdt_buf *f, const char *name, uint64_t v) {
    uint8_t b[8]; fdt_w32(b, (uint32_t)(v >> 32)); fdt_w32(b + 4, (uint32_t)v); fdt_prop(f, name, b, 8);
}
static inline void fdt_prop_reg2(struct fdt_buf *f, const char *name, uint64_t a, uint64_t s) {
    uint8_t b[16];
    fdt_w32(b, (uint32_t)(a >> 32)); fdt_w32(b + 4, (uint32_t)a);
    fdt_w32(b + 8, (uint32_t)(s >> 32)); fdt_w32(b + 12, (uint32_t)s);
    fdt_prop(f, name, b, 16);
}
static inline void fdt_prop_str(struct fdt_buf *f, const char *name, const char *s) {
    uint32_t n = 0; while (s[n]) n++;
    fdt_prop(f, name, s, n + 1);
}

static inline size_t build_guest_fdt(uint8_t *dst, size_t cap,
                                     uint64_t ram_base, uint64_t ram_size,
                                     uint32_t ncpus,
                                     uint64_t initrd_start, uint64_t initrd_end,
                                     const char *bootargs,
                                     int with_virtio_mmio) {
    if (cap < 256) return 0;
    struct fdt_buf f = { .base = dst, .cap = cap, .off = 40 + 16, .str_off = 0 };
    /* Empty memory reserve map (16 zero bytes at offset 40). */
    for (int i = 0; i < 56; i++) dst[i] = 0;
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
        char cname[16] = "cpu@0";
        if (i < 10) { cname[4] = (char)('0' + i); cname[5] = 0; }
        else { cname[4] = (char)('0' + i / 10); cname[5] = (char)('0' + i % 10); cname[6] = 0; }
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

    /* GICv3: GICD at 0x08000000 (64 KB), GICR at 0x080a0000 (16 * 128 KB = 2 MB). */
    fdt_begin(&f, "intc@8000000");
    fdt_prop_str(&f, "compatible", "arm,gic-v3");
    fdt_prop_u32(&f, "#interrupt-cells", 3);
    fdt_prop(&f, "interrupt-controller", "", 0);
    fdt_prop_u32(&f, "phandle", 1);
    uint8_t greg[32];
    fdt_w32(greg + 0, 0); fdt_w32(greg + 4, 0x08000000); fdt_w32(greg + 8, 0); fdt_w32(greg + 12, 0x00010000);
    fdt_w32(greg + 16, 0); fdt_w32(greg + 20, 0x080a0000); fdt_w32(greg + 24, 0); fdt_w32(greg + 28, 0x00200000);
    fdt_prop(&f, "reg", greg, sizeof(greg));
    fdt_end(&f);

    /* Clock for PL011 UART (24 MHz fixed). */
    fdt_begin(&f, "apb-pclk");
    fdt_prop_str(&f, "compatible", "fixed-clock");
    fdt_prop_u32(&f, "#clock-cells", 0);
    fdt_prop_u32(&f, "clock-frequency", 24000000);
    fdt_prop_u32(&f, "phandle", 2);
    fdt_end(&f);

    /* PL011 UART at 0x09000000, SPI 33 (interrupt cell <0 1 4>). */
    fdt_begin(&f, "pl011@9000000");
    const char ucompat[] = "arm,pl011\0arm,primecell";
    fdt_prop(&f, "compatible", ucompat, sizeof(ucompat));
    fdt_prop_reg2(&f, "reg", 0x09000000ULL, 0x1000ULL);
    uint8_t uirq[12]; fdt_w32(uirq, 0); fdt_w32(uirq + 4, 1); fdt_w32(uirq + 8, 4);
    fdt_prop(&f, "interrupts", uirq, sizeof(uirq));
    uint8_t uclks[8]; fdt_w32(uclks, 2); fdt_w32(uclks + 4, 2);
    fdt_prop(&f, "clocks", uclks, sizeof(uclks));
    const char ucnames[] = "uartclk\0apb_pclk";
    fdt_prop(&f, "clock-names", ucnames, sizeof(ucnames));
    fdt_end(&f);

    if (with_virtio_mmio & 1) {
        /* virtio-mmio (vsock) at 0x0a000000, SPI 48 (interrupt cell <0 16 4>). */
        fdt_begin(&f, "virtio_mmio@a000000");
        fdt_prop_str(&f, "compatible", "virtio,mmio");
        fdt_prop_reg2(&f, "reg", 0x0a000000ULL, 0x1000ULL);
        uint8_t virq[12]; fdt_w32(virq, 0); fdt_w32(virq + 4, 16); fdt_w32(virq + 8, 4);
        fdt_prop(&f, "interrupts", virq, sizeof(virq));
        fdt_prop(&f, "dma-coherent", "", 0);
        fdt_end(&f);
    }
    if (with_virtio_mmio & 2) {
        /* virtio-mmio (blk) at 0x0a001000, SPI 49 (interrupt cell <0 17 4>). */
        fdt_begin(&f, "virtio_mmio@a001000");
        fdt_prop_str(&f, "compatible", "virtio,mmio");
        fdt_prop_reg2(&f, "reg", 0x0a001000ULL, 0x1000ULL);
        uint8_t birq[12]; fdt_w32(birq, 0); fdt_w32(birq + 4, 17); fdt_w32(birq + 8, 4);
        fdt_prop(&f, "interrupts", birq, sizeof(birq));
        fdt_prop(&f, "dma-coherent", "", 0);
        fdt_end(&f);
    }
    if (with_virtio_mmio & 4) {
        /* virtio-mmio (fs) at 0x0a002000, SPI 50 (interrupt cell <0 18 4>). */
        fdt_begin(&f, "virtio_mmio@a002000");
        fdt_prop_str(&f, "compatible", "virtio,mmio");
        fdt_prop_reg2(&f, "reg", 0x0a002000ULL, 0x1000ULL);
        uint8_t firq[12]; fdt_w32(firq, 0); fdt_w32(firq + 4, 18); fdt_w32(firq + 8, 4);
        fdt_prop(&f, "interrupts", firq, sizeof(firq));
        fdt_prop(&f, "dma-coherent", "", 0);
        fdt_end(&f);
    }

    fdt_end(&f);
    fdt_put32(&f, FDT_END);

    uint32_t struct_size = (uint32_t)f.off - struct_off;
    uint32_t str_off = (uint32_t)f.off;
    if (str_off + f.str_off > cap) return 0;
    for (size_t i = 0; i < f.str_off; i++) dst[str_off + i] = f.strs[i];
    uint32_t total = (uint32_t)((str_off + f.str_off + 7) & ~7U);
    for (uint32_t i = str_off + (uint32_t)f.str_off; i < total && i < cap; i++) dst[i] = 0;

    /* Header (40 bytes). */
    fdt_w32(dst + 0,  0xD00DFEEDU);       /* magic */
    fdt_w32(dst + 4,  total);             /* totalsize */
    fdt_w32(dst + 8,  struct_off);        /* off_dt_struct */
    fdt_w32(dst + 12, str_off);           /* off_dt_strings */
    fdt_w32(dst + 16, 40);                /* off_mem_rsvmap */
    fdt_w32(dst + 20, 17);                /* version */
    fdt_w32(dst + 24, 16);                /* last_comp_version */
    fdt_w32(dst + 28, 0);                 /* boot_cpuid_phys */
    fdt_w32(dst + 32, (uint32_t)f.str_off);
    fdt_w32(dst + 36, struct_size);
    return total;
}
