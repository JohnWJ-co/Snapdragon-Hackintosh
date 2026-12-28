/* Clean-room freestanding virtio-mmio v2 + virtio-fs (FUSE 7.31) device for vmm.c (D3).
 * Exposes tag="hostshare" backed by an in-memory POSIX-like directory tree preserved across
 * guest SYSTEM_RESET so read-only mockfs RAM disk runs can verify true host <-> container
 * bidirectional consistency without touching any physical disk.
 * Written from scratch against the VirtIO 1.2 specification and Linux FUSE 7.31 ABI.
 */
#define X1E_NO_MEM_DEFS 1
#include "e4_common.h"
typedef unsigned short uint16_t;
typedef short int16_t;

#define VIRTQ_DESC_F_NEXT     1U
#define VIRTQ_DESC_F_WRITE    2U

#define VFS_MAX_NODES         128
#define VFS_NAME_MAX          64
#define VFS_BLK_SZ            4096U
#define VFS_MAX_BLKS          2048U       /* 8 MiB total pool */
#define VFS_MAX_FILE_BLKS     512U        /* up to 2 MiB per file */
#define VFS_MAX_FILE_SZ       (VFS_MAX_FILE_BLKS * VFS_BLK_SZ)

/* Linux mode bits */
#define L_S_IFMT   0170000U
#define L_S_IFDIR  0040000U
#define L_S_IFREG  0100000U
#define DT_DIR_L   4U
#define DT_REG_L   8U

/* Linux negative errno values */
#define L_ENOENT   2
#define L_EIO      5
#define L_EBADF    9
#define L_EEXIST   17
#define L_ENOTDIR  20
#define L_EISDIR   21
#define L_EINVAL   22
#define L_ENOSPC   28
#define L_ENAMETOOLONG 36
#define L_ENOSYS   38
#define L_ENOTEMPTY 39
#define L_ENODATA  61

/* FUSE opcodes */
#define FUSE_LOOKUP        1U
#define FUSE_FORGET        2U
#define FUSE_GETATTR       3U
#define FUSE_SETATTR       4U
#define FUSE_MKDIR         9U
#define FUSE_UNLINK        10U
#define FUSE_RMDIR         11U
#define FUSE_RENAME        12U
#define FUSE_OPEN          14U
#define FUSE_READ          15U
#define FUSE_WRITE         16U
#define FUSE_STATFS        17U
#define FUSE_RELEASE       18U
#define FUSE_FSYNC         20U
#define FUSE_GETXATTR      22U
#define FUSE_LISTXATTR     23U
#define FUSE_FLUSH         25U
#define FUSE_INIT          26U
#define FUSE_OPENDIR       27U
#define FUSE_READDIR       28U
#define FUSE_RELEASEDIR    29U
#define FUSE_FSYNCDIR      30U
#define FUSE_ACCESS        34U
#define FUSE_CREATE        35U
#define FUSE_DESTROY       38U
#define FUSE_BATCH_FORGET  42U
#define FUSE_RENAME2       45U
#define FUSE_STATX         52U

#define FATTR_MODE  (1U << 0)
#define FATTR_UID   (1U << 1)
#define FATTR_GID   (1U << 2)
#define FATTR_SIZE  (1U << 3)
#define FATTR_ATIME (1U << 4)
#define FATTR_MTIME (1U << 5)
#define FATTR_CTIME (1U << 10)

#define L_O_TRUNC   00001000U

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

/* FUSE 7.31 ABI structs */
struct fuse_in_hdr {
    uint32_t len;
    uint32_t opcode;
    uint64_t unique;
    uint64_t nodeid;
    uint32_t uid;
    uint32_t gid;
    uint32_t pid;
    uint16_t total_extlen;
    uint16_t padding;
};

struct fuse_out_hdr {
    uint32_t len;
    int32_t  error;
    uint64_t unique;
};

struct fuse_attr {
    uint64_t ino;
    uint64_t size;
    uint64_t blocks;
    uint64_t atime;
    uint64_t mtime;
    uint64_t ctime;
    uint32_t atimensec;
    uint32_t mtimensec;
    uint32_t ctimensec;
    uint32_t mode;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint32_t rdev;
    uint32_t blksize;
    uint32_t flags;
};

struct fuse_entry_out {
    uint64_t nodeid;
    uint64_t generation;
    uint64_t entry_valid;
    uint64_t attr_valid;
    uint32_t entry_valid_nsec;
    uint32_t attr_valid_nsec;
    struct fuse_attr attr;
};

struct fuse_attr_out {
    uint64_t attr_valid;
    uint32_t attr_valid_nsec;
    uint32_t dummy;
    struct fuse_attr attr;
};

struct fuse_kstatfs {
    uint64_t blocks;
    uint64_t bfree;
    uint64_t bavail;
    uint64_t files;
    uint64_t ffree;
    uint32_t bsize;
    uint32_t namelen;
    uint32_t frsize;
    uint32_t padding;
    uint32_t spare[6];
};

struct fuse_init_in {
    uint32_t major;
    uint32_t minor;
    uint32_t max_readahead;
    uint32_t flags;
    uint32_t flags2;
    uint32_t unused[11];
};

struct fuse_init_out {
    uint32_t major;
    uint32_t minor;
    uint32_t max_readahead;
    uint32_t flags;
    uint16_t max_background;
    uint16_t congestion_threshold;
    uint32_t max_write;
    uint32_t time_gran;
    uint16_t max_pages;
    uint16_t map_alignment;
    uint32_t flags2;
    uint32_t max_stack_depth;
    uint16_t request_timeout;
    uint16_t unused[11];
};

