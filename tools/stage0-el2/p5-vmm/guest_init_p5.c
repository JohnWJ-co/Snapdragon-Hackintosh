/* Clean-room static ARM64 Linux /init for P5 x1e-docker-vmm (tested on M1 Max Hypervisor.framework).
 * Features:
 *  - Mounts proc, sysfs, devtmpfs, devpts, shm, tmpfs, cgroup2.
 *  - Loads virtio-fs & vsock & bridge/veth/overlay modules if present in /lib/modules.
 *  - Configures lo and eth0 (10.0.2.15/24 gw 10.0.2.2, DNS 10.0.2.3), enables ip_forward.
 *  - Persistent virtio-blk (/dev/vda) ext4 mounted at /var/lib/docker (formats ONLY if no ext4 magic).
 *  - virtio-fs ("hostshare") mounted at /mnt/host.
 *  - Starts containerd + dockerd (--iptables=false? No, wait: with iptables=false containers
 *    can still reach the host NAT if we pass --bridge or check iptables; we try real iptables
 *    if available, else --iptables=false).
 *  - Concurrent epoll AF_VSOCK bridges:
 *      port 2375 -> /run/docker.sock (full bidirectional stream + half-close)
 *      port 2376 -> dynamic port forward (2-byte BE port prefix -> connect 127.0.0.1:port)
 *      port 2377 -> control channel ("POWEROFF\n" gracefully stops dockerd/containerd, syncs, umounts, powers off)
 *  - Prints "P5 GUEST READY" when ready.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/random.h>
#include <linux/vm_sockets.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/in.h>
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
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_poweroff = 0;
static pid_t g_containerd_pid = -1;
static pid_t g_dockerd_pid = -1;

static void ensure_dir(const char *p, mode_t m) { (void)mkdir(p, m); }

static void mount_fs(const char *src, const char *dst, const char *type, unsigned long flags, const char *data) {
    ensure_dir(dst, 0755);
    if (mount(src, dst, type, flags, data) != 0 && errno != EBUSY) {
        printf("P5INIT: mount %s (%s) warn: %s\n", dst, type, strerror(errno));
        fflush(stdout);
    }
}

static void write_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) { (void)write(fd, val, strlen(val)); close(fd); }
}

static void write_sys(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) { (void)write(fd, val, strlen(val)); close(fd); }
}

static int set_nb(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    return fl < 0 ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK | O_CLOEXEC);
}

static void load_mod(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    (void)syscall(SYS_finit_module, fd, "", 0);
    close(fd);
}

static void setup_net(void) {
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

    /* Configure eth0 = 10.0.2.15/24 gw 10.0.2.2 */
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "eth0", IFNAMSIZ - 1);
    sin = (struct sockaddr_in *)&ifr.ifr_addr;
    sin->sin_family = AF_INET;
    inet_pton(AF_INET, "10.0.2.15", &sin->sin_addr);
    if (ioctl(fd, SIOCSIFADDR, &ifr) == 0) {
        inet_pton(AF_INET, "255.255.255.0", &sin->sin_addr);
        (void)ioctl(fd, SIOCSIFNETMASK, &ifr);
        if (ioctl(fd, SIOCGIFFLAGS, &ifr) == 0) {
            ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
            (void)ioctl(fd, SIOCSIFFLAGS, &ifr);
        }
        struct rtentry rt;
        memset(&rt, 0, sizeof(rt));
        ((struct sockaddr_in *)&rt.rt_dst)->sin_family = AF_INET;
        ((struct sockaddr_in *)&rt.rt_genmask)->sin_family = AF_INET;
        ((struct sockaddr_in *)&rt.rt_gateway)->sin_family = AF_INET;
        inet_pton(AF_INET, "10.0.2.2", &((struct sockaddr_in *)&rt.rt_gateway)->sin_addr);
        rt.rt_flags = RTF_UP | RTF_GATEWAY;
        rt.rt_dev = "eth0";
        int rrc = ioctl(fd, SIOCADDRT, &rt);
        printf("P5INIT: eth0 configured 10.0.2.15/24 gw 10.0.2.2 (route_rc=%d errno=%d)\n", rrc, rrc ? errno : 0);
    } else {
        printf("P5INIT: eth0 not present: %s\n", strerror(errno));
    }
    close(fd);
    write_str("/etc/resolv.conf", "nameserver 10.0.2.3\n");
    write_sys("/proc/sys/net/ipv4/ip_forward", "1\n");
    /* Verify eth0 DNS socket sendto directly from guest init */
    fflush(stdout);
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

