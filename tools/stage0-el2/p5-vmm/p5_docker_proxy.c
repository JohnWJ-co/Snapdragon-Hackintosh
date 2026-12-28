/* Clean-room host Docker Unix socket proxy + policy guard + dynamic port forwarder for P5.
 * - Creates Unix socket via unix_sock.c (mode 0600, stale-owned cleanup only, never TCP 2375).
 * - Bridges full HTTP/1.1 requests & responses including:
 *     Content-Length, Transfer-Encoding: chunked, Expect: 100-continue,
 *     streaming (/events, logs -f), and bidirectional Upgrade/hijack (exec -it, attach, buildx session).
 * - Intercepts POST .../containers/create to validate HostConfig.Binds & HostConfig.Mounts (type=bind):
 *     uses x1e_vfs_allow_host_mount(share_root, host_path). Out-of-root mounts (-v /etc:/x, -v /:/x,
 *     escapes via .. or symlinks) return HTTP 403 Forbidden. Allowed mounts rewrite to /mnt/host/<rel>.
 * - Watches /events for container start/die/stop/destroy and dynamically binds/unbinds 127.0.0.1:<HostPort>
 *   forwarding through guest vsock port 2376 (2-byte BE container/guest port header).
 */
#include "p5_common.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_listen_fd = -1;
static volatile int g_proxy_stop = 0;
static pthread_t g_accept_thr;
static pthread_t g_events_thr;
static int g_threads_started = 0;
static char g_share_root[PATH_MAX];
static char g_sock_path[PATH_MAX];

/* ---- Dynamic port forwarding table ---- */
#define MAX_FWD 32
struct fwd_entry {
    int active;
    char cid[80];
    uint16_t host_port;
    uint16_t guest_port;
    int lfd;
    pthread_t thr;
};
static struct fwd_entry g_fwds[MAX_FWD];
static pthread_mutex_t g_fwd_mu = PTHREAD_MUTEX_INITIALIZER;

static int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static void relay_fds(int a, int b) {
    struct pollfd pfds[2];
    int a_eof = 0, b_eof = 0;
    uint8_t buf[32768];
    while (!g_proxy_stop && !(a_eof && b_eof)) {
        int nf = 0;
        if (!a_eof) { pfds[nf].fd = a; pfds[nf].events = POLLIN; pfds[nf].revents = 0; nf++; }
        if (!b_eof) { pfds[nf].fd = b; pfds[nf].events = POLLIN; pfds[nf].revents = 0; nf++; }
        if (nf == 0) break;
        int r = poll(pfds, (nfds_t)nf, 500);
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (r == 0) continue;
        for (int i = 0; i < nf; i++) {
            int src = pfds[i].fd;
            int dst = (src == a) ? b : a;
            if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t n = read(src, buf, sizeof(buf));
                if (n > 0) {
                    if (write_all(dst, buf, (size_t)n) != 0) return;
                } else {
                    if (src == a) { a_eof = 1; shutdown(b, SHUT_WR); }
                    else { b_eof = 1; shutdown(a, SHUT_WR); }
                    if (pfds[i].revents & POLLERR) return;
                }
            }
        }
    }
}

struct fwd_conn_arg {
    int cfd;
    uint16_t guest_port;
};

static void *fwd_conn_thread(void *arg) {
    struct fwd_conn_arg *a = (struct fwd_conn_arg *)arg;
    int cfd = a->cfd;
    uint16_t gport = a->guest_port;
    free(a);
    int vfd = p5_vsock_connect(2376);
    if (vfd < 0) { close(cfd); return NULL; }
    uint8_t hdr[2] = { (uint8_t)(gport >> 8), (uint8_t)(gport & 0xff) };
    if (write_all(vfd, hdr, 2) == 0) {
        relay_fds(cfd, vfd);
    }
    close(vfd);
    close(cfd);
    return NULL;
}

