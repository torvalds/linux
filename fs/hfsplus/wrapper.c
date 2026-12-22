// SPDX-License-Identifier: GPL-2.0
/*
 *  linux/fs/hfsplus/wrapper.c
 *
 * Copyright (C) 2001
 * Brad Boyer (flar@allandria.com)
 * (C) 2003 Ardis Technologies <roman@ardistech.com>
 *
 * Handling of HFS wrappers around HFS+ volumes
 */

#include <linux/fs.h>
#include <linux/blkdev.h>
#include <linux/cdrom.h>
#include <linux/unaligned.h>

#include "hfsplus_fs.h"
#include "hfsplus_raw.h"

/**
 * struct hfsplus_wd - location of an HFS+ volume embedded in an HFS wrapper
 * @embed_sig: signature of the embedded volume (drEmbedSigWord), in on-disk
 *             byte order. It must be HFSPLUS_VOLHEAD_SIG or HFSPLUS_VOLHEAD_SIGX,
 *             and the embedded volume header must carry the same signature.
 * @ablk_size: size of an allocation block of the wrapper (drAlBlkSiz).
 *             hfsplus_read_mdb() stores it in bytes, and hfsplus_read_wrapper()
 *             converts it in place into 512-byte sectors before using it.
 * @ablk_start: first sector of allocation block 0 of the wrapper (drAlBlSt),
 *              in 512-byte sectors from the start of the wrapper.
 * @embed_start: first allocation block of the embedded volume
 *               (drEmbedExtent.xdrStABN).
 * @embed_count: number of allocation blocks of the embedded volume
 *               (drEmbedExtent.xdrNumABlks).
 *
 * hfsplus_read_mdb() fills it in from the MDB of the wrapper. With
 * @ablk_size in sectors, the embedded volume starts at sector
 * @ablk_start + @embed_start * @ablk_size of the wrapper and is
 * @embed_count * @ablk_size sectors long.
 */
struct hfsplus_wd {
	__be16 embed_sig;
	u32 ablk_size;
	u16 ablk_start;
	u16 embed_start;
	u16 embed_count;
};

/**
 * hfsplus_submit_bio - Perform block I/O
 * @sb: super block of volume for I/O
 * @sector: block to read or write, for blocks of HFSPLUS_SECTOR_SIZE bytes
 * @buf: buffer for I/O
 * @data: output pointer for location of requested data
 * @opf: I/O operation type and flags
 *
 * The unit of I/O is hfsplus_min_io_size(sb), which may be bigger than
 * HFSPLUS_SECTOR_SIZE, and @buf must be sized accordingly. On reads
 * @data will return a pointer to the start of the requested sector,
 * which may not be the same location as @buf.
 *
 * If @sector is not aligned to the bdev logical block size it will
 * be rounded down. For writes this means that @buf should contain data
 * that starts at the rounded-down address. As long as the data was
 * read using hfsplus_submit_bio() and the same buffer is used things
 * will work correctly.
 *
 * Returns: %0 on success else -errno code
 */
int hfsplus_submit_bio(struct super_block *sb, sector_t sector,
		       void *buf, void **data, blk_opf_t opf)
{
	u64 io_size = hfsplus_min_io_size(sb);
	loff_t start = (loff_t)sector << HFSPLUS_SECTOR_SHIFT;
	int offset = start & (io_size - 1);

	if ((opf & REQ_OP_MASK) != REQ_OP_WRITE && data)
		*data = (u8 *)buf + offset;

	/*
	 * Align sector to hardware sector size and find offset. We assume that
	 * io_size is a power of two, which _should_ be true.
	 */
	sector &= ~((io_size >> HFSPLUS_SECTOR_SHIFT) - 1);
	return bdev_rw_virt(sb->s_bdev, sector, buf, io_size, opf);
}

/*
 * Check the HFS wrapper MDB in @bufptr and get the location of the
 * embedded HFS+ volume from it.
 *
 * The volume bitmap of the wrapper follows its MDB, the allocation blocks
 * follow the volume bitmap, and the embedded volume occupies some of the
 * allocation blocks. So, the embedded volume starts beyond the MDB and
 * must end within the wrapper, which is @part_size sectors long.
 */
static int hfsplus_read_mdb(void *bufptr, sector_t part_size,
			    struct hfsplus_wd *wd)
{
	struct hfs_mdb *mdb = bufptr;
	u32 nr_ablks, vbm_start, vbm_sects;
	u64 embed_end;
	u32 extent;
	u16 attrib;

	wd->embed_sig = mdb->drEmbedSigWord;
	if (wd->embed_sig != cpu_to_be16(HFSPLUS_VOLHEAD_SIG) &&
	    wd->embed_sig != cpu_to_be16(HFSPLUS_VOLHEAD_SIGX))
		return 0;

	attrib = be16_to_cpu(mdb->drAtrb);
	if (!(attrib & HFSP_WRAP_ATTRIB_SLOCK) ||
	   !(attrib & HFSP_WRAP_ATTRIB_SPARED))
		return 0;

