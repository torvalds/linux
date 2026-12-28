// SPDX-License-Identifier: GPL-2.0
/*
 * fs/f2fs/inline.c
 * Copyright (c) 2013, Intel Corporation
 * Authors: Huajun Li <huajun.li@intel.com>
 *          Haicheng Li <haicheng.li@intel.com>
 */

#include <linux/fs.h>
#include <linux/f2fs_fs.h>
#include <linux/fiemap.h>
#include <linux/fserror.h>

#include "f2fs.h"
#include "node.h"
#include <trace/events/f2fs.h>

static bool support_inline_data(struct inode *inode)
{
	if (f2fs_used_in_atomic_write(inode))
		return false;
	if (!S_ISREG(inode->i_mode) && !S_ISLNK(inode->i_mode))
		return false;
	if (i_size_read(inode) > MAX_INLINE_DATA(inode))
		return false;
	return true;
}

bool f2fs_may_inline_data(struct inode *inode)
{
	if (!support_inline_data(inode))
		return false;

	return !f2fs_post_read_required(inode);
}

static bool inode_has_blocks(struct inode *inode, struct f2fs_cached_block *ientry)
{
	int i;

	if (F2FS_HAS_BLOCKS(inode))
		return true;

	for (i = 0; i < DEF_NIDS_PER_INODE; i++) {
		if (F2FS_INODE_NIDS(F2FS_I_SB(inode), ientry)[i])
			return true;
	}
	return false;
}

bool f2fs_sanity_check_inline_data(struct inode *inode, struct f2fs_cached_block *ientry)
{
	if (!f2fs_has_inline_data(inode))
		return false;

	if (inode_has_blocks(inode, ientry))
		return true;

	if (!support_inline_data(inode))
		return true;

	/*
	 * used by sanity_check_inode(), when disk layout fields has not
	 * been synchronized to inmem fields.
	 */
	return (S_ISREG(inode->i_mode) &&
		(file_is_encrypt(inode) || file_is_verity(inode) ||
		(F2FS_I(inode)->i_flags & F2FS_COMPR_FL)));
}

bool f2fs_may_inline_dentry(struct inode *inode)
{
	if (!test_opt(F2FS_I_SB(inode), INLINE_DENTRY))
		return false;

	if (!S_ISDIR(inode->i_mode))
		return false;

	return true;
}

void f2fs_do_read_inline_data(struct folio *folio, struct f2fs_cached_block *ientry)
{
	struct inode *inode = folio->mapping->host;

	if (folio_test_uptodate(folio))
		return;

	f2fs_bug_on(F2FS_I_SB(inode), folio->index);

	folio_zero_segment(folio, MAX_INLINE_DATA(inode), folio_size(folio));

	/* Copy the whole inline data block */
	memcpy_to_folio(folio, 0, inline_data_addr(inode, ientry),
		       MAX_INLINE_DATA(inode));
	if (!folio_test_uptodate(folio))
		folio_mark_uptodate(folio);
}

void f2fs_truncate_inline_inode(struct inode *inode, struct f2fs_cached_block *ientry,
		u64 from)
{
	void *addr;

	if (from >= MAX_INLINE_DATA(inode))
		return;

	addr = inline_data_addr(inode, ientry);

	f2fs_cache_wait_writeback(ientry);
	memset(addr + from, 0, MAX_INLINE_DATA(inode) - from);
	f2fs_mark_cache_dirty(ientry);

	if (from == 0)
		clear_inode_flag(inode, FI_DATA_EXIST);
}

int f2fs_read_inline_data(struct inode *inode, struct folio *folio)
{
	struct f2fs_cached_block *ientry;

	ientry = f2fs_get_inode_cache(F2FS_I_SB(inode), inode->i_ino);
	if (IS_ERR(ientry)) {
		folio_unlock(folio);
		return PTR_ERR(ientry);
	}

	if (!f2fs_has_inline_data(inode)) {
		f2fs_put_cache(ientry, true);
		return -EAGAIN;
	}

	if (folio->index)
		folio_zero_segment(folio, 0, folio_size(folio));
	else
		f2fs_do_read_inline_data(folio, ientry);

	if (!folio_test_uptodate(folio))
		folio_mark_uptodate(folio);
	f2fs_put_cache(ientry, true);
	folio_unlock(folio);
	return 0;
}