static void *fwd_accept_thread(void *arg) {
    struct fwd_entry *e = (struct fwd_entry *)arg;
    int lfd = e->lfd;
    uint16_t gport = e->guest_port;
    while (!g_proxy_stop) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        struct fwd_conn_arg *ca = (struct fwd_conn_arg *)malloc(sizeof(*ca));
        if (!ca) { close(cfd); continue; }
        ca->cfd = cfd;
        ca->guest_port = gport;
        pthread_t t;
        if (pthread_create(&t, NULL, fwd_conn_thread, ca) == 0) pthread_detach(t);
        else { free(ca); close(cfd); }
    }
    return NULL;
}

static void fwd_add(const char *cid, uint16_t hport, uint16_t gport) {
    pthread_mutex_lock(&g_fwd_mu);
    for (int i = 0; i < MAX_FWD; i++) {
        if (g_fwds[i].active && g_fwds[i].host_port == hport && strcmp(g_fwds[i].cid, cid) == 0) {
            pthread_mutex_unlock(&g_fwd_mu);
            return;
        }
    }
    int slot = -1;
    for (int i = 0; i < MAX_FWD; i++) if (!g_fwds[i].active) { slot = i; break; }
    if (slot < 0) { pthread_mutex_unlock(&g_fwd_mu); return; }

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { pthread_mutex_unlock(&g_fwd_mu); return; }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK); /* STRICTLY 127.0.0.1 only */
    sin.sin_port = htons(hport);
    if (bind(lfd, (struct sockaddr *)&sin, sizeof(sin)) != 0 || listen(lfd, 32) != 0) {
        fprintf(stderr, "[proxy] portfwd bind 127.0.0.1:%u failed: %s\n", hport, strerror(errno));
        close(lfd);
        pthread_mutex_unlock(&g_fwd_mu);
        return;
    }
    struct fwd_entry *e = &g_fwds[slot];
    e->active = 1;
    strncpy(e->cid, cid, sizeof(e->cid) - 1);
    e->host_port = hport;
    e->guest_port = gport;
    e->lfd = lfd;
    if (pthread_create(&e->thr, NULL, fwd_accept_thread, e) == 0) {
        pthread_detach(e->thr);
        fprintf(stderr, "[proxy] portfwd 127.0.0.1:%u -> guest:%u (cid %.12s)\n", hport, gport, cid);
    } else {
        close(lfd);
        e->active = 0;
    }
    pthread_mutex_unlock(&g_fwd_mu);
}

static void fwd_remove_cid(const char *cid) {
    pthread_mutex_lock(&g_fwd_mu);
    for (int i = 0; i < MAX_FWD; i++) {
        if (g_fwds[i].active && strncmp(g_fwds[i].cid, cid, strlen(cid)) == 0) {
            fprintf(stderr, "[proxy] portfwd released 127.0.0.1:%u (cid %.12s)\n",
                    g_fwds[i].host_port, g_fwds[i].cid);
            shutdown(g_fwds[i].lfd, SHUT_RDWR);
            close(g_fwds[i].lfd);
            g_fwds[i].active = 0;
        }
    }
    pthread_mutex_unlock(&g_fwd_mu);
}

static char *guest_http_get(const char *path) {
    int vfd = p5_vsock_connect(2375);
    if (vfd < 0) return NULL;
    char req[512];
    int rlen = snprintf(req, sizeof(req),
                        "GET %s HTTP/1.0\r\nHost: localhost\r\nConnection: close\r\n\r\n", path);
    if (write_all(vfd, req, (size_t)rlen) != 0) { close(vfd); return NULL; }
    size_t cap = 65536, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) { close(vfd); return NULL; }
    for (;;) {
        if (len + 4096 >= cap) {
            cap *= 2;
            if (cap > 1024 * 1024) break;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) break;
            buf = nb;
        }
        ssize_t n = read(vfd, buf + len, cap - len - 1);
        if (n <= 0) break;
        len += (size_t)n;
    }
    close(vfd);
    buf[len] = 0;
    return buf;
}

