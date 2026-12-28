/* Clean-room VirtIO 1.2 MMIO v2 block device (virtio-blk) for P5 x1e-docker-vmm.
 * Backed by vblk_file.c (F_FULLFSYNC on macOS, returns VIRTIO_BLK_S_IOERR on failure).
 */
#include "p5_virtio.h"
#include <pthread.h>
#include <stdio.h>

#define VIRTIO_BLK_T_IN     0U
#define VIRTIO_BLK_T_OUT    1U
#define VIRTIO_BLK_T_FLUSH  4U
#define VIRTIO_BLK_F_FLUSH  9U

struct vblk_req_hdr {
    uint32_t type;
    uint32_t ioprio;
    uint64_t sector;
} __attribute__((packed));

static struct p5_mmio_dev g_blk_dev;
static struct x1e_vblk_file g_blk_file = { .fd = -1 };
static pthread_mutex_t g_blk_mu = PTHREAD_MUTEX_INITIALIZER;

int p5_vblk_init(const char *disk_path) {
    int rc = x1e_vblk_open(&g_blk_file, disk_path);
    if (rc != 0) return rc;
    memset(&g_blk_dev, 0, sizeof(g_blk_dev));
    g_blk_dev.device_id = 2; /* virtio-blk */
    g_blk_dev.spi_intid = P5_VBLK_IRQ;
    g_blk_dev.dev_features = (1ULL << 32) /* VIRTIO_F_VERSION_1 */ | (1ULL << VIRTIO_BLK_F_FLUSH);
    g_blk_dev.nqueues = 1;
    g_blk_dev.q[0].max_num = 128;
    return 0;
}

void p5_vblk_close(void) {
    pthread_mutex_lock(&g_blk_mu);
    fprintf(stderr, "[vblk] close flushes=%llu io_errs=%llu\n",
            (unsigned long long)g_blk_file.flushes, (unsigned long long)g_blk_file.io_errs);
    x1e_vblk_close(&g_blk_file);
    pthread_mutex_unlock(&g_blk_mu);
}

static void vblk_process_queue(void) {
    struct p5_vqueue *vq = &g_blk_dev.q[0];
    uint16_t head = 0;
    while (p5_vq_pop(vq, &head)) {
        struct p5_iov_seg in_s[32], out_s[32];
        int nin = 0, nout = 0;
        if (p5_vq_gather(vq, head, in_s, 32, &nin, out_s, 32, &nout) != 0 || nout < 1 || nin < 1) {
            p5_vq_push(&g_blk_dev, vq, head, 0);
            continue;
        }
        struct vblk_req_hdr hdr;
        if (p5_iov_read(out_s, nout, 0, &hdr, sizeof(hdr)) != sizeof(hdr)) {
            p5_vq_push(&g_blk_dev, vq, head, 0);
            continue;
        }
        uint8_t status = VIRTIO_BLK_S_OK;
        uint32_t written = 0;
        if (hdr.type == VIRTIO_BLK_T_IN) {
            size_t total_in = p5_iov_total(in_s, nin);
            if (total_in < 1) { status = VIRTIO_BLK_S_IOERR; }
            else {
                size_t data_len = total_in - 1;
                uint64_t off = hdr.sector * 512ULL;
                size_t pos = 0;
                for (int i = 0; i < nin && pos < data_len; i++) {
                    size_t take = in_s[i].len;
                    if (pos + take > data_len) take = data_len - pos;
                    if (take > 0) {
                        uint8_t st = x1e_vblk_read(&g_blk_file, off + pos, in_s[i].ptr, (uint32_t)take);
                        if (st != VIRTIO_BLK_S_OK) { status = st; break; }
                        pos += take;
                    }
                }
                written = (uint32_t)(data_len + 1);
            }
            p5_iov_write(in_s, nin, p5_iov_total(in_s, nin) - 1, &status, 1);
        } else if (hdr.type == VIRTIO_BLK_T_OUT) {
            size_t total_out = p5_iov_total(out_s, nout);
            size_t data_len = (total_out > sizeof(hdr)) ? (total_out - sizeof(hdr)) : 0;
            uint64_t off = hdr.sector * 512ULL;
            size_t pos = 0;
            size_t skip = sizeof(hdr);
            for (int i = 0; i < nout && pos < data_len; i++) {
                if (skip >= out_s[i].len) { skip -= out_s[i].len; continue; }
                uint8_t *p = out_s[i].ptr + skip;
                size_t avail = out_s[i].len - skip;
                skip = 0;
                uint8_t st = x1e_vblk_write(&g_blk_file, off + pos, p, (uint32_t)avail);
                if (st != VIRTIO_BLK_S_OK) { status = st; break; }
                pos += avail;
            }
            p5_iov_write(in_s, nin, p5_iov_total(in_s, nin) - 1, &status, 1);
            written = 1;
        } else if (hdr.type == VIRTIO_BLK_T_FLUSH) {
            status = x1e_vblk_flush(&g_blk_file);
            p5_iov_write(in_s, nin, p5_iov_total(in_s, nin) - 1, &status, 1);
            written = 1;
        } else {
            status = VIRTIO_BLK_S_UNSUPP;
            p5_iov_write(in_s, nin, p5_iov_total(in_s, nin) - 1, &status, 1);
            written = 1;
        }
        p5_vq_push(&g_blk_dev, vq, head, written);
    }
}

uint64_t p5_vblk_mmio_read(uint64_t off) {
    pthread_mutex_lock(&g_blk_mu);
    int handled = 0;
    uint64_t v = p5_vdev_common_read(&g_blk_dev, off, &handled);
    if (!handled && off >= 0x100 && off < 0x108) {
        uint64_t cap = g_blk_file.size_bytes / 512ULL;
        v = (off == 0x100) ? (uint32_t)(cap & 0xFFFFFFFFU) : (uint32_t)(cap >> 32);
    }
    pthread_mutex_unlock(&g_blk_mu);
    return v;
}

void p5_vblk_mmio_write(uint64_t off, uint64_t val) {
    pthread_mutex_lock(&g_blk_mu);
    uint32_t nq = UINT32_MAX;
    p5_vdev_common_write(&g_blk_dev, off, val, &nq);
    if (nq == 0) vblk_process_queue();
    pthread_mutex_unlock(&g_blk_mu);
}
