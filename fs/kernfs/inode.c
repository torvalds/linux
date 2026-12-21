// SPDX-License-Identifier: GPL-2.0-only
/*
 * fs/kernfs/inode.c - kernfs inode implementation
 *
 * Copyright (c) 2001-3 Patrick Mochel
 * Copyright (c) 2007 SUSE Linux Products GmbH
 * Copyright (c) 2007, 2013 Tejun Heo <tj@kernel.org>
 */

#include <linux/pagemap.h>
#include <linux/backing-dev.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/xattr.h>
#include <linux/security.h>

#include "kernfs-internal.h"

static const struct inode_operations kernfs_iops = {
	.permission	= kernfs_iop_permission,
	.setattr	= kernfs_iop_setattr,
	.getattr	= kernfs_iop_getattr,
	.listxattr	= kernfs_iop_listxattr,
};

/* Copy the times of @attrs.  Writers hold ia_time_lock. */
static void kernfs_iattrs_get_times(struct kernfs_iattrs *attrs,
				    struct timespec64 *atime,
				    struct timespec64 *mtime,
				    struct timespec64 *ctime)
{
	unsigned int seq;

	do {
		seq = read_seqbegin(&attrs->ia_time_lock);
		*atime = attrs->ia_atime;
		*mtime = attrs->ia_mtime;
		*ctime = attrs->ia_ctime;
	} while (read_seqretry(&attrs->ia_time_lock, seq));
}

static struct kernfs_iattrs *__kernfs_iattrs(struct kernfs_node *kn, bool alloc)
{
	struct kernfs_iattrs *ret __free(kfree) = NULL;
	struct kernfs_iattrs *attr;

	attr = READ_ONCE(kn->iattr);
	if (attr || !alloc)
		return attr;

	ret = kmem_cache_zalloc(kernfs_iattrs_cache, GFP_KERNEL);
	if (!ret)
		return NULL;

	INIT_LIST_HEAD_RCU(&ret->xattrs);
	/* assign default attributes */
	ret->ia_uid = GLOBAL_ROOT_UID;
	ret->ia_gid = GLOBAL_ROOT_GID;
	seqlock_init(&ret->ia_time_lock);

	simple_xattr_limits_init(&ret->xattr_limits);

	/*
	 * Publish with ia_time_lock held and set the times after.  An entry
	 * added or removed while @kn had no iattrs is then covered, and a
	 * writer that finds the new iattrs waits instead of being
	 * overwritten.
	 */
	write_seqlock(&ret->ia_time_lock);

	/* If someone raced us, recognize it. */
	if (!try_cmpxchg(&kn->iattr, &attr, ret)) {
		write_sequnlock(&ret->ia_time_lock);
		return READ_ONCE(kn->iattr);
	}

	ktime_get_real_ts64(&ret->ia_atime);
	ret->ia_mtime = ret->ia_atime;
	ret->ia_ctime = ret->ia_atime;
	write_sequnlock(&ret->ia_time_lock);

	return no_free_ptr(ret);
}

static struct kernfs_iattrs *kernfs_iattrs(struct kernfs_node *kn)
{
	return __kernfs_iattrs(kn, true);
}

static struct kernfs_iattrs *kernfs_iattrs_noalloc(struct kernfs_node *kn)
{
	return __kernfs_iattrs(kn, false);
}

int __kernfs_setattr(struct kernfs_node *kn, const struct iattr *iattr)
{
	struct kernfs_iattrs *attrs;
	unsigned int ia_valid = iattr->ia_valid;

	attrs = kernfs_iattrs(kn);
	if (!attrs)
		return -ENOMEM;

	if (ia_valid & ATTR_UID)
		attrs->ia_uid = iattr->ia_uid;
	if (ia_valid & ATTR_GID)
		attrs->ia_gid = iattr->ia_gid;
	if (ia_valid & (ATTR_ATIME | ATTR_MTIME | ATTR_CTIME)) {
		write_seqlock(&attrs->ia_time_lock);
		if (ia_valid & ATTR_ATIME)
			attrs->ia_atime = iattr->ia_atime;
		if (ia_valid & ATTR_MTIME)
			attrs->ia_mtime = iattr->ia_mtime;
		if (ia_valid & ATTR_CTIME)
			attrs->ia_ctime = iattr->ia_ctime;
		write_sequnlock(&attrs->ia_time_lock);
	}
	if (ia_valid & ATTR_MODE)
		kn->mode = iattr->ia_mode;
	return 0;
}

