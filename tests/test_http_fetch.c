#include "http_fetch.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    savehub_http_resp_t resp;
    int r = savehub_http_request_ex(
        "GET", "https://garlicsaves.com/savedb?q=Grand+Theft+Auto+VI&page=1",
        NULL, NULL, 0, 2 * 1024 * 1024, 0, &resp);
    if (r < 0) {
        fprintf(stderr, "savedb query failed: %s\n", resp.error);
        return 1;
    }
    printf("savedb status=%d bytes=%zu\n", resp.status_code, resp.body_len);
    fflush(stdout);
    assert(resp.status_code == 200);
    assert(resp.body_len > 1000 && strstr((const char *)resp.body, "garlicsaves") != NULL);
    savehub_http_free(&resp);

    /* Unauthenticated /savedb/219/download tests 302 redirect -> /login handling */
    r = savehub_http_request_ex(
        "GET", "https://garlicsaves.com/savedb/219/download",
        NULL, NULL, 0, 2 * 1024 * 1024, 0, &resp);
    if (r < 0) {
        fprintf(stderr, "redirect test failed: %s\n", resp.error);
        return 1;
    }
    printf("download(unauth)->redirect status=%d bytes=%zu\n", resp.status_code, resp.body_len);
    assert(resp.status_code == 200);
    savehub_http_free(&resp);

    /* GitHub Releases redirect check (used by on-console /api/check_update) */
    r = savehub_http_request_ex(
        "GET", "https://github.com/chewlord76/garlic-savehub/releases/latest",
        NULL, NULL, 0, 1024 * 1024, 0, &resp);
    if (r < 0) {
        fprintf(stderr, "github releases test failed: %s\n", resp.error);
        return 1;
    }
    printf("github latest release status=%d bytes=%zu\n", resp.status_code, resp.body_len);
    assert(resp.status_code == 200);
    assert(resp.body_len > 1000 &&
           strstr((const char *)resp.body, "/chewlord76/garlic-savehub/releases/tag/") != NULL);
    savehub_http_free(&resp);

    printf("All BearSSL http_fetch live tests passed!\n");
    return 0;
}
