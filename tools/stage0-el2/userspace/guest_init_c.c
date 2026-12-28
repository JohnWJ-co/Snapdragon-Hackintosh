/* Static ARM64 Linux /init for Stage C: starts containerd + dockerd, loads image.tar,
 * and bridges AF_VSOCK (port 2375) <-> /run/docker.sock so macOS /docker CLI controls Docker inside the VM.
 * Clean shutdown is triggered when a client sends "POST /_x1e_poweroff".
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/vm_sockets.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static volatile int g_poweroff = 0;

static void ensure_dir(const char *p, mode_t m) { (void)mkdir(p, m); }

static void mount_fs(const char *src, const char *dst, const char *type, unsigned long flags, const char *data) {
    ensure_dir(dst, 0755);
    if (mount(src, dst, type, flags, data) != 0 && errno != EBUSY) {
        printf("V3C: mount %s (%s) failed: %s\n", dst, type, strerror(errno));
        fflush(stdout);
    }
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
            printf("V3C: missing required module %s: %s\n", path, strerror(errno));
            fflush(stdout);
        }
        return -1;
    }
    long rc = syscall(SYS_finit_module, fd, "", 0);
    int saved = errno;
    close(fd);
    if (rc != 0 && saved != EEXIST) {
        printf("V3C: finit_module %s failed: %s\n", path, strerror(saved));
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

static int connect_docker_sock(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un su;
    memset(&su, 0, sizeof(su));
    su.sun_family = AF_UNIX;
    strncpy(su.sun_path, "/run/docker.sock", sizeof(su.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&su, sizeof(su)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static ssize_t write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = write(fd, p + sent, len - sent);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return (ssize_t)sent;
}

static void proxy_one(int vfd) {
    /* Peek/read first chunk to detect our internal poweroff request. */
    char first[8192];
    ssize_t n0 = read(vfd, first, sizeof(first) - 1);
    if (n0 <= 0) { close(vfd); return; }
    first[n0] = 0;
    if (strstr(first, "POST /_x1e_poweroff") != NULL) {
        const char *resp = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nOK";
        (void)write_all(vfd, resp, strlen(resp));
        close(vfd);
        g_poweroff = 1;
        return;
    }

    int dfd = connect_docker_sock();
    if (dfd < 0) {
        const char *resp = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        (void)write_all(vfd, resp, strlen(resp));
        close(vfd);
        return;
    }
    if (write_all(dfd, first, (size_t)n0) < 0) {
        close(dfd); close(vfd); return;
    }

    struct pollfd pfds[2] = {
        { .fd = vfd, .events = POLLIN },
        { .fd = dfd, .events = POLLIN },
    };
    int v_eof = 0, d_eof = 0;
    char buf[8192];
    while (!d_eof) {
        int pr = poll(pfds, 2, 60000);
        if (pr <= 0) break;
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (!v_eof) {
                ssize_t n = read(vfd, buf, sizeof(buf));
                if (n > 0) {
                    if (write_all(dfd, buf, (size_t)n) < 0) break;
                } else {
                    v_eof = 1;
                    pfds[0].fd = -1;
                    (void)shutdown(dfd, SHUT_WR);
                }
            }
        }
        if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = read(dfd, buf, sizeof(buf));
            if (n > 0) {
                if (write_all(vfd, buf, (size_t)n) < 0) break;
            } else {
                d_eof = 1;
                (void)shutdown(vfd, SHUT_WR);
            }
        }
    }
    close(dfd);
    close(vfd);
}

