// SPDX-License-Identifier: GPL-2.0
/*
 * Generic vmemmap optimization.
 *
 * Author: Muchun Song <songmuchun@bytedance.com>
 *
 * See Documentation/mm/vmemmap_dedup.rst
 */
#include <linux/memblock.h>
#include <linux/mmdebug.h>
#include <linux/mmzone.h>
#include <linux/pagewalk.h>
#include <linux/pgalloc.h>
#include <linux/rwsem.h>
#include <linux/slab.h>
#include <linux/vmemmap-optimization.h>
#include <linux/vmstat.h>

#include <asm/tlbflush.h>

#include "internal.h"
#include "mm_init.h"
#include "sparse.h"

/**
 * struct vmemmap_remap_walk - walk vmemmap page table
 *
 * @remap_pte:		called for each lowest-level entry (PTE).
 * @nr_walked:		the number of walked pte.
 * @vmemmap_pages:	list supplying replacement pages for the remap and
 *			receiving displaced backing pages for the caller to free.
 * @flags:		used to modify behavior in vmemmap page table walking
 *			operations.
 */
struct vmemmap_remap_walk {
	int			(*remap_pte)(pte_t *pte, unsigned long addr,
					     struct vmemmap_remap_walk *walk);
	unsigned long		nr_walked;
	struct list_head	*vmemmap_pages;
	unsigned long		flags;
};

#define VMEMMAP_OPTIMIZATION_NR_ORDERS	(MAX_FOLIO_ORDER - VMEMMAP_OPTIMIZATION_MIN_ORDER + 1)

DECLARE_RWSEM(vmemmap_remap_rwsem);

static __ref struct page **vmemmap_tails(struct zone *zone)
{
	const size_t size = array_size(VMEMMAP_OPTIMIZATION_NR_ORDERS,
				       sizeof(*zone->vmemmap_tails));
	struct page **pages = READ_ONCE(zone->vmemmap_tails);

	if (pages)
		return pages;

	pages = slab_is_available() ? kzalloc_objs(*pages, VMEMMAP_OPTIMIZATION_NR_ORDERS) :
		memblock_alloc(size, __alignof__(*pages));
	if (!pages)
		return NULL;

	if (cmpxchg(&zone->vmemmap_tails, NULL, pages) != NULL) {
		if (slab_is_available())
			kfree(pages);
		else
			memblock_free(pages, size);
		pages = READ_ONCE(zone->vmemmap_tails);
	}

	return pages;
}

static inline void SetPageVmemmapOptimized(struct page *page)
{
	set_bit(PG_vmemmap_optimized, &page->flags.f);
}

static __ref struct page *vmemmap_shared_tail_page(unsigned int order, struct zone *zone)
{
	const unsigned int idx = order - VMEMMAP_OPTIMIZATION_MIN_ORDER;
	struct page *page, **pages;
	void *addr;

	if (WARN_ON_ONCE(idx >= VMEMMAP_OPTIMIZATION_NR_ORDERS))
		return NULL;

	pages = vmemmap_tails(zone);
	if (!pages)
		return NULL;

	page = READ_ONCE(pages[idx]);
	if (page)
		return page;

	addr = vmemmap_alloc_block(PAGE_SIZE, zone_to_nid(zone));
	if (!addr)
		return NULL;

	for (int i = 0; i < PAGE_SIZE / sizeof(struct page); i++) {
		page = (struct page *)addr + i;
		memmap_init_page(page, zone_idx(zone), zone_to_nid(zone));
		prep_compound_tail(page, NULL, order);
	}
	SetPageVmemmapOptimized((struct page *)addr);

	page = virt_to_page(addr);
	if (cmpxchg(&pages[idx], NULL, page) != NULL) {
		if (slab_is_available())
			__free_page(page);
		else
			memblock_free(addr, PAGE_SIZE);
		page = READ_ONCE(pages[idx]);
	}

	return page;
}

