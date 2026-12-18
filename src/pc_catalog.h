#ifndef SAVEHUB_PC_CATALOG_H
#define SAVEHUB_PC_CATALOG_H

#include <stddef.h>

/* Handles unlocked /api/pc_* routes (catalog, resolve, downloads, async download, autotest).
 * Returns 1 if handled, 0 otherwise. */
int pc_catalog_handle(int sock, const char *method, const char *url,
                      const char *req, int req_len);

/* Handles g_mtx-locked /api/pc_* routes (game donors, analyze pack, install converted slot).
 * Caller MUST hold g_mtx. Returns 1 if handled, 0 otherwise. */
int pc_catalog_handle_locked(int sock, const char *method, const char *url,
                             const char *req, int req_len);

/* Override storage root (defaults to /data/savehub/pc_downloads; useful for tests). */
void pc_catalog_set_root(const char *root_dir);

#endif
