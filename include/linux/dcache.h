/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_DCACHE_H
#define __LINUX_DCACHE_H

#include <linux/atomic.h>
#include <linux/err.h>
#include <linux/list.h>
#include <linux/math.h>
#include <linux/rculist.h>
#include <linux/rculist_bl.h>
#include <linux/spinlock.h>
#include <linux/seqlock.h>
#include <linux/cache.h>
#include <linux/rcupdate.h>
#include <linux/stringhash.h>
#include <linux/wait.h>
#include <linux/vfsdebug.h>

struct path;
struct file;
struct vfsmount;

/*
 * linux/include/linux/dcache.h
 *
 * Dirent cache data structures
 *
 * (C) Copyright 1997 Thomas Schoebel-Theuer,
 * with heavy changes by Linus Torvalds
 */

#define IS_ROOT(x) ((x) == (x)->d_parent)

/* The hash is always the low bits of hash_len */
#ifdef __LITTLE_ENDIAN
 #define HASH_LEN_DECLARE u32 hash; u32 len
 #define bytemask_from_count(cnt)	(~(~0ul << (cnt)*8))
#else
 #define HASH_LEN_DECLARE u32 len; u32 hash
 #define bytemask_from_count(cnt)	(~(~0ul >> (cnt)*8))
#endif

/*
 * "quick string" -- eases parameter passing, but more importantly
 * saves "metadata" about the string (ie length and the hash).
 *
 * hash comes first so it snuggles against d_parent in the
 * dentry.
 */
struct qstr {
	union {
		struct {
			HASH_LEN_DECLARE;
		};
		u64 hash_len;
	};
	const unsigned char *name;
};

#define QSTR_INIT(n,l) { { { .len = l } }, .name = n }
#define QSTR_LEN(n,l) (struct qstr)QSTR_INIT(n,l)
#define QSTR(n) QSTR_LEN(n, strlen(n))

extern const struct qstr empty_name;
extern const struct qstr slash_name;
extern const struct qstr dotdot_name;

/*
 * Try to keep struct dentry aligned on 64 byte cachelines (this will
 * give reasonable cacheline footprint with larger lines without the
 * large memory footprint increase).
 */
#ifdef CONFIG_64BIT
# ifdef CONFIG_SMP
#  define DNAME_INLINE_WORDS 5 /* 192 bytes */
# else
#  define DNAME_INLINE_WORDS 6 /* 192 bytes */
# endif
#else
# ifdef CONFIG_SMP
#  define DNAME_INLINE_WORDS 11 /* 128 bytes */
# else
#  define DNAME_INLINE_WORDS 12 /* 128 bytes */
# endif
#endif

#define DNAME_INLINE_LEN (DNAME_INLINE_WORDS*sizeof(unsigned long))

union shortname_store {
	unsigned char string[DNAME_INLINE_LEN];
	unsigned long words[DNAME_INLINE_WORDS];
};

#define d_iname d_shortname.string
struct completion_list;

struct dentry {
	/* RCU lookup touched fields */
	unsigned int d_flags;		/* protected by d_lock */
	seqcount_spinlock_t d_seq;	/* per dentry seqlock */
	struct hlist_bl_node d_hash;	/* lookup hash list */
	struct dentry *d_parent;	/* parent directory */
	union {
	struct qstr __d_name;		/* for use ONLY in fs/dcache.c */
	const struct qstr d_name;
	};
	struct inode *d_inode;		/* Where the name belongs to - NULL is
					 * negative */
	union shortname_store d_shortname;
	/* --- cacheline 1 boundary (64 bytes) was 32 bytes ago --- */

	/* Ref lookup also touches following */
	const struct dentry_operations *d_op;
	struct super_block *d_sb;	/* The root of the dentry tree */
	void *d_fsdata;			/* fs-specific data */
	/*
	 * the following members can share memory - their uses are
	 * mutually exclusive.
	 *
	 * They are rarely modified so they can share a cacheline with the
	 * fields that lookups read.
	 */
	union {
		/* positives: inode alias list */
		struct hlist_node d_alias;
		/* in-lookup ones (all negative, live): hash chain */
		struct hlist_bl_node d_in_lookup_hash;
		/* killed ones: (already negative) used to schedule freeing */
	 	struct rcu_head d_rcu;
		/*
		 * live non-in-lookup negatives: used if shrink_dcache_tree()
		 * races with eviction by another thread and needs to wait for
		 * this dentry to get killed .  Remains NULL for almost all
		 * negative dentries.
		 */
		struct completion_list *waiters;
	};
	/* --- cacheline 2 boundary (128 bytes) was 8 bytes ago --- */
	atomic_long_t __d_count;	/* reference count, see below
					 * keep separate from RCU lookup area!
					 */
	spinlock_t d_lock;		/* per-dentry lock
					 * keep separate from RCU lookup area!
					 */

