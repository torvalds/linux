// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2016 Namjae Jeon <linkinjeon@kernel.org>
 * Copyright (C) 2019 Samsung Electronics Co., Ltd.
 */

#include <linux/fs.h>
#include <linux/filelock.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/kthread.h>
#include <linux/freezer.h>
#include <linux/dcache.h>
#include <linux/hashtable.h>
#include <linux/jiffies.h>

#include "glob.h"
#include "vfs_cache.h"
#include "oplock.h"
#include "vfs.h"
#include "connection.h"
#include "misc.h"
#include "mgmt/tree_connect.h"
#include "mgmt/user_session.h"
#include "mgmt/user_config.h"
#include "smb_common.h"
#include "server.h"
#include "smb2pdu.h"

#define S_DEL_PENDING			1
#define S_DEL_ON_CLS			2
#define S_DEL_ON_CLS_STREAM		8

static unsigned int inode_hash_mask __read_mostly;
static unsigned int inode_hash_shift __read_mostly;
static struct hlist_head *inode_hashtable __read_mostly;
static DEFINE_RWLOCK(inode_hash_lock);

static struct ksmbd_file_table global_ft;
static DEFINE_MUTEX(oplock_break_timer_lock);
static struct delayed_work oplock_break_timer_work;
static unsigned long oplock_break_timer_next;
static bool oplock_break_timer_pending;

static void ksmbd_oplock_break_timer(struct work_struct *work)
{
	struct ksmbd_file *fp;
	struct oplock_info *opinfo;
	unsigned long next = 0, now;
	unsigned int id;
	bool pending = false;
	bool expired;

	mutex_lock(&oplock_break_timer_lock);
	now = jiffies;
	read_lock(&global_ft.lock);
	idr_for_each_entry(global_ft.idr, fp, id) {
		opinfo = opinfo_get(fp);
		if (!opinfo)
			continue;

		expired = false;
		spin_lock(&opinfo->state_lock);
		if (!opinfo->is_lease &&
		    opinfo->op_state == OPLOCK_ACK_WAIT &&
		    opinfo->oplock_timeout_set) {
			if (time_after_eq(now, opinfo->oplock_timeout)) {
				/* ksmbd owns the oplock state for the local file. */
				opinfo->level = SMB2_OPLOCK_LEVEL_NONE;
				opinfo->op_state = OPLOCK_STATE_NONE;
				opinfo->oplock_timeout_set = false;
				opinfo->oplock_timed_out = true;
				expired = true;
			} else if (!pending ||
				   time_before(opinfo->oplock_timeout, next)) {
				next = opinfo->oplock_timeout;
				pending = true;
			}
		}
		spin_unlock(&opinfo->state_lock);
		if (expired)
			wake_up_all(&opinfo->oplock_q);
		opinfo_put(opinfo);
	}
	read_unlock(&global_ft.lock);

	oplock_break_timer_pending = pending;
	if (pending) {
		oplock_break_timer_next = next;
		mod_delayed_work(system_percpu_wq, &oplock_break_timer_work,
				 time_after_eq(jiffies, next) ? 0 : next - jiffies);
	}
	mutex_unlock(&oplock_break_timer_lock);
}

void ksmbd_schedule_oplock_break_timer(unsigned long timeout)
{
	mutex_lock(&oplock_break_timer_lock);
	if (!oplock_break_timer_pending ||
	    time_before(timeout, oplock_break_timer_next)) {
		oplock_break_timer_pending = true;
		oplock_break_timer_next = timeout;
		mod_delayed_work(system_percpu_wq, &oplock_break_timer_work,
				 time_after_eq(jiffies, timeout) ? 0 : timeout - jiffies);
	}
	mutex_unlock(&oplock_break_timer_lock);
}

static atomic_long_t fd_limit;
static struct kmem_cache *filp_cache;
DECLARE_WAIT_QUEUE_HEAD(ksmbd_lock_wait);

/* Both the inode hash and each open's lock_list use this lock. */
static DEFINE_SPINLOCK(file_locks_lock);
static DEFINE_HASHTABLE(file_locks, 8);

static int ksmbd_mark_fp_closed(struct ksmbd_file *fp);

#define OPLOCK_NONE      0
#define OPLOCK_EXCLUSIVE 1
#define OPLOCK_BATCH     2
#define OPLOCK_READ      3  /* level 2 oplock */

#ifdef CONFIG_PROC_FS

static const struct ksmbd_const_name ksmbd_lease_const_names[] = {
	{le32_to_cpu(SMB2_LEASE_NONE_LE), "LEASE_NONE"},
	{le32_to_cpu(SMB2_LEASE_READ_CACHING_LE), "LEASE_R"},
	{le32_to_cpu(SMB2_LEASE_HANDLE_CACHING_LE), "LEASE_H"},
	{le32_to_cpu(SMB2_LEASE_WRITE_CACHING_LE), "LEASE_W"},
	{le32_to_cpu(SMB2_LEASE_READ_CACHING_LE |
		     SMB2_LEASE_HANDLE_CACHING_LE), "LEASE_RH"},
	{le32_to_cpu(SMB2_LEASE_READ_CACHING_LE |
		     SMB2_LEASE_WRITE_CACHING_LE), "LEASE_RW"},
	{le32_to_cpu(SMB2_LEASE_HANDLE_CACHING_LE |
		     SMB2_LEASE_WRITE_CACHING_LE), "LEASE_WH"},
	{le32_to_cpu(SMB2_LEASE_READ_CACHING_LE |
		     SMB2_LEASE_HANDLE_CACHING_LE |
		     SMB2_LEASE_WRITE_CACHING_LE), "LEASE_RWH"},
};

static const struct ksmbd_const_name ksmbd_oplock_const_names[] = {
	{SMB2_OPLOCK_LEVEL_NONE, "OPLOCK_NONE"},
	{SMB2_OPLOCK_LEVEL_II, "OPLOCK_II"},
	{SMB2_OPLOCK_LEVEL_EXCLUSIVE, "OPLOCK_EXCLUSIVE"},
	{SMB2_OPLOCK_LEVEL_BATCH, "OPLOCK_BATCH"},
};

static const struct ksmbd_const_name ksmbd_file_state_names[] = {
	{FP_NEW, "new"},
	{FP_INITED, "open"},
	{FP_CLOSED, "closed"},
};

#define KSMBD_PROC_FILE_DURABLE		BIT(0)
#define KSMBD_PROC_FILE_PERSISTENT	BIT(1)
#define KSMBD_PROC_FILE_RESILIENT	BIT(2)
#define KSMBD_PROC_FILE_DELETE_ON_CLOSE	BIT(3)
#define KSMBD_PROC_FILE_STREAM		BIT(4)
#define KSMBD_PROC_FILE_POSIX		BIT(5)
#define KSMBD_PROC_FILE_ATTRIB_ONLY	BIT(6)

static const struct ksmbd_const_name ksmbd_file_flag_names[] = {
	{KSMBD_PROC_FILE_DURABLE, "durable"},
	{KSMBD_PROC_FILE_PERSISTENT, "persistent"},
	{KSMBD_PROC_FILE_RESILIENT, "resilient"},
	{KSMBD_PROC_FILE_DELETE_ON_CLOSE, "delete-on-close"},
	{KSMBD_PROC_FILE_STREAM, "stream"},
	{KSMBD_PROC_FILE_POSIX, "posix"},
	{KSMBD_PROC_FILE_ATTRIB_ONLY, "attrib-only"},
};

static unsigned int ksmbd_proc_file_flags(struct ksmbd_file *fp)
{
	unsigned int flags = 0;

	if (fp->is_durable)
		flags |= KSMBD_PROC_FILE_DURABLE;
	if (fp->is_persistent)
		flags |= KSMBD_PROC_FILE_PERSISTENT;
	if (fp->is_resilient)
		flags |= KSMBD_PROC_FILE_RESILIENT;
	if (fp->coption & FILE_DELETE_ON_CLOSE_LE)
		flags |= KSMBD_PROC_FILE_DELETE_ON_CLOSE;
	if (fp->stream.name)
		flags |= KSMBD_PROC_FILE_STREAM;
	if (fp->is_posix_ctxt)
		flags |= KSMBD_PROC_FILE_POSIX;
	if (fp->attrib_only)
		flags |= KSMBD_PROC_FILE_ATTRIB_ONLY;
	return flags;
}

static int proc_show_files(struct seq_file *m, void *v)
{
	struct ksmbd_file *fp = NULL;
	unsigned int id;
	struct oplock_info *opinfo;

	read_lock(&global_ft.lock);
	idr_for_each_entry(global_ft.idr, fp, id) {
		seq_printf(m, "tree_id:\t0x%x\n", fp->tcon ? fp->tcon->id : 0);
		seq_printf(m, "persistent_id:\t0x%llx\n", fp->persistent_id);
		seq_printf(m, "volatile_id:\t0x%llx\n", fp->volatile_id);
		seq_printf(m, "refcount:\t%d\n", atomic_read(&fp->refcount));

		rcu_read_lock();
		opinfo = rcu_dereference(fp->f_opinfo);
		if (opinfo) {
			const struct ksmbd_const_name *const_names;
			const char *name;
			int count;
			unsigned int level;

			if (opinfo->is_lease) {
				const_names = ksmbd_lease_const_names;
				count = ARRAY_SIZE(ksmbd_lease_const_names);
				level = le32_to_cpu(opinfo->o_lease->state);
			} else {
				const_names = ksmbd_oplock_const_names;
				count = ARRAY_SIZE(ksmbd_oplock_const_names);
				level = opinfo->level;
			}
			rcu_read_unlock();
			name = ksmbd_proc_const_name(const_names, count, level);
			if (name)
				seq_printf(m, "oplock:\t%s\n", name);
			else
				seq_printf(m, "oplock:\t0x%x\n", level);
		} else {
			rcu_read_unlock();
			seq_puts(m, "oplock:\tnone\n");
		}

		seq_printf(m, "state:\t%s\n",
			   ksmbd_proc_const_name(ksmbd_file_state_names,
						 ARRAY_SIZE(ksmbd_file_state_names),
						 fp->f_state));
		seq_printf(m, "durable_timeout:\t%u\n", fp->durable_timeout);
		seq_printf(m, "create_options:\t0x%08x\n",
			   le32_to_cpu(fp->coption));
		seq_printf(m, "desired_access:\t0x%08x\n",
			   le32_to_cpu(fp->daccess));
		seq_printf(m, "share_access:\t0x%08x\n",
			   le32_to_cpu(fp->saccess));
		seq_puts(m, "flags:\t");
		ksmbd_proc_show_flag_names(m, ksmbd_file_flag_names,
					   ARRAY_SIZE(ksmbd_file_flag_names),
					   ksmbd_proc_file_flags(fp));
		seq_printf(m, "\nname:\t%s\n\n",
			   fp->filp->f_path.dentry->d_name.name);
	}
	read_unlock(&global_ft.lock);
	return 0;
}

