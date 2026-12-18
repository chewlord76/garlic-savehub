#include "pc_catalog.h"
#include "http_fetch.h"
#include "json_escape.h"
#include "pc_archive.h"
#include "pc_convert.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Shared HTTP / utility symbols from main.c and savehub_ext.c */
#ifndef SAVEHUB_HOST_TEST
#include "savehub_ext.h"
void http_send(int sock, const char *status_line, const char *content_type,
               const char *body, int body_len);
void http_json(int sock, const char *json);
void notify(const char *fmt, ...);
ssize_t recv_all(int sock, void *buf, size_t len);
void url_param_decode(const char *src, char *dst, size_t dst_sz);
#else
void http_send(int sock, const char *status_line, const char *content_type,
               const char *body, int body_len);
void http_json(int sock, const char *json);
static void notify(const char *fmt, ...) { (void)fmt; }
ssize_t recv_all(int sock, void *buf, size_t len);
void url_param_decode(const char *src, char *dst, size_t dst_sz);
static void savehub_trace(int delay_ms, const char *fmt, ...) {
    (void)delay_ms; (void)fmt;
}
int savehub_probe_title_donors_locked(const char *title_id,
                                      pc_donor_slot_t *donors, int max_donors,
                                      int *out_count, char *err, size_t err_sz);
int savehub_probe_title_donors(const char *title_id,
                               pc_donor_slot_t *donors, int max_donors,
                               int *out_count, char *err, size_t err_sz);
int savehub_install_converted_slot_locked(int donor_idx,
                                          const char *pack_files_dir,
                                          const pc_analysis_t *plan,
                                          const char *sub_title,
                                          const char *custom_dir,
                                          char *out_dir, size_t out_dir_sz,
                                          int *out_files, char *err, size_t err_sz);
int savehub_overwrite_converted_slot_locked(int donor_idx,
                                            const char *pack_files_dir,
                                            const pc_analysis_t *plan,
                                            char *out_slot_dir, size_t out_dir_sz,
                                            int *out_files, char *err, size_t err_sz);
int savehub_snapshot_slot_by_idx(int idx, char *snap_id_out, size_t snap_id_sz,
                                 char *err, size_t err_sz);
#endif

#define PC_MAX_PATH 1024
#define PC_MAX_VARIANTS 12
#define PC_MAX_POSTS 48

static char g_pc_root[PC_MAX_PATH] = "/data/savehub/pc_downloads";

void pc_catalog_set_root(const char *root_dir) {
    if (root_dir && root_dir[0])
        snprintf(g_pc_root, sizeof(g_pc_root), "%s", root_dir);
}

static void mkdir_recursive(const char *path) {
    char tmp[PC_MAX_PATH];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = 0;
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
    mkdir(tmp, 0777);
}

static void remove_recursive(const char *path) {
    struct stat st;
    if (lstat(path, &st) < 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d))) {
                if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
                char sub[PC_MAX_PATH];
                if (snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name) < (int)sizeof(sub))
                    remove_recursive(sub);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static int query_param(const char *url, const char *key, char *out, size_t out_sz) {
    if (!url || !key || !out || !out_sz) return -1;
    out[0] = 0;
    const char *q = strchr(url, '?');
    if (!q) return -1;
    size_t klen = strlen(key);
    for (const char *p = q + 1; *p;) {
        const char *amp = strchr(p, '&');
        size_t seg = amp ? (size_t)(amp - p) : strlen(p);
        if (seg > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            url_param_decode(p + klen + 1, out, out_sz);
            return 0;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return -1;
}

static void url_encode_q(const char *src, char *dst, size_t cap) {
    static const char hex[] = "0123456789ABCDEF";
    size_t n = 0;
    if (!cap) return;
    for (const unsigned char *p = (const unsigned char *)src; p && *p && n + 4 < cap; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            dst[n++] = (char)*p;
        } else if (*p == ' ') {
            dst[n++] = '+';
        } else {
            dst[n++] = '%';
            dst[n++] = hex[(*p >> 4) & 0xF];
            dst[n++] = hex[*p & 0xF];
        }
    }
    dst[n] = 0;
}

static int read_http_body(int sock, const char *req, int req_len,
                          char **out_buf, size_t *out_len, size_t max_bytes) {
    *out_buf = NULL;
    *out_len = 0;
    const char *cl = strcasestr(req, "Content-Length:");
    if (!cl) return -1;
    size_t clen = strtoul(cl + 15, NULL, 10);
    if (clen == 0 || clen > max_bytes) return -1;
    const char *body_start = strstr(req, "\r\n\r\n");
    if (!body_start) return -1;
    body_start += 4;
    size_t in_buf = (size_t)(req_len - (body_start - req));
    if (in_buf > clen) in_buf = clen;

    char *buf = malloc(clen + 1);
    if (!buf) return -1;
    if (in_buf > 0) memcpy(buf, body_start, in_buf);
    size_t got = in_buf;
    while (got < clen) {
        size_t want = clen - got;
        if (want > 65536) want = 65536;
        ssize_t r = recv_all(sock, buf + got, want);
        if (r <= 0) {
            free(buf);
            return -1;
        }
        got += (size_t)r;
    }
    buf[got] = 0;
    *out_buf = buf;
    *out_len = got;
    return 0;
}

static int jstr(const char *json, const char *key, char *out, size_t cap) {
    if (!json || !key || !out || !cap) return -1;
    out[0] = 0;
    char pat[96];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return -1;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return -1;
    p++;
    size_t n = 0;
    while (*p && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\' && *p) {
            char e = *p++;
            if (e == 'n') c = '\n';
            else if (e == 'r') c = '\r';
            else if (e == 't') c = '\t';
            else c = (unsigned char)e;
        }
        if (n + 1 < cap) out[n++] = (char)c;
    }
    out[n] = 0;
    return *p == '"' ? 0 : -1;
}

static int jint_pc(const char *json, const char *key, int def) {
    if (!json || !key) return def;
    char pat[96];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return def;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return def;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '-' && !isdigit((unsigned char)*p)) return def;
    return atoi(p);
}

static int is_safe_single_id(const char *id) {
    if (!id || !id[0] || strlen(id) > 120) return 0;
    if (strstr(id, "..") != NULL) return 0;
    for (const unsigned char *p = (const unsigned char *)id; *p; p++) {
        if (!(isalnum(*p) || *p == '-' || *p == '_')) return 0;
    }
    return 1;
}

/* ── JSON & HTML Decoding Helpers ─────────────────────────────────── */
static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t append_utf8(char *out, size_t pos, size_t cap, uint32_t cp) {
    if (cp < 0x80) {
        if (pos + 1 < cap) out[pos++] = (char)cp;
    } else if (cp < 0x800) {
        if (pos + 2 < cap) {
            out[pos++] = (char)(0xC0 | (cp >> 6));
            out[pos++] = (char)(0x80 | (cp & 0x3F));
        }
    } else if (cp < 0x10000) {
        if (pos + 3 < cap) {
            out[pos++] = (char)(0xE0 | (cp >> 12));
            out[pos++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[pos++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    return pos;
}

/* Decode a JSON string literal starting at the opening '"' */
static const char *decode_json_string(const char *p, char *out, size_t cap) {
    if (!p || *p != '"' || !out || !cap) return NULL;
    p++;
    size_t n = 0;
    while (*p && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\' && *p) {
            char e = *p++;
            if (e == 'n') { if (n + 1 < cap) out[n++] = '\n'; }
            else if (e == 'r') { if (n + 1 < cap) out[n++] = '\r'; }
            else if (e == 't') { if (n + 1 < cap) out[n++] = '\t'; }
            else if (e == 'u' && p[0] && p[1] && p[2] && p[3]) {
                int h0 = hex_val(p[0]), h1 = hex_val(p[1]), h2 = hex_val(p[2]), h3 = hex_val(p[3]);
                if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                    uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                    if (cp == 0x2013 || cp == 0x2014) cp = '-';
                    else if (cp == 0x2018 || cp == 0x2019) cp = '\'';
                    else if (cp == 0x201C || cp == 0x201D) cp = '"';
                    n = append_utf8(out, n, cap, cp);
                    p += 4;
                }
            } else {
                if (n + 1 < cap) out[n++] = e;
            }
        } else {
            if (n + 1 < cap) out[n++] = (char)c;
        }
    }
    out[n] = 0;
    return *p == '"' ? p + 1 : NULL;
}

static void decode_html_entities(const char *src, char *dst, size_t cap) {
    size_t n = 0;
    for (const char *p = src; p && *p && n + 4 < cap;) {
        if (*p == '&') {
            if (strncmp(p, "&amp;", 5) == 0) { dst[n++] = '&'; p += 5; continue; }
            if (strncmp(p, "&#038;", 6) == 0) { dst[n++] = '&'; p += 6; continue; }
            if (strncmp(p, "&#38;", 5) == 0) { dst[n++] = '&'; p += 5; continue; }
            if (strncmp(p, "&lt;", 4) == 0) { dst[n++] = '<'; p += 4; continue; }
            if (strncmp(p, "&gt;", 4) == 0) { dst[n++] = '>'; p += 4; continue; }
            if (strncmp(p, "&quot;", 6) == 0) { dst[n++] = '"'; p += 6; continue; }
            if (strncmp(p, "&#39;", 5) == 0) { dst[n++] = '\''; p += 5; continue; }
            if (strncmp(p, "&nbsp;", 6) == 0) { dst[n++] = ' '; p += 6; continue; }
            if (strncmp(p, "&#8211;", 7) == 0 || strncmp(p, "&#8212;", 7) == 0) { dst[n++] = '-'; p += 7; continue; }
            if (strncmp(p, "&#8216;", 7) == 0 || strncmp(p, "&#8217;", 7) == 0) { dst[n++] = '\''; p += 7; continue; }
            if (strncmp(p, "&#8220;", 7) == 0 || strncmp(p, "&#8221;", 7) == 0) { dst[n++] = '"'; p += 7; continue; }
            if (strncmp(p, "&#8230;", 7) == 0) { dst[n++] = '.'; dst[n++] = '.'; dst[n++] = '.'; p += 7; continue; }
            if (strncmp(p, "&#46;", 5) == 0) { dst[n++] = '.'; p += 5; continue; }
        }
        dst[n++] = *p++;
    }
    dst[n] = 0;
}

static void strip_html_text(const char *start, const char *end, char *out, size_t cap) {
    char *raw = malloc((size_t)(end - start) + 1);
    if (!raw) { if (cap) out[0] = 0; return; }
    size_t n = 0;
    int in_ws = 1;
    int in_script = 0;
    for (const char *p = start; p < end && n + 1 < (size_t)(end - start) + 1; p++) {
        if (!in_script && strncasecmp(p, "<script", 7) == 0) {
            in_script = 1;
            continue;
        }
        if (in_script) {
            if (strncasecmp(p, "</script>", 9) == 0) {
                in_script = 0;
                p += 8;
            }
            continue;
        }
        if (*p == '<') {
            while (p < end && *p != '>') p++;
            if (!in_ws) { raw[n++] = ' '; in_ws = 1; }
            continue;
        }
        unsigned char c = (unsigned char)*p;
        if (isspace(c)) {
            if (!in_ws) { raw[n++] = ' '; in_ws = 1; }
        } else {
            raw[n++] = (char)c;
            in_ws = 0;
        }
    }
    while (n > 0 && raw[n - 1] == ' ') n--;
    raw[n] = 0;
    decode_html_entities(raw, out, cap);
    free(raw);
}

static const char *strcasestr_local(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return hay;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return p;
    }
    return NULL;
}

static void clean_pc_title(const char *raw_title, char *out, size_t cap) {
    char decoded[512];
    decode_html_entities(raw_title, decoded, sizeof(decoded));
    const char *p = decoded;
    while (*p == ' ') p++;
    if (strncasecmp(p, "PC", 2) == 0 && (p[2] == ' ' || p[2] == '-')) {
        p += 2;
        while (*p == ' ' || *p == '-') p++;
    }
    snprintf(out, cap, "%s", p);
}

typedef struct {
    char url[768];
    char label[256];
} pc_dl_item_t;

typedef struct {
    int id;
    char source[16];
    char title[256];
    char link[512];
    char summary[256];
    pc_dl_item_t downloads[PC_MAX_VARIANTS];
    int dl_count;
    int score;
} pc_post_t;

static void add_dl_unique(pc_post_t *post, const char *url_raw, const char *label_raw) {
    if (!url_raw || !url_raw[0] || post->dl_count >= PC_MAX_VARIANTS) return;
    char url[768];
    decode_html_entities(url_raw, url, sizeof(url));
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) return;
    for (int i = 0; i < post->dl_count; i++) {
        if (strcmp(post->downloads[i].url, url) == 0) return;
    }
    pc_dl_item_t *it = &post->downloads[post->dl_count++];
    snprintf(it->url, sizeof(it->url), "%s", url);
    snprintf(it->label, sizeof(it->label), "%s", label_raw && label_raw[0] ? label_raw : "PC Save Archive");
}

