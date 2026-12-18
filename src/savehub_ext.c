#include "savehub_ext.h"
#include "http_fetch.h"
#include "pc_catalog.h"
#include "pc_convert.h"
#include "json_escape.h"
#include "icon0.h"
#include "sqlite3.h"
#include "miniz_tinfl.h"
#include "CMP/accounts.h"
#include "CMP/ps5param.h"
#include "CMP/chives.h"

#include <ps5/kernel.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <ps5/klog.h>

#define MAX_PATH_LEN 1024
#define BUF_SIZE (512 * 1024)
#define BACKUP_ROOT "/data/savehub/backups"
#define GH_RELEASES_LATEST "https://github.com/chewlord76/garlic-savehub/releases/latest"
#define GH_RELEASE_TAG_MARKER "/chewlord76/garlic-savehub/releases/tag/"
#ifndef GARLIC_VERSION
#define GARLIC_VERSION "2.0.0"
#endif

/* Symbols shared with main.c */
typedef struct {
    char path[MAX_PATH_LEN];
    char title_id[32];
    char save_name[256];
    char dir_name[256];
    char user_id[16];
    int is_ps4;
    int is_backup;
    int is_usb;
} save_entry_t;

typedef struct sfo_info {
    char title_id[16];
    char dir_name[64];
    char main_title[128];
    char sub_title[128];
    char detail[256];
    char game_title_id[16];
    uint32_t user_param;
    uint32_t list_param;
    int has_list_param;
    uint64_t blocks, system_blocks;
    uint64_t account_id;
    uint32_t user_id;
    uint32_t aid_offset;
    uint32_t uid_offset;
    char format[4];
} sfo_info_t;

extern save_entry_t *g_saves;
extern int g_save_count;
extern int g_mounted;
extern int g_mounted_idx;
extern char g_mounted_path[MAX_PATH_LEN];
extern char g_mount_point[MAX_PATH_LEN];
extern char g_local_copy[MAX_PATH_LEN];
extern void *g_pprCreate;
extern int g_port;

void http_send(int sock, const char *status_line, const char *content_type,
               const char *body, int body_len);
void http_json(int sock, const char *json);
void logprintf(const char *fmt, ...);
void notify(const char *fmt, ...);
void scan_saves(void);
const char *lookup_title(const char *title_id);
int mount_save(int idx);
int unmount_save(void);
int copy_file(const char *src, const char *dst);
void recursive_mkdir(const char *path);
int parse_sfo_mem(const uint8_t *buf, size_t size, sfo_info_t *info);
int read_sfo_file(const char *path, uint8_t *buf, uint32_t cap);
ssize_t recv_all(int sock, void *buf, size_t len);
void url_param_decode(const char *src, char *dst, size_t dst_sz);

int sceSystemServiceLaunchWebBrowser(const char *uri, void *opt);

int savehub_launch_browser(int port) {
    char uri[128];
    snprintf(uri, sizeof(uri), "http://127.0.0.1:%d/", port);
    return sceSystemServiceLaunchWebBrowser(uri, NULL);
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

static int read_full_http_body(int sock, const char *req, int req_len,
                               char **out_buf, size_t *out_len, size_t max_bytes) {
    *out_buf = NULL;
    *out_len = 0;
    char *cl = strcasestr(req, "Content-Length:");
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
        if (want > BUF_SIZE) want = BUF_SIZE;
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
    while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    if (*p != ':') return -1;
    p++;
    while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    if (*p != '"') return -1;
    p++;
    size_t n = 0;
    while (*p && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\' && *p) {
            char esc = *p++;
            if (esc == 'n') c = '\n';
            else if (esc == 'r') c = '\r';
            else if (esc == 't') c = '\t';
            else c = (unsigned char)esc;
        }
        if (n + 1 < cap) out[n++] = (char)c;
    }
    out[n] = 0;
    return *p == '"' ? 0 : -1;
}

static int jint(const char *json, const char *key, int def_val) {
    if (!json || !key) return def_val;
    char pat[96];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return def_val;
    p += strlen(pat);
    while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    if (*p != ':') return def_val;
    p++;
    while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    if (!isdigit((unsigned char)*p) && *p != '-') return def_val;
    return (int)strtol(p, NULL, 10);
}

static void url_encode_form(const char *src, char *dst, size_t cap) {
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

static int is_safe_relpath(const char *rel) {
    if (!rel || !rel[0] || rel[0] == '/' || rel[0] == '\\') return 0;
    if (strstr(rel, "..") != NULL) return 0;
    for (const char *p = rel; *p; p++) {
        if ((unsigned char)*p < 0x20) return 0;
    }
    return 1;
}

static int is_safe_browse_path(const char *path) {
    if (!path || strstr(path, "..") != NULL) return 0;
    return (strncmp(path, "/mnt/usb", 8) == 0 || strncmp(path, "/data", 5) == 0);
}

static int read_entire_file(const char *path, size_t max_bytes, uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    struct stat st;
    if (stat(path, &st) < 0 || !S_ISREG(st.st_mode)) return -1;
    if ((size_t)st.st_size > max_bytes) return -1;
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = malloc(sz ? sz : 1);
    if (!buf) return -1;
    int fd = open(path, O_RDONLY);
    if (fd < 0) { free(buf); return -1; }
    size_t got = 0;
    while (got < sz) {
        ssize_t r = read(fd, buf + got, sz - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (got != sz) { free(buf); return -1; }
    *out_buf = buf;
    *out_len = sz;
    return 0;
}

static int count_snapshots_in(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d))) {
        if (ent->d_name[0] == '.') continue;
        char sub[MAX_PATH_LEN];
        snprintf(sub, sizeof(sub), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(sub, &st) == 0 && S_ISDIR(st.st_mode)) {
            char meta[MAX_PATH_LEN];
            snprintf(meta, sizeof(meta), "%s/meta.json", sub);
            if (access(meta, F_OK) == 0) count++;
            else count += count_snapshots_in(sub);
        }
    }
    closedir(d);
    return count;
}

/* Discard a mounted session WITHOUT copying g_local_copy back over the live save */
void savehub_abort_mount_discard(void) {
    g_mounted_path[0] = 0;
    if (g_mounted) unmount_save();
    if (g_local_copy[0]) {
        unlink(g_local_copy);
        g_local_copy[0] = 0;
    }
}
static void abort_mount_discard(void) { savehub_abort_mount_discard(); }

static pthread_mutex_t g_trace_mtx = PTHREAD_MUTEX_INITIALIZER;

void savehub_trace(int delay_ms, const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    pthread_mutex_lock(&g_trace_mtx);
    klog_printf("[SaveHubTrace] %s\n", msg);

    mkdir("/data/savehub", 0777);
    int fd = open("/data/savehub/trace.log", O_WRONLY | O_CREAT | O_APPEND | O_SYNC, 0666);
    if (fd >= 0) {
        char line[576];
        struct timespec ts;
        memset(&ts, 0, sizeof(ts));
        clock_gettime(CLOCK_REALTIME, &ts);
        int n = snprintf(line, sizeof(line), "[%ld.%03ld] %s\n",
                         (long)ts.tv_sec, ts.tv_nsec / 1000000L, msg);
        if (n > 0) {
            ssize_t wr = write(fd, line, (size_t)n);
            (void)wr;
        }
        fsync(fd);
        close(fd);
    }
    int dfd = open("/data/savehub", O_RDONLY);
    if (dfd >= 0) {
        fsync(dfd);
        close(dfd);
    }
    pthread_mutex_unlock(&g_trace_mtx);
    if (delay_ms > 0) usleep((useconds_t)delay_ms * 1000u);
}

static int atomic_copy_verified(const char *src, const char *dst, int64_t expected_sz, mode_t mode) {
    struct stat sst;
    if (stat(src, &sst) < 0 || !S_ISREG(sst.st_mode)) return -1;
    if (expected_sz > 0 && (int64_t)sst.st_size != expected_sz) return -1;

    char tmp[MAX_PATH_LEN];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", dst) >= (int)sizeof(tmp)) return -1;
    unlink(tmp);
    if (copy_file(src, tmp) < 0) {
        unlink(tmp);
        return -1;
    }
    struct stat tst;
    if (stat(tmp, &tst) < 0 || tst.st_size != sst.st_size) {
        unlink(tmp);
        return -1;
    }
    chmod(tmp, mode);
    if (rename(tmp, dst) < 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* ── Snapshot / Rollback ──────────────────────────────────────────── */
static int create_snapshot_for_idx(int idx, char *snap_id_out, size_t snap_id_sz,
                                   char *err, size_t err_sz) {
    if (idx < 0 || idx >= g_save_count) {
        snprintf(err, err_sz, "Invalid save index");
        return -1;
    }
    save_entry_t *s = &g_saves[idx];
    struct stat st;
    if (stat(s->path, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        snprintf(err, err_sz, "Save image is missing or empty");
        return -1;
    }

    time_t now = time(NULL);
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    localtime_r(&now, &tmv);
    char stamp[32];
    snprintf(stamp, sizeof(stamp), "%04d%02d%02d-%02d%02d%02d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec);

    const char *uid = s->user_id[0] ? s->user_id : "usb";
    char snap_id[384];
    snprintf(snap_id, sizeof(snap_id), "%s/%s_%s_%s", s->title_id, stamp, uid, s->save_name);

    char snap_dir[MAX_PATH_LEN];
    snprintf(snap_dir, sizeof(snap_dir), "%s/%s", BACKUP_ROOT, snap_id);
    recursive_mkdir(snap_dir);

    char img_dst[MAX_PATH_LEN];
    snprintf(img_dst, sizeof(img_dst), "%s/%s", snap_dir, s->save_name);
    if (atomic_copy_verified(s->path, img_dst, (int64_t)st.st_size, 0644) < 0) {
        snprintf(err, err_sz, "Failed to verify snapshot copy of save image");
        return -1;
    }

    if (s->is_ps4 && strncmp(s->save_name, "sdimg_", 6) == 0) {
        const char *sname = s->save_name + 6;
        char dir[MAX_PATH_LEN];
        snprintf(dir, sizeof(dir), "%s", s->path);
        char *sl = strrchr(dir, '/');
        if (sl) *(sl + 1) = 0;
        char src_bin[MAX_PATH_LEN], dst_bin[MAX_PATH_LEN];
        snprintf(src_bin, sizeof(src_bin), "%s%s.bin", dir, sname);
        snprintf(dst_bin, sizeof(dst_bin), "%s/%s.bin", snap_dir, sname);
        if (access(src_bin, F_OK) == 0) {
            if (atomic_copy_verified(src_bin, dst_bin, -1, 0644) < 0) {
                unlink(img_dst);
                snprintf(err, err_sz, "Failed to verify snapshot copy of PS4 .bin key");
                return -1;
            }
        }
    }

    char meta_path[MAX_PATH_LEN];
    snprintf(meta_path, sizeof(meta_path), "%s/meta.json", snap_dir);
    FILE *mf = fopen(meta_path, "w");
    if (mf) {
        char tid_e[64], sname_e[512], path_e[2048], uid_e[32], id_e[768], tname_e[512];
        const char *tname = lookup_title(s->title_id);
        json_escape(s->title_id, tid_e, sizeof(tid_e));
        json_escape(s->save_name, sname_e, sizeof(sname_e));
        json_escape(s->path, path_e, sizeof(path_e));
        json_escape(uid, uid_e, sizeof(uid_e));
        json_escape(snap_id, id_e, sizeof(id_e));
        json_escape(tname ? tname : "", tname_e, sizeof(tname_e));
        fprintf(mf,
                "{\"id\":\"%s\",\"title_id\":\"%s\",\"title_name\":\"%s\","
                "\"save_name\":\"%s\",\"user_id\":\"%s\",\"original_path\":\"%s\","
                "\"timestamp\":\"%s\",\"is_ps4\":%s,\"size\":%lld}\n",
                id_e, tid_e, tname_e, sname_e, uid_e, path_e, stamp,
                s->is_ps4 ? "true" : "false", (long long)st.st_size);
        fclose(mf);
    }

    if (snap_id_out && snap_id_sz)
        snprintf(snap_id_out, snap_id_sz, "%s", snap_id);
    sync();
    logprintf("[SaveHub] Snapshot created: %s\n", snap_id);
    return 0;
}

int savehub_snapshot_slot_by_idx(int idx, char *snap_id_out, size_t snap_id_sz,
                                 char *err, size_t err_sz) {
    return create_snapshot_for_idx(idx, snap_id_out, snap_id_sz, err, err_sz);
}

static void collect_snapshot_json(const char *dir, char *out, size_t cap, int *pos, int *first) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d))) {
        if (ent->d_name[0] == '.') continue;
        char sub[MAX_PATH_LEN];
        snprintf(sub, sizeof(sub), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(sub, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        char meta[MAX_PATH_LEN];
        snprintf(meta, sizeof(meta), "%s/meta.json", sub);
        FILE *f = fopen(meta, "r");
        if (f) {
            char buf[4096];
            size_t n = fread(buf, 1, sizeof(buf) - 1, f);
            fclose(f);
            while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) n--;
            buf[n] = 0;
            if (n > 2 && *pos + (int)n + 4 < (int)cap) {
                if (!*first) out[(*pos)++] = ',';
                *pos += snprintf(out + *pos, cap - (size_t)*pos, "%s", buf);
                *first = 0;
            }
        } else {
            collect_snapshot_json(sub, out, cap, pos, first);
        }
    }
    closedir(d);
}

/* ── Slot File Inspector (Magic Bytes + Sizes + SFO) ──────────────── */
static void collect_inspect_files(const char *base, const char *rel,
                                  char *out, size_t cap, int *pos, int *first, int depth) {
    if (depth > 8) return;
    char dirpath[MAX_PATH_LEN];
    if (rel[0]) snprintf(dirpath, sizeof(dirpath), "%s/%s", base, rel);
    else snprintf(dirpath, sizeof(dirpath), "%s", base);

    DIR *d = opendir(dirpath);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d))) {
        if (ent->d_name[0] == '.') continue;
        char child_rel[MAX_PATH_LEN], full[MAX_PATH_LEN];
        if (rel[0]) snprintf(child_rel, sizeof(child_rel), "%s/%s", rel, ent->d_name);
        else snprintf(child_rel, sizeof(child_rel), "%s", ent->d_name);
        snprintf(full, sizeof(full), "%s/%s", base, child_rel);

        struct stat st;
        if (stat(full, &st) < 0) continue;
        if (S_ISDIR(st.st_mode)) {
            collect_inspect_files(base, child_rel, out, cap, pos, first, depth + 1);
        } else if (S_ISREG(st.st_mode)) {
            uint8_t magic[16] = {0};
            ssize_t mn = 0;
            uint32_t effective_size = (uint32_t)st.st_size;
            if (ps5param_cached_for_mount(base) && ps5param_is_sfo_name(child_rel)) {
                effective_size = ps5param_cache_size();
                mn = effective_size < 16 ? (ssize_t)effective_size : 16;
                memcpy(magic, ps5param_cache_data(), (size_t)mn);
            } else {
                int fd = open(full, O_RDONLY);
                if (fd >= 0) {
                    mn = read(fd, magic, 16);
                    if (mn < 0) mn = 0;
                    close(fd);
                }
            }
            char hex[33] = {0}, asc[17] = {0};
            for (ssize_t i = 0; i < mn; i++) {
                snprintf(hex + i * 2, 3, "%02X", magic[i]);
                asc[i] = (magic[i] >= 0x20 && magic[i] <= 0x7e && magic[i] != '"' && magic[i] != '\\')
                             ? (char)magic[i]
                             : '.';
            }
            char rel_esc[1024];
            json_escape(child_rel, rel_esc, sizeof(rel_esc));
            if (*pos + 1200 < (int)cap) {
                if (!*first) out[(*pos)++] = ',';
                *pos += snprintf(out + *pos, cap - (size_t)*pos,
                                 "{\"name\":\"%s\",\"size\":%u,\"magic_hex\":\"%s\",\"magic_ascii\":\"%s\"}",
                                 rel_esc, effective_size, hex, asc);
                *first = 0;
            }
        }
    }
    closedir(d);
}

