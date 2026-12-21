// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright IBM Corp. 2011
 * Author(s): Jan Glauber <jang@linux.vnet.ibm.com>
 */
#include <linux/cpufeature.h>
#include <linux/hugetlb.h>
#include <linux/proc_fs.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <asm/cacheflush.h>
#include <asm/facility.h>
#include <asm/pgalloc.h>
#include <asm/kfence.h>
#include <asm/page.h>
#include <asm/asm.h>
#include <asm/set_memory.h>

void __storage_key_init_range(unsigned long start, unsigned long end)
{
	unsigned long boundary, size;

	while (start < end) {
		if (cpu_has_edat1()) {
			/* set storage keys for a 1MB frame */
			size = 1UL << 20;
			boundary = (start + size) & ~(size - 1);
			if (boundary <= end) {
				do {
					start = sske_frame(start, PAGE_DEFAULT_KEY);
				} while (start < boundary);
				continue;
			}
		}
		page_set_storage_key(start, PAGE_DEFAULT_KEY, 1);
		start += PAGE_SIZE;
	}
}

#ifdef CONFIG_PROC_FS
atomic_long_t __bootdata_preserved(direct_pages_count[PG_DIRECT_MAP_MAX]);

void arch_report_meminfo(struct seq_file *m)
{
	seq_printf(m, "DirectMap4k:    %8lu kB\n",
		   atomic_long_read(&direct_pages_count[PG_DIRECT_MAP_4K]) << 2);
	seq_printf(m, "DirectMap1M:    %8lu kB\n",
		   atomic_long_read(&direct_pages_count[PG_DIRECT_MAP_1M]) << 10);
	seq_printf(m, "DirectMap2G:    %8lu kB\n",
		   atomic_long_read(&direct_pages_count[PG_DIRECT_MAP_2G]) << 21);
}
#endif /* CONFIG_PROC_FS */

unsigned long pgt_replace(unsigned long *entry, unsigned long new,
			  unsigned long addr, unsigned long dtt)
{
	unsigned long *table, mask, old;

	old = *entry;
	if (old == new)
		return old;
	if (cpu_has_edat2()) {
		mask = 0;
		switch (dtt) {
		case CRDTE_DTT_REGION1:
			mask = ~(PTRS_PER_PGD * sizeof(pgd_t) - 1);
			break;
		case CRDTE_DTT_REGION2:
			mask = ~(PTRS_PER_P4D * sizeof(p4d_t) - 1);
			break;
		case CRDTE_DTT_REGION3:
			mask = ~(PTRS_PER_PUD * sizeof(pud_t) - 1);
			break;
		case CRDTE_DTT_SEGMENT:
			mask = ~(PTRS_PER_PMD * sizeof(pmd_t) - 1);
			break;
		case CRDTE_DTT_PAGE:
			mask = ~(PTRS_PER_PTE * sizeof(pte_t) - 1);
			break;
		}
		table = (unsigned long *)((unsigned long)entry & mask);
		crdte(old, new, table, dtt, addr, get_lowcore()->kernel_asce.val);
	} else {
		cspg(entry, old, new);
	}
	return old;
}

static bool is_identity_range(unsigned long addr, unsigned long end)
{
	unsigned long identity_end = __identity_base + ident_map_size;

	return addr >= __identity_base && end <= identity_end;
}

/* Page tables have no table type bits, use a fake type */
#define _PAGE_ENTRY_TYPE	(-1)

