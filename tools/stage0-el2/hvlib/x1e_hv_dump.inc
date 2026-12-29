/* Debugging only (X1E_HV_DEBUG): a guest whose timer has been overdue for a second with interrupts masked
 * has most likely stopped itself. Note each vCPU's registers and stack once, and the writable
 * sections of the guest kernel image, so that the reason can be worked out afterwards. */
static const uint8_t *hv_dump_ipa(uint64_t ipa) {
    for (uint32_t i = 0; i < HV_MAX_REGIONS; i++)
        if (g_regions[i].active && ipa >= g_regions[i].ipa && ipa - g_regions[i].ipa < g_regions[i].size &&
            g_regions[i].size - (ipa - g_regions[i].ipa) >= 4096)
            return (const uint8_t *)(uintptr_t)(g_regions[i].va + (ipa - g_regions[i].ipa));
    return NULL;
}
/* What the walk of an address finds, for the case that nothing can be read. */
static void hv_dump_walk(const struct x1e_uapi_vcpu *vc, uint64_t va) {
    unsigned bits = 64U - ((unsigned)(vc->tcr >> 16) & 63U);
    uint64_t table = vc->ttbr1 & 0x0000ffffffffffc0ULL, off = va & ((1ULL << bits) - 1ULL), d;
    for (int level = 3 - (int)((bits - 13U) / 9U); level >= 0 && level <= 3; level++) {
        const uint8_t *t = hv_dump_ipa(table & ~4095ULL);
        if (!t) { hv_dbg("dump walk 0x%llx level %d table 0x%llx is not memory", (unsigned long long)va, level, (unsigned long long)table); return; }
        memcpy(&d, t + (table & 4095ULL) + ((off >> (12U + 9U * (unsigned)(3 - level))) & 511ULL) * 8, 8);
        hv_dbg("dump walk 0x%llx level %d table 0x%llx entry 0x%llx", (unsigned long long)va, level, (unsigned long long)table, (unsigned long long)d);
        if ((d & 3ULL) != 3ULL) return;
        table = d & 0x0000fffffffff000ULL;
    }
}
/* The page of a kernel address, by the guest's own TTBR1 tables (4 KiB granule, 48-bit addresses). */
static const uint8_t *hv_dump_page(const struct x1e_uapi_vcpu *vc, uint64_t va) {
    unsigned t1sz = (unsigned)(vc->tcr >> 16) & 63U;
    if (((vc->tcr >> 30) & 3U) != 2U || t1sz < 16U || t1sz > 39U || (va >> 48) != 0xffffU) return NULL;
    unsigned bits = 64U - t1sz;
    int level = 3 - (int)((bits - 13U) / 9U);
    /* With T1SZ above 16 the first table is smaller than a page and only aligned to its own size. */
    uint64_t table = vc->ttbr1 & 0x0000ffffffffffc0ULL, off = va & ((1ULL << bits) - 1ULL);
    for (; level <= 3; level++) {
        unsigned shift = 12U + 9U * (unsigned)(3 - level);
        uint64_t index = (off >> shift) & 511ULL, d;
        const uint8_t *t = hv_dump_ipa(table & ~4095ULL);
        if (!t) return NULL;
        memcpy(&d, t + (table & 4095ULL) + index * 8, 8);
        if (!(d & 1ULL)) return NULL;
        uint64_t out = d & 0x0000fffffffff000ULL;
        if (level == 3) return (d & 2ULL) ? hv_dump_ipa(out) : NULL;
        if (!(d & 2ULL)) return level == 0 ? NULL : hv_dump_ipa((out & ~((1ULL << shift) - 1ULL)) | (off & ((1ULL << shift) - 1ULL) & ~4095ULL));
        table = out;
    }
    return NULL;
}
static bool hv_dump_read(const struct x1e_uapi_vcpu *vc, uint64_t va, void *to, size_t n) {
    for (size_t i = 0; i < n;) {
        const uint8_t *p = hv_dump_page(vc, (va + i) & ~4095ULL);
        size_t at = (size_t)((va + i) & 4095ULL), k = 4096 - at < n - i ? 4096 - at : n - i;
        if (!p) return false;
        memcpy((uint8_t *)to + i, p + at, k);
        i += k;
    }
    return true;
}
static void hv_dump_stack(struct x1e_hv_vcpu *v, const struct x1e_uapi_vcpu *vc, const char *what, uint64_t sp) {
    uint64_t w[4];
    sp &= ~31ULL;
    hv_dbg("vcpu%u dump %s 0x%llx", v->id, what, (unsigned long long)sp);
    for (uint64_t a = sp; a < sp + 0x4000ULL; a += 32) {
        if (!hv_dump_read(vc, a, w, 32)) { hv_dump_walk(vc, a); break; }
        if (w[0] | w[1] | w[2] | w[3])
            hv_dbg("vcpu%u +%04llx %016llx %016llx %016llx %016llx", v->id, (unsigned long long)(a - sp),
                   (unsigned long long)w[0], (unsigned long long)w[1], (unsigned long long)w[2], (unsigned long long)w[3]);
    }
}
static void hv_dump_image(const struct x1e_uapi_vcpu *vc) {
    uint8_t h[4096];
    uint64_t base = vc->vbar & ~0xfffULL;
    for (unsigned i = 0;; i++, base -= 4096) {
        if (i >= 8192) { hv_dbg("dump: no image below vbar 0x%llx", (unsigned long long)vc->vbar); hv_dump_walk(vc, vc->vbar); return; }
        const uint8_t *p = hv_dump_page(vc, base);
        uint32_t pe;
        if (!p || p[0] != 'M' || p[1] != 'Z') continue;
        memcpy(h, p, sizeof(h));
        memcpy(&pe, h + 0x3c, 4);
        if (pe < 0xf00 && !memcmp(h + pe, "PE\0\0", 4)) break;
    }
    uint32_t pe, size, dbg, dbgn; uint16_t n, opt;
    memcpy(&pe, h + 0x3c, 4); memcpy(&n, h + pe + 6, 2); memcpy(&opt, h + pe + 20, 2);
    memcpy(&size, h + pe + 24 + 56, 4); memcpy(&dbg, h + pe + 24 + 112 + 48, 4); memcpy(&dbgn, h + pe + 24 + 112 + 52, 4);
    hv_dbg("dump image 0x%llx size 0x%x sections %u", (unsigned long long)base, size, n);
    for (uint32_t i = 0; i < dbgn / 28 && i < 8; i++) {
        uint32_t e[7]; uint8_t cv[64];
        if (!hv_dump_read(vc, base + dbg + i * 28, e, 28) || e[3] != 2 || !hv_dump_read(vc, base + e[5], cv, 64)) continue;
        cv[63] = 0;
        if (!memcmp(cv, "RSDS", 4)) {
            uint32_t a, age; uint16_t b, c;
            memcpy(&a, cv + 4, 4); memcpy(&b, cv + 8, 2); memcpy(&c, cv + 10, 2); memcpy(&age, cv + 20, 4);
            hv_dbg("dump pdb %s %08X%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X%X", cv + 24, a, b, c, cv[12], cv[13], cv[14], cv[15], cv[16], cv[17], cv[18], cv[19], age);
        }
    }
    FILE *f = fopen("/tmp/x1e_hv_image.bin", "wb");
    if (!f) return;
    for (uint32_t i = 0; i < n && pe + 24 + opt + (i + 1) * 40 <= 4096; i++) {
        const uint8_t *s = h + pe + 24 + opt + i * 40;
        uint32_t vs, rva, fl;
        memcpy(&vs, s + 8, 4); memcpy(&rva, s + 12, 4); memcpy(&fl, s + 36, 4);
        if (!(fl & 0x80000000U) || (fl & 0x20000000U) || vs > 0x1000000U) continue;
        for (uint32_t o = 0; o < vs; o += 4096) {
            const uint8_t *p = hv_dump_page(vc, base + ((rva + o) & ~4095U));
            uint32_t at = (rva + o) & ~4095U;
            if (p) { fwrite(&at, 4, 1, f); fwrite(p, 4096, 1, f); }
        }
    }
    fclose(f);
    hv_dbg("dump image done");
}
static void hv_dump_frozen(struct x1e_hv_vcpu *v, const struct x1e_uapi_vcpu *vc) {
    static uint32_t image;
    uint64_t now;
#ifdef __aarch64__
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(now));
#else
    now = 1ULL << 40;                                   /* the unit test */