struct fuse_mkdir_in { uint32_t mode; uint32_t umask; };
struct fuse_open_in { uint32_t flags; uint32_t open_flags; };
struct fuse_create_in { uint32_t flags; uint32_t mode; uint32_t umask; uint32_t open_flags; };
struct fuse_open_out { uint64_t fh; uint32_t open_flags; int32_t backing_id; uint64_t backing_id_64; };
struct fuse_read_in { uint64_t fh; uint64_t offset; uint32_t size; uint32_t read_flags; uint64_t lock_owner; uint32_t flags; uint32_t padding; };
struct fuse_write_in { uint64_t fh; uint64_t offset; uint32_t size; uint32_t write_flags; uint64_t lock_owner; uint32_t flags; uint32_t padding; };
struct fuse_write_out { uint32_t size; uint32_t padding; };
struct fuse_rename_in { uint64_t newdir; };
struct fuse_rename2_in { uint64_t newdir; uint32_t flags; uint32_t padding; };
struct fuse_setattr_in {
    uint32_t valid; uint32_t padding; uint64_t fh; uint64_t size; uint64_t lock_owner;
    uint64_t atime; uint64_t mtime; uint64_t ctime;
    uint32_t atimensec; uint32_t mtimensec; uint32_t ctimensec;
    uint32_t mode; uint32_t unused4; uint32_t uid; uint32_t gid; uint32_t unused5;
};
struct fuse_dirent { uint64_t ino; uint64_t off; uint32_t namelen; uint32_t type; };

/* In-memory VFS state (preserved across guest reboots). */
struct vfs_node {
    uint8_t  used;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint64_t parent;
    uint64_t size;
    uint64_t gen;
    uint64_t mtime;
    char     name[VFS_NAME_MAX];
    int16_t  blks[VFS_MAX_FILE_BLKS];
};

static struct vfs_node *g_nodes = 0;   /* index 1 = root ("/") */
static uint8_t *g_pool = 0;            /* VFS_MAX_BLKS * VFS_BLK_SZ */
static uint8_t  g_blk_used[VFS_MAX_BLKS];
static uint64_t g_next_gen = 1;
static uint64_t g_next_fh = 1;

static uint8_t *g_ram = 0;
static uint64_t g_ram_base = 0, g_ram_size = 0;
static int g_cons = 1;
static uint32_t g_lock = 0;

/* Scratch request/reply buffers (dynamically mapped to keep BSS small). */
#define VFS_IO_CAP (256U * 1024U)
static uint8_t *g_req_buf = 0;
static uint8_t *g_rep_buf = 0;

/* virtio-mmio v2 state */
static uint32_t g_dev_feat_sel = 0;
static uint32_t g_drv_feat_sel = 0;
static uint32_t g_drv_feat[2];
static uint32_t g_qsel = 0;
static uint32_t g_status = 0;
static uint32_t g_isr = 0;

struct vfs_vq {
    uint32_t num;
    uint32_t ready;
    uint64_t desc_pa;
    uint64_t avail_pa;
    uint64_t used_pa;
    uint16_t last_avail;
};
static struct vfs_vq g_vq[2]; /* 0: hiprio, 1: request 0 */

/* Stats */
static uint64_t g_stat_ops = 0;
static uint64_t g_stat_reads = 0;
static uint64_t g_stat_writes = 0;
static uint64_t g_stat_rbytes = 0;
static uint64_t g_stat_wbytes = 0;

static inline void vfs_lock(void) { while (__atomic_exchange_n(&g_lock, 1U, __ATOMIC_ACQUIRE)) yield_cpu(); }
static inline void vfs_unlock(void) { __atomic_store_n(&g_lock, 0U, __ATOMIC_RELEASE); }

static uint8_t *gpa_ptr(uint64_t gpa, uint64_t len) {
    if (gpa < g_ram_base || gpa >= g_ram_base + g_ram_size) return 0;
    if (len > (g_ram_base + g_ram_size) - gpa) return 0;
    return g_ram + (gpa - g_ram_base);
}

static inline uint8_t vol_pattern(uint32_t i) {
    return (uint8_t)((i * 23U + (i >> 7) + 0x3CU) & 0xFFU);
}

static int16_t blk_alloc(void) {
    for (uint32_t i = 0; i < VFS_MAX_BLKS; i++) {
        if (!g_blk_used[i]) {
            g_blk_used[i] = 1;
            memset(g_pool + (size_t)i * VFS_BLK_SZ, 0, VFS_BLK_SZ);
            return (int16_t)i;
        }
    }
    return -1;
}

static void blk_free_node(struct vfs_node *n) {
    for (uint32_t i = 0; i < VFS_MAX_FILE_BLKS; i++) {
        if (n->blks[i] >= 0 && n->blks[i] < (int16_t)VFS_MAX_BLKS) {
            g_blk_used[n->blks[i]] = 0;
            n->blks[i] = -1;
        }
    }
    n->size = 0;
}

static int str_eq_n(const char *a, const char *b, size_t max_len) {
    for (size_t i = 0; i < max_len; i++) {
        if (a[i] != b[i]) return 0;
        if (a[i] == 0) return 1;
    }
    return 1;
}

static int vfs_find_child(uint64_t parent, const char *name) {
    if (parent == 0 || parent >= VFS_MAX_NODES || !g_nodes[parent].used) return -1;
    for (int i = 1; i < VFS_MAX_NODES; i++) {
        if (g_nodes[i].used && g_nodes[i].parent == parent && str_eq_n(g_nodes[i].name, name, VFS_NAME_MAX))
            return i;
    }
    return -1;
}

