/* Clean-room VirtIO 1.2 MMIO v2 filesystem device (virtio-fs, tag="hostshare")
 * implementing a minimal FUSE 7.31 server strictly confined beneath root_fd via
 * vfs_posix.c (O_RESOLVE_BENEATH + O_NOFOLLOW walk).
 */
#include "p5_virtio.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#ifndef AT_FDCWD
#define AT_FDCWD -2
#endif

/* Minimal FUSE 7.31 wire definitions (from public FUSE ABI specification) */
#define FUSE_LOOKUP       1
#define FUSE_FORGET       2
#define FUSE_GETATTR      3
#define FUSE_SETATTR      4
#define FUSE_READLINK     5
#define FUSE_SYMLINK      6
#define FUSE_MKDIR        9
#define FUSE_UNLINK       10
#define FUSE_RMDIR        11
#define FUSE_RENAME       12
#define FUSE_LINK         13
#define FUSE_OPEN         14
#define FUSE_READ         15
#define FUSE_WRITE        16
#define FUSE_STATFS       17
#define FUSE_RELEASE      18
#define FUSE_FSYNC        20
#define FUSE_FLUSH        25
#define FUSE_INIT         26
#define FUSE_OPENDIR      27
#define FUSE_READDIR      28
#define FUSE_RELEASEDIR   29
#define FUSE_FSYNCDIR     30
#define FUSE_CREATE       35
#define FUSE_DESTROY      38
#define FUSE_READDIRPLUS  44
#define FUSE_RENAME2      45
#define FUSE_LSEEK        46

#define FUSE_ROOT_ID      1ULL
#define FUSE_MAX_INODES   2048
#define FUSE_MAX_HANDLES  256

struct fuse_in_hdr {
    uint32_t len;
    uint32_t opcode;
    uint64_t unique;
    uint64_t nodeid;
    uint32_t uid;
    uint32_t gid;
    uint32_t pid;
    uint32_t total_extlen;
} __attribute__((packed));

struct fuse_out_hdr {
    uint32_t len;
    int32_t  error;
    uint64_t unique;
} __attribute__((packed));

struct fuse_attr {
    uint64_t ino, size, blocks, atime, mtime, ctime;
    uint32_t atimensec, mtimensec, ctimensec;
    uint32_t mode, nlink, uid, gid, rdev, blksize, flags;
} __attribute__((packed));

struct fuse_entry_out {
    uint64_t nodeid, generation, entry_valid, attr_valid;
    uint32_t entry_valid_nsec, attr_valid_nsec;
    struct fuse_attr attr;
} __attribute__((packed));

struct fuse_attr_out {
    uint64_t attr_valid;
    uint32_t attr_valid_nsec, dummy;
    struct fuse_attr attr;
} __attribute__((packed));

struct fuse_init_in {
    uint32_t major, minor, max_readahead, flags;
} __attribute__((packed));

struct fuse_init_out {
    uint32_t major, minor, max_readahead, flags;
    uint16_t max_background, congestion_threshold;
    uint32_t max_write, time_gran;
    uint16_t max_pages, map_alignment;
    uint32_t flags2, max_stack_depth, request_timeout;
    uint16_t unused[10];
} __attribute__((packed));
_Static_assert(sizeof(struct fuse_init_out) == 64, "fuse_init_out must be 64 bytes");

struct fuse_open_in { uint32_t flags, open_flags; } __attribute__((packed));
struct fuse_open_out { uint64_t fh; uint32_t open_flags, backing_id; } __attribute__((packed));
struct fuse_read_in { uint64_t fh, offset; uint32_t size, read_flags; uint64_t lock_owner; uint32_t flags, padding; } __attribute__((packed));
struct fuse_write_in { uint64_t fh, offset; uint32_t size, write_flags; uint64_t lock_owner; uint32_t flags, padding; } __attribute__((packed));
_Static_assert(sizeof(struct fuse_read_in) == 40, "fuse_read_in must be 40 bytes");
_Static_assert(sizeof(struct fuse_write_in) == 40, "fuse_write_in must be 40 bytes");
struct fuse_write_out { uint32_t size, padding; } __attribute__((packed));
struct fuse_release_in { uint64_t fh; uint32_t flags, release_flags; uint64_t lock_owner; } __attribute__((packed));
struct fuse_create_in { uint32_t flags, mode, umask, open_flags; } __attribute__((packed));
struct fuse_mkdir_in { uint32_t mode, umask; } __attribute__((packed));
struct fuse_rename_in { uint64_t newdir; } __attribute__((packed));
struct fuse_rename2_in { uint64_t newdir; uint32_t flags, padding; } __attribute__((packed));
struct fuse_link_in { uint64_t oldnodeid; } __attribute__((packed));
struct fuse_setattr_in {
    uint32_t valid, padding;
    uint64_t fh, size, lock_owner, atime, mtime, ctime;
    uint32_t atimensec, mtimensec, ctimensec, mode, unused4, uid, gid, unused5;
} __attribute__((packed));
struct fuse_dirent {
    uint64_t ino, off;
    uint32_t namelen, type;
    char name[];
} __attribute__((packed));
struct fuse_direntplus {
    struct fuse_entry_out entry_out;
    struct fuse_dirent dirent;
} __attribute__((packed));
struct fuse_kstatfs {
    uint64_t blocks, bfree, bavail, files, ffree;
    uint32_t bsize, namelen, frsize, padding, spare[6];
} __attribute__((packed));

