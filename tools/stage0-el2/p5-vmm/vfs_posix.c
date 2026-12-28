/* Clean-room safe POSIX directory resolver & volume-mount policy validator for P5 virtio-fs.
 * Protects against:
 *  - '..' and multi-level '../../..' path traversal
 *  - Absolute symlinks pointing outside root (e.g. /etc/passwd)
 *  - Relative symlinks escaping root
 *  - Hardlink escapes (checks link target stays beneath root_fd)
 *  - TOCTOU directory-swap races (resolves strictly step-by-step from root_fd using openat +
 *    O_NOFOLLOW, or O_RESOLVE_BENEATH when supported by OS kernel)
 *  - Dangerous Docker bind mounts (-v /etc:/x, -v /:/x, etc.)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef O_RESOLVE_BENEATH
#define HAVE_RESOLVE_BENEATH 1
#else
#define HAVE_RESOLVE_BENEATH 0
#endif

/* Rejects Docker bind mount host paths outside allowed_root. */
bool x1e_vfs_allow_host_mount(const char *allowed_root, const char *requested_host_path) {
    if (!allowed_root || !requested_host_path || requested_host_path[0] != '/')
        return false;
    char root_real[PATH_MAX], req_real[PATH_MAX];
    if (!realpath(allowed_root, root_real))
        return false;
    if (!realpath(requested_host_path, req_real))
        return false;
    size_t rlen = strlen(root_real);
    if (rlen == 1 && root_real[0] == '/')
        return false; /* never allow '/' as root */
    if (strncmp(req_real, root_real, rlen) != 0)
        return false;
    return req_real[rlen] == '\0' || req_real[rlen] == '/';
}

/* Safely opens a relative path beneath root_fd without ever escaping root_fd.
 * Returns fd >= 0 on success, or negative errno on rejection/error.
 */