static int vfs_create_node(uint64_t parent, const char *name, uint32_t mode, uint32_t uid, uint32_t gid) {
    size_t nl = x1e_strlen(name);
    if (nl == 0 || nl >= VFS_NAME_MAX) return -L_ENAMETOOLONG;
    if (vfs_find_child(parent, name) >= 0) return -L_EEXIST;
    int idx = -1;
    for (int i = 2; i < VFS_MAX_NODES; i++) {
        if (!g_nodes[i].used) { idx = i; break; }
    }
    if (idx < 0) return -L_ENOSPC;
    struct vfs_node *n = &g_nodes[idx];
    n->used = 1;
    n->mode = mode;
    n->uid = uid;
    n->gid = gid;
    n->parent = parent;
    n->size = 0;
    n->gen = g_next_gen++;
    n->mtime = 1766700000ULL;
    memset(n->name, 0, sizeof(n->name));
    memcpy(n->name, name, nl);
    for (uint32_t k = 0; k < VFS_MAX_FILE_BLKS; k++) n->blks[k] = -1;
    return idx;
}

static int vfs_node_truncate(struct vfs_node *n, uint64_t new_size) {
    if (new_size > VFS_MAX_FILE_SZ) return -L_ENOSPC;
    uint32_t keep = (uint32_t)((new_size + VFS_BLK_SZ - 1U) / VFS_BLK_SZ);
    for (uint32_t i = keep; i < VFS_MAX_FILE_BLKS; i++) {
        if (n->blks[i] >= 0) { g_blk_used[n->blks[i]] = 0; n->blks[i] = -1; }
    }
    if (new_size < n->size && (new_size % VFS_BLK_SZ) != 0) {
        uint32_t bi = (uint32_t)(new_size / VFS_BLK_SZ);
        if (n->blks[bi] >= 0) {
            uint32_t bo = (uint32_t)(new_size % VFS_BLK_SZ);
            memset(g_pool + (size_t)n->blks[bi] * VFS_BLK_SZ + bo, 0, VFS_BLK_SZ - bo);
        }
    }
    n->size = new_size;
    return 0;
}

static int64_t vfs_node_write(struct vfs_node *n, uint64_t off, const uint8_t *src, uint32_t len) {
    if (off > VFS_MAX_FILE_SZ || len > VFS_MAX_FILE_SZ - off) return -L_ENOSPC;
    uint32_t done = 0;
    while (done < len) {
        uint64_t pos = off + done;
        uint32_t bi = (uint32_t)(pos / VFS_BLK_SZ);
        uint32_t bo = (uint32_t)(pos % VFS_BLK_SZ);
        uint32_t chunk = VFS_BLK_SZ - bo;
        if (chunk > len - done) chunk = len - done;
        if (n->blks[bi] < 0) {
            int16_t b = blk_alloc();
            if (b < 0) return done > 0 ? (int64_t)done : -L_ENOSPC;
            n->blks[bi] = b;
        }
        memcpy(g_pool + (size_t)n->blks[bi] * VFS_BLK_SZ + bo, src + done, chunk);
        done += chunk;
    }
    if (off + done > n->size) n->size = off + done;
    return (int64_t)done;
}

static int64_t vfs_node_read(struct vfs_node *n, uint64_t off, uint8_t *dst, uint32_t len) {
    if (off >= n->size) return 0;
    uint64_t avail = n->size - off;
    if ((uint64_t)len > avail) len = (uint32_t)avail;
    uint32_t done = 0;
    while (done < len) {
        uint64_t pos = off + done;
        uint32_t bi = (uint32_t)(pos / VFS_BLK_SZ);
        uint32_t bo = (uint32_t)(pos % VFS_BLK_SZ);
        uint32_t chunk = VFS_BLK_SZ - bo;
        if (chunk > len - done) chunk = len - done;
        if (n->blks[bi] < 0) memset(dst + done, 0, chunk);
        else memcpy(dst + done, g_pool + (size_t)n->blks[bi] * VFS_BLK_SZ + bo, chunk);
        done += chunk;
    }
    return (int64_t)done;
}

static void fill_attr(uint64_t id, struct fuse_attr *a) {
    struct vfs_node *n = &g_nodes[id];
    memset(a, 0, sizeof(*a));
    a->ino = id;
    a->size = (n->mode & L_S_IFMT) == L_S_IFDIR ? 4096ULL : n->size;
    a->blocks = (a->size + 511ULL) / 512ULL;
    a->atime = a->mtime = a->ctime = n->mtime;
    a->mode = n->mode;
    a->nlink = (n->mode & L_S_IFMT) == L_S_IFDIR ? 2U : 1U;
    a->uid = n->uid;
    a->gid = n->gid;
    a->blksize = VFS_BLK_SZ;
}

static void fill_entry(uint64_t id, struct fuse_entry_out *eo) {
    memset(eo, 0, sizeof(*eo));
    eo->nodeid = id;
    eo->generation = g_nodes[id].gen;
    eo->entry_valid = 1;
    eo->attr_valid = 1;
    fill_attr(id, &eo->attr);
}

static void vfs_reset_regs_locked(void) {
    g_dev_feat_sel = 0;
    g_drv_feat_sel = 0;
    g_drv_feat[0] = g_drv_feat[1] = 0;
    g_qsel = 0;
    g_status = 0;
    __atomic_store_n(&g_isr, 0U, __ATOMIC_RELEASE);
    memset(g_vq, 0, sizeof(g_vq));
}