struct vfs_inode {
    int used;
    uint64_t nodeid;
    char rel[PATH_MAX]; /* "" for root, else relative path with no leading '/' */
};

struct vfs_handle {
    int used;
    int fd;
    DIR *dir;
    uint64_t nodeid;
};

static struct p5_mmio_dev g_vfs_dev;
static pthread_mutex_t g_vfs_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_root_fd = -1;
static char g_root_path[PATH_MAX];
static struct vfs_inode g_inodes[FUSE_MAX_INODES];
static struct vfs_handle g_handles[FUSE_MAX_HANDLES];
static uint64_t g_next_nid = 2;

static struct vfs_inode *inode_find(uint64_t nid) {
    for (int i = 0; i < FUSE_MAX_INODES; i++)
        if (g_inodes[i].used && g_inodes[i].nodeid == nid) return &g_inodes[i];
    return NULL;
}

static struct vfs_inode *inode_get_or_add(const char *rel) {
    for (int i = 0; i < FUSE_MAX_INODES; i++)
        if (g_inodes[i].used && strcmp(g_inodes[i].rel, rel) == 0) return &g_inodes[i];
    for (int i = 0; i < FUSE_MAX_INODES; i++) {
        if (!g_inodes[i].used) {
            g_inodes[i].used = 1;
            g_inodes[i].nodeid = g_next_nid++;
            strncpy(g_inodes[i].rel, rel, PATH_MAX - 1);
            g_inodes[i].rel[PATH_MAX - 1] = 0;
            return &g_inodes[i];
        }
    }
    return NULL;
}

static int join_rel(const char *parent, const char *name, char *out, size_t cap) {
    if (!name || !name[0] || strchr(name, '/') || strcmp(name, "..") == 0 || strcmp(name, ".") == 0)
        return -EPERM;
    int n;
    if (!parent || !parent[0]) n = snprintf(out, cap, "%s", name);
    else n = snprintf(out, cap, "%s/%s", parent, name);
    return (n < 0 || (size_t)n >= cap) ? -ENAMETOOLONG : 0;
}

static void fill_attr(struct fuse_attr *a, const struct stat *st, uint64_t nid) {
    memset(a, 0, sizeof(*a));
    a->ino = nid;
    a->size = (uint64_t)st->st_size;
    a->blocks = (uint64_t)st->st_blocks;
    a->atime = (uint64_t)st->st_atime;
    a->mtime = (uint64_t)st->st_mtime;
    a->ctime = (uint64_t)st->st_ctime;
    a->mode = st->st_mode;
    a->nlink = (uint32_t)st->st_nlink;
    a->uid = st->st_uid;
    a->gid = st->st_gid;
    a->rdev = (uint32_t)st->st_rdev;
    a->blksize = 4096;
}

/* Open path safely for metadata (stat/lstat) strictly beneath g_root_fd. */
static int vfs_stat_rel(const char *rel, struct stat *st) {
    if (!rel || !rel[0]) return fstat(g_root_fd, st) == 0 ? 0 : -errno;
    int fd = x1e_vfs_open_beneath(g_root_fd, rel, O_RDONLY | O_NONBLOCK, 0);
    if (fd >= 0) {
        int rc = fstat(fd, st) == 0 ? 0 : -errno;
        close(fd);
        return rc;
    }
    /* For symlinks or special files where open_beneath rejects with ELOOP/EPERM, try lstat via safe parent dir */
    const char *slash = strrchr(rel, '/');
    int pfd;
    const char *base;
    if (slash) {
        char pbuf[PATH_MAX];
        size_t plen = (size_t)(slash - rel);
        if (plen >= sizeof(pbuf)) return -ENAMETOOLONG;
        memcpy(pbuf, rel, plen);
        pbuf[plen] = 0;
        pfd = x1e_vfs_open_beneath(g_root_fd, pbuf, O_RDONLY | O_DIRECTORY, 0);
        if (pfd < 0) return pfd;
        base = slash + 1;
    } else {
        pfd = dup(g_root_fd);
        if (pfd < 0) return -errno;
        base = rel;
    }
    int rc = fstatat(pfd, base, st, AT_SYMLINK_NOFOLLOW) == 0 ? 0 : -errno;
    close(pfd);
    return rc;
}

