// SPDX-License-Identifier: GPL-2.0
/*
 *  linux/fs/hfsplus/inode.c
 *
 * Copyright (C) 2001
 * Brad Boyer (flar@allandria.com)
 * (C) 2003 Ardis Technologies <roman@ardistech.com>
 *
 * Inode handling routines
 */

#include <linux/blkdev.h>
#include <linux/mm.h>
#include <linux/fs.h>
#include <linux/pagemap.h>
#include <linux/mpage.h>
#include <linux/sched.h>
#include <linux/cred.h>
#include <linux/uio.h>
#include <linux/fileattr.h>
#include <kunit/visibility.h>

#include "hfsplus_fs.h"
#include "hfsplus_raw.h"
#include "xattr.h"

static int hfsplus_read_folio(struct file *file, struct folio *folio)
{
	return block_read_full_folio(folio, hfsplus_get_block);
}

static void hfsplus_write_failed(struct address_space *mapping, loff_t to)
{
	struct inode *inode = mapping->host;

	if (to > inode->i_size) {
		truncate_pagecache(inode, inode->i_size);
		hfsplus_file_truncate(inode);
	}
}

int hfsplus_write_begin(const struct kiocb *iocb,
			struct address_space *mapping, loff_t pos,
			unsigned len, struct folio **foliop,
			void **fsdata)
{
	struct inode *inode = mapping->host;
	int ret;

	ret = cont_write_begin(iocb, mapping, pos, len, foliop, fsdata,
				hfsplus_get_block,
				&HFSPLUS_I(inode)->phys_size);
	if (unlikely(ret))
		hfsplus_write_failed(mapping, pos + len);

	return ret;
}

static sector_t hfsplus_bmap(struct address_space *mapping, sector_t block)
{
	return generic_block_bmap(mapping, block, hfsplus_get_block);
}

static bool hfsplus_release_folio(struct folio *folio, gfp_t mask)
{
	struct inode *inode = folio->mapping->host;
	struct super_block *sb = inode->i_sb;
	struct hfs_btree *tree;
	struct hfs_bnode *node;
	u32 nidx;
	int i;
	bool res = true;

	switch (inode->i_ino) {
	case HFSPLUS_EXT_CNID:
		tree = HFSPLUS_SB(sb)->ext_tree;
		break;
	case HFSPLUS_CAT_CNID:
		tree = HFSPLUS_SB(sb)->cat_tree;
		break;
	case HFSPLUS_ATTR_CNID:
		tree = HFSPLUS_SB(sb)->attr_tree;
		break;
	default:
		BUG();
		return false;
	}
	if (!tree)
		return false;
	if (tree->node_size >= PAGE_SIZE) {
		nidx = folio->index >>
			(tree->node_size_shift - PAGE_SHIFT);
		spin_lock(&tree->hash_lock);
		node = hfs_bnode_findhash(tree, nidx);
		if (!node)
			;
		else if (atomic_read(&node->refcnt))
			res = false;
		if (res && node) {
			hfs_bnode_unhash(node);
			hfs_bnode_free(node);
		}
		spin_unlock(&tree->hash_lock);
	} else {
		nidx = folio->index <<
			(PAGE_SHIFT - tree->node_size_shift);
		i = 1 << (PAGE_SHIFT - tree->node_size_shift);
		spin_lock(&tree->hash_lock);
		do {
			node = hfs_bnode_findhash(tree, nidx++);
			if (!node)
				continue;
			if (atomic_read(&node->refcnt)) {
				res = false;
				break;
			}
			hfs_bnode_unhash(node);
			hfs_bnode_free(node);
		} while (--i && nidx < tree->node_count);
		spin_unlock(&tree->hash_lock);
	}
	return res ? try_to_free_buffers(folio) : false;
}

static ssize_t hfsplus_direct_IO(struct kiocb *iocb, struct iov_iter *iter)
{
	struct file *file = iocb->ki_filp;
	struct address_space *mapping = file->f_mapping;
	struct inode *inode = mapping->host;
	loff_t isize;
	size_t count = iov_iter_count(iter);
	loff_t end = iocb->ki_pos + count;
	ssize_t ret;

	/*
	 * The hfsplus_get_block() only allows creating the next sequential block.
	 * For direct writes beyond EOF, expand the file first.
	 */
	if (iov_iter_rw(iter) == WRITE && iocb->ki_pos > i_size_read(inode)) {
		loff_t start_off, end_off;
		loff_t start_page, end_page;

		isize = i_size_read(inode);

		/*
		 * Wait for any in-flight DIO on this inode to finish before
		 * calling generic_cont_expand_simple().
		 */
		inode_dio_wait(inode);

		ret = generic_cont_expand_simple(inode, iocb->ki_pos);
		if (ret)
			return ret;

		start_off = isize;
		end_off = (end > 0) ? end - 1 : end;

		ret = filemap_write_and_wait_range(mapping, start_off, end_off);
		if (ret)
			return ret;

		start_page = start_off >> PAGE_SHIFT;
		end_page = end_off >> PAGE_SHIFT;

		invalidate_inode_pages2_range(mapping, start_page, end_page);
	}

	ret = blockdev_direct_IO(iocb, inode, iter, hfsplus_get_block);

	/*
	 * In case of error extending write may have instantiated a few
	 * blocks outside i_size. Trim these off again.
	 */
	if (unlikely(iov_iter_rw(iter) == WRITE && ret < 0)) {
		isize = i_size_read(inode);

		if (end > isize)
			hfsplus_write_failed(mapping, end);
	}

	return ret;
}

