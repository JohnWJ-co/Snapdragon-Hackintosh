/* Static ARM64 program executed inside runc / docker containers (Stage B, C, D2).
 * No args: prints CONTAINER_MSG (backward compatible with V3-B/V3-C/D1).
 *   /app httpd <port> <label>       HTTP/1.1 keep-alive server with /, /big (1 MiB), /peer?ip=X&port=Y
 *   /app logstream <count> <ms>     Emits timestamped lines for `logs -f` chunked streaming test
 *   /app echo-stdin                 Interactive stdin echo for `exec` Upgrade: tcp hijack test
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef CONTAINER_MSG
#define CONTAINER_MSG "V3B CONTAINER OK"
#endif

static inline uint8_t big_pattern(uint32_t i) {
    return (uint8_t)((i * 31U + (i >> 8) + 0x5AU) & 0xFFU);
}

static ssize_t write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = write(fd, p + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pf = { .fd = fd, .events = POLLOUT };
                if (poll(&pf, 1, 15000) <= 0) return -1;
                continue;
            }
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return (ssize_t)sent;
}

static int fetch_peer(const char *ip, int port, char *out, size_t cap) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, ip, &sa.sin_addr) != 1) { close(fd); return -2; }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) { close(fd); return -3; }
    const char *req = "GET / HTTP/1.1\r\nHost: peer\r\nConnection: close\r\n\r\n";
    if (write_all(fd, req, strlen(req)) < 0) { close(fd); return -4; }
    char buf[1024];
    size_t got = 0;
    while (got < sizeof(buf) - 1) {
        ssize_t n = read(fd, buf + got, sizeof(buf) - 1 - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    buf[got] = 0;
    close(fd);
    const char *sep = strstr(buf, "\r\n\r\n");
    const char *body = sep ? (sep + 4) : buf;
    snprintf(out, cap, "PEER-OK: %s", body);
    return 0;
}

static int run_httpd(int port, const char *label) {
    signal(SIGPIPE, SIG_IGN);
    char host[128] = {0};
    (void)gethostname(host, sizeof(host) - 1);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket"); return 1; }
    int one = 1;
    (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0) { perror("bind"); return 2; }
    if (listen(lfd, 16) != 0) { perror("listen"); return 3; }

    printf("HTTPD READY %s port=%d host=%s\n", label, port, host);
    fflush(stdout);

    struct client {
        int fd;
        char buf[4096];
        size_t len;
        int reqs;
    } cs[16];
    for (int i = 0; i < 16; i++) { cs[i].fd = -1; cs[i].len = 0; cs[i].reqs = 0; }

    uint8_t chunk[16384];
    for (;;) {
        struct pollfd pfds[17];
        int map[17];
        nfds_t nf = 0;
        pfds[nf].fd = lfd; pfds[nf].events = POLLIN; pfds[nf].revents = 0; map[nf] = -1; nf++;
        for (int i = 0; i < 16; i++) {
            if (cs[i].fd >= 0) {
                pfds[nf].fd = cs[i].fd;
                pfds[nf].events = POLLIN;
                pfds[nf].revents = 0;
                map[nf] = i;
                nf++;
            }
        }
        int pr = poll(pfds, nf, 1000);
        if (pr <= 0) continue;

        if (pfds[0].revents & POLLIN) {
            int cfd = accept(lfd, NULL, NULL);
            if (cfd >= 0) {
                int placed = 0;
                for (int i = 0; i < 16; i++) {
                    if (cs[i].fd < 0) {
                        cs[i].fd = cfd;
                        cs[i].len = 0;
                        cs[i].reqs = 0;
                        placed = 1;
                        break;
                    }
                }
                if (!placed) close(cfd);
            }
        }

        for (nfds_t k = 1; k < nf; k++) {
            if (!(pfds[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            struct client *cl = &cs[map[k]];
            if (cl->fd < 0) continue;
            ssize_t n = read(cl->fd, cl->buf + cl->len, sizeof(cl->buf) - 1 - cl->len);
            if (n <= 0) { close(cl->fd); cl->fd = -1; continue; }
            cl->len += (size_t)n;
            cl->buf[cl->len] = 0;

            for (;;) {
                char *end = strstr(cl->buf, "\r\n\r\n");
                if (!end) break;
                size_t req_len = (size_t)(end - cl->buf) + 4;
                char header[2048];
                size_t hlen = req_len < sizeof(header) - 1 ? req_len : sizeof(header) - 1;
                memcpy(header, cl->buf, hlen);
                header[hlen] = 0;

                int close_after = (strcasestr(header, "Connection: close") != NULL);
                cl->reqs++;

                if (strncmp(header, "GET /big ", 9) == 0) {
                    const uint32_t total = 1048576U; /* 1 MiB */
                    char resp[256];
                    int rlen = snprintf(resp, sizeof(resp),
                        "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %u\r\nConnection: %s\r\n\r\n",
                        total, close_after ? "close" : "keep-alive");
                    if (write_all(cl->fd, resp, (size_t)rlen) < 0) { close(cl->fd); cl->fd = -1; break; }
                    int fail = 0;
                    for (uint32_t off = 0; off < total; ) {
                        uint32_t sz = total - off;
                        if (sz > sizeof(chunk)) sz = sizeof(chunk);
                        for (uint32_t i = 0; i < sz; i++) chunk[i] = big_pattern(off + i);
                        if (write_all(cl->fd, chunk, sz) < 0) { fail = 1; break; }
                        off += sz;
                    }
                    if (fail) { close(cl->fd); cl->fd = -1; break; }
                } else if (strncmp(header, "GET /peer?", 10) == 0) {
                    char ip[64] = {0};
                    int pport = 80;
                    const char *ip_p = strstr(header, "ip=");
                    if (ip_p) {
                        ip_p += 3;
                        size_t j = 0;
                        while (*ip_p && *ip_p != '&' && *ip_p != ' ' && j < sizeof(ip) - 1) ip[j++] = *ip_p++;
                    }
                    const char *pt_p = strstr(header, "port=");
                    if (pt_p) pport = atoi(pt_p + 5);
                    char body[1024];
                    int prc = fetch_peer(ip, pport, body, sizeof(body));
                    if (prc != 0) snprintf(body, sizeof(body), "PEER-ERR rc=%d ip=%s port=%d\n", prc, ip, pport);
                    char resp[1280];
                    int rlen = snprintf(resp, sizeof(resp),
                        "HTTP/1.1 %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: %s\r\n\r\n%s",
                        prc == 0 ? "200 OK" : "502 Bad Gateway", strlen(body),
                        close_after ? "close" : "keep-alive", body);
                    if (write_all(cl->fd, resp, (size_t)rlen) < 0) { close(cl->fd); cl->fd = -1; break; }
                } else {
                    char body[256];
                    snprintf(body, sizeof(body), "HTTPD %s host=%s req=%d\n", label, host, cl->reqs);
                    char resp[512];
                    int rlen = snprintf(resp, sizeof(resp),
                        "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: %s\r\n\r\n%s",
                        strlen(body), close_after ? "close" : "keep-alive", body);
                    if (write_all(cl->fd, resp, (size_t)rlen) < 0) { close(cl->fd); cl->fd = -1; break; }
                }

                memmove(cl->buf, cl->buf + req_len, cl->len - req_len);
                cl->len -= req_len;
                cl->buf[cl->len] = 0;

                if (close_after) { close(cl->fd); cl->fd = -1; break; }
            }
        }
    }
    return 0;
}

