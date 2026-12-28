/* Clean-room freestanding virtio-mmio v2 + virtio-blk device for vmm.c (D3).
 * Default backend: 96 MiB anonymous memory preserved across guest SYSTEM_RESET.
 * Also supports optional Darwin file backend via SYS_pread/SYS_pwrite/SYS_fsync.
 * Written from scratch against the VirtIO 1.2 specification.
 */
#define X1E_NO_MEM_DEFS 1
#include "e4_common.h"
typedef unsigned short uint16_t;

#define SYS_fsync_d  95
#define SYS_pread_d  153
#define SYS_pwrite_d 154

#define VBLK_DEFAULT_BYTES  (96ULL * 1024ULL * 1024ULL)
#define VBLK_SECTOR_SIZE    512ULL
#define VBLK_BLK_SIZE       4096U

#define VIRTIO_BLK_F_BLK_SIZE 6U
#define VIRTIO_BLK_F_FLUSH    9U

#define VIRTIO_BLK_T_IN       0U
#define VIRTIO_BLK_T_OUT      1U
#define VIRTIO_BLK_T_FLUSH    4U
#define VIRTIO_BLK_T_GET_ID   8U

#define VIRTIO_BLK_S_OK       0U
#define VIRTIO_BLK_S_IOERR    1U
#define VIRTIO_BLK_S_UNSUPP   2U

#define VIRTQ_DESC_F_NEXT     1U
#define VIRTQ_DESC_F_WRITE    2U

struct virtq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct virtq_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
};

struct virtq_used_elem {
    uint32_t id;
    uint32_t len;
};

struct virtq_used {
    uint16_t flags;
    uint16_t idx;
    struct virtq_used_elem ring[];
};

struct vblk_outhdr {
    uint32_t type;
    uint32_t ioprio;
    uint64_t sector;
} __attribute__((packed));

static uint8_t *g_ram = 0;
static uint64_t g_ram_base = 0, g_ram_size = 0;
static int g_cons = 1;
static uint32_t g_lock = 0;

/* Persistent backend state (survives vblk_reset_device() across guest reboots). */
static uint8_t *g_disk = 0;
static int g_disk_fd = -1;
static uint64_t g_disk_bytes = 0;
static uint64_t g_disk_sectors = 0;

/* virtio-mmio v2 state */
static uint32_t g_dev_feat_sel = 0;
static uint32_t g_drv_feat_sel = 0;
static uint32_t g_drv_feat[2];
static uint32_t g_qsel = 0;
static uint32_t g_status = 0;
static uint32_t g_isr = 0;

struct vblk_vq {
    uint32_t num;
    uint32_t ready;
    uint64_t desc_pa;
    uint64_t avail_pa;
    uint64_t used_pa;
    uint16_t last_avail;
};
static struct vblk_vq g_vq;

/* Stats */
static uint64_t g_stat_reads = 0;
static uint64_t g_stat_writes = 0;
static uint64_t g_stat_flushes = 0;
static uint64_t g_stat_rbytes = 0;
static uint64_t g_stat_wbytes = 0;
static uint64_t g_stat_errs = 0;

static inline void block_lock(void) { while (__atomic_exchange_n(&g_lock, 1U, __ATOMIC_ACQUIRE)) yield_cpu(); }
static inline void block_unlock(void) { __atomic_store_n(&g_lock, 0U, __ATOMIC_RELEASE); }

static uint8_t *gpa_ptr(uint64_t gpa, uint64_t len) {
    if (gpa < g_ram_base || gpa >= g_ram_base + g_ram_size) return 0;
    if (len > (g_ram_base + g_ram_size) - gpa) return 0;
    return g_ram + (gpa - g_ram_base);
}

static void vblk_log(const char *s, uint64_t v) {
    struct line l = { .n = 0 };
    put(&l, "[x1e-vblk] ");
    put(&l, s);
    if (v != (uint64_t)-1) { put(&l, " "); num(&l, v); }
    say(g_cons, &l);
}

static int backend_read(uint64_t off, uint8_t *dst, uint32_t len) {
    if (off > g_disk_bytes || len > g_disk_bytes - off) return -1;
    if (g_disk_fd >= 0) {
        uint32_t done = 0;
        while (done < len) {
            int e = 0;
            int64_t n = darwin_syscall6(SYS_pread_d, (uint64_t)g_disk_fd, (uint64_t)(dst + done),
                                        (uint64_t)(len - done), off + done, 0, 0, &e);
            if (n <= 0) return -1;
            done += (uint32_t)n;
        }
        return 0;
    }
    if (!g_disk) return -1;
    memcpy(dst, g_disk + off, len);
    return 0;
}