int main(void) {
    mount_fs("proc", "/proc", "proc", 0, NULL);
    mount_fs("sysfs", "/sys", "sysfs", 0, NULL);
    mount_fs("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mount_fs("devpts", "/dev/pts", "devpts", 0, "newinstance,ptmxmode=0666,mode=0620");
    mount_fs("tmpfs", "/dev/shm", "tmpfs", 0, "mode=1777,size=32m");
    mount_fs("tmpfs", "/tmp", "tmpfs", 0, "mode=1777,size=64m");
    mount_fs("tmpfs", "/run", "tmpfs", 0, "mode=0755,size=32m");
    mount_fs("tmpfs", "/var/lib/docker", "tmpfs", 0, "mode=0711,size=160m");
    mount_fs("tmpfs", "/var/lib/containerd", "tmpfs", 0, "mode=0711,size=64m");
    mount_fs("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL);
    ensure_dir("/run/containerd", 0755);
    ensure_dir("/run/docker", 0755);
    ensure_dir("/var/run", 0755);
    (void)symlink("/run/docker.sock", "/var/run/docker.sock");
    (void)symlink("/run/containerd/containerd.sock", "/var/run/containerd/containerd.sock");
    ensure_dir("/root", 0700);
    (void)symlink("/proc/self/fd", "/dev/fd");
    (void)symlink("/dev/pts/ptmx", "/dev/ptmx");

    struct utsname u;
    memset(&u, 0, sizeof(u));
    (void)uname(&u);
    printf("V3C: Linux up! %s %s %s, cpus=%ld\n", u.sysname, u.release, u.machine, sysconf(_SC_NPROCESSORS_ONLN));
    fflush(stdout);

    setup_loopback();

    int ok = (load_module("/lib/modules/overlay.ko", 1) == 0);
    (void)load_module("/lib/modules/veth.ko", 0);
    (void)load_module("/lib/modules/llc.ko", 0);
    (void)load_module("/lib/modules/stp.ko", 0);
    (void)load_module("/lib/modules/bridge.ko", 0);
    ok = ok && (load_module("/lib/modules/vsock.ko", 1) == 0);
    ok = ok && (load_module("/lib/modules/vmw_vsock_virtio_transport_common.ko", 1) == 0);
    ok = ok && (load_module("/lib/modules/vmw_vsock_virtio_transport.ko", 1) == 0);
    if (!ok) {
        printf("V3C: failed to load required modules\n");
        fflush(stdout);
        goto poweroff;
    }

    pid_t ctrd_pid = -1, dkd_pid = -1;
    char *const ctrd_argv[] = { "/usr/bin/containerd", "--config", "/etc/containerd/config.toml", NULL };
    ctrd_pid = spawn_daemon(ctrd_argv, "/tmp/containerd.log");
    if (wait_file("/run/containerd/containerd.sock", 20000, ctrd_pid) != 0) {
        printf("V3C: containerd failed\n");
        fflush(stdout);
        goto stop;
    }

    char *const dkd_argv[] = {
        "/usr/bin/dockerd",
        "--storage-driver=overlay2",
        "--iptables=false",
        "--ip6tables=false",
        "--bridge=none",
        "--userland-proxy=false",
        "--containerd=/run/containerd/containerd.sock",
        "--host=unix:///run/docker.sock",
        "--data-root=/var/lib/docker",
        "--exec-root=/run/docker",
        "--pidfile=/run/docker.pid",
        NULL
    };
    dkd_pid = spawn_daemon(dkd_argv, "/tmp/dockerd.log");
    if (wait_file("/run/docker.sock", 30000, dkd_pid) != 0) {
        printf("V3C: dockerd failed\n");
        fflush(stdout);
        goto stop;
    }

    char *const load_argv[] = { "/usr/bin/docker", "-H", "unix:///run/docker.sock", "load", "-i", "/image.tar", NULL };
    if (run_cmd(load_argv) != 0) {
        printf("V3C: docker load failed\n");
        fflush(stdout);
        goto stop;
    }

    int lfd = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (lfd < 0) {
        printf("V3C: socket(AF_VSOCK) failed: %s\n", strerror(errno));
        fflush(stdout);
        goto stop;
    }
    struct sockaddr_vm svm;
    memset(&svm, 0, sizeof(svm));
    svm.svm_family = AF_VSOCK;
    svm.svm_cid = VMADDR_CID_ANY;
    svm.svm_port = 2375;
    if (bind(lfd, (struct sockaddr *)&svm, sizeof(svm)) != 0 || listen(lfd, 8) != 0) {
        printf("V3C: bind/listen AF_VSOCK:2375 failed: %s\n", strerror(errno));
        fflush(stdout);
        close(lfd);
        goto stop;
    }

    printf("V3C DOCKERD READY\n");
    fflush(stdout);

    while (!g_poweroff) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        proxy_one(cfd);
    }
    close(lfd);

stop:
    if (dkd_pid > 0) { kill(dkd_pid, SIGTERM); waitpid(dkd_pid, NULL, WNOHANG); }
    if (ctrd_pid > 0) { kill(ctrd_pid, SIGTERM); waitpid(ctrd_pid, NULL, WNOHANG); }
    usleep(200000);

poweroff:
    printf("V3C: guest shutting down\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    for (;;) sleep(1);
    return 0;
}
