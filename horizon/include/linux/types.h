/* linux/types.h for Horizon: so that ntsync_tmp.h (included by ntdll's sync.c and the server's
 * inproc_sync.c) parses. Its ioctls go to hzposix's /dev/ntsync emulation (horizon_ioctl). */
#ifndef WINE_HORIZON_LINUX_TYPES_H
#define WINE_HORIZON_LINUX_TYPES_H
#include <stdint.h>
#include <sys/ioctl.h>
typedef uint8_t __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef uint64_t __u64;
typedef int8_t __s8;
typedef int16_t __s16;
typedef int32_t __s32;
typedef int64_t __s64;
#endif
