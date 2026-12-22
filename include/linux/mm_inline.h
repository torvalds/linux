/* SPDX-License-Identifier: GPL-2.0 */
#ifndef LINUX_MM_INLINE_H
#define LINUX_MM_INLINE_H

#include <linux/atomic.h>
#include <linux/huge_mm.h>
#include <linux/mm_types.h>
#include <linux/swap.h>
#include <linux/string.h>
#include <linux/userfaultfd_k.h>
#include <linux/leafops.h>
#include <linux/page_idle.h>

/**
 * folio_is_file_lru - Should the folio be on a file LRU or anon LRU?
 * @folio: The folio to test.
 *
 * We would like to get this info without a page flag, but the state
 * needs to survive until the folio is last deleted from the LRU, which
 * could be as far down as __page_cache_release.
 *
 * Return: An integer (not a boolean!) used to sort a folio onto the
 * right LRU list and to account folios correctly.
 * 1 if @folio is a regular filesystem backed page cache folio
 * or a lazily freed anonymous folio (e.g. via MADV_FREE).
 * 0 if @folio is a normal anonymous folio, a tmpfs folio or otherwise
 * ram or swap backed folio.
 */
static inline int folio_is_file_lru(const struct folio *folio)
{
	return !folio_test_swapbacked(folio);
}

/**
 * folio_flags_is_file_lru - Should the folio be on a file LRU or anon LRU?
 * @flags: The folio's flags.
 *
 * Just like folio_is_file_lru but take the folio flags directly instead.
 */
static inline int folio_flags_is_file_lru(const unsigned long *flags)
{
	return !test_bit(PG_swapbacked, flags);
}

static __always_inline void __update_lru_size(struct lruvec *lruvec,
				enum lru_list lru, enum zone_type zid,
				long nr_pages)
{
	struct pglist_data *pgdat = lruvec_pgdat(lruvec);

	lockdep_assert_held(&lruvec->lru_lock);
	WARN_ON_ONCE(nr_pages != (int)nr_pages);

	/*
	 * Batches in mm/folio.c attach an lru_size_batch while holding
	 * lru_lock, to apply the node and memcg lruvec stats only after the
	 * lock is dropped. The stats don't need lru_lock and updating them is
	 * a large part of the critical section when batching. The zone stats
	 * are still updated right away.
	 */
	if (lruvec->lru_size_batch)
		lruvec->lru_size_batch->nr_pages[lru] += nr_pages;
	else
		mod_lruvec_state(lruvec, NR_LRU_BASE + lru, nr_pages);
	__mod_zone_page_state(&pgdat->node_zones[zid],
				NR_ZONE_LRU_BASE + lru, nr_pages);
}

/*
 * __update_lru_size() for callers that don't hold lru_lock, so can't rely
 * on it disabling IRQs.
 */
static __always_inline void __update_lru_size_lockless(struct lruvec *lruvec,
				enum lru_list lru, enum zone_type zid,
				long nr_pages)
{
	struct pglist_data *pgdat = lruvec_pgdat(lruvec);

	WARN_ON_ONCE(nr_pages != (int)nr_pages);

	mod_lruvec_state(lruvec, NR_LRU_BASE + lru, nr_pages);
	mod_zone_page_state(&pgdat->node_zones[zid],
			    NR_ZONE_LRU_BASE + lru, nr_pages);
}

static __always_inline void update_lru_size(struct lruvec *lruvec,
				enum lru_list lru, enum zone_type zid,
				long nr_pages)
{
	__update_lru_size(lruvec, lru, zid, nr_pages);
#ifdef CONFIG_MEMCG
	mem_cgroup_update_lru_size(lruvec, lru, zid, nr_pages);
#endif
}

/**
 * __folio_clear_lru_flags - Clear page lru flags before releasing a page.
 * @folio: The folio that was on lru and now has a zero reference.
 */
static __always_inline void __folio_clear_lru_flags(struct folio *folio)
{
	VM_BUG_ON_FOLIO(!folio_test_lru(folio), folio);

	__folio_clear_lru(folio);

	/* this shouldn't happen, so leave the flags to bad_page() */
	if (folio_test_active(folio) && folio_test_unevictable(folio))
		return;

	__folio_clear_active(folio);
	__folio_clear_unevictable(folio);
}