void vfs_init(uint8_t *ram, uint64_t ram_base, uint64_t ram_size, int cons_fd) {
    g_ram = ram;
    g_ram_base = ram_base;
    g_ram_size = ram_size;
    g_cons = cons_fd;

    if (!g_nodes) {
        g_nodes = (struct vfs_node *)map_pages(VFS_MAX_NODES * sizeof(struct vfs_node), 0);
        g_pool  = (uint8_t *)map_pages(VFS_MAX_BLKS * VFS_BLK_SZ, 0);
        g_req_buf = (uint8_t *)map_pages(VFS_IO_CAP, 0);
        g_rep_buf = (uint8_t *)map_pages(VFS_IO_CAP, 0);
        if (!g_nodes || !g_pool || !g_req_buf || !g_rep_buf) {
            struct line l = { .n = 0 };
            put(&l, "[x1e-vfs] ERROR: mmap failed");
            say(g_cons, &l);
            return;
        }
        memset(g_nodes, 0, VFS_MAX_NODES * sizeof(struct vfs_node));
        memset(g_blk_used, 0, sizeof(g_blk_used));

        /* Node 1: root directory "/" */
        struct vfs_node *root = &g_nodes[1];
        root->used = 1;
        root->mode = L_S_IFDIR | 0755U;
        root->parent = 1;
        root->gen = g_next_gen++;
        root->mtime = 1766700000ULL;
        root->name[0] = '/';
        for (uint32_t k = 0; k < VFS_MAX_FILE_BLKS; k++) root->blks[k] = -1;

        /* Pre-populate host->container verification file. */
        int fid = vfs_create_node(1, "from_host.txt", L_S_IFREG | 0644U, 0, 0);
        if (fid > 0) {
            static const char msg[] = "X1E-HOST-SHARE-OK:written-by-macos-host\n";
            (void)vfs_node_write(&g_nodes[fid], 0, (const uint8_t *)msg, (uint32_t)(sizeof(msg) - 1));
        }
        struct line l = { .n = 0 };
        put(&l, "[x1e-vfs] mem VFS ready (tag=hostshare, pool MiB=");
        num(&l, (VFS_MAX_BLKS * VFS_BLK_SZ) >> 20);
        put(&l, ")");
        say(g_cons, &l);
    }
    vfs_lock();
    vfs_reset_regs_locked();
    vfs_unlock();
}

void vfs_attach_ram(uint8_t *ram, uint64_t ram_base, uint64_t ram_size) {
    vfs_lock();
    g_ram = ram;
    g_ram_base = ram_base;
    g_ram_size = ram_size;
    vfs_reset_regs_locked();
    vfs_unlock();
}

int vfs_irq_level(void) {
    return __atomic_load_n(&g_isr, __ATOMIC_ACQUIRE) != 0;
}

int vfs_verify_host_view(void) {
    vfs_lock();
    int txt_ok = 0, bin_ok = 0;
    if (g_nodes) {
        int tid = vfs_find_child(1, "from_container.txt");
        if (tid > 0 && g_nodes[tid].size > 0 && g_nodes[tid].size < 512) {
            char buf[512];
            int64_t n = vfs_node_read(&g_nodes[tid], 0, (uint8_t *)buf, (uint32_t)g_nodes[tid].size);
            if (n > 0) {
                buf[n] = 0;
                const char *needle = "X1E-CONTAINER-WRITE-OK";
                size_t nl = x1e_strlen(needle);
                for (int64_t i = 0; i + (int64_t)nl <= n; i++) {
                    size_t j = 0;
                    while (j < nl && buf[i + j] == needle[j]) j++;
                    if (j == nl) { txt_ok = 1; break; }
                }
            }
        }
        int bid = vfs_find_child(1, "from_container.bin");
        const uint32_t expect_sz = 256U * 1024U;
        if (bid > 0 && g_nodes[bid].size == expect_sz) {
            uint8_t chunk[4096];
            int match = 1;
            for (uint32_t off = 0; off < expect_sz; off += 4096U) {
                if (vfs_node_read(&g_nodes[bid], off, chunk, 4096U) != 4096) { match = 0; break; }
                for (uint32_t k = 0; k < 4096U; k++) {
                    if (chunk[k] != vol_pattern(off + k)) { match = 0; break; }
                }
                if (!match) break;
            }
            bin_ok = match;
        }
    }
    int ok = txt_ok && bin_ok;
    struct line l = { .n = 0 };
    put(&l, "[x1e-vfs] stats: ops="); num(&l, g_stat_ops);
    put(&l, " reads="); num(&l, g_stat_reads);
    put(&l, " writes="); num(&l, g_stat_writes);
    put(&l, " rbytes="); num(&l, g_stat_rbytes);
    put(&l, " wbytes="); num(&l, g_stat_wbytes);
    put(&l, " host_verify="); put(&l, ok ? "PASS" : "FAIL");
    put(&l, " (txt="); num(&l, (uint64_t)txt_ok);
    put(&l, " bin="); num(&l, (uint64_t)bin_ok);
    put(&l, ")");
    say(g_cons, &l);
    vfs_unlock();
    return ok;
}