static int create_proc_files(void)
{
	if (!ksmbd_proc_create("files", proc_show_files, NULL))
		return -ENOMEM;
	return 0;
}
#else
static int create_proc_files(void) { return 0; }
#endif

static bool durable_scavenger_running;
/*
 * Set when a disconnect finds the scavenger thread already started. The thread
 * may be asleep until the deadline of another handle, so the disconnect sets
 * this flag and wakes the thread. The thread then runs a pass that sees the
 * newly disconnected handle, and does not stop before that pass.
 */
static bool durable_scavenger_launched;
static DEFINE_MUTEX(durable_scavenger_lock);
static wait_queue_head_t dh_wq;

bool ksmbd_durable_scavenger_active(void)
{
	bool active;

	mutex_lock(&durable_scavenger_lock);
	active = durable_scavenger_running;
	mutex_unlock(&durable_scavenger_lock);
	return active;
}

void ksmbd_set_fd_limit(unsigned long limit)
{
	limit = min(limit, get_max_files());
	atomic_long_set(&fd_limit, limit);
}

static bool fd_limit_depleted(void)
{
	long v = atomic_long_dec_return(&fd_limit);

	if (v >= 0)
		return false;
	atomic_long_inc(&fd_limit);
	return true;
}

static void fd_limit_close(void)
{
	atomic_long_inc(&fd_limit);
}

/*
 * INODE hash
 */

static unsigned long inode_hash(struct super_block *sb, unsigned long hashval)
{
	unsigned long tmp;

	tmp = (hashval * (unsigned long)sb) ^ (GOLDEN_RATIO_PRIME + hashval) /
		L1_CACHE_BYTES;
	tmp = tmp ^ ((tmp ^ GOLDEN_RATIO_PRIME) >> inode_hash_shift);
	return tmp & inode_hash_mask;
}

static struct ksmbd_inode *__ksmbd_inode_lookup(struct dentry *de)
{
	struct hlist_head *head = inode_hashtable +
		inode_hash(d_inode(de)->i_sb, (unsigned long)de);
	struct ksmbd_inode *ci = NULL, *ret_ci = NULL;

	hlist_for_each_entry(ci, head, m_hash) {
		if (ci->m_de == de) {
			if (atomic_inc_not_zero(&ci->m_count))
				ret_ci = ci;
			break;
		}
	}
	return ret_ci;
}

static struct ksmbd_inode *ksmbd_inode_lookup(struct ksmbd_file *fp)
{
	return __ksmbd_inode_lookup(fp->filp->f_path.dentry);
}

struct ksmbd_inode *ksmbd_inode_lookup_lock(struct dentry *d)
{
	struct ksmbd_inode *ci;

	read_lock(&inode_hash_lock);
	ci = __ksmbd_inode_lookup(d);
	read_unlock(&inode_hash_lock);

	return ci;
}

/*
 * No reference is taken. The inode is freed only after it is unhashed under
 * the write lock, so it stays valid under the read lock.
 */
__le32 ksmbd_inode_fattr(struct dentry *d)
{
	struct hlist_head *head = inode_hashtable +
		inode_hash(d_inode(d)->i_sb, (unsigned long)d);
	struct ksmbd_inode *ci;
	__le32 fattr = 0;

	read_lock(&inode_hash_lock);
	hlist_for_each_entry(ci, head, m_hash) {
		if (ci->m_de == d) {
			if (atomic_read(&ci->m_count))
				fattr = READ_ONCE(ci->m_fattr);
			break;
		}
	}
	read_unlock(&inode_hash_lock);
	return fattr;
}

int ksmbd_query_inode_status(struct dentry *dentry)
{
	struct ksmbd_inode *ci;
	int ret = KSMBD_INODE_STATUS_UNKNOWN;

	read_lock(&inode_hash_lock);
	ci = __ksmbd_inode_lookup(dentry);
	read_unlock(&inode_hash_lock);
	if (!ci)
		return ret;

	down_read(&ci->m_lock);
	if (ci->m_flags & S_DEL_PENDING)
		ret = KSMBD_INODE_STATUS_PENDING_DELETE;
	else
		ret = KSMBD_INODE_STATUS_OK;
	up_read(&ci->m_lock);

	ksmbd_inode_put(ci);
	return ret;
}

/* Whether the file itself is marked for deletion, not only a stream of it */
bool ksmbd_inode_file_pending_delete(struct ksmbd_file *fp)
{
	struct ksmbd_inode *ci = fp->f_ci;
	bool ret;

	down_read(&ci->m_lock);
	ret = ci->m_flags & S_DEL_PENDING;
	up_read(&ci->m_lock);
	return ret;
}

/* Whether fp is a stream handle that marked its stream for deletion */
bool ksmbd_fd_stream_pending_delete(struct ksmbd_file *fp)
{
	bool ret;

	if (!ksmbd_stream_fd(fp))
		return false;

	spin_lock(&fp->f_lock);
	ret = fp->stream_del_pending;
	spin_unlock(&fp->f_lock);
	return ret;
}

bool ksmbd_inode_pending_delete(struct ksmbd_file *fp)
{
	return ksmbd_inode_file_pending_delete(fp) ||
	       ksmbd_fd_stream_pending_delete(fp);
}

void ksmbd_set_inode_pending_delete(struct ksmbd_file *fp)
{
	struct ksmbd_inode *ci = fp->f_ci;

	down_write(&ci->m_lock);
	ci->m_flags |= S_DEL_PENDING;
	up_write(&ci->m_lock);
}

void ksmbd_clear_inode_pending_delete(struct ksmbd_file *fp)
{
	struct ksmbd_inode *ci = fp->f_ci;

	down_write(&ci->m_lock);
	ci->m_flags &= ~S_DEL_PENDING;
	up_write(&ci->m_lock);
}

bool ksmbd_has_stream_without_delete_share(struct ksmbd_file *fp)
{
	struct ksmbd_file *prev_fp;
	struct ksmbd_inode *ci = fp->f_ci;
	bool ret = false;

	if (ksmbd_stream_fd(fp))
		return false;

	down_read(&ci->m_lock);
	list_for_each_entry(prev_fp, &ci->m_fp_list, node) {
		if (prev_fp == fp || !ksmbd_stream_fd(prev_fp))
			continue;

		if (file_inode(fp->filp) != file_inode(prev_fp->filp))
			continue;

		/*
		 * A stream open with no right in FILE_SHARE_CHECKED_ACCESS_LE,
		 * implied writes included, never conflicts.
		 */
		if (!(prev_fp->saccess & FILE_SHARE_DELETE_LE) &&
		    ksmbd_sharing_daccess(prev_fp) & FILE_SHARE_CHECKED_ACCESS_LE) {
			ret = true;
			break;
		}
	}
	up_read(&ci->m_lock);

	return ret;
}

void ksmbd_fd_set_delete_on_close(struct ksmbd_file *fp,
				  int file_info)
{
	struct ksmbd_inode *ci = fp->f_ci;

	down_write(&ci->m_lock);
	if (ksmbd_stream_fd(fp))
		ci->m_flags |= S_DEL_ON_CLS_STREAM;
	else
		ci->m_flags |= S_DEL_ON_CLS;
	up_write(&ci->m_lock);
}

/*
 * FileDispositionInformation (SET_INFO) on a stream handle must only
 * mark the stream for deletion, not the whole file -- otherwise
 * deleting a single alternate data stream (e.g. AFP_AfpInfo) deletes
 * the entire file's data along with it.
 *
 * This is tracked on fp itself (stream_del_pending), not the shared
 * ksmbd_inode: the inode-wide S_DEL_ON_CLS_STREAM flag used by
 * ksmbd_fd_set_delete_on_close() can't record *which* stream should be
 * deleted, so if a different stream handle on the same file closed
 * first, it would delete the wrong stream.
 */
void ksmbd_fd_set_delete_pending(struct ksmbd_file *fp)
{
	if (ksmbd_stream_fd(fp)) {
		spin_lock(&fp->f_lock);
		fp->stream_del_pending = true;
		spin_unlock(&fp->f_lock);
	} else {
		ksmbd_set_inode_pending_delete(fp);
	}
}

void ksmbd_fd_clear_delete_pending(struct ksmbd_file *fp)
{
	if (ksmbd_stream_fd(fp)) {
		spin_lock(&fp->f_lock);
		fp->stream_del_pending = false;
		spin_unlock(&fp->f_lock);
	} else {
		ksmbd_clear_inode_pending_delete(fp);
	}
}

static void ksmbd_inode_hash(struct ksmbd_inode *ci)
{
	struct hlist_head *b = inode_hashtable +
		inode_hash(d_inode(ci->m_de)->i_sb, (unsigned long)ci->m_de);

	hlist_add_head(&ci->m_hash, b);
}

static void ksmbd_inode_unhash(struct ksmbd_inode *ci)
{
	write_lock(&inode_hash_lock);
	hlist_del_init(&ci->m_hash);
	write_unlock(&inode_hash_lock);
}

static int ksmbd_inode_init(struct ksmbd_inode *ci, struct ksmbd_file *fp)
{
	atomic_set(&ci->m_count, 1);
	atomic_set(&ci->op_count, 0);
	atomic_set(&ci->sop_count, 0);
	ci->m_flags = 0;
	ci->m_fattr = 0;
	INIT_LIST_HEAD(&ci->m_fp_list);
	INIT_LIST_HEAD(&ci->m_op_list);
	init_rwsem(&ci->m_lock);
	ci->m_de = fp->filp->f_path.dentry;
	return 0;
}

static struct ksmbd_inode *ksmbd_inode_get(struct ksmbd_file *fp)
{
	struct ksmbd_inode *ci, *tmpci;
	int rc;

	read_lock(&inode_hash_lock);
	ci = ksmbd_inode_lookup(fp);
	read_unlock(&inode_hash_lock);
	if (ci)
		return ci;

	ci = kmalloc_obj(struct ksmbd_inode, KSMBD_DEFAULT_GFP);
	if (!ci)
		return NULL;

	rc = ksmbd_inode_init(ci, fp);
	if (rc) {
		pr_err("inode initialized failed\n");
		kfree(ci);
		return NULL;
	}

	write_lock(&inode_hash_lock);
	tmpci = ksmbd_inode_lookup(fp);
	if (!tmpci) {
		ksmbd_inode_hash(ci);
	} else {
		kfree(ci);
		ci = tmpci;
	}
	write_unlock(&inode_hash_lock);
	return ci;
}