static void sync_container_ports(const char *cid) {
    char path[256];
    snprintf(path, sizeof(path), "/containers/%s/json", cid);
    char *resp = guest_http_get(path);
    if (!resp) return;
    /* Find "NetworkSettings": ... "Ports":{...} or "PortBindings":{...} */
    const char *p = strstr(resp, "\"PortBindings\":{");
    if (!p) { free(resp); return; }
    p += strlen("\"PortBindings\":{");
    /* Parse entries like "8080/tcp":[{"HostIp":"","HostPort":"18080"}] */
    int depth = 1;
    const char *q = p;
    while (*q && depth > 0) {
        if (*q == '{') depth++;
        else if (*q == '}') { depth--; if (depth == 0) break; }
        if (*q == '"' && isdigit((unsigned char)q[1])) {
            unsigned gport = 0;
            if (sscanf(q + 1, "%u/tcp", &gport) == 1 && gport > 0 && gport < 65536) {
                const char *hp = strstr(q, "\"HostPort\":\"");
                if (hp && hp - q < 160) {
                    unsigned hport = 0;
                    if (sscanf(hp + 12, "%u\"", &hport) == 1 && hport > 0 && hport < 65536) {
                        /* On guest, docker-proxy listens on HostPort (hport) and forwards to container port */
                        fwd_add(cid, (uint16_t)hport, (uint16_t)hport);
                    }
                }
            }
        }
        q++;
    }
    free(resp);
}

static void *events_watch_thread(void *arg) {
    (void)arg;
    while (!g_proxy_stop) {
        int vfd = p5_vsock_connect(2375);
        if (vfd < 0) { sleep(1); continue; }
        const char *req = "GET /events?filters=%7B%22type%22%3A%5B%22container%22%5D%7D HTTP/1.0\r\nHost: localhost\r\n\r\n";
        if (write_all(vfd, req, strlen(req)) != 0) { close(vfd); sleep(1); continue; }
        char line[8192];
        size_t lpos = 0;
        int in_body = 0;
        while (!g_proxy_stop) {
            char ch;
            ssize_t n = read(vfd, &ch, 1);
            if (n <= 0) break;
            if (ch == '\n') {
                line[lpos] = 0;
                if (lpos > 0 && line[lpos - 1] == '\r') line[lpos - 1] = 0;
                if (!in_body) {
                    if (line[0] == 0) in_body = 1;
                } else if (line[0] == '{') {
                    const char *id_k = strstr(line, "\"ID\":\"");
                    if (!id_k) id_k = strstr(line, "\"id\":\"");
                    const char *act_k = strstr(line, "\"Action\":\"");
                    if (!act_k) act_k = strstr(line, "\"status\":\"");
                    if (id_k && act_k) {
                        char cid[80] = {0}, act[40] = {0};
                        sscanf(id_k + 6, "%79[^\"]", cid);
                        const char *colon = strchr(act_k, ':');
                        const char *vs = colon ? strchr(colon + 1, '"') : NULL;
                        if (vs) sscanf(vs + 1, "%39[^\"]", act);
                        if (strcmp(act, "start") == 0) {
                            sync_container_ports(cid);
                        } else if (strcmp(act, "die") == 0 || strcmp(act, "stop") == 0 ||
                                   strcmp(act, "destroy") == 0 || strcmp(act, "kill") == 0) {
                            fwd_remove_cid(cid);
                        }
                    }
                }
                lpos = 0;
            } else if (lpos < sizeof(line) - 1) {
                line[lpos++] = ch;
            }
        }
        close(vfd);
        if (!g_proxy_stop) usleep(500000);
    }
    return NULL;
}