static uint32_t handle_fuse(const uint8_t *in, uint32_t in_len, uint8_t *out, uint32_t out_cap) {
    if (in_len < sizeof(struct fuse_in_hdr)) return 0;
    struct fuse_in_hdr ih;
    memcpy(&ih, in, sizeof(ih));
    const uint8_t *body = in + sizeof(ih);
    uint32_t blen = (in_len > sizeof(ih)) ? (in_len - (uint32_t)sizeof(ih)) : 0;

    /* No-reply opcodes (normally on hiprio queue). */
    if (ih.opcode == FUSE_FORGET || ih.opcode == FUSE_BATCH_FORGET) {
        return 0;
    }
    if (out_cap < sizeof(struct fuse_out_hdr)) return 0;

    struct fuse_out_hdr *oh = (struct fuse_out_hdr *)out;
    uint8_t *ob = out + sizeof(*oh);
    uint32_t ocap = out_cap - (uint32_t)sizeof(*oh);
    uint32_t olen = 0;
    int32_t err = 0;

    g_stat_ops++;

    switch (ih.opcode) {
    case FUSE_INIT: {
        struct fuse_init_out io;
        memset(&io, 0, sizeof(io));
        io.major = 7;
        io.minor = 31;
        io.max_readahead = 131072U;
        io.flags = 0;
        io.max_background = 16;
        io.congestion_threshold = 12;
        io.max_write = 131072U;
        io.time_gran = 1;
        io.max_pages = 32;
        olen = (uint32_t)sizeof(io);
        if (olen > ocap) olen = ocap;
        memcpy(ob, &io, olen);
        break;
    }
    case FUSE_DESTROY:
    case FUSE_FLUSH:
    case FUSE_FSYNC:
    case FUSE_RELEASE:
    case FUSE_RELEASEDIR:
    case FUSE_FSYNCDIR:
    case FUSE_ACCESS:
        break;

    case FUSE_STATFS: {
        struct fuse_kstatfs st;
        memset(&st, 0, sizeof(st));
        uint64_t used_b = 0, used_n = 0;
        for (uint32_t i = 0; i < VFS_MAX_BLKS; i++) if (g_blk_used[i]) used_b++;
        for (int i = 1; i < VFS_MAX_NODES; i++) if (g_nodes[i].used) used_n++;
        st.blocks = VFS_MAX_BLKS;
        st.bfree = VFS_MAX_BLKS - used_b;
        st.bavail = st.bfree;
        st.files = VFS_MAX_NODES;
        st.ffree = VFS_MAX_NODES - used_n;
        st.bsize = VFS_BLK_SZ;
        st.namelen = VFS_NAME_MAX - 1;
        st.frsize = VFS_BLK_SZ;
        olen = (uint32_t)sizeof(st);
        if (olen <= ocap) memcpy(ob, &st, olen);
        else err = -L_EIO;
        break;
    }

    case FUSE_LOOKUP: {
        if (blen == 0) { err = -L_EINVAL; break; }
        char name[VFS_NAME_MAX];
        size_t nl = blen < VFS_NAME_MAX - 1 ? blen : VFS_NAME_MAX - 1;
        memcpy(name, body, nl);
        name[nl] = 0;
        int id = vfs_find_child(ih.nodeid, name);
        if (id < 0) { err = -L_ENOENT; break; }
        struct fuse_entry_out eo;
        fill_entry((uint64_t)id, &eo);
        olen = (uint32_t)sizeof(eo);
        memcpy(ob, &eo, olen);
        break;
    }

    case FUSE_GETATTR: {
        if (ih.nodeid == 0 || ih.nodeid >= VFS_MAX_NODES || !g_nodes[ih.nodeid].used) { err = -L_ENOENT; break; }
        struct fuse_attr_out ao;
        memset(&ao, 0, sizeof(ao));
        ao.attr_valid = 1;
        fill_attr(ih.nodeid, &ao.attr);
        olen = (uint32_t)sizeof(ao);
        memcpy(ob, &ao, olen);
        break;
    }

    case FUSE_SETATTR: {
        if (ih.nodeid == 0 || ih.nodeid >= VFS_MAX_NODES || !g_nodes[ih.nodeid].used) { err = -L_ENOENT; break; }
        if (blen < sizeof(struct fuse_setattr_in)) { err = -L_EINVAL; break; }
        struct fuse_setattr_in si;
        memcpy(&si, body, sizeof(si));
        struct vfs_node *n = &g_nodes[ih.nodeid];
        if (si.valid & FATTR_MODE) n->mode = (n->mode & L_S_IFMT) | (si.mode & 07777U);
        if (si.valid & FATTR_UID)  n->uid = si.uid;
        if (si.valid & FATTR_GID)  n->gid = si.gid;
        if (si.valid & FATTR_SIZE) {
            int rc = vfs_node_truncate(n, si.size);
            if (rc < 0) { err = rc; break; }
        }
        if (si.valid & FATTR_MTIME) n->mtime = si.mtime;
        struct fuse_attr_out ao;
        memset(&ao, 0, sizeof(ao));
        ao.attr_valid = 1;
        fill_attr(ih.nodeid, &ao.attr);
        olen = (uint32_t)sizeof(ao);
        memcpy(ob, &ao, olen);
        break;
    }

    case FUSE_OPEN:
    case FUSE_OPENDIR: {
        if (ih.nodeid == 0 || ih.nodeid >= VFS_MAX_NODES || !g_nodes[ih.nodeid].used) { err = -L_ENOENT; break; }
        struct vfs_node *n = &g_nodes[ih.nodeid];
        if (ih.opcode == FUSE_OPEN && blen >= sizeof(struct fuse_open_in)) {
            struct fuse_open_in oi;
            memcpy(&oi, body, sizeof(oi));
            if ((oi.flags & L_O_TRUNC) && (n->mode & L_S_IFMT) == L_S_IFREG) {
                (void)vfs_node_truncate(n, 0);
            }
        }
        struct fuse_open_out oo;
        memset(&oo, 0, sizeof(oo));
        oo.fh = g_next_fh++;
        olen = (ocap >= sizeof(oo)) ? (uint32_t)sizeof(oo) : 16U;
        if (olen <= ocap) memcpy(ob, &oo, olen);
        break;
    }

    case FUSE_CREATE: {
        if (blen < sizeof(struct fuse_create_in) + 1) { err = -L_EINVAL; break; }
        struct fuse_create_in ci;
        memcpy(&ci, body, sizeof(ci));
        char name[VFS_NAME_MAX];
        size_t maxn = blen - sizeof(ci);
        if (maxn >= VFS_NAME_MAX) maxn = VFS_NAME_MAX - 1;
        memcpy(name, body + sizeof(ci), maxn);
        name[maxn] = 0;
        int id = vfs_find_child(ih.nodeid, name);
        if (id < 0) {
            id = vfs_create_node(ih.nodeid, name, L_S_IFREG | (ci.mode & 0777U), ih.uid, ih.gid);
            if (id < 0) { err = id; break; }
        } else if (ci.flags & L_O_TRUNC) {
            (void)vfs_node_truncate(&g_nodes[id], 0);
        }
        struct fuse_entry_out eo;
        fill_entry((uint64_t)id, &eo);
        struct fuse_open_out oo;
        memset(&oo, 0, sizeof(oo));
        oo.fh = g_next_fh++;
        uint32_t oo_sz = (ocap >= sizeof(eo) + sizeof(oo)) ? (uint32_t)sizeof(oo) : 16U;
        memcpy(ob, &eo, sizeof(eo));
        memcpy(ob + sizeof(eo), &oo, oo_sz);
        olen = (uint32_t)sizeof(eo) + oo_sz;
        break;
    }

    case FUSE_MKDIR: {
        if (blen < sizeof(struct fuse_mkdir_in) + 1) { err = -L_EINVAL; break; }
        struct fuse_mkdir_in mi;
        memcpy(&mi, body, sizeof(mi));
        char name[VFS_NAME_MAX];
        size_t maxn = blen - sizeof(mi);
        if (maxn >= VFS_NAME_MAX) maxn = VFS_NAME_MAX - 1;
        memcpy(name, body + sizeof(mi), maxn);
        name[maxn] = 0;
        int id = vfs_create_node(ih.nodeid, name, L_S_IFDIR | (mi.mode & 0777U), ih.uid, ih.gid);
        if (id < 0) { err = id; break; }
        struct fuse_entry_out eo;
        fill_entry((uint64_t)id, &eo);
        olen = (uint32_t)sizeof(eo);
        memcpy(ob, &eo, olen);
        break;
    }

    case FUSE_UNLINK:
    case FUSE_RMDIR: {
        if (blen == 0) { err = -L_EINVAL; break; }
        char name[VFS_NAME_MAX];
        size_t nl = blen < VFS_NAME_MAX - 1 ? blen : VFS_NAME_MAX - 1;
        memcpy(name, body, nl);
        name[nl] = 0;
        int id = vfs_find_child(ih.nodeid, name);
        if (id < 0) { err = -L_ENOENT; break; }
        if (ih.opcode == FUSE_RMDIR) {
            if ((g_nodes[id].mode & L_S_IFMT) != L_S_IFDIR) { err = -L_ENOTDIR; break; }
            for (int i = 1; i < VFS_MAX_NODES; i++) {
                if (g_nodes[i].used && g_nodes[i].parent == (uint64_t)id && i != id) { err = -L_ENOTEMPTY; break; }
            }
            if (err) break;
        } else {
            if ((g_nodes[id].mode & L_S_IFMT) == L_S_IFDIR) { err = -L_EISDIR; break; }
        }
        blk_free_node(&g_nodes[id]);
        g_nodes[id].used = 0;
        break;
    }

    case FUSE_RENAME:
    case FUSE_RENAME2: {
        uint32_t hsz = (ih.opcode == FUSE_RENAME2) ? (uint32_t)sizeof(struct fuse_rename2_in) : (uint32_t)sizeof(struct fuse_rename_in);
        if (blen < hsz + 2) { err = -L_EINVAL; break; }
        uint64_t newdir = 0;
        memcpy(&newdir, body, 8);
        const char *oldname = (const char *)(body + hsz);
        size_t old_len = x1e_strlen(oldname);
        if (hsz + old_len + 1 >= blen) { err = -L_EINVAL; break; }
        const char *newname = oldname + old_len + 1;
        size_t new_len = x1e_strlen(newname);
        if (new_len == 0 || new_len >= VFS_NAME_MAX) { err = -L_ENAMETOOLONG; break; }
        int id = vfs_find_child(ih.nodeid, oldname);
        if (id < 0) { err = -L_ENOENT; break; }
        int exist = vfs_find_child(newdir, newname);
        if (exist >= 0 && exist != id) {
            blk_free_node(&g_nodes[exist]);
            g_nodes[exist].used = 0;
        }
        g_nodes[id].parent = newdir;
        memset(g_nodes[id].name, 0, sizeof(g_nodes[id].name));
        memcpy(g_nodes[id].name, newname, new_len);
        break;
    }

    case FUSE_READ: {
        if (ih.nodeid == 0 || ih.nodeid >= VFS_MAX_NODES || !g_nodes[ih.nodeid].used) { err = -L_ENOENT; break; }
        if (blen < sizeof(struct fuse_read_in)) { err = -L_EINVAL; break; }
        struct fuse_read_in ri;
        memcpy(&ri, body, sizeof(ri));
        uint32_t want = ri.size < ocap ? ri.size : ocap;
        int64_t n = vfs_node_read(&g_nodes[ih.nodeid], ri.offset, ob, want);
        if (n < 0) { err = (int32_t)n; break; }
        olen = (uint32_t)n;
        g_stat_reads++;
        g_stat_rbytes += olen;
        break;
    }

    case FUSE_WRITE: {
        if (ih.nodeid == 0 || ih.nodeid >= VFS_MAX_NODES || !g_nodes[ih.nodeid].used) { err = -L_ENOENT; break; }
        if (blen < sizeof(struct fuse_write_in)) { err = -L_EINVAL; break; }
        struct fuse_write_in wi;
        memcpy(&wi, body, sizeof(wi));
        uint32_t avail = blen - (uint32_t)sizeof(wi);
        uint32_t wlen = wi.size < avail ? wi.size : avail;
        int64_t n = vfs_node_write(&g_nodes[ih.nodeid], wi.offset, body + sizeof(wi), wlen);
        if (n < 0) { err = (int32_t)n; break; }
        struct fuse_write_out wo = { .size = (uint32_t)n, .padding = 0 };
        olen = (uint32_t)sizeof(wo);
        memcpy(ob, &wo, olen);
        g_stat_writes++;
        g_stat_wbytes += (uint64_t)n;
        break;
    }

    case FUSE_READDIR: {
        if (ih.nodeid == 0 || ih.nodeid >= VFS_MAX_NODES || !g_nodes[ih.nodeid].used) { err = -L_ENOENT; break; }
        if (blen < sizeof(struct fuse_read_in)) { err = -L_EINVAL; break; }
        struct fuse_read_in ri;
        memcpy(&ri, body, sizeof(ri));
        uint32_t max_out = ri.size < ocap ? ri.size : ocap;
        uint64_t pos = 0;
        /* Emit ".", "..", and children starting from index ri.offset. */
        uint64_t entries[VFS_MAX_NODES + 2];
        const char *names[VFS_MAX_NODES + 2];
        uint32_t nent = 0;
        entries[nent] = ih.nodeid; names[nent] = "."; nent++;
        entries[nent] = g_nodes[ih.nodeid].parent; names[nent] = ".."; nent++;
        for (int i = 2; i < VFS_MAX_NODES; i++) {
            if (g_nodes[i].used && g_nodes[i].parent == ih.nodeid) {
                entries[nent] = (uint64_t)i;
                names[nent] = g_nodes[i].name;
                nent++;
            }
        }
        for (uint64_t k = ri.offset; k < nent; k++) {
            uint32_t nl = (uint32_t)x1e_strlen(names[k]);
            uint32_t rec = (uint32_t)((sizeof(struct fuse_dirent) + nl + 7U) & ~7U);
            if (pos + rec > max_out) break;
            struct fuse_dirent de;
            de.ino = entries[k];
            de.off = k + 1;
            de.namelen = nl;
            de.type = ((g_nodes[entries[k]].mode & L_S_IFMT) == L_S_IFDIR) ? DT_DIR_L : DT_REG_L;
            memset(ob + pos, 0, rec);
            memcpy(ob + pos, &de, sizeof(de));
            memcpy(ob + pos + sizeof(de), names[k], nl);
            pos += rec;
        }
        olen = (uint32_t)pos;
        break;
    }

    case FUSE_GETXATTR:
    case FUSE_LISTXATTR:
        err = -L_ENODATA;
        break;

    case FUSE_STATX:
    default:
        err = -L_ENOSYS;
        break;
    }

    oh->len = (uint32_t)sizeof(*oh) + (err ? 0U : olen);
    oh->error = err;
    oh->unique = ih.unique;
    return oh->len;
}