	/* lockdep tracking of DCACHE_PAR_LOOKUP locks */
	struct lockdep_map		dep_map;
	struct list_head d_lru;		/* LRU list */
	struct hlist_node d_sib;	/* child of parent list */
	struct hlist_head d_children;	/* our children */
};

/*
 * dentry->d_lock spinlock nesting subclasses:
 *
 * 0: normal
 * 1: nested
 */
enum dentry_d_lock_class
{
	DENTRY_D_LOCK_NORMAL, /* implicitly used by plain spin_lock() APIs. */
	DENTRY_D_LOCK_NESTED
};

enum d_real_type {
	D_REAL_DATA,
	D_REAL_METADATA,
};

struct dentry_operations {
	int (*d_revalidate)(struct inode *, const struct qstr *,
			    struct dentry *, unsigned int);
	int (*d_weak_revalidate)(struct dentry *, unsigned int);
	int (*d_hash)(const struct dentry *, struct qstr *);
	int (*d_compare)(const struct dentry *,
			unsigned int, const char *, const struct qstr *);
	int (*d_delete)(const struct dentry *);
	int (*d_init)(struct dentry *);
	void (*d_release)(struct dentry *);
	void (*d_prune)(struct dentry *);
	void (*d_iput)(struct dentry *, struct inode *);
	char *(*d_dname)(struct dentry *, char *, int);
	struct vfsmount *(*d_automount)(struct path *);
	int (*d_manage)(const struct path *, bool);
	struct dentry *(*d_real)(struct dentry *, enum d_real_type type);
	bool (*d_unalias_trylock)(const struct dentry *);
	void (*d_unalias_unlock)(const struct dentry *);
} ____cacheline_aligned;

/*
 * Locking rules for dentry_operations callbacks are to be found in
 * Documentation/filesystems/locking.rst. Keep it updated!
 *
 * FUrther descriptions are found in Documentation/filesystems/vfs.rst.
 * Keep it updated too!
 */

/* d_flags entries */
enum dentry_flags {
	DCACHE_OP_HASH			= BIT(0),
	DCACHE_OP_COMPARE		= BIT(1),
	DCACHE_OP_REVALIDATE		= BIT(2),
	DCACHE_OP_DELETE		= BIT(3),
	DCACHE_OP_PRUNE			= BIT(4),
	/*
	 * This dentry is possibly not currently connected to the dcache tree,
	 * in which case its parent will either be itself, or will have this
	 * flag as well.  nfsd will not use a dentry with this bit set, but will
	 * first endeavour to clear the bit either by discovering that it is
	 * connected, or by performing lookup operations.  Any filesystem which
	 * supports nfsd_operations MUST have a lookup function which, if it
	 * finds a directory inode with a DCACHE_DISCONNECTED dentry, will
	 * d_move that dentry into place and return that dentry rather than the
	 * passed one, typically using d_splice_alias.
	 */
	DCACHE_DISCONNECTED		= BIT(5),
	DCACHE_REFERENCED		= BIT(6),	/* Recently used, don't discard. */
	DCACHE_DONTCACHE		= BIT(7),	/* Purge from memory on final dput() */
	DCACHE_CANT_MOUNT		= BIT(8),
	DCACHE_LOOKUP_WAITERS		= BIT(9),	/* A thread is waiting for
							 * PAR_LOOKUP to clear
							 */
	DCACHE_SHRINK_LIST		= BIT(10),
	DCACHE_OP_WEAK_REVALIDATE	= BIT(11),
	/*
	 * this dentry has been "silly renamed" and has to be deleted on the
	 * last dput()
	 */
	DCACHE_NFSFS_RENAMED		= BIT(12),
	DCACHE_FSNOTIFY_PARENT_WATCHED	= BIT(13),	/* Parent inode is watched by some fsnotify listener */
	DCACHE_DENTRY_KILLED		= BIT(14),
	DCACHE_MOUNTED			= BIT(15),	/* is a mountpoint */
	DCACHE_NEED_AUTOMOUNT		= BIT(16),	/* handle automount on this dir */
	DCACHE_MANAGE_TRANSIT		= BIT(17),	/* manage transit from this dirent */
	DCACHE_LRU_LIST			= BIT(18),
	DCACHE_ENTRY_TYPE		= (7 << 19),	/* bits 19..21 are for storing type: */
	DCACHE_MISS_TYPE		= (0 << 19),	/* Negative dentry */
	DCACHE_WHITEOUT_TYPE		= (1 << 19),	/* Whiteout dentry (stop pathwalk) */
	DCACHE_DIRECTORY_TYPE		= (2 << 19),	/* Normal directory */
	DCACHE_AUTODIR_TYPE		= (3 << 19),	/* Lookupless directory (presumed automount) */
	DCACHE_REGULAR_TYPE		= (4 << 19),	/* Regular file type */
	DCACHE_SPECIAL_TYPE		= (5 << 19),	/* Other file type */
	DCACHE_SYMLINK_TYPE		= (6 << 19),	/* Symlink */
	DCACHE_NOKEY_NAME		= BIT(22),	/* Encrypted name encoded without key */
	DCACHE_OP_REAL			= BIT(23),
	DCACHE_PAR_LOOKUP		= BIT(24),	/* being looked up (with parent locked shared) */
	DCACHE_DENTRY_CURSOR		= BIT(25),
	DCACHE_NORCU			= BIT(26),	/* No RCU delay for freeing */
	DCACHE_PERSISTENT		= BIT(27),
	DCACHE_UNCOVERED		= BIT(28),	/* Name that lost its mounts */
/* 29, 30 free */
	DCACHE_PRIVATE			= BIT(31)	/* fs-specific flag */
};

