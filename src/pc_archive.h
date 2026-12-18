#ifndef SAVEHUB_PC_ARCHIVE_H
#define SAVEHUB_PC_ARCHIVE_H

#include <stddef.h>
#include <stdint.h>

/* Extract an archive buffer (.7z, .zip, .rar) or raw save file into dest_dir.
 * fmt_out receives "7z", "zip", "rar", or "raw".
 * Returns 0 on success (with *out_files > 0), -1 on error (with message in err). */
int pc_archive_extract_to_dir(const uint8_t *data, size_t len,
                              const char *dest_dir,
                              const char *fallback_name,
                              char *fmt_out, size_t fmt_sz,
                              int *out_files, uint64_t *out_bytes,
                              char *err, size_t err_sz);

#endif
