/* Rebuilds the base relocations of a stripped 32-bit PE. The output must be identical to relocgen.py's.
 * <TimeDateStamp>-<SizeOfImage>.sgreloc (lowercase hex), the name virtual.c looks up:
 * "SGRL", UINT32 TimeDateStamp, SizeOfImage, ImageBase, size of the blocks, then .reloc blocks.
 * Bad input returns -1 with a message. */
#ifndef RELOCGEN_H
#define RELOCGEN_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Writes <out_dir>/<TimeDateStamp>-<SizeOfImage>.sgreloc.
 * 1 = written, 0 = not needed (not i386 or already has relocations), -1 = error, message in err (may be NULL). */
int relocgen_sidecar(const char *exe_path, const char *out_dir, char *err, size_t errcap);

/* Same, to an explicit file path. force != 0 ignores the relocations the image already has. */
int relocgen_sidecar_file(const char *exe_path, const char *out_path, int force, char *err, size_t errcap);

/* Reads only the headers. buf needs 24 bytes.
 * 1 = needs a sidecar, 0 = doesn't (name still filled in if the headers parse), -1 = unreadable headers, buf is
 * "". */
int relocgen_sidecar_name(const char *exe_path, char *buf, size_t cap);

/* Last call in this process, not thread-safe. Capstone's own few KB are not counted. */
size_t relocgen_peak_bytes(void);
size_t relocgen_last_count(void);

#ifdef __cplusplus
}
#endif

#endif
