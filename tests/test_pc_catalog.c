#include "pc_catalog.h"
#include "pc_convert.h"
#include <assert.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Minimal HTTP stubs matching main.c signatures for host testing */
void http_send(int sock, const char *status_line, const char *content_type,
               const char *body, int body_len) {
    char hdr[512];
    int hl = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %d\r\n\r\n",
                      status_line, content_type, body_len);
    write(sock, hdr, (size_t)hl);
    if (body && body_len > 0) write(sock, body, (size_t)body_len);
}

void http_json(int sock, const char *json) {
    http_send(sock, "200 OK", "application/json", json, (int)strlen(json));
}

ssize_t recv_all(int sock, void *buf, size_t len) {
    return read(sock, buf, len);
}

void url_param_decode(const char *src, char *dst, size_t dst_sz) {
    size_t n = 0;
    while (*src && *src != '&' && n + 1 < dst_sz) {
        if (*src == '%' && isxdigit((unsigned char)src[1]) && isxdigit((unsigned char)src[2])) {
            char hx[3] = {src[1], src[2], 0};
            dst[n++] = (char)strtol(hx, NULL, 16);
            src += 3;
        } else if (*src == '+') {
            dst[n++] = ' ';
            src++;
        } else {
            dst[n++] = *src++;
        }
    }
    dst[n] = 0;
}

static char *call_route_ex(int locked, const char *method, const char *url, const char *body) {
    int sp[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);
    char req[4096];
    int blen = body ? (int)strlen(body) : 0;
    int rlen = snprintf(req, sizeof(req),
                        "%s %s HTTP/1.1\r\nHost: localhost\r\nContent-Length: %d\r\n\r\n%s",
                        method, url, blen, body ? body : "");
    int handled = locked ? pc_catalog_handle_locked(sp[0], method, url, req, rlen)
                         : pc_catalog_handle(sp[0], method, url, req, rlen);
    assert(handled == 1);
    close(sp[0]);

    size_t cap = 512 * 1024, used = 0;
    char *resp = malloc(cap);
    assert(resp != NULL);
    ssize_t r;
    while ((r = read(sp[1], resp + used, cap - used - 1)) > 0) used += (size_t)r;
    close(sp[1]);
    resp[used] = 0;
    char *sep = strstr(resp, "\r\n\r\n");
    assert(sep != NULL);
    char *out = strdup(sep + 4);
    free(resp);
    return out;
}

static char *call_route(const char *method, const char *url, const char *body) {
    return call_route_ex(0, method, url, body);
}

static char *call_route_locked(const char *method, const char *url, const char *body) {
    return call_route_ex(1, method, url, body);
}

/* Host mocks replicating real PPSA34547 (CONTROL Resonant) PS5 donor slots */
int savehub_probe_title_donors_locked(const char *title_id,
                                      pc_donor_slot_t *donors, int max_donors,
                                      int *out_count, char *err, size_t err_sz) {
    (void)err; (void)err_sz;
    *out_count = 0;
    if (strcmp(title_id, "PPSA34547") == 0 && max_donors >= 2) {
        memset(&donors[0], 0, sizeof(donors[0]));
        donors[0].slot_idx = 0;
        snprintf(donors[0].title_id, sizeof(donors[0].title_id), "PPSA34547");
        snprintf(donors[0].dir_name, sizeof(donors[0].dir_name), "preferences");
        donors[0].usable_bytes = 1600000;
        donors[0].file_count = 2;
        snprintf(donors[0].files[0].rel, sizeof(donors[0].files[0].rel), "data");
        memcpy(donors[0].files[0].head, "\x15\x00\x00\x00q\x00\x00\x00", 8);
        donors[0].files[0].head_len = 8;
        snprintf(donors[0].files[1].rel, sizeof(donors[0].files[1].rel), "savegame");
        memcpy(donors[0].files[1].head, "RMDB\x02\x00\x00\x00", 8);
        donors[0].files[1].head_len = 8;

        memset(&donors[1], 0, sizeof(donors[1]));
        donors[1].slot_idx = 1;
        snprintf(donors[1].title_id, sizeof(donors[1].title_id), "PPSA34547");
        snprintf(donors[1].dir_name, sizeof(donors[1].dir_name), "slot-0");
        donors[1].usable_bytes = 6500000;
        donors[1].file_count = 2;
        snprintf(donors[1].files[0].rel, sizeof(donors[1].files[0].rel), "auto-1-persi-global");
        memcpy(donors[1].files[0].head, "RMDB\x02\x00\x00\x00", 8);
        donors[1].files[0].head_len = 8;
        snprintf(donors[1].files[1].rel, sizeof(donors[1].files[1].rel), "key-2232636970-player");
        memcpy(donors[1].files[1].head, "RMDB\x02\x00\x00\x00", 8);
        donors[1].files[1].head_len = 8;
        *out_count = 2;
    }
    return 0;
}