static int hfsplus_writepages(struct address_space *mapping,
			      struct writeback_control *wbc)
{
	return mpage_writepages(mapping, wbc, hfsplus_get_block);
}

const struct address_space_operations hfsplus_btree_aops = {
	.dirty_folio	= block_dirty_folio,
	.invalidate_folio = block_invalidate_folio,
	.read_folio	= hfsplus_read_folio,
	.writepages	= hfsplus_writepages,
	.write_begin	= hfsplus_write_begin,
	.write_end	= generic_write_end,
	.migrate_folio	= buffer_migrate_folio,
	.bmap		= hfsplus_bmap,
	.release_folio	= hfsplus_release_folio,
};

const struct address_space_operations hfsplus_aops = {
	.dirty_folio	= block_dirty_folio,
	.invalidate_folio = block_invalidate_folio,
	.read_folio	= hfsplus_read_folio,
	.write_begin	= hfsplus_write_begin,
	.write_end	= generic_write_end,
	.bmap		= hfsplus_bmap,
	.direct_IO	= hfsplus_direct_IO,
	.writepages	= hfsplus_writepages,
	.migrate_folio	= buffer_migrate_folio,
};

const struct dentry_operations hfsplus_dentry_operations = {
	.d_hash       = hfsplus_hash_dentry,
	.d_compare    = hfsplus_compare_dentry,
};

static int hfsplus_get_perms(struct inode *inode,
			     struct hfsplus_perm *perms, int dir)
{
	struct hfsplus_sb_info *sbi = HFSPLUS_SB(inode->i_sb);
	u16 mode;

	mode = be16_to_cpu(perms->mode);
	if (dir) {
		if (mode && !S_ISDIR(mode))
			goto bad_type;
	} else if (mode) {
		switch (mode & S_IFMT) {
		case S_IFREG:
		case S_IFLNK:
		case S_IFCHR:
		case S_IFBLK:
		case S_IFIFO:
		case S_IFSOCK:
			break;
		default:
			goto bad_type;
		}
	}

	i_uid_write(inode, be32_to_cpu(perms->owner));
	if ((test_bit(HFSPLUS_SB_UID, &sbi->flags)) || (!i_uid_read(inode) && !mode))
		inode->i_uid = sbi->uid;

	i_gid_write(inode, be32_to_cpu(perms->group));
	if ((test_bit(HFSPLUS_SB_GID, &sbi->flags)) || (!i_gid_read(inode) && !mode))
		inode->i_gid = sbi->gid;

	if (dir) {
		mode = mode ? (mode & S_IALLUGO) : (S_IRWXUGO & ~(sbi->umask));
		mode |= S_IFDIR;
	} else if (!mode)
		mode = S_IFREG | ((S_IRUGO|S_IWUGO) & ~(sbi->umask));
	inode->i_mode = mode;

	HFSPLUS_I(inode)->userflags = perms->userflags;
	if (perms->rootflags & HFSPLUS_FLG_IMMUTABLE)
		inode->i_flags |= S_IMMUTABLE;
	else
		inode->i_flags &= ~S_IMMUTABLE;
	if (perms->rootflags & HFSPLUS_FLG_APPEND)
		inode->i_flags |= S_APPEND;
	else
		inode->i_flags &= ~S_APPEND;
	return 0;
bad_type:
	pr_err("invalid file type 0%04o for inode %llu\n", mode, inode->i_ino);
	return -EIO;
}

static int hfsplus_file_open(struct inode *inode, struct file *file)
{
	if (HFSPLUS_IS_RSRC(inode))
		inode = HFSPLUS_I(inode)->rsrc_inode;
	if (!(file->f_flags & O_LARGEFILE) && i_size_read(inode) > MAX_NON_LFS)
		return -EOVERFLOW;
	atomic_inc(&HFSPLUS_I(inode)->opencnt);
	return 0;
}

static int hfsplus_file_release(struct inode *inode, struct file *file)
{
	struct hfsplus_sb_info *sbi = HFSPLUS_SB(inode->i_sb);

	if (HFSPLUS_IS_RSRC(inode))
		inode = HFSPLUS_I(inode)->rsrc_inode;
	if (atomic_dec_and_test(&HFSPLUS_I(inode)->opencnt)) {
		inode_lock(inode);
		hfsplus_file_truncate(inode);
		if (inode->i_flags & S_DEAD) {
			/*
			 * Deleting the catalog record changes the hidden
			 * directory, and hfsplus_delete_inode() changes
			 * file_count: both are protected by vh_mutex.
			 */
			mutex_lock(&sbi->vh_mutex);
			hfsplus_delete_cat(inode->i_ino, sbi->hidden_dir, NULL);
			hfsplus_delete_inode(inode);
			mutex_unlock(&sbi->vh_mutex);
		}
		inode_unlock(inode);
	}
	return 0;
}