static void extract_sgp_downloads(const char *html, pc_post_t *post) {
    const char *cur = html;
    int idx = 0;
    while ((cur = strstr(cur, "data-downloadurl=\"")) != NULL && post->dl_count < PC_MAX_VARIANTS) {
        cur += 18;
        const char *q = strchr(cur, '"');
        if (!q || (size_t)(q - cur) >= 760) break;
        char url[768];
        memcpy(url, cur, (size_t)(q - cur));
        url[q - cur] = 0;

        /* Look ahead up to next download button or end for short description */
        const char *next_btn = strstr(q, "data-downloadurl=\"");
        const char *end = next_btn ? next_btn : (q + strlen(q));
        if ((size_t)(end - q) > 1600) end = q + 1600;
        const char *desc_tag = strstr(q, "Description");
        const char *snip_start = (desc_tag && desc_tag < end) ? desc_tag + 11 : q;
        char desc[256] = {0};
        strip_html_text(snip_start, end, desc, sizeof(desc));

        /* Trim leading "Download" or ad noise */
        char *d = desc;
        while (*d == ' ' || *d == '>') d++;
        if (strncasecmp(d, "Download", 8) == 0) {
            d += 8;
            while (*d == ' ') d++;
        }
        if (strstr(d, "atOptions") != NULL) d[0] = 0;
        if (strlen(d) > 170) {
            d[167] = '.'; d[168] = '.'; d[169] = '.'; d[170] = 0;
        }
        char label[256];
        idx++;
        if (d[0]) snprintf(label, sizeof(label), "Save #%d — %s", idx, d);
        else snprintf(label, sizeof(label), "Save #%d (.7z Archive)", idx);

        add_dl_unique(post, url, label);
        cur = q + 1;
    }
}

static int is_archive_or_dl_url(const char *u) {
    if (!u || strncmp(u, "http", 4) != 0) return 0;
    if (strcasestr_local(u, "/wp-content/plugins/") ||
        strcasestr_local(u, "/wp-content/themes/") ||
        strcasestr_local(u, "downloadyoutubeimage.com") ||
        strcasestr_local(u, "/pages/") ||
        strcasestr_local(u, ".css") || strcasestr_local(u, ".js") ||
        strcasestr_local(u, ".png") || strcasestr_local(u, ".jpg") ||
        strcasestr_local(u, ".webp") || strcasestr_local(u, ".svg"))
        return 0;
    return (strcasestr_local(u, "/download/") != NULL ||
            strcasestr_local(u, "wpdmdl=") != NULL ||
            strcasestr_local(u, "moddingfile.com/") != NULL ||
            strcasestr_local(u, ".zip") != NULL ||
            strcasestr_local(u, ".rar") != NULL ||
            strcasestr_local(u, ".7z") != NULL);
}

static void extract_html_dl_links(const char *html, pc_dl_item_t *out, int max_out, int *out_n) {
    *out_n = 0;
    const char *cur = html;
    while (*out_n < max_out && (cur = strstr(cur, "href=\"")) != NULL) {
        cur += 6;
        const char *q = strchr(cur, '"');
        if (!q || (size_t)(q - cur) >= 760) continue;
        char raw[768], url[768];
        memcpy(raw, cur, (size_t)(q - cur));
        raw[q - cur] = 0;
        decode_html_entities(raw, url, sizeof(url));
        if (!is_archive_or_dl_url(url)) {
            cur = q + 1;
            continue;
        }
        int dup = 0;
        for (int i = 0; i < *out_n; i++) {
            if (strcmp(out[i].url, url) == 0) { dup = 1; break; }
        }
        if (!dup) {
            pc_dl_item_t *it = &out[(*out_n)++];
            snprintf(it->url, sizeof(it->url), "%s", url);
            const char *slash = strrchr(url, '/');
            const char *fname = (slash && slash[1]) ? slash + 1 : "PC Save Archive";
            char clean_fn[128];
            snprintf(clean_fn, sizeof(clean_fn), "%s", fname);
            char *qm = strchr(clean_fn, '?');
            if (qm) *qm = 0;
            size_t fnl = strlen(clean_fn);
            if (fnl > 5 && strcasecmp(clean_fn + fnl - 5, ".html") == 0) clean_fn[fnl - 5] = 0;
            snprintf(it->label, sizeof(it->label), "%s", clean_fn[0] ? clean_fn : "Download Archive");
        }
        cur = q + 1;
    }

    /* Also scan data-downloadurl="..." in case a SaveGame.Pro page URL is resolved directly */
    cur = html;
    while (*out_n < max_out && (cur = strstr(cur, "data-downloadurl=\"")) != NULL) {
        cur += 18;
        const char *q = strchr(cur, '"');
        if (!q || (size_t)(q - cur) >= 760) break;
        char raw[768], url[768];
        memcpy(raw, cur, (size_t)(q - cur));
        raw[q - cur] = 0;
        decode_html_entities(raw, url, sizeof(url));
        int dup = 0;
        for (int i = 0; i < *out_n; i++) {
            if (strcmp(out[i].url, url) == 0) { dup = 1; break; }
        }
        if (!dup) {
            pc_dl_item_t *it = &out[(*out_n)++];
            snprintf(it->url, sizeof(it->url), "%s", url);
            snprintf(it->label, sizeof(it->label), "Save #%d (.7z Archive)", *out_n);
        }
        cur = q + 1;
    }
}

/* Locate a top-level (depth == 1) JSON string or {rendered: "..."} value inside [obj, obj_end) */
static int wp_extract_rendered(const char *obj, const char *obj_end, const char *field,
                               char *out, size_t cap) {
    out[0] = 0;
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\"", field);
    size_t pat_len = strlen(pat);
    const char *p = obj;
    int in_str = 0, depth = 0;
    while (p < obj_end) {
        if (!in_str) {
            if (*p == '{') {
                depth++;
                p++;
                continue;
            }
            if (*p == '}') {
                depth--;
                p++;
                continue;
            }
            if (*p == '"') {
                if (depth == 1 && (size_t)(obj_end - p) > pat_len &&
                    strncmp(p, pat, pat_len) == 0) {
                    const char *c = p + pat_len;
                    while (c < obj_end && (*c == ' ' || *c == '\t')) c++;
                    if (c < obj_end && *c == ':') {
                        c++;
                        while (c < obj_end && (*c == ' ' || *c == '\t')) c++;
                        if (c < obj_end && *c == '"') {
                            decode_json_string(c, out, cap);
                            return 0;
                        }
                        if (c < obj_end && *c == '{') {
                            const char *rend = strstr(c, "\"rendered\"");
                            if (rend && rend < obj_end) {
                                rend += 10;
                                while (rend < obj_end && (*rend == ' ' || *rend == ':' || *rend == '\t')) rend++;
                                if (rend < obj_end && *rend == '"') {
                                    decode_json_string(rend, out, cap);
                                    return 0;
                                }
                            }
                        }
                    }
                }
                in_str = 1;
                p++;
                continue;
            }
            p++;
        } else {
            if (*p == '\\' && p + 1 < obj_end) {
                p += 2;
                continue;
            }
            if (*p == '"') in_str = 0;
            p++;
        }
    }
    return -1;
}

static int score_title_match(const char *title, const char *query) {
    if (!query || !query[0]) return 0;
    if (strcasestr_local(title, query) != NULL) return 2;
    char qcopy[256];
    snprintf(qcopy, sizeof(qcopy), "%s", query);
    int toks = 0, hits = 0;
    char *saveptr = NULL;
    for (char *tok = strtok_r(qcopy, " ", &saveptr); tok; tok = strtok_r(NULL, " ", &saveptr)) {
        if (strlen(tok) < 2) continue;
        toks++;
        if (strcasestr_local(title, tok) != NULL) hits++;
    }
    if (toks > 0 && hits == toks) return 1;
    return 0;
}

static void parse_wp_posts(const char *json, size_t json_len, const char *source, const char *query,
                           pc_post_t *posts, int max_posts, int *io_count) {
    if (!json || json_len < 2 || json[0] != '[') return;
    const char *p = json;
    const char *end = json + json_len;
    int in_str = 0, depth = 0;
    const char *obj_start = NULL;

    size_t content_cap = 256 * 1024;
    char *content_buf = malloc(content_cap);
    if (!content_buf) return;

    while (p < end && *io_count < max_posts) {
        char c = *p;
        if (!in_str) {
            if (c == '"') {
                in_str = 1;
            } else if (c == '{') {
                if (depth == 0) obj_start = p;
                depth++;
            } else if (c == '}') {
                depth--;
                if (depth == 0 && obj_start) {
                    const char *obj_end = p + 1;
                    pc_post_t *post = &posts[*io_count];
                    memset(post, 0, sizeof(*post));
                    snprintf(post->source, sizeof(post->source), "%s", source);

                    const char *idp = strstr(obj_start, "\"id\":");
                    if (idp && idp < obj_end) post->id = atoi(idp + 5);

                    char raw_title[512] = {0}, raw_link[512] = {0}, raw_exc[1024] = {0};
                    wp_extract_rendered(obj_start, obj_end, "title", raw_title, sizeof(raw_title));
                    wp_extract_rendered(obj_start, obj_end, "link", raw_link, sizeof(raw_link));
                    clean_pc_title(raw_title, post->title, sizeof(post->title));
                    snprintf(post->link, sizeof(post->link), "%s", raw_link);

                    if (strcmp(source, "savegame.pro") == 0) {
                        content_buf[0] = 0;
                        wp_extract_rendered(obj_start, obj_end, "content", content_buf, content_cap);
                        extract_sgp_downloads(content_buf, post);
                        if (post->dl_count > 0) {
                            snprintf(post->summary, sizeof(post->summary), "%s", post->downloads[0].label);
                        }
                    } else {
                        wp_extract_rendered(obj_start, obj_end, "excerpt", raw_exc, sizeof(raw_exc));
                        strip_html_text(raw_exc, raw_exc + strlen(raw_exc),
                                        post->summary, sizeof(post->summary));
                    }

                    post->score = score_title_match(post->title, query);
                    if (post->id > 0 && post->title[0]) {
                        (*io_count)++;
                    }
                    obj_start = NULL;
                }
            }
            p++;
        } else {
            if (c == '\\' && p + 1 < end) {
                p += 2;
                continue;
            }
            if (c == '"') in_str = 0;
            p++;
        }
    }
    free(content_buf);
}

static int cmp_posts(const void *a, const void *b) {
    const pc_post_t *pa = (const pc_post_t *)a;
    const pc_post_t *pb = (const pc_post_t *)b;
    if (pb->score != pa->score) return pb->score - pa->score;
    int da = pa->dl_count > 0 ? 1 : 0;
    int db = pb->dl_count > 0 ? 1 : 0;
    if (db != da) return db - da;
    return 0;
}

static int parse_header_int(const char *hdrs, const char *key) {
    if (!hdrs) return 0;
    const char *p = strcasestr_local(hdrs, key);
    if (!p) return 0;
    p += strlen(key);
    while (*p == ':' || *p == ' ' || *p == '\t') p++;
    return atoi(p);
}

/* ── Extracted File Scanner & Metadata Persistence ────────────────── */
typedef struct {
    char rel[384];
    uint64_t size;
    char hex[33];
    char asc[17];
    char hint[160];
} pc_file_meta_t;

static void scan_extracted_files_rec(const char *base_dir, const char *rel_prefix,
                                     pc_file_meta_t *out, int max_out, int *io_n,
                                     uint64_t *io_total, int depth) {
    if (depth > 6 || *io_n >= max_out) return;
    char dir[PC_MAX_PATH];
    if (rel_prefix[0]) snprintf(dir, sizeof(dir), "%s/%s", base_dir, rel_prefix);
    else snprintf(dir, sizeof(dir), "%s", base_dir);

    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) && *io_n < max_out) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char rel[384], full[PC_MAX_PATH];
        if (rel_prefix[0]) snprintf(rel, sizeof(rel), "%s/%s", rel_prefix, ent->d_name);
        else snprintf(rel, sizeof(rel), "%s", ent->d_name);
        snprintf(full, sizeof(full), "%s/%s", base_dir, rel);

        struct stat st;
        if (stat(full, &st) < 0) continue;
        if (S_ISDIR(st.st_mode)) {
            scan_extracted_files_rec(base_dir, rel, out, max_out, io_n, io_total, depth + 1);
            continue;
        }
        if (!S_ISREG(st.st_mode)) continue;

        pc_file_meta_t *m = &out[(*io_n)++];
        memset(m, 0, sizeof(*m));
        snprintf(m->rel, sizeof(m->rel), "%s", rel);
        m->size = (uint64_t)st.st_size;
        *io_total += m->size;

        uint8_t head[512] = {0};
        ssize_t hn = 0;
        int fd = open(full, O_RDONLY);
        if (fd >= 0) {
            hn = read(fd, head, sizeof(head));
            if (hn < 0) hn = 0;
            close(fd);
        }
        ssize_t hm = hn < 16 ? hn : 16;
        for (ssize_t i = 0; i < hm; i++) {
            snprintf(m->hex + i * 2, 3, "%02X", head[i]);
            m->asc[i] = (head[i] >= 0x20 && head[i] <= 0x7e && head[i] != '"' && head[i] != '\\')
                            ? (char)head[i]
                            : '.';
        }
        snprintf(m->hint, sizeof(m->hint), "%s", pc_detect_magic_hint(head, (size_t)hn));
    }
    closedir(d);
}