/**
 * folio_lru_list - Which LRU list should a folio be on?
 * @folio: The folio to test.
 *
 * Return: The LRU list a folio should be on, as an index
 * into the array of LRU lists.
 */
static __always_inline enum lru_list folio_lru_list(const struct folio *folio)
{
	enum lru_list lru;

	VM_BUG_ON_FOLIO(folio_test_active(folio) && folio_test_unevictable(folio), folio);

	if (folio_test_unevictable(folio))
		return LRU_UNEVICTABLE;

	lru = folio_is_file_lru(folio) ? LRU_INACTIVE_FILE : LRU_INACTIVE_ANON;
	if (folio_test_active(folio))
		lru += LRU_ACTIVE;

	return lru;
}

/* no limit on that side of the seq range for lru_gen_add_folio() */
#define MIN_SEQ_UNBOUNDED	0UL
#define MAX_SEQ_UNBOUNDED	ULONG_MAX

/**
 * lru_get_gen_flags - Return the LRU generation number from folio flags.
 * @flags: folio flags
 *
 * Returns: A number between 0 and (MAX_NR_GENS - 1), inclusive. Returns
 * -1 if the flags indicate the folio is off the list (e.g., isolated).
 */
static inline int lru_get_gen_flags(unsigned long flags)
{
	int gen = (int)((flags & LRU_GEN_MASK) >> LRU_GEN_PGOFF);

	/* The gen is stored offset by one, so zero means off-list */
	VM_WARN_ON_ONCE(gen > MAX_NR_GENS);
	return gen - 1;
}

#ifdef CONFIG_LRU_GEN

static inline bool lru_gen_switching(void)
{
	DECLARE_STATIC_KEY_FALSE(lru_switch);

	return static_branch_unlikely(&lru_switch);
}
#ifdef CONFIG_LRU_GEN_ENABLED
static inline bool lru_gen_enabled(void)
{
	DECLARE_STATIC_KEY_TRUE(lru_gen_caps[NR_LRU_GEN_CAPS]);

	return static_branch_likely(&lru_gen_caps[LRU_GEN_CORE]);
}
#else
static inline bool lru_gen_enabled(void)
{
	DECLARE_STATIC_KEY_FALSE(lru_gen_caps[NR_LRU_GEN_CAPS]);

	return static_branch_unlikely(&lru_gen_caps[LRU_GEN_CORE]);
}
#endif

static inline bool lru_gen_in_fault(void)
{
	return current->in_lru_fault;
}

static inline int lru_gen_from_seq(unsigned long seq)
{
	return seq % MAX_NR_GENS;
}

static inline int lru_hist_from_seq(unsigned long seq)
{
	return seq % NR_HIST_GENS;
}

static inline int lru_tier_from_refs(unsigned int refs)
{
	/* The refs range must map into the tier index space. */
	BUILD_BUG_ON(BIT(LRU_TIER_MAX) < LRU_REFS_MAX);
	VM_WARN_ON_ONCE(refs > LRU_REFS_MAX);
	if (refs < LRU_REFS_WORKINGSET)
		return 0;
	return fls(refs - 1);
}

/**
 * lru_set_gen_flags - Set the LRU generation number to specified folio flags.
 * @flags: pointer to the folio flags
 * @gen: generation number, between 0 and (MAX_NR_GENS - 1), inclusive.
 */
static inline void lru_set_gen_flags(unsigned long *flags, int gen)
{
	BUILD_BUG_ON(LRU_GEN_MASK & LRU_REFS_MASK);
	VM_WARN_ON_ONCE(gen >= MAX_NR_GENS || gen < 0);
	/* Store gen offset by 1, zero means the folio is off-list. */
	*flags &= ~LRU_GEN_MASK;
	*flags |= (gen + 1UL) << LRU_GEN_PGOFF;
}

static inline int folio_lru_gen(const struct folio *folio)
{
	return lru_get_gen_flags(READ_ONCE(*const_folio_flags(folio, 0)));
}
#endif

/**
 * lru_set_refs_flags - Set the LRU referenced count to folio flags.
 * @flags: pointer to the folio flags
 * @refs: referenced / access count number, between 0 and LRU_REFS_MAX, inclusive.
 *
 * For MGLRU, PG_referenced, PG_workingset are used as the lower two bits of
 * refs counter, and extra bits hold the remaining higher bits. For classical
 * LRU the extra bits are not used, and the two flags have no direct
 * relationship with each other, but this helper can still be used to sync
 * them. For both cases, refs == 0 means these two flags and the extra bits
 * are all unset. And refs == 1 / 2 / 3 means PG_referenced and PG_workingset
 * encode the low two bits in binary order.
 */