#define DCACHE_MANAGED_DENTRY \
	(DCACHE_MOUNTED|DCACHE_NEED_AUTOMOUNT|DCACHE_MANAGE_TRANSIT|DCACHE_UNCOVERED)

extern seqlock_t rename_lock;

/*
 * These are the low-level FS interfaces to the dcache..
 */
extern void d_instantiate(struct dentry *, struct inode *);
extern void d_instantiate_new(struct dentry *, struct inode *);
extern void __d_drop(struct dentry *dentry);
extern void d_drop(struct dentry *dentry);
extern void d_delete(struct dentry *);

/* allocate/de-allocate */
extern struct dentry * d_alloc(struct dentry *, const struct qstr *);
extern struct dentry * d_alloc_anon(struct super_block *);
extern struct dentry * d_alloc_parallel(struct dentry *, const struct qstr *);
extern struct dentry * d_alloc_trylock(struct dentry *, struct qstr *);
extern struct dentry * d_splice_alias(struct inode *, struct dentry *);
struct dentry *d_duplicate(struct dentry *dentry);
/* weird procfs mess; *NOT* exported */
extern struct dentry * d_splice_alias_ops(struct inode *, struct dentry *,
					  const struct dentry_operations *);
extern struct dentry * d_add_ci(struct dentry *, struct inode *, struct qstr *);
extern bool d_same_name(const struct dentry *dentry, const struct dentry *parent,
			const struct qstr *name);
extern struct dentry *d_find_any_alias(struct inode *inode);
extern struct dentry * d_obtain_alias(struct inode *);
extern struct dentry * d_obtain_root(struct inode *);
extern void shrink_dcache_sb(struct super_block *);
extern void shrink_dcache_parent(struct dentry *);
extern void d_invalidate(struct dentry *);

/* only used at mount-time */
extern struct dentry * d_make_root(struct inode *);

extern void d_mark_tmpfile(struct file *, struct inode *);
int d_mark_tmpfile_name(struct file *file, const struct qstr *name);
extern void d_tmpfile(struct file *, struct inode *);

extern struct dentry *d_find_alias(struct inode *);
extern void d_prune_aliases(struct inode *);
extern bool __move_to_shrink_list(struct dentry *, struct list_head *);
extern void shrink_dentry_list(struct list_head *);

extern struct dentry *d_find_alias_rcu(struct inode *);

/* test whether we have any submounts in a subdir tree */
extern int path_has_submounts(const struct path *);

/*
 * This adds the entry to the hash queues.
 */
extern void d_rehash(struct dentry *);
 
extern void d_add(struct dentry *, struct inode *);

/* used for rename() and baskets */
extern void d_move(struct dentry *, struct dentry *);
extern void d_exchange(struct dentry *, struct dentry *);
extern struct dentry *d_ancestor(struct dentry *, struct dentry *);

extern struct dentry *d_lookup(const struct dentry *, const struct qstr *);

