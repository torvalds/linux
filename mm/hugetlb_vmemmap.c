// SPDX-License-Identifier: GPL-2.0
/*
 * HugeTLB Vmemmap Optimization (HVO)
 *
 * Copyright (c) 2020, ByteDance. All rights reserved.
 *
 *     Author: Muchun Song <songmuchun@bytedance.com>
 *
 * See Documentation/mm/vmemmap_dedup.rst
 */
#define pr_fmt(fmt)	"HugeTLB: " fmt

#include <linux/mmdebug.h>
#include <linux/moduleparam.h>
#include <linux/sysctl.h>

#include <asm/tlbflush.h>

#include "hugetlb_vmemmap.h"

static bool vmemmap_optimize_enabled = IS_ENABLED(CONFIG_HUGETLB_PAGE_OPTIMIZE_VMEMMAP_DEFAULT_ON);
static int __init hugetlb_vmemmap_optimize_param(char *buf)
{
	return kstrtobool(buf, &vmemmap_optimize_enabled);
}
early_param("hugetlb_free_vmemmap", hugetlb_vmemmap_optimize_param);

static int __hugetlb_vmemmap_restore_folio(struct folio *folio, unsigned long flags)
{
	VM_WARN_ON_ONCE_FOLIO(!folio_test_hugetlb(folio), folio);
	return vmemmap_restore_folio(folio, flags);
}

/**
 * hugetlb_vmemmap_restore_folio - restore previously optimized (by
 *				hugetlb_vmemmap_optimize_folio()) vmemmap pages which
 *				will be reallocated and remapped.
 * @folio:     the folio whose vmemmap pages will be restored.
 *
 * Return: %0 if @folio's vmemmap pages have been reallocated and remapped,
 * negative error code otherwise.
 */
int hugetlb_vmemmap_restore_folio(struct folio *folio)
{
	return __hugetlb_vmemmap_restore_folio(folio, 0);
}

/**
 * hugetlb_vmemmap_restore_folios - restore vmemmap for every folio on the list.
 * @folio_list:		list of folios.
 * @non_hvo_folios:	Output list of folios for which vmemmap exists.
 *
 * Return: number of folios for which vmemmap was restored, or an error code
 *		if an error was encountered restoring vmemmap for a folio.
 *		Folios that have vmemmap are moved to the non_hvo_folios
 *		list.  Processing of entries stops when the first error is
 *		encountered. The folio that experienced the error and all
 *		non-processed folios will remain on folio_list.
 */
long hugetlb_vmemmap_restore_folios(struct list_head *folio_list,
				    struct list_head *non_hvo_folios)
{
	struct folio *folio, *t_folio;
	long restored = 0;
	long ret = 0;
	unsigned long flags = VMEMMAP_DEFER_TLB_FLUSH;

	list_for_each_entry_safe(folio, t_folio, folio_list, lru) {
		if (folio_test_vmemmap_optimized(folio)) {
			ret = __hugetlb_vmemmap_restore_folio(folio, flags);
			if (ret)
				break;
			restored++;
		}

		/* Add non-optimized folios to output list */
		list_move(&folio->lru, non_hvo_folios);
	}

	if (restored)
		flush_tlb_all();
	if (!ret)
		ret = restored;
	return ret;
}

static int __hugetlb_vmemmap_optimize_folio(struct folio *folio,
					    struct list_head *vmemmap_pages,
					    unsigned long flags)
{
	VM_WARN_ON_ONCE_FOLIO(!folio_test_hugetlb(folio), folio);
	return vmemmap_optimize_folio(folio, vmemmap_pages, flags);
}

/**
 * hugetlb_vmemmap_optimize_folio - optimize @folio's vmemmap pages.
 * @folio:     the folio whose vmemmap pages will be optimized.
 *
 * On success, folio_test_vmemmap_optimized(@folio) returns true.
 */
void hugetlb_vmemmap_optimize_folio(struct folio *folio)
{
	LIST_HEAD(vmemmap_pages);

	if (!READ_ONCE(vmemmap_optimize_enabled))
		return;

	guard(rwsem_read)(&vmemmap_remap_rwsem);
	__hugetlb_vmemmap_optimize_folio(folio, &vmemmap_pages, 0);
	vmemmap_free_page_list(&vmemmap_pages);
}

void hugetlb_vmemmap_optimize_folios(struct hstate *h, struct list_head *folio_list)
{
	struct folio *folio;
	LIST_HEAD(vmemmap_pages);
	unsigned long flags = VMEMMAP_DEFER_TLB_FLUSH;

	if (!READ_ONCE(vmemmap_optimize_enabled))
		return;

	if (!hugetlb_vmemmap_optimizable(h))
		return;

	if (list_empty(folio_list))
		return;

	down_write(&vmemmap_remap_rwsem);
	list_for_each_entry(folio, folio_list, lru) {
		int ret = vmemmap_pteify_folio(folio, flags);

		/*
		 * Splitting the PMD requires allocating a page, thus let's fail
		 * early once we encounter the first OOM. No point in retrying
		 * as it can be dynamically done on remap with the memory
		 * we get back from the vmemmap deduplication.
		 */
		if (ret == -ENOMEM)
			break;
	}

	flush_tlb_all();
	downgrade_write(&vmemmap_remap_rwsem);

	list_for_each_entry(folio, folio_list, lru) {
		int ret;

		ret = __hugetlb_vmemmap_optimize_folio(folio, &vmemmap_pages, flags);

		/*
		 * Pages to be freed may have been accumulated.  If we
		 * encounter an ENOMEM,  free what we have and try again.
		 * This can occur in the case that both splitting fails
		 * halfway and head page allocation also failed. In this
		 * case __hugetlb_vmemmap_optimize_folio() would free memory
		 * allowing more vmemmap remaps to occur.
		 */
		if (ret == -ENOMEM && !list_empty(&vmemmap_pages)) {
			flush_tlb_all();
			vmemmap_free_page_list(&vmemmap_pages);
			INIT_LIST_HEAD(&vmemmap_pages);
			__hugetlb_vmemmap_optimize_folio(folio, &vmemmap_pages, flags);
		}
	}

	flush_tlb_all();
	up_read(&vmemmap_remap_rwsem);
	vmemmap_free_page_list(&vmemmap_pages);
}

void __init hugetlb_vmemmap_optimize_bootmem_page(unsigned long pfn, unsigned int order)
{
	if (!READ_ONCE(vmemmap_optimize_enabled))
		return;

	section_set_compound_order_range(pfn, 1UL << order, order);
}

static const struct ctl_table hugetlb_vmemmap_sysctls[] = {
	{
		.procname	= "hugetlb_optimize_vmemmap",
		.data		= &vmemmap_optimize_enabled,
		.maxlen		= sizeof(vmemmap_optimize_enabled),
		.mode		= 0644,
		.proc_handler	= proc_dobool,
	},
};

static int __init hugetlb_vmemmap_init(void)
{
	const struct hstate *h;

	/* VMEMMAP_OPTIMIZATION_NR_STRUCT_PAGES should cover all used struct pages */
	BUILD_BUG_ON(__NR_USED_SUBPAGE > VMEMMAP_OPTIMIZATION_NR_STRUCT_PAGES);

	for_each_hstate(h) {
		if (hugetlb_vmemmap_optimizable(h)) {
			register_sysctl_init("vm", hugetlb_vmemmap_sysctls);
			break;
		}
	}
	return 0;
}
late_initcall(hugetlb_vmemmap_init);
