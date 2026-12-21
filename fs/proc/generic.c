// SPDX-License-Identifier: GPL-2.0-only
/*
 * proc/fs/generic.c --- generic routines for the proc-fs
 *
 * This file contains generic proc-fs routines for handling
 * directories and files.
 * 
 * Copyright (C) 1991, 1992 Linus Torvalds.
 * Copyright (C) 1997 Theodore Ts'o
 */

#include <linux/cache.h>
#include <linux/errno.h>
#include <linux/time.h>
#include <linux/proc_fs.h>
#include <linux/stat.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/namei.h>
#include <linux/slab.h>
#include <linux/printk.h>
#include <linux/mount.h>
#include <linux/init.h>
#include <linux/idr.h>
#include <linux/bitops.h>
#include <linux/spinlock.h>
#include <linux/completion.h>
#include <linux/uaccess.h>
#include <linux/seq_file.h>

#include "internal.h"

static DEFINE_RWLOCK(proc_subdir_lock);

struct kmem_cache *proc_dir_entry_cache __ro_after_init;

void pde_free(struct proc_dir_entry *pde)
{
	if (S_ISLNK(pde->mode))
		kfree(pde->data);
	if (pde->name != pde->inline_name)
		kfree(pde->name);
	kfree(pde->open);
	kfree(pde->seq_direct);
	kmem_cache_free(proc_dir_entry_cache, pde);
}

static int proc_match(const char *name, struct proc_dir_entry *de, unsigned int len)
{
	if (len < de->namelen)
		return -1;
	if (len > de->namelen)
		return 1;

	return memcmp(name, de->name, len);
}

static struct proc_dir_entry *pde_subdir_first(struct proc_dir_entry *dir)
{
	return rb_entry_safe(rb_first(&dir->subdir), struct proc_dir_entry,
			     subdir_node);
}

static struct proc_dir_entry *pde_subdir_next(struct proc_dir_entry *dir)
{
	return rb_entry_safe(rb_next(&dir->subdir_node), struct proc_dir_entry,
			     subdir_node);
}

static struct proc_dir_entry *pde_subdir_find(struct proc_dir_entry *dir,
					      const char *name,
					      unsigned int len)
{
	struct rb_node *node = dir->subdir.rb_node;

	while (node) {
		struct proc_dir_entry *de = rb_entry(node,
						     struct proc_dir_entry,
						     subdir_node);
		int result = proc_match(name, de, len);

		if (result < 0)
			node = node->rb_left;
		else if (result > 0)
			node = node->rb_right;
		else
			return de;
	}
	return NULL;
}

/* The first entry of @dir that sorts after @name. */
static struct proc_dir_entry *pde_subdir_after(struct proc_dir_entry *dir,
					       const char *name,
					       unsigned int len)
{
	struct rb_node *node = dir->subdir.rb_node, *after = NULL;

	while (node) {
		struct proc_dir_entry *de = rb_entry(node,
						     struct proc_dir_entry,
						     subdir_node);

		if (proc_match(name, de, len) < 0) {
			after = node;
			node = node->rb_left;
		} else {
			node = node->rb_right;
		}
	}
	return rb_entry_safe(after, struct proc_dir_entry, subdir_node);
}

static bool pde_subdir_insert(struct proc_dir_entry *dir,
			      struct proc_dir_entry *de)
{
	struct rb_root *root = &dir->subdir;
	struct rb_node **new = &root->rb_node, *parent = NULL;

	/* Figure out where to put new node */
	while (*new) {
		struct proc_dir_entry *this = rb_entry(*new,
						       struct proc_dir_entry,
						       subdir_node);
		int result = proc_match(de->name, this, de->namelen);

		parent = *new;
		if (result < 0)
			new = &(*new)->rb_left;
		else if (result > 0)
			new = &(*new)->rb_right;
		else
			return false;
	}

	/* Add new node and rebalance tree. */
	rb_link_node(&de->subdir_node, parent, new);
	rb_insert_color(&de->subdir_node, root);
	if (S_ISDIR(de->mode))
		dir->nlink++;
	return true;
}

static int proc_setattr(const struct mnt_idmap *idmap, struct dentry *dentry,
		struct iattr *iattr)
{
	struct inode *inode = d_inode(dentry);
	struct proc_dir_entry *de = PDE(inode);
	int error;

	error = setattr_prepare(&nop_mnt_idmap, dentry, iattr);
	if (error)
		return error;

	setattr_copy(&nop_mnt_idmap, inode, iattr);

	proc_set_user(de, inode->i_uid, inode->i_gid);
	de->mode = inode->i_mode;
	return 0;
}