static void make_slug(const char *src, char *out, size_t cap) {
    size_t n = 0;
    int last_dash = 1;
    for (const unsigned char *p = (const unsigned char *)src; p && *p && n + 1 < cap; p++) {
        if (isalnum(*p)) {
            out[n++] = (char)tolower(*p);
            last_dash = 0;
        } else if (!last_dash) {
            out[n++] = '-';
            last_dash = 1;
        }
    }
    while (n > 0 && out[n - 1] == '-') n--;
    if (n == 0) snprintf(out, cap, "pc-save");
    else out[n] = 0;
}

static void extract_cd_filename(const char *hdrs, const char *url, char *out, size_t cap) {
    out[0] = 0;
    if (hdrs) {
        const char *cd = strcasestr_local(hdrs, "Content-Disposition:");
        if (cd) {
            const char *fn = strcasestr_local(cd, "filename=");
            const char *eol = strchr(cd, '\n');
            if (fn && (!eol || fn < eol)) {
                fn += 9;
                if (*fn == '"') fn++;
                size_t n = 0;
                while (fn[n] && fn[n] != '"' && fn[n] != ';' && fn[n] != '\r' && fn[n] != '\n' && n + 1 < cap) {
                    out[n] = fn[n];
                    n++;
                }
                out[n] = 0;
            }
        }
    }
    if (!out[0] && url) {
        const char *sl = strrchr(url, '/');
        if (sl && sl[1]) {
            snprintf(out, cap, "%s", sl + 1);
            char *qm = strchr(out, '?');
            if (qm) *qm = 0;
            size_t fl = strlen(out);
            if (fl > 5 && strcasecmp(out + fl - 5, ".html") == 0 && strchr(out, '.') != out + fl - 5) {
                out[fl - 5] = 0;
            } else if (fl > 4 && strcasecmp(out + fl - 4, ".htm") == 0 && strchr(out, '.') != out + fl - 4) {
                out[fl - 4] = 0;
            }
        }
    }
    if (!out[0]) snprintf(out, cap, "pc_save.sav");
}

static int is_allowed_resolve_url(const char *u) {
    return (strncmp(u, "https://savegame.pro/", 21) == 0 ||
            strncmp(u, "https://www.savegameworld.com/", 30) == 0 ||
            strncmp(u, "https://savegameworld.com/", 26) == 0);
}

static int write_text_atomic(const char *path, const char *text) {
    char tmp[PC_MAX_PATH];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) return -1;
    int fd = open(tmp, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) return -1;
    size_t len = strlen(text), off = 0;
    while (off < len) {
        ssize_t w = write(fd, text + off, len - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { close(fd); unlink(tmp); return -1; }
        off += (size_t)w;
    }
    close(fd);
    return rename(tmp, path);
}

static int read_text_file(const char *path, char *out, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, out, cap - 1);
    close(fd);
    if (n < 0) return -1;
    out[n] = 0;
    return 0;
}

static void append_files_json(char *json, size_t cap, int *pos,
                              const pc_file_meta_t *files, int nfiles) {
    *pos += snprintf(json + *pos, cap - (size_t)*pos, "[");
    for (int i = 0; i < nfiles; i++) {
        if (*pos + 900 >= (int)cap) break;
        char rel_e[768], hint_e[320], asc_e[48];
        json_escape(files[i].rel, rel_e, sizeof(rel_e));
        json_escape(files[i].hint, hint_e, sizeof(hint_e));
        json_escape(files[i].asc, asc_e, sizeof(asc_e));
        if (i > 0) json[(*pos)++] = ',';
        *pos += snprintf(json + *pos, cap - (size_t)*pos,
                         "{\"rel\":\"%s\",\"size\":%llu,\"magic_hex\":\"%s\","
                         "\"magic_ascii\":\"%s\",\"hint\":\"%s\"}",
                         rel_e, (unsigned long long)files[i].size,
                         files[i].hex, asc_e, hint_e);
    }
    *pos += snprintf(json + *pos, cap - (size_t)*pos, "]");
}

static int is_html_response(const savehub_http_resp_t *r) {
    if (!r || !r->body || r->body_len < 10) return 0;
    const char *p = (const char *)r->body;
    size_t i = 0;
    while (i < r->body_len && i < 64 && isspace((unsigned char)p[i])) i++;
    if (i >= r->body_len) return 0;
    return (strncasecmp(p + i, "<!DOCTYPE", 9) == 0 ||
            strncasecmp(p + i, "<html", 5) == 0);
}

static int extract_form_input_val(const char *html, const char *name, char *out, size_t cap) {
    out[0] = 0;
    char pat1[64], pat2[64];
    snprintf(pat1, sizeof(pat1), "name=\"%s\"", name);
    snprintf(pat2, sizeof(pat2), "name='%s'", name);
    const char *p = strstr(html, pat1);
    if (!p) p = strstr(html, pat2);
    if (!p) return -1;
    const char *gt = strchr(p, '>');
    const char *tag_start = p;
    while (tag_start > html && *tag_start != '<') tag_start--;
    const char *v = strstr(tag_start, "value=\"");
    if (!v || (gt && v > gt)) {
        v = strstr(tag_start, "value='");
        if (!v || (gt && v > gt)) return -1;
    }
    char q = v[6];
    v += 7;
    size_t n = 0;
    while (v[n] && v[n] != q && n + 1 < cap) {
        out[n] = v[n];
        n++;
    }
    out[n] = 0;
    return 0;
}

static int try_resolve_moddingfile_post(const char *page_url, const char *html,
                                        savehub_http_progress_fn prog_cb, void *prog_ctx,
                                        savehub_http_resp_t *out_resp) {
    if (!html || strstr(html, "moddingfile.com") == NULL) return 0;
    if (strcasestr_local(html, "g-recaptcha") || strcasestr_local(html, "h-captcha") ||
        strcasestr_local(html, "cf-turnstile"))
        return 0;
    char op[64] = {0}, id[64] = {0}, rand_v[128] = {0}, ref_v[256] = {0};
    if (extract_form_input_val(html, "op", op, sizeof(op)) < 0 || strcmp(op, "download2") != 0)
        return 0;
    if (extract_form_input_val(html, "id", id, sizeof(id)) < 0 || !id[0])
        return 0;
    extract_form_input_val(html, "rand", rand_v, sizeof(rand_v));
    extract_form_input_val(html, "referer", ref_v, sizeof(ref_v));

    char id_e[128], rand_e[256], ref_e[512], form[1024], hdrs[2300];
    url_encode_q(id, id_e, sizeof(id_e));
    url_encode_q(rand_v, rand_e, sizeof(rand_e));
    url_encode_q(ref_v, ref_e, sizeof(ref_e));
    int flen = snprintf(form, sizeof(form),
                        "op=download2&id=%s&rand=%s&referer=%s&method_free=&method_premium=",
                        id_e, rand_e, ref_e);
    snprintf(hdrs, sizeof(hdrs),
             "Content-Type: application/x-www-form-urlencoded\r\n"
             "Origin: https://moddingfile.com\r\n"
             "Referer: %s", page_url);

    savehub_trace(20, "pc_download: resolving moddingfile POST id=%s", id);
    if (savehub_http_request_prog("POST", page_url, hdrs, form, (size_t)flen,
                                  128u * 1024u * 1024u, 0, prog_cb, prog_ctx, out_resp) < 0)
        return -1;
    return 1;
}

typedef struct {
    char dl_url[2048];
    char title[256];
    char variant[256];
    char source[64];
} pc_dl_req_t;

typedef struct {
    int running;
    int done;
    char title[256];
    char phase[96];
    size_t bytes;
    int64_t total;
    time_t started_ts;
    time_t finished_ts;
    char error[512];
    char *result_json;
} pc_dl_job_t;

typedef struct {
    void (*set_phase)(void *ctx, const char *phase, size_t bytes, int64_t total);
    savehub_http_progress_fn prog_cb;
    void *ctx;
} pc_dl_hooks_t;

static pthread_mutex_t g_pc_dl_mtx = PTHREAD_MUTEX_INITIALIZER;
static pc_dl_job_t g_pc_dl_job;

static void pc_dl_set_phase_job(void *ctx, const char *phase, size_t bytes, int64_t total) {
    (void)ctx;
    pthread_mutex_lock(&g_pc_dl_mtx);
    if (phase) snprintf(g_pc_dl_job.phase, sizeof(g_pc_dl_job.phase), "%s", phase);
    g_pc_dl_job.bytes = bytes;
    g_pc_dl_job.total = total;
    pthread_mutex_unlock(&g_pc_dl_mtx);
}

static int pc_dl_prog_cb(size_t received, int64_t total, void *userdata) {
    (void)userdata;
    pthread_mutex_lock(&g_pc_dl_mtx);
    g_pc_dl_job.bytes = received;
    g_pc_dl_job.total = total;
    pthread_mutex_unlock(&g_pc_dl_mtx);
    return 0;
}