static int backend_write(uint64_t off, const uint8_t *src, uint32_t len) {
    if (off > g_disk_bytes || len > g_disk_bytes - off) return -1;
    if (g_disk_fd >= 0) {
        uint32_t done = 0;
        while (done < len) {
            int e = 0;
            int64_t n = darwin_syscall6(SYS_pwrite_d, (uint64_t)g_disk_fd, (uint64_t)(src + done),
                                        (uint64_t)(len - done), off + done, 0, 0, &e);
            if (n <= 0) return -1;
            done += (uint32_t)n;
        }
        return 0;
    }
    if (!g_disk) return -1;
    memcpy(g_disk + off, src, len);
    return 0;
}

static int backend_flush(void) {
    if (g_disk_fd >= 0) {
        int e = 0;
        return darwin_syscall6(SYS_fsync_d, (uint64_t)g_disk_fd, 0, 0, 0, 0, 0, &e) == 0 ? 0 : -1;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return 0;
}

static void vblk_reset_regs_locked(void) {
    g_dev_feat_sel = 0;
    g_drv_feat_sel = 0;
    g_drv_feat[0] = g_drv_feat[1] = 0;
    g_qsel = 0;
    g_status = 0;
    __atomic_store_n(&g_isr, 0U, __ATOMIC_RELEASE);
    memset(&g_vq, 0, sizeof(g_vq));
}

void vblk_init(uint8_t *ram, uint64_t ram_base, uint64_t ram_size, int cons_fd) {
    g_ram = ram;
    g_ram_base = ram_base;
    g_ram_size = ram_size;
    g_cons = cons_fd;
    if (!g_disk && g_disk_fd < 0) {
        g_disk = (uint8_t *)map_pages(VBLK_DEFAULT_BYTES, 0);
        if (!g_disk) {
            vblk_log("ERROR: mmap 96 MiB disk backend failed", (uint64_t)-1);
            return;
        }
        g_disk_bytes = VBLK_DEFAULT_BYTES;
        g_disk_sectors = g_disk_bytes / VBLK_SECTOR_SIZE;
        vblk_log("mem backend ready, MiB=", g_disk_bytes >> 20);
    }
    block_lock();
    vblk_reset_regs_locked();
    block_unlock();
}

int vblk_init_file(const char *path, uint64_t bytes) {
    int fd = sys_open(path, O_RDWR, 0);
    if (fd < 0) return -1;
    g_disk_fd = fd;
    g_disk_bytes = bytes;
    g_disk_sectors = bytes / VBLK_SECTOR_SIZE;
    return 0;
}

void vblk_attach_ram(uint8_t *ram, uint64_t ram_base, uint64_t ram_size) {
    block_lock();
    g_ram = ram;
    g_ram_base = ram_base;
    g_ram_size = ram_size;
    vblk_reset_regs_locked();
    block_unlock();
}

void vblk_shutdown_stats(void) {
    block_lock();
    struct line l = { .n = 0 };
    put(&l, "[x1e-vblk] stats: reads="); num(&l, g_stat_reads);
    put(&l, " writes="); num(&l, g_stat_writes);
    put(&l, " flushes="); num(&l, g_stat_flushes);
    put(&l, " rbytes="); num(&l, g_stat_rbytes);
    put(&l, " wbytes="); num(&l, g_stat_wbytes);
    put(&l, " errs="); num(&l, g_stat_errs);
    say(g_cons, &l);
    block_unlock();
}

int vblk_irq_level(void) {
    return __atomic_load_n(&g_isr, __ATOMIC_ACQUIRE) != 0;
}

static void process_chain(struct virtq_desc *desc, uint16_t head, uint32_t qnum, uint32_t *written_out) {
    *written_out = 0;
    struct virtq_desc *segs[64];
    unsigned nseg = 0;
    uint16_t cur = head;
    for (unsigned step = 0; step < qnum && nseg < 64; step++) {
        struct virtq_desc *d = &desc[cur];
        segs[nseg++] = d;
        if (!(d->flags & VIRTQ_DESC_F_NEXT)) break;
        cur = d->next;
        if (cur >= qnum) { g_stat_errs++; return; }
    }
    if (nseg < 2) { g_stat_errs++; return; }

    /* First descriptor must hold 16-byte outhdr; last descriptor must be writable 1-byte status. */
    uint8_t *hdrp = gpa_ptr(segs[0]->addr, segs[0]->len);
    uint8_t *stsp = gpa_ptr(segs[nseg - 1]->addr, segs[nseg - 1]->len);
    if (!hdrp || !stsp || segs[0]->len < sizeof(struct vblk_outhdr) ||
        !(segs[nseg - 1]->flags & VIRTQ_DESC_F_WRITE) || segs[nseg - 1]->len < 1) {
        g_stat_errs++;
        return;
    }

    struct vblk_outhdr hdr;
    memcpy(&hdr, hdrp, sizeof(hdr));
    uint8_t status = VIRTIO_BLK_S_OK;
    uint32_t written = 0;

    if (hdr.type == VIRTIO_BLK_T_IN) {
        uint64_t off = hdr.sector * VBLK_SECTOR_SIZE;
        if (hdr.sector >= g_disk_sectors) {
            status = VIRTIO_BLK_S_IOERR;
        } else {
            for (unsigned i = 1; i + 1 < nseg; i++) {
                uint8_t *buf = gpa_ptr(segs[i]->addr, segs[i]->len);
                if (!buf || !(segs[i]->flags & VIRTQ_DESC_F_WRITE)) { status = VIRTIO_BLK_S_IOERR; break; }
                if (backend_read(off, buf, segs[i]->len) != 0) { status = VIRTIO_BLK_S_IOERR; break; }
                off += segs[i]->len;
                written += segs[i]->len;
            }
            if (status == VIRTIO_BLK_S_OK) {
                g_stat_reads++;
                g_stat_rbytes += written;
            }
        }
    } else if (hdr.type == VIRTIO_BLK_T_OUT) {
        uint64_t off = hdr.sector * VBLK_SECTOR_SIZE;
        if (hdr.sector >= g_disk_sectors) {
            status = VIRTIO_BLK_S_IOERR;
        } else {
            uint64_t wsum = 0;
            for (unsigned i = 1; i + 1 < nseg; i++) {
                uint8_t *buf = gpa_ptr(segs[i]->addr, segs[i]->len);
                if (!buf || (segs[i]->flags & VIRTQ_DESC_F_WRITE)) { status = VIRTIO_BLK_S_IOERR; break; }
                if (backend_write(off, buf, segs[i]->len) != 0) { status = VIRTIO_BLK_S_IOERR; break; }
                off += segs[i]->len;
                wsum += segs[i]->len;
            }
            if (status == VIRTIO_BLK_S_OK) {
                g_stat_writes++;
                g_stat_wbytes += wsum;
            }
        }
    } else if (hdr.type == VIRTIO_BLK_T_FLUSH) {
        if (backend_flush() != 0) status = VIRTIO_BLK_S_IOERR;
        g_stat_flushes++;
    } else if (hdr.type == VIRTIO_BLK_T_GET_ID) {
        static const char id[20] = "x1e-vblk0";
        if (nseg >= 3 && (segs[1]->flags & VIRTQ_DESC_F_WRITE)) {
            uint8_t *buf = gpa_ptr(segs[1]->addr, segs[1]->len);
            if (buf) {
                uint32_t n = segs[1]->len < 20U ? segs[1]->len : 20U;
                memcpy(buf, id, n);
                written = n;
            }
        }
    } else {
        status = VIRTIO_BLK_S_UNSUPP;
    }

    if (status != VIRTIO_BLK_S_OK && hdr.type != VIRTIO_BLK_T_GET_ID) g_stat_errs++;
    stsp[0] = status;
    *written_out = written + 1U;
}

static void drain_queue_locked(void) {
    if (!g_vq.ready || !g_vq.num || !g_vq.desc_pa || !g_vq.avail_pa || !g_vq.used_pa) return;
    struct virtq_desc  *desc  = (struct virtq_desc *)gpa_ptr(g_vq.desc_pa, g_vq.num * sizeof(struct virtq_desc));
    struct virtq_avail *avail = (struct virtq_avail *)gpa_ptr(g_vq.avail_pa, 6 + g_vq.num * 2);
    struct virtq_used  *used  = (struct virtq_used *)gpa_ptr(g_vq.used_pa, 6 + g_vq.num * 8);
    if (!desc || !avail || !used) return;

    int processed = 0;
    while (g_vq.last_avail != __atomic_load_n(&avail->idx, __ATOMIC_ACQUIRE)) {
        uint16_t head = avail->ring[g_vq.last_avail % g_vq.num];
        if (head >= g_vq.num) break;
        uint32_t ulen = 0;
        process_chain(desc, head, g_vq.num, &ulen);
        g_vq.last_avail++;
        uint16_t uidx = used->idx;
        used->ring[uidx % g_vq.num].id = head;
        used->ring[uidx % g_vq.num].len = ulen;
        __atomic_store_n(&used->idx, (uint16_t)(uidx + 1), __ATOMIC_RELEASE);
        processed = 1;
    }
    if (processed) __atomic_fetch_or(&g_isr, 1U, __ATOMIC_RELEASE);
}

static uint64_t read_cfg(uint64_t off, unsigned size) {
    uint8_t cfg[64];
    memset(cfg, 0, sizeof(cfg));
    memcpy(cfg + 0x00, &g_disk_sectors, 8);
    uint32_t bsz = VBLK_BLK_SIZE;
    memcpy(cfg + 0x14, &bsz, 4);
    uint64_t v = 0;
    for (unsigned i = 0; i < size && off + i < sizeof(cfg); i++) {
        v |= ((uint64_t)cfg[off + i]) << (i * 8);
    }
    return v;
}

uint64_t vblk_mmio_read(uint64_t off, unsigned size) {
    block_lock();
    uint64_t v = 0;
    switch (off) {
    case 0x000: v = 0x74726976U; break; /* "virt" */
    case 0x004: v = 2U; break;          /* virtio-mmio v2 */
    case 0x008: v = 2U; break;          /* VIRTIO_ID_BLOCK */
    case 0x00C: v = 0x5831454DU; break; /* "X1EM" */
    case 0x010:
        if (g_dev_feat_sel == 0) v = (1U << VIRTIO_BLK_F_BLK_SIZE) | (1U << VIRTIO_BLK_F_FLUSH);
        else if (g_dev_feat_sel == 1) v = 1U; /* VIRTIO_F_VERSION_1 */
        break;
    case 0x034: v = (g_qsel == 0) ? 128U : 0U; break;
    case 0x044: v = (g_qsel == 0) ? g_vq.ready : 0U; break;
    case 0x060: v = __atomic_load_n(&g_isr, __ATOMIC_ACQUIRE); break;
    case 0x070: v = g_status; break;
    case 0x0FC: v = 1U; break;
    default:
        if (off >= 0x100 && off < 0x140) v = read_cfg(off - 0x100, size);
        break;
    }
    block_unlock();
    return v;
}

void vblk_mmio_write(uint64_t off, unsigned size, uint64_t val) {
    (void)size;
    block_lock();
    switch (off) {
    case 0x014: g_dev_feat_sel = (uint32_t)val; break;
    case 0x020: if (g_drv_feat_sel < 2) g_drv_feat[g_drv_feat_sel] = (uint32_t)val; break;
    case 0x024: g_drv_feat_sel = (uint32_t)val; break;
    case 0x030: g_qsel = (uint32_t)val; break;
    case 0x038: if (g_qsel == 0) g_vq.num = (uint32_t)val; break;
    case 0x044: if (g_qsel == 0) g_vq.ready = (uint32_t)val; break;
    case 0x050:
        if (g_vq.ready && (g_status & 4U)) drain_queue_locked();
        break;
    case 0x064:
        __atomic_fetch_and(&g_isr, ~((uint32_t)val), __ATOMIC_RELEASE);
        break;
    case 0x070:
        if (val == 0) vblk_reset_regs_locked();
        else g_status = (uint32_t)val;
        break;
    case 0x080: if (g_qsel == 0) g_vq.desc_pa  = (g_vq.desc_pa  & 0xFFFFFFFF00000000ULL) | (val & 0xFFFFFFFFULL); break;
    case 0x084: if (g_qsel == 0) g_vq.desc_pa  = (g_vq.desc_pa  & 0xFFFFFFFFULL) | (val << 32); break;
    case 0x090: if (g_qsel == 0) g_vq.avail_pa = (g_vq.avail_pa & 0xFFFFFFFF00000000ULL) | (val & 0xFFFFFFFFULL); break;
    case 0x094: if (g_qsel == 0) g_vq.avail_pa = (g_vq.avail_pa & 0xFFFFFFFFULL) | (val << 32); break;
    case 0x0A0: if (g_qsel == 0) g_vq.used_pa  = (g_vq.used_pa  & 0xFFFFFFFF00000000ULL) | (val & 0xFFFFFFFFULL); break;
    case 0x0A4: if (g_qsel == 0) g_vq.used_pa  = (g_vq.used_pa  & 0xFFFFFFFFULL) | (val << 32); break;
    default: break;
    }
    block_unlock();
}
