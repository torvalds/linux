// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2025, Christoph Hellwig.
 * Copyright (c) 2025, Western Digital Corporation or its affiliates.
 *
 * Zoned Loop Device driver - exports a zoned block device using one file per
 * zone as backing storage.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/blk-mq.h>
#include <linux/blkzoned.h>
#include <linux/pagemap.h>
#include <linux/miscdevice.h>
#include <linux/falloc.h>
#include <linux/mutex.h>
#include <linux/parser.h>
#include <linux/seq_file.h>
#include <linux/xattr.h>
#include <linux/delay.h>

/*
 * Options for adding (and removing) a device.
 */
enum {
	ZLOOP_OPT_ERR			= 0,
	ZLOOP_OPT_ID			= (1 << 0),
	ZLOOP_OPT_CAPACITY		= (1 << 1),
	ZLOOP_OPT_ZONE_SIZE		= (1 << 2),
	ZLOOP_OPT_ZONE_CAPACITY		= (1 << 3),
	ZLOOP_OPT_NR_CONV_ZONES		= (1 << 4),
	ZLOOP_OPT_BASE_DIR		= (1 << 5),
	ZLOOP_OPT_NR_QUEUES		= (1 << 6),
	ZLOOP_OPT_QUEUE_DEPTH		= (1 << 7),
	ZLOOP_OPT_BUFFERED_IO		= (1 << 8),
	ZLOOP_OPT_ZONE_APPEND		= (1 << 9),
	ZLOOP_OPT_ORDERED_ZONE_APPEND	= (1 << 10),
	ZLOOP_OPT_DISCARD_WRITE_CACHE	= (1 << 11),
	ZLOOP_OPT_MAX_OPEN_ZONES	= (1 << 12),
	ZLOOP_OPT_STOR_ELEMENTS		= (1 << 13),
	ZLOOP_OPT_ELEMENT_ID		= (1 << 14),
};

static const match_table_t zloop_opt_tokens = {
	{ ZLOOP_OPT_ID,			"id=%d"	},
	{ ZLOOP_OPT_CAPACITY,		"capacity_mb=%u"	},
	{ ZLOOP_OPT_ZONE_SIZE,		"zone_size_mb=%u"	},
	{ ZLOOP_OPT_ZONE_CAPACITY,	"zone_capacity_mb=%u"	},
	{ ZLOOP_OPT_NR_CONV_ZONES,	"conv_zones=%u"		},
	{ ZLOOP_OPT_BASE_DIR,		"base_dir=%s"		},
	{ ZLOOP_OPT_NR_QUEUES,		"nr_queues=%u"		},
	{ ZLOOP_OPT_QUEUE_DEPTH,	"queue_depth=%u"	},
	{ ZLOOP_OPT_BUFFERED_IO,	"buffered_io"		},
	{ ZLOOP_OPT_ZONE_APPEND,	"zone_append=%u"	},
	{ ZLOOP_OPT_ORDERED_ZONE_APPEND, "ordered_zone_append"	},
	{ ZLOOP_OPT_DISCARD_WRITE_CACHE, "discard_write_cache"	},
	{ ZLOOP_OPT_MAX_OPEN_ZONES,	"max_open_zones=%u"	},
	{ ZLOOP_OPT_STOR_ELEMENTS,	"stor_elements=%u"	},
	{ ZLOOP_OPT_ELEMENT_ID,		"element_id=%u"		},
	{ ZLOOP_OPT_ERR,		NULL			}
};

/* Storage elements emulation types. */
enum zloop_stor_elements {
	/* No emulation. */
	ZLOOP_STOR_ELEMENTS_NONE,
	/* Emulate read+write storage elements. */
	ZLOOP_STOR_ELEMENTS_RDWR,
	/* Emulate pairs of associated read and write storage elements. */
	ZLOOP_STOR_ELEMENTS_PAIRS,
};

/* Default values for the "add" operation. */
#define ZLOOP_DEF_ID			-1
#define ZLOOP_DEF_ZONE_SIZE		((256ULL * SZ_1M) >> SECTOR_SHIFT)
#define ZLOOP_DEF_NR_ZONES		64
#define ZLOOP_DEF_NR_CONV_ZONES		8
#define ZLOOP_DEF_MAX_OPEN_ZONES	0
#define ZLOOP_DEF_BASE_DIR		"/var/local/zloop"
#define ZLOOP_DEF_NR_QUEUES		1
#define ZLOOP_DEF_QUEUE_DEPTH		128
#define ZLOOP_DEF_BUFFERED_IO		false
#define ZLOOP_DEF_ZONE_APPEND		true
#define ZLOOP_DEF_ORDERED_ZONE_APPEND	false
#define ZLOOP_DEF_STOR_ELEMENTS		ZLOOP_STOR_ELEMENTS_NONE
#define ZLOOP_DEF_ELEMENT_ID		0

/* Arbitrary limit on the zone size (16GB). */
#define ZLOOP_MAX_ZONE_SIZE_MB		16384

struct zloop_options {
	unsigned int		mask;
	int			id;
	sector_t		capacity;
	sector_t		zone_size;
	sector_t		zone_capacity;
	unsigned int		nr_conv_zones;
	unsigned int		max_open_zones;
	char			*base_dir;
	unsigned int		nr_queues;
	unsigned int		queue_depth;
	bool			buffered_io;
	bool			zone_append;
	bool			ordered_zone_append;
	bool			discard_write_cache;
	enum zloop_stor_elements stor_elements;
	unsigned int		element_id;
};

/*
 * Device states.
 */
enum {
	Zlo_creating = 0,
	Zlo_live,
	Zlo_deleting,
};

enum zloop_zone_flags {
	ZLOOP_ZONE_CONV = 0,
	ZLOOP_ZONE_SEQ_ERROR,
};

/*
 * Zone descriptor.
 * Locking order: z.lock -> z.wp_lock -> zlo.open_zones_lock
 */
struct zloop_zone {
	struct list_head	open_zone_entry;
	struct file		*file;

	unsigned long		flags;
	struct mutex		lock;
	spinlock_t		wp_lock;
	enum blk_zone_cond	cond;
	sector_t		start;
	sector_t		wp;
	unsigned int		wr_se_id;
	unsigned int		rd_se_id;

	gfp_t			old_gfp_mask;
};

struct zloop_device {
	unsigned int		id;
	unsigned int		state;

	struct blk_mq_tag_set	tag_set;
	struct gendisk		*disk;

	struct workqueue_struct *workqueue;
	struct workqueue_struct *append_workqueue;
	bool			buffered_io;
	bool			zone_append;
	bool			ordered_zone_append;
	bool			discard_write_cache;
	enum zloop_stor_elements stor_elements;

	const char		*base_dir;
	struct file		*data_dir;

	unsigned int		zone_shift;
	sector_t		zone_size;
	sector_t		zone_capacity;
	unsigned int		nr_zones;
	unsigned int		nr_conv_zones;
	unsigned int		max_open_zones;
	unsigned int		block_size;
	unsigned int		dio_mem_align;

	spinlock_t		open_zones_lock;
	struct list_head	open_zones_lru_list;
	unsigned int		nr_open_zones;

	/* For storage elements emulation. */
	struct mutex		stor_elements_lock;
	unsigned int		nr_elements;
	unsigned int		remove_element_id;
	bool			restore_in_progress;
	struct blk_se		*elements;

	struct zloop_zone	zones[] __counted_by(nr_zones);
};

struct zloop_cmd {
	struct work_struct	work;
	atomic_t		ref;
	sector_t		sector;
	sector_t		nr_sectors;
	long			ret;
	struct kiocb		iocb;
	struct bio_vec		*bvec;
};

static DEFINE_IDR(zloop_index_idr);
static DEFINE_MUTEX(zloop_ctl_mutex);

static unsigned int rq_zone_no(struct request *rq)
{
	struct zloop_device *zlo = rq->q->queuedata;

	return blk_rq_pos(rq) >> zlo->zone_shift;
}

/*
 * Open an already open zone. This is mostly a no-op, except for the imp open ->
 * exp open condition change that may happen. We also move a zone at the tail of
 * the list of open zones so that if we need to
 * implicitly close one open zone, we can do so in LRU order.
 */
static inline void zloop_lru_rotate_open_zone(struct zloop_device *zlo,
					      struct zloop_zone *zone)
{
	if (zlo->max_open_zones) {
		spin_lock(&zlo->open_zones_lock);
		list_move_tail(&zone->open_zone_entry,
			       &zlo->open_zones_lru_list);
		spin_unlock(&zlo->open_zones_lock);
	}
}

static inline void zloop_lru_remove_open_zone(struct zloop_device *zlo,
					      struct zloop_zone *zone)
{
	if (zone->cond == BLK_ZONE_COND_IMP_OPEN ||
	    zone->cond == BLK_ZONE_COND_EXP_OPEN) {
		spin_lock(&zlo->open_zones_lock);
		list_del_init(&zone->open_zone_entry);
		zlo->nr_open_zones--;
		spin_unlock(&zlo->open_zones_lock);
	}
}

static inline bool zloop_can_open_zone(struct zloop_device *zlo)
{
	return !zlo->max_open_zones || zlo->nr_open_zones < zlo->max_open_zones;
}

/*
 * If we have reached the maximum open zones limit, attempt to close an
 * implicitly open zone (if we have any) so that we can implicitly open another
 * zone without exceeding the maximum number of open zones.
 */
static bool zloop_close_imp_open_zone(struct zloop_device *zlo)
{
	struct zloop_zone *zone;

	lockdep_assert_held(&zlo->open_zones_lock);

	if (zloop_can_open_zone(zlo))
		return true;

	list_for_each_entry(zone, &zlo->open_zones_lru_list, open_zone_entry) {
		if (zone->cond == BLK_ZONE_COND_IMP_OPEN) {
			zone->cond = BLK_ZONE_COND_CLOSED;
			list_del_init(&zone->open_zone_entry);
			zlo->nr_open_zones--;
			return true;
		}
	}

	return false;
}

static bool zloop_open_closed_or_empty_zone(struct zloop_device *zlo,
					    struct zloop_zone *zone,
					    bool explicit)
{
	spin_lock(&zlo->open_zones_lock);

	if (explicit) {
		/*
		 * Explicit open: we cannot allow this if we have reached the
		 * maximum open zones limit.
		 */
		if (!zloop_can_open_zone(zlo))
			goto fail;
		zone->cond = BLK_ZONE_COND_EXP_OPEN;
	} else {
		/*
		 * Implicit open case: if we have reached the maximum open zones
		 * limit, try to close an implicitly open zone first.
		 */
		if (!zloop_close_imp_open_zone(zlo))
			goto fail;
		zone->cond = BLK_ZONE_COND_IMP_OPEN;
	}

	zlo->nr_open_zones++;
	list_add_tail(&zone->open_zone_entry,
		      &zlo->open_zones_lru_list);

	spin_unlock(&zlo->open_zones_lock);

	return true;

fail:
	spin_unlock(&zlo->open_zones_lock);

	return false;
}

