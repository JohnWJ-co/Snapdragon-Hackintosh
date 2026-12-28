/* Clean-room Unix domain socket manager for P5 x1e-docker-vmm.
 * - Creates socket inside user-controlled directory with strict mode 0600.
 * - Never listens on TCP 2375.
 * - On startup, removes stale socket ONLY if it is a S_ISSOCK owned by geteuid().
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

int x1e_unix_sock_listen(const char *path) {
    if (!path || strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        return -EINVAL;
    }
    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            fprintf(stderr, "[sock] REFUSING to remove non-socket path: %s\n", path);
            return -EEXIST;
        }
        if (st.st_uid != geteuid()) {
            fprintf(stderr, "[sock] REFUSING to remove socket owned by uid %u (we are %u)\n",
                    (unsigned)st.st_uid, (unsigned)geteuid());
            return -EPERM;
        }
        if (unlink(path) != 0) {
            return -errno;
        }
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -errno;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

    mode_t old_umask = umask(0177);
    int rc = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
    umask(old_umask);
    if (rc != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    if (chmod(path, 0600) != 0) {
        int e = errno;
        close(fd);
        unlink(path);
        return -e;
    }
    if (listen(fd, 64) != 0) {
        int e = errno;
        close(fd);
        unlink(path);
        return -e;
    }
    return fd;
}

#ifdef TEST_UNIX_SOCK
#include <assert.h>
#include <stdlib.h>
int main(void) {
    char dir[] = "/tmp/x1e-sock-test.XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char spath[256], regpath[256];
    snprintf(spath, sizeof(spath), "%s/docker.sock", dir);
    snprintf(regpath, sizeof(regpath), "%s/not_a_sock", dir);

    /* 1. Refuses to delete a regular file */
    FILE *fp = fopen(regpath, "w");
    assert(fp != NULL);
    fclose(fp);
    assert(x1e_unix_sock_listen(regpath) == -EEXIST);
    unlink(regpath);

    /* 2. Creates 0600 socket and replaces stale socket owned by self */
    int fd1 = x1e_unix_sock_listen(spath);
    assert(fd1 >= 0);
    struct stat st;
    assert(lstat(spath, &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600);
    close(fd1); /* Simulate kill -9 leaving stale socket */
    int fd2 = x1e_unix_sock_listen(spath);
    assert(fd2 >= 0);
    close(fd2);
    unlink(spath);
    rmdir(dir);
    printf("UNIX_SOCK UNIT TEST: PASS (mode=0600, stale-owned cleaned, non-sock refused)\n");
    return 0;
}
#endif