/* ── Write raw buffer with 0777 perms into mounted PFS ──────────────── */
static int write_mounted_file(const char *mount_root, const char *relpath,
                              const uint8_t *data, size_t len, char *err, size_t err_sz) {
    if (!is_safe_relpath(relpath)) {
        snprintf(err, err_sz, "Unsafe relative file path: %.128s", relpath);
        return -1;
    }
    char full[MAX_PATH_LEN];
    if (snprintf(full, sizeof(full), "%s/%s", mount_root, relpath) >= (int)sizeof(full)) {
        snprintf(err, err_sz, "Path too long");
        return -1;
    }

    char dir[MAX_PATH_LEN];
    snprintf(dir, sizeof(dir), "%s", full);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = 0;
        for (char *p = dir + strlen(mount_root) + 1; *p; p++) {
            if (*p == '/') {
                *p = 0;
                mkdir(dir, 0777);
                *p = '/';
            }
        }
        mkdir(dir, 0777);
    }

    int fd = open(full, O_CREAT | O_WRONLY | O_TRUNC, 0777);
    if (fd < 0) {
        snprintf(err, err_sz, "Cannot open %s for writing (errno %d: %s)", relpath, errno, strerror(errno));
        return -1;
    }
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > 65536) chunk = 65536;
        ssize_t w = write(fd, data + off, chunk);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            snprintf(err, err_sz, "Write failed on %s (errno %d: %s)", relpath, errno, strerror(errno));
            close(fd);
            return -1;
        }
        off += (size_t)w;
    }
    fsync(fd);
    chmod(full, 0777);
    close(fd);
    return 0;
}

static int is_garlic_metadata_file(const char *rel) {
    if (!rel || !rel[0]) return 1;
    if (chives_is_sidecar(rel)) return 1;
    const char *base = strrchr(rel, '/');
    base = base ? base + 1 : rel;
    if (strcasecmp(base, "chives.json") == 0 || strcasecmp(base, "chives.dat") == 0) return 1;
    if (strcmp(base, "proof") == 0 || strcmp(base, "image") == 0) return 1;
    if (strcmp(base, "PS5IMAGE") == 0 || strcmp(base, "PS5KEY") == 0 || strcmp(base, "PS5PARAM_SIZE") == 0) return 1;
    return 0;
}

static int zip_decompress_entry(const uint8_t *zip_data, size_t zip_len,
                                uint16_t method, uint32_t comp_sz, uint32_t uncomp_sz,
                                uint32_t lh_off, uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    if (lh_off + 30 > zip_len) return -1;
    const uint8_t *lh = zip_data + lh_off;
    if (lh[0] != 0x50 || lh[1] != 0x4b || lh[2] != 0x03 || lh[3] != 0x04) return -1;
    uint16_t lh_nlen = (uint16_t)(lh[26] | (lh[27] << 8));
    uint16_t lh_elen = (uint16_t)(lh[28] | (lh[29] << 8));
    size_t data_off = (size_t)lh_off + 30 + lh_nlen + lh_elen;
    if (data_off + comp_sz > zip_len) return -1;

    const uint8_t *src = zip_data + data_off;
    if (method == 0) {
        uint8_t *b = malloc(comp_sz ? comp_sz : 1);
        if (!b) return -1;
        memcpy(b, src, comp_sz);
        *out_buf = b;
        *out_len = comp_sz;
        return 0;
    }
    if (method == 8) {
        uint8_t *b = malloc(uncomp_sz ? uncomp_sz : 1);
        if (!b) return -1;
        size_t out_n = tinfl_decompress_mem_to_mem(b, uncomp_sz, src, comp_sz, 0);
        if (out_n == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED || out_n != uncomp_sz) {
            free(b);
            return -1;
        }
        *out_buf = b;
        *out_len = out_n;
        return 0;
    }
    return -1;
}

/* Unwrap GarlicSaves/Slayer `SLAYER1` companion blob inside chives.dat when it
 * wraps a valid `ASAV` save (for consoles running ASAV instead of JSAV). */
static int extract_slayer1_asav(const uint8_t *chives_buf, size_t chives_len,
                                const uint8_t **asav_ptr, size_t *asav_len,
                                char *inner_name, size_t inner_name_cap) {
    if (!chives_buf || chives_len < 32) return -1;
    if (memcmp(chives_buf, "SLAYER1\0", 8) != 0) return -1;
    uint32_t cnt = (uint32_t)chives_buf[8] | ((uint32_t)chives_buf[9] << 8) |
                   ((uint32_t)chives_buf[10] << 16) | ((uint32_t)chives_buf[11] << 24);
    uint32_t nlen = (uint32_t)chives_buf[12] | ((uint32_t)chives_buf[13] << 8) |
                    ((uint32_t)chives_buf[14] << 16) | ((uint32_t)chives_buf[15] << 24);
    if (cnt < 1 || nlen == 0 || nlen >= inner_name_cap || (size_t)16 + nlen + 8 > chives_len) return -1;
    memcpy(inner_name, chives_buf + 16, nlen);
    inner_name[nlen] = 0;
    size_t sz_off = 16 + (size_t)nlen;
    uint64_t plen = 0;
    for (int b = 0; b < 8; b++) plen |= ((uint64_t)chives_buf[sz_off + b]) << (b * 8);
    size_t pay_off = sz_off + 8;
    if (plen < 32 || pay_off + plen > chives_len) return -1;
    if (memcmp(chives_buf + pay_off, "ASAV", 4) != 0) return -1;
    *asav_ptr = chives_buf + pay_off;
    *asav_len = (size_t)plen;
    return 0;
}

static int file_starts_with(const char *path, const char *magic4) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    uint8_t b[4] = {0};
    ssize_t n = read(fd, b, 4);
    close(fd);
    return n == 4 && memcmp(b, magic4, 4) == 0;
}

/* Scan ZIP central directory for EOCD + preferred prefix (.../<hash>/dec/ or
 * containing /sce_sys/). Returns 0 on success, -1 on invalid ZIP. */
static int zip_scan_prefix(const uint8_t *zip_data, size_t zip_len,
                           uint16_t *cd_entries_out, uint32_t *cd_off_out,
                           char *root_prefix, size_t root_cap, int *strict_out,
                           char *dir_hint, size_t dir_hint_cap) {
    if (!zip_data || zip_len < 22) return -1;
    const uint8_t *eocd = NULL;
    size_t min_off = zip_len > 65557 ? zip_len - 65557 : 0;
    for (size_t i = zip_len - 22;; i--) {
        if (zip_data[i] == 0x50 && zip_data[i + 1] == 0x4b &&
            zip_data[i + 2] == 0x05 && zip_data[i + 3] == 0x06) {
            eocd = zip_data + i;
            break;
        }
        if (i == min_off) break;
    }
    if (!eocd) return -1;
    uint16_t cd_entries = (uint16_t)(eocd[10] | (eocd[11] << 8));
    uint32_t cd_off = (uint32_t)(eocd[16] | (eocd[17] << 8) | (eocd[18] << 16) | (eocd[19] << 24));
    if (cd_off >= zip_len) return -1;
    *cd_entries_out = cd_entries;
    *cd_off_out = cd_off;
    root_prefix[0] = 0;
    *strict_out = 0;
    if (dir_hint && dir_hint_cap) dir_hint[0] = 0;

    struct { char pref[256]; uint64_t bytes; } dec_cands[16];
    int dec_cnt = 0;
    memset(dec_cands, 0, sizeof(dec_cands));

    size_t p = cd_off;
    for (uint16_t i = 0; i < cd_entries && p + 46 <= zip_len; i++) {
        if (zip_data[p] != 0x50 || zip_data[p + 1] != 0x4b ||
            zip_data[p + 2] != 0x01 || zip_data[p + 3] != 0x02) break;
        uint32_t usz = (uint32_t)(zip_data[p + 24] | (zip_data[p + 25] << 8) |
                                  (zip_data[p + 26] << 16) | (zip_data[p + 27] << 24));
        uint16_t nlen = (uint16_t)(zip_data[p + 28] | (zip_data[p + 29] << 8));
        uint16_t elen = (uint16_t)(zip_data[p + 30] | (zip_data[p + 31] << 8));
        uint16_t clen = (uint16_t)(zip_data[p + 32] | (zip_data[p + 33] << 8));
        if (p + 46 + nlen > zip_len) break;
        char name[512] = {0};
        size_t cp = nlen < sizeof(name) - 1 ? nlen : sizeof(name) - 1;
        memcpy(name, zip_data + p + 46, cp);
        name[cp] = 0;
        p += 46 + nlen + elen + clen;

        if (dir_hint && dir_hint_cap && !dir_hint[0]) {
            const char *sd = strstr(name, "sdimg_");
            if (sd) {
                sd += 6;
                const char *sl = strchr(sd, '/');
                size_t dn = sl ? (size_t)(sl - sd) : strlen(sd);
                if (dn > 0 && dn < dir_hint_cap) {
                    memcpy(dir_hint, sd, dn);
                    dir_hint[dn] = 0;
                }
            }
        }
        if (name[cp - 1] == '/') continue;
        const char *dc = strstr(name, "/dec/");
        if (!dc && strncmp(name, "dec/", 4) == 0) dc = name;
        if (dc) {
            size_t pref_len = (dc == name) ? 4 : (size_t)(dc - name) + 5;
            if (pref_len < root_cap) {
                char cand[256];
                memcpy(cand, name, pref_len);
                cand[pref_len] = 0;
                const char *rel = name + pref_len;
                int ci = -1;
                for (int k = 0; k < dec_cnt; k++) {
                    if (strcmp(dec_cands[k].pref, cand) == 0) { ci = k; break; }
                }
                if (ci < 0 && dec_cnt < 16) {
                    ci = dec_cnt++;
                    snprintf(dec_cands[ci].pref, sizeof(dec_cands[ci].pref), "%s", cand);
                }
                if (ci >= 0 && strncmp(rel, "sce_sys/", 8) != 0 && !is_garlic_metadata_file(rel)) {
                    dec_cands[ci].bytes += usz;
                }
            }
        }
        if (!root_prefix[0]) {
            const char *sc = strstr(name, "/sce_sys/");
            if (sc) {
                size_t pref_len = (size_t)(sc - name) + 1;
                if (pref_len < root_cap) {
                    memcpy(root_prefix, name, pref_len);
                    root_prefix[pref_len] = 0;
                    *strict_out = 1;
                }
            }
        }
    }
    if (dec_cnt > 0) {
        int best = 0;
        for (int k = 1; k < dec_cnt; k++) {
            if (dec_cands[k].bytes > dec_cands[best].bytes) best = k;
        }
        snprintf(root_prefix, root_cap, "%s", dec_cands[best].pref);
        *strict_out = 1;
        savehub_trace(0, "inject_zip: selected Garlic dec prefix '%s' (cands=%d, payload=%llu B)",
                      root_prefix, dec_cnt, (unsigned long long)dec_cands[best].bytes);
    }
    return 0;
}

int savehub_inspect_zip_metadata(const uint8_t *zip_data, size_t zip_len,
                                 char *dir_hint, size_t dir_hint_sz,
                                 char *payload_name, size_t payload_name_sz,
                                 uint8_t **out_sfo, size_t *out_sfo_len,
                                 uint8_t **out_icon, size_t *out_icon_len) {
    if (dir_hint && dir_hint_sz) dir_hint[0] = 0;
    if (payload_name && payload_name_sz) payload_name[0] = 0;
    if (out_sfo) *out_sfo = NULL;
    if (out_sfo_len) *out_sfo_len = 0;
    if (out_icon) *out_icon = NULL;
    if (out_icon_len) *out_icon_len = 0;

    uint16_t cd_entries = 0;
    uint32_t cd_off = 0;
    char root_prefix[256] = {0};
    int strict_prefix = 0;
    if (zip_scan_prefix(zip_data, zip_len, &cd_entries, &cd_off,
                        root_prefix, sizeof(root_prefix), &strict_prefix,
                        dir_hint, dir_hint_sz) < 0) return -1;

    size_t rp_len = strlen(root_prefix);
    size_t p = cd_off;
    int single_count = 0;
    for (uint16_t i = 0; i < cd_entries && p + 46 <= zip_len; i++) {
        if (zip_data[p] != 0x50 || zip_data[p + 1] != 0x4b ||
            zip_data[p + 2] != 0x01 || zip_data[p + 3] != 0x02) break;
        uint16_t meth = (uint16_t)(zip_data[p + 10] | (zip_data[p + 11] << 8));
        uint32_t csz = (uint32_t)(zip_data[p + 20] | (zip_data[p + 21] << 8) |
                                  (zip_data[p + 22] << 16) | (zip_data[p + 23] << 24));
        uint32_t usz = (uint32_t)(zip_data[p + 24] | (zip_data[p + 25] << 8) |
                                  (zip_data[p + 26] << 16) | (zip_data[p + 27] << 24));
        uint16_t nlen = (uint16_t)(zip_data[p + 28] | (zip_data[p + 29] << 8));
        uint16_t elen = (uint16_t)(zip_data[p + 30] | (zip_data[p + 31] << 8));
        uint16_t clen = (uint16_t)(zip_data[p + 32] | (zip_data[p + 33] << 8));
        uint32_t lhoff = (uint32_t)(zip_data[p + 42] | (zip_data[p + 43] << 8) |
                                    (zip_data[p + 44] << 16) | (zip_data[p + 45] << 24));
        if (p + 46 + nlen > zip_len) break;
        char nm[512] = {0};
        size_t cp = nlen < sizeof(nm) - 1 ? nlen : sizeof(nm) - 1;
        memcpy(nm, zip_data + p + 46, cp);
        nm[cp] = 0;
        p += 46 + nlen + elen + clen;
        if (nm[cp - 1] == '/' || strncmp(nm, "__MACOSX/", 9) == 0) continue;
        const char *rel = nm;
        if (rp_len) {
            if (strncmp(nm, root_prefix, rp_len) == 0) rel = nm + rp_len;
            else if (strict_prefix) continue;
        }
        if (out_sfo && !*out_sfo && strcmp(rel, "sce_sys/param.sfo") == 0) {
            zip_decompress_entry(zip_data, zip_len, meth, csz, usz, lhoff, out_sfo, out_sfo_len);
        } else if (out_icon && !*out_icon && strcmp(rel, "sce_sys/icon0.png") == 0) {
            zip_decompress_entry(zip_data, zip_len, meth, csz, usz, lhoff, out_icon, out_icon_len);
        } else if (!is_garlic_metadata_file(rel) && strncmp(rel, "sce_sys/", 8) != 0 &&
                   strchr(rel, '/') == NULL) {
            if (payload_name && payload_name_sz && single_count == 0) {
                snprintf(payload_name, payload_name_sz, "%s", rel);
            }
            single_count++;
        }
    }
    if (single_count != 1 && payload_name && payload_name_sz) payload_name[0] = 0;
    return 0;
}

