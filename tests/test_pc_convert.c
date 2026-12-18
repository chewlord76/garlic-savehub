#include "../src/pc_convert.h"
#include "bearssl_block.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_magic_hints(void) {
    const uint8_t gvas[8] = {'G','V','A','S',1,0,0,0};
    assert(strstr(pc_detect_magic_hint(gvas, sizeof(gvas)), "Unreal") != NULL);

    const uint8_t bnd4[8] = {'B','N','D','4',0,0,0,0};
    assert(strstr(pc_detect_magic_hint(bnd4, sizeof(bnd4)), "FromSoftware") != NULL);

    uint8_t gtav[0x120];
    memset(gtav, 0, sizeof(gtav));
    memcpy(gtav + 0x108, "PSIN", 4);
    assert(strstr(pc_detect_magic_hint(gtav, sizeof(gtav)), "GTA V PC") != NULL);

    uint8_t rdr2[0x130];
    memset(rdr2, 0, sizeof(rdr2));
    memcpy(rdr2 + 0x110, "RSAV", 4);
    assert(strstr(pc_detect_magic_hint(rdr2, sizeof(rdr2)), "RDR 2 PC") != NULL);
}

static void test_gtav_shift(void) {
    uint8_t pc[0x120];
    memset(pc, 0xAA, 0x108);
    memcpy(pc + 0x108, "PSIN", 4);
    memset(pc + 0x10C, 0xBB, 0x14);

    uint8_t *out = NULL;
    size_t out_len = 0;
    assert(pc_transform_save(pc, sizeof(pc), PC_PRESET_GTAV_PC_PS, 0, 0, NULL, 0, 0, &out, &out_len) == 0);
    assert(out_len == sizeof(pc) + 12);
    assert(memcmp(out + 0x114, "PSIN", 4) == 0);
    for (size_t i = 0x108; i < 0x114; i++) assert(out[i] == 0);
    assert(out[0x118] == 0xBB);
    free(out);
}

static void test_rdr2_shift(void) {
    uint8_t pc[0x130];
    memset(pc, 0x11, 0x110);
    memcpy(pc + 0x110, "RSAV", 4);
    memset(pc + 0x114, 0x22, 0x1C);

    uint8_t *out = NULL;
    size_t out_len = 0;
    assert(pc_transform_save(pc, sizeof(pc), PC_PRESET_RDR2_PC_PS, 0, 0, NULL, 0, 0, &out, &out_len) == 0);
    assert(out_len == sizeof(pc) + 16);
    assert(memcmp(out + 0x120, "RSAV", 4) == 0);
    for (size_t i = 0x110; i < 0x120; i++) assert(out[i] == 0);
    assert(out[0x124] == 0x22);
    free(out);
}

static void test_donor_hdr_and_pad(void) {
    const uint8_t pc[10] = {1,2,3,4,5,6,7,8,9,10};
    const uint8_t donor[4] = {0xDE,0xAD,0xBE,0xEF};
    uint8_t *out = NULL;
    size_t out_len = 0;
    assert(pc_transform_save(pc, sizeof(pc), PC_PRESET_DONOR_HDR, 2, 4, donor, sizeof(donor), 16, &out, &out_len) == 0);
    assert(out_len == 16);
    assert(memcmp(out, donor, 4) == 0);
    assert(out[4] == 3 && out[11] == 10);
    assert(out[12] == 0 && out[15] == 0);
    free(out);
}

