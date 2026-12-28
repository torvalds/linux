// SPDX-License-Identifier: GPL-2.0
/*
 * fs/f2fs/data.c
 *
 * Copyright (c) 2012 Samsung Electronics Co., Ltd.
 *             http://www.samsung.com/
 */
#include <linux/fs.h>
#include <linux/f2fs_fs.h>
#include <linux/sched/mm.h>
#include <linux/mpage.h>
#include <linux/writeback.h>
#include <linux/folio_batch.h>
#include <linux/blkdev.h>
#include <linux/bio.h>
#include <linux/blk-crypto.h>
#include <linux/swap.h>
#include <linux/prefetch.h>
#include <linux/uio.h>
#include <linux/sched/signal.h>
#include <linux/fiemap.h>
#include <linux/iomap.h>
#include <linux/fserror.h>

#include "f2fs.h"
#include "node.h"
#include "segment.h"
#include "iostat.h"
#include <trace/events/f2fs.h>

#define NUM_PREALLOC_POST_READ_CTXS	128

static struct kmem_cache *bio_post_read_ctx_cache;
static struct kmem_cache *bio_entry_slab;
static mempool_t *bio_post_read_ctx_pool;
static struct bio_set f2fs_bioset;

static unsigned int max_write_bio_folio_cnt = UINT_MAX;
module_param(max_write_bio_folio_cnt, uint, 0444);
MODULE_PARM_DESC(max_write_bio_folio_cnt,
		"Maximum number of folios in a write bio completed in atomic context");

static unsigned int max_write_bio_entry_cnt = UINT_MAX;
module_param(max_write_bio_entry_cnt, uint, 0444);
MODULE_PARM_DESC(max_write_bio_entry_cnt,
		"Maximum number of cache entries in a write bio completed in atomic context");

#define	F2FS_BIO_POOL_SIZE	NR_CURSEG_TYPE

int __init f2fs_init_bioset(void)
{
	return bioset_init(&f2fs_bioset, F2FS_BIO_POOL_SIZE,
			   offsetof(struct f2fs_bio, bio), BIOSET_NEED_BVECS);
}

void f2fs_destroy_bioset(void)
{
	bioset_exit(&f2fs_bioset);
}

bool f2fs_is_cp_guaranteed(const struct folio *folio)
{
	struct address_space *mapping = folio->mapping;
	struct inode *inode;

	inode = mapping->host;

	if (S_ISDIR(inode->i_mode))
		return true;

	if ((S_ISREG(inode->i_mode) && IS_NOQUOTA(inode)) ||
			folio_test_f2fs_gcing(folio))
		return true;
	return false;
}

/* postprocessing steps for read bios */
enum bio_post_read_step {
#ifdef CONFIG_F2FS_FS_COMPRESSION
	STEP_DECOMPRESS	= BIT(1),
#else
	STEP_DECOMPRESS	= 0,	/* compile out the decompression-related code */
#endif
#ifdef CONFIG_FS_VERITY
	STEP_VERITY	= BIT(2),
#else
	STEP_VERITY	= 0,	/* compile out the verity-related code */
#endif
};

struct bio_post_read_ctx {
	struct bio *bio;
	struct f2fs_sb_info *sbi;
	struct fsverity_info *vi;
	struct work_struct work;
	unsigned int enabled_steps;
	/*
	 * decompression_attempted keeps track of whether
	 * f2fs_end_read_compressed_page() has been called on the pages in the
	 * bio that belong to a compressed cluster yet.
	 */
	bool decompression_attempted;
	block_t fs_blkaddr;
};

static bool __ffs_mark_subrange_uptodate(struct folio *folio,
		struct f2fs_folio_state *ffs, size_t offset, size_t len)
{
	struct f2fs_sb_info *sbi = F2FS_F_SB(folio);
	unsigned int nr_blocks = f2fs_blocks_per_folio(sbi, folio);
	unsigned int start = F2FS_BYTES_TO_BLK(sbi, offset);
	unsigned int end = min_t(unsigned int,
				F2FS_BLK_ALIGN(sbi, offset + len), nr_blocks);

	bitmap_set(ffs->state, start, end - start);
	return bitmap_full(ffs->state, nr_blocks);
}

/*
 * Update and unlock a bio's pages, and free the bio.
 *
 * This marks pages up-to-date only if there was no error in the bio (I/O error,
 * decryption error, or verity error), as indicated by bio->bi_status.
 *
 * "Compressed pages" (pagecache pages backed by a compressed cluster on-disk)
 * aren't marked up-to-date here, as decompression is done on a per-compression-
 * cluster basis rather than a per-bio basis.  Instead, we only must do two
 * things for each compressed page here: call f2fs_end_read_compressed_page()
 * with failed=true if an error occurred before it would have normally gotten
 * called (i.e., I/O error or decryption error, but *not* verity error), and
 * release the bio's reference to the decompress_io_ctx of the page's cluster.
 */
/*
 * Update read_blocks_pending.
 */
static inline void f2fs_update_read_folio_pending(struct folio *folio, int nr)
{
	struct f2fs_folio_state *ffs;
	unsigned long flags;

	if (!f2fs_folio_has_ffs(folio))
		return;

	ffs = (struct f2fs_folio_state *)folio->private;
	spin_lock_irqsave(&ffs->state_lock, flags);
	ffs->read_blocks_pending += nr;
	spin_unlock_irqrestore(&ffs->state_lock, flags);
}

static void f2fs_finish_read_bio(struct bio *bio, bool in_task)
{
	struct folio_iter fi;
	struct bio_post_read_ctx *ctx = bio->bi_private;
	unsigned long flags;

	bio_for_each_folio_all(fi, bio) {
		struct folio *folio = fi.folio;
		struct f2fs_sb_info *sbi;
		unsigned int nr_blocks;
		bool finished = true;
		bool uptodate = bio->bi_status == BLK_STS_OK;

		if (f2fs_is_compressed_page(folio)) {
			struct decompress_io_ctx *dic = folio->private;

			/* The cluster may be unlocked, so do not use its inode. */
			nr_blocks = F2FS_BYTES_TO_BLK(dic->sbi, fi.length);
			if (ctx && !ctx->decompression_attempted)
				f2fs_end_read_compressed_page(folio, fi.offset,
							true, 0, nr_blocks,
							in_task);
			while (nr_blocks--)
				f2fs_put_folio_dic(folio, in_task);
			continue;
		}

		sbi = F2FS_F_SB(folio);
		nr_blocks = F2FS_BYTES_TO_BLK(sbi, fi.length);
		sub_cache_counts(sbi, F2FS_RD_DATA, nr_blocks);

		if (f2fs_folio_has_ffs(folio)) {
			struct f2fs_folio_state *ffs =
				(struct f2fs_folio_state *)folio->private;

			spin_lock_irqsave(&ffs->state_lock, flags);
			if (uptodate)
				uptodate = __ffs_mark_subrange_uptodate(folio, ffs,
						fi.offset, fi.length);
			ffs->read_blocks_pending -= nr_blocks;
			finished = !ffs->read_blocks_pending;
			spin_unlock_irqrestore(&ffs->state_lock, flags);
		}

		if (finished)
			folio_end_read(folio, uptodate);
	}

	if (ctx)
		mempool_free(ctx, bio_post_read_ctx_pool);
	bio_put(bio);
}

static void f2fs_verify_bio(struct work_struct *work)
{
	struct bio_post_read_ctx *ctx =
		container_of(work, struct bio_post_read_ctx, work);
	struct bio *bio = ctx->bio;
	bool may_have_compressed_pages = (ctx->enabled_steps & STEP_DECOMPRESS);
	struct fsverity_info *vi = ctx->vi;

	/*
	 * fsverity_verify_bio() may call readahead() again, and while verity
	 * will be disabled for this, decryption and/or decompression may still
	 * be needed, resulting in another bio_post_read_ctx being allocated.
	 * So to prevent deadlocks we need to release the current ctx to the
	 * mempool first.  This assumes that verity is the last post-read step.
	 */
	mempool_free(ctx, bio_post_read_ctx_pool);
	bio->bi_private = NULL;

	/*
	 * Verify the bio's pages with fs-verity.  Exclude compressed pages,
	 * as those were handled separately by f2fs_end_read_compressed_page().
	 */
	if (may_have_compressed_pages) {
		struct folio_iter fi;

		bio_for_each_folio_all(fi, bio) {
			struct folio *folio = fi.folio;

			if (!f2fs_is_compressed_page(folio) &&
			    !fsverity_verify_folio(vi, folio)) {
				bio->bi_status = BLK_STS_IOERR;
				break;
			}
		}
	} else {
		fsverity_verify_bio(vi, bio);
	}

	f2fs_finish_read_bio(bio, true);
}

/*
 * If the bio's data needs to be verified with fs-verity, then enqueue the
 * verity work for the bio.  Otherwise finish the bio now.
 *
 * Note that to avoid deadlocks, the verity work can't be done on the
 * decryption/decompression workqueue.  This is because verifying the data pages
 * can involve reading verity metadata pages from the file, and these verity
 * metadata pages may be encrypted and/or compressed.
 */
static void f2fs_verify_and_finish_bio(struct bio *bio, bool in_task)
{
	struct bio_post_read_ctx *ctx = bio->bi_private;

	if (ctx && (ctx->enabled_steps & STEP_VERITY)) {
		INIT_WORK(&ctx->work, f2fs_verify_bio);
		fsverity_enqueue_verify_work(&ctx->work);
	} else {
		f2fs_finish_read_bio(bio, in_task);
	}
}

/*
 * Handle STEP_DECOMPRESS by decompressing any compressed clusters whose last
 * remaining page was read by @ctx->bio.
 *
 * Note that a bio may span clusters (even a mix of compressed and uncompressed
 * clusters) or be for just part of a cluster.  STEP_DECOMPRESS just indicates
 * that the bio includes at least one compressed page.  The actual decompression
 * is done on a per-cluster basis, not a per-bio basis.
 */
static void f2fs_handle_step_decompress(struct bio_post_read_ctx *ctx,
		bool in_task)
{
	struct f2fs_sb_info *sbi = ctx->sbi;
	struct folio_iter fi;
	bool all_compressed = true;
	block_t blkaddr = ctx->fs_blkaddr;

	bio_for_each_folio_all(fi, ctx->bio) {
		struct folio *folio = fi.folio;
		unsigned int nr_blocks = F2FS_BYTES_TO_BLK(sbi, fi.length);

		if (f2fs_is_compressed_page(folio)) {
			f2fs_end_read_compressed_page(folio, fi.offset,
						      false, blkaddr,
						      nr_blocks, in_task);
		} else {
			all_compressed = false;
		}

		blkaddr += nr_blocks;
	}

	ctx->decompression_attempted = true;

	/*
	 * Optimization: if all the bio's pages are compressed, then scheduling
	 * the per-bio verity work is unnecessary, as verity will be fully
	 * handled at the compression cluster level.
	 */
	if (all_compressed)
		ctx->enabled_steps &= ~STEP_VERITY;
}

static void f2fs_post_read_work(struct work_struct *work)
{
	struct bio_post_read_ctx *ctx =
		container_of(work, struct bio_post_read_ctx, work);
	struct bio *bio = ctx->bio;

	if (ctx->enabled_steps & STEP_DECOMPRESS)
		f2fs_handle_step_decompress(ctx, true);

	f2fs_verify_and_finish_bio(bio, true);
}

static void f2fs_read_end_io(struct bio *bio)
{
	struct f2fs_sb_info *sbi = F2FS_F_SB(bio_first_folio_all(bio));
	struct bio_post_read_ctx *ctx;
	bool intask = !bio_in_atomic();

	iostat_update_and_unbind_ctx(bio);
	ctx = bio->bi_private;

	if (time_to_inject(sbi, FAULT_READ_IO))
		bio->bi_status = BLK_STS_IOERR;

	if (bio->bi_status != BLK_STS_OK) {
		f2fs_finish_read_bio(bio, intask);
		return;
	}

	if (ctx && (ctx->enabled_steps & STEP_DECOMPRESS)) {
		if (!f2fs_low_mem_mode(sbi)) {
			/* Decompress inline. */
			f2fs_handle_step_decompress(ctx, intask);
		} else {
			INIT_WORK(&ctx->work, f2fs_post_read_work);
			queue_work(ctx->sbi->wq, &ctx->work);
			return;
		}
	}

	f2fs_verify_and_finish_bio(bio, intask);
}

static void f2fs_cache_write_end_bio(struct bio *bio)
{
	struct f2fs_cached_block *entry = F2FS_BIO(bio)->entry;
	struct f2fs_sb_info *sbi = entry->cache->sbi;
	struct f2fs_cached_block *next;

	if (bio->bi_status != BLK_STS_OK)
		f2fs_stop_checkpoint(sbi, true,
			STOP_CP_REASON_WRITE_FAIL);

	while (entry) {
		next = entry->next_entry;
		entry->next_entry = NULL;

		if (f2fs_is_node_cache(entry)) {
			f2fs_sanity_check_node_footer(sbi, entry,
				entry->index, NODE_TYPE_REGULAR, true);
			f2fs_bug_on(sbi, entry->index != nid_of_node(sbi, entry));
		}
		if (f2fs_in_warm_node_list(sbi, entry))
			f2fs_del_fsync_node_entry(sbi, entry);

		dec_cache_count(sbi, F2FS_WB_CP_DATA);

		if (!get_nr_caches(sbi, F2FS_WB_CP_DATA) &&
				wq_has_sleeper(&sbi->cp_wait))
			wake_up(&sbi->cp_wait);

		f2fs_end_cache_writeback(entry);
		entry = next;
	}
	bio_put(bio);
}

bool f2fs_ffs_has_dirty_subpage(struct folio *folio)
{
	struct f2fs_folio_state *ffs;
	unsigned long flags;
	unsigned int nr_blocks;
	bool dirty;

	if (!f2fs_folio_has_ffs(folio))
		return false;

	ffs = (struct f2fs_folio_state *)folio->private;
	nr_blocks = f2fs_blocks_per_folio(F2FS_F_SB(folio), folio);

	spin_lock_irqsave(&ffs->state_lock, flags);
	dirty = find_next_bit(ffs->state, 2 * nr_blocks,
				nr_blocks) < 2 * nr_blocks;
	spin_unlock_irqrestore(&ffs->state_lock, flags);

	return dirty;
}

/*
 * Drop a write page pending of @folio.  When the last pending is gone,
 * clear F2FS_FOLIO_PRIVATE_ONGOING_MIGRATION if no dirty subpage is left,
 * and end writeback if it was started.
 */
void f2fs_ffs_put_write_pending(struct folio *folio, unsigned int nr)
{
	struct f2fs_folio_state *ffs;

	if (!f2fs_folio_has_ffs(folio))
		goto release;

	ffs = (struct f2fs_folio_state *)folio->private;
	if (!atomic_sub_and_test(nr, &ffs->write_blocks_pending))
		return;
release:
	if (!f2fs_ffs_has_dirty_subpage(folio))
		folio_clear_f2fs_gcing(folio);
	if (folio_test_writeback(folio))
		folio_end_writeback(folio);
}
static void f2fs_write_end_bio(struct bio *bio)
{
	struct f2fs_sb_info *sbi = bio->bi_private;
	struct folio_iter fi;

	if (time_to_inject(sbi, FAULT_WRITE_IO))
		bio->bi_status = BLK_STS_IOERR;

	if (f2fs_is_cache_bio(bio)) {
		f2fs_cache_write_end_bio(bio);
		return;
	}

	bio_for_each_folio_all(fi, bio) {
		struct folio *folio = fi.folio;
		unsigned int nr_blocks = F2FS_BYTES_TO_BLK(sbi, fi.length);
		enum count_type type;

#ifdef CONFIG_F2FS_FS_COMPRESSION
		if (f2fs_is_compressed_page(folio)) {
			f2fs_compress_write_end_io(bio, folio, nr_blocks);
			continue;
		}
#endif

		type = WB_DATA_TYPE(folio, false);

		if (unlikely(bio->bi_status != BLK_STS_OK)) {
			mapping_set_error(folio->mapping, -EIO);
			if (type == F2FS_WB_CP_DATA) {
				f2fs_stop_checkpoint(sbi, true,
						STOP_CP_REASON_WRITE_FAIL);
			}
		}

		sub_cache_counts(sbi, type, nr_blocks);

		/*
		 * we should access sbi before folio_end_writeback() to
		 * avoid racing w/ kill_f2fs_super()
		 */
		if (type == F2FS_WB_CP_DATA && !get_nr_caches(sbi, type) &&
				wq_has_sleeper(&sbi->cp_wait))
			wake_up(&sbi->cp_wait);

		f2fs_ffs_put_write_pending(folio, nr_blocks);
	}

	bio_put(bio);
}

static void f2fs_write_end_io_work(struct work_struct *work)
{
	struct bio *bio = &container_of(work, struct f2fs_bio, work)->bio;

	f2fs_write_end_bio(bio);
}

static unsigned int f2fs_max_write_bio_cnt(struct bio *bio)
{
	return f2fs_is_cache_bio(bio) ? max_write_bio_entry_cnt :
					max_write_bio_folio_cnt;
}

static void f2fs_write_end_io(struct bio *bio)
{
	struct f2fs_sb_info *sbi;

	iostat_update_and_unbind_ctx(bio);

	sbi = bio->bi_private;

	if (bio_in_atomic() &&
		F2FS_BIO(bio)->entry_cnt > f2fs_max_write_bio_cnt(bio)) {
		struct work_struct *w;

		w = &container_of(bio, struct f2fs_bio, bio)->work;
		INIT_WORK(w, f2fs_write_end_io_work);
		queue_work(sbi->wq, w);
	} else {
		f2fs_write_end_bio(bio);
	}
}

static void f2fs_cache_read_end_io(struct bio *bio)
{
	struct f2fs_cached_block *entry = F2FS_BIO(bio)->entry;
	struct f2fs_sb_info *sbi = entry->cache->sbi;
	enum count_type io_type = IS_META_CACHE(entry->cache) ?
					F2FS_RD_META : F2FS_RD_NODE;
	struct f2fs_cached_block *next;

	iostat_update_and_unbind_ctx(bio);

	if (time_to_inject(sbi, FAULT_READ_IO))
		bio->bi_status = BLK_STS_IOERR;

	while (entry) {
		next = entry->next_entry;
		entry->next_entry = NULL;

		if (bio->bi_status == BLK_STS_OK &&
			f2fs_is_node_cache(entry) &&
			f2fs_sanity_check_node_footer(sbi, entry,
				entry->index, NODE_TYPE_REGULAR, true))
			bio->bi_status = BLK_STS_IOERR;

		if (bio->bi_status == BLK_STS_OK)
			f2fs_cache_set_uptodate(entry);

		dec_cache_count(sbi, io_type);

		f2fs_unlock_cache(entry);
		entry = next;
	}
	bio_put(bio);
}

#ifdef CONFIG_BLK_DEV_ZONED
static void f2fs_zone_write_end_io(struct bio *bio)
{
	struct f2fs_bio_info *io = (struct f2fs_bio_info *)bio->bi_private;

	bio->bi_private = io->bi_private;
	complete(&io->zone_wait);
	f2fs_write_end_io(bio);
}
#endif

struct block_device *f2fs_target_device(struct f2fs_sb_info *sbi,
		block_t blk_addr, sector_t *sector)
{
	struct block_device *bdev = sbi->sb->s_bdev;
	int i;

	if (f2fs_is_multi_device(sbi)) {
		for (i = 0; i < sbi->s_ndevs; i++) {
			if (FDEV(i).start_blk <= blk_addr &&
			    FDEV(i).end_blk >= blk_addr) {
				blk_addr -= FDEV(i).start_blk;
				bdev = FDEV(i).bdev;
				break;
			}
		}
	}

	if (sector)
		*sector = SECTOR_FROM_BLOCK(sbi, blk_addr);
	return bdev;
}

int f2fs_target_device_index(struct f2fs_sb_info *sbi, block_t blkaddr)
{
	int i;

	if (!f2fs_is_multi_device(sbi))
		return 0;

	for (i = 0; i < sbi->s_ndevs; i++)
		if (FDEV(i).start_blk <= blkaddr && FDEV(i).end_blk >= blkaddr)
			return i;
	return 0;
}

static blk_opf_t f2fs_io_flags(struct f2fs_io_info *fio)
{
	unsigned int temp_mask = GENMASK(NR_TEMP_TYPE - 1, 0);
	unsigned int fua_flag, meta_flag, io_flag;
	blk_opf_t op_flags = 0;

	if (fio->op != REQ_OP_WRITE)
		return 0;
	if (fio->type == DATA)
		io_flag = fio->sbi->data_io_flag;
	else if (fio->type == NODE)
		io_flag = fio->sbi->node_io_flag;
	else
		return 0;

	fua_flag = io_flag & temp_mask;
	meta_flag = (io_flag >> NR_TEMP_TYPE) & temp_mask;

	/*
	 * data/node io flag bits per temp:
	 *      REQ_META     |      REQ_FUA      |
	 *    5 |    4 |   3 |    2 |    1 |   0 |
	 * Cold | Warm | Hot | Cold | Warm | Hot |
	 */
	if (BIT(fio->temp) & meta_flag)
		op_flags |= REQ_META;
	if (BIT(fio->temp) & fua_flag)
		op_flags |= REQ_FUA;

	if (fio->type == DATA &&
	    F2FS_I(fio->folio->mapping->host)->ioprio_hint == F2FS_IOPRIO_WRITE)
		op_flags |= REQ_PRIO;

	return op_flags;
}

static struct bio *__bio_alloc(struct f2fs_io_info *fio, int npages)
{
	struct f2fs_sb_info *sbi = fio->sbi;
	struct block_device *bdev;
	sector_t sector;
	struct bio *bio;

	bdev = f2fs_target_device(sbi, fio->new_blkaddr, &sector);
	/* avoid reversed IO if bio is split due to exceeding max_segments */
	if (npages > 1 && !is_read_io(fio->op) &&
	    f2fs_is_sequential_zone_area(sbi, fio->new_blkaddr))
		npages = min_t(int, npages, bdev_max_segments(bdev));
	bio = bio_alloc_bioset(bdev, npages,
				fio->op | fio->op_flags | f2fs_io_flags(fio),
				GFP_NOIO, &f2fs_bioset);
	bio->bi_iter.bi_sector = sector;
	F2FS_BIO(bio)->entry = NULL;
	bio->bi_private = NULL;
	if (is_read_io(fio->op)) {
		if (fio->is_cache)
			bio->bi_end_io = f2fs_cache_read_end_io;
		else
			bio->bi_end_io = f2fs_read_end_io;
	} else {
		bio->bi_end_io = f2fs_write_end_io;
		bio->bi_private = sbi;
		bio->bi_write_hint = f2fs_io_type_to_rw_hint(sbi,
						fio->type, fio->temp);
		bio->bi_write_stream = f2fs_io_type_to_write_stream(bdev, fio->type,
								    fio->temp);
		F2FS_BIO(bio)->entry_cnt = 0;
	}
	iostat_alloc_and_bind_ctx(sbi, bio, NULL);

	if (fio->io_wbc)
		wbc_init_bio(fio->io_wbc, bio);

	return bio;
}

static void f2fs_set_bio_crypt_ctx(struct bio *bio, const struct inode *inode,
				  pgoff_t first_idx,
				  const struct f2fs_io_info *fio,
				  gfp_t gfp_mask)
{
	/*
	 * The f2fs garbage collector sets ->encrypted_page when it wants to
	 * read/write raw data without encryption.
	 */
	if (!fio || (!fio->encrypted_page && !fio->is_cache))
		fscrypt_set_bio_crypt_ctx(bio, inode,
				(loff_t)first_idx << inode->i_blkbits,
				gfp_mask);
}

static bool f2fs_crypt_mergeable_bio(struct bio *bio, const struct inode *inode,
				     pgoff_t next_idx,
				     const struct f2fs_io_info *fio)
{
	/*
	 * The f2fs garbage collector sets ->encrypted_page when it wants to
	 * read/write raw data without encryption.
	 */
	if (fio && fio->encrypted_page)
		return !bio_has_crypt_ctx(bio);

	return fscrypt_mergeable_bio(bio, inode,
			(loff_t)next_idx << inode->i_blkbits);
}

void f2fs_submit_read_bio(struct f2fs_sb_info *sbi, struct bio *bio,
				 enum page_type type)
{
	if (!bio)
		return;

	WARN_ON_ONCE(!is_read_io(bio_op(bio)));
	trace_f2fs_submit_read_bio(sbi->sb, type, bio);

	iostat_update_submit_ctx(bio, type);
	blk_crypto_submit_bio(bio);
}

static void f2fs_submit_write_bio(struct f2fs_sb_info *sbi, struct bio *bio,
				  enum page_type type)
{
	WARN_ON_ONCE(is_read_io(bio_op(bio)));
	trace_f2fs_submit_write_bio(sbi->sb, type, bio);
	iostat_update_submit_ctx(bio, type);
	blk_crypto_submit_bio(bio);
}

static void __submit_merged_bio(struct f2fs_bio_info *io)
{
	struct f2fs_io_info *fio = &io->fio;

	if (!io->bio)
		return;

	if (is_read_io(fio->op)) {
		trace_f2fs_prepare_read_bio(io->sbi->sb, fio->type, io->bio);
		f2fs_submit_read_bio(io->sbi, io->bio, fio->type);
	} else {
		trace_f2fs_prepare_write_bio(io->sbi->sb, fio->type, io->bio);
		f2fs_submit_write_bio(io->sbi, io->bio, fio->type);
	}
	io->bio = NULL;
}

static bool __has_merged_page(struct bio *bio, struct inode *inode,
						struct folio *folio)
{
	struct folio_iter fi;

	if (!bio)
		return false;

	if (!inode && !folio)
		return true;

	if (f2fs_is_cache_bio(bio))
		return false;

	bio_for_each_folio_all(fi, bio) {
		struct folio *target = fi.folio;

		if (f2fs_is_compressed_page(target)) {
			target = f2fs_compress_control_folio(target);
			if (IS_ERR(target))
				continue;
		}

		if (inode && inode == target->mapping->host)
			return true;
		if (folio && folio == target)
			return true;
	}

	return false;
}

int f2fs_init_write_merge_io(struct f2fs_sb_info *sbi)
{
	int i;

	for (i = 0; i < NR_PAGE_TYPE; i++) {
		int n = (i == META) ? 1 : NR_TEMP_TYPE;
		int j;

		sbi->write_io[i] = f2fs_kmalloc(sbi,
				array_size(n, sizeof(struct f2fs_bio_info)),
				GFP_KERNEL);
		if (!sbi->write_io[i])
			return -ENOMEM;

		for (j = HOT; j < n; j++) {
			struct f2fs_bio_info *io = &sbi->write_io[i][j];

			init_f2fs_rwsem_trace(&io->io_rwsem, sbi,
						LOCK_NAME_IO_RWSEM);
			io->sbi = sbi;
			io->bio = NULL;
			io->last_block_in_bio = 0;
			spin_lock_init(&io->io_lock);
			INIT_LIST_HEAD(&io->io_list);
			INIT_LIST_HEAD(&io->bio_list);
			init_f2fs_rwsem(&io->bio_list_lock);
#ifdef CONFIG_BLK_DEV_ZONED
			init_completion(&io->zone_wait);
			io->zone_pending_bio = NULL;
			io->bi_private = NULL;
#endif
		}
	}

	return 0;
}

static void __f2fs_submit_merged_write(struct f2fs_sb_info *sbi,
				enum page_type type, enum temp_type temp)
{
	enum page_type btype = PAGE_TYPE_OF_BIO(type);
	struct f2fs_bio_info *io = sbi->write_io[btype] + temp;
	struct f2fs_lock_context lc;

	f2fs_down_write_trace(&io->io_rwsem, &lc);

	if (!io->bio)
		goto unlock_out;

	/* change META to META_FLUSH in the checkpoint procedure */
	if (type >= META_FLUSH) {
		io->fio.type = META_FLUSH;
		io->bio->bi_opf |= REQ_META | REQ_PRIO | REQ_SYNC;
		if (!test_opt(sbi, NOBARRIER))
			io->bio->bi_opf |= REQ_PREFLUSH | REQ_FUA;
	}
	__submit_merged_bio(io);
unlock_out:
	f2fs_up_write_trace(&io->io_rwsem, &lc);
}

