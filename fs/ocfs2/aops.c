// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2002, 2004 Oracle.  All rights reserved.
 */

#include <linux/fs.h>
#include <linux/iomap.h>
#include <linux/slab.h>
#include <linux/highmem.h>
#include <linux/pagemap.h>
#include <asm/byteorder.h>
#include <linux/swap.h>
#include <linux/mpage.h>
#include <linux/quotaops.h>
#include <linux/blkdev.h>
#include <linux/uio.h>
#include <linux/mm.h>

#include <cluster/masklog.h>

#include "ocfs2.h"

#include "alloc.h"
#include "aops.h"
#include "dlmglue.h"
#include "extent_map.h"
#include "file.h"
#include "inode.h"
#include "journal.h"
#include "suballoc.h"
#include "super.h"
#include "symlink.h"
#include "refcounttree.h"
#include "ocfs2_trace.h"

#include "buffer_head_io.h"
#include "dir.h"
#include "namei.h"
#include "sysfile.h"

#define OCFS2_DIO_MARK_EXTENT_BATCH 200

static int ocfs2_symlink_get_block(struct inode *inode, sector_t iblock,
				   struct buffer_head *bh_result, int create)
{
	int err = -EIO;
	int status;
	struct ocfs2_dinode *fe = NULL;
	struct buffer_head *bh = NULL;
	struct buffer_head *buffer_cache_bh = NULL;
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);

	trace_ocfs2_symlink_get_block(
			(unsigned long long)OCFS2_I(inode)->ip_blkno,
			(unsigned long long)iblock, bh_result, create);

	BUG_ON(ocfs2_inode_is_fast_symlink(inode));

	if ((iblock << inode->i_sb->s_blocksize_bits) > PATH_MAX + 1) {
		mlog(ML_ERROR, "block offset > PATH_MAX: %llu",
		     (unsigned long long)iblock);
		goto bail;
	}

	status = ocfs2_read_inode_block(inode, &bh);
	if (status < 0) {
		mlog_errno(status);
		goto bail;
	}
	fe = (struct ocfs2_dinode *) bh->b_data;

	if ((u64)iblock >= ocfs2_clusters_to_blocks(inode->i_sb,
						    le32_to_cpu(fe->i_clusters))) {
		err = -ENOMEM;
		mlog(ML_ERROR, "block offset is outside the allocated size: "
		     "%llu\n", (unsigned long long)iblock);
		goto bail;
	}

	/* We don't use the page cache to create symlink data, so if
	 * need be, copy it over from the buffer cache. */
	if (!buffer_uptodate(bh_result) && ocfs2_inode_is_new(inode)) {
		u64 blkno = le64_to_cpu(fe->id2.i_list.l_recs[0].e_blkno) +
			    iblock;
		buffer_cache_bh = sb_getblk(osb->sb, blkno);
		if (!buffer_cache_bh) {
			err = -ENOMEM;
			mlog(ML_ERROR, "couldn't getblock for symlink!\n");
			goto bail;
		}

		/* we haven't locked out transactions, so a commit
		 * could've happened. Since we've got a reference on
		 * the bh, even if it commits while we're doing the
		 * copy, the data is still good. */
		if (buffer_jbd(buffer_cache_bh) && ocfs2_inode_is_new(inode)) {
			memcpy_to_folio(bh_result->b_folio,
					bh_result->b_size * iblock,
					buffer_cache_bh->b_data,
					bh_result->b_size);
			set_buffer_uptodate(bh_result);
		}
		brelse(buffer_cache_bh);
	}

	map_bh(bh_result, inode->i_sb,
	       le64_to_cpu(fe->id2.i_list.l_recs[0].e_blkno) + iblock);

	err = 0;

bail:
	brelse(bh);

	return err;
}

static int ocfs2_lock_map_blocks(struct inode *inode,
				 struct ocfs2_map_block *map, int flags,
				 bool nowait)
{
	int ret = 0;
	struct ocfs2_inode_info *oi = OCFS2_I(inode);

	if (nowait) {
		if (!down_read_trylock(&oi->ip_alloc_sem))
			return -EAGAIN;
	} else {
		down_read(&oi->ip_alloc_sem);
	}
	ret = ocfs2_map_blocks(inode, map, flags);
	up_read(&oi->ip_alloc_sem);

	return ret;
}

/* ocfs2 never allocates in this function */
int ocfs2_map_blocks(struct inode *inode, struct ocfs2_map_block *map,
		    int flags)
{
	int err = 0;
	unsigned int ext_flags;
	u64 max_blocks = map->len;
	u64 p_blkno, count, past_eof;
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);
	int create = flags & OCFS2_GET_BLOCKS_CREATE;

	if (OCFS2_I(inode)->ip_flags & OCFS2_INODE_SYSTEM_FILE)
		mlog(ML_NOTICE, "map_block on system inode 0x%p (%llu)\n",
		     inode, inode->i_ino);

	err = ocfs2_extent_map_get_blocks(inode, map->lblk, &p_blkno, &count,
					  &ext_flags);
	if (err) {
		mlog(ML_ERROR, "get_blocks() failed, inode: 0x%p, "
		     "block: %llu\n", inode, map->lblk);
		goto bail;
	}

	if (max_blocks < count)
		count = max_blocks;

	map->pblk = p_blkno;
	map->len = count;

	/*
	 * A truncate raced us and removed the cluster on a sparse file
	 * system.  Bail with the flags clear: the read caller reports
	 * IOMAP_HOLE, while the create caller (the direct-write re-write
	 * probe) instead allocates the cluster, so a write is never handed
	 * IOMAP_HOLE, which iomap_dio_iter() rejects.
	 */
	if (create && map->pblk == 0 && ocfs2_sparse_alloc(osb))
		goto bail;

	if (p_blkno) {
		if (ext_flags & OCFS2_EXT_UNWRITTEN)
			map->flags |= OCFS2_MAP_UNWRITTEN;
		else
			map->flags |= OCFS2_MAP_MAPPED;
	}

	past_eof = ocfs2_blocks_for_bytes(inode->i_sb, i_size_read(inode));

	if (!ocfs2_sparse_alloc(osb)) {
		/* detected a hole (unallocated extent) in a file */
		if (map->pblk == 0 && map->lblk < past_eof) {
			err = -EIO;
			mlog(ML_ERROR,
			     "iblock = %llu p_blkno = %llu blkno=(%llu)\n",
			     (unsigned long long)map->lblk,
			     (unsigned long long)map->pblk,
			     (unsigned long long)OCFS2_I(inode)->ip_blkno);
			mlog(ML_ERROR, "Size %llu, clusters %u\n",
			     (unsigned long long)i_size_read(inode),
			     OCFS2_I(inode)->ip_clusters);
			dump_stack();
			goto bail;
		}
	}

	if (create && (map->lblk >= past_eof))
		map->flags |= OCFS2_MAP_NEW;

bail:
	return err;
}

int ocfs2_get_block(struct inode *inode, sector_t iblock,
		    struct buffer_head *bh_result, int create)
{
	int err = 0;
	unsigned int ext_flags;
	u64 max_blocks = bh_result->b_size >> inode->i_blkbits;
	u64 p_blkno, count, past_eof;
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);

	trace_ocfs2_get_block((unsigned long long)OCFS2_I(inode)->ip_blkno,
			      (unsigned long long)iblock, bh_result, create);

	if (OCFS2_I(inode)->ip_flags & OCFS2_INODE_SYSTEM_FILE)
		mlog(ML_NOTICE, "get_block on system inode 0x%p (%llu)\n",
		     inode, inode->i_ino);

	if (S_ISLNK(inode->i_mode)) {
		/* this always does I/O for some reason. */
		err = ocfs2_symlink_get_block(inode, iblock, bh_result, create);
		goto bail;
	}

	err = ocfs2_extent_map_get_blocks(inode, iblock, &p_blkno, &count,
					  &ext_flags);
	if (err) {
		mlog(ML_ERROR, "get_blocks() failed, inode: 0x%p, "
		     "block: %llu\n", inode, (unsigned long long)iblock);
		goto bail;
	}

	if (max_blocks < count)
		count = max_blocks;

	/*
	 * ocfs2 never allocates in this function - the only time we
	 * need to use BH_New is when we're extending i_size on a file
	 * system which doesn't support holes, in which case BH_New
	 * allows __block_write_begin() to zero.
	 *
	 * If we see this on a sparse file system, then a truncate has
	 * raced us and removed the cluster. In this case, we clear
	 * the buffers dirty and uptodate bits and let the buffer code
	 * ignore it as a hole.
	 */
	if (create && p_blkno == 0 && ocfs2_sparse_alloc(osb)) {
		clear_buffer_dirty(bh_result);
		clear_buffer_uptodate(bh_result);
		goto bail;
	}

	/* Treat the unwritten extent as a hole for zeroing purposes. */
	if (p_blkno && !(ext_flags & OCFS2_EXT_UNWRITTEN))
		map_bh(bh_result, inode->i_sb, p_blkno);

	bh_result->b_size = count << inode->i_blkbits;

	if (!ocfs2_sparse_alloc(osb)) {
		if (p_blkno == 0) {
			err = -EIO;
			mlog(ML_ERROR,
			     "iblock = %llu p_blkno = %llu blkno=(%llu)\n",
			     (unsigned long long)iblock,
			     (unsigned long long)p_blkno,
			     (unsigned long long)OCFS2_I(inode)->ip_blkno);
			mlog(ML_ERROR, "Size %llu, clusters %u\n", (unsigned long long)i_size_read(inode), OCFS2_I(inode)->ip_clusters);
			dump_stack();
			goto bail;
		}
	}

	past_eof = ocfs2_blocks_for_bytes(inode->i_sb, i_size_read(inode));

	trace_ocfs2_get_block_end((unsigned long long)OCFS2_I(inode)->ip_blkno,
				  (unsigned long long)past_eof);
	if (create && (iblock >= past_eof))
		set_buffer_new(bh_result);

bail:
	if (err < 0)
		err = -EIO;

	return err;
}

int ocfs2_read_inline_data(struct inode *inode, struct folio *folio,
			   struct buffer_head *di_bh)
{
	loff_t size;
	struct ocfs2_dinode *di = (struct ocfs2_dinode *)di_bh->b_data;

	if (!(le16_to_cpu(di->i_dyn_features) & OCFS2_INLINE_DATA_FL)) {
		ocfs2_error(inode->i_sb, "Inode %llu lost inline data flag\n",
			    (unsigned long long)OCFS2_I(inode)->ip_blkno);
		return -EROFS;
	}

	size = i_size_read(inode);

	if (size > folio_size(folio) ||
	    size > ocfs2_max_inline_data_with_xattr(inode->i_sb, di)) {
		ocfs2_error(inode->i_sb,
			    "Inode %llu has with inline data has bad size: %Lu\n",
			    (unsigned long long)OCFS2_I(inode)->ip_blkno,
			    (unsigned long long)size);
		return -EROFS;
	}

	folio_fill_tail(folio, 0, di->id2.i_data.id_data, size);
	folio_mark_uptodate(folio);

	return 0;
}

static int ocfs2_readpage_inline(struct inode *inode, struct folio *folio)
{
	int ret;
	struct buffer_head *di_bh = NULL;

	BUG_ON(!folio_test_locked(folio));
	BUG_ON(!(OCFS2_I(inode)->ip_dyn_features & OCFS2_INLINE_DATA_FL));

	ret = ocfs2_read_inode_block(inode, &di_bh);
	if (ret) {
		mlog_errno(ret);
		goto out;
	}

	ret = ocfs2_read_inline_data(inode, folio, di_bh);
out:
	folio_unlock(folio);

	brelse(di_bh);
	return ret;
}

static int ocfs2_read_folio(struct file *file, struct folio *folio)
{
	struct inode *inode = folio->mapping->host;
	struct ocfs2_inode_info *oi = OCFS2_I(inode);
	loff_t start = folio_pos(folio);
	int ret, unlock = 1;

	trace_ocfs2_readpage((unsigned long long)oi->ip_blkno, folio->index);

	ret = ocfs2_inode_lock_with_folio(inode, NULL, 0, folio);
	if (ret != 0) {
		if (ret == AOP_TRUNCATED_PAGE)
			unlock = 0;
		mlog_errno(ret);
		goto out;
	}

	if (down_read_trylock(&oi->ip_alloc_sem) == 0) {
		/*
		 * Unlock the folio and cycle ip_alloc_sem so that we don't
		 * busyloop waiting for ip_alloc_sem to unlock
		 */
		ret = AOP_TRUNCATED_PAGE;
		folio_unlock(folio);
		unlock = 0;
		down_read(&oi->ip_alloc_sem);
		up_read(&oi->ip_alloc_sem);
		goto out_inode_unlock;
	}

	/*
	 * i_size might have just been updated as we grabbed the meta lock.  We
	 * might now be discovering a truncate that hit on another node.
	 * block_read_full_folio->get_block freaks out if it is asked to read
	 * beyond the end of a file, so we check here.  Callers
	 * (generic_file_read, vm_ops->fault) are clever enough to check i_size
	 * and notice that the folio they just read isn't needed.
	 *
	 * XXX sys_readahead() seems to get that wrong?
	 */
	if (start >= i_size_read(inode)) {
		folio_zero_segment(folio, 0, folio_size(folio));
		folio_mark_uptodate(folio);
		ret = 0;
		goto out_alloc;
	}

	if (oi->ip_dyn_features & OCFS2_INLINE_DATA_FL)
		ret = ocfs2_readpage_inline(inode, folio);
	else
		ret = block_read_full_folio(folio, ocfs2_get_block);
	unlock = 0;

out_alloc:
	up_read(&oi->ip_alloc_sem);
out_inode_unlock:
	ocfs2_inode_unlock(inode, 0);
out:
	if (unlock)
		folio_unlock(folio);
	return ret;
}

/*
 * This is used only for read-ahead. Failures or difficult to handle
 * situations are safe to ignore.
 *
 * Right now, we don't bother with BH_Boundary - in-inode extent lists
 * are quite large (243 extents on 4k blocks), so most inodes don't
 * grow out to a tree. If need be, detecting boundary extents could
 * trivially be added in a future version of ocfs2_get_block().
 */
static void ocfs2_readahead(struct readahead_control *rac)
{
	int ret;
	struct inode *inode = rac->mapping->host;
	struct ocfs2_inode_info *oi = OCFS2_I(inode);

	/*
	 * Use the nonblocking flag for the dlm code to avoid page
	 * lock inversion, but don't bother with retrying.
	 */
	ret = ocfs2_inode_lock_full(inode, NULL, 0, OCFS2_LOCK_NONBLOCK);
	if (ret)
		return;

	if (down_read_trylock(&oi->ip_alloc_sem) == 0)
		goto out_unlock;

	/*
	 * Don't bother with inline-data. There isn't anything
	 * to read-ahead in that case anyway...
	 */
	if (oi->ip_dyn_features & OCFS2_INLINE_DATA_FL)
		goto out_up;

	/*
	 * Check whether a remote node truncated this file - we just
	 * drop out in that case as it's not worth handling here.
	 */
	if (readahead_pos(rac) >= i_size_read(inode))
		goto out_up;

	mpage_readahead(rac, ocfs2_get_block);

out_up:
	up_read(&oi->ip_alloc_sem);
out_unlock:
	ocfs2_inode_unlock(inode, 0);
}

/* Note: Because we don't support holes, our allocation has
 * already happened (allocation writes zeros to the file data)
 * so we don't have to worry about ordered writes in
 * ocfs2_writepages.
 *
 * ->writepages is called during the process of invalidating the page cache
 * during blocked lock processing.  It can't block on any cluster locks
 * to during block mapping.  It's relying on the fact that the block
 * mapping can't have disappeared under the dirty pages that it is
 * being asked to write back.
 */
static int ocfs2_writepages(struct address_space *mapping,
		struct writeback_control *wbc)
{
	return mpage_writepages(mapping, wbc, ocfs2_get_block);
}

/* Taken from ext3. We don't necessarily need the full blown
 * functionality yet, but IMHO it's better to cut and paste the whole
 * thing so we can avoid introducing our own bugs (and easily pick up
 * their fixes when they happen) --Mark */
int walk_page_buffers(	handle_t *handle,
			struct buffer_head *head,
			unsigned from,
			unsigned to,
			int *partial,
			int (*fn)(	handle_t *handle,
					struct buffer_head *bh))
{
	struct buffer_head *bh;
	unsigned block_start, block_end;
	unsigned blocksize = head->b_size;
	int err, ret = 0;
	struct buffer_head *next;

	for (	bh = head, block_start = 0;
		ret == 0 && (bh != head || !block_start);
	    	block_start = block_end, bh = next)
	{
		next = bh->b_this_page;
		block_end = block_start + blocksize;
		if (block_end <= from || block_start >= to) {
			if (partial && !buffer_uptodate(bh))
				*partial = 1;
			continue;
		}
		err = (*fn)(handle, bh);
		if (!ret)
			ret = err;
	}
	return ret;
}

static sector_t ocfs2_bmap(struct address_space *mapping, sector_t block)
{
	sector_t status;
	u64 p_blkno = 0;
	int err = 0;
	struct inode *inode = mapping->host;

	trace_ocfs2_bmap((unsigned long long)OCFS2_I(inode)->ip_blkno,
			 (unsigned long long)block);

	/*
	 * The swap code (ab-)uses ->bmap to get a block mapping and then
	 * bypasseѕ the file system for actual I/O.  We really can't allow
	 * that on refcounted inodes, so we have to skip out here.  And yes,
	 * 0 is the magic code for a bmap error..
	 */
	if (ocfs2_is_refcount_inode(inode))
		return 0;

	/* We don't need to lock journal system files, since they aren't
	 * accessed concurrently from multiple nodes.
	 */
	if (!INODE_JOURNAL(inode)) {
		err = ocfs2_inode_lock(inode, NULL, 0);
		if (err) {
			if (err != -ENOENT)
				mlog_errno(err);
			goto bail;
		}
		down_read(&OCFS2_I(inode)->ip_alloc_sem);
	}

	if (!(OCFS2_I(inode)->ip_dyn_features & OCFS2_INLINE_DATA_FL))
		err = ocfs2_extent_map_get_blocks(inode, block, &p_blkno, NULL,
						  NULL);

	if (!INODE_JOURNAL(inode)) {
		up_read(&OCFS2_I(inode)->ip_alloc_sem);
		ocfs2_inode_unlock(inode, 0);
	}

	if (err) {
		mlog(ML_ERROR, "get_blocks() failed, block = %llu\n",
		     (unsigned long long)block);
		mlog_errno(err);
		goto bail;
	}

bail:
	status = err ? 0 : p_blkno;

	return status;
}

