#ifndef SAVEHUB_HTTP_FETCH_H
#define SAVEHUB_HTTP_FETCH_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int status_code;
    uint8_t *body;
    size_t body_len;
    char *headers;
    size_t headers_len;
    char error[256];
} savehub_http_resp_t;

int savehub_http_init(char *err, size_t err_sz);

int savehub_http_request(const char *method,
                         const char *url,
                         const char *extra_headers,
                         const void *req_body,
                         size_t req_body_len,
                         size_t max_bytes,
                         savehub_http_resp_t *resp);

typedef int (*savehub_http_progress_fn)(size_t received, int64_t total, void *userdata);

int savehub_http_request_prog(const char *method,
                              const char *url,
                              const char *extra_headers,
                              const void *req_body,
                              size_t req_body_len,
                              size_t max_bytes,
                              int use_garlic_cookies,
                              savehub_http_progress_fn prog_cb,
                              void *prog_ctx,
                              savehub_http_resp_t *resp);

int savehub_http_request_ex(const char *method,
                            const char *url,
                            const char *extra_headers,
                            const void *req_body,
                            size_t req_body_len,
                            size_t max_bytes,
                            int use_garlic_cookies,
                            savehub_http_resp_t *resp);

/* Persist / restore GarlicSaves session cookie on PS5 SSD */
int savehub_garlic_save_cookie(const char *cookie_header);
int savehub_garlic_load_cookie(char *out, size_t cap);
void savehub_garlic_clear_cookie(void);

void savehub_http_free(savehub_http_resp_t *resp);

#endif