static int run_cmd(char *const argv[]) {
    pid_t pid = fork();
    if (pid == 0) {
        char *const envp[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/root", "SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt", NULL };
        execve(argv[0], argv, envp);
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static pid_t spawn_daemon(char *const argv[], const char *logpath) {
    pid_t pid = fork();
    if (pid == 0) {
        int lf = open(logpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (lf >= 0) { dup2(lf, 1); dup2(lf, 2); close(lf); }
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { dup2(dn, 0); close(dn); }
        char *const envp[] = {
            "PATH=/usr/bin:/bin:/usr/sbin:/sbin",
            "HOME=/root",
            "XDG_RUNTIME_DIR=/run",
            "SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt",
            "GODEBUG=netdns=go",
            NULL
        };
        execve(argv[0], argv, envp);
        _exit(127);
    }
    return pid;
}

static int wait_unix_ready(const char *path, int timeout_ms, pid_t pid) {
    for (int i = 0; i < timeout_ms / 100; i++) {
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd >= 0) {
            struct sockaddr_un un;
            memset(&un, 0, sizeof(un));
            un.sun_family = AF_UNIX;
            strncpy(un.sun_path, path, sizeof(un.sun_path) - 1);
            if (connect(fd, (struct sockaddr *)&un, sizeof(un)) == 0) {
                close(fd);
                if (pid > 0) {
                    usleep(300000);
                    int status = 0;
                    if (waitpid(pid, &status, WNOHANG) == pid) return -2;
                }
                return 0;
            }
            close(fd);
        }
        if (pid > 0) {
            int status = 0;
            if (waitpid(pid, &status, WNOHANG) == pid) return -2;
        }
        usleep(100000);
    }
    return -1;
}

/* ---- Epoll bidirectional proxy ---- */
#define MAX_CONNS 64
#define BUF_SZ    65536

struct fd_tag {
    int fd;
    int kind; /* 1=listen2375, 2=listen2376, 3=listen2377, 4=conn_a, 5=conn_b */
    int idx;
};

struct conn {
    int in_use;
    int a_fd;          /* vsock fd */
    int b_fd;          /* unix / tcp fd */
    int a_eof, b_eof;
    int a_ep, b_ep;
    int need_port_hdr; /* 1 for port 2376 until 2 bytes read */
    uint8_t port_hdr[2];
    size_t port_hdr_len;
    uint8_t abuf[BUF_SZ];
    size_t alen, aoff;
    uint8_t bbuf[BUF_SZ];
    size_t blen, boff;
    struct fd_tag a_tag;
    struct fd_tag b_tag;
};

static struct conn g_conns[MAX_CONNS];
static int g_ep = -1;
static struct fd_tag g_listen_tags[3];

static void ep_add_ptr(int fd, struct fd_tag *t, uint32_t ev) {
    struct epoll_event e = { .events = ev, .data.ptr = t };
    (void)epoll_ctl(g_ep, EPOLL_CTL_ADD, fd, &e);
}

static void ep_mod_ptr(int fd, struct fd_tag *t, uint32_t ev) {
    struct epoll_event e = { .events = ev, .data.ptr = t };
    (void)epoll_ctl(g_ep, EPOLL_CTL_MOD, fd, &e);
}

static void conn_close(int idx) {
    struct conn *c = &g_conns[idx];
    if (!c->in_use) return;
    if (c->a_fd >= 0) { if (c->a_ep) (void)epoll_ctl(g_ep, EPOLL_CTL_DEL, c->a_fd, NULL); close(c->a_fd); }
    if (c->b_fd >= 0) { if (c->b_ep) (void)epoll_ctl(g_ep, EPOLL_CTL_DEL, c->b_fd, NULL); close(c->b_fd); }
    memset(c, 0, sizeof(*c));
    c->a_fd = c->b_fd = -1;
}

static void conn_set_ep(int fd, struct fd_tag *t, int *in_ep, uint32_t ev) {
    if (ev == 0) {
        if (*in_ep) { (void)epoll_ctl(g_ep, EPOLL_CTL_DEL, fd, NULL); *in_ep = 0; }
    } else if (*in_ep) {
        ep_mod_ptr(fd, t, ev);
    } else {
        ep_add_ptr(fd, t, ev);
        *in_ep = 1;
    }
}

static void conn_update_ev(int idx) {
    struct conn *c = &g_conns[idx];
    if (!c->in_use) return;
    if (c->b_fd >= 0) {
        if (c->a_eof == 1 && c->alen == 0) { shutdown(c->b_fd, SHUT_WR); c->a_eof = 2; }
        if (c->b_eof == 1 && c->blen == 0 && c->a_fd >= 0) { shutdown(c->a_fd, SHUT_WR); c->b_eof = 2; }
        if (c->a_eof == 2 && c->b_eof == 2) { conn_close(idx); return; }
    }
    uint32_t aev = 0;
    if (c->a_eof == 0 && c->alen < BUF_SZ) aev |= EPOLLIN | EPOLLERR | EPOLLHUP;
    if (c->blen > 0) aev |= EPOLLOUT | EPOLLERR;
    conn_set_ep(c->a_fd, &c->a_tag, &c->a_ep, aev);
    if (c->b_fd >= 0) {
        uint32_t bev = 0;
        if (c->b_eof == 0 && c->blen < BUF_SZ) bev |= EPOLLIN | EPOLLERR | EPOLLHUP;
        if (c->alen > 0) bev |= EPOLLOUT | EPOLLERR;
        conn_set_ep(c->b_fd, &c->b_tag, &c->b_ep, bev);
    }
}

static int alloc_conn(int afd, int bfd, int need_hdr) {
    for (int i = 0; i < MAX_CONNS; i++) {
        if (!g_conns[i].in_use) {
            memset(&g_conns[i], 0, sizeof(g_conns[i]));
            g_conns[i].in_use = 1;
            g_conns[i].a_fd = afd;
            g_conns[i].b_fd = bfd;
            g_conns[i].need_port_hdr = need_hdr;
            g_conns[i].a_tag = (struct fd_tag){ .fd = afd, .kind = 4, .idx = i };
            g_conns[i].b_tag = (struct fd_tag){ .fd = bfd, .kind = 5, .idx = i };
            set_nb(afd);
            ep_add_ptr(afd, &g_conns[i].a_tag, EPOLLIN | EPOLLERR | EPOLLHUP);
            g_conns[i].a_ep = 1;
            if (bfd >= 0) {
                set_nb(bfd);
                ep_add_ptr(bfd, &g_conns[i].b_tag, EPOLLIN | EPOLLERR | EPOLLHUP);
                g_conns[i].b_ep = 1;
            }
            return i;
        }
    }
    return -1;
}

static int make_vsock_listen(uint32_t port) {
    int fd = socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) { printf("P5INIT: socket(AF_VSOCK) failed: %s\n", strerror(errno)); return -1; }
    struct sockaddr_vm addr;
    memset(&addr, 0, sizeof(addr));
    addr.svm_family = AF_VSOCK;
    addr.svm_cid = VMADDR_CID_ANY;
    addr.svm_port = port;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 64) != 0) {
        printf("P5INIT: vsock bind/listen %u failed: %s\n", port, strerror(errno));
        close(fd);
        return -1;
    }
    set_nb(fd);
    return fd;
}

