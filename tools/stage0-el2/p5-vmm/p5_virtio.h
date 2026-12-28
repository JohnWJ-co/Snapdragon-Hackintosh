/* Shared clean-room VirtIO 1.2 MMIO v2 helpers for P5 devices (macOS userspace). */
#ifndef X1E_P5_VIRTIO_H
#define X1E_P5_VIRTIO_H

#include "p5_common.h"
#include <stdatomic.h>
#include <string.h>

#define VIRTIO_MMIO_MAGIC        0x74726976U
#define VIRTIO_MMIO_VERSION      2U
#define VIRTIO_MMIO_VENDOR_ID    0x58314550U /* "X1EP" */

#define VIRTIO_STATUS_ACK        1U
#define VIRTIO_STATUS_DRIVER     2U
#define VIRTIO_STATUS_DRIVER_OK  4U
#define VIRTIO_STATUS_FEAT_OK    8U

#define VIRTQ_DESC_F_NEXT        1U
#define VIRTQ_DESC_F_WRITE       2U
#define VIRTQ_AVAIL_F_NO_INT     1U

#define P5_MAX_QUEUES            4U

struct p5_virtq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct p5_virtq_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
};

struct p5_virtq_used_elem {
    uint32_t id;
    uint32_t len;
};

struct p5_virtq_used {
    uint16_t flags;
    uint16_t idx;
    struct p5_virtq_used_elem ring[];
};

struct p5_vqueue {
    uint32_t max_num;
    uint32_t num;
    uint32_t ready;
    uint64_t desc_addr;
    uint64_t avail_addr;
    uint64_t used_addr;
    uint16_t last_avail;
    uint16_t last_used;
};

struct p5_mmio_dev {
    uint32_t device_id;
    uint32_t spi_intid;
    uint64_t dev_features;
    uint32_t dev_feat_sel;
    uint64_t drv_features;
    uint32_t drv_feat_sel;
    uint32_t queue_sel;
    uint32_t status;
    uint32_t isr;
    uint32_t nqueues;
    struct p5_vqueue q[P5_MAX_QUEUES];
};

static inline void p5_vdev_reset(struct p5_mmio_dev *d) {
    d->drv_features = 0;
    d->drv_feat_sel = 0;
    d->dev_feat_sel = 0;
    d->queue_sel = 0;
    d->status = 0;
    d->isr = 0;
    for (uint32_t i = 0; i < d->nqueues; i++) {
        d->q[i].num = 0;
        d->q[i].ready = 0;
        d->q[i].desc_addr = 0;
        d->q[i].avail_addr = 0;
        d->q[i].used_addr = 0;
        d->q[i].last_avail = 0;
        d->q[i].last_used = 0;
    }
    p5_set_irq(d->spi_intid, false);
}

static inline void p5_vdev_raise_irq(struct p5_mmio_dev *d) {
    __atomic_fetch_or(&d->isr, 1U, __ATOMIC_RELEASE);
    p5_set_irq(d->spi_intid, true);
}

static inline uint64_t p5_vdev_common_read(struct p5_mmio_dev *d, uint64_t off, int *handled) {
    *handled = 1;
    switch (off) {
    case 0x000: return VIRTIO_MMIO_MAGIC;
    case 0x004: return VIRTIO_MMIO_VERSION;
    case 0x008: return d->device_id;
    case 0x00C: return VIRTIO_MMIO_VENDOR_ID;
    case 0x010:
        return d->dev_feat_sel ? (uint32_t)(d->dev_features >> 32)
                               : (uint32_t)(d->dev_features & 0xFFFFFFFFU);
    case 0x034:
        return (d->queue_sel < d->nqueues) ? d->q[d->queue_sel].max_num : 0;
    case 0x044:
        return (d->queue_sel < d->nqueues) ? d->q[d->queue_sel].ready : 0;
    case 0x060:
        return __atomic_load_n(&d->isr, __ATOMIC_ACQUIRE);
    case 0x070:
        return d->status;
    case 0x0FC:
        return 1; /* config generation */
    default:
        *handled = 0;
        return 0;
    }
}

