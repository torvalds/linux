/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_MACH_IP32_READ_FENCE_H
#define __ASM_MACH_IP32_READ_FENCE_H

#include <linux/irqflags.h>
#include <linux/types.h>

extern bool crime_read_fence;
void crime_read_fence_delay(void);

/*
 * CRIME 1.1 can return a PCI read's data again to the next MACE or PCI
 * read issued within about 2us, so each read is followed by 5us with
 * interrupts off.
 */
static inline bool plat_read_fence_begin(unsigned long *flags)
{
	if (!crime_read_fence)
		return false;
	local_irq_save(*flags);
	return true;
}

static inline void plat_read_fence_end(unsigned long flags)
{
	crime_read_fence_delay();
	local_irq_restore(flags);
}

#endif /* __ASM_MACH_IP32_READ_FENCE_H */