static void test_control_resonant_analysis(void) {
    pc_donor_slot_t *donors = calloc(2, sizeof(pc_donor_slot_t));
    assert(donors != NULL);

    /* Donor 0: preferences */
    donors[0].slot_idx = 0;
    snprintf(donors[0].title_id, sizeof(donors[0].title_id), "PPSA34547");
    snprintf(donors[0].dir_name, sizeof(donors[0].dir_name), "preferences");
    donors[0].usable_bytes = 1600000;
    donors[0].file_count = 2;
    snprintf(donors[0].files[0].rel, sizeof(donors[0].files[0].rel), "data");
    donors[0].files[0].size = 2359;
    memcpy(donors[0].files[0].head, "\x15\x00\x00\x00q\x00\x00\x00", 8);
    donors[0].files[0].head_len = 8;
    snprintf(donors[0].files[1].rel, sizeof(donors[0].files[1].rel), "savegame");
    donors[0].files[1].size = 55;
    memcpy(donors[0].files[1].head, "RMDB\x02\x00\x00\x00", 8);
    donors[0].files[1].head_len = 8;

    /* Donor 1: slot-0 */
    donors[1].slot_idx = 1;
    snprintf(donors[1].title_id, sizeof(donors[1].title_id), "PPSA34547");
    snprintf(donors[1].dir_name, sizeof(donors[1].dir_name), "slot-0");
    donors[1].usable_bytes = 6500000;
    donors[1].file_count = 3;
    snprintf(donors[1].files[0].rel, sizeof(donors[1].files[0].rel), "auto-1-persi-global");
    donors[1].files[0].size = 17425;
    memcpy(donors[1].files[0].head, "RMDB\x02\x00\x00\x00", 8);
    donors[1].files[0].head_len = 8;
    snprintf(donors[1].files[1].rel, sizeof(donors[1].files[1].rel), "auto-1-player");
    donors[1].files[1].size = 68;
    memcpy(donors[1].files[1].head, "RMDB\x02\x00\x00\x00", 8);
    donors[1].files[1].head_len = 8;
    snprintf(donors[1].files[2].rel, sizeof(donors[1].files[2].rel), "key-2232636970-player");
    donors[1].files[2].size = 68;
    memcpy(donors[1].files[2].head, "RMDB\x02\x00\x00\x00", 8);
    donors[1].files[2].head_len = 8;

    pc_pack_file_t *pack = calloc(5, sizeof(pc_pack_file_t));
    assert(pack != NULL);
    snprintf(pack[0].rel, sizeof(pack[0].rel), "remote/preferences_data");
    pack[0].size = 2359;
    memcpy(pack[0].head, "\x15\x00\x00\x00q\x00\x00\x00", 8);
    pack[0].head_len = 8;

    snprintf(pack[1].rel, sizeof(pack[1].rel), "remote/slot-0_auto-0-player");
    pack[1].size = 68;
    memcpy(pack[1].head, "RMDB\x02\x00\x00\x00", 8);
    pack[1].head_len = 8;

    snprintf(pack[2].rel, sizeof(pack[2].rel), "remote/slot-0_auto-1-persi-global");
    pack[2].size = 66800;
    memcpy(pack[2].head, "RMDB\x02\x00\x00\x00", 8);
    pack[2].head_len = 8;

    snprintf(pack[3].rel, sizeof(pack[3].rel), "remote/slot-0_key-2232636970-player");
    pack[3].size = 68;
    memcpy(pack[3].head, "RMDB\x02\x00\x00\x00", 8);
    pack[3].head_len = 8;

    snprintf(pack[4].rel, sizeof(pack[4].rel), "Readme.txt");
    pack[4].size = 120;

    pc_analysis_t *res = calloc(1, sizeof(*res));
    pc_analyze_pack_best_donor(pack, 5, donors, 2, res);
    assert(res->verdict == PC_VERDICT_READY);
    assert(res->donor_idx == 1);
    assert(strcmp(res->donor_dir, "slot-0") == 0);
    assert(strcmp(res->strip_prefix, "remote/slot-0_") == 0);
    assert(res->map_count == 3);
    assert(strcmp(res->maps[0].dst_rel, "auto-0-player") == 0);
    assert(strcmp(res->maps[1].dst_rel, "auto-1-persi-global") == 0);

    free(res);
    free(pack);
    free(donors);
}

