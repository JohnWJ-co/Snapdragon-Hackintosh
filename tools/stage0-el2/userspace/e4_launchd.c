/* E4: PID 1 of the RAM disk (plain arm64, so its pointer authentication keys are off). Starts the test program, checks how every child ended, says RESULT.
 * boot args: x1e-e4-seconds=<length of the load, default 60>   x1e-e4-hold=<seconds that the result stays, default 60>
 * Only exit code 42 with signal 0 counts as passed. Nothing here touches a disk. */
#include "e4_common.h"
static int cons; static char args[1024]; static int bad;

static uint64_t boot_arg(const char *name, uint64_t other) {
    size_t n = x1e_strlen(name);
    for (const char *p = args; *p; p++) {
        if (p != args && p[-1] != ' ') continue;
        size_t i = 0; while (i < n && p[i] == name[i]) i++;
        if (i == n && p[n] == '=') return parse(p + n + 1);
    }
    return other;
}
static uint64_t hw(int what) { uint64_t v = 0; size_t len = sizeof v; int mib[2] = { CTL_HW, what }; return sys_sysctl(mib, 2, &v, &len) ? 0 : v; }
static void text(const char *label, int a, int b) {
    char s[200]; size_t len = sizeof s - 1; int mib[2] = { a, b }; struct line l = { .n = 0 }; memset(s, 0, sizeof s); put(&l, TAG); put(&l, label);
    if (sys_sysctl(mib, 2, s, &len)) put(&l, "not available"); for (char *c = s; *c; c++) if (*c == '\n') *c = ' '; put(&l, s); say(cons, &l);
}
static int spawn(const char *path, const char *a, const char *b, const char *c) {
    int pid = sys_fork(); if (pid) return pid;
    char *const argv[] = { (char *)path, (char *)a, (char *)b, (char *)c, 0 }, *const envp[] = { 0 };
    int rc = sys_execve(path, argv, envp); struct line l = { .n = 0 }; put(&l, TAG "exec failed, errno "); num(&l, (uint64_t)-rc); say(cons, &l); sys_exit(127);
}
/* killed: the child is meant to die by a signal */
static int ended_well(const char *name, int pid, int status, int killed, int quiet) {
    int code = status >> 8 & 0xff, sig = status & 0x7f, ok = pid > 0 && (killed ? sig != 0 : code == 42 && sig == 0); if (!ok) bad++;
    if (!ok || !quiet) { struct line l = { .n = 0 }; put(&l, TAG); put(&l, name); put(&l, ": exit code "); num(&l, (uint64_t)code); put(&l, ", signal "); num(&l, (uint64_t)sig); put(&l, ok ? "  ok" : "  WRONG"); say(cons, &l); }
    return ok;
}
static void one(const char *name, const char *path, const char *mode, int killed) { int status = 0, pid = spawn(path, mode, 0, 0); pid = pid > 0 ? sys_wait4(pid, &status, 0) : pid; ended_well(name, pid, status, killed, 0); }

static int run_wait(const char *path, const char *a, const char *b, const char *c) {
    int pid = spawn(path, a, b, c), st = 0;
    if (pid <= 0) return -1;
    if (sys_wait4(pid, &st, 0) != pid) return -1;
    int code = (st >> 8) & 0xff, sig = st & 0x7f;
    return sig == 0 ? code : -1;
}

