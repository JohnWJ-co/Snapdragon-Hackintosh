/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1ECdspCore.c: Pure-C FastRPC SMQ v2 multi-buffer / zero-copy packer and
 * CDSP 32-bit IOVA + ARMv8 Stage-1 4 KiB / 2 MiB Block page-table engine.
 */
#include "X1ECdspCore.h"

#include <string.h>

static inline uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}
static inline void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}
static inline void wr64(uint8_t *p, uint64_t v) {
    wr32(p, (uint32_t)(v & 0xFFFFFFFFu));
    wr32(p + 4, (uint32_t)(v >> 32));
}
static inline uint32_t align_up32(uint32_t v, uint32_t a) {
    return (v + (a - 1u)) & ~(a - 1u);
}

int x1e_cdsp_pack_invoke(uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                         int32_t client_id, int32_t tid, uint64_t ctx,
                         uint32_t handle, uint32_t sc,
                         const X1ECdspPackArg *args,
                         X1ECdspPackLayout *out_layout,
                         X1ECdspMsg *out_msg) {
    if (!ctrl_va || !out_layout || !out_msg) return -22;
    const uint32_t in_bufs     = x1e_cdsp_sc_inbufs(sc);
    const uint32_t out_bufs    = x1e_cdsp_sc_outbufs(sc);
    const uint32_t in_handles  = x1e_cdsp_sc_inhandles(sc);
    const uint32_t out_handles = x1e_cdsp_sc_outhandles(sc);
    const uint32_t nbufs       = in_bufs + out_bufs;
    const uint32_t n           = nbufs + in_handles + out_handles;
    if (n > X1E_CDSP_MAX_ARGS || (n > 0u && !args)) return -22;

    memset(out_layout, 0, sizeof(*out_layout));
    out_layout->in_bufs     = in_bufs;
    out_layout->out_bufs    = out_bufs;
    out_layout->in_handles  = in_handles;
    out_layout->out_handles = out_handles;
    out_layout->total_count = n;

    const uint32_t rpra_off  = 0u;
    const uint32_t list_off  = rpra_off + n * 16u;
    const uint32_t pages_off = list_off + n * 8u;
    const uint32_t metalen   = pages_off + n * 16u
                             + X1E_CDSP_MAX_FDLIST * 8u
                             + X1E_CDSP_MAX_CRCLIST * 4u
                             + 4u;

    /* Validate before touching the shared DMA packet. Handles carry their
     * own u32 offset, so keep their page descriptor relative to the fd. */
    for (uint32_t i = 0; i < n; ++i) {
        const X1ECdspPackArg *a = &args[i];
        if (i >= nbufs && (a->offset > UINT32_MAX || a->len > UINT32_MAX)) return -22;
        if (!a->is_mapped) continue;
        const uint64_t size = a->mapped_page_size;
        if (size > UINT64_MAX - a->mapped_iova || a->offset > size ||
            a->len > size - a->offset) return -22;
        /* The exclusive end must also be representable after page rounding. */
        if (a->len && a->mapped_iova + a->offset + a->len > UINT64_MAX - 4095ULL)
            return -22;
    }

    uint32_t cur = align_up32(metalen, X1E_CDSP_ALIGN);
    for (uint32_t i = 0; i < nbufs; ++i) {
        out_layout->arg_len[i]   = args[i].len;
        out_layout->is_mapped[i] = args[i].is_mapped;
        if (!args[i].is_mapped && args[i].len > 0u) {
            if (args[i].len > ctrl_cap || cur > UINT32_MAX - (X1E_CDSP_ALIGN - 1u)) return -12;
            cur = align_up32(cur, X1E_CDSP_ALIGN);
            if (cur > ctrl_cap - (uint32_t)args[i].len) return -12;
            out_layout->arg_off[i] = cur;
            cur += (uint32_t)args[i].len;
        }
    }
    if (cur > UINT32_MAX - 4095u) return -12;
    const uint32_t aligned_sz = align_up32(cur, 4096u);
    if (aligned_sz > ctrl_cap) return -12;
    if (ctrl_iova > UINT64_MAX - aligned_sz) return -22;

    memset(ctrl_va, 0, aligned_sz);
    out_layout->pkt_size     = cur;
    out_layout->aligned_size = aligned_sz;

    for (uint32_t i = 0; i < nbufs; ++i) {
        const uint64_t len = args[i].len;
        uint8_t *rpra_p = ctrl_va + rpra_off + i * 16u;
        uint8_t *list_p = ctrl_va + list_off + i * 8u;
        uint8_t *page_p = ctrl_va + pages_off + i * 16u;

        wr64(rpra_p + 8u, len);
        wr32(list_p + 0u, len ? 1u : 0u);
        wr32(list_p + 4u, i);

        if (!len) continue;
        const uint32_t off = out_layout->arg_off[i];
        const uint64_t arg_iova = args[i].is_mapped
                                ? args[i].mapped_iova + args[i].offset : ctrl_iova + off;
        const uint64_t pg_start = arg_iova & ~4095ULL;
        const uint64_t pg_last = (arg_iova + len - 1ULL) & ~4095ULL;
        wr64(rpra_p, arg_iova);
        wr64(page_p, pg_start);
        wr64(page_p + 8u, pg_last - pg_start + 4096ULL);
        if (!args[i].is_mapped && i < in_bufs && args[i].ptr)
            memcpy(ctrl_va + off, args[i].ptr, (size_t)len);
    }

    for (uint32_t i = nbufs; i < n; ++i) {
        const uint64_t len = args[i].len;
        uint8_t *rpra_p = ctrl_va + rpra_off + i * 16u;
        uint8_t *list_p = ctrl_va + list_off + i * 8u;
        uint8_t *page_p = ctrl_va + pages_off + i * 16u;

        wr32(list_p + 0u, len ? 1u : 0u);
        wr32(list_p + 4u, i);
        if (args[i].is_mapped && len > 0u) {
            wr64(page_p + 0u, args[i].mapped_iova & ~4095ULL);
            wr64(page_p + 8u, args[i].mapped_page_size);
        }
        /* struct fastrpc_remote_dmahandle { s32 fd; u32 offset; u32 len; } */
        wr32(rpra_p + 0u, (uint32_t)args[i].dmabuf_fd);
        wr32(rpra_p + 4u, (uint32_t)args[i].offset);
        wr32(rpra_p + 8u, (uint32_t)len);
    }

    out_msg->client_id = client_id;
    out_msg->tid       = tid;
    out_msg->ctx       = ctx;
    out_msg->handle    = handle;
    out_msg->sc        = sc;
    out_msg->addr      = ctrl_iova;
    out_msg->size      = aligned_sz;
    return 0;
}

