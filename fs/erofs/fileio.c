// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2024, Alibaba Cloud
 * Copyright 2026 Docker, Inc.
 */
#include "internal.h"
#include <trace/events/erofs.h>

struct erofs_fileio_rq {
	struct kiocb iocb;
	struct super_block *sb;
	refcount_t ref;
	/* must be last: inline bvecs follow the bio */
	struct bio bio;
};

static struct bio_set erofs_fileio_bioset;

struct erofs_fileio {
	struct erofs_map_blocks map;
	struct erofs_map_dev dev;
	struct erofs_fileio_rq *rq;
};

static void erofs_fileio_ki_complete(struct kiocb *iocb, long ret)
{
	struct erofs_fileio_rq *rq =
			container_of(iocb, struct erofs_fileio_rq, iocb);
	struct folio_iter fi;

	if (ret >= 0 && ret != rq->bio.bi_iter.bi_size)
		ret = -EIO;
	if (!rq->bio.bi_end_io) {
		bio_for_each_folio_all(fi, &rq->bio) {
			DBG_BUGON(folio_test_uptodate(fi.folio));
			iomap_finish_folio_read(fi.folio, fi.offset, fi.length,
						ret < 0 ? ret : 0);
		}
	} else if (ret < 0 && !rq->bio.bi_status) {
		rq->bio.bi_status = errno_to_blk_status(ret);
	}
	bio_endio(&rq->bio);
	if (refcount_dec_and_test(&rq->ref))
		bio_put(&rq->bio);
}

static void erofs_fileio_rq_submit(struct erofs_fileio_rq *rq)
{
	struct iov_iter iter;
	ssize_t ret;

	if (!rq)
		return;
	rq->iocb.ki_pos = rq->bio.bi_iter.bi_sector << SECTOR_SHIFT;
	rq->iocb.ki_ioprio = get_current_ioprio();
	rq->iocb.ki_complete = erofs_fileio_ki_complete;
	if (test_opt(&EROFS_SB(rq->sb)->opt, DIRECT_IO) &&
	    rq->iocb.ki_filp->f_mode & FMODE_CAN_ODIRECT)
		rq->iocb.ki_flags = IOCB_DIRECT;
	iov_iter_bvec(&iter, ITER_DEST, rq->bio.bi_io_vec, rq->bio.bi_vcnt,
		      rq->bio.bi_iter.bi_size);
	scoped_with_creds(rq->iocb.ki_filp->f_cred)
		ret = vfs_iocb_iter_read(rq->iocb.ki_filp, &rq->iocb, &iter);
	if (ret != -EIOCBQUEUED)
		erofs_fileio_ki_complete(&rq->iocb, ret);
	if (refcount_dec_and_test(&rq->ref))
		bio_put(&rq->bio);
}

static struct erofs_fileio_rq *erofs_fileio_rq_alloc(struct super_block *sb,
		struct file *file, unsigned short nr_vecs)
{
	struct bio *bio = bio_alloc_bioset(NULL, nr_vecs, REQ_OP_READ,
					   GFP_NOIO, &erofs_fileio_bioset);
	struct erofs_fileio_rq *rq =
			container_of(bio, struct erofs_fileio_rq, bio);

	memset(rq, 0, offsetof(struct erofs_fileio_rq, bio));
	rq->iocb.ki_filp = file;
	rq->sb = sb;
	refcount_set(&rq->ref, 2);
	return rq;
}

struct bio *erofs_fileio_bio_alloc(struct erofs_map_dev *mdev)
{
	return &erofs_fileio_rq_alloc(mdev->m_sb, mdev->m_dif->file,
				      BIO_MAX_VECS)->bio;
}

void erofs_fileio_submit_bio(struct bio *bio)
{
	erofs_fileio_rq_submit(container_of(bio, struct erofs_fileio_rq, bio));
}

static void erofs_fileio_iomap_submit_read(const struct iomap_iter *iter,
		struct iomap_read_folio_ctx *ctx)
{
	erofs_fileio_rq_submit((struct erofs_fileio_rq *)ctx->read_ctx);
	ctx->read_ctx = NULL;
}

static int erofs_fileio_iomap_read_folio_range(const struct iomap_iter *iter,
		struct iomap_read_folio_ctx *ctx, size_t plen)
{
	struct erofs_iomap_iter_ctx *iter_ctx = iter->private;
	struct folio *folio = ctx->cur_folio;
	struct erofs_fileio_rq *rq = ctx->read_ctx;
	sector_t sector = iomap_sector(&iter->iomap, iter->pos);

	if (!rq || bio_end_sector(&rq->bio) != sector ||
	    !bio_add_folio(&rq->bio, folio, plen,
			   offset_in_folio(folio, iter->pos))) {
		struct super_block *sb = iter_ctx->realinode->i_sb;
		struct erofs_device_info *dif = iter->iomap.private;
		unsigned int nr_vecs = DIV_ROUND_UP(iomap_length(iter),
						    PAGE_SIZE);

		/* submit the existing range if there was one. */
		if (ctx->read_ctx)
			erofs_fileio_iomap_submit_read(iter, ctx);
		rq = erofs_fileio_rq_alloc(sb, dif->file, bio_max_segs(nr_vecs));
		rq->bio.bi_iter.bi_sector = sector;
		bio_add_folio_nofail(&rq->bio, folio, plen,
				offset_in_folio(folio, iter->pos));
		ctx->read_ctx = rq;
		ctx->read_ctx_file_offset = iter->pos;
	}
	return 0;
}

const struct iomap_read_ops erofs_fileio_iomap_read_ops = {
	.read_folio_range	= erofs_fileio_iomap_read_folio_range,
	.submit_read		= erofs_fileio_iomap_submit_read,
};

static void erofs_fileio_meta_endio(struct bio *bio)
{
	bool uptodate = !bio->bi_status;
	struct folio_iter fi;

	bio_for_each_folio_all(fi, bio)
		folio_end_read(fi.folio, uptodate);
}

int erofs_read_meta_folio(struct file *file, struct folio *folio)
{
	struct erofs_fileio io = {
		.dev = { .m_pa = folio_pos(folio), },
	};
	struct inode *inode = folio_inode(folio);
	size_t len = folio_size(folio);
	loff_t pos, isize;
	int err;

	err = erofs_map_dev(inode->i_sb, &io.dev);
	if (err)
		return err;

	pos = io.dev.m_dif->fsoff + io.dev.m_pa;
	isize = i_size_read(file_inode(io.dev.m_dif->file));
	if (pos + folio_size(folio) > isize) {
		len = isize > pos ? isize - pos : 0;
		folio_zero_segment(folio, len, folio_size(folio));
		if (!len) {
			folio_end_read(folio, true);
			return 0;
		}
	}

	io.rq = erofs_fileio_rq_alloc(inode->i_sb, io.dev.m_dif->file, 1);
	io.rq->bio.bi_end_io = erofs_fileio_meta_endio;
	io.rq->bio.bi_iter.bi_sector = pos >> 9;
	bio_add_folio_nofail(&io.rq->bio, folio, len, 0);
	erofs_fileio_rq_submit(io.rq);
	return 0;
}

int __init erofs_init_fileio(void)
{
	return bioset_init(&erofs_fileio_bioset, BIO_POOL_SIZE,
			   offsetof(struct erofs_fileio_rq, bio),
			   BIOSET_NEED_BVECS);
}

void erofs_exit_fileio(void)
{
	bioset_exit(&erofs_fileio_bioset);
}