static unsigned long pgt_apply_perm(unsigned long val, unsigned long flags, int type)
{
	unsigned long protect, write, noexec, invalid, mask, def;

	switch (type) {
	case _PAGE_ENTRY_TYPE:
		protect = _PAGE_PROTECT;
		write = _PAGE_WRITE | _PAGE_DIRTY;
		noexec = _PAGE_NOEXEC;
		invalid = _PAGE_INVALID;
		mask = PAGE_MASK | _PAGE_KERNEL_4K;
		def = pgprot_val(PAGE_KERNEL);
		break;
	case _SEGMENT_ENTRY_TYPE:
		protect = _SEGMENT_ENTRY_PROTECT;
		write = _SEGMENT_ENTRY_WRITE | _SEGMENT_ENTRY_DIRTY;
		noexec = _SEGMENT_ENTRY_NOEXEC;
		invalid = _SEGMENT_ENTRY_INVALID;
		mask = PMD_MASK;
		def = pgprot_val(SEGMENT_KERNEL);
		break;
	case _REGION_ENTRY_TYPE_R3:
		protect = _REGION_ENTRY_PROTECT;
		write = _REGION3_ENTRY_WRITE | _REGION3_ENTRY_DIRTY;
		noexec = _REGION_ENTRY_NOEXEC;
		invalid = _REGION_ENTRY_INVALID;
		mask = PUD_MASK;
		def = pgprot_val(REGION3_KERNEL);
		break;
	}
	if (flags & SET_MEMORY_RO)
		val = (val & ~write) | protect;
	else if (flags & SET_MEMORY_RW)
		val = (val | write) & ~protect;
	if (flags & SET_MEMORY_NX)
		val |= noexec;
	else if (flags & SET_MEMORY_X)
		val &= ~noexec;
	if (flags & SET_MEMORY_INV)
		val |= invalid;
	else if (flags & SET_MEMORY_DEF)
		val = (val & mask) | def;
	if (flags & SET_MEMORY_4K) {
		if (type == _PAGE_ENTRY_TYPE)
			val |= _PAGE_KERNEL_4K;
	}
	return val;
}

static pte_t pte_apply_flags(pte_t pte, unsigned long flags)
{
	return __pte(pgt_apply_perm(pte_val(pte), flags, _PAGE_ENTRY_TYPE));
}

static pmd_t pmd_apply_flags(pmd_t pmd, unsigned long flags)
{
	return __pmd(pgt_apply_perm(pmd_val(pmd), flags, _SEGMENT_ENTRY_TYPE));
}

static pud_t pud_apply_flags(pud_t pud, unsigned long flags)
{
	return __pud(pgt_apply_perm(pud_val(pud), flags, _REGION_ENTRY_TYPE_R3));
}

static int walk_pte_level(pmd_t *pmdp, unsigned long addr, unsigned long end,
			  unsigned long flags)
{
	pte_t *ptep, new;

	ptep = pte_offset_kernel(pmdp, addr);
	do {
		new = ptep_get(ptep);
		if (pte_none(new)) {
			if (!is_identity_range(addr, addr + PAGE_SIZE))
				return -EINVAL;
			goto skip;
		}
		new = pte_apply_flags(new, flags);
		if (flags == SET_MEMORY_4K)
			set_pte(ptep, new);
		else
			ptep_replace_kernel(ptep, new, addr);
skip:
		ptep++;
		addr += PAGE_SIZE;
	} while (addr < end);
	return 0;
}

static bool is_direct_map_addr(unsigned long addr)
{
	return addr >= __identity_base && addr - __identity_base < max_mappable;
}

/* Only the direct mapping is accounted in direct_pages_count[] */
static void update_direct_map_count(unsigned long addr, int level, long count)
{
	if (is_direct_map_addr(addr))
		update_page_count(level, count);
}