static void ksmbd_inode_free(struct ksmbd_inode *ci)
{
	ksmbd_inode_unhash(ci);
	kfree(ci);
}

void ksmbd_inode_put(struct ksmbd_inode *ci)
{
	if (atomic_dec_and_test(&ci->m_count))
		ksmbd_inode_free(ci);
}

int __init ksmbd_inode_hash_init(void)
{
	unsigned int loop;
	unsigned long numentries = 16384;
	unsigned long bucketsize = sizeof(struct hlist_head);
	unsigned long size;

	inode_hash_shift = ilog2(numentries);
	inode_hash_mask = (1 << inode_hash_shift) - 1;

	size = bucketsize << inode_hash_shift;

	/* init master fp hash table */
	inode_hashtable = vmalloc(size);
	if (!inode_hashtable)
		return -ENOMEM;

	for (loop = 0; loop < (1U << inode_hash_shift); loop++)
		INIT_HLIST_HEAD(&inode_hashtable[loop]);
	return 0;
}

void ksmbd_release_inode_hash(void)
{
	vfree(inode_hashtable);
}

static void __ksmbd_inode_close(struct ksmbd_file *fp)
{
	struct ksmbd_inode *ci = fp->f_ci;
	int err;
	struct file *filp;

	filp = fp->filp;

	if (ksmbd_stream_fd(fp)) {
		bool remove_stream_xattr = false;

		down_write(&ci->m_lock);
		if (ci->m_flags & S_DEL_ON_CLS_STREAM) {
			ci->m_flags &= ~S_DEL_ON_CLS_STREAM;
			remove_stream_xattr = true;
		}
		up_write(&ci->m_lock);

		/*
		 * Per-handle delete-pending from ksmbd_fd_set_delete_pending()
		 * (FileDispositionInformation on this stream) -- separate from
		 * the inode-wide flag above, which only ever meant "some
		 * stream on this file" with no way to say which one.
		 */
		spin_lock(&fp->f_lock);
		if (fp->stream_del_pending) {
			fp->stream_del_pending = false;
			remove_stream_xattr = true;
		}
		spin_unlock(&fp->f_lock);

		if (remove_stream_xattr) {
			const struct cred *saved_cred;

			saved_cred = override_creds(filp->f_cred);
			err = ksmbd_vfs_remove_xattr(file_mnt_idmap(filp),
						     &filp->f_path,
						     fp->stream.name,
						     true);
			revert_creds(saved_cred);
			if (err)
				pr_err("remove xattr failed : %s\n",
				       fp->stream.name);
		}
	}

	down_write(&ci->m_lock);
	/* Promote S_DEL_ON_CLS to S_DEL_PENDING when close */
	if (ci->m_flags & S_DEL_ON_CLS) {
		ci->m_flags &= ~S_DEL_ON_CLS;
		ci->m_flags |= S_DEL_PENDING;
	}
	up_write(&ci->m_lock);

	if (atomic_dec_and_test(&ci->m_count)) {
		bool do_unlink = false;

		down_write(&ci->m_lock);
		if (ci->m_flags & S_DEL_PENDING) {
			ci->m_flags &= ~S_DEL_PENDING;
			do_unlink = true;
		}
		up_write(&ci->m_lock);

		if (do_unlink)
			ksmbd_vfs_unlink(filp);

		ksmbd_inode_free(ci);
	}
}

static void __ksmbd_remove_durable_fd(struct ksmbd_file *fp)
{
	if (!has_file_id(fp->persistent_id))
		return;

	idr_remove(global_ft.idr, fp->persistent_id);
	/*
	 * Clear persistent_id so a later __ksmbd_close_fd() that runs from a
	 * delayed putter (e.g. when another holder of a reference dropped
	 * the final one) does not re-issue idr_remove() on
	 * an id that idr_alloc_cyclic() may have already handed out to a new
	 * durable handle.
	 */
	fp->persistent_id = KSMBD_NO_FID;
}

static void ksmbd_remove_durable_fd(struct ksmbd_file *fp)
{
	write_lock(&global_ft.lock);
	__ksmbd_remove_durable_fd(fp);
	write_unlock(&global_ft.lock);
	if (waitqueue_active(&dh_wq))
		wake_up(&dh_wq);
}

static void __ksmbd_remove_fd(struct ksmbd_file_table *ft, struct ksmbd_file *fp)
{
	down_write(&fp->f_ci->m_lock);
	list_del_init(&fp->node);
	up_write(&fp->f_ci->m_lock);

	if (!ft || !has_file_id(fp->volatile_id))
		return;

	write_lock(&ft->lock);
	idr_remove(ft->idr, fp->volatile_id);
	write_unlock(&ft->lock);
}

/* file_locks_lock protects both committed locks and pending reservations. */
static bool __ksmbd_file_lock_conflict(struct ksmbd_lock *lock)
{
	struct inode *inode = file_inode(lock->fl->c.flc_file);
	struct ksmbd_lock *cmp;

	hash_for_each_possible(file_locks, cmp, hlist, (unsigned long)inode) {
		if (cmp == lock || file_inode(cmp->fl->c.flc_file) != inode)
			continue;
		if ((cmp->flags & SMB2_LOCKFLAG_SHARED) &&
		    (lock->flags & SMB2_LOCKFLAG_SHARED))
			continue;
		if ((cmp->zero_len && !lock->zero_len &&
		     cmp->start > lock->start && cmp->start <= lock->end) ||
		    (lock->zero_len && !cmp->zero_len &&
		     lock->start > cmp->start && lock->start <= cmp->end) ||
		    (!cmp->zero_len && !lock->zero_len &&
		     cmp->start <= lock->end && lock->start <= cmp->end))
			return true;
	}
	return false;
}

bool ksmbd_file_lock_conflict(struct ksmbd_lock *lock)
{
	bool conflict;

	spin_lock(&file_locks_lock);
	conflict = __ksmbd_file_lock_conflict(lock);
	spin_unlock(&file_locks_lock);
	return conflict;
}

int ksmbd_file_lock_reserve(struct ksmbd_file *fp, struct ksmbd_lock *lock)
{
	int ret = 0;

	spin_lock(&file_locks_lock);
	if (__ksmbd_file_lock_conflict(lock)) {
		ret = -EAGAIN;
	} else {
		/* Reserve the range until the whole LOCK request commits. */
		lock->pending = true;
		hash_add(file_locks, &lock->hlist,
			 (unsigned long)file_inode(fp->filp));
		list_add_tail(&lock->flist, &fp->lock_list);
	}
	spin_unlock(&file_locks_lock);
	return ret;
}

void ksmbd_file_lock_remove(struct ksmbd_lock *lock)
{
	spin_lock(&file_locks_lock);
	if (!hlist_unhashed(&lock->hlist)) {
		hash_del(&lock->hlist);
		list_del_init(&lock->flist);
	}
	spin_unlock(&file_locks_lock);
	wake_up_all(&ksmbd_lock_wait);
}

/* Unlock a large range, including any portion represented by a VFS lock. */
int ksmbd_file_lock_unlock(struct ksmbd_lock *lock)
{
	struct inode *inode = file_inode(lock->fl->c.flc_file);
	struct ksmbd_lock *cmp, *match = NULL;
	int ret = 0;

	spin_lock(&file_locks_lock);
	hash_for_each_possible(file_locks, cmp, hlist, (unsigned long)inode) {
		if (cmp->fl->c.flc_file != lock->fl->c.flc_file ||
		    cmp->start != lock->start || cmp->end != lock->end ||
		    cmp->pending)
			continue;
		if (waitqueue_active(&cmp->fl->c.flc_wait)) /* VFS waiters */
			continue;
		match = cmp;
		if (cmp->flags & SMB2_LOCKFLAG_EXCLUSIVE)
			break;
	}
	if (match)
		match->pending = true;
	spin_unlock(&file_locks_lock);
	if (!match)
		return -ENOENT;

	if (match->vfs_locked)
		ret = vfs_lock_file(lock->fl->c.flc_file, F_SETLK, lock->fl, NULL);
	if (ret) {
		spin_lock(&file_locks_lock);
		match->pending = false;
		spin_unlock(&file_locks_lock);
		return ret;
	}
	ksmbd_file_lock_remove(match);
	if (match->vfs_locked)
		ksmbd_vfs_posix_lock_unblock(match->fl);
	locks_free_lock(match->fl);
	kfree(match);
	return 0;
}

/**
 * ksmbd_file_lock_check() - check conflicts or remove an exact unlock match
 * @lock: unregistered lock from the current request
 *
 * Return: 0 on success, -ENOENT for an unmatched unlock, or -EAGAIN on conflict.
 */
int ksmbd_file_lock_check(struct ksmbd_lock *lock)
{
	struct inode *inode = file_inode(lock->fl->c.flc_file);
	struct ksmbd_lock *cmp, *lock_to_remove = NULL;
	int ret = lock_is_unlock(lock->fl) ? -ENOENT : 0;

	spin_lock(&file_locks_lock);
	hash_for_each_possible(file_locks, cmp, hlist, (unsigned long)inode) {
		if (file_inode(cmp->fl->c.flc_file) != inode)
			continue;

		if (lock_is_unlock(lock->fl)) {
			if (cmp->fl->c.flc_file != lock->fl->c.flc_file ||
			    cmp->start != lock->start || cmp->end != lock->end ||
			    cmp->pending)
				continue;
			if (waitqueue_active(&cmp->fl->c.flc_wait)) /* VFS waiters */
				continue;

			/* Prefer an exclusive lock over matching shared locks. */
			lock_to_remove = cmp;
			if (cmp->flags & SMB2_LOCKFLAG_EXCLUSIVE)
				break;
			continue;
		}

		if (cmp->fl->c.flc_file == lock->fl->c.flc_file) {
			if (lock->flags & SMB2_LOCKFLAG_SHARED)
				continue;
		} else if (cmp->flags & SMB2_LOCKFLAG_SHARED) {
			continue;
		}

		if ((cmp->zero_len && !lock->zero_len &&
		     cmp->start > lock->start && cmp->start <= lock->end) ||
		    (lock->zero_len && !cmp->zero_len &&
		     lock->start > cmp->start && lock->start <= cmp->end) ||
		    (!cmp->zero_len && !lock->zero_len &&
		     cmp->start <= lock->end && lock->start <= cmp->end)) {
			ret = -EAGAIN;
			break;
		}
	}
	if (lock_to_remove) {
		hash_del(&lock_to_remove->hlist);
		list_del_init(&lock_to_remove->flist);
		ret = 0;
	}
	spin_unlock(&file_locks_lock);
	if (lock_to_remove) {
		if (lock_to_remove->vfs_locked)
			ksmbd_vfs_posix_lock_unblock(lock_to_remove->fl);
		locks_free_lock(lock_to_remove->fl);
		kfree(lock_to_remove);
		wake_up_all(&ksmbd_lock_wait);
	}
	return ret;
}

