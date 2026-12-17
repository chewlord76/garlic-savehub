#include "pc_convert.h"

#include <stdlib.h>
#include <string.h>

pc_preset_t pc_parse_preset(const char *name) {
    if (!name) return PC_PRESET_RAW;
    if (strcmp(name, "gtav_pc_ps") == 0) return PC_PRESET_GTAV_PC_PS;
    if (strcmp(name, "rdr2_pc_ps") == 0) return PC_PRESET_RDR2_PC_PS;
    if (strcmp(name, "donor_hdr") == 0) return PC_PRESET_DONOR_HDR;
    if (strcmp(name, "strip_prepend") == 0) return PC_PRESET_STRIP_PREPEND;
    return PC_PRESET_RAW;
}

const char *pc_detect_magic_hint(const uint8_t *buf, size_t len) {
    if (!buf || len < 4) return "Small / Empty Binary";
    if (memcmp(buf, "GVAS", 4) == 0)
        return "Unreal Engine Save (.sav / GVAS) — try Raw Direct Swap";
    if (memcmp(buf, "BND4", 4) == 0)
        return "FromSoftware SL2 Container (Elden Ring / Souls)";
    if (memcmp(buf, "PK\x03\x04", 4) == 0)
        return "ZIP Archive";
    if (len >= 0x10C && memcmp(buf + 0x108, "PSIN", 4) == 0)
        return "GTA V PC Save (PSIN @ 0x108) — use GTA V PC->PS4/PS5";
    if (len >= 0x118 && memcmp(buf + 0x114, "PSIN", 4) == 0)
        return "GTA V Console Save (PSIN @ 0x114)";
    if (len >= 0x114 && memcmp(buf + 0x110, "RSAV", 4) == 0)
        return "RDR 2 PC Save (RSAV @ 0x110) — use RDR 2 PC->PS4/PS5";
    if (len >= 0x124 && memcmp(buf + 0x120, "RSAV", 4) == 0)
        return "RDR 2 Console Save (RSAV @ 0x120)";
    if (buf[0] == 0x78 && (buf[1] == 0x9C || buf[1] == 0xDA || buf[1] == 0x01))
        return "Zlib Compressed Save Data";
    return "Generic / Engine Binary Save";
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
        size_t src_off = 0x108, dst_off = 0x114;
        if (in_len <= src_off) return -1;
        work_len = in_len + (dst_off - src_off);
        work = calloc(1, work_len);
        if (!work) return -1;
        memcpy(work, in_buf, src_off);
        memcpy(work + dst_off, in_buf + src_off, in_len - src_off);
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
