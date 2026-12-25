#include "test.h"

static int add(int a, int b) { return a + b; }
static int answer = 42;

int main(void)
{
    static const hz_dl_sym ntdll[] = { { "add", (void *)add }, { "answer", &answer }, { NULL, NULL } };
    static const hz_dl_sym other[] = { { "only_here", &answer }, { NULL, NULL } };
    assert(hz_dl_register("ntdll.so", ntdll) == 0 && hz_dl_register("win32u.so", other) == 0);

    void *h = hz_dlopen("/usr/lib/wine/aarch64-unix/ntdll.so", HZ_RTLD_NOW);
    assert(h && hz_dlerror() == NULL);
    int (*fn)(int, int) = (int (*)(int, int))hz_dlsym(h, "add");
    assert(fn && fn(2, 3) == 5 && hz_dlsym(h, "answer") == &answer);
    assert(hz_dlsym(h, "only_here") == NULL);
    const char *e = hz_dlerror();
    assert(e && strstr(e, "only_here") && hz_dlerror() == NULL);
    assert(hz_dlsym(HZ_RTLD_DEFAULT, "only_here") == &answer);
    assert(hz_dlsym(hz_dlopen(NULL, HZ_RTLD_LAZY), "add") == (void *)add);
    assert(hz_dlclose(h) == 0);

    assert(hz_dlopen("missing.so", HZ_RTLD_NOW) == NULL);
    e = hz_dlerror();
    assert(e && strstr(e, "missing.so"));
    PASS("dl registry");
    puts("test_dl: all passed");
    return 0;
}