static bool ocfs2_release_folio(struct folio *folio, gfp_t wait)
{
	if (!folio_buffers(folio))
		return false;
	return try_to_free_buffers(folio);
}

static void ocfs2_figure_cluster_boundaries(struct ocfs2_super *osb,
					    u32 cpos,
					    unsigned int *start,
					    unsigned int *end)
{
	unsigned int cluster_start = 0, cluster_end = PAGE_SIZE;

	if (unlikely(PAGE_SHIFT > osb->s_clustersize_bits)) {
		unsigned int cpp;

		cpp = 1 << (PAGE_SHIFT - osb->s_clustersize_bits);

		cluster_start = cpos % cpp;
		cluster_start = cluster_start << osb->s_clustersize_bits;

		cluster_end = cluster_start + osb->s_clustersize;
	}

	BUG_ON(cluster_start > PAGE_SIZE);
	BUG_ON(cluster_end > PAGE_SIZE);

	if (start)
		*start = cluster_start;
	if (end)
		*end = cluster_end;
}

/*
 * 'from' and 'to' are the region in the page to avoid zeroing.
 *
 * If pagesize > clustersize, this function will avoid zeroing outside
 * of the cluster boundary.
 *
 * from == to == 0 is code for "zero the entire cluster region"
 */
static void ocfs2_clear_folio_regions(struct folio *folio,
				     struct ocfs2_super *osb, u32 cpos,
				     unsigned from, unsigned to)
{
	void *kaddr;
	unsigned int cluster_start, cluster_end;

	ocfs2_figure_cluster_boundaries(osb, cpos, &cluster_start, &cluster_end);

	kaddr = kmap_local_folio(folio, 0);

	if (from || to) {
		if (from > cluster_start)
			memset(kaddr + cluster_start, 0, from - cluster_start);
		if (to < cluster_end)
			memset(kaddr + to, 0, cluster_end - to);
	} else {
		memset(kaddr + cluster_start, 0, cluster_end - cluster_start);
	}

	kunmap_local(kaddr);
}

/*
 * Nonsparse file systems fully allocate before we get to the write
 * code. This prevents ocfs2_write() from tagging the write as an
 * allocating one, which means ocfs2_map_folio_blocks() might try to
 * read-in the blocks at the tail of our file. Avoid reading them by
 * testing i_size against each block offset.
 */
static int ocfs2_should_read_blk(struct inode *inode, struct folio *folio,
				 unsigned int block_start)
{
	u64 offset = folio_pos(folio) + block_start;

	if (ocfs2_sparse_alloc(OCFS2_SB(inode->i_sb)))
		return 1;

	if (i_size_read(inode) > offset)
		return 1;

	return 0;
}

/*
 * Some of this taken from __block_write_begin(). We already have our
 * mapping by now though, and the entire write will be allocating or
 * it won't, so not much need to use BH_New.
 *
 * This will also skip zeroing, which is handled externally.
 */
int ocfs2_map_folio_blocks(struct folio *folio, u64 *p_blkno,
			  struct inode *inode, unsigned int from,
			  unsigned int to, int new)
{
	int ret = 0;
	struct buffer_head *head, *bh, *wait[2], **wait_bh = wait;
	unsigned int block_end, block_start;
	unsigned int bsize = i_blocksize(inode);

	head = folio_buffers(folio);
	if (!head)
		head = create_empty_buffers(folio, bsize, 0);

	for (bh = head, block_start = 0; bh != head || !block_start;
	     bh = bh->b_this_page, block_start += bsize) {
		block_end = block_start + bsize;

		clear_buffer_new(bh);

		/*
		 * Ignore blocks outside of our i/o range -
		 * they may belong to unallocated clusters.
		 */
		if (block_start >= to || block_end <= from) {
			if (folio_test_uptodate(folio))
				set_buffer_uptodate(bh);
			continue;
		}

		/*
		 * For an allocating write with cluster size >= page
		 * size, we always write the entire page.
		 */
		if (new)
			set_buffer_new(bh);

		if (!buffer_mapped(bh)) {
			map_bh(bh, inode->i_sb, *p_blkno);
			clean_bdev_bh_alias(bh);
		}

		if (folio_test_uptodate(folio)) {
			set_buffer_uptodate(bh);
		} else if (!buffer_uptodate(bh) && !buffer_delay(bh) &&
			   !buffer_new(bh) &&
			   ocfs2_should_read_blk(inode, folio, block_start) &&
			   (block_start < from || block_end > to)) {
			bh_read_nowait(bh, 0);
			*wait_bh++=bh;
		}

		*p_blkno = *p_blkno + 1;
	}

	/*
	 * If we issued read requests - let them complete.
	 */
	while(wait_bh > wait) {
		wait_on_buffer(*--wait_bh);
		if (!buffer_uptodate(*wait_bh))
			ret = -EIO;
	}

	if (ret == 0 || !new)
		return ret;

	/*
	 * If we get -EIO above, zero out any newly allocated blocks
	 * to avoid exposing stale data.
	 */
	bh = head;
	block_start = 0;
	do {
		block_end = block_start + bsize;
		if (block_end <= from)
			goto next_bh;
		if (block_start >= to)
			break;

		folio_zero_range(folio, block_start, bh->b_size);
		set_buffer_uptodate(bh);
		mark_buffer_dirty(bh);

next_bh:
		block_start = block_end;
		bh = bh->b_this_page;
	} while (bh != head);

	return ret;
}

#if (PAGE_SIZE >= OCFS2_MAX_CLUSTERSIZE)
#define OCFS2_MAX_CTXT_PAGES	1
#else
#define OCFS2_MAX_CTXT_PAGES	(OCFS2_MAX_CLUSTERSIZE / PAGE_SIZE)
#endif

#define OCFS2_MAX_CLUSTERS_PER_PAGE	(PAGE_SIZE / OCFS2_MIN_CLUSTERSIZE)

/*
 * Describe a range of clusters whose extents are (or were just allocated as)
 * unwritten, and which a direct write is going to convert once its io has
 * finished (see ocfs2_dio_end_io_write()).
 *
 * The entry is linked on oi->ip_unwritten_list for as long as the dio is in
 * flight, so that buffered writers see the clusters are already taken care of
 * and do not zero them under the dio.  iomap gives ->end_io() nothing but the
 * kiocb, so ue_owner is how the entries created by ->iomap_begin() are found
 * again at end_io time: it is the kiocb which __iomap_dio_rw() was called with.
 *
 * ue_node is used to chain the entries on a private list: the wc during
 * write_begin, a local list in end_io.
 */
struct ocfs2_unwritten_extent {
	struct list_head	ue_node;
	struct list_head	ue_ip_node;
	u32			ue_cpos;
	u32			ue_clusters;
	void			*ue_owner;
};

/*
 * Describe the state of a single cluster to be written to.
 */
struct ocfs2_write_cluster_desc {
	u32		c_cpos;
	u32		c_phys;
	/*
	 * Give this a unique field because c_phys eventually gets
	 * filled.
	 */
	unsigned int	c_new;
	unsigned int	c_clear_unwritten;
	unsigned int	c_needs_zero;
	/*
	 * Direct write only: this cluster is unwritten and this very dio
	 * (ue_owner) is going to convert it, either because it zeroed it in
	 * this write_begin or because an earlier ->iomap_begin() of the same
	 * dio did.  The mapping has to be reported as unwritten.
	 */
	unsigned int	c_dio_unwritten;
};

struct ocfs2_write_ctxt {
	/* Logical cluster position / len of write */
	u32				w_cpos;
	u32				w_clen;

	/* First cluster allocated in a nonsparse extend */
	u32				w_first_new_cpos;

	/* Type of caller. Must be one of buffer, mmap, direct.  */
	ocfs2_write_type_t		w_type;

	/*
	 * One descriptor per cluster of the write.  Buffered and mmap writes
	 * never span more than a page, so the inline array is enough for them.
	 * A direct write may span many clusters, w_desc is then allocated.
	 */
	struct ocfs2_write_cluster_desc	*w_desc;
	struct ocfs2_write_cluster_desc	w_desc_inline[OCFS2_MAX_CLUSTERS_PER_PAGE];

	/*
	 * This is true if page_size > cluster_size.
	 *
	 * It triggers a set of special cases during write which might
	 * have to deal with allocating writes to partial pages.
	 */
	unsigned int			w_large_pages;

	/*
	 * Folios involved in this write.
	 *
	 * w_target_folio is the folio being written to by the user.
	 *
	 * w_folios is an array of folios which always contains
	 * w_target_folio, and in the case of an allocating write with
	 * page_size < cluster size, it will contain zero'd and mapped
	 * pages adjacent to w_target_folio which need to be written
	 * out in so that future reads from that region will get
	 * zero's.
	 */
	unsigned int			w_num_folios;
	struct folio			**w_folios;
	struct folio			*w_folios_inline[OCFS2_MAX_CTXT_PAGES];
	struct folio			*w_target_folio;

	/*
	 * w_target_locked is used for page_mkwrite path indicating no unlocking
	 * against w_target_folio in ocfs2_write_end_nolock.
	 */
	unsigned int			w_target_locked:1;

	/*
	 * ocfs2_write_end() uses this to know what the real range to
	 * write in the target should be.
	 */
	unsigned int			w_target_from;
	unsigned int			w_target_to;

	/*
	 * We could use journal_current_handle() but this is cleaner,
	 * IMHO -Mark
	 */
	handle_t			*w_handle;

	struct buffer_head		*w_di_bh;

	struct ocfs2_cached_dealloc_ctxt w_dealloc;

	struct list_head		w_unwritten_list;

	/* Direct write only: the dio which owns the unwritten entries. */
	void				*w_owner;

	/*
	 * Direct write only: clusters we reserved quota and allocator bits
	 * for, but which could not be allocated in one go (the allocator
	 * returned a shorter contiguous chunk).  The write was shortened, the
	 * caller maps the remainder with its next ->iomap_begin().
	 */
	unsigned int			w_clusters_unused;
};

void ocfs2_unlock_and_free_folios(struct folio **folios, int num_folios)
{
	int i;

	for(i = 0; i < num_folios; i++) {
		if (!folios[i])
			continue;
		folio_unlock(folios[i]);
		folio_mark_accessed(folios[i]);
		folio_put(folios[i]);
	}
}

static void ocfs2_unlock_folios(struct ocfs2_write_ctxt *wc)
{
	int i;

	/*
	 * w_target_locked is only set to true in the page_mkwrite() case.
	 * The intent is to allow us to lock the target page from write_begin()
	 * to write_end(). The caller must hold a ref on w_target_folio.
	 */
	if (wc->w_target_locked) {
		BUG_ON(!wc->w_target_folio);
		for (i = 0; i < wc->w_num_folios; i++) {
			if (wc->w_target_folio == wc->w_folios[i]) {
				wc->w_folios[i] = NULL;
				break;
			}
		}
		folio_mark_accessed(wc->w_target_folio);
		folio_put(wc->w_target_folio);
	}
	ocfs2_unlock_and_free_folios(wc->w_folios, wc->w_num_folios);
}

static void ocfs2_free_unwritten_list(struct inode *inode,
				 struct list_head *head)
{
	struct ocfs2_inode_info *oi = OCFS2_I(inode);
	struct ocfs2_unwritten_extent *ue = NULL, *tmp = NULL;
	bool freed = false;

	list_for_each_entry_safe(ue, tmp, head, ue_node) {
		list_del(&ue->ue_node);
		spin_lock(&oi->ip_lock);
		list_del(&ue->ue_ip_node);
		spin_unlock(&oi->ip_lock);
		kfree(ue);
		freed = true;
	}

	/* A direct write may be waiting for these, see ocfs2_dio_wr_map_blocks(). */
	if (freed)
		wake_up_all(&oi->ip_unwritten_wq);
}

static void ocfs2_release_write_ctxt(struct ocfs2_write_ctxt *wc)
{
	if (wc->w_desc != wc->w_desc_inline)
		kvfree(wc->w_desc);

	/*
	 * The folios in w_folios array already unlocked and
	 * put by ocfs2_unlock_folios()
	 */
	if (wc->w_folios != wc->w_folios_inline)
		kfree(wc->w_folios);

	kfree(wc);
}

static void ocfs2_free_write_ctxt(struct inode *inode,
				  struct ocfs2_write_ctxt *wc)
{
	ocfs2_free_unwritten_list(inode, &wc->w_unwritten_list);
	ocfs2_unlock_folios(wc);
	/* After the folios are unlocked, like ocfs2_write_end_nolock(). */
	ocfs2_run_deallocs(OCFS2_SB(inode->i_sb), &wc->w_dealloc);
	brelse(wc->w_di_bh);
	ocfs2_release_write_ctxt(wc);
}

/*
 * TODO, performance improvements:
 * With 4KB clusters and a 16MB mapping (OCFS2_DIO_MAX_MAP_BYTES),
 * wc->w_clen is 4096, so every mapping call allocates and frees a 96KB
 * array under ocfs2_inode_lock() and ip_alloc_sem, and
 * ocfs2_write_clusters_direct() redundantly loops over wc->w_clen
 * calling ocfs2_get_clusters() again even when c_new is 0 and
 * ocfs2_populate_write_desc() already populated c_phys.
 */
static int ocfs2_alloc_write_ctxt(struct ocfs2_write_ctxt **wcp,
				  struct ocfs2_super *osb, loff_t pos,
				  unsigned len, ocfs2_write_type_t type,
				  struct buffer_head *di_bh, void *owner)
{
	u32 cend;
	struct ocfs2_write_ctxt *wc;

	wc = kzalloc_obj(struct ocfs2_write_ctxt, GFP_NOFS);
	if (!wc)
		return -ENOMEM;

	wc->w_desc = wc->w_desc_inline;
	wc->w_folios = wc->w_folios_inline;
	wc->w_owner = owner;
	wc->w_cpos = pos >> osb->s_clustersize_bits;
	wc->w_first_new_cpos = UINT_MAX;
	cend = (pos + len - 1) >> osb->s_clustersize_bits;
	wc->w_clen = cend - wc->w_cpos + 1;

	/*
	 * Only a direct write can span more clusters than fit in a page.
	 * It needs the folios of the first and of the last cluster at most,
	 * see ocfs2_grab_folios_for_write().
	 */
	if (wc->w_clen > ARRAY_SIZE(wc->w_desc_inline)) {
		if (WARN_ON_ONCE(type != OCFS2_WRITE_DIRECT)) {
			ocfs2_release_write_ctxt(wc);
			return -EINVAL;
		}
		wc->w_desc = kvcalloc(wc->w_clen, sizeof(*wc->w_desc),
				      GFP_NOFS);
		if (!wc->w_desc) {
			wc->w_desc = wc->w_desc_inline;
			ocfs2_release_write_ctxt(wc);
			return -ENOMEM;
		}
	}

	/* ref ocfs2_grab_folios_direct() comments for the logic "2 *" */
	if (type == OCFS2_WRITE_DIRECT &&
	    2 * ocfs2_pages_per_cluster(osb->sb) >
			ARRAY_SIZE(wc->w_folios_inline)) {
		wc->w_folios = kcalloc(2 * ocfs2_pages_per_cluster(osb->sb),
				       sizeof(*wc->w_folios), GFP_NOFS);
		if (!wc->w_folios) {
			wc->w_folios = wc->w_folios_inline;
			ocfs2_release_write_ctxt(wc);
			return -ENOMEM;
		}
	}

	get_bh(di_bh);
	wc->w_di_bh = di_bh;
	wc->w_type = type;

	if (unlikely(PAGE_SHIFT > osb->s_clustersize_bits))
		wc->w_large_pages = 1;
	else
		wc->w_large_pages = 0;

	ocfs2_init_dealloc_ctxt(&wc->w_dealloc);
	INIT_LIST_HEAD(&wc->w_unwritten_list);

	*wcp = wc;

	return 0;
}

/*
 * If a page has any new buffers, zero them out here, and mark them uptodate
 * and dirty so they'll be written out (in order to prevent uninitialised
 * block data from leaking). And clear the new bit.
 */
static void ocfs2_zero_new_buffers(struct folio *folio, size_t from, size_t to)
{
	unsigned int block_start, block_end;
	struct buffer_head *head, *bh;

	BUG_ON(!folio_test_locked(folio));
	head = folio_buffers(folio);
	if (!head)
		return;

	bh = head;
	block_start = 0;
	do {
		block_end = block_start + bh->b_size;

		if (buffer_new(bh)) {
			if (block_end > from && block_start < to) {
				if (!folio_test_uptodate(folio)) {
					unsigned start, end;

					start = max(from, block_start);
					end = min(to, block_end);

					folio_zero_segment(folio, start, end);
					set_buffer_uptodate(bh);
				}

				clear_buffer_new(bh);
				mark_buffer_dirty(bh);
			}
		}

		block_start = block_end;
		bh = bh->b_this_page;
	} while (bh != head);
}

/*
 * Only called when we have a failure during allocating write to write
 * zero's to the newly allocated region.
 */
