#include "pc_convert.h"
#include "bearssl_block.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

typedef enum {
    MAG_UNKNOWN = 0,
    MAG_RMDB,
    MAG_GVAS,
    MAG_GVAS_EMBEDDED,
    MAG_PBZS,
    MAG_ASAV,
    MAG_JSAV,
    MAG_BND4,
    MAG_LSPK,
    MAG_RE_DSSS,
    MAG_CDPR_CSAV,
    MAG_GTAV_PC,
    MAG_GTAV_PS,
    MAG_GTAV_ENH_PC,
    MAG_GTAV_ENH_PS5,
    MAG_GTAV_LEGACY_ENC,
    MAG_RDR2_PC,
    MAG_RDR2_PS,
    MAG_JSON,
    MAG_XML,
    MAG_SQLITE,
    MAG_ZLIB,
    MAG_GZIP,
    MAG_HTML,
    MAG_ARCHIVE
} pc_magic_kind_t;

#define GTAV_PC_HDR_SIZE    0x108u
#define GTAV_PS5_HDR_SIZE   0x114u
#define GTAV_CHKS_SIZE      0x14u
#define GTAV_MEMORY_SIZE    0x100000u
#define GTAV_TITLE_SEED     0x009DBEE6u
#define GTAV_CHKS_SEED      0x3FAC7125u

static const uint8_t GTAV_PC_KEY[32] = {
    0x46, 0xed, 0x8d, 0x3f, 0x94, 0x35, 0xe4, 0xec,
    0x12, 0x2c, 0xb2, 0xe2, 0xaf, 0x97, 0xc5, 0x7e,
    0x4c, 0x5a, 0x8c, 0x30, 0x92, 0xc7, 0x84, 0x4e,
    0x11, 0xc6, 0x86, 0xff, 0x41, 0xdf, 0x41, 0x0f
};

static const uint8_t GTAV_PS5_KEY[32] = {
    0x16, 0x85, 0xff, 0xa3, 0x8d, 0x01, 0x0f, 0x0d,
    0xfe, 0x66, 0x1c, 0xf9, 0xb5, 0x57, 0x2c, 0x50,
    0x0d, 0x80, 0x26, 0x48, 0xdb, 0x37, 0xb9, 0xed,
    0x0f, 0x48, 0xc5, 0x73, 0x42, 0xc0, 0x22, 0xf5
};

static uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFF);
    p[1] = (uint8_t)((v >> 16) & 0xFF);
    p[2] = (uint8_t)((v >> 8) & 0xFF);
    p[3] = (uint8_t)(v & 0xFF);
}

static void wr_le64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (i * 8)) & 0xFF);
}

static uint32_t gtav_joaat(const uint8_t *data, size_t len, uint32_t seed) {
    uint32_t h = seed;
    for (size_t i = 0; i < len; i++) {
        h += (uint32_t)(int32_t)(int8_t)data[i];
        h += (h << 10);
        h ^= (h >> 6);
    }
    h += (h << 3);
    h ^= (h >> 11);
    h += (h << 15);
    return h;
}

static void aes256_ecb_crypt(const uint8_t key[32], int decrypt, uint8_t *buf, size_t len) {
    uint8_t iv[16];
    if (decrypt) {
        br_aes_big_cbcdec_keys ctx;
        br_aes_big_cbcdec_init(&ctx, key, 32);
        for (size_t off = 0; off + 16 <= len; off += 16) {
            memset(iv, 0, sizeof(iv));
            br_aes_big_cbcdec_run(&ctx, iv, buf + off, 16);
        }
    } else {
        br_aes_big_cbcenc_keys ctx;
        br_aes_big_cbcenc_init(&ctx, key, 32);
        for (size_t off = 0; off + 16 <= len; off += 16) {
            memset(iv, 0, sizeof(iv));
            br_aes_big_cbcenc_run(&ctx, iv, buf + off, 16);
        }
    }
}

static int gtav_check_title_hash(const uint8_t *buf, size_t len) {
    if (!buf || len < GTAV_PS5_HDR_SIZE) return 0;
    return rd_be32(buf + 0x104) == gtav_joaat(buf + 0x004, 0x100, GTAV_TITLE_SEED);
}

static int find_embedded_gvas_offset(const uint8_t *buf, size_t len) {
    if (!buf || len < 8) return -1;
    if (memcmp(buf, "GVAS", 4) == 0) return 0;
    size_t max_off = len - 8;
    if (max_off > 280) max_off = 280;
    for (size_t off = 1; off <= max_off; off++) {
        if (memcmp(buf + off, "GVAS", 4) == 0) {
            /* Standard UE4/UE5 SaveGameVersion (2 or 3; reject accidental ASCII hits) */
            if (buf[off + 4] >= 1 && buf[off + 4] <= 16 &&
                buf[off + 5] == 0 && buf[off + 6] == 0 && buf[off + 7] == 0) {
                return (int)off;
            }
        }
    }
    return -1;
}

pc_preset_t pc_parse_preset(const char *name) {
    if (!name) return PC_PRESET_RAW;
    if (strcmp(name, "gtav_pc_ps") == 0) return PC_PRESET_GTAV_PC_PS;
    if (strcmp(name, "gtav_enh_ps5") == 0) return PC_PRESET_GTAV_ENH_PS5;
    if (strcmp(name, "rdr2_pc_ps") == 0) return PC_PRESET_RDR2_PC_PS;
    if (strcmp(name, "donor_hdr") == 0) return PC_PRESET_DONOR_HDR;
    if (strcmp(name, "strip_prepend") == 0) return PC_PRESET_STRIP_PREPEND;
    return PC_PRESET_RAW;
}