static int split_pmd_page(pmd_t *pmdp, unsigned long addr)
{
	unsigned long pte_addr, prot;
	pte_t *pt_dir, *ptep;
	pmd_t new, pmd;
	int i, ro, nx;

	pt_dir = vmem_pte_alloc();
	if (!pt_dir)
		return -ENOMEM;
	pmd = pmdp_get(pmdp);
	pte_addr = pmd_pfn(pmd) << PAGE_SHIFT;
	ro = !!(pmd_val(pmd) & _SEGMENT_ENTRY_PROTECT);
	nx = !!(pmd_val(pmd) & _SEGMENT_ENTRY_NOEXEC);
	prot = pgprot_val(ro ? PAGE_KERNEL_RO : PAGE_KERNEL);
	if (!nx)
		prot &= ~_PAGE_NOEXEC;
	ptep = pt_dir;
	for (i = 0; i < PTRS_PER_PTE; i++) {
		set_pte(ptep, __pte(pte_addr | prot));
		pte_addr += PAGE_SIZE;
		ptep++;
	}
	new = __pmd(__pa(pt_dir) | _SEGMENT_ENTRY);
	pmdp_replace_kernel(pmdp, new, addr);
	update_direct_map_count(addr, PG_DIRECT_MAP_4K, PTRS_PER_PTE);
	update_direct_map_count(addr, PG_DIRECT_MAP_1M, -1);
	return 0;
}

static int walk_pmd_level(pud_t *pudp, unsigned long addr, unsigned long end,
			  unsigned long flags)
{
	pmd_t *pmdp, pmd, new;
	unsigned long next;
	bool need_split;
	int rc = 0;

	pmdp = pmd_offset(pudp, addr);
	do {
		pmd = pmdp_get(pmdp);
		next = pmd_addr_end(addr, end);
		if (pmd_none(pmd)) {
			if (!is_identity_range(addr, next))
				return -EINVAL;
			goto skip;
		}
		if (pmd_leaf(pmd)) {
			new = pmd_apply_flags(pmd, flags);
			need_split = flags & SET_MEMORY_4K;
			if (pmd_val(new) != pmd_val(pmd)) {
				need_split |= addr & ~PMD_MASK;
				need_split |= addr + PMD_SIZE > next;
			}
			if (need_split) {
				rc = split_pmd_page(pmdp, addr);
				if (rc)
					return rc;
				continue;
			}
			pmdp_replace_kernel(pmdp, new, addr);
		} else {
			rc = walk_pte_level(pmdp, addr, next, flags);
			if (rc)
				return rc;
		}
skip:
		pmdp++;
		addr = next;
	} while (addr < end);
	return rc;
}

int split_pud_page(pud_t *pudp, unsigned long addr)
{
	unsigned long pmd_addr, prot;
	pmd_t *pm_dir, *pmdp;
	pud_t new, pud;
	int i, ro, nx;

	pm_dir = vmem_crst_alloc(_SEGMENT_ENTRY_EMPTY);
	if (!pm_dir)
		return -ENOMEM;
	pud = pudp_get(pudp);
	pmd_addr = pud_pfn(pud) << PAGE_SHIFT;
	ro = !!(pud_val(pud) & _REGION_ENTRY_PROTECT);
	nx = !!(pud_val(pud) & _REGION_ENTRY_NOEXEC);
	prot = pgprot_val(ro ? SEGMENT_KERNEL_RO : SEGMENT_KERNEL);
	if (!nx)
		prot &= ~_SEGMENT_ENTRY_NOEXEC;
	pmdp = pm_dir;
	for (i = 0; i < PTRS_PER_PMD; i++) {
		set_pmd(pmdp, __pmd(pmd_addr | prot));
		pmd_addr += PMD_SIZE;
		pmdp++;
	}
	new = __pud(__pa(pm_dir) | _REGION3_ENTRY);
	pudp_replace_kernel(pudp, new, addr);
	update_direct_map_count(addr, PG_DIRECT_MAP_1M, PTRS_PER_PMD);
	update_direct_map_count(addr, PG_DIRECT_MAP_2G, -1);
	return 0;
}