static void __submit_merged_data_write_cond(struct f2fs_sb_info *sbi,
				struct inode *inode, struct folio *folio,
				bool writeback)
{
	enum temp_type temp;
	bool ret = true;
	bool force = !inode && !folio;

	for (temp = HOT; temp < NR_TEMP_TYPE; temp++) {
		if (!force) {
			struct f2fs_bio_info *io = sbi->write_io[DATA] + temp;
			struct f2fs_lock_context lc;

			f2fs_down_read_trace(&io->io_rwsem, &lc);
			ret = __has_merged_page(io->bio, inode, folio);
			f2fs_up_read_trace(&io->io_rwsem, &lc);
		}
		if (ret) {
			__f2fs_submit_merged_write(sbi, DATA, temp);
			/*
			 * For waitting writebck case, if the bio owned by the
			 * folio is already submitted, we do not need to submit
			 * other types of bios.
			 */
			if (writeback)
				break;
		}
	}
}

void f2fs_submit_merged_write_cond(struct f2fs_sb_info *sbi,
				struct inode *inode, struct folio *folio)
{
	__submit_merged_data_write_cond(sbi, inode, folio, false);
}

void f2fs_submit_merged_write_folio(struct f2fs_sb_info *sbi,
				struct folio *folio)
{
	__submit_merged_data_write_cond(sbi, NULL, folio, true);
}

static bool __has_merged_cache(struct f2fs_sb_info *sbi, struct bio *bio,
		struct f2fs_cached_block *target, nid_t ino)
{
	struct f2fs_cached_block *entry;

	if (!bio)
		return false;

	entry = F2FS_BIO(bio)->entry;

	while (entry) {
		if (target && entry == target)
			return true;

		if (ino) {
			if (likely(f2fs_is_node_cache(entry))) {
				if (ino_of_node(sbi, entry) == ino)
					return true;
			} else {
				WARN_ON_ONCE(1);
			}
		}
		entry = entry->next_entry;
	}
	return false;
}

bool f2fs_submit_merged_write_cache(struct f2fs_sb_info *sbi,
				struct f2fs_cached_block *entry,
				nid_t ino, enum page_type type)
{
	enum temp_type temp;
	bool ret = false;
	bool force = !entry && !ino;

	for (temp = HOT; temp < NR_TEMP_TYPE; temp++) {
		enum page_type btype = PAGE_TYPE_OF_BIO(type);
		struct f2fs_bio_info *io = sbi->write_io[btype] + temp;
		struct f2fs_lock_context lc;
		bool merged = true;

		if (!force) {
			f2fs_down_read_trace(&io->io_rwsem, &lc);
			merged = __has_merged_cache(sbi, io->bio, entry, ino);
			f2fs_up_read_trace(&io->io_rwsem, &lc);
		}

		if (merged) {
			__f2fs_submit_merged_write(sbi, type, temp);
			ret = true;
		}

		/* TODO: use HOT temp only for meta pages now. */
		if (type >= META)
			break;
	}
	return ret;
}

void f2fs_submit_merged_write(struct f2fs_sb_info *sbi, enum page_type type)
{
	if (type == DATA)
		__submit_merged_data_write_cond(sbi, NULL, NULL, false);
	else
		f2fs_submit_merged_write_cache(sbi, NULL, 0, type);
}

void f2fs_flush_merged_writes(struct f2fs_sb_info *sbi)
{
	f2fs_submit_merged_write(sbi, DATA);
	f2fs_submit_merged_write(sbi, NODE);
	f2fs_submit_merged_write(sbi, META);
}

/*
 * Fill the locked page with data located in the block address.
 * A caller needs to unlock the page on failure.
 */
int f2fs_submit_page_bio(struct f2fs_io_info *fio)
{
	struct bio *bio;
	struct folio *fio_folio = fio->folio;
	struct folio *data_folio = fio->encrypted_page ?
			page_folio(fio->encrypted_page) : fio_folio;
	pgoff_t fio_lblk = F2FS_FIO_LBLK(fio);
	size_t bio_offset;
	size_t bio_len;

	bio_offset = data_folio == fio_folio ? F2FS_FIO_BIO_OFFSET(fio) : 0;
	bio_len = data_folio == fio_folio ? F2FS_FIO_BIO_SIZE(fio) :
					    folio_size(data_folio);

	if (!f2fs_is_valid_blkaddr(fio->sbi, fio->new_blkaddr,
			fio->is_por ? META_POR : (__is_meta_io(fio) ?
			META_GENERIC : DATA_GENERIC_ENHANCE)))
		return -EFSCORRUPTED;

	trace_f2fs_submit_folio_bio(data_folio, fio);

	/* Allocate a new bio */
	bio = __bio_alloc(fio, 1);

	f2fs_set_bio_crypt_ctx(bio, fio_folio->mapping->host,
			fio_lblk, fio, GFP_NOIO);
	bio_add_folio_nofail(bio, data_folio, bio_len, bio_offset);

	if (!is_read_io(fio->op))
		F2FS_BIO(bio)->entry_cnt++;

	if (fio->io_wbc && !is_read_io(fio->op))
		wbc_account_cgroup_owner(fio->io_wbc, fio_folio, bio_len);

	inc_cache_count(fio->sbi, is_read_io(fio->op) ?
			F2FS_RD_DATA : WB_DATA_TYPE(fio->folio, false));

	if (is_read_io(bio_op(bio)))
		f2fs_submit_read_bio(fio->sbi, bio, fio->type);
	else
		f2fs_submit_write_bio(fio->sbi, bio, fio->type);
	return 0;
}

static bool page_is_mergeable(struct f2fs_sb_info *sbi, struct bio *bio,
				block_t last_blkaddr, block_t cur_blkaddr)
{
	if (unlikely(sbi->max_io_bytes &&
			bio->bi_iter.bi_size >= sbi->max_io_bytes))
		return false;
	if (last_blkaddr + 1 != cur_blkaddr)
		return false;
	if (bio->bi_bdev != f2fs_target_device(sbi, cur_blkaddr, NULL))
		return false;
	/* avoid reversed IO if bio is split due to exceeding max_segments/sectors */
	if (f2fs_is_sequential_zone_area(sbi, cur_blkaddr)) {
		struct request_queue *q = bdev_get_queue(bio->bi_bdev);

		if (bio->bi_vcnt >= queue_max_segments(q))
			return false;
		if (bio_sectors(bio) + (F2FS_BLKSIZE(sbi) >> SECTOR_SHIFT) >
				queue_max_sectors(q))
			return false;
	}
	return true;
}

static bool io_type_is_mergeable(struct f2fs_bio_info *io,
						struct f2fs_io_info *fio)
{
	blk_opf_t mask = ~(REQ_PREFLUSH | REQ_FUA);

	if (io->fio.op != fio->op)
		return false;
	if (io->fio.is_cache != fio->is_cache)
		return false;
	return (io->fio.op_flags & mask) == (fio->op_flags & mask);
}

static bool io_is_mergeable(struct f2fs_sb_info *sbi, struct bio *bio,
					struct f2fs_bio_info *io,
					struct f2fs_io_info *fio,
					block_t last_blkaddr,
					block_t cur_blkaddr)
{
	if (!page_is_mergeable(sbi, bio, last_blkaddr, cur_blkaddr))
		return false;
	return io_type_is_mergeable(io, fio);
}

static void add_bio_entry(struct f2fs_sb_info *sbi, struct bio *bio,
				struct folio *folio, size_t len, size_t offset,
				enum temp_type temp)
{
	struct f2fs_bio_info *io = sbi->write_io[DATA] + temp;
	struct bio_entry *be;

	be = f2fs_kmem_cache_alloc(bio_entry_slab, GFP_NOFS, true, NULL);
	be->bio = bio;
	bio_get(bio);

	bio_add_folio_nofail(bio, folio, len, offset);
	F2FS_BIO(bio)->entry_cnt++;

	f2fs_down_write(&io->bio_list_lock);
	list_add_tail(&be->list, &io->bio_list);
	f2fs_up_write(&io->bio_list_lock);
}

static void del_bio_entry(struct bio_entry *be)
{
	list_del(&be->list);
	kmem_cache_free(bio_entry_slab, be);
}

static int add_ipu_page(struct f2fs_io_info *fio, struct bio **bio,
							struct folio *folio)
{
	struct folio *fio_folio = fio->folio;
	pgoff_t fio_lblk = F2FS_FIO_LBLK(fio);
	size_t bio_offset;
	size_t bio_len;
	struct f2fs_sb_info *sbi = fio->sbi;

	bio_offset = folio == fio_folio ? F2FS_FIO_BIO_OFFSET(fio) : 0;
	bio_len = folio == fio_folio ? F2FS_FIO_BIO_SIZE(fio) :
				       folio_size(folio);
	enum temp_type temp;
	bool found = false;
	int ret = -EAGAIN;

	for (temp = HOT; temp < NR_TEMP_TYPE && !found; temp++) {
		struct f2fs_bio_info *io = sbi->write_io[DATA] + temp;
		struct list_head *head = &io->bio_list;
		struct bio_entry *be;

		f2fs_down_write(&io->bio_list_lock);
		list_for_each_entry(be, head, list) {
			if (be->bio != *bio)
				continue;

			found = true;

			f2fs_bug_on(sbi, !page_is_mergeable(sbi, *bio,
							    *fio->last_block,
							    fio->new_blkaddr));
			if (f2fs_crypt_mergeable_bio(*bio,
					fio_folio->mapping->host,
					fio_lblk, fio) &&
			    bio_add_folio(*bio, folio, bio_len, bio_offset)) {
				F2FS_BIO(*bio)->entry_cnt++;
				ret = 0;
				break;
			}

			/* page can't be merged into bio; submit the bio */
			del_bio_entry(be);
			f2fs_submit_write_bio(sbi, *bio, DATA);
			break;
		}
		f2fs_up_write(&io->bio_list_lock);
	}

	if (ret) {
		bio_put(*bio);
		*bio = NULL;
	}

	return ret;
}

bool f2fs_detach_bio_entry(struct f2fs_sb_info *sbi, struct bio *bio)
{
	enum temp_type temp;
	bool found = false;

	for (temp = HOT; temp < NR_TEMP_TYPE && !found; temp++) {
		struct f2fs_bio_info *io = sbi->write_io[DATA] + temp;
		struct list_head *head = &io->bio_list;
		struct bio_entry *be;

		if (list_empty(head))
			continue;

		f2fs_down_read(&io->bio_list_lock);
		list_for_each_entry(be, head, list) {
			found = (bio == be->bio);
			if (found)
				break;
		}
		f2fs_up_read(&io->bio_list_lock);

		if (!found)
			continue;

		found = false;

		f2fs_down_write(&io->bio_list_lock);
		list_for_each_entry(be, head, list) {
			found = (bio == be->bio);
			if (found) {
				del_bio_entry(be);
				break;
			}
		}
		f2fs_up_write(&io->bio_list_lock);
	}

	bio_put(bio);
	return found;
}

void f2fs_submit_merged_ipu_write(struct f2fs_sb_info *sbi,
					struct bio **bio, struct folio *folio)
{
	enum temp_type temp;
	bool found = false;
	struct bio *target = bio ? *bio : NULL;

	f2fs_bug_on(sbi, !target && !folio);

	for (temp = HOT; temp < NR_TEMP_TYPE && !found; temp++) {
		struct f2fs_bio_info *io = sbi->write_io[DATA] + temp;
		struct list_head *head = &io->bio_list;
		struct bio_entry *be;

		if (list_empty(head))
			continue;

		f2fs_down_read(&io->bio_list_lock);
		list_for_each_entry(be, head, list) {
			if (target)
				found = (target == be->bio);
			else
				found = __has_merged_page(be->bio,
							NULL, folio);
			if (found)
				break;
		}
		f2fs_up_read(&io->bio_list_lock);

		if (!found)
			continue;

		found = false;

		f2fs_down_write(&io->bio_list_lock);
		list_for_each_entry(be, head, list) {
			if (target)
				found = (target == be->bio);
			else
				found = __has_merged_page(be->bio,
							NULL, folio);
			if (found) {
				target = be->bio;
				del_bio_entry(be);
				break;
			}
		}
		f2fs_up_write(&io->bio_list_lock);
	}

	if (found)
		f2fs_submit_write_bio(sbi, target, DATA);
	if (bio && *bio) {
		bio_put(*bio);
		*bio = NULL;
	}
}

void f2fs_submit_all_merged_ipu_writes(struct f2fs_sb_info *sbi)
{
	struct bio_entry *be, *tmp;
	struct f2fs_bio_info *io;
	enum temp_type temp;

	for (temp = HOT; temp < NR_TEMP_TYPE; temp++) {
		LIST_HEAD(list);

		io = sbi->write_io[DATA] + temp;

		/* A lockless list_empty() check is safe here: any bios from
		 * other kworkers that we miss will be submitted by those
		 * kworkers accordingly.
		 */
		if (list_empty(&io->bio_list))
			continue;

		f2fs_down_write(&io->bio_list_lock);
		list_splice_init(&io->bio_list, &list);
		f2fs_up_write(&io->bio_list_lock);

		list_for_each_entry_safe(be, tmp, &list, list) {
			f2fs_submit_write_bio(sbi, be->bio, DATA);
			del_bio_entry(be);
		}
	}
}

int f2fs_merge_page_bio(struct f2fs_io_info *fio)
{
	struct bio *bio = *fio->bio;
	struct folio *data_folio = fio->encrypted_page ?
			page_folio(fio->encrypted_page) : fio->folio;
	struct folio *folio = fio->folio;
	pgoff_t fio_lblk = F2FS_FIO_LBLK(fio);
	unsigned int fio_cnt = F2FS_FIO_BLKCNT(fio);
	size_t bio_offset;
	size_t bio_len;

	bio_offset = data_folio == folio ? F2FS_FIO_BIO_OFFSET(fio) : 0;
	bio_len = data_folio == folio ? F2FS_FIO_BIO_SIZE(fio) :
					folio_size(data_folio);

	if (!f2fs_is_valid_blkaddr(fio->sbi, fio->new_blkaddr,
			__is_meta_io(fio) ? META_GENERIC : DATA_GENERIC))
		return -EFSCORRUPTED;

	trace_f2fs_submit_folio_bio(data_folio, fio);

	if (bio && !page_is_mergeable(fio->sbi, bio, *fio->last_block,
						fio->new_blkaddr))
		f2fs_submit_merged_ipu_write(fio->sbi, &bio, NULL);
alloc_new:
	if (!bio) {
		bio = __bio_alloc(fio, BIO_MAX_VECS);
		f2fs_set_bio_crypt_ctx(bio, folio->mapping->host,
				fio_lblk, fio, GFP_NOIO);

		add_bio_entry(fio->sbi, bio, data_folio, bio_len,
			     bio_offset, fio->temp);
	} else {
		if (add_ipu_page(fio, &bio, data_folio))
			goto alloc_new;
	}

	if (fio->io_wbc)
		wbc_account_cgroup_owner(fio->io_wbc, folio, bio_len);

	inc_cache_count(fio->sbi, WB_DATA_TYPE(folio, false));

	*fio->last_block = fio->new_blkaddr + fio_cnt - 1;
	*fio->bio = bio;

	return 0;
}

#ifdef CONFIG_BLK_DEV_ZONED
static bool is_end_zone_blkaddr(struct f2fs_sb_info *sbi, block_t blkaddr)
{
	struct block_device *bdev = sbi->sb->s_bdev;
	int devi = 0;

	if (f2fs_is_multi_device(sbi)) {
		devi = f2fs_target_device_index(sbi, blkaddr);
		if (blkaddr < FDEV(devi).start_blk ||
		    blkaddr > FDEV(devi).end_blk) {
			f2fs_err(sbi, "Invalid block %x", blkaddr);
			return false;
		}
		blkaddr -= FDEV(devi).start_blk;
		bdev = FDEV(devi).bdev;
	}
	return bdev_is_zoned(bdev) &&
		f2fs_blkz_is_seq(sbi, devi, blkaddr) &&
		(blkaddr % sbi->blocks_per_blkz == sbi->blocks_per_blkz - 1);
}

static void f2fs_wait_zone_io_completion(struct f2fs_sb_info *sbi,
			struct f2fs_bio_info *io, enum page_type btype)
{
	if (f2fs_sb_has_blkzoned(sbi) && btype < META && io->zone_pending_bio) {
		wait_for_completion_io(&io->zone_wait);
		bio_put(io->zone_pending_bio);
		io->zone_pending_bio = NULL;
		io->bi_private = NULL;
	}
}

static void f2fs_submit_zone_io(struct f2fs_sb_info *sbi,
			struct f2fs_io_info *fio, struct f2fs_bio_info *io,
			enum page_type btype)
{
	if (f2fs_sb_has_blkzoned(sbi) && btype < META &&
			is_end_zone_blkaddr(sbi, fio->new_blkaddr)) {
		bio_get(io->bio);
		reinit_completion(&io->zone_wait);
		io->bi_private = io->bio->bi_private;
		io->bio->bi_private = io;
		io->bio->bi_end_io = f2fs_zone_write_end_io;
		io->zone_pending_bio = io->bio;
		__submit_merged_bio(io);
	}
}
#endif

void f2fs_submit_page_write(struct f2fs_io_info *fio)
{
	struct f2fs_sb_info *sbi = fio->sbi;
	enum page_type btype = PAGE_TYPE_OF_BIO(fio->type);
	struct f2fs_bio_info *io = sbi->write_io[btype] + fio->temp;
	struct folio *bio_folio;
	struct f2fs_lock_context lc;
	enum count_type type;
	pgoff_t fio_lblk;
	unsigned int fio_cnt;
	size_t bio_offset;
	size_t bio_len;

	f2fs_bug_on(sbi, is_read_io(fio->op));

	f2fs_down_write_trace(&io->io_rwsem, &lc);
next:
#ifdef CONFIG_BLK_DEV_ZONED
	f2fs_wait_zone_io_completion(sbi, io, btype);
#endif
	if (fio->in_list) {
		spin_lock(&io->io_lock);
		if (list_empty(&io->io_list)) {
			spin_unlock(&io->io_lock);
			goto out;
		}
		fio = list_first_entry(&io->io_list,
						struct f2fs_io_info, list);
		list_del(&fio->list);
		spin_unlock(&io->io_lock);
	}

	verify_fio_blkaddr(fio);

	if (fio->encrypted_page)
		bio_folio = page_folio(fio->encrypted_page);
	else if (fio->compressed_page)
		bio_folio = page_folio(fio->compressed_page);
	else
		bio_folio = fio->folio;

	/* set submitted = true as a return value */
	fio->submitted = 1;

	fio_lblk = F2FS_FIO_LBLK(fio);
	fio_cnt = F2FS_FIO_BLKCNT(fio);

	type = WB_DATA_TYPE(bio_folio, fio->compressed_page);
	for (unsigned int i = 0; i < fio_cnt; i++)
		inc_cache_count(sbi, type);

	if (io->bio &&
	    (!io_is_mergeable(sbi, io->bio, io, fio, io->last_block_in_bio,
			      fio->new_blkaddr) ||
	     !f2fs_crypt_mergeable_bio(io->bio, fio_inode(fio),
				fio_lblk, fio)))
		__submit_merged_bio(io);
alloc_new:
	if (io->bio == NULL) {
		io->bio = __bio_alloc(fio, BIO_MAX_VECS);
		f2fs_set_bio_crypt_ctx(io->bio, fio_inode(fio),
				fio_lblk, fio, GFP_NOIO);
		io->fio = *fio;
	}

	/* A compressed page holds several blocks with subpage blocks. */
	if (bio_folio == fio->folio || fio->compressed_page) {
		bio_offset = F2FS_FIO_BIO_OFFSET(fio);
		bio_len = F2FS_FIO_BIO_SIZE(fio);
	} else {
		bio_offset = 0;
		bio_len = folio_size(bio_folio);
	}

	if (!bio_add_folio(io->bio, bio_folio, bio_len, bio_offset)) {
		__submit_merged_bio(io);
		goto alloc_new;
	}

	F2FS_BIO(io->bio)->entry_cnt++;

	if (fio->io_wbc)
		wbc_account_cgroup_owner(fio->io_wbc, fio->folio, bio_len);

	io->last_block_in_bio = fio->new_blkaddr + fio_cnt - 1;

	trace_f2fs_submit_folio_write(fio->folio, fio);
#ifdef CONFIG_BLK_DEV_ZONED
	f2fs_submit_zone_io(sbi, fio, io, btype);
#endif

	if (fio->in_list)
		goto next;
out:
	if (is_sbi_flag_set(sbi, SBI_IS_SHUTDOWN) ||
				!f2fs_is_checkpoint_ready(sbi))
		__submit_merged_bio(io);
	f2fs_up_write_trace(&io->io_rwsem, &lc);
}

static void f2fs_bio_add_cache(struct f2fs_io_info *fio, struct bio *bio)
{
	struct f2fs_bio *fbio = F2FS_BIO(bio);
	struct f2fs_cached_block *head = fbio->entry;
	struct f2fs_cached_block *new = fio->cache_entry;

	new->next_entry = head;
	fbio->entry = new;
}

int f2fs_submit_cache_read(struct f2fs_io_info *fio)
{
	struct f2fs_sb_info *sbi = fio->sbi;
	struct f2fs_cached_block *entry = fio->cache_entry;
	struct bio *bio;
	enum count_type io_type = IS_META_CACHE(entry->cache) ?
				F2FS_RD_META : F2FS_RD_NODE;

	if (!f2fs_is_valid_blkaddr(fio->sbi, fio->new_blkaddr,
			fio->is_por ? META_POR : (__is_meta_io(fio) ?
			META_GENERIC : DATA_GENERIC_ENHANCE)))
		return -EFSCORRUPTED;

	bio = __bio_alloc(fio, 1);

	bio_add_virt_nofail(bio, cache_address(entry), sbi->blocksize);
	f2fs_bio_add_cache(fio, bio);
	inc_cache_count(sbi, io_type);

	f2fs_submit_read_bio(sbi, bio, fio->type);
	return 0;
}

void f2fs_submit_cache_write(struct f2fs_io_info *fio)
{
	struct f2fs_sb_info *sbi = fio->sbi;
	enum page_type btype = PAGE_TYPE_OF_BIO(fio->type);
	struct f2fs_bio_info *io = sbi->write_io[btype] + fio->temp;
	struct f2fs_lock_context lc;
	struct folio *folio;

	f2fs_bug_on(sbi, is_read_io(fio->op));

	f2fs_down_write_trace(&io->io_rwsem, &lc);
next:
#ifdef CONFIG_BLK_DEV_ZONED
	f2fs_wait_zone_io_completion(sbi, io, btype);
#endif
	if (fio->in_list) {
		spin_lock(&io->io_lock);
		if (list_empty(&io->io_list)) {
			spin_unlock(&io->io_lock);
			goto out;
		}
		fio = list_first_entry(&io->io_list,
						struct f2fs_io_info, list);
		list_del(&fio->list);
		spin_unlock(&io->io_lock);
	}

	verify_fio_blkaddr(fio);

	fio->submitted = 1;
	inc_cache_count(sbi, F2FS_WB_CP_DATA);

	if (io->bio &&
	    (!io_is_mergeable(sbi, io->bio, io, fio, io->last_block_in_bio,
			      fio->new_blkaddr)))
		__submit_merged_bio(io);
alloc_new:
	if (io->bio == NULL) {
		io->bio = __bio_alloc(fio, BIO_MAX_VECS);
		io->fio = *fio;
	}

	folio = cache_folio(fio->cache_entry);

	if (!bio_add_folio(io->bio, folio, sbi->blocksize,
			offset_in_folio(folio, cache_address(fio->cache_entry)))) {
		f2fs_bug_on(sbi, !F2FS_BIO(io->bio)->entry);

		__submit_merged_bio(io);
		goto alloc_new;
	}

	f2fs_bio_add_cache(fio, io->bio);
	F2FS_BIO(io->bio)->entry_cnt++;

	io->last_block_in_bio = fio->new_blkaddr;

#ifdef CONFIG_BLK_DEV_ZONED
	f2fs_submit_zone_io(sbi, fio, io, btype);
#endif
	if (fio->in_list)
		goto next;
out:
	if (is_sbi_flag_set(sbi, SBI_IS_SHUTDOWN) ||
				!f2fs_is_checkpoint_ready(sbi))
		__submit_merged_bio(io);
	f2fs_up_write_trace(&io->io_rwsem, &lc);
}

static struct bio *f2fs_grab_read_bio(struct inode *inode,
				      struct fsverity_info *vi, block_t blkaddr,
				      unsigned int nr_blocks, blk_opf_t op_flag,
				      pgoff_t first_idx, bool for_write)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct bio *bio;
	struct bio_post_read_ctx *ctx = NULL;
	unsigned int post_read_steps = 0;
	sector_t sector;
	struct block_device *bdev = f2fs_target_device(sbi, blkaddr, &sector);

	bio = bio_alloc_bioset(bdev, bio_max_segs(nr_blocks),
			       REQ_OP_READ | op_flag,
			       for_write ? GFP_NOIO : GFP_KERNEL, &f2fs_bioset);
	bio->bi_iter.bi_sector = sector;
	f2fs_set_bio_crypt_ctx(bio, inode, first_idx, NULL, GFP_NOFS);
	bio->bi_end_io = f2fs_read_end_io;

	if (vi)
		post_read_steps |= STEP_VERITY;

	/*
	 * STEP_DECOMPRESS is handled specially, since a compressed file might
	 * contain both compressed and uncompressed clusters.  We'll allocate a
	 * bio_post_read_ctx if the file is compressed, but the caller is
	 * responsible for enabling STEP_DECOMPRESS if it's actually needed.
	 */

	if (post_read_steps || f2fs_compressed_file(inode)) {
		/* Due to the mempool, this never fails. */
		ctx = mempool_alloc(bio_post_read_ctx_pool, GFP_NOFS);
		ctx->bio = bio;
		ctx->sbi = sbi;
		ctx->vi = vi;
		ctx->enabled_steps = post_read_steps;
		ctx->fs_blkaddr = blkaddr;
		ctx->decompression_attempted = false;
		bio->bi_private = ctx;
	}
	iostat_alloc_and_bind_ctx(sbi, bio, ctx);

	return bio;
}

/* This can handle encryption stuffs */
static void f2fs_submit_block_read(struct inode *inode,
				   struct fsverity_info *vi,
				   struct folio *folio, pgoff_t bidx,
				   block_t blkaddr, blk_opf_t op_flags,
				   bool for_write)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct bio *bio;
	size_t offset = 0;

	if (f2fs_is_multiblock_folio(sbi, folio)) {
		f2fs_ffs_find_or_alloc(folio);
		offset = f2fs_folio_byte_offset(sbi, folio, bidx);
		f2fs_update_read_folio_pending(folio, 1);
	}

	bio = f2fs_grab_read_bio(inode, vi, blkaddr, 1, op_flags, bidx,
				 for_write);

	/* wait for GCed page writeback via generic cache */
	f2fs_wait_on_block_writeback(inode, blkaddr);

	if (!bio_add_folio(bio, folio, F2FS_BLKSIZE(sbi), offset))
		f2fs_bug_on(sbi, 1);

	inc_cache_count(sbi, F2FS_RD_DATA);
	f2fs_update_iostat(sbi, NULL, FS_DATA_READ_IO, F2FS_BLKSIZE(sbi));
	f2fs_submit_read_bio(sbi, bio, DATA);
}

/*
 * Synchronously read a single block by reusing f2fs_submit_block_read()
 * so that iostat, trace, blk-crypto and post-read handling are all preserved.
 * The caller must have already allocated ffs for the folio.
 */
static int f2fs_submit_block_read_sync(struct inode *inode, struct folio *folio,
				       pgoff_t index, block_t blkaddr)
{
	struct f2fs_folio_state *ffs =
		(struct f2fs_folio_state *)folio->private;

	/* Add bias so end_io does not call folio_end_read(). */
	f2fs_update_read_folio_pending(folio, 1);

	/*
	 * We are holding the folio lock, so use GFP_NOIO for the bio
	 * allocation to avoid entering mm reclaim.
	 */
	f2fs_submit_block_read(inode, NULL, folio, index, blkaddr,
			       REQ_OP_READ, true);

	/* Wait until all bios have completed (pending drops back to our bias). */
	while (READ_ONCE(ffs->read_blocks_pending) != 1)
		f2fs_io_schedule_timeout(DEFAULT_SCHEDULE_TIMEOUT);

	/* Remove the bias. */
	f2fs_update_read_folio_pending(folio, -1);

	if (!f2fs_ffs_test_blk_uptodate(folio, index))
		return -EIO;

	return 0;
}