static int vfs_parent_fd(const char *rel, int *out_pfd, char *out_base, size_t bcap) {
    const char *slash = strrchr(rel, '/');
    if (slash) {
        char pbuf[PATH_MAX];
        size_t plen = (size_t)(slash - rel);
        if (plen >= sizeof(pbuf)) return -ENAMETOOLONG;
        memcpy(pbuf, rel, plen);
        pbuf[plen] = 0;
        int pfd = x1e_vfs_open_beneath(g_root_fd, pbuf, O_RDONLY | O_DIRECTORY, 0);
        if (pfd < 0) return pfd;
        strncpy(out_base, slash + 1, bcap - 1);
        out_base[bcap - 1] = 0;
        *out_pfd = pfd;
    } else {
        int pfd = dup(g_root_fd);
        if (pfd < 0) return -errno;
        strncpy(out_base, rel, bcap - 1);
        out_base[bcap - 1] = 0;
        *out_pfd = pfd;
    }
    if (!out_base[0] || strcmp(out_base, "..") == 0 || strcmp(out_base, ".") == 0 || strchr(out_base, '/')) {
        close(*out_pfd);
        return -EPERM;
    }
    return 0;
}

static int alloc_handle(int fd, DIR *dir, uint64_t nid, uint64_t *out_fh) {
    for (int i = 1; i < FUSE_MAX_HANDLES; i++) {
        if (!g_handles[i].used) {
            g_handles[i].used = 1;
            g_handles[i].fd = fd;
            g_handles[i].dir = dir;
            g_handles[i].nodeid = nid;
            *out_fh = (uint64_t)i;
            return 0;
        }
    }
    return -EMFILE;
}

static int linux_oflags_to_host(uint32_t lf) {
    int hf = 0;
    uint32_t acc = lf & 3U;
    if (acc == 0) hf = O_RDONLY;
    else if (acc == 1) hf = O_WRONLY;
    else hf = O_RDWR;
    if (lf & 0100U)  hf |= O_CREAT;
    if (lf & 0200U)  hf |= O_EXCL;
    if (lf & 01000U) hf |= O_TRUNC;
    if (lf & 02000U) hf |= O_APPEND;
    return hf;
}

static void vfs_reply(struct p5_vqueue *vq, uint16_t head, struct p5_iov_seg *in_s, int nin,
                      uint64_t unique, int32_t err, const void *body, size_t blen) {
    struct fuse_out_hdr oh;
    oh.len = (uint32_t)(sizeof(oh) + blen);
    oh.error = err;
    oh.unique = unique;
    p5_iov_write(in_s, nin, 0, &oh, sizeof(oh));
    if (blen > 0 && body) p5_iov_write(in_s, nin, sizeof(oh), body, blen);
    p5_vq_push(&g_vfs_dev, vq, head, oh.len);
}