/**
 * ksmbd_file_lock_add() - publish a committed batch independently of its channel
 * @fp: open holding the locks
 * @locks: granted locks awaiting publication
 */
void ksmbd_file_lock_add(struct ksmbd_file *fp, struct list_head *locks)
{
	struct ksmbd_lock *lock, *tmp;

	spin_lock(&file_locks_lock);
	list_for_each_entry_safe(lock, tmp, locks, llist) {
		list_del_init(&lock->llist);
		if (!hlist_unhashed(&lock->hlist)) {
			lock->pending = false;
			continue;
		}
		hash_add(file_locks, &lock->hlist,
			 (unsigned long)file_inode(fp->filp));
		list_add_tail(&lock->flist, &fp->lock_list);
	}
	spin_unlock(&file_locks_lock);
}

static void ksmbd_file_lock_clear(struct ksmbd_file *fp)
{
	struct ksmbd_lock *lock, *tmp;
	LIST_HEAD(dispose);

	spin_lock(&file_locks_lock);
	list_for_each_entry(lock, &fp->lock_list, flist)
		hash_del(&lock->hlist);
	list_splice_init(&fp->lock_list, &dispose);
	spin_unlock(&file_locks_lock);

	list_for_each_entry_safe(lock, tmp, &dispose, flist) {
		list_del_init(&lock->flist);
		if (lock->vfs_locked)
			ksmbd_vfs_posix_lock_unblock(lock->fl);
		locks_free_lock(lock->fl);
		kfree(lock);
	}
	wake_up_all(&ksmbd_lock_wait);
}

static void __ksmbd_close_fd(struct ksmbd_file_table *ft, struct ksmbd_file *fp)
{
	struct file *filp;

	fd_limit_close();
	ksmbd_remove_durable_fd(fp);
	__ksmbd_remove_fd(ft, fp);

	close_id_del_oplock(fp);
	filp = fp->filp;

	/* Remove lookup entries before dropping the file's inode reference. */
	ksmbd_file_lock_clear(fp);
	__ksmbd_inode_close(fp);
	if (!IS_ERR_OR_NULL(filp))
		fput(filp);

	/*
	 * Drop fp's strong connection references.  Durable fps that reached
	 * the scavenger have already had these cleared by session_fd_check().
	 */
	if (fp->conn) {
		atomic_dec(&fp->conn->stats.open_files_count);
		ksmbd_conn_put(fp->conn);
		fp->conn = NULL;
	}
	if (fp->tcon) {
		ksmbd_tree_connect_put(fp->tcon);
		fp->tcon = NULL;
	}

	if (ksmbd_stream_fd(fp))
		kfree(fp->stream.name);
	ksmbd_share_config_put(fp->share_conf);
	kfree(fp->owner.name);

	kmem_cache_free(filp_cache, fp);
}

/**
 * ksmbd_close_disconnected_durable_delete_on_close() - drop a delete-on-close
 *	file kept present only by disconnected durable handles
 * @dentry:	dentry of the file being opened
 *
 * A durable handle opened with delete-on-close is preserved across a
 * disconnect so it can be reclaimed by a durable reconnect.  When a new
 * (non-reconnect) open arrives for the same name instead, the disconnected
 * handle has to give way.  Close such handles so their delete-on-close is
 * applied and the file is removed once the last handle is gone, letting the
 * new open create a fresh file.
 *
 * The caller's inode reference is dropped before closing so that the final
 * close can promote S_DEL_ON_CLS to S_DEL_PENDING and unlink the file.
 *
 * Return:	true if a disconnected durable handle was closed.
 */
bool ksmbd_close_disconnected_durable_delete_on_close(struct dentry *dentry)
{
	struct ksmbd_inode *ci;
	struct ksmbd_file *fp, *tmp;
	LIST_HEAD(dispose);
	bool closed = false;

	ci = ksmbd_inode_lookup_lock(dentry);
	if (!ci)
		return false;

	down_write(&ci->m_lock);
	if (ci->m_flags & (S_DEL_ON_CLS | S_DEL_ON_CLS_STREAM | S_DEL_PENDING)) {
		list_for_each_entry_safe(fp, tmp, &ci->m_fp_list, node) {
			if (fp->conn || !fp->is_durable ||
			    fp->f_state != FP_INITED)
				continue;

			/*
			 * Claim the close before unlinking fp from m_fp_list.
			 * refcount == 1 means only the durable lifetime ref is
			 * left. Add a transient ref so final close can drop both.
			 */
			write_lock(&global_ft.lock);
			if (atomic_read(&fp->refcount) == 1) {
				atomic_inc(&fp->refcount);
				__ksmbd_remove_durable_fd(fp);
				ksmbd_mark_fp_closed(fp);
				list_move_tail(&fp->node, &dispose);
			}
			write_unlock(&global_ft.lock);
		}
	}
	up_write(&ci->m_lock);

	/*
	 * Drop our lookup reference before closing so the last __ksmbd_close_fd()
	 * can drop m_count to zero and unlink the delete-on-close file.  The
	 * collected handles still hold the transient reference taken above, so
	 * ci stays valid until they are closed below.
	 */
	ksmbd_inode_put(ci);

	while (!list_empty(&dispose)) {
		fp = list_first_entry(&dispose, struct ksmbd_file, node);
		list_del_init(&fp->node);
		if (atomic_sub_and_test(2, &fp->refcount)) {
			__ksmbd_close_fd(NULL, fp);
			closed = true;
		}
	}

	return closed;
}

static struct ksmbd_file *ksmbd_fp_get(struct ksmbd_file *fp)
{
	if (fp->f_state != FP_INITED)
		return NULL;

	if (!atomic_inc_not_zero(&fp->refcount))
		return NULL;
	return fp;
}

struct ksmbd_file *ksmbd_file_get(struct ksmbd_file *fp)
{
	return ksmbd_fp_get(fp);
}

static struct ksmbd_file *__ksmbd_lookup_fd(struct ksmbd_file_table *ft,
					    u64 id)
{
	struct ksmbd_file *fp;

	if (!has_file_id(id))
		return NULL;

	read_lock(&ft->lock);
	fp = idr_find(ft->idr, id);
	if (fp)
		fp = ksmbd_fp_get(fp);
	read_unlock(&ft->lock);
	return fp;
}

static void __put_fd_final(struct ksmbd_work *work, struct ksmbd_file *fp)
{
	__ksmbd_close_fd(fp->conn ? &work->sess->file_table : NULL, fp);
}

static void set_close_state_blocked_works(struct ksmbd_file *fp)
{
	struct ksmbd_work *cancel_work;

	spin_lock(&fp->f_lock);
	list_for_each_entry(cancel_work, &fp->blocked_works,
				 fp_entry) {
		if (xchg(&cancel_work->state, KSMBD_WORK_CLOSED) ==
		    KSMBD_WORK_ACTIVE)
			cancel_work->cancel_fn(cancel_work->cancel_argv);
	}
	spin_unlock(&fp->f_lock);
}

void ksmbd_wake_session_blocked_works(struct ksmbd_session *sess)
{
	struct ksmbd_file_table *ft = &sess->file_table;
	struct ksmbd_file *fp;
	unsigned int id;

	read_lock(&ft->lock);
	idr_for_each_entry(ft->idr, fp, id)
		set_close_state_blocked_works(fp);
	read_unlock(&ft->lock);
}

/**
 * ksmbd_unpublish_reopened_fd() - remove a reopened durable handle from the
 *	session file table after its CREATE failed
 * @work:	smb work of the failed CREATE
 * @fp:		durable handle republished by ksmbd_reopen_durable_fd()
 *
 * The reopen publishes @fp in this session's table without taking a reference
 * for the entry, so the CREATE error path's puts need not be the last ones.
 * Another holder of a global-table reference, such as a concurrent reconnect
 * of the same handle, can drop the last one through ksmbd_put_durable_fd(),
 * which frees @fp without touching this table.  Remove the id here, while
 * the caller still holds its references.
 *
 * Every path that removes the id before the final put also clears
 * @fp->volatile_id under ft->lock, so a valid id is still @fp's entry.
 */
void ksmbd_unpublish_reopened_fd(struct ksmbd_work *work, struct ksmbd_file *fp)
{
	struct ksmbd_file_table *ft = &work->sess->file_table;

	write_lock(&ft->lock);
	if (has_file_id(fp->volatile_id)) {
		idr_remove(ft->idr, fp->volatile_id);
		fp->volatile_id = KSMBD_NO_FID;
	}
	write_unlock(&ft->lock);
}

int ksmbd_close_fd(struct ksmbd_work *work, u64 id)
{
	struct ksmbd_file	*fp;
	struct ksmbd_file_table	*ft;
	bool closed = false;

	if (!has_file_id(id))
		return 0;

	ft = &work->sess->file_table;
	write_lock(&ft->lock);
	fp = idr_find(ft->idr, id);
	if (fp) {
		set_close_state_blocked_works(fp);

		if (fp->f_state != FP_INITED)
			fp = NULL;
		else {
			fp->f_state = FP_CLOSED;
			idr_remove(ft->idr, id);
			fp->volatile_id = KSMBD_NO_FID;
			closed = true;
			if (!atomic_dec_and_test(&fp->refcount))
				fp = NULL;
		}
	}
	write_unlock(&ft->lock);

	if (!fp)
		return closed ? 0 : -EINVAL;

	__put_fd_final(work, fp);
	return 0;
}

void ksmbd_fd_put(struct ksmbd_work *work, struct ksmbd_file *fp)
{
	if (!fp)
		return;

	if (!atomic_dec_and_test(&fp->refcount))
		return;
	__put_fd_final(work, fp);
}

static bool __sanity_check(struct ksmbd_tree_connect *tcon, struct ksmbd_file *fp)
{
	if (!fp)
		return false;
	if (fp->tcon != tcon)
		return false;
	return true;
}

struct ksmbd_file *ksmbd_lookup_foreign_fd(struct ksmbd_work *work, u64 id)
{
	return __ksmbd_lookup_fd(&work->sess->file_table, id);
}

struct ksmbd_file *ksmbd_lookup_fd_fast(struct ksmbd_work *work, u64 id)
{
	struct ksmbd_file *fp = __ksmbd_lookup_fd(&work->sess->file_table, id);

	if (__sanity_check(work->tcon, fp))
		return fp;

	ksmbd_fd_put(work, fp);
	return NULL;
}