static int walk_pud_level(p4d_t *p4d, unsigned long addr, unsigned long end,
			  unsigned long flags)
{
	pud_t *pudp, pud, new;
	unsigned long next;
	bool need_split;
	int rc = 0;

	pudp = pud_offset(p4d, addr);
	do {
		pud = pudp_get(pudp);
		next = pud_addr_end(addr, end);
		if (pud_none(pud)) {
			if (!is_identity_range(addr, next))
				return -EINVAL;
			goto skip;
		}
		if (pud_leaf(pud)) {
			new = pud_apply_flags(pud, flags);
			need_split = flags & SET_MEMORY_4K;
			if (pud_val(new) != pud_val(pud)) {
				need_split |= addr & ~PUD_MASK;
				need_split |= addr + PUD_SIZE > next;
			}
			if (need_split) {
				rc = split_pud_page(pudp, addr);
				if (rc)
					break;
				continue;
			}
			pudp_replace_kernel(pudp, new, addr);
		} else {
			rc = walk_pmd_level(pudp, addr, next, flags);
		}
skip:
		pudp++;
		addr = next;
	} while (addr < end && !rc);
	return rc;
}

static int walk_p4d_level(pgd_t *pgd, unsigned long addr, unsigned long end,
			  unsigned long flags)
{
	unsigned long next;
	p4d_t *p4dp;
	int rc = 0;

	p4dp = p4d_offset(pgd, addr);
	do {
		next = p4d_addr_end(addr, end);
		if (p4d_none(p4dp_get(p4dp))) {
			if (!is_identity_range(addr, next))
				return -EINVAL;
			goto skip;
		}
		rc = walk_pud_level(p4dp, addr, next, flags);
skip:
		p4dp++;
		addr = next;
	} while (addr < end && !rc);
	return rc;
}

static int change_page_attr(unsigned long addr, unsigned long end,
			    unsigned long flags)
{
	unsigned long next;
	pgd_t *pgdp;
	int rc = 0;

	pgdp = pgd_offset_k(addr);
	do {
		next = pgd_addr_end(addr, end);
		if (pgd_none(pgdp_get(pgdp))) {
			if (!is_identity_range(addr, next))
				return -EINVAL;
			goto skip;
		}
		rc = walk_p4d_level(pgdp, addr, next, flags);
		if (rc)
			break;
skip:
		pgdp++;
		addr = next;
	} while (addr < end && !rc);
	return rc;
}

#define PTE_COLLAPSE_BITS	(PAGE_MASK | _PAGE_PROTECT | _PAGE_NOEXEC | \
				 _PAGE_INVALID | _PAGE_KERNEL_4K)

#define PMD_COLLAPSE_BITS	(_SEGMENT_ENTRY_ORIGIN_LARGE | _SEGMENT_ENTRY_LARGE | \
				 _SEGMENT_ENTRY_PROTECT | _SEGMENT_ENTRY_NOEXEC | \
				 _SEGMENT_ENTRY_INVALID)

static bool collapse_pmd_page(pmd_t *pmdp, unsigned long addr)
{
	unsigned long first, expected, prot, pa;
	pmd_t old, new;
	pte_t *ptep;
	bool ro, nx;
	int i;

	if (!cpu_has_edat1())
		return false;
	ptep = pte_offset_kernel(pmdp, addr);
	first = pte_val(ptep_get(ptep)) & PTE_COLLAPSE_BITS;
	if (first & (_PAGE_INVALID | _PAGE_KERNEL_4K))
		return false;
	pa = first & PAGE_MASK;
	if (!IS_ALIGNED(pa, PMD_SIZE))
		return false;
	expected = first;
	for (i = 1, ptep++; i < PTRS_PER_PTE; i++, ptep++) {
		expected += PAGE_SIZE;
		if ((pte_val(ptep_get(ptep)) & PTE_COLLAPSE_BITS) != expected)
			return false;
	}
	ro = first & _PAGE_PROTECT;
	nx = first & _PAGE_NOEXEC;
	prot = pgprot_val(ro ? SEGMENT_KERNEL_RO : SEGMENT_KERNEL);
	if (!nx)
		prot &= ~_SEGMENT_ENTRY_NOEXEC;
	new = __pmd(pa | prot);
	old = pmdp_replace_kernel(pmdp, new, addr);
	vmem_pte_free((unsigned long *)pmd_deref(old));
	update_direct_map_count(addr, PG_DIRECT_MAP_4K, -PTRS_PER_PTE);
	update_direct_map_count(addr, PG_DIRECT_MAP_1M, 1);
	return true;
}