static int pc_download_execute(const pc_dl_req_t *req_in, const pc_dl_hooks_t *hooks,
                               char **out_json,
                               char *out_pack_id, size_t out_pack_id_sz,
                               char *out_err, size_t out_err_sz) {
    *out_json = NULL;
    if (out_pack_id && out_pack_id_sz) out_pack_id[0] = 0;
    if (out_err && out_err_sz) out_err[0] = 0;

    char dl_url[2048];
    snprintf(dl_url, sizeof(dl_url), "%s", req_in->dl_url);
    savehub_trace(20, "pc_download: fetching %s", dl_url);
    if (hooks && hooks->set_phase) hooks->set_phase(hooks->ctx, "Connecting...", 0, -1);

    savehub_http_progress_fn cb = hooks ? hooks->prog_cb : NULL;
    void *cb_ctx = hooks ? hooks->ctx : NULL;
    savehub_http_resp_t resp;
    if (savehub_http_request_prog("GET", dl_url, NULL, NULL, 0,
                                  128u * 1024u * 1024u, 0, cb, cb_ctx, &resp) < 0) {
        if (out_err) snprintf(out_err, out_err_sz, "Download failed: %s", resp.error);
        savehub_http_free(&resp);
        return -1;
    }

    /* If user pasted a SaveGame.Pro / SaveGameWorld post URL, auto-follow its first archive link */
    if (resp.status_code == 200 && is_html_response(&resp) && is_allowed_resolve_url(dl_url)) {
        pc_dl_item_t links[PC_MAX_VARIANTS];
        int nlinks = 0;
        extract_html_dl_links((const char *)resp.body, links, PC_MAX_VARIANTS, &nlinks);
        savehub_http_free(&resp);
        if (nlinks == 0) {
            if (out_err) snprintf(out_err, out_err_sz, "No downloadable save archive found on that page");
            return -1;
        }
        snprintf(dl_url, sizeof(dl_url), "%s", links[0].url);
        if (hooks && hooks->set_phase) hooks->set_phase(hooks->ctx, "Downloading archive...", 0, -1);
        if (savehub_http_request_prog("GET", dl_url, NULL, NULL, 0,
                                      128u * 1024u * 1024u, 0, cb, cb_ctx, &resp) < 0) {
            if (out_err) snprintf(out_err, out_err_sz, "Download failed: %s", resp.error);
            savehub_http_free(&resp);
            return -1;
        }
    }

    /* If download landed on a moddingfile.com HTML form page, submit its download2 form */
    if (resp.status_code == 200 && is_html_response(&resp) &&
        strncmp(dl_url, "https://moddingfile.com/", 24) == 0) {
        savehub_http_resp_t post_resp;
        memset(&post_resp, 0, sizeof(post_resp));
        if (hooks && hooks->set_phase) hooks->set_phase(hooks->ctx, "Downloading via host form...", 0, -1);
        int mr = try_resolve_moddingfile_post(dl_url, (const char *)resp.body,
                                              cb, cb_ctx, &post_resp);
        if (mr != 0) {
            savehub_http_free(&resp);
            if (mr < 0) {
                if (out_err) snprintf(out_err, out_err_sz, "Moddingfile download failed: %s", post_resp.error);
                savehub_http_free(&post_resp);
                return -1;
            }
            resp = post_resp;
        }
    }

    if (resp.status_code != 200 || resp.body_len == 0) {
        if (out_err) {
            snprintf(out_err, out_err_sz, "Server returned HTTP %d (%zu bytes)",
                     resp.status_code, resp.body_len);
        }
        savehub_http_free(&resp);
        return -1;
    }

    if (hooks && hooks->set_phase) {
        hooks->set_phase(hooks->ctx, "Unpacking archive on PS5 SSD...", resp.body_len, (int64_t)resp.body_len);
    }

    char fname[256];
    extract_cd_filename(resp.headers, dl_url, fname, sizeof(fname));

    time_t now = time(NULL);
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    localtime_r(&now, &tmv);
    char slug[64], pack_id[128], pack_dir[PC_MAX_PATH];
    make_slug(req_in->title, slug, sizeof(slug));
    snprintf(pack_id, sizeof(pack_id), "%04d%02d%02d-%02d%02d%02d_%s",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec, slug);
    snprintf(pack_dir, sizeof(pack_dir), "%s/%s", g_pc_root, pack_id);
    for (int seq = 2; seq < 100; seq++) {
        struct stat dst;
        if (stat(pack_dir, &dst) != 0) break;
        snprintf(pack_id, sizeof(pack_id), "%04d%02d%02d-%02d%02d%02d_%s_%d",
                 tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                 tmv.tm_hour, tmv.tm_min, tmv.tm_sec, slug, seq);
        snprintf(pack_dir, sizeof(pack_dir), "%s/%s", g_pc_root, pack_id);
    }

    char files_dir[PC_MAX_PATH], meta_path[PC_MAX_PATH];
    snprintf(files_dir, sizeof(files_dir), "%s/files", pack_dir);
    snprintf(meta_path, sizeof(meta_path), "%s/meta.json", pack_dir);

    char fmt[16] = {0}, err[256] = {0};
    int ext_files = 0;
    uint64_t ext_bytes = 0;
    int er = pc_archive_extract_to_dir(resp.body, resp.body_len, files_dir, fname,
                                       fmt, sizeof(fmt), &ext_files, &ext_bytes,
                                       err, sizeof(err));
    size_t archive_bytes = resp.body_len;
    savehub_http_free(&resp);

    if (er < 0) {
        remove_recursive(pack_dir);
        if (out_err) snprintf(out_err, out_err_sz, "%s", err);
        return -1;
    }

    pc_file_meta_t *fmeta = calloc(64, sizeof(pc_file_meta_t));
    if (!fmeta) {
        remove_recursive(pack_dir);
        if (out_err) snprintf(out_err, out_err_sz, "Out of memory");
        return -1;
    }
    int nfiles = 0;
    uint64_t total_sz = 0;
    scan_extracted_files_rec(files_dir, "", fmeta, 64, &nfiles, &total_sz, 0);

    char stamp[32];
    snprintf(stamp, sizeof(stamp), "%04d-%02d-%02d %02d:%02d:%02d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec);

    size_t mcap = 64 * 1024;
    char *mjson = malloc(mcap);
    if (!mjson) {
        free(fmeta);
        remove_recursive(pack_dir);
        if (out_err) snprintf(out_err, out_err_sz, "Out of memory");
        return -1;
    }
    char id_e[256], t_e[512], v_e[512], s_e[128], fn_e[512], dir_e[2048], u_e[2048];
    json_escape(pack_id, id_e, sizeof(id_e));
    json_escape(req_in->title, t_e, sizeof(t_e));
    json_escape(req_in->variant, v_e, sizeof(v_e));
    json_escape(req_in->source[0] ? req_in->source : "direct", s_e, sizeof(s_e));
    json_escape(fname, fn_e, sizeof(fn_e));
    json_escape(files_dir, dir_e, sizeof(dir_e));
    json_escape(req_in->dl_url, u_e, sizeof(u_e));

    int mpos = snprintf(mjson, mcap,
                        "{\"ok\":true,\"id\":\"%s\",\"title\":\"%s\",\"variant\":\"%s\","
                        "\"source\":\"%s\",\"source_url\":\"%s\",\"filename\":\"%s\",\"format\":\"%s\","
                        "\"archive_bytes\":%zu,\"total_bytes\":%llu,\"file_count\":%d,"
                        "\"timestamp\":\"%s\",\"path\":\"%s\",\"files\":",
                        id_e, t_e, v_e, s_e, u_e, fn_e, fmt, archive_bytes,
                        (unsigned long long)total_sz, nfiles, stamp, dir_e);
    append_files_json(mjson, mcap, &mpos, fmeta, nfiles);
    snprintf(mjson + mpos, mcap - (size_t)mpos, "}");
    free(fmeta);

    mkdir_recursive(pack_dir);
    write_text_atomic(meta_path, mjson);
    notify("SaveHub: Unpacked PC save (%s, %d files)", fmt, nfiles);
    if (out_pack_id && out_pack_id_sz) snprintf(out_pack_id, out_pack_id_sz, "%s", pack_id);
    *out_json = mjson;
    return 0;
}

static void *pc_download_thread(void *arg) {
    pc_dl_req_t *req_in = (pc_dl_req_t *)arg;
    savehub_trace(0, "pc_download_thread: start %.64s", req_in->title);
    char *mjson = NULL;
    char err[512] = {0};
    pc_dl_hooks_t hooks = { pc_dl_set_phase_job, pc_dl_prog_cb, NULL };
    int r = pc_download_execute(req_in, &hooks, &mjson, NULL, 0, err, sizeof(err));
    savehub_trace(0, "pc_download_thread: done rc=%d err=%.64s", r, err);
    free(req_in);

    pthread_mutex_lock(&g_pc_dl_mtx);
    free(g_pc_dl_job.result_json);
    g_pc_dl_job.result_json = NULL;
    if (r == 0 && mjson) {
        g_pc_dl_job.result_json = mjson;
        g_pc_dl_job.error[0] = 0;
        snprintf(g_pc_dl_job.phase, sizeof(g_pc_dl_job.phase), "Done");
    } else {
        free(mjson);
        snprintf(g_pc_dl_job.error, sizeof(g_pc_dl_job.error), "%s", err[0] ? err : "Download failed");
        snprintf(g_pc_dl_job.phase, sizeof(g_pc_dl_job.phase), "Failed");
    }
    g_pc_dl_job.running = 0;
    g_pc_dl_job.done = 1;
    g_pc_dl_job.finished_ts = time(NULL);
    pthread_mutex_unlock(&g_pc_dl_mtx);
    return NULL;
}

static void fetch_pc_catalog_posts(const char *q, int page, const char *src_s,
                                   pc_post_t *posts, int max_posts,
                                   int *out_count, int *out_total, int *out_pages,
                                   char *last_err, size_t err_sz) {
    *out_count = 0;
    *out_total = 0;
    *out_pages = 0;
    if (last_err && err_sz) last_err[0] = 0;

    char q_enc[512] = {0};
    url_encode_q(q, q_enc, sizeof(q_enc));
    int want_sgp = (strcmp(src_s, "sgw") != 0);
    int want_sgw = (strcmp(src_s, "sgw") == 0 || (strcmp(src_s, "both") == 0 && q[0] != 0));

    int post_count = 0;
    int total_sgp = 0, total_pages_sgp = 0;
    int total_sgw = 0, total_pages_sgw = 0;

    if (want_sgp) {
        char api_url[768];
        int pp = q[0] ? 20 : 12;
        snprintf(api_url, sizeof(api_url),
                 "https://savegame.pro/wp-json/wp/v2/posts?%s%s%spage=%d&per_page=%d&_fields=id,title,link,content",
                 q_enc[0] ? "search=" : "", q_enc[0] ? q_enc : "", q_enc[0] ? "&" : "", page, pp);
        savehub_http_resp_t resp;
        if (savehub_http_request("GET", api_url, NULL, NULL, 0, 4u * 1024u * 1024u, &resp) == 0 &&
            resp.status_code == 200 && resp.body) {
            total_sgp = parse_header_int(resp.headers, "X-WP-Total");
            total_pages_sgp = parse_header_int(resp.headers, "X-WP-TotalPages");
            parse_wp_posts((const char *)resp.body, resp.body_len, "savegame.pro", q,
                           posts, max_posts, &post_count);
        } else if (last_err && resp.error[0]) {
            snprintf(last_err, err_sz, "%s", resp.error);
        }
        savehub_http_free(&resp);
    }

    if (want_sgw && post_count < max_posts) {
        char api_url[768];
        int pp = q[0] ? 15 : 12;
        snprintf(api_url, sizeof(api_url),
                 "https://www.savegameworld.com/wp-json/wp/v2/posts?%s%s%spage=%d&per_page=%d&_fields=id,title,link,excerpt",
                 q_enc[0] ? "search=" : "", q_enc[0] ? q_enc : "", q_enc[0] ? "&" : "", page, pp);
        savehub_http_resp_t resp;
        if (savehub_http_request("GET", api_url, NULL, NULL, 0, 2u * 1024u * 1024u, &resp) == 0 &&
            resp.status_code == 200 && resp.body) {
            total_sgw = parse_header_int(resp.headers, "X-WP-Total");
            total_pages_sgw = parse_header_int(resp.headers, "X-WP-TotalPages");
            parse_wp_posts((const char *)resp.body, resp.body_len, "savegameworld.com", q,
                           posts, max_posts, &post_count);
        } else if (last_err && !last_err[0] && resp.error[0]) {
            snprintf(last_err, err_sz, "%s", resp.error);
        }
        savehub_http_free(&resp);
    }

    if (q[0] && post_count > 1) {
        qsort(posts, (size_t)post_count, sizeof(pc_post_t), cmp_posts);
    }
    *out_count = post_count;
    *out_total = total_sgp + total_sgw;
    *out_pages = total_pages_sgp > total_pages_sgw ? total_pages_sgp : total_pages_sgw;
}

/* ── PC Pack Analysis Helpers ────────────────────────────────────── */
static void scan_pack_files_for_analysis_rec(const char *base_dir, const char *rel_prefix,
                                             pc_pack_file_t *out, int max_out, int *io_n, int depth) {
    if (depth > 6 || *io_n >= max_out) return;
    char dir[PC_MAX_PATH];
    if (rel_prefix[0]) snprintf(dir, sizeof(dir), "%s/%s", base_dir, rel_prefix);
    else snprintf(dir, sizeof(dir), "%s", base_dir);

    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) && *io_n < max_out) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char rel[384], full[PC_MAX_PATH];
        if (rel_prefix[0]) snprintf(rel, sizeof(rel), "%s/%s", rel_prefix, ent->d_name);
        else snprintf(rel, sizeof(rel), "%s", ent->d_name);
        snprintf(full, sizeof(full), "%s/%s", base_dir, rel);

        struct stat st;
        if (stat(full, &st) < 0) continue;
        if (S_ISDIR(st.st_mode)) {
            scan_pack_files_for_analysis_rec(base_dir, rel, out, max_out, io_n, depth + 1);
            continue;
        }
        if (!S_ISREG(st.st_mode)) continue;

        pc_pack_file_t *pf = &out[(*io_n)++];
        memset(pf, 0, sizeof(*pf));
        snprintf(pf->rel, sizeof(pf->rel), "%s", rel);
        pf->size = (uint64_t)st.st_size;
        int fd = open(full, O_RDONLY);
        if (fd >= 0) {
            ssize_t r = read(fd, pf->head, sizeof(pf->head));
            pf->head_len = r > 0 ? (size_t)r : 0;
            close(fd);
        }
    }
    closedir(d);
}

static int analyze_stored_pack_against_donors(const char *pack_id,
                                              const pc_donor_slot_t *donors, int donor_count,
                                              int forced_donor_idx,
                                              pc_analysis_t *out, char *err, size_t err_sz) {
    char files_dir[PC_MAX_PATH];
    snprintf(files_dir, sizeof(files_dir), "%s/%s/files", g_pc_root, pack_id);
    struct stat st;
    if (stat(files_dir, &st) < 0 || !S_ISDIR(st.st_mode)) {
        if (err) snprintf(err, err_sz, "Downloaded PC pack '%s' not found", pack_id);
        return -1;
    }

    pc_pack_file_t *pfiles = calloc(PC_CONV_SCAN_FILES, sizeof(*pfiles));
    if (!pfiles) {
        if (err) snprintf(err, err_sz, "Out of memory scanning PC files");
        return -1;
    }
    int nfiles = 0;
    scan_pack_files_for_analysis_rec(files_dir, "", pfiles, PC_CONV_SCAN_FILES, &nfiles, 0);

    if (forced_donor_idx >= 0) {
        const pc_donor_slot_t *picked = NULL;
        for (int i = 0; i < donor_count; i++) {
            if (donors[i].slot_idx == forced_donor_idx) { picked = &donors[i]; break; }
        }
        if (!picked) {
            free(pfiles);
            if (err) snprintf(err, err_sz, "Selected donor slot #%d does not belong to this game", forced_donor_idx);
            return -1;
        }
        pc_analyze_pack_for_donor(pfiles, nfiles, picked, out);
    } else {
        pc_analyze_pack_best_donor(pfiles, nfiles, donors, donor_count, out);
    }
    free(pfiles);
    return 0;
}

static void append_analysis_fields(char *json, size_t cap, int *pos, const pc_analysis_t *a, int include_maps) {
    char vl_e[128], ddir_e[256], strat_e[128], pcf_e[128], dnf_e[128], pref_e[512], rsn_e[1024];
    json_escape(a->verdict_label, vl_e, sizeof(vl_e));
    json_escape(a->donor_dir, ddir_e, sizeof(ddir_e));
    json_escape(a->strategy_label, strat_e, sizeof(strat_e));
    json_escape(a->pc_format, pcf_e, sizeof(pcf_e));
    json_escape(a->donor_format, dnf_e, sizeof(dnf_e));
    json_escape(a->strip_prefix, pref_e, sizeof(pref_e));
    json_escape(a->reason, rsn_e, sizeof(rsn_e));

    const char *vcode = a->verdict == PC_VERDICT_READY ? "ready"
                        : (a->verdict == PC_VERDICT_EXPERIMENTAL ? "experimental" : "blocked");
    *pos += snprintf(json + *pos, cap - (size_t)*pos,
                     "\"verdict\":\"%s\",\"verdict_num\":%d,\"verdict_label\":\"%s\",\"score\":%d,"
                     "\"donor_idx\":%d,\"donor_dir\":\"%s\",\"strategy\":\"%s\","
                     "\"pc_format\":\"%s\",\"donor_format\":\"%s\",\"strip_prefix\":\"%s\","
                     "\"mapped_bytes\":%llu,\"donor_usable_bytes\":%llu,"
                     "\"singleton_slot_warn\":%s,\"is_ps4_warn\":%s,"
                     "\"map_count\":%d,\"reason\":\"%s\"",
                     vcode, (int)a->verdict, vl_e, a->score,
                     a->donor_idx, ddir_e, strat_e, pcf_e, dnf_e, pref_e,
                     (unsigned long long)a->total_mapped_bytes,
                     (unsigned long long)a->donor_usable_bytes,
                     a->singleton_slot_warn ? "true" : "false",
                     a->is_ps4_warn ? "true" : "false",
                     a->map_count, rsn_e);

    if (include_maps) {
        *pos += snprintf(json + *pos, cap - (size_t)*pos, ",\"mappings\":[");
        int lim = a->map_count < 32 ? a->map_count : 32;
        for (int i = 0; i < lim; i++) {
            if (*pos + 1024 >= (int)cap) break;
            char sr_e[768], dr_e[512];
            json_escape(a->maps[i].src_rel, sr_e, sizeof(sr_e));
            json_escape(a->maps[i].dst_rel, dr_e, sizeof(dr_e));
            if (i > 0) json[(*pos)++] = ',';
            *pos += snprintf(json + *pos, cap - (size_t)*pos,
                             "{\"src\":\"%s\",\"dst\":\"%s\",\"src_size\":%llu,\"dst_size\":%llu}",
                             sr_e, dr_e,
                             (unsigned long long)a->maps[i].src_size,
                             (unsigned long long)a->maps[i].dst_size);
        }
        *pos += snprintf(json + *pos, cap - (size_t)*pos, "]");
    }
}

