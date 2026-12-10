/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2013 Jozsef Kadlecsik <kadlec@netfilter.org> */

#ifndef _IP_SET_HASH_GEN_H
#define _IP_SET_HASH_GEN_H

#include <linux/rcupdate.h>
#include <linux/jhash.h>
#include <linux/types.h>
#include <linux/rhashtable.h>
#include <linux/seqlock.h>
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/ipset/ip_set.h>

#define __ipset_dereference(p)		\
	rcu_dereference_protected(p, 1)
#define ipset_dereference_nfnl(p)	\
	rcu_dereference_protected(p,	\
		lockdep_nfnl_is_held(NFNL_SUBSYS_IPSET))
#define ipset_dereference_bh_nfnl(p)	\
	rcu_dereference_bh_check(p, 	\
		lockdep_nfnl_is_held(NFNL_SUBSYS_IPSET))

/* Kept for backward compatibility */
#define AHASH_INIT_SIZE			2
#define AHASH_MAX_SIZE			(6 * AHASH_INIT_SIZE)

struct htable_gc {
	struct delayed_work dwork;
	struct ip_set *set;	/* Set the gc belongs to */
};

#ifndef IPSET_NET_COUNT
#define IPSET_NET_COUNT		1
#endif

/**
 * struct net_prefix - Representation of a network prefix.
 * @cidr: The CIDR prefix length.
 * @count: Number of occurrences.
 */
struct net_prefix {
	u32 cidr:8;
	u32 count:24;
};

#define CIDR_MAX_COUNT ((1 << 24) - 1)

/**
 * struct net_prefixes - A collection of network prefixes.
 * @rcu: RCU head
 * @seq: Sequence counter guarding in-place reordering of @nets
 * @len: Number of entries in the array.
 * @nets: Array of net_prefix structures (sorted by CIDR descending).
 *
 * @nets entries are updated in place under @set's lock. A single entry's
 * cidr/count pair is always updated atomically via READ_ONCE()/WRITE_ONCE(),
 * but removing an entry also shifts every following entry down by one slot.
 * Lockless readers that scan the whole array (i.e. more than a single
 * indexed slot) must use @seq to detect and retry across such a shift.
 */
struct net_prefixes {
	struct rcu_head rcu;
	seqcount_spinlock_t seq;
	u8 len;
	struct net_prefix nets[] __counted_by(len);
};

#ifdef IP_SET_HASH_WITH_NETS
#if IPSET_NET_COUNT > 1
#define __CIDR(cidr, i)		(cidr[i])
#else
#define __CIDR(cidr, i)		(cidr)
#endif
#ifdef IP_SET_HASH_WITH_NETS_PACKED
/* When cidr is packed with nomatch, cidr - 1 is stored in the data entry */
#define DCIDR_PUT(cidr)		((cidr) - 1)
#define DCIDR_GET(cidr, i)	(__CIDR(cidr, i) + 1)
#else
#define DCIDR_PUT(cidr)		(cidr)
#define DCIDR_GET(cidr, i)	__CIDR(cidr, i)
#endif

#define INIT_CIDR(n, host_mask) ({				\
	const struct net_prefixes *__n = rcu_dereference(n);	\
	struct net_prefix __p =					\
		__n->len ? READ_ONCE(__n->nets[0])		\
			 : (struct net_prefix){};		\
	DCIDR_PUT(__p.count ? __p.cidr : host_mask);		\
})

#endif /* IP_SET_HASH_WITH_NETS */

#define SET_ELEM_EXPIRED(set, d)	\
	(SET_WITH_TIMEOUT(set) &&	\
	 ip_set_timeout_expired(ext_timeout(d, set)))

#if defined(IP_SET_HASH_WITH_NETMASK) || defined(IP_SET_HASH_WITH_BITMASK)
static const union nf_inet_addr onesmask = {
	.all[0] = 0xffffffff,
	.all[1] = 0xffffffff,
	.all[2] = 0xffffffff,
	.all[3] = 0xffffffff
};

static const union nf_inet_addr zeromask = {};
#endif

#endif /* _IP_SET_HASH_GEN_H */

#ifndef MTYPE
#error "MTYPE is not defined!"
#endif

#ifndef HTYPE
#error "HTYPE is not defined!"
#endif

#ifndef HOST_MASK
#error "HOST_MASK is not defined!"
#endif

/* Family dependent templates */

#undef ahash_data
#undef mtype_data_equal
#undef mtype_do_data_match
#undef mtype_data_set_flags
#undef mtype_data_reset_elem
#undef mtype_data_reset_flags
#undef mtype_data_netmask
#undef mtype_data_list
#undef mtype_data_next
#undef mtype_elem

#undef mtype_key_equal
#undef mtype_data_isexact
#undef mtype_data_isequal

#undef mtype_rht_elem
#undef mtype_rht_hashfn
#undef mtype_rht_obj_hashfn
#undef mtype_rht_cmpfn
#undef mtype_rht_params

#undef mtype_group
#undef mtype_group_rht_params
#undef mtype_group_obj_hashfn
#undef mtype_group_cmpfn
#undef mtype_group_get_or_create
#undef mtype_group_remove_elem
#undef mtype_group_unlock
#undef mtype_group_find
#undef mtype_group_test
#undef mtype_group_list
#undef mtype_flush_group

#undef mtype_add_cidr
#undef mtype_del_cidr
#undef mtype_del_cidr_all
#undef mtype_flush_elem
#undef mtype_flush
#undef mtype_destroy
#undef mtype_same_set
#undef mtype_kadt
#undef mtype_uadt

#undef mtype_remove_random
#undef mtype_remove_cmpfn
#undef mtype_warn_full
#undef mtype_new_elem
#undef mtype_add_replace_old
#undef mtype_add
#undef mtype_del
#undef mtype_test_cidrs
#undef mtype_test
#undef mtype_uref
#undef mtype_list_iter
#undef mtype_rht_size
#undef mtype_head
#undef mtype_list
#undef mtype_gc_do
#undef mtype_gc
#undef mtype_gc_init
#undef mtype_cancel_gc
#undef mtype_variant
#undef mtype_data_match

#undef htype

#define mtype_data_equal	IPSET_TOKEN(MTYPE, _data_equal)
#ifdef IP_SET_HASH_WITH_MULTI
#define mtype_key_equal		IPSET_TOKEN(MTYPE, _key_equal)
#define mtype_data_isexact	IPSET_TOKEN(MTYPE, _data_isexact)
#define mtype_data_isequal	IPSET_TOKEN(MTYPE, _data_isequal)
#endif
#ifdef IP_SET_HASH_WITH_NETS
#define mtype_do_data_match	IPSET_TOKEN(MTYPE, _do_data_match)
#else
#define mtype_do_data_match(d)	1
#endif
#define mtype_data_set_flags	IPSET_TOKEN(MTYPE, _data_set_flags)
#define mtype_data_reset_elem	IPSET_TOKEN(MTYPE, _data_reset_elem)
#define mtype_data_reset_flags	IPSET_TOKEN(MTYPE, _data_reset_flags)
#define mtype_data_netmask	IPSET_TOKEN(MTYPE, _data_netmask)
#define mtype_data_list		IPSET_TOKEN(MTYPE, _data_list)
#define mtype_data_next		IPSET_TOKEN(MTYPE, _data_next)
#define mtype_elem		IPSET_TOKEN(MTYPE, _elem)

#define mtype_rht_elem		IPSET_TOKEN(MTYPE, _rht_elem)
#define mtype_rht_hashfn	IPSET_TOKEN(MTYPE, _rht_hashfn)
#define mtype_rht_obj_hashfn	IPSET_TOKEN(MTYPE, _rht_obj_hashfn)
#define mtype_rht_cmpfn		IPSET_TOKEN(MTYPE, _rht_cmpfn)
#define mtype_rht_params	IPSET_TOKEN(MTYPE, _rht_params)

#ifdef IP_SET_HASH_WITH_MULTI
#define mtype_group		IPSET_TOKEN(MTYPE, _group)
#define mtype_group_rht_params	IPSET_TOKEN(MTYPE, _group_rht_params)
#define mtype_group_obj_hashfn	IPSET_TOKEN(MTYPE, _group_obj_hashfn)
#define mtype_group_cmpfn	IPSET_TOKEN(MTYPE, _group_cmpfn)
#define mtype_group_get_or_create IPSET_TOKEN(MTYPE, _group_get_or_create)
#define mtype_group_remove_elem IPSET_TOKEN(MTYPE, _group_remove_elem)
#define mtype_group_unlock	IPSET_TOKEN(MTYPE, _group_unlock)
#define mtype_group_find	IPSET_TOKEN(MTYPE, _group_find)
#define mtype_group_test	IPSET_TOKEN(MTYPE, _group_test)
#define mtype_group_list	IPSET_TOKEN(MTYPE, _group_list)
#define mtype_flush_group	IPSET_TOKEN(MTYPE, _flush_group)
#endif

#define mtype_add_cidr		IPSET_TOKEN(MTYPE, _add_cidr)
#define mtype_del_cidr		IPSET_TOKEN(MTYPE, _del_cidr)
#define mtype_del_cidr_all	IPSET_TOKEN(MTYPE, _del_cidr_all)
#define mtype_flush_elem	IPSET_TOKEN(MTYPE, _flush_elem)
#define mtype_flush		IPSET_TOKEN(MTYPE, _flush)
#define mtype_destroy		IPSET_TOKEN(MTYPE, _destroy)
#define mtype_same_set		IPSET_TOKEN(MTYPE, _same_set)
#define mtype_kadt		IPSET_TOKEN(MTYPE, _kadt)
#define mtype_uadt		IPSET_TOKEN(MTYPE, _uadt)