static int proc_getattr(const struct mnt_idmap *idmap,
			const struct path *path, struct kstat *stat,
			u32 request_mask, unsigned int query_flags)
{
	struct inode *inode = d_inode(path->dentry);
	struct proc_dir_entry *de = PDE(inode);
	if (de) {
		nlink_t nlink = READ_ONCE(de->nlink);
		if (nlink > 0) {
			set_nlink(inode, nlink);
		}
	}

	generic_fillattr(&nop_mnt_idmap, request_mask, inode, stat);
	return 0;
}

static const struct inode_operations proc_file_inode_operations = {
	.setattr	= proc_setattr,
};

/*
 * This function parses a name such as "tty/driver/serial", and
 * returns the struct proc_dir_entry for "/proc/tty/driver", and
 * returns "serial" in residual.
 */
static int __xlate_proc_name(const char *name, struct proc_dir_entry **ret,
			     const char **residual)
{
	const char     		*cp = name, *next;
	struct proc_dir_entry	*de;

	de = *ret ?: &proc_root;
	while ((next = strchr(cp, '/')) != NULL) {
		de = pde_subdir_find(de, cp, next - cp);
		if (!de || !S_ISDIR(de->mode)) {
			WARN(1, "name '%s'\n", name);
			return -ENOENT;
		}
		cp = next + 1;
	}
	*residual = cp;
	*ret = de;
	return 0;
}

static int xlate_proc_name(const char *name, struct proc_dir_entry **ret,
			   const char **residual)
{
	int rv;

	read_lock(&proc_subdir_lock);
	rv = __xlate_proc_name(name, ret, residual);
	read_unlock(&proc_subdir_lock);
	return rv;
}

static DEFINE_IDA(proc_inum_ida);

#define PROC_DYNAMIC_FIRST 0xF0000000U

/*
 * Return an inode number between PROC_DYNAMIC_FIRST and
 * 0xffffffff, or zero on failure.
 */
int proc_alloc_inum(unsigned int *inum)
{
	int i;

	i = ida_alloc_max(&proc_inum_ida, UINT_MAX - PROC_DYNAMIC_FIRST,
			  GFP_KERNEL);
	if (i < 0)
		return i;

	*inum = PROC_DYNAMIC_FIRST + (unsigned int)i;
	return 0;
}

void proc_free_inum(unsigned int inum)
{
	ida_free(&proc_inum_ida, inum - PROC_DYNAMIC_FIRST);
}

static int proc_misc_d_revalidate(struct inode *dir, const struct qstr *name,
				  struct dentry *dentry, unsigned int flags)
{
	if (flags & LOOKUP_RCU)
		return -ECHILD;

	if (atomic_read(&PDE(d_inode(dentry))->in_use) < 0)
		return 0; /* revalidate */
	return 1;
}

static int proc_misc_d_delete(const struct dentry *dentry)
{
	return atomic_read(&PDE(d_inode(dentry))->in_use) < 0;
}

static const struct dentry_operations proc_misc_dentry_ops = {
	.d_revalidate	= proc_misc_d_revalidate,
	.d_delete	= proc_misc_d_delete,
};

/*
 * Don't create negative dentries here, return -ENOENT by hand
 * instead.
 */
struct dentry *proc_lookup_de(struct inode *dir, struct dentry *dentry,
			      struct proc_dir_entry *de)
{
	struct inode *inode;

	read_lock(&proc_subdir_lock);
	de = pde_subdir_find(de, dentry->d_name.name, dentry->d_name.len);
	if (de) {
		pde_get(de);
		read_unlock(&proc_subdir_lock);
		inode = proc_get_inode(dir->i_sb, de);
		if (!inode)
			return ERR_PTR(-ENOMEM);
		/* never reused and so never a mountpoint for long */
		if (de->flags & PROC_ENTRY_FORCE_LOOKUP)
			return proc_splice_unmountable(inode, dentry,
						       &proc_net_dentry_ops);
		/* a mount on a link into /proc/self redirects every process */
		if (de->flags & PROC_ENTRY_CANT_MOUNT)
			return proc_splice_unmountable(inode, dentry,
						       &proc_misc_dentry_ops);
		return d_splice_alias_ops(inode, dentry,
					  &proc_misc_dentry_ops);
	}
	read_unlock(&proc_subdir_lock);
	return ERR_PTR(-ENOENT);
}

struct dentry *proc_lookup(struct inode *dir, struct dentry *dentry,
		unsigned int flags)
{
	struct proc_fs_info *fs_info = proc_sb_info(dir->i_sb);

	if (fs_info->pidonly == PROC_PIDONLY_ON)
		return ERR_PTR(-ENOENT);

	return proc_lookup_de(dir, dentry, PDE(dir));
}

