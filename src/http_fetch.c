#include "http_fetch.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "bearssl.h"

#define GARLIC_COOKIE_PATH "/data/savehub/garlic_cookie.txt"

#ifndef SAVEHUB_HOST_TEST
int sceNetInit(void);
int sceNetPoolCreate(const char *name, int size, int flags);
extern int g_net_ready;
void recursive_mkdir(const char *path);
void savehub_trace(int delay_ms, const char *fmt, ...);
#else
static int g_net_ready = 1;
static int sceNetInit(void) { return 0; }
static int sceNetPoolCreate(const char *name, int size, int flags) {
    (void)name; (void)size; (void)flags;
    return 0;
}
static void recursive_mkdir(const char *path) { (void)path; }
static void savehub_trace(int delay_ms, const char *fmt, ...) {
    (void)delay_ms; (void)fmt;
}
#endif

static pthread_mutex_t g_http_init_mtx = PTHREAD_MUTEX_INITIALIZER;

int savehub_http_init(char *err, size_t err_sz) {
    pthread_mutex_lock(&g_http_init_mtx);
    if (!g_net_ready) {
        if (sceNetInit() < 0) {
            pthread_mutex_unlock(&g_http_init_mtx);
            snprintf(err, err_sz, "sceNetInit failed");
            return -1;
        }
        if (sceNetPoolCreate("garlic_net", 128 * 1024, 0) < 0) {
            pthread_mutex_unlock(&g_http_init_mtx);
            snprintf(err, err_sz, "sceNetPoolCreate failed");
            return -1;
        }
        g_net_ready = 1;
    }
    pthread_mutex_unlock(&g_http_init_mtx);
    return 0;
}

int savehub_garlic_save_cookie(const char *cookie_header) {
    if (!cookie_header || !cookie_header[0]) return -1;
    recursive_mkdir("/data/savehub");
    FILE *f = fopen(GARLIC_COOKIE_PATH, "w");
    if (!f) return -1;
    fprintf(f, "%s", cookie_header);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    return 0;
}

int savehub_garlic_load_cookie(char *out, size_t cap) {
    if (!out || !cap) return -1;
    out[0] = 0;
    FILE *f = fopen(GARLIC_COOKIE_PATH, "r");
    if (!f) return -1;
    size_t n = fread(out, 1, cap - 1, f);
    fclose(f);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) n--;
    out[n] = 0;
    return n > 0 ? 0 : -1;
}

void savehub_garlic_clear_cookie(void) {
    remove(GARLIC_COOKIE_PATH);
}

static int has_substr_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return 1;
    }
    return 0;
}

static int is_garlic_host(const char *host) {
    if (!host || !host[0]) return 0;
    if (strcasecmp(host, "garlicsaves.com") == 0) return 1;
    size_t n = strlen(host);
    const char *suf = ".garlicsaves.com";
    size_t sn = strlen(suf);
    return (n > sn && strcasecmp(host + n - sn, suf) == 0);
}