int savehub_probe_title_donors(const char *title_id,
                               pc_donor_slot_t *donors, int max_donors,
                               int *out_count, char *err, size_t err_sz) {
    return savehub_probe_title_donors_locked(title_id, donors, max_donors, out_count, err, err_sz);
}

int savehub_install_converted_slot_locked(int donor_idx,
                                          const char *pack_files_dir,
                                          const pc_analysis_t *plan,
                                          const char *sub_title,
                                          const char *custom_dir,
                                          char *out_dir, size_t out_dir_sz,
                                          int *out_files, char *err, size_t err_sz) {
    (void)sub_title; (void)custom_dir; (void)err; (void)err_sz;
    assert(donor_idx == 1);
    assert(plan->map_count >= 50);
    for (int i = 0; i < plan->map_count; i++) {
        char p[512];
        snprintf(p, sizeof(p), "%s/%s", pack_files_dir, plan->maps[i].src_rel);
        FILE *f = fopen(p, "rb");
        assert(f != NULL);
        fclose(f);
        assert(strncmp(plan->maps[i].dst_rel, "remote/", 7) != 0);
        assert(strncmp(plan->maps[i].dst_rel, "slot-0_", 7) != 0);
    }
    snprintf(out_dir, out_dir_sz, "slot-1");
    *out_files = plan->map_count;
    return 0;
}

int savehub_snapshot_slot_by_idx(int idx, char *snap_id_out, size_t snap_id_sz,
                                 char *err, size_t err_sz) {
    (void)err; (void)err_sz;
    snprintf(snap_id_out, snap_id_sz, "PPSA34547/mock_snap_%d", idx);
    return 0;
}

int savehub_overwrite_converted_slot_locked(int donor_idx,
                                            const char *pack_files_dir,
                                            const pc_analysis_t *plan,
                                            char *out_slot_dir, size_t out_dir_sz,
                                            int *out_files, char *err, size_t err_sz) {
    (void)pack_files_dir; (void)err; (void)err_sz;
    assert(donor_idx == 1);
    assert(plan->map_count >= 50);
    snprintf(out_slot_dir, out_dir_sz, "slot-0");
    *out_files = plan->map_count;
    return 0;
}

