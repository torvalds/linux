// SPDX-License-Identifier: GPL-2.0-only
/* Buffering helpers for bvec queues
 *
 * Copyright (C) 2026 Red Hat, Inc. All Rights Reserved.
 * Written by David Howells (dhowells@redhat.com)
 *
 * See also Documentation/core-api/bvecq.rst
 */

#include <linux/bvecq.h>
#include <linux/semaphore.h>
#include "internal.h"

void bvecq_dump(const struct bvecq *bq)
{
	int b = 0;

	for (; bq; bq = bvecq_next(bq), b++) {
		pr_notice("BQ[%u] %u/%u\n", b, bq->nr_slots, bq->max_slots);
		for (int s = 0; s < bq->nr_slots; s++) {
			const struct bio_vec *bv = &bq->bv[s];

			if (!IS_ERR_OR_NULL(bv->bv_page))
				pr_notice("BQ[%u:%02u] %10lx %04x %04x %u\n",
					  b, s,
					  page_to_pfn(bv->bv_page),
					  bv->bv_offset, bv->bv_len,
					  page_count(bv->bv_page));
			else
				pr_notice("BQ[%u:%02u] -          %04x %04x\n",
					  b, s, bv->bv_offset, bv->bv_len);
		}
	}
}
EXPORT_SYMBOL(bvecq_dump);

/**
 * bvecq_alloc_one - Allocate a single bvecq node with unpopulated slots
 * @nr_slots: Number of slots to allocate
 * @gfp: The allocation constraints.
 * @flags: Pointer to the allocation flags
 *
 * Allocate a single bvecq node and initialise the header.  The allocation is
 * rounded up to the size of the smallest slab granule that will accommodate it
 * and all the remaining space is set as an inline slot array with max_slots
 * set to the number of slots.  The slot array is not initialised.
 *
 * Note that the number of slots allocated is limited to USHRT_MAX.  If more
 * than this are desired, a number of bvecqs should be chained.
 *
 * If *@flags includes %BVECQ_USE_REQ_POOL or %BVECQ_USE_SUBREQ_POOL, then an
 * emergency mempool may be used for allocation.  If it does allocate from such
 * a pool, the maximum number of slots available will be BVECQ_POOL_SLOTS which
 * may be less than requested.  Also, if one of these flags is set, the
 * function will not fail - though it may have to wait.
 *
 * Further, in order to access an emergency pool, the function must take a
 * count from the semaphore that governs access to that pool.  When it has
 * access to the pool, %BVECQ_HOLD_POOL_SEM is set in *@flags and the sem is
 * held - and access allowed - until explicitly dropped.  The pool has more
 * objects than the sem has counts, which means that there are always more
 * objects in the pool than processes trying to allocate from it - guaranteeing
 * that at least some progress can be made.
 *
 * Return: The node pointer on success or NULL on allocation failure.
 * BVECQ_HIT_OOM is set in @flags if an allocation failure occurs.
 */
struct bvecq *bvecq_alloc_one(size_t nr_slots, gfp_t gfp, unsigned int *flags)
{
	enum bvecq_pool from_pool = *flags & BVECQ__USE_POOL;
	struct bvecq *bq;
	size_t size;

	/* Don't overrun ->max_slots or ->nr_slots. */
	if (nr_slots > BVECQ_MAX_INLINE_SLOTS)
		nr_slots = BVECQ_MAX_INLINE_SLOTS;

	size = kmalloc_size_roundup(struct_size(bq, __bv, nr_slots));
	gfp &= ~(GFP_ZONEMASK | __GFP_THISNODE);