static void __set_data_blkaddr(struct dnode_of_data *dn, block_t blkaddr)
{
	__le32 *addr = get_dnode_addr(dn->inode, dn->node_entry);

	dn->data_blkaddr = blkaddr;
	addr[dn->ofs_in_node] = cpu_to_le32(dn->data_blkaddr);
}

/*
 * Lock ordering for the change of data block address:
 * ->data_page
 *  ->node_folio
 *    update block addresses in the node page
 */
void f2fs_set_data_blkaddr(struct dnode_of_data *dn, block_t blkaddr)
{
	f2fs_cache_wait_writeback(dn->node_entry);
	__set_data_blkaddr(dn, blkaddr);
	if (f2fs_mark_cache_dirty(dn->node_entry))
		dn->node_changed = true;
}

void f2fs_update_data_blkaddr(struct dnode_of_data *dn, block_t blkaddr)
{
	f2fs_set_data_blkaddr(dn, blkaddr);
	f2fs_update_read_extent_cache(dn);
}

/* dn->ofs_in_node will be returned with up-to-date last block pointer */
int f2fs_reserve_new_blocks(struct dnode_of_data *dn, blkcnt_t count)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(dn->inode);
	int err;

	if (!count)
		return 0;

	if (unlikely(is_inode_flag_set(dn->inode, FI_NO_ALLOC)))
		return -EPERM;
	err = inc_valid_block_count(sbi, dn->inode, &count, true, false);
	if (unlikely(err))
		return err;

	trace_f2fs_reserve_new_blocks(dn->inode, dn->nid,
						dn->ofs_in_node, count);

	f2fs_cache_wait_writeback(dn->node_entry);

	for (; count > 0; dn->ofs_in_node++) {
		block_t blkaddr = f2fs_data_blkaddr(dn);

		if (blkaddr == NULL_ADDR) {
			__set_data_blkaddr(dn, NEW_ADDR);
			count--;
		}
	}

	if (f2fs_mark_cache_dirty(dn->node_entry))
		dn->node_changed = true;
	return 0;
}

/* Should keep dn->ofs_in_node unchanged */
int f2fs_reserve_new_block(struct dnode_of_data *dn)
{
	unsigned int ofs_in_node = dn->ofs_in_node;
	int ret;

	ret = f2fs_reserve_new_blocks(dn, 1);
	dn->ofs_in_node = ofs_in_node;
	return ret;
}

int f2fs_reserve_block(struct dnode_of_data *dn, pgoff_t index)
{
	bool need_put = dn->inode_entry ? false : true;
	int err;

	err = f2fs_get_dnode_of_data(dn, index, ALLOC_NODE);
	if (err)
		return err;

	if (dn->data_blkaddr == NULL_ADDR)
		err = f2fs_reserve_new_block(dn);
	if (err || need_put)
		f2fs_put_dnode(dn);
	return err;
}

static inline struct fsverity_info *f2fs_need_verity(const struct inode *inode,
						     pgoff_t idx)
{
	if (idx < F2FS_BLK_ALIGN(F2FS_SB(inode->i_sb), inode->i_size))
		return fsverity_get_info(inode);
	return NULL;
}

struct folio *f2fs_get_read_data_folio(struct inode *inode, pgoff_t bidx,
		blk_opf_t op_flags, bool for_write, pgoff_t *next_blkofs)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct address_space *mapping = inode->i_mapping;
	pgoff_t f_index = f2fs_lblk_to_folio_index(sbi, bidx);
	struct dnode_of_data dn;
	struct folio *folio;
	int err;

	folio = f2fs_grab_cache_folio(mapping, f_index, for_write);
	if (IS_ERR(folio))
		return folio;

	if (f2fs_lookup_read_extent_cache_block(inode, bidx,
						&dn.data_blkaddr)) {
		if (!f2fs_is_valid_blkaddr(sbi, dn.data_blkaddr,
						DATA_GENERIC_ENHANCE_READ)) {
			err = -EFSCORRUPTED;
			goto put_err;
		}
		goto got_it;
	}

	set_new_dnode(&dn, inode, NULL, NULL, 0);
	err = f2fs_get_dnode_of_data(&dn, bidx, LOOKUP_NODE);
	if (err) {
		if (err == -ENOENT && next_blkofs)
			*next_blkofs = f2fs_get_next_block_offset(&dn, bidx);
		goto put_err;
	}
	f2fs_put_dnode(&dn);

	if (unlikely(dn.data_blkaddr == NULL_ADDR)) {
		err = -ENOENT;
		if (next_blkofs)
			*next_blkofs = bidx + 1;
		goto put_err;
	}
	if (dn.data_blkaddr != NEW_ADDR &&
			!f2fs_is_valid_blkaddr(sbi,
						dn.data_blkaddr,
						DATA_GENERIC_ENHANCE)) {
		err = -EFSCORRUPTED;
		goto put_err;
	}
got_it:
	if (f2fs_ffs_test_blk_uptodate(folio, bidx)) {
		folio_unlock(folio);
		return folio;
	}

	/*
	 * A new dentry page is allocated but not able to be written, since its
	 * new inode page couldn't be allocated due to -ENOSPC.
	 * In such the case, its blkaddr can be remained as NEW_ADDR.
	 * see, f2fs_add_link -> f2fs_get_new_data_folio ->
	 * f2fs_init_inode_metadata.
	 */
	if (dn.data_blkaddr == NEW_ADDR) {
		size_t offset = f2fs_folio_byte_offset(sbi, folio, bidx);

		folio_zero_segment(folio, offset, offset + F2FS_BLKSIZE(sbi));
		f2fs_ffs_mark_subrange_uptodate(folio, offset, F2FS_BLKSIZE(sbi));
		folio_unlock(folio);
		return folio;
	}

	f2fs_submit_block_read(inode, f2fs_need_verity(inode, bidx),
			       folio, bidx, dn.data_blkaddr, op_flags,
			       for_write);
	return folio;

put_err:
	f2fs_folio_put(folio, true);
	return ERR_PTR(err);
}

struct folio *f2fs_find_data_folio(struct inode *inode, pgoff_t bidx,
					pgoff_t *next_blkofs)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct address_space *mapping = inode->i_mapping;
	pgoff_t f_index = f2fs_lblk_to_folio_index(sbi, bidx);
	struct folio *folio;

	folio = f2fs_filemap_get_folio(mapping, f_index, FGP_ACCESSED, 0);
	if (IS_ERR(folio))
		goto read;
	if (folio_test_uptodate(folio))
		return folio;
	/* The folio state is freed under the folio lock. */
	folio_lock(folio);
	if (folio->mapping == mapping &&
	    f2fs_ffs_test_blk_uptodate(folio, bidx)) {
		folio_unlock(folio);
		return folio;
	}
	f2fs_folio_put(folio, true);

read:
	folio = f2fs_get_read_data_folio(inode, bidx, 0, false, next_blkofs);
	if (IS_ERR(folio))
		return folio;

	if (folio_test_uptodate(folio))
		return folio;

	folio_lock(folio);
	if (unlikely(folio->mapping != mapping ||
		     !f2fs_ffs_test_blk_uptodate(folio, bidx))) {
		/*
		 * Reclaim can free the folio state of a clean folio while it
		 * is unlocked, losing the uptodate state of the block.
		 */
		bool freed = folio->mapping == mapping &&
			     f2fs_is_multiblock_folio(sbi, folio) &&
			     !f2fs_folio_has_ffs(folio);

		f2fs_folio_put(folio, true);
		if (freed)
			goto read;
		return ERR_PTR(-EIO);
	}
	folio_unlock(folio);
	return folio;
}

/*
 * If it tries to access a hole, return an error.
 * Because, the callers, functions in dir.c and GC, should be able to know
 * whether this page exists or not.
 */
struct folio *f2fs_get_lock_data_folio(struct inode *inode, pgoff_t bidx,
							bool for_write)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct address_space *mapping = inode->i_mapping;
	struct folio *folio;

repeat:
	folio = f2fs_get_read_data_folio(inode, bidx, 0, for_write, NULL);
	if (IS_ERR(folio))
		return folio;

	/* wait for read completion */
	folio_lock(folio);

	if (unlikely(folio->mapping != mapping)) {
		f2fs_folio_put(folio, true);
		return ERR_PTR(-EIO);
	}

	/*
	 * ffs can be released while the folio was unlocked above, losing the
	 * uptodate state of the blocks of a partially uptodate folio. Read the
	 * block again in that case.
	 */
	if (unlikely(!f2fs_ffs_test_blk_uptodate(folio, bidx))) {
		bool freed = f2fs_is_multiblock_folio(sbi, folio) &&
			     !f2fs_folio_has_ffs(folio);

		f2fs_folio_put(folio, true);
		if (freed)
			goto repeat;
		return ERR_PTR(-EIO);
	}
	return folio;
}

/*
 * Caller ensures that this data page is never allocated.
 * A new zero-filled data page is allocated in the page cache.
 *
 * Also, caller should grab and release a rwsem by calling f2fs_lock_op() and
 * f2fs_unlock_op().
 * Note that, ientry is set only by make_empty_dir, and if any error occur,
 * ientry should be released by this function.
 */
struct folio *f2fs_get_new_data_folio(struct inode *inode,
		struct f2fs_cached_block *ientry, pgoff_t index, bool new_i_size)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct address_space *mapping = inode->i_mapping;
	pgoff_t f_index = f2fs_lblk_to_folio_index(sbi, index);
	struct folio *folio;
	struct dnode_of_data dn;
	int err;

	folio = f2fs_grab_cache_folio(mapping, f_index, true);
	if (IS_ERR(folio)) {
		/*
		 * before exiting, we should make sure ientry will be released
		 * if any error occur.
		 */
		f2fs_put_cache(ientry, true);
		return ERR_PTR(-ENOMEM);
	}

	set_new_dnode(&dn, inode, ientry, NULL, 0);
	err = f2fs_reserve_block(&dn, index);
	if (err) {
		f2fs_folio_put(folio, true);
		return ERR_PTR(err);
	}
	if (!ientry)
		f2fs_put_dnode(&dn);

	if (f2fs_ffs_test_blk_uptodate(folio, index))
		goto got_it;

	if (dn.data_blkaddr == NEW_ADDR) {
		size_t off = f2fs_folio_byte_offset(sbi, folio, index);

		folio_zero_segment(folio, off, off + F2FS_BLKSIZE(sbi));
		f2fs_ffs_mark_subrange_uptodate(folio, off, F2FS_BLKSIZE(sbi));
	} else {
		f2fs_folio_put(folio, true);

		/* if ientry exists, blkaddr should be NEW_ADDR */
		f2fs_bug_on(sbi, ientry);
		folio = f2fs_get_lock_data_folio(inode, index, true);
		if (IS_ERR(folio))
			return folio;
	}
got_it:
	if (new_i_size && i_size_read(inode) <
				F2FS_BLK_TO_BYTES(sbi, index + 1))
		f2fs_i_size_write(inode,
				F2FS_BLK_TO_BYTES(sbi, index + 1));
	return folio;
}

static int __allocate_data_block(struct dnode_of_data *dn, int seg_type)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(dn->inode);
	struct f2fs_summary sum;
	struct node_info ni;
	block_t old_blkaddr;
	blkcnt_t count = 1;
	int err;

	if (unlikely(is_inode_flag_set(dn->inode, FI_NO_ALLOC)))
		return -EPERM;

	err = f2fs_get_node_info(sbi, dn->nid, &ni, false);
	if (err)
		return err;

	dn->data_blkaddr = f2fs_data_blkaddr(dn);
	if (dn->data_blkaddr == NULL_ADDR) {
		err = inc_valid_block_count(sbi, dn->inode, &count, true, false);
		if (unlikely(err))
			return err;
	}

	set_summary(&sum, dn->nid, dn->ofs_in_node, ni.version);
	old_blkaddr = dn->data_blkaddr;
	err = f2fs_allocate_data_block(sbi, old_blkaddr,
				&dn->data_blkaddr, &sum, seg_type, NULL);
	if (err) {
		if (old_blkaddr == NULL_ADDR)
			dec_valid_block_count(sbi, dn->inode, count);
		return err;
	}

	if (GET_SEGNO(sbi, old_blkaddr) != NULL_SEGNO)
		f2fs_invalidate_internal_cache(sbi, old_blkaddr, 1);

	f2fs_update_data_blkaddr(dn, dn->data_blkaddr);
	return 0;
}

static void f2fs_map_lock(struct f2fs_sb_info *sbi,
				struct f2fs_lock_context *lc,
				int flag)
{
	if (flag == F2FS_GET_BLOCK_PRE_AIO)
		f2fs_down_read_trace(&sbi->node_change, lc);
	else
		f2fs_lock_op(sbi, lc);
}

static void f2fs_map_unlock(struct f2fs_sb_info *sbi,
				struct f2fs_lock_context *lc,
				int flag)
{
	if (flag == F2FS_GET_BLOCK_PRE_AIO)
		f2fs_up_read_trace(&sbi->node_change, lc);
	else
		f2fs_unlock_op(sbi, lc);
}

int f2fs_get_block_locked(struct dnode_of_data *dn, pgoff_t index)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(dn->inode);
	struct f2fs_lock_context lc;
	int err = 0;

	f2fs_map_lock(sbi, &lc, F2FS_GET_BLOCK_PRE_AIO);
	if (!f2fs_lookup_read_extent_cache_block(dn->inode, index,
						&dn->data_blkaddr))
		err = f2fs_reserve_block(dn, index);
	f2fs_map_unlock(sbi, &lc, F2FS_GET_BLOCK_PRE_AIO);

	return err;
}

static int f2fs_map_no_dnode(struct inode *inode,
		struct f2fs_map_blocks *map, struct dnode_of_data *dn,
		pgoff_t blkofs)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);

	/*
	 * There is one exceptional case that read_node_page() may return
	 * -ENOENT due to filesystem has been shutdown or cp_error, return
	 * -EIO in that case.
	 */
	if (map->m_may_create &&
	    (is_sbi_flag_set(sbi, SBI_IS_SHUTDOWN) || f2fs_cp_error(sbi)))
		return -EIO;

	if (map->m_next_blkofs)
		*map->m_next_blkofs = f2fs_get_next_block_offset(dn, blkofs);
	if (map->m_next_extent)
		*map->m_next_extent = f2fs_get_next_block_offset(dn, blkofs);
	return 0;
}

static bool f2fs_map_blocks_cached(struct inode *inode,
		struct f2fs_map_blocks *map, int flag)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	unsigned int maxblocks = map->m_len;
	pgoff_t pgoff = (pgoff_t)map->m_lblk;
	struct extent_info ei = {};

	if (!f2fs_lookup_read_extent_cache(inode, pgoff, &ei))
		return false;

	map->m_pblk = ei.blk + pgoff - ei.fofs;
	map->m_len = min((pgoff_t)maxblocks, ei.fofs + ei.len - pgoff);
	map->m_flags = F2FS_MAP_MAPPED;
	if (map->m_next_extent)
		*map->m_next_extent = pgoff + map->m_len;

	/* for hardware encryption, but to avoid potential issue in future */
	if (flag == F2FS_GET_BLOCK_DIO)
		f2fs_wait_on_block_writeback_range(inode,
					map->m_pblk, map->m_len);

	map->m_multidev_dio = f2fs_allow_multi_device_dio(sbi, flag);
	if (map->m_multidev_dio) {
		int bidx = f2fs_target_device_index(sbi, map->m_pblk);
		struct f2fs_dev_info *dev = &sbi->devs[bidx];

		map->m_bdev = dev->bdev;
		map->m_len = min(map->m_len, dev->end_blk + 1 - map->m_pblk);
		map->m_pblk -= dev->start_blk;
	} else {
		map->m_bdev = inode->i_sb->s_bdev;
	}
	return true;
}

static bool map_is_mergeable(struct f2fs_sb_info *sbi,
				struct f2fs_map_blocks *map,
				block_t blkaddr, int flag, int bidx,
				int ofs)
{
	if (map->m_multidev_dio && map->m_bdev != FDEV(bidx).bdev)
		return false;
	if (map->m_pblk != NEW_ADDR && blkaddr == (map->m_pblk + ofs))
		return true;
	if (map->m_pblk == NEW_ADDR && blkaddr == NEW_ADDR)
		return true;
	if (flag == F2FS_GET_BLOCK_PRE_DIO)
		return true;
	if (flag == F2FS_GET_BLOCK_DIO &&
		map->m_pblk == NULL_ADDR && blkaddr == NULL_ADDR)
		return true;
	return false;
}

/*
 * f2fs_map_blocks() tries to find or build mapping relationship which
 * maps continuous logical blocks to physical blocks, and return such
 * info via f2fs_map_blocks structure.
 */
int f2fs_map_blocks(struct inode *inode, struct f2fs_map_blocks *map, int flag)
{
	unsigned int maxblocks = map->m_len;
	struct dnode_of_data dn;
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct f2fs_lock_context lc;
	int mode = map->m_may_create ? ALLOC_NODE : LOOKUP_NODE;
	pgoff_t pgofs, end_offset, end;
	int err = 0, ofs = 1;
	unsigned int ofs_in_node, last_ofs_in_node;
	blkcnt_t prealloc;
	block_t blkaddr;
	unsigned int start_pgofs;
	int bidx = 0;
	bool is_hole;
	bool lfs_dio_write;

	if (!maxblocks)
		return 0;

	lfs_dio_write = (flag == F2FS_GET_BLOCK_DIO && f2fs_lfs_mode(sbi) &&
				map->m_may_create);

	if (!map->m_may_create && f2fs_map_blocks_cached(inode, map, flag)) {
		struct extent_info ei;

		/*
		 * 1. If map->m_multidev_dio is true, map->m_pblk cannot be
		 * waitted by f2fs_wait_on_block_writeback_range() and are not
		 * mergeable.
		 * 2. If pgofs hits the read extent cache, it means the mapping
		 * is already cached in the extent cache, but it is not
		 * mergeable, and there is no need to query the mapping again
		 * via f2fs_get_dnode_of_data().
		 */
		pgofs =	(pgoff_t)map->m_lblk + map->m_len;
		if (map->m_len == maxblocks ||
			map->m_multidev_dio ||
			f2fs_lookup_read_extent_cache(inode, pgofs, &ei))
			goto out;
		ofs = map->m_len;
		goto map_more;
	}

	map->m_bdev = inode->i_sb->s_bdev;
	map->m_multidev_dio =
		f2fs_allow_multi_device_dio(F2FS_I_SB(inode), flag);

	map->m_len = 0;
	map->m_flags = 0;

	/* it only supports block size == page size */
	pgofs =	(pgoff_t)map->m_lblk;
map_more:
	end = (pgoff_t)map->m_lblk + maxblocks;

	if (flag == F2FS_GET_BLOCK_PRECACHE)
		mode = LOOKUP_NODE_RA;

next_dnode:
	if (map->m_may_create) {
		if (f2fs_lfs_mode(sbi))
			f2fs_balance_fs(sbi, true);
		f2fs_map_lock(sbi, &lc, flag);
	}

	/* When reading holes, we need its node page */
	set_new_dnode(&dn, inode, NULL, NULL, 0);
	err = f2fs_get_dnode_of_data(&dn, pgofs, mode);
	if (err) {
		if (flag == F2FS_GET_BLOCK_BMAP)
			map->m_pblk = 0;
		if (err == -ENOENT)
			err = f2fs_map_no_dnode(inode, map, &dn, pgofs);
		goto unlock_out;
	}

	start_pgofs = pgofs;
	prealloc = 0;
	last_ofs_in_node = ofs_in_node = dn.ofs_in_node;
	end_offset = ADDRS_PER_PAGE(dn.node_entry, inode);

next_block:
	blkaddr = f2fs_data_blkaddr(&dn);
	is_hole = !__is_valid_data_blkaddr(blkaddr);
	if (!is_hole &&
	    !f2fs_is_valid_blkaddr(sbi, blkaddr, DATA_GENERIC_ENHANCE)) {
		err = -EFSCORRUPTED;
		goto sync_out;
	}

	/* use out-place-update for direct IO under LFS mode */
	if (map->m_may_create && (is_hole ||
		(flag == F2FS_GET_BLOCK_DIO && f2fs_lfs_mode(sbi) &&
		!f2fs_is_pinned_file(inode) && map->m_last_pblk != blkaddr))) {
		if (unlikely(f2fs_cp_error(sbi))) {
			err = -EIO;
			goto sync_out;
		}

		switch (flag) {
		case F2FS_GET_BLOCK_PRE_AIO:
			if (blkaddr == NULL_ADDR) {
				prealloc++;
				last_ofs_in_node = dn.ofs_in_node;
			}
			break;
		case F2FS_GET_BLOCK_PRE_DIO:
		case F2FS_GET_BLOCK_DIO:
			err = __allocate_data_block(&dn, map->m_seg_type);
			if (err)
				goto sync_out;
			if (flag == F2FS_GET_BLOCK_PRE_DIO)
				file_need_truncate(inode);
			set_inode_flag(inode, FI_APPEND_WRITE);
			break;
		default:
			WARN_ON_ONCE(1);
			err = -EIO;
			goto sync_out;
		}

		blkaddr = dn.data_blkaddr;
		if (is_hole)
			map->m_flags |= F2FS_MAP_NEW;
	} else if (is_hole) {
		if (f2fs_compressed_file(inode) &&
		    f2fs_sanity_check_cluster(&dn)) {
			err = -EFSCORRUPTED;
			f2fs_handle_error(sbi,
					ERROR_CORRUPTED_CLUSTER);
			fserror_report_file_metadata(inode, err, GFP_NOFS);
			goto sync_out;
		}

		switch (flag) {
		case F2FS_GET_BLOCK_PRECACHE:
			goto sync_out;
		case F2FS_GET_BLOCK_BMAP:
			map->m_pblk = 0;
			goto sync_out;
		case F2FS_GET_BLOCK_FIEMAP:
			if (blkaddr == NULL_ADDR) {
				if (map->m_next_blkofs)
					*map->m_next_blkofs = pgofs + 1;
				goto sync_out;
			}
			break;
		case F2FS_GET_BLOCK_DIO:
			if (map->m_next_blkofs)
				*map->m_next_blkofs = pgofs + 1;
			break;
		default:
			/* for defragment case */
			if (map->m_next_blkofs)
				*map->m_next_blkofs = pgofs + 1;
			goto sync_out;
		}
	}

	if (flag == F2FS_GET_BLOCK_PRE_AIO)
		goto skip;

	if (map->m_multidev_dio)
		bidx = f2fs_target_device_index(sbi, blkaddr);

	if (map->m_len == 0) {
		/* reserved delalloc block should be mapped for fiemap. */
		if (blkaddr == NEW_ADDR)
			map->m_flags |= F2FS_MAP_DELALLOC;
		/* DIO READ and hole case, should not map the blocks. */
		if (!(flag == F2FS_GET_BLOCK_DIO && is_hole && !map->m_may_create))
			map->m_flags |= F2FS_MAP_MAPPED;

		map->m_pblk = blkaddr;
		map->m_len = 1;

		if (map->m_multidev_dio)
			map->m_bdev = FDEV(bidx).bdev;

		if (lfs_dio_write)
			map->m_last_pblk = NULL_ADDR;
	} else if (map_is_mergeable(sbi, map, blkaddr, flag, bidx, ofs)) {
		ofs++;
		map->m_len++;
	} else {
		if (lfs_dio_write && !f2fs_is_pinned_file(inode))
			map->m_last_pblk = blkaddr;
		goto sync_out;
	}

skip:
	dn.ofs_in_node++;
	pgofs++;

	/* preallocate blocks in batch for one dnode page */
	if (flag == F2FS_GET_BLOCK_PRE_AIO &&
			(pgofs == end || dn.ofs_in_node == end_offset)) {

		dn.ofs_in_node = ofs_in_node;
		err = f2fs_reserve_new_blocks(&dn, prealloc);
		if (err)
			goto sync_out;

		map->m_len += dn.ofs_in_node - ofs_in_node;
		if (prealloc && dn.ofs_in_node != last_ofs_in_node + 1) {
			err = -ENOSPC;
			goto sync_out;
		}
		dn.ofs_in_node = end_offset;
	}

	if (pgofs >= end)
		goto sync_out;
	else if (dn.ofs_in_node < end_offset)
		goto next_block;

	if (flag == F2FS_GET_BLOCK_PRECACHE) {
		if (map->m_flags & F2FS_MAP_MAPPED) {
			unsigned int ofs = start_pgofs - map->m_lblk;

			f2fs_update_read_extent_cache_range(&dn,
				start_pgofs, map->m_pblk + ofs,
				map->m_len - ofs);
		}
	}

	f2fs_put_dnode(&dn);

	if (map->m_may_create) {
		f2fs_map_unlock(sbi, &lc, flag);
		f2fs_balance_fs(sbi, dn.node_changed);
	}
	goto next_dnode;

sync_out:

	if (flag == F2FS_GET_BLOCK_DIO && map->m_flags & F2FS_MAP_MAPPED) {
		/*
		 * for hardware encryption, but to avoid potential issue
		 * in future
		 */
		f2fs_wait_on_block_writeback_range(inode,
						map->m_pblk, map->m_len);

		if (map->m_multidev_dio) {
			block_t blk_addr = map->m_pblk;

			bidx = f2fs_target_device_index(sbi, map->m_pblk);

			map->m_bdev = FDEV(bidx).bdev;
			map->m_pblk -= FDEV(bidx).start_blk;

			if (map->m_may_create)
				f2fs_update_device_state(sbi, inode->i_ino,
							blk_addr, map->m_len);

			f2fs_bug_on(sbi, blk_addr + map->m_len >
						FDEV(bidx).end_blk + 1);
		}
	}

	if (flag == F2FS_GET_BLOCK_PRECACHE) {
		if (map->m_flags & F2FS_MAP_MAPPED) {
			unsigned int ofs = start_pgofs - map->m_lblk;

			if (map->m_len > ofs)
				f2fs_update_read_extent_cache_range(&dn,
					start_pgofs, map->m_pblk + ofs,
					map->m_len - ofs);
		}
		if (map->m_next_extent)
			*map->m_next_extent = is_hole ? pgofs + 1 : pgofs;
	}
	f2fs_put_dnode(&dn);
unlock_out:
	if (map->m_may_create) {
		f2fs_map_unlock(sbi, &lc, flag);
		f2fs_balance_fs(sbi, dn.node_changed);
	}
out:
	trace_f2fs_map_blocks(inode, map, flag, err);
	return err;
}

static bool __f2fs_overwrite_io(struct inode *inode, loff_t pos, size_t len,
				bool check_first)
{
	struct f2fs_map_blocks map;
	block_t last_lblk;
	int err;

	if (pos + len > i_size_read(inode))
		return false;

	map.m_lblk = F2FS_BYTES_TO_BLK(F2FS_I_SB(inode), pos);
	map.m_next_blkofs = NULL;
	map.m_next_extent = NULL;
	map.m_seg_type = NO_CHECK_TYPE;
	map.m_may_create = false;
	last_lblk = F2FS_BLK_ALIGN(F2FS_I_SB(inode), pos + len);

	while (map.m_lblk < last_lblk) {
		map.m_len = last_lblk - map.m_lblk;
		err = f2fs_map_blocks(inode, &map, F2FS_GET_BLOCK_DEFAULT);
		if (err || map.m_len == 0)
			return false;
		map.m_lblk += map.m_len;
		if (check_first)
			break;
	}
	return true;
}

bool f2fs_overwrite_io(struct inode *inode, loff_t pos, size_t len)
{
	return __f2fs_overwrite_io(inode, pos, len, false);
}