static void ocfs2_write_failure(struct inode *inode,
				struct ocfs2_write_ctxt *wc,
				loff_t user_pos, unsigned user_len)
{
	int i;
	unsigned from = user_pos & (PAGE_SIZE - 1),
		to = user_pos + user_len;

	if (wc->w_target_folio)
		ocfs2_zero_new_buffers(wc->w_target_folio, from, to);

	for (i = 0; i < wc->w_num_folios; i++) {
		struct folio *folio = wc->w_folios[i];

		if (folio && folio_buffers(folio)) {
			if (ocfs2_should_order_data(inode))
				ocfs2_jbd2_inode_add_write(wc->w_handle, inode,
							   user_pos, user_len);

			block_commit_write(folio, from, to);
		}
	}
}

static int ocfs2_prepare_folio_for_write(struct inode *inode, u64 *p_blkno,
		struct ocfs2_write_ctxt *wc, struct folio *folio, u32 cpos,
		loff_t user_pos, unsigned user_len, int new)
{
	int ret;
	unsigned int map_from = 0, map_to = 0;
	unsigned int cluster_start, cluster_end;
	unsigned int user_data_from = 0, user_data_to = 0;

	ocfs2_figure_cluster_boundaries(OCFS2_SB(inode->i_sb), cpos,
					&cluster_start, &cluster_end);

	/* treat the write as new if the a hole/lseek spanned across
	 * the page boundary.
	 */
	new = new | ((i_size_read(inode) <= folio_pos(folio)) &&
			(folio_pos(folio) <= user_pos));

	if (folio == wc->w_target_folio) {
		map_from = user_pos & (PAGE_SIZE - 1);
		map_to = map_from + user_len;

		if (new)
			ret = ocfs2_map_folio_blocks(folio, p_blkno, inode,
					cluster_start, cluster_end, new);
		else
			ret = ocfs2_map_folio_blocks(folio, p_blkno, inode,
					map_from, map_to, new);
		if (ret) {
			mlog_errno(ret);
			goto out;
		}

		user_data_from = map_from;
		user_data_to = map_to;
		if (new) {
			map_from = cluster_start;
			map_to = cluster_end;
		}
	} else {
		/*
		 * If we haven't allocated the new folio yet, we
		 * shouldn't be writing it out without copying user
		 * data. This is likely a math error from the caller.
		 */
		BUG_ON(!new);

		map_from = cluster_start;
		map_to = cluster_end;

		ret = ocfs2_map_folio_blocks(folio, p_blkno, inode,
				cluster_start, cluster_end, new);
		if (ret) {
			mlog_errno(ret);
			goto out;
		}
	}

	/*
	 * Parts of newly allocated folios need to be zero'd.
	 *
	 * Above, we have also rewritten 'to' and 'from' - as far as
	 * the rest of the function is concerned, the entire cluster
	 * range inside of a folio needs to be written.
	 *
	 * We can skip this if the folio is uptodate - it's already
	 * been zero'd from being read in as a hole.
	 */
	if (new && !folio_test_uptodate(folio))
		ocfs2_clear_folio_regions(folio, OCFS2_SB(inode->i_sb),
					 cpos, user_data_from, user_data_to);

	flush_dcache_folio(folio);

out:
	return ret;
}

/*
 * Grab the folios a direct write has to take care of, w_folios is laid out as
 * two windows of one cluster's worth of pages each:
 *
 *   [0, ppc)    the pages of the first cluster of the write
 *   [ppc, 2ppc) the pages of the last cluster of the write
 *
 * A direct write goes to the disk directly, so the pages inside of the user
 * range are not touched and stay NULL. The clusters in the middle of the
 * write are covered by the user range entirely and need nothing at all. Only
 * the head cluster before the user range and the tail cluster after it can have
 * pages which are not going to be overwritten, those must be zeroed through the
 * page cache if the cluster is new or unwritten (c_needs_zero).
 *
 * If the write is made of just one cluster, there is only the first window.
 *
 * Like for the buffered write, nothing past the end of the file is needed, the
 * tail is then cut at max(user range end, i_size).
 */
static int ocfs2_grab_folios_direct(struct address_space *mapping,
		struct ocfs2_write_ctxt *wc, loff_t user_pos, unsigned user_len)
{
	struct inode *inode = mapping->host;
	unsigned int ppc = ocfs2_pages_per_cluster(inode->i_sb);
	unsigned long target_index = user_pos >> PAGE_SHIFT;
	unsigned long end_index = (user_pos + user_len - 1) >> PAGE_SHIFT;
	loff_t last_byte = max_t(loff_t, user_pos + user_len,
				 i_size_read(inode));
	unsigned long last_index = ((last_byte - 1) >> PAGE_SHIFT) + 1;
	unsigned int nr_win = wc->w_clen > 1 ? 2 : 1;
	int ret = 0, win, i;

	wc->w_num_folios = 0;

	for (win = 0; win < nr_win; win++) {
		struct ocfs2_write_cluster_desc *desc =
			win ? &wc->w_desc[wc->w_clen - 1] : &wc->w_desc[0];
		unsigned long start;

		if (!desc->c_needs_zero)
			continue;

		start = ocfs2_align_clusters_to_page_index(inode->i_sb,
							    desc->c_cpos);

		for (i = 0; i < ppc; i++) {
			unsigned long index = start + i;
			struct folio *folio;

			if (index >= last_index)
				break;

			/* Track the slots in use, for the unlock/commit loops. */
			wc->w_num_folios = max_t(unsigned int, wc->w_num_folios,
						 win * ppc + i + 1);

			/* The direct io target has no page cache page here. */
			if (index >= target_index && index <= end_index)
				continue;

			folio = __filemap_get_folio(mapping, index,
					FGP_LOCK | FGP_ACCESSED | FGP_CREAT,
					GFP_NOFS);
			if (IS_ERR(folio)) {
				ret = PTR_ERR(folio);
				mlog_errno(ret);
				goto out;
			}
			wc->w_folios[win * ppc + i] = folio;
			folio_wait_stable(folio);
		}
	}
out:
	return ret;
}

/*
 * This function will only grab one clusters worth of pages, except for a
 * direct write which gets the pages around the user range of up to two
 * clusters, see ocfs2_grab_folios_direct().
 */
static int ocfs2_grab_folios_for_write(struct address_space *mapping,
		struct ocfs2_write_ctxt *wc, u32 cpos, loff_t user_pos,
		unsigned user_len, int new, struct folio *mmap_folio)
{
	int ret = 0, i;
	unsigned long start, target_index, end_index, index;
	struct inode *inode = mapping->host;
	loff_t last_byte;

	if (wc->w_type == OCFS2_WRITE_DIRECT)
		return ocfs2_grab_folios_direct(mapping, wc, user_pos,
						user_len);

	target_index = user_pos >> PAGE_SHIFT;

	/*
	 * Figure out how many pages we'll be manipulating here. For
	 * non allocating write, we just change the one
	 * page. Otherwise, we'll need a whole clusters worth.  If we're
	 * writing past i_size, we only need enough pages to cover the
	 * last page of the write.
	 */
	if (new) {
		wc->w_num_folios = ocfs2_pages_per_cluster(inode->i_sb);
		start = ocfs2_align_clusters_to_page_index(inode->i_sb, cpos);
		/*
		 * We need the index *past* the last page we could possibly
		 * touch.  This is the page past the end of the write or
		 * i_size, whichever is greater.
		 */
		last_byte = max(user_pos + user_len, i_size_read(inode));
		BUG_ON(last_byte < 1);
		end_index = ((last_byte - 1) >> PAGE_SHIFT) + 1;
		if ((start + wc->w_num_folios) > end_index)
			wc->w_num_folios = end_index - start;
	} else {
		wc->w_num_folios = 1;
		start = target_index;
	}
	end_index = (user_pos + user_len - 1) >> PAGE_SHIFT;

	for(i = 0; i < wc->w_num_folios; i++) {
		index = start + i;

		if (index >= target_index && index <= end_index &&
		    wc->w_type == OCFS2_WRITE_MMAP) {
			/*
			 * ocfs2_pagemkwrite() is a little different
			 * and wants us to directly use the page
			 * passed in.
			 */
			folio_lock(mmap_folio);

			/* Exit and let the caller retry */
			if (mmap_folio->mapping != mapping) {
				WARN_ON(mmap_folio->mapping);
				folio_unlock(mmap_folio);
				ret = -EAGAIN;
				goto out;
			}

			folio_get(mmap_folio);
			wc->w_folios[i] = mmap_folio;
			wc->w_target_locked = true;
		} else {
			wc->w_folios[i] = __filemap_get_folio(mapping, index,
					FGP_LOCK | FGP_ACCESSED | FGP_CREAT,
					GFP_NOFS);
			if (IS_ERR(wc->w_folios[i])) {
				ret = PTR_ERR(wc->w_folios[i]);
				mlog_errno(ret);
				wc->w_folios[i] = NULL;
				goto out;
			}
		}
		folio_wait_stable(wc->w_folios[i]);

		if (index == target_index)
			wc->w_target_folio = wc->w_folios[i];
	}
out:
	if (ret)
		wc->w_target_locked = false;
	return ret;
}

/*
 * Get the physical location of a cluster and prepare the folios [fstart, fend)
 * of w_folios, which belong to it, for the write.
 */
static int ocfs2_prepare_cluster_folios(struct address_space *mapping,
					u32 *phys, unsigned int should_zero,
					struct ocfs2_write_ctxt *wc, u32 cpos,
					loff_t user_pos, unsigned user_len,
					unsigned int fstart, unsigned int fend)
{
	int ret = 0, i;
	u64 p_blkno;
	struct inode *inode = mapping->host;
	int bpc = ocfs2_clusters_to_blocks(inode->i_sb, 1);

	/*
	 * @phys is looked up by the caller.  Doing it here would let a lookup
	 * failure run ocfs2_write_failure() on folios this cluster never
	 * prepared, marking unzeroed buffers uptodate and dirty, so the caller
	 * looks it up and exits without cleanup on failure.
	 */
	BUG_ON(*phys == 0);

	p_blkno = ocfs2_clusters_to_blocks(inode->i_sb, *phys);
	if (!should_zero)
		p_blkno += (user_pos >> inode->i_sb->s_blocksize_bits) & (u64)(bpc - 1);

	for (i = fstart; i < fend; i++) {
		int tmpret;

		/* This is the direct io target page. */
		if (wc->w_folios[i] == NULL) {
			p_blkno += (1 << (PAGE_SHIFT - inode->i_sb->s_blocksize_bits));
			continue;
		}

		tmpret = ocfs2_prepare_folio_for_write(inode, &p_blkno, wc,
				wc->w_folios[i], cpos, user_pos, user_len,
				should_zero);
		if (tmpret) {
			mlog_errno(tmpret);
			if (ret == 0)
				ret = tmpret;
		}
	}

	return ret;
}

/*
 * Prepare a single cluster for write one cluster into the file.
 */
static int ocfs2_write_cluster(struct address_space *mapping,
			       u32 *phys, unsigned int new,
			       unsigned int clear_unwritten,
			       unsigned int should_zero,
			       struct ocfs2_alloc_context *data_ac,
			       struct ocfs2_alloc_context *meta_ac,
			       struct ocfs2_write_ctxt *wc, u32 cpos,
			       loff_t user_pos, unsigned user_len)
{
	int ret;
	struct inode *inode = mapping->host;
	struct ocfs2_extent_tree et;

	if (new) {
		u32 tmp_pos;

		/*
		 * This is safe to call with the page locks - it won't take
		 * any additional semaphores or cluster locks.
		 */
		tmp_pos = cpos;
		ret = ocfs2_add_inode_data(OCFS2_SB(inode->i_sb), inode,
					   &tmp_pos, 1, !clear_unwritten,
					   wc->w_di_bh, wc->w_handle,
					   data_ac, meta_ac, NULL);
		/*
		 * This shouldn't happen because we must have already
		 * calculated the correct meta data allocation required. The
		 * internal tree allocation code should know how to increase
		 * transaction credits itself.
		 *
		 * If need be, we could handle -EAGAIN for a
		 * RESTART_TRANS here.
		 */
		mlog_bug_on_msg(ret == -EAGAIN,
				"Inode %llu: EAGAIN return during allocation.\n",
				(unsigned long long)OCFS2_I(inode)->ip_blkno);
		if (ret < 0) {
			mlog_errno(ret);
			goto out;
		}
	} else if (clear_unwritten) {
		ocfs2_init_dinode_extent_tree(&et, INODE_CACHE(inode),
					      wc->w_di_bh);
		ret = ocfs2_mark_extent_written(inode, &et,
						wc->w_handle, cpos, 1, *phys,
						meta_ac, &wc->w_dealloc);
		if (ret < 0) {
			mlog_errno(ret);
			goto out;
		}
	}

	/*
	 * The only reason this should fail is due to an inability to find the
	 * extent added.  Look it up here rather than in
	 * ocfs2_prepare_cluster_folios() so a lookup failure exits without
	 * running ocfs2_write_failure() on folios that were never prepared.
	 */
	ret = ocfs2_get_clusters(inode, cpos, phys, NULL, NULL);
	if (ret < 0) {
		mlog(ML_ERROR, "Get physical blkno failed for inode %llu, "
			    "at logical cluster %u",
			    (unsigned long long)OCFS2_I(inode)->ip_blkno, cpos);
		goto out;
	}

	ret = ocfs2_prepare_cluster_folios(mapping, phys, should_zero, wc, cpos,
					   user_pos, user_len, 0,
					   wc->w_num_folios);

	/*
	 * We only have cleanup to do in case of allocating write.
	 */
	if (ret && new)
		ocfs2_write_failure(inode, wc, user_pos, user_len);

out:

	return ret;
}

/*
 * A direct write allocates all the clusters it needs in one go, the same way
 * ocfs2_extend_allocation() does.  The new extent is unwritten, it is converted
 * when the io is done, see ocfs2_dio_end_io_write().
 *
 * Only one call is made, which means one chunk of contiguous clusters.  The
 * allocator may return less than we asked for.  We don't try again, that would
 * need more credits and the chunks would not be contiguous on the disk, which
 * the caller needs as it hands out a single mapping.  The write is just made
 * shorter, the caller maps the rest with its next ->iomap_begin().
 */
static int ocfs2_dio_alloc_clusters(struct inode *inode,
				    struct ocfs2_write_ctxt *wc,
				    struct ocfs2_alloc_context *data_ac,
				    struct ocfs2_alloc_context *meta_ac)
{
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);
	unsigned int ppc = ocfs2_pages_per_cluster(inode->i_sb);
	enum ocfs2_alloc_restarted why = RESTART_NONE;
	u32 cpos = wc->w_cpos, got;
	int ret, i;

	ret = ocfs2_add_inode_data(osb, inode, &cpos, wc->w_clen, 1,
				   wc->w_di_bh, wc->w_handle, data_ac, meta_ac,
				   &why);
	got = cpos - wc->w_cpos;
	if (ret == -EAGAIN && why == RESTART_TRANS && got)
		ret = 0;
	if (ret == -EAGAIN) {
		/*
		 * We reserved the metadata for it up front, we do not
		 * expect to be here.
		 */
		mlog(ML_ERROR, "Inode %llu: EAGAIN (%d) during dio allocation\n",
		     (unsigned long long)OCFS2_I(inode)->ip_blkno, why);
		ret = -ENOSPC;
	}
	if (ret < 0) {
		if (ret != -ENOSPC)
			mlog_errno(ret);
		return ret;
	}

	if (got < wc->w_clen) {
		/*
		 * Cut the write short.  What is left of it is not for us to
		 * zero anymore, the last cluster we have now is covered by the
		 * user range entirely.  Drop the folios of the old last
		 * cluster.
		 */
		wc->w_clusters_unused = wc->w_clen - got;
		wc->w_clen = got;

		for (i = ppc; i < 2 * ppc; i++) {
			struct folio *folio = wc->w_folios[i];

			if (!folio)
				continue;
			folio_unlock(folio);
			folio_mark_accessed(folio);
			folio_put(folio);
			wc->w_folios[i] = NULL;
		}
		if (wc->w_num_folios > ppc)
			wc->w_num_folios = ppc;
	}

	return 0;
}

/*
 * A direct write goes to the disk, it only needs the clusters allocated, the
 * folios around the user range zeroed and the physical location of each
 * cluster.  The latter is what the iomap mapping is made of.
 */