/* ---- Mount policy validation & JSON rewriting for POST .../containers/create ---- */
/* Returns 0 if allowed (out_body has rewritten JSON), -1 if rejected (err_msg filled). */
static int check_and_rewrite_binds(const char *body, char **out_body, char *err_msg, size_t ecap) {
    /* Simple conservative scanner: validates every entry in "Binds":[...] and every bind "Source":"..." */
    size_t cap = strlen(body) * 2 + 1024;
    char *out = (char *)malloc(cap);
    if (!out) return -1;
    size_t op = 0;
    const char *p = body;

    while (*p) {
        /* 1. Handle "Binds":[...] */
        if (strncmp(p, "\"Binds\":[", 9) == 0) {
            memcpy(out + op, p, 9); op += 9; p += 9;
            while (*p && *p != ']') {
                if (*p == '"') {
                    const char *start = p + 1;
                    const char *end = strchr(start, '"');
                    if (!end) break;
                    size_t slen = (size_t)(end - start);
                    char spec[PATH_MAX * 2];
                    if (slen >= sizeof(spec)) { free(out); snprintf(err_msg, ecap, "bind spec too long"); return -1; }
                    memcpy(spec, start, slen); spec[slen] = 0;
                    if (spec[0] == '/') {
                        /* Host bind mount: host_path:container_path[:opts] */
                        char *colon = strchr(spec, ':');
                        if (!colon) { free(out); snprintf(err_msg, ecap, "invalid bind mount"); return -1; }
                        *colon = 0;
                        if (!x1e_vfs_allow_host_mount(g_share_root, spec)) {
                            snprintf(err_msg, ecap, "mount denied: host path '%s' is outside allowed share root '%s'",
                                     spec, g_share_root);
                            free(out);
                            return -1;
                        }
                        char real_h[PATH_MAX];
                        if (!realpath(spec, real_h)) {
                            snprintf(err_msg, ecap, "mount denied: cannot resolve '%s'", spec);
                            free(out);
                            return -1;
                        }
                        size_t rlen = strlen(g_share_root);
                        const char *rel = real_h + rlen;
                        if (*rel == '/') rel++;
                        char rewritten[PATH_MAX * 2];
                        int rn = rel[0] ? snprintf(rewritten, sizeof(rewritten), "/mnt/host/%s:%s", rel, colon + 1)
                                        : snprintf(rewritten, sizeof(rewritten), "/mnt/host:%s", colon + 1);
                        if (rn < 0 || (size_t)rn >= sizeof(rewritten)) { free(out); return -1; }
                        out[op++] = '"';
                        memcpy(out + op, rewritten, (size_t)rn); op += (size_t)rn;
                        out[op++] = '"';
                    } else {
                        /* Named volume: keep verbatim */
                        out[op++] = '"';
                        memcpy(out + op, spec, slen); op += slen;
                        out[op++] = '"';
                    }
                    p = end + 1;
                } else {
                    out[op++] = *p++;
                }
            }
            continue;
        }
        /* 2. Handle "Source":"..." inside "Mounts" when "Type":"bind" nearby */
        if (strncmp(p, "\"Source\":\"/", 11) == 0) {
            const char *start = p + 10;
            const char *end = strchr(start, '"');
            if (end) {
                /* Check if surrounding object has "Type":"bind" */
                const char *obj_s = p;
                while (obj_s > body && *obj_s != '{') obj_s--;
                const char *obj_e = strchr(p, '}');
                if (obj_e) {
                    size_t olen = (size_t)(obj_e - obj_s);
                    char *obj = (char *)malloc(olen + 1);
                    if (obj) {
                        memcpy(obj, obj_s, olen); obj[olen] = 0;
                        int is_bind = (strstr(obj, "\"Type\":\"bind\"") != NULL);
                        free(obj);
                        if (is_bind) {
                            char hpath[PATH_MAX];
                            size_t hlen = (size_t)(end - start);
                            if (hlen >= sizeof(hpath)) { free(out); return -1; }
                            memcpy(hpath, start, hlen); hpath[hlen] = 0;
                            if (!x1e_vfs_allow_host_mount(g_share_root, hpath)) {
                                snprintf(err_msg, ecap, "mount denied: host path '%s' is outside allowed share root '%s'",
                                         hpath, g_share_root);
                                free(out);
                                return -1;
                            }
                            char real_h[PATH_MAX];
                            realpath(hpath, real_h);
                            const char *rel = real_h + strlen(g_share_root);
                            if (*rel == '/') rel++;
                            int rn = snprintf(out + op, cap - op, "\"Source\":\"/mnt/host%s%s\"",
                                              rel[0] ? "/" : "", rel);
                            if (rn > 0) op += (size_t)rn;
                            p = end + 1;
                            continue;
                        }
                    }
                }
            }
        }
        out[op++] = *p++;
    }
    out[op] = 0;
    *out_body = out;
    return 0;
}

