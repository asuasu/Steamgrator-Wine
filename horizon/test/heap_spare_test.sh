#!/bin/bash
# heap_spare_test.c with the patched allocator, built for the PC. $1: libounce's nx folder
set -e
here=$(cd "$(dirname "$0")" && pwd)
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
mkdir -p "$d/external" "$d/source/switch2" "$d/inc/switch/kernel" "$d/inc/switch2/memory"
cp -r "$1/external/mimalloc" "$d/external/"
cp -r "$1/source/switch2/malloc" "$d/source/switch2/"
patch -s -d "$d" -p1 <"$here/../libounce-malloc.patch"
# x86 has no TPIDRRO_EL0
sed -i 's/__asm__ volatile ("mrs %0, tpidrro_el0" : "=r"(tls));/static __thread _Alignas(512) char self[512]; tls = (uintptr_t)self;/' "$d/source/switch2/malloc/malloc.c"
# the PC's libc would call malloc before the heap is up
sed -i '/^\/\/ C entry points/,$d' "$d/source/switch2/malloc/malloc.c"
cat >"$d/inc/switch/types.h" <<'H'
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
typedef uint64_t u64; typedef uint32_t u32; typedef uint8_t u8; typedef int32_t s32; typedef int64_t s64; typedef uint32_t Result;
H
echo '#include <pthread.h>
typedef pthread_mutex_t Mutex;
#define mutexInit(m) pthread_mutex_init(m, 0)
#define mutexLock pthread_mutex_lock
#define mutexUnlock pthread_mutex_unlock' >"$d/inc/switch/kernel/mutex.h"
echo '#include "switch/types.h"
u64 heapGetTotalSize(void); u64 heapGetFreeSize(void);' >"$d/inc/switch2/memory/heap.h"
mkdir -p "$d/inc/kernel" "$d/inc/arm"
echo '#define R_FAILED(r) ((r) != 0)
#define R_SUCCEEDED(r) ((r) == 0)' >"$d/inc/result.h"
echo '#include "switch/types.h"
#include <sched.h>
#include <time.h>
#define INVALID_HANDLE 0
#define InfoType_RandomEntropy 0
#define svcGetInfo(p, t, h, i) (*(p) = 88172645463325252ull * ((i) + 1), 0)
#define svcOutputDebugString(m, n) fwrite(m, 1, n, stderr)
#define svcSleepThread(n) sched_yield()' >"$d/inc/kernel/svc.h"
echo '#define armGetSystemTick() ((u64)clock())
#define armTicksToNs(t) ((t) * 1000)' >"$d/inc/arm/counter.h"
cp "$here/heap_spare_test.c" "$d/"
gcc -g -O2 -w -mno-avx -D__SWITCH__ -D__SWITCH2__ -DNDEBUG=1 -DMALLOC_C="\"$d/source/switch2/malloc/malloc.c\"" \
    -I"$d/inc" -I"$d/external/mimalloc/include" "$d/heap_spare_test.c" -o "$d/t" -lpthread
"$d/t"; "$d/t" 32; "$d/t" 156