static inline int p5_vdev_common_write(struct p5_mmio_dev *d, uint64_t off, uint64_t val, uint32_t *notify_q) {
    if (notify_q) *notify_q = UINT32_MAX;
    switch (off) {
    case 0x014: d->dev_feat_sel = (uint32_t)val; return 1;
    case 0x020:
        if (d->drv_feat_sel == 0)
            d->drv_features = (d->drv_features & 0xFFFFFFFF00000000ULL) | (uint32_t)val;
        else
            d->drv_features = (d->drv_features & 0x00000000FFFFFFFFULL) | ((uint64_t)(uint32_t)val << 32);
        return 1;
    case 0x024: d->drv_feat_sel = (uint32_t)val; return 1;
    case 0x030: d->queue_sel = (uint32_t)val; return 1;
    case 0x038:
        if (d->queue_sel < d->nqueues) d->q[d->queue_sel].num = (uint32_t)val;
        return 1;
    case 0x044:
        if (d->queue_sel < d->nqueues) d->q[d->queue_sel].ready = (uint32_t)(val & 1U);
        return 1;
    case 0x050:
        if (notify_q) *notify_q = (uint32_t)val;
        return 1;
    case 0x064: {
        uint32_t left = __atomic_and_fetch(&d->isr, ~(uint32_t)val, __ATOMIC_RELEASE);
        if (left == 0) p5_set_irq(d->spi_intid, false);
        return 1;
    }
    case 0x070:
        if (val == 0) p5_vdev_reset(d);
        else d->status = (uint32_t)val;
        return 1;
    case 0x080:
        if (d->queue_sel < d->nqueues)
            d->q[d->queue_sel].desc_addr = (d->q[d->queue_sel].desc_addr & 0xFFFFFFFF00000000ULL) | (uint32_t)val;
        return 1;
    case 0x084:
        if (d->queue_sel < d->nqueues)
            d->q[d->queue_sel].desc_addr = (d->q[d->queue_sel].desc_addr & 0x00000000FFFFFFFFULL) | ((uint64_t)(uint32_t)val << 32);
        return 1;
    case 0x090:
        if (d->queue_sel < d->nqueues)
            d->q[d->queue_sel].avail_addr = (d->q[d->queue_sel].avail_addr & 0xFFFFFFFF00000000ULL) | (uint32_t)val;
        return 1;
    case 0x094:
        if (d->queue_sel < d->nqueues)
            d->q[d->queue_sel].avail_addr = (d->q[d->queue_sel].avail_addr & 0x00000000FFFFFFFFULL) | ((uint64_t)(uint32_t)val << 32);
        return 1;
    case 0x0A0:
        if (d->queue_sel < d->nqueues)
            d->q[d->queue_sel].used_addr = (d->q[d->queue_sel].used_addr & 0xFFFFFFFF00000000ULL) | (uint32_t)val;
        return 1;
    case 0x0A4:
        if (d->queue_sel < d->nqueues)
            d->q[d->queue_sel].used_addr = (d->q[d->queue_sel].used_addr & 0x00000000FFFFFFFFULL) | ((uint64_t)(uint32_t)val << 32);
        return 1;
    default:
        return 0;
    }
}

static inline int p5_vq_pop(struct p5_vqueue *vq, uint16_t *out_head) {
    if (!vq->ready || vq->num == 0 || !vq->avail_addr) return 0;
    struct p5_virtq_avail *av = (struct p5_virtq_avail *)p5_gpa_to_ptr(vq->avail_addr, 4 + vq->num * 2);
    if (!av) return 0;
    uint16_t idx = __atomic_load_n(&av->idx, __ATOMIC_ACQUIRE);
    if (vq->last_avail == idx) return 0;
    *out_head = av->ring[vq->last_avail % vq->num];
    vq->last_avail++;
    return 1;
}