static int ci_contains(const char *hay, const char *needle) {
    size_t nl = strlen(needle);
    for (size_t i = 0; hay[i]; i++) {
        size_t j = 0;
        while (j < nl && hay[i + j] && tolower((unsigned char)hay[i + j]) == tolower((unsigned char)needle[j])) j++;
        if (j == nl) return 1;
    }
    return 0;
}

static char *read_chunked_body(int cfd, const char *init, size_t init_len, size_t *out_len) {
    /* Maintain a small reader buffer over init + cfd */
    size_t rcap = init_len + 65536, rlen = init_len, rpos = 0;
    char *rbuf = (char *)malloc(rcap);
    if (!rbuf) return NULL;
    if (init_len > 0) memcpy(rbuf, init, init_len);

    size_t ocap = 65536, olen = 0;
    char *out = (char *)malloc(ocap);
    if (!out) { free(rbuf); return NULL; }

    for (;;) {
        /* Read chunk size line */
        char *nl = NULL;
        while (!nl) {
            for (size_t i = rpos; i + 1 < rlen; i++) {
                if (rbuf[i] == '\r' && rbuf[i + 1] == '\n') { nl = rbuf + i; break; }
            }
            if (nl) break;
            if (rlen == rcap) {
                rcap *= 2;
                if (rcap > 4 * 1024 * 1024) { free(rbuf); free(out); return NULL; }
                char *nr = (char *)realloc(rbuf, rcap);
                if (!nr) { free(rbuf); free(out); return NULL; }
                rbuf = nr;
            }
            ssize_t n = read(cfd, rbuf + rlen, rcap - rlen);
            if (n <= 0) { free(rbuf); free(out); return NULL; }
            rlen += (size_t)n;
        }
        *nl = 0;
        unsigned long csz = strtoul(rbuf + rpos, NULL, 16);
        rpos = (size_t)(nl + 2 - rbuf);
        if (csz == 0) break;
        if (csz > 2 * 1024 * 1024 || olen + csz > 2 * 1024 * 1024) { free(rbuf); free(out); return NULL; }
        /* Ensure csz + 2 bytes available */
        while (rlen - rpos < csz + 2) {
            if (rlen + 65536 > rcap) {
                rcap = rlen + csz + 65536;
                char *nr = (char *)realloc(rbuf, rcap);
                if (!nr) { free(rbuf); free(out); return NULL; }
                rbuf = nr;
            }
            ssize_t n = read(cfd, rbuf + rlen, rcap - rlen);
            if (n <= 0) { free(rbuf); free(out); return NULL; }
            rlen += (size_t)n;
        }
        if (olen + csz + 1 > ocap) {
            while (ocap < olen + csz + 1) ocap *= 2;
            char *no = (char *)realloc(out, ocap);
            if (!no) { free(rbuf); free(out); return NULL; }
            out = no;
        }
        memcpy(out + olen, rbuf + rpos, csz);
        olen += csz;
        rpos += csz + 2;
    }
    free(rbuf);
    out[olen] = 0;
    *out_len = olen;
    return out;
}