void __meminit section_vmemmap_optimization_disable(unsigned long start,
		unsigned long end)
{
	unsigned long pfn = page_to_pfn((struct page *)start);
	unsigned long nr_pages = (end - start) / sizeof(struct page);
	struct mem_section *section = __pfn_to_section(pfn);

	if (nr_pages < PAGES_PER_SECTION) {
		VM_WARN_ON_ONCE(section_vmemmap_optimizable(section));
		return;
	}

	VM_WARN_ON_ONCE(!IS_ALIGNED(pfn, PAGES_PER_SECTION));
	VM_WARN_ON_ONCE(nr_pages != PAGES_PER_SECTION);
	section_set_compound_order(section, 0);
}

int __meminit vmemmap_optimizable_pte_populate(pte_t *pte, unsigned long addr,
		int node)
{
	const unsigned long pfn = page_to_pfn((struct page *)addr);
	const unsigned int order = pfn_to_section_compound_order(pfn);
	pte_t entry = ptep_get(pte);
	struct zone *zone;
	struct page *page;

	/*
	 * Before slab is available, vmemmap optimization is used for early
	 * system RAM, whose zone can be determined from the PFN.
	 *
	 * Once slab is available, only ZONE_DEVICE memory reaches this
	 * optimized population path. Its zone span has not been initialized
	 * while its vmemmap is being populated, so pfn_to_zone() cannot be
	 * used. Obtain ZONE_DEVICE directly from the node instead.
	 */
	zone = slab_is_available() ? device_zone(node) : pfn_to_zone(pfn, node);
	page = vmemmap_shared_tail_page(order, zone);
	if (!page)
		return -ENOMEM;

	if (!pte_none(entry))
		return WARN_ON_ONCE(pte_page(entry) != page) ? -EOPNOTSUPP : 0;

	/*
	 * During early vmemmap population, the shared tail vmemmap backing
	 * page is allocated from memblock before its struct page can safely
	 * participate in page refcounting. Therefore, no reference can be
	 * held for each shared PTE mapping, and the mappings must be unshared
	 * before the vmemmap is depopulated.
	 *
	 * Once slab is available, the shared backing page is allocated from
	 * the buddy allocator and can be refcounted. Hold one reference for
	 * each shared PTE mapping. The architecture vmemmap teardown drops
	 * the reference through __free_pages() when removing the mapping,
	 * preventing the backing page from being freed while it is shared.
	 *
	 * The backing page may be shared by enough PTE mappings to exhaust
	 * the positive range of its reference count. Stop populating the
	 * vmemmap if another reference cannot be acquired.
	 */
	if (slab_is_available() && !try_get_page(page))
		return -EOVERFLOW;

	/* Map the shared tail page as read-only to catch illegal writes. */
	entry = pfn_pte(page_to_pfn(page), PAGE_KERNEL_RO);
	set_pte_at(&init_mm, addr, pte, entry);

	return 0;
}

static int vmemmap_split_pmd(pmd_t *pmd, struct page *head, unsigned long start,
			     struct vmemmap_remap_walk *walk)
{
	pmd_t __pmd;
	int i;
	unsigned long addr = start;
	pte_t *pgtable;

	pgtable = pte_alloc_one_kernel(&init_mm);
	if (!pgtable)
		return -ENOMEM;

	pmd_populate_kernel(&init_mm, &__pmd, pgtable);

	for (i = 0; i < PTRS_PER_PTE; i++, addr += PAGE_SIZE) {
		pte_t entry, *pte;
		pgprot_t pgprot = PAGE_KERNEL;

		entry = mk_pte(head + i, pgprot);
		pte = pte_offset_kernel(&__pmd, addr);
		set_pte_at(&init_mm, addr, pte, entry);
	}

	spin_lock(&init_mm.page_table_lock);
	if (likely(pmd_leaf(*pmd))) {
		/*
		 * Higher order allocations from buddy allocator must be able to
		 * be treated as independent small pages (as they can be freed
		 * individually).
		 */
		if (!PageReserved(head))
			split_page(head, get_order(PMD_SIZE));

		/* Make pte visible before pmd. See comment in pmd_install(). */
		smp_wmb();
		pmd_populate_kernel(&init_mm, pmd, pgtable);
		/*
		 * Modern MMUs allow overlapping TLB entries with different mapping
		 * granularities only if they map the same physical address. So
		 * remapping must not proceed without first flushing the TLB.
		 */
		if (walk->remap_pte || !(walk->flags & VMEMMAP_DEFER_TLB_FLUSH))
			flush_tlb_kernel_range(start, start + PMD_SIZE);
	} else {
		pte_free_kernel(&init_mm, pgtable);
	}
	spin_unlock(&init_mm.page_table_lock);