static int f2fs_xattr_fiemap(struct inode *inode,
				struct fiemap_extent_info *fieinfo)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct node_info ni;
	__u64 phys = 0, len;
	__u32 flags;
	nid_t xnid = F2FS_I(inode)->i_xattr_nid;
	int err = 0;

	if (f2fs_has_inline_xattr(inode)) {
		int offset;
		struct f2fs_cached_block *entry =
				f2fs_grab_node_cache(sbi, inode->i_ino);

		if (IS_ERR(entry))
			return PTR_ERR(entry);

		err = f2fs_get_node_info(sbi, inode->i_ino, &ni, false);
		if (err) {
			f2fs_put_cache(entry, true);
			return err;
		}

		phys = F2FS_BLK_TO_BYTES(sbi, ni.blk_addr);
		offset = offsetof(struct f2fs_inode, i_addr) +
					sizeof(__le32) * (DEF_ADDRS_PER_INODE(sbi) -
					get_inline_xattr_addrs(inode));

		phys += offset;
		len = inline_xattr_size(inode);

		f2fs_put_cache(entry, true);

		flags = FIEMAP_EXTENT_DATA_INLINE | FIEMAP_EXTENT_NOT_ALIGNED;

		if (!xnid)
			flags |= FIEMAP_EXTENT_LAST;

		err = fiemap_fill_next_extent(fieinfo, 0, phys, len, flags);
		trace_f2fs_fiemap(inode, 0, phys, len, flags, err);
		if (err)
			return err;
	}

	if (xnid) {
		struct f2fs_cached_block *entry =
				f2fs_grab_node_cache(sbi, xnid);

		if (IS_ERR(entry))
			return PTR_ERR(entry);

		err = f2fs_get_node_info(sbi, xnid, &ni, false);
		if (err) {
			f2fs_put_cache(entry, true);
			return err;
		}

		phys = F2FS_BLK_TO_BYTES(sbi, ni.blk_addr);
		len = inode->i_sb->s_blocksize;

		f2fs_put_cache(entry, true);

		flags = FIEMAP_EXTENT_LAST;
	}

	if (phys) {
		err = fiemap_fill_next_extent(fieinfo, 0, phys, len, flags);
		trace_f2fs_fiemap(inode, 0, phys, len, flags, err);
	}

	return (err < 0 ? err : 0);
}

int f2fs_fiemap(struct inode *inode, struct fiemap_extent_info *fieinfo,
		u64 start, u64 len)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct f2fs_map_blocks map;
	sector_t start_blk, last_blk, blk_len, max_len;
	pgoff_t next_blkofs;
	u64 logical = 0, phys = 0, size = 0;
	u32 flags = 0;
	int ret = 0;
	bool compr_cluster = false, compr_appended;
	unsigned int cluster_size = F2FS_I(inode)->i_cluster_size;
	unsigned int count_in_cluster = 0;
	loff_t maxbytes;

	if (fieinfo->fi_flags & FIEMAP_FLAG_CACHE) {
		ret = f2fs_precache_extents(inode);
		if (ret)
			return ret;
	}

	ret = fiemap_prep(inode, fieinfo, start, &len, FIEMAP_FLAG_XATTR);
	if (ret)
		return ret;

	inode_lock_shared(inode);

	maxbytes = F2FS_BLK_TO_BYTES(sbi, max_file_blocks(sbi, inode));
	if (start > maxbytes) {
		ret = -EFBIG;
		goto out;
	}

	if (len > maxbytes || (maxbytes - len) < start)
		len = maxbytes - start;

	if (fieinfo->fi_flags & FIEMAP_FLAG_XATTR) {
		ret = f2fs_xattr_fiemap(inode, fieinfo);
		goto out;
	}

	if (f2fs_has_inline_data(inode) || f2fs_has_inline_dentry(inode)) {
		ret = f2fs_inline_data_fiemap(inode, fieinfo, start, len);
		if (ret != -EAGAIN)
			goto out;
	}

	start_blk = F2FS_BYTES_TO_BLK(sbi, start);
	last_blk = F2FS_BYTES_TO_BLK(sbi, start + len - 1);
	blk_len = last_blk - start_blk + 1;
	max_len = F2FS_BYTES_TO_BLK(sbi, maxbytes) - start_blk;

next:
	memset(&map, 0, sizeof(map));
	map.m_lblk = start_blk;
	map.m_len = blk_len;
	map.m_next_blkofs = &next_blkofs;
	map.m_seg_type = NO_CHECK_TYPE;

	if (compr_cluster) {
		map.m_lblk += 1;
		map.m_len = cluster_size - count_in_cluster;
	}

	ret = f2fs_map_blocks(inode, &map, F2FS_GET_BLOCK_FIEMAP);
	if (ret)
		goto out;

	/* HOLE */
	if (!compr_cluster && !(map.m_flags & F2FS_MAP_FLAGS)) {
		start_blk = next_blkofs;

		if (F2FS_BLK_TO_BYTES(sbi, start_blk) < maxbytes)
			goto prep_next;

		flags |= FIEMAP_EXTENT_LAST;
	}

	/*
	 * current extent may cross boundary of inquiry, increase len to
	 * requery.
	 */
	if (!compr_cluster && (map.m_flags & F2FS_MAP_MAPPED) &&
				map.m_lblk + map.m_len - 1 == last_blk &&
				blk_len != max_len) {
		blk_len = max_len;
		goto next;
	}

	compr_appended = false;
	/* In a case of compressed cluster, append this to the last extent */
	if (compr_cluster && ((map.m_flags & F2FS_MAP_DELALLOC) ||
			!(map.m_flags & F2FS_MAP_FLAGS))) {
		compr_appended = true;
		goto skip_fill;
	}

	if (size) {
		flags |= FIEMAP_EXTENT_MERGED;
		if (IS_ENCRYPTED(inode))
			flags |= FIEMAP_EXTENT_DATA_ENCRYPTED;

		ret = fiemap_fill_next_extent(fieinfo, logical,
				phys, size, flags);
		trace_f2fs_fiemap(inode, logical, phys, size, flags, ret);
		if (ret)
			goto out;
		size = 0;
	}

	if (start_blk > last_blk)
		goto out;

skip_fill:
	if (map.m_pblk == COMPRESS_ADDR) {
		compr_cluster = true;
		count_in_cluster = 1;
	} else if (compr_appended) {
		unsigned int appended_blks = cluster_size -
						count_in_cluster + 1;
		size += F2FS_BLK_TO_BYTES(sbi, appended_blks);
		start_blk += appended_blks;
		compr_cluster = false;
	} else {
		logical = F2FS_BLK_TO_BYTES(sbi, start_blk);
		phys = __is_valid_data_blkaddr(map.m_pblk) ?
			F2FS_BLK_TO_BYTES(sbi, map.m_pblk) : 0;
		size = F2FS_BLK_TO_BYTES(sbi, map.m_len);
		flags = 0;

		if (compr_cluster) {
			flags = FIEMAP_EXTENT_ENCODED;
			count_in_cluster += map.m_len;
			if (count_in_cluster == cluster_size) {
				compr_cluster = false;
				size += F2FS_BLKSIZE(sbi);
			}
		} else if (map.m_flags & F2FS_MAP_DELALLOC) {
			flags = FIEMAP_EXTENT_UNWRITTEN;
		}

		start_blk += F2FS_BYTES_TO_BLK(sbi, size);
	}

prep_next:
	cond_resched();
	if (fatal_signal_pending(current))
		ret = -EINTR;
	else
		goto next;
out:
	if (ret == 1)
		ret = 0;

	inode_unlock_shared(inode);
	return ret;
}

static inline loff_t f2fs_readpage_limit(struct inode *inode)
{
	/*
	 * The verity metadata is past i_size. GC can read it while verity is
	 * being enabled, so do not zero it.
	 */
	if (IS_ENABLED(CONFIG_FS_VERITY) &&
	    (IS_VERITY(inode) || f2fs_verity_in_progress(inode)))
		return F2FS_BLK_TO_BYTES(F2FS_I_SB(inode),
				max_file_blocks(F2FS_I_SB(inode), inode));

	return i_size_read(inode);
}

static inline blk_opf_t f2fs_ra_op_flags(struct readahead_control *rac)
{
	return rac ? REQ_RAHEAD : 0;
}

static int f2fs_read_single_page(struct inode *inode, struct fsverity_info *vi,
				 struct folio *folio, unsigned int nr_pages,
				 struct f2fs_map_blocks *map,
				 struct bio **bio_ret,
				 sector_t *last_block_in_bio,
				 struct readahead_control *rac)
{
	struct bio *bio = *bio_ret;
	const unsigned int blocksize = F2FS_BLKSIZE(F2FS_I_SB(inode));
	sector_t block_in_file;
	sector_t last_block;
	sector_t last_block_in_file;
	sector_t block_nr;
	pgoff_t index = folio->index;
	int ret = 0;

	block_in_file = (sector_t)index;
	last_block = block_in_file + nr_pages;
	last_block_in_file = F2FS_BYTES_TO_BLK(F2FS_I_SB(inode),
				f2fs_readpage_limit(inode) +
							blocksize - 1);
	if (last_block > last_block_in_file)
		last_block = last_block_in_file;

	/* just zeroing out page which is beyond EOF */
	if (block_in_file >= last_block)
		goto zero_out;
	/*
	 * Map blocks using the previous result first.
	 */
	if (map->m_flags & F2FS_MAP_MAPPED) {
		if (block_in_file > map->m_lblk &&
			block_in_file < (map->m_lblk + map->m_len))
			goto got_it;
	} else if (block_in_file < *map->m_next_blkofs) {
		goto got_it;
	}

	/*
	 * Then do more f2fs_map_blocks() calls until we are
	 * done with this page.
	 */
	map->m_lblk = block_in_file;
	map->m_len = last_block - block_in_file;

	ret = f2fs_map_blocks(inode, map, F2FS_GET_BLOCK_DEFAULT);
	if (ret)
		goto out;
got_it:
	if ((map->m_flags & F2FS_MAP_MAPPED)) {
		block_nr = map->m_pblk + block_in_file - map->m_lblk;

		if (!f2fs_is_valid_blkaddr(F2FS_I_SB(inode), block_nr,
						DATA_GENERIC_ENHANCE_READ)) {
			ret = -EFSCORRUPTED;
			goto out;
		}
	} else {
zero_out:
		folio_zero_segment(folio, 0, folio_size(folio));
		if (vi && !fsverity_verify_folio(vi, folio)) {
			ret = -EIO;
			goto out;
		}
		if (!folio_test_uptodate(folio))
			folio_mark_uptodate(folio);
		folio_unlock(folio);
		goto out;
	}

	/*
	 * This page will go to BIO.  Do we need to send this
	 * BIO off first?
	 */
	if (bio && (!page_is_mergeable(F2FS_I_SB(inode), bio,
				       *last_block_in_bio, block_nr) ||
		    !f2fs_crypt_mergeable_bio(bio, inode, index, NULL))) {
submit_and_realloc:
		f2fs_submit_read_bio(F2FS_I_SB(inode), bio, DATA);
		bio = NULL;
	}
	if (bio == NULL)
		bio = f2fs_grab_read_bio(inode, vi, block_nr, nr_pages,
					 f2fs_ra_op_flags(rac), index, false);

	/*
	 * If the page is under writeback, we need to wait for
	 * its completion to see the correct decrypted data.
	 */
	f2fs_wait_on_block_writeback(inode, block_nr);

	if (!bio_add_folio(bio, folio, blocksize, 0))
		goto submit_and_realloc;

	inc_cache_count(F2FS_I_SB(inode), F2FS_RD_DATA);
	f2fs_update_iostat(F2FS_I_SB(inode), NULL, FS_DATA_READ_IO,
					F2FS_BLKSIZE(F2FS_I_SB(inode)));
	*last_block_in_bio = block_nr;
out:
	*bio_ret = bio;
	return ret;
}

#ifdef CONFIG_F2FS_FS_COMPRESSION
int f2fs_read_multi_pages(struct compress_ctx *cc, struct bio **bio_ret,
				unsigned int nr_blocks, sector_t *last_block_in_bio,
				struct readahead_control *rac, bool for_write)
{
	struct dnode_of_data dn;
	struct inode *inode = cc->inode;
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct bio *bio = *bio_ret;
	unsigned int start_idx = cc->cluster_idx << cc->log_cluster_size;
	unsigned int nr_rfolios = cc->cluster_size >> F2FS_LOG_BLKS_PER_PAGE(sbi);
	sector_t last_block_in_file;
	const unsigned int blocksize = F2FS_BLKSIZE(sbi);
	struct decompress_io_ctx *dic = NULL;
	struct extent_info ei = {};
	bool from_dnode = true;
	int i;
	int ret = 0;

	if (unlikely(f2fs_cp_error(sbi))) {
		ret = -EIO;
		from_dnode = false;
		goto out_put_dnode;
	}

	f2fs_bug_on(sbi, f2fs_cluster_is_empty(cc));

	last_block_in_file = F2FS_BYTES_TO_BLK(sbi,
				f2fs_readpage_limit(inode) +
							blocksize - 1);

	/* get rid of pages beyond EOF */
	for (i = 0; i < nr_rfolios; i++) {
		struct page *page = cc->rpages[i];
		struct folio *folio;

		if (!page)
			continue;

		folio = page_folio(page);
		if ((sector_t)f2fs_folio_lblk(sbi, folio) >= last_block_in_file) {
			folio_zero_segment(folio, 0, folio_size(folio));
			f2fs_ffs_mark_subrange_uptodate(folio, 0, folio_size(folio));
		} else if (!folio_test_uptodate(folio)) {
			continue;
		}
		folio_unlock(folio);
		if (for_write)
			folio_put(folio);
		cc->rpages[i] = NULL;
		cc->nr_rpages--;
	}

	/* we are done since all pages are beyond EOF */
	if (f2fs_cluster_is_empty(cc))
		goto out;

	if (f2fs_lookup_read_extent_cache(inode, start_idx, &ei))
		from_dnode = false;

	if (!from_dnode)
		goto skip_reading_dnode;

	set_new_dnode(&dn, inode, NULL, NULL, 0);
	ret = f2fs_get_dnode_of_data(&dn, start_idx, LOOKUP_NODE);
	if (ret)
		goto out;

	f2fs_bug_on(sbi, dn.data_blkaddr != COMPRESS_ADDR);

skip_reading_dnode:
	for (i = 1; i < cc->cluster_size; i++) {
		block_t blkaddr;

		blkaddr = from_dnode ? data_blkaddr(dn.inode, dn.node_entry,
					dn.ofs_in_node + i) :
					ei.blk + i - 1;

		if (!__is_valid_data_blkaddr(blkaddr))
			break;

		if (!f2fs_is_valid_blkaddr(sbi, blkaddr, DATA_GENERIC)) {
			ret = -EFAULT;
			goto out_put_dnode;
		}
		cc->valid_nr_cblocks++;

		if (!from_dnode && i >= ei.c_len)
			break;
	}

	/* nothing to decompress */
	if (cc->valid_nr_cblocks == 0) {
		ret = 0;
		goto out_put_dnode;
	}

	dic = f2fs_alloc_dic(cc);
	if (IS_ERR(dic)) {
		ret = PTR_ERR(dic);
		goto out_put_dnode;
	}

	for (i = 0; i < cc->valid_nr_cblocks; i++) {
		unsigned int blk_idx = f2fs_has_subpage_blocks(sbi) ? (1 + i) : i;
		unsigned int c_folio_idx = blk_idx >> F2FS_LOG_BLKS_PER_PAGE(sbi);
		unsigned int c_folio_ofs = blk_idx % F2FS_BLKS_PER_PAGE(sbi);
		struct folio *folio = page_folio(dic->cpages[c_folio_idx]);
		size_t offset = c_folio_ofs * blocksize;
		block_t blkaddr;
		struct bio_post_read_ctx *ctx;

		blkaddr = from_dnode ? data_blkaddr(dn.inode, dn.node_entry,
					dn.ofs_in_node + i + 1) :
					ei.blk + i;

		f2fs_wait_on_block_writeback(inode, blkaddr);

		if (f2fs_load_compressed_block(sbi, folio, offset, blkaddr)) {
			if (atomic_dec_and_test(&dic->remaining_blocks)) {
				f2fs_decompress_cluster(dic, true);
				break;
			}
			continue;
		}

		if (bio && (!page_is_mergeable(sbi, bio,
					*last_block_in_bio, blkaddr) ||
		    !f2fs_crypt_mergeable_bio(bio, inode, start_idx + 1 + i, NULL))) {
submit_and_realloc:
			f2fs_submit_read_bio(sbi, bio, DATA);
			bio = NULL;
		}

		if (!bio)
			bio = f2fs_grab_read_bio(inode, cc->vi, blkaddr,
						 nr_blocks - i,
						 f2fs_ra_op_flags(rac),
						 start_idx + 1 + i, for_write);

		if (!bio_add_folio(bio, folio, blocksize, offset))
			goto submit_and_realloc;

		ctx = get_post_read_ctx(bio);
		ctx->enabled_steps |= STEP_DECOMPRESS;
		refcount_inc(&dic->refcnt);

		inc_cache_count(sbi, F2FS_RD_DATA);
		f2fs_update_iostat(sbi, inode, FS_DATA_READ_IO,
				   F2FS_BLKSIZE(sbi));
		*last_block_in_bio = blkaddr;
	}

	if (from_dnode)
		f2fs_put_dnode(&dn);

	*bio_ret = bio;
	return 0;

out_put_dnode:
	if (from_dnode)
		f2fs_put_dnode(&dn);
out:
	for (i = 0; i < nr_rfolios; i++) {
		if (cc->rpages[i]) {
			ClearPageUptodate(cc->rpages[i]);
			unlock_page(cc->rpages[i]);
		}
	}
	*bio_ret = bio;
	return ret;
}
#endif

/* The blocks of @folio which can be dirty, i.e. the ones within EOF. */
static unsigned int f2fs_folio_valid_blocks(struct inode *inode,
					    struct folio *folio)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	unsigned int nr_blocks = f2fs_blocks_per_folio(sbi, folio);
	pgoff_t last_lblk = F2FS_BLK_ALIGN(sbi, i_size_read(inode));
	pgoff_t first_lblk = f2fs_folio_lblk(sbi, folio);

	if (first_lblk < last_lblk)
		return min_t(pgoff_t, nr_blocks, last_lblk - first_lblk);
	if (f2fs_verity_in_progress(inode))
		return nr_blocks;
	return 0;
}

struct f2fs_folio_state *f2fs_ffs_find_or_alloc(struct folio *folio)
{
	struct f2fs_sb_info *sbi = F2FS_F_SB(folio);
	struct f2fs_folio_state *ffs = folio->private;
	unsigned int nr_blocks;
	unsigned long private_flags;
	int dirty_blocks = 0;

	if (f2fs_folio_has_ffs(folio))
		return ffs;

	/* Carry over the page private flags kept in folio->private. */
	private_flags = f2fs_folio_get_private_flags(folio);

	nr_blocks = f2fs_blocks_per_folio(sbi, folio);
	ffs = kzalloc(struct_size(ffs, state, BITS_TO_LONGS(2 * nr_blocks)),
			GFP_NOIO | __GFP_NOFAIL);

	ffs->magic = F2FS_FOLIO_STATE_MAGIC;
	spin_lock_init(&ffs->state_lock);
	ffs->private_flags = private_flags;
	if (folio_test_uptodate(folio))
		bitmap_set(ffs->state, 0, nr_blocks);
	if (folio_test_dirty(folio)) {
		unsigned int valid_blocks = f2fs_folio_valid_blocks(
						folio->mapping->host, folio);

		if (valid_blocks)
			bitmap_set(ffs->state, nr_blocks, valid_blocks);
		/*
		 * A folio dirtied without a folio state was accounted as a
		 * whole. Its dirty bits are accounted from now on.
		 */
		dirty_blocks = (int)valid_blocks - (int)nr_blocks;
	}

	folio_detach_private(folio);
	folio_attach_private(folio, ffs);
	if (dirty_blocks)
		f2fs_account_dirty_blocks(folio->mapping->host, dirty_blocks);
	return ffs;
}

static void ffs_detach_free(struct folio *folio)
{
	struct f2fs_folio_state *ffs;
	unsigned int nr_blocks;

	if (!f2fs_folio_has_ffs(folio)) {
		folio_detach_private(folio);
		return;
	}

	ffs = folio_detach_private(folio);
	if (!ffs)
		return;

	WARN_ON_ONCE(ffs->read_blocks_pending != 0);
	WARN_ON_ONCE(atomic_read(&ffs->write_blocks_pending));
	/* The dirty blocks must have been cleaned and unaccounted. */
	nr_blocks = f2fs_blocks_per_folio(F2FS_F_SB(folio), folio);
	WARN_ON_ONCE(find_next_bit(ffs->state, 2 * nr_blocks, nr_blocks) <
							2 * nr_blocks);
	ffs->magic = 0;
	kfree(ffs);
}

bool f2fs_ffs_test_blk_uptodate(const struct folio *folio, pgoff_t index)
{
	struct f2fs_sb_info *sbi = F2FS_M_SB(folio->mapping);
	struct f2fs_folio_state *ffs;
	pgoff_t offset;

	if (folio_test_uptodate(folio))
		return true;

	if (!f2fs_folio_has_ffs(folio))
		return false;

	ffs = folio->private;
	offset = f2fs_folio_blk_offset(sbi, folio, index);
	if (WARN_ON_ONCE(offset >= f2fs_blocks_per_folio(sbi, folio)))
		return false;

	if (test_bit(offset, ffs->state)) {
		/* Order the bit test before reading the block data */
		smp_rmb();
		return true;
	}
	return false;
}

void f2fs_ffs_mark_subrange_uptodate(struct folio *folio, size_t offset,
				       size_t len)
{
	struct f2fs_sb_info *sbi = F2FS_F_SB(folio);
	struct f2fs_folio_state *ffs;
	unsigned long flags;
	bool mark_uptodate = false;

	f2fs_bug_on(F2FS_F_SB(folio), offset + len > folio_size(folio));

	if (!f2fs_is_multiblock_folio(sbi, folio)) {
		folio_mark_uptodate(folio);
		return;
	}

	/*
	 * Without f2fs_folio_state, the folio uptodate flag covers every block,
	 * so marking the whole folio needs no allocation. This keeps bio
	 * completion paths such as decompression free of allocation.
	 */
	if (!f2fs_folio_has_ffs(folio) && !offset && len >= folio_size(folio)) {
		folio_mark_uptodate(folio);
		return;
	}

	ffs = f2fs_ffs_find_or_alloc(folio);
	spin_lock_irqsave(&ffs->state_lock, flags);
	mark_uptodate = __ffs_mark_subrange_uptodate(folio, ffs, offset, len) &&
			!ffs->read_blocks_pending;
	spin_unlock_irqrestore(&ffs->state_lock, flags);
	if (mark_uptodate)
		folio_mark_uptodate(folio);
}

static void f2fs_clear_truncated_page_state(struct folio *folio, pgoff_t i)
{
	struct f2fs_sb_info *sbi = F2FS_F_SB(folio);

	if (f2fs_is_multiblock_folio(sbi, folio)) {
		f2fs_ffs_clear_subrange_uptodate(folio,
				F2FS_BLK_TO_BYTES(sbi, i), F2FS_BLKSIZE(sbi));
	} else {
		folio_clear_uptodate(folio);
		folio_clear_f2fs_gcing(folio);
	}
}

bool f2fs_ffs_test_blk_dirty(const struct folio *folio, pgoff_t index)
{
	struct f2fs_sb_info *sbi = F2FS_M_SB(folio->mapping);
	struct f2fs_folio_state *ffs;
	unsigned int nr_blocks;
	pgoff_t offset;

	if (!f2fs_folio_has_ffs(folio))
		return folio_test_dirty(folio);

	ffs = folio->private;
	nr_blocks = f2fs_blocks_per_folio(sbi, folio);
	offset = f2fs_folio_blk_offset(sbi, folio, index);
	if (WARN_ON_ONCE(offset >= nr_blocks))
		return false;

	return test_bit(nr_blocks + offset, ffs->state);
}

/*
 * Mark the given range dirty for writeback.
 *
 * Callers must guarantee that the corresponding subpages are already
 * uptodate: a dirty subpage always holds the latest data, whose
 * on-disk copy may be stale.
 */
void f2fs_ffs_mark_subrange_dirty(struct folio *folio,
				    size_t offset, size_t len)
{
	struct f2fs_sb_info *sbi = F2FS_F_SB(folio);
	struct f2fs_folio_state *ffs;
	unsigned int nr_blocks;
	unsigned int start, end, before, set;
	unsigned long flags;

	f2fs_bug_on(F2FS_F_SB(folio), offset + len > folio_size(folio));

	if (!f2fs_is_multiblock_folio(sbi, folio))
		return;

	ffs = f2fs_ffs_find_or_alloc(folio);
	nr_blocks = f2fs_blocks_per_folio(sbi, folio);
	start = F2FS_BYTES_TO_BLK(sbi, offset);
	end = min_t(unsigned int, F2FS_BLK_ALIGN(sbi, offset + len), nr_blocks);

	spin_lock_irqsave(&ffs->state_lock, flags);
	before = bitmap_weight(ffs->state, 2 * nr_blocks);
	bitmap_set(ffs->state, start + nr_blocks, end - start);
	set = bitmap_weight(ffs->state, 2 * nr_blocks) - before;
	spin_unlock_irqrestore(&ffs->state_lock, flags);

	/* Outside ffs->state_lock, which the I/O completion takes. */
	if (set)
		f2fs_account_dirty_blocks(folio->mapping->host, set);
}

void f2fs_ffs_clear_subrange_uptodate(struct folio *folio,
					     size_t offset, size_t len)
{
	struct f2fs_sb_info *sbi = F2FS_F_SB(folio);
	struct f2fs_folio_state *ffs;
	unsigned int nr_blocks, start, end;
	unsigned long flags;

	f2fs_bug_on(sbi, offset + len > folio_size(folio));

	if (!f2fs_folio_has_ffs(folio)) {
		if (!folio_test_uptodate(folio))
			return;
		/* Without ffs, clearing the whole folio needs no allocation. */
		if (!offset && len >= folio_size(folio)) {
			folio_clear_uptodate(folio);
			return;
		}
	}

	ffs = f2fs_ffs_find_or_alloc(folio);
	nr_blocks = f2fs_blocks_per_folio(sbi, folio);
	start = F2FS_BYTES_TO_BLK(sbi, offset);
	end = min_t(unsigned int, F2FS_BLK_ALIGN(sbi, offset + len), nr_blocks);

	spin_lock_irqsave(&ffs->state_lock, flags);
	bitmap_clear(ffs->state, start, end - start);
	spin_unlock_irqrestore(&ffs->state_lock, flags);
	if (folio_test_uptodate(folio))
		folio_clear_uptodate(folio);
}

static bool __ffs_clear_subrange_dirty(struct folio *folio,
			struct f2fs_folio_state *ffs, size_t offset, size_t len,
			unsigned int *cleared)
{
	struct f2fs_sb_info *sbi = F2FS_F_SB(folio);
	unsigned int nr_blocks = f2fs_blocks_per_folio(sbi, folio);
	unsigned int start, end, before;

	start = F2FS_BYTES_TO_BLK(sbi, offset);
	end = min_t(unsigned int, F2FS_BLK_ALIGN(sbi, offset + len), nr_blocks);

	before = bitmap_weight(ffs->state, 2 * nr_blocks);
	bitmap_clear(ffs->state, nr_blocks + start, end - start);
	*cleared = before - bitmap_weight(ffs->state, 2 * nr_blocks);
	return find_next_bit(ffs->state, 2 * nr_blocks, nr_blocks) <
			2 * nr_blocks;
}

/**
 * f2fs_ffs_clear_subrange_dirty_and_test - clear dirty bits and test remaining
 * @folio: the large folio
 * @offset: start byte offset within the folio
 * @len: byte length of the subrange
 *
 * Clear the dirty bits of the 4K subpages covered by [offset, offset + len),
 * and return whether the folio still has any dirty subpage left.
 */
bool f2fs_ffs_clear_subrange_dirty_and_test(struct folio *folio, size_t offset,
					    size_t len)
{
	struct f2fs_folio_state *ffs;
	unsigned long flags;
	unsigned int cleared = 0;
	bool dirty;

	if (!f2fs_folio_has_ffs(folio)) {
		/*
		 * Without ffs, the folio dirty flag covers every block. Callers
		 * that clear the flag first (writeback, GC) must have ffs.
		 */
		if (!folio_test_dirty(folio))
			return false;
		/* Clearing the whole folio leaves no dirty block. */
		if (!offset && len >= folio_size(folio))
			return false;
	}

	ffs = f2fs_ffs_find_or_alloc(folio);
	spin_lock_irqsave(&ffs->state_lock, flags);
	dirty = __ffs_clear_subrange_dirty(folio, ffs, offset, len, &cleared);
	spin_unlock_irqrestore(&ffs->state_lock, flags);

	if (cleared)
		f2fs_account_dirty_blocks(folio->mapping->host, -(int)cleared);

	return dirty;
}