static int hfsplus_setattr(const struct mnt_idmap *idmap,
			   struct dentry *dentry, struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	int error;

	error = setattr_prepare(&nop_mnt_idmap, dentry, attr);
	if (error)
		return error;

	if ((attr->ia_valid & ATTR_SIZE) &&
	    attr->ia_size != i_size_read(inode)) {
		inode_dio_wait(inode);
		if (attr->ia_size > inode->i_size) {
			error = generic_cont_expand_simple(inode,
							   attr->ia_size);
			if (error)
				return error;
		}
		truncate_setsize(inode, attr->ia_size);
		hfsplus_file_truncate(inode);
		inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
	}

	setattr_copy(&nop_mnt_idmap, inode, attr);
	mark_inode_dirty(inode);

	return 0;
}

int hfsplus_getattr(const struct mnt_idmap *idmap, const struct path *path,
		    struct kstat *stat, u32 request_mask,
		    unsigned int query_flags)
{
	struct inode *inode = d_inode(path->dentry);
	struct hfsplus_inode_info *hip = HFSPLUS_I(inode);

	if (request_mask & STATX_BTIME) {
		stat->result_mask |= STATX_BTIME;
		stat->btime.tv_sec = hip->birthdate;
		stat->btime.tv_nsec = 0;
	}

	if (inode->i_flags & S_APPEND)
		stat->attributes |= STATX_ATTR_APPEND;
	if (inode->i_flags & S_IMMUTABLE)
		stat->attributes |= STATX_ATTR_IMMUTABLE;
	if (hip->userflags & HFSPLUS_FLG_NODUMP)
		stat->attributes |= STATX_ATTR_NODUMP;

	stat->attributes_mask |= STATX_ATTR_APPEND | STATX_ATTR_IMMUTABLE |
				 STATX_ATTR_NODUMP;

	generic_fillattr(&nop_mnt_idmap, request_mask, inode, stat);
	return 0;
}

int hfsplus_file_fsync(struct file *file, loff_t start, loff_t end,
		       int datasync)
{
	struct inode *inode = file->f_mapping->host;
	struct hfsplus_inode_info *hip = HFSPLUS_I(inode);
	struct super_block *sb = inode->i_sb;
	struct hfsplus_sb_info *sbi = HFSPLUS_SB(inode->i_sb);
	struct hfsplus_vh *vhdr = sbi->s_vhdr;
	int error = 0, error2;

	hfs_dbg("inode->i_ino %llu, start %llu, end %llu\n",
		inode->i_ino, start, end);

	error = file_write_and_wait_range(file, start, end);
	if (error)
		return error;

	/*
	 * Sync inode metadata into the catalog and extent trees.
	 */
	sync_inode_metadata(inode, 1);

	/*
	 * And explicitly write out the btrees.
	 */
	if (test_and_clear_bit(HFSPLUS_I_CAT_DIRTY,
				&HFSPLUS_I(HFSPLUS_CAT_TREE_I(sb))->flags)) {
		clear_bit(HFSPLUS_I_CAT_DIRTY, &hip->flags);
		error = filemap_write_and_wait(sbi->cat_tree->inode->i_mapping);
	}

	if (test_and_clear_bit(HFSPLUS_I_EXT_DIRTY,
				&HFSPLUS_I(HFSPLUS_EXT_TREE_I(sb))->flags)) {
		clear_bit(HFSPLUS_I_EXT_DIRTY, &hip->flags);
		error2 =
			filemap_write_and_wait(sbi->ext_tree->inode->i_mapping);
		if (!error)
			error = error2;
	}

	if (sbi->attr_tree) {
		if (test_and_clear_bit(HFSPLUS_I_ATTR_DIRTY,
				&HFSPLUS_I(HFSPLUS_ATTR_TREE_I(sb))->flags)) {
			clear_bit(HFSPLUS_I_ATTR_DIRTY, &hip->flags);
			error2 =
				filemap_write_and_wait(
					    sbi->attr_tree->inode->i_mapping);
			if (!error)
				error = error2;
		}
	} else {
		if (test_and_clear_bit(HFSPLUS_I_ATTR_DIRTY, &hip->flags))
			pr_err("sync non-existent attributes tree\n");
	}

	if (test_and_clear_bit(HFSPLUS_I_ALLOC_DIRTY,
				&HFSPLUS_I(sbi->alloc_file.inode)->flags)) {
		clear_bit(HFSPLUS_I_ALLOC_DIRTY, &hip->flags);
		error2 = filemap_write_and_wait(sbi->alloc_file.inode->i_mapping);
		if (!error)
			error = error2;
	}

	mutex_lock(&sbi->vh_mutex);
	hfsplus_prepare_volume_header_for_commit(vhdr);
	mutex_unlock(&sbi->vh_mutex);

	error2 = hfsplus_commit_superblock(inode->i_sb);
	if (!error)
		error = error2;

	if (!test_bit(HFSPLUS_SB_NOBARRIER, &sbi->flags))
		blkdev_issue_flush(inode->i_sb->s_bdev);

	return error;
}