static bool zloop_do_open_zone(struct zloop_device *zlo,
			       struct zloop_zone *zone, bool explicit)
{
	switch (zone->cond) {
	case BLK_ZONE_COND_IMP_OPEN:
	case BLK_ZONE_COND_EXP_OPEN:
		if (explicit)
			zone->cond = BLK_ZONE_COND_EXP_OPEN;
		zloop_lru_rotate_open_zone(zlo, zone);
		return true;
	case BLK_ZONE_COND_EMPTY:
	case BLK_ZONE_COND_CLOSED:
		return zloop_open_closed_or_empty_zone(zlo, zone, explicit);
	default:
		return false;
	}
}

static void zloop_set_zone_cond(struct zloop_device *zlo,
				struct zloop_zone *zone,
				enum blk_zone_cond cond)
{
	lockdep_assert_held(&zone->wp_lock);

	zloop_lru_remove_open_zone(zlo, zone);
	zone->cond = cond;
	if (cond == BLK_ZONE_COND_EMPTY)
		zone->wp = zone->start;
	else
		zone->wp = ULLONG_MAX;
}

static inline void zloop_set_zone_full(struct zloop_device *zlo,
				       struct zloop_zone *zone)
{
	zloop_set_zone_cond(zlo, zone, BLK_ZONE_COND_FULL);
}

static inline void zloop_set_zone_empty(struct zloop_device *zlo,
					struct zloop_zone *zone)
{
	zloop_set_zone_cond(zlo, zone, BLK_ZONE_COND_EMPTY);
}

static enum blk_se_status zloop_zone_element_status(struct zloop_device *zlo,
						    struct zloop_zone *zone,
						    bool for_write)
{
	struct blk_se *se;

	if (!zlo->nr_elements)
		return BLK_SE_STS_OK;

	if (for_write)
		se = &zlo->elements[zone->wr_se_id - 1];
	else
		se = &zlo->elements[zone->rd_se_id - 1];

	return READ_ONCE(se->status);
}

static bool zloop_zone_mgmt_is_ok(struct zloop_device *zlo,
				  struct zloop_zone *zone)
{
	enum blk_se_status se_sts;
	bool ret;

	spin_lock(&zone->wp_lock);

	/*
	 * Since a zone management operation (open, close, reset or finish)
	 * should not access the media, allow these operations even if the zone
	 * element is degraded.
	 */
	se_sts = zloop_zone_element_status(zlo, zone, true);
	ret = se_sts <= BLK_SE_STS_DEGRADED &&
		zone->cond != BLK_ZONE_COND_OFFLINE &&
		zone->cond != BLK_ZONE_COND_READONLY;

	spin_unlock(&zone->wp_lock);

	return ret;
}

static int zloop_update_seq_zone(struct zloop_device *zlo, unsigned int zone_no)
{
	struct zloop_zone *zone = &zlo->zones[zone_no];
	struct kstat stat;
	sector_t file_sectors;
	int ret;

	lockdep_assert_held(&zone->lock);

	ret = vfs_getattr(&zone->file->f_path, &stat, STATX_SIZE, 0);
	if (ret < 0) {
		pr_err("zloop%u: Failed to get zone %u file stat (err=%d)\n",
		       zlo->id, zone_no, ret);
		set_bit(ZLOOP_ZONE_SEQ_ERROR, &zone->flags);
		return ret;
	}

	file_sectors = stat.size >> SECTOR_SHIFT;
	if (file_sectors > zlo->zone_capacity) {
		pr_err("zloop%u: Zone %u file too large (%llu sectors > %llu)\n",
		       zlo->id, zone_no, file_sectors, zlo->zone_capacity);
		return -EINVAL;
	}

	if (!IS_ALIGNED(stat.size, zlo->block_size)) {
		pr_err("zloop%u: Zone %u file size (%llu) not aligned to block size %u\n",
		       zlo->id, zone_no, stat.size, zlo->block_size);
		return -EINVAL;
	}

	spin_lock(&zone->wp_lock);

	/* If the zone is readonly or offline, the write pointer is invalid. */
	if (zone->cond == BLK_ZONE_COND_OFFLINE ||
	    zone->cond == BLK_ZONE_COND_READONLY) {
		zone->wp = ULLONG_MAX;
		goto unlock;
	}

	if (!file_sectors) {
		zloop_set_zone_empty(zlo, zone);
	} else if (file_sectors == zlo->zone_capacity) {
		zloop_set_zone_full(zlo, zone);
	} else {
		if (zone->cond != BLK_ZONE_COND_IMP_OPEN &&
		    zone->cond != BLK_ZONE_COND_EXP_OPEN)
			zone->cond = BLK_ZONE_COND_CLOSED;
		zone->wp = zone->start + file_sectors;
	}

unlock:
	spin_unlock(&zone->wp_lock);

	return 0;
}

static int zloop_open_zone(struct zloop_device *zlo, unsigned int zone_no)
{
	struct zloop_zone *zone = &zlo->zones[zone_no];
	int ret = 0;

	if (test_bit(ZLOOP_ZONE_CONV, &zone->flags))
		return -EIO;

	mutex_lock(&zone->lock);

	if (!zloop_zone_mgmt_is_ok(zlo, zone)) {
		ret = -EIO;
		goto unlock;
	}

	if (test_and_clear_bit(ZLOOP_ZONE_SEQ_ERROR, &zone->flags)) {
		ret = zloop_update_seq_zone(zlo, zone_no);
		if (ret)
			goto unlock;
	}

	if (!zloop_do_open_zone(zlo, zone, true))
		ret = -EIO;

unlock:
	mutex_unlock(&zone->lock);

	return ret;
}

static int zloop_close_zone(struct zloop_device *zlo, unsigned int zone_no)
{
	struct zloop_zone *zone = &zlo->zones[zone_no];
	int ret = 0;

	if (test_bit(ZLOOP_ZONE_CONV, &zone->flags))
		return -EIO;

	mutex_lock(&zone->lock);

	if (!zloop_zone_mgmt_is_ok(zlo, zone)) {
		ret = -EIO;
		goto unlock;
	}

	if (test_and_clear_bit(ZLOOP_ZONE_SEQ_ERROR, &zone->flags)) {
		ret = zloop_update_seq_zone(zlo, zone_no);
		if (ret)
			goto unlock;
	}

	switch (zone->cond) {
	case BLK_ZONE_COND_CLOSED:
		break;
	case BLK_ZONE_COND_IMP_OPEN:
	case BLK_ZONE_COND_EXP_OPEN:
		spin_lock(&zone->wp_lock);
		zloop_lru_remove_open_zone(zlo, zone);
		if (zone->wp == zone->start)
			zone->cond = BLK_ZONE_COND_EMPTY;
		else
			zone->cond = BLK_ZONE_COND_CLOSED;
		spin_unlock(&zone->wp_lock);
		break;
	case BLK_ZONE_COND_EMPTY:
	case BLK_ZONE_COND_FULL:
	default:
		ret = -EIO;
		break;
	}

unlock:
	mutex_unlock(&zone->lock);

	return ret;
}

static int zloop_do_reset_zone(struct zloop_device *zlo,
			       struct zloop_zone *zone)
{
	if (vfs_truncate(&zone->file->f_path, 0))
		return -EIO;

	spin_lock(&zone->wp_lock);
	zloop_set_zone_empty(zlo, zone);
	clear_bit(ZLOOP_ZONE_SEQ_ERROR, &zone->flags);
	spin_unlock(&zone->wp_lock);

	return 0;
}

static int zloop_reset_zone(struct zloop_device *zlo, unsigned int zone_no,
			    bool all_zones)
{
	struct zloop_zone *zone = &zlo->zones[zone_no];
	int ret = 0;

	if (test_bit(ZLOOP_ZONE_CONV, &zone->flags))
		return -EIO;

	mutex_lock(&zone->lock);

	if (!zloop_zone_mgmt_is_ok(zlo, zone)) {
		if (!all_zones)
			ret = -EIO;
		goto unlock;
	}

	if (!test_bit(ZLOOP_ZONE_SEQ_ERROR, &zone->flags) &&
	    zone->cond == BLK_ZONE_COND_EMPTY)
		goto unlock;

	ret = zloop_do_reset_zone(zlo, zone);
	if (ret)
		set_bit(ZLOOP_ZONE_SEQ_ERROR, &zone->flags);

unlock:
	mutex_unlock(&zone->lock);

	return ret;
}

static int zloop_reset_all_zones(struct zloop_device *zlo)
{
	unsigned int i;
	int ret;

	for (i = zlo->nr_conv_zones; i < zlo->nr_zones; i++) {
		ret = zloop_reset_zone(zlo, i, true);
		if (ret)
			return ret;
	}

	return 0;
}

static int zloop_finish_zone(struct zloop_device *zlo, unsigned int zone_no)
{
	struct zloop_zone *zone = &zlo->zones[zone_no];
	int ret = 0;

	if (test_bit(ZLOOP_ZONE_CONV, &zone->flags))
		return -EIO;

	mutex_lock(&zone->lock);

	if (!zloop_zone_mgmt_is_ok(zlo, zone)) {
		ret = -EIO;
		goto unlock;
	}

	if (!test_bit(ZLOOP_ZONE_SEQ_ERROR, &zone->flags) &&
	    zone->cond == BLK_ZONE_COND_FULL)
		goto unlock;

	if (vfs_truncate(&zone->file->f_path,
			 zlo->zone_capacity << SECTOR_SHIFT)) {
		set_bit(ZLOOP_ZONE_SEQ_ERROR, &zone->flags);
		ret = -EIO;
		goto unlock;
	}

	spin_lock(&zone->wp_lock);
	zloop_set_zone_full(zlo, zone);
	clear_bit(ZLOOP_ZONE_SEQ_ERROR, &zone->flags);
	spin_unlock(&zone->wp_lock);

 unlock:
	mutex_unlock(&zone->lock);

	return ret;
}

static void zloop_put_cmd(struct zloop_cmd *cmd)
{
	struct request *rq = blk_mq_rq_from_pdu(cmd);

	if (!atomic_dec_and_test(&cmd->ref))
		return;
	kfree(cmd->bvec);
	cmd->bvec = NULL;
	if (likely(!blk_should_fake_timeout(rq->q)))
		blk_mq_complete_request(rq);
}

static void zloop_rw_complete(struct kiocb *iocb, long ret)
{
	struct zloop_cmd *cmd = container_of(iocb, struct zloop_cmd, iocb);

	kiocb_end_write_iter(iocb);
	cmd->ret = ret;
	zloop_put_cmd(cmd);
}