struct ksmbd_file *ksmbd_lookup_fd_slow(struct ksmbd_work *work, u64 id,
					u64 pid)
{
	struct ksmbd_file *fp;

	if (!has_file_id(id)) {
		id = work->compound_fid;
		pid = work->compound_pfid;
	}

	fp = __ksmbd_lookup_fd(&work->sess->file_table, id);
	if (!__sanity_check(work->tcon, fp)) {
		ksmbd_fd_put(work, fp);
		return NULL;
	}
	if (fp->persistent_id != pid) {
		ksmbd_fd_put(work, fp);
		return NULL;
	}
	return fp;
}

struct ksmbd_file *ksmbd_lookup_global_fd(unsigned long long id)
{
	return __ksmbd_lookup_fd(&global_ft, id);
}

struct ksmbd_file *ksmbd_lookup_durable_fd(unsigned long long id)
{
	struct ksmbd_file *fp, *stale = NULL;

	if (!has_file_id(id))
		return NULL;

	/*
	 * session_fd_check() clears fp->conn and sets the deadline under
	 * global_ft.lock, so check both under the same lock.
	 */
	read_lock(&global_ft.lock);
	fp = idr_find(global_ft.idr, id);
	if (fp)
		fp = ksmbd_fp_get(fp);
	if (fp && (fp->durable_reconnect_disabled ||
		   fp->conn ||
		   (fp->durable_timeout &&
		    time_after64(get_jiffies_64(),
				 fp->durable_scavenger_timeout)))) {
		stale = fp;
		fp = NULL;
	}
	read_unlock(&global_ft.lock);

	if (stale)
		ksmbd_put_durable_fd(stale);

	return fp;
}

void ksmbd_put_durable_fd(struct ksmbd_file *fp)
{
	if (!atomic_dec_and_test(&fp->refcount))
		return;

	__ksmbd_close_fd(NULL, fp);
}

bool ksmbd_has_other_active_fd(struct ksmbd_file *fp)
{
	struct ksmbd_file *lfp;
	struct ksmbd_inode *ci = fp->f_ci;
	bool ret = false;

	down_read(&ci->m_lock);
	list_for_each_entry(lfp, &ci->m_fp_list, node) {
		if (lfp == fp)
			continue;

		if (lfp->f_state == FP_INITED &&
		    (READ_ONCE(lfp->conn) || READ_ONCE(lfp->tcon))) {
			ret = true;
			break;
		}
	}
	up_read(&ci->m_lock);

	return ret;
}

bool ksmbd_app_instance_id_matches(struct ksmbd_work *work,
				   struct ksmbd_file *fp)
{
	bool matches;

	/* Keep the current connection and share alive across the comparison. */
	spin_lock(&fp->f_lock);
	matches = READ_ONCE(fp->f_state) == FP_INITED &&
		  fp->conn && fp->share_conf &&
		  !strcmp(fp->share_conf->name, work->tcon->share_conf->name) &&
		  memcmp(fp->conn->ClientGUID, work->conn->ClientGUID,
			 SMB2_CLIENT_GUID_SIZE);
	spin_unlock(&fp->f_lock);

	return matches;
}

struct ksmbd_file *
ksmbd_lookup_fd_app_instance_id_next(char *app_instance_id, int *cursor)
{
	struct ksmbd_file *fp, *found = NULL;
	int id = *cursor;

	read_lock(&global_ft.lock);
	while ((fp = idr_get_next(global_ft.idr, &id))) {
		*cursor = id + 1;
		if (fp->has_app_instance_id &&
		    !memcmp(fp->app_instance_id, app_instance_id,
			    SMB2_CREATE_GUID_SIZE)) {
			found = ksmbd_fp_get(fp);
			if (found)
				break;
		}
		id++;
	}
	read_unlock(&global_ft.lock);

	return found;
}

int ksmbd_close_fd_app_instance_id(struct ksmbd_work *work,
				 struct ksmbd_file *fp, bool *closed)
{
	struct ksmbd_file_table *ft;
	struct ksmbd_session *sess;
	struct oplock_info *opinfo;
	u64 session_id;
	int n_to_drop = 0;

	*closed = false;
	opinfo = opinfo_get(fp);
	if (!opinfo)
		goto out;

	down_read(&fp->f_ci->m_lock);
	if (!opinfo->conn) {
		up_read(&fp->f_ci->m_lock);
		goto out;
	}
	/*
	 * opinfo->sess is not refcounted, and m_lock does not keep it alive.
	 * The owner can be torn down while we hold only a reference to fp.
	 * Look the owner up by id to take a real reference instead.
	 */
	session_id = opinfo->session_id;
	up_read(&fp->f_ci->m_lock);

	/* destroy_previous_session() takes m_lock under sessions_table_lock. */
	sess = ksmbd_session_lookup_slowpath(session_id);
	if (!sess)
		goto out;

	down_read(&fp->f_ci->m_lock);
	if (opinfo->sess != sess) {
		up_read(&fp->f_ci->m_lock);
		ksmbd_user_session_put(sess);
		goto out;
	}
	ft = &sess->file_table;
	write_lock(&ft->lock);
	/*
	 * The table may already be detached by destroy_previous_session().
	 * A new session could also reuse the old id and address and pass the
	 * check above. Only remove fp if this table still publishes it.
	 */
	if (ft->idr && fp->f_state == FP_INITED &&
	    has_file_id(fp->volatile_id) &&
	    idr_find(ft->idr, fp->volatile_id) == fp &&
	    ksmbd_app_instance_id_matches(work, fp)) {
		idr_remove(ft->idr, fp->volatile_id);
		fp->volatile_id = KSMBD_NO_FID;
		n_to_drop = ksmbd_mark_fp_closed(fp);
	}
	write_unlock(&ft->lock);
	up_read(&fp->f_ci->m_lock);
	ksmbd_user_session_put(sess);
	opinfo_put(opinfo);
	opinfo = NULL;

	if (!n_to_drop)
		goto out;

	down_write(&fp->f_ci->m_lock);
	list_del_init(&fp->node);
	up_write(&fp->f_ci->m_lock);

	*closed = true;
	if (atomic_sub_and_test(n_to_drop, &fp->refcount))
		__ksmbd_close_fd(NULL, fp);
	return 0;

out:
	if (opinfo)
		opinfo_put(opinfo);
	ksmbd_put_durable_fd(fp);
	return 0;
}

int ksmbd_invalidate_durable_fd(unsigned long long id)
{
	struct ksmbd_file *fp;

	fp = ksmbd_lookup_global_fd(id);
	if (!fp)
		return -ENOENT;

	/*
	 * The reconnect lookup and the scavenger read these fields under
	 * global_ft.lock. A 64-bit deadline is not written in one store on
	 * 32-bit systems.
	 */
	write_lock(&global_ft.lock);
	fp->durable_reconnect_disabled = true;

	if (fp->conn) {
		write_unlock(&global_ft.lock);
		ksmbd_put_durable_fd(fp);
		return -ENOENT;
	}

	fp->durable_timeout = 1;
	fp->durable_scavenger_timeout = get_jiffies_64();
	write_unlock(&global_ft.lock);
	ksmbd_put_durable_fd(fp);
	if (waitqueue_active(&dh_wq))
		wake_up(&dh_wq);

	return -ENOENT;
}

struct ksmbd_file *ksmbd_lookup_fd_cguid(char *cguid)
{
	struct ksmbd_file	*fp = NULL;
	unsigned int		id;

	read_lock(&global_ft.lock);
	idr_for_each_entry(global_ft.idr, fp, id) {
		if (!memcmp(fp->create_guid,
			    cguid,
			    SMB2_CREATE_GUID_SIZE)) {
			fp = ksmbd_fp_get(fp);
			break;
		}
	}
	read_unlock(&global_ft.lock);

	return fp;
}

/*
 * Returns whether an open handle of the directory @dir blocks the rename of
 * an entry in it, because the handle has DELETE access or does not share
 * delete. Only the first handle of @dir on the list is checked, and none if
 * that handle is being closed. No reference to the handle is taken, so the
 * check cannot close it and can run under the locks of the rename.
 */
bool ksmbd_dir_blocks_rename(struct dentry *dir)
{
	struct ksmbd_file	*lfp;
	struct ksmbd_inode	*ci;
	struct inode		*inode = d_inode(dir);
	bool			ret = false;

	read_lock(&inode_hash_lock);
	ci = __ksmbd_inode_lookup(dir);
	read_unlock(&inode_hash_lock);
	if (!ci)
		return false;

	down_read(&ci->m_lock);
	list_for_each_entry(lfp, &ci->m_fp_list, node) {
		if (inode != file_inode(lfp->filp))
			continue;
		if (lfp->f_state == FP_INITED && atomic_read(&lfp->refcount))
			ret = (lfp->daccess & FILE_DELETE_LE) ||
			      (!lfp->attrib_only &&
			       !(lfp->saccess & FILE_SHARE_DELETE_LE));
		break;
	}
	up_read(&ci->m_lock);
	ksmbd_inode_put(ci);
	return ret;
}

bool ksmbd_has_other_nonposix_open(struct dentry *dentry)
{
	struct ksmbd_file *fp;
	struct inode *inode = d_inode(dentry);
	unsigned int id;
	bool ret = false;

	if (!inode)
		return false;

	read_lock(&global_ft.lock);
	idr_for_each_entry(global_ft.idr, fp, id) {
		if (READ_ONCE(fp->f_state) != FP_INITED)
			continue;
		if (inode != file_inode(fp->filp))
			continue;
		if (fp->is_posix_ctxt)
			continue;

		ret = true;
		break;
	}
	read_unlock(&global_ft.lock);

	return ret;
}

bool ksmbd_has_nonposix_open_child(struct ksmbd_file *old_fp)
{
	struct dentry *dentry = old_fp->filp->f_path.dentry;
	struct ksmbd_file *fp;
	unsigned int id;
	bool ret = false;

	read_lock(&global_ft.lock);
	idr_for_each_entry(global_ft.idr, fp, id) {
		struct dentry *fp_dentry = fp->filp->f_path.dentry;

		if (fp->f_state != FP_INITED)
			continue;
		if (fp_dentry == dentry)
			continue;
		if (old_fp->is_posix_ctxt && fp->is_posix_ctxt)
			continue;
		if (is_subdir(fp_dentry, dentry)) {
			ret = true;
			break;
		}
	}
	read_unlock(&global_ft.lock);

	return ret;
}

#define OPEN_ID_TYPE_VOLATILE_ID	(0)
#define OPEN_ID_TYPE_PERSISTENT_ID	(1)