/*
 * The reference count of a dentry is ->__d_count. Only core dcache and
 * the helpers below may access it directly.
 *
 * 0                                              LONG_MAX
 * 0x0000000000000000                   0x7FFFFFFFFFFFFFFF
 * <-------------------- references --------------------->
 *
 * D_COUNT_NEED_LOCK                  D_COUNT_DEAD_MIN - 1
 * 0x8000000000000000                   0xBFFFFFFFFFFFFFFF
 * <------------------- need-lock zone ------------------>
 *
 * D_COUNT_DEAD_MIN      D_COUNT_DEAD      D_COUNT_DEAD_MAX
 * 0xC000000000000000 0xD000000000000000 0xDFFFFFFFFFFFFFFF
 * <--------------------- dead zone --------------------->
 *
 * D_COUNT_DEAD_MAX + 1                                 -1
 * 0xE000000000000000                   0xFFFFFFFFFFFFFFFF
 * <----------------- imbalanced dput() ----------------->
 *
 * dget_not_dead() and dput() increment and decrement the count
 * unconditionally and without ->d_lock and only look at the result
 * afterwards. All values that aren't a plain number of references are
 * negative so the fastpath only checks the sign.
 *
 * The count keeps changing while D_COUNT_NEED_LOCK is set. The bit is
 * only set and cleared with ->d_lock held and it is never left set when
 * ->d_lock is dropped.
 *
 * While it is set dget_not_dead(), e.g., in a lookup that leaves RCU
 * mode or in dget_parent(), still increments the count. But its
 * increment only becomes a reference once the bit is cleared. It has to
 * wait for ->d_lock until then. The dput() that drops the last
 * reference takes ->d_lock before it looks at the dentry again. dget(),
 * dget_dlock() and every other dput() don't care about the bit.
 *
 * The count that the holder of ->d_lock sees when it sets the bit is
 * exact. If it is zero no one gets a reference until the bit is cleared
 * or the dentry is marked dead. If it is equal to the number of
 * references the caller holds itself no one else gets a valid reference
 * until the bit is cleared. Anything else means the dentry is busy.
 * d_count() may be higher or lower than that while the bit is set.
 *
 * A dentry is marked dead with D_COUNT_DEAD. No one can get a valid
 * reference to it after that and a dget_not_dead() that finds it dead
 * puts the count back under ->d_lock.
 *
 * The need-lock zone has room for 2^62 references and there isn't
 * enough memory for that many. A dead count would need 2^60 concurrent
 * dget_not_dead() calls to leave the dead zone. On 32-bit the zones are
 * the same with 0x80000000 as LONG_MIN and the numbers are 2^30 and
 * 2^28.
 */
#define D_COUNT_NEED_LOCK	LONG_MIN
#define D_COUNT_DEAD_MIN	(LONG_MIN / 2)
#define D_COUNT_DEAD		(LONG_MIN / 2 - LONG_MIN / 8)
#define D_COUNT_DEAD_MAX	(LONG_MIN / 4 - 1)

static inline bool __d_need_lock(long count)
{
	return count < D_COUNT_DEAD_MIN;
}

static inline bool __d_count_dead(long count)
{
	return count >= D_COUNT_DEAD_MIN && count <= D_COUNT_DEAD_MAX;
}

/**
 * d_count - number of references to a dentry
 * @dentry: dentry to look at
 *
 * The count changes without ->d_lock. The caller can only rely on it
 * not dropping below the number of references the caller holds itself.
 * While D_COUNT_NEED_LOCK is set it also counts the dget_not_dead()
 * calls that wait for ->d_lock. d_lock_users() returns the exact
 * number.
 *
 * Return: the number of references to @dentry, zero if it is dead.
 */
static inline unsigned long d_count(const struct dentry *dentry)
{
	long count = atomic_long_read(&dentry->__d_count);

	if (likely(count >= 0))
		return count;
	if (__d_need_lock(count))
		return count & ~D_COUNT_NEED_LOCK;
	return 0;
}

/**
 * d_dead - check whether a dentry is dead
 * @dentry: dentry to check
 *
 * A dead dentry is about to be freed and no one can get a reference to it
 * anymore. A dentry can't die while its ->d_lock is held so the result is
 * only stable if the caller holds ->d_lock.
 *
 * Return: true if @dentry is dead, false if not.
 */
static inline bool d_dead(const struct dentry *dentry)
{
	return __d_count_dead(atomic_long_read(&dentry->__d_count));
}

/*
 * Set D_COUNT_NEED_LOCK on a dentry that isn't dead and return its
 * number of references. The caller must hold ->d_lock and must call
 * d_clear_need_lock() before it drops it.
 */
static inline unsigned long d_set_need_lock(struct dentry *dentry)
{
	lockdep_assert_held(&dentry->d_lock);
	/*
	 * This has to read the count and set the bit in one atomic
	 * operation so that a get or a put either comes first and we
	 * see it or it comes after and sees the bit.
	 */
	return atomic_long_fetch_or(D_COUNT_NEED_LOCK, &dentry->__d_count);
}