#define mtype_remove_random	IPSET_TOKEN(MTYPE, _remove_random)
#define mtype_remove_cmpfn	IPSET_TOKEN(MTYPE, _remove_cmpfn)
#define mtype_warn_full		IPSET_TOKEN(MTYPE, _warn_full)
#define mtype_new_elem		IPSET_TOKEN(MTYPE, _new_elem)
#define mtype_add_replace_old	IPSET_TOKEN(MTYPE, _add_replace_old)
#define mtype_add		IPSET_TOKEN(MTYPE, _add)
#define mtype_del		IPSET_TOKEN(MTYPE, _del)
#define mtype_test_cidrs	IPSET_TOKEN(MTYPE, _test_cidrs)
#define mtype_test		IPSET_TOKEN(MTYPE, _test)
#define mtype_uref		IPSET_TOKEN(MTYPE, _uref)
#define mtype_list_iter		IPSET_TOKEN(MTYPE, _list_iter)
#define mtype_rht_size		IPSET_TOKEN(MTYPE, _rht_size)
#define mtype_head		IPSET_TOKEN(MTYPE, _head)
#define mtype_list		IPSET_TOKEN(MTYPE, _list)
#define mtype_gc_do		IPSET_TOKEN(MTYPE, _gc_do)
#define mtype_gc		IPSET_TOKEN(MTYPE, _gc)
#define mtype_gc_init		IPSET_TOKEN(MTYPE, _gc_init)
#define mtype_cancel_gc		IPSET_TOKEN(MTYPE, _cancel_gc)
#define mtype_variant		IPSET_TOKEN(MTYPE, _variant)
#define mtype_data_match	IPSET_TOKEN(MTYPE, _data_match)

#ifndef HKEY_DATALEN
#define HKEY_DATALEN		sizeof(struct mtype_elem)
#endif

#define htype			MTYPE

/* Per-element rhashtable object.  Extensions follow the elem field inline;
 * allocate as offsetof(struct mtype_rht_elem, elem) + set->dsize bytes.
 */
struct mtype_rht_elem {
#ifdef IP_SET_HASH_WITH_MULTI
	struct hlist_node node;	/* linked into the owning group's iface_list */
#else
	struct rhash_head node;
#endif
	struct rcu_head rcu;		/* deferred free after removal */

	/* element data; must be last. extensions follow. */
	struct mtype_elem elem __aligned(__alignof__(u64));
};

#ifdef IP_SET_HASH_WITH_MULTI
/* Max number of interface-differentiated elements sharing one net/cidr/
 * physdev key. Chain length is bounded so test/add/del stay cheap.
 */
#define IPSET_GROUP_MAX_ENTRIES	64

/**
 * struct mtype_group - all elements sharing one net/cidr/physdev key
 * @node: linkage in @htype.ht, keyed by @key via mtype_key_equal()
 * @key: representative net/cidr/physdev key, used for hashing/lookup only
 * @lock: protects @iface_list and @dead
 * @dead: true once unlinked from @htype.ht; group is being freed
 * @iface_list: RCU-protected list of mtype_rht_elem sharing @key
 * @rcu: RCU head for deferred free
 *
 * hash:net,iface stores several elements under the same net/cidr/physdev
 * key, differentiated by interface name (and, optionally, an interface
 * name prefix via the wildcard flag). A group owns that small, bounded
 * set of elements so lookups can apply iface-matching precedence (exact
 * beats wildcard) without depending on list insertion order.
 */
struct mtype_group {
	struct rhash_head node;
	struct mtype_elem key;
	spinlock_t lock;
	bool dead;
	struct hlist_head iface_list;
	struct rcu_head rcu;
};
#endif

/* jhash of the lookup key */
static u32 mtype_rht_hashfn(const void *data, u32 len, u32 seed)
{
	BUILD_BUG_ON(HKEY_DATALEN % sizeof(u32) != 0);
	return jhash2((const u32 *)data, HKEY_DATALEN / sizeof(u32), seed);
}

#ifndef IP_SET_HASH_WITH_MULTI
/* jhash of an existing element object */
static u32 mtype_rht_obj_hashfn(const void *obj, u32 len, u32 seed)
{
	const struct mtype_rht_elem *e = obj;
#ifdef IP_SET_HASH_WITH_NETS
	/* Reset transient flags (e.g. nomatch) before hashing so that the
	 * object hash always equals the lookup-key hash computed by hashfn.
	 */
	struct mtype_elem tmp;
	u8 flags = 0;

	memcpy(&tmp, &e->elem, HKEY_DATALEN);
	mtype_data_reset_flags(&tmp, &flags);
	return jhash2((const u32 *)&tmp, HKEY_DATALEN / sizeof(u32), seed);
#else
	return jhash2((const u32 *)&e->elem, HKEY_DATALEN / sizeof(u32), seed);
#endif
}

/* 0 = key matches object (equal), non-zero = not equal */
static int mtype_rht_cmpfn(struct rhashtable_compare_arg *arg, const void *obj)
{
	const struct mtype_rht_elem *e = obj;

	return !mtype_data_equal(&e->elem,
				 (const struct mtype_elem *)arg->key);
}

static const struct rhashtable_params mtype_rht_params = {
	.head_offset	= offsetof(struct mtype_rht_elem, node),
	.key_offset	= offsetof(struct mtype_rht_elem, elem),
	.hashfn		= mtype_rht_hashfn,
	.obj_hashfn	= mtype_rht_obj_hashfn,
	.obj_cmpfn	= mtype_rht_cmpfn,
	.key_len	= HKEY_DATALEN,
};
#else /* IP_SET_HASH_WITH_MULTI */
/* jhash of an existing group's representative key */
static u32 mtype_group_obj_hashfn(const void *obj, u32 len, u32 seed)
{
	const struct mtype_group *grp = obj;
#ifdef IP_SET_HASH_WITH_NETS
	struct mtype_elem tmp;
	u8 flags = 0;

	memcpy(&tmp, &grp->key, HKEY_DATALEN);
	mtype_data_reset_flags(&tmp, &flags);
	return jhash2((const u32 *)&tmp, HKEY_DATALEN / sizeof(u32), seed);
#else
	return jhash2((const u32 *)&grp->key, HKEY_DATALEN / sizeof(u32), seed);
#endif
}

/* 0 = key matches group (equal), non-zero = not equal. Only the narrow
 * net/cidr/physdev key is compared: iface/wildcard differentiate elements
 * *within* a group, not which group an element belongs to.
 */
static int mtype_group_cmpfn(struct rhashtable_compare_arg *arg, const void *obj)
{
	const struct mtype_group *grp = obj;

	return !mtype_key_equal(&grp->key, (const struct mtype_elem *)arg->key);
}

static const struct rhashtable_params mtype_group_rht_params = {
	.head_offset	= offsetof(struct mtype_group, node),
	.key_offset	= offsetof(struct mtype_group, key),
	.hashfn		= mtype_rht_hashfn,
	.obj_hashfn	= mtype_group_obj_hashfn,
	.obj_cmpfn	= mtype_group_cmpfn,
	.key_len	= HKEY_DATALEN,
};
#endif /* IP_SET_HASH_WITH_MULTI */

/* The hash set type */
struct htype {
	struct rhashtable ht;	/* the hash table: elements, or groups for "multi" */
#ifdef IP_SET_HASH_WITH_MULTI
	atomic_t nelems;	/* total elements across all groups */
#endif
	struct net_prefixes __rcu *rnets[IPSET_NET_COUNT]; /* cidr prefixes */
	struct htable_gc gc;	/* gc workqueue */
	u32 maxelem;		/* max elements in the hash */
	u32 initval;		/* kept for backward compatibility */
#ifdef IP_SET_HASH_WITH_MARKMASK
	u32 markmask;		/* markmask value for mark mask to store */
#endif
	u8 htable_bits;		/* kept for backward compatibility */
	u8 bucketsize;		/* kept for backward compatibility */
#if defined(IP_SET_HASH_WITH_NETMASK) || defined(IP_SET_HASH_WITH_BITMASK)
	u8 netmask;		/* netmask value for subnets to store */
	union nf_inet_addr bitmask;	/* stores bitmask */
#endif
	/* Because 'next' is IPv4/IPv6 dependent, no elements of this
	 * structure and referred in create() may come after 'next'.
	 */
	struct mtype_elem next; /* temporary storage for uadd */
};

#define ipset_hash_elem_destroy_free(set, e) do {				\
	typeof(set) __set = (set);						\
	typeof(e) __e = (e);							\
	mtype_del_cidr_all(__set, __set->data, &__e->elem);			\
	ip_set_ext_destroy(__set, &__e->elem);					\
	kfree_rcu(__e, rcu);							\
} while (0)

#ifdef IP_SET_HASH_WITH_MULTI
#define ipset_hash_nelems(h) atomic_read(&(h)->nelems)
#else
#define ipset_hash_nelems(h) atomic_read(&(h)->ht.nelems)
#endif

#ifdef IP_SET_HASH_WITH_NETS
/**
 * mtype_add_cidr - Add a CIDR entry to hash table bookkeeping
 * @set: Pointer to the ip_set
 * @h: Pointer to the htype
 * @cidr: The CIDR prefix length
 * @n: The index of the net_prefix array to add @cidr to
 *
 * Performs an update if @cidr is found, otherwise performs COW-style
 * allocation and replacement via RCU.
 *
 * Return: 0 on success, negative error code on failure.
 */