int f2fs_convert_inline_folio(struct dnode_of_data *dn, struct folio *folio)
{
	struct f2fs_io_info fio = {
		.sbi = F2FS_I_SB(dn->inode),
		.ino = dn->inode->i_ino,
		.type = DATA,
		.op = REQ_OP_WRITE,
		.op_flags = REQ_SYNC | REQ_PRIO,
		.folio = folio,
		.folio_blkcnt = 1,
		.encrypted_page = NULL,
		.io_type = FS_DATA_IO,
	};
	struct node_info ni;
	int dirty, err;

	if (!f2fs_exist_data(dn->inode))
		goto clear_out;

	err = f2fs_reserve_block(dn, 0);
	if (err)
		return err;

	err = f2fs_get_node_info(fio.sbi, dn->nid, &ni, false);
	if (err) {
		f2fs_truncate_data_blocks_range(dn, 1);
		f2fs_put_dnode(dn);
		return err;
	}

	fio.version = ni.version;

	if (unlikely(dn->data_blkaddr != NEW_ADDR)) {
		f2fs_put_dnode(dn);
		set_sbi_flag(fio.sbi, SBI_NEED_FSCK);
		f2fs_warn(fio.sbi, "%s: corrupted inline inode ino=%llu, i_addr[0]:0x%x, run fsck to fix.",
			  __func__, dn->inode->i_ino, dn->data_blkaddr);
		f2fs_handle_error(fio.sbi, ERROR_INVALID_BLKADDR);
		fserror_report_file_metadata(dn->inode, -EFSCORRUPTED, GFP_NOFS);
		return -EFSCORRUPTED;
	}

	f2fs_bug_on(F2FS_F_SB(folio), folio_test_writeback(folio));

	f2fs_do_read_inline_data(folio, dn->inode_entry);
	f2fs_folio_mark_dirty(folio);

	/* clear dirty state */
	dirty = folio_clear_dirty_for_io(folio);

	/* write data page to try to make data consistent */
	folio_start_writeback(folio);
	fio.old_blkaddr = dn->data_blkaddr;
	set_inode_flag(dn->inode, FI_HOT_DATA);
	if (f2fs_is_multiblock_folio(fio.sbi, folio)) {
		struct f2fs_folio_state *ffs = f2fs_ffs_find_or_alloc(folio);

		atomic_inc(&ffs->write_blocks_pending);
	}
	f2fs_outplace_write_data(dn, &fio);
	/* Drop the pending write that a failed submission leaves behind. */
	if (!fio.submitted && f2fs_is_multiblock_folio(fio.sbi, folio))
		f2fs_ffs_put_write_pending(folio, 1);
	f2fs_folio_wait_writeback(folio, true, true);
	if (dirty) {
		/*
		 * The folio of inline data was dirtied without a folio state,
		 * so it was accounted as a whole.
		 */
		f2fs_account_dirty_blocks(dn->inode,
				-(int)f2fs_blocks_per_folio(fio.sbi, folio));
		f2fs_remove_dirty_inode(dn->inode);
	}

	/* this converted inline_data should be recovered. */
	set_inode_flag(dn->inode, FI_APPEND_WRITE);

	/* clear inline data and flag after data writeback */
	f2fs_truncate_inline_inode(dn->inode, dn->inode_entry, 0);
	f2fs_cache_clear_inline(dn->inode_entry);
clear_out:
	stat_dec_inline_inode(dn->inode);
	clear_inode_flag(dn->inode, FI_INLINE_DATA);
	f2fs_put_dnode(dn);
	return 0;
}

int f2fs_convert_inline_inode(struct inode *inode)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct dnode_of_data dn;
	struct f2fs_lock_context lc;
	struct f2fs_cached_block *ientry;
	struct folio *folio;
	int err = 0;

	if (f2fs_hw_is_readonly(sbi) || f2fs_readonly(sbi->sb))
		return -EROFS;

	if (!f2fs_has_inline_data(inode))
		return 0;

	err = f2fs_dquot_initialize(inode);
	if (err)
		return err;

	folio = f2fs_grab_cache_folio(inode->i_mapping, 0, false);
	if (IS_ERR(folio))
		return PTR_ERR(folio);

	f2fs_lock_op(sbi, &lc);

	ientry = f2fs_get_inode_cache(sbi, inode->i_ino);
	if (IS_ERR(ientry)) {
		err = PTR_ERR(ientry);
		goto out;
	}

	set_new_dnode(&dn, inode, ientry, ientry, 0);

	if (f2fs_has_inline_data(inode))
		err = f2fs_convert_inline_folio(&dn, folio);

	f2fs_put_dnode(&dn);