static inline void lru_set_refs_flags(unsigned long *flags, unsigned int refs)
{
	VM_WARN_ON_ONCE(refs > LRU_REFS_MAX);
	BUILD_BUG_ON(LRU_REFS_MASK & (BIT(PG_referenced) | BIT(PG_workingset)));
	*flags &= ~LRU_REFS_FLAGS;
	if (refs & BIT(0))
		*flags |= BIT(PG_referenced);
	if (refs & BIT(1))
		*flags |= BIT(PG_workingset);
	if (LRU_REFS_WIDTH)
		*flags |= ((unsigned long)refs >> 2) << LRU_REFS_PGOFF;
}

/**
 * lru_get_refs_flags - Return LRU referenced / access count from folio flags.
 * @flags: folio flags
 *
 * Reads the LRU referenced count set by lru_set_refs_flags().
 */
static inline unsigned int lru_get_refs_flags(unsigned long flags)
{
	unsigned int refs;

	/* Decode the per-folio reference state. */
	refs  = !!(flags & BIT(PG_referenced));
	refs |= !!(flags & BIT(PG_workingset)) << 1;
	refs |= ((flags & LRU_REFS_MASK) >> LRU_REFS_PGOFF) << 2;
	return refs;
}

static inline unsigned int folio_lru_refs(const struct folio *folio)
{
	return lru_get_refs_flags(READ_ONCE(*const_folio_flags(folio, 0)));
}

/*
 * Referenced at least twice. Unlike lru_refs_is_active() this is not
 * bounds-checked: folio_inc_lru_refs() evaluates refs unclamped.
 */
static inline bool lru_refs_is_workingset(unsigned int refs)
{
	return refs >= LRU_REFS_WORKINGSET;
}

/**
 * __folio_set_lru_refs - Set a folio's LRU refs.
 * @folio: the folio
 * @refs: the new referenced count (0 .. LRU_REFS_MAX)
 *
 * Set the folio's LRU refs.  A folio already on a gen list is left alone,
 * its refs went into the active/inactive counters; use folio_inc_lru_refs()
 * or folio_reset_lru_refs() for those.
 */
static inline void __folio_set_lru_refs(struct folio *folio, unsigned int refs)
{
	unsigned long new_flags, old_flags = READ_ONCE(*folio_flags(folio, 0));

	do {
		new_flags = old_flags;
		lru_set_refs_flags(&new_flags, refs);
		if (lru_get_gen_flags(old_flags) != -1)
			break;
		if (new_flags == old_flags)
			break;
	} while (!try_cmpxchg(folio_flags(folio, 0), &old_flags, new_flags));
}

#ifdef CONFIG_LRU_GEN
void folio_inc_lru_refs(struct folio *folio, unsigned int flags);
bool folio_reset_lru_refs(struct folio *folio);
#else
static inline void folio_inc_lru_refs(struct folio *folio, unsigned int flags)
{
	/* Should not be called with !CONFIG_LRU_GEN */
	WARN_ON_ONCE(1);
}

static inline bool folio_reset_lru_refs(struct folio *folio)
{
	folio_clear_referenced(folio);
	return false;
}
#endif

/**
 * folio_migrate_lru_refs - copy the reference state to a new folio
 * @new: the destination folio
 * @old: the source folio
 *
 * Transfer the reference state to @new during migration: the MGLRU
 * refs count, or PG_referenced and PG_workingset (bits 0-1 of the
 * encoding) for the active/inactive LRU.
 */
static inline void folio_migrate_lru_refs(struct folio *new, const struct folio *old)
{
	VM_WARN_ON_ONCE_FOLIO(folio_test_lru(old), old);
	VM_WARN_ON_ONCE_FOLIO(folio_test_lru(new), new);
	__folio_set_lru_refs(new, folio_lru_refs(old));
}