	if (from_pool != BVECQ_USE_NO_POOL) {
		struct semaphore *sem = &netfs_bvecq_pool_sem[from_pool];
		struct mempool *pool = &netfs_bvecq_pool[from_pool];
		gfp_t gfp_temp = gfp;

		gfp_temp |= __GFP_NOMEMALLOC | __GFP_NORETRY | __GFP_NOWARN;
		gfp_temp &= ~(__GFP_DIRECT_RECLAIM | __GFP_IO);

		if (size != BVECQ_POOL_SIZE) {
			bq = kmalloc(size, gfp_temp);
			if (bq) {
				from_pool = BVECQ_USE_NO_POOL;
				goto success;
			}
		} else {
			bq = mempool_alloc_noreserve(pool, gfp_temp);
			if (bq)
				goto success;
		}
		*flags |= BVECQ_HIT_OOM;

		if (!(*flags & BVECQ_HOLD_POOL_SEM)) {
			down(sem);
			*flags |= BVECQ_HOLD_POOL_SEM;
		}

		bq = mempool_alloc(pool, gfp);
		if (!bq)
			return bq;
		size = BVECQ_POOL_SIZE;
	} else {
		bq = kmalloc(size, gfp);
		if (!bq) {
			*flags |= BVECQ_HIT_OOM;
			return bq;
		}
	}

success:
	*bq = (struct bvecq) {
		.ref		= REFCOUNT_INIT(1),
		.bv		= bq->__bv,
		.inline_bv	= true,
		.max_slots	= min((size - sizeof(*bq)) / sizeof(bq->__bv[0]),
				      BVECQ_MAX_INLINE_SLOTS),
		.from_pool	= from_pool,
	};
	netfs_stat(&netfs_n_bvecq);
	return bq;
}
EXPORT_SYMBOL(bvecq_alloc_one);

/**
 * bvecq_alloc_chain - Allocate an unpopulated bvecq chain
 * @nr_slots: Number of slots to allocate
 * @gfp: The allocation constraints.
 * @flags: Pointer to the allocation flags
 *
 * Allocate a chain of bvecq nodes providing at least the requested cumulative
 * number of slots.  Each node is a maximum of 4KiB in size.  If
 * %BVECQ_SHORT_OKAY is set in @flags, then the chain may be shortened on OOM.
 *
 * Return: The first node pointer on success or NULL on allocation failure.
 * BVECQ_HIT_OOM is set in @flags if an allocation failure occurs.
 */
struct bvecq *bvecq_alloc_chain(size_t nr_slots, gfp_t gfp, unsigned int *flags)
{
	struct bvecq *head = NULL, *tail = NULL;

	_enter("%zu", nr_slots);
	*flags &= ~BVECQ_HIT_OOM;

	for (;;) {
		struct bvecq *bq;

		bq = bvecq_alloc_one(min(nr_slots, BVECQ_4KB_SLOTS), gfp, flags);
		if (!bq)
			goto oom;

		if (tail)
			bvecq_append(tail, bq);
		else
			head = bq;
		tail = bq;
		if (unlikely((*flags & BVECQ_HIT_OOM) && (*flags & BVECQ_SHORT_OKAY)) ||
		    tail->max_slots >= nr_slots)
			break;
		nr_slots -= tail->max_slots;
	}

	return head;
oom:
	bvecq_put(head);
	return NULL;
}
EXPORT_SYMBOL(bvecq_alloc_chain);

/**
 * bvecq_alloc_buffer2 - Allocate a bvecq chain and populate with buffers
 * @size: Target size of the buffer (can be 0 for an empty buffer)
 * @pre_slots: Number of preamble slots to set aside
 * @gfp: The allocation constraints
 * @flags: Pointer to the allocation flags
 *
 * Allocate a chain of bvecq nodes and populate the slots with sufficient pages
 * to provide at least the requested amount of space, leaving the first
 * @pre_slots slots unset.  The pre-slots must all fit into the first bvecq.
 * Note that any memory segments set in the pre_slots will be freed as
 * specified by BVECQ_MEM_ALLOCED.
 *
 * The caller should assume that the pages allocated may be compound pages
 * larger than PAGE_SIZE and thus occupy fewer slots.  The pages have their
 * refcounts set to 1 and can be passed to MSG_SPLICE_PAGES.
 *
 * Return: The first node pointer on success or NULL on allocation failure.
 * BVECQ_HIT_OOM is set in @flags if a bvecq chain allocation failure occurs
 * (though if %BVECQ_SHORT_OKAY is set, the function may return early but
 * will have at least one bvecq in the allocation).
 */