static void test_ue_dpx_and_limits(void) {
    pc_donor_slot_t *donor = calloc(1, sizeof(*donor));
    pc_pack_file_t *pack = calloc(2, sizeof(*pack));
    pc_analysis_t *res = calloc(1, sizeof(*res));

    donor->slot_idx = 15;
    snprintf(donor->dir_name, sizeof(donor->dir_name), "PBZSaveGame");
    donor->usable_bytes = 50000000;
    donor->file_count = 1;
    snprintf(donor->files[0].rel, sizeof(donor->files[0].rel), "ue4savegame.dpx.sav");
    donor->files[0].size = 70611;
    memcpy(donor->files[0].head, "GVAS\x03\x00\x00\x00", 8);
    donor->files[0].head_len = 8;

    snprintf(pack[0].rel, sizeof(pack[0].rel), "SaveGames/Settings.sav");
    pack[0].size = 1024;
    memcpy(pack[0].head, "GVAS\x03\x00\x00\x00", 8);
    pack[0].head_len = 8;

    snprintf(pack[1].rel, sizeof(pack[1].rel), "SaveGames/Slot0.sav");
    pack[1].size = 80000;
    memcpy(pack[1].head, "GVAS\x03\x00\x00\x00", 8);
    pack[1].head_len = 8;

    pc_analyze_pack_for_donor(pack, 2, donor, res);
    assert(res->verdict == PC_VERDICT_READY);
    assert(res->strategy == PC_MAP_UE_DPX);
    assert(strcmp(res->maps[0].src_rel, "SaveGames/Slot0.sav") == 0);
    assert(strcmp(res->maps[0].dst_rel, "ue4savegame.dpx.sav") == 0);
    assert(res->singleton_slot_warn == 1);

    /* Custom PBZS header vs PC GVAS -> Experimental */
    memcpy(donor->files[0].head, "PBZS\x03\x01\x06\x00", 8);
    pc_analyze_pack_for_donor(pack, 2, donor, res);
    assert(res->verdict == PC_VERDICT_EXPERIMENTAL);

    /* Exceeds PFS capacity -> Blocked */
    donor->usable_bytes = 40000;
    pc_analyze_pack_for_donor(pack, 2, donor, res);
    assert(res->verdict == PC_VERDICT_BLOCKED);

    free(res);
    free(pack);
    free(donor);
}

static uint32_t test_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void test_wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFF);
    p[1] = (uint8_t)((v >> 16) & 0xFF);
    p[2] = (uint8_t)((v >> 8) & 0xFF);
    p[3] = (uint8_t)(v & 0xFF);
}

static uint32_t test_joaat(const uint8_t *d, size_t len, uint32_t seed) {
    uint32_t h = seed;
    for (size_t i = 0; i < len; i++) {
        h += (uint32_t)(int32_t)(int8_t)d[i];
        h += (h << 10);
        h ^= (h >> 6);
    }
    h += (h << 3);
    h ^= (h >> 11);
    h += (h << 15);
    return h;
}