static inline void d_clear_need_lock(struct dentry *dentry)
{
	long count;

	lockdep_assert_held(&dentry->d_lock);
	/*
	 * This is ordered like an unlock so that a get or a put that
	 * comes after it sees what the holder did while the bit was
	 * set. Pairs with the barrier in fast_dput() and the smp_rmb()
	 * in read_seqcount_retry().
	 */
	count = atomic_long_fetch_andnot(D_COUNT_NEED_LOCK, &dentry->__d_count);
	/* This can only happen after an imbalanced dput(). */
	VFS_WARN_ON_ONCE(!__d_need_lock(count));
}

/**
 * d_lock_users - take ->d_lock and make new users of a dentry wait for it
 * @dentry: dentry to lock
 *
 * Use this instead of spin_lock() if the caller looks at the reference count
 * and then changes @dentry in a way that is only safe if no one else gets a
 * reference in the meantime, e.g., d_delete() turning a dentry negative.
 *
 * This sets D_COUNT_NEED_LOCK. Until d_unlock_users() is called a task
 * that doesn't hold a reference can't get one without ->d_lock and the
 * dput() that drops the last reference takes ->d_lock before it looks
 * at @dentry again.
 *
 * Return: the number of references to @dentry, zero if it is dead.
 */
static inline unsigned long d_lock_users(struct dentry *dentry)
	__acquires(&dentry->d_lock)
{
	long count;

	spin_lock(&dentry->d_lock);
	count = d_set_need_lock(dentry);
	VFS_WARN_ON_ONCE(__d_need_lock(count));
	/* Setting the bit on a dead count doesn't change it. */
	return count > 0 ? count : 0;
}

/**
 * d_unlock_users - clear D_COUNT_NEED_LOCK and drop ->d_lock of a dentry
 * @dentry: dentry that was locked with d_lock_users()
 */
static inline void d_unlock_users(struct dentry *dentry)
	__releases(&dentry->d_lock)
{
	/* A dead count has the sign bit set as well and has to keep it. */
	if (likely(!d_dead(dentry)))
		d_clear_need_lock(dentry);
	spin_unlock(&dentry->d_lock);
}

ino_t d_parent_ino(struct dentry *dentry);

/*
 * helper function for dentry_operations.d_dname() members
 */
extern __printf(3, 4)
char *dynamic_dname(char *, int, const char *, ...);

extern char *__d_path(const struct path *, const struct path *, char *, int);
extern char *d_absolute_path(const struct path *, char *, int);
extern char *d_path(const struct path *, char *, int);
extern char *dentry_path_raw(const struct dentry *, char *, int);
extern char *dentry_path(const struct dentry *, char *, int);

/* Allocation counts.. */

/**
 * dget_dlock -	get a reference to a dentry while locked
 * @dentry: dentry to get a reference to
 *
 * Given a live dentry, increment the reference count and return the dentry.
 * Caller must hold @dentry->d_lock.  Making sure that dentry is alive is
 * caller's resonsibility.  There are many conditions sufficient to guarantee
 * that; e.g. anything with non-negative refcount is alive, so's anything
 * hashed, anything positive, anyone's parent, etc.
 *
 * Note that the dentry may not have any references.  ->d_lock is needed
 * because without it such a dentry could die under the caller.
 */
static inline struct dentry *dget_dlock(struct dentry *dentry)
{
	atomic_long_inc(&dentry->__d_count);
	return dentry;
}


/**
 * dget - get a reference to a dentry
 * @dentry: dentry to get a reference to
 *
 * Given a dentry or %NULL pointer increment the reference count
 * if appropriate and return the dentry.  A dentry will not be
 * destroyed when it has references.  Conversely, a dentry with
 * no references can disappear for any number of reasons, starting
 * with memory pressure.  In other words, that primitive is
 * used to clone an existing reference; using it on something with
 * zero refcount is a bug.
 */
static inline struct dentry *dget(struct dentry *dentry)
{
	if (dentry)
		atomic_long_inc(&dentry->__d_count);
	return dentry;
}

bool dget_not_dead_slowpath(struct dentry *dentry);

/**
 * dget_not_dead - get a reference to a dentry unless it is dead
 * @dentry: dentry to get a reference to
 *
 * Take a reference to a dentry that the caller doesn't hold a reference to,
 * e.g., a dentry that was found in the hash or through a stashed pointer
 * under rcu_read_lock(). Such a dentry may not have any references and it
 * may be killed concurrently.
 *
 * This may take ->d_lock if D_COUNT_NEED_LOCK is set or @dentry is dead
 * so it must not be called with ->d_lock of @dentry held. Use
 * dget_dlock() in that case. A dead dentry has been unhashed by the
 * time this fails so a caller that retries the lookup won't find it
 * again.
 *
 * Return: true if a reference was taken, false if @dentry is dead.
 */