out:
	f2fs_unlock_op(sbi, &lc);

	f2fs_folio_put(folio, true);

	if (!err)
		f2fs_balance_fs(sbi, dn.node_changed);

	return err;
}

int f2fs_write_inline_data(struct inode *inode, struct folio *folio)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct f2fs_cached_block *ientry;

	ientry = f2fs_get_inode_cache(sbi, inode->i_ino);
	if (IS_ERR(ientry))
		return PTR_ERR(ientry);

	if (!f2fs_has_inline_data(inode)) {
		f2fs_put_cache(ientry, true);
		return -EAGAIN;
	}

	f2fs_bug_on(F2FS_I_SB(inode), folio->index);

	f2fs_cache_wait_writeback(ientry);
	memcpy_from_folio(inline_data_addr(inode, ientry),
			 folio, 0, MAX_INLINE_DATA(inode));
	f2fs_mark_cache_dirty(ientry);

	f2fs_clear_page_cache_dirty_tag(folio);

	set_inode_flag(inode, FI_APPEND_WRITE);
	set_inode_flag(inode, FI_DATA_EXIST);

	f2fs_cache_clear_inline(ientry);
	f2fs_put_cache(ientry, true);
	return 0;
}

int f2fs_recover_inline_data(struct inode *inode, struct f2fs_cached_block *entry)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct f2fs_inode *ri = NULL;
	void *src_addr, *dst_addr;

	/*
	 * The inline_data recovery policy is as follows.
	 * [prev.] [next] of inline_data flag
	 *    o       o  -> recover inline_data
	 *    o       x  -> remove inline_data, and then recover data blocks
	 *    x       o  -> remove data blocks, and then recover inline_data
	 *    x       x  -> recover data blocks
	 */
	if (IS_INODE(F2FS_I_SB(inode), entry))
		ri = &CACHED_NODE(entry)->i;

	if (f2fs_has_inline_data(inode) &&
			ri && (ri->i_inline & F2FS_INLINE_DATA)) {
		struct f2fs_cached_block *ientry;

process_inline:
		ientry = f2fs_get_inode_cache(sbi, inode->i_ino);
		if (IS_ERR(ientry))
			return PTR_ERR(ientry);

		f2fs_cache_wait_writeback(ientry);

		src_addr = inline_data_addr(inode, entry);
		dst_addr = inline_data_addr(inode, ientry);
		memcpy(dst_addr, src_addr, MAX_INLINE_DATA(inode));

		set_inode_flag(inode, FI_INLINE_DATA);
		set_inode_flag(inode, FI_DATA_EXIST);

		f2fs_mark_cache_dirty(ientry);
		f2fs_put_cache(ientry, true);
		return 1;
	}

	if (f2fs_has_inline_data(inode)) {
		struct f2fs_cached_block *ientry = f2fs_get_inode_cache(sbi, inode->i_ino);

		if (IS_ERR(ientry))
			return PTR_ERR(ientry);
		f2fs_truncate_inline_inode(inode, ientry, 0);
		stat_dec_inline_inode(inode);
		clear_inode_flag(inode, FI_INLINE_DATA);
		f2fs_put_cache(ientry, true);
	} else if (ri && (ri->i_inline & F2FS_INLINE_DATA)) {
		int ret;

		ret = f2fs_truncate_blocks(inode, 0, false);
		if (ret)
			return ret;
		stat_inc_inline_inode(inode);
		goto process_inline;
	}
	return 0;
}

struct f2fs_dir_entry *f2fs_find_in_inline_dir(struct inode *dir,
					const struct f2fs_filename *fname,
					void **dentry_block,
					bool use_hash)
{
	struct f2fs_sb_info *sbi = F2FS_SB(dir->i_sb);
	struct f2fs_dir_entry *de;
	struct f2fs_dentry_ptr d;
	struct f2fs_cached_block *ientry;
	void *inline_dentry;

	ientry = f2fs_get_inode_cache(sbi, dir->i_ino);
	if (IS_ERR(ientry)) {
		*dentry_block = ientry;
		return NULL;
	}

	inline_dentry = inline_data_addr(dir, ientry);

	make_dentry_ptr_inline(dir, &d, inline_dentry);
	de = f2fs_find_target_dentry(&d, fname, NULL, use_hash);
	f2fs_unlock_cache(ientry);
	if (IS_ERR(de)) {
		*dentry_block = ERR_CAST(de);
		de = NULL;
	}
	if (de)
		*dentry_block = f2fs_cache_make_dentry_block(ientry);
	else
		f2fs_put_cache(ientry, false);

	return de;
}