/**
 * kernfs_setattr - set iattr on a node
 * @kn: target node
 * @iattr: iattr to set
 *
 * Return: %0 on success, -errno on failure.
 */
int kernfs_setattr(struct kernfs_node *kn, const struct iattr *iattr)
{
	int ret;
	struct kernfs_root *root = kernfs_root(kn);

	down_write(&root->kernfs_iattr_rwsem);
	ret = __kernfs_setattr(kn, iattr);
	up_write(&root->kernfs_iattr_rwsem);
	return ret;
}

static void kernfs_refresh_inode(struct kernfs_node *kn, struct inode *inode);

/* Redo what notify_change() decided by the inode as it was cached. */
static int kernfs_setattr_refresh(struct kernfs_node *kn, struct inode *inode,
				  struct iattr *iattr)
{
	unsigned int ia_valid = iattr->ia_valid;

	kernfs_refresh_inode(kn, inode);

	/*
	 * ATTR_KILL_SUID without ATTR_FORCE is a chown, which picked
	 * ATTR_KILL_SGID by the cached inode too.
	 */
	if ((ia_valid & (ATTR_KILL_SUID | ATTR_FORCE)) == ATTR_KILL_SUID) {
		ia_valid &= ~ATTR_KILL_SGID;
		ia_valid |= setattr_should_drop_sgid(&nop_mnt_idmap, inode);
	}

	if (ia_valid & (ATTR_KILL_SUID | ATTR_KILL_SGID)) {
		iattr->ia_mode = inode->i_mode;
		if (ia_valid & ATTR_KILL_SUID)
			iattr->ia_mode &= ~S_ISUID;
		if (ia_valid & ATTR_KILL_SGID)
			iattr->ia_mode &= ~S_ISGID;

		iattr->ia_valid &= ~ATTR_MODE;
		if (iattr->ia_mode != inode->i_mode)
			iattr->ia_valid |= ATTR_MODE;
	}

	/* may_setattr() would take kernfs_iattr_rwsem again */
	if ((ia_valid & ATTR_TOUCH) &&
	    !inode_owner_or_capable(&nop_mnt_idmap, inode))
		return generic_permission(&nop_mnt_idmap, inode, MAY_WRITE);
	return 0;
}

int kernfs_iop_setattr(const struct mnt_idmap *idmap, struct dentry *dentry,
		       struct iattr *iattr)
{
	struct inode *inode = d_inode(dentry);
	struct kernfs_node *kn = inode->i_private;
	struct kernfs_root *root;
	int error;

	if (!kn)
		return -EINVAL;

	root = kernfs_root(kn);
	down_write(&root->kernfs_iattr_rwsem);
	error = kernfs_setattr_refresh(kn, inode, iattr);
	if (error)
		goto out;

	error = setattr_prepare(&nop_mnt_idmap, dentry, iattr);
	if (error)
		goto out;

	error = __kernfs_setattr(kn, iattr);
	if (error)
		goto out;

	/* this ignores size changes */
	setattr_copy(&nop_mnt_idmap, inode, iattr);

out:
	up_write(&root->kernfs_iattr_rwsem);
	return error;
}

ssize_t kernfs_iop_listxattr(struct dentry *dentry, char *buf, size_t size)
{
	struct kernfs_node *kn = kernfs_dentry_node(dentry);
	struct kernfs_iattrs *attrs;

	attrs = kernfs_iattrs_noalloc(kn);

	return simple_xattr_list(d_inode(dentry), attrs ? &attrs->xattrs : NULL, buf, size);
}

static inline void set_default_inode_attr(struct inode *inode, umode_t mode)
{
	inode->i_mode = mode;
	simple_inode_init_ts(inode);
}