/*
 * Remember @name as the entry the listing is behind at @pos. If this can't
 * the next call counts from the start.
 */
void proc_dir_cursor_set(struct file *file, const char *name, unsigned int len,
			 loff_t pos)
{
	struct proc_dir_cursor *cursor = file->private_data;

	if (len > NAME_MAX)
		return;
	if (!cursor) {
		cursor = kmalloc_obj(*cursor, GFP_KERNEL_ACCOUNT);
		if (!cursor)
			return;
		file->private_data = cursor;
	}
	cursor->pos = pos;
	cursor->len = len;
	memcpy(cursor->name, name, len);
}

int proc_dir_release(struct inode *inode, struct file *file)
{
	kfree(file->private_data);
	return 0;
}

/*
 * This returns 1 at EOF, so that the /proc root directory can use this
 * and check if it should continue with the <pid> entries. Only it gets
 * to see that: readdir(2) hands a positive return to userspace when no
 * entry was written, see proc_dir_readdir().
 */
int proc_readdir_de(struct file *file, struct dir_context *ctx,
		    struct proc_dir_entry *de)
{
	const struct proc_dir_cursor *cursor;
	struct proc_dir_entry *dir = de;
	int i;

	if (!dir_emit_dots(file, ctx))
		return 0;

	read_lock(&proc_subdir_lock);
	cursor = proc_dir_cursor_at(file, ctx->pos);
	if (cursor) {
		/* Resume after the last entry emitted, wherever it is now. */
		de = pde_subdir_after(dir, cursor->name, cursor->len);
	} else {
		/* Moved by a seek, count from the start like always. */
		de = pde_subdir_first(dir);
		for (i = ctx->pos - 2; de && i; i--)
			de = pde_subdir_next(de);
	}
	if (!de) {
		read_unlock(&proc_subdir_lock);
		return 1;
	}

	/* An actor that doesn't sleep is fine under proc_subdir_lock. */
	if (ctx->atomic) {
		struct proc_dir_entry *last = NULL;

		while (de && dir_emit(ctx, de->name, de->namelen,
				      de->low_ino, de->mode >> 12)) {
			ctx->pos++;
			last = de;
			de = pde_subdir_next(de);
		}
		/* proc_dir_cursor_set() can allocate, keep @last until then. */
		if (last)
			pde_get(last);
		read_unlock(&proc_subdir_lock);
		if (last) {
			proc_dir_cursor_set(file, last->name, last->namelen,
					    ctx->pos);
			pde_put(last);
		}
		return !de;
	}

	do {
		struct proc_dir_entry *next;
		pde_get(de);
		read_unlock(&proc_subdir_lock);
		if (!dir_emit(ctx, de->name, de->namelen,
			    de->low_ino, de->mode >> 12)) {
			pde_put(de);
			return 0;
		}
		ctx->pos++;
		proc_dir_cursor_set(file, de->name, de->namelen, ctx->pos);
		read_lock(&proc_subdir_lock);
		/* Removed in the meantime, go on after its name. */
		if (RB_EMPTY_NODE(&de->subdir_node))
			next = pde_subdir_after(dir, de->name, de->namelen);
		else
			next = pde_subdir_next(de);
		pde_put(de);
		de = next;
	} while (de);
	read_unlock(&proc_subdir_lock);
	return 1;
}

int proc_readdir(struct file *file, struct dir_context *ctx)
{
	ctx->eof = proc_readdir_de(file, ctx, PDE(file_inode(file)));
	return 0;
}

/* the ->iterate_shared() of every /proc directory but the root */
static int proc_dir_readdir(struct file *file, struct dir_context *ctx)
{
	int ret = proc_readdir(file, ctx);

	return ret > 0 ? 0 : ret;
}

/*
 * These are the generic /proc directory operations. They
 * use the in-memory "struct proc_dir_entry" tree to parse
 * the /proc directory.
 */
static const struct file_operations proc_dir_operations = {
	.fop_flags		= FOP_DIR_EOF,
	.llseek			= generic_file_llseek,
	.read			= generic_read_dir,
	.iterate_shared		= proc_dir_readdir,
	.release		= proc_dir_release,
};

static int proc_net_d_revalidate(struct inode *dir, const struct qstr *name,
				 struct dentry *dentry, unsigned int flags)
{
	return 0;
}

const struct dentry_operations proc_net_dentry_ops = {
	.d_revalidate	= proc_net_d_revalidate,
	.d_delete	= always_delete_dentry,
};

