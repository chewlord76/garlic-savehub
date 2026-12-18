#include "pc_archive.h"
#include "miniz_tinfl.h"

#include "7z.h"
#include "7zAlloc.h"
#include "7zBuf.h"
#include "7zCrc.h"
#include "7zTypes.h"

#define DMC_UNRAR_HEADER_FILE_ONLY
#include "dmc_unrar.c"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define PC_ARC_MAX_FILES 128
#define PC_ARC_MAX_FILE_BYTES (64ULL * 1024ULL * 1024ULL)
#define PC_ARC_MAX_TOTAL_BYTES (128ULL * 1024ULL * 1024ULL)

static pthread_once_t g_crc_once = PTHREAD_ONCE_INIT;
static void init_7z_crc_once(void) {
    CrcGenerateTable();
}

static void mkdir_p(const char *path) {
    char tmp[1024];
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

static int sanitize_rel_path(const char *raw, char *out, size_t cap) {
    if (!raw || !out || !cap) return -1;
    char tmp[512];
    size_t n = 0;
    for (const char *p = raw; *p && n + 1 < sizeof(tmp); p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20) return -1;
        tmp[n++] = (c == '\\') ? '/' : (char)c;
    }
    tmp[n] = 0;

    /* Strip leading slashes and "./" */
    const char *s = tmp;
    while (*s == '/') s++;
    while (strncmp(s, "./", 2) == 0) s += 2;
    if (!*s) return -1;

    /* Reject ".." path components and trailing slash */
    size_t slen = strlen(s);
    if (s[slen - 1] == '/') return -1;
    for (const char *p = s; *p;) {
        const char *sl = strchr(p, '/');
        size_t seg = sl ? (size_t)(sl - p) : strlen(p);
        if (seg == 0 || (seg == 1 && p[0] == '.') || (seg == 2 && p[0] == '.' && p[1] == '.'))
            return -1;
        if (!sl) break;
        p = sl + 1;
    }

    /* Skip OS metadata clutter & website shortcut links */
    if (strncmp(s, "__MACOSX/", 9) == 0) return 1;
    const char *base = strrchr(s, '/');
    base = base ? base + 1 : s;
    if (strcmp(base, ".DS_Store") == 0 || strcasecmp(base, "Thumbs.db") == 0) return 1;
    size_t blen = strlen(base);
    if ((blen > 4 && strcasecmp(base + blen - 4, ".url") == 0) ||
        (blen > 4 && strcasecmp(base + blen - 4, ".lnk") == 0)) return 1;

    if (strlen(s) >= cap) return -1;
    snprintf(out, cap, "%s", s);
    return 0;
}

static int write_extracted_file(const char *dest_dir, const char *rel,
                                const uint8_t *buf, size_t len,
                                char *err, size_t err_sz) {
    char full[1024];
    if (snprintf(full, sizeof(full), "%s/%s", dest_dir, rel) >= (int)sizeof(full)) {
        snprintf(err, err_sz, "Extracted path too long");
        return -1;
    }
    char parent[1024];
    snprintf(parent, sizeof(parent), "%s", full);
    char *sl = strrchr(parent, '/');
    if (sl) {
        *sl = 0;
        mkdir_p(parent);
    }

    int fd = open(full, O_CREAT | O_WRONLY | O_TRUNC, 0666);
    if (fd < 0) {
        snprintf(err, err_sz, "Failed creating %s (%s)", rel, strerror(errno));
        return -1;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            int se = errno;
            close(fd);
            snprintf(err, err_sz, "Write failed on %s (%s)", rel, strerror(se));
            return -1;
        }
        off += (size_t)w;
    }
    close(fd);
    return 0;
}

/* ── 7z In-Memory Extraction (Public Domain LZMA SDK) ─────────────── */
typedef struct {
    ISeekInStream vt;
    const uint8_t *data;
    size_t len;
    size_t pos;
} mem_seek_stream_t;

static SRes mem_seek_read(ISeekInStreamPtr pp, void *buf, size_t *size) {
    Z7_CONTAINER_FROM_VTBL_TO_DECL_VAR_pp_vt_p(mem_seek_stream_t)
    size_t rem = p->pos < p->len ? p->len - p->pos : 0;
    size_t want = *size;
    if (want > rem) want = rem;
    if (want > 0) {
        memcpy(buf, p->data + p->pos, want);
        p->pos += want;
    }
    *size = want;
    return SZ_OK;
}