static int zloop_do_rw(struct zloop_cmd *cmd)
{
	struct request *rq = blk_mq_rq_from_pdu(cmd);
	int rw = req_op(rq) == REQ_OP_READ ? ITER_DEST : ITER_SOURCE;
	unsigned int nr_bvec = blk_rq_nr_bvec(rq);
	struct zloop_device *zlo = rq->q->queuedata;
	struct zloop_zone *zone = &zlo->zones[rq_zone_no(rq)];
	struct req_iterator rq_iter;
	struct iov_iter iter;

	if (rq->bio != rq->biotail) {
		struct bio_vec tmp, *bvec;

		cmd->bvec = kmalloc_objs(*cmd->bvec, nr_bvec, GFP_NOIO);
		if (!cmd->bvec)
			return -EIO;

		/*
		 * The bios of the request may be started from the middle of
		 * the 'bvec' because of bio splitting, so we can't directly
		 * copy bio->bi_iov_vec to new bvec. The rq_for_each_bvec
		 * API will take care of all details for us.
		 */
		bvec = cmd->bvec;
		rq_for_each_bvec(tmp, rq, rq_iter) {
			*bvec = tmp;
			bvec++;
		}
		iov_iter_bvec(&iter, rw, cmd->bvec, nr_bvec, blk_rq_bytes(rq));
	} else {
		/*
		 * Same here, this bio may be started from the middle of the
		 * 'bvec' because of bio splitting, so offset from the bvec
		 * must be passed to iov iterator
		 */
		iov_iter_bvec(&iter, rw,
			__bvec_iter_bvec(rq->bio->bi_io_vec, rq->bio->bi_iter),
					nr_bvec, blk_rq_bytes(rq));
		iter.iov_offset = rq->bio->bi_iter.bi_offset;
	}

	cmd->iocb.ki_pos = (cmd->sector - zone->start) << SECTOR_SHIFT;
	cmd->iocb.ki_filp = zone->file;
	cmd->iocb.ki_complete = zloop_rw_complete;
	if (!zlo->buffered_io)
		cmd->iocb.ki_flags = IOCB_DIRECT;
	cmd->iocb.ki_ioprio = IOPRIO_PRIO_VALUE(IOPRIO_CLASS_NONE, 0);

	if (rw == ITER_SOURCE)
		return kiocb_write_iter(&cmd->iocb, &iter);
	return zone->file->f_op->read_iter(&cmd->iocb, &iter);
}

static bool zloop_zone_rw_is_ok(struct zloop_device *zlo,
				struct zloop_zone *zone, bool is_write)
{
	enum blk_se_status sts = zloop_zone_element_status(zlo, zone, is_write);
	bool ret;

	/*
	 * Fail read and write operations if the storage element serving the
	 * target zone is not healthy.
	 */
	if (sts >= BLK_SE_STS_DEGRADED)
		return false;

	/*
	 * Check the zone condition: do not allow any read and write operations
	 * to offline zones, and allow only read operations to full and
	 * read-only zones.
	 */
	spin_lock(&zone->wp_lock);
	switch (zone->cond) {
	case BLK_ZONE_COND_OFFLINE:
		ret = false;
		break;
	case BLK_ZONE_COND_FULL:
	case BLK_ZONE_COND_READONLY:
		ret = !is_write;
		break;
	default:
		ret = true;
		break;
	}
	spin_unlock(&zone->wp_lock);

	return ret;
}

static int zloop_seq_write_prep(struct zloop_cmd *cmd)
{
	struct request *rq = blk_mq_rq_from_pdu(cmd);
	struct zloop_device *zlo = rq->q->queuedata;
	unsigned int zone_no = rq_zone_no(rq);
	sector_t nr_sectors = blk_rq_sectors(rq);
	bool is_append = req_op(rq) == REQ_OP_ZONE_APPEND;
	struct zloop_zone *zone = &zlo->zones[zone_no];
	sector_t zone_end = zone->start + zlo->zone_capacity;
	int ret = 0;

	spin_lock(&zone->wp_lock);

	/*
	 * Zone append operations always go at the current write pointer, but
	 * regular write operations must already be aligned to the write pointer
	 * when submitted.
	 */
	if (is_append) {
		if (zone->cond == BLK_ZONE_COND_FULL ||
		    zone->wp + nr_sectors > zone_end) {
			ret = -EIO;
			goto out_unlock;
		}
		cmd->sector = zone->wp;
	} else if (cmd->sector != zone->wp) {
		if (zone->wp == ULLONG_MAX)
			pr_err("%pg: Zone %u: write to %s zone: sect %llu\n",
			       zlo->disk->part0, zone_no,
			       blk_zone_cond_str(zone->cond),
			       cmd->sector);
		else
			pr_err("%pg: Zone %u: unaligned write: sect %llu, wp %llu\n",
			       zlo->disk->part0, zone_no, cmd->sector,
			       zone->wp);
		ret = -EIO;
		goto out_unlock;
	}

	/* Implicitly open the target zone. */
	if (!zloop_do_open_zone(zlo, zone, false)) {
		ret = -EIO;
		goto out_unlock;
	}

	/*
	 * Advance the write pointer. If the write fails, the write pointer
	 * position will be corrected when the next I/O starts execution.
	 */
	zone->wp += nr_sectors;
	if (zone->wp == zone_end)
		zloop_set_zone_full(zlo, zone);

out_unlock:
	spin_unlock(&zone->wp_lock);
	return ret;
}

static void zloop_rw(struct zloop_cmd *cmd)
{
	struct request *rq = blk_mq_rq_from_pdu(cmd);
	struct zloop_device *zlo = rq->q->queuedata;
	unsigned int zone_no = rq_zone_no(rq);
	sector_t nr_sectors = blk_rq_sectors(rq);
	bool is_append = req_op(rq) == REQ_OP_ZONE_APPEND;
	bool is_write = req_op(rq) == REQ_OP_WRITE || is_append;
	struct zloop_zone *zone;
	int ret = -EIO;

	atomic_set(&cmd->ref, 2);
	cmd->sector = blk_rq_pos(rq);
	cmd->nr_sectors = nr_sectors;
	cmd->ret = 0;

	if (WARN_ON_ONCE(is_append && !zlo->zone_append))
		goto out;

	/* We should never get an I/O beyond the device capacity. */
	if (WARN_ON_ONCE(zone_no >= zlo->nr_zones))
		goto out;

	zone = &zlo->zones[zone_no];

	/*
	 * The block layer should never send requests that are not fully
	 * contained within the zone.
	 */
	if (WARN_ON_ONCE(cmd->sector + nr_sectors >
			 zone->start + zlo->zone_size))
		goto out;

	if (test_and_clear_bit(ZLOOP_ZONE_SEQ_ERROR, &zone->flags)) {
		mutex_lock(&zone->lock);
		ret = zloop_update_seq_zone(zlo, zone_no);
		mutex_unlock(&zone->lock);
		if (ret)
			goto out;
	}

	/*
	 * Check if we can accept read or write commands based on the
	 * health state of the storage element serving the target zone.
	 */
	if (!zloop_zone_rw_is_ok(zlo, zone, op_is_write(req_op(rq)))) {
		ret = -EIO;
		goto out;
	}

	if (!test_bit(ZLOOP_ZONE_CONV, &zone->flags) && is_write) {
		mutex_lock(&zone->lock);
		ret = zloop_seq_write_prep(cmd);
		if (!ret)
			ret = zloop_do_rw(cmd);
		mutex_unlock(&zone->lock);
	} else {
		ret = zloop_do_rw(cmd);
	}
out:
	if (ret != -EIOCBQUEUED)
		zloop_rw_complete(&cmd->iocb, ret);
	zloop_put_cmd(cmd);
}

static inline bool zloop_zone_is_active(struct zloop_zone *zone)
{
	switch (zone->cond) {
	case BLK_ZONE_COND_EXP_OPEN:
	case BLK_ZONE_COND_IMP_OPEN:
	case BLK_ZONE_COND_CLOSED:
		return true;
	default:
		return false;
	}
}

static int zloop_record_safe_wps(struct zloop_device *zlo)
{
	unsigned int i;
	int ret;

	for (i = 0; i < zlo->nr_zones; i++) {
		struct zloop_zone *zone = &zlo->zones[i];
		struct file *file = zone->file;

		if (!zloop_zone_is_active(zone))
			continue;
		ret = mnt_want_write_file(file);
		if (!ret) {
			ret = vfs_setxattr(file_mnt_idmap(file),
					file_dentry(file), "user.zloop.wp",
					&zone->wp, sizeof(zone->wp), 0);
			mnt_drop_write_file(file);
		}
		if (ret) {
			pr_err("%pg: failed to record write pointer (%d)\n",
				zlo->disk->part0, ret);
			return ret;
		}
	}

	return 0;
}

/*
 * Sync the entire FS containing the zone files instead of walking all files.
 */
static int zloop_flush(struct zloop_device *zlo)
{
	struct super_block *sb = file_inode(zlo->data_dir)->i_sb;
	int ret;

	if (zlo->discard_write_cache) {
		ret = zloop_record_safe_wps(zlo);
		if (ret)
			return ret;
	}

	down_read(&sb->s_umount);
	ret = sync_filesystem(sb);
	up_read(&sb->s_umount);

	return ret;
}

static void zloop_handle_cmd(struct zloop_cmd *cmd)
{
	struct request *rq = blk_mq_rq_from_pdu(cmd);
	struct zloop_device *zlo = rq->q->queuedata;

	/* We can block in this context, so ignore REQ_NOWAIT. */
	if (rq->cmd_flags & REQ_NOWAIT)
		rq->cmd_flags &= ~REQ_NOWAIT;

	switch (req_op(rq)) {
	case REQ_OP_READ:
	case REQ_OP_WRITE:
	case REQ_OP_ZONE_APPEND:
		/*
		 * zloop_rw() always executes asynchronously or completes
		 * directly.
		 */
		zloop_rw(cmd);
		return;
	case REQ_OP_FLUSH:
		cmd->ret = zloop_flush(zlo);
		break;
	case REQ_OP_ZONE_RESET:
		cmd->ret = zloop_reset_zone(zlo, rq_zone_no(rq), false);
		break;
	case REQ_OP_ZONE_RESET_ALL:
		cmd->ret = zloop_reset_all_zones(zlo);
		break;
	case REQ_OP_ZONE_FINISH:
		cmd->ret = zloop_finish_zone(zlo, rq_zone_no(rq));
		break;
	case REQ_OP_ZONE_OPEN:
		cmd->ret = zloop_open_zone(zlo, rq_zone_no(rq));
		break;
	case REQ_OP_ZONE_CLOSE:
		cmd->ret = zloop_close_zone(zlo, rq_zone_no(rq));
		break;
	default:
		WARN_ON_ONCE(1);
		pr_err("Unsupported operation %d\n", req_op(rq));
		cmd->ret = -EOPNOTSUPP;
		break;
	}

	blk_mq_complete_request(rq);
}