static pc_magic_kind_t classify_magic(const uint8_t *buf, size_t len) {
    if (!buf || len < 4) return MAG_UNKNOWN;
    if (memcmp(buf, "RMDB", 4) == 0) return MAG_RMDB;
    if (memcmp(buf, "GVAS", 4) == 0) return MAG_GVAS;
    if (memcmp(buf, "PBZS", 4) == 0) return MAG_PBZS;
    if (memcmp(buf, "ASAV", 4) == 0) return MAG_ASAV;
    if (memcmp(buf, "JSAV", 4) == 0) return MAG_JSAV;
    if (memcmp(buf, "BND4", 4) == 0) return MAG_BND4;
    if (memcmp(buf, "LSPK", 4) == 0) return MAG_LSPK;
    if (memcmp(buf, "DSSS", 4) == 0) return MAG_RE_DSSS;
    if (memcmp(buf, "CSAV", 4) == 0 || memcmp(buf, "SAV3", 4) == 0 ||
        memcmp(buf, "CSav", 4) == 0 || memcmp(buf, "SNPY", 4) == 0) {
        return MAG_CDPR_CSAV;
    }
    if (memcmp(buf, "PK\x03\x04", 4) == 0 || memcmp(buf, "Rar!", 4) == 0) return MAG_ARCHIVE;
    if (len >= 6 && memcmp(buf, "7z\xBC\xAF\x27\x1C", 6) == 0) return MAG_ARCHIVE;
    if (len >= 16 && memcmp(buf, "SQLite format 3", 15) == 0) return MAG_SQLITE;
    if (len >= 0x10C && memcmp(buf + 0x108, "PSIN", 4) == 0) return MAG_GTAV_PC;
    if (len >= 0x118 && memcmp(buf + 0x114, "PSIN", 4) == 0) return MAG_GTAV_PS;
    if (gtav_check_title_hash(buf, len)) {
        uint8_t blk[16];
        if (len >= GTAV_PS5_HDR_SIZE + 16) {
            memcpy(blk, buf + GTAV_PS5_HDR_SIZE, 16);
            aes256_ecb_crypt(GTAV_PS5_KEY, 1, blk, 16);
            if (memcmp(blk, "PSIN", 4) == 0) return MAG_GTAV_ENH_PS5;
        }
        if (len >= GTAV_PC_HDR_SIZE + 16) {
            memcpy(blk, buf + GTAV_PC_HDR_SIZE, 16);
            aes256_ecb_crypt(GTAV_PC_KEY, 1, blk, 16);
            if (memcmp(blk, "PSIN", 4) == 0) return MAG_GTAV_ENH_PC;
        }
        return MAG_GTAV_LEGACY_ENC;
    }
    if (len >= 0x114 && memcmp(buf + 0x110, "RSAV", 4) == 0) return MAG_RDR2_PC;
    if (len >= 0x124 && memcmp(buf + 0x120, "RSAV", 4) == 0) return MAG_RDR2_PS;
    if (buf[0] == 0x1F && buf[1] == 0x8B && buf[2] == 0x08) return MAG_GZIP;
    if (buf[0] == 0x78 && (buf[1] == 0x9C || buf[1] == 0xDA || buf[1] == 0x01)) return MAG_ZLIB;
    if (find_embedded_gvas_offset(buf, len) > 0) return MAG_GVAS_EMBEDDED;

    size_t i = 0;
    while (i < len && i < 32 && isspace((unsigned char)buf[i])) i++;
    if (i + 9 <= len && (strncasecmp((const char *)(buf + i), "<!DOCTYPE", 9) == 0 ||
                         strncasecmp((const char *)(buf + i), "<html", 5) == 0)) {
        return MAG_HTML;
    }
    if (i + 5 <= len && strncmp((const char *)(buf + i), "<?xml", 5) == 0) return MAG_XML;
    if (i < len && (buf[i] == '{' || buf[i] == '[')) {
        int printable = 1;
        size_t check = len < 64 ? len : 64;
        for (size_t k = i; k < check; k++) {
            uint8_t c = buf[k];
            if (c < 0x09 || (c > 0x0D && c < 0x20)) { printable = 0; break; }
        }
        if (printable) return MAG_JSON;
    }
    return MAG_UNKNOWN;
}

const char *pc_detect_magic_hint(const uint8_t *buf, size_t len) {
    if (!buf || len < 4) return "Small / Empty Binary";
    switch (classify_magic(buf, len)) {
    case MAG_GVAS:            return "Unreal Engine Save (.sav / GVAS) — try Raw Direct Swap";
    case MAG_GVAS_EMBEDDED:   return "Wrapped Unreal Engine Save (embedded GVAS header)";
    case MAG_BND4:            return "FromSoftware SL2 Container (Elden Ring / Souls)";
    case MAG_LSPK:            return "Larian Package Save (Baldur's Gate 3 / Divinity)";
    case MAG_RE_DSSS:         return "Capcom RE Engine Save (DSSS — SteamID encrypted on PC)";
    case MAG_CDPR_CSAV:       return "CD Projekt Red Save (Cyberpunk 2077 / Witcher 3)";
    case MAG_RMDB:            return "Remedy Northlight Engine Save (RMDB)";
    case MAG_PBZS:            return "Phantom Blade Zero Container (PBZS)";
    case MAG_ASAV:            return "Rockstar Modern Save (ASAV)";
    case MAG_JSAV:            return "Rockstar JSON Wrapper (JSAV)";
    case MAG_GTAV_PC:         return "GTA V PC Save (Decrypted PSIN @ 0x108)";
    case MAG_GTAV_PS:         return "GTA V Console Save (PSIN @ 0x114)";
    case MAG_GTAV_ENH_PC:     return "GTA V Enhanced PC Save (AES -> PS5 memory.dat)";
    case MAG_GTAV_ENH_PS5:    return "GTA V PS5 Enhanced Save (AES memory.dat)";
    case MAG_GTAV_LEGACY_ENC: return "GTA V Encrypted/Legacy Save (unsupported key)";
    case MAG_RDR2_PC:         return "RDR 2 PC Save (RSAV @ 0x110) — use RDR 2 PC->PS4/PS5";
    case MAG_RDR2_PS:         return "RDR 2 Console Save (RSAV @ 0x120)";
    case MAG_JSON:            return "JSON Text Save (UTF-8)";
    case MAG_XML:             return "XML Text Save (UTF-8)";
    case MAG_SQLITE:          return "SQLite Save Database";
    case MAG_GZIP:            return "GZIP Compressed Save Data";
    case MAG_ZLIB:            return "Zlib Compressed Save Data";
    case MAG_HTML:            return "HTML Web Page (Not a Save File)";
    case MAG_ARCHIVE:         return "ZIP Archive";
    default:                  return "Generic / Engine Binary Save";
    }
}