static inline void set_inode_attr(struct inode *inode,
				  struct kernfs_iattrs *attrs)
{
	inode->i_uid = attrs->ia_uid;
	inode->i_gid = attrs->ia_gid;
}

/**
 * kernfs_dir_update_times - set a directory's ctime and mtime to now
 * @kn: the directory, kept alive by the caller
 *
 * Call after adding or removing an entry, with kernfs_rwsem held for
 * writing.  Does nothing if @kn has no iattrs yet.
 */
void kernfs_dir_update_times(struct kernfs_node *kn)
{
	struct kernfs_iattrs *attrs = kernfs_iattrs_noalloc(kn);

	lockdep_assert_held_write(&kernfs_root(kn)->kernfs_rwsem);

	if (!attrs)
		return;

	/* Read the clock under the lock, so updates store times in order. */
	write_seqlock(&attrs->ia_time_lock);
	ktime_get_real_ts64(&attrs->ia_ctime);
	attrs->ia_mtime = attrs->ia_ctime;
	write_sequnlock(&attrs->ia_time_lock);
}

/*
 * Get a directory's link count: its subdirectories plus two, or 0 once
 * its removal has started.  Return false for other nodes.
 */
static bool kernfs_dir_nlink(struct kernfs_node *kn, unsigned int *nlink)
{
	/* KERNFS_REMOVING can be set concurrently; read the flags once. */
	unsigned short flags = READ_ONCE(kn->flags);

	if ((flags & KERNFS_TYPE_MASK) != KERNFS_DIR)
		return false;
	*nlink = (flags & KERNFS_REMOVING) ? 0 :
		 READ_ONCE(kn->dir.subdirs) + 2;
	return true;
}

static void kernfs_refresh_inode(struct kernfs_node *kn, struct inode *inode)
{
	struct kernfs_iattrs *attrs;

	inode->i_mode = kn->mode;
	attrs = kernfs_iattrs_noalloc(kn);
	if (attrs)
		/*
		 * kernfs_node has non-default attributes get them from
		 * persistent copy in kernfs_node.
		 */
		set_inode_attr(inode, attrs);
}

int kernfs_iop_getattr(const struct mnt_idmap *idmap,
		       const struct path *path, struct kstat *stat,
		       u32 request_mask, unsigned int query_flags)
{
	struct inode *inode = d_inode(path->dentry);
	struct kernfs_node *kn = inode->i_private;
	struct kernfs_root *root = kernfs_root(kn);
	struct kernfs_iattrs *attrs;
	unsigned int nlink;

	down_read(&root->kernfs_iattr_rwsem);
	kernfs_refresh_inode(kn, inode);
	generic_fillattr(&nop_mnt_idmap, request_mask, inode, stat);

	/*
	 * The inode's times and link count are not kept up to date.
	 * Report them from the node.
	 */
	attrs = kernfs_iattrs_noalloc(kn);
	if (attrs)
		kernfs_iattrs_get_times(attrs, &stat->atime, &stat->mtime,
					&stat->ctime);
	if (kernfs_dir_nlink(kn, &nlink))
		stat->nlink = nlink;
	up_read(&root->kernfs_iattr_rwsem);

	return 0;
}

static void kernfs_init_inode(struct kernfs_node *kn, struct inode *inode)
{
	unsigned int nlink;

	kernfs_get(kn);
	inode->i_private = kn;
	inode->i_mapping->a_ops = &ram_aops;
	inode->i_op = &kernfs_iops;
	inode->i_generation = kernfs_gen(kn);

	set_default_inode_attr(inode, kn->mode);
	scoped_guard(rwsem_read, &kernfs_root(kn)->kernfs_iattr_rwsem)
		kernfs_refresh_inode(kn, inode);

	/* initialize inode according to type */
	switch (kernfs_type(kn)) {
	case KERNFS_DIR:
		/*
		 * The link count is set only here; getattr reports it from
		 * the node.  Holding kernfs_rwsem keeps this from racing
		 * with __kernfs_remove() clearing it.
		 */
		lockdep_assert_held(&kernfs_root(kn)->kernfs_rwsem);
		if (kernfs_dir_nlink(kn, &nlink))
			set_nlink(inode, nlink);
		inode->i_op = &kernfs_dir_iops;
		inode->i_fop = &kernfs_dir_fops;
		if (kn->flags & KERNFS_EMPTY_DIR)
			make_empty_dir_inode(inode);
		break;
	case KERNFS_FILE:
		inode->i_size = kn->attr.size;
		inode->i_fop = &kernfs_file_fops;
		break;
	case KERNFS_LINK:
		inode->i_op = &kernfs_symlink_iops;
		break;
	default:
		BUG();
	}

	unlock_new_inode(inode);
}