static inline bool dget_not_dead(struct dentry *dentry)
{
	/*
	 * The count stays negative if D_COUNT_NEED_LOCK is set or the
	 * dentry is dead and the slowpath checks whether our increment
	 * is a reference.
	 *
	 * The increment is relaxed. A caller that checks ->d_seq
	 * afterwards can rely on smp_rmb() in read_seqcount_retry() in
	 * between and that pairs with d_clear_need_lock().
	 *
	 * The others hold ->i_lock, check again under ->d_lock or only
	 * ever see the bit set by lock_for_kill().
	 */
	if (likely(!atomic_long_add_negative_relaxed(1, &dentry->__d_count)))
		return true;
	return dget_not_dead_slowpath(dentry);
}

/* dentry->d_inode->i_lock must be held by caller */
static inline bool dget_alias_ilocked(struct dentry *dentry)
{
	long count;

	// ->i_lock keeps an alias from being killed but it may not have any
	// references.
	if (likely(!(READ_ONCE(dentry->d_flags) & DCACHE_NORCU)))
		return dget_not_dead(dentry);
	// NORCU dentries with zero refcount MUST NOT be grabbed, not
	// even with ->d_lock held.  The task that dropped the last
	// reference is about to take ->d_lock and the dentry mustn't be
	// freed under it.
	count = atomic_long_read(&dentry->__d_count);
	do {
		if (count <= 0)
			return false;
	} while (!atomic_long_try_cmpxchg(&dentry->__d_count, &count, count + 1));
	return true;
}

extern struct dentry *dget_parent(struct dentry *dentry);

/**
 * d_unhashed - is dentry hashed
 * @dentry: entry to check
 *
 * Returns true if the dentry passed is not currently hashed.
 */
static inline int d_unhashed(const struct dentry *dentry)
{
	return hlist_bl_unhashed(&dentry->d_hash);
}

static inline int d_unlinked(const struct dentry *dentry)
{
	return d_unhashed(dentry) && !IS_ROOT(dentry);
}

static inline int cant_mount(const struct dentry *dentry)
{
	return (dentry->d_flags & DCACHE_CANT_MOUNT);
}

static inline void dont_mount(struct dentry *dentry)
{
	spin_lock(&dentry->d_lock);
	dentry->d_flags |= DCACHE_CANT_MOUNT;
	spin_unlock(&dentry->d_lock);
}

extern void __d_lookup_unhash_wake(struct dentry *dentry);

static inline int d_in_lookup(const struct dentry *dentry)
{
	return dentry->d_flags & DCACHE_PAR_LOOKUP;
}

static inline void d_lookup_done(struct dentry *dentry)
{
	if (unlikely(d_in_lookup(dentry)))
		__d_lookup_unhash_wake(dentry);
}

extern void dput(struct dentry *);

static inline bool d_managed(const struct dentry *dentry)
{
	return dentry->d_flags & DCACHE_MANAGED_DENTRY;
}

static inline bool d_mountpoint(const struct dentry *dentry)
{
	return dentry->d_flags & DCACHE_MOUNTED;
}

/*
 * Directory cache entry type accessor functions.
 */
static inline unsigned __d_entry_type(const struct dentry *dentry)
{
	return dentry->d_flags & DCACHE_ENTRY_TYPE;
}

static inline bool d_is_miss(const struct dentry *dentry)
{
	return __d_entry_type(dentry) == DCACHE_MISS_TYPE;
}

static inline bool d_is_whiteout(const struct dentry *dentry)
{
	return __d_entry_type(dentry) == DCACHE_WHITEOUT_TYPE;
}

static inline bool d_can_lookup(const struct dentry *dentry)
{
	return __d_entry_type(dentry) == DCACHE_DIRECTORY_TYPE;
}

static inline bool d_is_autodir(const struct dentry *dentry)
{
	return __d_entry_type(dentry) == DCACHE_AUTODIR_TYPE;
}

static inline bool d_is_dir(const struct dentry *dentry)
{
	return d_can_lookup(dentry) || d_is_autodir(dentry);
}

static inline bool d_is_symlink(const struct dentry *dentry)
{
	return __d_entry_type(dentry) == DCACHE_SYMLINK_TYPE;
}

static inline bool d_is_reg(const struct dentry *dentry)
{
	return __d_entry_type(dentry) == DCACHE_REGULAR_TYPE;
}

static inline bool d_is_special(const struct dentry *dentry)
{
	return __d_entry_type(dentry) == DCACHE_SPECIAL_TYPE;
}

static inline bool d_is_file(const struct dentry *dentry)
{
	return d_is_reg(dentry) || d_is_special(dentry);
}

static inline bool d_is_negative(const struct dentry *dentry)
{
	// TODO: check d_is_whiteout(dentry) also.
	return d_is_miss(dentry);
}