/*
 * All blocks of @folio are clean now, e.g. written back or truncated. Clear
 * its dirty bits, or without a folio state, unaccount all of its blocks if
 * it was @dirty.
 */
void f2fs_folio_clear_dirty_blocks(struct folio *folio, bool dirty)
{
	struct inode *inode = folio->mapping->host;

	if (f2fs_folio_has_ffs(folio))
		f2fs_ffs_clear_subrange_dirty_and_test(folio, 0,
						       folio_size(folio));
	else if (dirty)
		f2fs_account_dirty_blocks(inode,
			-(int)f2fs_blocks_per_folio(F2FS_I_SB(inode), folio));
}

bool f2fs_ffs_dirty_blk_range(struct folio *folio, unsigned int from,
			      unsigned int to, unsigned int *start,
			      unsigned int *count)
{
	struct f2fs_sb_info *sbi = F2FS_F_SB(folio);
	struct f2fs_folio_state *ffs;
	unsigned int nr_blocks = f2fs_blocks_per_folio(sbi, folio);
	unsigned long flags;

	if (from >= to || to > nr_blocks)
		return false;

	if (!f2fs_folio_has_ffs(folio)) {
		if (!folio_test_dirty(folio))
			return false;
		*start = from;
		*count = to - from;
		return true;
	}

	ffs = folio->private;
	spin_lock_irqsave(&ffs->state_lock, flags);
	*start = find_next_bit(ffs->state, nr_blocks + to, nr_blocks + from) - nr_blocks;
	if (*start >= to) {
		spin_unlock_irqrestore(&ffs->state_lock, flags);
		return false;
	}
	*count = find_next_zero_bit(ffs->state, nr_blocks + to,
				    nr_blocks + *start) - nr_blocks - *start;
	spin_unlock_irqrestore(&ffs->state_lock, flags);
	return true;
}

static bool find_next_valid_block(const struct folio *folio,
				  size_t orig_off, size_t *need_off,
				  size_t len, bool read_full)
{
	struct f2fs_sb_info *sbi = F2FS_M_SB(folio->mapping);
	size_t start = orig_off;
	size_t end = start + len;
	size_t head, tail;
	pgoff_t index;

	/* Find every block that is not uptodate, not only the partial ones. */
	if (read_full) {
		for (head = round_down(*need_off, F2FS_BLKSIZE(sbi)); head < end;
		     head += F2FS_BLKSIZE(sbi)) {
			index = f2fs_folio_lblk(sbi, folio) +
				F2FS_BYTES_TO_BLK(sbi, head);
			if (!f2fs_ffs_test_blk_uptodate(folio, index)) {
				*need_off = head;
				return true;
			}
		}
		return false;
	}

	if (start & F2FS_BLKSIZE_MASK(sbi)) {
		head = round_down(start, F2FS_BLKSIZE(sbi));
		index = f2fs_folio_lblk(sbi, folio) +
			F2FS_BYTES_TO_BLK(sbi, head);
		if (!f2fs_ffs_test_blk_uptodate(folio, index)) {
			*need_off = head;
			return true;
		}
	}

	if (end & F2FS_BLKSIZE_MASK(sbi)) {
		tail = round_down(end, F2FS_BLKSIZE(sbi));
		index = f2fs_folio_lblk(sbi, folio) +
			F2FS_BYTES_TO_BLK(sbi, tail);
		if (!f2fs_ffs_test_blk_uptodate(folio, index)) {
			*need_off = tail;
			return true;
		}
	}

	return false;
}

static unsigned int ffs_next_uptodate_subpage(struct f2fs_folio_state *ffs,
			unsigned int start, unsigned int end)
{
	return find_next_bit(ffs->state, end + 1, start);
}

static unsigned int ffs_next_nonuptodate_subpage(struct f2fs_folio_state *ffs,
			unsigned int start, unsigned int end)
{
	return find_next_zero_bit(ffs->state, end + 1, start);
}

static void f2fs_skip_fully_uptodate_front(struct folio *folio,
			pgoff_t *index, pgoff_t *offset, unsigned int *nr_blocks,
			unsigned int *max_nr_blocks)
{
	struct f2fs_folio_state *ffs;
	unsigned int next, skipped;

	if (folio_test_uptodate(folio)) {
		*index += *nr_blocks;
		*offset += *nr_blocks;
		*max_nr_blocks -= *nr_blocks;
		*nr_blocks = 0;
		return;
	}

	if (!f2fs_folio_has_ffs(folio) || !*nr_blocks)
		return;

	ffs = (struct f2fs_folio_state *)folio->private;
	next = ffs_next_nonuptodate_subpage(ffs, *offset,
					    *offset + *nr_blocks - 1);
	skipped = next - *offset;
	if (!skipped)
		return;

	*index += skipped;
	*offset += skipped;
	*nr_blocks -= skipped;
	*max_nr_blocks -= skipped;
}

static void f2fs_truncate_read_extent(struct inode *inode, struct folio *folio,
				      pgoff_t offset, block_t block_nr,
				      unsigned int *len_blks)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct f2fs_folio_state *ffs;
	unsigned int next, end;

	if (*len_blks <= 1)
		return;

	if (f2fs_is_multi_device(sbi)) {
		int bidx = f2fs_target_device_index(sbi, block_nr);

		*len_blks = min_t(unsigned int, *len_blks,
				  FDEV(bidx).end_blk + 1 - block_nr);
	}
	*len_blks = min_t(unsigned int, *len_blks,
			  (unsigned int)fscrypt_limit_io_blocks(inode,
					f2fs_folio_lblk(sbi, folio) + offset,
					*len_blks));

	if (!f2fs_folio_has_ffs(folio) || *len_blks <= 1)
		return;

	ffs = (struct f2fs_folio_state *)folio->private;
	end = offset + *len_blks - 1;
	next = ffs_next_uptodate_subpage(ffs, offset + 1, end);
	if (next <= end)
		*len_blks = next - offset;
}

static int f2fs_read_data_large_folio(struct inode *inode,
		struct fsverity_info *vi,
		struct readahead_control *rac, struct folio *folio)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct bio *bio = NULL;
	sector_t last_block_in_bio = 0;
	struct f2fs_map_blocks map = {0, };
	pgoff_t index, offset, next_blkofs = 0;
	unsigned int max_nr_blocks = rac ?
				(readahead_count(rac) << F2FS_LOG_BLKS_PER_PAGE(sbi)) :
				f2fs_blocks_per_folio(sbi, folio);
	unsigned int nr_blocks, len_blks;
	sector_t last_block_in_file;
	struct f2fs_folio_state *ffs;
	int ret = 0;
	bool folio_in_bio = false;

	map.m_seg_type = NO_CHECK_TYPE;

	if (rac)
		folio = readahead_folio(rac);
next_folio:
	if (!folio)
		goto out;

	/*
	 * f2fs_mpage_readpages() counts the folios of the compressed files
	 * that it reads cluster by cluster, i.e. those without large folios.
	 */
	if (!f2fs_compressed_file(inode) ||
	    mapping_large_folio_support(inode->i_mapping))
		f2fs_update_read_folio_count(sbi, folio);

	folio_in_bio = false;
	index = f2fs_folio_lblk(sbi, folio);
	offset = 0;
	nr_blocks = f2fs_blocks_per_folio(sbi, folio);
	/*
	 * A data read of a verity file, which has vi, stops at i_size. A
	 * pinned file can have blocks past EOF that were allocated without
	 * being zeroed, and fs-verity rejects non-zero data past EOF. Only
	 * the reads of the verity metadata, which have no vi, go past i_size.
	 */
	last_block_in_file = F2FS_BLK_ALIGN(sbi, vi ? i_size_read(inode) :
					    f2fs_readpage_limit(inode));

	for (; nr_blocks;
	     nr_blocks -= len_blks, max_nr_blocks -= len_blks,
	     index += len_blks, offset += len_blks) {
		sector_t block_nr;
		bool whole_folio_in_bio;
		unsigned int i;
		size_t page_offset;

		len_blks = 1;

		f2fs_skip_fully_uptodate_front(folio, &index, &offset,
					       &nr_blocks, &max_nr_blocks);
		if (!nr_blocks)
			break;

		page_offset = F2FS_BLK_TO_BYTES(sbi, offset);

		/* The blocks past EOF are zeroed below without mapping. */
		if (index >= last_block_in_file)
			goto got_it;

		/*
		 * Map blocks using the previous result first.
		 */
		if (map.m_flags & F2FS_MAP_MAPPED) {
			if (index > map.m_lblk &&
				index < (map.m_lblk + map.m_len))
				goto got_it;
		} else if (index < next_blkofs) {
			/* hole case */
			goto got_it;
		}

		/*
		 * Then do more f2fs_map_blocks() calls until we are
		 * done with this page.
		 */
		memset(&map, 0, sizeof(map));
		map.m_next_blkofs = &next_blkofs;
		map.m_seg_type = NO_CHECK_TYPE;
		map.m_lblk = index;
		map.m_len = max_nr_blocks;

		ret = f2fs_map_blocks(inode, &map, F2FS_GET_BLOCK_DEFAULT);
		if (ret)
			goto err_out;
got_it:
		/* Zero the blocks past EOF, as f2fs_read_single_page() does. */
		if ((map.m_flags & F2FS_MAP_MAPPED) &&
		    index < last_block_in_file) {
			block_nr = map.m_pblk + index - map.m_lblk;

			len_blks = min_t(unsigned int, nr_blocks, max_nr_blocks);
			len_blks = min_t(unsigned int, len_blks,
					(unsigned int)(map.m_lblk + map.m_len - index));
			len_blks = min_t(unsigned int, len_blks,
					 last_block_in_file - index);
			f2fs_truncate_read_extent(inode, folio, offset,
						  block_nr, &len_blks);

			for (i = 0; i < len_blks; i++) {
				if (!f2fs_is_valid_blkaddr(sbi,
						block_nr + i,
						DATA_GENERIC_ENHANCE_READ)) {
					ret = -EFSCORRUPTED;
					goto err_out;
				}
			}

			whole_folio_in_bio = !f2fs_folio_has_ffs(folio) &&
					offset == 0 &&
					len_blks == f2fs_blocks_per_folio(sbi, folio);
		} else {
			folio_zero_range(folio, page_offset, F2FS_BLKSIZE(sbi));
			if (vi && !fsverity_verify_blocks(vi, folio,
					F2FS_BLKSIZE(sbi), page_offset)) {
				ret = -EIO;
				goto err_out;
			}
			if (f2fs_is_multiblock_folio(sbi, folio)) {
				ffs = f2fs_ffs_find_or_alloc(folio);
				spin_lock_irq(&ffs->state_lock);
				__ffs_mark_subrange_uptodate(folio, ffs,
						page_offset, F2FS_BLKSIZE(sbi));
				spin_unlock_irq(&ffs->state_lock);
			}
			continue;
		}

		/* We must increment read_blocks_pending before possible BIOs submitting
		 * to prevent from premature folio_end_read() call on folio
		 */
		ffs = NULL;
		if (f2fs_is_multiblock_folio(sbi, folio) && !whole_folio_in_bio) {
			ffs = f2fs_ffs_find_or_alloc(folio);

			/* set the bitmap to wait */
			f2fs_update_read_folio_pending(folio, len_blks);
		}

		/*
		 * This page will go to BIO.  Do we need to send this
		 * BIO off first?
		 */
		if (bio && (!page_is_mergeable(sbi, bio,
						last_block_in_bio, block_nr) ||
			!f2fs_crypt_mergeable_bio(bio, inode, index, NULL))) {
submit_and_realloc:
			f2fs_submit_read_bio(sbi, bio, DATA);
			bio = NULL;
		}
		if (bio == NULL)
			bio = f2fs_grab_read_bio(inode, vi,
					block_nr, max_nr_blocks,
					f2fs_ra_op_flags(rac),
					index, false);

		/*
		 * If the page is under writeback, we need to wait for
		 * its completion to see the correct decrypted data.
		 */
		for (i = 0; i < len_blks; i++)
			f2fs_wait_on_block_writeback(inode, block_nr + i);

		if (!bio_add_folio(bio, folio, F2FS_BLK_TO_BYTES(sbi, len_blks),
					page_offset))
			goto submit_and_realloc;

		folio_in_bio = true;
		add_cache_counts(sbi, F2FS_RD_DATA, len_blks);
		f2fs_update_iostat(sbi, NULL, FS_DATA_READ_IO,
				F2FS_BLK_TO_BYTES(sbi, len_blks));
		last_block_in_bio = block_nr + len_blks - 1;
	}
	trace_f2fs_read_folio(folio, DATA);
	if (!folio_in_bio) {
		if (!folio_test_uptodate(folio))
			folio_mark_uptodate(folio);
		folio_unlock(folio);
	}
	if (rac) {
		folio = readahead_folio(rac);
		goto next_folio;
	}
out:
	f2fs_submit_read_bio(sbi, bio, DATA);
	return ret;
err_out:
	f2fs_submit_read_bio(sbi, bio, DATA);
	/* The read completion unlocks a folio in the bio, not uptodate. */
	if (!folio_in_bio) {
		folio_clear_uptodate(folio);
		folio_unlock(folio);
	}
	return ret;
}

/*
 * This function was originally taken from fs/mpage.c, and customized for f2fs.
 * Major change was from block_size == page_size in f2fs by default.
 */
static int f2fs_mpage_readpages(struct inode *inode, struct fsverity_info *vi,
		struct readahead_control *rac, struct folio *folio)
{
	struct bio *bio = NULL;
	sector_t last_block_in_bio = 0;
	struct f2fs_map_blocks map;
#ifdef CONFIG_F2FS_FS_COMPRESSION
	struct compress_ctx cc = {
		.inode = inode,
		.log_cluster_size = F2FS_I(inode)->i_log_cluster_size,
		.cluster_size = F2FS_I(inode)->i_cluster_size,
		.cluster_idx = NULL_CLUSTER,
		.rpages = NULL,
		.cpages = NULL,
		.nr_rpages = 0,
		.valid_nr_cblocks = 0,
	};
	pgoff_t nc_cluster_idx = NULL_CLUSTER;
	pgoff_t index;
#endif
	pgoff_t next_blkofs = 0;
	unsigned nr_pages = rac ? readahead_count(rac) : 1;
	unsigned max_nr_pages = nr_pages;
	int ret = 0;

	if (mapping_large_folio_support(inode->i_mapping) ||
	    (f2fs_has_subpage_blocks(F2FS_I_SB(inode)) &&
	     !f2fs_compressed_file(inode)))
		return f2fs_read_data_large_folio(inode, vi, rac, folio);

#ifdef CONFIG_F2FS_FS_COMPRESSION
	if (f2fs_compressed_file(inode)) {
		unsigned int nr_rfolios = cc.cluster_size >>
				F2FS_LOG_BLKS_PER_PAGE(F2FS_I_SB(inode));

		index = rac ? readahead_index(rac) : folio->index;
		max_nr_pages = round_up(index + nr_pages, nr_rfolios) -
				round_down(index, nr_rfolios);
	}
#endif

	map.m_pblk = 0;
	map.m_lblk = 0;
	map.m_len = 0;
	map.m_flags = 0;
	map.m_next_blkofs = &next_blkofs;
	map.m_next_extent = NULL;
	map.m_seg_type = NO_CHECK_TYPE;
	map.m_may_create = false;

	for (; nr_pages; nr_pages--) {
		if (rac) {
			folio = readahead_folio(rac);
			prefetchw(&folio->flags);
		}

		f2fs_update_read_folio_count(F2FS_I_SB(inode), folio);

#ifdef CONFIG_F2FS_FS_COMPRESSION
		pgoff_t f_lblk = f2fs_folio_lblk(F2FS_I_SB(inode), folio);

		if (!f2fs_compressed_file(inode))
			goto read_single_page;

		/* there are remained compressed pages, submit them */
		if (!f2fs_cluster_can_merge_block(&cc, f_lblk)) {
			cc.vi = vi;
			ret = f2fs_read_multi_pages(&cc, &bio,
						max_nr_pages <<
							F2FS_LOG_BLKS_PER_PAGE(F2FS_I_SB(inode)),
						&last_block_in_bio,
						rac, false);
			f2fs_destroy_compress_ctx(&cc, false);
			if (ret)
				goto set_error_page;
		}
		if (cc.cluster_idx == NULL_CLUSTER) {
			if (nc_cluster_idx == f_lblk >> cc.log_cluster_size)
				goto read_single_page;

			ret = f2fs_is_compressed_cluster(inode, f_lblk);
			if (ret < 0)
				goto set_error_page;
			else if (!ret) {
				nc_cluster_idx =
					f_lblk >> cc.log_cluster_size;
				goto read_single_page;
			}

			nc_cluster_idx = NULL_CLUSTER;
		}
		ret = f2fs_init_compress_ctx(&cc);
		if (ret)
			goto set_error_page;

		f2fs_compress_ctx_add_page(&cc, folio);

		goto next_page;
read_single_page:
#endif

		if (f2fs_is_multiblock_folio(F2FS_I_SB(inode), folio)) {
			ret = f2fs_read_data_large_folio(inode, vi, NULL, folio);
			if (ret)
				continue;
		} else {
			ret = f2fs_read_single_page(inode, vi, folio,
						    max_nr_pages, &map, &bio,
						    &last_block_in_bio, rac);
			if (ret) {
#ifdef CONFIG_F2FS_FS_COMPRESSION
set_error_page:
#endif
				/* Keep the blocks that are uptodate in ffs */
				if (!f2fs_folio_has_ffs(folio))
					folio_zero_segment(folio, 0,
							   folio_size(folio));
				folio_unlock(folio);
			}
		}
#ifdef CONFIG_F2FS_FS_COMPRESSION
next_page:
#endif

#ifdef CONFIG_F2FS_FS_COMPRESSION
		if (f2fs_compressed_file(inode)) {
			/* last page */
			if (nr_pages == 1 && !f2fs_cluster_is_empty(&cc)) {
				cc.vi = vi;
				ret = f2fs_read_multi_pages(&cc, &bio,
							max_nr_pages <<
							F2FS_LOG_BLKS_PER_PAGE(F2FS_I_SB(inode)),
							&last_block_in_bio,
							rac, false);
				f2fs_destroy_compress_ctx(&cc, false);
			}
		}
#endif
	}
	f2fs_submit_read_bio(F2FS_I_SB(inode), bio, DATA);
	return ret;
}

static int f2fs_read_data_folio(struct file *file, struct folio *folio)
{
	struct inode *inode = folio->mapping->host;
	struct fsverity_info *vi = NULL;
	int ret;

	trace_f2fs_readpage(folio, DATA);

	if (!f2fs_is_compress_backend_ready(inode)) {
		folio_unlock(folio);
		return -EOPNOTSUPP;
	}

	/* If the file has inline data, try to read it directly */
	if (f2fs_has_inline_data(inode)) {
		ret = f2fs_read_inline_data(inode, folio);
		if (ret != -EAGAIN)
			return ret;
	}

	vi = f2fs_need_verity(inode, f2fs_folio_lblk(F2FS_I_SB(inode), folio));
	if (vi)
		fsverity_readahead(vi, folio->index, folio_nr_pages(folio));
	return f2fs_mpage_readpages(inode, vi, NULL, folio);
}

static void f2fs_readahead(struct readahead_control *rac)
{
	struct inode *inode = rac->mapping->host;
	struct fsverity_info *vi = NULL;

	trace_f2fs_readpages(inode, readahead_index(rac), readahead_count(rac));

	if (!f2fs_is_compress_backend_ready(inode))
		return;

	/* If the file has inline data, skip readahead */
	if (f2fs_has_inline_data(inode))
		return;

	vi = f2fs_need_verity(inode, F2FS_BYTES_TO_BLK(F2FS_I_SB(inode),
						      readahead_pos(rac)));
	if (vi)
		fsverity_readahead(vi, readahead_index(rac),
				   readahead_count(rac));
	f2fs_mpage_readpages(inode, vi, rac, NULL);
}

static inline bool check_inplace_update_policy(struct inode *inode,
				struct f2fs_io_info *fio)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);

	if (IS_F2FS_IPU_HONOR_OPU_WRITE(sbi) &&
	    is_inode_flag_set(inode, FI_OPU_WRITE))
		return false;
	if (IS_F2FS_IPU_FORCE(sbi))
		return true;
	if (IS_F2FS_IPU_SSR(sbi) && f2fs_need_SSR(sbi))
		return true;
	if (IS_F2FS_IPU_UTIL(sbi) && utilization(sbi) > SM_I(sbi)->min_ipu_util)
		return true;
	if (IS_F2FS_IPU_SSR_UTIL(sbi) && f2fs_need_SSR(sbi) &&
	    utilization(sbi) > SM_I(sbi)->min_ipu_util)
		return true;

	/*
	 * IPU for rewrite async pages
	 */
	if (IS_F2FS_IPU_ASYNC(sbi) && fio && fio->op == REQ_OP_WRITE &&
	    !(fio->op_flags & REQ_SYNC) && !IS_ENCRYPTED(inode))
		return true;

	/* this is only set during fdatasync */
	if (IS_F2FS_IPU_FSYNC(sbi) && is_inode_flag_set(inode, FI_NEED_IPU))
		return true;

	if (unlikely(fio && is_sbi_flag_set(sbi, SBI_CP_DISABLED) &&
			!f2fs_is_checkpointed_data(sbi, fio->old_blkaddr)))
		return true;

	return false;
}

bool f2fs_should_update_inplace(struct inode *inode, struct f2fs_io_info *fio)
{
	/* swap file is migrating in aligned write mode */
	if (is_inode_flag_set(inode, FI_ALIGNED_WRITE))
		return false;

	if (f2fs_is_pinned_file(inode))
		return true;

	/* if this is cold file, we should overwrite to avoid fragmentation */
	if (file_is_cold(inode) && !is_inode_flag_set(inode, FI_OPU_WRITE))
		return true;

	return check_inplace_update_policy(inode, fio);
}

bool f2fs_should_update_outplace(struct inode *inode, struct f2fs_io_info *fio)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);

	/* The below cases were checked when setting it. */
	if (f2fs_is_pinned_file(inode))
		return false;
	if (fio && is_sbi_flag_set(sbi, SBI_NEED_FSCK))
		return true;
	if (f2fs_lfs_mode(sbi))
		return true;
	if (S_ISDIR(inode->i_mode))
		return true;
	if (IS_NOQUOTA(inode))
		return true;
	if (f2fs_used_in_atomic_write(inode))
		return true;
	/*
	 * rewrite low ratio compress data w/ OPU mode to avoid fragmentation.
	 * If IO comes from compressed write path and fallback to raw write,
	 * force out‑place to prevent metadata‑data inconsistency.
	 */
	if (fio && f2fs_compressed_file(inode))
		return true;

	/* swap file is migrating in aligned write mode */
	if (is_inode_flag_set(inode, FI_ALIGNED_WRITE))
		return true;

	if (is_inode_flag_set(inode, FI_OPU_WRITE))
		return true;

	if (fio) {
		if (folio_test_f2fs_gcing(fio->folio))
			return true;
		if (unlikely(is_sbi_flag_set(sbi, SBI_CP_DISABLED) &&
			f2fs_is_checkpointed_data(sbi, fio->old_blkaddr)))
			return true;
	}
	return false;
}

static inline bool need_inplace_update(struct f2fs_io_info *fio)
{
	struct inode *inode = fio_inode(fio);

	if (f2fs_should_update_outplace(inode, fio))
		return false;

	return f2fs_should_update_inplace(inode, fio);
}

int f2fs_do_write_data_page(struct f2fs_io_info *fio)
{
	struct folio *folio = fio->folio;
	struct inode *inode = folio->mapping->host;
	struct dnode_of_data dn;
	struct node_info ni;
	struct f2fs_lock_context lc;
	struct f2fs_folio_state *ffs;
	bool ipu_force = false;
	bool atomic_commit;
	bool pending_added = false;
	bool submitted = false;
	int err = 0;

	/* Use COW inode to make dnode_of_data for atomic write */
	atomic_commit = f2fs_is_atomic_file(inode) &&
				folio_test_f2fs_atomic(folio);
	if (atomic_commit)
		set_new_dnode(&dn, F2FS_I(inode)->cow_inode, NULL, NULL, 0);
	else
		set_new_dnode(&dn, inode, NULL, NULL, 0);

	if (need_inplace_update(fio) &&
	    f2fs_lookup_read_extent_cache_block(inode,
						F2FS_FIO_LBLK(fio),
						&fio->old_blkaddr)) {
		if (!f2fs_is_valid_blkaddr(fio->sbi, fio->old_blkaddr,
						DATA_GENERIC_ENHANCE))
			return -EFSCORRUPTED;

		ipu_force = true;
		fio->need_lock = LOCK_DONE;
		goto got_it;
	}

	if (is_sbi_flag_set(fio->sbi, SBI_ENABLE_CHECKPOINT) &&
		time_to_inject(fio->sbi, FAULT_SKIP_WRITE))
		return -EINVAL;

	/* Deadlock due to between page->lock and f2fs_lock_op */
	if (fio->need_lock == LOCK_REQ && !f2fs_trylock_op(fio->sbi, &lc))
		return -EAGAIN;

	err = f2fs_get_dnode_of_data(&dn, F2FS_FIO_LBLK(fio),
				     LOOKUP_NODE);
	if (err)
		goto out;

	fio->old_blkaddr = dn.data_blkaddr;

	/* This page is already truncated */
	if (fio->old_blkaddr == NULL_ADDR) {
		f2fs_clear_truncated_page_state(folio, fio->folio_offset);
		if (!f2fs_ffs_has_dirty_subpage(folio))
			folio_clear_f2fs_gcing(folio);
		goto out_writepage;
	}
got_it:
	if (__is_valid_data_blkaddr(fio->old_blkaddr) &&
		!f2fs_is_valid_blkaddr(fio->sbi, fio->old_blkaddr,
						DATA_GENERIC_ENHANCE)) {
		err = -EFSCORRUPTED;
		goto out_writepage;
	}

	/* wait for GCed page writeback via generic cache */
	if (fio->meta_gc)
		f2fs_wait_on_block_writeback(inode, fio->old_blkaddr);

	/*
	 * If current allocation needs SSR,
	 * it had better in-place writes for updated data.
	 */
	if (ipu_force ||
		(__is_valid_data_blkaddr(fio->old_blkaddr) &&
					need_inplace_update(fio))) {
		__folio_start_writeback(folio, folio_test_dirty(folio));
		f2fs_put_dnode(&dn);
		if (fio->need_lock == LOCK_REQ)
			f2fs_unlock_op(fio->sbi, &lc);
		err = f2fs_inplace_write_data(fio);
		if (err)
			folio_end_writeback(folio);
		else
			set_inode_flag(inode, FI_UPDATE_WRITE);
		trace_f2fs_do_write_data_page(folio, IPU);
		return err;
	}

	if (fio->need_lock == LOCK_RETRY) {
		if (!f2fs_trylock_op(fio->sbi, &lc)) {
			err = -EAGAIN;
			goto out_writepage;
		}
		fio->need_lock = LOCK_REQ;
	}

	err = f2fs_get_node_info(fio->sbi, dn.nid, &ni, false);
	if (err)
		goto out_writepage;

	fio->version = ni.version;

	__folio_start_writeback(folio, folio_test_dirty(folio));
	if (f2fs_folio_has_ffs(folio)) {
		ffs = (struct f2fs_folio_state *)folio->private;
		atomic_inc(&ffs->write_blocks_pending);
		pending_added = true;
	}

	if (fio->compr_blocks && fio->old_blkaddr == COMPRESS_ADDR)
		f2fs_i_compr_blocks_update(inode, fio->compr_blocks - 1, false);

	/* LFS mode write path */
	f2fs_outplace_write_data(&dn, fio);
	trace_f2fs_do_write_data_page(folio, OPU);
	/*
	 * The outplace write path failed to submit this block.
	 */
	if (!fio->submitted) {
		err = -EIO;
		goto out_writepage;
	}
	submitted = true;
	set_inode_flag(inode, FI_APPEND_WRITE);
	if (atomic_commit)
		folio_clear_f2fs_atomic(folio);
out_writepage:
	f2fs_put_dnode(&dn);
out:
	if (fio->need_lock == LOCK_REQ)
		f2fs_unlock_op(fio->sbi, &lc);
	/*
	 * Do not clear gcing flag on failure here: the caller will redirty
	 * the folio and keep the flag so that it can be guaranteed by
	 * checkpoint, or drop the flag by itself, e.g. move_data_cache_block().
	 */
	if (!submitted && pending_added)
		f2fs_ffs_put_write_pending(folio, 1);
	return err;
}