static void zloop_cmd_workfn(struct work_struct *work)
{
	struct zloop_cmd *cmd = container_of(work, struct zloop_cmd, work);
	int orig_flags = current->flags;

	current->flags |= PF_LOCAL_THROTTLE | PF_MEMALLOC_NOIO;
	zloop_handle_cmd(cmd);
	current->flags = orig_flags;
}

static void zloop_fill_zero_rq(struct request *rq, unsigned int zero_from)
{
	struct req_iterator iter;
	struct bio_vec bv;
	unsigned int pos = 0;
	unsigned int end, off;

	rq_for_each_segment(bv, rq, iter) {
		end = pos + bv.bv_len;
		if (end > zero_from) {
			if (pos < zero_from)
				off = zero_from - pos;
			else
				off = 0;
			memzero_page(bv.bv_page, bv.bv_offset + off,
				     bv.bv_len - off);
		}
		pos = end;
	}
}

static void zloop_complete_rq(struct request *rq)
{
	struct zloop_cmd *cmd = blk_mq_rq_to_pdu(rq);
	struct zloop_device *zlo = rq->q->queuedata;
	unsigned int zone_no = cmd->sector >> zlo->zone_shift;
	struct zloop_zone *zone = &zlo->zones[zone_no];
	blk_status_t sts = BLK_STS_OK;

	switch (req_op(rq)) {
	case REQ_OP_READ:
		if (cmd->ret < 0)
			pr_err("%pg: Zone %u: failed read sector %llu, %llu sectors\n",
			       zlo->disk->part0, zone_no, cmd->sector,
			       cmd->nr_sectors);

		/* Short read. Zero out the unread tail beyond cmd->ret. */
		if (cmd->ret >= 0 && cmd->ret != blk_rq_bytes(rq))
			zloop_fill_zero_rq(rq, cmd->ret);
		break;
	case REQ_OP_WRITE:
	case REQ_OP_ZONE_APPEND:
		if (cmd->ret < 0)
			pr_err("%pg: Zone %u: failed %swrite sector %llu, %llu sectors\n",
			       zlo->disk->part0, zone_no,
			       req_op(rq) == REQ_OP_WRITE ? "" : "append ",
			       cmd->sector, cmd->nr_sectors);

		if (cmd->ret >= 0 && cmd->ret != blk_rq_bytes(rq)) {
			pr_err("%pg: Zone %u: partial write %ld/%u B\n",
			       zlo->disk->part0, zone_no, cmd->ret,
			       blk_rq_bytes(rq));
			cmd->ret = -EIO;
		}

		if (cmd->ret < 0 && !test_bit(ZLOOP_ZONE_CONV, &zone->flags)) {
			/*
			 * A write to a sequential zone file failed: mark the
			 * zone as having an error. This will be corrected and
			 * cleared when the next IO is submitted.
			 */
			set_bit(ZLOOP_ZONE_SEQ_ERROR, &zone->flags);
			break;
		}
		if (req_op(rq) == REQ_OP_ZONE_APPEND)
			rq->__sector = cmd->sector;

		break;
	default:
		break;
	}

	if (cmd->ret < 0)
		sts = cmd->ret == -EOPNOTSUPP ? BLK_STS_NOTSUPP : BLK_STS_IOERR;
	blk_mq_end_request(rq, sts);
}

static blk_status_t zloop_queue_rq(struct blk_mq_hw_ctx *hctx,
				   const struct blk_mq_queue_data *bd)
{
	struct request *rq = bd->rq;
	struct zloop_cmd *cmd = blk_mq_rq_to_pdu(rq);
	struct zloop_device *zlo = rq->q->queuedata;

	if (data_race(READ_ONCE(zlo->state)) == Zlo_deleting) {
		rq->rq_flags |= RQF_QUIET;
		return BLK_STS_IOERR;
	}

	/*
	 * Do not allow commands while the restoration of storage elements is
	 * in progress.
	 */
	if (zlo->nr_elements && READ_ONCE(zlo->restore_in_progress))
		return BLK_STS_IOERR;

	blk_mq_start_request(rq);

	INIT_WORK(&cmd->work, zloop_cmd_workfn);
	if (zlo->ordered_zone_append && req_op(rq) == REQ_OP_ZONE_APPEND)
		queue_work(zlo->append_workqueue, &cmd->work);
	else
		queue_work(zlo->workqueue, &cmd->work);

	return BLK_STS_OK;
}

static const struct blk_mq_ops zloop_mq_ops = {
	.queue_rq       = zloop_queue_rq,
	.complete	= zloop_complete_rq,
};

static int zloop_open(struct gendisk *disk, blk_mode_t mode)
{
	struct zloop_device *zlo = disk->private_data;
	int ret;

	ret = mutex_lock_killable(&zloop_ctl_mutex);
	if (ret)
		return ret;

	if (zlo->state != Zlo_live)
		ret = -ENXIO;
	mutex_unlock(&zloop_ctl_mutex);
	return ret;
}

static int zloop_report_zones(struct gendisk *disk, sector_t sector,
		unsigned int nr_zones, struct blk_report_zones_args *args)
{
	struct zloop_device *zlo = disk->private_data;
	struct blk_zone blkz = {};
	unsigned int first, i;
	int ret;

	first = disk_zone_no(disk, sector);
	if (first >= zlo->nr_zones)
		return 0;
	nr_zones = min(nr_zones, zlo->nr_zones - first);

	for (i = 0; i < nr_zones; i++) {
		unsigned int zone_no = first + i;
		struct zloop_zone *zone = &zlo->zones[zone_no];

		mutex_lock(&zone->lock);

		if (test_and_clear_bit(ZLOOP_ZONE_SEQ_ERROR, &zone->flags)) {
			ret = zloop_update_seq_zone(zlo, zone_no);
			if (ret) {
				mutex_unlock(&zone->lock);
				return ret;
			}
		}

		blkz.start = zone->start;
		blkz.len = zlo->zone_size;
		spin_lock(&zone->wp_lock);
		blkz.wp = zone->wp;
		blkz.cond = zone->cond;
		spin_unlock(&zone->wp_lock);
		if (test_bit(ZLOOP_ZONE_CONV, &zone->flags)) {
			blkz.type = BLK_ZONE_TYPE_CONVENTIONAL;
			blkz.capacity = zlo->zone_size;
		} else {
			blkz.type = BLK_ZONE_TYPE_SEQWRITE_REQ;
			blkz.capacity = zlo->zone_capacity;
		}

		mutex_unlock(&zone->lock);

		ret = disk_report_zone(disk, &blkz, i, args);
		if (ret)
			return ret;
	}

	return nr_zones;
}

static int zloop_report_elements(struct gendisk *disk,
				 struct blk_se *elements,
				 unsigned int *nr_elements)
{
	struct zloop_device *zlo = disk->private_data;
	struct blk_se *se;
	unsigned int i;

	if (test_bit(GD_DEAD, &disk->state) ||
	    data_race(READ_ONCE(zlo->state)) == Zlo_deleting)
		return -ENODEV;

	if (zlo->stor_elements == ZLOOP_STOR_ELEMENTS_NONE)
		return -EOPNOTSUPP;

	mutex_lock(&zlo->stor_elements_lock);

	if (!elements) {
		*nr_elements = zlo->nr_elements;
		goto unlock;
	}

	*nr_elements = min(*nr_elements, zlo->nr_elements);
	for (i = 0, se = zlo->elements; i < *nr_elements; i++, se++) {
		switch (READ_ONCE(se->status)) {
		case BLK_SE_STS_REMOVED:
		case BLK_SE_STS_RESTORE_ERROR:
			se->restore_allowed = 1;
			break;
		default:
			se->restore_allowed = 0;
		}
		memcpy(&elements[i], se, sizeof(struct blk_se));
	}

unlock:
	mutex_unlock(&zlo->stor_elements_lock);

	return 0;
}

static int zloop_degrade_element(struct zloop_device *zlo,
				 unsigned int element_id)
{
	struct blk_se *se;
	int ret = 0;

	if (zlo->stor_elements == ZLOOP_STOR_ELEMENTS_NONE)
		return -EOPNOTSUPP;

	if (!element_id || element_id > zlo->nr_elements)
		return -EINVAL;

	mutex_lock(&zlo->stor_elements_lock);

	se = &zlo->elements[element_id - 1];
	if (READ_ONCE(se->status) <= BLK_SE_STS_DEGRADED)
		WRITE_ONCE(se->status, BLK_SE_STS_DEGRADED);
	else
		ret = -EINVAL;

	mutex_unlock(&zlo->stor_elements_lock);

	return ret;
}

static int zloop_execute_remove_element(struct zloop_device *zlo,
					unsigned int element_id)
{
	struct gendisk *disk = zlo->disk;
	struct blk_se *se, *paired_se = NULL;
	enum blk_zone_cond cond;
	struct zloop_zone *zone;
	unsigned int memflags, i;
	int ret = 0;

	/* Wait for all IOs to complete. */
	memflags = blk_mq_freeze_queue(disk->queue);
	blk_mq_unfreeze_queue(disk->queue, memflags);

	/*
	 * If the element to remove is a read element, zones must go offline and
	 * the associated write element is also removed.
	 */
	se = &zlo->elements[element_id - 1];
	switch (se->type) {
	case BLK_SE_TYPE_RDWR:
		cond = BLK_ZONE_COND_OFFLINE;
		break;
	case BLK_SE_TYPE_READ:
		cond = BLK_ZONE_COND_OFFLINE;
		paired_se = &zlo->elements[se->paired_id - 1];
		break;
	case BLK_SE_TYPE_WRITE:
		cond = BLK_ZONE_COND_READONLY;
		break;
	default:
		WARN_ON_ONCE(1);
		return -EINVAL;
	}

	/*
	 * Change the condition of the zones owned by the (pair of) elements
	 * being removed and mark the elements removed.
	 */
	for (i = 0, zone = zlo->zones; i < zlo->nr_zones; i++, zone++) {
		if (zone->wr_se_id != se->id && zone->rd_se_id != se->id)
			continue;
		mutex_lock(&zone->lock);
		spin_lock(&zone->wp_lock);
		zloop_set_zone_cond(zlo, zone, cond);
		clear_bit(ZLOOP_ZONE_SEQ_ERROR, &zone->flags);
		spin_unlock(&zone->wp_lock);
		mutex_unlock(&zone->lock);
	}

	WRITE_ONCE(se->status, BLK_SE_STS_REMOVED);
	if (paired_se && READ_ONCE(paired_se->status) != BLK_SE_STS_REMOVED)
		WRITE_ONCE(paired_se->status, BLK_SE_STS_REMOVED);

	return ret;
}