int f2fs_make_empty_inline_dir(struct inode *inode, struct inode *parent,
					struct f2fs_cached_block *ientry)
{
	struct f2fs_dentry_ptr d;
	void *inline_dentry;

	inline_dentry = inline_data_addr(inode, ientry);

	make_dentry_ptr_inline(inode, &d, inline_dentry);
	f2fs_do_make_empty_dir(inode, parent, &d);

	f2fs_mark_cache_dirty(ientry);

	/* update i_size to MAX_INLINE_DATA */
	if (i_size_read(inode) < MAX_INLINE_DATA(inode))
		f2fs_i_size_write(inode, MAX_INLINE_DATA(inode));
	return 0;
}

/*
 * NOTE: ipage is grabbed by caller, but if any error occurs, we should
 * release ipage in this function.
 */
static int f2fs_move_inline_dirents(struct inode *dir,
			struct f2fs_cached_block *ientry,
			void *inline_dentry)
{
	struct folio *folio;
	struct dnode_of_data dn;
	void *dentry_blk;
	struct f2fs_dentry_ptr src, dst;
	int err;

	folio = f2fs_grab_cache_folio(dir->i_mapping, 0, true);
	if (IS_ERR(folio)) {
		f2fs_put_cache(ientry, true);
		return PTR_ERR(folio);
	}

	set_new_dnode(&dn, dir, ientry, NULL, 0);
	err = f2fs_reserve_block(&dn, 0);
	if (err)
		goto out;

	if (unlikely(dn.data_blkaddr != NEW_ADDR)) {
		f2fs_put_dnode(&dn);
		set_sbi_flag(F2FS_F_SB(folio), SBI_NEED_FSCK);
		f2fs_warn(F2FS_F_SB(folio), "%s: corrupted inline inode ino=%llu, i_addr[0]:0x%x, run fsck to fix.",
			  __func__, dir->i_ino, dn.data_blkaddr);
		f2fs_handle_error(F2FS_F_SB(folio), ERROR_INVALID_BLKADDR);
		err = -EFSCORRUPTED;
		fserror_report_file_metadata(dn.inode, err, GFP_NOFS);
		goto out;
	}

	f2fs_folio_wait_writeback(folio, true, true);

	dentry_blk = folio_address(folio);

	/*
	 * Start by zeroing the full block, to ensure that all unused space is
	 * zeroed and no uninitialized memory is leaked to disk.
	 */
	memset(dentry_blk, 0, F2FS_BLKSIZE(F2FS_I_SB(dir)));

	make_dentry_ptr_inline(dir, &src, inline_dentry);
	make_dentry_ptr_block(dir, &dst, dentry_blk);

	/* copy data from inline dentry block to new dentry block */
	memcpy(dst.bitmap, src.bitmap, src.nr_bitmap);
	memcpy(dst.dentry, src.dentry, SIZE_OF_DIR_ENTRY * src.max);
	memcpy(dst.filename, src.filename, src.max * F2FS_SLOT_LEN);

	/* clear inline dir and flag after data writeback */
	f2fs_truncate_inline_inode(dir, ientry, 0);

	stat_dec_inline_dir(dir);
	clear_inode_flag(dir, FI_INLINE_DENTRY);

	/*
	 * should retrieve reserved space which was used to keep
	 * inline_dentry's structure for backward compatibility.
	 */
	if (!f2fs_sb_has_flexible_inline_xattr(F2FS_I_SB(dir)) &&
			!f2fs_has_inline_xattr(dir))
		F2FS_I(dir)->i_inline_xattr_size = 0;

	f2fs_i_depth_write(dir, 1);
	if (i_size_read(dir) < F2FS_BLKSIZE(F2FS_I_SB(dir)))
		f2fs_i_size_write(dir, F2FS_BLKSIZE(F2FS_I_SB(dir)));

	f2fs_mark_dentry_folio_dirty(dir, folio, 0);
out:
	f2fs_folio_put(folio, true);
	return err;
}