static void drain_vq_locked(int qi) {
    struct vfs_vq *vq = &g_vq[qi];
    if (!vq->ready || !vq->num || !vq->desc_pa || !vq->avail_pa || !vq->used_pa) return;
    struct virtq_desc  *desc  = (struct virtq_desc *)gpa_ptr(vq->desc_pa, vq->num * sizeof(struct virtq_desc));
    struct virtq_avail *avail = (struct virtq_avail *)gpa_ptr(vq->avail_pa, 6 + vq->num * 2);
    struct virtq_used  *used  = (struct virtq_used *)gpa_ptr(vq->used_pa, 6 + vq->num * 8);
    if (!desc || !avail || !used) return;

    int processed = 0;
    while (vq->last_avail != __atomic_load_n(&avail->idx, __ATOMIC_ACQUIRE)) {
        uint16_t head = avail->ring[vq->last_avail % vq->num];
        if (head >= vq->num) break;

        uint32_t in_off = 0, out_cap = 0;
        struct virtq_desc *wdescs[64];
        unsigned nw = 0;
        uint16_t cur = head;
        for (unsigned step = 0; step < vq->num; step++) {
            struct virtq_desc *d = &desc[cur];
            uint8_t *p = gpa_ptr(d->addr, d->len);
            if (!p) break;
            if (d->flags & VIRTQ_DESC_F_WRITE) {
                if (nw < 64) { wdescs[nw++] = d; out_cap += d->len; }
            } else {
                uint32_t n = d->len;
                if (in_off + n > VFS_IO_CAP) n = VFS_IO_CAP - in_off;
                if (n > 0) { memcpy(g_req_buf + in_off, p, n); in_off += n; }
            }
            if (!(d->flags & VIRTQ_DESC_F_NEXT)) break;
            cur = d->next;
            if (cur >= vq->num) break;
        }
        if (out_cap > VFS_IO_CAP) out_cap = VFS_IO_CAP;

        uint32_t rlen = handle_fuse(g_req_buf, in_off, g_rep_buf, out_cap);
        uint32_t copied = 0;
        for (unsigned i = 0; i < nw && copied < rlen; i++) {
            uint8_t *dst = gpa_ptr(wdescs[i]->addr, wdescs[i]->len);
            if (!dst) break;
            uint32_t n = rlen - copied;
            if (n > wdescs[i]->len) n = wdescs[i]->len;
            memcpy(dst, g_rep_buf + copied, n);
            copied += n;
        }

        vq->last_avail++;
        uint16_t uidx = used->idx;
        used->ring[uidx % vq->num].id = head;
        used->ring[uidx % vq->num].len = copied;
        __atomic_store_n(&used->idx, (uint16_t)(uidx + 1), __ATOMIC_RELEASE);
        processed = 1;
    }
    if (processed) __atomic_fetch_or(&g_isr, 1U, __ATOMIC_RELEASE);
}