static int zloop_remove_element(struct gendisk *disk, unsigned int element_id)
{
	struct zloop_device *zlo = disk->private_data;
	struct blk_se *se, *rse, *rpse = NULL;
	unsigned int i, nr_se_remaining = 0;
	unsigned int nr_se_remaining_rd = 0;
	unsigned int nr_se_remaining_wr = 0;
	int ret = 0;

	if (test_bit(GD_DEAD, &disk->state) ||
	    data_race(READ_ONCE(zlo->state)) == Zlo_deleting)
		return -ENODEV;

	if (zlo->stor_elements == ZLOOP_STOR_ELEMENTS_NONE)
		return -EOPNOTSUPP;

	if (!element_id || element_id > zlo->nr_elements)
		return -EINVAL;

	mutex_lock(&zlo->stor_elements_lock);

	/* If a remove or restore operation is already in progress, bail out. */
	if (READ_ONCE(zlo->remove_element_id) ||
	    READ_ONCE(zlo->restore_in_progress)) {
		ret = -EBUSY;
		goto unlock;
	}

	/*
	 * Get the element to remove, and the associated write element of the
	 * read element to remove when emulating pairs of read+write
	 * elements.
	 */
	rse = &zlo->elements[element_id - 1];
	if (rse->type == BLK_SE_TYPE_READ)
		rpse = &zlo->elements[rse->paired_id - 1];

	/* If the element is already removed, we have nothing to do. */
	if (READ_ONCE(rse->status) == BLK_SE_STS_REMOVED)
		goto unlock;

	/*
	 * If the target element to remove is a write element, check
	 * that the associated read element is not is a restore error state as
	 * that would prevent using it.
	 */
	if (rse->type == BLK_SE_TYPE_WRITE) {
		se = &zlo->elements[rse->paired_id - 1];
		if (READ_ONCE(se->status) > BLK_SE_STS_DEGRADED) {
			ret = -EIO;
			goto unlock;
		}
	}

	/*
	 * Make sure we do not allow removing all storage elements as that does
	 * not make any sense. This is consistent with the device advertized
	 * limit of SCSI and ATA devices supporting the storage element
	 * depopulation feature.
	 */
	for (i = 0, se = zlo->elements; i < zlo->nr_elements; i++, se++) {
		if (se == rse || se == rpse)
			continue;
		if (READ_ONCE(se->status) > BLK_SE_STS_DEGRADED)
			continue;
		nr_se_remaining++;
		if (zlo->stor_elements == ZLOOP_STOR_ELEMENTS_PAIRS) {
			if (se->type == BLK_SE_TYPE_READ)
				nr_se_remaining_rd++;
			else
				nr_se_remaining_wr++;
		}
	}
	if (!nr_se_remaining ||
	    (zlo->stor_elements == ZLOOP_STOR_ELEMENTS_PAIRS &&
	     (!nr_se_remaining_rd || !nr_se_remaining_wr))) {
		ret = -EINVAL;
		goto unlock;
	}

	/*
	 * Change the elements to be removed to the remove in progress state so
	 * that concurrent report elements can see the operation on-going.
	 */
	WRITE_ONCE(rse->status, BLK_SE_STS_REMOVE_IN_PROGRESS);
	if (rpse && READ_ONCE(rpse->status) != BLK_SE_STS_REMOVED)
		WRITE_ONCE(rpse->status, BLK_SE_STS_REMOVE_IN_PROGRESS);
	WRITE_ONCE(zlo->remove_element_id, element_id);

	mutex_unlock(&zlo->stor_elements_lock);

	/*
	 * Wait a little so that this looks like a real device taking time to
	 * operate.
	 */
	msleep(2000);

	mutex_lock(&zlo->stor_elements_lock);

	/*
	 * Re-check the device as its removal may have been initiated
	 * while we were sleeping.
	 */
	if (test_bit(GD_DEAD, &disk->state) ||
	    data_race(READ_ONCE(zlo->state)) == Zlo_deleting) {
		ret = -ENODEV;
		goto clear_id;
	}

	/* Remove the element(s). */
	ret = zloop_execute_remove_element(zlo, element_id);

clear_id:
	WRITE_ONCE(zlo->remove_element_id, 0);
	wake_up_var(&zlo->remove_element_id);

unlock:
	mutex_unlock(&zlo->stor_elements_lock);

	return ret;
}

static int zloop_restore_zone(struct zloop_device *zlo, struct zloop_zone *zone)
{
	mutex_lock(&zone->lock);

	/* Files for conventional zones have a fixed size. */
	if (!test_bit(ZLOOP_ZONE_CONV, &zone->flags)) {
		int ret = vfs_truncate(&zone->file->f_path, 0);

		if (ret) {
			set_bit(ZLOOP_ZONE_SEQ_ERROR, &zone->flags);
			mutex_unlock(&zone->lock);
			return ret;
		}
	}

	spin_lock(&zone->wp_lock);
	if (test_bit(ZLOOP_ZONE_CONV, &zone->flags)) {
		zloop_set_zone_cond(zlo, zone, BLK_ZONE_COND_NOT_WP);
	} else {
		zloop_set_zone_empty(zlo, zone);
		clear_bit(ZLOOP_ZONE_SEQ_ERROR, &zone->flags);
	}
	spin_unlock(&zone->wp_lock);

	mutex_unlock(&zone->lock);

	return 0;
}

static int zloop_execute_restore_elements(struct zloop_device *zlo)
{
	struct gendisk *disk = zlo->disk;
	struct zloop_zone *zone;
	struct blk_se *se;
	enum blk_se_status sts = BLK_SE_STS_OK;
	unsigned int memflags, i;
	int ret = 0;

	/* Wait for all IOs to complete. */
	memflags = blk_mq_freeze_queue(disk->queue);
	blk_mq_unfreeze_queue(disk->queue, memflags);

	/*
	 * Truncate all files for sequential zones and restore the zones
	 * conditions. If there is an error along the way, we report a
	 * restoration error without further changing the zone conditions, thus
	 * leaving the device in a strange state....
	 */
	for (i = 0, zone = zlo->zones; i < zlo->nr_zones; i++, zone++) {
		ret = zloop_restore_zone(zlo, zone);
		if (ret) {
			pr_err("zloop%d: restore zone %u failed %d\n",
			       zlo->id, i, ret);
			sts = BLK_SE_STS_RESTORE_ERROR;
			break;
		}
	}

	/*
	 * Update the status of all elements being restored based on the zone
	 * restoration result.
	 */
	for (i = 0, se = zlo->elements; i < zlo->nr_elements; i++, se++) {
		if (READ_ONCE(se->status) == BLK_SE_STS_RESTORE_IN_PROGRESS)
			WRITE_ONCE(se->status, sts);
	}

	return ret;
}

static int zloop_restore_elements(struct gendisk *disk)
{
	struct zloop_device *zlo = disk->private_data;
	struct blk_se *se;
	unsigned int i, n = 0;
	int ret = 0;

	if (test_bit(GD_DEAD, &disk->state) ||
	    data_race(READ_ONCE(zlo->state)) == Zlo_deleting)
		return -ENODEV;

	if (zlo->stor_elements == ZLOOP_STOR_ELEMENTS_NONE)
		return -EOPNOTSUPP;

	mutex_lock(&zlo->stor_elements_lock);

	/* If a remove or restore operation is already in progress, bail out. */
	if (READ_ONCE(zlo->remove_element_id) ||
	    READ_ONCE(zlo->restore_in_progress)) {
		ret = -EBUSY;
		goto unlock;
	}

	/*
	 * Set the restore in progress state for elements that will be
	 * restored.
	 */
	for (i = 0, se = zlo->elements; i < zlo->nr_elements; i++, se++) {
		switch (READ_ONCE(se->status)) {
		case BLK_SE_STS_REMOVED:
		case BLK_SE_STS_RESTORE_ERROR:
			WRITE_ONCE(se->status, BLK_SE_STS_RESTORE_IN_PROGRESS);
			n++;
			break;
		default:
			break;
		}
	}

	/* If we have no removed or in error elements, we have nothing to do. */
	if (!n)
		goto unlock;

	WRITE_ONCE(zlo->restore_in_progress, true);
	mutex_unlock(&zlo->stor_elements_lock);

	/*
	 * Wait a little so that this looks like a real device taking time to
	 * operate.
	 */
	msleep(5000);

	mutex_lock(&zlo->stor_elements_lock);

	/*
	 * Re-check the device as its removal may have been initiated
	 * while we were sleeping.
	 */
	if (test_bit(GD_DEAD, &disk->state) ||
	    data_race(READ_ONCE(zlo->state)) == Zlo_deleting) {
		ret = -ENODEV;
		goto clear_restore;
	}

	/* Restore the elements. */
	ret = zloop_execute_restore_elements(zlo);

clear_restore:
	WRITE_ONCE(zlo->restore_in_progress, false);
	wake_up_var(&zlo->restore_in_progress);
unlock:
	mutex_unlock(&zlo->stor_elements_lock);

	return ret;
}

static void zloop_free_disk(struct gendisk *disk)
{
	struct zloop_device *zlo = disk->private_data;
	unsigned int i;

	blk_mq_free_tag_set(&zlo->tag_set);

	for (i = 0; i < zlo->nr_zones; i++) {
		struct zloop_zone *zone = &zlo->zones[i];

		mapping_set_gfp_mask(zone->file->f_mapping,
				zone->old_gfp_mask);
		fput(zone->file);
	}

	fput(zlo->data_dir);
	destroy_workqueue(zlo->workqueue);
	if (zlo->append_workqueue)
		destroy_workqueue(zlo->append_workqueue);
	kfree(zlo->elements);
	kfree(zlo->base_dir);
	kvfree(zlo);
}

static const struct blk_se_ops zloop_se_ops = {
	.report_elements	= zloop_report_elements,
	.remove_element		= zloop_remove_element,
	.restore_elements	= zloop_restore_elements,
};

static const struct block_device_operations zloop_fops = {
	.owner			= THIS_MODULE,
	.open			= zloop_open,
	.report_zones		= zloop_report_zones,
	.free_disk		= zloop_free_disk,
	.se_ops			= &zloop_se_ops,
};

__printf(3, 4)
static struct file *zloop_filp_open_fmt(int oflags, umode_t mode,
		const char *fmt, ...)
{
	struct file *file;
	va_list ap;
	char *p;

	va_start(ap, fmt);
	p = kvasprintf(GFP_KERNEL, fmt, ap);
	va_end(ap);

	if (!p)
		return ERR_PTR(-ENOMEM);
	file = filp_open(p, oflags, mode);
	kfree(p);
	return file;
}

static int zloop_get_block_size(struct zloop_device *zlo,
				struct zloop_zone *zone)
{
	struct block_device *sb_bdev = zone->file->f_mapping->host->i_sb->s_bdev;
	struct kstat st;