struct bvecq *bvecq_alloc_buffer2(size_t size, unsigned int pre_slots, gfp_t gfp,
				  unsigned int *flags)
{
	struct bvecq *head = NULL, *tail = NULL;
	size_t count = pre_slots + DIV_ROUND_UP(size, PAGE_SIZE);
	bool got_page = false;

	_enter("%zx,%zx,%u", size, count, pre_slots);

	*flags &= ~BVECQ_HIT_OOM;
	if (WARN_ON_ONCE(pre_slots > BVECQ_POOL_SLOTS))
		return NULL;

	do {
		struct page **pages;
		size_t unused, want, got, slot;

		if (!tail || bvecq_is_full(tail)) {
			struct bvecq *bq;

			bq = bvecq_alloc_one(min(count, BVECQ_4KB_SLOTS), gfp, flags);
			if (!bq)
				goto oom;

			if (tail)
				bvecq_append(tail, bq);
			else
				head = bq;
			tail = bq;

			/* Need to clear pre slots and pages[], so just clear all. */
			memset(tail->bv, 0, tail->max_slots * sizeof(tail->bv[0]));
			tail->mem_type = BVECQ_MEM_ALLOCED;
			if (tail == head) {
				tail->nr_slots = pre_slots;
				count -= pre_slots;
			}
		}

		if (!count)
			break;

		unused = tail->max_slots - tail->nr_slots;
		if (!unused)
			continue; /* The pre-slots filled the first node. */

		/* We can put pages[] at the tail of bv[] as the elements are
		 * smaller and we won't overrun if the slots are filled in
		 * ascending order.
		 */
		pages = (struct page **)&tail->bv[tail->max_slots];
		pages -= unused;

		want = min(count, unused);
		got = alloc_pages_bulk(gfp, want, pages);
		if (!got) {
			*flags |= BVECQ_HIT_OOM;
			goto pages_oom;
		}

		slot = tail->nr_slots;
		for (int i = 0; i < got; i++)
			bvec_set_page(&tail->bv[slot++], pages[i], PAGE_SIZE, 0);

		bvecq_filled_to(tail, slot);
		count -= got;
		got_page = true;

		/* TODO: If we got an OOM trying to allocate a bvecq, we should
		 * probably stop allocating pages unless/until we have an
		 * emergency pool of those also.
		 */
		if (unlikely(*flags & BVECQ_HIT_OOM) && (*flags & BVECQ_SHORT_OKAY))
			break;
	} while (count > 0);

out:
	return head;

pages_oom:
	/* If tail is empty, discard it. */
	if (tail != head && tail->nr_slots == 0) {
		tail->prev->next = NULL;
		bvecq_put(tail);
	}
oom:
	if (!head)
		goto out;
	if (!got_page && size > 0)
		goto discard; /* Allocated no pages */
	if (*flags & BVECQ_SHORT_OKAY)
		goto out;
discard:
	bvecq_put(head);
	return NULL;
}
EXPORT_SYMBOL(bvecq_alloc_buffer2);

/*
 * Free the page pointed to by a slot as necessary.
 */
static void bvecq_free_slot(struct bvecq *bq, unsigned int slot)
{
	struct page *page = bq->bv[slot].bv_page;

	if (!page)
		return;

	switch (bq->mem_type) {
	case BVECQ_MEM_EXTERNAL:
		break;
	case BVECQ_MEM_PAGECACHE:
		put_page(page);
		break;
	case BVECQ_MEM_GUP:
		unpin_user_page(page);
		break;
	case BVECQ_MEM_ALLOCED:
		__free_pages(page, compound_order(page));
		break;
	default:
		WARN_ON_ONCE(1);
		break;
	}
}

/**
 * bvecq_put - Put a ref on a bvec queue
 * @bq: The start of the bvecq to free
 *
 * Put the ref(s) on the nodes in a bvec queue, freeing up the node and the
 * page fragments it points to as the refcounts become zero.
 */
