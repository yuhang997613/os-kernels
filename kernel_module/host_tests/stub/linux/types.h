/* Minimal <linux/types.h> stub so kuramoto_math.c can be compiled and
 * tested on the host (no kernel headers, no module build).  Used only by
 * kernel_module/host_tests/ — never by the kernel build. */
#ifndef _STUB_LINUX_TYPES_H
#define _STUB_LINUX_TYPES_H

#include <stdint.h>

typedef uint8_t  u8;
typedef int8_t   s8;
typedef uint16_t u16;
typedef int16_t  s16;
typedef uint32_t u32;
typedef int32_t  s32;
typedef uint64_t u64;
typedef int64_t  s64;

typedef u32 __u32;
typedef s32 __s32;
typedef u64 __u64;
typedef s64 __s64;

#endif
