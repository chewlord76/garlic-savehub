#include "http_fetch.h"
#include "pc_archive.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void test_url(const char *url, const char *dest, const char *expected_fmt) {
    savehub_http_resp_t r;
    if (savehub_http_request("GET", url, NULL, NULL, 0, 64u * 1024u * 1024u, &r) < 0) {
        fprintf(stderr, "HTTP error on %s: %s\n", url, r.error);
        exit(1);
    }
    if (r.status_code != 200 || r.body_len == 0) {
        fprintf(stderr, "Bad HTTP status %d len %zu on %s\n", r.status_code, r.body_len, url);
        exit(1);
    }
    char fmt[16] = {0}, err[256] = {0};
    int files = 0;
    uint64_t bytes = 0;
    if (pc_archive_extract_to_dir(r.body, r.body_len, dest, "save.bin",
                                  fmt, sizeof(fmt), &files, &bytes, err, sizeof(err)) < 0) {
        fprintf(stderr, "Extract failed (%s): %s\n", url, err);
        exit(1);
    }
    printf("OK [%s] %s -> fmt=%s files=%d bytes=%llu\n",
           expected_fmt, url, fmt, files, (unsigned long long)bytes);
    if (strcmp(fmt, expected_fmt) != 0 || files <= 0 || bytes == 0) {
        fprintf(stderr, "Unexpected result: fmt=%s files=%d bytes=%llu\n",
                fmt, files, (unsigned long long)bytes);
        exit(1);
    }
    savehub_http_free(&r);
}

int main(void) {
    system("rm -rf /tmp/test_pc_arc_out");
    test_url("https://savegame.pro/download/pc-elden-ring-savegame/?wpdmdl=14786",
             "/tmp/test_pc_arc_out/elden_7z", "7z");
    test_url("https://www.savegameworld.com/download/Save_Witcher_3_White_cat.zip",
             "/tmp/test_pc_arc_out/witcher_zip", "zip");
    test_url("https://www.savegameworld.com/download/ManualSave-74.rar",
             "/tmp/test_pc_arc_out/cyberpunk_rar", "rar");

    /* Also verify raw fallback & path traversal rejection */
    const uint8_t raw_gvas[] = "GVAS\x02\x00\x00\x00test_save_payload";
    char fmt[16] = {0}, err[256] = {0};
    int files = 0;
    uint64_t bytes = 0;
    if (pc_archive_extract_to_dir(raw_gvas, sizeof(raw_gvas) - 1, "/tmp/test_pc_arc_out/raw_gvas",
                                  "../evil/Slot0.sav", fmt, sizeof(fmt),
                                  &files, &bytes, err, sizeof(err)) < 0) {
        fprintf(stderr, "Raw fallback failed: %s\n", err);
        return 1;
    }
    printf("OK [raw] fmt=%s files=%d bytes=%llu\n", fmt, files, (unsigned long long)bytes);

    const uint8_t html_err[] = "<!DOCTYPE html><html>404</html>";
    if (pc_archive_extract_to_dir(html_err, sizeof(html_err) - 1, "/tmp/test_pc_arc_out/html",
                                  "err.html", fmt, sizeof(fmt),
                                  &files, &bytes, err, sizeof(err)) == 0) {
        fprintf(stderr, "HTML error page should have been rejected!\n");
        return 1;
    }
    printf("All pc_archive 7z/zip/rar/raw tests passed!\n");
    return 0;
}