void pc_short_magic_label(const uint8_t *buf, size_t len, char *out, size_t cap) {
    if (!out || !cap) return;
    switch (classify_magic(buf, len)) {
    case MAG_RMDB:            snprintf(out, cap, "RMDB (Northlight)"); break;
    case MAG_GVAS:            snprintf(out, cap, "GVAS (Unreal)"); break;
    case MAG_GVAS_EMBEDDED:   snprintf(out, cap, "Wrapped GVAS (UE)"); break;
    case MAG_PBZS:            snprintf(out, cap, "PBZS (PBZ)"); break;
    case MAG_ASAV:            snprintf(out, cap, "ASAV"); break;
    case MAG_JSAV:            snprintf(out, cap, "JSAV"); break;
    case MAG_BND4:            snprintf(out, cap, "BND4 (FromSoft)"); break;
    case MAG_LSPK:            snprintf(out, cap, "LSPK (Larian)"); break;
    case MAG_RE_DSSS:         snprintf(out, cap, "DSSS (Capcom RE)"); break;
    case MAG_CDPR_CSAV:       snprintf(out, cap, "CSAV (CDPR)"); break;
    case MAG_GTAV_PC:         snprintf(out, cap, "PSIN@0x108 (GTA V PC)"); break;
    case MAG_GTAV_PS:         snprintf(out, cap, "PSIN@0x114 (Console)"); break;
    case MAG_GTAV_ENH_PC:     snprintf(out, cap, "GTA V Enhanced PC"); break;
    case MAG_GTAV_ENH_PS5:    snprintf(out, cap, "GTA V PS5 memory.dat"); break;
    case MAG_GTAV_LEGACY_ENC: snprintf(out, cap, "GTA V Legacy/Unknown Enc"); break;
    case MAG_RDR2_PC:         snprintf(out, cap, "RSAV@0x110 (RDR2 PC)"); break;
    case MAG_RDR2_PS:         snprintf(out, cap, "RSAV@0x120 (Console)"); break;
    case MAG_JSON:            snprintf(out, cap, "JSON Text"); break;
    case MAG_XML:             snprintf(out, cap, "XML Text"); break;
    case MAG_SQLITE:          snprintf(out, cap, "SQLite3"); break;
    case MAG_GZIP:            snprintf(out, cap, "GZIP Stream"); break;
    case MAG_ZLIB:            snprintf(out, cap, "Zlib Stream"); break;
    case MAG_HTML:            snprintf(out, cap, "HTML Page"); break;
    case MAG_ARCHIVE:         snprintf(out, cap, "Nested Archive"); break;
    default:
        if (buf && len >= 4) {
            snprintf(out, cap, "Binary (%02X %02X %02X %02X)", buf[0], buf[1], buf[2], buf[3]);
        } else {
            snprintf(out, cap, "Small (%zu B)", len);
        }
        break;
    }
}

int pc_transform_save(const uint8_t *in_buf, size_t in_len,
                      pc_preset_t preset,
                      size_t strip_bytes,
                      size_t prepend_bytes,
                      const uint8_t *donor_head, size_t donor_head_len,
                      size_t pad_to_size,
                      uint8_t **out_buf, size_t *out_len) {
    if (!in_buf || !out_buf || !out_len) return -1;
    *out_buf = NULL;
    *out_len = 0;

    uint8_t *work = NULL;
    size_t work_len = 0;

    if (preset == PC_PRESET_GTAV_PC_PS) {
        size_t src_off = GTAV_PC_HDR_SIZE, dst_off = GTAV_PS5_HDR_SIZE;
        if (in_len <= src_off) return -1;
        work_len = in_len + (dst_off - src_off);
        work = calloc(1, work_len);
        if (!work) return -1;
        memcpy(work, in_buf, src_off);
        memcpy(work + dst_off, in_buf + src_off, in_len - src_off);
    } else if (preset == PC_PRESET_GTAV_ENH_PS5) {
        if (!gtav_check_title_hash(in_buf, in_len)) return -1;
        uint8_t *pso = NULL;
        size_t pso_len = 0;
        if (in_len >= GTAV_PC_HDR_SIZE + 4 && memcmp(in_buf + GTAV_PC_HDR_SIZE, "PSIN", 4) == 0) {
            pso_len = in_len - GTAV_PC_HDR_SIZE;
            pso = malloc(pso_len);
            if (!pso) return -1;
            memcpy(pso, in_buf + GTAV_PC_HDR_SIZE, pso_len);
        } else if (in_len >= GTAV_PS5_HDR_SIZE + 4 && memcmp(in_buf + GTAV_PS5_HDR_SIZE, "PSIN", 4) == 0) {
            pso_len = in_len - GTAV_PS5_HDR_SIZE;
            pso = malloc(pso_len);
            if (!pso) return -1;
            memcpy(pso, in_buf + GTAV_PS5_HDR_SIZE, pso_len);
        } else {
            if (in_len <= GTAV_PC_HDR_SIZE || in_len == GTAV_MEMORY_SIZE) return -1;
            pso_len = in_len - GTAV_PC_HDR_SIZE;
            if ((pso_len % 16) != 0) return -1;
            pso = malloc(pso_len);
            if (!pso) return -1;
            memcpy(pso, in_buf + GTAV_PC_HDR_SIZE, pso_len);
            aes256_ecb_crypt(GTAV_PC_KEY, 1, pso, pso_len);
            if (pso_len < GTAV_CHKS_SIZE + 4 || memcmp(pso, "PSIN", 4) != 0) {
                free(pso);
                return -1;
            }
        }
        size_t chks_pos = (size_t)-1;
        if (pso_len >= GTAV_CHKS_SIZE) {
            for (size_t p = pso_len - GTAV_CHKS_SIZE + 1; p-- > 0; ) {
                if (memcmp(pso + p, "CHKS", 4) == 0 &&
                    rd_be32(pso + p + 4) == GTAV_CHKS_SIZE) {
                    chks_pos = p;
                    break;
                }
            }
        }
        if (chks_pos == (size_t)-1) {
            free(pso);
            return -1;
        }
        size_t end = chks_pos + GTAV_CHKS_SIZE;
        memset(pso + chks_pos + 8, 0, 8);
        uint32_t csum = gtav_joaat(pso, end, GTAV_CHKS_SEED);
        wr_be32(pso + chks_pos + 8, (uint32_t)end);
        wr_be32(pso + chks_pos + 12, csum);

        size_t enc_len = (end + 15u) & ~((size_t)15u);
        if (GTAV_PS5_HDR_SIZE + enc_len > GTAV_MEMORY_SIZE) {
            free(pso);
            return -1;
        }
        uint8_t *enc = calloc(1, enc_len);
        if (!enc) {
            free(pso);
            return -1;
        }
        memcpy(enc, pso, end);
        for (size_t i = end; i < enc_len; i++) enc[i] = 'p';
        free(pso);

        aes256_ecb_crypt(GTAV_PS5_KEY, 0, enc, enc_len);
        work_len = GTAV_MEMORY_SIZE;
        work = calloc(1, work_len);
        if (!work) {
            free(enc);
            return -1;
        }
        wr_be32(work, 1);
        memcpy(work + 0x004, in_buf + 0x004, 0x100);
        wr_be32(work + 0x104, gtav_joaat(work + 0x004, 0x100, GTAV_TITLE_SEED));
        wr_be32(work + 0x108, (uint32_t)enc_len);
        time_t now_t = time(NULL);
        wr_le64(work + 0x10C, now_t > 0 ? (uint64_t)now_t : 0ULL);
        memcpy(work + GTAV_PS5_HDR_SIZE, enc, enc_len);
        free(enc);
    } else if (preset == PC_PRESET_RDR2_PC_PS) {
        size_t src_off = 0x110, dst_off = 0x120;
        if (in_len <= src_off) return -1;
        work_len = in_len + (dst_off - src_off);
        work = calloc(1, work_len);
        if (!work) return -1;
        memcpy(work, in_buf, src_off);
        memcpy(work + dst_off, in_buf + src_off, in_len - src_off);
    } else {
        size_t start = strip_bytes < in_len ? strip_bytes : in_len;
        size_t body_len = in_len - start;
        work_len = body_len + prepend_bytes;
        work = calloc(1, work_len ? work_len : 1);
        if (!work) return -1;
        if (preset == PC_PRESET_DONOR_HDR && prepend_bytes > 0 && donor_head && donor_head_len > 0) {
            size_t cp = prepend_bytes < donor_head_len ? prepend_bytes : donor_head_len;
            memcpy(work, donor_head, cp);
        }
        if (body_len > 0) {
            memcpy(work + prepend_bytes, in_buf + start, body_len);
        }
    }

    if (pad_to_size > 0 && pad_to_size != work_len) {
        uint8_t *sized = calloc(1, pad_to_size);
        if (!sized) {
            free(work);
            return -1;
        }
        size_t cp = work_len < pad_to_size ? work_len : pad_to_size;
        if (cp > 0) memcpy(sized, work, cp);
        free(work);
        work = sized;
        work_len = pad_to_size;
    }

    *out_buf = work;
    *out_len = work_len;
    return 0;
}

