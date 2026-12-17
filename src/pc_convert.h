#ifndef SAVEHUB_PC_CONVERT_H
#define SAVEHUB_PC_CONVERT_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
    PC_PRESET_RAW = 0,
    PC_PRESET_GTAV_PC_PS = 1,
    PC_PRESET_RDR2_PC_PS = 2,
    PC_PRESET_DONOR_HDR = 3,
    PC_PRESET_STRIP_PREPEND = 4
} pc_preset_t;

pc_preset_t pc_parse_preset(const char *name);

/* Detect human-readable format hint from magic bytes */
const char *pc_detect_magic_hint(const uint8_t *buf, size_t len);

/* Transform a PC save buffer into a PS5-ready payload buffer.
 * Caller must free(*out_buf). Returns 0 on success, -1 on error. */
int pc_transform_save(const uint8_t *in_buf, size_t in_len,
                      pc_preset_t preset,
                      size_t strip_bytes,
                      size_t prepend_bytes,
                      const uint8_t *donor_head, size_t donor_head_len,
                      size_t pad_to_size,
                      uint8_t **out_buf, size_t *out_len);

#endif