static int ocfs2_write_clusters_direct(struct address_space *mapping,
				       struct ocfs2_alloc_context *data_ac,
				       struct ocfs2_alloc_context *meta_ac,
				       struct ocfs2_write_ctxt *wc,
				       loff_t pos, unsigned len)
{
	struct inode *inode = mapping->host;
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);
	unsigned int ppc = ocfs2_pages_per_cluster(inode->i_sb);
	struct ocfs2_write_cluster_desc *desc;
	loff_t end = pos + len;
	int ret, i, win;
	u32 phys, num;

	if (wc->w_desc[0].c_new) {
		ret = ocfs2_dio_alloc_clusters(inode, wc, data_ac, meta_ac);
		if (ret)
			return ret;
		end = min_t(loff_t, end,
			    ocfs2_clusters_to_bytes(inode->i_sb,
						    wc->w_cpos + wc->w_clen));
	}

	/*
	 * Fill in the physical location of the clusters, an extent covers as
	 * many of them as it can.
	 */
	for (i = 0; i < wc->w_clen; ) {
		desc = &wc->w_desc[i];

		ret = ocfs2_get_clusters(inode, desc->c_cpos, &phys, &num,
					 NULL);
		if (ret) {
			mlog_errno(ret);
			return ret;
		}
		if (!phys) {
			mlog(ML_ERROR, "Inode %llu: no cluster at %u after dio allocation\n",
			     (unsigned long long)OCFS2_I(inode)->ip_blkno,
			     desc->c_cpos);
			return -EIO;
		}
		for (; num && i < wc->w_clen; i++, num--, phys++)
			wc->w_desc[i].c_phys = phys;
	}

	/*
	 * The folios are only there for the first and the last cluster,
	 * the ones in the middle are written by the dio as a whole.
	 */
	for (win = 0; win < (wc->w_clen > 1 ? 2 : 1); win++) {
		unsigned int fstart = win * ppc;
		unsigned int fend = min(wc->w_num_folios, fstart + ppc);
		loff_t cpos_byte;
		unsigned int local_len;
		loff_t user_pos;

		desc = win ? &wc->w_desc[wc->w_clen - 1] : &wc->w_desc[0];
		if (!desc->c_needs_zero || fend <= fstart)
			continue;

		/* The part of the user range which is in this cluster. */
		cpos_byte = ocfs2_clusters_to_bytes(inode->i_sb, desc->c_cpos);
		user_pos = max_t(loff_t, pos, cpos_byte);
		local_len = min_t(loff_t, end,
				  cpos_byte + osb->s_clustersize) - user_pos;

		ret = ocfs2_prepare_cluster_folios(mapping, &desc->c_phys,
						   desc->c_needs_zero, wc,
						   desc->c_cpos, user_pos,
						   local_len, fstart, fend);
		if (ret) {
			mlog_errno(ret);
			/*
			 * Commit every folio prepared so far over its whole
			 * range, whether or not the cluster was new.  The dio
			 * head/tail folios lie outside the user range, so the
			 * target-page offsets ocfs2_write_failure() uses are
			 * wrong for them, and a pre-existing unwritten extent
			 * (c_new == 0) must not skip the commit either.  Leaving
			 * them mapped and !uptodate would let a concurrent
			 * block_read_full_folio() fetch the uninitialized disk
			 * blocks through them once they are unlocked.
			 */
			for (i = 0; i < wc->w_num_folios; i++) {
				struct folio *folio = wc->w_folios[i];

				if (folio && folio_buffers(folio))
					block_commit_write(folio, 0,
							   folio_size(folio));
			}
			return ret;
		}
	}

	return 0;
}

static int ocfs2_write_cluster_by_desc(struct address_space *mapping,
				       struct ocfs2_alloc_context *data_ac,
				       struct ocfs2_alloc_context *meta_ac,
				       struct ocfs2_write_ctxt *wc,
				       loff_t pos, unsigned len)
{
	int ret, i;
	loff_t cluster_off;
	unsigned int local_len = len;
	struct ocfs2_write_cluster_desc *desc;
	struct ocfs2_super *osb = OCFS2_SB(mapping->host->i_sb);

	if (wc->w_type == OCFS2_WRITE_DIRECT)
		return ocfs2_write_clusters_direct(mapping, data_ac, meta_ac,
						   wc, pos, len);

	for (i = 0; i < wc->w_clen; i++) {
		desc = &wc->w_desc[i];

		/*
		 * We have to make sure that the total write passed in
		 * doesn't extend past a single cluster.
		 */
		local_len = len;
		cluster_off = pos & (osb->s_clustersize - 1);
		if ((cluster_off + local_len) > osb->s_clustersize)
			local_len = osb->s_clustersize - cluster_off;

		ret = ocfs2_write_cluster(mapping, &desc->c_phys,
					  desc->c_new,
					  desc->c_clear_unwritten,
					  desc->c_needs_zero,
					  data_ac, meta_ac,
					  wc, desc->c_cpos, pos, local_len);
		if (ret) {
			mlog_errno(ret);
			goto out;
		}

		len -= local_len;
		pos += local_len;
	}

	ret = 0;
out:
	return ret;
}

/*
 * ocfs2_write_end() wants to know which parts of the target page it
 * should complete the write on. It's easiest to compute them ahead of
 * time when a more complete view of the write is available.
 */
static void ocfs2_set_target_boundaries(struct ocfs2_super *osb,
					struct ocfs2_write_ctxt *wc,
					loff_t pos, unsigned len, int alloc)
{
	struct ocfs2_write_cluster_desc *desc;

	wc->w_target_from = pos & (PAGE_SIZE - 1);
	wc->w_target_to = wc->w_target_from + len;

	if (alloc == 0)
		return;

	/*
	 * Allocating write - we may have different boundaries based
	 * on page size and cluster size.
	 *
	 * NOTE: We can no longer compute one value from the other as
	 * the actual write length and user provided length may be
	 * different.
	 */

	if (wc->w_large_pages) {
		/*
		 * We only care about the 1st and last cluster within
		 * our range and whether they should be zero'd or not. Either
		 * value may be extended out to the start/end of a
		 * newly allocated cluster.
		 */
		desc = &wc->w_desc[0];
		if (desc->c_needs_zero)
			ocfs2_figure_cluster_boundaries(osb,
							desc->c_cpos,
							&wc->w_target_from,
							NULL);

		desc = &wc->w_desc[wc->w_clen - 1];
		if (desc->c_needs_zero)
			ocfs2_figure_cluster_boundaries(osb,
							desc->c_cpos,
							NULL,
							&wc->w_target_to);
	} else {
		wc->w_target_from = 0;
		wc->w_target_to = PAGE_SIZE;
	}
}

/*
 * Find the entry which covers a cluster.  Must be called with ip_lock held.
 */
static struct ocfs2_unwritten_extent *
ocfs2_find_unwritten(struct ocfs2_inode_info *oi, u32 cpos)
{
	struct ocfs2_unwritten_extent *ue;

	list_for_each_entry(ue, &oi->ip_unwritten_list, ue_ip_node) {
		if (cpos >= ue->ue_cpos && cpos - ue->ue_cpos < ue->ue_clusters)
			return ue;
	}
	return NULL;
}

/*
 * Is there an entry, which does not belong to @owner, on the clusters
 * [cpos, cend)?  That is, is another dio which is still in flight in charge of
 * some of them?
 */
static bool ocfs2_dio_foreign_unwritten(struct ocfs2_inode_info *oi,
					u32 cpos, u32 cend, void *owner)
{
	struct ocfs2_unwritten_extent *ue;
	bool found = false;

	spin_lock(&oi->ip_lock);
	list_for_each_entry(ue, &oi->ip_unwritten_list, ue_ip_node) {
		if (ue->ue_owner != owner && ue->ue_cpos < cend &&
		    cpos < ue->ue_cpos + ue->ue_clusters) {
			found = true;
			break;
		}
	}
	spin_unlock(&oi->ip_lock);

	return found;
}

/*
 * Check if this extent is marked UNWRITTEN by direct io. If so, we need not to
 * do the zero work. And should not to clear UNWRITTEN since it will be cleared
 * by the direct io procedure.
 *
 * A direct write never clears UNWRITTEN here, that is done when its io is
 * finished. The clusters it is going to zero are not put to the
 * ip_unwritten_list by this function, see ocfs2_dio_add_unwritten(), as the
 * write might get shortened afterwards.
 *
 * TODO:
 * mmap page_mkwrite faults clear c_needs_zero and c_clear_unwritten, relying
 * on the in-flight direct write to zero the cluster and convert the extent.
 * If the direct write fails after ocfs2_dio_wr_map_blocks() drops ip_alloc_sem
 * and ocfs2_inode_lock() before user pages are pinned or bios are submitted or
 * rw_lock, they will lose data or expose uninitialized disk blocks.  Buffered
 * writes wait for the dio first, see ocfs2_wait_foreign_unwritten(), but
 * page_mkwrite holds the inode cluster lock and ip_alloc_sem the conversion
 * needs, so it cannot wait there.
 */
static void ocfs2_unwritten_check_locked(struct inode *inode,
					 struct ocfs2_write_ctxt *wc,
					 struct ocfs2_write_cluster_desc *desc)
{
	struct ocfs2_inode_info *oi = OCFS2_I(inode);
	struct ocfs2_unwritten_extent *ue;

	if (!desc->c_needs_zero)
		return;

	ue = ocfs2_find_unwritten(oi, desc->c_cpos);
	/* A hole (c_new is 1) can not be on the list, don't trust it if it is. */
	if (ue && !WARN_ON_ONCE(desc->c_new)) {
		/*
		 * Needs not to zero no matter buffer or direct. The one who is
		 * zero the cluster is doing zero. And he will clear unwritten
		 * after all cluster io finished.
		 */
		desc->c_needs_zero = 0;
		desc->c_clear_unwritten = 0;
		/* match its own entry */
		if (wc->w_type == OCFS2_WRITE_DIRECT && wc->w_owner &&
		    ue->ue_owner == wc->w_owner)
			desc->c_dio_unwritten = 1;
		else
			/*
			 * Not ours. A direct write never gets here, it waits
			 * for the entries of the other dios before it maps,
			 * see ocfs2_dio_wr_map_blocks().
			 */
			WARN_ON_ONCE(wc->w_type == OCFS2_WRITE_DIRECT);
	} else if (wc->w_type == OCFS2_WRITE_DIRECT) {
		/* This direct write will doing zero. */
		desc->c_clear_unwritten = 0;
	}
}

/*
 * Is the cluster reported as unwritten to iomap?
 * Returns true for unwritten, false for mapped.
 */
static inline bool ocfs2_desc_dio_unwritten(struct ocfs2_write_cluster_desc *d)
{
	/*
	 * c_needs_zero: whether this mapping needs to be zeroed
	 * c_dio_unwritten: whether the conversion is my job
	 *
	 * c_needs_zero | c_dio_unwritten | source place             | reports
	 * ----------------------------------------------------------------
	 *     0        |      0          | written extent           | MAPPED
	 *              |                 | (a direct write never    |
	 *              |                 | sees an unwritten one    |
	 *              |                 | owned by another dio, it |
	 *              |                 | waits for it first)      |
	 * ------------------------------------------------------------------
	 *     1        |      0          | buffered/mmap write;     | UNWRITTEN
	 *              |                 | transitional state before|
	 *              |                 | ocfs2_dio_add_unwritten  |
	 * ------------------------------------------------------------------
	 *     0        |      1          | unwritten check          | UNWRITTEN
	 *              |                 | found its own entry      |
	 * ------------------------------------------------------------------
	 *     1        |      1          | ocfs2_dio_add_unwritten  | UNWRITTEN
	 */
	return d->c_needs_zero || d->c_dio_unwritten;
}

/*
 * iomap takes one mapping which is of one type and contiguous on the disk.
 * Cut the clusters of a direct write at the first one which is not like the
 * first, they are mapped by the next ->iomap_begin().  Also, the clusters to
 * be allocated are all new or none of them is.
 *
 * Returns the number of clusters to be allocated.
 */
static unsigned int ocfs2_dio_trim_write_ctxt(struct ocfs2_write_ctxt *wc)
{
	struct ocfs2_write_cluster_desc *first = &wc->w_desc[0];
	u32 i;

	for (i = 1; i < wc->w_clen; i++) {
		struct ocfs2_write_cluster_desc *d = &wc->w_desc[i];

		if (d->c_new != first->c_new ||
		    ocfs2_desc_dio_unwritten(d) !=
				ocfs2_desc_dio_unwritten(first))
			break;
		/* mapped clusters */
		if (!d->c_new && d->c_phys != d[-1].c_phys + 1)
			break;
	}
	wc->w_clen = i;

	/*
	 * c_new is 0 for mapped clusters, which means they are not
	 * allocated by this write.
	 */
	return first->c_new ? wc->w_clen : 0;
}

/*
 * Record the clusters a direct write zeroed (or is going to convert) in
 * ip_unwritten_list, until ocfs2_dio_end_io_write() converts them.  The
 * entries are also on wc->w_unwritten_list, so that they are freed with the
 * write context if the write fails. Once the write has succeeded, the caller
 * detaches them from it, see ocfs2_dio_detach_unwritten().
 */
static int ocfs2_dio_add_unwritten(struct inode *inode,
				   struct ocfs2_write_ctxt *wc)
{
	struct ocfs2_inode_info *oi = OCFS2_I(inode);
	struct ocfs2_unwritten_extent *ue;
	u32 i, j;

	for (i = 0; i < wc->w_clen; i = j) {
		j = i + 1;
		if (!wc->w_desc[i].c_needs_zero)
			continue;
		while (j < wc->w_clen && wc->w_desc[j].c_needs_zero)
			j++;

		ue = kmalloc_obj(struct ocfs2_unwritten_extent, GFP_NOFS);
		if (!ue)
			return -ENOMEM;
		ue->ue_cpos = wc->w_desc[i].c_cpos;
		ue->ue_clusters = j - i;
		ue->ue_owner = wc->w_owner;
		INIT_LIST_HEAD(&ue->ue_ip_node);
		list_add_tail(&ue->ue_node, &wc->w_unwritten_list);
	}

	spin_lock(&oi->ip_lock);
	list_for_each_entry(ue, &wc->w_unwritten_list, ue_node)
		list_add_tail(&ue->ue_ip_node, &oi->ip_unwritten_list);
	spin_unlock(&oi->ip_lock);

	for (i = 0; i < wc->w_clen; i++) {
		if (wc->w_desc[i].c_needs_zero)
			wc->w_desc[i].c_dio_unwritten = 1;
	}

	return 0;
}

/*
 * Populate each single-cluster write descriptor in the write context
 * with information about the i/o to be done.
 *
 * Returns the number of clusters that will have to be allocated, as
 * well as a worst case estimate of the number of extent records that
 * would have to be created during a write to an unwritten region.
 */
static int ocfs2_populate_write_desc(struct inode *inode,
				     struct ocfs2_write_ctxt *wc,
				     unsigned int *clusters_to_alloc,
				     unsigned int *extents_to_split)
{
	int ret;
	struct ocfs2_write_cluster_desc *desc;
	unsigned int num_clusters = 0;
	unsigned int ext_flags = 0;
	u32 phys = 0;
	int i;

	*clusters_to_alloc = 0;
	*extents_to_split = 0;

	for (i = 0; i < wc->w_clen; i++) {
		desc = &wc->w_desc[i];
		desc->c_cpos = wc->w_cpos + i;

		if (num_clusters == 0) {
			/*
			 * Need to look up the next extent record.
			 */
			ret = ocfs2_get_clusters(inode, desc->c_cpos, &phys,
						 &num_clusters, &ext_flags);
			if (ret) {
				mlog_errno(ret);
				goto out;
			}

			/* We should already CoW the refcountd extent. */
			BUG_ON(ext_flags & OCFS2_EXT_REFCOUNTED);

			/*
			 * Assume worst case - that we're writing in
			 * the middle of the extent.
			 *
			 * We can assume that the write proceeds from
			 * left to right, in which case the extent
			 * insert code is smart enough to coalesce the
			 * next splits into the previous records created.
			 */
			if (ext_flags & OCFS2_EXT_UNWRITTEN)
				*extents_to_split = *extents_to_split + 2;
		} else if (phys) {
			/*
			 * Only increment phys if it doesn't describe
			 * a hole.
			 */
			phys++;
		}

		/*
		 * If w_first_new_cpos is < UINT_MAX, we have a non-sparse
		 * file that got extended.  w_first_new_cpos tells us
		 * where the newly allocated clusters are so we can
		 * zero them.
		 */
		if (desc->c_cpos >= wc->w_first_new_cpos) {
			BUG_ON(phys == 0);
			desc->c_needs_zero = 1;
		}

		desc->c_phys = phys;
		if (phys == 0) {
			desc->c_new = 1;
			desc->c_needs_zero = 1;
			desc->c_clear_unwritten = 1;
			*clusters_to_alloc = *clusters_to_alloc + 1;
		}

		if (ext_flags & OCFS2_EXT_UNWRITTEN) {
			desc->c_clear_unwritten = 1;
			desc->c_needs_zero = 1;
		}

		num_clusters--;
	}

	/*
	 * One ip_lock hold for the whole range.  A direct write can span
	 * thousands of clusters and taking the lock per cluster costs a
	 * round trip each.
	 */
	spin_lock(&OCFS2_I(inode)->ip_lock);
	for (i = 0; i < wc->w_clen; i++)
		ocfs2_unwritten_check_locked(inode, wc, &wc->w_desc[i]);
	spin_unlock(&OCFS2_I(inode)->ip_lock);

	ret = 0;
out:
	return ret;
}

static int ocfs2_write_begin_inline(struct address_space *mapping,
				    struct inode *inode,
				    struct ocfs2_write_ctxt *wc)
{
	int ret;
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);
	struct folio *folio;
	handle_t *handle;
	struct ocfs2_dinode *di = (struct ocfs2_dinode *)wc->w_di_bh->b_data;

	handle = ocfs2_start_trans(osb, OCFS2_INODE_UPDATE_CREDITS);
	if (IS_ERR(handle)) {
		ret = PTR_ERR(handle);
		mlog_errno(ret);
		goto out;
	}

	folio = __filemap_get_folio(mapping, 0,
			FGP_LOCK | FGP_ACCESSED | FGP_CREAT, GFP_NOFS);
	if (IS_ERR(folio)) {
		ocfs2_commit_trans(osb, handle);
		ret = PTR_ERR(folio);
		mlog_errno(ret);
		goto out;
	}
	/*
	 * If we don't set w_num_folios then this folio won't get unlocked
	 * and freed on cleanup of the write context.
	 */
	wc->w_target_folio = folio;
	wc->w_folios[0] = folio;
	wc->w_num_folios = 1;

	ret = ocfs2_journal_access_di(handle, INODE_CACHE(inode), wc->w_di_bh,
				      OCFS2_JOURNAL_ACCESS_WRITE);
	if (ret) {
		ocfs2_commit_trans(osb, handle);

		mlog_errno(ret);
		goto out;
	}

	if (!(OCFS2_I(inode)->ip_dyn_features & OCFS2_INLINE_DATA_FL))
		ocfs2_set_inode_data_inline(inode, di);

	if (!folio_test_uptodate(folio)) {
		ret = ocfs2_read_inline_data(inode, folio, wc->w_di_bh);
		if (ret) {
			ocfs2_commit_trans(osb, handle);

			goto out;
		}
	}

	wc->w_handle = handle;