/*
 * proc directories can do almost nothing..
 */
static const struct inode_operations proc_dir_inode_operations = {
	.lookup		= proc_lookup,
	.getattr	= proc_getattr,
	.setattr	= proc_setattr,
};

static int pde_set_flags(struct proc_dir_entry *pde)
{
	const struct proc_ops *proc_ops = pde->proc_ops;

	/* nothing of this applies to these, see proc_create_fops() */
	if (pde_has_proc_fops(pde))
		return 0;
	if (!proc_ops)
		return 0;

	if (proc_ops->proc_flags & PROC_ENTRY_PERMANENT)
		pde->flags |= PROC_ENTRY_PERMANENT;
	if (proc_ops->proc_seq_ops) {
		pde->seq_ops = proc_ops->proc_seq_ops;
		pde->state_size = proc_ops->proc_state_size;
		pde->flags |= PROC_ENTRY_proc_seq_ops;
	} else if (proc_ops->proc_show) {
		pde->single_show = proc_ops->proc_show;
		pde->flags |= PROC_ENTRY_proc_show;
	}
	if (pde_is_seq_file(pde)) {
		/* procfs reads and seeks through the seq_file itself */
		if (WARN_ON_ONCE(proc_ops->proc_lseek))
			return -EINVAL;
		/* and frees it, see pde_seq_release() */
		if (WARN_ON_ONCE(proc_ops->proc_release == seq_release ||
				 proc_ops->proc_release == seq_release_private ||
				 proc_ops->proc_release == single_release))
			return -EINVAL;
		pde->flags |= PROC_ENTRY_proc_lseek;
	} else if (proc_ops->proc_lseek) {
		pde->flags |= PROC_ENTRY_proc_lseek;
	}
	if (proc_ops->proc_poll)
		pde->flags |= PROC_ENTRY_proc_poll;
	if (proc_ops->proc_release)
		pde->flags |= PROC_ENTRY_proc_release;
	if (proc_ops->proc_mmap)
		pde->flags |= PROC_ENTRY_proc_mmap;
	if (proc_ops->proc_write_buf) {
		pde->flags |= PROC_ENTRY_proc_write_buf;
		pde->write_size = proc_ops->proc_write_size ?: PAGE_SIZE - 1;
		if (proc_ops->proc_flags & PROC_ENTRY_SHORT_WRITES)
			pde->flags |= PROC_ENTRY_SHORT_WRITES;
	}
	if (proc_ops->proc_read_buf) {
		/* procfs reads through the seq_file itself */
		if (WARN_ON_ONCE(pde_is_seq_file(pde)))
			return -EINVAL;
		pde->flags |= PROC_ENTRY_proc_read_buf;
		pde->read_size = proc_ops->proc_read_size ?: PAGE_SIZE;
		if (proc_ops->proc_flags & PROC_ENTRY_FULL_READS)
			pde->flags |= PROC_ENTRY_FULL_READS;
	}
	if (proc_ops->proc_ioctl_buf) {
		/* the table says what procfs copies, see pde_ioctl_arg() */
		if (WARN_ON_ONCE(!proc_ops->proc_ioctl_args ||
				 !proc_ops->proc_nr_ioctl_args))
			return -EINVAL;
		pde->flags |= PROC_ENTRY_proc_ioctl_buf;
	} else if (WARN_ON_ONCE(proc_ops->proc_ioctl_args ||
				proc_ops->proc_nr_ioctl_args)) {
		return -EINVAL;
	}
	return 0;
}

/* The open node, see struct pde_open_node. */
static int pde_init_open_node(struct proc_dir_entry *pde)
{
	struct pde_open_node *on;

	if (!S_ISREG(pde->mode) || pde_has_proc_fops(pde))
		return 0;
	if (!pde_has_proc_poll(pde) && !pde_tracks_files(pde))
		return 0;
	on = kzalloc_obj(*on);
	if (!on)
		return -ENOMEM;
	INIT_LIST_HEAD(&on->files);
	init_waitqueue_head(&on->poll);
	pde->open = on;
	return 0;
}

/*
 * The seq_operations of a seq_file entry: procfs's start and stop around the
 * entry's own next and show, see pde_seq_start().
 */
static int pde_init_seq_direct(struct proc_dir_entry *pde)
{
	struct seq_operations *ops;

	if (!pde_is_seq_file(pde))
		return 0;
	ops = kmalloc_obj(*ops);
	if (!ops)
		return -ENOMEM;
	ops->start = pde_seq_start;
	ops->stop = pde_seq_stop;
	if (pde_has_proc_seq_ops(pde)) {
		ops->next = pde->seq_ops->next;
		ops->show = pde->seq_ops->show;
	} else {
		ops->next = pde_single_next;
		ops->show = pde->single_show;
	}
	pde->seq_direct = ops;
	return 0;
}

