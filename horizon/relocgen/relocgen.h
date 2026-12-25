/* relocgen: base relocations for a 32-bit PE whose linker stripped them, as a sidecar for Wine on Horizon.
 *
 * A C port of relocgen.py, a PC tool (default path only: no --report, --based-json, --trace, and no
 * rewritten exe). Same decisions, same bytes: the .sgreloc it writes is identical to the Python one.
 * x86 decoding is capstone 5.0.7 (third_party/capstone), the core the Python package capstone 5.0.7 bundles.
 *
 * Sidecar: "SGRL", UINT32 TimeDateStamp, SizeOfImage, ImageBase, size of the blocks, then .reloc blocks
 * (IMAGE_REL_BASED_HIGHLOW), named <TimeDateStamp>-<SizeOfImage>.sgreloc (8 lowercase hex digits each), the
 * name Wine looks up in /steamgrator/relocs (virtual.c, horizon_sidecar_relocs).
 *
 * Never crashes on malformed input: every read is bounds-checked; where the Python tool would raise, this
 * returns -1 with a message. Not thread-safe across calls only in the sense that relocgen_peak_bytes() is a
 * process-wide statistic; each call has its own state otherwise.
 */
#ifndef RELOCGEN_H
#define RELOCGEN_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Reads the PE at exe_path. If it is an i386 image that needs relocations (IMAGE_FILE_RELOCS_STRIPPED, or no
 * base relocation directory: the same test relocgen.py makes), writes <out_dir>/<TimeDateStamp>-<SizeOfImage>.sgreloc
 * and returns 1. Returns 0 when nothing is needed (not i386, or it already has relocations), -1 on error with a
 * message in err (err may be NULL). The file is written to <name>.tmp first and renamed over the final name. */
int relocgen_sidecar(const char *exe_path, const char *out_dir, char *err, size_t errcap);

/* Same, but to an explicit file path. force != 0 skips the "already has relocations" test (the image is analysed
 * as if it had none: what relocbench.py / relocrun.py do with exes that still carry their .reloc). */
int relocgen_sidecar_file(const char *exe_path, const char *out_path, int force, char *err, size_t errcap);

/* Cheap: reads only the headers. Puts "<TimeDateStamp>-<SizeOfImage>.sgreloc" in buf (needs 24 bytes).
 * Returns 1 if the image is i386 and needs a sidecar, 0 if it does not (the name is still filled in when the
 * headers parse), -1 if the headers can't be read (buf then holds ""). */
int relocgen_sidecar_name(const char *exe_path, char *buf, size_t cap);

/* Statistics of the last relocgen_sidecar*() call in this process: peak bytes allocated by relocgen itself
 * (capstone's own few KB not included), number of relocations written. */
size_t relocgen_peak_bytes(void);
size_t relocgen_last_count(void);

#ifdef __cplusplus
}
#endif

#endif