static uint64_t read_cfg(uint64_t off, unsigned size) {
    uint8_t cfg[40];
    memset(cfg, 0, sizeof(cfg));
    static const char tag[] = "hostshare";
    memcpy(cfg, tag, sizeof(tag) - 1);
    uint32_t nq = 1;
    memcpy(cfg + 36, &nq, 4);
    uint64_t v = 0;
    for (unsigned i = 0; i < size && off + i < sizeof(cfg); i++) {
        v |= ((uint64_t)cfg[off + i]) << (i * 8);
    }
    return v;
}

uint64_t vfs_mmio_read(uint64_t off, unsigned size) {
    vfs_lock();
    uint64_t v = 0;
    switch (off) {
    case 0x000: v = 0x74726976U; break; /* "virt" */
    case 0x004: v = 2U; break;          /* virtio-mmio v2 */
    case 0x008: v = 26U; break;         /* VIRTIO_ID_FS */
    case 0x00C: v = 0x5831454DU; break; /* "X1EM" */
    case 0x010: v = (g_dev_feat_sel == 1) ? 1U : 0U; break;
    case 0x034: v = (g_qsel == 0) ? 64U : (g_qsel == 1) ? 128U : 0U; break;
    case 0x044: v = (g_qsel < 2) ? g_vq[g_qsel].ready : 0U; break;
    case 0x060: v = __atomic_load_n(&g_isr, __ATOMIC_ACQUIRE); break;
    case 0x070: v = g_status; break;
    case 0x0B0: v = 0xFFFFFFFFU; break; /* SHMLenLow: no DAX SHM region */
    case 0x0B4: v = 0xFFFFFFFFU; break; /* SHMLenHigh: no DAX SHM region */
    case 0x0FC: v = 1U; break;
    default:
        if (off >= 0x100 && off < 0x128) v = read_cfg(off - 0x100, size);
        break;
    }
    vfs_unlock();
    return v;
}