/* ── One-Click Auto-Test Batch Runner ────────────────────────────── */
#define PC_MAX_AUTOTEST_ITEMS 12

typedef struct {
    char title[256];
    char variant[256];
    char source[64];
    char dl_url[2048];
    char cached_pack_id[128];
    int priority; /* 0 = cached, 1 = fast direct, 2 = slower form host */
} pc_autotest_cand_t;

typedef struct {
    char pack_id[128];
    char source[64];
    char variant[256];
    char dl_url[2048];
    int download_ok;
    int cached;
    char error[256];
    pc_analysis_t analysis;
} pc_autotest_result_t;

typedef struct {
    int running;
    int done;
    int cancel_requested;
    char title_id[32];
    char title_name[256];
    char phase[128];
    int current_index;
    int total_candidates;
    char current_label[256];
    size_t bytes;
    int64_t total;
    time_t started_ts;
    time_t finished_ts;
    int donor_count;
    struct {
        int slot_idx;
        char dir_name[128];
        int is_ps4;
        uint64_t usable_bytes;
        int file_count;
        char main_format[64];
    } donors_summary[PC_CONV_MAX_DONORS];
    int result_count;
    pc_autotest_result_t results[PC_MAX_AUTOTEST_ITEMS];
    char summary[512];
    char error[512];
} pc_autotest_job_t;

static pthread_mutex_t g_at_mtx = PTHREAD_MUTEX_INITIALIZER;
static pc_autotest_job_t *g_at_job = NULL;

static void at_set_phase(void *ctx, const char *phase, size_t bytes, int64_t total) {
    (void)ctx;
    pthread_mutex_lock(&g_at_mtx);
    if (g_at_job && phase) {
        snprintf(g_at_job->phase, sizeof(g_at_job->phase), "%s", phase);
        g_at_job->bytes = bytes;
        g_at_job->total = total;
    }
    pthread_mutex_unlock(&g_at_mtx);
}

static int at_prog_cb(size_t received, int64_t total, void *userdata) {
    (void)userdata;
    int stop = 0;
    pthread_mutex_lock(&g_at_mtx);
    if (g_at_job) {
        g_at_job->bytes = received;
        g_at_job->total = total;
        stop = g_at_job->cancel_requested;
    }
    pthread_mutex_unlock(&g_at_mtx);
    return stop ? 1 : 0;
}

static int tokenize_title_words(const char *s, char words[][32], int max_w) {
    int cnt = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (p && *p && cnt < max_w) {
        while (*p && !isalnum(*p)) p++;
        if (!*p) break;
        char w[32];
        size_t n = 0;
        while (*p && isalnum(*p)) {
            if (n + 1 < sizeof(w)) w[n++] = (char)tolower(*p);
            p++;
        }
        w[n] = 0;
        if (strcmp(w, "the") == 0 || strcmp(w, "of") == 0 || strcmp(w, "and") == 0 ||
            strcmp(w, "edition") == 0 || strcmp(w, "remastered") == 0 ||
            strcmp(w, "complete") == 0 || strcmp(w, "pc") == 0 ||
            strcmp(w, "ps5") == 0 || strcmp(w, "ps4") == 0 || strcmp(w, "save") == 0 ||
            strcmp(w, "savegame") == 0) {
            continue;
        }
        if (n >= 2 || isdigit((unsigned char)w[0])) {
            snprintf(words[cnt++], 32, "%s", w);
        }
    }
    return cnt;
}

static int post_matches_game_title(const char *post_title, const char *game_title) {
    char gw[12][32];
    int ngw = tokenize_title_words(game_title, gw, 12);
    if (ngw == 0) return 1;

    char pw_buf[512];
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)post_title; *p && n + 2 < sizeof(pw_buf); p++) {
        pw_buf[n++] = isalnum(*p) ? (char)tolower(*p) : ' ';
    }
    pw_buf[n] = 0;

    int matched = 0;
    for (int i = 0; i < ngw; i++) {
        const char *tok = gw[i];
        int hit = 0;
        char spaced[40];
        snprintf(spaced, sizeof(spaced), " %s ", tok);
        if (strstr(pw_buf, tok) != NULL) {
            /* Short roman numerals like "vi"/"ii" should appear as a standalone word */
            if (strlen(tok) <= 2 && !isdigit((unsigned char)tok[0])) {
                size_t tl = strlen(tok);
                for (const char *q = strstr(pw_buf, tok); q; q = strstr(q + 1, tok)) {
                    int lb = (q == pw_buf || q[-1] == ' ');
                    int rb = (q[tl] == 0 || q[tl] == ' ');
                    if (lb && rb) { hit = 1; break; }
                }
            } else {
                hit = 1;
            }
        }
        /* Number <-> Roman numeral equivalents for sequels (2/II..6/VI) */
        if (!hit) {
            static const char *const pairs[][2] = {
                {"2", "ii"}, {"3", "iii"}, {"4", "iv"}, {"5", "v"}, {"6", "vi"}
            };
            for (size_t k = 0; k < 5; k++) {
                const char *alt = NULL;
                if (strcmp(tok, pairs[k][0]) == 0) alt = pairs[k][1];
                else if (strcmp(tok, pairs[k][1]) == 0) alt = pairs[k][0];
                if (alt) {
                    size_t al = strlen(alt);
                    for (const char *q = strstr(pw_buf, alt); q; q = strstr(q + 1, alt)) {
                        int lb = (q == pw_buf || q[-1] == ' ');
                        int rb = (q[al] == 0 || q[al] == ' ');
                        if (lb && rb) { hit = 1; break; }
                    }
                }
            }
        }
        if (hit) matched++;
    }
    return matched == ngw;
}

static int cmp_autotest_cand(const void *a, const void *b) {
    const pc_autotest_cand_t *ca = (const pc_autotest_cand_t *)a;
    const pc_autotest_cand_t *cb = (const pc_autotest_cand_t *)b;
    return ca->priority - cb->priority;
}

static int cmp_autotest_result(const void *a, const void *b) {
    const pc_autotest_result_t *ra = (const pc_autotest_result_t *)a;
    const pc_autotest_result_t *rb = (const pc_autotest_result_t *)b;
    int oka = ra->download_ok ? 1 : 0;
    int okb = rb->download_ok ? 1 : 0;
    if (okb != oka) return okb - oka;
    int rank_a = ra->analysis.score + ((int)ra->analysis.verdict * 100);
    int rank_b = rb->analysis.score + ((int)rb->analysis.verdict * 100);
    return rank_b - rank_a;
}

static int add_at_cand(pc_autotest_cand_t *cands, int *cnt, int max_c,
                       const char *title, const char *variant, const char *source,
                       const char *dl_url, const char *cached_id, int priority) {
    if (*cnt >= max_c) return 0;
    for (int i = 0; i < *cnt; i++) {
        if (dl_url[0] && cands[i].dl_url[0] && strcmp(cands[i].dl_url, dl_url) == 0) return 0;
        if (cached_id[0] && cands[i].cached_pack_id[0] && strcmp(cands[i].cached_pack_id, cached_id) == 0) return 0;
    }
    pc_autotest_cand_t *c = &cands[(*cnt)++];
    memset(c, 0, sizeof(*c));
    snprintf(c->title, sizeof(c->title), "%s", title);
    snprintf(c->variant, sizeof(c->variant), "%s", variant);
    snprintf(c->source, sizeof(c->source), "%s", source);
    snprintf(c->dl_url, sizeof(c->dl_url), "%s", dl_url);
    snprintf(c->cached_pack_id, sizeof(c->cached_pack_id), "%s", cached_id);
    c->priority = priority;
    return 1;
}

typedef struct {
    char title_id[32];
    char title_name[256];
    int max_candidates;
} pc_autotest_args_t;

