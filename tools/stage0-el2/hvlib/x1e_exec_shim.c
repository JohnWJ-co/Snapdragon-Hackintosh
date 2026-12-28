/*
 * x1e_exec_shim.c — 极简净室 execve 透明代理。
 *
 * 作用：macOS LaunchServices（双击 App / Dock / Spotlight / `open -a`）在启动 GUI App
 * 时会剥离 DYLD_* 环境变量。将原版签名二进制保留在同目录 `<exe>.real`（同处
 * `Contents/MacOS/` 下，CFBundleGetMainBundle() 与全部 bundle 相对路径 100% 不变，
 * 且 100% 保留原版代码签名与全部 Entitlements），本代理设置 X1E 净室
 * Hypervisor.framework 路径与 39-bit VA statfs 兼容库后，原地 execve 执行 `<exe>.real`。
 */

#include <errno.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char **environ;

int main(int argc, char **argv) {
    (void)argc;
    char self_path[PATH_MAX];
    uint32_t sz = (uint32_t)sizeof(self_path);
    if (_NSGetExecutablePath(self_path, &sz) != 0) {
        fprintf(stderr, "x1e_exec_shim: _NSGetExecutablePath failed\n");
        return 127;
    }

    char real_path[PATH_MAX];
    int n = snprintf(real_path, sizeof(real_path), "%s.real", self_path);
    if (n <= 0 || (size_t)n >= sizeof(real_path)) {
        fprintf(stderr, "x1e_exec_shim: path too long\n");
        return 127;
    }

    const char *hv_root = getenv("X1E_HV_ROOT");
    if (!hv_root || hv_root[0] == '\0') {
        hv_root = "/usr/local/lib/x1ehv";
    }

    setenv("DYLD_FRAMEWORK_PATH", hv_root, 1);

    char va39_lib[PATH_MAX];
    snprintf(va39_lib, sizeof(va39_lib), "%s/libx1e_va39_compat.dylib", hv_root);
    if (access(va39_lib, R_OK) == 0) {
        setenv("DYLD_INSERT_LIBRARIES", va39_lib, 1);
    }
    if (!getenv("X1E_STATFS_MAX_GIB")) {
        setenv("X1E_STATFS_MAX_GIB", "64", 1);
    }

    execve(real_path, argv, environ);
    fprintf(stderr, "x1e_exec_shim: execve(%s) failed: %s\n", real_path, strerror(errno));
    return 127;
}
