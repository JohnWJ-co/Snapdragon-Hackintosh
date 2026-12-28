/*
 * x1e_va39_compat.c — 39-bit 用户态地址空间（4 KiB 页 XNU）statfs 容量钳位兼容库。
 *
 * 背景：4 KiB 页 arm64 XNU（39-bit 用户 VA，上限 512 GiB）上，部分 VMM（如 OrbStack
 * filemap）会根据宿主机根卷总容量（例如 787 GiB）创建同尺寸稀疏磁盘镜像并对整文件
 * 调用 mach_vm_map，必然触发 KERN_NO_SPACE (3)。
 * 本净室库通过标准 Mach-O __DATA,__interpose 将 statfs / fstatfs 报告的总块数钳位
 * 在安全上限内（默认 64 GiB，可用环境变量 X1E_STATFS_MAX_GIB 调整，0 表示禁用），
 * 无需修改或重签目标二进制，也无需改动宿主机分区表。
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <unistd.h>

#define X1E_DYLD_INTERPOSE(_replacement, _replacee) \
    __attribute__((used)) static struct { \
        const void *replacement; \
        const void *replacee; \
    } _x1e_interpose_##_replacee \
    __attribute__((section("__DATA,__interpose"))) = { \
        (const void *)(unsigned long)&_replacement, \
        (const void *)(unsigned long)&_replacee \
    };

static int x1e_should_clamp_process(void) {
    static int cached = -1;
    if (cached >= 0) {
        return cached;
    }
    const char *force = getenv("X1E_STATFS_ALL_PROCS");
    if (force && force[0] == '1') {
        cached = 1;
        return cached;
    }
    const char *prog = getprogname();
    if (prog && (strstr(prog, "OrbStack") != NULL || strstr(prog, "orbctl") != NULL)) {
        cached = 1;
    } else {
        cached = 0;
    }
    return cached;
}

static uint64_t x1e_statfs_cap_bytes(void) {
    if (!x1e_should_clamp_process()) {
        return 0;
    }
    const char *env = getenv("X1E_STATFS_MAX_GIB");
    uint64_t gib = 64;
    if (env && env[0] != '\0') {
        unsigned long long v = strtoull(env, NULL, 10);
        if (v == 0) {
            return 0;
        }
        if (v < 4) {
            v = 4;
        } else if (v > 256) {
            v = 256;
        }
        gib = (uint64_t)v;
    }
    return gib << 30;
}

static void x1e_clamp_statfs(struct statfs *buf, const char *tag) {
    static int logged = 0;
    uint64_t cap_bytes = x1e_statfs_cap_bytes();
    if (!buf || cap_bytes == 0 || buf->f_bsize == 0) {
        return;
    }
    uint64_t bsize = (uint64_t)buf->f_bsize;
    uint64_t cap_blocks = cap_bytes / bsize;
    if (cap_blocks == 0 || buf->f_blocks <= cap_blocks) {
        return;
    }
    uint64_t old_blocks = buf->f_blocks;
    buf->f_blocks = cap_blocks;
    if (buf->f_bfree > cap_blocks) {
        buf->f_bfree = cap_blocks;
    }
    if (buf->f_bavail > cap_blocks) {
        buf->f_bavail = cap_blocks;
    }
    if (!logged && getenv("X1E_HV_DEBUG")) {
        logged = 1;
        FILE *f = fopen("/tmp/x1e_hv.log", "a");
        if (f) {
            fprintf(f, "[x1e-va39 pid=%d] %s clamped %llu GiB -> %llu GiB\n",
                    (int)getpid(), tag,
                    (unsigned long long)((old_blocks * bsize) >> 30),
                    (unsigned long long)(cap_bytes >> 30));
            fclose(f);
        }
    }
}

static int x1e_statfs(const char *path, struct statfs *buf) {
    int rc = statfs(path, buf);
    if (rc == 0) {
        x1e_clamp_statfs(buf, "statfs");
    }
    return rc;
}

static int x1e_fstatfs(int fd, struct statfs *buf) {
    int rc = fstatfs(fd, buf);
    if (rc == 0) {
        x1e_clamp_statfs(buf, "fstatfs");
    }
    return rc;
}

X1E_DYLD_INTERPOSE(x1e_statfs, statfs)
X1E_DYLD_INTERPOSE(x1e_fstatfs, fstatfs)