	/*
	 * Use the dio alignment of the file system if provided.  The incoming
	 * request's bio_vec is forwarded to the backing file unchanged, so its
	 * required memory alignment becomes the device's dma_alignment when
	 * used for direct-io.  The file system reports zeroed alignments if the
	 * file can't be used for direct-io at all, so fall back to the block
	 * device limits in that case.
	 */
	if (!vfs_getattr(&zone->file->f_path, &st, STATX_DIOALIGN, 0) &&
	    (st.result_mask & STATX_DIOALIGN) && st.dio_mem_align) {
		zlo->block_size = st.dio_offset_align;
		zlo->dio_mem_align = min(st.dio_mem_align - 1, PAGE_SIZE - 1);
	} else if (sb_bdev) {
		zlo->block_size = bdev_physical_block_size(sb_bdev);
		zlo->dio_mem_align = bdev_dma_alignment(sb_bdev);
	} else {
		zlo->block_size = SECTOR_SIZE;
		zlo->dio_mem_align = SECTOR_SIZE - 1;
	}

	/*
	 * Prefer the FS block size for the device block size when it is no
	 * larger than 4K; otherwise keep the direct I/O / physical block size
	 * selected above.
	 */
	if (file_inode(zone->file)->i_sb->s_blocksize <= SZ_4K)
		zlo->block_size = file_inode(zone->file)->i_sb->s_blocksize;

	if (zlo->zone_capacity & ((zlo->block_size >> SECTOR_SHIFT) - 1)) {
		pr_err("Zone capacity is not aligned to block size %u\n",
		       zlo->block_size);
		return -EINVAL;
	}

	return 0;
}

static int zloop_init_zone(struct zloop_device *zlo, struct zloop_options *opts,
			   unsigned int zone_no, bool restore)
{
	struct zloop_zone *zone = &zlo->zones[zone_no];
	int oflags = O_RDWR;
	int ret;

	mutex_init(&zone->lock);
	INIT_LIST_HEAD(&zone->open_zone_entry);
	spin_lock_init(&zone->wp_lock);
	zone->start = (sector_t)zone_no << zlo->zone_shift;

	/* If we are emulating storage elements, assign one to the zone. */
	if (zlo->stor_elements != ZLOOP_STOR_ELEMENTS_NONE) {
		unsigned int nr_elems = zlo->nr_elements;
		unsigned int se_idx;

		if (zlo->stor_elements == ZLOOP_STOR_ELEMENTS_PAIRS)
			nr_elems /= 2;
		se_idx = zone_no % nr_elems;
		zlo->elements[se_idx].nr_zones++;

		zone->wr_se_id = se_idx + 1;
		zone->rd_se_id = zone->wr_se_id;
		if (zlo->stor_elements == ZLOOP_STOR_ELEMENTS_PAIRS) {
			zone->rd_se_id += nr_elems;
			zlo->elements[zone->rd_se_id - 1].nr_zones =
				zlo->elements[se_idx].nr_zones;
		}
	}

	if (!restore)
		oflags |= O_CREAT;

	if (!opts->buffered_io)
		oflags |= O_DIRECT;

	zone->file = zloop_filp_open_fmt(oflags, 0600, "%s/%u/%s-%06u",
				zlo->base_dir, zlo->id,
				zone_no < zlo->nr_conv_zones ? "cnv" : "seq",
				zone_no);
	if (IS_ERR(zone->file)) {
		pr_err("Failed to open zone %u file %s/%u/%s-%06u (err=%ld)",
		       zone_no, zlo->base_dir, zlo->id,
		       zone_no < zlo->nr_conv_zones ? "cnv" : "seq",
		       zone_no, PTR_ERR(zone->file));
		return PTR_ERR(zone->file);
	}

	ret = file_check_backing(zone->file, FMODE_READ | FMODE_WRITE, 0);
	if (ret)
		goto out_fput;

	if (!zlo->block_size) {
		ret = zloop_get_block_size(zlo, zone);
		if (ret)
			goto out_fput;
	}

	if (zone_no < zlo->nr_conv_zones) {
		sector_t file_sectors;
		struct kstat stat;

		/* Conventional zone file. */
		set_bit(ZLOOP_ZONE_CONV, &zone->flags);
		zone->cond = BLK_ZONE_COND_NOT_WP;
		zone->wp = U64_MAX;

		ret = vfs_getattr(&zone->file->f_path, &stat, STATX_SIZE, 0);
		if (ret < 0) {
			pr_err("Failed to get zone %u file stat\n", zone_no);
			goto out_fput;
		}
		file_sectors = stat.size >> SECTOR_SHIFT;

		if (restore && file_sectors != zlo->zone_size) {
			pr_err("Invalid conventional zone %u file size (%llu sectors != %llu)\n",
			       zone_no, file_sectors, zlo->zone_size);
			ret = -EINVAL;
			goto out_fput;
		}

		ret = vfs_truncate(&zone->file->f_path,
				   zlo->zone_size << SECTOR_SHIFT);
		if (ret < 0) {
			pr_err("Failed to truncate zone %u file (err=%d)\n",
			       zone_no, ret);
			goto out_fput;
		}
	} else {
		/* Sequential zone file. */
		mutex_lock(&zone->lock);
		ret = zloop_update_seq_zone(zlo, zone_no);
		mutex_unlock(&zone->lock);
		if (ret)
			goto out_fput;
	}

	return 0;

out_fput:
	fput(zone->file);
	return ret;
}

#define ZLOOP_MIN_STOR_ELEMENTS			2
#define ZLOOP_MAX_STOR_ELEMENTS			32
#define ZLOOP_MIN_ZONES_PER_STOR_ELEMENTS	32

static int zloop_create_storage_elements(struct zloop_device *zlo)
{
	struct blk_se *se, *paired_se;
	unsigned int i, nr_elems, nr_elements;

	/*
	 * Calculate the number of storage elements we are going to emulate.
	 * To achieve a somewhat realistic emulation, we want at least
	 * ZLOOP_MIN_STOR_ELEMENTS storage elements, and no more than
	 * ZLOOP_MAX_STOR_ELEMENTS, with a number of zones per storage element
	 * that is at least ZLOOP_MIN_ZONES_PER_STOR_ELEMENTS. This means that
	 * we need at least ZLOOP_MIN_STOR_ELEMENTS zones.
	 */
	if (zlo->nr_zones < ZLOOP_MIN_STOR_ELEMENTS)
		return -EINVAL;

	if (zlo->nr_zones <= ZLOOP_MAX_STOR_ELEMENTS * 2)
		nr_elements = ZLOOP_MIN_STOR_ELEMENTS;
	else
		nr_elements =
			min(ZLOOP_MAX_STOR_ELEMENTS,
			    zlo->nr_zones / ZLOOP_MIN_ZONES_PER_STOR_ELEMENTS);

	/*
	 * If we are emulating pairs of read and write storage elements, we need
	 * double the number of storage element descriptors.
	 */
	nr_elems = nr_elements;
	if (zlo->stor_elements == ZLOOP_STOR_ELEMENTS_PAIRS)
		nr_elems *= 2;
	zlo->elements = kzalloc_objs(struct blk_se, nr_elems);
	if (!zlo->elements)
		return -ENOMEM;

	for (i = 0, se = zlo->elements; i < nr_elements; i++, se++) {
		se->id = i + 1;
		if (zlo->stor_elements == ZLOOP_STOR_ELEMENTS_PAIRS)
			se->type = BLK_SE_TYPE_WRITE;
		else
			se->type = BLK_SE_TYPE_RDWR;
		se->status = BLK_SE_STS_OK;
	}

	/*
	 * If we are emulating pairs of read and write storage elements,
	 * initialize the read elements paired with the write elements we just
	 * initialized.
	 */
	if (zlo->stor_elements == ZLOOP_STOR_ELEMENTS_PAIRS) {
		for (i = 0; i < nr_elements; i++, se++) {
			se->id = nr_elements + i + 1;
			paired_se = &zlo->elements[i];
			se->paired_id = paired_se->id;
			paired_se->paired_id = se->id;
			se->type = BLK_SE_TYPE_READ;
			se->status = BLK_SE_STS_OK;
		}
	}

	zlo->nr_elements = nr_elems;

	return 0;
}

static void zloop_storage_elements_sync(struct zloop_device *zlo)
{
	if (zlo->stor_elements == ZLOOP_STOR_ELEMENTS_NONE)
		return;

	/*
	 * Wait for the completion of any remove or restore operation that may
	 * be on-going.
	 */
	mutex_lock(&zlo->stor_elements_lock);

	while (READ_ONCE(zlo->remove_element_id)) {
		mutex_unlock(&zlo->stor_elements_lock);
		wait_var_event(&zlo->remove_element_id,
			       !READ_ONCE(zlo->remove_element_id));
		mutex_lock(&zlo->stor_elements_lock);
	}

	while (READ_ONCE(zlo->restore_in_progress)) {
		mutex_unlock(&zlo->stor_elements_lock);
		wait_var_event(&zlo->restore_in_progress,
			       !READ_ONCE(zlo->restore_in_progress));
		mutex_lock(&zlo->stor_elements_lock);
	}

	mutex_unlock(&zlo->stor_elements_lock);
}

static bool zloop_dev_exists(struct zloop_device *zlo)
{
	struct file *cnv, *seq;
	bool exists;

	cnv = zloop_filp_open_fmt(O_RDONLY, 0600, "%s/%u/cnv-%06u",
				  zlo->base_dir, zlo->id, 0);
	seq = zloop_filp_open_fmt(O_RDONLY, 0600, "%s/%u/seq-%06u",
				  zlo->base_dir, zlo->id, 0);
	exists = !IS_ERR(cnv) || !IS_ERR(seq);

	if (!IS_ERR(cnv))
		fput(cnv);
	if (!IS_ERR(seq))
		fput(seq);

	return exists;
}

