#ifndef SAVEHUB_EXT_H
#define SAVEHUB_EXT_H

#include <stddef.h>
#include <stdint.h>

/* Returns 1 if the request was handled by SaveHub extensions, 0 otherwise.
 * Called WITHOUT g_mtx held for fast/network routes or WITH g_mtx for mount routes;
 * savehub_ext_handle_unlocked vs savehub_ext_handle_locked keeps locking explicit. */
int savehub_ext_handle_unlocked(int sock, const char *method, const char *url,
                                const char *req, int req_len, char *iobuf);
int savehub_ext_handle_locked(int sock, const char *method, const char *url,
                              const char *req, int req_len, char *iobuf);

/* Launch PS5 WebBrowser pointing at the local SaveHub UI */
int savehub_launch_browser(int port);

/* Synchronous klog + O_SYNC disk trace for kernel-panic isolation */
void savehub_trace(int delay_ms, const char *fmt, ...);

/* Read-only / scratch-copy mount stage probe implemented in main.c */
int savehub_diag_probe(int idx, int max_stage, char *report, size_t cap);

/* Inject a ZIP buffer into an already-mounted save root (with SLAYER1->ASAV & slot map) */
int savehub_inject_zip_buf(const char *mount_root, const uint8_t *zip_data, size_t zip_len,
                           int keep_sfo, int donor_is_asav, const char *forced_target_name,
                           int *injected_count, char *err, size_t err_sz);

/* Inspect a ZIP buffer in RAM to extract its dec/root prefix, single payload name, param.sfo, icon0.png */
int savehub_inspect_zip_metadata(const uint8_t *zip_data, size_t zip_len,
                                 char *dir_hint, size_t dir_hint_sz,
                                 char *payload_name, size_t payload_name_sz,
                                 uint8_t **out_sfo, size_t *out_sfo_len,
                                 uint8_t **out_icon, size_t *out_icon_len);

/* Create a brand-new unused PS5 save slot from donor_idx geometry + keystone and install ZIP */
int savehub_create_new_slot_and_install(int donor_idx, const uint8_t *zip_data, size_t zip_len,
                                        int entry_id, const char *custom_dir,
                                        char *out_dir, size_t out_dir_sz,
                                        int *out_files, char *err, size_t err_sz);

#endif