int main(void) {
    system("rm -rf /tmp/test_pc_cat_root");
    pc_catalog_set_root("/tmp/test_pc_cat_root");

    /* 1. Search SaveGame.Pro */
    char *r1 = call_route("GET", "/api/pc_catalog?q=elden+ring&page=1&source=sgp", NULL);
    printf("SGP catalog len=%zu\n", strlen(r1));
    assert(strstr(r1, "\"ok\":true") != NULL);
    assert(strstr(r1, "Elden Ring") != NULL);
    assert(strstr(r1, "wpdmdl=") != NULL);
    free(r1);

    /* 2. Search SaveGameWorld */
    char *r2 = call_route("GET", "/api/pc_catalog?q=last+of+us&page=1&source=sgw", NULL);
    printf("SGW catalog len=%zu\n", strlen(r2));
    assert(strstr(r2, "\"ok\":true") != NULL);
    assert(strstr(r2, "Last of Us") != NULL);
    free(r2);

    /* 3. Resolve SaveGameWorld page */
    char *r3 = call_route("GET", "/api/pc_resolve?url=https%3A%2F%2Fwww.savegameworld.com%2Fpc-the-last-of-us-part-2-savegame%2F", NULL);
    printf("SGW resolve: %s\n", r3);
    assert(strstr(r3, "savedata3.rar") != NULL);
    free(r3);

    /* 4. Download & unpack Elden Ring .7z on disk */
    const char *dl_body = "{\"url\":\"https://savegame.pro/download/pc-elden-ring-savegame/?wpdmdl=14786\",\"title\":\"Elden Ring\",\"variant\":\"100% NG+4\",\"source\":\"savegame.pro\"}";
    char *r4 = call_route("POST", "/api/pc_download", dl_body);
    printf("PC download: %s\n", r4);
    assert(strstr(r4, "\"ok\":true") != NULL);
    assert(strstr(r4, "\"format\":\"7z\"") != NULL);
    assert(strstr(r4, "ER0000.sl2") != NULL);
    assert(strstr(r4, "BND4") != NULL);

    /* Extract pack id from response */
    char *idp = strstr(r4, "\"id\":\"");
    assert(idp != NULL);
    idp += 6;
    char *idq = strchr(idp, '"');
    assert(idq != NULL);
    char id[128] = {0};
    memcpy(id, idp, (size_t)(idq - idp));
    free(r4);

    /* 5. List downloaded packs */
    char *r5 = call_route("GET", "/api/pc_downloads", NULL);
    assert(strstr(r5, id) != NULL);
    assert(strstr(r5, "ER0000.sl2") != NULL);
    free(r5);

    /* 6. Delete pack */
    char del_url[256];
    snprintf(del_url, sizeof(del_url), "/api/pc_download_delete?id=%s", id);
    char *r6 = call_route("POST", del_url, "");
    assert(strstr(r6, "\"ok\":true") != NULL);
    free(r6);

    char *r7 = call_route("GET", "/api/pc_downloads", NULL);
    assert(strstr(r7, id) == NULL);
    free(r7);

    /* 7. Resolve & download Control Resonant + Phantom Blade Zero via moddingfile.com */
    char *r8 = call_route("GET", "/api/pc_resolve?url=https%3A%2F%2Fwww.savegameworld.com%2Fpc-control-resonant-savegame-100%2F", NULL);
    printf("Control Resonant resolve: %s\n", r8);
    assert(strstr(r8, "moddingfile.com") != NULL);
    assert(strstr(r8, "downloadyoutubeimage") == NULL);
    free(r8);

    const char *cr_body = "{\"url\":\"https://moddingfile.com/dl-0sqa013hhe0p/Control_Resonant_saves.rar.html\",\"title\":\"CONTROL Resonant\",\"variant\":\"Control_Resonant_saves.rar\",\"source\":\"savegameworld.com\"}";
    char *r9_start = call_route("POST", "/api/pc_download?async=1", cr_body);
    printf("Control Resonant async start: %s\n", r9_start);
    assert(strstr(r9_start, "\"started\":true") != NULL);
    free(r9_start);

    char *r9 = NULL;
    for (int poll = 0; poll < 240; poll++) {
        usleep(500000);
        char *st = call_route("GET", "/api/pc_download_status", NULL);
        if (strstr(st, "\"running\":false") != NULL) {
            r9 = st;
            break;
        }
        free(st);
    }
    assert(r9 != NULL);
    printf("Control Resonant async done: %s\n", r9);
    assert(strstr(r9, "\"done\":true") != NULL);
    assert(strstr(r9, "\"error\":\"\"") != NULL);
    assert(strstr(r9, "\"format\":\"rar\"") != NULL);
    assert(strstr(r9, "\"filename\":\"Control_Resonant_saves.rar\"") != NULL);

    /* Extract Control Resonant pack_id */
    char *cr_pid_p = strstr(r9, "\"result\":{\"ok\":true,\"id\":\"");
    assert(cr_pid_p != NULL);
    cr_pid_p += strlen("\"result\":{\"ok\":true,\"id\":\"");
    char *cr_pid_q = strchr(cr_pid_p, '"');
    assert(cr_pid_q != NULL);
    char cr_pid[128] = {0};
    memcpy(cr_pid, cr_pid_p, (size_t)(cr_pid_q - cr_pid_p));
    free(r9);
    free(call_route("GET", "/api/pc_download_status?clear=1", NULL));

    /* 8. Probe PS5 donors + Analyze + Install Control Resonant to Brand-New Slot */
    char *rd = call_route_locked("GET", "/api/pc_game_donors?title_id=PPSA34547", NULL);
    printf("CR donors: %s\n", rd);
    assert(strstr(rd, "\"dir_name\":\"slot-0\"") != NULL);
    free(rd);

    char ana_req[256];
    snprintf(ana_req, sizeof(ana_req), "{\"pack_id\":\"%s\",\"title_id\":\"PPSA34547\"}", cr_pid);
    char *ra = call_route_locked("POST", "/api/pc_analyze_pack", ana_req);
    printf("CR analysis: %.500s\n", ra);
    assert(strstr(ra, "\"verdict\":\"ready\"") != NULL);
    assert(strstr(ra, "\"donor_dir\":\"slot-0\"") != NULL);
    assert(strstr(ra, "\"strip_prefix\":\"remote/slot-0_\"") != NULL);
    free(ra);

    char *ri = call_route_locked("POST", "/api/pc_install_converted", ana_req);
    printf("CR install converted: %s\n", ri);
    assert(strstr(ri, "\"ok\":true") != NULL);
    assert(strstr(ri, "\"mode\":\"new_slot\"") != NULL);
    assert(strstr(ri, "\"new_dir\":\"slot-1\"") != NULL);
    free(ri);

    char ow_req[320];
    snprintf(ow_req, sizeof(ow_req), "{\"pack_id\":\"%s\",\"title_id\":\"PPSA34547\",\"overwrite_donor\":1}", cr_pid);
    char *row = call_route_locked("POST", "/api/pc_install_converted", ow_req);
    printf("CR overwrite converted w/ snapshot: %s\n", row);
    assert(strstr(row, "\"ok\":true") != NULL);
    assert(strstr(row, "\"mode\":\"overwrite\"") != NULL);
    assert(strstr(row, "\"new_dir\":\"slot-0\"") != NULL);
    assert(strstr(row, "mock_snap_1") != NULL);
    free(row);

    /* 9. One-click Auto-Test batch workflow for PPSA34547 (reuses cached pack + searches catalog) */
    char *rat_start = call_route("POST", "/api/pc_autotest_game",
                                 "{\"title_id\":\"PPSA34547\",\"title_name\":\"CONTROL Resonant\",\"max_candidates\":4}");
    assert(strstr(rat_start, "\"started\":true") != NULL);
    free(rat_start);

    char *rat = NULL;
    for (int poll = 0; poll < 240; poll++) {
        usleep(250000);
        char *st = call_route("GET", "/api/pc_autotest_status", NULL);
        if (strstr(st, "\"running\":false") != NULL) {
            rat = st;
            break;
        }
        free(st);
    }
    assert(rat != NULL);
    printf("CR autotest done: %s\n", rat);
    assert(strstr(rat, "\"done\":true") != NULL);
    assert(strstr(rat, "\"verdict\":\"ready\"") != NULL);
    assert(strstr(rat, "Best save to run") != NULL);
    free(rat);

    char *r10 = call_route("GET", "/api/pc_resolve?url=https%3A%2F%2Fwww.savegameworld.com%2Fpc-phantom-blade-zero-savegame%2F", NULL);
    printf("PBZ resolve: %s\n", r10);
    assert(strstr(r10, "moddingfile.com") != NULL);
    free(r10);

    char *r11 = call_route("GET", "/api/pc_catalog?q=Phantom+Blade+Zero&page=1&source=sgw", NULL);
    printf("PBZ catalog search len=%zu\n", strlen(r11));
    assert(strstr(r11, "\"ok\":true") != NULL);
    assert(strstr(r11, "Phantom Blade Zero") != NULL);
    free(r11);

    char *r12 = call_route("GET", "/api/pc_download_status", NULL);
    printf("DL status idle: %s\n", r12);
    assert(strstr(r12, "\"ok\":true") != NULL);
    assert(strstr(r12, "\"running\":false") != NULL);
    free(r12);

    system("rm -rf /tmp/test_pc_cat_root");
    printf("All pc_catalog integration tests passed!\n");
    return 0;
}
