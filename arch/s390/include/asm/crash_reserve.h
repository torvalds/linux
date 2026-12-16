/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_S390_CRASH_RESERVE_H
#define _ASM_S390_CRASH_RESERVE_H
/*
 * s390 crashkernel alignment and address limits.
 */

#define CRASH_ALIGN		HPAGE_SIZE	/* matches KEXEC_CRASH_MEM_ALIGN */

#define CRASH_ADDR_LOW_MAX	(4UL << 30)	/* 4 GB */
#define CRASH_ADDR_HIGH_MAX	ULONG_MAX

/*
 * s390 keeps its own reserve_crashkernel() and manages its own
 * iomem resources via setup_resources(). Prevent the generic
 * insert_crashkernel_resources() from inserting duplicates.
 */
#define arch_add_crash_res_to_iomem arch_add_crash_res_to_iomem
static inline bool arch_add_crash_res_to_iomem(void)
{
	return false;
}

#endif /* _ASM_S390_CRASH_RESERVE_H */