/* ── Analyzer & Layout Mapper ─────────────────────────────────────── */
static int ci_contains(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return 0;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, nl) == 0) return 1;
    }
    return 0;
}

static int ci_ends_with(const char *s, const char *sfx) {
    if (!s || !sfx) return 0;
    size_t sl = strlen(s), xl = strlen(sfx);
    return sl >= xl && strcasecmp(s + sl - xl, sfx) == 0;
}

static const char *base_name(const char *path) {
    const char *sl = strrchr(path, '/');
    return sl ? sl + 1 : path;
}

static const char *ext_of(const char *path) {
    const char *b = base_name(path);
    const char *dot = strrchr(b, '.');
    return (dot && dot[1]) ? dot : "";
}

static int is_settings_name(const char *s) {
    return ci_contains(s, "setting") || ci_contains(s, "config") ||
           ci_contains(s, "preference") || ci_contains(s, "enhancedinput") ||
           ci_contains(s, "inputsetting") || ci_contains(s, "option") ||
           ci_contains(s, "sysdata") || ci_contains(s, "systemdata") ||
           ci_contains(s, "graphics") || ci_contains(s, "keybind");
}

static int is_singleton_slot_dir(const char *dir) {
    if (!dir || !dir[0]) return 1;
    size_t n = strlen(dir);
    if (isdigit((unsigned char)dir[n - 1])) return 0; /* e.g. slot-0, SARC0001, SAVEDATA00 */
    return 1;
}

int pc_is_ignored_pack_file(const char *rel, uint64_t size, const uint8_t *head, size_t head_len) {
    if (!rel || !rel[0] || size == 0) return 1;
    if (strncasecmp(rel, "sce_sys/", 8) == 0 || ci_contains(rel, "/sce_sys/")) return 1;
    if (ci_contains(rel, "__MACOSX")) return 1;
    const char *bn = base_name(rel);
    if (strcasecmp(bn, ".DS_Store") == 0 || strcasecmp(bn, "thumbs.db") == 0) return 1;
    if (ci_contains(bn, "readme") || ci_contains(bn, "install") || ci_contains(bn, "credits")) {
        if (ci_ends_with(bn, ".txt") || ci_ends_with(bn, ".md") || ci_ends_with(bn, ".pdf")) return 1;
    }
    static const char *const junk_exts[] = {
        ".url", ".lnk", ".txt", ".md", ".nfo", ".pdf",
        ".png", ".jpg", ".jpeg", ".gif", ".webp", ".bmp",
        ".exe", ".dll", ".bat", ".cmd", ".ps1", ".py", ".sh", ".html", ".htm"
    };
    for (size_t i = 0; i < sizeof(junk_exts) / sizeof(junk_exts[0]); i++) {
        if (ci_ends_with(bn, junk_exts[i])) return 1;
    }
    if (head && head_len >= 4) {
        pc_magic_kind_t mk = classify_magic(head, head_len);
        if (mk == MAG_HTML || mk == MAG_ARCHIVE) return 1;
        if (head_len >= 18 && strncasecmp((const char *)head, "[InternetShortcut]", 18) == 0) return 1;
    }
    return 0;
}

static int magic_compatible(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen) {
    pc_magic_kind_t ma = classify_magic(a, alen);
    pc_magic_kind_t mb = classify_magic(b, blen);
    if (ma != MAG_UNKNOWN && ma == mb) return 1;
    if (ma == MAG_GTAV_PC && mb == MAG_GTAV_PS) return 1;
    if ((ma == MAG_GTAV_ENH_PC || ma == MAG_GTAV_PC) && mb == MAG_GTAV_ENH_PS5) return 1;
    if (ma == MAG_RDR2_PC && mb == MAG_RDR2_PS) return 1;
    if (ma == MAG_GVAS_EMBEDDED && mb == MAG_GVAS) return 1;
    if (ma == MAG_UNKNOWN && mb == MAG_UNKNOWN && a && b && alen >= 4 && blen >= 4) {
        int all0 = (a[0] == 0 && a[1] == 0 && a[2] == 0 && a[3] == 0);
        if (!all0 && memcmp(a, b, 4) == 0) return 1;
    }
    return 0;
}

static void add_prefix_candidate(char cands[][256], int *count, int max_cands, const char *p) {
    if (!p || strlen(p) >= 256 || *count >= max_cands) return;
    for (int i = 0; i < *count; i++) {
        if (strcasecmp(cands[i], p) == 0) return;
    }
    snprintf(cands[*count], 256, "%s", p);
    (*count)++;
}

static void build_prefix_candidates(const pc_pack_file_t *files, int nfiles,
                                    const pc_donor_slot_t *donor,
                                    char cands[][256], int *out_count, int max_cands) {
    *out_count = 0;
    add_prefix_candidate(cands, out_count, max_cands, "");

    /* Discover directory prefixes and <prefix><donor_dir>_ / <prefix><donor_dir>/ */
    for (int i = 0; i < nfiles; i++) {
        const char *r = files[i].rel;
        for (const char *p = r; *p; p++) {
            if (*p == '/') {
                size_t len = (size_t)(p - r + 1);
                if (len < 240) {
                    char tmp[256];
                    memcpy(tmp, r, len);
                    tmp[len] = 0;
                    add_prefix_candidate(cands, out_count, max_cands, tmp);
                    if (donor->dir_name[0] && len + strlen(donor->dir_name) + 2 < 256) {
                        char tmp2[256];
                        snprintf(tmp2, sizeof(tmp2), "%s%s_", tmp, donor->dir_name);
                        add_prefix_candidate(cands, out_count, max_cands, tmp2);
                        snprintf(tmp2, sizeof(tmp2), "%s%s/", tmp, donor->dir_name);
                        add_prefix_candidate(cands, out_count, max_cands, tmp2);
                    }
                }
            }
        }
        /* Discover exact substring before any donor payload filename (e.g. "remote/slot-0_" before "auto-1-player") */
        for (int j = 0; j < donor->file_count; j++) {
            const char *df = donor->files[j].rel;
            size_t dfl = strlen(df);
            if (dfl < 4) continue;
            size_t rl = strlen(r);
            if (rl > dfl && strcasecmp(r + rl - dfl, df) == 0) {
                size_t plen = rl - dfl;
                if (plen < 256) {
                    char tmp[256];
                    memcpy(tmp, r, plen);
                    tmp[plen] = 0;
                    add_prefix_candidate(cands, out_count, max_cands, tmp);
                }
            }
        }
    }
    if (donor->dir_name[0] && strlen(donor->dir_name) + 2 < 256) {
        char tmp[256];
        snprintf(tmp, sizeof(tmp), "%s_", donor->dir_name);
        add_prefix_candidate(cands, out_count, max_cands, tmp);
        snprintf(tmp, sizeof(tmp), "%s/", donor->dir_name);
        add_prefix_candidate(cands, out_count, max_cands, tmp);
    }
}

