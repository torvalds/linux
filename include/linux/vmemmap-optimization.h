/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vmemmap-optimization.h
 *
 * Generic vmemmap optimization declarations.
 *
 * Author: Muchun Song <songmuchun@bytedance.com>
 */
#ifndef _LINUX_VMEMMAP_OPTIMIZATION_H
#define _LINUX_VMEMMAP_OPTIMIZATION_H

#include <linux/align.h>
#include <linux/log2.h>
#include <linux/mm.h>
#include <linux/mmdebug.h>
#include <linux/rwsem.h>

/* The number of retained vmemmap pages with HVO enabled. */
#define VMEMMAP_OPTIMIZATION_PAGES		1
#define VMEMMAP_OPTIMIZATION_SIZE		(VMEMMAP_OPTIMIZATION_PAGES * PAGE_SIZE)
#define VMEMMAP_OPTIMIZATION_NR_STRUCT_PAGES	(VMEMMAP_OPTIMIZATION_SIZE / sizeof(struct page))
#define VMEMMAP_OPTIMIZATION_MIN_ORDER		(ilog2(VMEMMAP_OPTIMIZATION_NR_STRUCT_PAGES) + 1)

static inline bool vmemmap_optimizable_order(unsigned int order)
{
	if (!vmemmap_optimization_supported())
		return false;

	return order >= VMEMMAP_OPTIMIZATION_MIN_ORDER;
}

#ifdef CONFIG_VMEMMAP_OPTIMIZATION
/* Defer safely batchable TLB flushes to the caller. */
#define VMEMMAP_DEFER_TLB_FLUSH			BIT(0)

extern struct rw_semaphore vmemmap_remap_rwsem;

static inline unsigned int section_compound_order(const struct mem_section *section)
{
	return section->compound_page_order;
}

static inline void section_set_compound_order(struct mem_section *section,
					      unsigned int order)
{
	if (order && !vmemmap_optimizable_order(order))
		return;

	VM_WARN_ON(section_compound_order(section) && order &&
		   section_compound_order(section) != order);
	section->compound_page_order = order;
}

static inline void section_set_compound_order_range(unsigned long pfn,
		unsigned long nr_pages, unsigned int order)
{
	unsigned long section_nr = pfn_to_section_nr(pfn);

	if (!IS_ALIGNED(pfn | nr_pages, PAGES_PER_SECTION))
		return;

	for (unsigned long i = 0; i < nr_pages / PAGES_PER_SECTION; i++)
		section_set_compound_order(__nr_to_section(section_nr + i), order);
}

static inline unsigned int pfn_to_section_compound_order(unsigned long pfn)
{
	return section_compound_order(__pfn_to_section(pfn));
}

static inline void vmemmap_remap_write_lock(void)
{
	down_write(&vmemmap_remap_rwsem);
}

static inline void vmemmap_remap_write_unlock(void)
{
	up_write(&vmemmap_remap_rwsem);
}

int vmemmap_pteify_folio(const struct folio *folio, unsigned long flags);
int vmemmap_optimize_folio(const struct folio *folio,
			   struct list_head *vmemmap_pages, unsigned long flags);
int vmemmap_restore_folio(const struct folio *folio, unsigned long flags);
void vmemmap_free_page_list(struct list_head *list);
struct page *vmemmap_shared_tail_page(unsigned int order, struct zone *zone);
int vmemmap_optimizable_pte_populate(pte_t *pte, unsigned long addr, int node);
void section_vmemmap_optimization_disable(unsigned long start, unsigned long end);
#else
static inline unsigned int section_compound_order(const struct mem_section *section)
{
	return 0;
}

static inline void section_set_compound_order(struct mem_section *section,
					      unsigned int order)
{
}

static inline void section_set_compound_order_range(unsigned long pfn,
		unsigned long nr_pages, unsigned int order)
{
}

static inline void section_vmemmap_optimization_disable(unsigned long start,
		unsigned long end)
{
}

static inline int vmemmap_optimizable_pte_populate(pte_t *pte, unsigned long addr,
		int node)
{
	return -EOPNOTSUPP;
}

static inline unsigned int pfn_to_section_compound_order(unsigned long pfn)
{
	return 0;
}

static inline void vmemmap_remap_write_lock(void)
{
}

static inline void vmemmap_remap_write_unlock(void)
{
}

static inline struct page *vmemmap_shared_tail_page(unsigned int order,
						    struct zone *zone)
{
	return NULL;
}
#endif /* CONFIG_VMEMMAP_OPTIMIZATION */

DEFINE_LOCK_GUARD_0(vmemmap_remap,
		    vmemmap_remap_write_lock(), vmemmap_remap_write_unlock())

static inline bool vmemmap_optimizable_pfn(unsigned long pfn, unsigned int order)
{
	const unsigned long nr_pages = 1UL << order;

	if (!vmemmap_optimization_supported())
		return false;

	return (pfn & (nr_pages - 1)) >= VMEMMAP_OPTIMIZATION_NR_STRUCT_PAGES;
}

static inline bool folio_test_vmemmap_optimized(const struct folio *folio)
{
	const struct page *page = folio_page(folio, VMEMMAP_OPTIMIZATION_NR_STRUCT_PAGES);

	if (!vmemmap_optimizable_order(folio_order(folio)))
		return false;

	return test_bit(PG_vmemmap_optimized, &page->flags.f);
}
#endif /* _LINUX_VMEMMAP_OPTIMIZATION_H */
