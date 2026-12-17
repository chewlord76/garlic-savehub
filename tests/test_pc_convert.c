#include "../src/pc_convert.h"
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

int main(void) {
    test_magic_hints();
    test_gtav_shift();
    test_rdr2_shift();
    test_donor_hdr_and_pad();
    printf("All pc_convert unit tests passed!\n");
    return 0;
}