	wd->ablk_size = be32_to_cpu(mdb->drAlBlkSiz);
	if (wd->ablk_size < HFSPLUS_SECTOR_SIZE)
		return 0;
	if (wd->ablk_size % HFSPLUS_SECTOR_SIZE)
		return 0;
	wd->ablk_start = be16_to_cpu(mdb->drAlBlSt);

	extent = get_unaligned_be32(&mdb->drEmbedExtent);
	wd->embed_start = (extent >> 16) & 0xFFFF;
	wd->embed_count = extent & 0xFFFF;

	nr_ablks = be16_to_cpu(mdb->drNmAlBlks);
	vbm_start = be16_to_cpu(mdb->drVBMSt);
	vbm_sects = DIV_ROUND_UP(nr_ablks, HFSPLUS_SECTOR_SIZE * BITS_PER_BYTE);

	/* The MDB is in the same sector as the HFS+ volume header. */
	if (vbm_start <= HFSPLUS_VOLHEAD_SECTOR ||
	    wd->ablk_start < vbm_start + vbm_sects) {
		pr_err("invalid HFS wrapper layout\n");
		return 0;
	}

	embed_end = (u64)wd->embed_start + wd->embed_count;
	if (!wd->embed_count || embed_end > nr_ablks) {
		pr_err("invalid HFS wrapper embedded extent\n");
		return 0;
	}

	embed_end *= wd->ablk_size >> HFSPLUS_SECTOR_SHIFT;
	embed_end += wd->ablk_start;
	if (embed_end > part_size) {
		pr_err("HFS wrapper embedded volume is beyond the wrapper\n");
		return 0;
	}

	return 1;
}

static int hfsplus_get_last_session(struct super_block *sb,
				    sector_t *start, sector_t *size)
{
	struct cdrom_device_info *cdi = disk_to_cdi(sb->s_bdev->bd_disk);

	/* default values */
	*start = 0;
	*size = bdev_nr_sectors(sb->s_bdev);

	if (HFSPLUS_SB(sb)->session >= 0) {
		struct cdrom_tocentry te;

		if (!cdi)
			return -EINVAL;

		te.cdte_track = HFSPLUS_SB(sb)->session;
		te.cdte_format = CDROM_LBA;
		if (cdrom_read_tocentry(cdi, &te) ||
		    (te.cdte_ctrl & CDROM_DATA_TRACK) != 4) {
			pr_err("invalid session number or type of track\n");
			return -EINVAL;
		}
		*start = (sector_t)te.cdte_addr.lba << 2;
	} else if (cdi) {
		struct cdrom_multisession ms_info;

		ms_info.addr_format = CDROM_LBA;
		if (cdrom_multisession(cdi, &ms_info) == 0 && ms_info.xa_flag)
			*start = (sector_t)ms_info.addr.lba << 2;
	}

	return 0;
}

static int hfsplus_read_vhdr(struct super_block *sb, sector_t part_start)
{
	struct hfsplus_sb_info *sbi = HFSPLUS_SB(sb);

	return hfsplus_submit_bio(sb, part_start + HFSPLUS_VOLHEAD_SECTOR,
				  sbi->s_vhdr_buf, (void **)&sbi->s_vhdr,
				  REQ_OP_READ);
}

static bool is_hfsplus_volume(__be16 sig)
{
	return sig == cpu_to_be16(HFSPLUS_VOLHEAD_SIG) ||
	       sig == cpu_to_be16(HFSPLUS_VOLHEAD_SIGX) ||
	       sig == cpu_to_be16(HFSP_WRAP_MAGIC);
}