static const struct inode_operations hfsplus_file_inode_operations = {
	.setattr	= hfsplus_setattr,
	.getattr	= hfsplus_getattr,
	.listxattr	= hfsplus_listxattr,
	.fileattr_get	= hfsplus_fileattr_get,
	.fileattr_set	= hfsplus_fileattr_set,
};

static const struct inode_operations hfsplus_symlink_inode_operations = {
	.get_link	= page_get_link,
	.setattr	= hfsplus_setattr,
	.getattr	= hfsplus_getattr,
	.listxattr	= hfsplus_listxattr,
};

static const struct inode_operations hfsplus_special_inode_operations = {
	.setattr	= hfsplus_setattr,
	.getattr	= hfsplus_getattr,
	.listxattr	= hfsplus_listxattr,
};

static const struct file_operations hfsplus_file_operations = {
	.llseek		= generic_file_llseek,
	.read_iter	= generic_file_read_iter,
	.write_iter	= generic_file_write_iter,
	.mmap_prepare	= generic_file_mmap_prepare,
	.splice_read	= filemap_splice_read,
	.splice_write	= iter_file_splice_write,
	.fsync		= hfsplus_file_fsync,
	.open		= hfsplus_file_open,
	.release	= hfsplus_file_release,
	.unlocked_ioctl = hfsplus_ioctl,
};

struct inode *hfsplus_new_inode(struct super_block *sb, struct inode *dir,
				umode_t mode)
{
	struct hfsplus_sb_info *sbi = HFSPLUS_SB(sb);
	struct inode *inode = new_inode(sb);
	struct hfsplus_inode_info *hip;

	if (!inode)
		return NULL;

	inode->i_ino = sbi->next_cnid++;
	inode_init_owner(&nop_mnt_idmap, inode, dir, mode);
	set_nlink(inode, 1);
	simple_inode_init_ts(inode);

	hip = HFSPLUS_I(inode);
	mutex_init(&hip->extents_lock);
	atomic_set(&hip->opencnt, 0);
	hip->extent_state = 0;
	hip->flags = 0;
	hip->userflags = 0;
	hip->subfolders = 0;
	memset(hip->first_extents, 0, sizeof(hfsplus_extent_rec));
	memset(hip->cached_extents, 0, sizeof(hfsplus_extent_rec));
	hip->alloc_blocks = 0;
	hip->first_blocks = 0;
	hip->cached_start = 0;
	hip->cached_blocks = 0;
	hip->phys_size = 0;
	hip->fs_blocks = 0;
	hip->rsrc_inode = NULL;
	if (S_ISDIR(inode->i_mode)) {
		inode->i_size = 2;
		sbi->folder_count++;
		inode->i_op = &hfsplus_dir_inode_operations;
		inode->i_fop = &hfsplus_dir_operations;
	} else if (S_ISREG(inode->i_mode)) {
		sbi->file_count++;
		inode->i_op = &hfsplus_file_inode_operations;
		inode->i_fop = &hfsplus_file_operations;
		inode->i_mapping->a_ops = &hfsplus_aops;
		hip->clump_blocks = sbi->data_clump_blocks;
	} else if (S_ISLNK(inode->i_mode)) {
		sbi->file_count++;
		inode->i_op = &hfsplus_symlink_inode_operations;
		inode_nohighmem(inode);
		inode->i_mapping->a_ops = &hfsplus_aops;
		hip->clump_blocks = 1;
	} else if (S_ISCHR(inode->i_mode) || S_ISBLK(inode->i_mode) ||
		   S_ISFIFO(inode->i_mode) || S_ISSOCK(inode->i_mode)) {
		sbi->file_count++;
		inode->i_op = &hfsplus_special_inode_operations;
	} else
		sbi->file_count++;

	insert_inode_hash(inode);
	mark_inode_dirty(inode);
	hfsplus_mark_mdb_dirty(sb);

	return inode;
}

void hfsplus_delete_inode(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;

	if (S_ISDIR(inode->i_mode)) {
		HFSPLUS_SB(sb)->folder_count--;
		hfsplus_mark_mdb_dirty(sb);
		return;
	}
	HFSPLUS_SB(sb)->file_count--;
	if (S_ISREG(inode->i_mode)) {
		if (!inode->i_nlink) {
			inode->i_size = 0;
			hfsplus_file_truncate(inode);
		}
	} else if (S_ISLNK(inode->i_mode)) {
		inode->i_size = 0;
		hfsplus_file_truncate(inode);
	}
	hfsplus_mark_mdb_dirty(sb);
}