static int f2fs_write_folio_dirty_range(struct folio *folio, int *submitted,
					struct writeback_control *wbc,
					enum iostat_type io_type,
					u64 start, u64 end,
					int compr_blocks)
{
	struct inode *inode = folio->mapping->host;
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	bool atomic_commit = f2fs_is_atomic_file(inode) &&
				folio_test_f2fs_atomic(folio);
	struct inode *dn_inode = atomic_commit ?
				F2FS_I(inode)->cow_inode : inode;
	u64 pos = folio_pos(folio);
	pgoff_t start_idx = F2FS_BYTES_TO_BLK(sbi, start - pos);
	pgoff_t end_idx = F2FS_BYTES_TO_BLK(sbi, end - 1 - pos);
	pgoff_t last_idx = 0;
	pgoff_t i;
	int local_submitted = 0;
	int err = 0;

	for (i = start_idx; i <= end_idx; i++) {
		struct dnode_of_data dn;
		struct node_info ni;
		pgoff_t data_idx = f2fs_folio_lblk(sbi, folio) + i;
		bool ipu_force = false;
		struct f2fs_io_info fio = {
			.sbi = sbi,
			.ino = inode->i_ino,
			.type = DATA,
			.op = REQ_OP_WRITE,
			.op_flags = wbc_to_write_flags(wbc),
			.old_blkaddr = NULL_ADDR,
			.folio = folio,
			.folio_offset = i,
			.folio_blkcnt = 1,
			.encrypted_page = NULL,
			.submitted = 0,
			.compr_blocks = (i == 0) ? compr_blocks : 0,
			.need_lock = LOCK_DONE,
			.meta_gc = f2fs_meta_inode_gc_required(inode) ? 1 : 0,
			.io_type = io_type,
			.io_wbc = wbc,
		};

		if (f2fs_folio_has_ffs(folio)) {
			struct f2fs_folio_state *ffs =
				(struct f2fs_folio_state *)folio->private;

			/*
			 * Write only dirty blocks, or all blocks of a
			 * compressed cluster.
			 */
			if (!compr_blocks &&
			    !f2fs_ffs_test_blk_dirty(folio, data_idx))
				continue;
			atomic_inc(&ffs->write_blocks_pending);
		}

		set_new_dnode(&dn, dn_inode, NULL, NULL, 0);

		if (need_inplace_update(&fio) &&
		    f2fs_lookup_read_extent_cache_block(inode, data_idx,
							&fio.old_blkaddr)) {
			if (!f2fs_is_valid_blkaddr(sbi, fio.old_blkaddr,
						   DATA_GENERIC_ENHANCE)) {
				err = -EFSCORRUPTED;
				goto skip_block;
			}
			ipu_force = true;
			goto got_it;
		}

		err = f2fs_get_dnode_of_data(&dn, data_idx, LOOKUP_NODE);
		/*
		 * If a subpage of folio for a cow file is dirtied but not
		 * reserve a cow block, fallback to original inode to lookup
		 * block address
		 */
		if (atomic_commit && (err == -ENOENT ||
		    (!err && dn.data_blkaddr == NULL_ADDR))) {
			f2fs_put_dnode(&dn);
			set_new_dnode(&dn, inode, NULL, NULL, 0);
			err = f2fs_get_dnode_of_data(&dn, data_idx,
						     LOOKUP_NODE);
		}
		if (err && err != -ENOENT)
			goto skip_block;

		/* This block is already truncated */
		if (err || dn.data_blkaddr == NULL_ADDR) {
			err = 0;
			f2fs_clear_truncated_page_state(folio, i);
			goto skip_block;
		}

		fio.old_blkaddr = dn.data_blkaddr;
got_it:
		if (__is_valid_data_blkaddr(fio.old_blkaddr) &&
		    !f2fs_is_valid_blkaddr(sbi, fio.old_blkaddr,
					   DATA_GENERIC_ENHANCE)) {
			err = -EFSCORRUPTED;
			goto skip_block;
		}

		if (fio.meta_gc)
			f2fs_wait_on_block_writeback(inode, fio.old_blkaddr);

		if (ipu_force ||
		    (__is_valid_data_blkaddr(fio.old_blkaddr) &&
					    need_inplace_update(&fio))) {
			f2fs_put_dnode(&dn);
			err = f2fs_inplace_write_data(&fio);
			if (err)
				goto skip_block_no_dnode;

			local_submitted++;
			last_idx = data_idx;
			set_inode_flag(inode, FI_UPDATE_WRITE);
			trace_f2fs_do_write_data_page(folio, IPU);
			continue;
		}

		err = f2fs_get_node_info(sbi, dn.nid, &ni, false);
		if (err)
			goto skip_block;

		fio.version = ni.version;

		if (fio.compr_blocks && fio.old_blkaddr == COMPRESS_ADDR)
			f2fs_i_compr_blocks_update(inode, fio.compr_blocks - 1, false);

		f2fs_outplace_write_data(&dn, &fio);
		f2fs_put_dnode(&dn);
		/* The outplace write path failed to submit this block. */
		if (!fio.submitted) {
			err = -EIO;
			goto skip_block_no_dnode;
		}
		local_submitted++;
		last_idx = data_idx;
		set_inode_flag(inode, FI_APPEND_WRITE);
		trace_f2fs_do_write_data_page(folio, OPU);
		continue;

skip_block:
		f2fs_put_dnode(&dn);
skip_block_no_dnode:
		if (f2fs_folio_has_ffs(folio))
			f2fs_ffs_put_write_pending(folio, 1);
		if (err)
			break;
	}

	if (err) {
		/*
		 * The blocks before the failed one were written or skipped, so
		 * keep only the failed block and the ones after it dirty.
		 */
		if (i > start_idx) {
			size_t len = F2FS_BLK_TO_BYTES(sbi, i - start_idx);

			f2fs_ffs_clear_subrange_dirty_and_test(folio,
							       start - pos, len);
		}
		file_set_keep_isize(inode);
	} else if (local_submitted) {
		loff_t psize = F2FS_BLK_TO_BYTES(sbi, last_idx + 1);

		if (psize > i_size_read(inode))
			psize = i_size_read(inode);

		spin_lock(&F2FS_I(inode)->i_size_lock);
		if (F2FS_I(inode)->last_disk_size < psize)
			F2FS_I(inode)->last_disk_size = psize;
		spin_unlock(&F2FS_I(inode)->i_size_lock);
	}

	if (submitted)
		*submitted = local_submitted;
	return err;
}

/* Dentry and quota blocks are controlled by checkpoint. */
static bool f2fs_cp_controlled_inode(struct inode *inode)
{
	return S_ISDIR(inode->i_mode) || IS_NOQUOTA(inode);
}

enum f2fs_wb_action {
	F2FS_WB_WRITE,		/* write back the folio */
	F2FS_WB_REDIRTY,	/* keep the folio dirty */
	F2FS_WB_DROP,		/* drop the dirty data */
};

/* Decide what to do with a dirty data folio before writing it back. */
static enum f2fs_wb_action f2fs_wb_folio_action(struct f2fs_sb_info *sbi,
						struct inode *inode)
{
	/* we should bypass data pages to proceed the kworker jobs */
	if (unlikely(f2fs_cp_error(sbi))) {
		mapping_set_error(inode->i_mapping, -EIO);
		/*
		 * Keep dirty dentry folios for the latest directory structure,
		 * and keep data folios in remount-ro mode.
		 */
		if ((S_ISDIR(inode->i_mode) &&
		     !is_sbi_flag_set(sbi, SBI_IS_CLOSE)) ||
		    F2FS_OPTION(sbi).errors == MOUNT_ERRORS_READONLY)
			return F2FS_WB_REDIRTY;
		return F2FS_WB_DROP;
	}

	if (unlikely(is_sbi_flag_set(sbi, SBI_POR_DOING)))
		return F2FS_WB_REDIRTY;
	return F2FS_WB_WRITE;
}

/*
 * Hold a bias on write_blocks_pending while the blocks of a multi-block
 * folio are submitted, so that their completions cannot end the folio
 * writeback early. Without ffs, the folio dirty flag covered @len bytes.
 */
static void f2fs_folio_get_write_bias(struct folio *folio, size_t len)
{
	struct f2fs_folio_state *ffs;

	if (!f2fs_folio_has_ffs(folio)) {
		struct inode *inode = folio->mapping->host;

		/*
		 * PG_dirty, which was cleared for writeback, covered every
		 * block and the folio was accounted as a whole. Account its
		 * dirty bits instead.
		 */
		WARN_ON_ONCE(folio_test_dirty(folio));
		f2fs_ffs_mark_subrange_dirty(folio, 0, len);
		f2fs_account_dirty_blocks(inode,
			-(int)f2fs_blocks_per_folio(F2FS_I_SB(inode), folio));
	}
	ffs = folio->private;
	WARN_ON_ONCE(atomic_read(&ffs->write_blocks_pending) != 0);
	atomic_inc(&ffs->write_blocks_pending);
}

int f2fs_write_single_data_page(struct folio *folio, int *submitted,
				struct bio **bio,
				sector_t *last_block,
				struct writeback_control *wbc,
				enum iostat_type io_type,
				int compr_blocks,
				bool allow_balance)
{
	struct inode *inode = folio->mapping->host;
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	loff_t i_size = i_size_read(inode);
	const pgoff_t end_index = ((unsigned long long)i_size)
							>> PAGE_SHIFT;
	loff_t psize = (loff_t)(folio->index + 1) << PAGE_SHIFT;
	unsigned offset = 0;
	bool need_balance_fs = false;
	bool quota_inode = IS_NOQUOTA(inode);
	int err = 0;
	int local_submitted = 0;
	struct f2fs_io_info fio = {
		.sbi = sbi,
		.ino = inode->i_ino,
		.type = DATA,
		.op = REQ_OP_WRITE,
		.op_flags = wbc_to_write_flags(wbc),
		.old_blkaddr = NULL_ADDR,
		.folio = folio,
		.folio_blkcnt = 1,
		.encrypted_page = NULL,
		.submitted = 0,
		.compr_blocks = compr_blocks,
		.need_lock = compr_blocks ? LOCK_DONE : LOCK_RETRY,
		.meta_gc = f2fs_meta_inode_gc_required(inode) ? 1 : 0,
		.io_type = io_type,
		.io_wbc = wbc,
		.bio = bio,
		.last_block = last_block,
	};

	trace_f2fs_writepage(folio, DATA);

	switch (f2fs_wb_folio_action(sbi, inode)) {
	case F2FS_WB_REDIRTY:
		goto redirty_out;
	case F2FS_WB_DROP:
		goto out;
	case F2FS_WB_WRITE:
		break;
	}

	if (folio->index < end_index ||
			f2fs_verity_in_progress(inode) ||
			compr_blocks)
		goto write;

	/*
	 * If the offset is out-of-range of file size,
	 * this page does not have to be written to disk.
	 */
	offset = i_size & (PAGE_SIZE - 1);
	if ((folio->index >= end_index + 1) || !offset)
		goto out;

	folio_zero_segment(folio, offset, folio_size(folio));
write:
	if (f2fs_is_multiblock_folio(sbi, folio)) {
		struct f2fs_lock_context lc;
		unsigned int to_blk = f2fs_blocks_per_folio(sbi, folio);
		u64 pos = folio_pos(folio);

		if (!compr_blocks && !f2fs_verity_in_progress(inode))
			to_blk = min_t(unsigned int,
					F2FS_BLK_ALIGN(sbi, i_size - pos),
					to_blk);

		/* Deadlock due to between page->lock and f2fs_lock_op */
		if (!compr_blocks && !f2fs_trylock_op(sbi, &lc)) {
			err = -EAGAIN;
			goto redirty_out;
		}

		folio_start_writeback(folio);
		f2fs_folio_get_write_bias(folio, F2FS_BLK_TO_BYTES(sbi, to_blk));

		err = f2fs_write_folio_dirty_range(folio, &local_submitted,
					wbc, io_type, pos,
					pos + F2FS_BLK_TO_BYTES(sbi, to_blk),
					compr_blocks);

		if (!compr_blocks)
			f2fs_unlock_op(sbi, &lc);

		/* Let the caller flush the blocks submitted before an error. */
		if (err && submitted)
			*submitted = DIV_ROUND_UP(local_submitted,
						  F2FS_BLKS_PER_PAGE(sbi));

		if (!err)
			f2fs_ffs_clear_subrange_dirty_and_test(folio, 0,
					folio_size(folio));

		f2fs_ffs_put_write_pending(folio, 1);

		goto done;
	}

	if (f2fs_cp_controlled_inode(inode)) {
		struct f2fs_lock_context lc;

		/*
		 * We need to wait for node_write to avoid block allocation during
		 * checkpoint. This can only happen to quota writes which can cause
		 * the below discard race condition.
		 */
		if (quota_inode)
			f2fs_down_read_trace(&sbi->node_write, &lc);

		fio.need_lock = LOCK_DONE;
		err = f2fs_do_write_data_page(&fio);

		if (quota_inode)
			f2fs_up_read_trace(&sbi->node_write, &lc);

		goto done;
	}

	need_balance_fs = true;
	err = -EAGAIN;
	if (f2fs_has_inline_data(inode)) {
		err = f2fs_write_inline_data(inode, folio);
		if (!err)
			goto out;
	}

	if (err == -EAGAIN) {
		err = f2fs_do_write_data_page(&fio);
		if (err == -EAGAIN) {
			f2fs_bug_on(sbi, compr_blocks);
			fio.need_lock = LOCK_REQ;
			err = f2fs_do_write_data_page(&fio);
		}
	}

	if (err) {
		file_set_keep_isize(inode);
	} else {
		spin_lock(&F2FS_I(inode)->i_size_lock);
		if (F2FS_I(inode)->last_disk_size < psize)
			F2FS_I(inode)->last_disk_size = psize;
		spin_unlock(&F2FS_I(inode)->i_size_lock);
	}

done:
	if (err && err != -ENOENT)
		goto redirty_out;

out:
	f2fs_folio_clear_dirty_blocks(folio, true);
	if (err) {
		folio_clear_uptodate(folio);
		folio_clear_f2fs_gcing(folio);
	}
	folio_unlock(folio);
	if (!f2fs_cp_controlled_inode(inode) &&
	    !F2FS_I(inode)->wb_task && allow_balance)
		f2fs_balance_fs(sbi, need_balance_fs);

	if (unlikely(f2fs_cp_error(sbi))) {
		f2fs_submit_merged_write(sbi, DATA);
		if (bio && *bio)
			f2fs_submit_merged_ipu_write(sbi, bio, NULL);
		submitted = NULL;
	}

	if (submitted)
		*submitted = f2fs_is_multiblock_folio(sbi, folio) ?
			DIV_ROUND_UP(local_submitted, F2FS_BLKS_PER_PAGE(sbi)) :
			fio.submitted;

	return 0;

redirty_out:
	folio_redirty_for_writepage(wbc, folio);
	/*
	 * pageout() in MM translates EAGAIN, so calls handle_write_error()
	 * -> mapping_set_error() -> set_bit(AS_EIO, ...).
	 * file_write_and_wait_range() will see EIO error, which is critical
	 * to return value of fsync() followed by atomic_write failure to user.
	 */
	folio_unlock(folio);
	if (!err)
		return 1;
	return err;
}

/*
 * This function was copied from write_cache_pages from mm/page-writeback.c.
 * The major change is making write step of cold data page separately from
 * warm/hot data page.
 */
static int f2fs_write_cache_pages(struct address_space *mapping,
					struct writeback_control *wbc,
					enum iostat_type io_type)
{
	int ret = 0;
	int done = 0, retry = 0;
	struct page *pages_local[F2FS_ONSTACK_PAGES];
	struct page **pages = pages_local;
	struct folio_batch fbatch;
	struct f2fs_sb_info *sbi = F2FS_M_SB(mapping);
	struct bio *bio = NULL;
	sector_t last_block;
#ifdef CONFIG_F2FS_FS_COMPRESSION
	struct inode *inode = mapping->host;
	struct compress_ctx cc = {
		.inode = inode,
		.log_cluster_size = F2FS_I(inode)->i_log_cluster_size,
		.cluster_size = F2FS_I(inode)->i_cluster_size,
		.cluster_idx = NULL_CLUSTER,
		.rpages = NULL,
		.nr_rpages = 0,
		.cpages = NULL,
		.valid_nr_cblocks = 0,
		.rbuf = NULL,
		.cbuf = NULL,
		.rlen = F2FS_BLK_TO_BYTES(sbi, F2FS_I(inode)->i_cluster_size),
		.private = NULL,
	};
#endif
	int nr_folios, p, idx;
	int nr_pages;
	unsigned int max_pages = F2FS_ONSTACK_PAGES;
	pgoff_t index;
	pgoff_t end;		/* Inclusive */
	pgoff_t done_index;
	int range_whole = 0;
	xa_mark_t tag;
	int nwritten = 0;
	int submitted = 0;
	int i;

#ifdef CONFIG_F2FS_FS_COMPRESSION
	if (f2fs_compressed_file(inode) &&
		1 << cc.log_cluster_size > F2FS_ONSTACK_PAGES) {
		pages = f2fs_kzalloc(sbi, sizeof(struct page *) <<
				cc.log_cluster_size, GFP_NOFS | __GFP_NOFAIL);
		max_pages = 1 << cc.log_cluster_size;
	}
#endif

	folio_batch_init(&fbatch);

	if (get_dirty_blocks(mapping->host) <=
				SM_I(F2FS_M_SB(mapping))->min_hot_blocks)
		set_inode_flag(mapping->host, FI_HOT_DATA);
	else
		clear_inode_flag(mapping->host, FI_HOT_DATA);

	if (wbc->range_cyclic) {
		index = mapping->writeback_index; /* prev offset */
		end = -1;
	} else {
		index = wbc->range_start >> PAGE_SHIFT;
		end = wbc->range_end >> PAGE_SHIFT;
		if (wbc->range_start == 0 && wbc->range_end == LLONG_MAX)
			range_whole = 1;
	}
	tag = wbc_to_tag(wbc);
retry:
	retry = 0;
	if (wbc->sync_mode == WB_SYNC_ALL || wbc->tagged_writepages)
		tag_pages_for_writeback(mapping, index, end);
	done_index = index;
	while (!done && !retry && (index <= end)) {
		nr_pages = 0;
again:
		nr_folios = filemap_get_folios_tag(mapping, &index, end,
				tag, &fbatch);
		if (nr_folios == 0) {
			if (nr_pages)
				goto write;
			break;
		}

		for (i = 0; i < nr_folios; i++) {
			struct folio *folio = fbatch.folios[i];

			idx = 0;
			p = folio_nr_pages(folio);
add_more:
			pages[nr_pages] = folio_page(folio, idx);
			folio_get(folio);
			if (++nr_pages == max_pages) {
				index = folio->index + idx + 1;
				folio_batch_release(&fbatch);
				goto write;
			}
			if (++idx < p)
				goto add_more;
		}
		folio_batch_release(&fbatch);
		goto again;
write:
		for (i = 0; i < nr_pages; i++) {
			struct page *page = pages[i];
			struct folio *folio = page_folio(page);
			bool need_readd;
readd:
			need_readd = false;
#ifdef CONFIG_F2FS_FS_COMPRESSION
			if (f2fs_compressed_file(inode)) {
				void *fsdata = NULL;
				struct page *pagep;
				int ret2;
				pgoff_t f_lblk = f2fs_folio_lblk(sbi, folio);

				ret = f2fs_init_compress_ctx(&cc);
				if (ret) {
					done = 1;
					break;
				}

				if (!f2fs_cluster_can_merge_block(&cc, f_lblk)) {
					ret = f2fs_write_multi_pages(&cc,
						&submitted, wbc, io_type);
					if (!ret)
						need_readd = true;
					goto result;
				}

				if (unlikely(f2fs_cp_error(sbi)))
					goto lock_folio;

				if (!f2fs_cluster_is_empty(&cc))
					goto lock_folio;

				if (f2fs_all_cluster_page_ready(&cc,
					pages, i, nr_pages, true))
					goto lock_folio;

				ret2 = f2fs_prepare_compress_overwrite(
							inode, &pagep,
							f_lblk, &fsdata);
				if (ret2 < 0) {
					ret = ret2;
					done = 1;
					break;
				} else if (ret2 &&
					(!f2fs_compress_write_end(inode,
						fsdata, f_lblk, 1) ||
					 !f2fs_all_cluster_page_ready(&cc,
						pages, i, nr_pages,
						false))) {
					retry = 1;
					break;
				}
			}
#endif
			/* give a priority to WB_SYNC threads */
			if (atomic_read(&sbi->wb_sync_req[DATA]) &&
					wbc->sync_mode == WB_SYNC_NONE) {
				done = 1;
				break;
			}
#ifdef CONFIG_F2FS_FS_COMPRESSION
lock_folio:
#endif
			done_index = folio->index;
retry_write:
			folio_lock(folio);

			if (unlikely(folio->mapping != mapping)) {
continue_unlock:
				folio_unlock(folio);
				continue;
			}

			if (!folio_test_dirty(folio)) {
				/* someone wrote it for us */
				goto continue_unlock;
			}

			if (folio_test_writeback(folio)) {
				if (wbc->sync_mode == WB_SYNC_NONE)
					goto continue_unlock;
				f2fs_folio_wait_writeback(folio, true, true);
			}

			if (!folio_clear_dirty_for_io(folio))
				goto continue_unlock;

#ifdef CONFIG_F2FS_FS_COMPRESSION
			if (f2fs_compressed_file(inode)) {
				folio_get(folio);
				f2fs_compress_ctx_add_page(&cc, folio);
				continue;
			}
#endif
			submitted = 0;
			ret = f2fs_write_single_data_page(folio,
					&submitted, &bio, &last_block,
					wbc, io_type, 0, true);
#ifdef CONFIG_F2FS_FS_COMPRESSION
result:
#endif
			nwritten += submitted;
			wbc->nr_to_write -= submitted;

			if (unlikely(ret)) {
				/*
				 * keep nr_to_write, since vfs uses this to
				 * get # of written pages.
				 */
				if (ret == 1) {
					ret = 0;
					goto next;
				} else if (ret == -EAGAIN) {
					ret = 0;
					if (wbc->sync_mode == WB_SYNC_ALL) {
						f2fs_schedule_timeout(
							DEFAULT_SCHEDULE_TIMEOUT);
						goto retry_write;
					}
					goto next;
				}
				done_index = folio_next_index(folio);
				done = 1;
				break;
			}

			if (wbc->nr_to_write <= 0 &&
					wbc->sync_mode == WB_SYNC_NONE) {
				done = 1;
				break;
			}
next:
			if (need_readd)
				goto readd;
		}
		release_pages(pages, nr_pages);
		cond_resched();
	}
#ifdef CONFIG_F2FS_FS_COMPRESSION
	/* flush remained pages in compress cluster */
	if (f2fs_compressed_file(inode) && !f2fs_cluster_is_empty(&cc)) {
		ret = f2fs_write_multi_pages(&cc, &submitted, wbc, io_type);
		nwritten += submitted;
		wbc->nr_to_write -= submitted;
		if (ret) {
			done = 1;
			retry = 0;
		}
	}
	if (f2fs_compressed_file(inode))
		f2fs_destroy_compress_ctx(&cc, false);
#endif
	if (retry) {
		index = 0;
		end = -1;
		goto retry;
	}
	if (wbc->range_cyclic && !done)
		done_index = 0;
	if (wbc->range_cyclic || (range_whole && wbc->nr_to_write > 0))
		mapping->writeback_index = done_index;

	if (nwritten)
		f2fs_submit_merged_write_cond(F2FS_M_SB(mapping),
					mapping->host, NULL);
	/* submit cached bio of IPU write */
	if (bio)
		f2fs_submit_merged_ipu_write(sbi, &bio, NULL);

#ifdef CONFIG_F2FS_FS_COMPRESSION
	if (pages != pages_local)
		kfree(pages);
#endif

	return ret;
}

static int f2fs_write_cache_folios(struct address_space *mapping,
				   struct writeback_control *wbc,
				   enum iostat_type io_type)
{
	struct folio *folio = NULL;
	struct inode *inode = mapping->host;
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct f2fs_lock_context lc;
	u64 pos = 0;
	u64 end_pos = 0;
	int err = 0;
	int submitted = 0;
	int nwritten = 0;
	bool op_locked = false;
	bool node_locked = false;
	bool retry = false;

	if (get_dirty_blocks(inode) <= SM_I(sbi)->min_hot_blocks)
		set_inode_flag(inode, FI_HOT_DATA);
	else
		clear_inode_flag(inode, FI_HOT_DATA);

	while ((folio = writeback_iter(mapping, wbc, folio, &err))) {
		u64 isize;
		size_t poff;
		pgoff_t end_index;
		bool verity_in_progress;
		int folio_submitted = 0;
		bool bias_added = false;

		submitted = 0;
		err = 0;
		retry = false;

		if (atomic_read(&sbi->wb_sync_req[DATA]) &&
		    wbc->sync_mode == WB_SYNC_NONE) {
			folio_redirty_for_writepage(wbc, folio);
			/*
			 * A WB_SYNC_ALL writeback is in progress, so defer
			 * this writeback.  Mark the error as -EBUSY to let
			 * writeback_iter() stop iterating.
			 */
			err = -EBUSY;
			goto retry_out;
		}

		/*
		 * Writing back one large folio performs multiple block allocations, so
		 * best-effort balance the filesystem before writing it back.
		 */
		if (!f2fs_cp_controlled_inode(inode) &&
		    !F2FS_I(inode)->wb_task && has_not_enough_free_secs(sbi, 0, 0)) {
			folio_redirty_for_writepage(wbc, folio);
			retry = true;
			folio_unlock(folio);
			f2fs_balance_fs(sbi, true);
			folio_lock(folio);
			goto retry;
		}
retry:
		pos = folio_pos(folio);
		end_pos = pos + folio_size(folio);
		isize = i_size_read(inode);
		verity_in_progress = f2fs_verity_in_progress(inode);
		poff = 0;
		end_index = 0;

		if (retry) {

			if (unlikely(folio->mapping != mapping))
				goto retry_out;

			if (!folio_test_dirty(folio))
				goto retry_out;

			if (folio_test_writeback(folio)) {
				if (wbc->sync_mode == WB_SYNC_NONE)
					goto retry_out;
				f2fs_folio_wait_writeback(folio, true, true);
			}

			if (!folio_clear_dirty_for_io(folio))
				goto retry_out;
		}

		trace_f2fs_writepage(folio, DATA);

		/*
		 * Checked after the retry block, so that it also covers cp_error
		 * being set while the folio lock was dropped for f2fs_balance_fs()
		 * or for the trylock_op() backoff.
		 */
		switch (f2fs_wb_folio_action(sbi, inode)) {
		case F2FS_WB_REDIRTY:
			folio_redirty_for_writepage(wbc, folio);
			goto retry_out;
		case F2FS_WB_DROP:
			f2fs_folio_clear_dirty_blocks(folio, true);
			goto retry_out;
		case F2FS_WB_WRITE:
			break;
		}

		if (f2fs_cp_controlled_inode(inode)) {
			/*
			 * Quota writes need node_write to avoid block
			 * allocation during checkpoint.
			 */
			if (IS_NOQUOTA(inode)) {
				f2fs_down_read_trace(&sbi->node_write, &lc);
				node_locked = true;
			}
		} else {
			/* To avoid dealing with the complexity for one subrange is in bio
			 * while we trylock_op failed before writing another subrange.
			 * Try to lock_op before any subrange write for the folio.
			 */
			if (!f2fs_trylock_op(sbi, &lc)) {
				folio_redirty_for_writepage(wbc, folio);
				if (wbc->sync_mode != WB_SYNC_ALL)
					goto retry_out;

				retry = true;
				folio_unlock(folio);
				f2fs_io_schedule_timeout(DEFAULT_SCHEDULE_TIMEOUT);
				folio_lock(folio);
				goto retry;
			}
			op_locked = true;
		}

		if (!verity_in_progress || end_pos <= f2fs_verity_metadata_pos(inode)) {
			poff = offset_in_folio(folio, isize);
			end_index = isize >> PAGE_SHIFT;

			if (folio->index > end_index ||
			    (folio->index == end_index && poff == 0))
				goto out;

			if (end_pos > isize) {
				folio_zero_segment(folio, poff, folio_size(folio));
				end_pos = isize;
			}
		}

		if (f2fs_has_inline_data(inode)) {
			err = f2fs_write_inline_data(inode, folio);
			if (!err) {
				f2fs_folio_clear_dirty_blocks(folio, true);
				goto retry_out;
			}
			folio_redirty_for_writepage(wbc, folio);
			goto retry_out;
		}

		folio_start_writeback(folio);

		/*
		 * PG_dirty was already cleared by writeback_iter(). A single-block
		 * folio has no ffs, so its whole folio is written.
		 */
		if (f2fs_is_multiblock_folio(sbi, folio)) {
			f2fs_folio_get_write_bias(folio, end_pos - pos);
			bias_added = true;
		}

		err = f2fs_write_folio_dirty_range(folio, &submitted, wbc, io_type,
						   pos, end_pos, 0);
		folio_submitted += submitted;
		nwritten += submitted;
		if (err)
			goto out;

		/* If none of the subpages of a folio is submitted, keep the atomic flag */
		if (folio_submitted &&
		    f2fs_is_atomic_file(inode) &&
		    folio_test_f2fs_atomic(folio))
			folio_clear_f2fs_atomic(folio);

out:
		if (!err)
			f2fs_folio_clear_dirty_blocks(folio, true);
		else
			folio_redirty_for_writepage(wbc, folio);

		/*
		 * Release the bias taken above and we end writeback here if
		 * no write bio is in flight.
		 */
		if (bias_added) {
			f2fs_ffs_put_write_pending(folio, 1);
		} else if (!folio_submitted && folio_test_writeback(folio)) {
			/*
			 * Single-block folios take no bias, so end the writeback
			 * if nothing was submitted.
			 */
			folio_end_writeback(folio);
		}

retry_out:
		if (op_locked) {
			f2fs_unlock_op(sbi, &lc);
			op_locked = false;
		}

		if (node_locked) {
			f2fs_up_read_trace(&sbi->node_write, &lc);
			node_locked = false;
		}

		folio_unlock(folio);
	}

