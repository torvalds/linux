/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_MACH_GENERIC_READ_FENCE_H
#define __ASM_MACH_GENERIC_READ_FENCE_H

#include <linux/types.h>

/*
 * Called around every MMIO and port read; plat_read_fence_end() runs only
 * when plat_read_fence_begin() returned true.
 */
static inline bool plat_read_fence_begin(unsigned long *flags)
{
	return false;
}

static inline void plat_read_fence_end(unsigned long flags)
{
}

#endif /* __ASM_MACH_GENERIC_READ_FENCE_H */