static void pde_lockdep_init(struct proc_dir_entry *pde,
			     struct lock_class_key *key)
{
#ifdef CONFIG_DEBUG_LOCK_ALLOC
	const void *k = key;

	if (!pde_lockdep(pde))
		return;
	/*
	 * To lockdep the pin is a read lock that proc_entry_rundown() takes
	 * the write side of, see use_pde(). The entries that share
	 * seq_operations or proc_ops run the same code pinned, so they share
	 * a class, and those are static objects that lockdep takes as its
	 * key. The entries that only share a show function get a key per
	 * registration site instead, see proc_create_single_data(), or the
	 * key the creator handed in, see proc_create_data_key().
	 */
	if (!k)
		k = pde_has_proc_seq_ops(pde) ? (const void *)pde->seq_ops :
						pde->proc_ops;
	lockdep_init_map(&pde->dep_map, "pde->in_use",
			 (struct lock_class_key *)k, 0);
#endif
}

/* returns the registered entry, or frees dp and returns NULL on failure */
struct proc_dir_entry *proc_register(struct proc_dir_entry *dir,
		struct proc_dir_entry *dp, struct lock_class_key *key)
{
	if (proc_alloc_inum(&dp->low_ino))
		goto out_free_entry;

	if (!S_ISDIR(dp->mode) && pde_set_flags(dp))
		goto out_free_inum;
	if (pde_init_open_node(dp))
		goto out_free_inum;
	if (pde_init_seq_direct(dp))
		goto out_free_inum;
	pde_lockdep_init(dp, key);

	write_lock(&proc_subdir_lock);
	dp->parent = dir;
	if (pde_subdir_insert(dir, dp) == false) {
		WARN(1, "proc_dir_entry '%s/%s' already registered\n",
		     dir->name, dp->name);
		write_unlock(&proc_subdir_lock);
		goto out_free_inum;
	}
	write_unlock(&proc_subdir_lock);

	return dp;
out_free_inum:
	proc_free_inum(dp->low_ino);
out_free_entry:
	pde_free(dp);
	return NULL;
}

static struct proc_dir_entry *__proc_create(struct proc_dir_entry **parent,
					  const char *name,
					  umode_t mode,
					  nlink_t nlink)
{
	struct proc_dir_entry *ent = NULL;
	const char *fn;
	struct qstr qstr;

	if (xlate_proc_name(name, parent, &fn) != 0)
		goto out;
	qstr.name = fn;
	qstr.len = strnlen(fn, NAME_MAX + 1);
	if (qstr.len == 0) {
		WARN(1, "empty name\n");
		return NULL;
	}
	if (qstr.len > NAME_MAX) {
		WARN(1, "name too long\n");
		return NULL;
	}
	if (qstr.len == 1 && fn[0] == '.') {
		WARN(1, "name '.'\n");
		return NULL;
	}
	if (qstr.len == 2 && fn[0] == '.' && fn[1] == '.') {
		WARN(1, "name '..'\n");
		return NULL;
	}
	if (*parent == &proc_root && name_to_int(&qstr) != ~0U) {
		WARN(1, "create '/proc/%s' by hand\n", qstr.name);
		return NULL;
	}
	if (is_empty_pde(*parent)) {
		WARN(1, "attempt to add to permanently empty directory");
		return NULL;
	}

	ent = kmem_cache_zalloc(proc_dir_entry_cache, GFP_KERNEL);
	if (!ent)
		goto out;

	if (qstr.len + 1 <= SIZEOF_PDE_INLINE_NAME) {
		ent->name = ent->inline_name;
	} else {
		ent->name = kmalloc(qstr.len + 1, GFP_KERNEL);
		if (!ent->name) {
			pde_free(ent);
			return NULL;
		}
	}

	memcpy(ent->name, fn, qstr.len + 1);
	ent->namelen = qstr.len;
	ent->mode = mode;
	ent->nlink = nlink;
	ent->subdir = RB_ROOT;
	refcount_set(&ent->refcnt, 1);
	spin_lock_init(&ent->pde_unload_lock);
	proc_set_user(ent, (*parent)->uid, (*parent)->gid);

	/* Revalidate everything under /proc/${pid}/net */
	if ((*parent)->flags & PROC_ENTRY_FORCE_LOOKUP)
		pde_force_lookup(ent);

out:
	return ent;
}

