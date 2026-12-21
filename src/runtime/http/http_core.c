/* Shared CFabric native HTTP/1.1 router & POSIX socket server CORE runtime.
 *
 * Language-agnostic, zero-libpython HTTP/1.1 engine reusable across Python,
 * TypeScript, Wren, Lua, Ruby, PHP, and C frontends. Optional at build time
 * via CF_RT_HTTP (default 1 on POSIX hosted targets).
 *
 * Entry points:
 *   cfrt_http_app_new()                      -> allocate router handle
 *   cfrt_http_route(app, method, path, fn)   -> register exact or {param} route
 *   cfrt_http_route_match(pat, req)          -> match exact or {param} route (0/1)
 *   cfrt_http_query_get(path, key)           -> extract ?key=value (or "")
 *   cfrt_http_dispatch(app, method, path, b) -> match & invoke handler(param_or_body)
 *   cfrt_http_serve(app, port, max_requests) -> HTTP/1.1 keep-alive TCP server */

#include "http_core.h"

typedef const char *(*CfHttpHandler)(const char *param_or_body);

static uint64_t cf_http_strlen(const char *s) {
    uint64_t n = 0u;
    if (!s) return 0u;
    while (s[n]) n++;
    return n;
}

static int cf_http_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        a++;
        b++;
    }
    return *a == *b;
}

static char *cf_http_strdup(const char *s) {
    uint64_t n = cf_http_strlen(s);
    char *p = (char *)malloc((size_t)(n + 1u));
    if (!p) abort();
    for (uint64_t i = 0; i < n; i++) p[i] = s[i];
    p[n] = '\0';
    return p;
}

static int cf_http_match_route(const char *pat, const char *req, char *param_out, uint64_t param_sz) {
    if (param_out && param_sz) param_out[0] = '\0';
    const char *p = pat;
    const char *r = req;
    while (*p && *r) {
        if (*p == '{') {
            while (*p && *p != '}') p++;
            if (*p == '}') p++;
            uint64_t k = 0u;
            while (*r && *r != '/' && *r != '?') {
                if (param_out && k + 1u < param_sz) param_out[k++] = *r;
                r++;
            }
            if (param_out && param_sz) param_out[k] = '\0';
            continue;
        }
        if (*p != *r) return 0;
        p++;
        r++;
    }
    if (*r == '?') return *p == '\0';
    return *p == '\0' && *r == '\0';
}

static char s_cf_http_qbuf[256];

int64_t cfrt_http_route_match(const char *pat, const char *req) {
    if (!pat || !req) return 0;
    return cf_http_match_route(pat, req, (char *)0, 0u) ? 1 : 0;
}

const char *cfrt_http_query_get(const char *path, const char *key) {
    s_cf_http_qbuf[0] = '\0';
    if (!path || !key || !key[0]) return s_cf_http_qbuf;
    const char *q = path;
    while (*q && *q != '?') q++;
    if (*q != '?') return s_cf_http_qbuf;
    q++;
    uint64_t klen = cf_http_strlen(key);
    while (*q) {
        int match = 1;
        uint64_t i = 0u;
        while (i < klen && q[i] && q[i] != '=' && q[i] != '&') {
            if (q[i] != key[i]) { match = 0; break; }
            i++;
        }
        if (match && i == klen && q[i] == '=') {
            q += i + 1u;
            uint64_t o = 0u;
            while (*q && *q != '&' && o + 1u < sizeof(s_cf_http_qbuf)) {
                s_cf_http_qbuf[o++] = *q++;
            }
            s_cf_http_qbuf[o] = '\0';
            return s_cf_http_qbuf;
        }
        while (*q && *q != '&') q++;
        if (*q == '&') q++;
    }
    return s_cf_http_qbuf;
}

void *cfrt_http_app_new(void) {
    CfHttpApp *app = (CfHttpApp *)calloc(1, sizeof(CfHttpApp));
    if (!app) abort();
    return app;
}

void cfrt_http_route(void *app_ptr, const char *method, const char *path, void *handler_fn) {
    CfHttpApp *app = (CfHttpApp *)app_ptr;
    if (!app || !method || !path || !handler_fn) return;
    if (app->count == app->cap) {
        uint64_t ncap = app->cap ? app->cap * 2u : 16u;
        CfHttpRoute *nr = (CfHttpRoute *)realloc(app->routes, (size_t)ncap * sizeof(CfHttpRoute));
        if (!nr) abort();
        app->routes = nr;
        app->cap = ncap;
    }
    app->routes[app->count].method = cf_http_strdup(method);
    app->routes[app->count].path = cf_http_strdup(path);
    app->routes[app->count].handler = handler_fn;
    app->count++;
}

const char *cfrt_http_dispatch(void *app_ptr, const char *method, const char *path, const char *body) {
    CfHttpApp *app = (CfHttpApp *)app_ptr;
    if (!app || !method || !path) return (const char *)0;
    char param[256];
    for (uint64_t i = 0; i < app->count; i++) {
        CfHttpRoute *rt = &app->routes[i];
        if (!cf_http_streq(rt->method, method)) continue;
        if (cf_http_match_route(rt->path, path, param, sizeof(param))) {
            CfHttpHandler fn = (CfHttpHandler)rt->handler;
            const char *arg = param[0] ? param : (body ? body : "");
            return fn(arg);
        }
    }
    return (const char *)0;
}