static int f2fs_add_inline_entries(struct inode *dir, void *inline_dentry)
{
	struct f2fs_dentry_ptr d;
	unsigned long bit_pos = 0;
	int err = 0;

	make_dentry_ptr_inline(dir, &d, inline_dentry);

	while (bit_pos < d.max) {
		struct f2fs_dir_entry *de;
		struct f2fs_filename fname;
		nid_t ino;
		umode_t fake_mode;

		if (!test_bit_le(bit_pos, d.bitmap)) {
			bit_pos++;
			continue;
		}

		de = &d.dentry[bit_pos];

		if (unlikely(!de->name_len)) {
			bit_pos++;
			continue;
		}
		if (unlikely(le16_to_cpu(de->name_len) > F2FS_NAME_LEN ||
			     bit_pos + GET_DENTRY_SLOTS(le16_to_cpu(de->name_len)) >
			     d.max)) {
			err = -EFSCORRUPTED;
			goto punch_dentry_pages;
		}

		/*
		 * We only need the disk_name and hash to move the dentry.
		 * We don't need the original or casefolded filenames.
		 */
		memset(&fname, 0, sizeof(fname));
		fname.disk_name.name = d.filename[bit_pos];
		fname.disk_name.len = le16_to_cpu(de->name_len);
		fname.hash = de->hash_code;

		ino = le32_to_cpu(de->ino);
		fake_mode = fs_ftype_to_dtype(de->file_type) << S_DT_SHIFT;

		err = f2fs_add_regular_entry(dir, &fname, NULL, ino, fake_mode);
		if (err)
			goto punch_dentry_pages;

		bit_pos += GET_DENTRY_SLOTS(le16_to_cpu(de->name_len));
	}
	return 0;

punch_dentry_pages:
	truncate_inode_pages(&dir->i_data, 0);
	f2fs_truncate_blocks(dir, 0, false);
	f2fs_remove_dirty_inode(dir);
	return err;
}

static int f2fs_move_rehashed_dirents(struct inode *dir,
		struct f2fs_cached_block *ientry, void *inline_dentry)
{
	void *backup_dentry;
	int err;

	backup_dentry = f2fs_kmalloc(F2FS_I_SB(dir),
				MAX_INLINE_DATA(dir), GFP_F2FS_ZERO);
	if (!backup_dentry) {
		f2fs_put_cache(ientry, true);
		return -ENOMEM;
	}

	memcpy(backup_dentry, inline_dentry, MAX_INLINE_DATA(dir));
	f2fs_truncate_inline_inode(dir, ientry, 0);

	f2fs_unlock_cache(ientry);

	err = f2fs_add_inline_entries(dir, backup_dentry);
	if (err)
		goto recover;

	f2fs_lock_cache(ientry);

	stat_dec_inline_dir(dir);
	clear_inode_flag(dir, FI_INLINE_DENTRY);

	/*
	 * should retrieve reserved space which was used to keep
	 * inline_dentry's structure for backward compatibility.
	 */
	if (!f2fs_sb_has_flexible_inline_xattr(F2FS_I_SB(dir)) &&
			!f2fs_has_inline_xattr(dir))
		F2FS_I(dir)->i_inline_xattr_size = 0;

	kfree(backup_dentry);
	return 0;
recover:
	f2fs_lock_cache(ientry);
	f2fs_cache_wait_writeback(ientry);
	memcpy(inline_dentry, backup_dentry, MAX_INLINE_DATA(dir));
	f2fs_i_depth_write(dir, 0);
	f2fs_i_size_write(dir, MAX_INLINE_DATA(dir));
	f2fs_mark_cache_dirty(ientry);
	f2fs_put_cache(ientry, true);

	kfree(backup_dentry);
	return err;
}

static int do_convert_inline_dir(struct inode *dir,
		struct f2fs_cached_block *ientry, void *inline_dentry)
{
	if (!F2FS_I(dir)->i_dir_level)
		return f2fs_move_inline_dirents(dir, ientry, inline_dentry);
	else
		return f2fs_move_rehashed_dirents(dir, ientry, inline_dentry);
}