static int
mtype_add_cidr(struct ip_set *set, struct htype *h, u8 cidr, u8 n)
{
	int i, j, found, len = 0, ret = 0;
	struct net_prefixes *nets, *tmp;
	struct net_prefix np;

	spin_lock_bh(&set->lock);
	nets = __ipset_dereference(h->rnets[n]);
	/* Add in increasing prefix order, so larger cidr first */
	for (i = 0, found = -1; i < nets->len; i++) {
		np = READ_ONCE(nets->nets[i]);
		if (np.count)
			len++;
		if (found != -1) {
			continue;
		} else if (np.cidr < cidr) {
			found = i;
		} else if (np.cidr == cidr) {
			if (np.count < CIDR_MAX_COUNT) {
				np.count++;
				WRITE_ONCE(nets->nets[i], np);
			} else {
				ret = -EOVERFLOW;
			}
			goto unlock;
		}
	}
	len++;
	tmp = kzalloc_flex(*tmp, nets, len, GFP_ATOMIC);
	if (!tmp) {
		ret = -ENOMEM;
		goto unlock;
	}

	tmp->len = len;
	seqcount_spinlock_init(&tmp->seq, &set->lock);
	for (i = 0, j = 0; i < nets->len; i++) {
		if (i == found) {
			tmp->nets[j].cidr = cidr;
			tmp->nets[j++].count = 1;
		}
		if (!nets->nets[i].count)
			continue;
		tmp->nets[j].cidr = nets->nets[i].cidr;
		tmp->nets[j++].count = nets->nets[i].count;
	}
	if (found == -1) {
		tmp->nets[j].cidr = cidr;
		tmp->nets[j].count = 1;
	}
	rcu_assign_pointer(h->rnets[n], tmp);
	kfree_rcu(nets, rcu);
unlock:
	spin_unlock_bh(&set->lock);
	return ret;
}

/**
 * mtype_del_cidr - Remove CIDR entry and maintain array integrity.
 * @set: Pointer to the ip_set.
 * @h: Pointer to the htype.
 * @cidr: The CIDR prefix length.
 * @n: The index of the net_prefix array to remove @cidr from
 *
 * If CIDR entry count falls to 0, this function performs a "shift-left"
 * operation on all following elements. This ensures that the array remains
 * contiguous and maintains its descending order by CIDR. The vacated slot
 * at the end of the array is zeroed out (cidr=0, count=0).
 */
static void
mtype_del_cidr(struct ip_set *set, struct htype *h, u8 cidr, u8 n)
{
	struct net_prefixes *nets;
	struct net_prefix np;
	int found;
	u8 i, j;

	BUILD_BUG_ON(sizeof(struct net_prefix) != sizeof(u32));

	spin_lock_bh(&set->lock);
	nets = __ipset_dereference(h->rnets[n]);
	for (i = 0, found = -1; i < nets->len; i++) {
		np = READ_ONCE(nets->nets[i]);
		if (np.count && np.cidr == cidr) {
			np.count--;
			found = i;
			break;
		}
	}
	if (unlikely(found == -1))
		goto unlock;

	if (np.count) {
		WRITE_ONCE(nets->nets[found], np);
		goto unlock;
	}

	write_seqcount_begin(&nets->seq);
	for (i = 0, j = 0; i < nets->len; i++) {
		if (i == found)
			continue;

		np = READ_ONCE(nets->nets[i]);
		if (i != j)
			WRITE_ONCE(nets->nets[j], np);
		j++;
	}

	while (j < nets->len)
		WRITE_ONCE(nets->nets[j++], (struct net_prefix){});
	write_seqcount_end(&nets->seq);
unlock:
	spin_unlock_bh(&set->lock);
}
#endif

static void
mtype_del_cidr_all(struct ip_set *set, struct htype *h, const struct mtype_elem *data)
{
#ifdef IP_SET_HASH_WITH_NETS
	int k;

	for (k = 0; k < IPSET_NET_COUNT; k++)
		mtype_del_cidr(set, h, DCIDR_GET(data->cidr, k), k);
#endif
}

static void
mtype_warn_full(const struct ip_set *set, const struct htype *h)
{
	if (net_ratelimit())
		pr_warn("Set %s is full, maxelem %u reached\n",
			set->name, h->maxelem);
}

#ifdef IP_SET_HASH_WITH_MULTI
/**
 * mtype_group_get_or_create() - find or create the group for @d's key
 * @set: Pointer to the ip_set
 * @h: Pointer to the htype
 * @d: Element whose net/cidr/physdev key identifies the group
 * @errp: Set to a negative errno when NULL is returned
 *
 * Return: the group with @grp->lock held (caller must unlock), or NULL
 * with *@errp set.
 */
static struct mtype_group *
mtype_group_get_or_create(struct ip_set *set, struct htype *h,
			  const struct mtype_elem *d, int *errp)
{
	struct mtype_group *grp;
	int err;

retry:
	grp = rhashtable_lookup(&h->ht, d, mtype_group_rht_params);
	if (grp) {
		spin_lock_bh(&grp->lock);

		if (!grp->dead)
			return grp;
		/* Don't allow insertion into unreachable group:
		 * We lost the race with mtype_group_unlock(): by the
		 * time it released @grp->lock, @grp was already unlinked
		 * from h->ht, so a fresh lookup cannot find it again.
		 */
		spin_unlock_bh(&grp->lock);
		goto retry;
	}

	/* No group means no element for this key: this add can only create
	 * a new element.  Don't allocate and hash a group just to have
	 * mtype_new_elem() reject it.  FORCEADD makes room instead, so let
	 * it through.  Like in mtype_new_elem() this check is racy by design.
	 */
	if (ipset_hash_nelems(h) >= h->maxelem && !SET_WITH_FORCEADD(set)) {
		mtype_warn_full(set, h);
		*errp = -EMFILE;
		return NULL;
	}

	grp = kzalloc(sizeof(*grp), GFP_ATOMIC);
	if (!grp) {
		*errp = -ENOMEM;
		return NULL;
	}
	INIT_HLIST_HEAD(&grp->iface_list);
	spin_lock_init(&grp->lock);
	memcpy(&grp->key, d, sizeof(grp->key));

	spin_lock_bh(&grp->lock);
	err = rhashtable_lookup_insert_key(&h->ht, d, &grp->node, mtype_group_rht_params);
	if (err) {
		spin_unlock_bh(&grp->lock);
		kfree(grp);
		if (err == -EEXIST) /* someone else created the group first */
			goto retry;
		*errp = err;
		return NULL;
	}
	return grp;
}

/**
 * mtype_group_remove_elem() - unlink @e from @grp and free @e
 * @set: Pointer to the ip_set
 * @h: Pointer to the htype
 * @grp: Group owning @e, with @grp->lock held
 * @e: Element to remove; must currently be linked into @grp->iface_list
 */
static void
mtype_group_remove_elem(struct ip_set *set, struct htype *h,
			struct mtype_group *grp, struct mtype_rht_elem *e)
{
	lockdep_assert_held(&grp->lock);

	hlist_del_rcu(&e->node);
	atomic_dec(&h->nelems);
	ipset_hash_elem_destroy_free(set, e);
}

/**
 * mtype_group_unlock() - release @grp->lock, freeing @grp if it ended up empty
 * @h: Pointer to the htype
 * @grp: Group to release, with @grp->lock held
 *
 * Call this instead of a bare spin_unlock_bh(&grp->lock) whenever @grp might
 * have become empty; also call it from mtype_add() on error unwind when no
 * new element was linked into @grp.
 */
static void
mtype_group_unlock(struct htype *h, struct mtype_group *grp)
{
	bool release = false;

	if (hlist_empty(&grp->iface_list) &&
	    rhashtable_remove_fast(&h->ht, &grp->node,
				   mtype_group_rht_params) == 0) {
		grp->dead = true;
		release = true;
	}
	spin_unlock_bh(&grp->lock);
	if (release)
		kfree_rcu(grp, rcu);
}

/**
 * mtype_group_find() - pick the element a del request affects
 * @set: Pointer to the ip_set.
 * @grp: Group to search, with @grp->lock held
 * @d: Lookup key (net/cidr/physdev and interface)
 *
 * An element that is strictly identical to @d (mtype_data_isequal(),
 * including the wildcard flag) is picked first.  Otherwise an exact
 * (non-wildcard) element takes priority over a wildcard element,
 * independent of @grp's list order; among several wildcard elements the
 * first one in insertion order wins, as in the array based implementation.
 * Must be called with
 * @grp->lock held: the result is only valid as long as the lock prevents
 * a concurrent mtype_add() from linking a higher-priority element into
 * @grp after this scan but before the caller acts on its result.
 *
 * The fallback does not require identity: "ipset del" does not send a
 * wildcard flag, so we must be able to remove a wildcard element even if
 * @d->wildcard is false.
 *
 * Return: the matching element, or NULL.
 */
static struct mtype_rht_elem *
mtype_group_find(struct ip_set *set, struct mtype_group *grp, const struct mtype_elem *d)
{
	struct mtype_rht_elem *e, *best = NULL;

	lockdep_assert_held(&grp->lock);

	/* The request names this very element, wildcard flag included. */
	hlist_for_each_entry_rcu(e, &grp->iface_list, node) {
		if (mtype_data_isequal(&e->elem, d) &&
		    !SET_ELEM_EXPIRED(set, &e->elem))
			return e;
	}

	hlist_for_each_entry_rcu(e, &grp->iface_list, node) {
		if (!mtype_data_equal(&e->elem, d) ||
		    SET_ELEM_EXPIRED(set, &e->elem))
			continue;
		if (mtype_data_isexact(&e->elem))
			return e;
		if (!best)
			best = e;
	}
	return best;
}
#endif /* IP_SET_HASH_WITH_MULTI */

#ifdef IP_SET_HASH_WITH_MULTI
/* Free one group and all its elements: called by rhashtable_free_and_destroy
 * and rhashtable_flush_and_free.
 */
static void
mtype_flush_group(void *ptr, void *arg)
{
	struct mtype_group *grp = ptr;
	struct ip_set *set = arg;
	struct htype *h = set->data;
	struct hlist_node *n;
	struct mtype_rht_elem *e;

	rcu_read_lock();
	spin_lock_bh(&grp->lock);
	hlist_for_each_entry_safe(e, n, &grp->iface_list, node)
		mtype_group_remove_elem(set, h, grp, e);

	spin_unlock_bh(&grp->lock);
	rcu_read_unlock();
	kfree_rcu(grp, rcu);
}
#else
/* Free one element: called by rhashtable_free_and_destroy */
static void
mtype_flush_elem(void *ptr, void *arg)
{
	struct mtype_rht_elem *e = ptr;
	struct ip_set *set = arg;

	rcu_read_lock();
	ipset_hash_elem_destroy_free(set, e);
	rcu_read_unlock();
}
#endif

