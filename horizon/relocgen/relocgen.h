/* Rebuilds the relocations of a 32-bit PE. The output must be equal to relocgen.py's. File: "SGRL",
 * TimeDateStamp, SizeOfImage, ImageBase, size of the blocks, then the .reloc blocks. */
#ifndef RELOCGEN_H
#define RELOCGEN_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 1 = written, 0 = not needed, -1 = error, with the message in err */
int relocgen_sidecar(const char *exe_path, const char *out_dir, char *err, size_t errcap);

/* Same, to a given file. force ignores the relocations the image already has. */
int relocgen_sidecar_file(const char *exe_path, const char *out_path, int force, char *err, size_t errcap);

/* Reads only the headers. 1 = needs a file, 0 = doesn't, -1 = can't read them. */
int relocgen_sidecar_name(const char *exe_path, char *buf, size_t cap);

/* Not thread-safe. */
size_t relocgen_peak_bytes(void);
size_t relocgen_last_count(void);

#ifdef __cplusplus
}
#endif

#endif