int f2fs_try_convert_inline_dir(struct inode *dir, struct dentry *dentry)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(dir);
	struct f2fs_cached_block *ientry;
	struct f2fs_filename fname;
	struct f2fs_lock_context lc;
	void *inline_dentry = NULL;
	int err = 0;

	if (!f2fs_has_inline_dentry(dir))
		return 0;

	f2fs_lock_op(sbi, &lc);

	err = f2fs_setup_filename(dir, &dentry->d_name, 0, &fname);
	if (err)
		goto out;

	ientry = f2fs_get_inode_cache(sbi, dir->i_ino);
	if (IS_ERR(ientry)) {
		err = PTR_ERR(ientry);
		goto out_fname;
	}

	if (f2fs_has_enough_room(dir, ientry, &fname)) {
		f2fs_put_cache(ientry, true);
		goto out_fname;
	}

	inline_dentry = inline_data_addr(dir, ientry);

	err = do_convert_inline_dir(dir, ientry, inline_dentry);
	if (!err)
		f2fs_put_cache(ientry, true);
out_fname:
	f2fs_free_filename(&fname);
out:
	f2fs_unlock_op(sbi, &lc);
	return err;
}

int f2fs_add_inline_entry(struct inode *dir, const struct f2fs_filename *fname,
			  struct inode *inode, nid_t ino, umode_t mode)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(dir);
	struct f2fs_cached_block *ientry;
	unsigned int bit_pos;
	void *inline_dentry = NULL;
	struct f2fs_dentry_ptr d;
	int slots = GET_DENTRY_SLOTS(fname->disk_name.len);
	struct f2fs_cached_block *nentry = NULL;
	int err = 0;

	ientry = f2fs_get_inode_cache(sbi, dir->i_ino);
	if (IS_ERR(ientry))
		return PTR_ERR(ientry);

	inline_dentry = inline_data_addr(dir, ientry);
	make_dentry_ptr_inline(dir, &d, inline_dentry);

	bit_pos = f2fs_room_for_filename(d.bitmap, slots, d.max);
	if (bit_pos >= d.max) {
		err = do_convert_inline_dir(dir, ientry, inline_dentry);
		if (err)
			return err;
		err = -EAGAIN;
		goto out;
	}

	if (inode) {
		f2fs_down_write_nested(&F2FS_I(inode)->i_sem,
						SINGLE_DEPTH_NESTING);
		nentry = f2fs_init_inode_metadata(inode, dir, fname, ientry);
		if (IS_ERR(nentry)) {
			err = PTR_ERR(nentry);
			goto fail;
		}
	}

	f2fs_cache_wait_writeback(ientry);

	f2fs_update_dentry(ino, mode, &d, &fname->disk_name, fname->hash,
			   bit_pos);

	f2fs_mark_cache_dirty(ientry);

	/* we don't need to mark_inode_dirty now */
	if (inode) {
		f2fs_i_pino_write(inode, dir->i_ino);

		/* synchronize inode page's data from inode cache */
		if (is_inode_flag_set(inode, FI_NEW_INODE))
			f2fs_update_inode(inode, nentry);

		f2fs_put_cache(nentry, true);
	}

	f2fs_update_parent_metadata(dir, inode, 0);
fail:
	if (inode)
		f2fs_up_write(&F2FS_I(inode)->i_sem);
out:
	f2fs_put_cache(ientry, true);
	return err;
}

void f2fs_delete_inline_entry(struct f2fs_dir_entry *dentry,
		struct f2fs_cached_block *ientry, struct inode *dir, struct inode *inode)
{
	struct f2fs_dentry_ptr d;
	void *inline_dentry;
	int slots = GET_DENTRY_SLOTS(le16_to_cpu(dentry->name_len));
	unsigned int bit_pos;
	int i;

	f2fs_lock_cache(ientry);
	f2fs_cache_wait_writeback(ientry);

	inline_dentry = inline_data_addr(dir, ientry);
	make_dentry_ptr_inline(dir, &d, inline_dentry);

	bit_pos = dentry - d.dentry;
	for (i = 0; i < slots; i++)
		__clear_bit_le(bit_pos + i, d.bitmap);

	f2fs_mark_cache_dirty(ientry);
	f2fs_put_cache(ientry, true);

	inode_set_mtime_to_ts(dir, inode_set_ctime_current(dir));
	f2fs_mark_inode_dirty_sync(dir, true);

	if (inode)
		f2fs_drop_nlink(dir, inode);
}