out:
	return ret;
}

int ocfs2_size_fits_inline_data(struct buffer_head *di_bh, u64 new_size)
{
	struct ocfs2_dinode *di = (struct ocfs2_dinode *)di_bh->b_data;

	if (new_size <= le16_to_cpu(di->id2.i_data.id_count))
		return 1;
	return 0;
}

static int ocfs2_try_to_write_inline_data(struct address_space *mapping,
		struct inode *inode, loff_t pos, size_t len,
		struct folio *mmap_folio, struct ocfs2_write_ctxt *wc)
{
	int ret, written = 0;
	loff_t end = pos + len;
	struct ocfs2_inode_info *oi = OCFS2_I(inode);
	struct ocfs2_dinode *di = NULL;

	trace_ocfs2_try_to_write_inline_data((unsigned long long)oi->ip_blkno,
					     len, (unsigned long long)pos,
					     oi->ip_dyn_features);

	/*
	 * Handle inodes which already have inline data 1st.
	 */
	if (oi->ip_dyn_features & OCFS2_INLINE_DATA_FL) {
		if (mmap_folio == NULL &&
		    ocfs2_size_fits_inline_data(wc->w_di_bh, end))
			goto do_inline_write;

		/*
		 * The write won't fit - we have to give this inode an
		 * inline extent list now.
		 */
		ret = ocfs2_convert_inline_data_to_extents(inode, wc->w_di_bh);
		if (ret)
			mlog_errno(ret);
		goto out;
	}

	/*
	 * Check whether the inode can accept inline data.
	 */
	if (oi->ip_clusters != 0 || i_size_read(inode) != 0)
		return 0;

	/*
	 * Check whether the write can fit.
	 */
	di = (struct ocfs2_dinode *)wc->w_di_bh->b_data;
	if (mmap_folio ||
	    end > ocfs2_max_inline_data_with_xattr(inode->i_sb, di))
		return 0;

do_inline_write:
	ret = ocfs2_write_begin_inline(mapping, inode, wc);
	if (ret) {
		mlog_errno(ret);
		goto out;
	}

	/*
	 * This signals to the caller that the data can be written
	 * inline.
	 */
	written = 1;
out:
	return written ? written : ret;
}

/*
 * This function only does anything for file systems which can't
 * handle sparse files.
 *
 * What we want to do here is fill in any hole between the current end
 * of allocation and the end of our write. That way the rest of the
 * write path can treat it as an non-allocating write, which has no
 * special case code for sparse/nonsparse files.
 */
static int ocfs2_expand_nonsparse_inode(struct inode *inode,
					struct buffer_head *di_bh,
					loff_t pos, unsigned len,
					struct ocfs2_write_ctxt *wc)
{
	int ret;
	loff_t newsize = pos + len;

	BUG_ON(ocfs2_sparse_alloc(OCFS2_SB(inode->i_sb)));

	if (newsize <= i_size_read(inode))
		return 0;

	ret = ocfs2_extend_no_holes(inode, di_bh, newsize, pos);
	if (ret)
		mlog_errno(ret);

	/* There is no wc if this is call from direct. */
	if (wc)
		wc->w_first_new_cpos =
			ocfs2_clusters_for_bytes(inode->i_sb, i_size_read(inode));

	return ret;
}

static int ocfs2_zero_tail(struct inode *inode, struct buffer_head *di_bh,
			   loff_t pos)
{
	int ret = 0;

	BUG_ON(!ocfs2_sparse_alloc(OCFS2_SB(inode->i_sb)));
	if (pos > i_size_read(inode))
		ret = ocfs2_zero_extend(inode, di_bh, pos);

	return ret;
}

/*
 * Does a direct write have folios to zero around its user range?
 * See ocfs2_grab_folios_direct(), this has to agree with it.
 */
static bool ocfs2_dio_need_zero_folios(struct inode *inode,
				       struct ocfs2_write_ctxt *wc,
				       loff_t pos, unsigned len)
{
	unsigned int ppc = ocfs2_pages_per_cluster(inode->i_sb);
	unsigned long target_index = pos >> PAGE_SHIFT;
	unsigned long end_index = (pos + len - 1) >> PAGE_SHIFT;
	loff_t last_byte = max_t(loff_t, pos + len, i_size_read(inode));
	unsigned long last_index = ((last_byte - 1) >> PAGE_SHIFT) + 1;
	unsigned int nr_win = wc->w_clen > 1 ? 2 : 1;
	int win, i;

	for (win = 0; win < nr_win; win++) {
		struct ocfs2_write_cluster_desc *desc =
			win ? &wc->w_desc[wc->w_clen - 1] : &wc->w_desc[0];
		unsigned long start;

		if (!desc->c_needs_zero)
			continue;

		start = ocfs2_align_clusters_to_page_index(inode->i_sb,
							    desc->c_cpos);
		for (i = 0; i < ppc && start + i < last_index; i++) {
			if (start + i < target_index || start + i > end_index)
				return true;
		}
	}
	return false;
}

/*
 * A buffered write is cut by the caller into pieces of up to a page, and the
 * clusters it touches have to fit in a page.
 *
 * A direct write is not, it may span many clusters, which are all of the same
 * kind: all of them are to be allocated or none is, and either all of them are
 * unwritten or none is.  How many of the clusters asked for are used is up to
 * this function, see w_clen of the returned context.
 *
 * @owner is only used by a direct write, it is what ocfs2_dio_end_io_write()
 * finds the unwritten clusters recorded for this write by.
 */
int ocfs2_write_begin_nolock(struct address_space *mapping,
		loff_t pos, unsigned len, ocfs2_write_type_t type,
		struct folio **foliop, void **fsdata,
		struct buffer_head *di_bh, struct folio *mmap_folio,
		void *owner, loff_t *touched_end)
{
	int ret, cluster_of_pages, credits = OCFS2_INODE_UPDATE_CREDITS;
	unsigned int clusters_to_alloc, extents_to_split, clusters_need = 0;
	struct ocfs2_write_ctxt *wc;
	struct inode *inode = mapping->host;
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);
	struct ocfs2_dinode *di;
	struct ocfs2_alloc_context *data_ac = NULL;
	struct ocfs2_alloc_context *meta_ac = NULL;
	handle_t *handle;
	struct ocfs2_extent_tree et;
	int try_free = 1, ret1;
	u32 prev_clusters, added = 0;

try_again:
	added = 0;
	/* Nothing of ours is in the page cache until the clusters are written. */
	if (touched_end)
		*touched_end = pos;
	ret = ocfs2_alloc_write_ctxt(&wc, osb, pos, len, type, di_bh, owner);
	if (ret) {
		mlog_errno(ret);
		return ret;
	}

	/* A direct write is never inline, it is not even allowed to start. */
	if (type != OCFS2_WRITE_DIRECT && ocfs2_supports_inline_data(osb)) {
		ret = ocfs2_try_to_write_inline_data(mapping, inode, pos, len,
						     mmap_folio, wc);
		if (ret == 1) {
			ret = 0;
			goto success;
		}
		if (ret < 0) {
			mlog_errno(ret);
			goto out;
		}
	}

	/* Direct io change i_size itself, should not zero tail here. */
	if (type != OCFS2_WRITE_DIRECT) {
		if (ocfs2_sparse_alloc(osb))
			ret = ocfs2_zero_tail(inode, di_bh, pos);
		else
			ret = ocfs2_expand_nonsparse_inode(inode, di_bh, pos,
							   len, wc);
		if (ret) {
			mlog_errno(ret);
			goto out;
		}
	}

	ret = ocfs2_check_range_for_refcount(inode, pos, len);
	if (ret < 0) {
		mlog_errno(ret);
		goto out;
	} else if (ret == 1) {
		clusters_need = wc->w_clen;
		ret = ocfs2_refcount_cow(inode, di_bh,
					 wc->w_cpos, wc->w_clen, UINT_MAX);
		if (ret) {
			mlog_errno(ret);
			goto out;
		}
	}

	ret = ocfs2_populate_write_desc(inode, wc, &clusters_to_alloc,
					&extents_to_split);
	if (ret) {
		mlog_errno(ret);
		goto out;
	}

	if (type == OCFS2_WRITE_DIRECT) {
		/*
		 * Direct write never splits an extent here, they are converted
		 * when the io is done. What it can do is to allocate.
		 */
		extents_to_split = 0;
		clusters_to_alloc = ocfs2_dio_trim_write_ctxt(wc);
		len = min_t(loff_t, len,
			    ocfs2_clusters_to_bytes(inode->i_sb,
						    wc->w_cpos + wc->w_clen) - pos);
	}
	clusters_need += clusters_to_alloc;

	di = (struct ocfs2_dinode *)wc->w_di_bh->b_data;

	trace_ocfs2_write_begin_nolock(
			(unsigned long long)OCFS2_I(inode)->ip_blkno,
			(long long)i_size_read(inode),
			le32_to_cpu(di->i_clusters),
			pos, len, type, mmap_folio,
			clusters_to_alloc, extents_to_split);

	/*
	 * We set w_target_from, w_target_to here so that
	 * ocfs2_write_end() knows which range in the target page to
	 * write out. An allocation requires that we write the entire
	 * cluster range.
	 */
	if (clusters_to_alloc || extents_to_split) {
		/*
		 * A direct write gets all its clusters from one
		 * ocfs2_add_inode_data() call, which adds at most one
		 * extent record.  A buffered write adds one record per
		 * cluster and may have to split unwritten extents.
		 */
		ocfs2_init_dinode_extent_tree(&et, INODE_CACHE(inode),
					      wc->w_di_bh);
		if (type == OCFS2_WRITE_DIRECT)
			ret = ocfs2_lock_allocators_dio(inode, &et,
							clusters_to_alloc,
							&data_ac, &meta_ac);
		else
			ret = ocfs2_lock_allocators(inode, &et,
						    clusters_to_alloc,
						    extents_to_split,
						    &data_ac, &meta_ac);
		if (ret) {
			mlog_errno(ret);
			goto out;
		}

		if (data_ac)
			data_ac->ac_resv = &OCFS2_I(inode)->ip_la_data_resv;

		credits = ocfs2_calc_extend_credits(inode->i_sb,
						    &di->id2.i_list);
	} else if (type == OCFS2_WRITE_DIRECT) {
		/*
		 * Direct write needs not to start trans if no extents alloc,
		 * unless there are folios to zero.
		 */
		if (!ocfs2_dio_need_zero_folios(inode, wc, pos, len)) {
			ret = ocfs2_dio_add_unwritten(inode, wc);
			if (ret) {
				mlog_errno(ret);
				goto out;
			}
			goto success;
		}
	}

	/*
	 * We have to zero sparse allocated clusters, unwritten extent clusters,
	 * and non-sparse clusters we just extended. For non-sparse writes,
	 * we know zeros will only be needed in the first and/or last cluster.
	 */
	if (wc->w_clen && (wc->w_desc[0].c_needs_zero ||
			   wc->w_desc[wc->w_clen - 1].c_needs_zero))
		cluster_of_pages = 1;
	else
		cluster_of_pages = 0;

	ocfs2_set_target_boundaries(osb, wc, pos, len, cluster_of_pages);

	handle = ocfs2_start_trans(osb, credits);
	if (IS_ERR(handle)) {
		ret = PTR_ERR(handle);
		mlog_errno(ret);
		goto out;
	}

	wc->w_handle = handle;

	/*
	 * Nobody else changes the clusters of the inode while we hold
	 * ip_alloc_sem, what has been added since is ours.
	 */
	spin_lock(&OCFS2_I(inode)->ip_lock);
	prev_clusters = OCFS2_I(inode)->ip_clusters;
	spin_unlock(&OCFS2_I(inode)->ip_lock);

	if (clusters_to_alloc) {
		ret = dquot_alloc_space_nodirty(inode,
			ocfs2_clusters_to_bytes(osb->sb, clusters_to_alloc));
		if (ret)
			goto out_commit;
	}

	ret = ocfs2_journal_access_di(handle, INODE_CACHE(inode), wc->w_di_bh,
				      OCFS2_JOURNAL_ACCESS_WRITE);
	if (ret) {
		mlog_errno(ret);
		goto out_quota;
	}

	/*
	 * Fill our folio array first. That way we've grabbed enough so
	 * that we can zero and flush if we error after adding the
	 * extent.
	 */
	ret = ocfs2_grab_folios_for_write(mapping, wc, wc->w_cpos, pos, len,
			cluster_of_pages, mmap_folio);
	if (ret) {
		/*
		 * ocfs2_grab_folios_for_write() returns -EAGAIN if it
		 * could not lock the target folio. In this case, we exit
		 * with no error and no target folio. This will trigger
		 * the caller, page_mkwrite(), to re-try the operation.
		 */
		if (type == OCFS2_WRITE_MMAP && ret == -EAGAIN) {
			BUG_ON(wc->w_target_folio);
			ret = 0;
			goto out_quota;
		}

		mlog_errno(ret);
		goto out_quota;
	}

	ret = ocfs2_write_cluster_by_desc(mapping, data_ac, meta_ac, wc, pos,
					  len);
	if (wc->w_clusters_unused) {
		/* A direct write got a shorter chunk than reserved. */
		dquot_free_space(inode,
			ocfs2_clusters_to_bytes(osb->sb, wc->w_clusters_unused));
		clusters_to_alloc -= wc->w_clusters_unused;
		wc->w_clusters_unused = 0;
	}
	/*
	 * w_clen is final now, so this is the range whose head and tail
	 * folios may have been zeroed, whether or not the write succeeded.
	 * The caller needs it to clean up behind the locks.
	 */
	if (touched_end)
		*touched_end = ocfs2_clusters_to_bytes(inode->i_sb,
						       wc->w_cpos + wc->w_clen);
	if (ret) {
		mlog_errno(ret);
		goto out_quota;
	}

	if (type == OCFS2_WRITE_DIRECT) {
		ret = ocfs2_dio_add_unwritten(inode, wc);
		if (ret) {
			int i;

			mlog_errno(ret);
			/*
			 * The head/tail folios were prepared but not committed:
			 * ocfs2_map_folio_blocks() mapped their buffers to the
			 * unwritten extent and left them !uptodate.  A read
			 * treats an unwritten extent as a hole only through
			 * ocfs2_get_block(); these already-mapped buffers bypass
			 * it, so block_read_full_folio() would fetch the
			 * uninitialized disk blocks through them.  Commit the
			 * zeroed content to make the buffers uptodate before the
			 * folios are unlocked.
			 */
			for (i = 0; i < wc->w_num_folios; i++) {
				struct folio *folio = wc->w_folios[i];

				if (folio && folio_buffers(folio))
					block_commit_write(folio, 0,
							   folio_size(folio));
			}
			goto out_quota;
		}
	}

	if (data_ac)
		ocfs2_free_alloc_context(data_ac);
	if (meta_ac)
		ocfs2_free_alloc_context(meta_ac);

success:
	if (foliop)
		*foliop = wc->w_target_folio;
	*fsdata = wc;
	return 0;
out_quota:
	/*
	 * Give back the quota of the clusters which were not allocated. Those
	 * which already are in the extent tree stay, and so does their quota.
	 */
	spin_lock(&OCFS2_I(inode)->ip_lock);
	added = OCFS2_I(inode)->ip_clusters - prev_clusters;
	spin_unlock(&OCFS2_I(inode)->ip_lock);
	if (clusters_to_alloc > added)
		dquot_free_space(inode,
			ocfs2_clusters_to_bytes(osb->sb,
				clusters_to_alloc - added));
out_commit:
	/*
	 * The transaction commits the clusters added to the extent tree even
	 * on error, so record them for i_blocks and fsync just like the
	 * success path does.
	 */
	if (added) {
		inode->i_blocks = ocfs2_inode_sector_count(inode);
		ocfs2_update_inode_fsync_trans(handle, inode, 1);
	}
	ocfs2_commit_trans(osb, handle);

out:
	/*
	 * The mmapped page won't be unlocked in ocfs2_free_write_ctxt(),
	 * even in case of error here like ENOSPC and ENOMEM. So, we need
	 * to unlock the target page manually to prevent deadlocks when
	 * retrying again on ENOSPC, or when returning non-VM_FAULT_LOCKED
	 * to VM code.
	 */
	if (wc->w_target_locked)
		folio_unlock(mmap_folio);

	/*
	 * Release the suballocator inodes before ocfs2_free_write_ctxt() runs
	 * the cached deallocs: those take inode_lock() on the same
	 * EXTENT_ALLOC_SYSTEM_INODE that meta_ac still holds here.
	 */
	if (data_ac) {
		ocfs2_free_alloc_context(data_ac);
		data_ac = NULL;
	}
	if (meta_ac) {
		ocfs2_free_alloc_context(meta_ac);
		meta_ac = NULL;
	}

	ocfs2_free_write_ctxt(inode, wc);

	if (ret == -ENOSPC && try_free) {
		/*
		 * Try to free some truncate log so that we can have enough
		 * clusters to allocate.
		 */
		try_free = 0;

		ret1 = ocfs2_try_to_free_truncate_log(osb, clusters_need);
		if (ret1 == 1)
			goto try_again;

		if (ret1 < 0)
			mlog_errno(ret1);
	}

	return ret;
}

/*
 * Wait for direct writes still in flight on [pos, pos + len) to finish.
 * A buffered write must not defer its zeroing to a dio which may never
 * convert the cluster: if that dio ends short or fails, the cluster stays
 * unwritten on disk and the buffered data reads back as zeroes.
 *
 * Must be called without ip_alloc_sem or the inode cluster lock held,
 * because ocfs2_dio_end_io_write() takes both to convert.  i_rwsem is held
 * by every caller and all entries are added under it, so the set can only
 * shrink while we wait and no retry is needed.
 */