void vfs_mmio_write(uint64_t off, unsigned size, uint64_t val) {
    (void)size;
    vfs_lock();
    switch (off) {
    case 0x014: g_dev_feat_sel = (uint32_t)val; break;
    case 0x020: if (g_drv_feat_sel < 2) g_drv_feat[g_drv_feat_sel] = (uint32_t)val; break;
    case 0x024: g_drv_feat_sel = (uint32_t)val; break;
    case 0x030: g_qsel = (uint32_t)val; break;
    case 0x038: if (g_qsel < 2) g_vq[g_qsel].num = (uint32_t)val; break;
    case 0x044: if (g_qsel < 2) g_vq[g_qsel].ready = (uint32_t)val; break;
    case 0x050:
        if ((g_status & 4U) && val < 2 && g_vq[val].ready) drain_vq_locked((int)val);
        break;
    case 0x064:
        __atomic_fetch_and(&g_isr, ~((uint32_t)val), __ATOMIC_RELEASE);
        break;
    case 0x070:
        if (val == 0) vfs_reset_regs_locked();
        else g_status = (uint32_t)val;
        break;
    case 0x080: if (g_qsel < 2) g_vq[g_qsel].desc_pa  = (g_vq[g_qsel].desc_pa  & 0xFFFFFFFF00000000ULL) | (val & 0xFFFFFFFFULL); break;
    case 0x084: if (g_qsel < 2) g_vq[g_qsel].desc_pa  = (g_vq[g_qsel].desc_pa  & 0xFFFFFFFFULL) | (val << 32); break;
    case 0x090: if (g_qsel < 2) g_vq[g_qsel].avail_pa = (g_vq[g_qsel].avail_pa & 0xFFFFFFFF00000000ULL) | (val & 0xFFFFFFFFULL); break;
    case 0x094: if (g_qsel < 2) g_vq[g_qsel].avail_pa = (g_vq[g_qsel].avail_pa & 0xFFFFFFFFULL) | (val << 32); break;
    case 0x0A0: if (g_qsel < 2) g_vq[g_qsel].used_pa  = (g_vq[g_qsel].used_pa  & 0xFFFFFFFF00000000ULL) | (val & 0xFFFFFFFFULL); break;
    case 0x0A4: if (g_qsel < 2) g_vq[g_qsel].used_pa  = (g_vq[g_qsel].used_pa  & 0xFFFFFFFFULL) | (val << 32); break;
    default: break;
    }
    vfs_unlock();
}
