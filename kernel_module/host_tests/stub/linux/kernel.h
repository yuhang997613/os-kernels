/* Minimal <linux/kernel.h> stub: only what kuramoto_math.c actually uses. */
#ifndef _STUB_LINUX_KERNEL_H
#define _STUB_LINUX_KERNEL_H

#include <linux/types.h>

/* The kernel exports these as helpers; the host build uses plain division. */
static inline s64 div_s64(s64 a, s64 b) { return b ? a / b : 0; }
static inline u64 div_u64(u64 a, u32 b) { return b ? a / b : 0; }

#endif