static void *client_thread(void *arg) {
    int cfd = *(int *)arg;
    free(arg);
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    /* Read HTTP request headers */
    size_t hcap = 16384, hlen = 0;
    char *hdr = (char *)malloc(hcap);
    if (!hdr) { close(cfd); return NULL; }
    char *hend = NULL;
    while (!hend && hlen < hcap - 1) {
        ssize_t n = read(cfd, hdr + hlen, hcap - 1 - hlen);
        if (n <= 0) { free(hdr); close(cfd); return NULL; }
        hlen += (size_t)n;
        hdr[hlen] = 0;
        hend = strstr(hdr, "\r\n\r\n");
    }
    if (!hend) { free(hdr); close(cfd); return NULL; }
    size_t hdr_only_len = (size_t)(hend + 4 - hdr);
    size_t extra_len = hlen - hdr_only_len;

    /* Check if this is POST .../containers/create */
    int is_create = (strncmp(hdr, "POST ", 5) == 0 && strstr(hdr, "/containers/create") != NULL &&
                     strstr(hdr, "/containers/create") < strstr(hdr, "\r\n"));
    int is_upgrade = ci_contains(hdr, "\r\nUpgrade:");

    if (is_create) {
        /* Read full Content-Length (or chunked) body so we can inspect/rewrite Binds/Mounts */
        long clen = -1;
        const char *cl = hdr;
        while ((cl = strstr(cl, "\r\n")) != NULL && cl < hend) {
            cl += 2;
            if (strncasecmp(cl, "Content-Length:", 15) == 0) {
                clen = strtol(cl + 15, NULL, 10);
                break;
            }
        }
        int is_chunked = ci_contains(hdr, "Transfer-Encoding: chunked");
        if (ci_contains(hdr, "Expect: 100-continue")) {
            const char *c100 = "HTTP/1.1 100 Continue\r\n\r\n";
            (void)write_all(cfd, c100, strlen(c100));
        }
        char *body = NULL;
        size_t blen = 0;
        if (is_chunked) {
            body = read_chunked_body(cfd, hdr + hdr_only_len, extra_len, &blen);
        } else if (clen >= 0 && clen < 2 * 1024 * 1024) {
            body = (char *)malloc((size_t)clen + 1);
            if (body) {
                size_t got = extra_len < (size_t)clen ? extra_len : (size_t)clen;
                if (got > 0) memcpy(body, hdr + hdr_only_len, got);
                while (got < (size_t)clen) {
                    ssize_t n = read(cfd, body + got, (size_t)clen - got);
                    if (n <= 0) { free(body); body = NULL; break; }
                    got += (size_t)n;
                }
                if (body) { body[clen] = 0; blen = (size_t)clen; }
            }
        }
        if (body) {
            (void)blen;
            char *new_body = NULL, emsg[512] = {0};
            if (check_and_rewrite_binds(body, &new_body, emsg, sizeof(emsg)) != 0) {
                char jbuf[768], resp[1024];
                int jl = snprintf(jbuf, sizeof(jbuf), "{\"message\":\"%s\"}\n", emsg);
                int rl = snprintf(resp, sizeof(resp),
                                  "HTTP/1.1 403 Forbidden\r\nContent-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s",
                                  jl, jbuf);
                (void)write_all(cfd, resp, (size_t)rl);
                free(body); free(hdr); close(cfd);
                return NULL;
            }
            free(body);
            /* Forward rewritten headers + body (strip Transfer-Encoding, set exact Content-Length) */
            int vfd = p5_vsock_connect(2375);
            if (vfd < 0) {
                const char *err = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                (void)write_all(cfd, err, strlen(err));
                free(new_body); free(hdr); close(cfd);
                return NULL;
            }
            size_t nbl = strlen(new_body);
            char *nhdr = (char *)malloc(hdr_only_len + 128);
            size_t np = 0;
            const char *lp = hdr;
            int wrote_cl = 0;
            while (lp < hend + 2) {
                const char *le = strstr(lp, "\r\n");
                if (!le) break;
                size_t ll = (size_t)(le - lp);
                if (strncasecmp(lp, "Content-Length:", 15) == 0) {
                    np += (size_t)snprintf(nhdr + np, 64, "Content-Length: %zu\r\n", nbl);
                    wrote_cl = 1;
                } else if (strncasecmp(lp, "Transfer-Encoding:", 18) == 0 ||
                           strncasecmp(lp, "Expect:", 7) == 0) {
                    /* drop chunked/expect headers since we already read and decoded the body */
                } else {
                    memcpy(nhdr + np, lp, ll); np += ll;
                    memcpy(nhdr + np, "\r\n", 2); np += 2;
                }
                lp = le + 2;
            }
            if (!wrote_cl) np += (size_t)snprintf(nhdr + np, 64, "Content-Length: %zu\r\n", nbl);
            memcpy(nhdr + np, "\r\n", 2); np += 2;
            if (write_all(vfd, nhdr, np) == 0 && write_all(vfd, new_body, nbl) == 0) {
                relay_fds(cfd, vfd);
            }
            free(nhdr); free(new_body); free(hdr);
            close(vfd); close(cfd);
            return NULL;
        }
    }

    /* Transparent pass-through for all other HTTP requests (including Upgrade/hijack, buildx /session).
     * For non-Upgrade requests, rewrite Connection header to close so Docker CLI does not silently
     * pipeline POST .../containers/create over an already-established keep-alive tunnel. */
    int vfd = p5_vsock_connect(2375);
    if (vfd < 0) {
        fprintf(stderr, "[proxy] p5_vsock_connect(2375) failed for %.48s\n", hdr);
        const char *err = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        (void)write_all(cfd, err, strlen(err));
        free(hdr); close(cfd);
        return NULL;
    }
    int ok = 0;
    if (!is_upgrade) {
        char *nhdr = (char *)malloc(hdr_only_len + 64);
        size_t np = 0;
        const char *lp = hdr;
        while (lp < hend + 2) {
            const char *le = strstr(lp, "\r\n");
            if (!le) break;
            size_t ll = (size_t)(le - lp);
            if (strncasecmp(lp, "Connection:", 11) == 0) {
                /* replaced below */
            } else {
                memcpy(nhdr + np, lp, ll); np += ll;
                memcpy(nhdr + np, "\r\n", 2); np += 2;
            }
            lp = le + 2;
        }
        memcpy(nhdr + np, "Connection: close\r\n\r\n", 21); np += 21;
        ok = (write_all(vfd, nhdr, np) == 0 && (extra_len == 0 || write_all(vfd, hdr + hdr_only_len, extra_len) == 0));
        free(nhdr);
    } else {
        ok = (write_all(vfd, hdr, hlen) == 0);
    }
    if (ok) {
        relay_fds(cfd, vfd);
    } else {
        fprintf(stderr, "[proxy] write_all to vsock 2375 failed: %s\n", strerror(errno));
    }
    free(hdr);
    close(vfd);
    close(cfd);
    return NULL;
}