static void *pc_autotest_thread(void *arg) {
    pc_autotest_args_t *args = (pc_autotest_args_t *)arg;
    savehub_trace(20, "pc_autotest: start tid=%s name=%.64s", args->title_id, args->title_name);

    pc_donor_slot_t *donors = calloc(PC_CONV_MAX_DONORS, sizeof(*donors));
    pc_post_t *posts = calloc(PC_MAX_POSTS, sizeof(*posts));
    pc_autotest_cand_t *cands = calloc(PC_MAX_AUTOTEST_ITEMS, sizeof(*cands));
    if (!donors || !posts || !cands) {
        free(donors); free(posts); free(cands); free(args);
        pthread_mutex_lock(&g_at_mtx);
        if (g_at_job) {
            g_at_job->running = 0; g_at_job->done = 1; g_at_job->finished_ts = time(NULL);
            snprintf(g_at_job->error, sizeof(g_at_job->error), "Out of memory starting Auto-Test");
        }
        pthread_mutex_unlock(&g_at_mtx);
        return NULL;
    }

    int donor_count = 0;
    char probe_err[256] = {0};
    at_set_phase(NULL, "Inspecting PS5 donor save slots...", 0, -1);
    savehub_probe_title_donors(args->title_id, donors, PC_CONV_MAX_DONORS, &donor_count, probe_err, sizeof(probe_err));

    pthread_mutex_lock(&g_at_mtx);
    if (g_at_job) {
        g_at_job->donor_count = donor_count;
        for (int i = 0; i < donor_count; i++) {
            g_at_job->donors_summary[i].slot_idx = donors[i].slot_idx;
            snprintf(g_at_job->donors_summary[i].dir_name, sizeof(g_at_job->donors_summary[i].dir_name),
                     "%s", donors[i].dir_name);
            g_at_job->donors_summary[i].is_ps4 = donors[i].is_ps4;
            g_at_job->donors_summary[i].usable_bytes = donors[i].usable_bytes;
            g_at_job->donors_summary[i].file_count = donors[i].file_count;
            if (donors[i].file_count > 0) {
                pc_short_magic_label(donors[i].files[0].head, donors[i].files[0].head_len,
                                     g_at_job->donors_summary[i].main_format,
                                     sizeof(g_at_job->donors_summary[i].main_format));
            }
        }
    }
    int cancelled = g_at_job ? g_at_job->cancel_requested : 1;
    pthread_mutex_unlock(&g_at_mtx);

    if (donor_count == 0) {
        pthread_mutex_lock(&g_at_mtx);
        if (g_at_job) {
            g_at_job->running = 0; g_at_job->done = 1; g_at_job->finished_ts = time(NULL);
            snprintf(g_at_job->phase, sizeof(g_at_job->phase), "No PS5 Donor");
            snprintf(g_at_job->error, sizeof(g_at_job->error),
                     "No save slot found on PS5 for %.64s (%s). Launch the game once to create an empty donor save first.",
                     args->title_name, args->title_id);
        }
        pthread_mutex_unlock(&g_at_mtx);
        free(donors); free(posts); free(cands); free(args);
        return NULL;
    }

    int ncands = 0;
    int max_cands = args->max_candidates > 0 && args->max_candidates <= PC_MAX_AUTOTEST_ITEMS
                        ? args->max_candidates : 6;

    /* Include matching already-downloaded PC save packs first */
    {
        DIR *d = opendir(g_pc_root);
        char *meta_buf = malloc(64 * 1024);
        if (d && meta_buf) {
            struct dirent *ent;
            while ((ent = readdir(d)) && ncands < max_cands) {
                if (ent->d_name[0] == '.') continue;
                char mp[PC_MAX_PATH];
                snprintf(mp, sizeof(mp), "%s/%s/meta.json", g_pc_root, ent->d_name);
                if (read_text_file(mp, meta_buf, 64 * 1024) == 0) {
                    char pt[256] = {0}, pv[256] = {0}, ps[64] = {0}, pu[2048] = {0};
                    jstr(meta_buf, "title", pt, sizeof(pt));
                    jstr(meta_buf, "variant", pv, sizeof(pv));
                    jstr(meta_buf, "source", ps, sizeof(ps));
                    jstr(meta_buf, "source_url", pu, sizeof(pu));
                    if (pt[0] && post_matches_game_title(pt, args->title_name)) {
                        add_at_cand(cands, &ncands, max_cands, pt, pv, ps, pu, ent->d_name, 0);
                    }
                }
            }
        }
        free(meta_buf);
        if (d) closedir(d);
    }

    if (!cancelled) {
        at_set_phase(NULL, "Searching SaveGame.Pro & SaveGameWorld...", 0, -1);
        int post_count = 0, total = 0, pages = 0;
        char cat_err[256] = {0};
        fetch_pc_catalog_posts(args->title_name, 1, "both", posts, PC_MAX_POSTS,
                               &post_count, &total, &pages, cat_err, sizeof(cat_err));

        for (int i = 0; i < post_count && ncands < max_cands; i++) {
            pthread_mutex_lock(&g_at_mtx);
            cancelled = g_at_job ? g_at_job->cancel_requested : 1;
            pthread_mutex_unlock(&g_at_mtx);
            if (cancelled) break;

            if (!post_matches_game_title(posts[i].title, args->title_name)) continue;
            if (posts[i].dl_count > 0) {
                for (int di = 0; di < posts[i].dl_count && ncands < max_cands; di++) {
                    int prio = strstr(posts[i].downloads[di].url, "moddingfile.com") ? 2 : 1;
                    add_at_cand(cands, &ncands, max_cands,
                                posts[i].title, posts[i].downloads[di].label,
                                posts[i].source, posts[i].downloads[di].url, "", prio);
                }
            } else if (is_allowed_resolve_url(posts[i].link)) {
                savehub_http_resp_t rresp;
                if (savehub_http_request("GET", posts[i].link, NULL, NULL, 0,
                                         2u * 1024u * 1024u, &rresp) == 0 &&
                    rresp.status_code == 200 && rresp.body) {
                    pc_dl_item_t links[PC_MAX_VARIANTS];
                    int nl = 0;
                    extract_html_dl_links((const char *)rresp.body, links, PC_MAX_VARIANTS, &nl);
                    for (int li = 0; li < nl && ncands < max_cands; li++) {
                        int prio = strstr(links[li].url, "moddingfile.com") ? 2 : 1;
                        add_at_cand(cands, &ncands, max_cands,
                                    posts[i].title, links[li].label,
                                    posts[i].source, links[li].url, "", prio);
                    }
                }
                savehub_http_free(&rresp);
            }
        }
    }

    if (ncands > 1) qsort(cands, (size_t)ncands, sizeof(cands[0]), cmp_autotest_cand);

    pthread_mutex_lock(&g_at_mtx);
    if (g_at_job) g_at_job->total_candidates = ncands;
    pthread_mutex_unlock(&g_at_mtx);

    pc_dl_hooks_t at_hooks = { at_set_phase, at_prog_cb, NULL };
    for (int ci = 0; ci < ncands; ci++) {
        pthread_mutex_lock(&g_at_mtx);
        cancelled = g_at_job ? g_at_job->cancel_requested : 1;
        if (g_at_job) {
            g_at_job->current_index = ci + 1;
            snprintf(g_at_job->current_label, sizeof(g_at_job->current_label),
                     "%s (%s)", cands[ci].title, cands[ci].variant);
            g_at_job->bytes = 0;
            g_at_job->total = -1;
        }
        pthread_mutex_unlock(&g_at_mtx);
        if (cancelled) break;

        pc_autotest_result_t *res = calloc(1, sizeof(*res));
        if (!res) break;
        snprintf(res->source, sizeof(res->source), "%s", cands[ci].source);
        snprintf(res->variant, sizeof(res->variant), "%s (%s)", cands[ci].title, cands[ci].variant);
        snprintf(res->dl_url, sizeof(res->dl_url), "%s", cands[ci].dl_url);

        if (cands[ci].cached_pack_id[0]) {
            res->cached = 1;
            res->download_ok = 1;
            snprintf(res->pack_id, sizeof(res->pack_id), "%s", cands[ci].cached_pack_id);
            at_set_phase(NULL, "Analyzing cached PC pack...", 0, -1);
        } else {
            pc_dl_req_t dlreq;
            memset(&dlreq, 0, sizeof(dlreq));
            snprintf(dlreq.dl_url, sizeof(dlreq.dl_url), "%s", cands[ci].dl_url);
            snprintf(dlreq.title, sizeof(dlreq.title), "%s", cands[ci].title);
            snprintf(dlreq.variant, sizeof(dlreq.variant), "%s", cands[ci].variant);
            snprintf(dlreq.source, sizeof(dlreq.source), "%s", cands[ci].source);
            char *mjson = NULL;
            char derr[256] = {0}, pid_out[128] = {0};
            if (pc_download_execute(&dlreq, &at_hooks, &mjson, pid_out, sizeof(pid_out),
                                    derr, sizeof(derr)) == 0) {
                res->download_ok = 1;
                snprintf(res->pack_id, sizeof(res->pack_id), "%s", pid_out);
            } else {
                res->download_ok = 0;
                snprintf(res->error, sizeof(res->error), "%s", derr[0] ? derr : "Download failed");
                snprintf(res->analysis.verdict_label, sizeof(res->analysis.verdict_label), "Download Failed");
                snprintf(res->analysis.reason, sizeof(res->analysis.reason), "%s", res->error);
            }
            free(mjson);
        }

        if (res->download_ok) {
            char aerr[256] = {0};
            if (analyze_stored_pack_against_donors(res->pack_id, donors, donor_count, -1,
                                                   &res->analysis, aerr, sizeof(aerr)) < 0) {
                res->analysis.verdict = PC_VERDICT_BLOCKED;
                snprintf(res->analysis.verdict_label, sizeof(res->analysis.verdict_label), "Analysis Error");
                snprintf(res->analysis.reason, sizeof(res->analysis.reason), "%s", aerr);
            }
        }

        pthread_mutex_lock(&g_at_mtx);
        if (g_at_job && g_at_job->result_count < PC_MAX_AUTOTEST_ITEMS) {
            g_at_job->results[g_at_job->result_count++] = *res;
            if (g_at_job->result_count > 1) {
                qsort(g_at_job->results, (size_t)g_at_job->result_count,
                      sizeof(g_at_job->results[0]), cmp_autotest_result);
            }
        }
        pthread_mutex_unlock(&g_at_mtx);
        free(res);
    }

    pthread_mutex_lock(&g_at_mtx);
    if (g_at_job) {
        g_at_job->running = 0;
        g_at_job->done = 1;
        g_at_job->finished_ts = time(NULL);
        snprintf(g_at_job->phase, sizeof(g_at_job->phase),
                 g_at_job->cancel_requested ? "Cancelled" : "Complete");
        if (g_at_job->result_count == 0) {
            snprintf(g_at_job->summary, sizeof(g_at_job->summary),
                     "No PC save entries matched \"%.64s\" on SaveGame.Pro or SaveGameWorld.", args->title_name);
        } else {
            const pc_autotest_result_t *top = &g_at_job->results[0];
            if (top->download_ok && top->analysis.verdict == PC_VERDICT_READY) {
                snprintf(g_at_job->summary, sizeof(g_at_job->summary),
                         "Best save to run: \"%.80s\" (%d/100) — Convertible into a Brand-New Slot from donor \"%.48s\" (%.64s).",
                         top->variant, top->analysis.score, top->analysis.donor_dir, top->analysis.strategy_label);
            } else if (top->download_ok && top->analysis.verdict == PC_VERDICT_EXPERIMENTAL) {
                snprintf(g_at_job->summary, sizeof(g_at_job->summary),
                         "Best candidate is Experimental: \"%.80s\" (%d/100) — safe to try in a Brand-New Slot from \"%.48s\".",
                         top->variant, top->analysis.score, top->analysis.donor_dir);
            } else {
                snprintf(g_at_job->summary, sizeof(g_at_job->summary),
                         "Tested %d candidate(s) for \"%.64s\" — none are safely convertible to your console save layout.",
                         g_at_job->result_count, args->title_name);
            }
        }
    }
    pthread_mutex_unlock(&g_at_mtx);

    free(donors); free(posts); free(cands); free(args);
    savehub_trace(20, "pc_autotest: finished");
    return NULL;
}