static void cf_http_write_all(int fd, const char *buf, uint64_t len) {
    uint64_t off = 0u;
    while (off < len) {
        long long w = write(fd, buf + off, (size_t)(len - off));
        if (w <= 0) break;
        off += (uint64_t)w;
    }
}

uint64_t cfrt_http_serve(void *app_ptr, uint64_t port, uint64_t max_requests) {
    int sfd = socket(2 /* AF_INET */, 1 /* SOCK_STREAM */, 0);
    if (sfd < 0) return 1u;
    int one = 1;
#ifdef __APPLE__
    (void)setsockopt(sfd, 0xffff /* SOL_SOCKET */, 0x0004 /* SO_REUSEADDR */, &one, 4u);
#else
    (void)setsockopt(sfd, 1 /* SOL_SOCKET */, 2 /* SO_REUSEADDR */, &one, 4u);
#endif

    /* Portable BSD/macOS sockaddr_in (16 bytes): len, family, port(be), addr, zero */
    unsigned char addr[16];
    for (int i = 0; i < 16; i++) addr[i] = 0;
#ifdef __APPLE__
    addr[0] = 16;
    addr[1] = 2; /* AF_INET */
#else
    addr[0] = 2; /* AF_INET */
    addr[1] = 0;
#endif
    addr[2] = (unsigned char)((port >> 8) & 0xffu);
    addr[3] = (unsigned char)(port & 0xffu);
    /* 127.0.0.1 */
    addr[4] = 127;
    addr[5] = 0;
    addr[6] = 0;
    addr[7] = 1;

    if (bind(sfd, addr, 16u) != 0) {
        close(sfd);
        return 2u;
    }
    if (listen(sfd, 64) != 0) {
        close(sfd);
        return 3u;
    }

    uint64_t served = 0u;
    char req[4096];
    char hdr[512];
    /* poll() multiplexed keep-alive loop (up to 64 concurrent sockets, zero pthread dep) */
    CfPollFd pfds[65];
    pfds[0].fd = sfd;
    pfds[0].events = 1 /* POLLIN */;
    pfds[0].revents = 0;
    uint64_t nfds = 1u;

    while (max_requests == 0u || served < max_requests) {
        int pr = poll(pfds, (unsigned long)nfds, -1);
        if (pr <= 0) continue;

        /* Accept new clients when listener is readable */
        if (pfds[0].revents & 1) {
            int cfd = accept(sfd, (void *)0, (void *)0);
            if (cfd >= 0) {
                if (nfds < 65u) {
                    pfds[nfds].fd = cfd;
                    pfds[nfds].events = 1 /* POLLIN */;
                    pfds[nfds].revents = 0;
                    nfds++;
                } else {
                    close(cfd);
                }
            }
        }

        /* Service readable client sockets without head-of-line blocking */
        for (uint64_t idx = 1u; idx < nfds && (max_requests == 0u || served < max_requests); ) {
            short re = pfds[idx].revents;
            pfds[idx].revents = 0;
            if (!re) { idx++; continue; }
            int cfd = pfds[idx].fd;
            long long n = (re & 1) ? read(cfd, req, sizeof(req) - 1u) : -1;
            if (n <= 0) {
                close(cfd);
                nfds--;
                pfds[idx] = pfds[nfds];
                continue;
            }
            req[n] = '\0';
            char method[16];
            char path[512];
            int mi = 0, pi = 0, i = 0;
            while (i < n && req[i] != ' ' && req[i] != '\r' && mi < 15) method[mi++] = req[i++];
            method[mi] = '\0';
            while (i < n && req[i] == ' ') i++;
            while (i < n && req[i] != ' ' && req[i] != '\r' && pi < 511) path[pi++] = req[i++];
            path[pi] = '\0';

            /* Locate optional POST/PUT request body after \r\n\r\n */
            const char *body = "";
            for (long long bi = 0; bi + 3 < n; bi++) {
                if (req[bi] == '\r' && req[bi + 1] == '\n' &&
                    req[bi + 2] == '\r' && req[bi + 3] == '\n') {
                    body = req + bi + 4;
                    break;
                }
            }

            const char *resp = cfrt_http_dispatch(app_ptr, method, path, body);
            if (resp) {
                uint64_t blen = cf_http_strlen(resp);
                int hlen = snprintf(hdr, sizeof(hdr),
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: application/json\r\n"
                    "Content-Length: %llu\r\n"
                    "Connection: keep-alive\r\n\r\n",
                    (unsigned long long)blen);
                if (hlen > 0) cf_http_write_all(cfd, hdr, (uint64_t)hlen);
                cf_http_write_all(cfd, resp, blen);
            } else {
                const char *nf = "{\"detail\":\"Not Found\"}";
                uint64_t blen = cf_http_strlen(nf);
                int hlen = snprintf(hdr, sizeof(hdr),
                    "HTTP/1.1 404 Not Found\r\n"
                    "Content-Type: application/json\r\n"
                    "Content-Length: %llu\r\n"
                    "Connection: keep-alive\r\n\r\n",
                    (unsigned long long)blen);
                if (hlen > 0) cf_http_write_all(cfd, hdr, (uint64_t)hlen);
                cf_http_write_all(cfd, nf, blen);
            }
            served++;
            idx++;
        }
    }
    for (uint64_t idx = 1u; idx < nfds; idx++) close(pfds[idx].fd);
    close(sfd);
    return 0u;
}
