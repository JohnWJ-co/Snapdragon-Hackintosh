/* Static ARM64 Linux /init for Stage B (offline runc + containerd + dockerd container verification). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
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
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void ensure_dir(const char *p, mode_t m) {
    (void)mkdir(p, m);
}

static void mount_fs(const char *src, const char *dst, const char *type, unsigned long flags, const char *data) {
    ensure_dir(dst, 0755);
    if (mount(src, dst, type, flags, data) != 0 && errno != EBUSY) {
        printf("V3B: mount %s (%s) failed: %s\n", dst, type, strerror(errno));
        fflush(stdout);
    }
}

static int setup_loopback(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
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
    return 0;
}

static int load_module(const char *path, int required) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (required) {
            printf("V3B: missing required module %s: %s\n", path, strerror(errno));
            fflush(stdout);
        }
        return -1;
    }
    long rc = syscall(SYS_finit_module, fd, "", 0);
    int saved = errno;
    close(fd);
    if (rc != 0 && saved != EEXIST) {
        printf("V3B: finit_module %s failed: %s\n", path, strerror(saved));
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

static void dump_tail(const char *label, const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    off_t sz = lseek(fd, 0, SEEK_END);
    if (sz > 1500) lseek(fd, sz - 1500, SEEK_SET);
    else lseek(fd, 0, SEEK_SET);
    char buf[1501];
    ssize_t n = read(fd, buf, 1500);
    close(fd);
    if (n > 0) {
        buf[n] = 0;
        printf("V3B: --- %s tail ---\n%s\nV3B: --- end %s ---\n", label, buf, label);
        fflush(stdout);
    }
}

static int run_capture(char *const argv[], const char *cwd, char *out, size_t out_cap) {
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]); close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        if (cwd && chdir(cwd) != 0) _exit(126);
        char *const envp[] = {
            "PATH=/usr/bin:/bin:/usr/sbin:/sbin",
            "HOME=/root",
            "XDG_RUNTIME_DIR=/run",
            NULL
        };
        execve(argv[0], argv, envp);
        _exit(127);
    }
    close(pfd[1]);
    size_t got = 0;
    while (got < out_cap - 1) {
        ssize_t n = read(pfd[0], out + got, out_cap - 1 - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    out[got] = 0;
    close(pfd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static pid_t spawn_daemon(char *const argv[], const char *logfile) {
    pid_t pid = fork();
    if (pid == 0) {
        int lf = open(logfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (lf >= 0) {
            dup2(lf, STDOUT_FILENO);
            dup2(lf, STDERR_FILENO);
            close(lf);
        }
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        char *const envp[] = {
            "PATH=/usr/bin:/bin:/usr/sbin:/sbin",
            "HOME=/root",
            "XDG_RUNTIME_DIR=/run",
            NULL
        };
        execve(argv[0], argv, envp);
        _exit(127);
    }
    return pid;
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
    printf("V3B: Linux up! %s %s %s, cpus=%ld\n", u.sysname, u.release, u.machine, sysconf(_SC_NPROCESSORS_ONLN));
    fflush(stdout);

    (void)setup_loopback();

    /* Load kernel modules needed for overlayfs + docker networking/vsock. */
    int mod_ok = (load_module("/lib/modules/overlay.ko", 1) == 0);
    (void)load_module("/lib/modules/veth.ko", 0);
    (void)load_module("/lib/modules/llc.ko", 0);
    (void)load_module("/lib/modules/stp.ko", 0);
    (void)load_module("/lib/modules/bridge.ko", 0);
    (void)load_module("/lib/modules/vsock.ko", 0);
    (void)load_module("/lib/modules/vmw_vsock_virtio_transport_common.ko", 0);
    (void)load_module("/lib/modules/vmw_vsock_virtio_transport.ko", 0);

    char out[4096];
    int runc_ok = 0;
    int docker_ok = 0;

    if (!mod_ok) {
        printf("V3B: aborting container tests because overlay.ko failed to load\n");
        goto finish;
    }

    /* Step 1: Direct OCI container run via runc. */
    char *const runc_argv[] = { "/usr/bin/runc", "--root", "/run/runc", "run", "v3runc", NULL };
    int rc = run_capture(runc_argv, "/bundle", out, sizeof(out));
    runc_ok = (rc == 0 && strstr(out, "V3B CONTAINER OK") != NULL);
    printf("V3B: runc rc=%d out=%s\n", rc, out);
    fflush(stdout);

    /* Step 2: Start containerd + dockerd offline. */
    pid_t ctrd_pid = -1, dkd_pid = -1;
    char *const ctrd_argv[] = {
        "/usr/bin/containerd",
        "--config", "/etc/containerd/config.toml",
        NULL
    };
    ctrd_pid = spawn_daemon(ctrd_argv, "/tmp/containerd.log");
    if (wait_file("/run/containerd/containerd.sock", 20000, ctrd_pid) != 0) {
        printf("V3B: containerd socket timed out\n");
        dump_tail("containerd", "/tmp/containerd.log");
        goto stop_daemons;
    }
    printf("V3B: containerd ready (pid=%d)\n", (int)ctrd_pid);
    fflush(stdout);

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
        printf("V3B: dockerd socket timed out\n");
        dump_tail("dockerd", "/tmp/dockerd.log");
        goto stop_daemons;
    }
    printf("V3B: dockerd ready (pid=%d)\n", (int)dkd_pid);
    fflush(stdout);

    /* Step 3: Load offline image.tar and run container via docker CLI. */
    char *const load_argv[] = { "/usr/bin/docker", "-H", "unix:///run/docker.sock", "load", "-i", "/image.tar", NULL };
    rc = run_capture(load_argv, "/", out, sizeof(out));
    printf("V3B: docker load rc=%d out=%s\n", rc, out);
    fflush(stdout);
    if (rc != 0) {
        dump_tail("dockerd", "/tmp/dockerd.log");
        goto stop_daemons;
    }

    char *const run_argv[] = {
        "/usr/bin/docker", "-H", "unix:///run/docker.sock",
        "run", "--rm", "--network=none", "v3test:latest", "/app", NULL
    };
    rc = run_capture(run_argv, "/", out, sizeof(out));
    docker_ok = (rc == 0 && strstr(out, "V3B CONTAINER OK") != NULL);
    printf("V3B: docker run rc=%d out=%s\n", rc, out);
    fflush(stdout);
    if (!docker_ok) {
        dump_tail("dockerd", "/tmp/dockerd.log");
        dump_tail("containerd", "/tmp/containerd.log");
    }

stop_daemons:
    if (dkd_pid > 0) { kill(dkd_pid, SIGTERM); waitpid(dkd_pid, NULL, WNOHANG); }
    if (ctrd_pid > 0) { kill(ctrd_pid, SIGTERM); waitpid(ctrd_pid, NULL, WNOHANG); }
    usleep(200000);

finish:
    printf("V3B: summary runc=%d docker=%d overlay=%d\n", runc_ok, docker_ok, mod_ok);
    printf("V3B RESULT: %s\n", (mod_ok && runc_ok && docker_ok) ? "PASS" : "FAIL");
    fflush(stdout);

    sync();
    reboot(RB_POWER_OFF);
    for (;;) sleep(1);
    return (mod_ok && runc_ok && docker_ok) ? 0 : 1;
}