	if (nwritten)
		f2fs_submit_merged_write_cond(F2FS_M_SB(mapping), mapping->host,
					       NULL);

	/*
	 * Prevent the -EBUSY error that stopped writeback_iter() from
	 * propagating to the user.
	 */
	if (err == -EBUSY)
		err = 0;
	return err;
}

static inline bool __should_serialize_io(struct inode *inode,
					struct writeback_control *wbc)
{
	/* to avoid deadlock in path of data flush */
	if (F2FS_I(inode)->wb_task)
		return false;

	if (!S_ISREG(inode->i_mode))
		return false;
	if (IS_NOQUOTA(inode))
		return false;

	if (f2fs_is_pinned_file(inode))
		return false;
	if (f2fs_need_compress_data(inode))
		return true;
	if (wbc->sync_mode != WB_SYNC_ALL)
		return true;
	if (get_dirty_blocks(inode) >= SM_I(F2FS_I_SB(inode))->min_seq_blocks)
		return true;
	return false;
}

static inline void account_writeback(struct inode *inode, bool inc)
{
	if (!f2fs_sb_has_compression(F2FS_I_SB(inode)))
		return;

	f2fs_down_read(&F2FS_I(inode)->i_sem);
	if (inc)
		atomic_inc(&F2FS_I(inode)->writeback);
	else
		atomic_dec(&F2FS_I(inode)->writeback);
	f2fs_up_read(&F2FS_I(inode)->i_sem);
}

static inline void update_skipped_write(struct f2fs_sb_info *sbi,
						struct writeback_control *wbc)
{
	long skipped = wbc->pages_skipped;

	if (is_sbi_flag_set(sbi, SBI_ENABLE_CHECKPOINT) && skipped &&
		wbc->sync_mode == WB_SYNC_ALL)
		atomic_add(skipped, &sbi->nr_caches[F2FS_SKIPPED_WRITE]);
}

static int __f2fs_write_data_pages(struct address_space *mapping,
						struct writeback_control *wbc,
						enum iostat_type io_type)
{
	struct inode *inode = mapping->host;
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct blk_plug plug;
	int ret;
	bool locked = false;

	/* skip writing if there is no dirty page in this inode */
	if (!get_dirty_blocks(inode) && wbc->sync_mode == WB_SYNC_NONE)
		return 0;

	/* during POR, we don't need to trigger writepage at all. */
	if (unlikely(is_sbi_flag_set(sbi, SBI_POR_DOING)))
		goto skip_write;

	if (f2fs_cp_controlled_inode(inode) &&
	    wbc->sync_mode == WB_SYNC_NONE &&
	    get_dirty_blocks(inode) < nr_caches_to_skip(sbi, DATA) &&
	    f2fs_available_free_memory(sbi, DIRTY_DENTS))
		goto skip_write;

	/* skip writing in file defragment preparing stage */
	if (is_inode_flag_set(inode, FI_SKIP_WRITES))
		goto skip_write;

	trace_f2fs_writepages(mapping->host, wbc, DATA);

	/* to avoid spliting IOs due to mixed WB_SYNC_ALL and WB_SYNC_NONE */
	if (wbc->sync_mode == WB_SYNC_ALL)
		atomic_inc(&sbi->wb_sync_req[DATA]);
	else if (atomic_read(&sbi->wb_sync_req[DATA])) {
		/* to avoid potential deadlock */
		if (current->plug)
			blk_finish_plug(current->plug);
		goto skip_write;
	}

	if (__should_serialize_io(inode, wbc)) {
		mutex_lock(&sbi->writepages);
		locked = true;
	}

	account_writeback(inode, true);

	blk_start_plug(&plug);
	if (mapping_large_folio_support(mapping) ||
	    (f2fs_has_subpage_blocks(sbi) && !f2fs_compressed_file(inode)))
		ret = f2fs_write_cache_folios(mapping, wbc, io_type);
	else
		ret = f2fs_write_cache_pages(mapping, wbc, io_type);
	blk_finish_plug(&plug);

	account_writeback(inode, false);

	if (locked)
		mutex_unlock(&sbi->writepages);

	if (wbc->sync_mode == WB_SYNC_ALL)
		atomic_dec(&sbi->wb_sync_req[DATA]);
	/*
	 * if some pages were truncated, we cannot guarantee its mapping->host
	 * to detect pending bios.
	 */

	f2fs_remove_dirty_inode(inode);

	/*
	 * f2fs_write_cache_pages() has retry logic for EAGAIN case which is
	 * common when racing w/ checkpoint, so only update skipped write
	 * when ret is non-zero.
	 */
	if (ret)
		update_skipped_write(sbi, wbc);
	return ret;

skip_write:
	wbc->pages_skipped += get_dirty_blocks(inode) >>
					F2FS_LOG_BLKS_PER_PAGE(sbi);
	update_skipped_write(sbi, wbc);
	trace_f2fs_writepages(mapping->host, wbc, DATA);
	return 0;
}

static int f2fs_write_data_pages(struct address_space *mapping,
			    struct writeback_control *wbc)
{
	struct inode *inode = mapping->host;

	return __f2fs_write_data_pages(mapping, wbc,
			F2FS_I(inode)->cp_task == current ?
			FS_CP_DATA_IO : FS_DATA_IO);
}

void f2fs_write_failed(struct inode *inode, loff_t to)
{
	loff_t i_size = i_size_read(inode);

	if (IS_NOQUOTA(inode))
		return;

	/* In the fs-verity case, f2fs_end_enable_verity() does the truncate */
	if (to > i_size && !f2fs_verity_in_progress(inode)) {
		f2fs_down_write(&F2FS_I(inode)->i_gc_rwsem[WRITE]);
		filemap_invalidate_lock(inode->i_mapping);

		truncate_pagecache(inode, i_size);
		/*
		 * Atomic write doesn't allocate blocks in the original inode,
		 * which holds committed data, so don't truncate it.
		 */
		if (!f2fs_is_atomic_file(inode))
			f2fs_truncate_blocks(inode, i_size, true);

		filemap_invalidate_unlock(inode->i_mapping);
		f2fs_up_write(&F2FS_I(inode)->i_gc_rwsem[WRITE]);
	}
}

/* Fill @folio from the inline data for a write within the inline area */
static void prepare_inline_write_begin(struct inode *inode,
		struct folio *folio, struct f2fs_cached_block *ientry)
{
	f2fs_do_read_inline_data(folio, ientry);
	set_inode_flag(inode, FI_DATA_EXIST);
	if (inode->i_nlink)
		f2fs_cache_set_inline(ientry);
}

static int prepare_write_begin(struct f2fs_sb_info *sbi,
			struct folio *folio, loff_t pos, unsigned int len,
			block_t *blk_addr, bool *node_changed)
{
	struct inode *inode = folio->mapping->host;
	pgoff_t index = folio->index;
	struct dnode_of_data dn;
	struct f2fs_lock_context lc;
	struct f2fs_cached_block *ientry;
	bool locked = false;
	int flag = F2FS_GET_BLOCK_PRE_AIO;
	int err = 0;

	if (!f2fs_has_inline_data(inode) && !f2fs_compressed_file(inode) &&
	    (pos & PAGE_MASK) < i_size_read(inode) &&
	    f2fs_lookup_read_extent_cache_block(inode, index, blk_addr))
		return 0;

	/*
	 * If a whole page is being written and we already preallocated all the
	 * blocks, then there is no need to get a block address now.
	 */
	if (len == PAGE_SIZE && is_inode_flag_set(inode, FI_PREALLOCATED_ALL))
		return 0;

	/* f2fs_lock_op avoids race between write CP and convert_inline_page */
	if (f2fs_has_inline_data(inode)) {
		if (pos + len > MAX_INLINE_DATA(inode))
			flag = F2FS_GET_BLOCK_DEFAULT;
		/*
		 * it needs to cover FI_DATA_EXIST and inline data update w/
		 * node_change, otherwise concurrent checkpoint may persist
		 * inline data only w/o F2FS_DATA_EXIST.
		 */
		f2fs_map_lock(sbi, &lc, flag);
		locked = true;
	} else if ((pos & PAGE_MASK) >= i_size_read(inode)) {
		f2fs_map_lock(sbi, &lc, flag);
		locked = true;
	}

restart:
	/* check inline_data */
	ientry = f2fs_get_inode_cache(sbi, inode->i_ino);
	if (IS_ERR(ientry)) {
		err = PTR_ERR(ientry);
		goto unlock_out;
	}

	set_new_dnode(&dn, inode, ientry, ientry, 0);

	if (f2fs_has_inline_data(inode)) {
		if (pos + len <= MAX_INLINE_DATA(inode)) {
			prepare_inline_write_begin(inode, folio, ientry);
			goto out;
		}
		err = f2fs_convert_inline_folio(&dn, folio);
		if (err || dn.data_blkaddr != NULL_ADDR)
			goto out;
	}

	if (!f2fs_lookup_read_extent_cache_block(inode, index,
						 &dn.data_blkaddr)) {
		if (IS_DEVICE_ALIASING(inode)) {
			err = -ENODATA;
			goto out;
		}

		if (locked) {
			err = f2fs_reserve_block(&dn, index);
			goto out;
		}

		/* hole case */
		err = f2fs_get_dnode_of_data(&dn, index, LOOKUP_NODE);
		if (!err && dn.data_blkaddr != NULL_ADDR)
			goto out;
		f2fs_put_dnode(&dn);
		f2fs_map_lock(sbi, &lc, F2FS_GET_BLOCK_PRE_AIO);
		WARN_ON(flag != F2FS_GET_BLOCK_PRE_AIO);
		locked = true;
		goto restart;
	}
out:
	if (!err) {
		/* convert_inline_page can make node_changed */
		*blk_addr = dn.data_blkaddr;
		*node_changed = dn.node_changed;
	}
	f2fs_put_dnode(&dn);
unlock_out:
	if (locked)
		f2fs_map_unlock(sbi, &lc, flag);
	return err;
}

static int __find_data_block(struct inode *inode, pgoff_t index,
				block_t *blk_addr)
{
	struct dnode_of_data dn;
	struct f2fs_cached_block *ientry;
	int err = 0;

	ientry = f2fs_get_inode_cache(F2FS_I_SB(inode), inode->i_ino);
	if (IS_ERR(ientry))
		return PTR_ERR(ientry);

	set_new_dnode(&dn, inode, ientry, ientry, 0);

	if (!f2fs_lookup_read_extent_cache_block(inode, index,
						 &dn.data_blkaddr)) {
		/* hole case */
		err = f2fs_get_dnode_of_data(&dn, index, LOOKUP_NODE);
		if (err) {
			dn.data_blkaddr = NULL_ADDR;
			err = 0;
		}
	}
	*blk_addr = dn.data_blkaddr;
	f2fs_put_dnode(&dn);
	return err;
}

static int __reserve_data_block(struct inode *inode, pgoff_t index,
				block_t *blk_addr, bool *node_changed)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct dnode_of_data dn;
	struct f2fs_lock_context lc;
	struct f2fs_cached_block *ientry;
	int err = 0;

	f2fs_map_lock(sbi, &lc, F2FS_GET_BLOCK_PRE_AIO);

	ientry = f2fs_get_inode_cache(sbi, inode->i_ino);
	if (IS_ERR(ientry)) {
		err = PTR_ERR(ientry);
		goto unlock_out;
	}
	set_new_dnode(&dn, inode, ientry, ientry, 0);

	if (!f2fs_lookup_read_extent_cache_block(dn.inode, index,
						&dn.data_blkaddr))
		err = f2fs_reserve_block(&dn, index);

	*blk_addr = dn.data_blkaddr;
	*node_changed = dn.node_changed;
	f2fs_put_dnode(&dn);

unlock_out:
	f2fs_map_unlock(sbi, &lc, F2FS_GET_BLOCK_PRE_AIO);
	return err;
}

static int prepare_atomic_write_begin(struct f2fs_sb_info *sbi,
			struct inode *inode, pgoff_t index,
			block_t *blk_addr, bool *node_changed,
			bool check_reserved)
{
	struct inode *cow_inode = F2FS_I(inode)->cow_inode;
	int err = 0;
	block_t ori_blk_addr = NULL_ADDR;
	bool cow_has_reserved_block = false;
	bool append = F2FS_BLK_TO_BYTES(sbi, index) >= i_size_read(inode);

	/*
	 * On the first attempt, an append write can skip the COW lookup and
	 * reserve directly.  On retry, check the COW block first so the same
	 * block is not reserved and accounted twice.
	 */
	if (append && !check_reserved)
		goto reserve_block;

	/* Look for the block in COW inode first */
	err = __find_data_block(cow_inode, index, blk_addr);
	if (err)
		return err;

	if (__is_valid_data_blkaddr(*blk_addr))
		return 0;

	if (*blk_addr == NEW_ADDR)
		cow_has_reserved_block = true;

	if (append || is_inode_flag_set(inode, FI_ATOMIC_REPLACE))
		goto reserve_block;

	/* Look for the block in the original inode */
	err = __find_data_block(inode, index, &ori_blk_addr);
	if (err)
		return err;

reserve_block:
	/* Finally, we should reserve a new block in COW inode for the update */
	if (!cow_has_reserved_block) {
		err = __reserve_data_block(cow_inode, index, blk_addr,
					   node_changed);
		if (err)
			return err;
		inc_atomic_write_cnt(inode);
	}

	if (ori_blk_addr != NULL_ADDR)
		*blk_addr = ori_blk_addr;
	return 0;
}

/*
 * Drop the folio lock when a node was changed, then balance the
 * filesystem and reacquire the lock.
 *
 * Return: true if the folio became unusable while unlocked (being
 * truncated), false if the folio is still usable.
 */
static bool f2fs_balance_fs_folio_locked(struct folio *folio,
		struct address_space *mapping, bool node_changed)
{
	struct inode *inode = folio->mapping->host;
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	unsigned int orig_order;
	bool had_ffs;

	if (!node_changed || IS_NOQUOTA(inode) ||
			!has_not_enough_free_secs(sbi, 0, 0))
		return false;

	had_ffs = f2fs_folio_has_ffs(folio);
	orig_order = folio_order(folio);
	folio_unlock(folio);
	f2fs_balance_fs(sbi, true);
	folio_lock(folio);

	/*
	 * Writeback may have started on the folio during the unlock
	 * window, so wait for it before the caller proceeds.
	 */
	f2fs_folio_wait_writeback(folio, true, true);

	if (folio->mapping != mapping)
		return true;

	if (folio_order(folio) != orig_order)
		return true;

	/* large folio was released */
	if (had_ffs && !f2fs_folio_has_ffs(folio))
		return true;

	return false;
}

static int prepare_large_folio_write_begin(struct inode *inode,
					  struct folio *folio, loff_t pos,
					  unsigned int len, bool read_full,
					  bool preallocated, bool balance)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	size_t ori_off = offset_in_folio(folio, pos);
	size_t need_off = ori_off;
	int err = 0;

	/*
	 * f2fs_balance_fs_folio_locked() unlocks the folio to balance. Skip it
	 * for page_mkwrite (!@balance), which cannot unlock the folio and has
	 * called f2fs_balance_fs() before locking it.
	 */
	if (!preallocated && !IS_DEVICE_ALIASING(inode)) {
		pgoff_t first = F2FS_BYTES_TO_BLK(sbi, pos);
		pgoff_t last = F2FS_BLK_ALIGN(sbi, pos + len);
		pgoff_t idx;

		for (idx = first; idx < last; idx++) {
			block_t blkaddr = NULL_ADDR;
			bool node_changed = false;

			err = __reserve_data_block(inode, idx, &blkaddr,
						   &node_changed);
			if (err)
				return err;
			if (balance &&
			    f2fs_balance_fs_folio_locked(folio, folio->mapping,
							 node_changed))
				return -EAGAIN;
		}
	}

	f2fs_ffs_find_or_alloc(folio);

	/* Skip read if the folio is already fully uptodate or the write
	 * covers the entire folio.
	 */
	if (folio_test_uptodate(folio) ||
	    (!read_full && len == folio_size(folio)))
		return 0;

	/*
	 * Skip read if the write starts at a block boundary and reaches EOF,
	 * and zero the rest of the folio instead.
	 */
	if (!read_full && !f2fs_verity_in_progress(inode) &&
	    !(pos & F2FS_BLKSIZE_MASK(sbi)) && (pos + len) >= i_size_read(inode)) {
		size_t zoff = ori_off + len;

		if (zoff < folio_size(folio))
			folio_zero_segment(folio, zoff, folio_size(folio));
		return 0;
	}

	/* Inline data must have been converted before reaching here. */
	f2fs_bug_on(sbi, f2fs_has_inline_data(inode));

	while (find_next_valid_block(folio, ori_off,
				     &need_off, len, read_full)) {
		struct dnode_of_data dn;
		pgoff_t index = f2fs_folio_lblk(sbi, folio) +
				F2FS_BYTES_TO_BLK(sbi, need_off);
		block_t blkaddr;

		if (!f2fs_lookup_read_extent_cache_block(inode, index,
							&blkaddr)) {
			if (IS_DEVICE_ALIASING(inode))
				return -ENODATA;

			set_new_dnode(&dn, inode, NULL, NULL, 0);
			err = f2fs_get_dnode_of_data(&dn, index, LOOKUP_NODE);
			if (err)
				return err;
			blkaddr = dn.data_blkaddr;
			f2fs_put_dnode(&dn);

			if (blkaddr == NEW_ADDR) {
				size_t off = f2fs_folio_byte_offset(sbi,
								folio, index);

				folio_zero_segment(folio, off,
						   off + F2FS_BLKSIZE(sbi));
				f2fs_ffs_mark_subrange_uptodate(folio, off,
							       F2FS_BLKSIZE(sbi));
				continue;
			}
		}

		/*
		 * The read extent cache only validates the first and last
		 * block of i_ext, so check both the cached and dnode paths.
		 */
		if (!f2fs_is_valid_blkaddr(sbi, blkaddr,
					  DATA_GENERIC_ENHANCE_READ))
			return -EFSCORRUPTED;

		err = f2fs_submit_block_read_sync(inode, folio, index, blkaddr);
		if (err)
			return err;
	}

	return 0;
}

static int prepare_large_folio_atomic_write_begin(struct inode *inode,
		struct address_space *mapping, struct folio *folio, loff_t pos,
		unsigned int len, bool retried)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	size_t ori_off = offset_in_folio(folio, pos);
	pgoff_t start, end, index;
	int err = 0;

	len = min_t(unsigned int, len, folio_size(folio) - ori_off);

	f2fs_ffs_find_or_alloc(folio);

	/* Inline data must have been converted before reaching here. */
	f2fs_bug_on(sbi, f2fs_has_inline_data(inode));

	start = f2fs_folio_lblk(sbi, folio) + F2FS_BYTES_TO_BLK(sbi, ori_off);
	end = f2fs_folio_lblk(sbi, folio) +
		F2FS_BYTES_TO_BLK(sbi, ori_off + len - 1);

	for (index = start; index <= end; index++) {
		loff_t block_start = F2FS_BLK_TO_BYTES(sbi, index);
		loff_t block_end = block_start + F2FS_BLKSIZE(sbi);
		block_t blkaddr = NULL_ADDR;
		bool node_changed = false;
		size_t off = f2fs_folio_byte_offset(sbi, folio, index);

		err = prepare_atomic_write_begin(sbi, inode, index,
						&blkaddr, &node_changed,
						retried);
		if (err)
			return err;

		/* Skip read if the write covers the entire block. */
		if (pos <= block_start && pos + len >= block_end)
			goto balance;

		if (f2fs_ffs_test_blk_uptodate(folio, index))
			goto balance;

		if (blkaddr == NEW_ADDR) {
			folio_zero_segment(folio, off, off + F2FS_BLKSIZE(sbi));
			f2fs_ffs_mark_subrange_uptodate(folio, off,
							F2FS_BLKSIZE(sbi));
			goto balance;
		}

		if (!f2fs_is_valid_blkaddr(sbi, blkaddr,
					   DATA_GENERIC_ENHANCE_READ))
			return -EFSCORRUPTED;

		err = f2fs_submit_block_read_sync(inode, folio, index, blkaddr);
		if (err)
			return err;
balance:
		if (f2fs_balance_fs_folio_locked(folio, mapping, node_changed))
			return -EAGAIN;
	}

	return 0;
}

int f2fs_prepare_subpage_mkwrite(struct inode *inode, struct folio *folio,
				 loff_t pos, unsigned int len, bool need_alloc)
{
	/*
	 * mkwrite runs without inode_lock, so FI_PREALLOCATED_ALL may have
	 * been set by a concurrent write() for a different range: reserve
	 * the blocks here, unless @need_alloc is false, as for a pinned file
	 * or a compressed cluster. It calls f2fs_balance_fs() before locking
	 * the folio, which it cannot unlock here, so do not balance.
	 */
	return prepare_large_folio_write_begin(inode, folio, pos, len, true,
					       !need_alloc, false);
}

static int f2fs_write_begin(const struct kiocb *iocb,
			    struct address_space *mapping,
			    loff_t pos, unsigned len, struct folio **foliop,
			    void **fsdata)
{
	struct inode *inode = mapping->host;
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct folio *folio;
	pgoff_t index = pos >> PAGE_SHIFT;
	bool need_balance = false;
	bool retried = false;
	block_t blkaddr = NULL_ADDR;
	fgf_t fgp = FGP_LOCK | FGP_WRITE | FGP_CREAT;
	unsigned int blen;
	int err = 0;

	trace_f2fs_write_begin(inode, pos, len);

	if (!f2fs_is_checkpoint_ready(sbi)) {
		err = -ENOSPC;
		goto fail;
	}

	/*
	 * We should check this at this moment to avoid deadlock on inode page
	 * and #0 page. The locking rule for inline_data conversion should be:
	 * folio_lock(folio #0) -> folio_lock(inode_page)
	 */
	if (index != 0 || (f2fs_has_subpage_blocks(sbi) &&
			   pos + len > MAX_INLINE_DATA(inode))) {
		err = f2fs_convert_inline_inode(inode);
		if (err)
			goto fail;
	}

#ifdef CONFIG_F2FS_FS_COMPRESSION
	if (f2fs_compressed_file(inode) &&
	    !mapping_large_folio_support(inode->i_mapping)) {
		int ret;
		struct page *page;

		*fsdata = NULL;

		pgoff_t f_lblk = F2FS_BYTES_TO_BLK(sbi, pos);

		if (len == PAGE_SIZE && !(f2fs_is_atomic_file(inode)))
			goto repeat;

		ret = f2fs_prepare_compress_overwrite(inode, &page,
							f_lblk, fsdata);
		if (ret < 0) {
			err = ret;
			goto fail;
		} else if (ret) {
			*foliop = page_folio(page);
			return 0;
		}
	}
#endif

repeat:
	need_balance = false;
	/*
	 * Do not use FGP_STABLE to avoid deadlock.
	 * Will wait that below with our IO control.
	 */
	/*
	 * Inline data is carried in the first subpage.  Keep the index #0
	 * folio order-0 so that the existing inline read/convert paths
	 * (prepare_write_begin()) still apply; large folios are used from
	 * the second folio on.
	 */
	fgp |= fgf_set_order(f2fs_has_inline_data(inode) ? PAGE_SIZE : len);
	folio = f2fs_filemap_get_folio(mapping, index, fgp,
				      mapping_gfp_mask(mapping));
	if (IS_ERR(folio)) {
		err = PTR_ERR(folio);
		goto fail;
	}

	/* TODO: cluster can be compressed due to race with .writepage */

	*foliop = folio;

	/* Clamp the write length to the folio size. */
	blen = min_t(unsigned int, len,
		     folio_size(folio) - offset_in_folio(folio, pos));

	if (f2fs_has_inline_data(inode) && f2fs_is_multiblock_folio(sbi, folio)) {
		struct f2fs_lock_context lc;
		struct f2fs_cached_block *ientry;

		f2fs_map_lock(sbi, &lc, F2FS_GET_BLOCK_PRE_AIO);
		ientry = f2fs_get_inode_cache(sbi, inode->i_ino);
		if (IS_ERR(ientry)) {
			f2fs_map_unlock(sbi, &lc, F2FS_GET_BLOCK_PRE_AIO);
			err = PTR_ERR(ientry);
			goto put_folio;
		}
		prepare_inline_write_begin(inode, folio, ientry);
		f2fs_put_cache(ientry, true);
		f2fs_map_unlock(sbi, &lc, F2FS_GET_BLOCK_PRE_AIO);
		return 0;
	}

	/*
	 * Flush the cached IO of this folio before touching it, especially
	 * for the large folio prepare below which reads and updates subpage
	 * states.
	 */
	f2fs_folio_wait_writeback(folio, false, true);

	if (f2fs_is_atomic_file(inode) && !f2fs_is_multiblock_folio(sbi, folio)) {
		err = prepare_atomic_write_begin(sbi, inode, folio->index,
					&blkaddr, &need_balance, retried);
	} else if (!f2fs_is_multiblock_folio(sbi, folio)) {
		err = prepare_write_begin(sbi, folio, pos, blen,
					&blkaddr, &need_balance);
	} else if (f2fs_is_atomic_file(inode)) {
		err = prepare_large_folio_atomic_write_begin(inode,
					mapping, folio, pos, len, retried);
	} else {
		err = prepare_large_folio_write_begin(inode, folio, pos, blen,
				false,
				is_inode_flag_set(inode, FI_PREALLOCATED_ALL),
				true);
	}
	if (err) {
		if (err == -EAGAIN) {
			retried = true;
			f2fs_folio_put(folio, true);
			goto repeat;
		}
		goto put_folio;
	}

	if (f2fs_balance_fs_folio_locked(folio, mapping, need_balance)) {
		retried = true;
		f2fs_folio_put(folio, true);
		goto repeat;
	}

	if (f2fs_is_multiblock_folio(sbi, folio))
		return 0;

	if (blen == folio_size(folio) || folio_test_uptodate(folio))
		return 0;

	if (!(pos & (PAGE_SIZE - 1)) && (pos + len) >= i_size_read(inode) &&
	    !f2fs_verity_in_progress(inode)) {
		folio_zero_segment(folio, len, folio_size(folio));
		return 0;
	}

	if (blkaddr == NEW_ADDR) {
		folio_zero_segment(folio, 0, folio_size(folio));
		folio_mark_uptodate(folio);
	} else {
		if (!f2fs_is_valid_blkaddr(sbi, blkaddr,
				DATA_GENERIC_ENHANCE_READ)) {
			err = -EFSCORRUPTED;
			goto put_folio;
		}
		/*
		 * Although the block may be stored in the COW inode, the folio
		 * belongs to @inode and its data was encrypted (or not) using
		 * @inode's context (see f2fs_set_bio_crypt_ctx()).  Read with
		 * @inode so the post-read decryption decision matches the
		 * folio's owner; otherwise an unencrypted @inode whose COW inode
		 * is encrypted hits a NULL ->i_crypt_info on decryption.
		 */
		f2fs_submit_block_read(inode,
				       NULL, /* can't write to fsverity files */
				       folio, index, blkaddr, 0, true);

		folio_lock(folio);
		if (unlikely(folio->mapping != mapping)) {
			folio_unlock(folio);
			folio_put(folio);
			goto repeat;
		}
		if (unlikely(!folio_test_uptodate(folio))) {
			err = -EIO;
			goto put_folio;
		}
	}
	return 0;

put_folio:
	f2fs_folio_put(folio, true);
fail:
	f2fs_write_failed(inode, pos + len);
	return err;
}