#endif
    if (v->dbg_dumped || (vc->cntv_ctl & 7ULL) != 5ULL || !(vc->pstate & 0x80ULL) ||
        (int64_t)(now - vc->cntv_cval) < 19200000LL || (vc->pc >> 48) != 0xffffU) return;
    v->dbg_dumped = true;
    for (unsigned i = 0; i < 31; i += 4)
        hv_dbg("vcpu%u dump x%u %016llx %016llx %016llx %016llx", v->id, i, (unsigned long long)vc->x[i],
               (unsigned long long)(i + 1 < 31 ? vc->x[i + 1] : 0), (unsigned long long)(i + 2 < 31 ? vc->x[i + 2] : 0),
               (unsigned long long)(i + 3 < 31 ? vc->x[i + 3] : 0));
    hv_dbg("vcpu%u dump pc 0x%llx tpidr_el1 0x%llx ttbr1 0x%llx tcr 0x%llx now %llx cval %llx", v->id, (unsigned long long)vc->pc,
           (unsigned long long)vc->tpidr_el1, (unsigned long long)vc->ttbr1, (unsigned long long)vc->tcr,
           (unsigned long long)now, (unsigned long long)vc->cntv_cval);
    hv_dump_stack(v, vc, "sp_el0", vc->sp_el0);
    hv_dump_stack(v, vc, "sp_el1", vc->sp_el1);
    if (__atomic_fetch_add(&image, 1U, __ATOMIC_ACQ_REL) == 0) hv_dump_image(vc);
}