void x1e_cdsp_unpack_outputs(const uint8_t *ctrl_va, const X1ECdspPackLayout *layout,
                             const X1ECdspPackArg *args) {
    if (!ctrl_va || !layout || !args) return;
    const uint32_t end = layout->in_bufs + layout->out_bufs;
    for (uint32_t i = layout->in_bufs; i < end; ++i) {
        if (!layout->is_mapped[i] && layout->arg_len[i] > 0u && args[i].ptr) {
            memcpy(args[i].ptr, ctrl_va + layout->arg_off[i], (size_t)layout->arg_len[i]);
        }
    }
}

int x1e_cdsp_parse_rsp(const uint8_t *buf, uint32_t len, X1ECdspRsp *out) {
    if (!buf || !out || len < 12u) return -71;
    out->ctx    = rd64(buf + 0u);
    out->retval = (int32_t)rd32(buf + 8u);
    out->pad    = (len >= 16u) ? rd32(buf + 12u) : 0u;
    return 0;
}

/* ==================== 32-bit IOVA Range Allocator ==================== */

void x1e_cdsp_iova_init(X1ECdspIovaAlloc *a, uint32_t base, uint32_t size) {
    if (!a) return;
    memset(a, 0, sizeof(*a));
    a->base  = base;
    a->limit = base + size;
}