void bvecq_put(struct bvecq *bq)
{
	struct bvecq *next;

	for (; bq; bq = next) {
		if (!refcount_dec_and_test(&bq->ref))
			break;
		for (int slot = 0; slot < bq->nr_slots; slot++)
			bvecq_free_slot(bq, slot);
		next = bq->next;
		if (next && next->prev == bq)
			next->prev = NULL;
		netfs_stat_d(&netfs_n_bvecq);

		if (bq->from_pool != BVECQ_USE_NO_POOL)
			mempool_free(bq, &netfs_bvecq_pool[bq->from_pool]);
		else
			kfree(bq);
	}
}
EXPORT_SYMBOL(bvecq_put);

/**
 * bvecq_pool_unlock - End emergency pool access
 * @flags: Pointer to current allocation flag state
 *
 * End emergency allocation pool access and clean up the semaphore state as
 * obtained by the bvecq_alloc_* functions.
 *
 * Note that the caller is allowed to call this before it has returned to the
 * pool all the bvecqs it allocated from the pool.  It just has to return the
 * objects to the pool when it has done with them and the next allocator will
 * wait inside the semaphore section until they become available.
 */
void bvecq_pool_unlock(unsigned int *flags)
{
	if (*flags & BVECQ_HOLD_POOL_SEM) {
		up(&netfs_bvecq_pool_sem[*flags & BVECQ__USE_POOL]);
		*flags &= ~BVECQ_HOLD_POOL_SEM;
	}
}
EXPORT_SYMBOL(bvecq_pool_unlock);

/**
 * bvecq_expand_buffer - Allocate buffer space into a bvec queue
 * @_buffer: Pointer to the bvecq chain to expand (may point to a NULL; updated).
 * @_cur_size: Current size of the buffer (updated).
 * @size: Target size of the buffer.
 * @gfp: The allocation constraints.
 *
 * Append extra pages to a buffer to increase its capacity to the @size
 * specified.  If the current tail has space, but is not of the
 * BVECQ_MEM_ALLOCED memory type, a separate bvecq will be allocated to hold
 * the new memory.
 *
 * Return: 0 on success or -ENOMEM on failure.  Note that in the case of
 * failure, the buffer may have been partially expanded. In any event,
 * *@_cur_size will be updated to the new buffer size.
 */
int bvecq_expand_buffer(struct bvecq **_buffer, size_t *_cur_size, size_t size, gfp_t gfp)
{
	struct bvecq *tail = *_buffer;
	unsigned int alloc_flags = 0;

	size = round_up(size, PAGE_SIZE);
	if (tail)
		while (tail->next)
			tail = tail->next;

	while (*_cur_size < size) {
		struct page *page;
		size_t need = size - *_cur_size;
		gfp_t gfp_add;
		int order = 0;

		if (!tail || bvecq_is_full(tail) || tail->mem_type != BVECQ_MEM_ALLOCED) {
			struct bvecq *p;

			p = bvecq_alloc_one(BVECQ_POOL_SLOTS, gfp, &alloc_flags);
			if (!p)
				return -ENOMEM;
			if (tail)
				bvecq_append(tail, p);
			else
				*_buffer = p;
			tail = p;
			p->mem_type = BVECQ_MEM_ALLOCED;
		}

		if (need > PAGE_SIZE)
			order = umin(ilog2(need) - PAGE_SHIFT, MAX_PAGECACHE_ORDER);

		gfp_add = 0;
		if (order > 0)
			gfp_add |= __GFP_NORETRY | __GFP_NOWARN;
		page = alloc_pages(gfp | __GFP_COMP | gfp_add, order);
		if (!page && order > 0) {
			page = alloc_pages(gfp | __GFP_COMP, 0);
			order = 0;
		}
		if (!page)
			return -ENOMEM;

		bvec_set_page(&tail->bv[tail->nr_slots], page, PAGE_SIZE << order, 0);
		*_cur_size += PAGE_SIZE << order;
		bvecq_filled_to(tail, tail->nr_slots + 1);
	}

	return 0;
}
EXPORT_SYMBOL(bvecq_expand_buffer);