/**
 * mtype_flush() - Flush a hash set type by destroying all elements.
 * @set: Pointer to the ip_set.
 *
 * Because other CPUs may concurrently insert new entries into the table
 * while flush is in progress, there is no guarantee that the table will
 * be empty upon return.
 */
static void
mtype_flush(struct ip_set *set)
{
	struct htype *h = set->data;

#ifdef IP_SET_HASH_WITH_MULTI
	rhashtable_flush_and_free(&h->ht, mtype_flush_group, set);
#else
	rhashtable_flush_and_free(&h->ht, mtype_flush_elem, set);
#endif
}

/* Destroy a hash type of set */
static void
mtype_destroy(struct ip_set *set)
{
	struct htype *h = set->data;
#ifdef IP_SET_HASH_WITH_NETS
	u32 i;
#endif

#ifdef IP_SET_HASH_WITH_MULTI
	rhashtable_free_and_destroy(&h->ht, mtype_flush_group, set);
	DEBUG_NET_WARN_ON_ONCE(ipset_hash_nelems(h));
#else
	rhashtable_free_and_destroy(&h->ht, mtype_flush_elem, set);
#endif

#ifdef IP_SET_HASH_WITH_NETS
	for (i = 0; i < IPSET_NET_COUNT; i++)
		kfree(rcu_dereference_raw(h->rnets[i]));
#endif
	kfree(h);

	set->data = NULL;
}

static bool
mtype_same_set(const struct ip_set *a, const struct ip_set *b)
{
	const struct htype *x = a->data;
	const struct htype *y = b->data;

	return x->maxelem == y->maxelem &&
	       a->timeout == b->timeout &&
#if defined(IP_SET_HASH_WITH_NETMASK) || defined(IP_SET_HASH_WITH_BITMASK)
	       nf_inet_addr_cmp(&x->bitmask, &y->bitmask) &&
#endif
#ifdef IP_SET_HASH_WITH_MARKMASK
	       x->markmask == y->markmask &&
#endif
	       a->extensions == b->extensions;
}

/* Periodically drop and reacquire the rhashtable walk @hti so a large
 * table doesn't hog the CPU. @seen counts objects seen since the last
 * reacquire. Evaluates to true if the walk was stopped, in which case
 * the caller must 'goto restart' to resume it.
 *
 * No per-type renaming needed: this has no linkage, so it is safe to
 * define once even though this header is included multiple times per
 * translation unit.
 */
#define mtype_gc_resched(hti, seen)					\
	((seen)++ > 128 && need_resched() &&				\
	 (rhashtable_walk_stop(hti), cond_resched(), true))

static void
mtype_gc_do(struct ip_set *set)
{
	struct htype *h = set->data;
	struct rhashtable_iter hti;
	struct mtype_rht_elem *e;
	unsigned int seen;

	rhashtable_walk_enter(&h->ht, &hti);
restart:
	seen = 0;
	rhashtable_walk_start(&hti);

#ifdef IP_SET_HASH_WITH_MULTI
	{
		struct mtype_group *grp;

		while ((grp = rhashtable_walk_next(&hti))) {
			struct hlist_node *n;

			if (IS_ERR(grp)) {
				if (PTR_ERR(grp) == -EAGAIN)
					continue;
				break;
			}

			spin_lock_bh(&grp->lock);
			hlist_for_each_entry_safe(e, n, &grp->iface_list, node) {
				if (ip_set_timeout_expired(ext_timeout(&e->elem, set)))
					mtype_group_remove_elem(set, h, grp, e);
			}
			mtype_group_unlock(h, grp);

			if (mtype_gc_resched(&hti, seen))
				goto restart;
		}
	}
#else
	{
		while ((e = rhashtable_walk_next(&hti))) {
			if (IS_ERR(e)) {
				if (PTR_ERR(e) == -EAGAIN)
					continue;
				break;
			}

			if (ip_set_timeout_expired(ext_timeout(&e->elem, set)) &&
			    rhashtable_remove_fast(&h->ht, &e->node, mtype_rht_params) == 0)
				ipset_hash_elem_destroy_free(set, e);

			/* stop+start can miss entries (we might have unlinked the
			 * element). This is harmless.
			 */
			if (mtype_gc_resched(&hti, seen))
				goto restart;
		}
	}
#endif
	rhashtable_walk_stop(&hti);
	rhashtable_walk_exit(&hti);
}

static void
mtype_gc(struct work_struct *work)
{
	struct htable_gc *gc;
	struct ip_set *set;
	unsigned int next_run;

	gc = container_of(work, struct htable_gc, dwork.work);
	set = gc->set;

	next_run = IPSET_GC_PERIOD(set->timeout) * HZ;
	if (next_run < HZ)
		next_run = HZ;

	mtype_gc_do(set);

	queue_delayed_work(system_power_efficient_wq, &gc->dwork, next_run);
}

static void
mtype_gc_init(struct htable_gc *gc)
{
	INIT_DEFERRABLE_WORK(&gc->dwork, mtype_gc);
	queue_delayed_work(system_power_efficient_wq, &gc->dwork, HZ);
}

static void
mtype_cancel_gc(struct ip_set *set)
{
	struct htype *h = set->data;

	if (SET_WITH_TIMEOUT(set))
		disable_delayed_work_sync(&h->gc.dwork);
}

/**
 * mtype_rht_size() - report element count and element memory of the set
 * @set: Pointer to the ip_set
 * @elements: Set to the number of (non-expired) elements
 * @ext_size: Set to the memory used by the elements, including their
 *	      extensions and cidr bookkeeping
 *
 * Expired elements are collected first so they are not counted.
 *
 * The memory used by the rhashtable bucket table itself is not included:
 * rhashtable offers no accessor for it.
 */
static void
mtype_rht_size(struct ip_set *set, u32 *elements, size_t *ext_size)
{
	const struct htype *h = set->data;

	/* Do GC to collect expired elements now so that the reported
	 * element count doesn't include expired elements.
	 */
	if (SET_WITH_TIMEOUT(set))
		mtype_gc_do(set);

	*elements = ipset_hash_nelems(h);
	*ext_size = *elements *
		    (offsetof(struct mtype_rht_elem, elem) + set->dsize);
#ifdef IP_SET_HASH_WITH_MULTI
	/* h->ht now holds one struct mtype_group per net/cidr/physdev key,
	 * not per element; account for that separately from *elements.
	 */
	*ext_size += atomic_read(&h->ht.nelems) * sizeof(struct mtype_group);
#endif

#ifdef IP_SET_HASH_WITH_NETS
	{
		const struct net_prefixes *nets;
		int i;

		rcu_read_lock();

		for (i = 0; i < IPSET_NET_COUNT; i++) {
			nets = rcu_dereference(h->rnets[i]);
			if (nets)
				*ext_size += ksize(nets);
		}

		rcu_read_unlock();
	}
#endif
}

static int mtype_remove_cmpfn(struct rhashtable_compare_arg *arg, const void *obj)
{
	return 0; /* always match */
}

/**
 * mtype_remove_random() - Remove a random element from the set (forceadd)
 * @set: Pointer to the ip_set
 * @locked: Group whose lock the caller holds, or NULL.
 *
 * When sets created with forceadd option become full the next addition
 * to the set may succeed and evict a random entry from the set.
 * Best-effort: no linear scan; 'return false' is fine.
 *
 * Return: true if an element was evicted, false otherwise.
 */
static bool
mtype_remove_random(struct ip_set *set, const void *locked)
{
	u32 k[HKEY_DATALEN / sizeof(u32)];
	struct htype *h = set->data;

	/* make sure k[] doesn't eat too much stack space */
	BUILD_BUG_ON(sizeof(k) > 64);

	/* The real hashfn is needed instead of a "get_random_u32" stub,
	 * because rhashtable_lookup() might fail to constant-fold the
	 * params below, in which case it would fall back to h->params
	 * hashfn.
	 */
	get_random_bytes(k, sizeof(k));

#ifdef IP_SET_HASH_WITH_MULTI
	{
		static const struct rhashtable_params ip_set_hash_grp_rnd_params = {
			.head_offset	= offsetof(struct mtype_group, node),
			.key_offset	= offsetof(struct mtype_group, key),
			.hashfn		= mtype_rht_hashfn,
			.obj_hashfn	= mtype_group_obj_hashfn,
			.obj_cmpfn	= mtype_remove_cmpfn,
			.key_len	= HKEY_DATALEN,
		};
		struct mtype_group *grp;
		struct mtype_rht_elem *e;

		grp = rhashtable_lookup(&h->ht, k, ip_set_hash_grp_rnd_params);
		if (!grp || grp == locked)
			return false;

		/* The group the caller holds is skipped above.  Another
		 * group's lock may be held by a concurrent add: don't wait.
		 * Best-effort: no linear scan, 'return false' is fine.
		 */
		if (!spin_trylock_bh(&grp->lock))
			return false;
		e = hlist_entry_safe(grp->iface_list.first,
				     struct mtype_rht_elem, node);
		if (!e) {
			spin_unlock_bh(&grp->lock);
			return false;
		}
		mtype_group_remove_elem(set, h, grp, e);
		mtype_group_unlock(h, grp);
		return true;
	}
#else
	{
		static const struct rhashtable_params ip_set_hash_rnd_params = {
			.head_offset	= offsetof(struct mtype_rht_elem, node),
			.key_offset	= offsetof(struct mtype_rht_elem, elem),
			.hashfn		= mtype_rht_hashfn,
			.obj_hashfn	= mtype_rht_obj_hashfn,
			.obj_cmpfn	= mtype_remove_cmpfn,
			.key_len	= HKEY_DATALEN,
		};
		struct mtype_rht_elem *e;

		e = rhashtable_lookup(&h->ht, &k, ip_set_hash_rnd_params);
		if (!e || rhashtable_remove_fast(&h->ht, &e->node, mtype_rht_params))
			return false;

		ipset_hash_elem_destroy_free(set, e);
		return true;
	}
#endif
}