static int connect_unix_docker(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    strcpy(un.sun_path, "/run/docker.sock");
    if (connect(fd, (struct sockaddr *)&un, sizeof(un)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int connect_tcp_local(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    set_nb(fd);
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = htons(port);
    int rc = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
    if (rc != 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    return fd;
}

static void pump_conn(int idx, int is_a, uint32_t ev) {
    struct conn *c = &g_conns[idx];
    if (!c->in_use) return;

    if (is_a && c->need_port_hdr) {
        if (ev & EPOLLIN) {
            ssize_t n = read(c->a_fd, c->port_hdr + c->port_hdr_len, 2 - c->port_hdr_len);
            if (n <= 0) { conn_close(idx); return; }
            c->port_hdr_len += (size_t)n;
            if (c->port_hdr_len == 2) {
                uint16_t port = (uint16_t)((c->port_hdr[0] << 8) | c->port_hdr[1]);
                int bfd = connect_tcp_local(port);
                if (bfd < 0) { conn_close(idx); return; }
                c->b_fd = bfd;
                c->need_port_hdr = 0;
                c->b_tag = (struct fd_tag){ .fd = bfd, .kind = 5, .idx = idx };
                ep_add_ptr(bfd, &c->b_tag, EPOLLIN | EPOLLOUT | EPOLLERR | EPOLLHUP);
                c->b_ep = 1;
            }
        }
        if (ev & (EPOLLERR | EPOLLHUP)) { conn_close(idx); return; }
        return;
    }

    if (is_a) {
        if ((ev & EPOLLIN) && c->a_eof == 0 && c->alen < BUF_SZ) {
            if (c->aoff > 0) {
                if (c->alen > 0) memmove(c->abuf, c->abuf + c->aoff, c->alen);
                c->aoff = 0;
            }
            ssize_t n = read(c->a_fd, c->abuf + c->alen, BUF_SZ - c->alen);
            if (n > 0) c->alen += (size_t)n;
            else if (n == 0) { if (c->a_eof == 0) c->a_eof = 1; }
            else if (errno != EAGAIN && errno != EWOULDBLOCK) { conn_close(idx); return; }
        }
        if ((ev & EPOLLOUT) && c->blen > 0) {
            ssize_t n = write(c->a_fd, c->bbuf + c->boff, c->blen);
            if (n > 0) {
                c->boff += (size_t)n;
                c->blen -= (size_t)n;
                if (c->blen == 0) c->boff = 0;
            } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) { conn_close(idx); return; }
        }
        if (ev & EPOLLERR) { conn_close(idx); return; }
        if (ev & EPOLLHUP) { if (c->a_eof == 0) c->a_eof = 1; }
    } else {
        if ((ev & EPOLLIN) && c->b_eof == 0 && c->blen < BUF_SZ) {
            if (c->boff > 0) {
                if (c->blen > 0) memmove(c->bbuf, c->bbuf + c->boff, c->blen);
                c->boff = 0;
            }
            ssize_t n = read(c->b_fd, c->bbuf + c->blen, BUF_SZ - c->blen);
            if (n > 0) c->blen += (size_t)n;
            else if (n == 0) { if (c->b_eof == 0) c->b_eof = 1; }
            else if (errno != EAGAIN && errno != EWOULDBLOCK) { conn_close(idx); return; }
        }
        if ((ev & EPOLLOUT) && c->alen > 0) {
            ssize_t n = write(c->b_fd, c->abuf + c->aoff, c->alen);
            if (n > 0) {
                c->aoff += (size_t)n;
                c->alen -= (size_t)n;
                if (c->alen == 0) c->aoff = 0;
            } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) { conn_close(idx); return; }
        }
        if (ev & EPOLLERR) { conn_close(idx); return; }
        if (ev & EPOLLHUP) { if (c->b_eof == 0) c->b_eof = 1; }
    }
    /* Eager cross-write if room available */
    if (c->in_use && c->b_fd >= 0 && c->alen > 0) {
        ssize_t n = write(c->b_fd, c->abuf + c->aoff, c->alen);
        if (n > 0) { c->aoff += (size_t)n; c->alen -= (size_t)n; if (!c->alen) c->aoff = 0; }
    }
    if (c->in_use && c->blen > 0) {
        ssize_t n = write(c->a_fd, c->bbuf + c->boff, c->blen);
        if (n > 0) { c->boff += (size_t)n; c->blen -= (size_t)n; if (!c->blen) c->boff = 0; }
    }
    conn_update_ev(idx);
}

static void dump_file(const char *label, const char *path) {
    printf("P5INIT: === %s ===\n", label);
    fflush(stdout);
    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        char buf[4096]; ssize_t n;
        while ((n = read(fd, buf, sizeof(buf))) > 0) (void)write(1, buf, (size_t)n);
        close(fd);
    } else {
        printf("(cannot open %s: %s)\n", path, strerror(errno));
    }
    printf("\nP5INIT: === END %s ===\n", label);
    fflush(stdout);
}

static void do_graceful_poweroff(void) {
    printf("P5INIT: graceful shutdown starting\n");
    fflush(stdout);
    if (g_dockerd_pid > 0) { kill(g_dockerd_pid, SIGTERM); }
    for (int i = 0; i < 60; i++) {
        int st = 0;
        if (g_dockerd_pid > 0 && waitpid(g_dockerd_pid, &st, WNOHANG) == g_dockerd_pid) { g_dockerd_pid = -1; break; }
        usleep(100000);
    }
    if (g_dockerd_pid > 0) { kill(g_dockerd_pid, SIGKILL); waitpid(g_dockerd_pid, NULL, 0); }
    if (g_containerd_pid > 0) { kill(g_containerd_pid, SIGTERM); }
    for (int i = 0; i < 30; i++) {
        int st = 0;
        if (g_containerd_pid > 0 && waitpid(g_containerd_pid, &st, WNOHANG) == g_containerd_pid) { g_containerd_pid = -1; break; }
        usleep(100000);
    }
    if (g_containerd_pid > 0) { kill(g_containerd_pid, SIGKILL); waitpid(g_containerd_pid, NULL, 0); }
    sync();
    umount("/var/lib/docker");
    umount("/mnt/host");
    sync();
    printf("P5INIT: shutdown complete, calling RB_POWER_OFF\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    for (;;) pause();
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    mount_fs("proc", "/proc", "proc", 0, "");
    mount_fs("sysfs", "/sys", "sysfs", 0, "");
    mount_fs("devtmpfs", "/dev", "devtmpfs", 0, "");
    mount_fs("devpts", "/dev/pts", "devpts", 0, "gid=5,mode=620");
    mount_fs("tmpfs", "/dev/shm", "tmpfs", 0, "");
    mount_fs("tmpfs", "/tmp", "tmpfs", 0, "");
    mount_fs("tmpfs", "/run", "tmpfs", 0, "");
    mount_fs("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, "");

    /* Set wall-clock time from host bootarg x1e_epoch=<unix_sec> so TLS x509 verification works */
    {
        int cfd = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);
        if (cfd >= 0) {
            char cmd[512] = {0};
            ssize_t n = read(cfd, cmd, sizeof(cmd) - 1);
            close(cfd);
            if (n > 0) {
                char *p = strstr(cmd, "x1e_epoch=");
                if (p) {
                    long long ep = strtoll(p + 10, NULL, 10);
                    if (ep > 1700000000LL) {
                        struct timeval tv = { .tv_sec = (time_t)ep, .tv_usec = 0 };
                        (void)settimeofday(&tv, NULL);
                        printf("P5INIT: wall clock synced to epoch %lld\n", ep);
                    }
                }
            }
        }
    }

    /* Credit entropy so crng initializes immediately instead of waiting ~25s */
    {
        int rfd = open("/dev/urandom", O_WRONLY | O_CLOEXEC);
        if (rfd >= 0) {
            struct { int entropy_count; int buf_size; uint32_t buf[16]; } ent;
            ent.entropy_count = 512;
            ent.buf_size = 64;
            for (int i = 0; i < 16; i++) ent.buf[i] = (uint32_t)(getpid() * 2654435761U + i * 0x9e3779b9U + (uint32_t)time(NULL));
            (void)ioctl(rfd, RNDADDENTROPY, &ent);
            close(rfd);
        }
    }

    /* Load kernel modules if not built in */
    load_mod("/lib/modules/overlay.ko");
    load_mod("/lib/modules/llc.ko");
    load_mod("/lib/modules/stp.ko");
    load_mod("/lib/modules/bridge.ko");
    load_mod("/lib/modules/veth.ko");
    load_mod("/lib/modules/vsock.ko");
    load_mod("/lib/modules/vmw_vsock_virtio_transport_common.ko");
    load_mod("/lib/modules/vmw_vsock_virtio_transport.ko");
    load_mod("/lib/modules/virtiofs.ko");

    setup_net();

    /* Persistent virtio-blk (/dev/vda) -> /var/lib/docker */
    ensure_dir("/var/lib/docker", 0710);
    int magic = -1;
    for (int i = 0; i < 40; i++) {
        magic = check_ext4_magic("/dev/vda");
        if (magic >= 0) break;
        usleep(50000);
    }
    if (magic == 0) {
        printf("P5INIT: formatting /dev/vda as ext4\n");
        fflush(stdout);
        char *const mk[] = { "/usr/bin/mke2fs", "-t", "ext4", "-F", "-q", "/dev/vda", NULL };
        int rc = run_cmd(mk);
        printf("P5INIT: mke2fs rc=%d\n", rc);
    } else if (magic == 1) {
        printf("P5INIT: /dev/vda already has ext4 magic (keeping data)\n");
    } else {
        printf("P5INIT: WARNING /dev/vda missing\n");
    }
    if (magic >= 0) {
        mount_fs("/dev/vda", "/var/lib/docker", "ext4", 0, "");
    }
    ensure_dir("/var/lib/docker/containerd", 0710);

    /* virtio-fs hostshare -> /mnt/host */
    ensure_dir("/mnt/host", 0755);
    if (mount("hostshare", "/mnt/host", "virtiofs", 0, "") == 0) {
        printf("P5INIT: mounted virtiofs hostshare at /mnt/host\n");
    } else {
        printf("P5INIT: virtiofs mount warn: %s\n", strerror(errno));
    }

    /* Start containerd */
    ensure_dir("/run/containerd", 0711);
    char *const c_argv[] = {
        "/usr/bin/containerd",
        "--config", "/etc/containerd/config.toml",
        "--root", "/var/lib/docker/containerd",
        "--state", "/run/containerd",
        "--address", "/run/containerd/containerd.sock",
        NULL
    };
    g_containerd_pid = spawn_daemon(c_argv, "/tmp/containerd.log");
    if (wait_unix_ready("/run/containerd/containerd.sock", 20000, g_containerd_pid) != 0) {
        printf("P5INIT: containerd failed to start\n");
        fflush(stdout);
        int cf = open("/tmp/containerd.log", O_RDONLY);
        if (cf >= 0) { char buf[4096]; ssize_t n; while ((n = read(cf, buf, sizeof(buf))) > 0) (void)write(1, buf, (size_t)n); close(cf); }
    }

    /* Start dockerd */
    int has_ipt = (access("/usr/bin/iptables", X_OK) == 0);
    char *const d_argv_ipt[] = {
        "/usr/bin/dockerd",
        "--containerd", "/run/containerd/containerd.sock",
        "--data-root", "/var/lib/docker",
        "--exec-root", "/run/docker",
        "--pidfile", "/run/docker.pid",
        "--host", "unix:///run/docker.sock",
        "--storage-driver", "overlay2",
        "--dns", "10.0.2.3",
        NULL
    };
    char *const d_argv_noipt[] = {
        "/usr/bin/dockerd",
        "--containerd", "/run/containerd/containerd.sock",
        "--data-root", "/var/lib/docker",
        "--exec-root", "/run/docker",
        "--pidfile", "/run/docker.pid",
        "--host", "unix:///run/docker.sock",
        "--storage-driver", "overlay2",
        "--iptables=false",
        "--ip-masq=false",
        "--bridge=none",
        "--dns", "10.0.2.3",
        NULL
    };
    g_dockerd_pid = spawn_daemon(has_ipt ? d_argv_ipt : d_argv_noipt, "/tmp/dockerd.log");
    printf("P5INIT: waiting for /run/docker.sock (iptables=%d)...\n", has_ipt);
    fflush(stdout);
    int wr = wait_unix_ready("/run/docker.sock", 30000, g_dockerd_pid);
    if (wr != 0) {
        printf("P5INIT: dockerd failed (wr=%d)! containerd.log:\n", wr);
        fflush(stdout);
        int cf = open("/tmp/containerd.log", O_RDONLY);
        if (cf >= 0) {
            char buf[4096]; ssize_t n;
            while ((n = read(cf, buf, sizeof(buf))) > 0) (void)write(1, buf, (size_t)n);
            close(cf);
        }
        printf("\nP5INIT: dockerd.log:\n");
        fflush(stdout);
        int lf = open("/tmp/dockerd.log", O_RDONLY);
        if (lf >= 0) {
            char buf[4096]; ssize_t n;
            while ((n = read(lf, buf, sizeof(buf))) > 0) (void)write(1, buf, (size_t)n);
            close(lf);
        }
        printf("\n");
        fflush(stdout);
    }

    g_ep = epoll_create1(EPOLL_CLOEXEC);
    int l2375 = make_vsock_listen(2375);
    int l2376 = make_vsock_listen(2376);
    int l2377 = make_vsock_listen(2377);
    if (l2375 >= 0) { g_listen_tags[0] = (struct fd_tag){ l2375, 1, 0 }; ep_add_ptr(l2375, &g_listen_tags[0], EPOLLIN); }
    if (l2376 >= 0) { g_listen_tags[1] = (struct fd_tag){ l2376, 2, 0 }; ep_add_ptr(l2376, &g_listen_tags[1], EPOLLIN); }
    if (l2377 >= 0) { g_listen_tags[2] = (struct fd_tag){ l2377, 3, 0 }; ep_add_ptr(l2377, &g_listen_tags[2], EPOLLIN); }

    printf("P5 GUEST READY\n");
    fflush(stdout);

    struct epoll_event evs[32];
    while (!g_poweroff) {
        int n = epoll_wait(g_ep, evs, 32, 500);
        for (int i = 0; i < n; i++) {
            struct fd_tag *t = (struct fd_tag *)evs[i].data.ptr;
            if (t->kind == 1) {
                for (;;) {
                    int afd = accept4(l2375, NULL, NULL, SOCK_CLOEXEC);
                    if (afd < 0) break;
                    int bfd = connect_unix_docker();
                    if (bfd < 0) {
                        static int s_cref_cnt = 0;
                        if (s_cref_cnt < 3) {
                            s_cref_cnt++;
                            printf("P5INIT: accept 2375 connect_unix_docker failed: %s\n", strerror(errno));
                            dump_file("dockerd.log(on-refused)", "/tmp/dockerd.log");
                        }
                        close(afd);
                    } else if (alloc_conn(afd, bfd, 0) < 0) {
                        printf("P5INIT: accept 2375 alloc_conn failed\n");
                        fflush(stdout);
                        close(bfd);
                        close(afd);
                    }
                }
            } else if (t->kind == 2) {
                for (;;) {
                    int afd = accept4(l2376, NULL, NULL, SOCK_CLOEXEC);
                    if (afd < 0) break;
                    if (alloc_conn(afd, -1, 1) < 0) close(afd);
                }
            } else if (t->kind == 3) {
                int cfd = accept4(l2377, NULL, NULL, SOCK_CLOEXEC);
                if (cfd >= 0) {
                    char cmd[32] = {0};
                    (void)read(cfd, cmd, sizeof(cmd) - 1);
                    if (strncmp(cmd, "POWEROFF", 8) == 0) {
                        (void)write(cfd, "OK\n", 3);
                        close(cfd);
                        g_poweroff = 1;
                    } else {
                        close(cfd);
                    }
                }
            } else if (t->kind == 4) {
                pump_conn(t->idx, 1, evs[i].events);
            } else if (t->kind == 5) {
                pump_conn(t->idx, 0, evs[i].events);
            }
        }
        /* Reap exited children non-blockingly */
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
    }
    do_graceful_poweroff();
    return 0;
}