static void __open_id_set(struct ksmbd_file *fp, u64 id, int type)
{
	if (type == OPEN_ID_TYPE_VOLATILE_ID)
		fp->volatile_id = id;
	if (type == OPEN_ID_TYPE_PERSISTENT_ID)
		fp->persistent_id = id;
}

static int __open_id(struct ksmbd_file_table *ft, struct ksmbd_file *fp,
		     int type)
{
	u64			id = 0;
	int			ret;

	idr_preload(KSMBD_DEFAULT_GFP);
	write_lock(&ft->lock);
	ret = idr_alloc_cyclic(ft->idr, fp, KSMBD_START_FID, INT_MAX - 1,
			       GFP_NOWAIT);
	if (ret >= 0) {
		id = ret;
		ret = 0;
	} else {
		id = KSMBD_NO_FID;
	}

	__open_id_set(fp, id, type);
	write_unlock(&ft->lock);
	idr_preload_end();
	return ret;
}

unsigned int ksmbd_open_durable_fd(struct ksmbd_file *fp)
{
	__open_id(&global_ft, fp, OPEN_ID_TYPE_PERSISTENT_ID);
	return fp->persistent_id;
}

struct ksmbd_file *ksmbd_open_fd(struct ksmbd_work *work, struct file *filp)
{
	struct ksmbd_file *fp;
	int ret;

	/* Durable reconnects reuse the slot held for the lifetime of fp. */
	if (fd_limit_depleted())
		return ERR_PTR(-EMFILE);

	fp = kmem_cache_zalloc(filp_cache, KSMBD_DEFAULT_GFP);
	if (!fp) {
		pr_err("Failed to allocate memory\n");
		ret = -ENOMEM;
		goto err_fd_limit;
	}

	INIT_LIST_HEAD(&fp->blocked_works);
	INIT_LIST_HEAD(&fp->node);
	INIT_LIST_HEAD(&fp->lock_list);
	spin_lock_init(&fp->f_lock);
	mutex_init(&fp->readdir_lock);
	atomic_set(&fp->refcount, 1);

	fp->filp		= filp;
	/*
	 * fp owns strong references on fp->conn and fp->tcon for as long as
	 * they are non-NULL.  Paired with the puts in session_fd_check()
	 * (durable preserve), in __ksmbd_close_fd() (final close), and on the
	 * error paths below.
	 */
	fp->conn		= ksmbd_conn_get(work->conn);
	fp->tcon		= ksmbd_tree_connect_get(work->tcon);
	fp->share_conf		= work->tcon->share_conf;
	atomic_inc(&fp->share_conf->refcount);
	fp->volatile_id		= KSMBD_NO_FID;
	fp->persistent_id	= KSMBD_NO_FID;
	fp->f_state		= FP_NEW;
	fp->f_ci		= ksmbd_inode_get(fp);

	if (!fp->f_ci) {
		ret = -ENOMEM;
		goto err_out;
	}

	down_read(&work->sess->tree_conns_lock);
	if (work->tcon->t_state == TREE_CONNECTED)
		ret = __open_id(&work->sess->file_table, fp,
				OPEN_ID_TYPE_VOLATILE_ID);
	else
		ret = -ENOTCONN;
	up_read(&work->sess->tree_conns_lock);
	if (ret) {
		ksmbd_inode_put(fp->f_ci);
		goto err_out;
	}

	atomic_inc(&work->conn->stats.open_files_count);
	return fp;

err_out:
	/* fp->conn and fp->tcon were refcounted before every branch here. */
	ksmbd_tree_connect_put(fp->tcon);
	ksmbd_conn_put(fp->conn);
	ksmbd_share_config_put(fp->share_conf);
	kmem_cache_free(filp_cache, fp);
err_fd_limit:
	fd_limit_close();
	return ERR_PTR(ret);
}

/**
 * ksmbd_update_fstate() - update an fp state under the file-table lock
 * @ft: file table that publishes @fp's volatile id
 * @fp: file pointer to update
 * @state: new state
 *
 * Return: 0 on success.  The FP_NEW -> FP_INITED transition is special:
 * -ENOENT if teardown already unpublished @fp by advancing the state or
 * clearing the volatile id.  On success it also takes a reference for the
 * opening request, which must be released with ksmbd_fd_put().  Other state
 * updates preserve the historical fire-and-forget behavior.
 */
int ksmbd_update_fstate(struct ksmbd_file_table *ft, struct ksmbd_file *fp,
			unsigned int state)
{
	int ret;

	if (!fp)
		return -ENOENT;

	write_lock(&ft->lock);
	if (state == FP_INITED &&
	    (fp->f_state != FP_NEW || !has_file_id(fp->volatile_id))) {
		ret = -ENOENT;
	} else {
		fp->f_state = state;
		if (state == FP_INITED)
			atomic_inc(&fp->refcount);
		ret = 0;
	}
	write_unlock(&ft->lock);

	return ret;
}

/*
 * ksmbd_mark_fp_closed() - mark fp closed under ft->lock and return how many
 * refs the teardown path owns.
 *
 * FP_INITED has a normal idr-owned reference, so teardown owns both that
 * reference and the transient lookup reference.  FP_NEW is still owned by the
 * in-flight opener/reopener, which will drop the original reference after
 * ksmbd_update_fstate(..., FP_INITED) observes the cleared volatile id.
 * FP_CLOSED on entry means an earlier ksmbd_close_fd() already consumed the
 * idr-owned ref.
 */
static int ksmbd_mark_fp_closed(struct ksmbd_file *fp)
{
	if (fp->f_state == FP_INITED) {
		set_close_state_blocked_works(fp);
		fp->f_state = FP_CLOSED;
		return 2;
	}

	return 1;
}

static void
__close_file_table_ids(struct ksmbd_session *sess,
		       struct ksmbd_tree_connect *tcon,
		       bool (*skip)(struct ksmbd_tree_connect *tcon,
				    struct ksmbd_file *fp,
				    struct ksmbd_user *user),
		       bool skip_preserves_fp)
{
	struct ksmbd_file_table *ft = &sess->file_table;
	struct ksmbd_file *fp;
	unsigned int id = 0;

	while (1) {
		int n_to_drop;

		write_lock(&ft->lock);
		fp = idr_get_next(ft->idr, &id);
		if (!fp) {
			write_unlock(&ft->lock);
			break;
		}
		if (!atomic_inc_not_zero(&fp->refcount)) {
			id++;
			write_unlock(&ft->lock);
			continue;
		}

		if (skip_preserves_fp) {
			/*
			 * Session teardown: skip() is session_fd_check(),
			 * which may sleep and mutates fp->conn / fp->tcon /
			 * fp->volatile_id when it chooses to preserve fp
			 * for durable reconnect.  Unpublish fp from the
			 * session idr here, under ft->lock, so that
			 * __ksmbd_lookup_fd() through this session cannot
			 * grant a new ksmbd_fp_get() reference to an fp
			 * whose fields are about to be rewritten outside
			 * the lock.  Durable reconnect still reaches fp via
			 * global_ft.
			 */
			idr_remove(ft->idr, id);
			fp->durable_volatile_id = fp->volatile_id;
			fp->volatile_id = KSMBD_NO_FID;
			write_unlock(&ft->lock);

			if (skip(tcon, fp, sess->user)) {
				/*
				 * session_fd_check() has converted fp to
				 * durable-preserve state and cleared its
				 * per-conn fields.  fp is already unpublished
				 * above; the original idr-owned ref keeps it
				 * alive for the durable scavenger.  Drop only
				 * the transient ref.  atomic_dec() is safe --
				 * atomic_inc_not_zero() succeeded on a
				 * positive value and we added one more, so
				 * refcount cannot be zero here.
				 */
				atomic_dec(&fp->refcount);
				id++;
				continue;
			}

			/*
			 * Keep the close-state decision under the same lock
			 * observed by ksmbd_update_fstate(), which is how an
			 * in-flight FP_NEW opener learns that teardown has
			 * cleared its volatile id.
			 */
			write_lock(&ft->lock);
			n_to_drop = ksmbd_mark_fp_closed(fp);
			write_unlock(&ft->lock);
		} else {
			/*
			 * Tree teardown: skip() is tree_conn_fd_check(), a
			 * cheap pointer compare that doesn't sleep and has
			 * no side effects, so keep the skip decision plus
			 * the unpublish-and-mark-closed sequence atomic
			 * under ft->lock.  fps belonging to other tree
			 * connects (skip() == true) stay fully published in
			 * the session idr with no lock window.
			 */
			if (skip(tcon, fp, sess->user)) {
				atomic_dec(&fp->refcount);
				write_unlock(&ft->lock);
				id++;
				continue;
			}
			idr_remove(ft->idr, id);
			fp->volatile_id = KSMBD_NO_FID;
			n_to_drop = ksmbd_mark_fp_closed(fp);
			write_unlock(&ft->lock);
		}

		/*
		 * Stop inode walkers from finding the open after close is committed.
		 * Final close also unlinks fp if a global lookup owns the last put.
		 */
		down_write(&fp->f_ci->m_lock);
		list_del_init(&fp->node);
		up_write(&fp->f_ci->m_lock);

		/*
		 * Drop the references this iteration owns:
		 *
		 *   n_to_drop == 2: we observed FP_INITED and committed
		 *     the FP_CLOSED transition ourselves, so we own the
		 *     transient (+1) and the still-intact idr-owned ref.
		 *
		 *   n_to_drop == 1: either a prior ksmbd_close_fd()
		 *     already consumed the idr-owned ref, or fp was still
		 *     FP_NEW and the in-flight opener/reopener must keep
		 *     the original reference until ksmbd_update_fstate()
		 *     observes the cleared volatile id.
		 *
		 * The final close accounts the open against fp->conn,
		 * including when an in-flight user drops the last reference.
		 */
		if (atomic_sub_and_test(n_to_drop, &fp->refcount))
			__ksmbd_close_fd(NULL, fp);
		id++;
	}
}

static inline bool is_reconnectable(struct ksmbd_file *fp)
{
	struct oplock_info *opinfo = opinfo_get(fp);
	bool reconn = false;

	if (!opinfo)
		return false;

	if (opinfo->op_state != OPLOCK_STATE_NONE) {
		opinfo_put(opinfo);
		return false;
	}

	if (fp->is_resilient || fp->is_persistent)
		reconn = true;
	else if (fp->is_durable && opinfo->is_lease &&
		 opinfo->o_lease->state & SMB2_LEASE_HANDLE_CACHING_LE)
		reconn = true;

	else if (fp->is_durable && opinfo->level == SMB2_OPLOCK_LEVEL_BATCH)
		reconn = true;

	opinfo_put(opinfo);
	return reconn;
}