static struct proc_dir_entry *__proc_symlink(const char *name,
		struct proc_dir_entry *parent, const char *dest, u8 flags)
{
	struct proc_dir_entry *ent;

	ent = __proc_create(&parent, name,
			  (S_IFLNK | S_IRUGO | S_IWUGO | S_IXUGO),1);

	if (ent) {
		ent->flags |= flags;
		ent->size = strlen(dest);
		ent->data = kmemdup(dest, ent->size + 1, GFP_KERNEL);
		if (ent->data) {
			ent->proc_iops = &proc_link_inode_operations;
			ent = proc_register(parent, ent, NULL);
		} else {
			pde_free(ent);
			ent = NULL;
		}
	}
	return ent;
}

struct proc_dir_entry *proc_symlink(const char *name,
		struct proc_dir_entry *parent, const char *dest)
{
	return __proc_symlink(name, parent, dest, 0);
}
EXPORT_SYMBOL(proc_symlink);

/*
 * A link into /proc/self resolves differently for every process, so a
 * mount on the link itself would redirect all of them.
 */
struct proc_dir_entry *proc_self_symlink(const char *name,
		struct proc_dir_entry *parent, const char *dest)
{
	return __proc_symlink(name, parent, dest, PROC_ENTRY_CANT_MOUNT);
}
EXPORT_SYMBOL_GPL(proc_self_symlink);

struct proc_dir_entry *_proc_mkdir(const char *name, umode_t mode,
		struct proc_dir_entry *parent, void *data, bool force_lookup)
{
	struct proc_dir_entry *ent;

	if (mode == 0)
		mode = S_IRUGO | S_IXUGO;

	ent = __proc_create(&parent, name, S_IFDIR | mode, 2);
	if (ent) {
		ent->data = data;
		ent->proc_dir_ops = &proc_dir_operations;
		ent->proc_iops = &proc_dir_inode_operations;
		if (force_lookup) {
			pde_force_lookup(ent);
		}
		ent = proc_register(parent, ent, NULL);
	}
	return ent;
}
EXPORT_SYMBOL_GPL(_proc_mkdir);

struct proc_dir_entry *proc_mkdir_data(const char *name, umode_t mode,
		struct proc_dir_entry *parent, void *data)
{
	return _proc_mkdir(name, mode, parent, data, false);
}
EXPORT_SYMBOL_GPL(proc_mkdir_data);

struct proc_dir_entry *proc_mkdir_mode(const char *name, umode_t mode,
				       struct proc_dir_entry *parent)
{
	return proc_mkdir_data(name, mode, parent, NULL);
}
EXPORT_SYMBOL(proc_mkdir_mode);

struct proc_dir_entry *proc_mkdir(const char *name,
		struct proc_dir_entry *parent)
{
	return proc_mkdir_data(name, 0, parent, NULL);
}
EXPORT_SYMBOL(proc_mkdir);

struct proc_dir_entry *proc_create_mount_point(const char *name)
{
	umode_t mode = S_IFDIR | S_IRUGO | S_IXUGO;
	struct proc_dir_entry *ent, *parent = NULL;

	ent = __proc_create(&parent, name, mode, 2);
	if (ent) {
		ent->data = NULL;
		ent->proc_dir_ops = NULL;
		ent->proc_iops = NULL;
		ent = proc_register(parent, ent, NULL);
	}
	return ent;
}
EXPORT_SYMBOL(proc_create_mount_point);

struct proc_dir_entry *proc_create_reg(const char *name, umode_t mode,
		struct proc_dir_entry **parent, void *data)
{
	struct proc_dir_entry *p;

	if ((mode & S_IFMT) == 0)
		mode |= S_IFREG;
	if ((mode & S_IALLUGO) == 0)
		mode |= S_IRUGO;
	if (WARN_ON_ONCE(!S_ISREG(mode)))
		return NULL;

	p = __proc_create(parent, name, mode, 1);
	if (p) {
		p->proc_iops = &proc_file_inode_operations;
		p->data = data;
	}
	return p;
}

struct proc_dir_entry *proc_create_data(const char *name, umode_t mode,
		struct proc_dir_entry *parent,
		const struct proc_ops *proc_ops, void *data)
{
	struct proc_dir_entry *p;

	p = proc_create_reg(name, mode, &parent, data);
	if (!p)
		return NULL;
	p->proc_ops = proc_ops;
	return proc_register(parent, p, NULL);
}
EXPORT_SYMBOL(proc_create_data);