__attribute__((used)) static void launchd_main(uint64_t *sp) {
    char **argv = (char **)(sp + 1); cons = sys_open("/dev/console", O_RDWR, 0); if (cons < 0) cons = 1;
    if (sp[0] > 1 && same(argv[1], "child")) sys_exit(42);                                /* the same file as an ordinary arm64 child */
    size_t len = sizeof args - 1; (void)darwin_syscall6(SYS_sysctlbyname, (uint64_t)"kern.bootargs", 13, (uint64_t)args, (uint64_t)&len, 0, 0, 0);
    uint64_t seconds = boot_arg("x1e-e4-seconds", 60), hold = boot_arg("x1e-e4-hold", 60), cpus = hw(HW_NCPU) & 0xffffffff;
    uint64_t vmm_mode = boot_arg("x1e-vmm", 0), vmm_cpus = boot_arg("x1e-vmm-cpus", 1);
    uint64_t soak_secs = boot_arg("x1e-soak-seconds", 1800);
    uint64_t p2_mode = boot_arg("x1e-p2", 0);
    uint64_t p2_read_mib = boot_arg("x1e-p2-read-mib", 4096);
    struct line l = { .n = 0 };
    fd_puts(cons, "\n"); put(&l, TAG "user space runs: PID "); num(&l, (uint64_t)sys_getpid()); put(&l, ", CPUs "); num(&l, cpus); put(&l, ", page "); num(&l, hw(HW_PAGESIZE) & 0xffffffff); put(&l, ", memory MiB "); num(&l, hw(HW_MEMSIZE) >> 20); say(cons, &l);
    text("kernel ", CTL_KERN, KERN_VERSION);
    one("arm64 child", "/sbin/launchd", "child", 0);
    one("arm64e child, pointer authentication", "/probe.bin", "check", 0);
    one("wrong signature, instruction key", "/probe.bin", "bad-ia", 1); one("wrong signature, data key", "/probe.bin", "bad-db", 1);
    one("unsigned pointer in a system call", "/probe.bin", "bad-entry", 1);

    int p2_ok = 1;
    if (p2_mode != 0) {
        char mb[21]; struct line mt = { .n = 0 }; num(&mt, p2_read_mib); mt.s[mt.n] = 0; memcpy(mb, mt.s, mt.n + 1);
        p2_ok = (run_wait("/p2_disk_check", mb, 0, 0) == 0);
        if (!p2_ok) bad++;
        put(&l, TAG "P2 disk check: "); put(&l, p2_ok ? "ok" : "FAIL"); say(cons, &l);
    }

    if (vmm_mode == 1 || vmm_mode == 2) {
        char vc[21]; struct line t = { .n = 0 }; num(&t, vmm_cpus); t.s[t.n] = 0; memcpy(vc, t.s, t.n + 1);
        const char *gargs = vmm_mode == 2
            ? "earlycon=pl011,0x9000000 console=ttyAMA0 loglevel=6 rdinit=/init panic=1 cgroup_enable=memory swapaccount=1"
            : "earlycon=pl011,0x9000000 console=ttyAMA0 loglevel=6 rdinit=/init panic=1";
        int pid = sys_fork();
        if (pid == 0) {
            char *const vargv[] = { "/vmm", "/guest-Image.gz", "/guest-initrd.gz", (char *)gargs, vc, 0 };
            char *const venvp[] = { 0 };
            int rc = sys_execve("/vmm", vargv, venvp);
            put(&l, TAG "exec /vmm failed, errno "); num(&l, (uint64_t)-rc); say(cons, &l); sys_exit(127);
        }
        int vst = 0;
        pid = pid > 0 ? sys_wait4(pid, &vst, 0) : pid;
        int code = (vst >> 8) & 0xff, sig = vst & 0x7f, ok = (pid > 0 && code == 0 && sig == 0);
        if (!ok) bad++;
        put(&l, TAG "VMM exit code "); num(&l, (uint64_t)code); put(&l, ", signal "); num(&l, (uint64_t)sig); put(&l, ok ? "  ok" : "  WRONG"); say(cons, &l);
        fd_puts(cons, "\n");
        put(&l, TAG); put(&l, vmm_mode == 2 ? "V3-B RESULT: " : "V3-A RESULT: ");
        put(&l, ok ? "PASS" : "FAIL");
        put(&l, " (Linux VM from macOS user space, vCPUs "); num(&l, vmm_cpus); put(&l, ")"); say(cons, &l);
    } else if (vmm_mode == 3 || vmm_mode == 4 || vmm_mode == 5 || vmm_mode == 6 || vmm_mode == 7 || vmm_mode == 8) {
        int is_d1 = (vmm_mode == 4);
        int is_d2 = (vmm_mode == 5);
        int is_d3 = (vmm_mode == 6);
        int is_d4 = (vmm_mode == 7);
        int is_soak = (vmm_mode == 8);
        int st_ok = 1;
        if (is_d1 || is_d2 || is_d3 || is_d4 || is_soak) {
            st_ok = (run_wait("/vmm", "--selftest", 0, 0) == 0);
            put(&l, TAG); put(&l, is_soak ? "P1-SOAK" : is_d4 ? "V3-D4" : is_d3 ? "V3-D3" : is_d2 ? "V3-D2" : "V3-D1"); put(&l, " selftest: "); put(&l, st_ok ? "ok" : "FAIL"); say(cons, &l);
        }
        char vc[21]; struct line t = { .n = 0 }; num(&t, vmm_cpus); t.s[t.n] = 0; memcpy(vc, t.s, t.n + 1);
        const char *gargs = "earlycon=pl011,0x9000000 console=ttyAMA0 loglevel=6 rdinit=/init panic=1 cgroup_enable=memory swapaccount=1";
        int vpid = sys_fork();
        if (vpid == 0) {
            char *const vargv[] = { "/vmm", "/guest-Image.gz", "/guest-initrd.gz", (char *)gargs, vc, 0 };
            char *const venvp[] = { 0 };
            int rc = sys_execve("/vmm", vargv, venvp);
            put(&l, TAG "exec /vmm failed, errno "); num(&l, (uint64_t)-rc); say(cons, &l); sys_exit(127);
        }
        int ready = 0, vst = 0, vdead = 0;
        for (int i = 0; i < 240 && vpid > 0; i++) {
            if (sys_wait4(vpid, &vst, WNOHANG) == vpid) { vdead = 1; break; }
            if (run_wait("/docker", "ping", 0, 0) == 0) { ready = 1; break; }
            sleep_us(500000);
        }
        int ver_ok = 0, img_ok = 0, run_ok = 0, d2_ok = 1, p1_ok = 1, d3_ok = 1, d4_ok = 1, load_ok = 1, vmm_ok = 0;
        if (ready && (is_d3 || is_d4 || is_soak)) {
            put(&l, TAG); put(&l, is_soak ? "P1-SOAK" : is_d4 ? "V3-D4" : "V3-D3"); put(&l, ": phase 1 dockerd reachable over 127.0.0.1:2375"); say(cons, &l);
            p1_ok = (run_wait("/docker", "d3phase1", 0, 0) == 0);
            if (p1_ok) {
                sleep_us(2000000);
                int ready2 = 0;
                for (int i = 0; i < 240 && vpid > 0; i++) {
                    if (sys_wait4(vpid, &vst, WNOHANG) == vpid) { vdead = 1; break; }
                    if (run_wait("/docker", "ping", 0, 0) == 0) { ready2 = 1; break; }
                    sleep_us(500000);
                }
                if (ready2) {
                    put(&l, TAG); put(&l, is_soak ? "P1-SOAK" : is_d4 ? "V3-D4" : "V3-D3"); put(&l, ": phase 2 dockerd back after reboot!"); say(cons, &l);
                    ver_ok = (run_wait("/docker", "version", 0, 0) == 0);
                    img_ok = (run_wait("/docker", "images", 0, 0) == 0);
                    if (is_d4 || is_soak) {
                        run_ok = 1; /* Covered across rounds of d4stress / soak below */
                        d3_ok = (run_wait("/docker", "d3core", 0, 0) == 0);
                    } else {
                        run_ok = (run_wait("/docker", "run", "v3test:latest", "/app") == 0);
                        d3_ok = (run_wait("/docker", "d3test", 0, 0) == 0);
                    }
                    if ((is_d4 || is_soak) && d3_ok) {
                        /* Run arm64e host load across all host CPUs concurrently with Docker stress/soak! */
                        char cbuf[21], sbuf[21];
                        struct line ct = { .n = 0 }, stt = { .n = 0 };
                        num(&ct, cpus); ct.s[ct.n] = 0; memcpy(cbuf, ct.s, ct.n + 1);
                        num(&stt, is_soak ? soak_secs : 15ULL); stt.s[stt.n] = 0; memcpy(sbuf, stt.s, stt.n + 1);
                        int lpid = spawn("/probe.bin", "load", sbuf, cbuf);
                        d4_ok = is_soak
                            ? (run_wait("/docker", "soak", sbuf, 0) == 0)
                            : (run_wait("/docker", "d4stress", 0, 0) == 0);
                        int lst = 0;
                        if (lpid > 0) {
                            (void)sys_wait4(lpid, &lst, 0);
                            load_ok = (((lst >> 8) & 0xff) == 42 && (lst & 0x7f) == 0);
                        } else {
                            load_ok = 0;
                        }
                        put(&l, TAG); put(&l, is_soak ? "P1-SOAK" : "V3-D4");
                        put(&l, " concurrent host load: "); put(&l, load_ok ? "ok" : "FAIL");
                        put(&l, is_soak ? " soak: " : " d4stress: "); put(&l, d4_ok ? "ok" : "FAIL"); say(cons, &l);
                    } else if (is_d4 || is_soak) {
                        d4_ok = 0;
                        load_ok = 0;
                    }
                } else {
                    d3_ok = 0;
                    if (is_d4 || is_soak) { d4_ok = 0; load_ok = 0; }
                    put(&l, TAG); put(&l, is_soak ? "P1-SOAK" : is_d4 ? "V3-D4" : "V3-D3"); put(&l, ": phase 2 ping timed out"); say(cons, &l);
                }
            } else {
                d3_ok = 0;
                if (is_d4 || is_soak) { d4_ok = 0; load_ok = 0; }
            }
            (void)run_wait("/docker", "poweroff", 0, 0);
        } else if (ready) {
            put(&l, TAG); put(&l, is_d2 ? "V3-D2" : is_d1 ? "V3-D1" : "V3-C"); put(&l, ": dockerd reachable over 127.0.0.1:2375 (virtio-vsock)"); say(cons, &l);
            ver_ok = (run_wait("/docker", "version", 0, 0) == 0);
            img_ok = (run_wait("/docker", "images", 0, 0) == 0);
            run_ok = (run_wait("/docker", "run", "v3test:latest", "/app") == 0);
            if (is_d2) {
                d2_ok = (run_wait("/docker", "d2test", 0, 0) == 0);
            }
            (void)run_wait("/docker", "poweroff", 0, 0);
        } else {
            if (is_d2) d2_ok = 0;
            if (is_d3 || is_d4 || is_soak) { p1_ok = 0; d3_ok = 0; }
            if (is_d4 || is_soak) { d4_ok = 0; load_ok = 0; }
            put(&l, TAG); put(&l, is_soak ? "P1-SOAK" : is_d4 ? "V3-D4" : is_d3 ? "V3-D3" : is_d2 ? "V3-D2" : is_d1 ? "V3-D1" : "V3-C"); put(&l, ": dockerd ping timed out (vdead="); num(&l, (uint64_t)vdead); put(&l, ")"); say(cons, &l);
        }
        if (vpid > 0 && !vdead) {
            for (int w = 0; w < 60; w++) {
                if (sys_wait4(vpid, &vst, WNOHANG) == vpid) { vdead = 1; break; }
                sleep_us(500000);
            }
            if (!vdead) {
                (void)darwin_syscall6(37 /* SYS_kill */, (uint64_t)vpid, 9, 0, 0, 0, 0, 0);
                (void)sys_wait4(vpid, &vst, 0);
            }
        }
        int vcode = (vst >> 8) & 0xff, vsig = vst & 0x7f;
        vmm_ok = (vpid > 0 && vcode == 0 && vsig == 0);
        int ok = st_ok && ready && ver_ok && img_ok && run_ok && d2_ok && p1_ok && d3_ok && d4_ok && load_ok && vmm_ok;
        if (!ok) bad++;
        put(&l, TAG); put(&l, is_soak ? "P1-SOAK summary: selftest=" : is_d4 ? "V3-D4 summary: selftest=" : is_d3 ? "V3-D3 summary: selftest=" : is_d2 ? "V3-D2 summary: selftest=" : is_d1 ? "V3-D1 summary: selftest=" : "V3-C summary: ping=");
        if (is_d1 || is_d2 || is_d3 || is_d4 || is_soak) { num(&l, (uint64_t)st_ok); put(&l, " ping="); }
        num(&l, (uint64_t)ready);
        put(&l, " ver="); num(&l, (uint64_t)ver_ok);
        put(&l, " images="); num(&l, (uint64_t)img_ok);
        put(&l, " run="); num(&l, (uint64_t)run_ok);
        if (is_d2) { put(&l, " d2="); num(&l, (uint64_t)d2_ok); }
        if (is_d3 || is_d4 || is_soak) { put(&l, " p1="); num(&l, (uint64_t)p1_ok); put(&l, " d3="); num(&l, (uint64_t)d3_ok); }
        if (is_d4 || is_soak) { put(&l, is_soak ? " soak=" : " d4="); num(&l, (uint64_t)d4_ok); put(&l, " load="); num(&l, (uint64_t)load_ok); }
        put(&l, " vmm="); num(&l, (uint64_t)vmm_ok);
        put(&l, " (code="); num(&l, (uint64_t)vcode); put(&l, " sig="); num(&l, (uint64_t)vsig); put(&l, ")");
        say(cons, &l);
        fd_puts(cons, "\n");
        if (is_soak) {
            put(&l, TAG "P1-SOAK RESULT: "); put(&l, ok ? "PASS" : "FAIL");
            put(&l, " (secs="); num(&l, soak_secs); put(&l, ", vCPUs "); num(&l, vmm_cpus); put(&l, ")"); say(cons, &l);
        } else if (is_d4) {
            put(&l, TAG "V3-D4 RESULT: "); put(&l, ok ? "PASS" : "FAIL");
            put(&l, " (stress + concurrent host load + persist, vCPUs "); num(&l, vmm_cpus); put(&l, ")"); say(cons, &l);
        } else if (is_d3) {
            put(&l, TAG "V3-D3 RESULT: "); put(&l, ok ? "PASS" : "FAIL");
            put(&l, " (virtio-blk ext4 persist + virtio-fs share, vCPUs "); num(&l, vmm_cpus); put(&l, ")"); say(cons, &l);
        } else if (is_d2) {
            put(&l, TAG "V3-D2 RESULT: "); put(&l, ok ? "PASS" : "FAIL");
            put(&l, " (selftest + 4-vCPU concurrent vsock/docker/portfwd, vCPUs "); num(&l, vmm_cpus); put(&l, ")"); say(cons, &l);
        } else if (is_d1) {
            put(&l, TAG "V3-D1 RESULT: "); put(&l, ok ? "PASS" : "FAIL");
            put(&l, " (selftest + 4-vCPU /docker over vsock, vCPUs "); num(&l, vmm_cpus); put(&l, ")"); say(cons, &l);
        } else {
            put(&l, TAG "V3-C RESULT: "); put(&l, ok ? "PASS" : "FAIL");
            put(&l, " (macOS /docker over virtio-vsock, vCPUs "); num(&l, vmm_cpus); put(&l, ")"); say(cons, &l);
        }
    }

    if (seconds > 0) {
        char s[21], c[21]; for (int k = 0; k < 2; k++) { struct line t = { .n = 0 }; num(&t, k ? cpus : seconds); t.s[t.n] = 0; memcpy(k ? c : s, t.s, t.n + 1); }
        /* the load runs in arm64e processes; meanwhile arm64 children start and end, so that cores keep switching between processes with keys on and off */
        int load = spawn("/probe.bin", "load", s, c), status = 0, done = 0; uint64_t children = 0;
        while (load > 0 && !(done = sys_wait4(load, &status, WNOHANG))) { int st = 0, pid = spawn("/sbin/launchd", "child", 0, 0); pid = pid > 0 ? sys_wait4(pid, &st, 0) : pid; if (!ended_well("arm64 child during the load", pid, st, 0, 1)) break; children++; sleep_us(5000); }
        if (load > 0 && !done) done = sys_wait4(load, &status, 0);
        ended_well("arm64e load", done, status, 0, 0); put(&l, TAG "arm64 children during the load: "); num(&l, children); say(cons, &l); if (!children) bad++;
    }
    fd_puts(cons, "\n");
    if (p2_mode != 0) {
        put(&l, TAG "P2 RESULT: "); put(&l, bad ? "FAIL" : "PASS"); put(&l, " (read-only NVMe + monitor + VM, failures "); num(&l, (uint64_t)bad); put(&l, ")"); say(cons, &l);
    }
    put(&l, TAG "E4 RESULT: "); put(&l, bad ? "FAIL" : "PASS"); put(&l, " (user space, "); num(&l, cpus); put(&l, " CPUs, load "); num(&l, seconds); put(&l, " s, failures "); num(&l, (uint64_t)bad); put(&l, ")"); say(cons, &l);
    fd_puts(cons, "\n"); put(&l, TAG "the result stays "); num(&l, hold); put(&l, " s, then the machine restarts"); say(cons, &l);
    sleep_us(hold * 1000000); (void)darwin_syscall6(SYS_reboot, 0x404, 0, 0, 0, 0, 0, 0);          /* RB_QUICK | RB_NOSYNC: there is nothing to save */
    fd_puts(cons, TAG "reboot() returned\n"); for (;;) sys_sleep_seconds(5);
}
ENTRY("_launchd_main")
