/* Static ARM64 Linux /init for Stage D3:
 *  - Persistent virtio-blk (/dev/vda) formatted as ext4 and mounted at /var/lib/docker:
 *      Phase 1 (unformatted): mke2fs -t ext4, mount, write 1 MiB checksummed persist file + fsync,
 *                             docker load /image.tar, listen AF_VSOCK, print "V3D3 PHASE1 READY".
 *      Phase 2 (after reboot): mount WITHOUT reformatting, verify 1 MiB persist file, start dockerd
 *                              WITHOUT docker load (proves image survived reboot), print "V3D3 DOCKERD READY".
 *  - Shared host directory over virtio-fs (tag="hostshare") mounted at /mnt/host.
 *  - Handles POST /_x1e_reboot (RB_AUTOBOOT) and POST /_x1e_poweroff (RB_POWER_OFF) cleanly.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/vm_sockets.h>
#include <net/if.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile int g_stop_action = 0; /* 0 = running, 1 = poweroff, 2 = reboot */

static inline uint8_t persist_pattern(uint32_t i) {
    return (uint8_t)((i * 41U + (i >> 10) + 0x73U) & 0xFFU);
}

static void ensure_dir(const char *p, mode_t m) { (void)mkdir(p, m); }

static int mount_fs_rc(const char *src, const char *dst, const char *type, unsigned long flags, const char *data) {
    ensure_dir(dst, 0755);
    if (mount(src, dst, type, flags, data) != 0 && errno != EBUSY) {
        printf("V3D3: mount %s (%s) failed: %s\n", dst, type, strerror(errno));
        fflush(stdout);
        return -1;
    }
    return 0;
}

static void write_file_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) { (void)write(fd, val, strlen(val)); close(fd); }
}

static int set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return -1;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void setup_loopback(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "lo", IFNAMSIZ - 1);
    struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
    sin->sin_family = AF_INET;
    sin->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    (void)ioctl(fd, SIOCSIFADDR, &ifr);
    sin->sin_addr.s_addr = htonl(0xFF000000U);
    (void)ioctl(fd, SIOCSIFNETMASK, &ifr);
    if (ioctl(fd, SIOCGIFFLAGS, &ifr) == 0) {
        ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
        (void)ioctl(fd, SIOCSIFFLAGS, &ifr);
    }
    close(fd);
}

static int load_module(const char *path, int required) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (required) {
            printf("V3D3: missing required module %s: %s\n", path, strerror(errno));
            fflush(stdout);
        }
        return -1;
    }
    long rc = syscall(SYS_finit_module, fd, "", 0);
    int saved = errno;
    close(fd);
    if (rc != 0 && saved != EEXIST) {
        printf("V3D3: finit_module %s failed: %s\n", path, strerror(saved));
        fflush(stdout);
        return -1;
    }
    return 0;
}

static int wait_file(const char *path, int timeout_ms, pid_t pid) {
    struct stat st;
    for (int i = 0; i < timeout_ms / 50; i++) {
        if (stat(path, &st) == 0) return 0;
        if (pid > 0) {
            int status = 0;
            if (waitpid(pid, &status, WNOHANG) == pid) return -2;
        }
        usleep(50000);
    }
    return -1;
}

static int check_ext4_magic(const char *dev) {
    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    uint8_t magic[2] = {0, 0};
    ssize_t n = pread(fd, magic, 2, 1024 + 56);
    close(fd);
    if (n != 2) return 0;
    return (magic[0] == 0x53 && magic[1] == 0xEF) ? 1 : 0;
}

static int write_persist_file(const char *path) {
    const uint32_t total = 1024U * 1024U;
    uint8_t buf[4096];
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    for (uint32_t off = 0; off < total; off += 4096U) {
        for (uint32_t k = 0; k < 4096U; k++) buf[k] = persist_pattern(off + k);
        uint32_t done = 0;
        while (done < 4096U) {
            ssize_t n = write(fd, buf + done, 4096U - done);
            if (n <= 0) { close(fd); return -1; }
            done += (uint32_t)n;
        }
    }
    int rc = fsync(fd);
    close(fd);
    return rc;
}