uint32_t x1e_cdsp_iova_alloc(X1ECdspIovaAlloc *a, uint32_t size, uint32_t align) {
    if (!a || size == 0u) return 0u;
    if (align < 4096u) align = 4096u;
    uint32_t sz = align_up32(size, 4096u);
    if (sz == 0u) return 0u;

    /* Simple sorted-by-address first-fit over slots */
    int free_idx = -1;
    for (uint32_t i = 0; i < X1E_CDSP_IOVA_MAX_SLOTS; ++i) {
        if (!a->slots[i].used) { free_idx = (int)i; break; }
    }
    if (free_idx < 0) return 0u;

    uint32_t cand = align_up32(a->base, align);
    for (;;) {
        if (cand < a->base || cand > a->limit || sz > (a->limit - cand)) return 0u;
        uint32_t cand_end = cand + sz;
        int overlap = 0;
        uint32_t next_cand = cand_end;
        for (uint32_t i = 0; i < X1E_CDSP_IOVA_MAX_SLOTS; ++i) {
            if (!a->slots[i].used) continue;
            uint32_t s0 = a->slots[i].start;
            uint32_t s1 = s0 + a->slots[i].size;
            if (cand < s1 && cand_end > s0) {
                overlap = 1;
                if (s1 > next_cand || next_cand == cand_end) next_cand = s1;
            }
        }
        if (!overlap) break;
        uint32_t aligned_next = align_up32(next_cand, align);
        if (aligned_next <= cand) return 0u;
        cand = aligned_next;
    }

    a->slots[free_idx].start = cand;
    a->slots[free_idx].size  = sz;
    a->slots[free_idx].used  = 1u;
    return cand;
}

void x1e_cdsp_iova_free(X1ECdspIovaAlloc *a, uint32_t addr) {
    if (!a || addr == 0u) return;
    for (uint32_t i = 0; i < X1E_CDSP_IOVA_MAX_SLOTS; ++i) {
        if (a->slots[i].used && a->slots[i].start == addr) {
            a->slots[i].used  = 0u;
            a->slots[i].start = 0u;
            a->slots[i].size  = 0u;
            return;
        }
    }
}

/* ==================== ARMv8 Stage-1 4K/2M Page Table ==================== */

static int ensure_l2_table(X1ECdspPt *pt, uint32_t l1_idx) {
    if (l1_idx >= 4u) return -22;
    if (pt->l2_va[l1_idx]) return 0;
    uint64_t *va = NULL;
    uint64_t pa = 0ULL;
    if (pt->ops.alloc_pt_page(pt->ops.ctx, &va, &pa) != 0 || !va || !pa) return -12;
    memset(va, 0, 4096u);
    pt->ops.clean_cache(pt->ops.ctx, va, 4096u);
    pt->l2_va[l1_idx] = va;
    pt->l2_pa[l1_idx] = pa;
    pt->l1_va[l1_idx] = (pa & ~0xFFFULL) | X1E_CDSP_PT_PTE_VALID;
    pt->ops.clean_cache(pt->ops.ctx, &pt->l1_va[l1_idx], sizeof(uint64_t));
    return 0;
}

static int ensure_l3_table(X1ECdspPt *pt, uint32_t l1_idx, uint32_t l2_idx) {
    if (l1_idx >= 4u || l2_idx >= 512u) return -22;
    if (!pt->l3_va[l1_idx] || !pt->l3_pa[l1_idx]) return -12;
    if (pt->l3_va[l1_idx][l2_idx]) return 0;
    if ((pt->l2_va[l1_idx][l2_idx] & 3ULL) == X1E_CDSP_PT_BLK_VALID) return -16; /* Already 2M block */
    uint64_t *va = NULL;
    uint64_t pa = 0ULL;
    if (pt->ops.alloc_pt_page(pt->ops.ctx, &va, &pa) != 0 || !va || !pa) return -12;
    memset(va, 0, 4096u);
    pt->ops.clean_cache(pt->ops.ctx, va, 4096u);
    pt->l3_va[l1_idx][l2_idx] = va;
    pt->l3_pa[l1_idx][l2_idx] = pa;
    pt->l2_va[l1_idx][l2_idx] = (pa & ~0xFFFULL) | X1E_CDSP_PT_PTE_VALID;
    pt->ops.clean_cache(pt->ops.ctx, &pt->l2_va[l1_idx][l2_idx], sizeof(uint64_t));
    return 0;
}