/* Extract a ZIP buffer into an already-mounted save, keeping donor sce_sys files
 * when keep_sfo=1 (preserves FW 13.60 signed PS5PARAM / ACCOUNT_ID / PARAMS HMAC). */
int savehub_inject_zip_buf(const char *mount_root, const uint8_t *zip_data, size_t zip_len,
                           int keep_sfo, int donor_is_asav, const char *forced_target_name,
                           int *injected_count, char *err, size_t err_sz) {
    *injected_count = 0;
    uint16_t cd_entries = 0;
    uint32_t cd_off = 0;
    char root_prefix[256] = {0};
    int strict_prefix = 0;
    if (zip_scan_prefix(zip_data, zip_len, &cd_entries, &cd_off,
                        root_prefix, sizeof(root_prefix), &strict_prefix, NULL, 0) < 0) {
        snprintf(err, err_sz, "Invalid ZIP data or central directory");
        return -1;
    }

    /* If the incoming ZIP payload has 1 regular save file (e.g. SARC0000) and
     * the mounted target slot already has a regular file with the same
     * alphanumeric stem (e.g. SARC0001/SARC0003), map to the target slot's file. */
    char mapped_target_name[256] = {0};
    char zip_only[256] = {0};
    int zip_files = 0;
    {
        size_t rp_len = strlen(root_prefix);
        size_t p2 = cd_off;
        for (uint16_t i = 0; i < cd_entries && p2 + 46 <= zip_len; i++) {
            if (zip_data[p2] != 0x50 || zip_data[p2 + 1] != 0x4b ||
                zip_data[p2 + 2] != 0x01 || zip_data[p2 + 3] != 0x02) break;
            uint16_t nlen = (uint16_t)(zip_data[p2 + 28] | (zip_data[p2 + 29] << 8));
            uint16_t elen = (uint16_t)(zip_data[p2 + 30] | (zip_data[p2 + 31] << 8));
            uint16_t clen = (uint16_t)(zip_data[p2 + 32] | (zip_data[p2 + 33] << 8));
            if (p2 + 46 + nlen > zip_len) break;
            char nm[512] = {0};
            size_t cp = nlen < sizeof(nm) - 1 ? nlen : sizeof(nm) - 1;
            memcpy(nm, zip_data + p2 + 46, cp);
            nm[cp] = 0;
            p2 += 46 + nlen + elen + clen;
            if (nm[cp - 1] == '/' || strncmp(nm, "__MACOSX/", 9) == 0) continue;
            const char *rel = nm;
            if (rp_len) {
                if (strncmp(nm, root_prefix, rp_len) == 0) rel = nm + rp_len;
                else if (strict_prefix) continue;
            }
            if (is_garlic_metadata_file(rel) || strncmp(rel, "sce_sys/", 8) == 0 ||
                strchr(rel, '/') != NULL) continue;
            if (zip_files == 0) snprintf(zip_only, sizeof(zip_only), "%s", rel);
            zip_files++;
        }
        if (zip_files == 1 && forced_target_name && forced_target_name[0]) {
            if (strcmp(forced_target_name, zip_only) != 0) {
                snprintf(mapped_target_name, sizeof(mapped_target_name), "%s", forced_target_name);
            }
        } else if (zip_files == 1) {
            size_t zl = strlen(zip_only);
            while (zl > 0 && isdigit((unsigned char)zip_only[zl - 1])) zl--;
            DIR *md = opendir(mount_root);
            if (md && zl >= 3) {
                struct dirent *me;
                while ((me = readdir(md))) {
                    if (me->d_name[0] == '.' || strcmp(me->d_name, "sce_sys") == 0) continue;
                    if (is_garlic_metadata_file(me->d_name)) {
                        char stale[MAX_PATH_LEN];
                        snprintf(stale, sizeof(stale), "%s/%s", mount_root, me->d_name);
                        unlink(stale);
                        continue;
                    }
                    char fp[MAX_PATH_LEN];
                    snprintf(fp, sizeof(fp), "%s/%s", mount_root, me->d_name);
                    struct stat st;
                    if (stat(fp, &st) != 0 || !S_ISREG(st.st_mode)) continue;
                    size_t ml = strlen(me->d_name);
                    while (ml > 0 && isdigit((unsigned char)me->d_name[ml - 1])) ml--;
                    if (ml == zl && strncasecmp(me->d_name, zip_only, ml) == 0 &&
                        strcmp(me->d_name, zip_only) != 0) {
                        snprintf(mapped_target_name, sizeof(mapped_target_name), "%s", me->d_name);
                    }
                }
                closedir(md);
            } else if (md) {
                closedir(md);
            }
            if (mapped_target_name[0]) {
                char stale_zip[MAX_PATH_LEN];
                snprintf(stale_zip, sizeof(stale_zip), "%s/%s", mount_root, zip_only);
                unlink(stale_zip);
                savehub_trace(0, "inject_zip: slot filename map '%s' -> '%s'", zip_only, mapped_target_name);
            }
        }
    }

    /* Check if the target PS5 slot uses ASAV format while the ZIP main file is JSAV
     * and GarlicSaves/Slayer packed the companion ASAV binary inside chives.dat (SLAYER1). */
    int slayer_handled = 0;
    if (zip_files == 1) {
        const char *target_fname = mapped_target_name[0] ? mapped_target_name : zip_only;
        char target_full[MAX_PATH_LEN];
        snprintf(target_full, sizeof(target_full), "%s/%s", mount_root, target_fname);
        int use_asav = (donor_is_asav >= 0) ? donor_is_asav : file_starts_with(target_full, "ASAV");
        if (use_asav) {
            size_t rp_len = strlen(root_prefix);
            size_t p2 = cd_off;
            uint8_t *chives_buf = NULL;
            size_t chives_len = 0;
            int main_is_jsav = 0;
            for (uint16_t i = 0; i < cd_entries && p2 + 46 <= zip_len; i++) {
                if (zip_data[p2] != 0x50 || zip_data[p2 + 1] != 0x4b ||
                    zip_data[p2 + 2] != 0x01 || zip_data[p2 + 3] != 0x02) break;
                uint16_t m2 = (uint16_t)(zip_data[p2 + 10] | (zip_data[p2 + 11] << 8));
                uint32_t c2 = (uint32_t)(zip_data[p2 + 20] | (zip_data[p2 + 21] << 8) |
                                         (zip_data[p2 + 22] << 16) | (zip_data[p2 + 23] << 24));
                uint32_t u2 = (uint32_t)(zip_data[p2 + 24] | (zip_data[p2 + 25] << 8) |
                                         (zip_data[p2 + 26] << 16) | (zip_data[p2 + 27] << 24));
                uint16_t n2 = (uint16_t)(zip_data[p2 + 28] | (zip_data[p2 + 29] << 8));
                uint16_t e2 = (uint16_t)(zip_data[p2 + 30] | (zip_data[p2 + 31] << 8));
                uint16_t k2 = (uint16_t)(zip_data[p2 + 32] | (zip_data[p2 + 33] << 8));
                uint32_t l2 = (uint32_t)(zip_data[p2 + 42] | (zip_data[p2 + 43] << 8) |
                                         (zip_data[p2 + 44] << 16) | (zip_data[p2 + 45] << 24));
                if (p2 + 46 + n2 > zip_len) break;
                char nm[512] = {0};
                size_t cp = n2 < sizeof(nm) - 1 ? n2 : sizeof(nm) - 1;
                memcpy(nm, zip_data + p2 + 46, cp);
                nm[cp] = 0;
                p2 += 46 + n2 + e2 + k2;
                const char *rel = nm;
                if (rp_len) {
                    if (strncmp(nm, root_prefix, rp_len) == 0) rel = nm + rp_len;
                    else if (strict_prefix) continue;
                }
                if (strcasecmp(rel, "chives.dat") == 0 && !chives_buf) {
                    zip_decompress_entry(zip_data, zip_len, m2, c2, u2, l2, &chives_buf, &chives_len);
                } else if (strcmp(rel, zip_only) == 0) {
                    uint8_t *mb = NULL;
                    size_t ml = 0;
                    if (zip_decompress_entry(zip_data, zip_len, m2, c2, u2, l2, &mb, &ml) == 0) {
                        if (ml >= 4 && memcmp(mb, "JSAV", 4) == 0) main_is_jsav = 1;
                        free(mb);
                    }
                }
            }
            if (main_is_jsav && chives_buf) {
                const uint8_t *asav_ptr = NULL;
                size_t asav_len = 0;
                char inner_name[256] = {0};
                if (extract_slayer1_asav(chives_buf, chives_len, &asav_ptr, &asav_len,
                                         inner_name, sizeof(inner_name)) == 0) {
                    savehub_trace(0, "inject_zip: unwrapping SLAYER1 ASAV (%s, %zu B) -> %s",
                                  inner_name, asav_len, target_fname);
                    int wr = write_mounted_file(mount_root, target_fname, asav_ptr, asav_len, err, err_sz);
                    if (wr < 0) {
                        free(chives_buf);
                        return -1;
                    }
                    (*injected_count)++;
                    slayer_handled = 1;
                }
            }
            free(chives_buf);
        }
    }

    size_t p = cd_off;
    size_t root_len = strlen(root_prefix);
    for (uint16_t i = 0; i < cd_entries && p + 46 <= zip_len; i++) {
        if (zip_data[p] != 0x50 || zip_data[p + 1] != 0x4b ||
            zip_data[p + 2] != 0x01 || zip_data[p + 3] != 0x02) break;

        uint16_t method = (uint16_t)(zip_data[p + 10] | (zip_data[p + 11] << 8));
        uint32_t comp_sz = (uint32_t)(zip_data[p + 20] | (zip_data[p + 21] << 8) |
                                      (zip_data[p + 22] << 16) | (zip_data[p + 23] << 24));
        uint32_t uncomp_sz = (uint32_t)(zip_data[p + 24] | (zip_data[p + 25] << 8) |
                                        (zip_data[p + 26] << 16) | (zip_data[p + 27] << 24));
        uint16_t nlen = (uint16_t)(zip_data[p + 28] | (zip_data[p + 29] << 8));
        uint16_t elen = (uint16_t)(zip_data[p + 30] | (zip_data[p + 31] << 8));
        uint16_t clen = (uint16_t)(zip_data[p + 32] | (zip_data[p + 33] << 8));
        uint32_t lh_off = (uint32_t)(zip_data[p + 42] | (zip_data[p + 43] << 8) |
                                     (zip_data[p + 44] << 16) | (zip_data[p + 45] << 24));
        p += 46 + nlen + elen + clen;

        if (nlen == 0 || nlen >= 500 || lh_off + 30 > zip_len) continue;
        char name[512];
        memcpy(name, zip_data + p - (nlen + elen + clen), nlen);
        name[nlen] = 0;

        if (name[nlen - 1] == '/') continue;
        if (strncmp(name, "__MACOSX/", 9) == 0) continue;
        const char *rel = name;
        if (root_len) {
            if (strncmp(name, root_prefix, root_len) == 0) {
                rel = name + root_len;
            } else if (strict_prefix) {
                continue;
            }
        }
        if (!rel[0]) continue;
        if (is_garlic_metadata_file(rel)) {
            continue;
        }
        if (slayer_handled && strcmp(rel, zip_only) == 0) {
            continue;
        }
        /* Preserve donor sce_sys directory (param.sfo, keystone, sdauth) when keep_sfo=1 */
        if (keep_sfo && strncmp(rel, "sce_sys/", 8) == 0) {
            continue;
        }

        const uint8_t *lh = zip_data + lh_off;
        if (lh[0] != 0x50 || lh[1] != 0x4b || lh[2] != 0x03 || lh[3] != 0x04) continue;
        uint16_t lh_nlen = (uint16_t)(lh[26] | (lh[27] << 8));
        uint16_t lh_elen = (uint16_t)(lh[28] | (lh[29] << 8));
        size_t data_off = (size_t)lh_off + 30 + lh_nlen + lh_elen;
        if (data_off + comp_sz > zip_len) continue;

        const uint8_t *src = zip_data + data_off;
        uint8_t *decomp = NULL;
        const uint8_t *write_ptr = src;
        size_t write_len = comp_sz;

        if (method == 8) {
            decomp = malloc(uncomp_sz ? uncomp_sz : 1);
            if (!decomp) {
                snprintf(err, err_sz, "Out of memory decompressing %s", rel);
                return -1;
            }
            size_t out_n = tinfl_decompress_mem_to_mem(decomp, uncomp_sz, src, comp_sz, 0);
            if (out_n == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED || out_n != uncomp_sz) {
                free(decomp);
                snprintf(err, err_sz, "Deflate failed for %s", rel);
                return -1;
            }
            write_ptr = decomp;
            write_len = out_n;
        } else if (method != 0) {
            snprintf(err, err_sz, "Unsupported ZIP compression %u on %s", method, rel);
            return -1;
        }

        const char *out_rel = (mapped_target_name[0] &&
                               strncmp(rel, "sce_sys/", 8) != 0 &&
                               strchr(rel, '/') == NULL)
                                  ? mapped_target_name
                                  : rel;
        int wr = write_mounted_file(mount_root, out_rel, write_ptr, write_len, err, err_sz);
        free(decomp);
        if (wr < 0) return -1;
        (*injected_count)++;
    }
    sync();
    return 0;
}

static int inject_zip_into_mount(const char *mount_root, const uint8_t *zip_data, size_t zip_len,
                                 int keep_sfo, int *injected_count, char *err, size_t err_sz) {
    return savehub_inject_zip_buf(mount_root, zip_data, zip_len, keep_sfo, -1, NULL,
                                  injected_count, err, err_sz);
}