/**
 * mtype_new_elem() - allocate and initialize a replacement/new element
 * @set: Pointer to the ip_set
 * @h: Pointer to the htype
 * @d: Element data to copy in
 * @ext: Extensions to initialize from
 * @flags: Add flags (IPSET_FLAG_*)
 * @old: The element we're replacing (can be NULL)
 * @flag_exist: Whether the request carried IPSET_FLAG_EXIST
 * @locked: Group whose lock the caller holds (multi types), or NULL
 *
 * Common to both the plain rhashtable and the "multi" group element
 * insertion paths: validates the maxelem condition, allocates
 * the element and initializes its data, cidr bookkeeping and extensions.
 *
 * The caller still has to link the returned element into the hash.
 *
 * Return: the new element, or an ERR_PTR() on failure.
 */
static struct mtype_rht_elem *
mtype_new_elem(struct ip_set *set, struct htype *h, const struct mtype_elem *d,
	       const struct ip_set_ext *ext, u32 flags,
	       const struct mtype_rht_elem *old, bool flag_exist,
	       const void *locked)
{
	bool flag_replace = !!old;
	struct mtype_rht_elem *e;
#ifdef IP_SET_HASH_WITH_NETS
	int i, ret;
#endif

	if (flag_replace && !flag_exist)
		return ERR_PTR(-EEXIST);

	if (!flag_replace && ipset_hash_nelems(h) >= h->maxelem) {
		/* The upperlimit is not a hard ceiling, parallel insert
		 * allows overshoot: either client observes the old
		 * 'under limit' value, both increment.  Not worth the
		 * effort to 'atomic_inc_return+decrement on error'.
		 *
		 * We also don't call mtype_gc_do().  If called from kernel,
		 * that's too expensive/costly, when called from userspace,
		 * its pretty much pointless, userspace can just retry once
		 * gc has fired, resp. decrease the gc interval.
		 */
		if (!SET_WITH_FORCEADD(set) || !mtype_remove_random(set, locked)) {
			mtype_warn_full(set, h);
			return ERR_PTR(-EMFILE);
		}
	}

	e = kzalloc(offsetof(struct mtype_rht_elem, elem) + set->dsize,
		    GFP_ATOMIC);
	if (!e)
		return ERR_PTR(-ENOMEM);

#ifdef IP_SET_HASH_WITH_MULTI
	/* @old may be a wildcard element that merely matches @d: refreshing
	 * it must keep its identity (iface, wildcard flag), only extensions
	 * and flags are updated.
	 */
	if (old)
		memcpy(&e->elem, &old->elem, sizeof(struct mtype_elem));
	else
#endif
	memcpy(&e->elem, d, sizeof(struct mtype_elem));

#ifdef IP_SET_HASH_WITH_NETS
	for (i = 0; i < IPSET_NET_COUNT; i++) {
		ret = mtype_add_cidr(set, h, DCIDR_GET(d->cidr, i), i);
		if (ret) {
			while (i > 0) {
				--i;
				mtype_del_cidr(set, h, DCIDR_GET(d->cidr, i), i);
			}
			kfree(e);
			return ERR_PTR(ret);
		}
	}

	mtype_data_set_flags(&e->elem, flags);
#endif
	if (SET_WITH_COUNTER(set))
		ip_set_init_counter(ext_counter(&e->elem, set), ext);
	if (SET_WITH_COMMENT(set)) {
		if (!ext->target) {
			ip_set_init_comment(set, ext_comment(&e->elem, set), ext);
		} else if (old) {
			/* Kernel packet path: @ext carries no comment of its
			 * own, so duplicate whatever @old currently has.
			 *
			 * We can only do this safely BEFORE e is linked into
			 * the table, or we risk adding an extension to an element
			 * already pending via kfree_rcu.
			 */
			struct ip_set_comment_rcu *old_c =
				rcu_dereference(ext_comment(&old->elem, set)->c);

			if (old_c) {
				struct ip_set_ext tmp = *ext;

				tmp.comment = old_c->str;
				ip_set_init_comment(set, ext_comment(&e->elem, set), &tmp);
			}
		}
	}
	if (SET_WITH_SKBINFO(set))
		ip_set_init_skbinfo(ext_skbinfo(&e->elem, set), ext);
	if (SET_WITH_TIMEOUT(set))
		ip_set_timeout_set(ext_timeout(&e->elem, set), ext->timeout);

	return e;
}

/* Update the new element's counters with the replaced one, unless
 * userspace gave specific start values. @old has already been unlinked
 * from the table, but may still be visible to other CPUs, so this
 * is best-effort only. Always frees @old and undoes its mtype_add_cidr().
 */
static void
mtype_add_replace_old(struct ip_set *set, struct htype *h,
		      const struct mtype_elem *d, const struct ip_set_ext *ext,
		      struct mtype_rht_elem *e, struct mtype_rht_elem *old)
{
	if (SET_WITH_COUNTER(set) &&
	    !SET_ELEM_EXPIRED(set, &old->elem)) {
		const struct ip_set_counter *old_c = ext_counter(&old->elem, set);
		struct ip_set_counter *new_c = ext_counter(&e->elem, set);

		if (ext->packets == ULLONG_MAX)
			atomic64_add(atomic64_read(&old_c->packets), &new_c->packets);
		if (ext->bytes == ULLONG_MAX)
			atomic64_add(atomic64_read(&old_c->bytes), &new_c->bytes);
	}

	ip_set_ext_destroy(set, &old->elem);
	kfree_rcu(old, rcu);
	mtype_del_cidr_all(set, h, d);
}

/* Add an element to a hash and update the internal counters when succeeded,
 * otherwise report the proper error code.
 */
static int
mtype_add(struct ip_set *set, void *value, const struct ip_set_ext *ext,
	  struct ip_set_ext *mext, u32 flags)
{
	bool flag_exist = flags & IPSET_FLAG_EXIST;
	const struct mtype_elem *d = value;
	struct htype *h = set->data;
	struct mtype_rht_elem *e, *old;
	int ret = 0;

	rcu_read_lock_bh();
#ifdef IP_SET_HASH_WITH_MULTI
	{
		struct mtype_group *grp;
		unsigned int seen = 0;
		struct hlist_node *n;

		grp = mtype_group_get_or_create(set, h, d, &ret);
		if (!grp)
			goto out_rcu_unlock;

		old = NULL;
		hlist_for_each_entry_safe(e, n, &grp->iface_list, node) {
			if (SET_ELEM_EXPIRED(set, &e->elem)) {
				mtype_group_remove_elem(set, h, grp, e);
				continue;
			}
			/* Same matching as the array based implementation: the
			 * first element that matches @d (a wildcard element
			 * matches any interface it covers) is the one refreshed,
			 * or IPSET_ERR_EXIST is reported.
			 */
			if (mtype_data_equal(&e->elem, d)) {
				old = e;
				break;
			}
			++seen;
		}

		if (!old && seen >= IPSET_GROUP_MAX_ENTRIES) {
			spin_unlock_bh(&grp->lock);
			ret = -IPSET_ERR_HASH_FULL;
			goto out_rcu_unlock;
		}

		e = mtype_new_elem(set, h, d, ext, flags, old, flag_exist, grp);
		if (IS_ERR(e)) {
			mtype_group_unlock(h, grp);
			ret = PTR_ERR(e);
			goto out_rcu_unlock;
		}

		if (old) {
			hlist_replace_rcu(&old->node, &e->node);
		} else {
			/* new entries are added at the tail for compatibility
			 * with the old array-based implementation.
			 */
			hlist_add_tail_rcu(&e->node, &grp->iface_list);
			atomic_inc(&h->nelems);
		}
		spin_unlock_bh(&grp->lock);
	}
#else
	old = rhashtable_lookup(&h->ht, d, mtype_rht_params);
	if (old && SET_ELEM_EXPIRED(set, &old->elem)) {
		/* simple case: element is expired, same as old == NULL. */
		if (rhashtable_remove_fast(&h->ht, &old->node,
					   mtype_rht_params) == 0)
			ipset_hash_elem_destroy_free(set, old);
		old = NULL;
	}

	e = mtype_new_elem(set, h, d, ext, flags, old, flag_exist, NULL);
	if (IS_ERR(e)) {
		ret = PTR_ERR(e);
		goto out_rcu_unlock;
	}

	if (old)
		ret = rhashtable_replace_fast(&h->ht, &old->node, &e->node, mtype_rht_params);
	else
		ret = rhashtable_lookup_insert_key(&h->ht, d, &e->node, mtype_rht_params);

	if (ret == -ENOENT && old) {
		/* replace failed: maybe GC or concurrent mtype_del()
		 * reaped old element right now.
		 *
		 * Try once more with plain insert: Just like the initial
		 * rhashtable_lookup_insert_key() above the retry can lose
		 * to a second concurrent mtype_add() for the same key: ret
		 * becomes -EEXIST and is reported as success below when
		 * flag_exist is set.  That is fine -- the element the
		 * caller asked to add is present either way, we just could
		 * not apply our extensions/comment. Not worth serializing
		 * the lookup+replace pair to avoid.
		 */
		old = NULL;
		ret = rhashtable_lookup_insert_key(&h->ht, d, &e->node, mtype_rht_params);
	}
	if (ret) {
		ip_set_ext_destroy(set, &e->elem);
		kfree_rcu(e, rcu);
		/* error: Undo mtype_add_cidr(). */
		mtype_del_cidr_all(set, h, d);
	}
#endif
	if (ret == 0 && old)
		mtype_add_replace_old(set, h, d, ext, e, old);

	if (0)  /* to be removed */
		mtype_data_next(&h->next, d);
out_rcu_unlock:
	/* IPSET_ERR values cannot be used with ERR_PTR: IS_ERR_VALUE
	 * returns false for them, so translate those here.
	 */
	if (ret == -EEXIST)
		ret = flag_exist ? 0 : -IPSET_ERR_EXIST;
	else if (ret == -EMFILE || ret == -E2BIG)
		ret = -IPSET_ERR_HASH_FULL;