static SRes mem_seek_seek(ISeekInStreamPtr pp, Int64 *pos, ESzSeek origin) {
    Z7_CONTAINER_FROM_VTBL_TO_DECL_VAR_pp_vt_p(mem_seek_stream_t)
    Int64 np = 0;
    if (origin == SZ_SEEK_SET) np = *pos;
    else if (origin == SZ_SEEK_CUR) np = (Int64)p->pos + *pos;
    else if (origin == SZ_SEEK_END) np = (Int64)p->len + *pos;
    else return SZ_ERROR_PARAM;
    if (np < 0 || (uint64_t)np > p->len) return SZ_ERROR_PARAM;
    p->pos = (size_t)np;
    *pos = np;
    return SZ_OK;
}

static int utf16le_to_utf8(const UInt16 *src, char *dst, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; src[i] != 0; i++) {
        uint32_t cp = src[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && src[i + 1] >= 0xDC00 && src[i + 1] <= 0xDFFF) {
            cp = 0x10000 + (((cp - 0xD800) << 10) | (src[i + 1] - 0xDC00));
            i++;
        }
        if (cp < 0x80) {
            if (o + 1 >= cap) return -1;
            dst[o++] = (char)cp;
        } else if (cp < 0x800) {
            if (o + 2 >= cap) return -1;
            dst[o++] = (char)(0xC0 | (cp >> 6));
            dst[o++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            if (o + 3 >= cap) return -1;
            dst[o++] = (char)(0xE0 | (cp >> 12));
            dst[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            dst[o++] = (char)(0x80 | (cp & 0x3F));
        } else {
            if (o + 4 >= cap) return -1;
            dst[o++] = (char)(0xF0 | (cp >> 18));
            dst[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            dst[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            dst[o++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    dst[o] = 0;
    return 0;
}

static int extract_7z(const uint8_t *data, size_t len, const char *dest_dir,
                      int *out_files, uint64_t *out_bytes, char *err, size_t err_sz) {
    pthread_once(&g_crc_once, init_7z_crc_once);
    static const ISzAlloc alloc_impl = { SzAlloc, SzFree };

    mem_seek_stream_t mem_stream;
    mem_stream.vt.Read = mem_seek_read;
    mem_stream.vt.Seek = mem_seek_seek;
    mem_stream.data = data;
    mem_stream.len = len;
    mem_stream.pos = 0;

    Byte look_buf[16384];
    CLookToRead2 look;
    LookToRead2_CreateVTable(&look, False);
    look.realStream = &mem_stream.vt;
    look.buf = look_buf;
    look.bufSize = sizeof(look_buf);
    LookToRead2_INIT(&look);

    CSzArEx db;
    SzArEx_Init(&db);
    SRes res = SzArEx_Open(&db, &look.vt, &alloc_impl, &alloc_impl);
    if (res != SZ_OK) {
        SzArEx_Free(&db, &alloc_impl);
        snprintf(err, err_sz, "7z open failed (code %d)", res);
        return -1;
    }

    UInt32 block_index = 0xFFFFFFFFu;
    Byte *out_buf = NULL;
    size_t out_buf_sz = 0;
    int files = 0;
    uint64_t total = 0;

    for (UInt32 i = 0; i < db.NumFiles; i++) {
        if (SzArEx_IsDir(&db, i)) continue;
        UInt64 fsz = SzArEx_GetFileSize(&db, i);
        if (fsz > PC_ARC_MAX_FILE_BYTES || total + fsz > PC_ARC_MAX_TOTAL_BYTES) {
            IAlloc_Free(&alloc_impl, out_buf);
            SzArEx_Free(&db, &alloc_impl);
            snprintf(err, err_sz, "7z archive exceeds extraction size limit");
            return -1;
        }

        size_t n16 = SzArEx_GetFileNameUtf16(&db, i, NULL);
        if (n16 == 0 || n16 > 512) continue;
        UInt16 *u16 = malloc(n16 * sizeof(UInt16));
        if (!u16) {
            IAlloc_Free(&alloc_impl, out_buf);
            SzArEx_Free(&db, &alloc_impl);
            snprintf(err, err_sz, "Out of memory");
            return -1;
        }
        SzArEx_GetFileNameUtf16(&db, i, u16);
        char utf8[512];
        int cr = utf16le_to_utf8(u16, utf8, sizeof(utf8));
        free(u16);
        if (cr < 0) continue;

        char rel[512];
        int sr = sanitize_rel_path(utf8, rel, sizeof(rel));
        if (sr != 0) continue;

        if (files >= PC_ARC_MAX_FILES) {
            IAlloc_Free(&alloc_impl, out_buf);
            SzArEx_Free(&db, &alloc_impl);
            snprintf(err, err_sz, "7z archive has too many files (>%d)", PC_ARC_MAX_FILES);
            return -1;
        }

        size_t offset = 0, out_size = 0;
        res = SzArEx_Extract(&db, &look.vt, i, &block_index, &out_buf, &out_buf_sz,
                             &offset, &out_size, &alloc_impl, &alloc_impl);
        if (res != SZ_OK) {
            IAlloc_Free(&alloc_impl, out_buf);
            SzArEx_Free(&db, &alloc_impl);
            snprintf(err, err_sz, "7z extract failed on %s (code %d)", rel, res);
            return -1;
        }

        if (write_extracted_file(dest_dir, rel, out_buf + offset, out_size, err, err_sz) < 0) {
            IAlloc_Free(&alloc_impl, out_buf);
            SzArEx_Free(&db, &alloc_impl);
            return -1;
        }
        files++;
        total += out_size;
    }

    IAlloc_Free(&alloc_impl, out_buf);
    SzArEx_Free(&db, &alloc_impl);
    if (files == 0) {
        snprintf(err, err_sz, "7z archive contained no extractable files");
        return -1;
    }
    *out_files = files;
    *out_bytes = total;
    return 0;
}

/* ── ZIP In-Memory Extraction (miniz_tinfl) ───────────────────────── */
static uint16_t rd16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int extract_zip(const uint8_t *zip_data, size_t zip_len, const char *dest_dir,
                       int *out_files, uint64_t *out_bytes, char *err, size_t err_sz) {
    if (zip_len < 22) {
        snprintf(err, err_sz, "ZIP too small");
        return -1;
    }
    size_t eocd = 0;
    int found = 0;
    size_t min_off = zip_len > 65560 ? zip_len - 65560 : 0;
    for (size_t i = zip_len - 22; i + 1 > min_off; i--) {
        if (zip_data[i] == 0x50 && zip_data[i + 1] == 0x4b &&
            zip_data[i + 2] == 0x05 && zip_data[i + 3] == 0x06) {
            eocd = i;
            found = 1;
            break;
        }
        if (i == 0) break;
    }
    if (!found) {
        snprintf(err, err_sz, "ZIP EOCD header not found");
        return -1;
    }

    uint32_t cd_size = rd32(zip_data + eocd + 12);
    uint32_t cd_off = rd32(zip_data + eocd + 16);
    if ((uint64_t)cd_off + cd_size > zip_len) {
        snprintf(err, err_sz, "Corrupt ZIP central directory");
        return -1;
    }

    int files = 0;
    uint64_t total = 0;
    size_t cur = cd_off;
    while (cur + 46 <= zip_len && cur < (size_t)cd_off + cd_size) {
        if (rd32(zip_data + cur) != 0x02014b50u) break;
        uint16_t method = rd16(zip_data + cur + 10);
        uint32_t csize = rd32(zip_data + cur + 20);
        uint32_t usize = rd32(zip_data + cur + 24);
        uint16_t nlen = rd16(zip_data + cur + 28);
        uint16_t xlen = rd16(zip_data + cur + 30);
        uint16_t clen = rd16(zip_data + cur + 32);
        uint32_t lhoff = rd32(zip_data + cur + 42);
        if (cur + 46 + nlen + xlen + clen > zip_len) break;

        char raw_name[512];
        size_t copy_n = nlen < sizeof(raw_name) - 1 ? nlen : sizeof(raw_name) - 1;
        memcpy(raw_name, zip_data + cur + 46, copy_n);
        raw_name[copy_n] = 0;
        cur += 46 + nlen + xlen + clen;

        if (copy_n == 0 || raw_name[copy_n - 1] == '/') continue;
        char rel[512];
        if (sanitize_rel_path(raw_name, rel, sizeof(rel)) != 0) continue;
        if (files >= PC_ARC_MAX_FILES) {
            snprintf(err, err_sz, "ZIP exceeds max files (%d)", PC_ARC_MAX_FILES);
            return -1;
        }
        if ((uint64_t)usize > PC_ARC_MAX_FILE_BYTES || total + usize > PC_ARC_MAX_TOTAL_BYTES) {
            snprintf(err, err_sz, "ZIP entry %s exceeds size limit", rel);
            return -1;
        }
        if (lhoff + 30 > zip_len || rd32(zip_data + lhoff) != 0x04034b50u) {
            snprintf(err, err_sz, "Corrupt ZIP local header for %s", rel);
            return -1;
        }
        uint16_t lh_nlen = rd16(zip_data + lhoff + 26);
        uint16_t lh_xlen = rd16(zip_data + lhoff + 28);
        size_t data_off = (size_t)lhoff + 30 + lh_nlen + lh_xlen;
        if (data_off + csize > zip_len) {
            snprintf(err, err_sz, "Truncated ZIP entry %s", rel);
            return -1;
        }

        const uint8_t *wptr = zip_data + data_off;
        size_t wlen = csize;
        uint8_t *decomp = NULL;
        if (method == 8) {
            decomp = malloc(usize ? usize : 1);
            if (!decomp) {
                snprintf(err, err_sz, "Out of memory extracting %s", rel);
                return -1;
            }
            size_t out_n = tinfl_decompress_mem_to_mem(decomp, usize, zip_data + data_off, csize, 0);
            if (out_n == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED) {
                free(decomp);
                snprintf(err, err_sz, "Deflate decompression failed on %s", rel);
                return -1;
            }
            wptr = decomp;
            wlen = out_n;
        } else if (method != 0) {
            snprintf(err, err_sz, "Unsupported ZIP compression %u on %s", method, rel);
            return -1;
        }

        int wr = write_extracted_file(dest_dir, rel, wptr, wlen, err, err_sz);
        free(decomp);
        if (wr < 0) return -1;
        files++;
        total += wlen;
    }

    if (files == 0) {
        snprintf(err, err_sz, "ZIP contained no extractable files");
        return -1;
    }
    *out_files = files;
    *out_bytes = total;
    return 0;
}

/* ── RAR4 / RAR5 In-Memory Extraction (dmc_unrar) ─────────────────── */
static int extract_rar(const uint8_t *data, size_t len, const char *dest_dir,
                       int *out_files, uint64_t *out_bytes, char *err, size_t err_sz) {
    dmc_unrar_archive ar;
    dmc_unrar_return rc = dmc_unrar_archive_init(&ar);
    if (rc != DMC_UNRAR_OK) {
        snprintf(err, err_sz, "RAR init failed: %s", dmc_unrar_strerror(rc));
        return -1;
    }
    rc = dmc_unrar_archive_open_mem(&ar, data, (dmc_unrar_size_t)len);
    if (rc != DMC_UNRAR_OK) {
        dmc_unrar_archive_close(&ar);
        snprintf(err, err_sz, "RAR open failed: %s", dmc_unrar_strerror(rc));
        return -1;
    }

    dmc_unrar_size_t count = dmc_unrar_get_file_count(&ar);
    int files = 0;
    uint64_t total = 0;

    for (dmc_unrar_size_t i = 0; i < count; i++) {
        if (dmc_unrar_file_is_directory(&ar, i)) continue;
        const dmc_unrar_file *st = dmc_unrar_get_file_stat(&ar, i);
        if (!st) continue;
        if (st->uncompressed_size > PC_ARC_MAX_FILE_BYTES ||
            total + st->uncompressed_size > PC_ARC_MAX_TOTAL_BYTES) {
            dmc_unrar_archive_close(&ar);
            snprintf(err, err_sz, "RAR archive exceeds extraction size limit");
            return -1;
        }

        char raw_name[512];
        dmc_unrar_size_t fn_len = dmc_unrar_get_filename(&ar, i, raw_name, sizeof(raw_name));
        if (fn_len == 0 || fn_len >= sizeof(raw_name)) continue;

        char rel[512];
        if (sanitize_rel_path(raw_name, rel, sizeof(rel)) != 0) continue;
        if (files >= PC_ARC_MAX_FILES) {
            dmc_unrar_archive_close(&ar);
            snprintf(err, err_sz, "RAR exceeds max files (%d)", PC_ARC_MAX_FILES);
            return -1;
        }

        dmc_unrar_return sup = dmc_unrar_file_is_supported(&ar, i);
        if (sup != DMC_UNRAR_OK) {
            dmc_unrar_archive_close(&ar);
            snprintf(err, err_sz, "Unsupported RAR entry %s: %s", rel, dmc_unrar_strerror(sup));
            return -1;
        }

        void *out_buf = NULL;
        dmc_unrar_size_t out_sz = 0;
        rc = dmc_unrar_extract_file_to_heap(&ar, i, &out_buf, &out_sz, true);
        if (rc != DMC_UNRAR_OK) {
            free(out_buf);
            dmc_unrar_archive_close(&ar);
            snprintf(err, err_sz, "RAR extract failed on %s: %s", rel, dmc_unrar_strerror(rc));
            return -1;
        }

        int wr = write_extracted_file(dest_dir, rel, (const uint8_t *)out_buf, (size_t)out_sz, err, err_sz);
        free(out_buf);
        if (wr < 0) {
            dmc_unrar_archive_close(&ar);
            return -1;
        }
        files++;
        total += (uint64_t)out_sz;
    }

    dmc_unrar_archive_close(&ar);
    if (files == 0) {
        snprintf(err, err_sz, "RAR archive contained no extractable files");
        return -1;
    }
    *out_files = files;
    *out_bytes = total;
    return 0;
}

int pc_archive_extract_to_dir(const uint8_t *data, size_t len,
                              const char *dest_dir,
                              const char *fallback_name,
                              char *fmt_out, size_t fmt_sz,
                              int *out_files, uint64_t *out_bytes,
                              char *err, size_t err_sz) {
    if (!data || len == 0 || !dest_dir || !dest_dir[0]) {
        if (err && err_sz) snprintf(err, err_sz, "Empty archive or destination");
        return -1;
    }
    if (out_files) *out_files = 0;
    if (out_bytes) *out_bytes = 0;
    if (err && err_sz) err[0] = 0;
    mkdir_p(dest_dir);

    int files = 0;
    uint64_t bytes = 0;

    if (len >= 6 && memcmp(data, "\x37\x7A\xBC\xAF\x27\x1C", 6) == 0) {
        if (fmt_out && fmt_sz) snprintf(fmt_out, fmt_sz, "7z");
        if (extract_7z(data, len, dest_dir, &files, &bytes, err, err_sz) < 0) return -1;
    } else if (len >= 4 && data[0] == 0x50 && data[1] == 0x4b &&
               (data[2] == 0x03 || data[2] == 0x05)) {
        if (fmt_out && fmt_sz) snprintf(fmt_out, fmt_sz, "zip");
        if (extract_zip(data, len, dest_dir, &files, &bytes, err, err_sz) < 0) return -1;
    } else if (len >= 7 && memcmp(data, "Rar!\x1A\x07", 6) == 0) {
        if (fmt_out && fmt_sz) snprintf(fmt_out, fmt_sz, "rar");
        if (extract_rar(data, len, dest_dir, &files, &bytes, err, err_sz) < 0) return -1;
    } else {
        /* Reject HTML error pages masquerading as downloads */
        if (len >= 12 && (strncasecmp((const char *)data, "<!DOCTYPE", 9) == 0 ||
                          strncasecmp((const char *)data, "<html", 5) == 0)) {
            if (err && err_sz) snprintf(err, err_sz, "Server returned an HTML page instead of a save file");
            return -1;
        }
        char rel[256] = "pc_save.sav";
        if (fallback_name && fallback_name[0]) {
            const char *b = strrchr(fallback_name, '/');
            b = b ? b + 1 : fallback_name;
            char clean[256];
            if (sanitize_rel_path(b, clean, sizeof(clean)) == 0) {
                snprintf(rel, sizeof(rel), "%s", clean);
            }
        }
        if (fmt_out && fmt_sz) snprintf(fmt_out, fmt_sz, "raw");
        if (write_extracted_file(dest_dir, rel, data, len, err, err_sz) < 0) return -1;
        files = 1;
        bytes = (uint64_t)len;
    }

    if (out_files) *out_files = files;
    if (out_bytes) *out_bytes = bytes;
    return 0;
}