/**
 * folio_test_workingset - Test if a folio is in the workingset.
 * @folio: the folio
 *
 * A folio is workingset when its LRU refs count reaches
 * LRU_REFS_WORKINGSET. Under the classical LRU flag encoding,
 * this is just testing the PG_workingset bit.
 *
 * Return: true if the folio is workingset.
 */
static __always_inline bool folio_test_workingset(const struct folio *folio)
{
	return lru_refs_is_workingset(folio_lru_refs(folio));
}

#ifdef CONFIG_LRU_GEN
static inline bool lru_refs_is_active(unsigned int refs)
{
	VM_WARN_ON_ONCE(refs > LRU_REFS_MAX);
	return refs >= LRU_REFS_ACTIVATED;
}

static inline bool lru_gen_is_old(struct lruvec *lruvec, int type, int gen)
{
	unsigned long min_seq = READ_ONCE(lruvec->lrugen.min_seq[type]);

	/* The MIN_NR_GENS oldest generations, which eviction scans next */
	BUILD_BUG_ON(MIN_NR_GENS != 2);
	return gen == lru_gen_from_seq(min_seq) ||
	       gen == lru_gen_from_seq(min_seq + 1);
}

static inline void lru_gen_update_size(struct lruvec *lruvec, int type,
				       struct folio *folio, int old_gen, int new_gen)
{
	int zone = folio_zonenum(folio);
	int delta = folio_nr_pages(folio);
	struct lru_gen_folio *lrugen = &lruvec->lrugen;

	VM_WARN_ON_ONCE(old_gen != -1 && old_gen >= MAX_NR_GENS);
	VM_WARN_ON_ONCE(new_gen != -1 && new_gen >= MAX_NR_GENS);
	VM_WARN_ON_ONCE(old_gen == -1 && new_gen == -1);

	if (old_gen >= 0)
		atomic_long_sub(delta, &lrugen->nr_pages[old_gen][type][zone]);
	if (new_gen >= 0)
		atomic_long_add(delta, &lrugen->nr_pages[new_gen][type][zone]);
}

static inline unsigned long lru_gen_folio_seq(const struct lruvec *lruvec,
					      const struct folio *folio)
{
	int age;
	int type = folio_is_file_lru(folio);
	const struct lru_gen_folio *lrugen = &lruvec->lrugen;
	bool workingset = lru_refs_is_workingset(folio_lru_refs(folio));

	/*
	 * +------------------------------------------+------------------------------------------+
	 * |     Accessed through page tables and     |     Accessed through file descriptors    |
	 * | promoted by folio_inc_lru_refs_walk()    | protected by folio_inc_lru_refs/inc_gen  |
	 * +------------------------------------------+------------------------------------------+
	 * | PG_active (set at isolation or refault)  |                                          |
	 * +--------------------+---------------------+--------------------+---------------------+
	 * |     workingset     |                     |     workingset     |                     |
	 * +------------------------------------------+------------------------------------------+
	 * |<-------------- MIN_NR_GENS ------------->|                                          |
	 * |<----------------------------------- MAX_NR_GENS ----------------------------------->|
	 */
	if (folio_test_active(folio))
		age = MIN_NR_GENS - workingset;
	else if ((!folio_is_file_lru(folio) && !folio_test_swapcache(folio)) ||
		 (folio_test_reclaim(folio) &&
		  (folio_test_dirty(folio) || folio_test_writeback(folio))))
		age = MIN_NR_GENS;
	else
		age = MAX_NR_GENS - workingset;

	return max(READ_ONCE(lrugen->max_seq) - age + 1, READ_ONCE(lrugen->min_seq[type]));
}

/*
 * Cap the seq to [min_seq, max_seq], see MIN_SEQ_UNBOUNDED and
 * MAX_SEQ_UNBOUNDED for no limit. tail only picks which end of the list
 * the folio is added to.
 */