int x1e_cdsp_pt_map_contig_run(X1ECdspPt *pt, uint32_t iova, uint64_t pa, uint64_t run_bytes) {
    if (!pt || !pt->l1_va || (iova & 0xFFFu) || (pa & 0xFFFULL) || (run_bytes & 0xFFFULL)) return -22;
    uint64_t cur_va = iova;
    uint64_t cur_pa = pa;
    uint64_t rem    = run_bytes;

    while (rem > 0ULL) {
        const uint32_t l1_idx = (uint32_t)(cur_va >> 30);
        const uint32_t l2_idx = (uint32_t)((cur_va >> 21) & 0x1FFULL);
        const uint32_t l3_idx = (uint32_t)((cur_va >> 12) & 0x1FFULL);
        if (l1_idx >= 4u) return -22;

        int rc = ensure_l2_table(pt, l1_idx);
        if (rc != 0) return rc;

        const uint64_t blk_sz = 0x200000ULL;
        if ((cur_va & (blk_sz - 1ULL)) == 0ULL &&
            (cur_pa & (blk_sz - 1ULL)) == 0ULL &&
            rem >= blk_sz &&
            pt->l3_va[l1_idx] &&
            pt->l3_va[l1_idx][l2_idx] == NULL) {
            pt->l2_va[l1_idx][l2_idx] = (cur_pa & ~(blk_sz - 1ULL)) | X1E_CDSP_PT_BLOCK_WB_IS;
            pt->ops.clean_cache(pt->ops.ctx, &pt->l2_va[l1_idx][l2_idx], sizeof(uint64_t));
            cur_va += blk_sz;
            cur_pa += blk_sz;
            rem    -= blk_sz;
            continue;
        }

        rc = ensure_l3_table(pt, l1_idx, l2_idx);
        if (rc != 0) return rc;
        uint64_t *l3 = pt->l3_va[l1_idx][l2_idx];
        uint32_t batch = 0u;
        while (rem > 0ULL && (l3_idx + batch) < 512u) {
            const uint32_t idx = l3_idx + batch;
            l3[idx] = (cur_pa & ~0xFFFULL) | X1E_CDSP_PT_PAGE_WB_IS;
            cur_va += 4096ULL;
            cur_pa += 4096ULL;
            rem    -= 4096ULL;
            batch++;
            if ((cur_va & (blk_sz - 1ULL)) == 0ULL &&
                (cur_pa & (blk_sz - 1ULL)) == 0ULL &&
                rem >= blk_sz) {
                break;
            }
        }
        pt->ops.clean_cache(pt->ops.ctx, &l3[l3_idx], batch * sizeof(uint64_t));
    }
    return 0;
}

int x1e_cdsp_pt_unmap_range(X1ECdspPt *pt, uint32_t iova, uint64_t bytes) {
    if (!pt || !pt->l1_va || (iova & 0xFFFu) || (bytes & 0xFFFULL)) return -22;
    uint64_t cur_va = iova;
    uint64_t rem    = bytes;
    const uint64_t blk_sz = 0x200000ULL;

    while (rem > 0ULL) {
        const uint32_t l1_idx = (uint32_t)(cur_va >> 30);
        const uint32_t l2_idx = (uint32_t)((cur_va >> 21) & 0x1FFULL);
        const uint32_t l3_idx = (uint32_t)((cur_va >> 12) & 0x1FFULL);
        if (l1_idx >= 4u) return -22;
        if (!pt->l2_va[l1_idx]) {
            const uint64_t step = (rem < 0x40000000ULL) ? rem : 0x40000000ULL;
            cur_va += step;
            rem    -= step;
            continue;
        }
        const uint64_t l2e = pt->l2_va[l1_idx][l2_idx];
        if ((l2e & 3ULL) == X1E_CDSP_PT_BLK_VALID) {
            if ((cur_va & (blk_sz - 1ULL)) != 0ULL || rem < blk_sz) {
                return -22; /* Partial unmap across 2 MiB block boundary disallowed */
            }
            pt->l2_va[l1_idx][l2_idx] = 0ULL;
            pt->ops.clean_cache(pt->ops.ctx, &pt->l2_va[l1_idx][l2_idx], sizeof(uint64_t));
            cur_va += blk_sz;
            rem    -= blk_sz;
            continue;
        }
        if ((l2e & 3ULL) != X1E_CDSP_PT_PTE_VALID || !pt->l3_va[l1_idx] || !pt->l3_va[l1_idx][l2_idx]) {
            const uint64_t to_blk = blk_sz - (cur_va & (blk_sz - 1ULL));
            const uint64_t step = (rem < to_blk) ? rem : to_blk;
            cur_va += step;
            rem    -= step;
            continue;
        }
        uint64_t *l3 = pt->l3_va[l1_idx][l2_idx];
        uint32_t batch = 0u;
        while (rem > 0ULL && (l3_idx + batch) < 512u) {
            l3[l3_idx + batch] = 0ULL;
            cur_va += 4096ULL;
            rem    -= 4096ULL;
            batch++;
        }
        pt->ops.clean_cache(pt->ops.ctx, &l3[l3_idx], batch * sizeof(uint64_t));
    }
    return 0;
}