	rcu_read_unlock_bh();
	return ret;
}

/* Delete an element from the hash */
static int
mtype_del(struct ip_set *set, void *value, const struct ip_set_ext *ext,
	  struct ip_set_ext *mext, u32 flags)
{
	struct htype *h = set->data;
	const struct mtype_elem *d = value;
	struct mtype_rht_elem *e;
	int ret = -IPSET_ERR_EXIST;

	rcu_read_lock_bh();
#ifdef IP_SET_HASH_WITH_MULTI
	{
		struct mtype_group *grp;

		grp = rhashtable_lookup(&h->ht, d, mtype_group_rht_params);
		if (!grp)
			goto out_unlock;

		spin_lock_bh(&grp->lock);

		/* Decide which element this request affects while holding
		 * @grp->lock, so a concurrent mtype_add() cannot link a
		 * higher-priority (exact) element in between this decision
		 * and mtype_group_remove_elem() acting on it below.
		 */
		e = mtype_group_find(set, grp, d);
		if (e) {
			mtype_group_remove_elem(set, h, grp, e);
			ret = 0;
		}
		mtype_group_unlock(h, grp);
	}
#else
	e = rhashtable_lookup(&h->ht, d, mtype_rht_params);
	if (!e || SET_ELEM_EXPIRED(set, &e->elem))
		goto out_unlock;
	ret = rhashtable_remove_fast(&h->ht, &e->node, mtype_rht_params);
	if (ret)
		goto out_unlock;
	mtype_del_cidr_all(set, h, d);
	ip_set_ext_destroy(set, &e->elem);
	kfree_rcu(e, rcu);
#endif
out_unlock:
	rcu_read_unlock_bh();
	return ret ? -IPSET_ERR_EXIST : 0;
}

static int
mtype_data_match(struct mtype_elem *data, const struct ip_set_ext *ext,
		 struct ip_set_ext *mext, struct ip_set *set, u32 flags)
{
	if (!ip_set_match_extensions(set, ext, mext, flags, data))
		return 0;
	/* nomatch entries return -ENOTEMPTY */
	return mtype_do_data_match(data);
}

#ifdef IP_SET_HASH_WITH_MULTI
/**
 * mtype_group_test() - test @d against the elements sharing its key
 * @h: Pointer to the htype
 * @d: Lookup key
 * @stop_p: set when the caller must not fall through to a broader netmask
 * @ext: Match extensions from the caller
 * @mext: Match extensions to fill in
 * @set: Pointer to the ip_set
 * @flags: Match flags
 *
 * Element precedence is the same as in mtype_group_find(), see there. Must
 * be called under rcu_read_lock().
 *
 * @stop_p is set when a live (non-expired) element exists for @d's key but
 * none of the group's live elements match @d's interface: some other
 * interface's entry is registered at this netmask length, so the caller
 * must not fall through to a broader (less specific) one. @stop_p is left
 * untouched (the caller's initial false) when the group has no live
 * elements left at all, or when some live element's interface matches @d
 * (whether or not it ends up matching/nomatching via its extensions):
 * either way, this netmask length is unresolved and the caller may still
 * fall through.
 *
 * Return: mtype_data_match()'s result for the first candidate it accepts
 * (match or nomatch), or 0 if no candidate in this group is accepted.
 */
static int
mtype_group_test(struct htype *h, const struct mtype_elem *d,
		 bool *stop_p,
		 const struct ip_set_ext *ext, struct ip_set_ext *mext,
		 struct ip_set *set, u32 flags)
{
	bool iface_live = false, any_live = false;
	struct mtype_rht_elem *e, *exact = NULL;
	struct mtype_group *grp;
	int ret;

	grp = rhashtable_lookup(&h->ht, d, mtype_group_rht_params);
	if (!grp)
		return 0;

	hlist_for_each_entry_rcu(e, &grp->iface_list, node) {
		if (SET_ELEM_EXPIRED(set, &e->elem))
			continue;
		any_live = true;
		if (!mtype_data_equal(&e->elem, d))
			continue;
		iface_live = true;
		if (mtype_data_isexact(&e->elem)) {
			exact = e;
			break;
		}
	}

	if (exact) {
		ret = mtype_data_match(&exact->elem, ext, mext, set, flags);
		if (ret)
			return ret;
	}

	hlist_for_each_entry_rcu(e, &grp->iface_list, node) {
		if (e == exact || SET_ELEM_EXPIRED(set, &e->elem) ||
		    !mtype_data_equal(&e->elem, d))
			continue;
		ret = mtype_data_match(&e->elem, ext, mext, set, flags);
		if (ret)
			return ret;
	}

	/* Some live element occupies this key, but none of them is ours:
	 * this prefix length is spoken for, don't widen.
	 */
	if (any_live && !iface_live)
		*stop_p = true;
	return 0;
}
#endif /* IP_SET_HASH_WITH_MULTI */

#ifdef IP_SET_HASH_WITH_NETS
/* Special test function which takes into account the different network
 * sizes added to the set
 */
static int
mtype_test_cidrs(struct ip_set *set, struct mtype_elem *d,
		 const struct ip_set_ext *ext,
		 struct ip_set_ext *mext, u32 flags)
{
	struct htype *h = set->data;
	struct net_prefixes *nets0;
#ifndef IP_SET_HASH_WITH_MULTI
	struct mtype_rht_elem *e;
#endif
#if IPSET_NET_COUNT == 2
	struct net_prefixes *nets1;
	struct mtype_elem orig = *d;
	unsigned int seq1;
	int ret, j, k;
#else
	int ret, j;
#endif
	unsigned int seq0;
	bool stop;

	pr_debug("test by nets\n");
retry:
	stop = false;
	nets0 = ipset_dereference_bh_nfnl(h->rnets[0]);
	seq0 = read_seqcount_begin(&nets0->seq);
#if IPSET_NET_COUNT == 2
	nets1 = ipset_dereference_bh_nfnl(h->rnets[1]);
	seq1 = read_seqcount_begin(&nets1->seq);
#endif
	for (j = 0; j < nets0->len && !stop; j++) {
		struct net_prefix p0 = READ_ONCE(nets0->nets[j]);

		if (!p0.count)
			continue;
#if IPSET_NET_COUNT == 2
		mtype_data_reset_elem(d, &orig);
		mtype_data_netmask(d, p0.cidr, false);
		for (k = 0; k < nets1->len && !stop; k++) {
			struct net_prefix p1 = READ_ONCE(nets1->nets[k]);

			if (!p1.count)
				continue;
			mtype_data_netmask(d, p1.cidr, true);
#else
		mtype_data_netmask(d, p0.cidr);
#endif
#ifdef IP_SET_HASH_WITH_MULTI
		ret = mtype_group_test(h, d, &stop, ext, mext, set, flags);
		if (ret)
			goto check_retry;
#else
		e = rhashtable_lookup(&h->ht, d, mtype_rht_params);
		if (e) {
			ret = mtype_data_match(&e->elem, ext, mext, set, flags);
			if (ret != 0)
				goto check_retry;
			stop = false;
		}
#endif
#if IPSET_NET_COUNT == 2
		}
#endif
	}
	ret = 0;
check_retry:
	if (read_seqcount_retry(&nets0->seq, seq0))
		goto retry;
#if IPSET_NET_COUNT == 2
	if (read_seqcount_retry(&nets1->seq, seq1))
		goto retry;
#endif
	return ret;
}
#endif

/* Test whether the element is added to the set */
static int
mtype_test(struct ip_set *set, void *value, const struct ip_set_ext *ext,
	   struct ip_set_ext *mext, u32 flags)
{
	struct htype *h = set->data;
	struct mtype_elem *d = value;
#ifndef IP_SET_HASH_WITH_MULTI
	struct mtype_rht_elem *e;
#endif
	int ret = 0;
#ifdef IP_SET_HASH_WITH_NETS
	int i;
#endif

	rcu_read_lock_bh();
#ifdef IP_SET_HASH_WITH_NETS
	/* If we test an IP address and not a network address,
	 * try all possible network sizes
	 */
	for (i = 0; i < IPSET_NET_COUNT; i++)
		if (DCIDR_GET(d->cidr, i) != HOST_MASK)
			break;
	if (i == IPSET_NET_COUNT) {
		ret = mtype_test_cidrs(set, d, ext, mext, flags);
		goto out;
	}
#endif

#ifdef IP_SET_HASH_WITH_MULTI
	{
		bool stop = false;

		ret = mtype_group_test(h, d, &stop, ext, mext, set, flags);
	}
#else
	e = rhashtable_lookup(&h->ht, d, mtype_rht_params);
	if (!e)
		goto out;

	ret = mtype_data_match(&e->elem, ext, mext, set, flags);
#endif
out:
	rcu_read_unlock_bh();
	return ret;
}