static inline bool lru_gen_add_folio(struct lruvec *lruvec, struct folio *folio,
				     unsigned long min_seq, unsigned long max_seq,
				     bool tail)
{
	unsigned long seq;
	unsigned long flags;
	unsigned int refs;
	int gen;
	int type = folio_is_file_lru(folio);
	int zone = folio_zonenum(folio);
	int delta = folio_nr_pages(folio);
	enum lru_list lru = type * LRU_INACTIVE_FILE;
	struct lru_gen_folio *lrugen = &lruvec->lrugen;

	BUILD_BUG_ON(BIT(LRU_GEN_WIDTH - 1) != MAX_NR_GENS);
	VM_WARN_ON_ONCE_FOLIO(folio_lru_gen(folio) != -1, folio);

	if (folio_test_unevictable(folio) || !lrugen->enabled)
		return false;

	seq = lru_gen_folio_seq(lruvec, folio);
	seq = max(seq, min(min_seq, lrugen->max_seq));
	seq = min(seq, max_seq);
	gen = lru_gen_from_seq(seq);
	flags = (gen + 1UL) << LRU_GEN_PGOFF;
	/* see the comment on MIN_NR_GENS about PG_active */
	flags = set_mask_bits(folio_flags(folio, 0), LRU_GEN_MASK | BIT(PG_active), flags);
	/* use the refs from the atomic snapshot to avoid raced update */
	refs = lru_get_refs_flags(flags);

	lru_gen_update_size(lruvec, type, folio, -1, gen);
	if (lru_refs_is_active(refs))
		lru += LRU_ACTIVE;
	__update_lru_size(lruvec, lru, zone, delta);

	/* for folio_rotate_reclaimable() */
	if (tail)
		list_add_tail(&folio->lru, &lrugen->folios[gen][type][zone]);
	else
		list_add(&folio->lru, &lrugen->folios[gen][type][zone]);

	return true;
}

static inline bool lru_gen_del_folio(struct lruvec *lruvec, struct folio *folio, bool reclaiming)
{
	unsigned long flags = READ_ONCE(*folio_flags(folio, 0)), new_flags;
	unsigned int refs;
	int gen;
	int type = folio_is_file_lru(folio);
	int zone = folio_zonenum(folio);
	int delta = folio_nr_pages(folio);
	enum lru_list lru = type * LRU_INACTIVE_FILE;

	if (lru_get_gen_flags(flags) < 0)
		return false;

	VM_WARN_ON_ONCE_FOLIO(folio_test_active(folio), folio);
	VM_WARN_ON_ONCE_FOLIO(folio_test_unevictable(folio), folio);

	/*
	 * Keep the gen info in PG_active while isolated, see lru_gen_folio_seq.
	 * Only lruvec lock holders set or clear the gen, but a lazy promotion
	 * can move it, and the refs for the accounting need the same snapshot.
	 */
	do {
		gen = lru_get_gen_flags(flags);
		refs = lru_get_refs_flags(flags);
		new_flags = flags & ~LRU_GEN_MASK;
		if (!reclaiming && ((lruvec->lrugen.max_seq - gen) % MAX_NR_GENS) < MIN_NR_GENS)
			new_flags |= BIT(PG_active);
	} while (!try_cmpxchg(folio_flags(folio, 0), &flags, new_flags));

	lru_gen_update_size(lruvec, type, folio, gen, -1);
	if (lru_refs_is_active(refs))
		lru += LRU_ACTIVE;
	__update_lru_size(lruvec, lru, zone, -delta);
	list_del(&folio->lru);

	return true;
}
#else /* !CONFIG_LRU_GEN */

static inline bool lru_gen_enabled(void)
{
	return false;
}

static inline bool lru_gen_switching(void)
{
	return false;
}

static inline bool lru_gen_in_fault(void)
{
	return false;
}

static inline bool lru_gen_add_folio(struct lruvec *lruvec, struct folio *folio,
				     unsigned long min_seq, unsigned long max_seq,
				     bool tail)
{
	return false;
}

static inline bool lru_gen_del_folio(struct lruvec *lruvec, struct folio *folio, bool reclaiming)
{
	return false;
}
#endif /* CONFIG_LRU_GEN */

/**
 * folio_inc_lru_refs_fast - Bump folio refs count without promotion.
 * @folio: the folio
 *
 * Raise refs from 0 to LRU_REFS_REFERENCED and leave hotter folios
 * untouched. For a folio off the gen lists with MGLRU off, a plain
 * PG_referenced set. This replaces folio_set_referenced(), which corrupts
 * the MGLRU refs count, for paths that must stay cheap like GUP-fast: no
 * lruvec lookup, accounting or promotion. Use folio_mark_accessed()
 * everywhere else.
 */