static inline bool d_flags_negative(unsigned flags)
{
	return (flags & DCACHE_ENTRY_TYPE) == DCACHE_MISS_TYPE;
}

static inline bool d_is_positive(const struct dentry *dentry)
{
	return !d_is_negative(dentry);
}

/**
 * d_really_is_negative - Determine if a dentry is really negative (ignoring fallthroughs)
 * @dentry: The dentry in question
 *
 * Returns true if the dentry represents either an absent name or a name that
 * doesn't map to an inode (ie. ->d_inode is NULL).  The dentry could represent
 * a true miss, a whiteout that isn't represented by a 0,0 chardev or a
 * fallthrough marker in an opaque directory.
 *
 * Note!  (1) This should be used *only* by a filesystem to examine its own
 * dentries.  It should not be used to look at some other filesystem's
 * dentries.  (2) It should also be used in combination with d_inode() to get
 * the inode.  (3) The dentry may have something attached to ->d_lower and the
 * type field of the flags may be set to something other than miss or whiteout.
 */
static inline bool d_really_is_negative(const struct dentry *dentry)
{
	return dentry->d_inode == NULL;
}

/**
 * d_really_is_positive - Determine if a dentry is really positive (ignoring fallthroughs)
 * @dentry: The dentry in question
 *
 * Returns true if the dentry represents a name that maps to an inode
 * (ie. ->d_inode is not NULL).  The dentry might still represent a whiteout if
 * that is represented on medium as a 0,0 chardev.
 *
 * Note!  (1) This should be used *only* by a filesystem to examine its own
 * dentries.  It should not be used to look at some other filesystem's
 * dentries.  (2) It should also be used in combination with d_inode() to get
 * the inode.
 */
static inline bool d_really_is_positive(const struct dentry *dentry)
{
	return dentry->d_inode != NULL;
}

static inline int simple_positive(const struct dentry *dentry)
{
	return d_really_is_positive(dentry) && !d_unhashed(dentry);
}

unsigned long vfs_pressure_ratio(unsigned long val);

/**
 * d_lookup_release - release ownership of DCACHE_PAR_LOOKUP lock
 * @dentry: dentry that is locked
 *
 * If an in-lookup dentry is to be passed to another thread which
 * will drop the in-lookup lock, then d_lookup_release() must be called
 * to tell lockdep that this thread no lock holds the lock.  The
 * thread that receives the lock must call d_lookup_acquire() to
 * acquire the lock.
 */
static inline void d_lookup_release(struct dentry *dentry)
{
	if (d_in_lookup(dentry))
		lock_map_release(&dentry->dep_map);
}

/**
 * d_lookup_acquire - acquire ownership of DCACHE_PAR_LOOKUP lock
 * @dentry: dentry that is locked
 *
 * If an in-lookup dentry was passed to this thread, the
 * d_lookup_acquire() must be called to tell lockdep that this
 * thread now owns the DCACHE_PAR_LOOKUP lock.
 */
static inline void d_lookup_acquire(struct dentry *dentry)
{
	if (d_in_lookup(dentry))
		lock_map_acquire_try(&dentry->dep_map);
}

/**
 * d_inode - Get the actual inode of this dentry
 * @dentry: The dentry to query
 *
 * This is the helper normal filesystems should use to get at their own inodes
 * in their own dentries and ignore the layering superimposed upon them.
 */
static inline struct inode *d_inode(const struct dentry *dentry)
{
	return dentry->d_inode;
}

/**
 * d_inode_rcu - Get the actual inode of this dentry with READ_ONCE()
 * @dentry: The dentry to query
 *
 * This is the helper normal filesystems should use to get at their own inodes
 * in their own dentries and ignore the layering superimposed upon them.
 */
static inline struct inode *d_inode_rcu(const struct dentry *dentry)
{
	return READ_ONCE(dentry->d_inode);
}

/**
 * d_backing_inode - Get upper or lower inode we should be using
 * @upper: The upper layer
 *
 * This is the helper that should be used to get at the inode that will be used
 * if this dentry were to be opened as a file.  The inode may be on the upper
 * dentry or it may be on a lower dentry pinned by the upper.
 *
 * Normal filesystems should not use this to access their own inodes.
 */
static inline struct inode *d_backing_inode(const struct dentry *upper)
{
	struct inode *inode = upper->d_inode;

	return inode;
}

/**
 * d_real - Return the real dentry
 * @dentry: the dentry to query
 * @type: the type of real dentry (data or metadata)
 *
 * If dentry is on a union/overlay, then return the underlying, real dentry.
 * Otherwise return the dentry itself.
 *
 * For D_REAL_DATA the union/overlay may have to look up the data first. This
 * can sleep and it can fail. Callers must handle errors for D_REAL_METADATA
 * as well.
 *
 * See also: Documentation/filesystems/vfs.rst
 *
 * Return: The real dentry, or an ERR_PTR() if it can't be resolved.
 */