void hfsplus_inode_read_fork(struct inode *inode, struct hfsplus_fork_raw *fork)
{
	struct super_block *sb = inode->i_sb;
	struct hfsplus_sb_info *sbi = HFSPLUS_SB(sb);
	struct hfsplus_inode_info *hip = HFSPLUS_I(inode);
	u32 count;
	int i;

	memcpy(&hip->first_extents, &fork->extents, sizeof(hfsplus_extent_rec));
	for (count = 0, i = 0; i < 8; i++)
		count += be32_to_cpu(fork->extents[i].block_count);
	hip->first_blocks = count;
	memset(hip->cached_extents, 0, sizeof(hfsplus_extent_rec));
	hip->cached_start = 0;
	hip->cached_blocks = 0;

	hip->alloc_blocks = be32_to_cpu(fork->total_blocks);
	hip->phys_size = inode->i_size = be64_to_cpu(fork->total_size);
	hip->fs_blocks =
		(inode->i_size + sb->s_blocksize - 1) >> sb->s_blocksize_bits;
	inode_set_bytes(inode, hip->fs_blocks << sb->s_blocksize_bits);
	hip->clump_blocks =
		be32_to_cpu(fork->clump_size) >> sbi->alloc_blksz_shift;
	if (!hip->clump_blocks) {
		hip->clump_blocks = HFSPLUS_IS_RSRC(inode) ?
			sbi->rsrc_clump_blocks :
			sbi->data_clump_blocks;
	}
}

void hfsplus_inode_write_fork(struct inode *inode,
		struct hfsplus_fork_raw *fork)
{
	memcpy(&fork->extents, &HFSPLUS_I(inode)->first_extents,
	       sizeof(hfsplus_extent_rec));
	fork->total_size = cpu_to_be64(inode->i_size);
	fork->total_blocks = cpu_to_be32(HFSPLUS_I(inode)->alloc_blocks);
}

/*
 * hfsplus_read_timestamp - convert on-disk timestamp into 1970-base one
 * @sb: superblock
 * @cnid: catalog record ID
 * @name: name of internal xattr that can keep the real timestamp
 * @mt: on-disk timestamp
 * @ut: pointer on converted timestamp [out]
 * @has_xattr: pointer on flag that xattr exists [out]
 *
 * If on-disk timestamp is equal to HFSPLUS_EXT_TIMESTAMP_MARK, then
 * the real timestamp (after February 2040) could be stored in
 * the internal xattr. If the xattr is absent (for example, the record
 * has been created by Mac OS X), then HFS_MAX_TIMESTAMP_SECS is used.
 */