struct proc_dir_entry *proc_create_data_key(const char *name, umode_t mode,
		struct proc_dir_entry *parent,
		const struct proc_ops *proc_ops, void *data,
		struct lock_class_key *key)
{
	struct proc_dir_entry *p;

	p = proc_create_reg(name, mode, &parent, data);
	if (!p)
		return NULL;
	p->proc_ops = proc_ops;
	return proc_register(parent, p, key);
}
EXPORT_SYMBOL_GPL(proc_create_data_key);
 
struct proc_dir_entry *proc_create(const char *name, umode_t mode,
				   struct proc_dir_entry *parent,
				   const struct proc_ops *proc_ops)
{
	return proc_create_data(name, mode, parent, proc_ops, NULL);
}
EXPORT_SYMBOL(proc_create);

/*
 * For the built-in entries that read straight into userspace and are never
 * removed, kcore, kmsg, the kpage files, profile and kallsyms. procfs doesn't
 * mediate these at all, their file_operations go into the inode as they are.
 * Not exported on purpose, everything else uses struct proc_ops.
 */
struct proc_dir_entry *proc_create_fops(const char *name, umode_t mode,
		struct proc_dir_entry *parent, const struct file_operations *fops)
{
	struct proc_dir_entry *p;

	p = proc_create_reg(name, mode, &parent, NULL);
	if (!p)
		return NULL;
	p->proc_fops = fops;
	p->flags |= PROC_ENTRY_proc_fops | PROC_ENTRY_PERMANENT;
	return proc_register(parent, p, NULL);
}

/* procfs owns the seq_file of these, see pde_seq_start() */
static const struct proc_ops proc_seq_ops = {
	/* not permanent -- can call into arbitrary seq_operations */
};

struct proc_dir_entry *proc_create_seq_private(const char *name, umode_t mode,
		struct proc_dir_entry *parent, const struct seq_operations *ops,
		unsigned int state_size, void *data)
{
	struct proc_dir_entry *p;

	p = proc_create_reg(name, mode, &parent, data);
	if (!p)
		return NULL;
	p->proc_ops = &proc_seq_ops;
	p->seq_ops = ops;
	p->state_size = state_size;
	p->flags |= PROC_ENTRY_proc_seq_ops;
	return proc_register(parent, p, NULL);
}
EXPORT_SYMBOL(proc_create_seq_private);

/*
 * The seq_file entries that are never removed and so never pinned, see
 * pde_pin(). The flag has to be set before proc_register() publishes the
 * entry. Not exported, modules' /proc files aren't permanent because modules
 * aren't permanent.
 */
struct proc_dir_entry *proc_create_seq_permanent(const char *name, umode_t mode,
		struct proc_dir_entry *parent, const struct seq_operations *ops)
{
	struct proc_dir_entry *p;

	p = proc_create_reg(name, mode, &parent, NULL);
	if (!p)
		return NULL;
	p->proc_ops = &proc_seq_ops;
	p->seq_ops = ops;
	p->flags |= PROC_ENTRY_proc_seq_ops | PROC_ENTRY_PERMANENT;
	return proc_register(parent, p, NULL);
}

struct proc_dir_entry *proc_create_single_permanent(const char *name,
		umode_t mode, struct proc_dir_entry *parent,
		int (*show)(struct seq_file *, void *))
{
	struct proc_dir_entry *p;

	p = proc_create_reg(name, mode, &parent, NULL);
	if (!p)
		return NULL;
	p->proc_ops = &proc_seq_ops;
	p->single_show = show;
	p->flags |= PROC_ENTRY_proc_show | PROC_ENTRY_PERMANENT;
	return proc_register(parent, p, NULL);
}

struct proc_dir_entry *__proc_create_single_data(const char *name, umode_t mode,
		struct proc_dir_entry *parent,
		int (*show)(struct seq_file *, void *), void *data,
		struct lock_class_key *key)
{
	struct proc_dir_entry *p;

	p = proc_create_reg(name, mode, &parent, data);
	if (!p)
		return NULL;
	p->proc_ops = &proc_seq_ops;
	p->single_show = show;
	p->flags |= PROC_ENTRY_proc_show;
	return proc_register(parent, p, key);
}
EXPORT_SYMBOL(__proc_create_single_data);

void proc_set_size(struct proc_dir_entry *de, loff_t size)
{
	de->size = size;
}
EXPORT_SYMBOL(proc_set_size);

void proc_set_user(struct proc_dir_entry *de, kuid_t uid, kgid_t gid)
{
	de->uid = uid;
	de->gid = gid;
}
EXPORT_SYMBOL(proc_set_user);