static inline struct dentry *d_real(struct dentry *dentry, enum d_real_type type)
{
	if (unlikely(dentry->d_flags & DCACHE_OP_REAL))
		return dentry->d_op->d_real(dentry, type);
	else
		return dentry;
}

/**
 * d_real_data_inode - Return the real inode hosting the data
 * @dentry: The dentry to query
 *
 * If @dentry is a regular file on a union/overlay, then return the
 * underlying, real inode that hosts its data. Otherwise return d_inode().
 *
 * The union/overlay may have to look up the data first. This can sleep and it
 * can fail, e.g., because the data is missing or because its verity digest
 * doesn't match.
 *
 * Return: The real inode hosting the data of @dentry, or an ERR_PTR() if it
 * can't be resolved.
 */
static inline struct inode *d_real_data_inode(struct dentry *dentry)
{
	struct dentry *real;

	real = d_real(dentry, D_REAL_DATA);
	if (IS_ERR(real))
		return ERR_CAST(real);
	return d_inode(real);
}

/**
 * d_real_metadata_inode - Return the real inode hosting the metadata
 * @dentry: The dentry to query
 *
 * If @dentry is a regular file on a union/overlay, then return the
 * underlying, real inode that hosts its metadata. Otherwise return d_inode().
 *
 * Return: The real inode hosting the metadata of @dentry, or an ERR_PTR() if
 * it can't be resolved.
 */
static inline struct inode *d_real_metadata_inode(struct dentry *dentry)
{
	struct dentry *real;

	real = d_real(dentry, D_REAL_METADATA);
	if (IS_ERR(real))
		return ERR_CAST(real);
	return d_inode(real);
}

struct name_snapshot {
	struct qstr name;
	union shortname_store inline_name;
};
bool take_dentry_name_snapshot(struct name_snapshot *, struct dentry *);
void release_dentry_name_snapshot(struct name_snapshot *);

static inline struct dentry *d_first_child(const struct dentry *dentry)
{
	return hlist_entry_safe(dentry->d_children.first, struct dentry, d_sib);
}

static inline struct dentry *d_next_sibling(const struct dentry *dentry)
{
	return hlist_entry_safe(dentry->d_sib.next, struct dentry, d_sib);
}

struct dentry *d_next_sibling_sched(struct dentry *child);

static inline struct dentry *d_next_positive(struct dentry *child)
{
	do {
		/* Don't schedule on cursors to ensure we make progress. */
		if (need_resched() && !(child->d_flags & DCACHE_DENTRY_CURSOR))
			child = d_next_sibling_sched(child);
		else
			child = d_next_sibling(child);
	} while (child && !d_is_positive(child));
	return child;
}

static inline struct dentry *d_first_positive(const struct dentry *parent)
{
	struct dentry *child = d_first_child(parent);

	if (child && !d_is_positive(child))
		child = d_next_positive(child);
	return child;
}

/**
 * d_for_each_positive_child - iterate over positive children in the dcache
 * @child: iterator dentry
 * @parent: dentry of parent
 *
 * Iteratively set @child to each positive child of @parent.
 *
 * The caller must hold a reference on @parent, must not hold
 * @parent->d_lock and must be allowed to sleep.  The body runs with
 * @parent->d_lock held so it must not sleep.  The lock may be dropped
 * between two iterations to reschedule so the body must not hold any
 * other lock across iterations.
 *
 * @child may no longer be positive when the caller examines it
 * so care is still needed which could involve locking the child
 * or using d_inode_rcu() to access the inode.
 *
 * A child that is created, turns positive or is renamed while the walk
 * is in progress may be missed.  That includes a rename within @parent
 * as it moves the dentry to the front of the list.
 *
 * DCACHE_DENTRY_CURSOR dentries will never be returned, only true children
 * which have at some point in the past been positive.
 */
#define d_for_each_positive_child(child, parent)			\
	if (({might_sleep();0;})) ; else				\
		scoped_guard(spinlock, &(parent)->d_lock)		\
			for (child = d_first_positive(parent);		\
			     child;					\
			     child = d_next_positive(child))

void set_default_d_op(struct super_block *, const struct dentry_operations *);
struct dentry *d_make_persistent(struct dentry *, struct inode *);
void d_make_discardable(struct dentry *dentry);

/* inode->i_lock must be held over that */
#define for_each_alias(dentry, inode) \
	hlist_for_each_entry(dentry, &(inode)->i_dentry, d_alias)

#endif	/* __LINUX_DCACHE_H */