static int ocfs2_wait_foreign_unwritten(struct inode *inode, loff_t pos,
					unsigned int len)
{
	struct ocfs2_inode_info *oi = OCFS2_I(inode);
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);
	/*
	 * An extending write zeroes the gap from i_size, so wait on the
	 * cluster containing i_size too: a dio there may still convert it
	 * after ocfs2_zero_extend() skipped it as unwritten, exposing the
	 * unzeroed tail below the new i_size.
	 */
	u32 cstart = min_t(loff_t, pos, i_size_read(inode)) >>
		     osb->s_clustersize_bits;
	u32 cend = ocfs2_clusters_for_bytes(inode->i_sb, pos + len);

	if (!ocfs2_dio_foreign_unwritten(oi, cstart, cend, NULL))
		return 0;

	return wait_event_killable(oi->ip_unwritten_wq,
			!ocfs2_dio_foreign_unwritten(oi, cstart, cend, NULL));
}

static int ocfs2_write_begin(const struct kiocb *iocb,
			     struct address_space *mapping,
			     loff_t pos, unsigned len,
			     struct folio **foliop, void **fsdata)
{
	int ret;
	struct buffer_head *di_bh = NULL;
	struct inode *inode = mapping->host;

	ret = ocfs2_wait_foreign_unwritten(inode, pos, len);
	if (ret)
		return ret;

	ret = ocfs2_inode_lock(inode, &di_bh, 1);
	if (ret) {
		mlog_errno(ret);
		return ret;
	}

	/*
	 * Take alloc sem here to prevent concurrent lookups. That way
	 * the mapping, zeroing and tree manipulation within
	 * ocfs2_write() will be safe against ->read_folio(). This
	 * should also serve to lock out allocation from a shared
	 * writeable region.
	 */
	down_write(&OCFS2_I(inode)->ip_alloc_sem);

	ret = ocfs2_write_begin_nolock(mapping, pos, len, OCFS2_WRITE_BUFFER,
				       foliop, fsdata, di_bh, NULL, NULL, NULL);
	if (ret) {
		mlog_errno(ret);
		goto out_fail;
	}

	brelse(di_bh);

	return 0;

out_fail:
	up_write(&OCFS2_I(inode)->ip_alloc_sem);

	brelse(di_bh);
	ocfs2_inode_unlock(inode, 1);

	return ret;
}

static void ocfs2_write_end_inline(struct inode *inode, loff_t pos,
				   unsigned len, unsigned *copied,
				   struct ocfs2_dinode *di,
				   struct ocfs2_write_ctxt *wc)
{
	if (unlikely(*copied < len)) {
		if (!folio_test_uptodate(wc->w_target_folio)) {
			*copied = 0;
			return;
		}
	}

	memcpy_from_folio(di->id2.i_data.id_data + pos, wc->w_target_folio,
			pos, *copied);

	trace_ocfs2_write_end_inline(
	     (unsigned long long)OCFS2_I(inode)->ip_blkno,
	     (unsigned long long)pos, *copied,
	     le16_to_cpu(di->id2.i_data.id_count),
	     le16_to_cpu(di->i_dyn_features));
}

/*
 * The head/tail folios a direct write zeroed are outside the range iomap
 * invalidates, and they can be wholly beyond i_size until ->end_io() updates
 * it.  Writeback will not submit such buffers: __block_write_full_folio()
 * clears their dirty bit without writing them, so the zeroes would never
 * reach the disk and the cluster would expose stale blocks once
 * ocfs2_dio_end_io_write() converts it.  Flushing at completion is too late,
 * by then the buffers may already have been cleaned or the folio reclaimed.
 * Write them here, while the folios are locked and the clusters are ours.
 *
 * The folio lock keeps the buffers alive and excludes any other io on them,
 * so no extra buffer reference is needed and a write error seen in the second
 * pass can only come from the first.
 */
static int ocfs2_dio_write_zero_folios(struct ocfs2_write_ctxt *wc)
{
	int i, ret = 0;

	/* Submit them all before waiting, a cluster can span many folios. */
	for (i = 0; i < wc->w_num_folios; i++) {
		struct folio *folio = wc->w_folios[i];
		struct buffer_head *bh, *head;

		if (!folio)
			continue;
		head = folio_buffers(folio);
		if (!head)
			continue;

		/*
		 * Tag the folio for writeback before submitting its buffers,
		 * as __block_write_full_folio() does.  clear_dirty_for_io()
		 * drops PG_dirty and write-protects any mmap so a concurrent
		 * write re-dirties it; start_writeback() then clears the
		 * PAGECACHE_TAG_DIRTY that block_commit_write() left and sets
		 * PAGECACHE_TAG_WRITEBACK.  Without the pairing the dirty tag
		 * survives, so a RWF_NOWAIT direct read keeps seeing the folio
		 * as needing writeback and writeback never clears it.  Wait out
		 * any earlier writeback first: start_writeback() BUGs on a
		 * folio already under writeback.
		 */
		folio_wait_writeback(folio);
		folio_clear_dirty_for_io(folio);
		folio_start_writeback(folio);

		bh = head;
		do {
			lock_buffer(bh);
			/*
			 * Clear a stale error bit from an earlier writeback; no
			 * write of this operation has completed yet, so only the
			 * wait pass below may latch an error into ret.
			 */
			clear_buffer_write_io_error(bh);
			if (!buffer_dirty(bh)) {
				unlock_buffer(bh);
				goto next;
			}
			if (!buffer_mapped(bh) || !buffer_uptodate(bh) ||
			    buffer_delay(bh) || buffer_unwritten(bh)) {
				unlock_buffer(bh);
				if (!ret)
					ret = -EIO;
				goto next;
			}
			clear_buffer_dirty(bh);
			bh_submit(bh, REQ_OP_WRITE | REQ_SYNC, bh_end_write);
next:
			bh = bh->b_this_page;
		} while (bh != head);
	}

	for (i = 0; i < wc->w_num_folios; i++) {
		struct folio *folio = wc->w_folios[i];
		struct buffer_head *bh, *head;

		if (!folio)
			continue;
		head = folio_buffers(folio);
		if (!head)
			continue;

		bh = head;
		do {
			wait_on_buffer(bh);
			if (buffer_write_io_error(bh) && !ret)
				ret = -EIO;
			bh = bh->b_this_page;
		} while (bh != head);

		/* Every buffer is on disk; end the writeback started above. */
		folio_end_writeback(folio);
	}

	return ret;
}

int ocfs2_write_end_nolock(struct address_space *mapping, loff_t pos,
		unsigned len, unsigned copied, void *fsdata)
{
	int i, ret;
	size_t from, to, start = pos & (PAGE_SIZE - 1);
	struct inode *inode = mapping->host;
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);
	struct ocfs2_write_ctxt *wc = fsdata;
	struct ocfs2_dinode *di = (struct ocfs2_dinode *)wc->w_di_bh->b_data;
	handle_t *handle = wc->w_handle;

	BUG_ON(!list_empty(&wc->w_unwritten_list));

	if (handle) {
		ret = ocfs2_journal_access_di(handle, INODE_CACHE(inode),
				wc->w_di_bh, OCFS2_JOURNAL_ACCESS_WRITE);
		if (ret) {
			copied = ret;
			mlog_errno(ret);
			/*
			 * The direct head/tail folios were mapped and zeroed but
			 * not committed.  Commit them before they are unlocked,
			 * so a concurrent reader cannot fetch the uninitialized
			 * disk blocks through the mapped !uptodate buffers, as on
			 * the ocfs2_dio_add_unwritten() error path.
			 */
			if (wc->w_type == OCFS2_WRITE_DIRECT) {
				for (i = 0; i < wc->w_num_folios; i++) {
					struct folio *folio = wc->w_folios[i];

					if (folio && folio_buffers(folio))
						block_commit_write(folio, 0,
								   folio_size(folio));
				}
			}
			goto out;
		}
	}

	if (OCFS2_I(inode)->ip_dyn_features & OCFS2_INLINE_DATA_FL) {
		ocfs2_write_end_inline(inode, pos, len, &copied, di, wc);
		goto out_write_size;
	}

	if (unlikely(copied < len) && wc->w_target_folio) {
		loff_t new_isize;

		if (!folio_test_uptodate(wc->w_target_folio))
			copied = 0;

		new_isize = max_t(loff_t, i_size_read(inode), pos + copied);
		if (new_isize > folio_pos(wc->w_target_folio))
			ocfs2_zero_new_buffers(wc->w_target_folio, start+copied,
					       start+len);
		else {
			/*
			 * When folio is fully beyond new isize (data copy
			 * failed), do not bother zeroing the folio. Invalidate
			 * it instead so that writeback does not get confused
			 * put page & buffer dirty bits into inconsistent
			 * state.
			 */
			block_invalidate_folio(wc->w_target_folio, 0,
					folio_size(wc->w_target_folio));
		}
	}
	if (wc->w_target_folio)
		flush_dcache_folio(wc->w_target_folio);

	for (i = 0; i < wc->w_num_folios; i++) {
		struct folio *folio = wc->w_folios[i];

		/* This is the direct io target folio */
		if (folio == NULL)
			continue;

		if (folio == wc->w_target_folio) {
			from = wc->w_target_from;
			to = wc->w_target_to;

			BUG_ON(from > folio_size(folio) ||
			       to > folio_size(folio) ||
			       to < from);
		} else {
			/*
			 * Pages adjacent to the target (if any) imply
			 * a hole-filling write in which case we want
			 * to flush their entire range.
			 */
			from = 0;
			to = folio_size(folio);
		}

		if (folio_buffers(folio)) {
			if (handle && ocfs2_should_order_data(inode)) {
				loff_t start_byte = folio_pos(folio) + from;
				loff_t length = to - from;
				ocfs2_jbd2_inode_add_write(handle, inode,
							   start_byte, length);
			}
			block_commit_write(folio, from, to);
		}
	}

	if (wc->w_type == OCFS2_WRITE_DIRECT) {
		ret = ocfs2_dio_write_zero_folios(wc);
		if (ret) {
			copied = ret;
			/*
			 * On failure out_write_size still runs: the allocation
			 * is committed below regardless, so refresh i_blocks and
			 * record the fsync transaction; a first-mapping failure
			 * has no end_io to do it later.
			 */
		}
	}

out_write_size:
	/* Direct io do not update i_size here. */
	if (wc->w_type != OCFS2_WRITE_DIRECT) {
		pos += copied;
		if (pos > i_size_read(inode)) {
			i_size_write(inode, pos);
			mark_inode_dirty(inode);
		}
		inode->i_blocks = ocfs2_inode_sector_count(inode);
		di->i_size = cpu_to_le64((u64)i_size_read(inode));
		inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
		di->i_mtime = di->i_ctime = cpu_to_le64(inode_get_mtime_sec(inode));
		di->i_mtime_nsec = di->i_ctime_nsec = cpu_to_le32(inode_get_mtime_nsec(inode));
	} else if (wc->w_type == OCFS2_WRITE_DIRECT) {
		/*
		 * Direct io does not update i_size here, but a hole allocation
		 * changed ip_clusters.  Record the transaction which allocated
		 * and zeroed the clusters so O_DSYNC / fsync waits for it.
		 */
		inode->i_blocks = ocfs2_inode_sector_count(inode);
	}
	if (handle) {
		ocfs2_update_inode_fsync_trans(handle, inode, 1);
		ocfs2_journal_dirty(handle, wc->w_di_bh);
	}

out:
	/* unlock pages before dealloc since it needs acquiring j_trans_barrier
	 * lock, or it will cause a deadlock since journal commit threads holds
	 * this lock and will ask for the page lock when flushing the data.
	 * put it here to preserve the unlock order.
	 */
	ocfs2_unlock_folios(wc);

	if (handle)
		ocfs2_commit_trans(osb, handle);

	ocfs2_run_deallocs(osb, &wc->w_dealloc);

	brelse(wc->w_di_bh);
	ocfs2_release_write_ctxt(wc);

	return copied;
}

static int ocfs2_write_end(const struct kiocb *iocb,
			   struct address_space *mapping,
			   loff_t pos, unsigned len, unsigned copied,
			   struct folio *folio, void *fsdata)
{
	int ret;
	struct inode *inode = mapping->host;

	ret = ocfs2_write_end_nolock(mapping, pos, len, copied, fsdata);

	up_write(&OCFS2_I(inode)->ip_alloc_sem);
	ocfs2_inode_unlock(inode, 1);

	return ret;
}

/*
 * Prepare the area between i_size and a direct write that starts or ends
 * beyond it. Must be called once per dio, before any io is issued, with
 * i_rwsem and the rw lock held.
 */
int ocfs2_dio_zero_eof(struct inode *inode, loff_t pos, size_t count)
{
	struct ocfs2_inode_info *oi = OCFS2_I(inode);
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);
	struct buffer_head *di_bh = NULL;
	int ret;
	loff_t isize = i_size_read(inode);

	if (pos + count <= isize)
		return 0;

	/*
	 * ocfs2_zero_tail() only zeroes a gap past i_size, so on a sparse
	 * volume there is nothing to do here and no need to take the cluster
	 * lock. The non-sparse path below always has allocation work left.
	 */
	if (ocfs2_sparse_alloc(osb) && pos <= isize)
		return 0;

	/*
	 * An in-flight dio may own an unwritten cluster in the gap [i_size,
	 * pos).  ocfs2_zero_extend() skips unwritten clusters, so that dio
	 * would later convert the cluster to written with its tail past
	 * i_size never zeroed, exposing stale blocks once this write extends
	 * i_size beyond it.  Wait for those dios to finish first: afterwards
	 * the cluster is either written (and gets zeroed here) or unwritten
	 * and unowned (and stays unwritten, reading as zeroes).  i_rwsem is
	 * held, so no new dio records clusters while we wait and the set only
	 * shrinks.  Wait before taking the inode lock and ip_alloc_sem, which
	 * ->end_io() needs to convert.
	 */
	if (pos > isize) {
		u32 cstart = isize >> osb->s_clustersize_bits;
		u32 cend = ocfs2_clusters_for_bytes(inode->i_sb, pos);

		ret = wait_event_killable(oi->ip_unwritten_wq,
				!ocfs2_dio_foreign_unwritten(oi, cstart, cend,
							     NULL));
		if (ret)
			return ret;
	}

	ret = ocfs2_inode_lock(inode, &di_bh, 1);
	if (ret) {
		mlog_errno(ret);
		return ret;
	}

	down_write(&oi->ip_alloc_sem);
	if (ocfs2_sparse_alloc(osb))
		ret = ocfs2_zero_tail(inode, di_bh, pos);
	else
		ret = ocfs2_expand_nonsparse_inode(inode, di_bh, pos, count,
						   NULL);
	if (ret < 0)
		mlog_errno(ret);
	up_write(&oi->ip_alloc_sem);

	ocfs2_inode_unlock(inode, 1);
	brelse(di_bh);
	return ret;
}

/*
 * A direct write which does not cover whole pages leaves the rest of the
 * page untouched, and iomap only zeroes the padding up to the file system
 * block size.  That is safe only when the partial blocks at both ends are
 * already allocated and written; a hole or an unwritten extent there would
 * expose stale data once the cluster is marked written.  Let buffered I/O
 * handle those.
 *
 * Called with the rw lock held, so no other node can punch or truncate the
 * range underneath us.
 */
int ocfs2_dio_subpage_needs_buffered(struct inode *inode, loff_t pos,
				     size_t count, bool nowait)
{
	unsigned int blkbits = inode->i_blkbits;
	struct ocfs2_map_block map;
	int ret;

	if (i_blocksize(inode) >= PAGE_SIZE)
		return 0;
	if (IS_ALIGNED(pos, PAGE_SIZE) && IS_ALIGNED(pos + count, PAGE_SIZE))
		return 0;
	if (pos + count > i_size_read(inode))
		return 1;

	/*
	 * The write does not cover whole pages, so the head block can be
	 * unwritten even when pos is page aligned (count < PAGE_SIZE): probe
	 * it regardless of alignment, and the tail block too when it is a
	 * different block.  An unwritten end block means the cluster is
	 * unwritten and a sub-page direct write would expose its unzeroed
	 * blocks once it is converted.  A lookup error is returned as-is so
	 * the caller fails the write rather than masking it as a demotion.
	 */
	map.lblk = pos >> blkbits;
	map.len = 1;
	map.flags = 0;
	ret = ocfs2_lock_map_blocks(inode, &map, 0, nowait);
	if (ret)
		return ret;
	if (!(map.flags & OCFS2_MAP_MAPPED))
		return 1;

	if (((pos + count - 1) >> blkbits) != (pos >> blkbits)) {
		map.lblk = (pos + count - 1) >> blkbits;
		map.len = 1;
		map.flags = 0;
		ret = ocfs2_lock_map_blocks(inode, &map, 0, nowait);
		if (ret)
			return ret;
		if (!(map.flags & OCFS2_MAP_MAPPED))
			return 1;
	}

	return 0;
}

/*
 * The most a single mapping handed out for a direct write spans.
 * It bounds the memory of the write context, one descriptor per
 * cluster.
 */
#define OCFS2_DIO_MAX_MAP_BYTES	(16U << 20)
/* A mapping always leaves room for at least one whole cluster. */
static_assert(OCFS2_DIO_MAX_MAP_BYTES > OCFS2_MAX_CLUSTERSIZE);

/*
 * Preparing a direct write of an unwritten or newly allocated cluster
 * leaves the head and the tail folios of the cluster zeroed, mapped to the
 * cluster's physical blocks and dirty in the page cache, outside the range
 * iomap invalidates when the write is done.  On failure the conversion does
 * not happen; if the buffers are written back after the clusters have been
 * freed and reused, they corrupt whatever owns them then.
 *
 * If no cluster was converted to written, the zeroes are not needed and the
 * pages can simply be dropped.  If some clusters were converted, their
 * zeroes must reach the disk while the clusters are still ours.  The
 * head/tail can be fully beyond i_size until the io completes, and generic
 * writeback refuses to write such folios, so write the buffer_heads
 * directly, bypassing the i_size check.
 *
 * The folios are grabbed per cluster, and one of them can be before the
 * range the caller passes (the head of the first cluster when the write
 * starts inside of it), so the range is rounded out to whole clusters.
 *
 * Must be called with the folios unlocked and without the inode lock or
 * ip_alloc_sem.
 */