static bool tree_conn_fd_check(struct ksmbd_tree_connect *tcon,
			       struct ksmbd_file *fp,
			       struct ksmbd_user *user)
{
	return fp->tcon != tcon;
}

/* How soon the scavenger looks again at an expired handle that is held */
#define DURABLE_SCAVENGER_RETRY_MS	1000

/*
 * Called when the scavenger is about to stop. Return true when a disconnect
 * found the scavenger running since its last pass. That disconnect did not
 * start a new scavenger, so this scavenger runs another pass for the handle
 * that the disconnect left. Otherwise mark the scavenger stopped and return
 * false.
 *
 * A disconnect takes durable_scavenger_lock too. A disconnect before this
 * check has set durable_scavenger_launched, which this check sees. A
 * disconnect after this check finds the scavenger stopped and starts a new
 * one.
 */
static bool ksmbd_durable_scavenger_rerun(void)
{
	bool rerun;

	mutex_lock(&durable_scavenger_lock);
	rerun = durable_scavenger_running && durable_scavenger_launched &&
		!kthread_should_stop();
	durable_scavenger_launched = false;
	if (!rerun)
		durable_scavenger_running = false;
	mutex_unlock(&durable_scavenger_lock);
	return rerun;
}

static bool ksmbd_durable_scavenger_alive(void)
{
	if (!durable_scavenger_running)
		return false;

	if (kthread_should_stop())
		return false;

	if (idr_is_empty(global_ft.idr))
		return false;

	return true;
}

static void ksmbd_scavenger_dispose_dh(struct ksmbd_file *fp)
{
	/*
	 * Durable-preserved fp can remain linked on f_ci->m_fp_list for
	 * share-mode checks.  Unlink it before final close; fp->node is not
	 * available as a scavenger-private list node because re-adding it to
	 * another list corrupts m_fp_list.
	 */
	down_write(&fp->f_ci->m_lock);
	list_del_init(&fp->node);
	up_write(&fp->f_ci->m_lock);

	/*
	 * Drop both the durable lifetime reference and the transient reference
	 * taken by the scavenger under global_ft.lock.  If another holder
	 * took a reference to fp before the unlink above, that holder owns
	 * the final close via
	 * ksmbd_fd_put() -> __ksmbd_close_fd().  Otherwise the scavenger is
	 * the last putter and finalises fp here.
	 */
	if (atomic_sub_and_test(2, &fp->refcount))
		__ksmbd_close_fd(NULL, fp);
}

static int ksmbd_durable_scavenger(void *dummy)
{
	struct ksmbd_file *fp = NULL;
	struct ksmbd_file *expired_fp;
	unsigned int id;
	unsigned int min_timeout = 1;
	bool found_fp_timeout;
	unsigned long remaining_jiffies;

	__module_get(THIS_MODULE);

	set_freezable();
again:
	while (ksmbd_durable_scavenger_alive()) {
		if (try_to_freeze())
			continue;

		remaining_jiffies = wait_event_interruptible_timeout(dh_wq,
				   ksmbd_durable_scavenger_alive() == false ||
				   READ_ONCE(durable_scavenger_launched),
				   __msecs_to_jiffies(min_timeout));
		if ((long)remaining_jiffies > 0)
			min_timeout = jiffies_to_msecs(remaining_jiffies);
		else
			min_timeout = DURABLE_HANDLE_MAX_TIMEOUT;

		/*
		 * Clear durable_scavenger_launched before the pass. The pass
		 * scans every handle in the table, so the pass covers the
		 * disconnects that set the flag so far. A disconnect on another
		 * thread can set the flag again while the pass runs, in
		 * ksmbd_launch_ksmbd_durable_scavenger(), and the handle of
		 * that disconnect may come too late for the pass. If the
		 * scavenger goes on, the wait at the top of this loop sees the
		 * flag in its condition and ends at once. If the scavenger is
		 * about to stop, ksmbd_durable_scavenger_rerun() sees the flag,
		 * and the scavenger runs another pass instead of stopping.
		 * Without the clear, that wait would end at once every time.
		 */
		mutex_lock(&durable_scavenger_lock);
		durable_scavenger_launched = false;
		mutex_unlock(&durable_scavenger_lock);

		do {
			expired_fp = NULL;
			found_fp_timeout = false;

			write_lock(&global_ft.lock);
			idr_for_each_entry(global_ft.idr, fp, id) {
				unsigned long durable_timeout;
				u64 now;

				if (!fp->durable_timeout || fp->conn)
					continue;

				/*
				 * A disconnected handle that a lookup holds
				 * still waits for its timeout. Count it, so
				 * that the scavenger does not stop and leave
				 * it behind.
				 */
				found_fp_timeout = true;
				now = get_jiffies_64();
				if (time_after_eq64(now,
						    fp->durable_scavenger_timeout) &&
				    atomic_read(&fp->refcount) == 1) {
					__ksmbd_remove_durable_fd(fp);
					/*
					 * Take a transient reference so fp
					 * cannot be freed by another holder
					 * that found it through
					 * f_ci->m_fp_list while we
					 * drop global_ft.lock and reach the
					 * m_fp_list unlink in
					 * ksmbd_scavenger_dispose_dh().
					 */
					atomic_inc(&fp->refcount);
					expired_fp = fp;
					break;
				}

				if (time_after_eq64(now,
						    fp->durable_scavenger_timeout))
					durable_timeout = DURABLE_SCAVENGER_RETRY_MS;
				else
					durable_timeout =
						jiffies64_to_msecs(fp->durable_scavenger_timeout -
								   now);

				if (min_timeout > durable_timeout)
					min_timeout = durable_timeout;
			}
			write_unlock(&global_ft.lock);

			if (expired_fp)
				ksmbd_scavenger_dispose_dh(expired_fp);
		} while (expired_fp);

		if (found_fp_timeout == false)
			break;
	}

	if (ksmbd_durable_scavenger_rerun()) {
		min_timeout = 1;
		goto again;
	}

	module_put(THIS_MODULE);

	return 0;
}

void ksmbd_launch_ksmbd_durable_scavenger(void)
{
	if (!(server_conf.flags & KSMBD_GLOBAL_FLAG_DURABLE_HANDLE))
		return;

	mutex_lock(&durable_scavenger_lock);
	if (durable_scavenger_running == true) {
		durable_scavenger_launched = true;
		wake_up(&dh_wq);
		mutex_unlock(&durable_scavenger_lock);
		return;
	}

	durable_scavenger_running = true;

	server_conf.dh_task = kthread_run(ksmbd_durable_scavenger,
				     (void *)NULL, "ksmbd-durable-scavenger");
	if (IS_ERR(server_conf.dh_task)) {
		pr_err("cannot start conn thread, err : %ld\n",
		       PTR_ERR(server_conf.dh_task));
		server_conf.dh_task = NULL;
		durable_scavenger_running = false;
	}
	mutex_unlock(&durable_scavenger_lock);
}

void ksmbd_stop_durable_scavenger(void)
{
	if (!(server_conf.flags & KSMBD_GLOBAL_FLAG_DURABLE_HANDLE))
		return;

	mutex_lock(&durable_scavenger_lock);
	if (!durable_scavenger_running) {
		mutex_unlock(&durable_scavenger_lock);
		return;
	}

	durable_scavenger_running = false;
	if (waitqueue_active(&dh_wq))
		wake_up(&dh_wq);
	mutex_unlock(&durable_scavenger_lock);
	kthread_stop(server_conf.dh_task);
}

/*
 * ksmbd_vfs_set_durable_owner - Store owner info for durable replay/reconnect
 * @fp: ksmbd file pointer to store owner info
 * @user: user pointer to copy from
 *
 * This function binds the current user's identity to the file handle
 * to satisfy MS-SMB2 Step 8 (SecurityContext matching) during reconnect.
 *
 * Return: 0 on success, or negative error code on failure
 */
int ksmbd_vfs_set_durable_owner(struct ksmbd_file *fp,
				struct ksmbd_user *user)
{
	char *name, *old_name;

	if (!user)
		return -EINVAL;

	/* Duplicate the user name to ensure identity persistence */
	name = kstrdup(user->name, GFP_KERNEL);
	if (!name)
		return -ENOMEM;

	spin_lock(&fp->f_lock);
	old_name = fp->owner.name;
	fp->owner.uid = user->uid;
	fp->owner.gid = user->gid;
	fp->owner.name = name;
	spin_unlock(&fp->f_lock);
	kfree(old_name);

	return 0;
}

/**
 * ksmbd_vfs_compare_durable_owner - Verify if the requester is original owner
 * @fp: existing ksmbd file pointer
 * @user: user pointer of the reconnect requester
 *
 * Compares the UID, GID, and name of the current requester against the
 * original owner stored in the file handle.
 *
 * Return: true if the user matches, false otherwise
 */
bool ksmbd_vfs_compare_durable_owner(struct ksmbd_file *fp,
		struct ksmbd_user *user)
{
	bool ret = false;

	if (!user)
		return false;

	spin_lock(&fp->f_lock);
	if (!fp->owner.name)
		goto out;

	/* Check if the UID and GID match first (fast path) */
	if (fp->owner.uid != user->uid || fp->owner.gid != user->gid)
		goto out;

	/* Validate the account name to ensure the same SecurityContext */
	ret = (strcmp(fp->owner.name, user->name) == 0);
out:
	spin_unlock(&fp->f_lock);
	return ret;
}

static bool session_fd_check(struct ksmbd_tree_connect *tcon,
			     struct ksmbd_file *fp, struct ksmbd_user *user)
{
	struct ksmbd_inode *ci;
	struct oplock_info *op;
	struct ksmbd_conn *conn;
	struct ksmbd_tree_connect *tree_conn;

	if (!is_reconnectable(fp))
		return false;

	if (fp->f_state != FP_INITED)
		return false;

	if (WARN_ON_ONCE(!fp->conn))
		return false;

	if (ksmbd_vfs_set_durable_owner(fp, user))
		return false;

	/*
	 * fp owns a strong reference on fp->conn (taken in ksmbd_open_fd()
	 * / ksmbd_reopen_durable_fd()), so conn stays valid for the whole
	 * body of this function regardless of any op->conn puts below.
	 */
	ci = fp->f_ci;
	down_write(&ci->m_lock);
	conn = fp->conn;
	tree_conn = fp->tcon;
	list_for_each_entry_rcu(op, &ci->m_op_list, op_entry,
				lockdep_is_held(&ci->m_lock)) {
		if (op->o_fp != fp)
			continue;
		ksmbd_conn_put(op->conn);
		op->conn = NULL;
		op->sess = NULL;
		op->session_id = 0;
	}
	write_lock(&global_ft.lock);
	spin_lock(&fp->f_lock);
	fp->conn = NULL;
	fp->tcon = NULL;
	fp->volatile_id = KSMBD_NO_FID;
	spin_unlock(&fp->f_lock);

