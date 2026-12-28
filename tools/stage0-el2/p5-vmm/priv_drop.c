/* Clean-room privilege drop helper for x1e-docker-vmm.
 * On X1E target: process starts as root, opens /dev/x1evm FIRST (since the kernel binds
 * the VM to the opener's vm_map), then calls x1e_drop_privileges(uid, gid) in the SAME
 * process BEFORE touching any Unix socket, image file, or shared directory.
 * Verifies irreversibility by asserting setuid(0) fails and geteuid() == target_uid.
 */
#include <errno.h>
#include <grp.h>
#include <stdio.h>
#include <unistd.h>

int x1e_drop_privileges(uid_t target_uid, gid_t target_gid) {
    if (target_uid == 0) {
        fprintf(stderr, "[priv-drop] REFUSING to drop to uid 0\n");
        return -EINVAL;
    }
    if (geteuid() != 0) {
        /* Already non-root (e.g., M1 Max Apple Hypervisor.framework mode). */
        return (geteuid() == target_uid) ? 0 : -EPERM;
    }
    if (setgroups(1, &target_gid) != 0) {
        return -errno;
    }
    if (setgid(target_gid) != 0) {
        return -errno;
    }
    if (setuid(target_uid) != 0) {
        return -errno;
    }
    /* Verify we are permanently dropped and cannot regain root. */
    if (geteuid() != target_uid || getuid() != target_uid ||
        getegid() != target_gid || getgid() != target_gid) {
        return -EPERM;
    }
    if (setuid(0) == 0 || seteuid(0) == 0) {
        fprintf(stderr, "[priv-drop] FATAL: regained root after drop!\n");
        return -EPERM;
    }
    return 0;
}

#ifdef TEST_PRIV_DROP
#include <assert.h>
int main(void) {
    /* 1. Refuses uid 0 */
    assert(x1e_drop_privileges(0, 0) == -EINVAL);
    /* 2. Non-root matching current euid succeeds (no-op) */
    if (geteuid() != 0) {
        assert(x1e_drop_privileges(geteuid(), getegid()) == 0);
        assert(x1e_drop_privileges(geteuid() + 1, getegid()) == -EPERM);
    }
    printf("PRIV_DROP UNIT TEST: PASS\n");
    return 0;
}
#endif