static inline void p5_vq_push(struct p5_mmio_dev *d, struct p5_vqueue *vq, uint16_t head, uint32_t len) {
    if (!vq->ready || vq->num == 0 || !vq->used_addr) return;
    struct p5_virtq_used *us = (struct p5_virtq_used *)p5_gpa_to_ptr(vq->used_addr, 4 + vq->num * 8);
    if (!us) return;
    uint16_t uidx = vq->last_used;
    us->ring[uidx % vq->num].id = head;
    us->ring[uidx % vq->num].len = len;
    vq->last_used = (uint16_t)(uidx + 1);
    __atomic_store_n(&us->idx, vq->last_used, __ATOMIC_RELEASE);
    p5_vdev_raise_irq(d);
}

static inline struct p5_virtq_desc *p5_vq_descs(struct p5_vqueue *vq) {
    if (!vq->desc_addr || vq->num == 0) return NULL;
    return (struct p5_virtq_desc *)p5_gpa_to_ptr(vq->desc_addr, (uint64_t)vq->num * sizeof(struct p5_virtq_desc));
}

struct p5_iov_seg {
    uint8_t *ptr;
    uint32_t len;
    uint16_t flags;
};

static inline int p5_vq_gather(struct p5_vqueue *vq, uint16_t head,
                               struct p5_iov_seg *in_segs, int max_in, int *n_in,
                               struct p5_iov_seg *out_segs, int max_out, int *n_out) {
    struct p5_virtq_desc *descs = p5_vq_descs(vq);
    if (!descs) return -1;
    *n_in = 0; *n_out = 0;
    uint16_t idx = head;
    for (int step = 0; step < 128; step++) {
        if (idx >= vq->num) return -1;
        uint64_t addr = descs[idx].addr;
        uint32_t len = descs[idx].len;
        uint16_t flags = descs[idx].flags;
        uint8_t *p = (uint8_t *)p5_gpa_to_ptr(addr, len);
        if (!p && len > 0) return -1;
        if (flags & VIRTQ_DESC_F_WRITE) {
            if (*n_in >= max_in) return -1;
            in_segs[(*n_in)++] = (struct p5_iov_seg){ p, len, flags };
        } else {
            if (*n_out >= max_out) return -1;
            out_segs[(*n_out)++] = (struct p5_iov_seg){ p, len, flags };
        }
        if (!(flags & VIRTQ_DESC_F_NEXT)) break;
        idx = descs[idx].next;
    }
    return 0;
}

static inline size_t p5_iov_read(struct p5_iov_seg *segs, int n, size_t off, void *dst, size_t len) {
    uint8_t *out = (uint8_t *)dst;
    size_t pos = 0, copied = 0;
    for (int i = 0; i < n && copied < len; i++) {
        if (off >= pos + segs[i].len) { pos += segs[i].len; continue; }
        size_t s_off = (off > pos) ? (off - pos) : 0;
        size_t avail = segs[i].len - s_off;
        size_t take = (len - copied < avail) ? (len - copied) : avail;
        if (take > 0 && segs[i].ptr) memcpy(out + copied, segs[i].ptr + s_off, take);
        copied += take;
        pos += segs[i].len;
    }
    return copied;
}

static inline size_t p5_iov_write(struct p5_iov_seg *segs, int n, size_t off, const void *src, size_t len) {
    const uint8_t *in = (const uint8_t *)src;
    size_t pos = 0, copied = 0;
    for (int i = 0; i < n && copied < len; i++) {
        if (off >= pos + segs[i].len) { pos += segs[i].len; continue; }
        size_t s_off = (off > pos) ? (off - pos) : 0;
        size_t avail = segs[i].len - s_off;
        size_t take = (len - copied < avail) ? (len - copied) : avail;
        if (take > 0 && segs[i].ptr) memcpy(segs[i].ptr + s_off, in + copied, take);
        copied += take;
        pos += segs[i].len;
    }
    return copied;
}

static inline size_t p5_iov_total(struct p5_iov_seg *segs, int n) {
    size_t tot = 0;
    for (int i = 0; i < n; i++) tot += segs[i].len;
    return tot;
}

#endif