bool f2fs_empty_inline_dir(struct inode *dir)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(dir);
	struct f2fs_cached_block *ientry;
	unsigned int bit_pos = 2;
	void *inline_dentry;
	struct f2fs_dentry_ptr d;

	ientry = f2fs_get_inode_cache(sbi, dir->i_ino);
	if (IS_ERR(ientry))
		return false;

	inline_dentry = inline_data_addr(dir, ientry);
	make_dentry_ptr_inline(dir, &d, inline_dentry);

	bit_pos = find_next_bit_le(d.bitmap, d.max, bit_pos);

	f2fs_put_cache(ientry, true);

	if (bit_pos < d.max)
		return false;

	return true;
}

int f2fs_read_inline_dir(struct file *file, struct dir_context *ctx,
				struct fscrypt_str *fstr)
{
	struct inode *inode = file_inode(file);
	struct f2fs_cached_block *ientry = NULL;
	struct f2fs_dentry_ptr d;
	void *inline_dentry = NULL;
	int err;

	make_dentry_ptr_inline(inode, &d, inline_dentry);

	if (ctx->pos == d.max)
		return 0;

	ientry = f2fs_get_inode_cache(F2FS_I_SB(inode), inode->i_ino);
	if (IS_ERR(ientry))
		return PTR_ERR(ientry);

	/*
	 * f2fs_readdir was protected by inode.i_rwsem, it is safe to access
	 * ipage without page's lock held.
	 */
	f2fs_unlock_cache(ientry);

	inline_dentry = inline_data_addr(inode, ientry);

	make_dentry_ptr_inline(inode, &d, inline_dentry);

	err = f2fs_fill_dentries(ctx, &d, 0, fstr);
	if (!err)
		ctx->pos = d.max;

	f2fs_put_cache(ientry, false);
	return err < 0 ? err : 0;
}

int f2fs_inline_data_fiemap(struct inode *inode,
		struct fiemap_extent_info *fieinfo, __u64 start, __u64 len)
{
	__u64 byteaddr = 0, ilen;
	__u32 flags = FIEMAP_EXTENT_DATA_INLINE | FIEMAP_EXTENT_NOT_ALIGNED |
		FIEMAP_EXTENT_LAST;
	struct node_info ni;
	struct f2fs_cached_block *ientry;
	int err = 0;

	ientry = f2fs_get_inode_cache(F2FS_I_SB(inode), inode->i_ino);
	if (IS_ERR(ientry))
		return PTR_ERR(ientry);

	if ((S_ISREG(inode->i_mode) || S_ISLNK(inode->i_mode)) &&
				!f2fs_has_inline_data(inode)) {
		err = -EAGAIN;
		goto out;
	}

	if (S_ISDIR(inode->i_mode) && !f2fs_has_inline_dentry(inode)) {
		err = -EAGAIN;
		goto out;
	}

	if (fieinfo->fi_flags & FIEMAP_FLAG_SYNC) {
		err = f2fs_write_node_cache(ientry, true, false, FS_NODE_IO);
		if (err)
			return err;
		ientry = f2fs_get_inode_cache(F2FS_I_SB(inode), inode->i_ino);
		if (IS_ERR(ientry))
			return PTR_ERR(ientry);
		f2fs_cache_wait_writeback(ientry);
	}
	ilen = min_t(size_t, MAX_INLINE_DATA(inode), i_size_read(inode));
	if (start >= ilen)
		goto out;
	if (start + len < ilen)
		ilen = start + len;
	ilen -= start;

	err = f2fs_get_node_info(F2FS_I_SB(inode), inode->i_ino, &ni, false);
	if (err)
		goto out;

	if (__is_valid_data_blkaddr(ni.blk_addr)) {
		byteaddr = (__u64)ni.blk_addr << inode->i_sb->s_blocksize_bits;
		byteaddr += (char *)inline_data_addr(inode, ientry) -
						(char *)F2FS_INODE(ientry);
	} else {
		f2fs_bug_on(F2FS_I_SB(inode), ni.blk_addr != NEW_ADDR);
		flags |= FIEMAP_EXTENT_DELALLOC | FIEMAP_EXTENT_UNKNOWN;
	}
	err = fiemap_fill_next_extent(fieinfo, start, byteaddr, ilen, flags);
	trace_f2fs_fiemap(inode, start, byteaddr, ilen, flags, err);
out:
	f2fs_put_cache(ientry, true);
	return err;
}
