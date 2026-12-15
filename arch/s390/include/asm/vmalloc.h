#ifndef _ASM_S390_VMALLOC_H
#define _ASM_S390_VMALLOC_H

#include <linux/cpufeature.h>

#define IOREMAP_MAX_ORDER	PUD_SHIFT

#define arch_vmap_pud_supported arch_vmap_pud_supported
static inline bool arch_vmap_pud_supported(pgprot_t prot)
{
	return cpu_has_edat2();
}

#define arch_vmap_pmd_supported arch_vmap_pmd_supported
static inline bool arch_vmap_pmd_supported(pgprot_t prot)
{
	return cpu_has_edat1();
}

#endif /* _ASM_S390_VMALLOC_H */