/* ── Locked Route Dispatcher (g_mtx held) ─────────────────────────── */
int pc_catalog_handle_locked(int sock, const char *method, const char *url,
                             const char *req, int req_len) {
    /* GET /api/pc_game_donors?title_id=PPSAxxxxx */
    if (strcmp(method, "GET") == 0 && strncmp(url, "/api/pc_game_donors", 19) == 0) {
        char tid[32] = {0};
        query_param(url, "title_id", tid, sizeof(tid));
        if (!tid[0]) {
            http_json(sock, "{\"error\":\"Missing title_id\"}");
            return 1;
        }
        pc_donor_slot_t *donors = calloc(PC_CONV_MAX_DONORS, sizeof(*donors));
        if (!donors) { http_json(sock, "{\"error\":\"Out of memory\"}"); return 1; }
        int nd = 0;
        char err[256] = {0};
        if (savehub_probe_title_donors_locked(tid, donors, PC_CONV_MAX_DONORS, &nd, err, sizeof(err)) < 0) {
            free(donors);
            char err_e[512], json[640];
            json_escape(err, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"%s\"}", err_e);
            http_json(sock, json);
            return 1;
        }
        size_t jcap = 32 * 1024;
        char *json = malloc(jcap);
        if (!json) { free(donors); http_json(sock, "{\"error\":\"Out of memory\"}"); return 1; }
        int pos = snprintf(json, jcap, "{\"ok\":true,\"title_id\":\"%s\",\"donors\":[", tid);
        for (int i = 0; i < nd; i++) {
            char dir_e[256], mf[64] = "Empty", mf_e[128];
            json_escape(donors[i].dir_name, dir_e, sizeof(dir_e));
            if (donors[i].file_count > 0) {
                pc_short_magic_label(donors[i].files[0].head, donors[i].files[0].head_len, mf, sizeof(mf));
            }
            json_escape(mf, mf_e, sizeof(mf_e));
            if (i > 0) json[pos++] = ',';
            pos += snprintf(json + pos, jcap - (size_t)pos,
                            "{\"idx\":%d,\"dir_name\":\"%s\",\"is_ps4\":%s,"
                            "\"usable_bytes\":%llu,\"payload_bytes\":%llu,"
                            "\"file_count\":%d,\"main_format\":\"%s\"}",
                            donors[i].slot_idx, dir_e, donors[i].is_ps4 ? "true" : "false",
                            (unsigned long long)donors[i].usable_bytes,
                            (unsigned long long)donors[i].total_payload_bytes,
                            donors[i].file_count, mf_e);
        }
        snprintf(json + pos, jcap - (size_t)pos, "]}");
        free(donors);
        http_json(sock, json);
        free(json);
        return 1;
    }

    /* POST /api/pc_analyze_pack -> {pack_id, title_id, donor_idx (-1=auto)} */
    if (strcmp(method, "POST") == 0 && strcmp(url, "/api/pc_analyze_pack") == 0) {
        char *body = NULL;
        size_t blen = 0;
        if (read_http_body(sock, req, req_len, &body, &blen, 64 * 1024) < 0) {
            http_json(sock, "{\"error\":\"Invalid request body\"}");
            return 1;
        }
        char pack_id[128] = {0}, tid[32] = {0};
        jstr(body, "pack_id", pack_id, sizeof(pack_id));
        jstr(body, "title_id", tid, sizeof(tid));
        int forced_idx = jint_pc(body, "donor_idx", -1);
        free(body);

        if (!is_safe_single_id(pack_id) || !tid[0]) {
            http_json(sock, "{\"error\":\"pack_id and title_id are required\"}");
            return 1;
        }
        pc_donor_slot_t *donors = calloc(PC_CONV_MAX_DONORS, sizeof(*donors));
        pc_analysis_t *ana = calloc(1, sizeof(*ana));
        if (!donors || !ana) {
            free(donors); free(ana);
            http_json(sock, "{\"error\":\"Out of memory\"}");
            return 1;
        }
        int nd = 0;
        char err[256] = {0};
        savehub_probe_title_donors_locked(tid, donors, PC_CONV_MAX_DONORS, &nd, err, sizeof(err));
        if (analyze_stored_pack_against_donors(pack_id, donors, nd, forced_idx, ana, err, sizeof(err)) < 0) {
            free(donors); free(ana);
            char err_e[512], json[640];
            json_escape(err, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"%s\"}", err_e);
            http_json(sock, json);
            return 1;
        }

        size_t jcap = 64 * 1024;
        char *json = malloc(jcap);
        if (!json) { free(donors); free(ana); http_json(sock, "{\"error\":\"Out of memory\"}"); return 1; }
        char pid_e[256], tid_e[64];
        json_escape(pack_id, pid_e, sizeof(pid_e));
        json_escape(tid, tid_e, sizeof(tid_e));
        int pos = snprintf(json, jcap, "{\"ok\":true,\"pack_id\":\"%s\",\"title_id\":\"%s\",\"donor_count\":%d,",
                           pid_e, tid_e, nd);
        append_analysis_fields(json, jcap, &pos, ana, 1);
        snprintf(json + pos, jcap - (size_t)pos, "}");
        free(donors);
        free(ana);
        http_json(sock, json);
        free(json);
        return 1;
    }

    /* POST /api/pc_install_converted -> Always creates a Brand-New PS5 Save Slot! */
    if (strcmp(method, "POST") == 0 && strcmp(url, "/api/pc_install_converted") == 0) {
        char *body = NULL;
        size_t blen = 0;
        if (read_http_body(sock, req, req_len, &body, &blen, 64 * 1024) < 0) {
            http_json(sock, "{\"error\":\"Invalid request body\"}");
            return 1;
        }
        char pack_id[128] = {0}, tid[32] = {0}, custom_dir[128] = {0}, sub_title[128] = {0};
        jstr(body, "pack_id", pack_id, sizeof(pack_id));
        jstr(body, "title_id", tid, sizeof(tid));
        jstr(body, "custom_dir", custom_dir, sizeof(custom_dir));
        jstr(body, "sub_title", sub_title, sizeof(sub_title));
        int forced_idx = jint_pc(body, "donor_idx", -1);
        int allow_exp = jint_pc(body, "allow_experimental", 1);
        int overwrite_donor = jint_pc(body, "overwrite_donor", 0);
        free(body);

        if (!is_safe_single_id(pack_id) || !tid[0]) {
            http_json(sock, "{\"error\":\"pack_id and title_id are required\"}");
            return 1;
        }

        pc_donor_slot_t *donors = calloc(PC_CONV_MAX_DONORS, sizeof(*donors));
        pc_analysis_t *ana = calloc(1, sizeof(*ana));
        if (!donors || !ana) {
            free(donors); free(ana);
            http_json(sock, "{\"error\":\"Out of memory\"}");
            return 1;
        }
        int nd = 0;
        char err[256] = {0};
        savehub_probe_title_donors_locked(tid, donors, PC_CONV_MAX_DONORS, &nd, err, sizeof(err));
        if (nd == 0) {
            free(donors); free(ana);
            http_json(sock, "{\"error\":\"No console donor save exists for this title yet; launch the game once first\"}");
            return 1;
        }
        if (analyze_stored_pack_against_donors(pack_id, donors, nd, forced_idx, ana, err, sizeof(err)) < 0) {
            free(donors); free(ana);
            char err_e[512], json[640];
            json_escape(err, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"%s\"}", err_e);
            http_json(sock, json);
            return 1;
        }
        free(donors);

        if (ana->verdict == PC_VERDICT_BLOCKED) {
            char rsn_e[1024], json[1200];
            json_escape(ana->reason, rsn_e, sizeof(rsn_e));
            free(ana);
            snprintf(json, sizeof(json), "{\"error\":\"Cannot convert: %s\"}", rsn_e);
            http_json(sock, json);
            return 1;
        }
        if (ana->verdict == PC_VERDICT_EXPERIMENTAL && !allow_exp) {
            free(ana);
            http_json(sock, "{\"error\":\"This PC save is experimental; confirm experimental trial to install\"}");
            return 1;
        }

        if (!sub_title[0]) {
            char *meta_buf = malloc(16 * 1024);
            if (meta_buf) {
                char mp[PC_MAX_PATH];
                snprintf(mp, sizeof(mp), "%s/%s/meta.json", g_pc_root, pack_id);
                if (read_text_file(mp, meta_buf, 16 * 1024) == 0) {
                    jstr(meta_buf, "title", sub_title, sizeof(sub_title));
                }
                free(meta_buf);
            }
        }

        char files_dir[PC_MAX_PATH], new_dir[256] = {0}, snap_id[384] = {0};
        snprintf(files_dir, sizeof(files_dir), "%s/%s/files", g_pc_root, pack_id);
        int nwritten = 0;
        int rc = 0;
        if (overwrite_donor == 1) {
            if (savehub_snapshot_slot_by_idx(ana->donor_idx, snap_id, sizeof(snap_id), err, sizeof(err)) < 0) {
                free(ana);
                char err_e[512], json[640];
                json_escape(err[0] ? err : "Auto-backup snapshot failed", err_e, sizeof(err_e));
                snprintf(json, sizeof(json), "{\"error\":\"%s (original save untouched)\"}", err_e);
                http_json(sock, json);
                return 1;
            }
            rc = savehub_overwrite_converted_slot_locked(ana->donor_idx, files_dir, ana,
                                                         new_dir, sizeof(new_dir), &nwritten,
                                                         err, sizeof(err));
        } else {
            rc = savehub_install_converted_slot_locked(ana->donor_idx, files_dir, ana,
                                                       sub_title[0] ? sub_title : NULL,
                                                       custom_dir[0] ? custom_dir : NULL,
                                                       new_dir, sizeof(new_dir), &nwritten,
                                                       err, sizeof(err));
        }
        if (rc < 0) {
            free(ana);
            char err_e[512], json[640];
            json_escape(err, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"Conversion install failed: %s\"}", err_e);
            http_json(sock, json);
            return 1;
        }

        size_t jcap = 8192;
        char *json = malloc(jcap);
        if (!json) { free(ana); http_json(sock, "{\"ok\":true}"); return 1; }
        char nd_e[256], tid_e[64], sn_e[768];
        json_escape(new_dir, nd_e, sizeof(nd_e));
        json_escape(tid, tid_e, sizeof(tid_e));
        json_escape(snap_id, sn_e, sizeof(sn_e));
        int pos = snprintf(json, jcap,
                           "{\"ok\":true,\"mode\":\"%s\",\"new_dir\":\"%s\",\"snapshot_id\":\"%s\","
                           "\"title_id\":\"%s\",\"files_written\":%d,",
                           overwrite_donor == 1 ? "overwrite" : "new_slot",
                           nd_e, sn_e, tid_e, nwritten);
        append_analysis_fields(json, jcap, &pos, ana, 0);
        snprintf(json + pos, jcap - (size_t)pos, "}");
        free(ana);
        http_json(sock, json);
        free(json);
        return 1;
    }

    return 0;
}