static int verify_persist_file(const char *path) {
    const uint32_t total = 1024U * 1024U;
    uint8_t buf[4096];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    for (uint32_t off = 0; off < total; off += 4096U) {
        uint32_t done = 0;
        while (done < 4096U) {
            ssize_t n = read(fd, buf + done, 4096U - done);
            if (n <= 0) { close(fd); return -2; }
            done += (uint32_t)n;
        }
        for (uint32_t k = 0; k < 4096U; k++) {
            if (buf[k] != persist_pattern(off + k)) { close(fd); return -3; }
        }
    }
    close(fd);
    return 0;
}

static pid_t spawn_daemon(char *const argv[], const char *logfile) {
    pid_t pid = fork();
    if (pid == 0) {
        int lf = open(logfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (lf >= 0) { dup2(lf, STDOUT_FILENO); dup2(lf, STDERR_FILENO); close(lf); }
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { dup2(dn, STDIN_FILENO); close(dn); }
        char *const envp[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/root", "XDG_RUNTIME_DIR=/run", NULL };
        execve(argv[0], argv, envp);
        _exit(127);
    }
    return pid;
}

static int run_cmd(char *const argv[]) {
    pid_t pid = fork();
    if (pid == 0) {
        char *const envp[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/root", "XDG_RUNTIME_DIR=/run", NULL };
        execve(argv[0], argv, envp);
        _exit(127);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* ---- epoll concurrent proxy ---- */
#define MAX_PAIRS 64
#define PBUF_SZ   65536U
#define PBUF_MASK (PBUF_SZ - 1U)

enum pair_kind {
    PK_FREE = 0,
    PK_DOCKER = 1,
    PK_TCP = 2,
    PK_ECHO_XOR = 3,
};

struct proxy_pair {
    enum pair_kind kind;
    int vfd;
    int bfd;
    int b_connecting;
    int first_checked;
    int v_eof;
    int b_eof;
    int v_shut_wr;
    int b_shut_wr;
    uint32_t v2b_head, v2b_tail;
    uint32_t b2v_head, b2v_tail;
    uint8_t v2b[PBUF_SZ];
    uint8_t b2v[PBUF_SZ];
};

static struct proxy_pair g_pairs[MAX_PAIRS];
static int g_ep = -1;

struct listener {
    uint32_t port;
    enum pair_kind kind;
    int fd;
};
static struct listener g_listeners[4];

struct ep_tag {
    int is_listener;
    int idx;
    int is_backend;
};
static struct ep_tag g_ltags[4];
static struct ep_tag g_vtags[MAX_PAIRS];
static struct ep_tag g_btags[MAX_PAIRS];

static void ep_update_fd(int fd, uint32_t events, struct ep_tag *tag) {
    if (fd < 0) return;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = events;
    ev.data.ptr = tag;
    if (events == 0) (void)epoll_ctl(g_ep, EPOLL_CTL_DEL, fd, NULL);
    else if (epoll_ctl(g_ep, EPOLL_CTL_MOD, fd, &ev) != 0) (void)epoll_ctl(g_ep, EPOLL_CTL_ADD, fd, &ev);
}

static void pair_close(struct proxy_pair *p) {
    if (p->vfd >= 0) { (void)epoll_ctl(g_ep, EPOLL_CTL_DEL, p->vfd, NULL); close(p->vfd); p->vfd = -1; }
    if (p->bfd >= 0) { (void)epoll_ctl(g_ep, EPOLL_CTL_DEL, p->bfd, NULL); close(p->bfd); p->bfd = -1; }
    p->kind = PK_FREE;
}

static void pair_sync_events(int idx) {
    struct proxy_pair *p = &g_pairs[idx];
    if (p->kind == PK_FREE) return;

    if (p->kind == PK_ECHO_XOR) {
        uint32_t vev = 0;
        if (!p->v_eof && (p->b2v_head - p->b2v_tail) < PBUF_SZ) vev |= EPOLLIN;
        if (p->b2v_head > p->b2v_tail) vev |= EPOLLOUT;
        if (vev) ep_update_fd(p->vfd, vev | EPOLLRDHUP, &g_vtags[idx]);
        if (p->v_eof && p->b2v_head == p->b2v_tail) {
            if (!p->v_shut_wr) { (void)shutdown(p->vfd, SHUT_WR); p->v_shut_wr = 1; }
            pair_close(p);
        }
        return;
    }

    if (!p->b_connecting && p->v_eof && p->v2b_head == p->v2b_tail && !p->b_shut_wr && p->bfd >= 0) {
        (void)shutdown(p->bfd, SHUT_WR);
        p->b_shut_wr = 1;
    }
    if (p->b_eof && p->b2v_head == p->b2v_tail && !p->v_shut_wr && p->vfd >= 0) {
        (void)shutdown(p->vfd, SHUT_WR);
        p->v_shut_wr = 1;
    }
    if (p->v_shut_wr && p->b_shut_wr && p->v2b_head == p->v2b_tail && p->b2v_head == p->b2v_tail) {
        pair_close(p);
        return;
    }
    if (p->v_shut_wr && p->b_eof && p->v_eof && p->v2b_head == p->v2b_tail && p->b2v_head == p->b2v_tail) {
        pair_close(p);
        return;
    }

    uint32_t vev = 0, bev = 0;
    if (!p->v_eof && (p->v2b_head - p->v2b_tail) < PBUF_SZ) vev |= EPOLLIN;
    if (p->b2v_head > p->b2v_tail) vev |= EPOLLOUT;
    if (p->b_connecting) bev |= EPOLLOUT;
    else {
        if (!p->b_eof && (p->b2v_head - p->b2v_tail) < PBUF_SZ) bev |= EPOLLIN;
        if (p->v2b_head > p->v2b_tail) bev |= EPOLLOUT;
    }
    ep_update_fd(p->vfd, vev ? (vev | EPOLLRDHUP) : EPOLLRDHUP, &g_vtags[idx]);
    if (p->bfd >= 0) ep_update_fd(p->bfd, bev ? (bev | EPOLLRDHUP) : EPOLLRDHUP, &g_btags[idx]);
}

static int open_docker_sock_nb(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un su;
    memset(&su, 0, sizeof(su));
    su.sun_family = AF_UNIX;
    strncpy(su.sun_path, "/run/docker.sock", sizeof(su.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&su, sizeof(su)) != 0 && errno != EINPROGRESS) { close(fd); return -1; }
    return fd;
}

static int open_local_tcp_nb(uint16_t port, int *connecting) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc == 0) { *connecting = 0; return fd; }
    if (errno == EINPROGRESS) { *connecting = 1; return fd; }
    close(fd);
    return -1;
}

static void accept_vsock(int lidx) {
    struct listener *lst = &g_listeners[lidx];
    for (;;) {
        int vfd = accept4(lst->fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (vfd < 0) break;
        int slot = -1;
        for (int i = 0; i < MAX_PAIRS; i++) if (g_pairs[i].kind == PK_FREE) { slot = i; break; }
        if (slot < 0) { close(vfd); continue; }
        struct proxy_pair *p = &g_pairs[slot];
        memset(p, 0, sizeof(*p));
        p->vfd = vfd;
        p->bfd = -1;
        p->kind = lst->kind;
        if (lst->kind == PK_DOCKER) p->first_checked = 0;
        else if (lst->kind == PK_TCP) {
            int conn = 0;
            p->bfd = open_local_tcp_nb((uint16_t)lst->port, &conn);
            if (p->bfd < 0) { close(vfd); p->kind = PK_FREE; continue; }
            p->b_connecting = conn;
            p->first_checked = 1;
        } else p->first_checked = 1;
        pair_sync_events(slot);
    }
}

static void handle_pair_io(int idx, int is_backend, uint32_t events) {
    struct proxy_pair *p = &g_pairs[idx];
    if (p->kind == PK_FREE) return;
    if (events & EPOLLERR) { pair_close(p); return; }

    if (p->kind == PK_ECHO_XOR) {
        uint8_t tmp[16384];
        if (!p->v_eof && (events & (EPOLLIN | EPOLLRDHUP | EPOLLHUP))) {
            while ((p->b2v_head - p->b2v_tail) < PBUF_SZ) {
                uint32_t avail = PBUF_SZ - (p->b2v_head - p->b2v_tail);
                if (avail > sizeof(tmp)) avail = (uint32_t)sizeof(tmp);
                ssize_t n = read(p->vfd, tmp, avail);
                if (n > 0) {
                    for (ssize_t k = 0; k < n; k++)
                        p->b2v[(p->b2v_head + (uint32_t)k) & PBUF_MASK] = (uint8_t)(tmp[k] ^ 0xA5U);
                    p->b2v_head += (uint32_t)n;
                } else if (n == 0) { p->v_eof = 1; break; }
                else if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                else { pair_close(p); return; }
            }
        }
        while (p->b2v_head > p->b2v_tail) {
            uint32_t tidx = p->b2v_tail & PBUF_MASK;
            uint32_t chunk = p->b2v_head - p->b2v_tail;
            if (chunk > PBUF_SZ - tidx) chunk = PBUF_SZ - tidx;
            ssize_t n = write(p->vfd, p->b2v + tidx, chunk);
            if (n > 0) p->b2v_tail += (uint32_t)n;
            else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            else { pair_close(p); return; }
        }
        pair_sync_events(idx);
        return;
    }

    if (is_backend && p->b_connecting && (events & (EPOLLOUT | EPOLLHUP))) {
        int so_err = 0;
        socklen_t sl = sizeof(so_err);
        if (getsockopt(p->bfd, SOL_SOCKET, SO_ERROR, &so_err, &sl) != 0 || so_err != 0) { pair_close(p); return; }
        p->b_connecting = 0;
    }

    if (!is_backend && !p->v_eof && (events & (EPOLLIN | EPOLLRDHUP | EPOLLHUP))) {
        while ((p->v2b_head - p->v2b_tail) < PBUF_SZ) {
            uint32_t hidx = p->v2b_head & PBUF_MASK;
            uint32_t avail = PBUF_SZ - (p->v2b_head - p->v2b_tail);
            if (avail > PBUF_SZ - hidx) avail = PBUF_SZ - hidx;
            ssize_t n = read(p->vfd, p->v2b + hidx, avail);
            if (n > 0) {
                p->v2b_head += (uint32_t)n;
                if (!p->first_checked && p->kind == PK_DOCKER) {
                    p->first_checked = 1;
                    char head[64];
                    uint32_t copy = p->v2b_head - p->v2b_tail;
                    if (copy > sizeof(head) - 1) copy = (uint32_t)sizeof(head) - 1;
                    for (uint32_t k = 0; k < copy; k++) head[k] = (char)p->v2b[(p->v2b_tail + k) & PBUF_MASK];
                    head[copy] = 0;
                    if (strstr(head, "POST /_x1e_poweroff") != NULL) {
                        const char *resp = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nOK";
                        (void)write(p->vfd, resp, strlen(resp));
                        pair_close(p);
                        g_stop_action = 1;
                        return;
                    }
                    if (strstr(head, "POST /_x1e_reboot") != NULL) {
                        const char *resp = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nOK";
                        (void)write(p->vfd, resp, strlen(resp));
                        pair_close(p);
                        g_stop_action = 2;
                        return;
                    }
                    p->bfd = open_docker_sock_nb();
                    if (p->bfd < 0) {
                        const char *resp = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                        (void)write(p->vfd, resp, strlen(resp));
                        pair_close(p);
                        return;
                    }
                }
            } else if (n == 0) { p->v_eof = 1; break; }
            else if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            else { pair_close(p); return; }
        }
    }

    if (is_backend && !p->b_connecting && !p->b_eof && p->bfd >= 0 && (events & (EPOLLIN | EPOLLRDHUP | EPOLLHUP))) {
        while ((p->b2v_head - p->b2v_tail) < PBUF_SZ) {
            uint32_t hidx = p->b2v_head & PBUF_MASK;
            uint32_t avail = PBUF_SZ - (p->b2v_head - p->b2v_tail);
            if (avail > PBUF_SZ - hidx) avail = PBUF_SZ - hidx;
            ssize_t n = read(p->bfd, p->b2v + hidx, avail);
            if (n > 0) p->b2v_head += (uint32_t)n;
            else if (n == 0) { p->b_eof = 1; break; }
            else if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            else { pair_close(p); return; }
        }
    }

    while (!p->b_connecting && p->bfd >= 0 && p->v2b_head > p->v2b_tail) {
        uint32_t tidx = p->v2b_tail & PBUF_MASK;
        uint32_t chunk = p->v2b_head - p->v2b_tail;
        if (chunk > PBUF_SZ - tidx) chunk = PBUF_SZ - tidx;
        ssize_t n = write(p->bfd, p->v2b + tidx, chunk);
        if (n > 0) p->v2b_tail += (uint32_t)n;
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        else { pair_close(p); return; }
    }

    while (p->vfd >= 0 && p->b2v_head > p->b2v_tail) {
        uint32_t tidx = p->b2v_tail & PBUF_MASK;
        uint32_t chunk = p->b2v_head - p->b2v_tail;
        if (chunk > PBUF_SZ - tidx) chunk = PBUF_SZ - tidx;
        ssize_t n = write(p->vfd, p->b2v + tidx, chunk);
        if (n > 0) p->b2v_tail += (uint32_t)n;
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        else { pair_close(p); return; }
    }

    pair_sync_events(idx);
}

static int add_vsock_listener(int slot, uint32_t port, enum pair_kind kind) {
    int fd = socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    (void)set_nonblock(fd);
    struct sockaddr_vm svm;
    memset(&svm, 0, sizeof(svm));
    svm.svm_family = AF_VSOCK;
    svm.svm_cid = VMADDR_CID_ANY;
    svm.svm_port = port;
    if (bind(fd, (struct sockaddr *)&svm, sizeof(svm)) != 0 || listen(fd, 32) != 0) { close(fd); return -1; }
    g_listeners[slot].port = port;
    g_listeners[slot].kind = kind;
    g_listeners[slot].fd = fd;
    g_ltags[slot].is_listener = 1;
    g_ltags[slot].idx = slot;
    g_ltags[slot].is_backend = 0;
    struct epoll_event ev = { .events = EPOLLIN, .data = { .ptr = &g_ltags[slot] } };
    if (epoll_ctl(g_ep, EPOLL_CTL_ADD, fd, &ev) != 0) { close(fd); return -1; }
    return 0;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    mount_fs_rc("proc", "/proc", "proc", 0, NULL);
    mount_fs_rc("sysfs", "/sys", "sysfs", 0, NULL);
    mount_fs_rc("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mount_fs_rc("devpts", "/dev/pts", "devpts", 0, "newinstance,ptmxmode=0666,mode=0620");
    mount_fs_rc("tmpfs", "/dev/shm", "tmpfs", 0, "mode=1777,size=32m");
    mount_fs_rc("tmpfs", "/tmp", "tmpfs", 0, "mode=1777,size=64m");
    mount_fs_rc("tmpfs", "/run", "tmpfs", 0, "mode=0755,size=32m");
    mount_fs_rc("tmpfs", "/var/lib/containerd", "tmpfs", 0, "mode=0711,size=64m");
    mount_fs_rc("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL);
    ensure_dir("/run/containerd", 0755);
    ensure_dir("/run/docker", 0755);
    ensure_dir("/var/run", 0755);
    ensure_dir("/var/lib/docker", 0711);
    ensure_dir("/mnt", 0755);
    ensure_dir("/mnt/host", 0755);
    (void)symlink("/run/docker.sock", "/var/run/docker.sock");
    (void)symlink("/run/containerd/containerd.sock", "/run/containerd/containerd.sock");
    ensure_dir("/root", 0700);
    (void)symlink("/proc/self/fd", "/dev/fd");
    (void)symlink("/dev/pts/ptmx", "/dev/ptmx");

    struct utsname u;
    memset(&u, 0, sizeof(u));
    (void)uname(&u);
    printf("V3D3: Linux up! %s %s %s, cpus=%ld\n", u.sysname, u.release, u.machine, sysconf(_SC_NPROCESSORS_ONLN));
    fflush(stdout);

    setup_loopback();
    write_file_str("/proc/sys/net/ipv4/ip_forward", "1\n");

    if (access("/usr/bin/docker-proxy", X_OK) != 0 || access("/usr/bin/mke2fs", X_OK) != 0) {
        printf("V3D3: missing docker-proxy or mke2fs\n");
        fflush(stdout);
        goto end;
    }

    int ok = (load_module("/lib/modules/overlay.ko", 1) == 0);
    ok = ok && (load_module("/lib/modules/veth.ko", 1) == 0);
    ok = ok && (load_module("/lib/modules/llc.ko", 1) == 0);
    ok = ok && (load_module("/lib/modules/stp.ko", 1) == 0);
    ok = ok && (load_module("/lib/modules/bridge.ko", 1) == 0);
    ok = ok && (load_module("/lib/modules/vsock.ko", 1) == 0);
    ok = ok && (load_module("/lib/modules/vmw_vsock_virtio_transport_common.ko", 1) == 0);
    ok = ok && (load_module("/lib/modules/vmw_vsock_virtio_transport.ko", 1) == 0);
    ok = ok && (load_module("/lib/modules/virtiofs.ko", 1) == 0);
    if (!ok) {
        printf("V3D3: failed to load required modules\n");
        fflush(stdout);
        goto end;
    }

    /* Wait for virtio-blk /dev/vda. */
    if (wait_file("/dev/vda", 10000, -1) != 0) {
        printf("V3D3: /dev/vda missing\n");
        fflush(stdout);
        goto end;
    }

    int formatted = check_ext4_magic("/dev/vda");
    int phase2 = (formatted == 1);
    if (!phase2) {
        printf("V3D3: formatting /dev/vda as ext4...\n");
        fflush(stdout);
        char *const mk_argv[] = { "/usr/bin/mke2fs", "-t", "ext4", "-F", "-q", "/dev/vda", NULL };
        if (run_cmd(mk_argv) != 0) {
            printf("V3D3: mke2fs failed\n");
            fflush(stdout);
            goto end;
        }
    } else {
        printf("V3D3: detected existing ext4 on /dev/vda (phase 2, no reformat)\n");
        fflush(stdout);
    }

    if (mount_fs_rc("/dev/vda", "/var/lib/docker", "ext4", 0, NULL) != 0) {
        goto end;
    }
    if (mount_fs_rc("hostshare", "/mnt/host", "virtiofs", 0, NULL) != 0) {
        goto end;
    }
    printf("V3D3: mounted /dev/vda (ext4) -> /var/lib/docker and hostshare (virtiofs) -> /mnt/host\n");
    fflush(stdout);

    if (!phase2) {
        if (write_persist_file("/var/lib/docker/x1e_persist.bin") != 0) {
            printf("V3D3: write persist file failed\n");
            fflush(stdout);
            goto umount_out;
        }
        printf("V3D3: wrote 1 MiB /var/lib/docker/x1e_persist.bin + fsync\n");
    } else {
        int vrc = verify_persist_file("/var/lib/docker/x1e_persist.bin");
        if (vrc != 0) {
            printf("V3D3: persist file verify FAILED rc=%d\n", vrc);
            fflush(stdout);
            goto umount_out;
        }
        printf("V3D3: BLK PERSIST OK (1 MiB x1e_persist.bin survived reboot)\n");
    }
    fflush(stdout);

    pid_t ctrd_pid = -1, dkd_pid = -1;
    char *const ctrd_argv[] = { "/usr/bin/containerd", "--config", "/etc/containerd/config.toml", NULL };
    ctrd_pid = spawn_daemon(ctrd_argv, "/tmp/containerd.log");
    if (wait_file("/run/containerd/containerd.sock", 20000, ctrd_pid) != 0) {
        printf("V3D3: containerd failed\n");
        fflush(stdout);
        goto stop;
    }

    char *const dkd_argv[] = {
        "/usr/bin/dockerd",
        "--storage-driver=overlay2",
        "--iptables=false",
        "--ip6tables=false",
        "--userland-proxy=true",
        "--userland-proxy-path=/usr/bin/docker-proxy",
        "--containerd=/run/containerd/containerd.sock",
        "--host=unix:///run/docker.sock",
        "--data-root=/var/lib/docker",
        "--exec-root=/run/docker",
        "--pidfile=/run/docker.pid",
        NULL
    };
    dkd_pid = spawn_daemon(dkd_argv, "/tmp/dockerd.log");
    if (wait_file("/run/docker.sock", 30000, dkd_pid) != 0) {
        printf("V3D3: dockerd failed\n");
        fflush(stdout);
        goto stop;
    }

    if (!phase2) {
        char *const load_argv[] = { "/usr/bin/docker", "-H", "unix:///run/docker.sock", "load", "-i", "/image.tar", NULL };
        if (run_cmd(load_argv) != 0) {
            printf("V3D3: docker load failed\n");
            fflush(stdout);
            goto stop;
        }
    } else {
        printf("V3D3: skipped docker load (testing persistent image on /dev/vda)\n");
        fflush(stdout);
    }

    g_ep = epoll_create1(EPOLL_CLOEXEC);
    if (g_ep < 0) goto stop;
    for (int i = 0; i < MAX_PAIRS; i++) {
        g_pairs[i].kind = PK_FREE;
        g_pairs[i].vfd = -1;
        g_pairs[i].bfd = -1;
        g_vtags[i].is_listener = 0; g_vtags[i].idx = i; g_vtags[i].is_backend = 0;
        g_btags[i].is_listener = 0; g_btags[i].idx = i; g_btags[i].is_backend = 1;
    }
    if (add_vsock_listener(0, 2375, PK_DOCKER) != 0 ||
        add_vsock_listener(1, 8080, PK_TCP) != 0 ||
        add_vsock_listener(2, 8081, PK_TCP) != 0 ||
        add_vsock_listener(3, 9000, PK_ECHO_XOR) != 0) {
        printf("V3D3: failed to bind AF_VSOCK listeners\n");
        fflush(stdout);
        goto stop;
    }

    printf("%s\n", phase2 ? "V3D3 DOCKERD READY" : "V3D3 PHASE1 READY");
    fflush(stdout);

    struct epoll_event evs[64];
    while (!g_stop_action) {
        int n = epoll_wait(g_ep, evs, 64, 500);
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        if (n < 0) { if (errno == EINTR) continue; break; }
        for (int i = 0; i < n; i++) {
            struct ep_tag *tag = (struct ep_tag *)evs[i].data.ptr;
            if (!tag) continue;
            if (tag->is_listener) accept_vsock(tag->idx);
            else handle_pair_io(tag->idx, tag->is_backend, evs[i].events);
        }
    }

    for (int i = 0; i < MAX_PAIRS; i++) pair_close(&g_pairs[i]);
    for (int i = 0; i < 4; i++) if (g_listeners[i].fd >= 0) close(g_listeners[i].fd);
    close(g_ep);

stop:
    if (dkd_pid > 0) { kill(dkd_pid, SIGTERM); }
    if (ctrd_pid > 0) { kill(ctrd_pid, SIGTERM); }
    for (int w = 0; w < 30; w++) {
        int alive = 0;
        if (dkd_pid > 0 && waitpid(dkd_pid, NULL, WNOHANG) == 0) alive = 1;
        if (ctrd_pid > 0 && waitpid(ctrd_pid, NULL, WNOHANG) == 0) alive = 1;
        if (!alive) break;
        usleep(100000);
    }
    if (dkd_pid > 0) kill(dkd_pid, SIGKILL);
    if (ctrd_pid > 0) kill(ctrd_pid, SIGKILL);
    while (waitpid(-1, NULL, WNOHANG) > 0) {}

umount_out:
    sync();
    (void)umount("/var/lib/docker");
    (void)umount("/mnt/host");

end:
    printf("V3D3: guest %s\n", g_stop_action == 2 ? "rebooting" : "shutting down");
    fflush(stdout);
    sync();
    reboot(g_stop_action == 2 ? RB_AUTOBOOT : RB_POWER_OFF);
    for (;;) sleep(1);
    return 0;
}