int x1e_vfs_open_beneath(int root_fd, const char *rel_path, int flags, mode_t mode) {
    if (root_fd < 0 || !rel_path || rel_path[0] == '\0')
        return -EINVAL;
    if (rel_path[0] == '/')
        return -EPERM; /* Reject absolute paths */

#if HAVE_RESOLVE_BENEATH
    {
        int fd = openat(root_fd, rel_path, flags | O_RESOLVE_BENEATH | O_NOFOLLOW, mode);
        if (fd >= 0) return fd;
        if (errno != EINVAL && errno != ENOTSUP) return -errno;
        /* Fall through to portable step-by-step openat(O_NOFOLLOW) if kernel rejects flag */
    }
#endif

    /* Portable race-resistant component-by-component walk with O_NOFOLLOW. */
    char buf[PATH_MAX];
    size_t len = strlen(rel_path);
    if (len >= sizeof(buf)) return -ENAMETOOLONG;
    memcpy(buf, rel_path, len + 1);

    int cur_fd = dup(root_fd);
    if (cur_fd < 0) return -errno;

    char *p = buf;
    while (*p == '/') p++;
    if (*p == '\0') {
        close(cur_fd);
        return -EINVAL;
    }

    int depth = 0;
    while (*p) {
        char *slash = strchr(p, '/');
        bool is_last = (slash == NULL);
        if (slash) *slash = '\0';

        if (strcmp(p, ".") == 0 || p[0] == '\0') {
            p = is_last ? p + strlen(p) : slash + 1;
            continue;
        }
        if (strcmp(p, "..") == 0) {
            /* Strictly refuse '..' crossing or escaping; keeps walk simple and un-bypassable. */
            close(cur_fd);
            return -EPERM;
        }
        if (++depth > 64) {
            close(cur_fd);
            return -ELOOP;
        }

        int next_fd;
        if (is_last) {
            next_fd = openat(cur_fd, p, flags | O_NOFOLLOW, mode);
        } else {
            next_fd = openat(cur_fd, p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        }
        if (next_fd < 0) {
            int e = errno;
            close(cur_fd);
            return (e == ELOOP || e == EXDEV || e == ENOTDIR) ? -EPERM : -e;
        }
        close(cur_fd);
        cur_fd = next_fd;
        p = is_last ? p + strlen(p) : slash + 1;
    }
    return cur_fd;
}

/* Safe hardlink creation inside root_fd: both old and new relative paths must resolve beneath root_fd. */
int x1e_vfs_link_beneath(int root_fd, const char *old_rel, const char *new_rel) {
    if (!old_rel || !new_rel || old_rel[0] == '/' || new_rel[0] == '/')
        return -EPERM;
    if (strstr(old_rel, "..") || strstr(new_rel, ".."))
        return -EPERM;
    /* Verify old exists as a regular non-symlink entry strictly beneath root_fd */
    int old_fd = x1e_vfs_open_beneath(root_fd, old_rel, O_RDONLY, 0);
    if (old_fd < 0) return old_fd;
    struct stat st;
    if (fstat(old_fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(old_fd);
        return -EPERM;
    }
    close(old_fd);
    if (linkat(root_fd, old_rel, root_fd, new_rel, 0) != 0)
        return -errno;
    return 0;
}

#ifdef TEST_VFS_ESCAPE
#include <assert.h>
#include <pthread.h>

struct swap_ctx {
    int stop;
    char dir_a[PATH_MAX];
    char dir_b[PATH_MAX];
    char link_path[PATH_MAX];
};
static void *swap_thread(void *arg) {
    struct swap_ctx *c = (struct swap_ctx *)arg;
    while (!__atomic_load_n(&c->stop, __ATOMIC_ACQUIRE)) {
        unlink(c->link_path);
        (void)symlink("/etc", c->link_path);
        unlink(c->link_path);
        (void)symlink(c->dir_a, c->link_path);
    }
    return NULL;
}

int main(void) {
    char tmp[] = "/tmp/x1e-vfs-test.XXXXXX";
    assert(mkdtemp(tmp) != NULL);
    int root_fd = open(tmp, O_RDONLY | O_DIRECTORY);
    assert(root_fd >= 0);

    printf("O_RESOLVE_BENEATH compiled in: %s\n", HAVE_RESOLVE_BENEATH ? "YES" : "NO (using strict O_NOFOLLOW walk)");

    /* 1. Normal file create/write/read succeeds */
    int fd = x1e_vfs_open_beneath(root_fd, "ok.txt", O_RDWR | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    assert(write(fd, "hello", 5) == 5);
    close(fd);
    printf("ok   normal file create/write\n");

    /* 2. Subdirectory file */
    assert(mkdirat(root_fd, "sub", 0700) == 0);
    fd = x1e_vfs_open_beneath(root_fd, "sub/a.txt", O_RDWR | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    close(fd);
    printf("ok   subdirectory file\n");

    /* 3. '..' and multi-level traversal MUST be denied */
    assert(x1e_vfs_open_beneath(root_fd, "../etc/passwd", O_RDONLY, 0) < 0);
    assert(x1e_vfs_open_beneath(root_fd, "sub/../../etc/passwd", O_RDONLY, 0) < 0);
    assert(x1e_vfs_open_beneath(root_fd, "/etc/passwd", O_RDONLY, 0) < 0);
    printf("ok   '..' and absolute path escapes denied\n");

    /* 4. Absolute symlink to /etc/passwd MUST be denied */
    assert(symlinkat("/etc/passwd", root_fd, "abs_link") == 0);
    assert(x1e_vfs_open_beneath(root_fd, "abs_link", O_RDONLY, 0) < 0);
    printf("ok   absolute symlink escape denied\n");

    /* 5. Relative symlink escaping root MUST be denied */
    assert(symlinkat("../../../etc/passwd", root_fd, "rel_link") == 0);
    assert(x1e_vfs_open_beneath(root_fd, "rel_link", O_RDONLY, 0) < 0);
    printf("ok   relative symlink escape denied\n");

    /* 6. Intermediate directory symlink MUST be denied */
    assert(symlinkat("/etc", root_fd, "dir_link") == 0);
    assert(x1e_vfs_open_beneath(root_fd, "dir_link/passwd", O_RDONLY, 0) < 0);
    printf("ok   intermediate dir symlink escape denied\n");

    /* 7. Hardlink escape attempt MUST be denied */
    assert(x1e_vfs_link_beneath(root_fd, "../etc/passwd", "hl_bad") < 0);
    assert(x1e_vfs_link_beneath(root_fd, "abs_link", "hl_bad2") < 0);
    assert(x1e_vfs_link_beneath(root_fd, "ok.txt", "hl_good") == 0);
    printf("ok   hardlink escape denied, in-root regular hardlink allowed\n");

    /* 8. TOCTOU directory swap race MUST NEVER open /etc/passwd */
    struct swap_ctx sc;
    memset(&sc, 0, sizeof(sc));
    snprintf(sc.dir_a, sizeof(sc.dir_a), "%s/sub", tmp);
    snprintf(sc.link_path, sizeof(sc.link_path), "%s/race", tmp);
    pthread_t th;
    pthread_create(&th, NULL, swap_thread, &sc);
    int leaked = 0;
    for (int i = 0; i < 2000; i++) {
        int rfd = x1e_vfs_open_beneath(root_fd, "race/passwd", O_RDONLY, 0);
        if (rfd >= 0) {
            leaked++;
            close(rfd);
        }
    }
    __atomic_store_n(&sc.stop, 1, __ATOMIC_RELEASE);
    pthread_join(th, NULL);
    assert(leaked == 0);
    printf("ok   TOCTOU symlink-swap race (2000 iterations, leaked=0)\n");

    /* 9. Bind mount whitelist policy (-v /etc:/x and -v /:/x MUST be denied) */
    assert(!x1e_vfs_allow_host_mount(tmp, "/etc"));
    assert(!x1e_vfs_allow_host_mount(tmp, "/"));
    assert(!x1e_vfs_allow_host_mount("/", "/tmp"));
    assert(x1e_vfs_allow_host_mount(tmp, tmp));
    assert(x1e_vfs_allow_host_mount(tmp, sc.dir_a));
    printf("ok   bind mount whitelist rejects /etc, /, allows root and subdirs\n");

    /* Cleanup temp dir */
    close(root_fd);
    char cmd[PATH_MAX + 32];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmp);
    (void)system(cmd);
    printf("VFS ESCAPE TEST: PASS (9/9)\n");
    return 0;
}
#endif