int hfsplus_read_timestamp(struct super_block *sb, u32 cnid,
			   const char *name, __be32 mt,
			   time64_t *ut, bool *has_xattr)
{
	time64_t timestamp;
	int err;

	*ut = __hfsp_mt2ut(mt);
	*has_xattr = false;

	if (!hfsp_mt_is_ext_timestamp(mt))
		return 0;

	err = hfsplus_get_timestamp_xattr(sb, cnid, name, &timestamp);
	if (err == -ENODATA || err == -EOPNOTSUPP) {
		/* timestamp is really equal to HFS_MAX_TIMESTAMP_SECS */
		return 0;
	} else if (unlikely(err)) {
		pr_warn("fail to extract timestamp: cnid %u, name %s, err %d\n",
			cnid, name, err);
		return err;
	}

	if (timestamp < HFS_MAX_TIMESTAMP_SECS) {
		pr_warn("invalid timestamp in xattr: cnid %u, name %s, timestamp %lld\n",
			cnid, name, timestamp);
		/* keep xattr to be deleted or overwritten */
		*has_xattr = true;
	} else {
		*ut = timestamp;
		*has_xattr = true;
	}

	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(hfsplus_read_timestamp);

static int hfsplus_inode_read_timestamps(struct inode *inode,
					 struct hfsplus_timestamps *timestamps)
{
	struct super_block *sb = inode->i_sb;
	struct hfsplus_inode_info *hip = HFSPLUS_I(inode);
	u32 cnid = inode->i_ino;
	struct timespec64 ts = {0};
	bool has_xattr;
	int res = 0;

	res = hfsplus_read_timestamp(sb, cnid,
				     XATTR_LINUX_ACCESS_DATE_NAME,
				     timestamps->access_date,
				     &ts.tv_sec, &has_xattr);
	if (res)
		goto finish_read_timestamps;

	inode_set_atime_to_ts(inode, ts);
	if (has_xattr)
		set_bit(HFSPLUS_I_ATIME_XATTR, &hip->flags);

	res = hfsplus_read_timestamp(sb, cnid,
				     XATTR_LINUX_CONTENT_MOD_DATE_NAME,
				     timestamps->content_mod_date,
				     &ts.tv_sec, &has_xattr);
	if (res)
		goto finish_read_timestamps;

	inode_set_mtime_to_ts(inode, ts);
	if (has_xattr)
		set_bit(HFSPLUS_I_MTIME_XATTR, &hip->flags);

	res = hfsplus_read_timestamp(sb, cnid,
				     XATTR_LINUX_ATTRIBUTE_MOD_DATE_NAME,
				     timestamps->attribute_mod_date,
				     &ts.tv_sec, &has_xattr);
	if (res)
		goto finish_read_timestamps;

	inode_set_ctime_to_ts(inode, ts);
	if (has_xattr)
		set_bit(HFSPLUS_I_CTIME_XATTR, &hip->flags);

	res = hfsplus_read_timestamp(sb, cnid,
				     XATTR_LINUX_CREATE_DATE_NAME,
				     timestamps->create_date,
				     &hip->birthdate, &has_xattr);
	if (res)
		goto finish_read_timestamps;

	hip->create_date = timestamps->create_date;

finish_read_timestamps:
	return res;
}

static inline void
hfsplus_copy_folder2timestamps(struct hfsplus_cat_folder *folder,
				struct hfsplus_timestamps *timestamps)
{
	timestamps->create_date = folder->create_date;
	timestamps->content_mod_date = folder->content_mod_date;
	timestamps->attribute_mod_date = folder->attribute_mod_date;
	timestamps->access_date = folder->access_date;
	timestamps->backup_date = folder->backup_date;
}

static inline void
hfsplus_copy_file2timestamps(struct hfsplus_cat_file *file,
			     struct hfsplus_timestamps *timestamps)
{
	timestamps->create_date = file->create_date;
	timestamps->content_mod_date = file->content_mod_date;
	timestamps->attribute_mod_date = file->attribute_mod_date;
	timestamps->access_date = file->access_date;
	timestamps->backup_date = file->backup_date;
}

int hfsplus_cat_read_inode(struct inode *inode, struct hfs_find_data *fd)
{
	hfsplus_cat_entry entry;
	struct hfsplus_timestamps timestamps = {0};
	int res = 0;
	u16 type;

	type = hfs_bnode_read_u16(fd->bnode, fd->entryoffset);

	HFSPLUS_I(inode)->linkid = 0;
	if (type == HFSPLUS_FOLDER) {
		struct hfsplus_cat_folder *folder = &entry.folder;

		if (fd->entrylength < sizeof(struct hfsplus_cat_folder)) {
			pr_err("bad catalog folder entry\n");
			res = -EIO;
			goto out;
		}
		hfs_bnode_read(fd->bnode, &entry, fd->entryoffset,
					sizeof(struct hfsplus_cat_folder));
		res = hfsplus_get_perms(inode, &folder->permissions, 1);
		if (res)
			goto out;
		set_nlink(inode, 1);
		inode->i_size = 2 + be32_to_cpu(folder->valence);

		hfsplus_copy_folder2timestamps(folder, &timestamps);
		res = hfsplus_inode_read_timestamps(inode, &timestamps);
		if (res) {
			res = -EIO;
			goto out;
		}

		HFSPLUS_I(inode)->fs_blocks = 0;
		if (folder->flags & cpu_to_be16(HFSPLUS_HAS_FOLDER_COUNT)) {
			HFSPLUS_I(inode)->subfolders =
				be32_to_cpu(folder->subfolders);
		}
		inode->i_op = &hfsplus_dir_inode_operations;
		inode->i_fop = &hfsplus_dir_operations;
	} else if (type == HFSPLUS_FILE) {
		struct hfsplus_cat_file *file = &entry.file;

		if (fd->entrylength < sizeof(struct hfsplus_cat_file)) {
			pr_err("bad catalog file entry\n");
			res = -EIO;
			goto out;
		}
		hfs_bnode_read(fd->bnode, &entry, fd->entryoffset,
					sizeof(struct hfsplus_cat_file));

		hfsplus_inode_read_fork(inode, HFSPLUS_IS_RSRC(inode) ?
					&file->rsrc_fork : &file->data_fork);
		res = hfsplus_get_perms(inode, &file->permissions, 0);
		if (res)
			goto out;
		set_nlink(inode, 1);
		if (S_ISREG(inode->i_mode)) {
			if (file->permissions.dev)
				set_nlink(inode,
					  be32_to_cpu(file->permissions.dev));
			inode->i_op = &hfsplus_file_inode_operations;
			inode->i_fop = &hfsplus_file_operations;
			inode->i_mapping->a_ops = &hfsplus_aops;
		} else if (S_ISLNK(inode->i_mode)) {
			inode->i_op = &hfsplus_symlink_inode_operations;
			inode_nohighmem(inode);
			inode->i_mapping->a_ops = &hfsplus_aops;
		} else {
			inode->i_op = &hfsplus_special_inode_operations;
			init_special_inode(inode, inode->i_mode,
					   be32_to_cpu(file->permissions.dev));
		}

		hfsplus_copy_file2timestamps(file, &timestamps);
		res = hfsplus_inode_read_timestamps(inode, &timestamps);
		if (res) {
			res = -EIO;
			goto out;
		}
	} else {
		pr_err("bad catalog entry used to create inode\n");
		res = -EIO;
	}
out:
	return res;
}

struct hfsplus_xattr_changes {
	bool added;
	bool removed;
};

/*
 * Convert @ts into on-disk timestamp. The timestamp after February 2040
 * is stored as HFSPLUS_EXT_TIMESTAMP_MARK with the real value in
 * the internal xattr @name. The stale xattr is removed if timestamp
 * becomes representable by on-disk field.
 */
static int hfsplus_inode_save_timestamp(struct inode *inode,
					const char *name, int xattr_bit,
					struct timespec64 ts, __be32 *date,
					struct hfsplus_xattr_changes *xattr)
{
	struct hfsplus_inode_info *hip = HFSPLUS_I(inode);
	time64_t stored;
	int err;

	*date = __hfsp_ut2mt(ts.tv_sec);

	if (hfsp_ut_needs_xattr(ts.tv_sec)) {
		/* don't rewrite xattr if nothing has been changed */
		if (test_bit(xattr_bit, &hip->flags)) {
			err = hfsplus_get_timestamp_xattr(inode->i_sb,
							  inode->i_ino,
							  name,
							  &stored);
			if (!err && stored == ts.tv_sec)
				return 0;
		}

		err = hfsplus_set_timestamp_xattr(inode, inode->i_ino,
						  name, ts.tv_sec);
		if (err) {
			clear_bit(xattr_bit, &hip->flags);
			return err;
		}

		set_bit(xattr_bit, &hip->flags);
		xattr->added = true;
	} else if (test_bit(xattr_bit, &hip->flags)) {
		err = hfsplus_remove_timestamp_xattr(inode, name);
		if (err)
			return err;

		clear_bit(xattr_bit, &hip->flags);
		xattr->removed = true;
	}

	return 0;
}

static void hfsplus_inode_save_timestamps(struct inode *inode,
					  struct hfsplus_timestamps *timestamps,
					  struct hfsplus_xattr_changes *changes)
{
	int res;

	/*
	 * Failure of xattr operation is not critical. The timestamp
	 * is clamped by HFS_MAX_TIMESTAMP_SECS in such case.
	 * But the rest of the catalog record must be saved anyway.
	 */

	res = hfsplus_inode_save_timestamp(inode,
					   XATTR_LINUX_ACCESS_DATE_NAME,
					   HFSPLUS_I_ATIME_XATTR,
					   inode_get_atime(inode),
					   &timestamps->access_date,
					   changes);
	if (res) {
		pr_warn_ratelimited("fail to save access date: ino %llu, err %d\n",
				    inode->i_ino, res);
	}

	res = hfsplus_inode_save_timestamp(inode,
					   XATTR_LINUX_CONTENT_MOD_DATE_NAME,
					   HFSPLUS_I_MTIME_XATTR,
					   inode_get_mtime(inode),
					   &timestamps->content_mod_date,
					   changes);
	if (res) {
		pr_warn_ratelimited("fail to save content mod date: ino %llu, err %d\n",
				    inode->i_ino, res);
	}

	res = hfsplus_inode_save_timestamp(inode,
					   XATTR_LINUX_ATTRIBUTE_MOD_DATE_NAME,
					   HFSPLUS_I_CTIME_XATTR,
					   inode_get_ctime(inode),
					   &timestamps->attribute_mod_date,
					   changes);
	if (res) {
		pr_warn_ratelimited("fail to save attribute mod date: ino %llu, err %d\n",
				    inode->i_ino, res);
	}
}

static inline __be16
hfsplus_update_xattr_exists_flag(struct inode *inode, __be16 flags,
				 struct hfsplus_xattr_changes *xattr)
{
	if (xattr->added)
		flags |= cpu_to_be16(HFSPLUS_XATTR_EXISTS);
	else if (xattr->removed && !hfsplus_attr_exists(inode, NULL))
		flags &= cpu_to_be16(~HFSPLUS_XATTR_EXISTS);

	return flags;
}

int hfsplus_cat_write_inode(struct inode *inode)
{
	struct inode *main_inode = inode;
	struct hfs_btree *tree = HFSPLUS_SB(inode->i_sb)->cat_tree;
	struct hfs_find_data fd;
	hfsplus_cat_entry entry;
	struct hfsplus_timestamps timestamps = {0};
	struct hfsplus_xattr_changes changes = {0};
	int res = 0;

	hfs_dbg("inode->i_ino %llu\n", inode->i_ino);

	if (HFSPLUS_IS_RSRC(inode))
		main_inode = HFSPLUS_I(inode)->rsrc_inode;

	if (!main_inode->i_nlink)
		return 0;

	if (hfs_find_init(tree, &fd))
		/* panic? */
		return -EIO;

	if (hfsplus_find_cat(main_inode->i_sb, main_inode->i_ino, &fd))
		/* panic? */
		goto out;

	if (S_ISDIR(main_inode->i_mode)) {
		struct hfsplus_cat_folder *folder = &entry.folder;

		if (fd.entrylength < sizeof(struct hfsplus_cat_folder)) {
			pr_err("bad catalog folder entry\n");
			res = -EIO;
			goto out;
		}
		hfs_bnode_read(fd.bnode, &entry, fd.entryoffset,
					sizeof(struct hfsplus_cat_folder));
		/* simple node checks? */
		hfsplus_cat_set_perms(inode, &folder->permissions);

		hfsplus_inode_save_timestamps(inode, &timestamps, &changes);
		folder->access_date = timestamps.access_date;
		folder->content_mod_date = timestamps.content_mod_date;
		folder->attribute_mod_date = timestamps.attribute_mod_date;
		folder->flags = hfsplus_update_xattr_exists_flag(inode,
								 folder->flags,
								 &changes);

		folder->valence = cpu_to_be32(inode->i_size - 2);
		if (folder->flags & cpu_to_be16(HFSPLUS_HAS_FOLDER_COUNT)) {
			folder->subfolders =
				cpu_to_be32(HFSPLUS_I(inode)->subfolders);
		}
		hfs_bnode_write(fd.bnode, &entry, fd.entryoffset,
					 sizeof(struct hfsplus_cat_folder));
	} else if (HFSPLUS_IS_RSRC(inode)) {
		struct hfsplus_cat_file *file = &entry.file;
		hfs_bnode_read(fd.bnode, &entry, fd.entryoffset,
			       sizeof(struct hfsplus_cat_file));
		hfsplus_inode_write_fork(inode, &file->rsrc_fork);
		hfs_bnode_write(fd.bnode, &entry, fd.entryoffset,
				sizeof(struct hfsplus_cat_file));
	} else {
		struct hfsplus_cat_file *file = &entry.file;

		if (fd.entrylength < sizeof(struct hfsplus_cat_file)) {
			pr_err("bad catalog file entry\n");
			res = -EIO;
			goto out;
		}
		hfs_bnode_read(fd.bnode, &entry, fd.entryoffset,
					sizeof(struct hfsplus_cat_file));
		hfsplus_inode_write_fork(inode, &file->data_fork);
		hfsplus_cat_set_perms(inode, &file->permissions);
		if (HFSPLUS_FLG_IMMUTABLE &
				(file->permissions.rootflags |
					file->permissions.userflags))
			file->flags |= cpu_to_be16(HFSPLUS_FILE_LOCKED);
		else
			file->flags &= cpu_to_be16(~HFSPLUS_FILE_LOCKED);

		hfsplus_inode_save_timestamps(inode, &timestamps, &changes);
		file->access_date = timestamps.access_date;
		file->content_mod_date = timestamps.content_mod_date;
		file->attribute_mod_date = timestamps.attribute_mod_date;
		file->flags = hfsplus_update_xattr_exists_flag(inode,
							       file->flags,
							       &changes);

		hfs_bnode_write(fd.bnode, &entry, fd.entryoffset,
					 sizeof(struct hfsplus_cat_file));
	}

	res = hfs_btree_write(tree);
	if (res) {
		pr_err("b-tree write err: %d, ino %llu\n",
		       res, inode->i_ino);
		goto out;
	}

	set_bit(HFSPLUS_I_CAT_DIRTY,
		&HFSPLUS_I(HFSPLUS_CAT_TREE_I(inode->i_sb))->flags);
	set_bit(HFSPLUS_I_CAT_DIRTY, &HFSPLUS_I(inode)->flags);
out:
	hfs_find_exit(&fd);

	return res;
}

int hfsplus_fileattr_get(struct dentry *dentry, struct file_kattr *fa)
{
	struct inode *inode = d_inode(dentry);
	struct hfsplus_inode_info *hip = HFSPLUS_I(inode);
	struct hfsplus_sb_info *sbi = HFSPLUS_SB(inode->i_sb);
	unsigned int flags = 0;

	if (inode->i_flags & S_IMMUTABLE)
		flags |= FS_IMMUTABLE_FL;
	if (inode->i_flags & S_APPEND)
		flags |= FS_APPEND_FL;
	if (hip->userflags & HFSPLUS_FLG_NODUMP)
		flags |= FS_NODUMP_FL;
	if (test_bit(HFSPLUS_SB_CASEFOLD, &sbi->flags))
		flags |= FS_CASEFOLD_FL;

	fileattr_fill_flags(fa, flags);

	return 0;
}

int hfsplus_fileattr_set(const struct mnt_idmap *idmap,
			 struct dentry *dentry, struct file_kattr *fa)
{
	struct inode *inode = d_inode(dentry);
	struct hfsplus_inode_info *hip = HFSPLUS_I(inode);
	struct hfsplus_sb_info *sbi = HFSPLUS_SB(inode->i_sb);
	unsigned int allowed = FS_IMMUTABLE_FL | FS_APPEND_FL | FS_NODUMP_FL;
	unsigned int new_fl = 0;

	if (fileattr_has_fsx(fa))
		return -EOPNOTSUPP;

	/*
	 * FS_CASEFOLD_FL reflects HFSPLUS_SB_CASEFOLD, a mount-time
	 * property. Accept it as a no-op so chattr's RMW round-trip
	 * succeeds; reject any attempt to enable it on a volume that
	 * was not formatted case-insensitive.
	 */
	if (test_bit(HFSPLUS_SB_CASEFOLD, &sbi->flags))
		allowed |= FS_CASEFOLD_FL;

	/* don't silently ignore unsupported ext2 flags */
	if (fa->flags & ~allowed)
		return -EOPNOTSUPP;

	if (fa->flags & FS_IMMUTABLE_FL)
		new_fl |= S_IMMUTABLE;

	if (fa->flags & FS_APPEND_FL)
		new_fl |= S_APPEND;

	inode_set_flags(inode, new_fl, S_IMMUTABLE | S_APPEND);

	if (fa->flags & FS_NODUMP_FL)
		hip->userflags |= HFSPLUS_FLG_NODUMP;
	else
		hip->userflags &= ~HFSPLUS_FLG_NODUMP;

	inode_set_ctime_current(inode);
	mark_inode_dirty(inode);

	return 0;
}