static int run_logstream(int count, int interval_ms) {
    for (int i = 1; i <= count; i++) {
        printf("LOGLINE %d/%d pid=%d\n", i, count, (int)getpid());
        fflush(stdout);
        if (i < count && interval_ms > 0) usleep((useconds_t)interval_ms * 1000U);
    }
    return 0;
}

static int run_echo_stdin(void) {
    char line[512];
    while (fgets(line, sizeof(line), stdin) != NULL) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (strcmp(line, "QUIT") == 0) {
            printf("EXEC-BYE\n");
            fflush(stdout);
            return 0;
        }
        printf("EXEC-ECHO: %s\n", line);
        fflush(stdout);
    }
    printf("EXEC-BYE\n");
    fflush(stdout);
    return 0;
}

static inline uint8_t vol_pattern(uint32_t i) {
    return (uint8_t)((i * 23U + (i >> 7) + 0x3CU) & 0xFFU);
}

static int run_voltest(const char *dir, int verify_only) {
    char p_host[256], p_txt[256], p_bin[256];
    snprintf(p_host, sizeof(p_host), "%s/from_host.txt", dir);
    snprintf(p_txt, sizeof(p_txt), "%s/from_container.txt", dir);
    snprintf(p_bin, sizeof(p_bin), "%s/from_container.bin", dir);

    /* 1. Read and verify host->container file. */
    int fd = open(p_host, O_RDONLY);
    if (fd < 0) { printf("VOLTEST FAIL: open %s errno=%d\n", p_host, errno); return 1; }
    char hbuf[256];
    ssize_t hn = read(fd, hbuf, sizeof(hbuf) - 1);
    close(fd);
    if (hn <= 0) { printf("VOLTEST FAIL: empty %s\n", p_host); return 2; }
    hbuf[hn] = 0;
    if (!strstr(hbuf, "X1E-HOST-SHARE-OK")) {
        printf("VOLTEST FAIL: bad host content: %s\n", hbuf);
        return 3;
    }

    const uint32_t total = 256U * 1024U;
    uint8_t buf[4096];

    if (!verify_only) {
        /* 2. Write container->host text + 256 KiB deterministic binary + fsync. */
        char host[128] = {0};
        (void)gethostname(host, sizeof(host) - 1);
        char msg[256];
        int mn = snprintf(msg, sizeof(msg), "X1E-CONTAINER-WRITE-OK:pid=%d:host=%s\n", (int)getpid(), host);
        fd = open(p_txt, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) { printf("VOLTEST FAIL: create %s errno=%d\n", p_txt, errno); return 4; }
        if (write_all(fd, msg, (size_t)mn) < 0 || fsync(fd) != 0) {
            close(fd); printf("VOLTEST FAIL: write %s errno=%d\n", p_txt, errno); return 5;
        }
        close(fd);

        fd = open(p_bin, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) { printf("VOLTEST FAIL: create %s errno=%d\n", p_bin, errno); return 6; }
        for (uint32_t off = 0; off < total; off += 4096U) {
            for (uint32_t k = 0; k < 4096U; k++) buf[k] = vol_pattern(off + k);
            if (write_all(fd, buf, 4096U) < 0) { close(fd); printf("VOLTEST FAIL: write bin errno=%d\n", errno); return 7; }
        }
        if (fsync(fd) != 0) { close(fd); printf("VOLTEST FAIL: fsync bin errno=%d\n", errno); return 8; }
        close(fd);
    }

    /* 3. Read back container files and verify byte-for-byte. */
    fd = open(p_txt, O_RDONLY);
    if (fd < 0) { printf("VOLTEST FAIL: reopen %s errno=%d\n", p_txt, errno); return 9; }
    char tbuf[256];
    ssize_t tn = read(fd, tbuf, sizeof(tbuf) - 1);
    close(fd);
    if (tn <= 0) { printf("VOLTEST FAIL: empty %s\n", p_txt); return 10; }
    tbuf[tn] = 0;
    if (!strstr(tbuf, "X1E-CONTAINER-WRITE-OK")) { printf("VOLTEST FAIL: bad container txt\n"); return 11; }

    fd = open(p_bin, O_RDONLY);
    if (fd < 0) { printf("VOLTEST FAIL: reopen %s errno=%d\n", p_bin, errno); return 12; }
    for (uint32_t off = 0; off < total; off += 4096U) {
        size_t got = 0;
        while (got < 4096U) {
            ssize_t n = read(fd, buf + got, 4096U - got);
            if (n <= 0) { close(fd); printf("VOLTEST FAIL: short read at %u\n", off); return 13; }
            got += (size_t)n;
        }
        for (uint32_t k = 0; k < 4096U; k++) {
            if (buf[k] != vol_pattern(off + k)) {
                close(fd); printf("VOLTEST FAIL: mismatch at %u\n", off + k); return 14;
            }
        }
    }
    close(fd);
    printf("%s OK (dir=%s, bin=262144)\n", verify_only ? "VOLREAD" : "VOLTEST", dir);
    fflush(stdout);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 3 && strcmp(argv[1], "voltest") == 0) {
        return run_voltest(argv[2], 0);
    }
    if (argc >= 3 && strcmp(argv[1], "volread") == 0) {
        return run_voltest(argv[2], 1);
    }
    if (argc >= 4 && strcmp(argv[1], "httpd") == 0) {
        return run_httpd(atoi(argv[2]), argv[3]);
    }
    if (argc >= 2 && strcmp(argv[1], "logstream") == 0) {
        int cnt = argc >= 3 ? atoi(argv[2]) : 5;
        int ms = argc >= 4 ? atoi(argv[3]) : 100;
        return run_logstream(cnt, ms);
    }
    if (argc >= 2 && strcmp(argv[1], "echo-stdin") == 0) {
        return run_echo_stdin();
    }
    char host[128] = {0};
    (void)gethostname(host, sizeof(host) - 1);
    printf("%s (pid=%d, uid=%d, host=%s)\n", CONTAINER_MSG, (int)getpid(), (int)getuid(), host);
    fflush(stdout);
    return 0;
}