static int zloop_ctl_add(struct zloop_options *opts)
{
	struct queue_limits lim = {
		.max_hw_sectors		= SZ_1M >> SECTOR_SHIFT,
		.chunk_sectors		= opts->zone_size,
		.features		= BLK_FEAT_ZONED | BLK_FEAT_WRITE_CACHE,

	};
	unsigned int nr_zones, i, j;
	struct zloop_device *zlo;
	int ret = -EINVAL;
	bool restore;

	if (opts->mask & ZLOOP_OPT_ELEMENT_ID) {
		pr_err("Invalid option specified for add\n");
		return -EINVAL;
	}

	__module_get(THIS_MODULE);

	nr_zones = opts->capacity >> ilog2(opts->zone_size);
	if (opts->nr_conv_zones >= nr_zones) {
		pr_err("Invalid number of conventional zones %u\n",
		       opts->nr_conv_zones);
		goto out;
	}

	if (opts->max_open_zones > nr_zones - opts->nr_conv_zones) {
		pr_err("Invalid maximum number of open zones %u\n",
		       opts->max_open_zones);
		goto out;
	}

	zlo = kvzalloc_flex(*zlo, zones, nr_zones);
	if (!zlo) {
		ret = -ENOMEM;
		goto out;
	}
	WRITE_ONCE(zlo->state, Zlo_creating);
	spin_lock_init(&zlo->open_zones_lock);
	INIT_LIST_HEAD(&zlo->open_zones_lru_list);
	mutex_init(&zlo->stor_elements_lock);

	ret = mutex_lock_killable(&zloop_ctl_mutex);
	if (ret)
		goto out_free_dev;

	/* Allocate id, if @opts->id >= 0, we're requesting that specific id */
	if (opts->id >= 0) {
		ret = idr_alloc(&zloop_index_idr, zlo,
				  opts->id, opts->id + 1, GFP_KERNEL);
		if (ret == -ENOSPC)
			ret = -EEXIST;
	} else {
		ret = idr_alloc(&zloop_index_idr, zlo, 0, 0, GFP_KERNEL);
	}
	mutex_unlock(&zloop_ctl_mutex);
	if (ret < 0)
		goto out_free_dev;

	zlo->id = ret;
	zlo->zone_shift = ilog2(opts->zone_size);
	zlo->zone_size = opts->zone_size;
	if (opts->zone_capacity)
		zlo->zone_capacity = opts->zone_capacity;
	else
		zlo->zone_capacity = zlo->zone_size;
	zlo->nr_zones = nr_zones;
	zlo->nr_conv_zones = opts->nr_conv_zones;
	zlo->max_open_zones = opts->max_open_zones;
	zlo->buffered_io = opts->buffered_io;
	zlo->zone_append = opts->zone_append;
	if (zlo->zone_append)
		zlo->ordered_zone_append = opts->ordered_zone_append;
	zlo->discard_write_cache = opts->discard_write_cache;
	zlo->stor_elements = opts->stor_elements;

	if (zlo->stor_elements != ZLOOP_STOR_ELEMENTS_NONE) {
		ret = zloop_create_storage_elements(zlo);
		if (ret)
			goto out_free_idr;
	}

	zlo->workqueue = alloc_workqueue("zloop%d", WQ_UNBOUND | WQ_FREEZABLE,
				opts->nr_queues * opts->queue_depth, zlo->id);
	if (!zlo->workqueue) {
		ret = -ENOMEM;
		goto out_destroy_storage_elements;
	}

	/*
	 * Use an ordered workqueue for strongly ordered zone append operations
	 * so that we can keep processing the operations in the same order as
	 * they are submitted.
	 */
	if (zlo->ordered_zone_append) {
		zlo->append_workqueue =
			alloc_ordered_workqueue("zloop%d_append", WQ_FREEZABLE,
						zlo->id);
		if (!zlo->append_workqueue) {
			ret = -ENOMEM;
			goto out_destroy_workqueue;
		}
	}

	if (opts->base_dir)
		zlo->base_dir = kstrdup(opts->base_dir, GFP_KERNEL);
	else
		zlo->base_dir = kstrdup(ZLOOP_DEF_BASE_DIR, GFP_KERNEL);
	if (!zlo->base_dir) {
		ret = -ENOMEM;
		goto out_destroy_workqueue;
	}

	zlo->data_dir = zloop_filp_open_fmt(O_RDONLY | O_DIRECTORY, 0, "%s/%u",
					    zlo->base_dir, zlo->id);
	if (IS_ERR(zlo->data_dir)) {
		ret = PTR_ERR(zlo->data_dir);
		pr_warn("Failed to open directory %s/%u (err=%d)\n",
			zlo->base_dir, zlo->id, ret);
		goto out_free_base_dir;
	}

	/*
	 * If we already have zone files, we are restoring a device created by a
	 * previous add operation. In this case, zloop_init_zone() will check
	 * that the zone files are consistent with the zone configuration given.
	 */
	restore = zloop_dev_exists(zlo);
	for (i = 0; i < nr_zones; i++) {
		ret = zloop_init_zone(zlo, opts, i, restore);
		if (ret)
			goto out_close_files;
	}

	lim.physical_block_size = zlo->block_size;
	lim.logical_block_size = zlo->block_size;
	/* Direct I/O forwards the request pages to the backing files as-is. */
	if (!opts->buffered_io)
		lim.dma_alignment = max_t(unsigned int, zlo->dio_mem_align,
					  SECTOR_SIZE - 1);
	if (zlo->zone_append)
		lim.max_hw_zone_append_sectors = lim.max_hw_sectors;
	lim.max_open_zones = zlo->max_open_zones;

	zlo->tag_set.ops = &zloop_mq_ops;
	zlo->tag_set.nr_hw_queues = opts->nr_queues;
	zlo->tag_set.queue_depth = opts->queue_depth;
	zlo->tag_set.numa_node = NUMA_NO_NODE;
	zlo->tag_set.cmd_size = sizeof(struct zloop_cmd);
	zlo->tag_set.driver_data = zlo;

	ret = blk_mq_alloc_tag_set(&zlo->tag_set);
	if (ret) {
		pr_err("blk_mq_alloc_tag_set failed (err=%d)\n", ret);
		goto out_close_files;
	}

	zlo->disk = blk_mq_alloc_disk(&zlo->tag_set, &lim, zlo);
	if (IS_ERR(zlo->disk)) {
		ret = PTR_ERR(zlo->disk);
		pr_err("blk_mq_alloc_disk failed (err=%d)\n", ret);
		goto out_cleanup_tags;
	}
	zlo->disk->flags = GENHD_FL_NO_PART;
	zlo->disk->fops = &zloop_fops;
	zlo->disk->private_data = zlo;
	sprintf(zlo->disk->disk_name, "zloop%d", zlo->id);
	set_capacity(zlo->disk, (u64)lim.chunk_sectors * zlo->nr_zones);

	ret = blk_revalidate_disk_zones(zlo->disk);
	if (ret)
		goto out_cleanup_disk;

	ret = add_disk(zlo->disk);
	if (ret) {
		pr_err("add_disk failed (err=%d)\n", ret);
		goto out_cleanup_disk;
	}

	mutex_lock(&zloop_ctl_mutex);
	WRITE_ONCE(zlo->state, Zlo_live);
	mutex_unlock(&zloop_ctl_mutex);

	pr_info("zloop: device %d, %u zones of %llu MiB, %u B block size\n",
		zlo->id, zlo->nr_zones,
		((sector_t)zlo->zone_size << SECTOR_SHIFT) >> 20,
		zlo->block_size);
	if (zlo->nr_elements)
		pr_info("zloop%d: %u storage elements\n",
			zlo->id, zlo->nr_elements);

	pr_info("zloop%d: using %s%s zone append\n",
		zlo->id,
		zlo->ordered_zone_append ? "ordered " : "",
		zlo->zone_append ? "native" : "emulated");

	return 0;

out_cleanup_disk:
	put_disk(zlo->disk);
out_cleanup_tags:
	blk_mq_free_tag_set(&zlo->tag_set);
out_close_files:
	for (j = 0; j < i; j++) {
		struct zloop_zone *zone = &zlo->zones[j];

		if (!IS_ERR_OR_NULL(zone->file))
			fput(zone->file);
	}
	fput(zlo->data_dir);
out_free_base_dir:
	kfree(zlo->base_dir);
out_destroy_workqueue:
	destroy_workqueue(zlo->workqueue);
	if (zlo->append_workqueue)
		destroy_workqueue(zlo->append_workqueue);
out_destroy_storage_elements:
	kfree(zlo->elements);
out_free_idr:
	mutex_lock(&zloop_ctl_mutex);
	idr_remove(&zloop_index_idr, zlo->id);
	mutex_unlock(&zloop_ctl_mutex);
out_free_dev:
	kvfree(zlo);
out:
	module_put(THIS_MODULE);
	if (ret == -ENOENT)
		ret = -EINVAL;
	return ret;
}

static void zloop_forget_cache(struct zloop_device *zlo)
{
	unsigned int i;
	int ret;

	pr_info("%pg: discarding volatile write cache\n", zlo->disk->part0);

	for (i = 0; i < zlo->nr_zones; i++) {
		struct zloop_zone *zone = &zlo->zones[i];
		struct file *file = zone->file;
		sector_t old_wp;

		if (!zloop_zone_is_active(zone))
			continue;

		ret = vfs_getxattr(file_mnt_idmap(file), file_dentry(file),
				"user.zloop.wp", &old_wp, sizeof(old_wp));
		if (ret == -ENODATA) {
			old_wp = 0;
		} else if (ret != sizeof(old_wp)) {
			pr_err("%pg: failed to retrieve write pointer (%d)\n",
				zlo->disk->part0, ret);
			continue;
		}

		if (old_wp > zone->wp)
			continue;
		/*
		 * This should not happen, if we recored a full zone, it can't
		 * be active.
		 */
		if (WARN_ON_ONCE(old_wp == ULLONG_MAX))
			continue;

		vfs_truncate(&file->f_path,
			(old_wp - zone->start) << SECTOR_SHIFT);
	}
}

static int zloop_ctl_remove(struct zloop_options *opts)
{
	struct zloop_device *zlo;
	int ret;

	if (!(opts->mask & ZLOOP_OPT_ID)) {
		pr_err("No ID specified for remove\n");
		return -EINVAL;
	}

	if (opts->mask & ~ZLOOP_OPT_ID) {
		pr_err("Invalid option specified for remove\n");
		return -EINVAL;
	}

	ret = mutex_lock_killable(&zloop_ctl_mutex);
	if (ret)
		return ret;

	zlo = idr_find(&zloop_index_idr, opts->id);
	if (!zlo || zlo->state == Zlo_creating) {
		ret = -ENODEV;
	} else if (zlo->state == Zlo_deleting) {
		ret = -EINVAL;
	} else {
		idr_remove(&zloop_index_idr, zlo->id);
		WRITE_ONCE(zlo->state, Zlo_deleting);
	}

	mutex_unlock(&zloop_ctl_mutex);
	if (ret)
		return ret;

	del_gendisk(zlo->disk);

	zloop_storage_elements_sync(zlo);

	if (zlo->discard_write_cache)
		zloop_forget_cache(zlo);

	put_disk(zlo->disk);

	pr_info("Removed device %d\n", opts->id);

	module_put(THIS_MODULE);

	return 0;
}

static int zloop_ctl_degrade_element(struct zloop_options *opts)
{
	struct zloop_device *zlo;
	int ret = 0;

	if (!(opts->mask & ZLOOP_OPT_ID)) {
		pr_err("No ID specified for degrade_element\n");
		return -EINVAL;
	}

	if (!(opts->mask & ZLOOP_OPT_ELEMENT_ID)) {
		pr_err("No element ID specified for degrade_element\n");
		return -EINVAL;
	}

	if (opts->mask & ~(ZLOOP_OPT_ID | ZLOOP_OPT_ELEMENT_ID)) {
		pr_err("Invalid option specified for degrade_element\n");
		return -EINVAL;
	}

	ret = mutex_lock_killable(&zloop_ctl_mutex);
	if (ret)
		return ret;

	zlo = idr_find(&zloop_index_idr, opts->id);
	if (!zlo || zlo->state == Zlo_creating)
		ret = -ENODEV;
	else if (zlo->state == Zlo_deleting)
		ret = -EINVAL;
	if (ret)
		goto unlock;

	ret = zloop_degrade_element(zlo, opts->element_id);
	if (!ret)
		pr_info("%pg: degraded element %u\n",
			zlo->disk->part0, opts->element_id);

unlock:
	mutex_unlock(&zloop_ctl_mutex);

	return ret;
}

