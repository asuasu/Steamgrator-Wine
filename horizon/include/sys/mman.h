/* sys/mman.h for Horizon (newlib has none): mappings live in the hzposix arena.
 * PROT_EXEC is refused by hzposix (EACCES): native ARM code goes through kaiHEN JIT
 * (virtual.c, see horizon/README.md); guest x86 "executable" pages are plain RW data. */
#ifndef WINE_HORIZON_SYS_MMAN_H
#define WINE_HORIZON_SYS_MMAN_H
#include <stddef.h>
#include <sys/types.h>
#include <hzposix.h>

#define PROT_NONE  HZ_PROT_NONE
#define PROT_READ  HZ_PROT_READ
#define PROT_WRITE HZ_PROT_WRITE
#define PROT_EXEC  HZ_PROT_EXEC

#define MAP_SHARED          HZ_MAP_SHARED
#define MAP_PRIVATE         HZ_MAP_PRIVATE
#define MAP_FIXED           HZ_MAP_FIXED
#define MAP_ANONYMOUS       HZ_MAP_ANONYMOUS
#define MAP_ANON            HZ_MAP_ANONYMOUS
#define MAP_FIXED_NOREPLACE HZ_MAP_FIXED_NOREPLACE
#define MAP_NORESERVE       0x4000  /* Linux value; dropped: the arena commits on demand anyway */
#define MAP_FAILED          HZ_MAP_FAILED

#define MADV_NORMAL   0
#define MADV_WILLNEED 3
#define MADV_DONTNEED 4

static inline void *horizon_mmap( void *addr, size_t len, int prot, int flags, int fd, off_t off )
{
    return hz_mmap( addr, len, prot, flags & ~MAP_NORESERVE, fd, (int64_t)off );
}
static inline int horizon_madvise( void *addr, size_t len, int advice )
{
    (void)addr; (void)len; (void)advice;
    return 0;  /* advisory only; MADV_DONTNEED users in Wine re-map instead */
}
static inline int horizon_mlock( const void *addr, size_t len ) { (void)addr; (void)len; return 0; }
static inline int horizon_munlock( const void *addr, size_t len ) { (void)addr; (void)len; return 0; }

#define mmap     horizon_mmap
#define munmap   hz_munmap
#define mprotect hz_mprotect
#define madvise  horizon_madvise
#define mlock    horizon_mlock
#define munlock  horizon_munlock
#endif