static int f2fs_write_end(const struct kiocb *iocb,
			struct address_space *mapping,
			loff_t pos, unsigned len, unsigned copied,
			struct folio *folio, void *fsdata)
{
	struct inode *inode = folio->mapping->host;
	loff_t old_size = i_size_read(inode);

	trace_f2fs_write_end(inode, pos, len, copied);

	/*
	 * If a short copy happens on a folio that isn't uptodate, we treat
	 * it with zero copied and let generic_perform_write() try to copy
	 * data again through copied=0.
	 */
	if (!folio_test_uptodate(folio)) {
		if (unlikely(copied != len)) {
			copied = 0;
		} else if (f2fs_is_multiblock_folio(F2FS_I_SB(inode), folio) &&
			   !f2fs_has_inline_data(inode)) {
			f2fs_ffs_mark_subrange_uptodate(folio,
					offset_in_folio(folio, pos), len);
		} else {
			/* This should be come from len == PAGE_SIZE */
			folio_mark_uptodate(folio);
		}
	}

#ifdef CONFIG_F2FS_FS_COMPRESSION
	/* overwrite compressed file */
	if (f2fs_compressed_file(inode) && fsdata) {
		f2fs_compress_write_end(inode, fsdata,
				f2fs_folio_lblk(F2FS_I_SB(inode), folio), copied);
		f2fs_update_time(F2FS_I_SB(inode), REQ_TIME);

		if (pos + copied > i_size_read(inode) &&
				!f2fs_verity_in_progress(inode))
			f2fs_i_size_write(inode, pos + copied);
		if (i_size_read(inode) > old_size)
			pagecache_isize_extended(inode, old_size, pos);
		return copied;
	}
#endif

	if (!copied)
		goto unlock_out;

	if (f2fs_is_multiblock_folio(F2FS_I_SB(inode), folio) &&
	    !f2fs_has_inline_data(inode))
		f2fs_ffs_mark_subrange_dirty(folio, offset_in_folio(folio, pos),
								   copied);
	f2fs_folio_mark_dirty(folio);

	if (f2fs_is_atomic_file(inode))
		folio_set_f2fs_atomic(folio);

	if (pos + copied > i_size_read(inode) &&
	    !f2fs_verity_in_progress(inode)) {
		f2fs_i_size_write(inode, pos + copied);
		if (f2fs_is_atomic_file(inode))
			f2fs_i_size_write(F2FS_I(inode)->cow_inode,
					pos + copied);
	}
unlock_out:
	f2fs_folio_put(folio, true);
	f2fs_update_time(F2FS_I_SB(inode), REQ_TIME);

	/*
	 * The folio straddling the old EOF may still be mapped writable, and
	 * the blocks between the old EOF and pos in it are not prepared.
	 * Write-protect it so that mmap stores to them fault.
	 */
	if (i_size_read(inode) > old_size)
		pagecache_isize_extended(inode, old_size, pos);
	return copied;
}

void f2fs_invalidate_folio(struct folio *folio, size_t offset, size_t length)
{
	struct inode *inode = folio->mapping->host;
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);

	if (offset || length != folio_size(folio)) {
		size_t clear_start = round_up(offset, F2FS_BLKSIZE(sbi));
		size_t clear_end = round_down(offset + length, F2FS_BLKSIZE(sbi));
		size_t clear_length;
		bool dirty;

		/*
		 * If the truncated range falls within a single subpage, no
		 * subpage state needs to be cleared. The folio of an inline
		 * inode has no subpage state; its uptodate flag tells that the
		 * inline data was loaded, so it must not be cleared.
		 */
		if (clear_start >= clear_end ||
		    !f2fs_is_multiblock_folio(sbi, folio) ||
		    f2fs_has_inline_data(inode))
			return;

		clear_length = clear_end - clear_start;
		dirty = f2fs_ffs_clear_subrange_dirty_and_test(folio,
						clear_start, clear_length);
		f2fs_ffs_clear_subrange_uptodate(folio, clear_start,
						 clear_length);

		/*
		 * If the truncated subrange happens to clear the remaining
		 * dirty bitmap of the whole folio, cancel the folio-level
		 * dirty state.
		 */
		if (!dirty && folio_test_dirty(folio)) {
			f2fs_remove_dirty_inode(inode);
			f2fs_clear_page_cache_dirty_tag(folio);
			folio_cancel_dirty(folio);
		}
		if (!dirty && !folio_test_writeback(folio))
			folio_clear_f2fs_gcing(folio);
		return;
	}

	if (f2fs_folio_has_ffs(folio) || folio_test_dirty(folio)) {
		f2fs_folio_clear_dirty_blocks(folio, true);
		f2fs_remove_dirty_inode(inode);
	}

	folio_cancel_dirty(folio);
	ffs_detach_free(folio);
}

bool f2fs_release_folio(struct folio *folio, gfp_t wait)
{
	/* If this is dirty folio, keep private data */
	if (folio_test_dirty(folio))
		return false;

	/*
	 * The folio state holds the uptodate state of the blocks of a folio
	 * that is not fully uptodate. Keep it while the folio has users other
	 * than the caller, e.g. a dentry lookup that parses a block without
	 * the folio lock, so that the block is not read again under them.
	 */
	if (f2fs_folio_has_ffs(folio) && !folio_test_uptodate(folio) &&
	    folio_ref_count(folio) > folio_expected_ref_count(folio) + 1)
		return false;

	ffs_detach_free(folio);
	return true;
}

static bool __f2fs_dirty_data_folio(struct address_space *mapping,
		struct folio *folio)
{
	struct inode *inode = mapping->host;
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);

	trace_f2fs_set_page_dirty(folio, DATA);

	if (!folio_test_uptodate(folio)) {
		bool uptodate = true;

		if (f2fs_folio_has_ffs(folio)) {
			struct f2fs_folio_state *ffs = folio->private;
			unsigned int nr_blocks = f2fs_blocks_per_folio(sbi, folio);
			unsigned long flags;

			spin_lock_irqsave(&ffs->state_lock, flags);
			uptodate = bitmap_full(ffs->state, nr_blocks) &&
				   !ffs->read_blocks_pending;
			spin_unlock_irqrestore(&ffs->state_lock, flags);
		}
		if (uptodate)
			folio_mark_uptodate(folio);
	}
	BUG_ON(folio_test_swapcache(folio));

	if (filemap_dirty_folio(mapping, folio)) {
		f2fs_update_dirty_folio(inode, folio);
		return true;
	}
	return false;
}

/*
 * Dirty @folio for an update made by f2fs itself, which has marked the
 * dirty blocks of a multi-block folio with f2fs_ffs_mark_subrange_dirty().
 */
bool f2fs_folio_mark_dirty(struct folio *folio)
{
	return __f2fs_dirty_data_folio(folio->mapping, folio);
}

/*
 * mm dirtied @folio without telling which blocks were modified, e.g. through
 * a writable mapping or a pinned page: mark its uptodate blocks within EOF
 * dirty.
 */
static void f2fs_ffs_mark_uptodate_blocks_dirty(struct inode *inode,
						struct folio *folio)
{
	struct f2fs_folio_state *ffs = folio->private;
	unsigned int nr_blocks = f2fs_blocks_per_folio(F2FS_I_SB(inode), folio);
	unsigned int valid_blocks = f2fs_folio_valid_blocks(inode, folio);
	unsigned int i, set = 0;
	unsigned long flags;

	spin_lock_irqsave(&ffs->state_lock, flags);
	for (i = 0; i < valid_blocks; i++) {
		if (test_bit(i, ffs->state) &&
		    !__test_and_set_bit(nr_blocks + i, ffs->state))
			set++;
	}
	spin_unlock_irqrestore(&ffs->state_lock, flags);

	if (set)
		f2fs_account_dirty_blocks(inode, set);
}

static bool f2fs_dirty_data_folio(struct address_space *mapping,
		struct folio *folio)
{
	struct inode *inode = mapping->host;

	if (f2fs_folio_has_ffs(folio))
		f2fs_ffs_mark_uptodate_blocks_dirty(inode, folio);
	else
		/* A folio state is attached under the folio lock. */
		WARN_ON_ONCE(!folio_test_locked(folio) &&
			f2fs_is_multiblock_folio(F2FS_I_SB(inode), folio));
	return __f2fs_dirty_data_folio(mapping, folio);
}


static sector_t f2fs_bmap_compress(struct inode *inode, sector_t block)
{
#ifdef CONFIG_F2FS_FS_COMPRESSION
	struct dnode_of_data dn;
	sector_t start_idx, blknr = 0;
	int ret;

	start_idx = round_down(block, F2FS_I(inode)->i_cluster_size);

	set_new_dnode(&dn, inode, NULL, NULL, 0);
	ret = f2fs_get_dnode_of_data(&dn, start_idx, LOOKUP_NODE);
	if (ret)
		return 0;

	if (dn.data_blkaddr != COMPRESS_ADDR) {
		dn.ofs_in_node += block - start_idx;
		blknr = f2fs_data_blkaddr(&dn);
		if (!__is_valid_data_blkaddr(blknr))
			blknr = 0;
	}

	f2fs_put_dnode(&dn);
	return blknr;
#else
	return 0;
#endif
}


static sector_t f2fs_bmap(struct address_space *mapping, sector_t block)
{
	struct inode *inode = mapping->host;
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	sector_t blknr = 0;

	if (f2fs_has_inline_data(inode))
		goto out;

	/* make sure allocating whole blocks */
	if (mapping_tagged(mapping, PAGECACHE_TAG_DIRTY))
		filemap_write_and_wait(mapping);

	/* Block number less than F2FS MAX BLOCKS */
	if (unlikely(block >= max_file_blocks(sbi, inode)))
		goto out;

	if (f2fs_compressed_file(inode)) {
		blknr = f2fs_bmap_compress(inode, block);
	} else {
		struct f2fs_map_blocks map;

		memset(&map, 0, sizeof(map));
		map.m_lblk = block;
		map.m_len = 1;
		map.m_next_blkofs = NULL;
		map.m_seg_type = NO_CHECK_TYPE;

		if (!f2fs_map_blocks(inode, &map, F2FS_GET_BLOCK_BMAP))
			blknr = map.m_pblk;
	}
out:
	trace_f2fs_bmap(inode, block, blknr);
	return blknr;
}

#ifdef CONFIG_SWAP
static int f2fs_migrate_blocks(struct inode *inode, block_t start_blk,
							unsigned int blkcnt)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	unsigned int blkofs;
	unsigned int blk_per_sec = BLKS_PER_SEC(sbi);
	unsigned int end_blk = start_blk + blkcnt - 1;
	unsigned int secidx = start_blk / blk_per_sec;
	unsigned int end_sec;
	int ret = 0;

	if (!blkcnt)
		return 0;
	end_sec = end_blk / blk_per_sec;

	f2fs_down_write(&F2FS_I(inode)->i_gc_rwsem[WRITE]);
	filemap_invalidate_lock(inode->i_mapping);

	set_inode_flag(inode, FI_ALIGNED_WRITE);
	set_inode_flag(inode, FI_OPU_WRITE);

	for (; secidx <= end_sec; secidx++) {
		unsigned int blkofs_end = secidx == end_sec ?
				end_blk % blk_per_sec : blk_per_sec - 1;

		f2fs_down_write(&sbi->pin_sem);

		ret = f2fs_allocate_pinning_section(sbi);
		if (ret) {
			f2fs_up_write(&sbi->pin_sem);
			break;
		}

		set_inode_flag(inode, FI_SKIP_WRITES);

		for (blkofs = 0; blkofs <= blkofs_end; blkofs++) {
			struct folio *folio;
			unsigned int blkidx = secidx * blk_per_sec + blkofs;

			folio = f2fs_get_lock_data_folio(inode, blkidx, true);
			if (IS_ERR(folio)) {
				f2fs_up_write(&sbi->pin_sem);
				ret = PTR_ERR(folio);
				goto done;
			}

			f2fs_ffs_mark_subrange_dirty(folio,
				f2fs_folio_byte_offset(sbi, folio, blkidx),
				F2FS_BLKSIZE(sbi));
			f2fs_folio_mark_dirty(folio);
			f2fs_folio_put(folio, true);
		}

		clear_inode_flag(inode, FI_SKIP_WRITES);

		ret = filemap_fdatawrite(inode->i_mapping);

		f2fs_up_write(&sbi->pin_sem);

		if (ret)
			break;
	}

done:
	clear_inode_flag(inode, FI_SKIP_WRITES);
	clear_inode_flag(inode, FI_OPU_WRITE);
	clear_inode_flag(inode, FI_ALIGNED_WRITE);

	filemap_invalidate_unlock(inode->i_mapping);
	f2fs_up_write(&F2FS_I(inode)->i_gc_rwsem[WRITE]);

	return ret;
}

static int check_swap_activate(struct swap_info_struct *sis,
				struct file *swap_file, sector_t *span)
{
	struct address_space *mapping = swap_file->f_mapping;
	struct inode *inode = mapping->host;
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	unsigned int blks_per_page = F2FS_BLKS_PER_PAGE(sbi);
	block_t cur_lblock;
	block_t last_lblock;
	block_t max_lblock;
	block_t pblock;
	block_t lowest_pblock = -1;
	block_t highest_pblock = 0;
	int nr_extents = 0;
	unsigned int nr_pblocks;
	unsigned int blks_per_sec = BLKS_PER_SEC(sbi);
	unsigned int not_aligned = 0;
	int ret = 0;

	/*
	 * Map all the blocks into the extent list.  This code doesn't try
	 * to be very smart.
	 */
	cur_lblock = 0;
	/* swap uses whole pages only; ignore a partial tail page */
	last_lblock = round_down(F2FS_BYTES_TO_BLK(sbi, i_size_read(inode)),
				 blks_per_page);
	max_lblock = min_t(u64, last_lblock, (u64)sis->max * blks_per_page);

	while (cur_lblock < max_lblock) {
		struct f2fs_map_blocks map;
		bool last_extent = false;
retry:
		cond_resched();

		memset(&map, 0, sizeof(map));
		map.m_lblk = cur_lblock;
		map.m_len = last_lblock - cur_lblock;
		map.m_next_blkofs = NULL;
		map.m_next_extent = NULL;
		map.m_seg_type = NO_CHECK_TYPE;
		map.m_may_create = false;

		ret = f2fs_map_blocks(inode, &map, F2FS_GET_BLOCK_FIEMAP);
		if (ret)
			goto out;

		/* hole */
		if (!(map.m_flags & F2FS_MAP_FLAGS)) {
			f2fs_err(sbi, "Swapfile has holes");
			ret = -EINVAL;
			goto out;
		}

		pblock = map.m_pblk;
		nr_pblocks = map.m_len;

		if (!last_extent &&
			((pblock - SM_I(sbi)->main_blkaddr) % blks_per_sec ||
			nr_pblocks % blks_per_sec ||
			f2fs_is_sequential_zone_area(sbi, pblock))) {
			not_aligned++;

			nr_pblocks = roundup(nr_pblocks, blks_per_sec);
			if (cur_lblock + nr_pblocks > max_lblock)
				nr_pblocks -= blks_per_sec;

			/* this extent is last one */
			if (!nr_pblocks) {
				nr_pblocks = last_lblock - cur_lblock;
				last_extent = true;
			}

			ret = f2fs_migrate_blocks(inode, cur_lblock,
							nr_pblocks);
			if (ret) {
				if (ret == -ENOENT)
					ret = -EINVAL;
				goto out;
			}

			/* lookup block mapping info after block migration */
			goto retry;
		}

		if (cur_lblock + nr_pblocks >= max_lblock)
			nr_pblocks = max_lblock - cur_lblock;

		if (pblock % blks_per_page || nr_pblocks % blks_per_page) {
			f2fs_err(sbi, "Swapfile extent is not aligned to PAGE_SIZE");
			ret = -EINVAL;
			goto out;
		}

		if (cur_lblock) {	/* exclude the header page */
			if (pblock / blks_per_page < lowest_pblock)
				lowest_pblock = pblock / blks_per_page;
			if ((pblock + nr_pblocks) / blks_per_page - 1 > highest_pblock)
				highest_pblock = (pblock + nr_pblocks) / blks_per_page - 1;
		}

		/*
		 * We found a PAGE_SIZE-length, PAGE_SIZE-aligned run of blocks
		 */
		ret = add_swap_extent(sis, cur_lblock / blks_per_page,
				      nr_pblocks / blks_per_page,
				      pblock / blks_per_page);
		if (ret < 0)
			goto out;
		nr_extents += ret;
		cur_lblock += nr_pblocks;
	}
	ret = nr_extents;
	*span = 1 + highest_pblock - lowest_pblock;
	if (cur_lblock == 0)
		cur_lblock = blks_per_page;	/* force Empty message */
	sis->max = cur_lblock / blks_per_page;
	sis->pages = sis->max - 1;
out:
	if (not_aligned)
		f2fs_warn(sbi, "Swapfile (%u) is not align to section: 1) creat(), 2) ioctl(F2FS_IOC_SET_PIN_FILE), 3) fallocate(%lu * N)",
			  not_aligned,
			  (unsigned long)blks_per_sec * F2FS_BLKSIZE(sbi));
	return ret;
}

static int f2fs_swap_activate(struct swap_info_struct *sis, struct file *file,
				sector_t *span)
{
	struct inode *inode = file_inode(file);
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	int ret;

	if (!S_ISREG(inode->i_mode))
		return -EINVAL;

	if (f2fs_readonly(sbi->sb))
		return -EROFS;

	if (f2fs_lfs_mode(sbi) && !f2fs_sb_has_blkzoned(sbi)) {
		f2fs_err(sbi, "Swapfile not supported in LFS mode");
		return -EINVAL;
	}

	ret = f2fs_convert_inline_inode(inode);
	if (ret)
		return ret;

	if (!f2fs_disable_compressed_file(inode))
		return -EINVAL;

	ret = filemap_fdatawrite(inode->i_mapping);
	if (ret < 0)
		return ret;

	f2fs_precache_extents(inode);

	ret = check_swap_activate(sis, file, span);
	if (ret < 0)
		return ret;

	stat_inc_swapfile_inode(inode);
	set_inode_flag(inode, FI_PIN_FILE);
	f2fs_update_time(sbi, REQ_TIME);
	return ret;
}

static void f2fs_swap_deactivate(struct file *file)
{
	struct inode *inode = file_inode(file);

	stat_dec_swapfile_inode(inode);
	clear_inode_flag(inode, FI_PIN_FILE);
}
#else
static int f2fs_swap_activate(struct swap_info_struct *sis, struct file *file,
				sector_t *span)
{
	return -EOPNOTSUPP;
}

static void f2fs_swap_deactivate(struct file *file)
{
}
#endif

static bool f2fs_is_partially_uptodate(struct folio *folio, size_t from,
				       size_t count)
{
	struct inode *inode = folio->mapping->host;
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct f2fs_folio_state *ffs;
	unsigned int first, last, i;

	if (folio_test_uptodate(folio))
		return true;

	if (f2fs_has_inline_data(inode) || !f2fs_is_multiblock_folio(sbi, folio))
		return false;

	if (!f2fs_folio_has_ffs(folio))
		return false;

	if (from >= folio_size(folio))
		return false;

	count = min_t(size_t, folio_size(folio) - from, count);
	if (!count)
		return false;

	first = F2FS_BYTES_TO_BLK(sbi, from);
	last = F2FS_BYTES_TO_BLK(sbi, from + count - 1);

	ffs = folio->private;

	for (i = first; i <= last; i++) {
		if (!test_bit(i, ffs->state))
			return false;
	}

	return true;
}

const struct address_space_operations f2fs_dblock_aops = {
	.read_folio	= f2fs_read_data_folio,
	.readahead	= f2fs_readahead,
	.writepages	= f2fs_write_data_pages,
	.write_begin	= f2fs_write_begin,
	.write_end	= f2fs_write_end,
	.dirty_folio	= f2fs_dirty_data_folio,
	.migrate_folio	= filemap_migrate_folio,
	.invalidate_folio = f2fs_invalidate_folio,
	.release_folio	= f2fs_release_folio,
	.error_remove_folio = generic_error_remove_folio,
	.is_partially_uptodate = f2fs_is_partially_uptodate,
	.bmap		= f2fs_bmap,
	.swap_activate  = f2fs_swap_activate,
	.swap_deactivate = f2fs_swap_deactivate,
};

void f2fs_clear_page_cache_dirty_tag(struct folio *folio)
{
	struct address_space *mapping = folio->mapping;
	unsigned long flags;

	xa_lock_irqsave(&mapping->i_pages, flags);
	__xa_clear_mark(&mapping->i_pages, folio->index,
						PAGECACHE_TAG_DIRTY);
	__xa_clear_mark(&mapping->i_pages, folio->index,
						PAGECACHE_TAG_TOWRITE);
	xa_unlock_irqrestore(&mapping->i_pages, flags);
}

int __init f2fs_init_post_read_processing(void)
{
	bio_post_read_ctx_cache =
		kmem_cache_create("f2fs_bio_post_read_ctx",
				  sizeof(struct bio_post_read_ctx), 0, 0, NULL);
	if (!bio_post_read_ctx_cache)
		goto fail;
	bio_post_read_ctx_pool =
		mempool_create_slab_pool(NUM_PREALLOC_POST_READ_CTXS,
					 bio_post_read_ctx_cache);
	if (!bio_post_read_ctx_pool)
		goto fail_free_cache;
	return 0;

fail_free_cache:
	kmem_cache_destroy(bio_post_read_ctx_cache);
fail:
	return -ENOMEM;
}

void f2fs_destroy_post_read_processing(void)
{
	mempool_destroy(bio_post_read_ctx_pool);
	kmem_cache_destroy(bio_post_read_ctx_cache);
}

int f2fs_init_wq(struct f2fs_sb_info *sbi)
{
	sbi->wq = alloc_workqueue("f2fs_wq", WQ_UNBOUND | WQ_HIGHPRI,
				  num_online_cpus());
	if (!sbi->wq)
		return -ENOMEM;

	sbi->evict_wq = alloc_workqueue("f2fs_evict_wq",
			WQ_UNBOUND | WQ_HIGHPRI, num_online_cpus());
	if (!sbi->evict_wq) {
		destroy_workqueue(sbi->wq);
		return -ENOMEM;
	}
	return 0;
}

void f2fs_destroy_wq(struct f2fs_sb_info *sbi)
{
	if (sbi->wq)
		destroy_workqueue(sbi->wq);
	if (sbi->evict_wq)
		destroy_workqueue(sbi->evict_wq);
}

int __init f2fs_init_bio_entry_cache(void)
{
	bio_entry_slab = f2fs_kmem_cache_create("f2fs_bio_entry_slab",
			sizeof(struct bio_entry));

	if (!bio_entry_slab)
		return -ENOMEM;

	return 0;
}

void f2fs_destroy_bio_entry_cache(void)
{
	kmem_cache_destroy(bio_entry_slab);
}

static int f2fs_iomap_begin(struct inode *inode, loff_t offset, loff_t length,
			    unsigned int flags, struct iomap *iomap,
			    struct iomap *srcmap)
{
	struct f2fs_sb_info *sbi = F2FS_I_SB(inode);
	struct f2fs_map_blocks map = { NULL, };
	const unsigned int dio_write_flags = IOMAP_WRITE | IOMAP_DIRECT;
	struct f2fs_dio_write *dio_write = NULL;
	pgoff_t next_blkofs = 0;
	int err;

	if ((flags & dio_write_flags) == dio_write_flags)
		dio_write = container_of(iomap, struct iomap_iter, iomap)->private;

	map.m_lblk = F2FS_BYTES_TO_BLK(sbi, offset);
	map.m_len = F2FS_BYTES_TO_BLK(sbi, offset + length - 1) -
							map.m_lblk + 1;
	map.m_next_blkofs = &next_blkofs;
	map.m_seg_type = f2fs_rw_hint_to_seg_type(F2FS_I_SB(inode),
						inode->i_write_hint);
	if (dio_write) {
		map.m_last_pblk = dio_write->last_pblk;
		dio_write->last_pblk = NULL_ADDR;
	}

	/*
	 * If the blocks being overwritten are already allocated,
	 * f2fs_map_lock and f2fs_balance_fs are not necessary.
	 */
	if ((flags & IOMAP_WRITE) &&
		!__f2fs_overwrite_io(inode, offset, length, true))
		map.m_may_create = true;

	err = f2fs_map_blocks(inode, &map, F2FS_GET_BLOCK_DIO);
	if (err)
		return err;

	iomap->offset = F2FS_BLK_TO_BYTES(sbi, map.m_lblk);

	/*
	 * Sometimes I/O to an encrypted file has to be broken up to guarantee
	 * DUN contiguity.  Handle this by limiting the length of the mapping
	 * returned.
	 */
	map.m_len = fscrypt_limit_io_blocks(inode, map.m_lblk, map.m_len);

	/*
	 * We should never see delalloc or compressed extents here based on
	 * prior flushing and checks.
	 */
	if (WARN_ON_ONCE(map.m_pblk == COMPRESS_ADDR))
		return -EINVAL;

	if (map.m_flags & F2FS_MAP_MAPPED) {
		if (WARN_ON_ONCE(map.m_pblk == NEW_ADDR))
			return -EINVAL;

		iomap->length = F2FS_BLK_TO_BYTES(sbi, map.m_len);
		iomap->type = IOMAP_MAPPED;
		iomap->flags |= IOMAP_F_MERGED;
		iomap->bdev = map.m_bdev;
		iomap->addr = F2FS_BLK_TO_BYTES(sbi, map.m_pblk);

		if (dio_write)
			dio_write->last_pblk = map.m_last_pblk;
	} else {
		if (flags & IOMAP_WRITE)
			return -ENOTBLK;

		if (map.m_pblk == NULL_ADDR) {
			iomap->length = F2FS_BLK_TO_BYTES(sbi, next_blkofs) -
							iomap->offset;
			iomap->type = IOMAP_HOLE;
		} else if (map.m_pblk == NEW_ADDR) {
			iomap->length = F2FS_BLK_TO_BYTES(sbi, map.m_len);
			iomap->type = IOMAP_UNWRITTEN;
		} else {
			f2fs_bug_on(F2FS_I_SB(inode), 1);
		}
		iomap->addr = IOMAP_NULL_ADDR;
	}

	if (map.m_flags & F2FS_MAP_NEW)
		iomap->flags |= IOMAP_F_NEW;
	if ((inode_state_read_once(inode) & I_DIRTY_DATASYNC) ||
	    offset + length > i_size_read(inode))
		iomap->flags |= IOMAP_F_DIRTY;

	return 0;
}

DEFINE_IOMAP_ITER_NEXT(f2fs_iomap_next, f2fs_iomap_begin);