static void vfs_handle_req(struct p5_vqueue *vq, uint16_t head) {
    struct p5_iov_seg in_s[32], out_s[32];
    int nin = 0, nout = 0;
    if (p5_vq_gather(vq, head, in_s, 32, &nin, out_s, 32, &nout) != 0 || nout < 1) {
        p5_vq_push(&g_vfs_dev, vq, head, 0);
        return;
    }
    struct fuse_in_hdr ih;
    if (p5_iov_read(out_s, nout, 0, &ih, sizeof(ih)) != sizeof(ih)) {
        p5_vq_push(&g_vfs_dev, vq, head, 0);
        return;
    }
    size_t body_len = p5_iov_total(out_s, nout) - sizeof(ih);
    if (body_len > 256 * 1024) {
        vfs_reply(vq, head, in_s, nin, ih.unique, -EIO, NULL, 0);
        return;
    }
    uint8_t *req = body_len ? (uint8_t *)malloc(body_len + 1) : NULL;
    if (body_len && req) { p5_iov_read(out_s, nout, sizeof(ih), req, body_len); req[body_len] = 0; }

    struct vfs_inode *node = inode_find(ih.nodeid);
    switch (ih.opcode) {
    case FUSE_INIT: {
        struct fuse_init_out out;
        memset(&out, 0, sizeof(out));
        out.major = 7;
        out.minor = 31;
        out.max_readahead = 128 * 1024;
        out.flags = 0x2000 /* FUSE_DO_READDIRPLUS */ | 0x0008 /* FUSE_ATOMIC_O_TRUNC */ | 0x0020 /* FUSE_BIG_WRITES */;
        out.max_background = 16;
        out.congestion_threshold = 12;
        out.max_write = 64 * 1024;
        out.time_gran = 1;
        out.max_pages = 32;
        vfs_reply(vq, head, in_s, nin, ih.unique, 0, &out, sizeof(out));
        break;
    }
    case FUSE_FORGET:
    case FUSE_DESTROY:
        p5_vq_push(&g_vfs_dev, vq, head, 0);
        break;
    case FUSE_LOOKUP: {
        if (!node || !req) { vfs_reply(vq, head, in_s, nin, ih.unique, -ENOENT, NULL, 0); break; }
        char rel[PATH_MAX];
        int rc = join_rel(node->rel, (const char *)req, rel, sizeof(rel));
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        struct stat st;
        rc = vfs_stat_rel(rel, &st);
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        struct vfs_inode *child = inode_get_or_add(rel);
        if (!child) { vfs_reply(vq, head, in_s, nin, ih.unique, -ENOSPC, NULL, 0); break; }
        struct fuse_entry_out eo;
        memset(&eo, 0, sizeof(eo));
        eo.nodeid = child->nodeid;
        eo.generation = 1;
        eo.entry_valid = 1;
        eo.attr_valid = 1;
        fill_attr(&eo.attr, &st, child->nodeid);
        vfs_reply(vq, head, in_s, nin, ih.unique, 0, &eo, sizeof(eo));
        break;
    }
    case FUSE_GETATTR: {
        if (!node) { vfs_reply(vq, head, in_s, nin, ih.unique, -ENOENT, NULL, 0); break; }
        struct stat st;
        int rc = vfs_stat_rel(node->rel, &st);
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        struct fuse_attr_out ao;
        memset(&ao, 0, sizeof(ao));
        ao.attr_valid = 1;
        fill_attr(&ao.attr, &st, node->nodeid);
        vfs_reply(vq, head, in_s, nin, ih.unique, 0, &ao, sizeof(ao));
        break;
    }
    case FUSE_SETATTR: {
        if (!node || body_len < sizeof(struct fuse_setattr_in)) {
            vfs_reply(vq, head, in_s, nin, ih.unique, -EINVAL, NULL, 0); break;
        }
        struct fuse_setattr_in *si = (struct fuse_setattr_in *)req;
        int rc = 0;
        if (si->valid & (1U << 3)) { /* FATTR_SIZE */
            if (si->fh > 0 && si->fh < FUSE_MAX_HANDLES && g_handles[si->fh].used && g_handles[si->fh].fd >= 0) {
                if (ftruncate(g_handles[si->fh].fd, (off_t)si->size) != 0) rc = -errno;
            } else {
                int fd = x1e_vfs_open_beneath(g_root_fd, node->rel, O_WRONLY, 0);
                if (fd < 0) rc = fd;
                else { if (ftruncate(fd, (off_t)si->size) != 0) rc = -errno; close(fd); }
            }
        }
        if (rc == 0 && (si->valid & (1U << 0))) { /* FATTR_MODE */
            int pfd = -1; char base[PATH_MAX];
            if (node->rel[0] == 0) { if (fchmod(g_root_fd, (mode_t)(si->mode & 07777)) != 0) rc = -errno; }
            else if ((rc = vfs_parent_fd(node->rel, &pfd, base, sizeof(base))) == 0) {
                if (fchmodat(pfd, base, (mode_t)(si->mode & 07777), 0) != 0) rc = -errno;
                close(pfd);
            }
        }
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        struct stat st;
        rc = vfs_stat_rel(node->rel, &st);
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        struct fuse_attr_out ao;
        memset(&ao, 0, sizeof(ao));
        ao.attr_valid = 1;
        fill_attr(&ao.attr, &st, node->nodeid);
        vfs_reply(vq, head, in_s, nin, ih.unique, 0, &ao, sizeof(ao));
        break;
    }
    case FUSE_READLINK: {
        if (!node || !node->rel[0]) { vfs_reply(vq, head, in_s, nin, ih.unique, -EINVAL, NULL, 0); break; }
        int pfd = -1; char base[PATH_MAX];
        int rc = vfs_parent_fd(node->rel, &pfd, base, sizeof(base));
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        char target[PATH_MAX];
        ssize_t n = readlinkat(pfd, base, target, sizeof(target) - 1);
        close(pfd);
        if (n < 0) { vfs_reply(vq, head, in_s, nin, ih.unique, -errno, NULL, 0); break; }
        target[n] = 0;
        vfs_reply(vq, head, in_s, nin, ih.unique, 0, target, (size_t)n);
        break;
    }
    case FUSE_SYMLINK: {
        if (!node || !req) { vfs_reply(vq, head, in_s, nin, ih.unique, -EINVAL, NULL, 0); break; }
        const char *name = (const char *)req;
        size_t nlen = strlen(name);
        if (nlen + 1 >= body_len) { vfs_reply(vq, head, in_s, nin, ih.unique, -EINVAL, NULL, 0); break; }
        const char *target = (const char *)req + nlen + 1;
        char rel[PATH_MAX];
        int rc = join_rel(node->rel, name, rel, sizeof(rel));
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        int pfd = -1; char base[PATH_MAX];
        rc = vfs_parent_fd(rel, &pfd, base, sizeof(base));
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        if (symlinkat(target, pfd, base) != 0) rc = -errno;
        close(pfd);
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        struct stat st;
        rc = vfs_stat_rel(rel, &st);
        struct vfs_inode *child = inode_get_or_add(rel);
        if (rc != 0 || !child) { vfs_reply(vq, head, in_s, nin, ih.unique, rc ? rc : -ENOSPC, NULL, 0); break; }
        struct fuse_entry_out eo;
        memset(&eo, 0, sizeof(eo));
        eo.nodeid = child->nodeid; eo.generation = 1; eo.entry_valid = 1; eo.attr_valid = 1;
        fill_attr(&eo.attr, &st, child->nodeid);
        vfs_reply(vq, head, in_s, nin, ih.unique, 0, &eo, sizeof(eo));
        break;
    }
    case FUSE_MKDIR: {
        if (!node || !req || body_len <= sizeof(struct fuse_mkdir_in)) {
            vfs_reply(vq, head, in_s, nin, ih.unique, -EINVAL, NULL, 0); break;
        }
        struct fuse_mkdir_in *mi = (struct fuse_mkdir_in *)req;
        const char *name = (const char *)req + sizeof(*mi);
        char rel[PATH_MAX];
        int rc = join_rel(node->rel, name, rel, sizeof(rel));
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        int pfd = -1; char base[PATH_MAX];
        rc = vfs_parent_fd(rel, &pfd, base, sizeof(base));
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        if (mkdirat(pfd, base, (mode_t)(mi->mode & 07777)) != 0) rc = -errno;
        close(pfd);
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        struct stat st;
        rc = vfs_stat_rel(rel, &st);
        struct vfs_inode *child = inode_get_or_add(rel);
        if (rc != 0 || !child) { vfs_reply(vq, head, in_s, nin, ih.unique, rc ? rc : -ENOSPC, NULL, 0); break; }
        struct fuse_entry_out eo;
        memset(&eo, 0, sizeof(eo));
        eo.nodeid = child->nodeid; eo.generation = 1; eo.entry_valid = 1; eo.attr_valid = 1;
        fill_attr(&eo.attr, &st, child->nodeid);
        vfs_reply(vq, head, in_s, nin, ih.unique, 0, &eo, sizeof(eo));
        break;
    }
    case FUSE_UNLINK:
    case FUSE_RMDIR: {
        if (!node || !req) { vfs_reply(vq, head, in_s, nin, ih.unique, -ENOENT, NULL, 0); break; }
        char rel[PATH_MAX];
        int rc = join_rel(node->rel, (const char *)req, rel, sizeof(rel));
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        int pfd = -1; char base[PATH_MAX];
        rc = vfs_parent_fd(rel, &pfd, base, sizeof(base));
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        if (unlinkat(pfd, base, ih.opcode == FUSE_RMDIR ? AT_REMOVEDIR : 0) != 0) rc = -errno;
        close(pfd);
        vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0);
        break;
    }
    case FUSE_RENAME:
    case FUSE_RENAME2: {
        size_t hsz = (ih.opcode == FUSE_RENAME2) ? sizeof(struct fuse_rename2_in) : sizeof(struct fuse_rename_in);
        if (!node || !req || body_len <= hsz) { vfs_reply(vq, head, in_s, nin, ih.unique, -EINVAL, NULL, 0); break; }
        uint64_t newdir = *(uint64_t *)req;
        struct vfs_inode *nd = inode_find(newdir);
        if (!nd) { vfs_reply(vq, head, in_s, nin, ih.unique, -ENOENT, NULL, 0); break; }
        const char *oldn = (const char *)req + hsz;
        const char *newn = oldn + strlen(oldn) + 1;
        char orel[PATH_MAX], nrel[PATH_MAX];
        int rc = join_rel(node->rel, oldn, orel, sizeof(orel));
        if (rc == 0) rc = join_rel(nd->rel, newn, nrel, sizeof(nrel));
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        int opfd = -1, npfd = -1; char obase[PATH_MAX], nbase[PATH_MAX];
        rc = vfs_parent_fd(orel, &opfd, obase, sizeof(obase));
        if (rc == 0) rc = vfs_parent_fd(nrel, &npfd, nbase, sizeof(nbase));
        if (rc == 0 && renameat(opfd, obase, npfd, nbase) != 0) rc = -errno;
        if (opfd >= 0) close(opfd);
        if (npfd >= 0) close(npfd);
        vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0);
        break;
    }
    case FUSE_LINK: {
        if (!node || !req || body_len <= sizeof(struct fuse_link_in)) {
            vfs_reply(vq, head, in_s, nin, ih.unique, -EINVAL, NULL, 0); break;
        }
        struct fuse_link_in *li = (struct fuse_link_in *)req;
        struct vfs_inode *on = inode_find(li->oldnodeid);
        if (!on) { vfs_reply(vq, head, in_s, nin, ih.unique, -ENOENT, NULL, 0); break; }
        const char *newn = (const char *)req + sizeof(*li);
        char nrel[PATH_MAX];
        int rc = join_rel(node->rel, newn, nrel, sizeof(nrel));
        if (rc == 0) rc = x1e_vfs_link_beneath(g_root_fd, on->rel, nrel);
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        struct stat st;
        rc = vfs_stat_rel(nrel, &st);
        struct vfs_inode *child = inode_get_or_add(nrel);
        if (rc != 0 || !child) { vfs_reply(vq, head, in_s, nin, ih.unique, rc ? rc : -ENOSPC, NULL, 0); break; }
        struct fuse_entry_out eo;
        memset(&eo, 0, sizeof(eo));
        eo.nodeid = child->nodeid; eo.generation = 1; eo.entry_valid = 1; eo.attr_valid = 1;
        fill_attr(&eo.attr, &st, child->nodeid);
        vfs_reply(vq, head, in_s, nin, ih.unique, 0, &eo, sizeof(eo));
        break;
    }
    case FUSE_CREATE: {
        if (!node || !req || body_len <= sizeof(struct fuse_create_in)) {
            vfs_reply(vq, head, in_s, nin, ih.unique, -EINVAL, NULL, 0); break;
        }
        struct fuse_create_in *ci = (struct fuse_create_in *)req;
        const char *name = (const char *)req + sizeof(*ci);
        char rel[PATH_MAX];
        int rc = join_rel(node->rel, name, rel, sizeof(rel));
        if (rc != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0); break; }
        int fd = x1e_vfs_open_beneath(g_root_fd, rel, linux_oflags_to_host(ci->flags) | O_CREAT, (mode_t)(ci->mode & 07777));
        if (fd < 0) { vfs_reply(vq, head, in_s, nin, ih.unique, fd, NULL, 0); break; }
        struct stat st;
        if (fstat(fd, &st) != 0) { close(fd); vfs_reply(vq, head, in_s, nin, ih.unique, -errno, NULL, 0); break; }
        struct vfs_inode *child = inode_get_or_add(rel);
        uint64_t fh = 0;
        if (!child || alloc_handle(fd, NULL, child->nodeid, &fh) != 0) {
            close(fd); vfs_reply(vq, head, in_s, nin, ih.unique, -EMFILE, NULL, 0); break;
        }
        struct { struct fuse_entry_out e; struct fuse_open_out o; } resp;
        memset(&resp, 0, sizeof(resp));
        resp.e.nodeid = child->nodeid; resp.e.generation = 1; resp.e.entry_valid = 1; resp.e.attr_valid = 1;
        fill_attr(&resp.e.attr, &st, child->nodeid);
        resp.o.fh = fh;
        vfs_reply(vq, head, in_s, nin, ih.unique, 0, &resp, sizeof(resp));
        break;
    }
    case FUSE_OPEN: {
        if (!node || !req || body_len < sizeof(struct fuse_open_in)) {
            vfs_reply(vq, head, in_s, nin, ih.unique, -EINVAL, NULL, 0); break;
        }
        struct fuse_open_in *oi = (struct fuse_open_in *)req;
        int fd = x1e_vfs_open_beneath(g_root_fd, node->rel, linux_oflags_to_host(oi->flags), 0);
        if (fd < 0) { vfs_reply(vq, head, in_s, nin, ih.unique, fd, NULL, 0); break; }
        uint64_t fh = 0;
        if (alloc_handle(fd, NULL, node->nodeid, &fh) != 0) {
            close(fd); vfs_reply(vq, head, in_s, nin, ih.unique, -EMFILE, NULL, 0); break;
        }
        struct fuse_open_out oo = { .fh = fh, .open_flags = 0, .backing_id = 0 };
        vfs_reply(vq, head, in_s, nin, ih.unique, 0, &oo, sizeof(oo));
        break;
    }
    case FUSE_READ: {
        if (!req || body_len < sizeof(struct fuse_read_in)) {
            vfs_reply(vq, head, in_s, nin, ih.unique, -EINVAL, NULL, 0); break;
        }
        struct fuse_read_in *ri = (struct fuse_read_in *)req;
        if (ri->fh == 0 || ri->fh >= FUSE_MAX_HANDLES || !g_handles[ri->fh].used) {
            vfs_reply(vq, head, in_s, nin, ih.unique, -EBADF, NULL, 0); break;
        }
        uint32_t sz = ri->size;
        if (sz > 128 * 1024) sz = 128 * 1024;
        uint8_t *buf = (uint8_t *)malloc(sz);
        if (!buf) { vfs_reply(vq, head, in_s, nin, ih.unique, -ENOMEM, NULL, 0); break; }
        ssize_t n = pread(g_handles[ri->fh].fd, buf, sz, (off_t)ri->offset);
        if (n < 0) vfs_reply(vq, head, in_s, nin, ih.unique, -errno, NULL, 0);
        else vfs_reply(vq, head, in_s, nin, ih.unique, 0, buf, (size_t)n);
        free(buf);
        break;
    }
    case FUSE_WRITE: {
        if (!req || body_len < sizeof(struct fuse_write_in)) {
            vfs_reply(vq, head, in_s, nin, ih.unique, -EINVAL, NULL, 0); break;
        }
        struct fuse_write_in *wi = (struct fuse_write_in *)req;
        if (wi->fh == 0 || wi->fh >= FUSE_MAX_HANDLES || !g_handles[wi->fh].used) {
            vfs_reply(vq, head, in_s, nin, ih.unique, -EBADF, NULL, 0); break;
        }
        size_t avail = body_len - sizeof(*wi);
        uint32_t sz = (wi->size < avail) ? wi->size : (uint32_t)avail;
        ssize_t n = pwrite(g_handles[wi->fh].fd, req + sizeof(*wi), sz, (off_t)wi->offset);
        if (n < 0) vfs_reply(vq, head, in_s, nin, ih.unique, -errno, NULL, 0);
        else {
            struct fuse_write_out wo = { .size = (uint32_t)n, .padding = 0 };
            vfs_reply(vq, head, in_s, nin, ih.unique, 0, &wo, sizeof(wo));
        }
        break;
    }
    case FUSE_FLUSH:
    case FUSE_FSYNC:
    case FUSE_FSYNCDIR: {
        uint64_t fh = (body_len >= 8) ? *(uint64_t *)req : 0;
        int rc = 0;
        if (fh > 0 && fh < FUSE_MAX_HANDLES && g_handles[fh].used && g_handles[fh].fd >= 0) {
            if (ih.opcode != FUSE_FLUSH && fsync(g_handles[fh].fd) != 0) rc = -errno;
        }
        vfs_reply(vq, head, in_s, nin, ih.unique, rc, NULL, 0);
        break;
    }
    case FUSE_RELEASE:
    case FUSE_RELEASEDIR: {
        if (req && body_len >= sizeof(struct fuse_release_in)) {
            struct fuse_release_in *ri = (struct fuse_release_in *)req;
            if (ri->fh > 0 && ri->fh < FUSE_MAX_HANDLES && g_handles[ri->fh].used) {
                if (g_handles[ri->fh].dir) closedir(g_handles[ri->fh].dir);
                else if (g_handles[ri->fh].fd >= 0) close(g_handles[ri->fh].fd);
                g_handles[ri->fh].used = 0;
            }
        }
        vfs_reply(vq, head, in_s, nin, ih.unique, 0, NULL, 0);
        break;
    }
    case FUSE_OPENDIR: {
        if (!node) { vfs_reply(vq, head, in_s, nin, ih.unique, -ENOENT, NULL, 0); break; }
        int fd = node->rel[0] ? x1e_vfs_open_beneath(g_root_fd, node->rel, O_RDONLY | O_DIRECTORY, 0)
                              : dup(g_root_fd);
        if (fd < 0) { vfs_reply(vq, head, in_s, nin, ih.unique, fd, NULL, 0); break; }
        DIR *d = fdopendir(fd);
        if (!d) { close(fd); vfs_reply(vq, head, in_s, nin, ih.unique, -errno, NULL, 0); break; }
        uint64_t fh = 0;
        if (alloc_handle(dirfd(d), d, node->nodeid, &fh) != 0) {
            closedir(d); vfs_reply(vq, head, in_s, nin, ih.unique, -EMFILE, NULL, 0); break;
        }
        struct fuse_open_out oo = { .fh = fh, .open_flags = 0, .backing_id = 0 };
        vfs_reply(vq, head, in_s, nin, ih.unique, 0, &oo, sizeof(oo));
        break;
    }
    case FUSE_READDIR:
    case FUSE_READDIRPLUS: {
        if (!node || !req || body_len < sizeof(struct fuse_read_in)) {
            vfs_reply(vq, head, in_s, nin, ih.unique, -EINVAL, NULL, 0); break;
        }
        struct fuse_read_in *ri = (struct fuse_read_in *)req;
        if (ri->fh == 0 || ri->fh >= FUSE_MAX_HANDLES || !g_handles[ri->fh].used || !g_handles[ri->fh].dir) {
            vfs_reply(vq, head, in_s, nin, ih.unique, -EBADF, NULL, 0); break;
        }
        DIR *d = g_handles[ri->fh].dir;
        uint32_t maxsz = ri->size;
        if (maxsz > 64 * 1024) maxsz = 64 * 1024;
        uint8_t *out = (uint8_t *)malloc(maxsz);
        if (!out) { vfs_reply(vq, head, in_s, nin, ih.unique, -ENOMEM, NULL, 0); break; }
        size_t pos = 0;
        rewinddir(d);
        uint64_t idx = 0;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            idx++;
            if (idx <= ri->offset) continue;
            uint32_t nlen = (uint32_t)strlen(de->d_name);
            size_t esz = (ih.opcode == FUSE_READDIRPLUS)
                         ? ((sizeof(struct fuse_direntplus) + nlen + 7) & ~7ULL)
                         : ((sizeof(struct fuse_dirent) + nlen + 7) & ~7ULL);
            if (pos + esz > maxsz) break;
            if (ih.opcode == FUSE_READDIRPLUS) {
                struct fuse_direntplus *dp = (struct fuse_direntplus *)(out + pos);
                memset(dp, 0, esz);
                if (strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0) {
                    char crel[PATH_MAX];
                    struct stat st;
                    if (join_rel(node->rel, de->d_name, crel, sizeof(crel)) == 0 && vfs_stat_rel(crel, &st) == 0) {
                        struct vfs_inode *ci = inode_get_or_add(crel);
                        if (ci) {
                            dp->entry_out.nodeid = ci->nodeid;
                            dp->entry_out.generation = 1;
                            dp->entry_out.entry_valid = 1;
                            dp->entry_out.attr_valid = 1;
                            fill_attr(&dp->entry_out.attr, &st, ci->nodeid);
                        }
                    }
                }
                dp->dirent.ino = de->d_ino;
                dp->dirent.off = idx;
                dp->dirent.namelen = nlen;
                dp->dirent.type = de->d_type;
                memcpy(dp->dirent.name, de->d_name, nlen);
            } else {
                struct fuse_dirent *fdent = (struct fuse_dirent *)(out + pos);
                memset(fdent, 0, esz);
                fdent->ino = de->d_ino;
                fdent->off = idx;
                fdent->namelen = nlen;
                fdent->type = de->d_type;
                memcpy(fdent->name, de->d_name, nlen);
            }
            pos += esz;
        }
        vfs_reply(vq, head, in_s, nin, ih.unique, 0, out, pos);
        free(out);
        break;
    }
    case FUSE_STATFS: {
        struct statvfs sv;
        if (fstatvfs(g_root_fd, &sv) != 0) { vfs_reply(vq, head, in_s, nin, ih.unique, -errno, NULL, 0); break; }
        struct fuse_kstatfs ks;
        memset(&ks, 0, sizeof(ks));
        ks.blocks = sv.f_blocks; ks.bfree = sv.f_bfree; ks.bavail = sv.f_bavail;
        ks.files = sv.f_files; ks.ffree = sv.f_ffree;
        ks.bsize = (uint32_t)sv.f_bsize; ks.namelen = (uint32_t)sv.f_namemax; ks.frsize = (uint32_t)sv.f_frsize;
        vfs_reply(vq, head, in_s, nin, ih.unique, 0, &ks, sizeof(ks));
        break;
    }
    default:
        vfs_reply(vq, head, in_s, nin, ih.unique, -ENOSYS, NULL, 0);
        break;
    }
    free(req);
}

