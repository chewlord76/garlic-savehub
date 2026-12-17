#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../src/sfo_account.h"

static void put_u16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint32_t get_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static void build_test_sfo(const char *path) {
    /* Keys: "DETAIL\0SAVEDATA_DIRECTORY\0SUBTITLE\0" (alphabetical order as in PS4/PS5 SFOs) */
    const char keys[] = "DETAIL\0SAVEDATA_DIRECTORY\0SUBTITLE\0";
    uint16_t key_off[3] = {0, 7, 26};
    uint32_t caps[3] = {64, 32, 32};
    const char *vals[3] = {"Old Detail", "SAVEDATASARC0003", "Moses"};
    uint32_t data_offs[3] = {0, 64, 96};

    uint32_t nent = 3;
    uint32_t key_table = 20 + nent * 16; /* 68 */
    uint32_t key_len_padded = (sizeof(keys) + 3u) & ~3u; /* 36 */
    uint32_t data_table = key_table + key_len_padded; /* 104 */
    uint32_t total = data_table + 128; /* 232 */

    uint8_t *buf = calloc(1, total);
    assert(buf != NULL);

    memcpy(buf, "\0PSF", 4);
    put_u32(buf + 4, 0x00000101u);
    put_u32(buf + 8, key_table);
    put_u32(buf + 12, data_table);
    put_u32(buf + 16, nent);

    for (uint32_t i = 0; i < nent; i++) {
        uint8_t *e = buf + 20 + i * 16;
        put_u16(e + 0, key_off[i]);
        put_u16(e + 2, 0x0204u); /* UTF-8 */
        put_u32(e + 4, (uint32_t)strlen(vals[i]) + 1u);
        put_u32(e + 8, caps[i]);
        put_u32(e + 12, data_offs[i]);
        memcpy(buf + data_table + data_offs[i], vals[i], strlen(vals[i]) + 1u);
    }
    memcpy(buf + key_table, keys, sizeof(keys));

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0);
    assert(write(fd, buf, total) == (ssize_t)total);
    close(fd);
    free(buf);
}

int main(void) {
    const char *path = "/tmp/test_savehub_sfo.bin";
    build_test_sfo(path);

    assert(sfo_patch_utf8(path, "SAVEDATA_DIRECTORY", "SAVEDATASARC0004") == 0);
    assert(sfo_patch_utf8(path, "SUBTITLE", "Lucia 80% Story") == 0);
    /* Test truncation clamp to 64-byte capacity (max 63 chars + NUL) */
    const char *long_det = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA_OVERFLOW";
    assert(sfo_patch_utf8(path, "DETAIL", long_det) == 0);
    /* Missing key must fail cleanly */
    assert(sfo_patch_utf8(path, "NO_SUCH_KEY", "abc") == -1);

    int fd = open(path, O_RDONLY);
    assert(fd >= 0);
    uint8_t buf[512];
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);
    assert(n == 232);

    uint32_t data_table = get_u32(buf + 12);
    /* Entry 0 = DETAIL (size clamped to 64, 63 'A' + NUL) */
    assert(get_u32(buf + 20 + 0 * 16 + 4) == 64);
    assert(strlen((const char *)(buf + data_table + 0)) == 63);
    /* Entry 1 = SAVEDATA_DIRECTORY */
    assert(get_u32(buf + 20 + 1 * 16 + 4) == strlen("SAVEDATASARC0004") + 1);
    assert(strcmp((const char *)(buf + data_table + 64), "SAVEDATASARC0004") == 0);
    /* Entry 2 = SUBTITLE */
    assert(get_u32(buf + 20 + 2 * 16 + 4) == strlen("Lucia 80% Story") + 1);
    assert(strcmp((const char *)(buf + data_table + 96), "Lucia 80% Story") == 0);

    unlink(path);
    printf("All sfo_patch_utf8 tests passed!\n");
    return 0;
}