/* Find the volume header and fill in some minimum bits in superblock */
/* Takes in super block, returns true if good data read */
int hfsplus_read_wrapper(struct super_block *sb)
{
	struct hfsplus_sb_info *sbi = HFSPLUS_SB(sb);
	struct hfsplus_wd wd;
	sector_t part_start, part_size;
	u32 blocksize;
	int error = 0;

	error = -EINVAL;
	blocksize = sb_min_blocksize(sb, HFSPLUS_SECTOR_SIZE);
	if (!blocksize)
		goto out;

	sbi->min_io_size = blocksize;

	if (hfsplus_get_last_session(sb, &part_start, &part_size))
		goto out;

	error = -ENOMEM;
	sbi->s_vhdr_buf = kmalloc(hfsplus_min_io_size(sb), GFP_KERNEL);
	if (!sbi->s_vhdr_buf)
		goto out;
	sbi->s_backup_vhdr_buf = kmalloc(hfsplus_min_io_size(sb), GFP_KERNEL);
	if (!sbi->s_backup_vhdr_buf)
		goto out_free_vhdr;

	/*
	 * The volume header is in sector HFSPLUS_VOLHEAD_SECTOR of the
	 * volume. The volume can be in a partition of an Apple partition
	 * map, and it can be embedded in an HFS wrapper, whose MDB is in the
	 * same sector. So, the on-disk layout is:
	 *
	 *   [partition map] -> [HFS wrapper] -> HFS+ volume header
	 *
	 * Follow it in this order, each step at most once.
	 */
	error = hfsplus_read_vhdr(sb, part_start);
	if (error)
		goto out_free_backup_vhdr;

	error = -EINVAL;
	if (!is_hfsplus_volume(sbi->s_vhdr->signature)) {
		/*
		 * Check for a partition block. The partition found must
		 * contain the volume itself.
		 *
		 * (should do this only for cdrom/loop though)
		 */
		if (hfs_part_find(sb, &part_start, &part_size))
			goto out_free_backup_vhdr;

		error = hfsplus_read_vhdr(sb, part_start);
		if (error)
			goto out_free_backup_vhdr;

		error = -EINVAL;
		if (!is_hfsplus_volume(sbi->s_vhdr->signature))
			goto out_free_backup_vhdr;
	}

	if (sbi->s_vhdr->signature == cpu_to_be16(HFSP_WRAP_MAGIC)) {
		if (!hfsplus_read_mdb(sbi->s_vhdr, part_size, &wd))
			goto out_free_backup_vhdr;
		wd.ablk_size >>= HFSPLUS_SECTOR_SHIFT;
		part_start += (sector_t)wd.ablk_start +
			       (sector_t)wd.embed_start * wd.ablk_size;
		part_size = (sector_t)wd.embed_count * wd.ablk_size;

		error = hfsplus_read_vhdr(sb, part_start);
		if (error)
			goto out_free_backup_vhdr;
		error = -EINVAL;

		/*
		 * The embedded volume must be the volume that the wrapper
		 * declares, and it must fit in the embedded extent.
		 */
		if (sbi->s_vhdr->signature != wd.embed_sig) {
			pr_err("HFS wrapper embedded volume has signature 0x%04x, not 0x%04x\n",
			       be16_to_cpu(sbi->s_vhdr->signature),
			       be16_to_cpu(wd.embed_sig));
			goto out_free_backup_vhdr;
		}
		if ((u64)be32_to_cpu(sbi->s_vhdr->total_blocks) *
		    be32_to_cpu(sbi->s_vhdr->blocksize) >
		    (u64)part_size << HFSPLUS_SECTOR_SHIFT) {
			pr_err("HFS wrapper embedded volume is larger than its extent\n");
			goto out_free_backup_vhdr;
		}
	}

	/*
	 * Here it must be the HFS+ volume. The volume embedded in a wrapper
	 * cannot be a wrapper again.
	 */
	if (sbi->s_vhdr->signature == cpu_to_be16(HFSPLUS_VOLHEAD_SIGX))
		set_bit(HFSPLUS_SB_HFSX, &sbi->flags);
	else if (sbi->s_vhdr->signature != cpu_to_be16(HFSPLUS_VOLHEAD_SIG))
		goto out_free_backup_vhdr;

	error = hfsplus_submit_bio(sb, part_start + part_size - 2,
				   sbi->s_backup_vhdr_buf,
				   (void **)&sbi->s_backup_vhdr, REQ_OP_READ);
	if (error)
		goto out_free_backup_vhdr;

	error = -EINVAL;
	if (sbi->s_backup_vhdr->signature != sbi->s_vhdr->signature) {
		pr_warn("invalid secondary volume header\n");
		goto out_free_backup_vhdr;
	}

	blocksize = be32_to_cpu(sbi->s_vhdr->blocksize);

	/*
	 * Block size must be at least as large as a sector and a multiple of 2.
	 */
	if (blocksize < HFSPLUS_SECTOR_SIZE || ((blocksize - 1) & blocksize))
		goto out_free_backup_vhdr;
	sbi->alloc_blksz = blocksize;
	sbi->alloc_blksz_shift = ilog2(blocksize);
	blocksize = min_t(u32, sbi->alloc_blksz, PAGE_SIZE);

	/*
	 * Align block size to block offset.
	 */
	while (part_start & ((blocksize >> HFSPLUS_SECTOR_SHIFT) - 1))
		blocksize >>= 1;

	if (sb_set_blocksize(sb, blocksize) != blocksize) {
		pr_err("unable to set blocksize to %u!\n", blocksize);
		goto out_free_backup_vhdr;
	}

	sbi->blockoffset =
		part_start >> (sb->s_blocksize_bits - HFSPLUS_SECTOR_SHIFT);
	sbi->part_start = part_start;
	sbi->sect_count = part_size;
	sbi->fs_shift = sbi->alloc_blksz_shift - sb->s_blocksize_bits;
	return 0;

out_free_backup_vhdr:
	kfree(sbi->s_backup_vhdr_buf);
out_free_vhdr:
	kfree(sbi->s_vhdr_buf);
out:
	return error;
}