int p5_vfs_init(const char *share_dir) {
    if (!realpath(share_dir, g_root_path)) return -errno;
    g_root_fd = open(g_root_path, O_RDONLY | O_DIRECTORY);
    if (g_root_fd < 0) return -errno;
    memset(g_inodes, 0, sizeof(g_inodes));
    memset(g_handles, 0, sizeof(g_handles));
    g_inodes[0].used = 1;
    g_inodes[0].nodeid = FUSE_ROOT_ID;
    g_inodes[0].rel[0] = 0;
    g_next_nid = 2;

    memset(&g_vfs_dev, 0, sizeof(g_vfs_dev));
    g_vfs_dev.device_id = 26; /* virtio-fs */
    g_vfs_dev.spi_intid = P5_VFS_IRQ;
    g_vfs_dev.dev_features = (1ULL << 32); /* VIRTIO_F_VERSION_1 */
    g_vfs_dev.nqueues = 2; /* 0=hiprio, 1=request */
    g_vfs_dev.q[0].max_num = 64;
    g_vfs_dev.q[1].max_num = 128;
    return 0;
}

void p5_vfs_close(void) {
    pthread_mutex_lock(&g_vfs_mu);
    for (int i = 1; i < FUSE_MAX_HANDLES; i++) {
        if (g_handles[i].used) {
            if (g_handles[i].dir) closedir(g_handles[i].dir);
            else if (g_handles[i].fd >= 0) close(g_handles[i].fd);
            g_handles[i].used = 0;
        }
    }
    if (g_root_fd >= 0) { close(g_root_fd); g_root_fd = -1; }
    pthread_mutex_unlock(&g_vfs_mu);
}