static void collapse_pud_page(pud_t *pudp, unsigned long addr)
{
	unsigned long first, expected, prot, pa;
	pud_t old, new;
	pmd_t *pmdp;
	bool ro, nx;
	int i;

	if (!cpu_has_edat2())
		return;
	pmdp = pmd_offset(pudp, addr & PUD_MASK);
	first = pmd_val(pmdp_get(pmdp)) & PMD_COLLAPSE_BITS;
	if (!(first & _SEGMENT_ENTRY_LARGE) || (first & _SEGMENT_ENTRY_INVALID))
		return;
	pa = first & _SEGMENT_ENTRY_ORIGIN_LARGE;
	if (!IS_ALIGNED(pa, PUD_SIZE))
		return;
	expected = first;
	for (i = 1, pmdp++; i < PTRS_PER_PMD; i++, pmdp++) {
		expected += PMD_SIZE;
		if ((pmd_val(pmdp_get(pmdp)) & PMD_COLLAPSE_BITS) != expected)
			return;
	}
	ro = first & _SEGMENT_ENTRY_PROTECT;
	nx = first & _SEGMENT_ENTRY_NOEXEC;
	prot = pgprot_val(ro ? REGION3_KERNEL_RO : REGION3_KERNEL);
	if (!nx)
		prot &= ~_REGION_ENTRY_NOEXEC;
	new = __pud(pa | prot);
	old = pudp_replace_kernel(pudp, new, addr);
	vmem_crst_free((unsigned long *)pud_deref(old));
	update_direct_map_count(addr, PG_DIRECT_MAP_1M, -PTRS_PER_PMD);
	update_direct_map_count(addr, PG_DIRECT_MAP_2G, 1);
}

static void collapse_page_attr_one(unsigned long addr)
{
	pgd_t *pgdp;
	p4d_t *p4dp;
	pud_t *pudp;
	pmd_t *pmdp;
	pmd_t pmd;
	pud_t pud;

	addr &= PMD_MASK;
	pgdp = pgd_offset_k(addr);
	if (pgd_none(pgdp_get(pgdp)))
		return;
	p4dp = p4d_offset(pgdp, addr);
	if (p4d_none(p4dp_get(p4dp)))
		return;
	pudp = pud_offset(p4dp, addr);
	pud = pudp_get(pudp);
	if (pud_none(pud) || pud_leaf(pud))
		return;
	pmdp = pmd_offset(pudp, addr);
	pmd = pmdp_get(pmdp);
	if (pmd_none(pmd))
		return;
	if (!pmd_leaf(pmd) && !collapse_pmd_page(pmdp, addr))
		return;
	collapse_pud_page(pudp, addr);
}

static void collapse_page_attr(unsigned long addr, unsigned long end)
{
	for (addr &= PMD_MASK; addr < end; addr += PMD_SIZE)
		collapse_page_attr_one(addr);
}