	return 0;
}

static int vmemmap_pmd_entry(pmd_t *pmd, unsigned long addr,
			     unsigned long next, struct mm_walk *walk)
{
	int ret = 0;
	struct page *head;
	struct vmemmap_remap_walk *vmemmap_walk = walk->private;

	/* Only splitting, not remapping the vmemmap pages. */
	if (!vmemmap_walk->remap_pte)
		walk->action = ACTION_CONTINUE;

	spin_lock(&init_mm.page_table_lock);
	head = pmd_leaf(*pmd) ? pmd_page(*pmd) : NULL;
	/*
	 * When using memmap_on_memory, vmemmap backing pages are at the start
	 * of the hotplugged memory region. Due to the natural alignment of
	 * large folios, it is sufficient to check whether the first vmemmap
	 * backing page of the folio is self-hosted.
	 *
	 * [                  hotplugged memory                  ]
	 * [        section        ][...][        section        ]
	 * [ vmemmap ][              usable memory               ]
	 *   ^  | ^                        |
	 *   +--+ |                        |
	 *        +------------------------+
	 */
	if (IS_ENABLED(CONFIG_MEMORY_HOTPLUG) && unlikely(!vmemmap_walk->nr_walked)) {
		struct page *page = head ? head + pte_index(addr) :
				    pte_page(ptep_get(pte_offset_kernel(pmd, addr)));

		if (PageVmemmapSelfHosted(page))
			ret = -ENOTSUPP;
	}
	spin_unlock(&init_mm.page_table_lock);
	if (!head || ret)
		return ret;

	return vmemmap_split_pmd(pmd, head, addr & PMD_MASK, vmemmap_walk);
}

static int vmemmap_pte_entry(pte_t *pte, unsigned long addr,
			     unsigned long next, struct mm_walk *walk)
{
	int ret;
	struct vmemmap_remap_walk *vmemmap_walk = walk->private;

	ret = vmemmap_walk->remap_pte(pte, addr, vmemmap_walk);
	if (!ret)
		vmemmap_walk->nr_walked++;

	return ret;
}

static const struct mm_walk_ops vmemmap_remap_ops = {
	.pmd_entry	= vmemmap_pmd_entry,
	.pte_entry	= vmemmap_pte_entry,
};

static int vmemmap_remap_range(unsigned long start, unsigned long end,
			       struct vmemmap_remap_walk *walk)
{
	int ret;

	VM_BUG_ON(!PAGE_ALIGNED(start | end));

	ret = walk_kernel_page_table_range_lockless(start, end, &vmemmap_remap_ops,
						    NULL, walk);
	if (ret)
		return ret;

	if (walk->remap_pte && !(walk->flags & VMEMMAP_DEFER_TLB_FLUSH))
		flush_tlb_kernel_range(start, end);

	return 0;
}

void vmemmap_free_page_list(struct list_head *list)
{
	struct page *page, *next;

	list_for_each_entry_safe(page, next, list, lru) {
		if (PageReserved(page)) {
			memmap_boot_pages_add(-1);
			free_reserved_page(page);
		} else {
			memmap_pages_add(-1);
			__free_page(page);
		}
	}
}

static int vmemmap_alloc_page_list(struct list_head *head,
		unsigned int nr_pages, int nid, gfp_t gfp_mask)
{
	struct page *page, *next;
	LIST_HEAD(new_pages);

	for (unsigned int i = 0; i < nr_pages; i++) {
		page = alloc_pages_node(nid, gfp_mask | __GFP_RETRY_MAYFAIL, 0);
		if (!page)
			goto free_pages;
		list_add(&page->lru, &new_pages);
	}
	list_splice(&new_pages, head);
	memmap_pages_add(nr_pages);

	return 0;
free_pages:
	list_for_each_entry_safe(page, next, &new_pages, lru)
		__free_page(page);
	return -ENOMEM;
}

static inline void ClearPageVmemmapOptimized(struct page *page)
{
	clear_bit(PG_vmemmap_optimized, &page->flags.f);
}