uint64_t p5_vfs_mmio_read(uint64_t off) {
    pthread_mutex_lock(&g_vfs_mu);
    int handled = 0;
    uint64_t v = p5_vdev_common_read(&g_vfs_dev, off, &handled);
    if (!handled && off >= 0x100 && off < 0x128) {
        uint8_t cfg[40];
        memset(cfg, 0, sizeof(cfg));
        memcpy(cfg, "hostshare", 9);
        uint32_t nq = 1;
        memcpy(cfg + 36, &nq, 4);
        size_t o = (size_t)(off - 0x100);
        uint32_t val = 0;
        if (o + 4 <= sizeof(cfg)) memcpy(&val, cfg + o, 4);
        v = val;
    }
    pthread_mutex_unlock(&g_vfs_mu);
    return v;
}

void p5_vfs_mmio_write(uint64_t off, uint64_t val) {
    pthread_mutex_lock(&g_vfs_mu);
    uint32_t nq = UINT32_MAX;
    p5_vdev_common_write(&g_vfs_dev, off, val, &nq);
    if (nq == 0 || nq == 1) {
        uint16_t head = 0;
        while (p5_vq_pop(&g_vfs_dev.q[nq], &head)) {
            vfs_handle_req(&g_vfs_dev.q[nq], head);
        }
    }
    pthread_mutex_unlock(&g_vfs_mu);
}
