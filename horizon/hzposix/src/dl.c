/* dlopen/dlsym over a static registry: everything is linked into one NRO, so "loading" a .so
 * is finding its symbol table by basename. Nothing is ever unloaded. */
#include <stdio.h>
#include <string.h>
#include "backend.h"
#include "hzposix.h"

#define MAX_LIBS 64

struct lib { const char *name; const hz_dl_sym *table; };
static hzb_mutex lock;
static struct lib libs[MAX_LIBS];
static int nlibs;
static struct lib global; /* handle for dlopen(NULL) */
static _Thread_local char err[256];
static _Thread_local int has_err;

static void set_err(const char *fmt, const char *arg)
{
    snprintf(err, sizeof(err), fmt, arg);
    has_err = 1;
}

int hz_dl_register(const char *name, const hz_dl_sym *table)
{
    hzb_mutex_lock(&lock);
    int ok = nlibs < MAX_LIBS;
    if (ok) libs[nlibs++] = (struct lib){ name, table };
    hzb_mutex_unlock(&lock);
    return ok ? 0 : -1;
}

void *hz_dlopen(const char *path, int flags)
{
    (void)flags; /* everything is already bound: LAZY/NOW/GLOBAL/LOCAL make no difference */
    if (!path) return &global;
    const char *base = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    hzb_mutex_lock(&lock);
    struct lib *l = NULL;
    for (int i = 0; i < nlibs && !l; i++)
        if (!strcmp(libs[i].name, base)) l = &libs[i];
    hzb_mutex_unlock(&lock);
    if (!l) set_err("%s: cannot open shared object file: not in the static registry", path);
    return l;
}

static void *lookup(const struct lib *l, const char *sym)
{
    for (const hz_dl_sym *s = l->table; s->name; s++)
        if (!strcmp(s->name, sym)) return s->addr;
    return NULL;
}

void *hz_dlsym(void *handle, const char *sym)
{
    void *addr = NULL;
    hzb_mutex_lock(&lock);
    if (handle == HZ_RTLD_DEFAULT || handle == &global)
        for (int i = 0; i < nlibs && !addr; i++) addr = lookup(&libs[i], sym);
    else
        addr = lookup(handle, sym);
    hzb_mutex_unlock(&lock);
    if (!addr) set_err("undefined symbol: %s", sym);
    return addr;
}

int hz_dlclose(void *handle)
{
    struct lib *l = handle;
    if (!l || (l != &global && (l < libs || l >= libs + MAX_LIBS))) {
        set_err("%s", "invalid handle");
        return -1;
    }
    return 0;
}

const char *hz_dlerror(void)
{
    if (!has_err) return NULL;
    has_err = 0;
    return err;
}
