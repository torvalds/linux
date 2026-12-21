/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_R10K_LLSC_H
#define _ASM_R10K_LLSC_H

#include <linux/types.h>

#ifdef CONFIG_WAR_R10000_LLSC
extern bool r10k_llsc_war;
extern const unsigned long __start___r10k_llsc[], __stop___r10k_llsc[];

void r10k_llsc_note_cpu(unsigned int prid);
void r10k_llsc_init(void);
void r10k_llsc_check_secondary(void);
unsigned int r10k_llsc_patch(const unsigned long *start,
			     const unsigned long *end);
#else
#define r10k_llsc_war	false

static inline void r10k_llsc_note_cpu(unsigned int prid) { }
static inline void r10k_llsc_init(void) { }
static inline void r10k_llsc_check_secondary(void) { }
static inline unsigned int r10k_llsc_patch(const unsigned long *start,
					   const unsigned long *end)
{
	return 0;
}
#endif

#endif /* _ASM_R10K_LLSC_H */