/**
 *	kernfs_get_inode - get inode for kernfs_node
 *	@sb: super block
 *	@kn: kernfs_node to allocate inode for
 *
 *	Get inode for @kn.  If such inode doesn't exist, a new inode is
 *	allocated and basics are initialized.  New inode is returned
 *	locked.
 *
 *	Locking:
 *	Kernel thread context (may sleep).  Not for directories: kernfs
 *	sets up their inodes itself, with kernfs_rwsem held.
 *
 *	Return:
 *	Pointer to allocated inode on success, %NULL on failure.
 */
struct inode *kernfs_get_inode(struct super_block *sb, struct kernfs_node *kn)
{
	struct inode *inode;

	inode = iget_locked(sb, kernfs_ino(kn));
	if (inode && (inode_state_read_once(inode) & I_NEW))
		kernfs_init_inode(kn, inode);

	return inode;
}

static int kernfs_inode_test(struct inode *inode, void *data)
{
	return inode->i_ino == *(u64 *)data;
}

/**
 * kernfs_get_inode_locked - attach a preallocated inode to @kn
 * @inode: inode allocated with new_inode() on the target superblock
 * @kn: kernfs_node to get the inode for
 *
 * The caller holds kernfs_rwsem for reading, so @kn cannot be removed
 * while the inode is inserted and __kernfs_remove() always finds it to
 * clear its i_nlink.  @inode is consumed.
 *
 * The caller allocates @inode before taking kernfs_rwsem, because the
 * allocation can block in reclaim and hold up other users of the lock.
 *
 * Returns the inode now attached to @kn, which is @inode unless one was
 * already hashed for it (e.g. by a file handle decode), or NULL if @kn
 * is no longer active.
 */
struct inode *kernfs_get_inode_locked(struct inode *inode,
				      struct kernfs_node *kn)
{
	u64 ino = kernfs_ino(kn);
	struct inode *res = NULL;

	lockdep_assert_held_read(&kernfs_root(kn)->kernfs_rwsem);

	if (!kernfs_active(kn))
		goto out_iput;

	inode->i_ino = ino;
	res = inode_insert5(inode, ino, kernfs_inode_test, NULL, &ino);
	if (res != inode)
		goto out_iput;

	kernfs_init_inode(kn, inode);
	return inode;
out_iput:
	iput(inode);
	return res;
}

/*
 * The kernfs_node serves as both an inode and a directory entry for
 * kernfs.  To prevent the kernfs inode numbers from being freed
 * prematurely we take a reference to kernfs_node from the kernfs inode.  A
 * super_operations.evict_inode() implementation is needed to drop that
 * reference upon inode destruction.
 */
void kernfs_evict_inode(struct inode *inode)
{
	struct kernfs_node *kn = inode->i_private;

	truncate_inode_pages_final(&inode->i_data);
	clear_inode(inode);
	kernfs_put(kn);
}

int kernfs_iop_permission(const struct mnt_idmap *idmap,
			  struct inode *inode, int mask)
{
	struct kernfs_node *kn;
	struct kernfs_root *root;
	int ret;

	if (mask & MAY_NOT_BLOCK)
		return -ECHILD;

	kn = inode->i_private;
	root = kernfs_root(kn);

	down_read(&root->kernfs_iattr_rwsem);
	kernfs_refresh_inode(kn, inode);
	ret = generic_permission(&nop_mnt_idmap, inode, mask);
	up_read(&root->kernfs_iattr_rwsem);

	return ret;
}