static void handle_zip_install_common(int sock, int idx, int new_slot, int do_backup, int keep_sfo,
                                      int entry_id, const char *custom_dir, const char *label,
                                      const uint8_t *zbuf, size_t zlen) {
    char snap_id[384] = {0}, out_dir[256] = {0}, err[256] = {0};
    int injected = 0;

    if (new_slot) {
        savehub_trace(40, "install_common: new_slot donor_idx=%d entry_id=%d", idx, entry_id);
        if (savehub_create_new_slot_and_install(idx, zbuf, zlen, entry_id, custom_dir,
                                                out_dir, sizeof(out_dir), &injected, err, sizeof(err)) < 0) {
            char err_e[512], json[640];
            json_escape(err[0] ? err : "Failed to create new save slot", err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"%s (existing saves untouched)\"}", err_e);
            http_json(sock, json);
            return;
        }
        notify("SaveHub: Created %s (%d files)", out_dir, injected);
        char dir_e[512], json[768];
        json_escape(out_dir, dir_e, sizeof(dir_e));
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"files\":%d,\"new_slot\":\"%s\",\"mode\":\"new_slot\"}",
                 injected, dir_e);
        http_json(sock, json);
        return;
    }

    if (do_backup && create_snapshot_for_idx(idx, snap_id, sizeof(snap_id), err, sizeof(err)) < 0) {
        char err_e[512], json[640];
        json_escape(err, err_e, sizeof(err_e));
        snprintf(json, sizeof(json), "{\"error\":\"Snapshot failed: %s\"}", err_e);
        http_json(sock, json);
        return;
    }
    if (g_mounted) unmount_save();
    if (mount_save(idx) < 0) {
        http_json(sock, "{\"error\":\"Failed to mount target save slot\"}");
        return;
    }
    int ir = inject_zip_into_mount(g_mount_point, zbuf, zlen, keep_sfo, &injected, err, sizeof(err));
    if (ir < 0 || injected == 0) {
        abort_mount_discard();
        char err_e[512], json[640];
        json_escape(injected == 0 && ir == 0 ? "ZIP contained no writable save payload files" : err, err_e, sizeof(err_e));
        snprintf(json, sizeof(json), "{\"error\":\"%s (original save untouched)\"}", err_e);
        http_json(sock, json);
        return;
    }
    if (unmount_save() < 0) {
        http_json(sock, "{\"error\":\"Unmount failed after install\"}");
        return;
    }
    notify("SaveHub: Installed %s (%d files)", label, injected);
    char id_e[512], json[768];
    json_escape(snap_id, id_e, sizeof(id_e));
    snprintf(json, sizeof(json), "{\"ok\":true,\"files\":%d,\"snapshot_id\":\"%s\",\"mode\":\"overwrite\"}",
             injected, id_e);
    http_json(sock, json);
}

/* ── HTML Scrapers for GarlicSaves SaveDB & CSRF ──────────────────── */
static void html_strip_copy(const char *start, const char *end, char *out, size_t cap) {
    size_t n = 0;
    int in_ws = 1;
    for (const char *p = start; p < end && n + 1 < cap; p++) {
        if (*p == '<') {
            while (p < end && *p != '>') p++;
            continue;
        }
        unsigned char c = (unsigned char)*p;
        if (c == '&') {
            if (strncmp(p, "&amp;", 5) == 0) { out[n++] = '&'; p += 4; in_ws = 0; continue; }
            if (strncmp(p, "&lt;", 4) == 0) { out[n++] = '<'; p += 3; in_ws = 0; continue; }
            if (strncmp(p, "&gt;", 4) == 0) { out[n++] = '>'; p += 3; in_ws = 0; continue; }
            if (strncmp(p, "&quot;", 6) == 0) { out[n++] = '"'; p += 5; in_ws = 0; continue; }
            if (strncmp(p, "&#39;", 5) == 0) { out[n++] = '\''; p += 4; in_ws = 0; continue; }
        }
        if (isspace(c)) {
            if (!in_ws && n + 1 < cap) { out[n++] = ' '; in_ws = 1; }
        } else {
            out[n++] = (char)c;
            in_ws = 0;
        }
    }
    while (n > 0 && out[n - 1] == ' ') n--;
    out[n] = 0;
}

static void extract_between_class(const char *card, const char *card_end,
                                  const char *cls, char *out, size_t cap) {
    out[0] = 0;
    const char *p = strstr(card, cls);
    if (!p || p >= card_end) return;
    const char *gt = strchr(p, '>');
    if (!gt || gt >= card_end) return;
    gt++;
    const char *close = strchr(gt, '<');
    if (!close || close > card_end) close = card_end;
    html_strip_copy(gt, close, out, cap);
}

static void parse_semver_triple(const char *s, int v[3]) {
    v[0] = v[1] = v[2] = 0;
    if (!s) return;
    while (*s == 'v' || *s == 'V' || *s == ' ') s++;
    sscanf(s, "%d.%d.%d", &v[0], &v[1], &v[2]);
}

static int compare_semver(const char *a, const char *b) {
    int va[3], vb[3];
    parse_semver_triple(a, va);
    parse_semver_triple(b, vb);
    for (int i = 0; i < 3; i++) {
        if (va[i] < vb[i]) return -1;
        if (va[i] > vb[i]) return 1;
    }
    return 0;
}

static int detect_homebrew_eboot(char *out, size_t cap) {
    if (access("/data/homebrew/GarlicSaveHub/eboot.elf", F_OK) == 0 ||
        access("/data/homebrew/GarlicSaveHub", F_OK) == 0) {
        snprintf(out, cap, "/data/homebrew/GarlicSaveHub/eboot.elf");
        return 1;
    }
    for (int u = 0; u < 8; u++) {
        char p[MAX_PATH_LEN], d[MAX_PATH_LEN];
        snprintf(d, sizeof(d), "/mnt/usb%d/homebrew/GarlicSaveHub", u);
        snprintf(p, sizeof(p), "%s/eboot.elf", d);
        if (access(p, F_OK) == 0 || access(d, F_OK) == 0) {
            snprintf(out, cap, "%s", p);
            return 1;
        }
    }
    out[0] = 0;
    return 0;
}

static int is_trusted_github_url(const char *u) {
    if (!u) return 0;
    return strncmp(u, "https://github.com/chewlord76/garlic-savehub/", 45) == 0 ||
           strncmp(u, "https://objects.githubusercontent.com/", 38) == 0 ||
           strncmp(u, "https://release-assets.githubusercontent.com/", 45) == 0 ||
           strncmp(u, "https://github-releases.githubusercontent.com/", 46) == 0;
}