static void *accept_thread(void *arg) {
    (void)arg;
    while (!g_proxy_stop) {
        int cfd = accept(g_listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int *pfd = (int *)malloc(sizeof(int));
        if (!pfd) { close(cfd); continue; }
        *pfd = cfd;
        pthread_t t;
        if (pthread_create(&t, NULL, client_thread, pfd) == 0) pthread_detach(t);
        else { free(pfd); close(cfd); }
    }
    return NULL;
}

int p5_proxy_start(const char *sock_path, const char *share_root) {
    if (!realpath(share_root, g_share_root)) return -errno;
    strncpy(g_sock_path, sock_path, sizeof(g_sock_path) - 1);
    g_listen_fd = x1e_unix_sock_listen(sock_path);
    if (g_listen_fd < 0) return g_listen_fd;
    g_proxy_stop = 0;
    if (pthread_create(&g_accept_thr, NULL, accept_thread, NULL) != 0) {
        close(g_listen_fd); g_listen_fd = -1; return -errno;
    }
    if (pthread_create(&g_events_thr, NULL, events_watch_thread, NULL) != 0) {
        g_proxy_stop = 1;
        shutdown(g_listen_fd, SHUT_RDWR);
        close(g_listen_fd); g_listen_fd = -1;
        pthread_join(g_accept_thr, NULL);
        return -errno;
    }
    g_threads_started = 1;
    return 0;
}

void p5_proxy_stop(void) {
    g_proxy_stop = 1;
    if (g_listen_fd >= 0) {
        shutdown(g_listen_fd, SHUT_RDWR);
        close(g_listen_fd);
        g_listen_fd = -1;
    }
    pthread_mutex_lock(&g_fwd_mu);
    for (int i = 0; i < MAX_FWD; i++) {
        if (g_fwds[i].active) {
            shutdown(g_fwds[i].lfd, SHUT_RDWR);
            close(g_fwds[i].lfd);
            g_fwds[i].active = 0;
        }
    }
    pthread_mutex_unlock(&g_fwd_mu);
    if (g_threads_started) {
        pthread_join(g_accept_thr, NULL);
        pthread_join(g_events_thr, NULL);
        g_threads_started = 0;
    }
    if (g_sock_path[0]) unlink(g_sock_path);
}