static inline void folio_inc_lru_refs_fast(struct folio *folio)
{
	unsigned long new_flags, old_flags = READ_ONCE(*folio_flags(folio, 0));

	BUILD_BUG_ON(LRU_REFS_REFERENCED >= LRU_REFS_ACTIVATED);
	do {
		if (old_flags & BIT(PG_referenced))
			break;
		if (lru_get_gen_flags(old_flags) >= 0 || lru_gen_enabled()) {
			if (old_flags & LRU_REFS_FLAGS)
				break;
		}
		new_flags = old_flags | BIT(PG_referenced);
	} while (!try_cmpxchg(folio_flags(folio, 0), &old_flags, new_flags));
}

/**
 * folio_test_lru_refs - Test if an LRU managed folio has been referenced.
 * @folio: The folio to test.
 *
 * Returns true if the MGLRU refs count is nonzero, or PG_referenced is set,
 * which is also correct for the non-MGLRU case, or if PG_young is set. Kept
 * as a separate helper, to avoid splattering the lru_gen_enabled() static key.
 */
static inline bool folio_test_lru_refs(const struct folio *folio)
{
	if (folio_test_young(folio))
		return true;
	if (lru_gen_enabled())
		return folio_lru_refs(folio) > 0;
	return folio_test_referenced(folio);
}

/**
 * folio_clear_lru_refs - Clear the referenced state of an LRU managed folio.
 * @folio: The folio to clear.
 *
 * Reset the refs count, or just PG_referenced for the classical LRU, and
 * clear PG_young. During lru_gen_switching() a folio is still on a gen list
 * after lru_gen_enabled() turns false, so folio_clear_referenced() is only
 * safe for isolated folios.
 */
static inline void folio_clear_lru_refs(struct folio *folio)
{
	folio_test_clear_young(folio);
	/* A folio that does not read as referenced has nothing to clear. */
	if (folio_test_lru_refs(folio))
		folio_reset_lru_refs(folio);
}

/*
 * For the classical LRU or isolated folios only: with MGLRU the PG_workingset
 * bit is part of the folio refs count maintained by folio_inc_lru_refs(),
 * a raw set would corrupt it.  The warning below catches folios still on a
 * gen list, the classical paths in the switching window only see off-list ones.
 */
static __always_inline void folio_set_workingset(struct folio *folio)
{
	unsigned long flags;

	flags = set_mask_bits(folio_flags(folio, 0), BIT(PG_workingset),
			      BIT(PG_workingset));
	VM_WARN_ON_ONCE(lru_get_gen_flags(flags) != -1);
}

static __always_inline
void lruvec_add_folio(struct lruvec *lruvec, struct folio *folio)
{
	enum lru_list lru = folio_lru_list(folio);

	VM_WARN_ON_ONCE_FOLIO(!folio_matches_lruvec(folio, lruvec), folio);

	if (lru_gen_add_folio(lruvec, folio, MIN_SEQ_UNBOUNDED, MAX_SEQ_UNBOUNDED, false))
		return;

	update_lru_size(lruvec, lru, folio_zonenum(folio),
			folio_nr_pages(folio));
	if (lru != LRU_UNEVICTABLE)
		list_add(&folio->lru, &lruvec->lists[lru]);
}

static __always_inline
void lruvec_add_folio_tail(struct lruvec *lruvec, struct folio *folio)
{
	enum lru_list lru = folio_lru_list(folio);

	VM_WARN_ON_ONCE_FOLIO(!folio_matches_lruvec(folio, lruvec), folio);

#ifdef CONFIG_LRU_GEN
	/* the tail of the LRU is the tail of the oldest gen */
	if (lru_gen_add_folio(lruvec, folio, MIN_SEQ_UNBOUNDED,
			      READ_ONCE(lruvec->lrugen.min_seq[folio_is_file_lru(folio)]),
			      true))
		return;
#endif

	update_lru_size(lruvec, lru, folio_zonenum(folio),
			folio_nr_pages(folio));
	/* This is not expected to be used on LRU_UNEVICTABLE */
	list_add_tail(&folio->lru, &lruvec->lists[lru]);
}

static __always_inline
void lruvec_del_folio(struct lruvec *lruvec, struct folio *folio)
{
	enum lru_list lru = folio_lru_list(folio);

	VM_WARN_ON_ONCE_FOLIO(!folio_matches_lruvec(folio, lruvec), folio);

	if (lru_gen_del_folio(lruvec, folio, false))
		return;

	if (lru != LRU_UNEVICTABLE)
		list_del(&folio->lru);
	update_lru_size(lruvec, lru, folio_zonenum(folio),
			-folio_nr_pages(folio));
}