void pde_put(struct proc_dir_entry *pde)
{
	if (refcount_dec_and_test(&pde->refcnt)) {
		proc_free_inum(pde->low_ino);
		pde_free(pde);
	}
}

static void pde_erase(struct proc_dir_entry *pde, struct proc_dir_entry *parent)
{
	rb_erase(&pde->subdir_node, &parent->subdir);
	RB_CLEAR_NODE(&pde->subdir_node);
	if (S_ISDIR(pde->mode))
		parent->nlink--;
}

/*
 * Remove a /proc entry and free it if it's not currently in use.
 */
void remove_proc_entry(const char *name, struct proc_dir_entry *parent)
{
	struct proc_dir_entry *de = NULL;
	const char *fn = name;
	unsigned int len;

	write_lock(&proc_subdir_lock);
	if (__xlate_proc_name(name, &parent, &fn) != 0) {
		write_unlock(&proc_subdir_lock);
		return;
	}
	len = strlen(fn);

	de = pde_subdir_find(parent, fn, len);
	if (de) {
		if (unlikely(pde_is_permanent(de))) {
			WARN(1, "removing permanent /proc entry '%s'", de->name);
			de = NULL;
		} else {
			pde_erase(de, parent);
		}
	}
	write_unlock(&proc_subdir_lock);
	if (!de) {
		WARN(1, "name '%s'\n", name);
		return;
	}

	proc_entry_rundown(de);

	WARN(pde_subdir_first(de),
	     "%s: removing non-empty directory '%s/%s', leaking at least '%s'\n",
	     __func__, de->parent->name, de->name, pde_subdir_first(de)->name);
	pde_put(de);
}
EXPORT_SYMBOL(remove_proc_entry);

/*
 * Remove @root and everything below it, unless it is gone already, maybe
 * along with its parent. Called with proc_subdir_lock held for writing,
 * returns with it dropped.
 */
static int __remove_proc_subtree(struct proc_dir_entry *root)
{
	struct proc_dir_entry *de = root, *next;

	if (RB_EMPTY_NODE(&root->subdir_node)) {
		write_unlock(&proc_subdir_lock);
		return -ENOENT;
	}
	if (unlikely(pde_is_permanent(root))) {
		write_unlock(&proc_subdir_lock);
		WARN(1, "removing permanent /proc entry '%s/%s'",
			root->parent->name, root->name);
		return -EINVAL;
	}
	pde_erase(root, root->parent);

	while (1) {
		next = pde_subdir_first(de);
		if (next) {
			if (unlikely(pde_is_permanent(next))) {
				write_unlock(&proc_subdir_lock);
				WARN(1, "removing permanent /proc entry '%s/%s'",
					next->parent->name, next->name);
				return -EINVAL;
			}
			pde_erase(next, de);
			de = next;
			continue;
		}
		next = de->parent;
		write_unlock(&proc_subdir_lock);

		proc_entry_rundown(de);
		if (de == root)
			break;
		pde_put(de);

		write_lock(&proc_subdir_lock);
		de = next;
	}
	pde_put(root);
	return 0;
}

int remove_proc_subtree(const char *name, struct proc_dir_entry *parent)
{
	struct proc_dir_entry *root = NULL;
	const char *fn = name;
	unsigned int len;

	write_lock(&proc_subdir_lock);
	if (__xlate_proc_name(name, &parent, &fn) != 0) {
		write_unlock(&proc_subdir_lock);
		return -ENOENT;
	}
	len = strlen(fn);

	root = pde_subdir_find(parent, fn, len);
	if (!root) {
		write_unlock(&proc_subdir_lock);
		return -ENOENT;
	}
	return __remove_proc_subtree(root);
}
EXPORT_SYMBOL(remove_proc_subtree);

void *proc_get_parent_data(const struct inode *inode)
{
	struct proc_dir_entry *de = PDE(inode);
	return de->parent->data;
}
EXPORT_SYMBOL_GPL(proc_get_parent_data);

void proc_remove(struct proc_dir_entry *de)
{
	if (!de)
		return;

	write_lock(&proc_subdir_lock);
	__remove_proc_subtree(de);
}
EXPORT_SYMBOL(proc_remove);

/*
 * Pass what was written to the file's write handler if one is supplied. The
 * ->write() method is permitted to modify the buffer.
 */
ssize_t proc_simple_write(struct file *f, char *buf, size_t size, loff_t *_pos)
{
	struct proc_dir_entry *pde = PDE(file_inode(f));
	int ret;

	if (!pde->write)
		return -EACCES;
	if (size == 0)
		return -EINVAL;
	ret = pde->write(f, buf, size);
	return ret == 0 ? size : ret;
}