	if (fp->durable_timeout)
		fp->durable_scavenger_timeout =
			get_jiffies_64() + msecs_to_jiffies(fp->durable_timeout);
	atomic_dec(&conn->stats.open_files_count);
	write_unlock(&global_ft.lock);
	up_write(&ci->m_lock);

	/* Drop fp's own reference on conn. */
	ksmbd_conn_put(conn);
	ksmbd_tree_connect_put(tree_conn);
	return true;
}

void ksmbd_close_tree_conn_fds(struct ksmbd_work *work)
{
	__close_file_table_ids(work->sess, work->tcon, tree_conn_fd_check, false);
}

void ksmbd_close_session_fds(struct ksmbd_work *work)
{
	__close_file_table_ids(work->sess, work->tcon, session_fd_check, true);
}

int ksmbd_init_global_file_table(void)
{
	static struct lock_class_key global_ft_lock_key;
	int ret;

	INIT_DELAYED_WORK(&oplock_break_timer_work, ksmbd_oplock_break_timer);
	oplock_break_timer_pending = false;
	if (create_proc_files())
		pr_warn("Unable to create files procfs entry\n");
	ret = ksmbd_init_file_table(&global_ft);
	if (ret)
		return ret;

	/*
	 * global_ft.lock may be taken while a session file table lock is
	 * held, never the other way around.
	 */
	lockdep_set_class(&global_ft.lock, &global_ft_lock_key);
	return 0;
}

void ksmbd_free_global_file_table(void)
{
	struct ksmbd_file	*fp = NULL;
	unsigned int		id;

	cancel_delayed_work_sync(&oplock_break_timer_work);

	idr_for_each_entry(global_ft.idr, fp, id) {
		ksmbd_remove_durable_fd(fp);
		__ksmbd_close_fd(NULL, fp);
	}

	idr_destroy(global_ft.idr);
	kfree(global_ft.idr);
}

int ksmbd_validate_name_reconnect(struct ksmbd_share_config *share,
				  struct ksmbd_file *fp, char *name)
{
	const char *share_path = share->real_path;
	size_t share_path_sz = share->real_path_sz;
	char *pathname, *ab_pathname;
	int ret = 0;

	pathname = kmalloc(PATH_MAX, KSMBD_DEFAULT_GFP);
	if (!pathname)
		return -EACCES;

	ab_pathname = d_path(&fp->filp->f_path, pathname, PATH_MAX);
	if (IS_ERR(ab_pathname)) {
		kfree(pathname);
		return -EACCES;
	}

	if (name) {
		size_t len = strlen(ab_pathname);

		if (len == share_path_sz && !strncmp(ab_pathname, share_path, len)) {
			/* the durable fp is the share root itself */
			if (name[0])
				ret = -EINVAL;
		} else if (share_path_sz == 1 && share_path[0] == '/') {
			if (ab_pathname[0] != '/' ||
			    strcmp(ab_pathname + 1, name))
				ret = -EINVAL;
		} else if (len <= share_path_sz ||
			   strncmp(ab_pathname, share_path, share_path_sz) ||
			   ab_pathname[share_path_sz] != '/' ||
			   strcmp(&ab_pathname[share_path_sz + 1], name)) {
			ret = -EINVAL;
		}
		if (ret)
			ksmbd_debug(SMB, "invalid name reconnect %s\n", name);
	}

	kfree(pathname);

	return ret;
}

int ksmbd_reopen_durable_fd(struct ksmbd_work *work, struct ksmbd_file *fp)
{
	struct ksmbd_inode *ci = fp->f_ci;
	struct oplock_info *op;
	struct ksmbd_conn *conn = work->conn;
	struct ksmbd_share_config *old_share;
	unsigned int old_f_state;
	int ret = -EBADF;

	down_write(&ci->m_lock);
	write_lock(&global_ft.lock);
	if ((!fp->is_durable && !fp->is_persistent) || fp->conn || fp->tcon ||
	    fp->f_state != FP_INITED) {
		write_unlock(&global_ft.lock);
		pr_err("Invalid durable fd [%p:%p]\n", fp->conn, fp->tcon);
		goto out;
	}

	if (has_file_id(fp->volatile_id)) {
		write_unlock(&global_ft.lock);
		pr_err("Still in use durable fd: %llu\n", fp->volatile_id);
		goto out;
	}

	/*
	 * Initialize fp's connection binding before publishing fp into the
	 * session's file table.  If __open_id() is ordered first, a
	 * concurrent teardown that iterates the table can observe a valid
	 * volatile_id with fp->conn == NULL and preserve a
	 * partially-initialized fp.  fp owns a strong reference on the new
	 * conn (see ksmbd_open_fd()); undo it on __open_id() failure.  Serialize
	 * publication with tree disconnect just as ksmbd_open_fd() does.
	 */
	spin_lock(&fp->f_lock);
	old_f_state = fp->f_state;
	fp->f_state = FP_NEW;
	old_share = fp->share_conf;
	fp->share_conf = work->tcon->share_conf;
	atomic_inc(&fp->share_conf->refcount);
	fp->conn = ksmbd_conn_get(conn);
	fp->tcon = ksmbd_tree_connect_get(work->tcon);
	spin_unlock(&fp->f_lock);
	atomic_inc(&conn->stats.open_files_count);
	write_unlock(&global_ft.lock);

	down_read(&work->sess->tree_conns_lock);
	if (work->tcon->t_state == TREE_CONNECTED)
		ret = __open_id(&work->sess->file_table, fp,
				OPEN_ID_TYPE_VOLATILE_ID);
	else
		ret = -ENOTCONN;
	up_read(&work->sess->tree_conns_lock);
	if (ret) {
		write_lock(&global_ft.lock);
		spin_lock(&fp->f_lock);
		fp->conn = NULL;
		fp->tcon = NULL;
		fp->share_conf = old_share;
		fp->f_state = old_f_state;
		spin_unlock(&fp->f_lock);
		atomic_dec(&conn->stats.open_files_count);
		write_unlock(&global_ft.lock);
		ksmbd_conn_put(conn);
		ksmbd_tree_connect_put(work->tcon);
		ksmbd_share_config_put(work->tcon->share_conf);
		if (ret != -ENOTCONN)
			ret = -EBADF;
		goto out;
	}

	list_for_each_entry_rcu(op, &ci->m_op_list, op_entry,
				lockdep_is_held(&ci->m_lock)) {
		if (op->conn || op->o_fp != fp)
			continue;
		op->conn = ksmbd_conn_get(fp->conn);
		op->sess = work->sess;
		op->session_id = work->sess->id;
	}

	spin_lock(&fp->f_lock);
	fp->owner.uid = fp->owner.gid = 0;
	kfree(fp->owner.name);
	fp->owner.name = NULL;
	spin_unlock(&fp->f_lock);
	ksmbd_share_config_put(old_share);

	ret = 0;
out:
	up_write(&ci->m_lock);
	return ret;
}

/**
 * ksmbd_rebind_replay_fd() - bind a completed replay to a surviving channel
 * @work: replay request, with a referenced session
 * @fp: referenced open whose owner and lease key have been checked
 *
 * Return: 0 on success, -ENOEXEC for another session, or -EBADF for a closed open.
 */
int ksmbd_rebind_replay_fd(struct ksmbd_work *work, struct ksmbd_file *fp)
{
	struct ksmbd_file_table *ft = &work->sess->file_table;
	struct ksmbd_inode *ci = fp->f_ci;
	struct ksmbd_conn *old_conn = NULL;
	struct oplock_info *op;
	int ret = 0;

	/* CLOSE unpublishes under ft->lock. Detach takes m_lock afterward. */
	down_write(&ci->m_lock);
	read_lock(&ft->lock);
	if (fp->f_state != FP_INITED) {
		ret = -EBADF;
		goto out;
	}
	/* Detached durable opens follow the existing reconnect path. */
	if (!fp->conn)
		goto out;
	if (!has_file_id(fp->volatile_id)) {
		ret = -EBADF;
		goto out;
	}
	if (idr_find(ft->idr, fp->volatile_id) != fp) {
		ret = -ENOEXEC;
		goto out;
	}
	if (fp->conn == work->conn ||
	    (!ksmbd_conn_exiting(fp->conn) && !ksmbd_conn_releasing(fp->conn)))
		goto out;

	write_lock(&global_ft.lock);
	spin_lock(&fp->f_lock);
	old_conn = fp->conn;
	fp->conn = ksmbd_conn_get(work->conn);
	spin_unlock(&fp->f_lock);
	atomic_inc(&fp->conn->stats.open_files_count);
	atomic_dec(&old_conn->stats.open_files_count);
	write_unlock(&global_ft.lock);

	list_for_each_entry_rcu(op, &ci->m_op_list, op_entry,
				lockdep_is_held(&ci->m_lock)) {
		struct ksmbd_conn *conn;

		if (op->o_fp != fp)
			continue;
		conn = op->conn;
		op->conn = ksmbd_conn_get(fp->conn);
		op->sess = work->sess;
		op->session_id = work->sess->id;
		ksmbd_conn_put(conn);
	}
out:
	read_unlock(&ft->lock);
	up_write(&ci->m_lock);
	ksmbd_conn_put(old_conn);
	return ret;
}

int ksmbd_init_file_table(struct ksmbd_file_table *ft)
{
	ft->idr = kzalloc_obj(struct idr, KSMBD_DEFAULT_GFP);
	if (!ft->idr)
		return -ENOMEM;

	idr_init(ft->idr);
	rwlock_init(&ft->lock);
	return 0;
}

void ksmbd_destroy_file_table(struct ksmbd_session *sess)
{
	struct ksmbd_file_table *ft = &sess->file_table;
	struct idr *idr;

	if (!ft->idr)
		return;

	__close_file_table_ids(sess, NULL, session_fd_check, true);
	/* Stop procfs readers before freeing the detached file table. */
	write_lock(&ft->lock);
	idr = ft->idr;
	ft->idr = NULL;
	write_unlock(&ft->lock);
	idr_destroy(idr);
	kfree(idr);
}

int ksmbd_init_file_cache(void)
{
	filp_cache = kmem_cache_create("ksmbd_file_cache",
				       sizeof(struct ksmbd_file), 0,
				       SLAB_HWCACHE_ALIGN, NULL);
	if (!filp_cache)
		goto out;

	init_waitqueue_head(&dh_wq);

	return 0;

out:
	pr_err("failed to allocate file cache\n");
	return -ENOMEM;
}

void ksmbd_exit_file_cache(void)
{
	kmem_cache_destroy(filp_cache);
}