static int change_page_attr_alias(unsigned long addr, unsigned long end,
				  unsigned long flags)
{
	unsigned long alias, offset, va_start, va_end, size;
	struct vm_struct *area;
	struct page *page;
	int rc = 0;

	/*
	 * Changes to read-only permissions on kernel VA mappings are also
	 * applied to the kernel direct mapping. Execute permissions are
	 * intentionally not transferred to keep all allocated pages within
	 * the direct mapping non-executable.
	 */
	flags &= SET_MEMORY_RO | SET_MEMORY_RW;
	if (!flags)
		return 0;
	area = NULL;
	while (addr < end) {
		if (!area)
			area = find_vm_area((void *)addr);
		if (!area || !(area->flags & VM_ALLOC))
			return 0;
		va_start = (unsigned long)area->addr;
		va_end = va_start + area->nr_pages * PAGE_SIZE;
		offset = (addr - va_start) >> PAGE_SHIFT;
		alias = (unsigned long)page_address(area->pages[offset]);
		size = PAGE_SIZE;
		while (addr + size < min(end, va_end)) {
			page = area->pages[offset + (size >> PAGE_SHIFT)];
			if ((unsigned long)page_address(page) != alias + size)
				break;
			size += PAGE_SIZE;
		}
		rc = change_page_attr(alias, alias + size, flags);
		if (rc)
			break;
		addr += size;
		if (addr >= va_end)
			area = NULL;
	}
	return rc;
}

int __set_memory(unsigned long addr, unsigned long numpages, unsigned long flags)
{
	unsigned long end;
	bool collapse;
	int rc;

	collapse = flags == (SET_MEMORY_RO | SET_MEMORY_X);
	if (!cpu_has_nx())
		flags &= ~(SET_MEMORY_NX | SET_MEMORY_X);
	if (!flags)
		return 0;
	if (!numpages)
		return 0;
	addr &= PAGE_MASK;
	end = addr + numpages * PAGE_SIZE;
	mmap_write_lock(&init_mm);
	rc = change_page_attr(addr, end, flags);
	if (rc)
		goto out;
	rc = change_page_attr_alias(addr, end, flags);
	if (rc)
		goto out;
	if (collapse)
		collapse_page_attr(addr, end);
out:
	mmap_write_unlock(&init_mm);
	return rc;
}

int set_direct_map_invalid_noflush(struct page *page, unsigned int nr)
{
	return __set_memory((unsigned long)page_to_virt(page), nr, SET_MEMORY_INV);
}

int set_direct_map_default_noflush(struct page *page, unsigned int nr)
{
	return __set_memory((unsigned long)page_to_virt(page), nr, SET_MEMORY_DEF);
}

bool kernel_page_present(struct page *page)
{
	unsigned long addr;
	unsigned int cc;

	addr = (unsigned long)page_address(page);
	asm volatile(
		"	lra	%[addr],0(%[addr])\n"
		CC_IPM(cc)
		: CC_OUT(cc, cc), [addr] "+a" (addr)
		:
		: CC_CLOBBER);
	return CC_TRANSFORM(cc) == 0;
}

#if defined(CONFIG_DEBUG_PAGEALLOC) || defined(CONFIG_KFENCE)

static void ipte_range(pte_t *pte, unsigned long address, int nr)
{
	int i;

	if (test_facility(13)) {
		__ptep_ipte_range(address, nr - 1, pte, IPTE_GLOBAL);
		return;
	}
	for (i = 0; i < nr; i++) {
		__ptep_ipte(address, pte, 0, 0, IPTE_GLOBAL);
		address += PAGE_SIZE;
		pte++;
	}
}

void __kernel_map_pages(struct page *page, int numpages, int enable)
{
	unsigned long address;
	pte_t *ptep, pte;
	int nr, i, j;

	for (i = 0; i < numpages;) {
		address = (unsigned long)page_to_virt(page + i);
		ptep = virt_to_kpte(address);
		nr = (unsigned long)ptep >> ilog2(sizeof(long));
		nr = PTRS_PER_PTE - (nr & (PTRS_PER_PTE - 1));
		nr = min(numpages - i, nr);
		if (enable) {
			for (j = 0; j < nr; j++) {
				pte = ptep_get(ptep);
				pte = clear_pte_bit(pte, __pgprot(_PAGE_INVALID));
				set_pte(ptep, pte);
				address += PAGE_SIZE;
				ptep++;
			}
		} else {
			ipte_range(ptep, address, nr);
		}
		i += nr;
	}
}

#endif /* CONFIG_DEBUG_PAGEALLOC */