static int ocfs2_write_range_buffers(struct inode *inode, loff_t start,
				     loff_t end)
{
	struct address_space *mapping = inode->i_mapping;
	pgoff_t first = start >> PAGE_SHIFT;
	pgoff_t last = (end - 1) >> PAGE_SHIFT;
	pgoff_t index;
	int ret = 0;

	for (index = first; index <= last; index++) {
		struct folio *folio = filemap_lock_folio(mapping, index);
		struct buffer_head *bh, *head;
		int err;

		if (IS_ERR(folio)) {
			if (PTR_ERR(folio) != -ENOENT && !ret)
				ret = PTR_ERR(folio);
			continue;
		}

		folio_wait_writeback(folio);
		head = folio_buffers(folio);
		if (head) {
			bh = head;
			do {
				if (!buffer_dirty(bh))
					goto next;
				if (!buffer_mapped(bh) || !buffer_uptodate(bh) ||
				    buffer_delay(bh) || buffer_unwritten(bh)) {
					if (!ret)
						ret = -EIO;
					goto next;
				}

				get_bh(bh);
				err = sync_dirty_buffer(bh);
				brelse(bh);
				if (err && !ret)
					ret = err;
next:
				bh = bh->b_this_page;
			} while (bh != head);
		}
		folio_unlock(folio);
		folio_put(folio);
	}

	return ret;
}

/*
 * Drop, or write out and then drop, the page cache of one whole cluster.
 * @start and @end are cluster aligned.
 *
 * Must be called with the folios unlocked and without the inode lock or
 * ip_alloc_sem.
 */
static void ocfs2_dio_cleanup_range(struct inode *inode, loff_t start,
				    loff_t end, bool write_zeroes)
{
	struct address_space *mapping = inode->i_mapping;
	int ret, werr = 0;

	if (start >= end)
		return;

	if (!write_zeroes) {
		/*
		 * No cluster was converted to written, so the zeroes are not
		 * needed.  Discard the pages together with their dirty buffers
		 * instead of writing them out.
		 */
		truncate_inode_pages_range(mapping, start, end - 1);
		return;
	}

	werr = ocfs2_write_range_buffers(inode, start, end);
	if (werr < 0)
		mlog_errno(werr);

	ret = invalidate_inode_pages2_range(mapping, start >> PAGE_SHIFT,
					    (end - 1) >> PAGE_SHIFT);
	if (ret < 0) {
		if (ret == -EBUSY && werr == 0) {
			/*
			 * A faulting mmap redirtied a page after we wrote it;
			 * it is not ours to drop anymore.
			 */
		} else {
			mlog_errno(ret);
		}
	}
}

/*
 * Clean up a run of clusters a direct write recorded.  Only its first and its
 * last cluster can hold folios the write zeroed: ocfs2_grab_folios_direct()
 * fills a window for w_desc[0] and one for w_desc[w_clen - 1] and nothing else.
 * The clusters in between are covered by the user range and have no page cache
 * page from this write, but they can hold dirty folios of other writes sharing
 * the cluster, which must not be dropped.
 */
static void ocfs2_dio_cleanup_clusters(struct inode *inode, u32 cpos,
				       u32 clusters, loff_t upos, loff_t uend,
				       bool write_zeroes)
{
	unsigned int cshift = OCFS2_SB(inode->i_sb)->s_clustersize_bits;
	loff_t hstart = (loff_t)cpos << cshift;
	loff_t hend = (loff_t)(cpos + 1) << cshift;
	loff_t tstart = (loff_t)(cpos + clusters - 1) << cshift;
	loff_t tend = (loff_t)(cpos + clusters) << cshift;

	if (!write_zeroes) {
		/*
		 * Only the gaps around the user range were zeroed through the
		 * page cache.  The user range itself is written by the dio
		 * directly and holds no folio of this write, but it can hold
		 * dirty folios of other writers sharing the cluster, which must
		 * not be dropped.  Clean the head and tail gaps only.
		 */
		ocfs2_dio_cleanup_range(inode, hstart,
					min_t(loff_t, hend, upos), false);
		ocfs2_dio_cleanup_range(inode, max_t(loff_t, tstart, uend),
					tend, false);
		return;
	}

	ocfs2_dio_cleanup_range(inode, hstart, hend, true);
	if (clusters > 1)
		ocfs2_dio_cleanup_range(inode, tstart, tend, true);
}

/*
 * The entries of ip_unwritten_list which belong to a direct write
 * have been created while the write context was alive, they have to
 * survive it: they stay until ocfs2_dio_end_io() has converted the
 * clusters. Take them off the write context, so that it can be
 * released.
 */
static void ocfs2_dio_detach_unwritten(struct ocfs2_write_ctxt *wc)
{
	struct ocfs2_unwritten_extent *ue, *tmp;

	list_for_each_entry_safe(ue, tmp, &wc->w_unwritten_list, ue_node)
		list_del_init(&ue->ue_node);
}

/*
 * Map a range of a direct write, allocate the clusters if needed.
 *
 * Contrary to the single cluster it was before, a mapping spans as many
 * clusters as iomap asks for, up to the first thing that makes it unfit to
 * be handed out as one: the kind of the extent (hole, unwritten, written),
 * a discontiguous extent, or the end of the file. The latter is the one
 * place where the mapping is split on purpose:
 *
 *		   eof_blk
 * |--------|---------|---------|---------
 * |<-in file range-->|<-past eof range-->
 *
 * the part which is in the file is not NEW, it may have data which must
 * not be zeroed. The part which is beyond it is NEW. As the file size is
 * only changed when the io is done, both are told apart here.
 *
 * Whatever is unwritten and zeroed here is recorded in ip_unwritten_list
 * for ocfs2_dio_end_io() to convert, find them there by @owner.
 *
 * @map->lblk and @map->len go in, the mapping goes out.
 */
static int ocfs2_dio_wr_map_blocks(struct inode *inode,
				   struct ocfs2_map_block *map,
				   unsigned int flags, void *owner)
{
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);
	struct ocfs2_inode_info *oi = OCFS2_I(inode);
	struct ocfs2_write_ctxt *wc;
	struct ocfs2_write_cluster_desc *desc;
	struct ocfs2_map_block probe;
	struct buffer_head *di_bh = NULL;
	unsigned int blkbits = inode->i_sb->s_blocksize_bits;
	u64 bpc = ocfs2_clusters_to_blocks(inode->i_sb, 1);
	u64 lblk = map->lblk;
	u64 req_len = map->len;
	u64 eof_blk, cap_end;
	loff_t pos = lblk << blkbits;
	loff_t len, end, touched_end = 0;
	u32 cstart, cend;
	int ret = 0, unwritten;

retry:
	map->len = req_len;
	map->flags = 0;
	eof_blk = ocfs2_blocks_for_bytes(inode->i_sb, i_size_read(inode));

	/* Do not hand out a mapping which is over the end of the file. */
	if (lblk < eof_blk && lblk + map->len > eof_blk)
		map->len = eof_blk - lblk;

	map->len = min_t(u64, map->len, OCFS2_DIO_MAX_MAP_BYTES >> blkbits);

	/*
	 * Compute the end of the cap in blocks directly. Near s_maxbytes the
	 * cluster number of pos + OCFS2_DIO_MAX_MAP_BYTES does not fit in the
	 * u32 argument of ocfs2_clusters_to_blocks(), and the truncated value
	 * would make the subtraction below wrap around.
	 */
	cap_end = ((u64)pos + OCFS2_DIO_MAX_MAP_BYTES) >>
			osb->s_clustersize_bits;
	cap_end *= bpc;
	map->len = min_t(u64, map->len, cap_end - lblk);

	/*
	 * Unwritten clusters which another dio, still in flight, has recorded
	 * are not ours to map.  That dio converts them when it is done, and it
	 * may not get there: it can fail or end short.  If we reported them
	 * as MAPPED, our data would sit in an unwritten extent that nobody
	 * is going to make written, and would read back as zeroes, even though
	 * our write has succeeded.  Reporting them as UNWRITTEN would have us
	 * convert them while that dio has not written its own data yet.  So
	 * wait until it is finished.  Afterwards the clusters are either
	 * written, or unwritten and nobody is in charge of them, then it is
	 * our job.
	 *
	 * This has to come before the re-write fast path below.  A dio which
	 * fails part way through its conversion has already made some clusters
	 * written and dropped the locks, but it still owns the records and is
	 * about to write the zeroed head/tail buffers over them.  The fast path
	 * would see those clusters as MAPPED and hand them out, and our data
	 * would be overwritten by those zeroes.  The records are only removed
	 * after that cleanup, so waiting here excludes it.
	 *
	 * i_rwsem is held, no other dio can start and record clusters while
	 * we wait, only the completions of those in flight run, and they
	 * only remove entries.  The inode lock and ip_alloc_sem, which
	 * ->end_io() takes to convert, must not be held here.
	 */
	cstart = pos >> osb->s_clustersize_bits;
	cend = ocfs2_clusters_for_bytes(inode->i_sb,
					pos + ((loff_t)map->len << blkbits));
	if (ocfs2_dio_foreign_unwritten(oi, cstart, cend, owner)) {
		if (flags & IOMAP_NOWAIT)
			return -EAGAIN;
		ret = wait_event_killable(oi->ip_unwritten_wq,
				!ocfs2_dio_foreign_unwritten(oi, cstart, cend,
							     owner));
		if (ret)
			return ret;
		/* The file may have been extended and mapped in the meantime. */
		goto retry;
	}

	/*
	 * This is the fast path for re-write.  The range which is in the file
	 * has nothing to allocate nor to convert if it is mapped already. What
	 * changes the file size is done at the end of io, no matter what the
	 * mappings were.
	 */
	if (lblk < eof_blk) {
		probe = *map;
		probe.flags = 0;
		ret = ocfs2_lock_map_blocks(inode, &probe,
					    OCFS2_GET_BLOCKS_CREATE,
					    flags & IOMAP_NOWAIT);
		if (ret == 0 && (probe.flags & OCFS2_MAP_MAPPED) &&
		    !(probe.flags & OCFS2_MAP_NEW)) {
			*map = probe;
			return 0;
		}
		ret = 0;
	}

	/* The allocation below sleeps on locks. */
	if (flags & IOMAP_NOWAIT)
		return -EAGAIN;

	ret = ocfs2_inode_lock(inode, &di_bh, 1);
	if (ret) {
		mlog_errno(ret);
		goto out;
	}

	down_write(&oi->ip_alloc_sem);

	/*
	 * Only take what is of the same kind as what is at the start:
	 * all of it is a hole, or all of it is unwritten, or all of
	 * it is written, in one extent.
	 */
	probe = *map;
	probe.flags = 0;
	ret = ocfs2_map_blocks(inode, &probe, 0);
	if (ret) {
		mlog_errno(ret);
		goto unlock;
	}
	map->len = min_t(u64, map->len, probe.len);
	len = map->len << blkbits;

	/*
	 * Note, Zeroing the gap between i_size and the write is done
	 * once per dio by ocfs2_dio_zero_eof() before the io is issued.
	 */

	/*
	 * Remember what this attempt covers: if it fails after it has
	 * zeroed the head/tail folios, the folios have to be cleaned up
	 * behind the locks, see out below.  touched_end stays at pos when
	 * nothing was zeroed, and is 0 when the write context was never
	 * reached.
	 */
	ret = ocfs2_write_begin_nolock(inode->i_mapping, pos, len,
				       OCFS2_WRITE_DIRECT, NULL,
				       (void **)&wc, di_bh, NULL, owner,
				       &touched_end);
	if (ret) {
		if (ret != -ENOSPC && ret != -EDQUOT)
			mlog_errno(ret);
		goto unlock;
	}

	/*
	 * The write context says how many of the clusters are really there.
	 * It is within what we asked for, what is mapped is up to the end of
	 * the last of them.
	 */
	desc = &wc->w_desc[0];
	end = min_t(loff_t, pos + len,
		    ocfs2_clusters_to_bytes(inode->i_sb,
					    wc->w_cpos + wc->w_clen));

	if (desc->c_phys == 0) {
		ret = -EIO;
		mlog_errno(ret);
		if (wc->w_handle)
			ocfs2_commit_trans(osb, wc->w_handle);
		ocfs2_free_write_ctxt(inode, wc);
		goto unlock;
	}

	map->pblk = ocfs2_clusters_to_blocks(inode->i_sb, desc->c_phys) +
		    (lblk & (bpc - 1));
	map->len = (end >> blkbits) - lblk;

	/*
	 * Only report the mapping as UNWRITTEN when the cluster is newly
	 * allocated or was already unwritten and this write is the one who
	 * is going to convert it.
	 */
	unwritten = ocfs2_desc_dio_unwritten(desc);
	map->flags = unwritten ? OCFS2_MAP_UNWRITTEN : OCFS2_MAP_MAPPED;
	if (unwritten || lblk >= eof_blk)
		map->flags |= OCFS2_MAP_NEW;

	ocfs2_dio_detach_unwritten(wc);
	/* Here returns only two types: len (success), errno (failure). */
	ret = ocfs2_write_end_nolock(inode->i_mapping, pos, end - pos,
				     end - pos, wc);
	if (ret < 0) {
		mlog_errno(ret);
		goto unlock;
	}
	WARN_ON_ONCE(ret != end - pos);
	ret = 0;

unlock:
	up_write(&oi->ip_alloc_sem);
	ocfs2_inode_unlock(inode, 1);
	brelse(di_bh);

out:
	/*
	 * ocfs2_write_begin_nolock() can already have zeroed and committed
	 * the head/tail folios before failing, in which case this mapping
	 * has no unwritten record for end_io() to find.  Clean them up
	 * here.  The folios have been unlocked by the failing path, and
	 * the successful paths must not clean anything.
	 */
	if (ret < 0 && touched_end > pos) {
		u32 cpos = pos >> osb->s_clustersize_bits;
		u32 last = (touched_end - 1) >> osb->s_clustersize_bits;

		ocfs2_dio_cleanup_clusters(inode, cpos, last - cpos + 1,
					   pos, min_t(loff_t, pos + len, touched_end),
					   false);
	}

	return ret;
}

/*
 * Take the unwritten clusters recorded by the direct write @owner,
 * off the inode's list, to a private list.
 */
static void ocfs2_dio_collect_unwritten(struct inode *inode, void *owner,
					struct list_head *head)
{
	struct ocfs2_inode_info *oi = OCFS2_I(inode);
	struct ocfs2_unwritten_extent *ue;

	spin_lock(&oi->ip_lock);
	list_for_each_entry(ue, &oi->ip_unwritten_list, ue_ip_node) {
		if (ue->ue_owner == owner)
			list_add_tail(&ue->ue_node, head);
	}
	spin_unlock(&oi->ip_lock);
}

/*
 * Undo the orphan dir entry an extending direct write has added.
 *
 * Clusters beyond i_size are left alone.  There is no on-disk way to tell
 * what this write allocated from unwritten extents preallocated with
 * fallocate(FALLOC_FL_KEEP_SIZE), so truncating to i_size would free the
 * preallocated space as well.  They stay until a later truncate or recovery.
 *
 * TODO: ocfs2_recover_orphans() still truncates to i_size, so dead-slot
 * recovery can still free FALLOC_FL_KEEP_SIZE extents.  That predates the
 * iomap conversion.
 */
static void ocfs2_dio_clear_orphan_locked(struct inode *inode,
				   struct buffer_head *di_bh)
{
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);
	struct ocfs2_inode_info *oi = OCFS2_I(inode);
	struct ocfs2_dinode *di = (struct ocfs2_dinode *)di_bh->b_data;

	if (di->i_flags & cpu_to_le32(OCFS2_DIO_ORPHANED_FL)) {
		int ret = ocfs2_del_inode_from_orphan(osb, inode, di_bh, 0, 0);

		if (ret < 0)
			mlog_errno(ret); /* leave the entry to the recovery */
	}

	/*
	 * Always give up ownership: if the entry survived it is left for the
	 * next extending write's truncate recovery, see
	 * ocfs2_add_inode_to_orphan().
	 */
	WRITE_ONCE(oi->ip_dio_orphan_pid, 0);
}

/*
 * Does nothing when this task is not the one which added the entry.
 * The rw_lock has to be held.  @end is the end of the range this write
 * meant to write, 0 when it added no orphan entry.
 */
void ocfs2_dio_clear_orphan(struct inode *inode, loff_t end)
{
	struct ocfs2_inode_info *oi = OCFS2_I(inode);
	struct buffer_head *di_bh = NULL;

	if (READ_ONCE(oi->ip_dio_orphan_pid) != task_pid_nr(current))
		return;

	/*
	 * @end is 0 when this write added no orphan entry; leave any entry a
	 * previous write of this task left for the recovery.
	 */
	if (!end)
		return;

	if (ocfs2_inode_lock(inode, &di_bh, 1) < 0) {
		WRITE_ONCE(oi->ip_dio_orphan_pid, 0);
		return;
	}

	/*
	 * Reaching @end means i_size covers every cluster this write
	 * allocated, so the entry can go.  Otherwise keep it for the truncate
	 * recovery in ocfs2_add_inode_to_orphan() and give up ownership so a
	 * later write by this task cannot remove it without truncating.  A
	 * physical cluster count cannot show this on a sparse file, so only
	 * i_size reaching @end is trusted.
	 */
	if (i_size_read(inode) >= end)
		ocfs2_dio_clear_orphan_locked(inode, di_bh);
	else
		WRITE_ONCE(oi->ip_dio_orphan_pid, 0);

	ocfs2_inode_unlock(inode, 1);
	brelse(di_bh);
}