static const pc_donor_file_t *find_donor_ue_dpx(const pc_donor_slot_t *donor) {
    for (int i = 0; i < donor->file_count; i++) {
        if (ci_contains(donor->files[i].rel, "ue4savegame")) return &donor->files[i];
    }
    return NULL;
}

static const pc_donor_file_t *find_donor_main(const pc_donor_slot_t *donor) {
    const pc_donor_file_t *ue = find_donor_ue_dpx(donor);
    if (ue) return ue;
    const pc_donor_file_t *best = NULL;
    for (int i = 0; i < donor->file_count; i++) {
        const pc_donor_file_t *f = &donor->files[i];
        if (!best || f->size > best->size) best = f;
    }
    return best;
}

static int pick_primary_pc_file(const pc_pack_file_t *files, const int *valid_idx, int nvalid,
                                int donor_is_settings) {
    int best_i = -1;
    uint64_t best_rank = 0;
    for (int k = 0; k < nvalid; k++) {
        int idx = valid_idx[k];
        const pc_pack_file_t *f = &files[idx];
        pc_magic_kind_t mk = classify_magic(f->head, f->head_len);
        int is_set = is_settings_name(f->rel);
        uint64_t score = 0;
        if (!donor_is_settings && !is_set) score += 1000000000ULL;
        if (mk == MAG_GVAS || mk == MAG_GVAS_EMBEDDED || mk == MAG_PBZS ||
            mk == MAG_BND4 || mk == MAG_LSPK || mk == MAG_RE_DSSS ||
            mk == MAG_CDPR_CSAV || mk == MAG_GTAV_PC || mk == MAG_GTAV_ENH_PC ||
            mk == MAG_RDR2_PC || mk == MAG_ASAV || mk == MAG_RMDB) {
            score += 500000000ULL;
        }
        if (ci_ends_with(f->rel, ".sav") || ci_ends_with(f->rel, ".sl2") ||
            ci_ends_with(f->rel, ".lsv") || ci_ends_with(f->rel, ".dat") ||
            ci_ends_with(f->rel, ".bin")) {
            score += 100000000ULL;
        }
        score += f->size;
        if (best_i < 0 || score > best_rank) {
            best_i = idx;
            best_rank = score;
        }
    }
    return best_i;
}

static void apply_capacity_and_platform_checks(const pc_donor_slot_t *donor, pc_analysis_t *out) {
    out->donor_usable_bytes = donor->usable_bytes;
    out->singleton_slot_warn = is_singleton_slot_dir(donor->dir_name);
    out->is_ps4_warn = donor->is_ps4;

    if (donor->usable_bytes > 0 && out->total_mapped_bytes > donor->usable_bytes) {
        out->verdict = PC_VERDICT_BLOCKED;
        out->score = 10;
        snprintf(out->verdict_label, sizeof(out->verdict_label), "Not Convertible (Too Large)");
        snprintf(out->reason, sizeof(out->reason),
                 "Converted payload (%llu bytes) exceeds %s donor PFS partition capacity (%llu bytes).",
                 (unsigned long long)out->total_mapped_bytes,
                 donor->is_ps4 ? "PS4" : "PS5",
                 (unsigned long long)donor->usable_bytes);
        return;
    }

    if (out->verdict == PC_VERDICT_READY) {
        snprintf(out->verdict_label, sizeof(out->verdict_label), "Convertible (Ready)");
    } else if (out->verdict == PC_VERDICT_EXPERIMENTAL) {
        snprintf(out->verdict_label, sizeof(out->verdict_label), "Tryable (Experimental)");
    } else {
        snprintf(out->verdict_label, sizeof(out->verdict_label), "Not Convertible (Blocked)");
    }

    if (donor->is_ps4 && strlen(out->reason) + 80 < sizeof(out->reason)) {
        strcat(out->reason, " [PS4 CUSA target: creates sealed PS4 sdimg + .bin + DB entry.]");
    }
}