#ifdef CONFIG_ANON_VMA_NAME
/* mmap_lock should be read-locked */
static inline void anon_vma_name_get(struct anon_vma_name *anon_name)
{
	if (anon_name)
		kref_get(&anon_name->kref);
}

static inline void anon_vma_name_put(struct anon_vma_name *anon_name)
{
	if (anon_name)
		kref_put(&anon_name->kref, anon_vma_name_free);
}

static inline
struct anon_vma_name *anon_vma_name_reuse(struct anon_vma_name *anon_name)
{
	/* Prevent anon_name refcount saturation early on */
	if (kref_read(&anon_name->kref) < REFCOUNT_MAX) {
		anon_vma_name_get(anon_name);
		return anon_name;

	}
	return anon_vma_name_alloc(anon_name->name);
}

static inline void dup_anon_vma_name(struct vm_area_struct *orig_vma,
				     struct vm_area_struct *new_vma)
{
	struct anon_vma_name *anon_name = anon_vma_name(orig_vma);

	if (anon_name)
		new_vma->anon_name = anon_vma_name_reuse(anon_name);
}

static inline void free_anon_vma_name(struct vm_area_struct *vma)
{
	/*
	 * Not using anon_vma_name because it generates a warning if mmap_lock
	 * is not held, which might be the case here.
	 */
	anon_vma_name_put(vma->anon_name);
}

static inline bool anon_vma_name_eq(struct anon_vma_name *anon_name1,
				    struct anon_vma_name *anon_name2)
{
	if (anon_name1 == anon_name2)
		return true;

	return anon_name1 && anon_name2 &&
		!strcmp(anon_name1->name, anon_name2->name);
}

#else /* CONFIG_ANON_VMA_NAME */
static inline void anon_vma_name_get(struct anon_vma_name *anon_name) {}
static inline void anon_vma_name_put(struct anon_vma_name *anon_name) {}
static inline void dup_anon_vma_name(struct vm_area_struct *orig_vma,
				     struct vm_area_struct *new_vma) {}
static inline void free_anon_vma_name(struct vm_area_struct *vma) {}

static inline bool anon_vma_name_eq(struct anon_vma_name *anon_name1,
				    struct anon_vma_name *anon_name2)
{
	return true;
}

#endif  /* CONFIG_ANON_VMA_NAME */

void pfnmap_track_ctx_release(struct kref *ref);

static inline void mm_init_tlb_flush(struct mm_struct *mm)
{
	atomic_set(&mm->tlb_flush_pending, 0);
#ifdef CONFIG_ARCH_WANT_BATCHED_UNMAP_TLB_FLUSH
	atomic_set(&mm->tlb_flush_batch_pending, 0);
	atomic_set(&mm->tlb_flush_batch_flushed, 0);
#endif
}

static inline void inc_tlb_flush_pending(struct mm_struct *mm)
{
	atomic_inc(&mm->tlb_flush_pending);
	/*
	 * The only time this value is relevant is when there are indeed pages
	 * to flush. And we'll only flush pages after changing them, which
	 * requires the PTL.
	 *
	 * So the ordering here is:
	 *
	 *	atomic_inc(&mm->tlb_flush_pending);
	 *	spin_lock(&ptl);
	 *	...
	 *	set_pte_at();
	 *	spin_unlock(&ptl);
	 *
	 *				spin_lock(&ptl)
	 *				mm_tlb_flush_pending();
	 *				....
	 *				spin_unlock(&ptl);
	 *
	 *	flush_tlb_range();
	 *	atomic_dec(&mm->tlb_flush_pending);
	 *
	 * Where the increment if constrained by the PTL unlock, it thus
	 * ensures that the increment is visible if the PTE modification is
	 * visible. After all, if there is no PTE modification, nobody cares
	 * about TLB flushes either.
	 *
	 * This very much relies on users (mm_tlb_flush_pending() and
	 * mm_tlb_flush_nested()) only caring about _specific_ PTEs (and
	 * therefore specific PTLs), because with SPLIT_PTE_PTLOCKS and RCpc
	 * locks (PPC) the unlock of one doesn't order against the lock of
	 * another PTL.
	 *
	 * The decrement is ordered by the flush_tlb_range(), such that
	 * mm_tlb_flush_pending() will not return false unless all flushes have
	 * completed.
	 */
}