/* Reply a HEADER request: fill out the header part of the set */
static int
mtype_head(struct ip_set *set, struct sk_buff *skb)
{
	struct htype *h = set->data;
	struct nlattr *nested;
	size_t memsize;
	u32 elements = 0;
	size_t ext_size = 0;

	mtype_rht_size(set, &elements, &ext_size);
	memsize = sizeof(*h) + ext_size + atomic64_read(&set->ext_size);

	nested = nla_nest_start(skb, IPSET_ATTR_DATA);
	if (!nested)
		goto nla_put_failure;

	if (nla_put_net32(skb, IPSET_ATTR_HASHSIZE, htonl(jhash_size(h->htable_bits))))
		goto nla_put_failure;
	if (nla_put_net32(skb, IPSET_ATTR_MAXELEM, htonl(h->maxelem)))
		goto nla_put_failure;
#ifdef IP_SET_HASH_WITH_BITMASK
	/* if netmask is set to anything other than HOST_MASK we know that the user supplied netmask
	 * and not bitmask. These two are mutually exclusive. */
	if (h->netmask == HOST_MASK && !nf_inet_addr_cmp(&onesmask, &h->bitmask)) {
		if (set->family == NFPROTO_IPV4) {
			if (nla_put_ipaddr4(skb, IPSET_ATTR_BITMASK, h->bitmask.ip))
				goto nla_put_failure;
		} else if (set->family == NFPROTO_IPV6) {
			if (nla_put_ipaddr6(skb, IPSET_ATTR_BITMASK, &h->bitmask.in6))
				goto nla_put_failure;
		}
	}
#endif
#ifdef IP_SET_HASH_WITH_NETMASK
	if (h->netmask != HOST_MASK && nla_put_u8(skb, IPSET_ATTR_NETMASK, h->netmask))
		goto nla_put_failure;
#endif
#ifdef IP_SET_HASH_WITH_MARKMASK
	if (nla_put_u32(skb, IPSET_ATTR_MARKMASK, h->markmask))
		goto nla_put_failure;
#endif
	if (set->flags & IPSET_CREATE_FLAG_BUCKETSIZE) {
		if (nla_put_u8(skb, IPSET_ATTR_BUCKETSIZE, h->bucketsize))
			goto nla_put_failure;
		if (nla_put_net32(skb, IPSET_ATTR_INITVAL, htonl(h->initval)))
			goto nla_put_failure;
	}
	if (nla_put_net32(skb, IPSET_ATTR_REFERENCES, htonl(set->ref)) ||
	    nla_put_net32(skb, IPSET_ATTR_MEMSIZE, htonl(memsize)) ||
	    nla_put_net32(skb, IPSET_ATTR_ELEMENTS, htonl(elements)))
		goto nla_put_failure;
	if (unlikely(ip_set_put_flags(skb, set)))
		goto nla_put_failure;
	nla_nest_end(skb, nested);

	return 0;
nla_put_failure:
	return -EMSGSIZE;
}

/**
 * struct mtype_list_iter - per-dump state, stored via IPSET_CB_PRIVATE
 * @hti: rhashtable walk cursor over @htype.ht
 * @last: copy of the last element mtype_group_list() emitted
 * @have_last: whether @last holds a valid element
 */
struct mtype_list_iter {
	struct rhashtable_iter hti;
#ifdef IP_SET_HASH_WITH_MULTI
	struct mtype_elem last;
	bool have_last;
#endif
};

/* Manage the rhashtable_iter lifetime for dump operations */
static void
mtype_uref(struct ip_set *set, struct netlink_callback *cb, bool start)
{
	struct mtype_list_iter *iter;
	struct htype *h = set->data;

	if (start) {
		iter = kzalloc_obj(*iter, GFP_KERNEL_ACCOUNT);
		if (iter)
			rhashtable_walk_enter(&h->ht, &iter->hti);
		cb->args[IPSET_CB_PRIVATE] = (unsigned long)iter;
	} else {
		iter = (struct mtype_list_iter *)cb->args[IPSET_CB_PRIVATE];
		if (iter) {
			rhashtable_walk_exit(&iter->hti);
			kfree(iter);
		}
		cb->args[IPSET_CB_PRIVATE] = 0;
	}
}

#ifdef IP_SET_HASH_WITH_MULTI
/**
 * mtype_group_list() - dump as much of a group's elements as fits
 * @set: Pointer to the ip_set
 * @grp: Group to dump
 * @skb: Target skb
 * @emitted: Incremented by the number of elements this call added
 * @iter: Per-dump cursor; @iter->last/@iter->have_last identify the
 *	  element @grp was dumped up to in an earlier, paused call
 *
 * Groups can hold up to IPSET_GROUP_MAX_ENTRIES elements with arbitrary
 * extensions (comment, skbinfo, ...), so a group is not guaranteed to fit
 * into a single dump skb. Elements are therefore emitted one at a time,
 * same as for the non-"multi" types: on failure, only the element that
 * didn't fit is rewound, @iter is left pointing at the last element that
 * did fit, and the caller resumes this same group from there on the
 * next, fresh skb.
 *
 * Resuming by element identity (mtype_data_isequal(), rather than a
 * plain position count) copes with a concurrent mtype_del() removing an
 * earlier, already dumped element while the dump was paused.  If the
 * previously emitted element itself is gone, there is no resume point
 * left and this group is dumped again from the start, i.e. userspace
 * may see duplicates.  As for any dump of a concurrently modified set
 * this is best effort: an element that is removed and re-added meanwhile
 * moves to the tail of the list, and elements in front of it can be
 * missed.
 *
 * Return: 0 once @grp is fully dumped, -EMSGSIZE if an element didn't fit.
 */
static int
mtype_group_list(const struct ip_set *set, struct mtype_group *grp,
		 struct sk_buff *skb, u32 *emitted, struct mtype_list_iter *iter)
{
	bool skipping = iter->have_last;
	struct mtype_rht_elem *e;
	struct nlattr *nested;
	void *incomplete;

restart:
	hlist_for_each_entry_rcu(e, &grp->iface_list, node) {
		if (skipping) {
			if (mtype_data_isequal(&e->elem, &iter->last))
				skipping = false;
			continue;
		}

		if (SET_ELEM_EXPIRED(set, &e->elem))
			continue;

		incomplete = skb_tail_pointer(skb);
		nested = nla_nest_start(skb, IPSET_ATTR_DATA);
		if (!nested ||
		    mtype_data_list(skb, &e->elem) ||
		    ip_set_put_extensions(skb, set, &e->elem, true)) {
			if (nested)
				nla_nest_cancel(skb, nested);
			nlmsg_trim(skb, incomplete);
			return -EMSGSIZE;
		}
		nla_nest_end(skb, nested);
		(*emitted)++;
		iter->last = e->elem;
		iter->have_last = true;
	}
	if (skipping) {
		/* The resume point vanished while we walked: dump the whole
		 * group again, duplicates are better than silently dropping
		 * the rest of it.  Nothing was emitted while skipping.
		 */
		skipping = false;
		goto restart;
	}
	iter->have_last = false;
	return 0;
}
#endif

/* Reply a LIST/SAVE request: dump the elements of the specified set */
static int
mtype_list(const struct ip_set *set,
	   struct sk_buff *skb, struct netlink_callback *cb)
{
	struct mtype_list_iter *iter =
		(struct mtype_list_iter *)cb->args[IPSET_CB_PRIVATE];
	struct rhashtable_iter *hti = iter ? &iter->hti : NULL;
	struct nlattr *atd;
	u32 emitted = 0;
	int ret = 0;

	if (!hti)
		return -ENOMEM;

	atd = nla_nest_start(skb, IPSET_ATTR_ADT);
	if (!atd)
		return -EMSGSIZE;

	rhashtable_walk_start(hti);
#ifdef IP_SET_HASH_WITH_MULTI
	{
		struct mtype_group *grp;

		while ((grp = rhashtable_walk_peek(hti))) {
			if (IS_ERR(grp)) {
				if (PTR_ERR(grp) == -EAGAIN)
					continue;
				ret = PTR_ERR(grp);
				break;
			}
			if (mtype_group_list(set, grp, skb, &emitted, iter))
				goto paused;

			/* Only advance once the whole group is dumped. */
			grp = rhashtable_walk_next(hti);
			if (IS_ERR(grp)) {
				ret = PTR_ERR(grp);
				if (ret != -EAGAIN)
					break;
				ret = 0;
			}
		}
	}
#else
	{
		struct mtype_rht_elem *e, *peeked;
		struct nlattr *nested;
		void *incomplete;

		while ((e = rhashtable_walk_peek(hti))) {
			if (IS_ERR(e)) {
				if (PTR_ERR(e) == -EAGAIN)
					continue;
				ret = PTR_ERR(e);
				break;
			}
			peeked = e;
next_dump:
			if (SET_ELEM_EXPIRED(set, &e->elem))
				goto next_entry;

			incomplete = skb_tail_pointer(skb);
			nested = nla_nest_start(skb, IPSET_ATTR_DATA);
			if (!nested) {
				nlmsg_trim(skb, incomplete);
				goto paused;
			}
			if (mtype_data_list(skb, &e->elem) ||
			    ip_set_put_extensions(skb, set, &e->elem, true)) {
				nla_nest_cancel(skb, nested);
				nlmsg_trim(skb, incomplete);
				goto paused;
			}
			nla_nest_end(skb, nested);
			emitted++;
next_entry:
			e = rhashtable_walk_next(hti);
			if (IS_ERR(e)) {
				ret = PTR_ERR(e);
				if (ret != -EAGAIN)
					break;
				ret = 0;
			} else if (peeked && e != peeked) {
				peeked = NULL;
				if (e)
					goto next_dump;
			}
		}
	}
#endif
	/* Walk exhausted: listing done */
	nla_nest_end(skb, atd);
	rhashtable_walk_stop(hti);
	cb->args[IPSET_CB_ARG0] = 0;
	return ret;

paused:
	if (emitted == 0) {
		nla_nest_cancel(skb, atd);
		rhashtable_walk_stop(hti);
		return -EMSGSIZE;
	}
	cb->args[IPSET_CB_ARG0] = 1;
	nla_nest_end(skb, atd);
	rhashtable_walk_stop(hti);
	return 0;
}

static int
IPSET_TOKEN(MTYPE, _kadt)(struct ip_set *set, const struct sk_buff *skb,
			  const struct xt_action_param *par,
			  enum ipset_adt adt, struct ip_set_adt_opt *opt);

static int
IPSET_TOKEN(MTYPE, _uadt)(struct ip_set *set, struct nlattr *tb[],
			  enum ipset_adt adt, u32 *lineno, u32 flags,
			  bool retried);

static const struct ip_set_type_variant mtype_variant = {
	.kadt	= mtype_kadt,
	.uadt	= mtype_uadt,
	.adt	= {
		[IPSET_ADD] = mtype_add,
		[IPSET_DEL] = mtype_del,
		[IPSET_TEST] = mtype_test,
	},
	.destroy = mtype_destroy,
	.flush	= mtype_flush,
	.head	= mtype_head,
	.list	= mtype_list,
	.uref	= mtype_uref,
	.resize	= NULL,
	.same_set = mtype_same_set,
	.cancel_gc = mtype_cancel_gc,
	.region_lock = true,
};