static void extract_session_cookie(const char *hdrs, size_t hdr_len) {
    if (!hdrs || !hdr_len) return;
    const char *p = hdrs;
    const char *end = hdrs + hdr_len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t llen = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (llen > 11 && strncasecmp(p, "set-cookie:", 11) == 0) {
            const char *val = p + 11;
            while (val < p + llen && (*val == ' ' || *val == '\t')) val++;
            const char *semi = memchr(val, ';', (size_t)((p + llen) - val));
            size_t kvlen = semi ? (size_t)(semi - val) : (size_t)((p + llen) - val);
            while (kvlen > 0 && (val[kvlen - 1] == '\r' || val[kvlen - 1] == ' ')) kvlen--;
            if (kvlen > 8 && strncmp(val, "session=", 8) == 0 && kvlen < 2048) {
                char buf[2048];
                memcpy(buf, val, kvlen);
                buf[kvlen] = 0;
                savehub_garlic_save_cookie(buf);
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
}

/* ── BearSSL Permissive Leaf-Key X.509 Verifier ───────────────────────
 * PS5 userland payloads do not have a mounted host root CA bundle; this
 * extracts the server's real leaf public key so TLS 1.2 ECDHE/RSA works
 * completely in userland without Sony's libSceHttp2/libSceSsl PRX calls. */
typedef struct {
    const br_x509_class *vtable;
    br_x509_decoder_context dec;
    int cert_idx;
    int has_pkey;
    unsigned err;
} no_anchor_x509_ctx;

static void na_start_chain(const br_x509_class **ctx, const char *server_name) {
    (void)server_name;
    no_anchor_x509_ctx *c = (no_anchor_x509_ctx *)(void *)ctx;
    c->cert_idx = 0;
    c->has_pkey = 0;
    c->err = 0;
}

static void na_start_cert(const br_x509_class **ctx, uint32_t length) {
    (void)length;
    no_anchor_x509_ctx *c = (no_anchor_x509_ctx *)(void *)ctx;
    if (c->cert_idx == 0) {
        br_x509_decoder_init(&c->dec, NULL, NULL);
    }
}

static void na_append(const br_x509_class **ctx, const unsigned char *buf, size_t len) {
    no_anchor_x509_ctx *c = (no_anchor_x509_ctx *)(void *)ctx;
    if (c->cert_idx == 0) {
        br_x509_decoder_push(&c->dec, buf, len);
    }
}

static void na_end_cert(const br_x509_class **ctx) {
    no_anchor_x509_ctx *c = (no_anchor_x509_ctx *)(void *)ctx;
    if (c->cert_idx == 0) {
        int e = br_x509_decoder_last_error(&c->dec);
        if (e == 0 && br_x509_decoder_get_pkey(&c->dec) != NULL) {
            c->has_pkey = 1;
        } else {
            c->err = (unsigned)(e ? e : BR_ERR_X509_NOT_CA);
        }
    }
    c->cert_idx++;
}

static unsigned na_end_chain(const br_x509_class **ctx) {
    no_anchor_x509_ctx *c = (no_anchor_x509_ctx *)(void *)ctx;
    if (c->has_pkey) return 0;
    return c->err ? c->err : BR_ERR_X509_EMPTY_CHAIN;
}

static const br_x509_pkey *na_get_pkey(const br_x509_class *const *ctx, unsigned *usages) {
    no_anchor_x509_ctx *c = (no_anchor_x509_ctx *)(void *)ctx;
    if (!c->has_pkey) return NULL;
    if (usages) *usages = BR_KEYTYPE_KEYX | BR_KEYTYPE_SIGN;
    return br_x509_decoder_get_pkey(&c->dec);
}

static const br_x509_class g_na_x509_vtable = {
    sizeof(no_anchor_x509_ctx),
    na_start_chain,
    na_start_cert,
    na_append,
    na_end_cert,
    na_end_chain,
    na_get_pkey
};

static int tcp_sock_read(void *ctx, unsigned char *buf, size_t len) {
    int fd = *(int *)ctx;
    for (;;) {
        ssize_t r = recv(fd, buf, len, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        return (int)r;
    }
}

static int tcp_sock_write(void *ctx, const unsigned char *buf, size_t len) {
    int fd = *(int *)ctx;
    for (;;) {
        ssize_t w = send(fd, buf, len, 0);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        return (int)w;
    }
}

typedef struct {
    int is_https;
    int fd;
    br_ssl_client_context *sc;
    no_anchor_x509_ctx *xc;
    unsigned char *iobuf;
    br_sslio_context *ioc;
} http_conn_t;

static void http_conn_close(http_conn_t *c) {
    if (!c) return;
    if (c->is_https && c->ioc && c->sc) {
        br_sslio_close(c->ioc);
    }
    if (c->fd >= 0) close(c->fd);
    free(c->ioc);
    free(c->iobuf);
    free(c->xc);
    free(c->sc);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

static int http_conn_open(http_conn_t *c, int is_https, const char *host, const char *port_str,
                          char *err, size_t err_sz) {
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    c->is_https = is_https;

    struct addrinfo hints, *res = NULL, *rp;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    int gai = getaddrinfo(host, port_str, &hints, &res);
    if (gai != 0 || !res) {
        snprintf(err, err_sz, "DNS failed for %.96s: %s", host, gai_strerror(gai));
        return -1;
    }

    int fd = -1;
    int last_err = 0;
    for (rp = res; rp; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) { last_err = errno; continue; }
        struct timeval tv;
        tv.tv_sec = 20;
        tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) break;
        last_err = errno;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        snprintf(err, err_sz, "Connect %.96s:%.16s failed (errno %d)", host, port_str, last_err);
        return -1;
    }
    c->fd = fd;

    if (is_https) {
        c->sc = calloc(1, sizeof(*c->sc));
        c->xc = calloc(1, sizeof(*c->xc));
        br_x509_minimal_context *tmp_xc = calloc(1, sizeof(*tmp_xc));
        c->iobuf = malloc(BR_SSL_BUFSIZE_BIDI);
        c->ioc = calloc(1, sizeof(*c->ioc));
        if (!c->sc || !c->xc || !tmp_xc || !c->iobuf || !c->ioc) {
            free(tmp_xc);
            snprintf(err, err_sz, "Out of memory allocating TLS context");
            http_conn_close(c);
            return -1;
        }
        br_ssl_client_init_full(c->sc, tmp_xc, NULL, 0);
        free(tmp_xc);
        c->xc->vtable = &g_na_x509_vtable;
        br_ssl_engine_set_x509(&c->sc->eng, &c->xc->vtable);
        br_ssl_engine_set_buffer(&c->sc->eng, c->iobuf, BR_SSL_BUFSIZE_BIDI, 1);

        unsigned char seed[32];
        for (size_t i = 0; i < sizeof(seed); i += 4) {
            uint32_t r = (uint32_t)rand() ^ ((uint32_t)getpid() << 16) ^ (uint32_t)time(NULL);
#if defined(__ORBIS__) || defined(__PROSPERO__) || !defined(__linux__)
            r ^= arc4random();
#endif
            memcpy(seed + i, &r, 4);
        }
        br_ssl_engine_inject_entropy(&c->sc->eng, seed, sizeof(seed));

        if (!br_ssl_client_reset(c->sc, host, 0)) {
            snprintf(err, err_sz, "BearSSL reset failed (%d)", br_ssl_engine_last_error(&c->sc->eng));
            http_conn_close(c);
            return -1;
        }
        br_sslio_init(c->ioc, &c->sc->eng, tcp_sock_read, &c->fd, tcp_sock_write, &c->fd);
    }
    return 0;
}

static int http_conn_write_all(http_conn_t *c, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    if (c->is_https) {
        if (br_sslio_write_all(c->ioc, p, len) < 0) return -1;
        if (br_sslio_flush(c->ioc) < 0) return -1;
        return 0;
    }
    size_t sent = 0;
    while (sent < len) {
        int r = tcp_sock_write(&c->fd, p + sent, len - sent);
        if (r <= 0) return -1;
        sent += (size_t)r;
    }
    return 0;
}

static int http_conn_read(http_conn_t *c, unsigned char *buf, size_t cap, int *eof_out) {
    *eof_out = 0;
    if (c->is_https) {
        int r = br_sslio_read(c->ioc, buf, cap);
        if (r < 0) {
            int st = br_ssl_engine_current_state(&c->sc->eng);
            int le = br_ssl_engine_last_error(&c->sc->eng);
            if ((st & BR_SSL_CLOSED) != 0 && le == BR_ERR_OK) {
                *eof_out = 1;
                return 0;
            }
            return -1;
        }
        if (r == 0) { *eof_out = 1; return 0; }
        return r;
    }
    for (;;) {
        ssize_t r = recv(c->fd, buf, cap, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) { *eof_out = 1; return 0; }
        return (int)r;
    }
}

static int parse_url(const char *url, int *is_https, char *host, size_t hcap,
                     char *port, size_t pcap, char *path, size_t path_cap) {
    if (!url) return -1;
    const char *p = NULL;
    if (strncmp(url, "https://", 8) == 0) {
        *is_https = 1;
        p = url + 8;
        snprintf(port, pcap, "443");
    } else if (strncmp(url, "http://", 7) == 0) {
        *is_https = 0;
        p = url + 7;
        snprintf(port, pcap, "80");
    } else {
        return -1;
    }
    const char *slash = strchr(p, '/');
    const char *q = strchr(p, '?');
    const char *host_end = slash ? slash : (q ? q : p + strlen(p));
    if (q && (!slash || q < slash)) host_end = q;

    size_t hlen = (size_t)(host_end - p);
    if (hlen == 0 || hlen >= hcap) return -1;
    memcpy(host, p, hlen);
    host[hlen] = 0;

    char *colon = strchr(host, ':');
    if (colon) {
        *colon = 0;
        if (colon[1]) snprintf(port, pcap, "%s", colon + 1);
    }
    if (!host[0]) return -1;

    if (!*host_end) snprintf(path, path_cap, "/");
    else if (*host_end == '?') snprintf(path, path_cap, "/%s", host_end);
    else snprintf(path, path_cap, "%s", host_end);
    /* Strip RFC 9112 URL #fragment from HTTP request-target (Dropbox redirects end with #). */
    char *frag = strchr(path, '#');
    if (frag) *frag = 0;
    if (!path[0]) snprintf(path, path_cap, "/");
    return 0;
}

static const char *find_header_ci(const char *hdrs, size_t hdr_len, const char *key,
                                  char *val_out, size_t val_cap) {
    size_t klen = strlen(key);
    const char *p = hdrs;
    const char *end = hdrs + hdr_len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t llen = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (llen > klen + 1 && strncasecmp(p, key, klen) == 0 && p[klen] == ':') {
            const char *v = p + klen + 1;
            while (v < p + llen && (*v == ' ' || *v == '\t')) v++;
            size_t vn = (size_t)((p + llen) - v);
            while (vn > 0 && (v[vn - 1] == '\r' || v[vn - 1] == ' ' || v[vn - 1] == '\t')) vn--;
            if (val_out && val_cap) {
                size_t cpy = vn < val_cap - 1 ? vn : val_cap - 1;
                memcpy(val_out, v, cpy);
                val_out[cpy] = 0;
            }
            return v;
        }
        if (!nl) break;
        p = nl + 1;
    }
    return NULL;
}

static int grow_append(uint8_t **buf, size_t *cap, size_t *used,
                       const void *src, size_t n, size_t max_bytes) {
    if (n == 0) return 0;
    if (*used + n > max_bytes) return -2;
    if (*used + n + 1 > *cap) {
        size_t next = *cap ? *cap : 65536;
        while (next < *used + n + 1) {
            if (next > max_bytes / 2 + 65536) {
                next = *used + n + 1;
                break;
            }
            next *= 2;
        }
        uint8_t *nb = realloc(*buf, next);
        if (!nb) return -1;
        *buf = nb;
        *cap = next;
    }
    memcpy(*buf + *used, src, n);
    *used += n;
    (*buf)[*used] = 0;
    return 0;
}

int savehub_http_request_prog(const char *method,
                              const char *url,
                              const char *extra_headers,
                              const void *req_body,
                              size_t req_body_len,
                              size_t max_bytes,
                              int use_garlic_cookies,
                              savehub_http_progress_fn prog_cb,
                              void *prog_ctx,
                              savehub_http_resp_t *resp) {
    memset(resp, 0, sizeof(*resp));
    if (!url || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) {
        snprintf(resp->error, sizeof(resp->error), "URL must start with http:// or https://");
        return -1;
    }
    if (!method || !method[0]) method = "GET";
    if (max_bytes == 0) max_bytes = 64u * 1024u * 1024u;
    if (savehub_http_init(resp->error, sizeof(resp->error)) < 0) return -1;

    char cur_url[4096];
    snprintf(cur_url, sizeof(cur_url), "%s", url);
    char cur_method[16];
    snprintf(cur_method, sizeof(cur_method), "%s", method);
    const char *cur_extra_headers = extra_headers;
    const void *cur_body = req_body;
    size_t cur_body_len = req_body_len;

    for (int hop = 0; hop < 8; hop++) {
        int is_https = 0;
        char host[256], port[16], path[3072];
        if (parse_url(cur_url, &is_https, host, sizeof(host), port, sizeof(port), path, sizeof(path)) < 0) {
            snprintf(resp->error, sizeof(resp->error), "Malformed URL");
            return -1;
        }
        savehub_trace(0, "http: hop=%d %s %s:%s%.96s", hop, cur_method, host, port, path);

        http_conn_t conn;
        if (http_conn_open(&conn, is_https, host, port, resp->error, sizeof(resp->error)) < 0) {
            return -1;
        }

        char req_hdr[8192];
        int pos = snprintf(req_hdr, sizeof(req_hdr),
                           "%s %s HTTP/1.1\r\n"
                           "Host: %s\r\n"
                           "User-Agent: GarlicSaveHub/2.0 (PS5)\r\n"
                           "Accept: */*\r\n"
                           "Accept-Encoding: identity\r\n"
                           "Connection: close\r\n",
                           cur_method, path, host);

        if (use_garlic_cookies && is_garlic_host(host)) {
            char saved_cookie[2048];
            if (savehub_garlic_load_cookie(saved_cookie, sizeof(saved_cookie)) == 0 &&
                pos + (int)strlen(saved_cookie) + 32 < (int)sizeof(req_hdr)) {
                pos += snprintf(req_hdr + pos, sizeof(req_hdr) - (size_t)pos,
                                "Cookie: %s\r\n", saved_cookie);
            }
        }
        if (cur_extra_headers && cur_extra_headers[0] &&
            pos + (int)strlen(cur_extra_headers) + 16 < (int)sizeof(req_hdr)) {
            size_t elen = strlen(cur_extra_headers);
            memcpy(req_hdr + pos, cur_extra_headers, elen);
            pos += (int)elen;
            if (elen < 2 || cur_extra_headers[elen - 1] != '\n') {
                pos += snprintf(req_hdr + pos, sizeof(req_hdr) - (size_t)pos, "\r\n");
            }
        }
        if (cur_body_len > 0) {
            pos += snprintf(req_hdr + pos, sizeof(req_hdr) - (size_t)pos,
                            "Content-Length: %zu\r\n", cur_body_len);
        }
        pos += snprintf(req_hdr + pos, sizeof(req_hdr) - (size_t)pos, "\r\n");

        if (http_conn_write_all(&conn, req_hdr, (size_t)pos) < 0 ||
            (cur_body_len > 0 && http_conn_write_all(&conn, cur_body, cur_body_len) < 0)) {
            snprintf(resp->error, sizeof(resp->error), "Failed sending HTTP request");
            http_conn_close(&conn);
            return -1;
        }

        size_t raw_cap = 8192, raw_len = 0, hdr_end = 0;
        uint8_t *raw = malloc(raw_cap);
        if (!raw) {
            http_conn_close(&conn);
            snprintf(resp->error, sizeof(resp->error), "Out of memory");
            return -1;
        }
        while (hdr_end == 0) {
            if (raw_len + 2048 >= raw_cap) {
                if (raw_cap >= 65536) {
                    free(raw); http_conn_close(&conn);
                    snprintf(resp->error, sizeof(resp->error), "HTTP response headers too large");
                    return -1;
                }
                raw_cap *= 2;
                uint8_t *nr = realloc(raw, raw_cap);
                if (!nr) {
                    free(raw); http_conn_close(&conn);
                    snprintf(resp->error, sizeof(resp->error), "Out of memory");
                    return -1;
                }
                raw = nr;
            }
            int eof = 0;
            int r = http_conn_read(&conn, raw + raw_len, raw_cap - raw_len - 1, &eof);
            if (r < 0) {
                free(raw); http_conn_close(&conn);
                snprintf(resp->error, sizeof(resp->error), "Failed reading HTTP response headers");
                return -1;
            }
            if (r == 0 || eof) break;
            raw_len += (size_t)r;
            raw[raw_len] = 0;
            char *sep = strstr((char *)raw, "\r\n\r\n");
            if (sep) hdr_end = (size_t)((sep - (char *)raw) + 4);
        }

        if (hdr_end == 0) {
            free(raw); http_conn_close(&conn);
            snprintf(resp->error, sizeof(resp->error), "Incomplete HTTP response headers");
            return -1;
        }

        int status = 0;
        const char *sp = memchr(raw, ' ', hdr_end);
        if (sp) status = atoi(sp + 1);
        resp->status_code = status;

        if (use_garlic_cookies && is_garlic_host(host)) {
            extract_session_cookie((const char *)raw, hdr_end);
        }

        char loc[3072] = {0};
        if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) &&
            find_header_ci((const char *)raw, hdr_end, "Location", loc, sizeof(loc)) != NULL && loc[0]) {
            free(raw);
            http_conn_close(&conn);
            if (strncmp(loc, "http://", 7) == 0 || strncmp(loc, "https://", 8) == 0) {
                snprintf(cur_url, sizeof(cur_url), "%s", loc);
            } else if (loc[0] == '/') {
                snprintf(cur_url, sizeof(cur_url), "%s://%s%s",
                         is_https ? "https" : "http", host, loc);
            } else {
                snprintf(cur_url, sizeof(cur_url), "%s://%s/%s",
                         is_https ? "https" : "http", host, loc);
            }
            if (status == 301 || status == 302 || status == 303) {
                snprintf(cur_method, sizeof(cur_method), "GET");
                cur_extra_headers = NULL;
                cur_body = NULL;
                cur_body_len = 0;
            }
            continue;
        }

        resp->headers = malloc(hdr_end + 1);
        if (resp->headers) {
            memcpy(resp->headers, raw, hdr_end);
            resp->headers[hdr_end] = 0;
            resp->headers_len = hdr_end;
        }

        char te_val[128] = {0}, cl_val[64] = {0};
        int is_chunked = (find_header_ci((const char *)raw, hdr_end, "Transfer-Encoding", te_val, sizeof(te_val)) &&
                          has_substr_ci(te_val, "chunked"));
        int64_t content_len = -1;
        if (!is_chunked && find_header_ci((const char *)raw, hdr_end, "Content-Length", cl_val, sizeof(cl_val))) {
            content_len = strtoll(cl_val, NULL, 10);
            if (content_len > (int64_t)max_bytes) {
                free(raw); http_conn_close(&conn);
                savehub_http_free(resp);
                snprintf(resp->error, sizeof(resp->error), "Content-Length exceeded %zu byte limit", max_bytes);
                return -1;
            }
        }

        size_t body_cap = content_len > 0 ? (size_t)content_len + 1 : 65536;
        uint8_t *body = malloc(body_cap);
        if (!body) {
            free(raw); http_conn_close(&conn);
            savehub_http_free(resp);
            snprintf(resp->error, sizeof(resp->error), "Out of memory");
            return -1;
        }
        size_t body_used = 0;
        body[0] = 0;

        size_t pre_len = raw_len - hdr_end;
        if (is_chunked) {
            /* Stream raw bytes into accumulator and decode HTTP chunked framing */
            size_t acc_cap = pre_len + 32768;
            uint8_t *acc = malloc(acc_cap);
            if (!acc) {
                free(body); free(raw); http_conn_close(&conn);
                savehub_http_free(resp);
                snprintf(resp->error, sizeof(resp->error), "Out of memory");
                return -1;
            }
            size_t acc_len = pre_len;
            if (pre_len > 0) memcpy(acc, raw + hdr_end, pre_len);
            free(raw);
            raw = NULL;

            size_t cursor = 0;
            int done = 0;
            while (!done) {
                while (1) {
                    const uint8_t *nl = memchr(acc + cursor, '\n', acc_len - cursor);
                    if (nl) {
                        size_t line_len = (size_t)(nl - (acc + cursor)) + 1;
                        char line[64];
                        size_t cpy = line_len < sizeof(line) - 1 ? line_len : sizeof(line) - 1;
                        memcpy(line, acc + cursor, cpy);
                        line[cpy] = 0;
                        unsigned long chunk_sz = strtoul(line, NULL, 16);
                        cursor += line_len;
                        if (chunk_sz == 0) {
                            done = 1;
                            break;
                        }
                        while (acc_len - cursor < chunk_sz + 2) {
                            if (acc_cap - acc_len < 16384) {
                                acc_cap *= 2;
                                uint8_t *na = realloc(acc, acc_cap);
                                if (!na) {
                                    free(acc); free(body); http_conn_close(&conn);
                                    savehub_http_free(resp);
                                    snprintf(resp->error, sizeof(resp->error), "Out of memory");
                                    return -1;
                                }
                                acc = na;
                            }
                            int eof = 0;
                            int r = http_conn_read(&conn, acc + acc_len, acc_cap - acc_len, &eof);
                            if (r < 0 || eof) {
                                free(acc); free(body); http_conn_close(&conn);
                                savehub_http_free(resp);
                                snprintf(resp->error, sizeof(resp->error), "Truncated chunked response");
                                return -1;
                            }
                            acc_len += (size_t)r;
                        }
                        int gr = grow_append(&body, &body_cap, &body_used, acc + cursor, chunk_sz, max_bytes);
                        if (gr < 0) {
                            free(acc); free(body); http_conn_close(&conn);
                            savehub_http_free(resp);
                            snprintf(resp->error, sizeof(resp->error),
                                     gr == -2 ? "Response exceeded byte limit" : "Out of memory");
                            return -1;
                        }
                        if (prog_cb && prog_cb(body_used, content_len, prog_ctx) != 0) {
                            free(acc); free(body); http_conn_close(&conn);
                            savehub_http_free(resp);
                            snprintf(resp->error, sizeof(resp->error), "Download cancelled");
                            return -1;
                        }
                        cursor += chunk_sz;
                        if (cursor + 2 <= acc_len && acc[cursor] == '\r' && acc[cursor + 1] == '\n') cursor += 2;
                        else if (cursor + 1 <= acc_len && acc[cursor] == '\n') cursor += 1;

                        if (cursor > 65536) {
                            memmove(acc, acc + cursor, acc_len - cursor);
                            acc_len -= cursor;
                            cursor = 0;
                        }
                        continue;
                    }
                    if (acc_cap - acc_len < 16384) {
                        acc_cap *= 2;
                        uint8_t *na = realloc(acc, acc_cap);
                        if (!na) {
                            free(acc); free(body); http_conn_close(&conn);
                            savehub_http_free(resp);
                            snprintf(resp->error, sizeof(resp->error), "Out of memory");
                            return -1;
                        }
                        acc = na;
                    }
                    int eof = 0;
                    int r = http_conn_read(&conn, acc + acc_len, acc_cap - acc_len, &eof);
                    if (r < 0 || eof) {
                        done = 1;
                        break;
                    }
                    acc_len += (size_t)r;
                }
            }
            free(acc);
        } else {
            if (pre_len > 0) {
                if (content_len >= 0 && pre_len > (size_t)content_len) pre_len = (size_t)content_len;
                int gr = grow_append(&body, &body_cap, &body_used, raw + hdr_end, pre_len, max_bytes);
                if (gr < 0) {
                    free(raw); free(body); http_conn_close(&conn);
                    savehub_http_free(resp);
                    snprintf(resp->error, sizeof(resp->error), "Response exceeded limit");
                    return -1;
                }
                if (prog_cb && prog_cb(body_used, content_len, prog_ctx) != 0) {
                    free(raw); free(body); http_conn_close(&conn);
                    savehub_http_free(resp);
                    snprintf(resp->error, sizeof(resp->error), "Download cancelled");
                    return -1;
                }
            }
            free(raw);
            raw = NULL;

            uint8_t *tmp = malloc(32768);
            if (!tmp) {
                free(body); http_conn_close(&conn);
                savehub_http_free(resp);
                snprintf(resp->error, sizeof(resp->error), "Out of memory");
                return -1;
            }
            while (content_len < 0 || (int64_t)body_used < content_len) {
                size_t want = 32768;
                if (content_len >= 0 && (size_t)content_len - body_used < want) {
                    want = (size_t)content_len - body_used;
                }
                int eof = 0;
                int r = http_conn_read(&conn, tmp, want, &eof);
                if (r < 0) {
                    if (content_len >= 0 && (int64_t)body_used == content_len) break;
                    free(tmp); free(body); http_conn_close(&conn);
                    savehub_http_free(resp);
                    snprintf(resp->error, sizeof(resp->error), "Failed reading HTTP body");
                    return -1;
                }
                if (r == 0 || eof) break;
                int gr = grow_append(&body, &body_cap, &body_used, tmp, (size_t)r, max_bytes);
                if (gr < 0) {
                    free(tmp); free(body); http_conn_close(&conn);
                    savehub_http_free(resp);
                    snprintf(resp->error, sizeof(resp->error),
                             gr == -2 ? "Response exceeded byte limit" : "Out of memory");
                    return -1;
                }
                if (prog_cb && prog_cb(body_used, content_len, prog_ctx) != 0) {
                    free(tmp); free(body); http_conn_close(&conn);
                    savehub_http_free(resp);
                    snprintf(resp->error, sizeof(resp->error), "Download cancelled");
                    return -1;
                }
            }
            free(tmp);
        }

        http_conn_close(&conn);
        resp->body = body;
        resp->body_len = body_used;
        savehub_trace(0, "http: done status=%d bytes=%zu", resp->status_code, resp->body_len);
        return 0;
    }

    snprintf(resp->error, sizeof(resp->error), "Too many HTTP redirects");
    return -1;
}

int savehub_http_request_ex(const char *method,
                            const char *url,
                            const char *extra_headers,
                            const void *req_body,
                            size_t req_body_len,
                            size_t max_bytes,
                            int use_garlic_cookies,
                            savehub_http_resp_t *resp) {
    return savehub_http_request_prog(method, url, extra_headers, req_body, req_body_len,
                                     max_bytes, use_garlic_cookies, NULL, NULL, resp);
}

int savehub_http_request(const char *method,
                         const char *url,
                         const char *extra_headers,
                         const void *req_body,
                         size_t req_body_len,
                         size_t max_bytes,
                         savehub_http_resp_t *resp) {
    return savehub_http_request_ex(method, url, extra_headers, req_body, req_body_len,
                                   max_bytes, 0, resp);
}

void savehub_http_free(savehub_http_resp_t *resp) {
    if (!resp) return;
    free(resp->body);
    free(resp->headers);
    resp->body = NULL;
    resp->headers = NULL;
    resp->body_len = 0;
    resp->headers_len = 0;
}
