#ifndef X1E_P5_COMMON_H
#define X1E_P5_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* priv_drop.c */
int x1e_drop_privileges(uid_t target_uid, gid_t target_gid);

/* unix_sock.c */
int x1e_unix_sock_listen(const char *path);

/* vblk_file.c */
#define VIRTIO_BLK_S_OK     0
#define VIRTIO_BLK_S_IOERR  1
#define VIRTIO_BLK_S_UNSUPP 2

struct x1e_vblk_file {
    int fd;
    uint64_t size_bytes;
    uint64_t flushes;
    uint64_t io_errs;
};

int x1e_vblk_open(struct x1e_vblk_file *b, const char *path);
void x1e_vblk_close(struct x1e_vblk_file *b);
uint8_t x1e_vblk_read(struct x1e_vblk_file *b, uint64_t offset, void *dst, uint32_t len);
uint8_t x1e_vblk_write(struct x1e_vblk_file *b, uint64_t offset, const void *src, uint32_t len);
uint8_t x1e_vblk_flush(struct x1e_vblk_file *b);

/* vfs_posix.c */
bool x1e_vfs_allow_host_mount(const char *allowed_root, const char *requested_host_path);
int x1e_vfs_open_beneath(int root_fd, const char *rel_path, int flags, mode_t mode);
int x1e_vfs_link_beneath(int root_fd, const char *old_rel, const char *new_rel);

/* Guest memory & IRQ callbacks implemented by x1e_docker_vmm.c */
extern uint8_t *g_p5_ram;
extern uint64_t g_p5_ram_base;
extern uint64_t g_p5_ram_size;
void p5_set_irq(uint32_t spi_intid, bool level);

static inline void *p5_gpa_to_ptr(uint64_t gpa, uint64_t len) {
    if (gpa < g_p5_ram_base) return NULL;
    uint64_t off = gpa - g_p5_ram_base;
    if (off > g_p5_ram_size || len > g_p5_ram_size - off) return NULL;
    return g_p5_ram + off;
}

/* VirtIO MMIO v2 device interface */
#define P5_VSOCK_BASE 0x0a000000ULL
#define P5_VSOCK_IRQ  48U
#define P5_VBLK_BASE  0x0a001000ULL
#define P5_VBLK_IRQ   49U
#define P5_VFS_BASE   0x0a002000ULL
#define P5_VFS_IRQ    50U
#define P5_VNET_BASE  0x0a003000ULL
#define P5_VNET_IRQ   51U

/* p5_vblk.c */
int p5_vblk_init(const char *disk_path);
uint64_t p5_vblk_mmio_read(uint64_t off);
void p5_vblk_mmio_write(uint64_t off, uint64_t val);
void p5_vblk_close(void);

/* p5_vfs.c */
int p5_vfs_init(const char *share_dir);
uint64_t p5_vfs_mmio_read(uint64_t off);
void p5_vfs_mmio_write(uint64_t off, uint64_t val);
void p5_vfs_close(void);

/* p5_vsock.c */
int p5_vsock_init(void);
uint64_t p5_vsock_mmio_read(uint64_t off);
void p5_vsock_mmio_write(uint64_t off, uint64_t val);
int p5_vsock_connect(uint32_t dst_port);
void p5_vsock_shutdown(void);

/* p5_net.c */
int p5_net_init(void);
uint64_t p5_net_mmio_read(uint64_t off);
void p5_net_mmio_write(uint64_t off, uint64_t val);
void p5_net_shutdown(void);

/* p5_docker_proxy.c */
int p5_proxy_start(const char *sock_path, const char *share_root);
void p5_proxy_stop(void);

#endif