static struct page *vmemmap_dup_page_from_list(const struct page *src,
		struct list_head *vmemmap_pages)
{
	struct page *dst = list_first_entry(vmemmap_pages, struct page, lru);

	list_del(&dst->lru);
	copy_page(page_address(dst), page_address(src));
	ClearPageVmemmapOptimized(page_address(dst));

	/* Ensure updates to @dst page are visible before set_pte_at(). */
	smp_wmb();

	return dst;
}

static inline unsigned long folio_vmemmap_size(const struct folio *folio)
{
	return folio_nr_pages(folio) * sizeof(struct page);
}

static inline struct page *folio_vmemmap_shared_tail_page(const struct folio *folio)
{
	return vmemmap_shared_tail_page(folio_order(folio), folio_zone(folio));
}

static int vmemmap_optimize_pte(pte_t *pte, unsigned long addr,
		struct vmemmap_remap_walk *walk)
{
	const struct page *page = (const struct page *)addr;
	const struct folio *folio = page_folio(page);
	struct page *src = pte_page(ptep_get(pte)), *dst;

	if (likely(vmemmap_optimizable_pfn(page_to_pfn(page), folio_order(folio)))) {
		dst = folio_vmemmap_shared_tail_page(folio);
		if (!dst)
			return -ENOMEM;
	} else {
		dst = vmemmap_dup_page_from_list(src, walk->vmemmap_pages);
	}

	/*
	 * Keep unused replacement pages at the front for later non-optimizable
	 * PTEs, and displaced backing pages in address order for rollback.
	 */
	list_add_tail(&src->lru, walk->vmemmap_pages);

	/*
	 * Map the shared tail page writable intentionally. A lockless get that
	 * read a non-zero refcount before the remap can still do its cmpxchg
	 * after it. The refcount is zero, so the cmpxchg fails and leaves the
	 * page unchanged.
	 */
	set_pte_at(&init_mm, addr, pte, mk_pte(dst, PAGE_KERNEL));

	return 0;
}

static int vmemmap_restore_pte(pte_t *pte, unsigned long addr,
		struct vmemmap_remap_walk *walk)
{
	const struct page *page = (const struct page *)addr;
	const struct folio *folio = page_folio(page);
	struct page *src = pte_page(ptep_get(pte)), *dst;

	if (likely(vmemmap_optimizable_pfn(page_to_pfn(page), folio_order(folio))))
		VM_WARN_ON_ONCE(folio_vmemmap_shared_tail_page(folio) != src);
	else
		list_add_tail(&src->lru, walk->vmemmap_pages);
	dst = vmemmap_dup_page_from_list(src, walk->vmemmap_pages);
	set_pte_at(&init_mm, addr, pte, mk_pte(dst, PAGE_KERNEL));

	return 0;
}

static inline int vmemmap_restore_range(unsigned long start, unsigned long end,
		struct list_head *vmemmap_pages, unsigned long flags)
{
	struct vmemmap_remap_walk walk = {
		.remap_pte	= vmemmap_restore_pte,
		.vmemmap_pages	= vmemmap_pages,
		.flags		= flags,
	};

	return vmemmap_remap_range(start, end, &walk);
}

/**
 * vmemmap_pteify_folio - convert the vmemmap backing of a folio to PTE mappings
 * @folio:	folio whose vmemmap range should be converted to PTE mappings.
 * @flags:	vmemmap remap control flags passed to vmemmap_remap_walk.
 *
 * Convert mappings covering @folio's vmemmap into PTE mappings. If TLB flushing
 * is skipped, the caller must flush TLBs after all pteify operations are complete
 * before remapping the folio's vmemmap pages.
 *
 * Note: The caller must hold vmemmap_remap_rwsem for write from the first
 * pteify operation through the final TLB flush.
 *
 * Return: %0 on success, negative error code otherwise.
 */
int vmemmap_pteify_folio(const struct folio *folio, unsigned long flags)
{
	unsigned long start = (unsigned long)folio_page(folio, 0);
	unsigned long end = start + folio_vmemmap_size(folio);
	struct vmemmap_remap_walk walk = {
		.flags		= flags,
	};

	rwsem_assert_held_write(&vmemmap_remap_rwsem);

	return vmemmap_remap_range(start, end, &walk);
}