void pc_analyze_pack_for_donor(const pc_pack_file_t *pack_files, int pack_count,
                               const pc_donor_slot_t *donor,
                               pc_analysis_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!donor) {
        out->verdict = PC_VERDICT_BLOCKED;
        snprintf(out->verdict_label, sizeof(out->verdict_label), "No Donor Slot");
        snprintf(out->reason, sizeof(out->reason), "No PS5 donor save slot exists for this game yet — launch the game once to create an empty save.");
        return;
    }
    out->donor_idx = donor->slot_idx;
    snprintf(out->donor_dir, sizeof(out->donor_dir), "%s", donor->dir_name);
    out->donor_usable_bytes = donor->usable_bytes;

    if (!pack_files || pack_count <= 0) {
        out->verdict = PC_VERDICT_BLOCKED;
        snprintf(out->verdict_label, sizeof(out->verdict_label), "Not Convertible (Empty)");
        snprintf(out->reason, sizeof(out->reason), "Save pack contains no files.");
        return;
    }

    int *valid_idx = calloc((size_t)PC_CONV_MAX_FILES, sizeof(int));
    if (!valid_idx) {
        out->verdict = PC_VERDICT_BLOCKED;
        snprintf(out->verdict_label, sizeof(out->verdict_label), "Out of Memory");
        return;
    }
    int nvalid = 0;
    for (int i = 0; i < pack_count && nvalid < PC_CONV_MAX_FILES; i++) {
        if (!pc_is_ignored_pack_file(pack_files[i].rel, pack_files[i].size,
                                     pack_files[i].head, pack_files[i].head_len)) {
            valid_idx[nvalid++] = i;
        }
    }
    if (nvalid == 0) {
        free(valid_idx);
        out->verdict = PC_VERDICT_BLOCKED;
        snprintf(out->verdict_label, sizeof(out->verdict_label), "Not Convertible (Junk Only)");
        snprintf(out->reason, sizeof(out->reason),
                 "Archive contained only URLs/docs/HTML/empty files and no usable game saves.");
        return;
    }

    const pc_donor_file_t *dmain = find_donor_main(donor);
    if (dmain) {
        pc_short_magic_label(dmain->head, dmain->head_len, out->donor_format, sizeof(out->donor_format));
    } else {
        snprintf(out->donor_format, sizeof(out->donor_format), "Empty Donor");
    }

    int donor_is_settings = is_settings_name(donor->dir_name);
    int pri = pick_primary_pc_file(pack_files, valid_idx, nvalid, donor_is_settings);
    const pc_pack_file_t *pf = &pack_files[pri];
    pc_short_magic_label(pf->head, pf->head_len, out->pc_format, sizeof(out->pc_format));

    /* 1. Try Multi-File Prefix Layout Match */
    char prefixes[48][256];
    int npref = 0;
    pc_pack_file_t *valid_copy = calloc((size_t)nvalid, sizeof(*valid_copy));
    if (valid_copy) {
        for (int k = 0; k < nvalid; k++) valid_copy[k] = pack_files[valid_idx[k]];
        free(valid_idx);
        valid_idx = NULL;
        build_prefix_candidates(valid_copy, nvalid, donor, prefixes, &npref, 48);

        int best_p = -1;
        int best_p_rank = -1;
        int best_exact = 0, best_mag = 0, best_mismatch = 0, best_cnt = 0;

        for (int pi = 0; pi < npref; pi++) {
            const char *pref = prefixes[pi];
            size_t plen = strlen(pref);
            int exact = 0, mag = 0, mismatch = 0, cnt = 0;
            for (int k = 0; k < nvalid; k++) {
                const char *r = valid_copy[k].rel;
                if (plen > 0 && strncasecmp(r, pref, plen) != 0) continue;
                const char *dst = r + plen;
                if (!dst[0] || strncasecmp(dst, "sce_sys/", 8) == 0) continue;
                cnt++;
                int matched_donor = 0;
                for (int j = 0; j < donor->file_count; j++) {
                    if (strcasecmp(dst, donor->files[j].rel) == 0) {
                        exact++;
                        matched_donor = 1;
                        if (magic_compatible(valid_copy[k].head, valid_copy[k].head_len,
                                             donor->files[j].head, donor->files[j].head_len)) {
                            mag++;
                        } else {
                            mismatch++;
                        }
                        break;
                    }
                }
                if (!matched_donor && dmain) {
                    if (magic_compatible(valid_copy[k].head, valid_copy[k].head_len,
                                         dmain->head, dmain->head_len)) {
                        mag++;
                    }
                }
            }
            if (cnt == 0) continue;
            /* Must either match >=1 exact donor filename, or strip <donor_dir>_/_ and share magic */
            int dir_prefix_match = (donor->dir_name[0] && ci_contains(pref, donor->dir_name) && mag >= 1);
            if (exact == 0 && !dir_prefix_match) continue;
            /* Do not treat single generic file under "" when direct single mapper handles it better unless exact match */
            if (plen == 0 && exact == 0) continue;

            int rank = exact * 20 + mag * 4 + cnt - mismatch * 30;
            if (rank > best_p_rank) {
                best_p_rank = rank;
                best_p = pi;
                best_exact = exact;
                best_mag = mag;
                best_mismatch = mismatch;
                best_cnt = cnt;
            }
        }

        if (best_p >= 0 && best_cnt > 0) {
            const char *pref = prefixes[best_p];
            size_t plen = strlen(pref);
            out->strategy = PC_MAP_DIRECT_RAW;
            snprintf(out->strategy_label, sizeof(out->strategy_label),
                     plen > 0 ? "Strip PC Prefix -> PS5 Layout" : "Exact Layout Match");
            snprintf(out->strip_prefix, sizeof(out->strip_prefix), "%s", pref);
            out->map_count = 0;
            out->total_mapped_bytes = 0;
            int any_dsss = 0, any_bnd4 = 0, any_strip = 0;
            for (int k = 0; k < nvalid && out->map_count < PC_CONV_MAX_FILES; k++) {
                const char *r = valid_copy[k].rel;
                if (plen > 0 && strncasecmp(r, pref, plen) != 0) continue;
                const char *dst = r + plen;
                if (!dst[0] || strncasecmp(dst, "sce_sys/", 8) == 0) continue;
                pc_file_mapping_t *m = &out->maps[out->map_count++];
                snprintf(m->src_rel, sizeof(m->src_rel), "%s", r);
                snprintf(m->dst_rel, sizeof(m->dst_rel), "%s", dst);
                m->src_size = valid_copy[k].size;
                m->dst_size = valid_copy[k].size;
                m->preset = PC_PRESET_RAW;
                m->strip_bytes = 0;

                pc_magic_kind_t fmk = classify_magic(valid_copy[k].head, valid_copy[k].head_len);
                const pc_donor_file_t *md = NULL;
                for (int j = 0; j < donor->file_count; j++) {
                    if (strcasecmp(dst, donor->files[j].rel) == 0) {
                        md = &donor->files[j];
                        break;
                    }
                }
                pc_magic_kind_t dmk = md ? classify_magic(md->head, md->head_len) : MAG_UNKNOWN;
                if ((fmk == MAG_GTAV_ENH_PC || fmk == MAG_GTAV_PC) && dmk == MAG_GTAV_ENH_PS5) {
                    m->preset = PC_PRESET_GTAV_ENH_PS5;
                    m->dst_size = GTAV_MEMORY_SIZE;
                } else if (fmk == MAG_GVAS_EMBEDDED && dmk == MAG_GVAS) {
                    int off = find_embedded_gvas_offset(valid_copy[k].head, valid_copy[k].head_len);
                    if (off > 0 && m->src_size > (uint64_t)off) {
                        m->preset = PC_PRESET_STRIP_PREPEND;
                        m->strip_bytes = (uint16_t)off;
                        m->dst_size = m->src_size - (uint64_t)off;
                        any_strip++;
                    }
                }
                if (fmk == MAG_RE_DSSS) any_dsss = 1;
                if (fmk == MAG_BND4) any_bnd4 = 1;
                out->total_mapped_bytes += m->dst_size;
            }
            /* Update primary format label from mapped files */
            if (out->map_count > 0) {
                pc_short_magic_label(valid_copy[0].head, valid_copy[0].head_len,
                                     out->pc_format, sizeof(out->pc_format));
                for (int k = 0; k < nvalid; k++) {
                    if (strcmp(valid_copy[k].rel, out->maps[0].src_rel) == 0) {
                        pc_short_magic_label(valid_copy[k].head, valid_copy[k].head_len,
                                             out->pc_format, sizeof(out->pc_format));
                        break;
                    }
                }
            }
            free(valid_copy);

            if (any_dsss) {
                out->verdict = PC_VERDICT_EXPERIMENTAL;
                out->score = 48;
                snprintf(out->reason, sizeof(out->reason),
                         "Matched %d RE Engine (DSSS) file(s) for '%s', but PC Capcom saves are usually SteamID-encrypted and rejected by console unless decrypted.",
                         out->map_count, donor->dir_name);
            } else if (any_bnd4) {
                out->verdict = PC_VERDICT_EXPERIMENTAL;
                out->score = 68;
                snprintf(out->reason, sizeof(out->reason),
                         "Matched %d FromSoft BND4 file(s) for '%s'; Steam PC saves embed Steam64 ID and may require ID patching on console.",
                         out->map_count, donor->dir_name);
            } else if (best_mismatch == 0 && best_mag > 0) {
                out->verdict = PC_VERDICT_READY;
                out->score = 92 + (best_cnt > 4 ? 5 : best_cnt);
                if (out->score > 99) out->score = 99;
                if (donor_is_settings && out->score > 78) out->score = 78;
                snprintf(out->reason, sizeof(out->reason),
                         "Matched %d file(s) (%d exact donor names) via %s; magic '%s'%s matches %s donor '%s'.",
                         out->map_count, best_exact, plen ? pref : "direct root",
                         out->pc_format, any_strip ? " (stripped PC header)" : "",
                         donor->is_ps4 ? "PS4" : "PS5", donor->dir_name);
            } else {
                out->verdict = PC_VERDICT_EXPERIMENTAL;
                out->score = 62;
                snprintf(out->reason, sizeof(out->reason),
                         "Matched %d filename(s) in %s donor '%s', but magic differs (%s vs console %s).",
                         out->map_count, donor->is_ps4 ? "PS4" : "PS5",
                         donor->dir_name, out->pc_format, out->donor_format);
            }
            apply_capacity_and_platform_checks(donor, out);
            return;
        }
        free(valid_copy);
    }
    if (valid_idx) { free(valid_idx); valid_idx = NULL; }

    /* 2. Single-Save Engine Transforms & Magic Mapping */
    if (!dmain) {
        out->verdict = PC_VERDICT_BLOCKED;
        out->score = 5;
        snprintf(out->verdict_label, sizeof(out->verdict_label), "Not Convertible (Empty Donor)");
        snprintf(out->reason, sizeof(out->reason), "Console donor '%s' has no existing payload file to map onto.", donor->dir_name);
        return;
    }

    pc_magic_kind_t pc_mk = classify_magic(pf->head, pf->head_len);
    pc_magic_kind_t dn_mk = classify_magic(dmain->head, dmain->head_len);
    int gvas_off = find_embedded_gvas_offset(pf->head, pf->head_len);
    int donor_is_ue = (find_donor_ue_dpx(donor) != NULL || dn_mk == MAG_GVAS || dn_mk == MAG_PBZS);

    out->map_count = 1;
    snprintf(out->maps[0].src_rel, sizeof(out->maps[0].src_rel), "%s", pf->rel);
    snprintf(out->maps[0].dst_rel, sizeof(out->maps[0].dst_rel), "%s", dmain->rel);
    out->maps[0].src_size = pf->size;
    out->maps[0].dst_size = pf->size;
    out->maps[0].preset = PC_PRESET_RAW;
    out->maps[0].strip_bytes = 0;

    if ((pc_mk == MAG_GTAV_ENH_PC || pc_mk == MAG_GTAV_PC) &&
        (dn_mk == MAG_GTAV_ENH_PS5 || (!donor->is_ps4 && strcasecmp(dmain->rel, "memory.dat") == 0))) {
        out->strategy = PC_MAP_GTAV_PSIN;
        snprintf(out->strategy_label, sizeof(out->strategy_label), "GTA V PC -> PS5 AES memory.dat + CHKS");
        out->maps[0].preset = PC_PRESET_GTAV_ENH_PS5;
        out->maps[0].dst_size = GTAV_MEMORY_SIZE;
        out->total_mapped_bytes = GTAV_MEMORY_SIZE;
        out->verdict = PC_VERDICT_READY;
        out->score = 96;
        snprintf(out->reason, sizeof(out->reason),
                 "GTA V %s PC save converts cleanly via BearSSL AES-256-ECB + CHKS -> PS5 '%s'.",
                 pc_mk == MAG_GTAV_ENH_PC ? "Enhanced" : "Decrypted", dmain->rel);
    } else if (pc_mk == MAG_GTAV_PC) {
        out->strategy = PC_MAP_GTAV_PSIN;
        snprintf(out->strategy_label, sizeof(out->strategy_label), "GTA V PC PSIN@0x108 -> +12B");
        out->maps[0].preset = PC_PRESET_GTAV_PC_PS;
        out->maps[0].dst_size = pf->size + 12;
        out->total_mapped_bytes = out->maps[0].dst_size;
        out->verdict = PC_VERDICT_READY;
        out->score = 92;
        snprintf(out->reason, sizeof(out->reason),
                 "GTA V PC save (PSIN@0x108) converts automatically (+12 byte PSIN relocation -> %s).", dmain->rel);
    } else if (pc_mk == MAG_GTAV_LEGACY_ENC) {
        out->strategy = PC_MAP_GTAV_PSIN;
        snprintf(out->strategy_label, sizeof(out->strategy_label), "GTA V Legacy / Unknown Key");
        out->total_mapped_bytes = pf->size;
        out->verdict = PC_VERDICT_BLOCKED;
        out->score = 18;
        snprintf(out->reason, sizeof(out->reason),
                 "GTA V PC save did not decrypt with Enhanced PC key (likely Legacy PC encryption). Re-save in GTA V Enhanced PC first.");
    } else if (pc_mk == MAG_GTAV_ENH_PC) {
        out->strategy = PC_MAP_GTAV_PSIN;
        snprintf(out->strategy_label, sizeof(out->strategy_label), "GTA V Enhanced PC -> Console");
        out->total_mapped_bytes = pf->size;
        out->verdict = PC_VERDICT_EXPERIMENTAL;
        out->score = 45;
        snprintf(out->reason, sizeof(out->reason),
                 "GTA V Enhanced PC save found, but donor '%s' (%s) is not a PS5 Enhanced memory.dat.",
                 dmain->rel, out->donor_format);
    } else if (pc_mk == MAG_RDR2_PC) {
        out->strategy = PC_MAP_RDR2_RSAV;
        snprintf(out->strategy_label, sizeof(out->strategy_label), "RDR2 PC RSAV@0x110 -> +16B");
        out->maps[0].preset = PC_PRESET_RDR2_PC_PS;
        out->maps[0].dst_size = pf->size + 16;
        out->total_mapped_bytes = out->maps[0].dst_size;
        out->verdict = PC_VERDICT_READY;
        out->score = 92;
        snprintf(out->reason, sizeof(out->reason),
                 "RDR2 PC save (RSAV@0x110) converts automatically (+16 byte RSAV relocation -> %s).", dmain->rel);
    } else if (donor_is_ue) {
        out->strategy = PC_MAP_UE_DPX;
        snprintf(out->strategy_label, sizeof(out->strategy_label),
                 gvas_off > 0 ? "Strip Wrapper -> Raw UE GVAS" :
                 (find_donor_ue_dpx(donor) ? "Unreal -> ue4savegame.dpx.sav" : "Unreal Engine GVAS Swap"));
        out->total_mapped_bytes = pf->size;
        if (pc_mk == dn_mk && (pc_mk == MAG_GVAS || pc_mk == MAG_PBZS)) {
            out->verdict = PC_VERDICT_READY;
            out->score = donor_is_settings ? 75 : 94;
            snprintf(out->reason, sizeof(out->reason),
                     "%s matches %s '%s' (%s); auto-mapped '%s' -> '%s'.",
                     out->pc_format, donor->is_ps4 ? "PS4" : "PS5",
                     donor->dir_name, out->donor_format, base_name(pf->rel), dmain->rel);
        } else if (gvas_off > 0 && dn_mk == MAG_GVAS && pf->size > (uint64_t)gvas_off) {
            out->maps[0].preset = PC_PRESET_STRIP_PREPEND;
            out->maps[0].strip_bytes = (uint16_t)gvas_off;
            out->maps[0].dst_size = pf->size - (uint64_t)gvas_off;
            out->total_mapped_bytes = out->maps[0].dst_size;
            out->verdict = PC_VERDICT_READY;
            out->score = donor_is_settings ? 70 : 89;
            snprintf(out->reason, sizeof(out->reason),
                     "Embedded GVAS found at +%dB in '%s'; stripping PC wrapper -> raw GVAS '%s'.",
                     gvas_off, base_name(pf->rel), dmain->rel);
        } else if (pc_mk == MAG_GVAS || pc_mk == MAG_GVAS_EMBEDDED || pc_mk == MAG_PBZS || ci_ends_with(pf->rel, ".sav")) {
            out->verdict = PC_VERDICT_EXPERIMENTAL;
            out->score = donor_is_settings ? 42 : 62;
            snprintf(out->reason, sizeof(out->reason),
                     "PC save '%s' (%s) maps to UE '%s', but console donor uses %s — game may require %s wrapper; test safely in Brand-New Slot.",
                     base_name(pf->rel), out->pc_format, dmain->rel, out->donor_format, out->donor_format);
        } else {
            out->verdict = PC_VERDICT_BLOCKED;
            out->score = 20;
            snprintf(out->reason, sizeof(out->reason),
                     "PC file '%s' (%s) is incompatible with console UE donor '%s' (%s).",
                     base_name(pf->rel), out->pc_format, dmain->rel, out->donor_format);
        }
    } else if (pc_mk == MAG_BND4 && dn_mk == MAG_BND4) {
        out->strategy = PC_MAP_SINGLE_MAIN;
        snprintf(out->strategy_label, sizeof(out->strategy_label), "FromSoft BND4 Container Swap");
        out->total_mapped_bytes = pf->size;
        out->verdict = PC_VERDICT_EXPERIMENTAL;
        out->score = 68;
        snprintf(out->reason, sizeof(out->reason),
                 "Both PC and console use BND4 (.sl2); Steam PC .sl2 embeds a Steam64 ID that some console builds reject without ID patching. Test safely in Brand-New Slot.");
    } else if (pc_mk == MAG_RE_DSSS && dn_mk == MAG_RE_DSSS) {
        out->strategy = PC_MAP_SINGLE_MAIN;
        snprintf(out->strategy_label, sizeof(out->strategy_label), "Capcom RE Engine (DSSS)");
        out->total_mapped_bytes = pf->size;
        out->verdict = PC_VERDICT_EXPERIMENTAL;
        out->score = 48;
        snprintf(out->reason, sizeof(out->reason),
                 "Both PC and console use Capcom DSSS, but PC saves are usually SteamID-encrypted and rejected on console unless decrypted first.");
    } else if (magic_compatible(pf->head, pf->head_len, dmain->head, dmain->head_len)) {
        out->strategy = PC_MAP_SINGLE_MAIN;
        snprintf(out->strategy_label, sizeof(out->strategy_label), "Same-Magic Payload Swap");
        out->total_mapped_bytes = pf->size;
        out->verdict = PC_VERDICT_READY;
        out->score = (strcasecmp(base_name(pf->rel), dmain->rel) == 0 ? 94 : 88) - (donor_is_settings ? 16 : 0);
        if (pc_mk == MAG_LSPK) out->score = 93;
        snprintf(out->reason, sizeof(out->reason),
                 "Exact magic match (%s == console %s); mapped '%s' -> '%s'%s.",
                 out->pc_format, out->donor_format, base_name(pf->rel), dmain->rel,
                 pc_mk == MAG_CDPR_CSAV ? " (CDPR GOG Cross-Progression also supported)" : "");
    } else if (ext_of(pf->rel)[0] && strcasecmp(ext_of(pf->rel), ext_of(dmain->rel)) == 0) {
        out->strategy = PC_MAP_SINGLE_MAIN;
        snprintf(out->strategy_label, sizeof(out->strategy_label), "Extension Match Raw Swap");
        out->total_mapped_bytes = pf->size;
        out->verdict = PC_VERDICT_EXPERIMENTAL;
        out->score = 52 - (donor_is_settings ? 15 : 0);
        snprintf(out->reason, sizeof(out->reason),
                 "Extension '%s' matches console '%s', but magic differs (%s vs %s).",
                 ext_of(pf->rel), dmain->rel, out->pc_format, out->donor_format);
    } else {
        out->strategy = PC_MAP_SINGLE_MAIN;
        snprintf(out->strategy_label, sizeof(out->strategy_label), "Format Mismatch");
        out->total_mapped_bytes = pf->size;
        out->verdict = PC_VERDICT_BLOCKED;
        out->score = 15;
        snprintf(out->reason, sizeof(out->reason),
                 "Format mismatch: PC '%s' (%s) does not match console donor '%s' (%s).",
                 base_name(pf->rel), out->pc_format, dmain->rel, out->donor_format);
    }

    apply_capacity_and_platform_checks(donor, out);
}

void pc_analyze_pack_best_donor(const pc_pack_file_t *pack_files, int pack_count,
                                const pc_donor_slot_t *donors, int donor_count,
                                pc_analysis_t *out) {
    if (!out) return;
    if (!donors || donor_count <= 0) {
        pc_analyze_pack_for_donor(pack_files, pack_count, NULL, out);
        return;
    }
    pc_analysis_t *cand = calloc(1, sizeof(*cand));
    if (!cand) {
        pc_analyze_pack_for_donor(pack_files, pack_count, &donors[0], out);
        return;
    }
    int has_best = 0;
    for (int i = 0; i < donor_count; i++) {
        pc_analyze_pack_for_donor(pack_files, pack_count, &donors[i], cand);
        int cand_rank = cand->score + ((int)cand->verdict * 100);
        int best_rank = out->score + ((int)out->verdict * 100);
        if (!has_best || cand_rank > best_rank) {
            *out = *cand;
            has_best = 1;
        }
    }
    free(cand);
}