#ifdef IP_SET_EMIT_CREATE
static int
IPSET_TOKEN(HTYPE, _create)(struct net *net, struct ip_set *set,
			    struct nlattr *tb[], u32 flags)
{
	u32 hashsize = IPSET_DEFAULT_HASHSIZE, maxelem = IPSET_DEFAULT_MAXELEM;
	struct rhashtable_params params;
#ifdef IP_SET_HASH_WITH_MARKMASK
	u32 markmask;
#endif
#if defined(IP_SET_HASH_WITH_NETMASK) || defined(IP_SET_HASH_WITH_BITMASK)
	int ret __attribute__((unused)) = 0;
	u8 netmask = set->family == NFPROTO_IPV4 ? 32 : 128;
	union nf_inet_addr bitmask = onesmask;
#endif
#ifdef IP_SET_HASH_WITH_NETS
	struct net_prefixes *nets;
	int i;
#endif
	size_t hsize;
	struct htype *h;
	int err;

	pr_debug("Create set %s with family %s\n",
		 set->name, set->family == NFPROTO_IPV4 ? "inet" : "inet6");

#ifdef IP_SET_PROTO_UNDEF
	if (set->family != NFPROTO_UNSPEC)
		return -IPSET_ERR_INVALID_FAMILY;
#else
	if (!(set->family == NFPROTO_IPV4 || set->family == NFPROTO_IPV6))
		return -IPSET_ERR_INVALID_FAMILY;
#endif

	if (unlikely(!ip_set_optattr_netorder(tb, IPSET_ATTR_HASHSIZE) ||
		     !ip_set_optattr_netorder(tb, IPSET_ATTR_MAXELEM) ||
		     !ip_set_optattr_netorder(tb, IPSET_ATTR_TIMEOUT) ||
		     !ip_set_optattr_netorder(tb, IPSET_ATTR_CADT_FLAGS)))
		return -IPSET_ERR_PROTOCOL;

#ifdef IP_SET_HASH_WITH_MARKMASK
	/* Separated condition in order to avoid directive in argument list */
	if (unlikely(!ip_set_optattr_netorder(tb, IPSET_ATTR_MARKMASK)))
		return -IPSET_ERR_PROTOCOL;

	markmask = 0xffffffff;
	if (tb[IPSET_ATTR_MARKMASK]) {
		markmask = ntohl(nla_get_be32(tb[IPSET_ATTR_MARKMASK]));
		if (markmask == 0)
			return -IPSET_ERR_INVALID_MARKMASK;
	}
#endif

#ifdef IP_SET_HASH_WITH_NETMASK
	if (tb[IPSET_ATTR_NETMASK]) {
		netmask = nla_get_u8(tb[IPSET_ATTR_NETMASK]);

		if ((set->family == NFPROTO_IPV4 && netmask > 32) ||
		    (set->family == NFPROTO_IPV6 && netmask > 128) ||
		    netmask == 0)
			return -IPSET_ERR_INVALID_NETMASK;

		/* we convert netmask to bitmask and store it */
		if (set->family == NFPROTO_IPV4)
			bitmask.ip = ip_set_netmask(netmask);
		else
			ip6_netmask(&bitmask, netmask);
	}
#endif

#ifdef IP_SET_HASH_WITH_BITMASK
	if (tb[IPSET_ATTR_BITMASK]) {
		/* bitmask and netmask do the same thing, allow only one of these options */
		if (tb[IPSET_ATTR_NETMASK])
			return -IPSET_ERR_BITMASK_NETMASK_EXCL;

		if (set->family == NFPROTO_IPV4) {
			ret = ip_set_get_ipaddr4(tb[IPSET_ATTR_BITMASK], &bitmask.ip);
			if (ret || !bitmask.ip)
				return -IPSET_ERR_INVALID_NETMASK;
		} else if (set->family == NFPROTO_IPV6) {
			ret = ip_set_get_ipaddr6(tb[IPSET_ATTR_BITMASK], &bitmask);
			if (ret || ipv6_addr_any(&bitmask.in6))
				return -IPSET_ERR_INVALID_NETMASK;
		}

		if (nf_inet_addr_cmp(&bitmask, &zeromask))
			return -IPSET_ERR_INVALID_NETMASK;
	}
#endif

	if (tb[IPSET_ATTR_HASHSIZE]) {
		/* Not used anymore, just for backwards compat, old hash
		 * implementation used to -ENOMEM on too large hashsize.
		 * Limit to 2^30 so that the size reported back via
		 * mtype_head() (a power of two) is never above INT_MAX and
		 * can always be fed back to create.
		 */
		hashsize = ip_set_get_h32(tb[IPSET_ATTR_HASHSIZE]);
		if (hashsize > (1U << 30))
			return -ENOMEM;
		if (hashsize < IPSET_MIMINAL_HASHSIZE)
			hashsize = IPSET_MIMINAL_HASHSIZE;
	}

	if (tb[IPSET_ATTR_MAXELEM])
		maxelem = ip_set_get_h32(tb[IPSET_ATTR_MAXELEM]);

#ifdef IP_SET_PROTO_UNDEF
	hsize = sizeof(struct htype);
#ifdef IP_SET_HASH_WITH_MULTI
	params = mtype_group_rht_params;
#else
	params = mtype_rht_params;
#endif
#else
	if (set->family == NFPROTO_IPV6) {
		hsize = sizeof(struct IPSET_TOKEN(HTYPE, 6));
#ifdef IP_SET_HASH_WITH_MULTI
		params = IPSET_TOKEN(HTYPE, 6_group_rht_params);
#else
		params = IPSET_TOKEN(HTYPE, 6_rht_params);
#endif
	} else {
		hsize = sizeof(struct IPSET_TOKEN(HTYPE, 4));
#ifdef IP_SET_HASH_WITH_MULTI
		params = IPSET_TOKEN(HTYPE, 4_group_rht_params);
#else
		params = IPSET_TOKEN(HTYPE, 4_rht_params);
#endif
	}
#endif
	h = kzalloc(hsize, GFP_KERNEL);
	if (!h)
		return -ENOMEM;

	/* maxsize: maximum bucket table size to expand to */
	params.max_size = maxelem;

	err = rhashtable_init(&h->ht, &params);
	if (err)
		goto free_h;

#ifdef IP_SET_HASH_WITH_NETS
	for (i = 0; i < IPSET_NET_COUNT; i++) {
		nets = kzalloc_obj(*nets);
		if (!nets) {
			while (i > 0)
				kfree(rcu_dereference_raw(h->rnets[--i]));
			goto free_rht;
		}
		seqcount_spinlock_init(&nets->seq, &set->lock);
		RCU_INIT_POINTER(h->rnets[i], nets);
	}
#endif
	h->gc.set = set;
	h->maxelem = maxelem;
#if defined(IP_SET_HASH_WITH_NETMASK) || defined(IP_SET_HASH_WITH_BITMASK)
	h->bitmask = bitmask;
	h->netmask = netmask;
#endif
#ifdef IP_SET_HASH_WITH_MARKMASK
	h->markmask = markmask;
#endif
	if (tb[IPSET_ATTR_INITVAL]) /* only stored for userspace dump compatibility */
		h->initval = ntohl(nla_get_be32(tb[IPSET_ATTR_INITVAL]));
	h->bucketsize = AHASH_MAX_SIZE;
	if (tb[IPSET_ATTR_BUCKETSIZE]) {
		h->bucketsize = nla_get_u8(tb[IPSET_ATTR_BUCKETSIZE]);
		if (h->bucketsize < AHASH_INIT_SIZE)
			h->bucketsize = AHASH_INIT_SIZE;
		else if (h->bucketsize > AHASH_MAX_SIZE)
			h->bucketsize = AHASH_MAX_SIZE;
		else if (h->bucketsize % 2)
			h->bucketsize += 1;
	}
	h->htable_bits = fls(hashsize - 1);
	set->data = h;

#ifndef IP_SET_PROTO_UNDEF
	if (set->family == NFPROTO_IPV4) {
#endif
		set->variant = &IPSET_TOKEN(HTYPE, 4_variant);
		set->dsize = ip_set_elem_len(set, tb,
			sizeof(struct IPSET_TOKEN(HTYPE, 4_elem)),
			__alignof__(struct IPSET_TOKEN(HTYPE, 4_elem)));
#ifndef IP_SET_PROTO_UNDEF
	} else {
		set->variant = &IPSET_TOKEN(HTYPE, 6_variant);
		set->dsize = ip_set_elem_len(set, tb,
			sizeof(struct IPSET_TOKEN(HTYPE, 6_elem)),
			__alignof__(struct IPSET_TOKEN(HTYPE, 6_elem)));
	}
#endif
	set->timeout = IPSET_NO_TIMEOUT;
	if (tb[IPSET_ATTR_TIMEOUT]) {
		set->timeout = ip_set_timeout_uget(tb[IPSET_ATTR_TIMEOUT]);
#ifndef IP_SET_PROTO_UNDEF
		if (set->family == NFPROTO_IPV4)
#endif
			IPSET_TOKEN(HTYPE, 4_gc_init)(&h->gc);
#ifndef IP_SET_PROTO_UNDEF
		else
			IPSET_TOKEN(HTYPE, 6_gc_init)(&h->gc);
#endif
	}
	pr_debug("create %s hashsize %u maxelem %u\n",
		 set->name, jhash_size(h->htable_bits), h->maxelem);

	return 0;

#ifdef IP_SET_HASH_WITH_NETS
free_rht:
	rhashtable_destroy(&h->ht);
#endif
free_h:
	kfree(h);
	return err ? err : -ENOMEM;
}
#endif /* IP_SET_EMIT_CREATE */

#undef HKEY_DATALEN