/**
 * vmemmap_optimize_folio - optimize the vmemmap backing of a folio
 * @folio:	folio whose vmemmap pages should be optimized.
 * @vmemmap_pages: list accumulating unused replacement pages and displaced
 *                 backing pages for the caller to free.
 * @flags:	vmemmap remap control flags passed to vmemmap_remap_walk.
 *
 * Remap @folio's vmemmap so optimizable entries point at the shared tail page
 * while non-optimizable entries are copied into replacement pages. Caller is
 * responsible for freeing the pages left on the @vmemmap_pages list, even on
 * failure.
 *
 * Note: The caller must hold vmemmap_remap_rwsem. If TLB flushing is deferred,
 * the lock must remain held until the final TLB flush.
 *
 * Return: %0 on success, with folio_test_vmemmap_optimized(@folio) returning
 * true once the TLB flush has completed, or a negative error code otherwise.
 */
int vmemmap_optimize_folio(const struct folio *folio,
		struct list_head *vmemmap_pages, unsigned long flags)
{
	/* Stage this folio's vmemmap pages separately for rollback. */
	LIST_HEAD(folio_vmemmap_pages);
	unsigned long start = (unsigned long)folio_page(folio, 0);
	unsigned long end = start + folio_vmemmap_size(folio);
	gfp_t gfp_mask = GFP_KERNEL | __GFP_NOWARN;
	int ret, nid = folio_nid(folio);
	struct vmemmap_remap_walk walk = {
		.remap_pte	= vmemmap_optimize_pte,
		.vmemmap_pages	= &folio_vmemmap_pages,
		.flags		= flags,
	};

	rwsem_assert_held(&vmemmap_remap_rwsem);

	/*
	 * The refcount must remain zero to prevent concurrent users from
	 * acquiring a reference and writing to the head struct page while it
	 * is copied during remapping.
	 */
	VM_WARN_ON_ONCE_FOLIO(folio_ref_count(folio), folio);

	if (!vmemmap_optimizable_order(folio_order(folio)))
		return -EOPNOTSUPP;

	ret = vmemmap_alloc_page_list(&folio_vmemmap_pages, VMEMMAP_OPTIMIZATION_PAGES,
				      nid, gfp_mask);
	if (ret)
		return ret;

	ret = vmemmap_remap_range(start, end, &walk);
	if (ret && walk.nr_walked) {
		end = start + walk.nr_walked * PAGE_SIZE;
		vmemmap_restore_range(start, end, &folio_vmemmap_pages, 0);
	}
	/* Return pages left on @folio_vmemmap_pages for the caller to free. */
	list_splice(&folio_vmemmap_pages, vmemmap_pages);

	return ret;
}

/**
 * vmemmap_restore_folio - restore the vmemmap backing of a folio
 * @folio:	folio whose vmemmap pages should be restored.
 * @flags:	vmemmap remap control flags passed to vmemmap_remap_walk.
 *
 * Remap @folio's vmemmap so optimizable entries are restored from the shared
 * tail page back to distinct backing pages allocated for @folio, while
 * non-optimizable entries remain unchanged.
 *
 * Return: %0 on success, with folio_test_vmemmap_optimized(@folio) returning
 * false once the TLB flush has completed, or a negative error code otherwise.
 */
int vmemmap_restore_folio(const struct folio *folio, unsigned long flags)
{
	unsigned long start = (unsigned long)folio_page(folio, 0);
	unsigned long end = start + folio_vmemmap_size(folio);
	int ret, nid = folio_nid(folio);
	LIST_HEAD(vmemmap_pages);

	if (!folio_test_vmemmap_optimized(folio))
		return 0;

	start += VMEMMAP_OPTIMIZATION_SIZE;
	ret = vmemmap_alloc_page_list(&vmemmap_pages, (end - start) / PAGE_SIZE,
				      nid, GFP_KERNEL);
	if (ret)
		return ret;

	guard(rwsem_read)(&vmemmap_remap_rwsem);
	return vmemmap_restore_range(start, end, &vmemmap_pages, flags);
}