static inline void dec_tlb_flush_pending(struct mm_struct *mm)
{
	/*
	 * See inc_tlb_flush_pending().
	 *
	 * This cannot be smp_mb__before_atomic() because smp_mb() simply does
	 * not order against TLB invalidate completion, which is what we need.
	 *
	 * Therefore we must rely on tlb_flush_*() to guarantee order.
	 */
	atomic_dec(&mm->tlb_flush_pending);
}

static inline bool mm_tlb_flush_pending(const struct mm_struct *mm)
{
	/*
	 * Must be called after having acquired the PTL; orders against that
	 * PTLs release and therefore ensures that if we observe the modified
	 * PTE we must also observe the increment from inc_tlb_flush_pending().
	 *
	 * That is, it only guarantees to return true if there is a flush
	 * pending for _this_ PTL.
	 */
	return atomic_read(&mm->tlb_flush_pending);
}

static inline bool mm_tlb_flush_nested(const struct mm_struct *mm)
{
	/*
	 * Similar to mm_tlb_flush_pending(), we must have acquired the PTL
	 * for which there is a TLB flush pending in order to guarantee
	 * we've seen both that PTE modification and the increment.
	 *
	 * (no requirement on actually still holding the PTL, that is irrelevant)
	 */
	return atomic_read(&mm->tlb_flush_pending) > 1;
}

#ifdef CONFIG_MMU
/*
 * Computes the pte marker to copy from the given source entry into dst_vma.
 * If no marker should be copied, returns 0.
 * The caller should insert a new pte created with make_pte_marker().
 */
static inline pte_marker copy_pte_marker(
		softleaf_t entry, struct vm_area_struct *dst_vma)
{
	const pte_marker srcm = softleaf_to_marker(entry);
	/* Always copy error entries. */
	pte_marker dstm = srcm & (PTE_MARKER_POISONED | PTE_MARKER_GUARD);

	/* Only copy PTE markers if UFFD register matches. */
	if ((srcm & PTE_MARKER_UFFD_WP) && userfaultfd_wp(dst_vma))
		dstm |= PTE_MARKER_UFFD_WP;

	return dstm;
}

static inline bool vma_has_recency(const struct vm_area_struct *vma)
{
	if (vma_test_any(vma, VMA_SEQ_READ_BIT, VMA_RAND_READ_BIT))
		return false;

	if (vma->vm_file && (vma->vm_file->f_mode & FMODE_NOREUSE))
		return false;

	return true;
}

/*
 * Mark a folio accessed if the VMA has recency: accesses to a VM_SEQ_READ,
 * VM_RAND_READ or FMODE_NOREUSE mapping do not predict reuse, so bumping
 * the folio's LRU refs for them may even hurt the performance.
 */
static inline void folio_mark_accessed_vma(struct folio *folio,
					   const struct vm_area_struct *vma)
{
	if (likely(vma_has_recency(vma)))
		folio_mark_accessed(folio);
}
#endif

/**
 * num_pages_contiguous() - determine the number of contiguous pages
 *			    that represent contiguous PFNs
 * @pages: an array of page pointers
 * @nr_pages: length of the array, at least 1
 *
 * Determine the number of contiguous pages that represent contiguous PFNs
 * in @pages, starting from the first page.
 *
 * In some kernel configs contiguous PFNs will not have contiguous struct
 * pages. In these configurations num_pages_contiguous() will return a num
 * smaller than ideal number. The caller should continue to check for pfn
 * contiguity after each call to num_pages_contiguous().
 *
 * Returns the number of contiguous pages.
 */
static inline size_t num_pages_contiguous(struct page **pages, size_t nr_pages)
{
	struct page *cur_page = pages[0];
	unsigned long section = memdesc_section(&cur_page->flags);
	size_t i;

	for (i = 1; i < nr_pages; i++) {
		if (++cur_page != pages[i])
			break;
		/*
		 * In unproblematic kernel configs, page_to_section() == 0 and
		 * the whole check will get optimized out.
		 */
		if (memdesc_section(&cur_page->flags) != section)
			break;
	}

	return i;
}

#endif