static int zloop_parse_options(struct zloop_options *opts, const char *buf)
{
	substring_t args[MAX_OPT_ARGS];
	char *options, *o, *p;
	unsigned int token;
	int ret = 0;

	/* Set defaults. */
	opts->mask = 0;
	opts->id = ZLOOP_DEF_ID;
	opts->capacity = ZLOOP_DEF_ZONE_SIZE * ZLOOP_DEF_NR_ZONES;
	opts->zone_size = ZLOOP_DEF_ZONE_SIZE;
	opts->nr_conv_zones = ZLOOP_DEF_NR_CONV_ZONES;
	opts->max_open_zones = ZLOOP_DEF_MAX_OPEN_ZONES;
	opts->nr_queues = ZLOOP_DEF_NR_QUEUES;
	opts->queue_depth = ZLOOP_DEF_QUEUE_DEPTH;
	opts->buffered_io = ZLOOP_DEF_BUFFERED_IO;
	opts->zone_append = ZLOOP_DEF_ZONE_APPEND;
	opts->ordered_zone_append = ZLOOP_DEF_ORDERED_ZONE_APPEND;
	opts->stor_elements = ZLOOP_DEF_STOR_ELEMENTS;
	opts->element_id = ZLOOP_DEF_ELEMENT_ID;

	if (!buf)
		return 0;

	/* Skip leading spaces before the options. */
	while (isspace(*buf))
		buf++;

	options = o = kstrdup(buf, GFP_KERNEL);
	if (!options)
		return -ENOMEM;

	/* Parse the options, doing only some light invalid value checks. */
	while ((p = strsep(&o, ",\n")) != NULL) {
		if (!*p)
			continue;

		token = match_token(p, zloop_opt_tokens, args);
		opts->mask |= token;
		switch (token) {
		case ZLOOP_OPT_ID:
			if (match_int(args, &opts->id)) {
				ret = -EINVAL;
				goto out;
			}
			break;
		case ZLOOP_OPT_CAPACITY:
			if (match_uint(args, &token)) {
				ret = -EINVAL;
				goto out;
			}
			if (!token) {
				pr_err("Invalid capacity\n");
				ret = -EINVAL;
				goto out;
			}
			opts->capacity =
				((sector_t)token * SZ_1M) >> SECTOR_SHIFT;
			break;
		case ZLOOP_OPT_ZONE_SIZE:
			if (match_uint(args, &token)) {
				ret = -EINVAL;
				goto out;
			}
			if (!token || token > ZLOOP_MAX_ZONE_SIZE_MB ||
			    !is_power_of_2(token)) {
				pr_err("Invalid zone size %u\n", token);
				ret = -EINVAL;
				goto out;
			}
			opts->zone_size =
				((sector_t)token * SZ_1M) >> SECTOR_SHIFT;
			break;
		case ZLOOP_OPT_ZONE_CAPACITY:
			if (match_uint(args, &token)) {
				ret = -EINVAL;
				goto out;
			}
			if (!token) {
				pr_err("Invalid zone capacity\n");
				ret = -EINVAL;
				goto out;
			}
			opts->zone_capacity =
				((sector_t)token * SZ_1M) >> SECTOR_SHIFT;
			break;
		case ZLOOP_OPT_NR_CONV_ZONES:
			if (match_uint(args, &token)) {
				ret = -EINVAL;
				goto out;
			}
			opts->nr_conv_zones = token;
			break;
		case ZLOOP_OPT_MAX_OPEN_ZONES:
			if (match_uint(args, &token)) {
				ret = -EINVAL;
				goto out;
			}
			opts->max_open_zones = token;
			break;
		case ZLOOP_OPT_BASE_DIR:
			p = match_strdup(args);
			if (!p) {
				ret = -ENOMEM;
				goto out;
			}
			kfree(opts->base_dir);
			opts->base_dir = p;
			break;
		case ZLOOP_OPT_NR_QUEUES:
			if (match_uint(args, &token)) {
				ret = -EINVAL;
				goto out;
			}
			if (!token) {
				pr_err("Invalid number of queues\n");
				ret = -EINVAL;
				goto out;
			}
			opts->nr_queues = min(token, num_online_cpus());
			break;
		case ZLOOP_OPT_QUEUE_DEPTH:
			if (match_uint(args, &token)) {
				ret = -EINVAL;
				goto out;
			}
			if (!token) {
				pr_err("Invalid queue depth\n");
				ret = -EINVAL;
				goto out;
			}
			opts->queue_depth = token;
			break;
		case ZLOOP_OPT_BUFFERED_IO:
			opts->buffered_io = true;
			break;
		case ZLOOP_OPT_ZONE_APPEND:
			if (match_uint(args, &token)) {
				ret = -EINVAL;
				goto out;
			}
			if (token != 0 && token != 1) {
				pr_err("Invalid zone_append value\n");
				ret = -EINVAL;
				goto out;
			}
			opts->zone_append = token;
			break;
		case ZLOOP_OPT_ORDERED_ZONE_APPEND:
			opts->ordered_zone_append = true;
			break;
		case ZLOOP_OPT_DISCARD_WRITE_CACHE:
			opts->discard_write_cache = true;
			break;
		case ZLOOP_OPT_STOR_ELEMENTS:
			if (match_uint(args, &token)) {
				ret = -EINVAL;
				goto out;
			}
			switch (token) {
			case ZLOOP_STOR_ELEMENTS_NONE:
			case ZLOOP_STOR_ELEMENTS_RDWR:
			case ZLOOP_STOR_ELEMENTS_PAIRS:
				break;
			default:
				pr_err("Invalid stor_elements value\n");
				ret = -EINVAL;
				goto out;
			}
			opts->stor_elements = token;
			break;
		case ZLOOP_OPT_ELEMENT_ID:
			if (match_uint(args, &token)) {
				ret = -EINVAL;
				goto out;
			}
			opts->element_id = token;
			break;
		case ZLOOP_OPT_ERR:
		default:
			pr_warn("unknown parameter or missing value '%s'\n", p);
			ret = -EINVAL;
			goto out;
		}
	}

	ret = -EINVAL;
	if (opts->capacity <= opts->zone_size) {
		pr_err("Invalid capacity\n");
		goto out;
	}

	if (opts->zone_capacity > opts->zone_size) {
		pr_err("Invalid zone capacity\n");
		goto out;
	}

	ret = 0;
out:
	kfree(options);
	return ret;
}

enum {
	ZLOOP_CTL_ADD,
	ZLOOP_CTL_REMOVE,
	ZLOOP_CTL_DEGRADE_ELEMENT,
};

static struct zloop_ctl_op {
	int		code;
	const char	*name;
} zloop_ctl_ops[] = {
	{ ZLOOP_CTL_ADD,		"add" },
	{ ZLOOP_CTL_REMOVE,		"remove" },
	{ ZLOOP_CTL_DEGRADE_ELEMENT,	"degrade_element" },
	{ -1,	NULL },
};

static ssize_t zloop_ctl_write(struct file *file, const char __user *ubuf,
			       size_t count, loff_t *pos)
{
	struct zloop_options opts = { };
	struct zloop_ctl_op *op;
	const char *buf, *opts_buf;
	int i, ret;

	if (count > PAGE_SIZE)
		return -ENOMEM;

	buf = memdup_user_nul(ubuf, count);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	for (i = 0; i < ARRAY_SIZE(zloop_ctl_ops); i++) {
		op = &zloop_ctl_ops[i];
		if (!op->name) {
			pr_err("Invalid operation\n");
			ret = -EINVAL;
			goto out;
		}
		if (!strncmp(buf, op->name, strlen(op->name)))
			break;
	}

	if (count <= strlen(op->name))
		opts_buf = NULL;
	else
		opts_buf = buf + strlen(op->name);

	ret = zloop_parse_options(&opts, opts_buf);
	if (ret) {
		pr_err("Failed to parse options\n");
		goto out;
	}

	switch (op->code) {
	case ZLOOP_CTL_ADD:
		ret = zloop_ctl_add(&opts);
		break;
	case ZLOOP_CTL_REMOVE:
		ret = zloop_ctl_remove(&opts);
		break;
	case ZLOOP_CTL_DEGRADE_ELEMENT:
		ret = zloop_ctl_degrade_element(&opts);
		break;
	default:
		pr_err("Invalid operation\n");
		ret = -EINVAL;
		goto out;
	}

out:
	kfree(opts.base_dir);
	kfree(buf);
	return ret ? ret : count;
}

static int zloop_ctl_show(struct seq_file *seq_file, void *private)
{
	const struct match_token *tok;
	int i;

	/* Add operation */
	seq_printf(seq_file, "%s ", zloop_ctl_ops[0].name);
	for (i = 0; i < ARRAY_SIZE(zloop_opt_tokens); i++) {
		tok = &zloop_opt_tokens[i];
		if (!tok->pattern)
			break;
		if (tok->token == ZLOOP_OPT_ELEMENT_ID)
			continue;
		if (i)
			seq_putc(seq_file, ',');
		seq_puts(seq_file, tok->pattern);
	}
	seq_putc(seq_file, '\n');

	/* Remove operation */
	seq_puts(seq_file, zloop_ctl_ops[1].name);
	seq_puts(seq_file, " id=%d\n");

	/* Degrade element operation */
	seq_puts(seq_file, zloop_ctl_ops[2].name);
	seq_puts(seq_file, " id=%d,element_id=%u\n");

	return 0;
}

static int zloop_ctl_open(struct inode *inode, struct file *file)
{
	file->private_data = NULL;
	return single_open(file, zloop_ctl_show, NULL);
}

static int zloop_ctl_release(struct inode *inode, struct file *file)
{
	return single_release(inode, file);
}

static const struct file_operations zloop_ctl_fops = {
	.owner		= THIS_MODULE,
	.open		= zloop_ctl_open,
	.release	= zloop_ctl_release,
	.write		= zloop_ctl_write,
	.read		= seq_read,
};

static struct miscdevice zloop_misc = {
	.minor		= MISC_DYNAMIC_MINOR,
	.name		= "zloop-control",
	.fops		= &zloop_ctl_fops,
};

static int __init zloop_init(void)
{
	int ret;

	ret = misc_register(&zloop_misc);
	if (ret) {
		pr_err("Failed to register misc device: %d\n", ret);
		return ret;
	}
	pr_info("Module loaded\n");

	return 0;
}

static void __exit zloop_exit(void)
{
	misc_deregister(&zloop_misc);
	idr_destroy(&zloop_index_idr);
}

module_init(zloop_init);
module_exit(zloop_exit);

MODULE_DESCRIPTION("Zoned loopback device");
MODULE_LICENSE("GPL");
