#ifndef SAVEHUB_PC_CONVERT_H
#define SAVEHUB_PC_CONVERT_H

#include <stddef.h>
#include <stdint.h>

#define PC_CONV_MAX_FILES   256
#define PC_CONV_SCAN_FILES  512
#define PC_CONV_MAX_DONORS  16

typedef enum {
    PC_PRESET_RAW = 0,
    PC_PRESET_GTAV_PC_PS = 1,
    PC_PRESET_RDR2_PC_PS = 2,
    PC_PRESET_DONOR_HDR = 3,
    PC_PRESET_STRIP_PREPEND = 4,
    PC_PRESET_GTAV_ENH_PS5 = 5
} pc_preset_t;

typedef enum {
    PC_VERDICT_BLOCKED = 0,
    PC_VERDICT_EXPERIMENTAL = 1,
    PC_VERDICT_READY = 2
} pc_verdict_t;

typedef enum {
    PC_MAP_NONE = 0,
    PC_MAP_DIRECT_RAW = 1,
    PC_MAP_UE_DPX = 2,
    PC_MAP_SINGLE_MAIN = 3,
    PC_MAP_GTAV_PSIN = 4,
    PC_MAP_RDR2_RSAV = 5
} pc_map_strategy_t;

typedef struct {
    char rel[256];
    uint64_t size;
    uint8_t head[292];
    size_t head_len;
} pc_donor_file_t;

typedef struct {
    int slot_idx;
    char title_id[32];
    char dir_name[128];
    int is_ps4;
    uint64_t usable_bytes;
    uint64_t total_payload_bytes;
    int file_count;
    pc_donor_file_t files[PC_CONV_MAX_FILES];
} pc_donor_slot_t;

typedef struct {
    char rel[384];
    uint64_t size;
    uint8_t head[292];
    size_t head_len;
} pc_pack_file_t;

typedef struct {
    char src_rel[384];
    char dst_rel[256];
    uint64_t src_size;
    uint64_t dst_size;
    pc_preset_t preset;
    uint16_t strip_bytes;
} pc_file_mapping_t;

typedef struct {
    pc_verdict_t verdict;
    int score;
    int donor_idx;
    char donor_dir[128];
    pc_map_strategy_t strategy;
    char strategy_label[64];
    char pc_format[64];
    char donor_format[64];
    char strip_prefix[256];
    uint64_t total_mapped_bytes;
    uint64_t donor_usable_bytes;
    int singleton_slot_warn;
    int is_ps4_warn;
    char verdict_label[48];
    char reason[512];
    int map_count;
    pc_file_mapping_t maps[PC_CONV_MAX_FILES];
} pc_analysis_t;

pc_preset_t pc_parse_preset(const char *name);

/* Detect human-readable format hint from magic bytes */
const char *pc_detect_magic_hint(const uint8_t *buf, size_t len);

/* Short format tag for analyzer verdicts & comparison summaries */
void pc_short_magic_label(const uint8_t *buf, size_t len, char *out, size_t cap);

/* Non-zero if a PC archive member is documentation/shortcut/HTML junk rather than a save */
int pc_is_ignored_pack_file(const char *rel, uint64_t size, const uint8_t *head, size_t head_len);

/* Transform a PC save buffer into a PS5-ready payload buffer.
 * Caller must free(*out_buf). Returns 0 on success, -1 on error. */
int pc_transform_save(const uint8_t *in_buf, size_t in_len,
                      pc_preset_t preset,
                      size_t strip_bytes,
                      size_t prepend_bytes,
                      const uint8_t *donor_head, size_t donor_head_len,
                      size_t pad_to_size,
                      uint8_t **out_buf, size_t *out_len);

/* Analyze an unpacked PC file list against a single PS5 donor slot */
void pc_analyze_pack_for_donor(const pc_pack_file_t *pack_files, int pack_count,
                               const pc_donor_slot_t *donor,
                               pc_analysis_t *out);

/* Pick the best-matching PS5 donor slot from donors[0..donor_count-1] */
void pc_analyze_pack_best_donor(const pc_pack_file_t *pack_files, int pack_count,
                                const pc_donor_slot_t *donors, int donor_count,
                                pc_analysis_t *out);

#endif
