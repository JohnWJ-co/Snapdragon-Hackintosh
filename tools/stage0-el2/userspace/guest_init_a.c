/* Minimal static ARM64 Linux /init for Stage A (V3.3) verification inside our EL2 monitor VMM. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int count_cpus(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 0;
}

static uint64_t read_timer_irqs(void) {
    FILE *f = fopen("/proc/interrupts", "r");
    if (!f) return 0;
    char line[512];
    uint64_t total = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "arch_timer") || strstr(line, "virtual")) {
            char *p = strchr(line, ':');
            if (!p) continue;
            p++;
            for (;;) {
                while (*p == ' ' || *p == '\t') p++;
                if (*p < '0' || *p > '9') break;
                total += strtoull(p, &p, 10);
            }
        }
    }
    fclose(f);
    return total;
}

int main(void) {
    (void)mount("proc", "/proc", "proc", 0, NULL);
    (void)mount("sysfs", "/sys", "sysfs", 0, NULL);
    (void)mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);

    struct utsname u;
    memset(&u, 0, sizeof(u));
    (void)uname(&u);

    uint64_t t0 = now_ms();
    uint64_t irq0 = read_timer_irqs();
    printf("V3A GUEST: Linux is up! %s %s %s, cpus=%d\n", u.sysname, u.release, u.machine, count_cpus());
    fflush(stdout);

    /* Simple CPU + memory sanity check */
    volatile uint64_t sum = 0;
    for (uint64_t i = 1; i <= 10000; i++) sum += i;

    /* Timer sleep check: 100 ms */
    struct timespec req = { .tv_sec = 0, .tv_nsec = 100000000L };
    nanosleep(&req, NULL);
    uint64_t dt = now_ms() - t0;
    uint64_t irq1 = read_timer_irqs();

    int ok = (sum == 50005000ULL) && (dt >= 80 && dt <= 5000) && (irq1 > irq0);
    printf("V3A GUEST: sum=%llu dt=%llu ms irqs=%llu->%llu\n",
           (unsigned long long)sum, (unsigned long long)dt,
           (unsigned long long)irq0, (unsigned long long)irq1);
    printf("V3A GUEST RESULT: %s\n", ok ? "PASS" : "FAIL");
    fflush(stdout);

    sync();
    reboot(RB_POWER_OFF);
    for (;;) sleep(1);
    return ok ? 0 : 1;
}
