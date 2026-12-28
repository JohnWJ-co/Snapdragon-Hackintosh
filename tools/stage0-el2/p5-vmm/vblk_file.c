/* Clean-room file-backed virtio-blk helper for P5 x1e-docker-vmm.
 * On macOS: VIRTIO_BLK_T_FLUSH invokes fcntl(fd, F_FULLFSYNC) for real power-loss durability
 * (falling back to fsync only if F_FULLFSYNC is unsupported on a virtual FS).
 * On error: ALWAYS reports VIRTIO_BLK_S_IOERR (1) back to the guest; never swallows failures.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#define VIRTIO_BLK_S_OK     0
#define VIRTIO_BLK_S_IOERR  1
#define VIRTIO_BLK_S_UNSUPP 2

struct x1e_vblk_file {
    int fd;
    uint64_t size_bytes;
    uint64_t flushes;
    uint64_t io_errs;
};

int x1e_vblk_open(struct x1e_vblk_file *b, const char *path) {
    int fd = open(path, O_RDWR);
    if (fd < 0) return -errno;
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    b->fd = fd;
    b->size_bytes = (uint64_t)st.st_size;
    b->flushes = 0;
    b->io_errs = 0;
    return 0;
}

void x1e_vblk_close(struct x1e_vblk_file *b) {
    if (b && b->fd >= 0) {
        close(b->fd);
        b->fd = -1;
    }
}

uint8_t x1e_vblk_read(struct x1e_vblk_file *b, uint64_t offset, void *dst, uint32_t len) {
    if (offset + len < offset || offset + len > b->size_bytes) {
        b->io_errs++;
        return VIRTIO_BLK_S_IOERR;
    }
    uint8_t *p = (uint8_t *)dst;
    uint32_t done = 0;
    while (done < len) {
        ssize_t n = pread(b->fd, p + done, len - done, (off_t)(offset + done));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            b->io_errs++;
            return VIRTIO_BLK_S_IOERR;
        }
        done += (uint32_t)n;
    }
    return VIRTIO_BLK_S_OK;
}

uint8_t x1e_vblk_write(struct x1e_vblk_file *b, uint64_t offset, const void *src, uint32_t len) {
    if (offset + len < offset || offset + len > b->size_bytes) {
        b->io_errs++;
        return VIRTIO_BLK_S_IOERR;
    }
    const uint8_t *p = (const uint8_t *)src;
    uint32_t done = 0;
    while (done < len) {
        ssize_t n = pwrite(b->fd, p + done, len - done, (off_t)(offset + done));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            b->io_errs++;
            return VIRTIO_BLK_S_IOERR;
        }
        done += (uint32_t)n;
    }
    return VIRTIO_BLK_S_OK;
}

uint8_t x1e_vblk_flush(struct x1e_vblk_file *b) {
    int rc;
#ifdef F_FULLFSYNC
    rc = fcntl(b->fd, F_FULLFSYNC);
    if (rc != 0 && (errno == ENOTTY || errno == EINVAL || errno == ENOTSUP)) {
        rc = fsync(b->fd);
    }
#else
    rc = fsync(b->fd);
#endif
    if (rc != 0) {
        b->io_errs++;
        return VIRTIO_BLK_S_IOERR;
    }
    b->flushes++;
    return VIRTIO_BLK_S_OK;
}

#ifdef TEST_VBLK_FILE
#include <assert.h>
#include <stdlib.h>
#include <string.h>
int main(void) {
    char tmpl[] = "/tmp/x1e-vblk-test.XXXXXX";
    int fd = mkstemp(tmpl);
    assert(fd >= 0);
    assert(ftruncate(fd, 65536) == 0);
    close(fd);

    struct x1e_vblk_file b;
    assert(x1e_vblk_open(&b, tmpl) == 0);
    char w[512], r[512];
    memset(w, 0xA5, sizeof(w));
    assert(x1e_vblk_write(&b, 4096, w, sizeof(w)) == VIRTIO_BLK_S_OK);
    assert(x1e_vblk_flush(&b) == VIRTIO_BLK_S_OK);
    assert(x1e_vblk_read(&b, 4096, r, sizeof(r)) == VIRTIO_BLK_S_OK);
    assert(memcmp(w, r, sizeof(w)) == 0);
    /* Out-of-bounds read/write MUST return VIRTIO_BLK_S_IOERR */
    assert(x1e_vblk_read(&b, 65536, r, 512) == VIRTIO_BLK_S_IOERR);
    assert(x1e_vblk_write(&b, 65536, w, 512) == VIRTIO_BLK_S_IOERR);
    /* Closed fd flush MUST return VIRTIO_BLK_S_IOERR */
    int saved_fd = b.fd;
    b.fd = -1;
    assert(x1e_vblk_flush(&b) == VIRTIO_BLK_S_IOERR);
    b.fd = saved_fd;
    x1e_vblk_close(&b);
    unlink(tmpl);
    printf("VBLK_FILE UNIT TEST: PASS (flushes=1, errors propagated)\n");
    return 0;
}
#endif