static void test_aes_ecb(const uint8_t key[32], int decrypt, uint8_t *buf, size_t len) {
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

static void test_gtav_enh_aes_and_chks(void) {
    static const uint8_t pc_key[32] = {
        0x46, 0xed, 0x8d, 0x3f, 0x94, 0x35, 0xe4, 0xec,
        0x12, 0x2c, 0xb2, 0xe2, 0xaf, 0x97, 0xc5, 0x7e,
        0x4c, 0x5a, 0x8c, 0x30, 0x92, 0xc7, 0x84, 0x4e,
        0x11, 0xc6, 0x86, 0xff, 0x41, 0xdf, 0x41, 0x0f
    };
    static const uint8_t ps5_key[32] = {
        0x16, 0x85, 0xff, 0xa3, 0x8d, 0x01, 0x0f, 0x0d,
        0xfe, 0x66, 0x1c, 0xf9, 0xb5, 0x57, 0x2c, 0x50,
        0x0d, 0x80, 0x26, 0x48, 0xdb, 0x37, 0xb9, 0xed,
        0x0f, 0x48, 0xc5, 0x73, 0x42, 0xc0, 0x22, 0xf5
    };

    /* Build synthetic GTA V Enhanced PC save (0x108 hdr + 48B AES-256-ECB PSO payload) */
    uint8_t pc_save[0x108 + 48];
    memset(pc_save, 0, sizeof(pc_save));
    test_wr_be32(pc_save, 1);
    const char *ttl = "Vinewood Hills";
    for (size_t i = 0; ttl[i]; i++) pc_save[4 + i * 2] = (uint8_t)ttl[i];
    test_wr_be32(pc_save + 0x104, test_joaat(pc_save + 4, 0x100, 0x009DBEE6u));

    uint8_t pso[48];
    memset(pso, 'p', sizeof(pso));
    memcpy(pso, "PSIN\x00\x00\x00\x10" "DATA1234", 16);
    memcpy(pso + 16, "CHKS\x00\x00\x00\x14\x00\x00\x00\x00\x00\x00\x00\x00\xDE\xAD\xBE\xEF", 20);
    memcpy(pc_save + 0x108, pso, sizeof(pso));
    test_aes_ecb(pc_key, 0, pc_save + 0x108, sizeof(pso));

    /* Build PS5 encrypted donor header (memory.dat) */
    pc_donor_slot_t *donor = calloc(1, sizeof(*donor));
    pc_pack_file_t *pack = calloc(1, sizeof(*pack));
    pc_analysis_t *res = calloc(1, sizeof(*res));
    donor->slot_idx = 1;
    snprintf(donor->title_id, sizeof(donor->title_id), "PPSA03420");
    snprintf(donor->dir_name, sizeof(donor->dir_name), "SGTA50000");
    donor->usable_bytes = 2000000;
    donor->file_count = 1;
    snprintf(donor->files[0].rel, sizeof(donor->files[0].rel), "memory.dat");
    donor->files[0].size = 0x100000;
    memcpy(donor->files[0].head, pc_save, 0x108);
    uint8_t ps5_blk[16] = {'P','S','I','N',0,0,0,1,2,3,4,5,6,7,8,9};
    test_aes_ecb(ps5_key, 0, ps5_blk, 16);
    memcpy(donor->files[0].head + 0x114, ps5_blk, 16);
    donor->files[0].head_len = 0x124;

    snprintf(pack[0].rel, sizeof(pack[0].rel), "SGTA50001");
    pack[0].size = sizeof(pc_save);
    memcpy(pack[0].head, pc_save, 0x124);
    pack[0].head_len = 0x124;

    pc_analyze_pack_for_donor(pack, 1, donor, res);
    assert(res->verdict == PC_VERDICT_READY);
    assert(res->maps[0].preset == PC_PRESET_GTAV_ENH_PS5);
    assert(res->maps[0].dst_size == 0x100000);

    /* Execute full AES + CHKS conversion */
    uint8_t *ps5_out = NULL;
    size_t ps5_len = 0;
    assert(pc_transform_save(pc_save, sizeof(pc_save), PC_PRESET_GTAV_ENH_PS5,
                             0, 0, NULL, 0, 0, &ps5_out, &ps5_len) == 0);
    assert(ps5_len == 0x100000);
    assert(test_be32(ps5_out + 0x104) == test_joaat(ps5_out + 4, 0x100, 0x009DBEE6u));
    uint32_t enc_len = test_be32(ps5_out + 0x108);
    assert(enc_len == 48);

    uint8_t dec[48];
    memcpy(dec, ps5_out + 0x114, 48);
    test_aes_ecb(ps5_key, 1, dec, 48);
    assert(memcmp(dec, "PSIN", 4) == 0);
    assert(test_be32(dec + 16 + 8) == 36);
    uint8_t chks_verify[36];
    memcpy(chks_verify, dec, 36);
    memset(chks_verify + 16 + 8, 0, 8);
    assert(test_be32(dec + 16 + 12) == test_joaat(chks_verify, 36, 0x3FAC7125u));
    assert(memcmp(dec + 32, "\xDE\xAD\xBE\xEF", 4) == 0);
    for (size_t i = 36; i < 48; i++) assert(dec[i] == 'p');
    free(ps5_out);

    /* Legacy unknown-key GTA V save must be BLOCKED cleanly */
    memset(pack[0].head + 0x108, 0x55, 16);
    pc_analyze_pack_for_donor(pack, 1, donor, res);
    assert(res->verdict == PC_VERDICT_BLOCKED);

    free(res);
    free(pack);
    free(donor);
}

static void test_engines_embedded_gvas_and_ps4(void) {
    pc_donor_slot_t *donor = calloc(1, sizeof(*donor));
    pc_pack_file_t *pack = calloc(1, sizeof(*pack));
    pc_analysis_t *res = calloc(1, sizeof(*res));

    /* 1. Embedded GVAS (+16B PC prefix) -> Raw PS4/PS5 GVAS */
    donor->slot_idx = 0;
    donor->is_ps4 = 1;
    snprintf(donor->dir_name, sizeof(donor->dir_name), "SaveSlot0");
    donor->usable_bytes = 5000000;
    donor->file_count = 1;
    snprintf(donor->files[0].rel, sizeof(donor->files[0].rel), "Save0.sav");
    donor->files[0].size = 4096;
    memcpy(donor->files[0].head, "GVAS\x03\x00\x00\x00", 8);
    donor->files[0].head_len = 8;

    snprintf(pack[0].rel, sizeof(pack[0].rel), "slot0.sav");
    pack[0].size = 2048;
    memset(pack[0].head, 0x77, 16);
    memcpy(pack[0].head + 16, "GVAS\x02\x00\x00\x00", 8);
    pack[0].head_len = 24;

    pc_analyze_pack_for_donor(pack, 1, donor, res);
    assert(res->verdict == PC_VERDICT_READY);
    assert(res->maps[0].preset == PC_PRESET_STRIP_PREPEND);
    assert(res->maps[0].strip_bytes == 16);
    assert(res->maps[0].dst_size == 2032);
    assert(strstr(res->reason, "only supports PS5") == NULL);

    uint8_t src_emb[32];
    memset(src_emb, 0xAA, 16);
    memcpy(src_emb + 16, "GVAS\x02\x00\x00\x00" "ABCDEFGH", 16);
    uint8_t *out = NULL;
    size_t out_len = 0;
    assert(pc_transform_save(src_emb, sizeof(src_emb), res->maps[0].preset,
                             res->maps[0].strip_bytes, 0, NULL, 0, 0, &out, &out_len) == 0);
    assert(out_len == 16 && memcmp(out, "GVAS\x02\x00\x00\x00", 8) == 0);
    free(out);

    /* 2. Larian LSPK (Baldur's Gate 3) -> READY */
    memcpy(donor->files[0].head, "LSPK\x12\x00\x00\x00", 8);
    memcpy(pack[0].head, "LSPK\x12\x00\x00\x00", 8);
    pack[0].head_len = 8;
    snprintf(pack[0].rel, sizeof(pack[0].rel), "Story.lsv");
    pc_analyze_pack_for_donor(pack, 1, donor, res);
    assert(res->verdict == PC_VERDICT_READY);

    /* 3. Capcom RE Engine DSSS -> EXPERIMENTAL with SteamID notice */
    memcpy(donor->files[0].head, "DSSS\x01\x00\x00\x00", 8);
    memcpy(pack[0].head, "DSSS\x01\x00\x00\x00", 8);
    snprintf(pack[0].rel, sizeof(pack[0].rel), "data000.bin");
    pc_analyze_pack_for_donor(pack, 1, donor, res);
    assert(res->verdict == PC_VERDICT_EXPERIMENTAL);
    assert(strstr(res->reason, "SteamID") != NULL);

    free(res);
    free(pack);
    free(donor);
}

int main(void) {
    test_magic_hints();
    test_gtav_shift();
    test_rdr2_shift();
    test_donor_hdr_and_pad();
    test_control_resonant_analysis();
    test_ue_dpx_and_limits();
    test_gtav_enh_aes_and_chks();
    test_engines_embedded_gvas_and_ps4();
    printf("All pc_convert unit tests passed!\n");
    return 0;
}