static int write_file_atomic(const char *dst, const uint8_t *buf, size_t len) {
    char dir[MAX_PATH_LEN], tmp[MAX_PATH_LEN];
    snprintf(dir, sizeof(dir), "%s", dst);
    char *sl = strrchr(dir, '/');
    if (sl) { *sl = 0; recursive_mkdir(dir); }
    snprintf(tmp, sizeof(tmp), "%s.tmp", dst);
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { close(fd); unlink(tmp); return -1; }
        off += (size_t)w;
    }
    fsync(fd);
    close(fd);
    chmod(tmp, 0755);
    if (rename(tmp, dst) < 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int fetch_latest_github_release(char *tag, size_t tag_cap,
                                       char *rel_url, size_t rel_cap,
                                       char *elf_url, size_t elf_cap,
                                       char *err, size_t err_cap) {
    tag[0] = 0; rel_url[0] = 0; elf_url[0] = 0;
    if (err && err_cap) err[0] = 0;

    savehub_http_resp_t resp;
    if (savehub_http_request_ex("GET", GH_RELEASES_LATEST, NULL, NULL, 0,
                                1024 * 1024, 0, &resp) < 0) {
        if (err) snprintf(err, err_cap, "%s", resp.error[0] ? resp.error : "HTTP error");
        savehub_http_free(&resp);
        return -1;
    }
    if (resp.status_code != 200 || !resp.body || resp.body_len < 64) {
        if (err) snprintf(err, err_cap, "GitHub returned HTTP %d", resp.status_code);
        savehub_http_free(&resp);
        return -1;
    }

    const char *m = strstr((const char *)resp.body, GH_RELEASE_TAG_MARKER);
    if (!m) {
        if (err) snprintf(err, err_cap, "No release tag marker found on GitHub");
        savehub_http_free(&resp);
        return -1;
    }
    m += strlen(GH_RELEASE_TAG_MARKER);
    size_t ti = 0;
    while (*m && *m != '"' && *m != '\'' && *m != '/' && *m != '?' && *m != '<' && !isspace((unsigned char)*m)) {
        if (ti + 1 < tag_cap) tag[ti++] = *m;
        m++;
    }
    tag[ti] = 0;
    savehub_http_free(&resp);
    if (!tag[0]) {
        if (err) snprintf(err, err_cap, "Empty release tag on GitHub");
        return -1;
    }
    snprintf(rel_url, rel_cap, "https://github.com/chewlord76/garlic-savehub/releases/tag/%s", tag);
    snprintf(elf_url, elf_cap, "https://github.com/chewlord76/garlic-savehub/releases/download/%s/garlic-savehub.elf", tag);
    return 0;
}

/* ── PS5 Media Tab Home Screen Shortcut (/user/app/GSHB00001) ─────── */
#define SHORTCUT_TITLE_ID "GSHB00001"
static const char SHORTCUT_PARAM_JSON[] =
    "{\n"
    "    \"titleId\": \"GSHB00001\",\n"
    "    \"applicationCategoryType\": 65536,\n"
    "    \"deeplinkUri\": \"http://127.0.0.1:8085/\",\n"
    "    \"localizedParameters\": {\n"
    "        \"defaultLanguage\": \"en-US\",\n"
    "        \"en-US\": {\n"
    "            \"titleName\": \"Garlic SaveHub\"\n"
    "        }\n"
    "    }\n"
    "}\n";

int sceAppInstUtilInitialize(void);
int sceAppInstUtilTerminate(void);
int sceAppInstUtilAppInstallAll(void *);

static int buf_matches_file(const char *path, const uint8_t *expected, size_t expected_len) {
    struct stat st;
    if (stat(path, &st) != 0 || (size_t)st.st_size != expected_len) return 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    uint8_t *buf = malloc(expected_len ? expected_len : 1);
    if (!buf) { close(fd); return 0; }
    size_t off = 0;
    while (off < expected_len) {
        ssize_t r = read(fd, buf + off, expected_len - off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        off += (size_t)r;
    }
    close(fd);
    int eq = (off == expected_len && memcmp(buf, expected, expected_len) == 0);
    free(buf);
    return eq;
}

static int app_db_has_title(const char *title_id) {
    sqlite3 *db = NULL;
    if (sqlite3_open_v2("/system_data/priv/mms/app.db", &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return 0;
    }
    int found = 0;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM tbl_contentinfo WHERE titleId=?", -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, title_id, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) found = sqlite3_column_int(stmt, 0) > 0;
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return found;
}

int savehub_install_media_shortcut(int force) {
    const char *param_path = "/user/app/" SHORTCUT_TITLE_ID "/sce_sys/param.json";
    const char *icon_path = "/user/app/" SHORTCUT_TITLE_ID "/sce_sys/icon0.png";
    size_t plen = strlen(SHORTCUT_PARAM_JSON);

    if (!force &&
        buf_matches_file(param_path, (const uint8_t *)SHORTCUT_PARAM_JSON, plen) &&
        buf_matches_file(icon_path, src_icon0_png, (size_t)src_icon0_png_len) &&
        app_db_has_title(SHORTCUT_TITLE_ID)) {
        return 0;
    }

    int err = sceAppInstUtilInitialize();
    if (err != 0) {
        printf("[SaveHub] sceAppInstUtilInitialize failed: 0x%08x\n", err);
        savehub_trace(0, "shortcut: sceAppInstUtilInitialize err=0x%08x", err);
        return -1;
    }

    recursive_mkdir("/user/app/" SHORTCUT_TITLE_ID "/sce_sys");
    chmod("/user/app/" SHORTCUT_TITLE_ID, 0755);
    chmod("/user/app/" SHORTCUT_TITLE_ID "/sce_sys", 0755);

    if (write_file_atomic(param_path, (const uint8_t *)SHORTCUT_PARAM_JSON, plen) < 0 ||
        write_file_atomic(icon_path, src_icon0_png, (size_t)src_icon0_png_len) < 0) {
        printf("[SaveHub] Failed writing Media shortcut assets to /user/app/" SHORTCUT_TITLE_ID "\n");
        sceAppInstUtilTerminate();
        return -1;
    }
    chmod(param_path, 0644);
    chmod(icon_path, 0644);

    int (*install_title_dir)(const char *, const char *, void *) = NULL;
    uint32_t handle = 0;
    if (kernel_dynlib_handle(-1, "libSceAppInstUtil.sprx", &handle) == 0) {
        install_title_dir = (int (*)(const char *, const char *, void *))
            kernel_dynlib_resolve(-1, handle, "Wudg3Xe3heE");
    }
    if (install_title_dir) {
        err = install_title_dir(SHORTCUT_TITLE_ID, "/user/app/", NULL);
    } else {
        err = sceAppInstUtilAppInstallAll(NULL);
    }
    sceAppInstUtilTerminate();

    if (err != 0) {
        printf("[SaveHub] Shortcut install failed: 0x%08x\n", err);
        savehub_trace(0, "shortcut: install err=0x%08x", err);
        return -1;
    }
    printf("[SaveHub] Media tab shortcut installed (%s)\n", SHORTCUT_TITLE_ID);
    savehub_trace(0, "shortcut: Media tab shortcut ready (%s)", SHORTCUT_TITLE_ID);
    notify("Garlic SaveHub: Media Shortcut Ready!");
    return 1;
}

/* ── Unlocked Routes (Fast / Network / Diagnostics / Garlic Auth) ─── */
int savehub_ext_handle_unlocked(int sock, const char *method, const char *url,
                                const char *req, int req_len, char *iobuf) {
    (void)iobuf;

    if (pc_catalog_handle(sock, method, url, req, req_len)) {
        return 1;
    }

    /* GET /api/check_update -> query latest GitHub release directly from PS5 (rate-limit-free) */
    if (strcmp(method, "GET") == 0 && strcmp(url, "/api/check_update") == 0) {
        char tag[64] = {0}, rel_url[512] = {0}, elf_url[1024] = {0}, err[256] = {0}, hb_path[MAX_PATH_LEN] = {0};
        if (fetch_latest_github_release(tag, sizeof(tag), rel_url, sizeof(rel_url),
                                        elf_url, sizeof(elf_url), err, sizeof(err)) < 0) {
            char err_e[512], json[768];
            json_escape(err, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"ok\":false,\"current_version\":\"%s\",\"error\":\"%s\"}",
                     GARLIC_VERSION, err_e);
            http_json(sock, json);
            return 1;
        }

        const char *latest_clean = (tag[0] == 'v' || tag[0] == 'V') ? tag + 1 : tag;
        int update_avail = (latest_clean[0] && compare_semver(GARLIC_VERSION, latest_clean) < 0) ? 1 : 0;
        int hb_found = detect_homebrew_eboot(hb_path, sizeof(hb_path));

        char cur_e[64], lat_e[64], rurl_e[1024], eurl_e[1536], hb_e[1536];
        json_escape(GARLIC_VERSION, cur_e, sizeof(cur_e));
        json_escape(latest_clean, lat_e, sizeof(lat_e));
        json_escape(rel_url, rurl_e, sizeof(rurl_e));
        json_escape(elf_url, eurl_e, sizeof(eurl_e));
        json_escape(hb_path, hb_e, sizeof(hb_e));

        char *json = malloc(8192);
        if (!json) { http_json(sock, "{\"error\":\"OOM\"}"); return 1; }
        snprintf(json, 8192,
                 "{\"ok\":true,\"current_version\":\"%s\",\"latest_version\":\"%s\","
                 "\"update_available\":%s,\"release_url\":\"%s\",\"elf_url\":\"%s\","
                 "\"homebrew_found\":%s,\"homebrew_path\":\"%s\",\"notes\":\"\"}",
                 cur_e, lat_e, update_avail ? "true" : "false",
                 rurl_e, eurl_e, hb_found ? "true" : "false", hb_e);
        http_json(sock, json);
        free(json);
        return 1;
    }

    /* POST /api/self_update -> download latest garlic-savehub.elf & stage/update on PS5 */
    if (strcmp(method, "POST") == 0 && strcmp(url, "/api/self_update") == 0) {
        char *body = NULL;
        size_t blen = 0;
        char elf_url[1024] = {0};
        if (read_full_http_body(sock, req, req_len, &body, &blen, 8192) == 0 && body) {
            jstr(body, "elf_url", elf_url, sizeof(elf_url));
            free(body);
        }
        if (!elf_url[0]) {
            char tag[64], rel_url[512], err[256];
            fetch_latest_github_release(tag, sizeof(tag), rel_url, sizeof(rel_url),
                                        elf_url, sizeof(elf_url), err, sizeof(err));
        }
        if (!elf_url[0] || !is_trusted_github_url(elf_url)) {
            http_json(sock, "{\"error\":\"Missing or untrusted GitHub release ELF URL\"}");
            return 1;
        }

        savehub_http_resp_t dl;
        if (savehub_http_request_ex("GET", elf_url, NULL, NULL, 0,
                                    32u * 1024u * 1024u, 0, &dl) < 0) {
            char err_e[512], json[768];
            json_escape(dl.error, err_e, sizeof(err_e));
            savehub_http_free(&dl);
            snprintf(json, sizeof(json), "{\"error\":\"Update download failed: %s\"}", err_e);
            http_json(sock, json);
            return 1;
        }
        if (dl.status_code != 200 || !dl.body || dl.body_len < 262144 ||
            memcmp(dl.body, "\x7f" "ELF", 4) != 0 || dl.body[4] != 2) {
            int sc = dl.status_code;
            size_t got = dl.body_len;
            savehub_http_free(&dl);
            char json[256];
            snprintf(json, sizeof(json),
                     "{\"error\":\"Invalid ELF payload from GitHub (HTTP %d, %zu bytes)\"}", sc, got);
            http_json(sock, json);
            return 1;
        }

        const char *saved_elf = "/data/savehub/updates/garlic-savehub.elf";
        if (write_file_atomic(saved_elf, dl.body, dl.body_len) < 0) {
            savehub_http_free(&dl);
            http_json(sock, "{\"error\":\"Failed writing updated ELF to /data/savehub/updates/\"}");
            return 1;
        }

        char updated_targets[1024] = {0};
        if (access("/data/homebrew/GarlicSaveHub", F_OK) == 0) {
            if (access("/data/homebrew/GarlicSaveHub/eboot.elf", F_OK) == 0) {
                recursive_mkdir(BACKUP_ROOT);
                copy_file("/data/homebrew/GarlicSaveHub/eboot.elf", BACKUP_ROOT "/eboot_prev.elf");
            }
            if (write_file_atomic("/data/homebrew/GarlicSaveHub/eboot.elf", dl.body, dl.body_len) == 0) {
                strncat(updated_targets, "/data/homebrew/GarlicSaveHub/eboot.elf",
                        sizeof(updated_targets) - strlen(updated_targets) - 1);
            }
        }
        for (int u = 0; u < 8; u++) {
            char hd[MAX_PATH_LEN], hp[MAX_PATH_LEN];
            snprintf(hd, sizeof(hd), "/mnt/usb%d/homebrew/GarlicSaveHub", u);
            snprintf(hp, sizeof(hp), "%s/eboot.elf", hd);
            if (access(hd, F_OK) == 0 && write_file_atomic(hp, dl.body, dl.body_len) == 0) {
                if (updated_targets[0]) {
                    strncat(updated_targets, ", ", sizeof(updated_targets) - strlen(updated_targets) - 1);
                }
                strncat(updated_targets, hp, sizeof(updated_targets) - strlen(updated_targets) - 1);
            }
        }

        size_t dl_sz = dl.body_len;
        savehub_http_free(&dl);
        savehub_trace(20, "self_update: downloaded %zu bytes (targets=%s)", dl_sz,
                      updated_targets[0] ? updated_targets : saved_elf);
        notify("SaveHub: Update downloaded (%zu KB) — restart app to apply", dl_sz / 1024);

        char tgt_e[1536], json[2048];
        json_escape(updated_targets, tgt_e, sizeof(tgt_e));
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"bytes\":%zu,\"saved_elf\":\"%s\",\"updated_targets\":\"%s\",\"restart_required\":true}",
                 dl_sz, saved_elf, tgt_e);
        http_json(sock, json);
        return 1;
    }

    /* POST /api/install_shortcut -> install/repair Media tab home screen tile */
    if (strcmp(method, "POST") == 0 && strcmp(url, "/api/install_shortcut") == 0) {
        int rc = savehub_install_media_shortcut(1);
        if (rc < 0) {
            http_json(sock, "{\"error\":\"Failed installing Media tab shortcut (check logs)\"}");
            return 1;
        }
        http_json(sock, "{\"ok\":true,\"title_id\":\"GSHB00001\"}");
        return 1;
    }

    /* POST /api/open_browser */
    if (strcmp(method, "POST") == 0 && strcmp(url, "/api/open_browser") == 0) {
        int r = savehub_launch_browser(g_port);
        char json[128];
        snprintf(json, sizeof(json), "{\"ok\":%s,\"code\":%d}", r == 0 ? "true" : "false", r);
        http_json(sock, json);
        return 1;
    }

    /* GET /api/garlic_status */
    if (strcmp(method, "GET") == 0 && strcmp(url, "/api/garlic_status") == 0) {
        char cookie[2048];
        int has_cookie = (savehub_garlic_load_cookie(cookie, sizeof(cookie)) == 0);
        char json[128];
        snprintf(json, sizeof(json), "{\"ok\":true,\"logged_in\":%s}", has_cookie ? "true" : "false");
        http_json(sock, json);
        return 1;
    }

    /* POST /api/garlic_logout */
    if (strcmp(method, "POST") == 0 && strcmp(url, "/api/garlic_logout") == 0) {
        savehub_garlic_clear_cookie();
        http_json(sock, "{\"ok\":true}");
        return 1;
    }

    /* GET /api/trace -> return persistent trace.log for crash diagnostics */
    if (strcmp(method, "GET") == 0 && strcmp(url, "/api/trace") == 0) {
        int fd = open("/data/savehub/trace.log", O_RDONLY);
        if (fd < 0) {
            http_json(sock, "{\"ok\":true,\"trace\":\"\"}");
            return 1;
        }
        struct stat st;
        fstat(fd, &st);
        off_t off = st.st_size > 16384 ? st.st_size - 16384 : 0;
        if (off > 0) lseek(fd, off, SEEK_SET);
        char *raw = calloc(1, 16385);
        char *esc = calloc(1, 33000);
        char *json = calloc(1, 33200);
        if (!raw || !esc || !json) {
            free(raw); free(esc); free(json); close(fd);
            http_json(sock, "{\"error\":\"OOM\"}");
            return 1;
        }
        ssize_t n = read(fd, raw, 16384);
        close(fd);
        if (n > 0) raw[n] = 0;
        json_escape(raw, esc, 33000);
        snprintf(json, 33200, "{\"ok\":true,\"bytes\":%lld,\"trace\":\"%s\"}",
                 (long long)st.st_size, esc);
        http_json(sock, json);
        free(raw); free(esc); free(json);
        return 1;
    }

    /* GET /api/garlic_inspect_db?id=219 -> download ZIP to RAM and list entries without mounting */
    if (strcmp(method, "GET") == 0 && strncmp(url, "/api/garlic_inspect_db", 22) == 0) {
        char id_s[32] = {0}, deep_s[16] = {0};
        query_param(url, "id", id_s, sizeof(id_s));
        query_param(url, "deep", deep_s, sizeof(deep_s));
        int deep = (deep_s[0] == '1');
        int entry_id = atoi(id_s);
        if (entry_id <= 0) {
            http_json(sock, "{\"error\":\"Missing id\"}");
            return 1;
        }
        char dl_url[256];
        snprintf(dl_url, sizeof(dl_url), "https://garlicsaves.com/savedb/%d/download", entry_id);
        savehub_http_resp_t resp;
        if (savehub_http_request_ex("GET", dl_url, NULL, NULL, 0,
                                    128u * 1024u * 1024u, 1, &resp) < 0) {
            char err_e[512], json[640];
            json_escape(resp.error, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"Download failed: %s\"}", err_e);
            savehub_http_free(&resp);
            http_json(sock, json);
            return 1;
        }
        size_t cap = deep ? 131072 : 32768;
        char *out = malloc(cap);
        if (!out) { savehub_http_free(&resp); http_json(sock, "{\"error\":\"OOM\"}"); return 1; }
        int pos = snprintf(out, cap,
                           "{\"ok\":true,\"status\":%d,\"bytes\":%zu,\"is_pk\":%s,\"entries\":[",
                           resp.status_code, resp.body_len,
                           (resp.body_len >= 4 && resp.body[0] == 0x50 && resp.body[1] == 0x4b) ? "true" : "false");
        int first = 1;
        if (resp.body_len >= 22 && resp.body[0] == 0x50 && resp.body[1] == 0x4b) {
            size_t eocd = 0;
            int found = 0;
            size_t min_off = resp.body_len > 65560 ? resp.body_len - 65560 : 0;
            for (size_t i = resp.body_len - 22; i + 1 > min_off; i--) {
                if (resp.body[i] == 0x50 && resp.body[i+1] == 0x4b &&
                    resp.body[i+2] == 0x05 && resp.body[i+3] == 0x06) {
                    eocd = i; found = 1; break;
                }
                if (i == 0) break;
            }
            if (found) {
                uint32_t cd_sz = (uint32_t)resp.body[eocd+12] | ((uint32_t)resp.body[eocd+13] << 8) |
                                 ((uint32_t)resp.body[eocd+14] << 16) | ((uint32_t)resp.body[eocd+15] << 24);
                uint32_t cd_off = (uint32_t)resp.body[eocd+16] | ((uint32_t)resp.body[eocd+17] << 8) |
                                  ((uint32_t)resp.body[eocd+18] << 16) | ((uint32_t)resp.body[eocd+19] << 24);
                size_t cur = cd_off;
                while (cur + 46 <= resp.body_len && cur < (size_t)cd_off + cd_sz) {
                    if (resp.body[cur] != 0x50 || resp.body[cur+1] != 0x4b ||
                        resp.body[cur+2] != 0x01 || resp.body[cur+3] != 0x02) break;
                    uint16_t meth = (uint16_t)resp.body[cur+10] | ((uint16_t)resp.body[cur+11] << 8);
                    uint32_t csz = (uint32_t)resp.body[cur+20] | ((uint32_t)resp.body[cur+21] << 8) |
                                   ((uint32_t)resp.body[cur+22] << 16) | ((uint32_t)resp.body[cur+23] << 24);
                    uint32_t usz = (uint32_t)resp.body[cur+24] | ((uint32_t)resp.body[cur+25] << 8) |
                                   ((uint32_t)resp.body[cur+26] << 16) | ((uint32_t)resp.body[cur+27] << 24);
                    uint16_t nlen = (uint16_t)resp.body[cur+28] | ((uint16_t)resp.body[cur+29] << 8);
                    uint16_t xlen = (uint16_t)resp.body[cur+30] | ((uint16_t)resp.body[cur+31] << 8);
                    uint16_t clen = (uint16_t)resp.body[cur+32] | ((uint16_t)resp.body[cur+33] << 8);
                    uint32_t lhoff = (uint32_t)resp.body[cur+42] | ((uint32_t)resp.body[cur+43] << 8) |
                                     ((uint32_t)resp.body[cur+44] << 16) | ((uint32_t)resp.body[cur+45] << 24);
                    if (cur + 46 + nlen > resp.body_len) break;
                    char name[512], name_e[1024];
                    size_t copy_n = nlen < sizeof(name) - 1 ? nlen : sizeof(name) - 1;
                    memcpy(name, resp.body + cur + 46, copy_n);
                    name[copy_n] = 0;
                    json_escape(name, name_e, sizeof(name_e));

                    char extra_json[4096] = {0};
                    if (deep && lhoff + 30 <= resp.body_len && usz > 0 && usz <= 4u * 1024u * 1024u &&
                        (strstr(name, "chives.json") != NULL || strstr(name, "param.sfo") != NULL ||
                         strstr(name, "SARC") != NULL || strstr(name, "SAVEDATA") != NULL ||
                         strstr(name, "proof") != NULL)) {
                        const uint8_t *lh = resp.body + lhoff;
                        uint16_t lhn = (uint16_t)lh[26] | ((uint16_t)lh[27] << 8);
                        uint16_t lhe = (uint16_t)lh[28] | ((uint16_t)lh[29] << 8);
                        size_t doff = (size_t)lhoff + 30 + lhn + lhe;
                        if (doff + csz <= resp.body_len) {
                            uint8_t *dec = NULL;
                            const uint8_t *dptr = NULL;
                            size_t dlen = 0;
                            if (meth == 0) {
                                dptr = resp.body + doff;
                                dlen = csz;
                            } else if (meth == 8) {
                                dec = malloc(usz + 1);
                                if (dec) {
                                    size_t on = tinfl_decompress_mem_to_mem(dec, usz, resp.body + doff, csz, 0);
                                    if (on != TINFL_DECOMPRESS_MEM_TO_MEM_FAILED) {
                                        dec[on] = 0;
                                        dptr = dec;
                                        dlen = on;
                                    }
                                }
                            }
                            if (dptr && dlen > 0) {
                                if (strstr(name, "chives.json") != NULL && dlen < 2048) {
                                    char txt[2048], esc[3500];
                                    memcpy(txt, dptr, dlen);
                                    txt[dlen] = 0;
                                    json_escape(txt, esc, sizeof(esc));
                                    snprintf(extra_json, sizeof(extra_json), ",\"text\":\"%s\"", esc);
                                } else if (strstr(name, "param.sfo") != NULL) {
                                    sfo_info_t si;
                                    memset(&si, 0, sizeof(si));
                                    if (parse_sfo_mem(dptr, dlen, &si) == 0) {
                                        char mt[256], st2[256], dt[512];
                                        json_escape(si.main_title, mt, sizeof(mt));
                                        json_escape(si.sub_title, st2, sizeof(st2));
                                        json_escape(si.detail, dt, sizeof(dt));
                                        snprintf(extra_json, sizeof(extra_json),
                                                 ",\"sfo\":{\"title_id\":\"%s\",\"dir\":\"%s\",\"main\":\"%s\",\"sub\":\"%s\",\"detail\":\"%s\",\"aid\":\"%016llx\",\"uparam\":%u,\"blocks\":%llu}",
                                                 si.title_id, si.dir_name, mt, st2, dt,
                                                 (unsigned long long)si.account_id, si.user_param,
                                                 (unsigned long long)si.blocks);
                                    }
                                } else {
                                    size_t hn = dlen < 64 ? dlen : 64;
                                    char hex[132] = {0}, asc[68] = {0};
                                    for (size_t hi = 0; hi < hn; hi++) {
                                        snprintf(hex + hi * 2, 3, "%02X", dptr[hi]);
                                        asc[hi] = (dptr[hi] >= 0x20 && dptr[hi] <= 0x7e && dptr[hi] != '"' && dptr[hi] != '\\')
                                                      ? (char)dptr[hi] : '.';
                                    }
                                    snprintf(extra_json, sizeof(extra_json), ",\"head_hex\":\"%s\",\"head_asc\":\"%s\"", hex, asc);
                                }
                            }
                            free(dec);
                        }
                    }

                    if (pos + 5200 < (int)cap) {
                        if (!first) out[pos++] = ',';
                        pos += snprintf(out + pos, cap - (size_t)pos,
                                        "{\"name\":\"%s\",\"size\":%u,\"comp\":%u,\"method\":%u%s}",
                                        name_e, usz, csz, meth, extra_json);
                        first = 0;
                    }
                    cur += 46 + nlen + xlen + clen;
                }
            }
        }
        snprintf(out + pos, cap - (size_t)pos, "]}");
        savehub_http_free(&resp);
        http_json(sock, out);
        free(out);
        return 1;
    }

    /* POST /api/garlic_login -> direct PS5 login to garlicsaves.com/login or save session cookie */
    if (strcmp(method, "POST") == 0 && strcmp(url, "/api/garlic_login") == 0) {
        char *body = NULL;
        size_t blen = 0;
        if (read_full_http_body(sock, req, req_len, &body, &blen, 16 * 1024) < 0) {
            http_json(sock, "{\"error\":\"Invalid request body\"}");
            return 1;
        }
        char cookie[2048] = {0}, user[256] = {0}, pass[256] = {0};
        if (jstr(body, "cookie", cookie, sizeof(cookie)) == 0 && cookie[0]) {
            free(body);
            const char *val = strncmp(cookie, "session=", 8) == 0 ? cookie : NULL;
            char normalized[2048];
            if (val) snprintf(normalized, sizeof(normalized), "%s", val);
            else snprintf(normalized, sizeof(normalized), "session=%s", cookie);
            savehub_garlic_save_cookie(normalized);
            http_json(sock, "{\"ok\":true,\"mode\":\"cookie\"}");
            return 1;
        }
        jstr(body, "username", user, sizeof(user));
        jstr(body, "password", pass, sizeof(pass));
        free(body);

        if (!user[0] || !pass[0]) {
            http_json(sock, "{\"error\":\"Username and password are required\"}");
            return 1;
        }

        savehub_http_resp_t r1;
        if (savehub_http_request_ex("GET", "https://garlicsaves.com/login",
                                    NULL, NULL, 0, 512 * 1024, 1, &r1) < 0) {
            char err_e[512], json[640];
            json_escape(r1.error, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"Failed to reach garlicsaves.com: %s\"}", err_e);
            savehub_http_free(&r1);
            http_json(sock, json);
            return 1;
        }

        char csrf[256] = {0};
        if (r1.body) {
            const char *m = strstr((const char *)r1.body, "name=\"csrf_token\"");
            if (m) {
                const char *v = strstr(m, "value=\"");
                if (!v) v = strstr(m, "content=\"");
                if (v) {
                    v = strchr(v, '"');
                    if (v) {
                        v++;
                        const char *q = strchr(v, '"');
                        if (q && (size_t)(q - v) < sizeof(csrf)) {
                            memcpy(csrf, v, (size_t)(q - v));
                            csrf[q - v] = 0;
                        }
                    }
                }
            }
        }
        savehub_http_free(&r1);

        char u_enc[512], p_enc[512], c_enc[512], form[2048];
        url_encode_form(user, u_enc, sizeof(u_enc));
        url_encode_form(pass, p_enc, sizeof(p_enc));
        url_encode_form(csrf, c_enc, sizeof(c_enc));
        int flen = snprintf(form, sizeof(form), "csrf_token=%s&username=%s&password=%s",
                            c_enc, u_enc, p_enc);

        savehub_http_resp_t r2;
        if (savehub_http_request_ex("POST", "https://garlicsaves.com/login",
                                    "Content-Type: application/x-www-form-urlencoded\r\nOrigin: https://garlicsaves.com\r\nReferer: https://garlicsaves.com/login",
                                    form, (size_t)flen, 512 * 1024, 1, &r2) < 0) {
            char err_e[512], json[640];
            json_escape(r2.error, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"Login request failed: %s\"}", err_e);
            savehub_http_free(&r2);
            http_json(sock, json);
            return 1;
        }
        int signed_in = (r2.body && strstr((const char *)r2.body, "Sign In") == NULL) ||
                        (r2.body && strstr((const char *)r2.body, "/logout") != NULL);
        savehub_http_free(&r2);

        if (!signed_in) {
            http_json(sock, "{\"error\":\"Login did not succeed — check username/password or paste your session cookie\"}");
            return 1;
        }
        http_json(sock, "{\"ok\":true,\"mode\":\"password\"}");
        return 1;
    }

    /* GET /api/garlic_savedb?q=...&page=1 -> directly scrape garlicsaves.com/savedb from PS5 */
    if (strcmp(method, "GET") == 0 && strncmp(url, "/api/garlic_savedb", 18) == 0) {
        char q[256] = {0}, q_enc[512] = {0}, page_s[16] = "1";
        query_param(url, "q", q, sizeof(q));
        query_param(url, "page", page_s, sizeof(page_s));
        int page = atoi(page_s);
        if (page < 1) page = 1;
        url_encode_form(q, q_enc, sizeof(q_enc));
        char target[768];
        snprintf(target, sizeof(target), "https://garlicsaves.com/savedb?q=%s&page=%d", q_enc, page);

        savehub_http_resp_t resp;
        if (savehub_http_request_ex("GET", target, NULL, NULL, 0, 2 * 1024 * 1024, 1, &resp) < 0) {
            char err_e[512], json[640];
            json_escape(resp.error, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"GarlicSaves connection failed: %s\"}", err_e);
            savehub_http_free(&resp);
            http_json(sock, json);
            return 1;
        }
        const char *html = resp.body ? (const char *)resp.body : "";
        if (strstr(html, "auth-login") != NULL || strstr(html, "Sign In to") != NULL) {
            savehub_http_free(&resp);
            http_json(sock, "{\"error\":\"Not signed in to GarlicSaves. Open Settings to sign in first.\",\"auth_required\":true}");
            return 1;
        }

        size_t cap = 128 * 1024;
        char *json = malloc(cap);
        if (!json) { savehub_http_free(&resp); http_json(sock, "{\"error\":\"Out of memory\"}"); return 1; }
        int pos = snprintf(json, cap, "{\"ok\":true,\"entries\":[");
        int first = 1;

        const char *cur = html;
        while ((cur = strstr(cur, "class=\"savedb-card\"")) != NULL) {
            const char *next = strstr(cur + 18, "class=\"savedb-card\"");
            const char *card_end = next ? next : (html + resp.body_len);

            int entry_id = 0;
            const char *dl = strstr(cur, "/savedb/");
            if (dl && dl < card_end) entry_id = atoi(dl + 8);

            char title[256], plat[32], tid[32], desc[512];
            extract_between_class(cur, card_end, "savedb-card-title", title, sizeof(title));
            extract_between_class(cur, card_end, "savedb-card-platform", plat, sizeof(plat));
            extract_between_class(cur, card_end, "savedb-card-cusa", tid, sizeof(tid));
            extract_between_class(cur, card_end, "savedb-card-desc", desc, sizeof(desc));

            if (entry_id > 0 && pos + 1500 < (int)cap) {
                char title_e[512], plat_e[64], tid_e[64], desc_e[1024];
                json_escape(title, title_e, sizeof(title_e));
                json_escape(plat, plat_e, sizeof(plat_e));
                json_escape(tid, tid_e, sizeof(tid_e));
                json_escape(desc, desc_e, sizeof(desc_e));
                if (!first) json[pos++] = ',';
                pos += snprintf(json + pos, cap - (size_t)pos,
                                "{\"id\":%d,\"title\":\"%s\",\"platform\":\"%s\",\"title_id\":\"%s\",\"description\":\"%s\"}",
                                entry_id, title_e, plat_e, tid_e, desc_e);
                first = 0;
            }
            cur = cur + 18;
        }
        snprintf(json + pos, cap - (size_t)pos, "]}");
        savehub_http_free(&resp);
        http_json(sock, json);
        free(json);
        return 1;
    }

    /* POST /api/fetch_url -> PS5 native HTTPS/HTTP proxy via sceHttp2 */
    if (strcmp(method, "POST") == 0 && strcmp(url, "/api/fetch_url") == 0) {
        char *body = NULL;
        size_t blen = 0;
        if (read_full_http_body(sock, req, req_len, &body, &blen, 64 * 1024) < 0) {
            http_json(sock, "{\"error\":\"Invalid request body\"}");
            return 1;
        }
        char target_url[2048] = {0}, req_method[16] = "GET", headers[2048] = {0}, post_body[8192] = {0};
        if (jstr(body, "url", target_url, sizeof(target_url)) < 0) {
            free(body);
            http_json(sock, "{\"error\":\"Missing url field\"}");
            return 1;
        }
        jstr(body, "method", req_method, sizeof(req_method));
        jstr(body, "headers", headers, sizeof(headers));
        jstr(body, "body", post_body, sizeof(post_body));
        free(body);

        savehub_http_resp_t resp;
        if (savehub_http_request(req_method, target_url, headers,
                                 post_body[0] ? post_body : NULL,
                                 post_body[0] ? strlen(post_body) : 0,
                                 8u * 1024u * 1024u, &resp) < 0) {
            char err_e[512], json[768];
            json_escape(resp.error, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"ok\":false,\"error\":\"%s\"}", err_e);
            http_json(sock, json);
            savehub_http_free(&resp);
            return 1;
        }

        char status_line[64];
        snprintf(status_line, sizeof(status_line), "%d %s",
                 resp.status_code > 0 ? resp.status_code : 200,
                 resp.status_code == 200 ? "OK" : "Done");
        const char *ct = "application/octet-stream";
        if (resp.body_len > 0 && (resp.body[0] == '{' || resp.body[0] == '['))
            ct = "application/json";
        else if (resp.body_len > 0)
            ct = "text/plain; charset=utf-8";
        http_send(sock, status_line, ct, (const char *)resp.body, (int)resp.body_len);
        savehub_http_free(&resp);
        return 1;
    }

    /* GET /api/browse_fs?path=/mnt/usb0 -> browse exFAT USB or /data/ on PS5 */
    if (strcmp(method, "GET") == 0 && strncmp(url, "/api/browse_fs", 14) == 0) {
        char path[MAX_PATH_LEN] = "/mnt/usb0";
        query_param(url, "path", path, sizeof(path));
        if (!path[0]) snprintf(path, sizeof(path), "/mnt/usb0");
        if (!is_safe_browse_path(path)) {
            http_json(sock, "{\"error\":\"Path must be inside /mnt/usb* or /data\"}");
            return 1;
        }

        DIR *d = opendir(path);
        if (!d) {
            char err_e[256], json[512];
            json_escape(strerror(errno), err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"Cannot open %s: %s\",\"entries\":[]}", path, err_e);
            http_json(sock, json);
            return 1;
        }

        size_t cap = 128 * 1024;
        char *json = malloc(cap);
        if (!json) { closedir(d); http_json(sock, "{\"error\":\"Out of memory\"}"); return 1; }
        char path_e[2048];
        json_escape(path, path_e, sizeof(path_e));
        int pos = snprintf(json, cap, "{\"ok\":true,\"path\":\"%s\",\"entries\":[", path_e);
        int first = 1;
        struct dirent *ent;
        while ((ent = readdir(d))) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            char full[MAX_PATH_LEN];
            snprintf(full, sizeof(full), "%s/%s",
                     strcmp(path, "/") == 0 ? "" : path, ent->d_name);
            struct stat st;
            if (stat(full, &st) < 0) continue;
            int is_dir = S_ISDIR(st.st_mode);
            if (!is_dir && !S_ISREG(st.st_mode)) continue;

            char name_e[512], full_e[2048];
            json_escape(ent->d_name, name_e, sizeof(name_e));
            json_escape(full, full_e, sizeof(full_e));
            if (pos + 2600 >= (int)cap) break;
            if (!first) json[pos++] = ',';
            pos += snprintf(json + pos, cap - (size_t)pos,
                            "{\"name\":\"%s\",\"path\":\"%s\",\"is_dir\":%s,\"size\":%lld}",
                            name_e, full_e, is_dir ? "true" : "false", (long long)st.st_size);
            first = 0;
        }
        closedir(d);
        snprintf(json + pos, cap - (size_t)pos, "]}");
        http_json(sock, json);
        free(json);
        return 1;
    }

    /* GET /api/inspect_fs_file?path=... -> inspect magic bytes of USB/SSD PC save */
    if (strcmp(method, "GET") == 0 && strncmp(url, "/api/inspect_fs_file", 20) == 0) {
        char path[MAX_PATH_LEN] = {0};
        query_param(url, "path", path, sizeof(path));
        if (!is_safe_browse_path(path)) {
            http_json(sock, "{\"error\":\"Invalid path\"}");
            return 1;
        }
        struct stat st;
        if (stat(path, &st) < 0 || !S_ISREG(st.st_mode)) {
            http_json(sock, "{\"error\":\"File not found\"}");
            return 1;
        }
        uint8_t head[512] = {0};
        ssize_t hn = 0;
        int fd = open(path, O_RDONLY);
        if (fd >= 0) {
            hn = read(fd, head, sizeof(head));
            if (hn < 0) hn = 0;
            close(fd);
        }
        char hex[33] = {0}, asc[17] = {0}, hint_e[256] = {0}, path_e[2048] = {0};
        ssize_t m = hn < 16 ? hn : 16;
        for (ssize_t i = 0; i < m; i++) {
            snprintf(hex + i * 2, 3, "%02X", head[i]);
            asc[i] = (head[i] >= 0x20 && head[i] <= 0x7e && head[i] != '"' && head[i] != '\\')
                         ? (char)head[i] : '.';
        }
        json_escape(pc_detect_magic_hint(head, (size_t)hn), hint_e, sizeof(hint_e));
        json_escape(path, path_e, sizeof(path_e));
        char json[3072];
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"path\":\"%s\",\"size\":%lld,\"magic_hex\":\"%s\","
                 "\"magic_ascii\":\"%s\",\"hint\":\"%s\"}",
                 path_e, (long long)st.st_size, hex, asc, hint_e);
        http_json(sock, json);
        return 1;
    }

    return 0;
}