int kernfs_xattr_get(struct kernfs_node *kn, const char *name,
		     void *value, size_t size)
{
	struct kernfs_iattrs *attrs = kernfs_iattrs_noalloc(kn);
	struct simple_xattr_cache *cache = &kernfs_root(kn)->xa_cache;

	if (!attrs)
		return -ENODATA;

	return simple_xattr_get(cache, &attrs->xattrs, name, value, size);
}

int kernfs_xattr_set(struct kernfs_node *kn, const char *name,
		     const void *value, size_t size, int flags)
{
	struct simple_xattr *old_xattr;
	struct kernfs_iattrs *attrs;
	struct simple_xattr_cache *cache = &kernfs_root(kn)->xa_cache;

	attrs = kernfs_iattrs(kn);
	if (!attrs)
		return -ENOMEM;

	/*
	 * Protect xattr modifications with the hashed per-node mutex.
	 * Multiple superblocks (with different namespaces) can share the same
	 * kernfs_node, so inode locking alone is insufficient. The hashed mutex
	 * ensures serialization of concurrent xattr operations on the same node,
	 * including the lazy allocation of the xattrs structure itself.
	 */
	CLASS(kernfs_node_lock, lock)(kn);

	old_xattr = simple_xattr_set(cache, &attrs->xattrs, name, value, size, flags);
	if (IS_ERR(old_xattr))
		return PTR_ERR(old_xattr);

	simple_xattr_free_rcu(old_xattr);
	return 0;
}

static int kernfs_vfs_xattr_get(const struct xattr_handler *handler,
				struct dentry *unused, struct inode *inode,
				const char *suffix, void *value, size_t size)
{
	const char *name = xattr_full_name(handler, suffix);
	struct kernfs_node *kn = inode->i_private;

	return kernfs_xattr_get(kn, name, value, size);
}

static int kernfs_vfs_xattr_set(const struct xattr_handler *handler,
				const struct mnt_idmap *idmap,
				struct dentry *unused, struct inode *inode,
				const char *suffix, const void *value,
				size_t size, int flags)
{
	const char *name = xattr_full_name(handler, suffix);
	struct kernfs_node *kn = inode->i_private;

	return kernfs_xattr_set(kn, name, value, size, flags);
}

static int kernfs_vfs_user_xattr_set(const struct xattr_handler *handler,
				     const struct mnt_idmap *idmap,
				     struct dentry *unused, struct inode *inode,
				     const char *suffix, const void *value,
				     size_t size, int flags)
{
	const char *full_name = xattr_full_name(handler, suffix);
	struct kernfs_node *kn = inode->i_private;
	struct kernfs_iattrs *attrs;

	if (!(kernfs_root(kn)->flags & KERNFS_ROOT_SUPPORT_USER_XATTR))
		return -EOPNOTSUPP;

	attrs = kernfs_iattrs(kn);
	if (!attrs)
		return -ENOMEM;

	/* See comment in kernfs_xattr_set() about locking. */
	CLASS(kernfs_node_lock, lock)(kn);

	return simple_xattr_set_limited(&kernfs_root(kn)->xa_cache,
					&attrs->xattrs, &attrs->xattr_limits,
					full_name, value, size, flags);
}

static const struct xattr_handler kernfs_trusted_xattr_handler = {
	.prefix = XATTR_TRUSTED_PREFIX,
	.get = kernfs_vfs_xattr_get,
	.set = kernfs_vfs_xattr_set,
};

static const struct xattr_handler kernfs_security_xattr_handler = {
	.prefix = XATTR_SECURITY_PREFIX,
	.get = kernfs_vfs_xattr_get,
	.set = kernfs_vfs_xattr_set,
};

static const struct xattr_handler kernfs_user_xattr_handler = {
	.prefix = XATTR_USER_PREFIX,
	.get = kernfs_vfs_xattr_get,
	.set = kernfs_vfs_user_xattr_set,
};

const struct xattr_handler * const kernfs_xattr_handlers[] = {
	&kernfs_trusted_xattr_handler,
	&kernfs_security_xattr_handler,
	&kernfs_user_xattr_handler,
	NULL
};
