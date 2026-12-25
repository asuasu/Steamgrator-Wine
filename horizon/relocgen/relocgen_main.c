/* relocgen <exe> <out.sgreloc|outdir> [--force] [-v]
 *
 * Host test driver for the library. An existing directory as out gets <TimeDateStamp>-<SizeOfImage>.sgreloc
 * inside it, like relocgen.py. --force analyses an image that still has its .reloc as if it had none (to
 * compare with relocgen.py on exes that carry the linker's table). -v prints time and peak memory. */
#include "relocgen.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

extern size_t relocgen_debug_oob, relocgen_debug_live;

static double now(void)
{
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    const char *exe = NULL, *out = NULL;
    char err[512], path[4096], name[32];
    int force = 0, verbose = 0, i, k;
    struct stat st;
    double t0;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--force")) force = 1;
        else if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!exe) exe = argv[i];
        else if (!out) out = argv[i];
        else exe = NULL, i = argc;
    }
    if (!exe || !out) {
        fprintf(stderr, "usage: relocgen <exe> <out.sgreloc|outdir> [--force] [-v]\n");
        return 2;
    }
    if (!stat(out, &st) && S_ISDIR(st.st_mode)) {
        if (relocgen_sidecar_name(exe, name, sizeof(name)) < 0) {
            fprintf(stderr, "%s: not a readable PE\n", exe);
            return 1;
        }
        snprintf(path, sizeof(path), "%s/%s", out, name);
        out = path;
    } else if (strlen(out) < 8 || strcmp(out + strlen(out) - 8, ".sgreloc")) {
        fprintf(stderr, "%s: out must end in .sgreloc or be a directory\n", out);
        return 2;
    }
    t0 = now();
    k = relocgen_sidecar_file(exe, out, force, err, sizeof(err));
    if (verbose)
        fprintf(stderr, "time %.3f s, peak %lu bytes allocated, %lu out-of-range bitmap writes, %lu bytes left allocated\n",
                now() - t0, (unsigned long)relocgen_peak_bytes(), (unsigned long)relocgen_debug_oob,
                (unsigned long)relocgen_debug_live);
    if (k < 0) {
        fprintf(stderr, "relocgen: %s\n", err);
        return 1;
    }
    if (k == 0) {
        printf("%s: nothing to do (not i386, or it already has relocations; --force to analyse anyway)\n", exe);
        return 0;
    }
    printf("%s: %lu relocations\n", out, (unsigned long)relocgen_last_count());
    return 0;
}