/* ── Locked Routes (Save Mount / Filesystem / DB / Injection) ─────── */
int savehub_ext_handle_locked(int sock, const char *method, const char *url,
                              const char *req, int req_len, char *iobuf) {
    (void)iobuf;

    if (pc_catalog_handle_locked(sock, method, url, req, req_len)) {
        return 1;
    }

    /* GET /api/diag_probe?idx=5&stage=N -> trace mount stages on /data scratch copy */
    if (strcmp(method, "GET") == 0 && strncmp(url, "/api/diag_probe", 15) == 0) {
        char idx_s[32] = {0}, stg_s[32] = {0};
        query_param(url, "idx", idx_s, sizeof(idx_s));
        query_param(url, "stage", stg_s, sizeof(stg_s));
        int idx = idx_s[0] ? atoi(idx_s) : -1;
        int stage = stg_s[0] ? atoi(stg_s) : 1;
        scan_saves();
        char report[8192];
        savehub_diag_probe(idx, stage, report, sizeof(report));
        http_json(sock, report);
        return 1;
    }

    /* GET /api/sysinfo */
    if (strcmp(method, "GET") == 0 && strcmp(url, "/api/sysinfo") == 0) {
        scan_saves();
        char uid_hex[16] = {0}, uname[32] = {0}, uname_e[128] = {0}, err_e[256] = {0};
        uint64_t aid = 0;
        const char *acc_err = NULL;
        int acc_ok = (current_psn_account(uid_hex, uname, &aid, &acc_err) == 0);
        json_escape(uname, uname_e, sizeof(uname_e));
        json_escape(acc_err ? acc_err : "", err_e, sizeof(err_e));

        int pfsmgr_ok = (access("/dev/pfsmgr", F_OK) == 0);
        int pfsctl_ok = (access("/dev/pfsctldev", F_OK) == 0 || access("/dev/pfsctl", F_OK) == 0);
        int shortcut_ok = app_db_has_title(SHORTCUT_TITLE_ID);
        int snap_count = count_snapshots_in(BACKUP_ROOT);

        char usb_json[128] = "[";
        int upos = 1, ufirst = 1;
        for (int u = 0; u < 8; u++) {
            char mp[32];
            snprintf(mp, sizeof(mp), "/mnt/usb%d", u);
            struct stat st;
            if (stat(mp, &st) == 0 && S_ISDIR(st.st_mode)) {
                DIR *ud = opendir(mp);
                if (ud) {
                    struct dirent *ue;
                    int has = 0;
                    while ((ue = readdir(ud))) {
                        if (ue->d_name[0] != '.') { has = 1; break; }
                    }
                    closedir(ud);
                    if (has) {
                        if (!ufirst) usb_json[upos++] = ',';
                        upos += snprintf(usb_json + upos, sizeof(usb_json) - (size_t)upos, "%d", u);
                        ufirst = 0;
                    }
                }
            }
        }
        snprintf(usb_json + upos, sizeof(usb_json) - (size_t)upos, "]");

        char json[1664];
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"version\":\"%s\",\"port\":%d,\"shortcut_installed\":%s,\"ppr_create\":%s,\"pfsmgr\":%s,\"pfsctl\":%s,"
                 "\"save_count\":%d,\"snapshot_count\":%d,\"usb\":%s,"
                 "\"account\":{\"ok\":%s,\"uid\":\"%s\",\"username\":\"%s\",\"account_id\":\"%016llX\",\"error\":\"%s\"}}",
                 GARLIC_VERSION, g_port, shortcut_ok ? "true" : "false", g_pprCreate ? "true" : "false",
                 pfsmgr_ok ? "true" : "false", pfsctl_ok ? "true" : "false",
                 g_save_count, snap_count, usb_json,
                 acc_ok ? "true" : "false", uid_hex, uname_e,
                 (unsigned long long)aid, err_e);
        http_json(sock, json);
        return 1;
    }

    /* GET /api/installed_titles */
    if (strcmp(method, "GET") == 0 && strcmp(url, "/api/installed_titles") == 0) {
        scan_saves();
        sqlite3 *db = NULL;
        if (sqlite3_open_v2("/system_data/priv/mms/app.db", &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
            if (db) sqlite3_close(db);
            http_json(sock, "{\"titles\":[]}");
            return 1;
        }
        size_t cap = 256 * 1024;
        char *json = malloc(cap);
        if (!json) { sqlite3_close(db); http_json(sock, "{\"error\":\"Out of memory\"}"); return 1; }
        int pos = snprintf(json, cap, "{\"titles\":[");
        int first = 1;
        sqlite3_stmt *stmt = NULL;
        const char *sql = "SELECT DISTINCT titleId, titleName FROM tbl_contentinfo "
                          "WHERE titleId IS NOT NULL AND titleName IS NOT NULL ORDER BY titleName";
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const char *tid = (const char *)sqlite3_column_text(stmt, 0);
                const char *tname = (const char *)sqlite3_column_text(stmt, 1);
                if (!tid || !tname) continue;
                int saves_for_title = 0;
                for (int i = 0; i < g_save_count; i++) {
                    if (strcmp(g_saves[i].title_id, tid) == 0 && !g_saves[i].is_usb)
                        saves_for_title++;
                }
                char tid_e[64], tname_e[512];
                json_escape(tid, tid_e, sizeof(tid_e));
                json_escape(tname, tname_e, sizeof(tname_e));
                if (pos + 700 >= (int)cap) break;
                if (!first) json[pos++] = ',';
                pos += snprintf(json + pos, cap - (size_t)pos,
                                "{\"title_id\":\"%s\",\"title_name\":\"%s\",\"save_count\":%d}",
                                tid_e, tname_e, saves_for_title);
                first = 0;
            }
            sqlite3_finalize(stmt);
        }
        sqlite3_close(db);
        snprintf(json + pos, cap - (size_t)pos, "]}");
        http_json(sock, json);
        free(json);
        return 1;
    }

    /* GET /api/inspect_slot?idx=N */
    if (strcmp(method, "GET") == 0 && strncmp(url, "/api/inspect_slot", 17) == 0) {
        char idx_s[16] = {0};
        query_param(url, "idx", idx_s, sizeof(idx_s));
        int idx = idx_s[0] ? atoi(idx_s) : -1;
        scan_saves();
        if (idx < 0 || idx >= g_save_count) {
            http_json(sock, "{\"error\":\"Invalid save index\"}");
            return 1;
        }
        if (g_mounted) unmount_save();
        if (mount_save(idx) < 0) {
            http_json(sock, "{\"error\":\"Failed to mount save slot\"}");
            return 1;
        }

        sfo_info_t sfo;
        memset(&sfo, 0, sizeof(sfo));
        if (ps5param_cached_for_mount(g_mount_point)) {
            parse_sfo_mem(ps5param_cache_data(), ps5param_cache_size(), &sfo);
        } else {
            char sfo_path[MAX_PATH_LEN];
            snprintf(sfo_path, sizeof(sfo_path), "%s/sce_sys/param.sfo", g_mount_point);
            uint8_t sbuf[0x8000];
            int sn = read_sfo_file(sfo_path, sbuf, sizeof(sbuf));
            if (sn > 0) parse_sfo_mem(sbuf, (size_t)sn, &sfo);
        }

        size_t cap = 128 * 1024;
        char *json = malloc(cap);
        if (!json) { unmount_save(); http_json(sock, "{\"error\":\"Out of memory\"}"); return 1; }
        char tid_e[64], dir_e[128], mt_e[256], fmt_e[16];
        json_escape(sfo.title_id[0] ? sfo.title_id : g_saves[idx].title_id, tid_e, sizeof(tid_e));
        json_escape(sfo.dir_name[0] ? sfo.dir_name : g_saves[idx].save_name, dir_e, sizeof(dir_e));
        json_escape(sfo.main_title, mt_e, sizeof(mt_e));
        json_escape(sfo.format, fmt_e, sizeof(fmt_e));

        int pos = snprintf(json, cap,
                           "{\"ok\":true,\"idx\":%d,\"title_id\":\"%s\",\"dir_name\":\"%s\","
                           "\"main_title\":\"%s\",\"format\":\"%s\",\"is_ps4\":%s,"
                           "\"account_id\":\"%016llX\",\"user_id\":\"%08x\","
                           "\"blocks\":%llu,\"system_blocks\":%llu,\"files\":[",
                           idx, tid_e, dir_e, mt_e, fmt_e,
                           g_saves[idx].is_ps4 ? "true" : "false",
                           (unsigned long long)sfo.account_id, sfo.user_id,
                           (unsigned long long)sfo.blocks, (unsigned long long)sfo.system_blocks);
        int first = 1;
        collect_inspect_files(g_mount_point, "", json, cap, &pos, &first, 0);
        snprintf(json + pos, cap - (size_t)pos, "]}");
        unmount_save();
        http_json(sock, json);
        free(json);
        return 1;
    }

    /* POST /api/snapshot?idx=N */
    if (strcmp(method, "POST") == 0 && strncmp(url, "/api/snapshot", 13) == 0) {
        char idx_s[16] = {0};
        query_param(url, "idx", idx_s, sizeof(idx_s));
        int idx = idx_s[0] ? atoi(idx_s) : -1;
        scan_saves();
        char snap_id[384] = {0}, err[256] = {0};
        if (create_snapshot_for_idx(idx, snap_id, sizeof(snap_id), err, sizeof(err)) < 0) {
            char err_e[512], json[640];
            json_escape(err, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"%s\"}", err_e);
            http_json(sock, json);
            return 1;
        }
        char id_e[768], json[896];
        json_escape(snap_id, id_e, sizeof(id_e));
        snprintf(json, sizeof(json), "{\"ok\":true,\"id\":\"%s\"}", id_e);
        http_json(sock, json);
        return 1;
    }

    /* POST /api/delete_slot?idx=N -> snapshots first, then removes save slot + savedata.db entry */
    if (strcmp(method, "POST") == 0 && strncmp(url, "/api/delete_slot", 16) == 0) {
        char idx_s[16] = {0};
        query_param(url, "idx", idx_s, sizeof(idx_s));
        int idx = idx_s[0] ? atoi(idx_s) : -1;
        scan_saves();
        char snap_id[384] = {0}, err[256] = {0};
        if (savehub_delete_slot_locked(idx, snap_id, sizeof(snap_id), err, sizeof(err)) < 0) {
            char err_e[512], json[640];
            json_escape(err, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"%s\"}", err_e);
            http_json(sock, json);
            return 1;
        }
        char id_e[768], json[896];
        json_escape(snap_id, id_e, sizeof(id_e));
        snprintf(json, sizeof(json), "{\"ok\":true,\"snapshot_id\":\"%s\"}", id_e);
        http_json(sock, json);
        return 1;
    }

    /* GET /api/snapshots */
    if (strcmp(method, "GET") == 0 && strcmp(url, "/api/snapshots") == 0) {
        size_t cap = 128 * 1024;
        char *json = malloc(cap);
        if (!json) { http_json(sock, "{\"error\":\"Out of memory\"}"); return 1; }
        int pos = snprintf(json, cap, "{\"snapshots\":[");
        int first = 1;
        collect_snapshot_json(BACKUP_ROOT, json, cap, &pos, &first);
        snprintf(json + pos, cap - (size_t)pos, "]}");
        http_json(sock, json);
        free(json);
        return 1;
    }

    /* POST /api/rollback?id=<snap_id> */
    if (strcmp(method, "POST") == 0 && strncmp(url, "/api/rollback", 13) == 0) {
        char snap_id[384] = {0};
        if (query_param(url, "id", snap_id, sizeof(snap_id)) < 0 || !is_safe_relpath(snap_id)) {
            http_json(sock, "{\"error\":\"Invalid snapshot id\"}");
            return 1;
        }
        char meta_path[MAX_PATH_LEN];
        snprintf(meta_path, sizeof(meta_path), "%s/%s/meta.json", BACKUP_ROOT, snap_id);
        FILE *f = fopen(meta_path, "r");
        if (!f) {
            http_json(sock, "{\"error\":\"Snapshot metadata not found\"}");
            return 1;
        }
        char meta[4096] = {0};
        size_t mn = fread(meta, 1, sizeof(meta) - 1, f);
        fclose(f);
        meta[mn] = 0;

        char orig_path[MAX_PATH_LEN] = {0}, sname[256] = {0};
        if (jstr(meta, "original_path", orig_path, sizeof(orig_path)) < 0 ||
            jstr(meta, "save_name", sname, sizeof(sname)) < 0) {
            http_json(sock, "{\"error\":\"Corrupt snapshot metadata\"}");
            return 1;
        }
        if (g_mounted) unmount_save();

        char src_img[MAX_PATH_LEN];
        snprintf(src_img, sizeof(src_img), "%s/%s/%s", BACKUP_ROOT, snap_id, sname);
        int64_t expected_sz = (int64_t)jint(meta, "size", 0);
        if (atomic_copy_verified(src_img, orig_path, expected_sz, 0644) < 0) {
            http_json(sock, "{\"error\":\"Snapshot verification or atomic restore failed; original file untouched\"}");
            return 1;
        }
        if (strncmp(sname, "sdimg_", 6) == 0) {
            char src_bin[MAX_PATH_LEN], dst_bin[MAX_PATH_LEN], dir[MAX_PATH_LEN];
            snprintf(dir, sizeof(dir), "%s", orig_path);
            char *sl = strrchr(dir, '/');
            if (sl) *(sl + 1) = 0;
            snprintf(src_bin, sizeof(src_bin), "%s/%s/%s.bin", BACKUP_ROOT, snap_id, sname + 6);
            snprintf(dst_bin, sizeof(dst_bin), "%s%s.bin", dir, sname + 6);
            if (access(src_bin, F_OK) == 0) atomic_copy_verified(src_bin, dst_bin, -1, 0644);
        }
        sync();
        notify("SaveHub: Rolled back %s", sname);
        http_json(sock, "{\"ok\":true}");
        return 1;
    }

    /* POST /api/inject_from_fs -> Transform & inject a PC save directly from USB/SSD on PS5 */
    if (strcmp(method, "POST") == 0 && strcmp(url, "/api/inject_from_fs") == 0) {
        char *body = NULL;
        size_t blen = 0;
        if (read_full_http_body(sock, req, req_len, &body, &blen, 64 * 1024) < 0) {
            http_json(sock, "{\"error\":\"Invalid request body\"}");
            return 1;
        }
        char src_path[MAX_PATH_LEN] = {0}, rel[512] = {0}, preset_s[64] = "raw";
        jstr(body, "src_path", src_path, sizeof(src_path));
        jstr(body, "rel", rel, sizeof(rel));
        jstr(body, "preset", preset_s, sizeof(preset_s));
        int idx = jint(body, "idx", -1);
        int strip = jint(body, "strip", 0);
        int prepend = jint(body, "prepend", 0);
        int pad_donor = jint(body, "pad_donor", 0);
        int do_backup = jint(body, "backup", 1);
        free(body);

        if (!is_safe_browse_path(src_path) || !is_safe_relpath(rel)) {
            http_json(sock, "{\"error\":\"Invalid source or target path\"}");
            return 1;
        }
        scan_saves();
        if (idx < 0 || idx >= g_save_count) {
            http_json(sock, "{\"error\":\"Invalid save index\"}");
            return 1;
        }

        uint8_t *in_buf = NULL;
        size_t in_len = 0;
        if (read_entire_file(src_path, 128u * 1024u * 1024u, &in_buf, &in_len) < 0) {
            http_json(sock, "{\"error\":\"Cannot read source file from USB/SSD\"}");
            return 1;
        }

        char snap_id[384] = {0}, err[256] = {0};
        if (do_backup && create_snapshot_for_idx(idx, snap_id, sizeof(snap_id), err, sizeof(err)) < 0) {
            free(in_buf);
            char err_e[512], json[640];
            json_escape(err, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"Snapshot failed: %s\"}", err_e);
            http_json(sock, json);
            return 1;
        }

        if (g_mounted) unmount_save();
        if (mount_save(idx) < 0) {
            free(in_buf);
            http_json(sock, "{\"error\":\"Failed to mount target PS5 save slot\"}");
            return 1;
        }

        uint8_t *donor_head = NULL;
        size_t donor_head_len = 0;
        size_t donor_size = 0;
        {
            char dpath[MAX_PATH_LEN];
            snprintf(dpath, sizeof(dpath), "%s/%s", g_mount_point, rel);
            struct stat dst;
            if (stat(dpath, &dst) == 0 && S_ISREG(dst.st_mode)) {
                donor_size = (size_t)dst.st_size;
                if (prepend > 0) {
                    donor_head = malloc((size_t)prepend);
                    if (donor_head) {
                        int dfd = open(dpath, O_RDONLY);
                        if (dfd >= 0) {
                            ssize_t rd = read(dfd, donor_head, (size_t)prepend);
                            donor_head_len = rd > 0 ? (size_t)rd : 0;
                            close(dfd);
                        }
                    }
                }
            }
        }

        uint8_t *out_buf = NULL;
        size_t out_len = 0;
        int tr = pc_transform_save(in_buf, in_len, pc_parse_preset(preset_s),
                                   strip > 0 ? (size_t)strip : 0,
                                   prepend > 0 ? (size_t)prepend : 0,
                                   donor_head, donor_head_len,
                                   (pad_donor && donor_size > 0) ? donor_size : 0,
                                   &out_buf, &out_len);
        free(donor_head);
        free(in_buf);
        if (tr < 0) {
            abort_mount_discard();
            http_json(sock, "{\"error\":\"PC save transform failed (file too small or OOM); original save untouched\"}");
            return 1;
        }

        int wr = write_mounted_file(g_mount_point, rel, out_buf, out_len, err, sizeof(err));
        free(out_buf);
        if (wr < 0) {
            abort_mount_discard();
            char err_e[512], json[640];
            json_escape(err, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"%s (original save untouched)\"}", err_e);
            http_json(sock, json);
            return 1;
        }
        if (unmount_save() < 0) {
            http_json(sock, "{\"error\":\"Unmount failed after injection\"}");
            return 1;
        }
        notify("SaveHub: Injected %s (%zu B)", rel, out_len);
        char rel_e[512], id_e[512], json[1280];
        json_escape(rel, rel_e, sizeof(rel_e));
        json_escape(snap_id, id_e, sizeof(id_e));
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"rel\":\"%s\",\"bytes\":%zu,\"snapshot_id\":\"%s\"}",
                 rel_e, out_len, id_e);
        http_json(sock, json);
        return 1;
    }

    /* POST /api/install_zip_from_fs -> install a .zip directly from USB/SSD on PS5 */
    if (strcmp(method, "POST") == 0 && strcmp(url, "/api/install_zip_from_fs") == 0) {
        char *body = NULL;
        size_t blen = 0;
        if (read_full_http_body(sock, req, req_len, &body, &blen, 64 * 1024) < 0) {
            http_json(sock, "{\"error\":\"Invalid request body\"}");
            return 1;
        }
        char src_path[MAX_PATH_LEN] = {0}, custom_dir[128] = {0};
        jstr(body, "src_path", src_path, sizeof(src_path));
        jstr(body, "custom_dir", custom_dir, sizeof(custom_dir));
        int idx = jint(body, "idx", -1);
        int new_slot = jint(body, "new_slot", 0);
        int do_backup = jint(body, "backup", 1);
        int keep_sfo = jint(body, "keep_sfo", 1);
        free(body);

        if (!is_safe_browse_path(src_path)) {
            http_json(sock, "{\"error\":\"Invalid ZIP path\"}");
            return 1;
        }
        scan_saves();
        if (idx < 0 || idx >= g_save_count) {
            http_json(sock, "{\"error\":\"Invalid save index\"}");
            return 1;
        }
        uint8_t *zbuf = NULL;
        size_t zlen = 0;
        if (read_entire_file(src_path, 128u * 1024u * 1024u, &zbuf, &zlen) < 0) {
            http_json(sock, "{\"error\":\"Cannot read ZIP from USB/SSD\"}");
            return 1;
        }
        handle_zip_install_common(sock, idx, new_slot, do_backup, keep_sfo, 0,
                                  custom_dir, "USB ZIP", zbuf, zlen);
        free(zbuf);
        return 1;
    }

    /* POST /api/inject_slot?idx=N&rel=<path>&backup=1 */
    if (strcmp(method, "POST") == 0 && strncmp(url, "/api/inject_slot", 16) == 0) {
        char idx_s[16] = {0}, rel[512] = {0}, backup_s[8] = "1";
        query_param(url, "idx", idx_s, sizeof(idx_s));
        query_param(url, "rel", rel, sizeof(rel));
        query_param(url, "backup", backup_s, sizeof(backup_s));
        int idx = idx_s[0] ? atoi(idx_s) : -1;
        int do_backup = (backup_s[0] != '0');

        if (!is_safe_relpath(rel)) {
            http_json(sock, "{\"error\":\"Invalid target relative path\"}");
            return 1;
        }
        char *body = NULL;
        size_t blen = 0;
        if (read_full_http_body(sock, req, req_len, &body, &blen, 256u * 1024u * 1024u) < 0) {
            http_json(sock, "{\"error\":\"Invalid upload body\"}");
            return 1;
        }
        scan_saves();
        if (idx < 0 || idx >= g_save_count) {
            free(body);
            http_json(sock, "{\"error\":\"Invalid save index\"}");
            return 1;
        }

        char snap_id[384] = {0}, err[256] = {0};
        if (do_backup && create_snapshot_for_idx(idx, snap_id, sizeof(snap_id), err, sizeof(err)) < 0) {
            free(body);
            char err_e[512], json[640];
            json_escape(err, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"Snapshot failed: %s\"}", err_e);
            http_json(sock, json);
            return 1;
        }
        if (g_mounted) unmount_save();
        if (mount_save(idx) < 0) {
            free(body);
            http_json(sock, "{\"error\":\"Failed to mount target save slot\"}");
            return 1;
        }

        int wr = write_mounted_file(g_mount_point, rel, (const uint8_t *)body, blen, err, sizeof(err));
        free(body);
        if (wr < 0) {
            abort_mount_discard();
            char err_e[512], json[640];
            json_escape(err, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"%s (original save untouched)\"}", err_e);
            http_json(sock, json);
            return 1;
        }
        if (unmount_save() < 0) {
            http_json(sock, "{\"error\":\"Save unmount failed after injection\"}");
            return 1;
        }
        notify("SaveHub: Injected %s (%zu B)", rel, blen);
        char rel_e[512], id_e[512], json[1280];
        json_escape(rel, rel_e, sizeof(rel_e));
        json_escape(snap_id, id_e, sizeof(id_e));
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"rel\":\"%s\",\"bytes\":%zu,\"snapshot_id\":\"%s\"}",
                 rel_e, blen, id_e);
        http_json(sock, json);
        return 1;
    }

    /* POST /api/inject_zip?idx=N&backup=1&keep_sfo=1 */
    if (strcmp(method, "POST") == 0 && strncmp(url, "/api/inject_zip", 15) == 0) {
        char idx_s[16] = {0}, backup_s[8] = "1", keep_s[8] = "1";
        query_param(url, "idx", idx_s, sizeof(idx_s));
        query_param(url, "backup", backup_s, sizeof(backup_s));
        query_param(url, "keep_sfo", keep_s, sizeof(keep_s));
        int idx = idx_s[0] ? atoi(idx_s) : -1;
        int do_backup = (backup_s[0] != '0');
        int keep_sfo = (keep_s[0] != '0');

        char *body = NULL;
        size_t blen = 0;
        if (read_full_http_body(sock, req, req_len, &body, &blen, 256u * 1024u * 1024u) < 0) {
            http_json(sock, "{\"error\":\"Invalid ZIP upload body\"}");
            return 1;
        }
        scan_saves();
        if (idx < 0 || idx >= g_save_count) {
            free(body);
            http_json(sock, "{\"error\":\"Invalid save index\"}");
            return 1;
        }

        char snap_id[384] = {0}, err[256] = {0};
        if (do_backup && create_snapshot_for_idx(idx, snap_id, sizeof(snap_id), err, sizeof(err)) < 0) {
            free(body);
            char err_e[512], json[640];
            json_escape(err, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"Snapshot failed: %s\"}", err_e);
            http_json(sock, json);
            return 1;
        }
        if (g_mounted) unmount_save();
        if (mount_save(idx) < 0) {
            free(body);
            http_json(sock, "{\"error\":\"Failed to mount target save slot\"}");
            return 1;
        }

        int injected = 0;
        int ir = inject_zip_into_mount(g_mount_point, (const uint8_t *)body, blen,
                                       keep_sfo, &injected, err, sizeof(err));
        free(body);
        if (ir < 0 || injected == 0) {
            abort_mount_discard();
            char err_e[512], json[640];
            json_escape(injected == 0 && ir == 0 ? "ZIP contained no writable save payload files" : err, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"%s (original save untouched)\"}", err_e);
            http_json(sock, json);
            return 1;
        }
        if (unmount_save() < 0) {
            http_json(sock, "{\"error\":\"Save unmount failed after ZIP injection\"}");
            return 1;
        }
        notify("SaveHub: Installed %d files into slot", injected);
        char id_e[512], json[768];
        json_escape(snap_id, id_e, sizeof(id_e));
        snprintf(json, sizeof(json), "{\"ok\":true,\"files\":%d,\"snapshot_id\":\"%s\"}",
                 injected, id_e);
        http_json(sock, json);
        return 1;
    }

    /* POST /api/garlic_install -> PS5 downloads directly from garlicsaves.com/savedb/<id>/download */
    if (strcmp(method, "POST") == 0 && strcmp(url, "/api/garlic_install") == 0) {
        char *body = NULL;
        size_t blen = 0;
        if (read_full_http_body(sock, req, req_len, &body, &blen, 16 * 1024) < 0) {
            http_json(sock, "{\"error\":\"Invalid request body\"}");
            return 1;
        }
        char custom_dir[128] = {0};
        jstr(body, "custom_dir", custom_dir, sizeof(custom_dir));
        int entry_id = jint(body, "entry_id", 0);
        int idx = jint(body, "target_idx", -1);
        int new_slot = jint(body, "new_slot", 0);
        int do_backup = jint(body, "backup", 1);
        int keep_sfo = jint(body, "keep_sfo", 1);
        free(body);

        if (entry_id <= 0) {
            http_json(sock, "{\"error\":\"Invalid GarlicSaves entry_id\"}");
            return 1;
        }
        scan_saves();
        if (idx < 0 || idx >= g_save_count) {
            http_json(sock, "{\"error\":\"Select a target/donor save slot on the PS5 first\"}");
            return 1;
        }

        char dl_url[256];
        snprintf(dl_url, sizeof(dl_url), "https://garlicsaves.com/savedb/%d/download", entry_id);
        savehub_trace(60, "garlic_install: start entry_id=%d idx=%d new_slot=%d keep_sfo=%d",
                      entry_id, idx, new_slot, keep_sfo);

        savehub_http_resp_t resp;
        if (savehub_http_request_ex("GET", dl_url, NULL, NULL, 0,
                                    128u * 1024u * 1024u, 1, &resp) < 0) {
            savehub_trace(40, "garlic_install: download failed: %s", resp.error);
            char err_e[512], json[640];
            json_escape(resp.error, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"Download failed: %s\"}", err_e);
            savehub_http_free(&resp);
            http_json(sock, json);
            return 1;
        }
        savehub_trace(60, "garlic_install: downloaded status=%d bytes=%zu", resp.status_code, resp.body_len);
        if (resp.status_code != 200 || resp.body_len < 22 ||
            resp.body[0] != 0x50 || resp.body[1] != 0x4b) {
            savehub_http_free(&resp);
            http_json(sock, "{\"error\":\"GarlicSaves returned non-ZIP response (check your GarlicSaves sign-in in Settings)\",\"auth_required\":true}");
            return 1;
        }
        char label[64];
        snprintf(label, sizeof(label), "GarlicSave #%d", entry_id);
        handle_zip_install_common(sock, idx, new_slot, do_backup, keep_sfo, entry_id,
                                  custom_dir, label, resp.body, resp.body_len);
        savehub_http_free(&resp);
        return 1;
    }

    /* POST /api/remote_install -> PS5 downloads any remote ZIP via sceHttp2 and installs */
    if (strcmp(method, "POST") == 0 && strcmp(url, "/api/remote_install") == 0) {
        char *body = NULL;
        size_t blen = 0;
        if (read_full_http_body(sock, req, req_len, &body, &blen, 64 * 1024) < 0) {
            http_json(sock, "{\"error\":\"Invalid request body\"}");
            return 1;
        }
        char target_url[2048] = {0}, headers[2048] = {0}, custom_dir[128] = {0};
        if (jstr(body, "url", target_url, sizeof(target_url)) < 0) {
            free(body);
            http_json(sock, "{\"error\":\"Missing url\"}");
            return 1;
        }
        jstr(body, "headers", headers, sizeof(headers));
        jstr(body, "custom_dir", custom_dir, sizeof(custom_dir));
        int idx = jint(body, "target_idx", -1);
        int new_slot = jint(body, "new_slot", 0);
        int do_backup = jint(body, "backup", 1);
        int keep_sfo = jint(body, "keep_sfo", 1);
        free(body);

        scan_saves();
        if (idx < 0 || idx >= g_save_count) {
            http_json(sock, "{\"error\":\"Select a target/donor save slot on the PS5 first\"}");
            return 1;
        }

        savehub_http_resp_t resp;
        if (savehub_http_request("GET", target_url, headers, NULL, 0,
                                 128u * 1024u * 1024u, &resp) < 0) {
            char err_e[512], json[640];
            json_escape(resp.error, err_e, sizeof(err_e));
            snprintf(json, sizeof(json), "{\"error\":\"Download failed: %s\"}", err_e);
            http_json(sock, json);
            savehub_http_free(&resp);
            return 1;
        }
        if (resp.status_code != 200 || resp.body_len < 22) {
            char json[256];
            snprintf(json, sizeof(json), "{\"error\":\"Remote server returned HTTP %d (%zu bytes)\"}",
                     resp.status_code, resp.body_len);
            http_json(sock, json);
            savehub_http_free(&resp);
            return 1;
        }
        handle_zip_install_common(sock, idx, new_slot, do_backup, keep_sfo, 0,
                                  custom_dir, "URL ZIP", resp.body, resp.body_len);
        savehub_http_free(&resp);
        return 1;
    }

    return 0;
}