/* ── Route Dispatcher ─────────────────────────────────────────────── */
int pc_catalog_handle(int sock, const char *method, const char *url,
                      const char *req, int req_len) {
    /* GET /api/pc_catalog?q=...&page=1&source=sgp|sgw|both */
    if (strcmp(method, "GET") == 0 && strncmp(url, "/api/pc_catalog", 15) == 0) {
        char q[256] = {0}, page_s[16] = "1", src_s[16] = "both";
        query_param(url, "q", q, sizeof(q));
        query_param(url, "page", page_s, sizeof(page_s));
        query_param(url, "source", src_s, sizeof(src_s));
        int page = atoi(page_s);
        if (page < 1) page = 1;

        pc_post_t *posts = calloc(PC_MAX_POSTS, sizeof(pc_post_t));
        if (!posts) {
            http_json(sock, "{\"error\":\"Out of memory\"}");
            return 1;
        }
        int post_count = 0, total = 0, total_pages = 0;
        char last_err[256] = {0};
        fetch_pc_catalog_posts(q, page, src_s, posts, PC_MAX_POSTS,
                               &post_count, &total, &total_pages, last_err, sizeof(last_err));

        if (post_count == 0 && last_err[0]) {
            char err_e[512], json[640];
            json_escape(last_err, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"PC catalog fetch failed: %s\"}", err_e);
            free(posts);
            http_json(sock, json);
            return 1;
        }

        size_t jcap = 256 * 1024;
        char *json = malloc(jcap);
        if (!json) {
            free(posts);
            http_json(sock, "{\"error\":\"Out of memory\"}");
            return 1;
        }
        int pos = snprintf(json, jcap,
                           "{\"ok\":true,\"page\":%d,\"total\":%d,\"total_pages\":%d,\"entries\":[",
                           page, total, total_pages);
        for (int i = 0; i < post_count; i++) {
            if (pos + 4096 >= (int)jcap) break;
            pc_post_t *pt = &posts[i];
            char src_e[32], title_e[512], link_e[1024], sum_e[512];
            json_escape(pt->source, src_e, sizeof(src_e));
            json_escape(pt->title, title_e, sizeof(title_e));
            json_escape(pt->link, link_e, sizeof(link_e));
            json_escape(pt->summary, sum_e, sizeof(sum_e));
            if (i > 0) json[pos++] = ',';
            pos += snprintf(json + pos, jcap - (size_t)pos,
                            "{\"id\":%d,\"source\":\"%s\",\"title\":\"%s\",\"link\":\"%s\","
                            "\"summary\":\"%s\",\"downloads\":[",
                            pt->id, src_e, title_e, link_e, sum_e);
            for (int d = 0; d < pt->dl_count; d++) {
                if (pos + 1500 >= (int)jcap) break;
                char u_e[1536], l_e[512];
                json_escape(pt->downloads[d].url, u_e, sizeof(u_e));
                json_escape(pt->downloads[d].label, l_e, sizeof(l_e));
                if (d > 0) json[pos++] = ',';
                pos += snprintf(json + pos, jcap - (size_t)pos,
                                "{\"url\":\"%s\",\"label\":\"%s\"}", u_e, l_e);
            }
            pos += snprintf(json + pos, jcap - (size_t)pos, "]}");
        }
        snprintf(json + pos, jcap - (size_t)pos, "]}");
        free(posts);
        http_json(sock, json);
        free(json);
        return 1;
    }

    /* GET /api/pc_resolve?url=... -> extract download archive links from a SaveGameWorld/Pro post */
    if (strcmp(method, "GET") == 0 && strncmp(url, "/api/pc_resolve", 15) == 0) {
        char page_url[1024] = {0};
        query_param(url, "url", page_url, sizeof(page_url));
        if (!is_allowed_resolve_url(page_url)) {
            http_json(sock, "{\"error\":\"Unsupported catalog post URL\"}");
            return 1;
        }
        savehub_http_resp_t resp;
        if (savehub_http_request("GET", page_url, NULL, NULL, 0, 2u * 1024u * 1024u, &resp) < 0 ||
            resp.status_code != 200 || !resp.body) {
            char err_e[512], json[640];
            json_escape(resp.error[0] ? resp.error : "HTTP error loading page", err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"%s\"}", err_e);
            savehub_http_free(&resp);
            http_json(sock, json);
            return 1;
        }
        pc_dl_item_t links[PC_MAX_VARIANTS];
        int nlinks = 0;
        extract_html_dl_links((const char *)resp.body, links, PC_MAX_VARIANTS, &nlinks);
        savehub_http_free(&resp);

        char json[16384];
        int pos = snprintf(json, sizeof(json), "{\"ok\":true,\"downloads\":[");
        for (int i = 0; i < nlinks; i++) {
            char u_e[1536], l_e[512];
            json_escape(links[i].url, u_e, sizeof(u_e));
            json_escape(links[i].label, l_e, sizeof(l_e));
            if (i > 0) json[pos++] = ',';
            pos += snprintf(json + pos, sizeof(json) - (size_t)pos,
                            "{\"url\":\"%s\",\"label\":\"%s\"}", u_e, l_e);
        }
        snprintf(json + pos, sizeof(json) - (size_t)pos, "]}");
        http_json(sock, json);
        return 1;
    }

    /* POST /api/pc_download -> download & unpack PC save archive directly onto PS5 SSD */
    if (strcmp(method, "POST") == 0 && strncmp(url, "/api/pc_download", 16) == 0 &&
        (url[16] == 0 || url[16] == '?')) {
        char *body = NULL;
        size_t blen = 0;
        if (read_http_body(sock, req, req_len, &body, &blen, 64 * 1024) < 0) {
            http_json(sock, "{\"error\":\"Invalid request body\"}");
            return 1;
        }
        pc_dl_req_t *dreq = calloc(1, sizeof(*dreq));
        if (!dreq) {
            free(body);
            http_json(sock, "{\"error\":\"Out of memory\"}");
            return 1;
        }
        jstr(body, "url", dreq->dl_url, sizeof(dreq->dl_url));
        jstr(body, "title", dreq->title, sizeof(dreq->title));
        jstr(body, "variant", dreq->variant, sizeof(dreq->variant));
        jstr(body, "source", dreq->source, sizeof(dreq->source));
        free(body);

        if (strncmp(dreq->dl_url, "http://", 7) != 0 && strncmp(dreq->dl_url, "https://", 8) != 0) {
            free(dreq);
            http_json(sock, "{\"error\":\"URL must start with http:// or https://\"}");
            return 1;
        }
        if (!dreq->title[0]) snprintf(dreq->title, sizeof(dreq->title), "PC Save Download");

        char async_s[16] = {0};
        query_param(url, "async", async_s, sizeof(async_s));
        if (strcmp(async_s, "1") == 0) {
            pthread_mutex_lock(&g_pc_dl_mtx);
            if (g_pc_dl_job.running) {
                pthread_mutex_unlock(&g_pc_dl_mtx);
                free(dreq);
                http_json(sock, "{\"error\":\"A PC save download is already in progress\"}");
                return 1;
            }
            free(g_pc_dl_job.result_json);
            memset(&g_pc_dl_job, 0, sizeof(g_pc_dl_job));
            g_pc_dl_job.running = 1;
            g_pc_dl_job.started_ts = time(NULL);
            snprintf(g_pc_dl_job.title, sizeof(g_pc_dl_job.title), "%s", dreq->title);
            snprintf(g_pc_dl_job.phase, sizeof(g_pc_dl_job.phase), "Starting...");
            g_pc_dl_job.total = -1;

            char title_copy[256];
            snprintf(title_copy, sizeof(title_copy), "%s", dreq->title);

            pthread_t tid;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);
            int prc = pthread_create(&tid, &attr, pc_download_thread, dreq);
            pthread_attr_destroy(&attr);
            if (prc != 0) {
                g_pc_dl_job.running = 0;
                pthread_mutex_unlock(&g_pc_dl_mtx);
                free(dreq);
                http_json(sock, "{\"error\":\"Failed starting download thread\"}");
                return 1;
            }
            pthread_detach(tid);
            pthread_mutex_unlock(&g_pc_dl_mtx);

            char t_e[512], jresp[640];
            json_escape(title_copy, t_e, sizeof(t_e));
            snprintf(jresp, sizeof(jresp), "{\"ok\":true,\"started\":true,\"title\":\"%s\"}", t_e);
            http_json(sock, jresp);
            return 1;
        }

        char *mjson = NULL;
        char err[512] = {0};
        int r = pc_download_execute(dreq, NULL, &mjson, NULL, 0, err, sizeof(err));
        free(dreq);
        if (r < 0 || !mjson) {
            free(mjson);
            char err_e[768], json[896];
            json_escape(err[0] ? err : "Download failed", err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"%s\"}", err_e);
            http_json(sock, json);
            return 1;
        }
        http_json(sock, mjson);
        free(mjson);
        return 1;
    }

    /* GET /api/pc_download_status -> live progress for active/last async PC download */
    if (strcmp(method, "GET") == 0 && strncmp(url, "/api/pc_download_status", 23) == 0) {
        int clear = (strstr(url, "clear=1") != NULL);
        pthread_mutex_lock(&g_pc_dl_mtx);
        int running = g_pc_dl_job.running;
        int done = g_pc_dl_job.done;
        size_t bytes = g_pc_dl_job.bytes;
        int64_t total = g_pc_dl_job.total;
        long elapsed = g_pc_dl_job.started_ts > 0
            ? (long)((running ? time(NULL) : g_pc_dl_job.finished_ts) - g_pc_dl_job.started_ts)
            : 0;
        if (elapsed < 0) elapsed = 0;

        char t_e[512], ph_e[256], err_e[768];
        json_escape(g_pc_dl_job.title, t_e, sizeof(t_e));
        json_escape(g_pc_dl_job.phase, ph_e, sizeof(ph_e));
        json_escape(g_pc_dl_job.error, err_e, sizeof(err_e));
        const char *res_json = g_pc_dl_job.result_json ? g_pc_dl_job.result_json : "null";
        size_t cap = strlen(res_json) + 2048;
        char *out = malloc(cap);
        if (out) {
            snprintf(out, cap,
                     "{\"ok\":true,\"running\":%s,\"done\":%s,\"title\":\"%s\","
                     "\"phase\":\"%s\",\"bytes\":%zu,\"total\":%lld,\"elapsed_sec\":%ld,"
                     "\"error\":\"%s\",\"result\":%s}",
                     running ? "true" : "false", done ? "true" : "false",
                     t_e, ph_e, bytes, (long long)total, elapsed, err_e, res_json);
        }
        if (clear && !running) {
            free(g_pc_dl_job.result_json);
            memset(&g_pc_dl_job, 0, sizeof(g_pc_dl_job));
        }
        pthread_mutex_unlock(&g_pc_dl_mtx);

        if (!out) {
            http_json(sock, "{\"error\":\"Out of memory\"}");
            return 1;
        }
        http_json(sock, out);
        free(out);
        return 1;
    }

    /* GET /api/pc_downloads -> list all downloaded & unpacked PC saves on PS5 SSD */
    if (strcmp(method, "GET") == 0 && strcmp(url, "/api/pc_downloads") == 0) {
        DIR *d = opendir(g_pc_root);
        if (!d) {
            http_json(sock, "{\"ok\":true,\"downloads\":[]}");
            return 1;
        }
        size_t jcap = 256 * 1024;
        char *json = malloc(jcap);
        if (!json) { closedir(d); http_json(sock, "{\"error\":\"Out of memory\"}"); return 1; }
        int pos = snprintf(json, jcap, "{\"ok\":true,\"downloads\":[");
        int first = 1;
        struct dirent *ent;
        char *meta_buf = malloc(64 * 1024);
        while (meta_buf && (ent = readdir(d))) {
            if (ent->d_name[0] == '.') continue;
            char meta_path[PC_MAX_PATH];
            snprintf(meta_path, sizeof(meta_path), "%s/%s/meta.json", g_pc_root, ent->d_name);
            if (read_text_file(meta_path, meta_buf, 64 * 1024) == 0 && meta_buf[0] == '{') {
                size_t mlen = strlen(meta_buf);
                if (pos + (int)mlen + 16 >= (int)jcap) break;
                if (!first) json[pos++] = ',';
                memcpy(json + pos, meta_buf, mlen);
                pos += (int)mlen;
                first = 0;
            }
        }
        free(meta_buf);
        closedir(d);
        snprintf(json + pos, jcap - (size_t)pos, "]}");
        http_json(sock, json);
        free(json);
        return 1;
    }

    /* POST /api/pc_download_delete?id=<id> */
    if (strcmp(method, "POST") == 0 && strncmp(url, "/api/pc_download_delete", 23) == 0) {
        char id[128] = {0};
        if (query_param(url, "id", id, sizeof(id)) < 0 || !is_safe_single_id(id)) {
            http_json(sock, "{\"error\":\"Invalid download ID\"}");
            return 1;
        }
        char target[PC_MAX_PATH];
        snprintf(target, sizeof(target), "%s/%s", g_pc_root, id);
        remove_recursive(target);
        http_json(sock, "{\"ok\":true}");
        return 1;
    }

    /* POST /api/pc_autotest_game -> {title_id, title_name, max_candidates} */
    if (strcmp(method, "POST") == 0 && strcmp(url, "/api/pc_autotest_game") == 0) {
        char *body = NULL;
        size_t blen = 0;
        if (read_http_body(sock, req, req_len, &body, &blen, 16 * 1024) < 0) {
            http_json(sock, "{\"error\":\"Invalid request body\"}");
            return 1;
        }
        pc_autotest_args_t *args = calloc(1, sizeof(*args));
        if (!args) { free(body); http_json(sock, "{\"error\":\"Out of memory\"}"); return 1; }
        jstr(body, "title_id", args->title_id, sizeof(args->title_id));
        jstr(body, "title_name", args->title_name, sizeof(args->title_name));
        args->max_candidates = jint_pc(body, "max_candidates", 6);
        free(body);

        if (!args->title_id[0] || !args->title_name[0]) {
            free(args);
            http_json(sock, "{\"error\":\"title_id and title_name are required\"}");
            return 1;
        }

        pthread_mutex_lock(&g_at_mtx);
        if (g_at_job && g_at_job->running) {
            pthread_mutex_unlock(&g_at_mtx);
            free(args);
            http_json(sock, "{\"error\":\"An Auto-Test run is already active\"}");
            return 1;
        }
        if (!g_at_job) g_at_job = calloc(1, sizeof(*g_at_job));
        else memset(g_at_job, 0, sizeof(*g_at_job));
        if (!g_at_job) {
            pthread_mutex_unlock(&g_at_mtx);
            free(args);
            http_json(sock, "{\"error\":\"Out of memory\"}");
            return 1;
        }
        g_at_job->running = 1;
        g_at_job->started_ts = time(NULL);
        g_at_job->total = -1;
        snprintf(g_at_job->title_id, sizeof(g_at_job->title_id), "%s", args->title_id);
        snprintf(g_at_job->title_name, sizeof(g_at_job->title_name), "%s", args->title_name);
        snprintf(g_at_job->phase, sizeof(g_at_job->phase), "Starting Auto-Test...");

        pthread_t tid;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);
        int prc = pthread_create(&tid, &attr, pc_autotest_thread, args);
        pthread_attr_destroy(&attr);
        if (prc != 0) {
            g_at_job->running = 0;
            pthread_mutex_unlock(&g_at_mtx);
            free(args);
            http_json(sock, "{\"error\":\"Failed starting Auto-Test thread\"}");
            return 1;
        }
        pthread_detach(tid);
        pthread_mutex_unlock(&g_at_mtx);

        http_json(sock, "{\"ok\":true,\"started\":true}");
        return 1;
    }

    /* GET /api/pc_autotest_status */
    if (strcmp(method, "GET") == 0 && strcmp(url, "/api/pc_autotest_status") == 0) {
        pthread_mutex_lock(&g_at_mtx);
        if (!g_at_job) {
            pthread_mutex_unlock(&g_at_mtx);
            http_json(sock, "{\"ok\":true,\"running\":false,\"done\":false,\"results\":[]}");
            return 1;
        }
        size_t jcap = 128 * 1024;
        char *json = malloc(jcap);
        if (!json) {
            pthread_mutex_unlock(&g_at_mtx);
            http_json(sock, "{\"error\":\"Out of memory\"}");
            return 1;
        }
        pc_autotest_job_t *j = g_at_job;
        long elapsed = j->started_ts > 0
            ? (long)((j->running ? time(NULL) : j->finished_ts) - j->started_ts) : 0;
        if (elapsed < 0) elapsed = 0;
        char tid_e[64], tn_e[512], ph_e[256], cl_e[512], sum_e[1024], err_e[1024];
        json_escape(j->title_id, tid_e, sizeof(tid_e));
        json_escape(j->title_name, tn_e, sizeof(tn_e));
        json_escape(j->phase, ph_e, sizeof(ph_e));
        json_escape(j->current_label, cl_e, sizeof(cl_e));
        json_escape(j->summary, sum_e, sizeof(sum_e));
        json_escape(j->error, err_e, sizeof(err_e));

        int pos = snprintf(json, jcap,
                           "{\"ok\":true,\"running\":%s,\"done\":%s,\"cancelled\":%s,"
                           "\"title_id\":\"%s\",\"title_name\":\"%s\",\"phase\":\"%s\","
                           "\"current_index\":%d,\"total_candidates\":%d,\"current_label\":\"%s\","
                           "\"bytes\":%zu,\"total\":%lld,\"elapsed_sec\":%ld,"
                           "\"summary\":\"%s\",\"error\":\"%s\",\"donors\":[",
                           j->running ? "true" : "false", j->done ? "true" : "false",
                           j->cancel_requested ? "true" : "false",
                           tid_e, tn_e, ph_e, j->current_index, j->total_candidates, cl_e,
                           j->bytes, (long long)j->total, elapsed, sum_e, err_e);
        for (int i = 0; i < j->donor_count; i++) {
            char dd_e[256], mf_e[128];
            json_escape(j->donors_summary[i].dir_name, dd_e, sizeof(dd_e));
            json_escape(j->donors_summary[i].main_format, mf_e, sizeof(mf_e));
            if (i > 0) json[pos++] = ',';
            pos += snprintf(json + pos, jcap - (size_t)pos,
                            "{\"idx\":%d,\"dir_name\":\"%s\",\"is_ps4\":%s,"
                            "\"usable_bytes\":%llu,\"file_count\":%d,\"main_format\":\"%s\"}",
                            j->donors_summary[i].slot_idx, dd_e,
                            j->donors_summary[i].is_ps4 ? "true" : "false",
                            (unsigned long long)j->donors_summary[i].usable_bytes,
                            j->donors_summary[i].file_count, mf_e);
        }
        pos += snprintf(json + pos, jcap - (size_t)pos, "],\"results\":[");
        for (int i = 0; i < j->result_count; i++) {
            if (pos + 4096 >= (int)jcap) break;
            const pc_autotest_result_t *r = &j->results[i];
            char pk_e[256], src_e[128], var_e[512], url_e[2048], rerr_e[512];
            json_escape(r->pack_id, pk_e, sizeof(pk_e));
            json_escape(r->source, src_e, sizeof(src_e));
            json_escape(r->variant, var_e, sizeof(var_e));
            json_escape(r->dl_url, url_e, sizeof(url_e));
            json_escape(r->error, rerr_e, sizeof(rerr_e));
            if (i > 0) json[pos++] = ',';
            pos += snprintf(json + pos, jcap - (size_t)pos,
                            "{\"pack_id\":\"%s\",\"source\":\"%s\",\"variant\":\"%s\","
                            "\"url\":\"%s\",\"download_ok\":%s,\"cached\":%s,\"error\":\"%s\",",
                            pk_e, src_e, var_e, url_e,
                            r->download_ok ? "true" : "false",
                            r->cached ? "true" : "false", rerr_e);
            append_analysis_fields(json, jcap, &pos, &r->analysis, 0);
            pos += snprintf(json + pos, jcap - (size_t)pos, "}");
        }
        snprintf(json + pos, jcap - (size_t)pos, "]}");
        pthread_mutex_unlock(&g_at_mtx);
        http_json(sock, json);
        free(json);
        return 1;
    }

    /* POST /api/pc_autotest_cancel */
    if (strcmp(method, "POST") == 0 && strcmp(url, "/api/pc_autotest_cancel") == 0) {
        pthread_mutex_lock(&g_at_mtx);
        if (g_at_job && g_at_job->running) {
            g_at_job->cancel_requested = 1;
            snprintf(g_at_job->phase, sizeof(g_at_job->phase), "Cancelling...");
        }
        pthread_mutex_unlock(&g_at_mtx);
        http_json(sock, "{\"ok\":true}");
        return 1;
    }

    return 0;
}