/*
 * Convert the unwritten extents of a direct write, which is finished,
 * and change the file size if it has been extended.
 *
 * @head are the clusters the write has zeroed or allocated, recorded by
 * ocfs2_dio_wr_map_blocks(). Those which are not covered by the data
 * written, [offset, offset + bytes), are left unwritten.
 */
static int ocfs2_dio_end_io_write(struct inode *inode,
				  loff_t offset,
				  ssize_t bytes,
				  struct list_head *head)
{
	struct ocfs2_cached_dealloc_ctxt dealloc;
	struct ocfs2_extent_tree et;
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);
	struct ocfs2_inode_info *oi = OCFS2_I(inode);
	struct ocfs2_unwritten_extent *ue;
	struct buffer_head *di_bh = NULL;
	struct ocfs2_dinode *di;
	struct ocfs2_alloc_context *data_ac = NULL;
	struct ocfs2_alloc_context *meta_ac = NULL;
	handle_t *handle = NULL;
	loff_t end = offset + bytes;
	int ret = 0, credits = 0, batch = 0, pass;
	u32 first_cpos, last_cpos;
	u32 extents_to_split = 0;

	first_cpos = offset >> osb->s_clustersize_bits;
	last_cpos = ocfs2_clusters_for_bytes(inode->i_sb, end);

	ocfs2_init_dealloc_ctxt(&dealloc);

	ret = ocfs2_inode_lock(inode, &di_bh, 1);
	if (ret < 0) {
		mlog_errno(ret);
		goto out;
	}

	down_write(&oi->ip_alloc_sem);
	di = (struct ocfs2_dinode *)di_bh->b_data;

	ocfs2_init_dinode_extent_tree(&et, INODE_CACHE(inode), di_bh);

	/*
	 * Attach dealloc with extent tree in case that we may reuse extents
	 * which are already unlinked from current extent tree due to extent
	 * rotation and merging.
	 */
	et.et_dealloc = &dealloc;

	/*
	 * Two passes over the clusters which are recorded: the first one
	 * counts the unwritten extents, the allocators we need depend on
	 * it. The second one converts them.
	 */
	for (pass = 0; pass < 2; pass++) {
		list_for_each_entry(ue, head, ue_node) {
			u32 cpos = max(ue->ue_cpos, first_cpos);
			u32 cend = min(ue->ue_cpos + ue->ue_clusters, last_cpos);

			while (cpos < cend) {
				unsigned int ext_flags;
				u32 phys, num;

				/*
				 * Bypass the extent map cache: it merges
				 * adjacent on-disk records, and
				 * ocfs2_mark_extent_written() below works on
				 * one record at a time.
				 */
				ret = ocfs2_get_clusters_uncached(inode, cpos,
								  &phys, &num,
								  &ext_flags);
				if (ret < 0) {
					mlog_errno(ret);
					goto commit;
				}
				num = min(num, cend - cpos);
				if (WARN_ON_ONCE(!num)) {
					ret = -EIO;
					goto commit;
				}

				if (!phys || !(ext_flags & OCFS2_EXT_UNWRITTEN)) {
					cpos += num;
					continue;
				}

				if (pass == 0) {
					extents_to_split++;
					cpos += num;
					continue;
				}

				/* pass == 1 */
				if (!handle) {
					handle = ocfs2_start_trans(osb, credits);
					if (IS_ERR(handle)) {
						ret = PTR_ERR(handle);
						handle = NULL;
						mlog_errno(ret);
						goto unlock;
					}
					ret = ocfs2_journal_access_di(handle,
						INODE_CACHE(inode), di_bh,
						OCFS2_JOURNAL_ACCESS_WRITE);
					if (ret) {
						mlog_errno(ret);
						goto commit;
					}
				}
				ret = ocfs2_assure_trans_credits(handle, credits);
				if (ret < 0) {
					mlog_errno(ret);
					goto commit;
				}

				ret = ocfs2_mark_extent_written(inode, &et,
						handle, cpos, num, phys,
						meta_ac, &dealloc);
				if (ret < 0) {
					mlog_errno(ret);
					goto commit;
				}
				cpos += num;

				if (++batch == OCFS2_DIO_MARK_EXTENT_BATCH) {
					ocfs2_update_inode_fsync_trans(handle,
								       inode, 1);
					ocfs2_commit_trans(osb, handle);
					handle = NULL;
					batch = 0;
				}
			}
		}

		if (pass == 0) {
			if (extents_to_split) {
				ret = ocfs2_lock_allocators(inode, &et, 0,
						extents_to_split,
						&data_ac, &meta_ac);
				if (ret) {
					mlog_errno(ret);
					goto unlock;
				}
			}
			credits = ocfs2_calc_extend_credits(inode->i_sb,
							    &di->id2.i_list);
		}
	}

	/*
	 * The conversion itself does not change the cluster count, but an
	 * allocation done in write_begin/write_end may not have refreshed
	 * i_blocks.  ocfs2_set_inode_size() does it for an extending write;
	 * do it here for the within-i_size case too.
	 */
	inode->i_blocks = ocfs2_inode_sector_count(inode);

	if (end > i_size_read(inode)) {
		if (!handle) {
			handle = ocfs2_start_trans(osb, credits);
			if (IS_ERR(handle)) {
				ret = PTR_ERR(handle);
				handle = NULL;
				mlog_errno(ret);
				goto unlock;
			}
		}
		ret = ocfs2_set_inode_size(handle, inode, di_bh, end);
		if (ret < 0)
			mlog_errno(ret);
	}

commit:
	if (handle) {
		ocfs2_update_inode_fsync_trans(handle, inode, 1);
		ocfs2_commit_trans(osb, handle);
	}

unlock:
	up_write(&oi->ip_alloc_sem);

	if (data_ac) {
		ocfs2_free_alloc_context(data_ac);
		data_ac = NULL;
	}
	if (meta_ac) {
		ocfs2_free_alloc_context(meta_ac);
		meta_ac = NULL;
	}

	if (!ret && READ_ONCE(oi->ip_dio_orphan_pid) == task_pid_nr(current))
		ocfs2_dio_clear_orphan_locked(inode, di_bh);

	ocfs2_inode_unlock(inode, 1);
	brelse(di_bh);

out:
	ocfs2_run_deallocs(osb, &dealloc);
	return ret;
}

/*
 * The mapping for a direct write needs the owner, ocfs2_iomap_next() fetches
 * it from iomap_iter.private, which is the kiocb ocfs2_file_write_iter() has
 * called __iomap_dio_rw() with.  ocfs2_dio_end_io() gets the same kiocb.
 */
static int ocfs2_iomap_begin(struct inode *inode, loff_t offset, loff_t length,
		unsigned int flags, struct iomap *iomap, struct iomap *srcmap,
		void *owner)
{
	int ret;
	struct ocfs2_map_block map;
	u8 blkbits = inode->i_blkbits;
	u64 max_lblk = (inode->i_sb->s_maxbytes - 1) >> blkbits;

	if ((offset >> blkbits) > max_lblk) {
		if (flags & IOMAP_WRITE)
			return -EINVAL;
		/*
		 * A read past the last possible block: report a hole so iomap
		 * reverts the iterator and returns a short read up to i_size,
		 * rather than failing a read that straddles s_maxbytes with
		 * -EINVAL as __blockdev_direct_IO() used to short-read it.
		 */
		iomap->bdev = inode->i_sb->s_bdev;
		iomap->offset = offset;
		iomap->length = length;
		iomap->type = IOMAP_HOLE;
		iomap->addr = IOMAP_NULL_ADDR;
		return 0;
	}

	/*
	 * Calculate the first and last logical blocks respectively.
	 */
	map.lblk = offset >> blkbits;
	map.len = min_t(loff_t, (offset + length - 1) >> blkbits,
			max_lblk) - map.lblk + 1;
	map.flags = 0;

	if (flags & IOMAP_WRITE) {
		struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);
		struct ocfs2_inode_info *oi = OCFS2_I(inode);

		/*
		 * Writes that span EOF might trigger an IO size update on
		 * completion, so consider them to be dirty for the purposes
		 * of O_DSYNC even if there is no other metadata changes
		 * pending or have been made here.
		 *
		 * Within i_size there can still be metadata which is not
		 * committed, for example the CoW done by
		 * ocfs2_prepare_inode_for_write().  If iomap is allowed to use
		 * the FUA-only fast path for that, it clears
		 * IOMAP_DIO_NEED_SYNC and skips generic_write_sync(), leaving
		 * the CoW extent tree changes uncommitted.
		 */
		if (offset + length > i_size_read(inode) ||
		    !jbd2_transaction_committed(osb->journal->j_journal,
						oi->i_datasync_tid))
			iomap->flags |= IOMAP_F_DIRTY;

		ret = ocfs2_dio_wr_map_blocks(inode, &map, flags, owner);
	} else {
		ret = ocfs2_lock_map_blocks(inode, &map, 0, flags & IOMAP_NOWAIT);
	}

	if (ret < 0)
		return ret;

	iomap->bdev = inode->i_sb->s_bdev;
	iomap->offset = (u64)map.lblk << blkbits;
	iomap->length = (u64)map.len << blkbits;

	if (map.pblk == 0) {
		iomap->type = IOMAP_HOLE;
		iomap->addr = IOMAP_NULL_ADDR;
	} else {
		if (map.flags & OCFS2_MAP_UNWRITTEN) {
			iomap->type = IOMAP_UNWRITTEN;
		} else if (map.flags & OCFS2_MAP_MAPPED) {
			iomap->type = IOMAP_MAPPED;
		} else {
			WARN_ON_ONCE(1);
			return -EIO;
		}
		iomap->addr = (sector_t)map.pblk << blkbits;
	}

	if (map.flags & OCFS2_MAP_NEW)
		iomap->flags |= IOMAP_F_NEW;

	return 0;
}

int ocfs2_iomap_next(const struct iomap_iter *iter, struct iomap *iomap,
			    struct iomap *srcmap)
{
	int ret;

	if (iomap->length) {
		ret = iomap_iter_continue(iter, iomap, srcmap, 0);
		if (ret <= 0)
			return ret;
	}

	ret = ocfs2_iomap_begin(iter->inode, iter->pos, iter->len, iter->flags,
				iomap, srcmap, iter->private);
	return ret < 0 ? ret : 1;
}

/*
 * Clean up the head/tail folios which the recording mappings of a direct
 * write have zeroed.  Each record covers a run of clusters whose folios
 * were prepared; the zeroed folios are the ones in its first and its last
 * cluster, and only those two are cleaned, see
 * ocfs2_dio_cleanup_clusters().  The records are still on
 * ip_unwritten_list, so no other direct write can take these clusters over
 * while they are cleaned up.
 *
 * @write_zeroes is true when some of the clusters may have been converted
 * to written and the zeroes have to reach the disk; otherwise the pages
 * are dropped.
 *
 * Must be called before ocfs2_free_unwritten_list(), which wakes up the
 * writes waiting for the clusters, and without the inode lock or
 * ip_alloc_sem.
 */
static void ocfs2_dio_cleanup_pages(struct inode *inode,
				    struct list_head *head, loff_t upos,
				    loff_t uend, bool write_zeroes)
{
	struct ocfs2_unwritten_extent *ue;

	list_for_each_entry(ue, head, ue_node)
		ocfs2_dio_cleanup_clusters(inode, ue->ue_cpos, ue->ue_clusters,
					   upos, uend, write_zeroes);
}

/*
 * Direct I/O completion. Like the old buffer_head path
 * ocfs2_dio_end_io(), we use the rw_lock (DLM lock) to protect
 * io on one node from truncation on another, and drop it here
 * once the io has completed.
 *
 * The rw_lock taken in ocfs2_file_{read,write}_iter() is released exactly
 * once, but not always here.  When kiocb_invalidate_pages() fails before any
 * io is issued, __iomap_dio_rw() frees the dio and returns -ENOTBLK without
 * calling ->end_io() at all, and ocfs2_file_write_iter() releases the lock
 * itself.  -ENOTBLK is only returned that way, before the iteration starts;
 * it never reaches ->end_io().
 *
 * It also is where the unwritten clusters of the write are made
 * written, the ones ocfs2_iomap_begin() has recorded for this kiocb.
 * The records go whatever the outcome of the io is.
 *
 * Mind the context. A write which needs nothing here, a plain
 * overwrite, is completed by iomap from the bio completion, that is
 * in interrupt context. ip_lock, which protects ip_unwritten_list,
 * is not safe to be taken from there. That is no problem, as there is
 * nothing recorded for such a write, and iomap defers the completion
 * to a process context when there is: for the unwritten extents we
 * have mapped (IOMAP_DIO_UNWRITTEN), for a write that extends i_size,
 * or for any error.
 *
 * ocfs2_rw_unlock() itself is safe from interrupt context: it only drops
 * the holder count under a spinlock and wakes the downconvert thread,
 * which is what does the DLM work.
 */
static int ocfs2_dio_end_io(struct kiocb *iocb, ssize_t size,
			int error, unsigned int flags, int level)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	loff_t offset = iocb->ki_pos;
	bool recorded = error || (flags & IOMAP_DIO_UNWRITTEN);
	LIST_HEAD(unwritten);
	int ret = 0;

	if (recorded)
		ocfs2_dio_collect_unwritten(inode, iocb, &unwritten);

	if (error)
		mlog_ratelimited(ML_ERROR, "Direct IO failed, bytes = %lld errno:%d",
				 (long long)size, error);

	/* bounced back to buffered I/O, leave the rw_lock held */
	if (size == 0 && error == 0) {
		ocfs2_free_unwritten_list(inode, &unwritten);
		return 0;
	}

	if (error) {
		/*
		 * Do not convert on error: dio->size still counts bios that
		 * failed, and a short write may leave the cluster tail
		 * unzeroed, so converting would expose stale disk blocks.
		 * Leave the extents unwritten (reads return zeroes) and the
		 * orphan entry for recovery, drop the zeroed folios, and
		 * report the error, as ext4 and xfs do.  Give up orphan
		 * ownership only if this write owns it: an async completion
		 * runs in a worker and must not clobber the pid of a
		 * concurrent extending write that added the entry.
		 */
		if (READ_ONCE(OCFS2_I(inode)->ip_dio_orphan_pid) ==
		    task_pid_nr(current))
			WRITE_ONCE(OCFS2_I(inode)->ip_dio_orphan_pid, 0);
		ocfs2_dio_cleanup_pages(inode, &unwritten, offset, offset + size,
					false);
		ocfs2_free_unwritten_list(inode, &unwritten);
		ocfs2_rw_unlock(inode, level);
		return error;
	}

	if (size &&
	    (!list_empty(&unwritten) ||
	     (offset + size > i_size_read(inode)))) {
		ret = ocfs2_dio_end_io_write(inode, offset, size, &unwritten);
		if (ret < 0) {
			mlog_errno(ret);
			/*
			 * The conversion failed part way, some of the
			 * clusters may already be written.  Give up orphan
			 * ownership only if this write owns it.
			 */
			ocfs2_dio_cleanup_pages(inode, &unwritten, offset,
						offset + size, true);
			if (READ_ONCE(OCFS2_I(inode)->ip_dio_orphan_pid) ==
			    task_pid_nr(current))
				WRITE_ONCE(OCFS2_I(inode)->ip_dio_orphan_pid, 0);
		}
	}

	ocfs2_free_unwritten_list(inode, &unwritten);

	/*
	 * Do not call ocfs2_dio_clear_orphan() here: a plain successful
	 * overwrite can be completed in interrupt context, where the inode
	 * lock must not be taken.  The extending write clears its entry in
	 * ocfs2_dio_end_io_write(); a failed one keeps it for the recovery in
	 * ocfs2_add_inode_to_orphan() (or the one at mount time), see
	 * ocfs2_file_write_iter().
	 */
	ocfs2_rw_unlock(inode, level);

	/* Returning 0 makes iomap report dio->size. */
	return ret;
}

static int ocfs2_dio_end_io_w_pr(struct kiocb *iocb, ssize_t size,
				     int error, unsigned int flags)
{
	return ocfs2_dio_end_io(iocb, size, error, flags, 0);
}

static int ocfs2_dio_end_io_w_ex(struct kiocb *iocb, ssize_t size,
				     int error, unsigned int flags)
{
	return ocfs2_dio_end_io(iocb, size, error, flags, 1);
}

static int ocfs2_dio_end_io_r_pr(struct kiocb *iocb, ssize_t size,
				int error, unsigned int flags)
{
	struct inode *inode = file_inode(iocb->ki_filp);

	/* Read errors go to userspace, not the log, as in ext4 and xfs. */
	ocfs2_rw_unlock(inode, 0);

	return error;
}

const struct iomap_dio_ops ocfs2_iomap_dio_ops_w_pr = {
	.end_io = ocfs2_dio_end_io_w_pr,
};

const struct iomap_dio_ops ocfs2_iomap_dio_ops_w_ex = {
	.end_io = ocfs2_dio_end_io_w_ex,
};

const struct iomap_dio_ops ocfs2_iomap_dio_ops_r_pr = {
	.end_io = ocfs2_dio_end_io_r_pr,
};

const struct address_space_operations ocfs2_aops = {
	.dirty_folio		= block_dirty_folio,
	.read_folio		= ocfs2_read_folio,
	.readahead		= ocfs2_readahead,
	.writepages		= ocfs2_writepages,
	.write_begin		= ocfs2_write_begin,
	.write_end		= ocfs2_write_end,
	.bmap			= ocfs2_bmap,
	.invalidate_folio	= block_invalidate_folio,
	.release_folio		= ocfs2_release_folio,
	.migrate_folio		= buffer_migrate_folio,
	.is_partially_uptodate	= block_is_partially_uptodate,
	.error_remove_folio	= generic_error_remove_folio,
};
