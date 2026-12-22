// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * inode.c
 *
 * vfs' aops, fops, dops and iops
 *
 * Copyright (C) 2002, 2004 Oracle.  All rights reserved.
 */

#include <linux/fs.h>
#include <linux/types.h>
#include <linux/highmem.h>
#include <linux/pagemap.h>
#include <linux/quotaops.h>
#include <linux/iversion.h>
#include <linux/fs_dirent.h>

#include <asm/byteorder.h>

#include <cluster/masklog.h>

#include "ocfs2.h"

#include "alloc.h"
#include "dir.h"
#include "blockcheck.h"
#include "dlmglue.h"
#include "extent_map.h"
#include "file.h"
#include "heartbeat.h"
#include "inode.h"
#include "journal.h"
#include "namei.h"
#include "suballoc.h"
#include "super.h"
#include "symlink.h"
#include "sysfile.h"
#include "uptodate.h"
#include "xattr.h"
#include "refcounttree.h"
#include "ocfs2_trace.h"
#include "filecheck.h"

#include "buffer_head_io.h"

struct ocfs2_find_inode_args
{
	u64		fi_blkno;
	unsigned long	fi_ino;
	unsigned int	fi_flags;
	unsigned int	fi_sysfile_type;
};

static int ocfs2_read_locked_inode(struct inode *inode,
				   struct ocfs2_find_inode_args *args);
static int ocfs2_init_locked_inode(struct inode *inode, void *opaque);
static int ocfs2_find_actor(struct inode *inode, void *opaque);
static int ocfs2_truncate_for_delete(struct ocfs2_super *osb,
				    struct inode *inode,
				    struct buffer_head *fe_bh);

static int ocfs2_filecheck_read_inode_block_full(struct inode *inode,
						 struct buffer_head **bh,
						 int flags, int type);
static int ocfs2_filecheck_validate_inode_block(struct super_block *sb,
						struct buffer_head *bh);
static int ocfs2_filecheck_repair_inode_block(struct super_block *sb,
						      struct buffer_head *bh);

static bool ocfs2_dinode_has_zero_nlink_or_mode(struct ocfs2_dinode *di)
{
	/*
	 * An open-unlinked inode legitimately has a zero link count on disk:
	 * ocfs2_unlink() drops the last link and ocfs2_orphan_add() sets
	 * OCFS2_ORPHANED_FL, while OCFS2_VALID_FL is only cleared later by
	 * ocfs2_remove_inode().  DIO orphans keep their link count, so they
	 * need no exemption here.
	 */
	if (le32_to_cpu(di->i_flags) & OCFS2_ORPHANED_FL)
		return false;

	return !ocfs2_read_links_count(di) || !di->i_mode;
}

static bool ocfs2_dinode_has_wrong_blkno(struct ocfs2_dinode *di, u64 blkno)
{
	return le64_to_cpu(di->i_blkno) != blkno;
}

static bool ocfs2_dinode_has_no_valid_flag(struct ocfs2_dinode *di)
{
	return !(le32_to_cpu(di->i_flags) & OCFS2_VALID_FL);
}

static bool ocfs2_dinode_has_wrong_fs_generation(struct super_block *sb,
						 struct ocfs2_dinode *di)
{
	return le32_to_cpu(di->i_fs_generation) != OCFS2_SB(sb)->fs_generation;
}

static bool ocfs2_dinode_has_invalid_suballoc_slot(struct ocfs2_dinode *di)
{
	return le16_to_cpu(di->i_suballoc_slot) == (u16)OCFS2_INVALID_SLOT &&
		!(le32_to_cpu(di->i_flags) & OCFS2_SYSTEM_FL);
}

static bool ocfs2_dinode_has_out_of_range_suballoc_slot(struct super_block *sb,
							struct ocfs2_dinode *di)
{
	return le16_to_cpu(di->i_suballoc_slot) != (u16)OCFS2_INVALID_SLOT &&
		(u32)le16_to_cpu(di->i_suballoc_slot) > OCFS2_SB(sb)->max_slots - 1;
}

static bool ocfs2_dinode_has_bad_suballoc_bit(struct super_block *sb,
					      struct ocfs2_dinode *di)
{
	return le16_to_cpu(di->i_suballoc_bit) >= ocfs2_suballoc_bits_per_block(sb);
}

static bool ocfs2_dinode_has_bad_orphaned_slot(struct super_block *sb,
					       struct ocfs2_dinode *di)
{
	return (le32_to_cpu(di->i_flags) & OCFS2_ORPHANED_FL) &&
		le16_to_cpu(di->i_orphaned_slot) >= OCFS2_SB(sb)->max_slots;
}

static bool ocfs2_dinode_has_bad_dio_orphaned_slot(struct super_block *sb,
						   struct ocfs2_dinode *di)
{
	return (le32_to_cpu(di->i_flags) & OCFS2_DIO_ORPHANED_FL) &&
		le16_to_cpu(di->i_dio_orphaned_slot) >= OCFS2_SB(sb)->max_slots;
}

static bool ocfs2_valid_inode_mode(umode_t mode)
{
	return fs_umode_to_ftype(mode) != FT_UNKNOWN;
}

static bool ocfs2_dinode_has_unexpected_rdev(struct ocfs2_dinode *di)
{
	umode_t mode = le16_to_cpu(di->i_mode);

	if (le32_to_cpu(di->i_flags) & OCFS2_SYSTEM_FL)
		return false;

	return !S_ISCHR(mode) && !S_ISBLK(mode) && di->id1.dev1.i_rdev != 0;
}

static bool ocfs2_dinode_has_size_without_clusters(struct super_block *sb,
						   struct ocfs2_dinode *di)
{
	umode_t mode = le16_to_cpu(di->i_mode);

	if (le32_to_cpu(di->i_flags) & OCFS2_SYSTEM_FL)
		return false;
	if (le16_to_cpu(di->i_dyn_features) & OCFS2_INLINE_DATA_FL)
		return false;
	if (!le64_to_cpu(di->i_size) || le32_to_cpu(di->i_clusters))
		return false;

	if (S_ISDIR(mode))
		return true;

	return !ocfs2_sparse_alloc(OCFS2_SB(sb)) && S_ISREG(mode);
}

static bool ocfs2_dinode_has_inline_data(struct ocfs2_dinode *di)
{
	return le16_to_cpu(di->i_dyn_features) & OCFS2_INLINE_DATA_FL;
}

static bool ocfs2_dinode_has_inline_clusters(struct ocfs2_dinode *di)
{
	return le32_to_cpu(di->i_clusters) != 0;
}

static bool ocfs2_dinode_has_oversized_inline_data(struct super_block *sb,
						   struct ocfs2_dinode *di)
{
	/*
	 * The maximum is a signed int and can go negative, because
	 * i_xattr_inline_size is itself unvalidated.  Keep the comparison
	 * signed: an unsigned bound would turn a negative maximum into a
	 * huge one and let the oversized id_count through.
	 */
	return le16_to_cpu(di->id2.i_data.id_count) >
		ocfs2_max_inline_data_with_xattr(sb, di);
}

static bool ocfs2_dinode_has_inline_size_over_count(struct ocfs2_dinode *di)
{
	return le64_to_cpu(di->i_size) > le16_to_cpu(di->id2.i_data.id_count);
}

/*
 * Unlike the similar test in ocfs2_dinode_has_extents(), this does not require
 * a non-zero i_size: a zero-length fast symlink is still validated here.
 */
static bool ocfs2_dinode_is_fast_symlink(struct ocfs2_dinode *di)
{
	return S_ISLNK(le16_to_cpu(di->i_mode)) && !le32_to_cpu(di->i_clusters);
}

static bool ocfs2_dinode_has_oversized_fast_symlink(struct super_block *sb,
						    struct ocfs2_dinode *di)
{
	return le64_to_cpu(di->i_size) >= ocfs2_fast_symlink_chars(sb);
}

static bool ocfs2_dinode_has_unterminated_fast_symlink(struct super_block *sb,
						       struct ocfs2_dinode *di)
{
	u64 i_size = le64_to_cpu(di->i_size);

	/*
	 * Bound the strnlen() here rather than relying on the caller having
	 * rejected an oversized i_size first.  i_size comes from disk, and
	 * ocfs2_fast_symlink_chars() is exactly the space available in the
	 * inode block, so without this bound the read can run past it.
	 * An oversized i_size is reported by
	 * ocfs2_dinode_has_oversized_fast_symlink() instead.
	 */
	if (i_size >= ocfs2_fast_symlink_chars(sb))
		return false;

	return strnlen((char *)di->id2.i_symlink, i_size + 1) != i_size;
}

static bool ocfs2_dinode_has_chain_list(struct ocfs2_dinode *di)
{
	return le32_to_cpu(di->i_flags) & OCFS2_CHAIN_FL;
}

static bool ocfs2_dinode_has_bad_chain_count(struct super_block *sb,
					     struct ocfs2_dinode *di)
{
	return le16_to_cpu(di->id2.i_chain.cl_count) !=
		ocfs2_chain_recs_per_inode(sb);
}

static bool ocfs2_dinode_has_bad_chain_next_free(struct ocfs2_dinode *di)
{
	return le16_to_cpu(di->id2.i_chain.cl_next_free_rec) >
		le16_to_cpu(di->id2.i_chain.cl_count);
}

static bool ocfs2_dinode_has_bad_chain_bpc(struct super_block *sb,
					   struct ocfs2_dinode *di)
{
	u16 bpc = 1 << (OCFS2_SB(sb)->s_clustersize_bits - sb->s_blocksize_bits);

	return OCFS2_SB(sb)->bitmap_blkno &&
		OCFS2_SB(sb)->bitmap_blkno != le64_to_cpu(di->i_blkno) &&
		le16_to_cpu(di->id2.i_chain.cl_bpc) != bpc;
}

static bool ocfs2_dinode_has_bad_chain_cpg(struct super_block *sb,
					   struct ocfs2_dinode *di)
{
	u32 bits_per_group = (u32)le16_to_cpu(di->id2.i_chain.cl_cpg) *
		(u32)le16_to_cpu(di->id2.i_chain.cl_bpc);

	/*
	 * A block group holds cl_cpg * cl_bpc bits, the first of which is its
	 * own descriptor, so fewer than two leaves nothing to allocate.  A
	 * suballocator group descriptor is a single block, so the count must
	 * also fit the bitmap size ocfs2_validate_gd_parent() enforces on
	 * bg_bits.  The global bitmap is exempt as in the bits-per-cluster
	 * check above: it never grows, and its group size comes from
	 * ocfs2_group_bitmap_size() rather than from cl_cpg.
	 */
	return OCFS2_SB(sb)->bitmap_blkno &&
		OCFS2_SB(sb)->bitmap_blkno != le64_to_cpu(di->i_blkno) &&
		(bits_per_group < 2 ||
		 bits_per_group > ocfs2_suballoc_bits_per_block(sb));
}

static bool ocfs2_dinode_has_refcount_without_loc(struct ocfs2_dinode *di)
{
	return (le16_to_cpu(di->i_dyn_features) & OCFS2_HAS_REFCOUNT_FL) &&
		!di->i_refcount_loc;
}

static bool ocfs2_dinode_has_zero_extent_count(struct ocfs2_dinode *di)
{
	return le16_to_cpu(di->id2.i_list.l_count) == 0;
}

static bool ocfs2_dinode_has_oversized_extent_count(struct super_block *sb,
						    struct ocfs2_dinode *di)
{
	/*
	 * The exact capacity depends on i_xattr_inline_size, another
	 * unvalidated on-disk field. Inline xattrs only shrink the list, so
	 * the no-xattr maximum is a safe upper bound that a valid l_count
	 * never exceeds.
	 */
	return le16_to_cpu(di->id2.i_list.l_count) >
		ocfs2_extent_recs_per_inode(sb);
}

static bool ocfs2_dinode_has_bad_extent_next_free(struct ocfs2_dinode *di)
{
	return le16_to_cpu(di->id2.i_list.l_next_free_rec) >
		le16_to_cpu(di->id2.i_list.l_count);
}

void ocfs2_set_inode_flags(struct inode *inode)
{
	unsigned int flags = OCFS2_I(inode)->ip_attr;

	inode->i_flags &= ~(S_IMMUTABLE |
		S_SYNC | S_APPEND | S_NOATIME | S_DIRSYNC);

	if (flags & FS_IMMUTABLE_FL)
		inode->i_flags |= S_IMMUTABLE;

	if (flags & FS_SYNC_FL)
		inode->i_flags |= S_SYNC;
	if (flags & FS_APPEND_FL)
		inode->i_flags |= S_APPEND;
	if (flags & FS_NOATIME_FL)
		inode->i_flags |= S_NOATIME;
	if (flags & FS_DIRSYNC_FL)
		inode->i_flags |= S_DIRSYNC;
}

/* Propagate flags from i_flags to OCFS2_I(inode)->ip_attr */
void ocfs2_get_inode_flags(struct ocfs2_inode_info *oi)
{
	unsigned int flags = oi->vfs_inode.i_flags;

	oi->ip_attr &= ~(FS_SYNC_FL | FS_APPEND_FL | FS_IMMUTABLE_FL |
			FS_NOATIME_FL | FS_DIRSYNC_FL);
	if (flags & S_SYNC)
		oi->ip_attr |= FS_SYNC_FL;
	if (flags & S_APPEND)
		oi->ip_attr |= FS_APPEND_FL;
	if (flags & S_IMMUTABLE)
		oi->ip_attr |= FS_IMMUTABLE_FL;
	if (flags & S_NOATIME)
		oi->ip_attr |= FS_NOATIME_FL;
	if (flags & S_DIRSYNC)
		oi->ip_attr |= FS_DIRSYNC_FL;
}

struct inode *ocfs2_ilookup(struct super_block *sb, u64 blkno)
{
	struct ocfs2_find_inode_args args;

	args.fi_blkno = blkno;
	args.fi_flags = 0;
	args.fi_ino = ino_from_blkno(sb, blkno);
	args.fi_sysfile_type = 0;

	return ilookup5(sb, blkno, ocfs2_find_actor, &args);
}
struct inode *ocfs2_iget(struct ocfs2_super *osb, u64 blkno, unsigned flags,
			 int sysfile_type)
{
	int rc = -ESTALE;
	struct inode *inode = NULL;
	struct super_block *sb = osb->sb;
	struct ocfs2_find_inode_args args;
	journal_t *journal = osb->journal->j_journal;

	trace_ocfs2_iget_begin((unsigned long long)blkno, flags,
			       sysfile_type);

	/* Ok. By now we've either got the offsets passed to us by the
	 * caller, or we just pulled them off the bh. Lets do some
	 * sanity checks to make sure they're OK. */
	if (blkno == 0) {
		inode = ERR_PTR(-EINVAL);
		mlog_errno(PTR_ERR(inode));
		goto bail;
	}

	args.fi_blkno = blkno;
	args.fi_flags = flags;
	args.fi_ino = ino_from_blkno(sb, blkno);
	args.fi_sysfile_type = sysfile_type;

	inode = iget5_locked(sb, args.fi_ino, ocfs2_find_actor,
			     ocfs2_init_locked_inode, &args);
	/* inode was *not* in the inode cache. 2.6.x requires
	 * us to do our own read_inode call and unlock it
	 * afterwards. */
	if (inode == NULL) {
		inode = ERR_PTR(-ENOMEM);
		mlog_errno(PTR_ERR(inode));
		goto bail;
	}
	trace_ocfs2_iget5_locked(inode_state_read_once(inode));
	if (inode_state_read_once(inode) & I_NEW) {
		rc = ocfs2_read_locked_inode(inode, &args);
		unlock_new_inode(inode);
	}
	if (is_bad_inode(inode)) {
		iput(inode);
		inode = ERR_PTR(rc);
		goto bail;
	}

	/*
	 * Set transaction id's of transactions that have to be committed
	 * to finish f[data]sync. We set them to currently running transaction
	 * as we cannot be sure that the inode or some of its metadata isn't
	 * part of the transaction - the inode could have been reclaimed and
	 * now it is reread from disk.
	 */
	if (journal) {
		transaction_t *transaction;
		tid_t tid;
		struct ocfs2_inode_info *oi = OCFS2_I(inode);

		read_lock(&journal->j_state_lock);
		if (journal->j_running_transaction)
			transaction = journal->j_running_transaction;
		else
			transaction = journal->j_committing_transaction;
		if (transaction)
			tid = transaction->t_tid;
		else
			tid = journal->j_commit_sequence;
		read_unlock(&journal->j_state_lock);
		oi->i_sync_tid = tid;
		oi->i_datasync_tid = tid;
	}

bail:
	if (!IS_ERR(inode)) {
		trace_ocfs2_iget_end(inode, 
			(unsigned long long)OCFS2_I(inode)->ip_blkno);
	}

	return inode;
}

static int ocfs2_dinode_has_extents(struct ocfs2_dinode *di)
{
	/* inodes flagged with other stuff in id2 */
	if (le32_to_cpu(di->i_flags) &
	    (OCFS2_SUPER_BLOCK_FL | OCFS2_LOCAL_ALLOC_FL | OCFS2_CHAIN_FL |
	     OCFS2_DEALLOC_FL))
		return 0;
	/* i_flags doesn't indicate when id2 is a fast symlink */
	if (S_ISLNK(le16_to_cpu(di->i_mode)) && le64_to_cpu(di->i_size) &&
	    !le32_to_cpu(di->i_clusters))
		return 0;
	if (le16_to_cpu(di->i_dyn_features) & OCFS2_INLINE_DATA_FL)
		return 0;

	return 1;
}

/*
 * here's how inodes get read from disk:
 * iget5_locked -> find_actor -> OCFS2_FIND_ACTOR
 * found? : return the in-memory inode
 * not found? : get_new_inode -> OCFS2_INIT_LOCKED_INODE
 */

static int ocfs2_find_actor(struct inode *inode, void *opaque)
{
	struct ocfs2_find_inode_args *args = NULL;
	struct ocfs2_inode_info *oi = OCFS2_I(inode);
	int ret = 0;

	args = opaque;

	mlog_bug_on_msg(!inode, "No inode in find actor!\n");

	trace_ocfs2_find_actor(inode, inode->i_ino, opaque, args->fi_blkno);

	if (oi->ip_blkno != args->fi_blkno)
		goto bail;

	ret = 1;
bail:
	return ret;
}

/*
 * initialize the new inode, but don't do anything that would cause
 * us to sleep.
 * return 0 on success, 1 on failure
 */
static int ocfs2_init_locked_inode(struct inode *inode, void *opaque)
{
	struct ocfs2_find_inode_args *args = opaque;
#ifdef CONFIG_LOCKDEP
	static struct lock_class_key ocfs2_sysfile_lock_key[NUM_SYSTEM_INODES];
	static struct lock_class_key ocfs2_quota_ip_alloc_sem_key,
				     ocfs2_file_ip_alloc_sem_key;
#endif

	inode->i_ino = args->fi_ino;
	OCFS2_I(inode)->ip_blkno = args->fi_blkno;
#ifdef CONFIG_LOCKDEP
	switch (args->fi_sysfile_type) {
	case BAD_BLOCK_SYSTEM_INODE:
		break;
	case GLOBAL_INODE_ALLOC_SYSTEM_INODE:
		lockdep_set_class(&inode->i_rwsem,
				  &ocfs2_sysfile_lock_key[GLOBAL_INODE_ALLOC_SYSTEM_INODE]);
		break;
	case SLOT_MAP_SYSTEM_INODE:
		lockdep_set_class(&inode->i_rwsem,
				  &ocfs2_sysfile_lock_key[SLOT_MAP_SYSTEM_INODE]);
		break;
	case HEARTBEAT_SYSTEM_INODE:
		lockdep_set_class(&inode->i_rwsem,
				  &ocfs2_sysfile_lock_key[HEARTBEAT_SYSTEM_INODE]);
		break;
	case GLOBAL_BITMAP_SYSTEM_INODE:
		lockdep_set_class(&inode->i_rwsem,
				  &ocfs2_sysfile_lock_key[GLOBAL_BITMAP_SYSTEM_INODE]);
		break;
	case USER_QUOTA_SYSTEM_INODE:
		lockdep_set_class(&inode->i_rwsem,
				  &ocfs2_sysfile_lock_key[USER_QUOTA_SYSTEM_INODE]);
		break;
	case GROUP_QUOTA_SYSTEM_INODE:
		lockdep_set_class(&inode->i_rwsem,
				  &ocfs2_sysfile_lock_key[GROUP_QUOTA_SYSTEM_INODE]);
		break;
	case ORPHAN_DIR_SYSTEM_INODE:
		lockdep_set_class(&inode->i_rwsem,
				  &ocfs2_sysfile_lock_key[ORPHAN_DIR_SYSTEM_INODE]);
		break;
	case EXTENT_ALLOC_SYSTEM_INODE:
		lockdep_set_class(&inode->i_rwsem,
				  &ocfs2_sysfile_lock_key[EXTENT_ALLOC_SYSTEM_INODE]);
		break;
	case INODE_ALLOC_SYSTEM_INODE:
		lockdep_set_class(&inode->i_rwsem,
				  &ocfs2_sysfile_lock_key[INODE_ALLOC_SYSTEM_INODE]);
		break;
	case JOURNAL_SYSTEM_INODE:
		lockdep_set_class(&inode->i_rwsem,
				  &ocfs2_sysfile_lock_key[JOURNAL_SYSTEM_INODE]);
		break;
	case LOCAL_ALLOC_SYSTEM_INODE:
		lockdep_set_class(&inode->i_rwsem,
				  &ocfs2_sysfile_lock_key[LOCAL_ALLOC_SYSTEM_INODE]);
		break;
	case TRUNCATE_LOG_SYSTEM_INODE:
		lockdep_set_class(&inode->i_rwsem,
				  &ocfs2_sysfile_lock_key[TRUNCATE_LOG_SYSTEM_INODE]);
		break;
	case LOCAL_USER_QUOTA_SYSTEM_INODE:
		lockdep_set_class(&inode->i_rwsem,
				  &ocfs2_sysfile_lock_key[LOCAL_USER_QUOTA_SYSTEM_INODE]);
		break;
	case LOCAL_GROUP_QUOTA_SYSTEM_INODE:
		lockdep_set_class(&inode->i_rwsem,
				  &ocfs2_sysfile_lock_key[LOCAL_GROUP_QUOTA_SYSTEM_INODE]);
		break;
	default:
		WARN_ONCE(1, "Unknown sysfile type %d\n", args->fi_sysfile_type);
	}
	if (args->fi_sysfile_type == USER_QUOTA_SYSTEM_INODE ||
	    args->fi_sysfile_type == GROUP_QUOTA_SYSTEM_INODE ||
	    args->fi_sysfile_type == LOCAL_USER_QUOTA_SYSTEM_INODE ||
	    args->fi_sysfile_type == LOCAL_GROUP_QUOTA_SYSTEM_INODE)
		lockdep_set_class(&OCFS2_I(inode)->ip_alloc_sem,
				  &ocfs2_quota_ip_alloc_sem_key);
	else
		lockdep_set_class(&OCFS2_I(inode)->ip_alloc_sem,
				  &ocfs2_file_ip_alloc_sem_key);
#endif

	return 0;
}

void ocfs2_populate_inode(struct inode *inode, struct ocfs2_dinode *fe,
			  int create_ino)
{
	struct super_block *sb;
	struct ocfs2_super *osb;
	int use_plocks = 1;

	sb = inode->i_sb;
	osb = OCFS2_SB(sb);

	if ((osb->s_mount_opt & OCFS2_MOUNT_LOCALFLOCKS) ||
	    ocfs2_mount_local(osb) || !ocfs2_stack_supports_plocks())
		use_plocks = 0;

	/*
	 * These have all been checked by ocfs2_read_inode_block() or set
	 * by ocfs2_mknod_locked(), so a failure is a code bug.
	 */
	BUG_ON(!OCFS2_IS_VALID_DINODE(fe));  /* This means that read_inode
						cannot create a superblock
						inode today.  change if
						that is needed. */
	BUG_ON(!(fe->i_flags & cpu_to_le32(OCFS2_VALID_FL)));
	BUG_ON(le32_to_cpu(fe->i_fs_generation) != osb->fs_generation);


	OCFS2_I(inode)->ip_clusters = le32_to_cpu(fe->i_clusters);
	OCFS2_I(inode)->ip_attr = le32_to_cpu(fe->i_attr);
	OCFS2_I(inode)->ip_dyn_features = le16_to_cpu(fe->i_dyn_features);

	inode_set_iversion(inode, 1);
	inode->i_generation = le32_to_cpu(fe->i_generation);
	inode->i_rdev = huge_decode_dev(le64_to_cpu(fe->id1.dev1.i_rdev));
	inode->i_mode = le16_to_cpu(fe->i_mode);
	i_uid_write(inode, le32_to_cpu(fe->i_uid));
	i_gid_write(inode, le32_to_cpu(fe->i_gid));

	/* Fast symlinks will have i_size but no allocated clusters. */
	if (S_ISLNK(inode->i_mode) && !fe->i_clusters) {
		inode->i_blocks = 0;
		inode->i_mapping->a_ops = &ocfs2_fast_symlink_aops;
	} else {
		inode->i_blocks = ocfs2_inode_sector_count(inode);
		inode->i_mapping->a_ops = &ocfs2_aops;
	}
	inode_set_atime(inode, le64_to_cpu(fe->i_atime),
		        le32_to_cpu(fe->i_atime_nsec));
	inode_set_mtime(inode, le64_to_cpu(fe->i_mtime),
		        le32_to_cpu(fe->i_mtime_nsec));
	inode_set_ctime(inode, le64_to_cpu(fe->i_ctime),
		        le32_to_cpu(fe->i_ctime_nsec));

	if (OCFS2_I(inode)->ip_blkno != le64_to_cpu(fe->i_blkno))
		mlog(ML_ERROR,
		     "ip_blkno %llu != i_blkno %llu!\n",
		     (unsigned long long)OCFS2_I(inode)->ip_blkno,
		     (unsigned long long)le64_to_cpu(fe->i_blkno));

	set_nlink(inode, ocfs2_read_links_count(fe));

	trace_ocfs2_populate_inode(OCFS2_I(inode)->ip_blkno,
				   le32_to_cpu(fe->i_flags));
	if (fe->i_flags & cpu_to_le32(OCFS2_SYSTEM_FL)) {
		OCFS2_I(inode)->ip_flags |= OCFS2_INODE_SYSTEM_FILE;
		inode->i_flags |= S_NOQUOTA;
	}
  
	if (fe->i_flags & cpu_to_le32(OCFS2_LOCAL_ALLOC_FL)) {
		OCFS2_I(inode)->ip_flags |= OCFS2_INODE_BITMAP;
	} else if (fe->i_flags & cpu_to_le32(OCFS2_BITMAP_FL)) {
		OCFS2_I(inode)->ip_flags |= OCFS2_INODE_BITMAP;
	} else if (fe->i_flags & cpu_to_le32(OCFS2_QUOTA_FL)) {
		inode->i_flags |= S_NOQUOTA;
	} else if (fe->i_flags & cpu_to_le32(OCFS2_SUPER_BLOCK_FL)) {
		/* we can't actually hit this as read_inode can't
		 * handle superblocks today ;-) */
		BUG();
	}

	switch (inode->i_mode & S_IFMT) {
	    case S_IFREG:
		    if (use_plocks)
			    inode->i_fop = &ocfs2_fops;
		    else
			    inode->i_fop = &ocfs2_fops_no_plocks;
		    inode->i_op = &ocfs2_file_iops;
		    i_size_write(inode, le64_to_cpu(fe->i_size));
		    break;
	    case S_IFDIR:
		    inode->i_op = &ocfs2_dir_iops;
		    if (use_plocks)
			    inode->i_fop = &ocfs2_dops;
		    else
			    inode->i_fop = &ocfs2_dops_no_plocks;
		    i_size_write(inode, le64_to_cpu(fe->i_size));
		    OCFS2_I(inode)->ip_dir_lock_gen = 1;
		    break;
	    case S_IFLNK:
		    inode->i_op = &ocfs2_symlink_inode_operations;
		    inode_nohighmem(inode);
		    i_size_write(inode, le64_to_cpu(fe->i_size));
		    break;
	    default:
		    inode->i_op = &ocfs2_special_file_iops;
		    init_special_inode(inode, inode->i_mode,
				       inode->i_rdev);
		    break;
	}

	if (create_ino) {
		inode->i_ino = ino_from_blkno(inode->i_sb,
			       le64_to_cpu(fe->i_blkno));

		/*
		 * If we ever want to create system files from kernel,
		 * the generation argument to
		 * ocfs2_inode_lock_res_init() will have to change.
		 */
		BUG_ON(le32_to_cpu(fe->i_flags) & OCFS2_SYSTEM_FL);

		ocfs2_inode_lock_res_init(&OCFS2_I(inode)->ip_inode_lockres,
					  OCFS2_LOCK_TYPE_META, 0, inode);

		ocfs2_inode_lock_res_init(&OCFS2_I(inode)->ip_open_lockres,
					  OCFS2_LOCK_TYPE_OPEN, 0, inode);
	}

	ocfs2_inode_lock_res_init(&OCFS2_I(inode)->ip_rw_lockres,
				  OCFS2_LOCK_TYPE_RW, inode->i_generation,
				  inode);

	ocfs2_set_inode_flags(inode);

	OCFS2_I(inode)->ip_last_used_slot = 0;
	OCFS2_I(inode)->ip_last_used_group = 0;

	if (S_ISDIR(inode->i_mode))
		ocfs2_resv_set_type(&OCFS2_I(inode)->ip_la_data_resv,
				    OCFS2_RESV_FLAG_DIR);
}

static int ocfs2_read_locked_inode(struct inode *inode,
				   struct ocfs2_find_inode_args *args)
{
	struct super_block *sb;
	struct ocfs2_super *osb;
	struct ocfs2_dinode *fe;
	struct buffer_head *bh = NULL;
	int status, can_lock, lock_level = 0;
	u32 generation = 0;

	status = -EINVAL;
	sb = inode->i_sb;
	osb = OCFS2_SB(sb);

	/*
	 * To improve performance of cold-cache inode stats, we take
	 * the cluster lock here if possible.
	 *
	 * Generally, OCFS2 never trusts the contents of an inode
	 * unless it's holding a cluster lock, so taking it here isn't
	 * a correctness issue as much as it is a performance
	 * improvement.
	 *
	 * There are three times when taking the lock is not a good idea:
	 *
	 * 1) During startup, before we have initialized the DLM.
	 *
	 * 2) If we are reading certain system files which never get
	 *    cluster locks (local alloc, truncate log).
	 *
	 * 3) If the process doing the iget() is responsible for
	 *    orphan dir recovery. We're holding the orphan dir lock and
	 *    can get into a deadlock with another process on another
	 *    node in ->delete_inode().
	 *
	 * #1 and #2 can be simply solved by never taking the lock
	 * here for system files (which are the only type we read
	 * during mount). It's a heavier approach, but our main
	 * concern is user-accessible files anyway.
	 *
	 * #3 works itself out because we'll eventually take the
	 * cluster lock before trusting anything anyway.
	 */
	can_lock = !(args->fi_flags & OCFS2_FI_FLAG_SYSFILE)
		&& !(args->fi_flags & OCFS2_FI_FLAG_ORPHAN_RECOVERY)
		&& !ocfs2_mount_local(osb);

	trace_ocfs2_read_locked_inode(
		(unsigned long long)OCFS2_I(inode)->ip_blkno, can_lock);

	/*
	 * To maintain backwards compatibility with older versions of
	 * ocfs2-tools, we still store the generation value for system
	 * files. The only ones that actually matter to userspace are
	 * the journals, but it's easier and inexpensive to just flag
	 * all system files similarly.
	 */
	if (args->fi_flags & OCFS2_FI_FLAG_SYSFILE)
		generation = osb->fs_generation;

	ocfs2_inode_lock_res_init(&OCFS2_I(inode)->ip_inode_lockres,
				  OCFS2_LOCK_TYPE_META,
				  generation, inode);

	ocfs2_inode_lock_res_init(&OCFS2_I(inode)->ip_open_lockres,
				  OCFS2_LOCK_TYPE_OPEN,
				  0, inode);

	if (can_lock) {
		status = ocfs2_open_lock(inode);
		if (status) {
			make_bad_inode(inode);
			mlog_errno(status);
			return status;
		}
		status = ocfs2_inode_lock(inode, NULL, lock_level);
		if (status) {
			make_bad_inode(inode);
			mlog_errno(status);
			return status;
		}
	}

	if (args->fi_flags & OCFS2_FI_FLAG_ORPHAN_RECOVERY) {
		status = ocfs2_try_open_lock(inode, 0);
		if (status) {
			make_bad_inode(inode);
			return status;
		}
	}

	if (can_lock) {
		if (args->fi_flags & OCFS2_FI_FLAG_FILECHECK_CHK)
			status = ocfs2_filecheck_read_inode_block_full(inode,
						&bh, OCFS2_BH_IGNORE_CACHE, 0);
		else if (args->fi_flags & OCFS2_FI_FLAG_FILECHECK_FIX)
			status = ocfs2_filecheck_read_inode_block_full(inode,
						&bh, OCFS2_BH_IGNORE_CACHE, 1);
		else
			status = ocfs2_read_inode_block_full(inode,
						&bh, OCFS2_BH_IGNORE_CACHE);
	} else {
		status = ocfs2_read_blocks_sync(osb, args->fi_blkno, 1, &bh);
		/*
		 * If buffer is in jbd, then its checksum may not have been
		 * computed as yet.
		 */
		if (!status && !buffer_jbd(bh)) {
			if (args->fi_flags & OCFS2_FI_FLAG_FILECHECK_CHK)
				status = ocfs2_filecheck_validate_inode_block(
								osb->sb, bh);
			else if (args->fi_flags & OCFS2_FI_FLAG_FILECHECK_FIX)
				status = ocfs2_filecheck_repair_inode_block(
								osb->sb, bh);
			else
				status = ocfs2_validate_inode_block(
								osb->sb, bh);
		}
	}
	if (status < 0) {
		mlog_errno(status);
		goto bail;
	}

	status = -EINVAL;
	fe = (struct ocfs2_dinode *) bh->b_data;

	/*
	 * The caller must know whether it is asking for a system file inode
	 * or not so the proper lock names can be built.  Since i_flags comes
	 * from disk, a mismatch is filesystem corruption instead of a code
	 * bug, so handle it with ocfs2_error() rather than BUG_ON().
	 */
	if (!!(fe->i_flags & cpu_to_le32(OCFS2_SYSTEM_FL)) !=
	    !!(args->fi_flags & OCFS2_FI_FLAG_SYSFILE)) {
		status = ocfs2_error(osb->sb,
				     "Inode %llu: system file state is ambiguous\n",
				     (unsigned long long)args->fi_blkno);
		goto bail;
	}

	if (S_ISCHR(le16_to_cpu(fe->i_mode)) ||
	    S_ISBLK(le16_to_cpu(fe->i_mode)))
		inode->i_rdev = huge_decode_dev(le64_to_cpu(fe->id1.dev1.i_rdev));

	ocfs2_populate_inode(inode, fe, 0);

	BUG_ON(args->fi_blkno != le64_to_cpu(fe->i_blkno));

	if (buffer_dirty(bh) && !buffer_jbd(bh)) {
		if (can_lock) {
			ocfs2_inode_unlock(inode, lock_level);
			lock_level = 1;
			ocfs2_inode_lock(inode, NULL, lock_level);
		}
		status = ocfs2_write_block(osb, bh, INODE_CACHE(inode));
		if (status < 0) {
			mlog_errno(status);
			goto bail;
		}
	}

	status = 0;

bail:
	if (can_lock)
		ocfs2_inode_unlock(inode, lock_level);

	if (status < 0)
		make_bad_inode(inode);

	brelse(bh);

	return status;
}

void ocfs2_sync_blockdev(struct super_block *sb)
{
	sync_blockdev(sb->s_bdev);
}

static int ocfs2_truncate_for_delete(struct ocfs2_super *osb,
				     struct inode *inode,
				     struct buffer_head *fe_bh)
{
	int status = 0;
	struct ocfs2_dinode *fe;
	handle_t *handle = NULL;

	fe = (struct ocfs2_dinode *) fe_bh->b_data;

	/*
	 * This check will also skip truncate of inodes with inline
	 * data and fast symlinks.
	 */
	if (fe->i_clusters) {
		if (ocfs2_should_order_data(inode))
			ocfs2_begin_ordered_truncate(inode, 0);

		handle = ocfs2_start_trans(osb, OCFS2_INODE_UPDATE_CREDITS);
		if (IS_ERR(handle)) {
			status = PTR_ERR(handle);
			handle = NULL;
			mlog_errno(status);
			goto out;
		}

		status = ocfs2_journal_access_di(handle, INODE_CACHE(inode),
						 fe_bh,
						 OCFS2_JOURNAL_ACCESS_WRITE);
		if (status < 0) {
			mlog_errno(status);
			goto out;
		}

		i_size_write(inode, 0);

		status = ocfs2_mark_inode_dirty(handle, inode, fe_bh);
		if (status < 0) {
			mlog_errno(status);
			goto out;
		}

		ocfs2_commit_trans(osb, handle);
		handle = NULL;

		status = ocfs2_commit_truncate(osb, inode, fe_bh);
		if (status < 0)
			mlog_errno(status);
	}

out:
	if (handle)
		ocfs2_commit_trans(osb, handle);
	return status;
}

static int ocfs2_remove_inode(struct inode *inode,
			      struct buffer_head *di_bh,
			      struct inode *orphan_dir_inode,
			      struct buffer_head *orphan_dir_bh)
{
	int status;
	struct inode *inode_alloc_inode = NULL;
	struct buffer_head *inode_alloc_bh = NULL;
	handle_t *handle;
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);
	struct ocfs2_dinode *di = (struct ocfs2_dinode *) di_bh->b_data;

	inode_alloc_inode =
		ocfs2_get_system_file_inode(osb, INODE_ALLOC_SYSTEM_INODE,
					    le16_to_cpu(di->i_suballoc_slot));
	if (!inode_alloc_inode) {
		status = -ENOENT;
		mlog_errno(status);
		goto bail;
	}

	inode_lock(inode_alloc_inode);
	status = ocfs2_inode_lock(inode_alloc_inode, &inode_alloc_bh, 1);
	if (status < 0) {
		inode_unlock(inode_alloc_inode);

		mlog_errno(status);
		goto bail;
	}

	handle = ocfs2_start_trans(osb, OCFS2_DELETE_INODE_CREDITS +
				   ocfs2_quota_trans_credits(inode->i_sb));
	if (IS_ERR(handle)) {
		status = PTR_ERR(handle);
		mlog_errno(status);
		goto bail_unlock;
	}

	if (!(OCFS2_I(inode)->ip_flags & OCFS2_INODE_SKIP_ORPHAN_DIR)) {
		status = ocfs2_orphan_del(osb, handle, orphan_dir_inode, inode,
					  orphan_dir_bh, false);
		if (status < 0) {
			mlog_errno(status);
			goto bail_commit;
		}
	}

	/* set the inodes dtime */
	status = ocfs2_journal_access_di(handle, INODE_CACHE(inode), di_bh,
					 OCFS2_JOURNAL_ACCESS_WRITE);
	if (status < 0) {
		mlog_errno(status);
		goto bail_commit;
	}

	di->i_dtime = cpu_to_le64(ktime_get_real_seconds());
	di->i_flags &= cpu_to_le32(~(OCFS2_VALID_FL | OCFS2_ORPHANED_FL));
	ocfs2_journal_dirty(handle, di_bh);

	ocfs2_remove_from_cache(INODE_CACHE(inode), di_bh);
	dquot_free_inode(inode);

	status = ocfs2_free_dinode(handle, inode_alloc_inode,
				   inode_alloc_bh, di);
	if (status < 0)
		mlog_errno(status);

bail_commit:
	ocfs2_commit_trans(osb, handle);
bail_unlock:
	ocfs2_inode_unlock(inode_alloc_inode, 1);
	inode_unlock(inode_alloc_inode);
	brelse(inode_alloc_bh);
bail:
	iput(inode_alloc_inode);

	return status;
}

/*
 * Serialize with orphan dir recovery. If the process doing
 * recovery on this orphan dir does an iget() with the dir
 * i_rwsem held, we'll deadlock here. Instead we detect this
 * and exit early - recovery will wipe this inode for us.
 */
static int ocfs2_check_orphan_recovery_state(struct ocfs2_super *osb,
					     int slot)
{
	int ret = 0;

	spin_lock(&osb->osb_lock);
	if (ocfs2_node_map_test_bit(osb, &osb->osb_recovering_orphan_dirs, slot)) {
		ret = -EDEADLK;
		goto out;
	}
	/* This signals to the orphan recovery process that it should
	 * wait for us to handle the wipe. */
	osb->osb_orphan_wipes[slot]++;
out:
	spin_unlock(&osb->osb_lock);
	trace_ocfs2_check_orphan_recovery_state(slot, ret);
	return ret;
}

static void ocfs2_signal_wipe_completion(struct ocfs2_super *osb,
					 int slot)
{
	spin_lock(&osb->osb_lock);
	osb->osb_orphan_wipes[slot]--;
	spin_unlock(&osb->osb_lock);

	wake_up(&osb->osb_wipe_event);
}

static int ocfs2_wipe_inode(struct inode *inode,
			    struct buffer_head *di_bh)
{
	int status, orphaned_slot = -1;
	struct inode *orphan_dir_inode = NULL;
	struct buffer_head *orphan_dir_bh = NULL;
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);
	struct ocfs2_dinode *di = (struct ocfs2_dinode *) di_bh->b_data;

	if (!(OCFS2_I(inode)->ip_flags & OCFS2_INODE_SKIP_ORPHAN_DIR)) {
		orphaned_slot = le16_to_cpu(di->i_orphaned_slot);

		status = ocfs2_check_orphan_recovery_state(osb, orphaned_slot);
		if (status)
			return status;

		orphan_dir_inode = ocfs2_get_system_file_inode(osb,
							       ORPHAN_DIR_SYSTEM_INODE,
							       orphaned_slot);
		if (!orphan_dir_inode) {
			status = -ENOENT;
			mlog_errno(status);
			goto bail;
		}

		/* Lock the orphan dir. The lock will be held for the entire
		 * delete_inode operation. We do this now to avoid races with
		 * recovery completion on other nodes. */
		inode_lock(orphan_dir_inode);
		status = ocfs2_inode_lock(orphan_dir_inode, &orphan_dir_bh, 1);
		if (status < 0) {
			inode_unlock(orphan_dir_inode);

			mlog_errno(status);
			goto bail;
		}
	}

	/* we do this while holding the orphan dir lock because we
	 * don't want recovery being run from another node to try an
	 * inode delete underneath us -- this will result in two nodes
	 * truncating the same file! */
	status = ocfs2_truncate_for_delete(osb, inode, di_bh);
	if (status < 0) {
		mlog_errno(status);
		goto bail_unlock_dir;
	}

	/* Remove any dir index tree */
	if (S_ISDIR(inode->i_mode)) {
		status = ocfs2_dx_dir_truncate(inode, di_bh);
		if (status) {
			mlog_errno(status);
			goto bail_unlock_dir;
		}
	}

	/*Free extended attribute resources associated with this inode.*/
	status = ocfs2_xattr_remove(inode, di_bh);
	if (status < 0) {
		mlog_errno(status);
		goto bail_unlock_dir;
	}

	status = ocfs2_remove_refcount_tree(inode, di_bh);
	if (status < 0) {
		mlog_errno(status);
		goto bail_unlock_dir;
	}

	status = ocfs2_remove_inode(inode, di_bh, orphan_dir_inode,
				    orphan_dir_bh);
	if (status < 0)
		mlog_errno(status);

bail_unlock_dir:
	if (OCFS2_I(inode)->ip_flags & OCFS2_INODE_SKIP_ORPHAN_DIR)
		return status;

	ocfs2_inode_unlock(orphan_dir_inode, 1);
	inode_unlock(orphan_dir_inode);
	brelse(orphan_dir_bh);
bail:
	iput(orphan_dir_inode);
	ocfs2_signal_wipe_completion(osb, orphaned_slot);

	return status;
}

/* There is a series of simple checks that should be done before a
 * trylock is even considered. Encapsulate those in this function. */
static int ocfs2_inode_is_valid_to_delete(struct inode *inode)
{
	int ret = 0;
	struct ocfs2_inode_info *oi = OCFS2_I(inode);
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);

	trace_ocfs2_inode_is_valid_to_delete(current, osb->dc_task,
					     (unsigned long long)oi->ip_blkno,
					     oi->ip_flags);

	/* We shouldn't be getting here for the root directory
	 * inode.. */
	if (inode == osb->root_inode) {
		mlog(ML_ERROR, "Skipping delete of root inode.\n");
		goto bail;
	}

	/*
	 * If we're coming from downconvert_thread we can't go into our own
	 * voting [hello, deadlock city!] so we cannot delete the inode. But
	 * since we dropped last inode ref when downconverting dentry lock,
	 * we cannot have the file open and thus the node doing unlink will
	 * take care of deleting the inode.
	 */
	if (current == osb->dc_task)
		goto bail;

	spin_lock(&oi->ip_lock);
	/* OCFS2 *never* deletes system files. This should technically
	 * never get here as system file inodes should always have a
	 * positive link count. */
	if (oi->ip_flags & OCFS2_INODE_SYSTEM_FILE) {
		mlog(ML_ERROR, "Skipping delete of system file %llu\n",
		     (unsigned long long)oi->ip_blkno);
		goto bail_unlock;
	}

	ret = 1;
bail_unlock:
	spin_unlock(&oi->ip_lock);
bail:
	return ret;
}

/* Query the cluster to determine whether we should wipe an inode from
 * disk or not.
 *
 * Requires the inode to have the cluster lock. */
static int ocfs2_query_inode_wipe(struct inode *inode,
				  struct buffer_head *di_bh,
				  int *wipe)
{
	int status = 0, reason = 0;
	struct ocfs2_inode_info *oi = OCFS2_I(inode);
	struct ocfs2_dinode *di;

	*wipe = 0;

	trace_ocfs2_query_inode_wipe_begin((unsigned long long)oi->ip_blkno,
					   inode->i_nlink);

	/* While we were waiting for the cluster lock in
	 * ocfs2_delete_inode, another node might have asked to delete
	 * the inode. Recheck our flags to catch this. */
	if (!ocfs2_inode_is_valid_to_delete(inode)) {
		reason = 1;
		goto bail;
	}

	/* Now that we have an up to date inode, we can double check
	 * the link count. */
	if (inode->i_nlink)
		goto bail;

	/* Do some basic inode verification... */
	di = (struct ocfs2_dinode *) di_bh->b_data;
	if (!(di->i_flags & cpu_to_le32(OCFS2_ORPHANED_FL)) &&
	    !(oi->ip_flags & OCFS2_INODE_SKIP_ORPHAN_DIR)) {
		/*
		 * Inodes in the orphan dir must have ORPHANED_FL.  The only
		 * inodes that come back out of the orphan dir are reflink
		 * targets. A reflink target may be moved out of the orphan
		 * dir between the time we scan the directory and the time we
		 * process it. This would lead to HAS_REFCOUNT_FL being set but
		 * ORPHANED_FL not.
		 */
		if (di->i_dyn_features & cpu_to_le16(OCFS2_HAS_REFCOUNT_FL)) {
			reason = 2;
			goto bail;
		}

		/* for lack of a better error? */
		status = -EEXIST;
		mlog(ML_ERROR,
		     "Inode %llu (on-disk %llu) not orphaned! "
		     "Disk flags  0x%x, inode flags 0x%x\n",
		     (unsigned long long)oi->ip_blkno,
		     (unsigned long long)le64_to_cpu(di->i_blkno),
		     le32_to_cpu(di->i_flags), oi->ip_flags);
		goto bail;
	}

	/* has someone already deleted us?! baaad... */
	if (di->i_dtime) {
		status = -EEXIST;
		mlog_errno(status);
		goto bail;
	}

	/*
	 * This is how ocfs2 determines whether an inode is still live
	 * within the cluster. Every node takes a shared read lock on
	 * the inode open lock in ocfs2_read_locked_inode(). When we
	 * get to ->delete_inode(), each node tries to convert it's
	 * lock to an exclusive. Trylocks are serialized by the inode
	 * meta data lock. If the upconvert succeeds, we know the inode
	 * is no longer live and can be deleted.
	 *
	 * Though we call this with the meta data lock held, the
	 * trylock keeps us from ABBA deadlock.
	 */
	status = ocfs2_try_open_lock(inode, 1);
	if (status == -EAGAIN) {
		status = 0;
		reason = 3;
		goto bail;
	}
	if (status < 0) {
		mlog_errno(status);
		goto bail;
	}

	*wipe = 1;
	trace_ocfs2_query_inode_wipe_succ(le16_to_cpu(di->i_orphaned_slot));

bail:
	trace_ocfs2_query_inode_wipe_end(status, reason);
	return status;
}

/* Support function for ocfs2_delete_inode. Will help us keep the
 * inode data in a consistent state for clear_inode. Always truncates
 * pages, optionally sync's them first. */
static void ocfs2_cleanup_delete_inode(struct inode *inode,
				       int sync_data)
{
	trace_ocfs2_cleanup_delete_inode(
		(unsigned long long)OCFS2_I(inode)->ip_blkno, sync_data);
	if (sync_data)
		filemap_write_and_wait(inode->i_mapping);
	truncate_inode_pages_final(&inode->i_data);
}

static void ocfs2_delete_inode(struct inode *inode)
{
	int wipe, status;
	sigset_t oldset;
	unsigned int nofs_flag = 0;
	struct buffer_head *di_bh = NULL;
	struct ocfs2_dinode *di = NULL;

	trace_ocfs2_delete_inode(inode->i_ino,
				 (unsigned long long)OCFS2_I(inode)->ip_blkno,
				 is_bad_inode(inode));

	/* When we fail in read_inode() we mark inode as bad. The second test
	 * catches the case when inode allocation fails before allocating
	 * a block for inode. */
	if (is_bad_inode(inode) || !OCFS2_I(inode)->ip_blkno)
		goto bail;

	if (!ocfs2_inode_is_valid_to_delete(inode)) {
		/* It's probably not necessary to truncate_inode_pages
		 * here but we do it for safety anyway (it will most
		 * likely be a no-op anyway) */
		ocfs2_cleanup_delete_inode(inode, 0);
		goto bail;
	}

	dquot_initialize(inode);

	/* We want to block signals in delete_inode as the lock and
	 * messaging paths may return us -ERESTARTSYS. Which would
	 * cause us to exit early, resulting in inodes being orphaned
	 * forever. */
	ocfs2_block_signals(&oldset);

	/*
	 * Synchronize us against ocfs2_get_dentry. We take this in
	 * shared mode so that all nodes can still concurrently
	 * process deletes.
	 */
	status = ocfs2_nfs_sync_lock(OCFS2_SB(inode->i_sb), 0, &nofs_flag);
	if (status < 0) {
		mlog(ML_ERROR, "getting nfs sync lock(PR) failed %d\n", status);
		ocfs2_cleanup_delete_inode(inode, 0);
		goto bail_unblock;
	}
	/* Lock down the inode. This gives us an up to date view of
	 * it's metadata (for verification), and allows us to
	 * serialize delete_inode on multiple nodes.
	 *
	 * Even though we might be doing a truncate, we don't take the
	 * allocation lock here as it won't be needed - nobody will
	 * have the file open.
	 */
	status = ocfs2_inode_lock(inode, &di_bh, 1);
	if (status < 0) {
		if (status != -ENOENT)
			mlog_errno(status);
		ocfs2_cleanup_delete_inode(inode, 0);
		goto bail_unlock_nfs_sync;
	}

	di = (struct ocfs2_dinode *)di_bh->b_data;
	/* Skip inode deletion and wait for dio orphan entry recovered
	 * first */
	if (unlikely(di->i_flags & cpu_to_le32(OCFS2_DIO_ORPHANED_FL))) {
		ocfs2_cleanup_delete_inode(inode, 0);
		goto bail_unlock_inode;
	}

	/* Query the cluster. This will be the final decision made
	 * before we go ahead and wipe the inode. */
	status = ocfs2_query_inode_wipe(inode, di_bh, &wipe);
	if (!wipe || status < 0) {
		/* Error and remote inode busy both mean we won't be
		 * removing the inode, so they take almost the same
		 * path. */
		if (status < 0)
			mlog_errno(status);

		/* Someone in the cluster has disallowed a wipe of
		 * this inode, or it was never completely
		 * orphaned. Write out the pages and exit now. */
		ocfs2_cleanup_delete_inode(inode, 1);
		goto bail_unlock_inode;
	}

	ocfs2_cleanup_delete_inode(inode, 0);

	status = ocfs2_wipe_inode(inode, di_bh);
	if (status < 0) {
		if (status != -EDEADLK)
			mlog_errno(status);
		goto bail_unlock_inode;
	}

	/*
	 * Mark the inode as successfully deleted.
	 *
	 * This is important for ocfs2_clear_inode() as it will check
	 * this flag and skip any checkpointing work
	 *
	 * ocfs2_stuff_meta_lvb() also uses this flag to invalidate
	 * the LVB for other nodes.
	 */
	OCFS2_I(inode)->ip_flags |= OCFS2_INODE_DELETED;

bail_unlock_inode:
	ocfs2_inode_unlock(inode, 1);
	brelse(di_bh);

bail_unlock_nfs_sync:
	ocfs2_nfs_sync_unlock(OCFS2_SB(inode->i_sb), 0, nofs_flag);

bail_unblock:
	ocfs2_unblock_signals(&oldset);
bail:
	return;
}

static void ocfs2_clear_inode(struct inode *inode)
{
	int status;
	struct ocfs2_inode_info *oi = OCFS2_I(inode);
	struct ocfs2_super *osb = OCFS2_SB(inode->i_sb);

	clear_inode(inode);
	trace_ocfs2_clear_inode((unsigned long long)oi->ip_blkno,
				inode->i_nlink);

	mlog_bug_on_msg(osb == NULL,
			"Inode=%llu\n", inode->i_ino);

	dquot_drop(inode);

	/* To prevent remote deletes we hold open lock before, now it
	 * is time to unlock PR and EX open locks. */
	ocfs2_open_unlock(inode);

	/* Do these before all the other work so that we don't bounce
	 * the downconvert thread while waiting to destroy the locks. */
	ocfs2_mark_lockres_freeing(osb, &oi->ip_rw_lockres);
	ocfs2_mark_lockres_freeing(osb, &oi->ip_inode_lockres);
	ocfs2_mark_lockres_freeing(osb, &oi->ip_open_lockres);

	ocfs2_resv_discard(&osb->osb_la_resmap,
			   &oi->ip_la_data_resv);
	ocfs2_resv_init_once(&oi->ip_la_data_resv);

	/* We very well may get a clear_inode before all an inodes
	 * metadata has hit disk. Of course, we can't drop any cluster
	 * locks until the journal has finished with it. The only
	 * exception here are successfully wiped inodes - their
	 * metadata can now be considered to be part of the system
	 * inodes from which it came. */
	if (!(oi->ip_flags & OCFS2_INODE_DELETED))
		ocfs2_checkpoint_inode(inode);

	mlog_bug_on_msg(!list_empty(&oi->ip_io_markers),
			"Clear inode of %llu, inode has io markers\n",
			(unsigned long long)oi->ip_blkno);
	mlog_bug_on_msg(!list_empty(&oi->ip_unwritten_list),
			"Clear inode of %llu, inode has unwritten extents\n",
			(unsigned long long)oi->ip_blkno);

	ocfs2_extent_map_trunc(inode, 0);

	status = ocfs2_drop_inode_locks(inode);
	if (status < 0)
		mlog_errno(status);

	ocfs2_lock_res_free(&oi->ip_rw_lockres);
	ocfs2_lock_res_free(&oi->ip_inode_lockres);
	ocfs2_lock_res_free(&oi->ip_open_lockres);

	ocfs2_metadata_cache_exit(INODE_CACHE(inode));

	mlog_bug_on_msg(INODE_CACHE(inode)->ci_num_cached,
			"Clear inode of %llu, inode has %u cache items\n",
			(unsigned long long)oi->ip_blkno,
			INODE_CACHE(inode)->ci_num_cached);

	mlog_bug_on_msg(!(INODE_CACHE(inode)->ci_flags & OCFS2_CACHE_FL_INLINE),
			"Clear inode of %llu, inode has a bad flag\n",
			(unsigned long long)oi->ip_blkno);

	mlog_bug_on_msg(spin_is_locked(&oi->ip_lock),
			"Clear inode of %llu, inode is locked\n",
			(unsigned long long)oi->ip_blkno);

	mlog_bug_on_msg(!mutex_trylock(&oi->ip_io_mutex),
			"Clear inode of %llu, io_mutex is locked\n",
			(unsigned long long)oi->ip_blkno);
	mutex_unlock(&oi->ip_io_mutex);

	/*
	 * down_trylock() returns 0, down_write_trylock() returns 1
	 * kernel 1, world 0
	 */
	mlog_bug_on_msg(!down_write_trylock(&oi->ip_alloc_sem),
			"Clear inode of %llu, alloc_sem is locked\n",
			(unsigned long long)oi->ip_blkno);
	up_write(&oi->ip_alloc_sem);

	mlog_bug_on_msg(oi->ip_open_count,
			"Clear inode of %llu has open count %d\n",
			(unsigned long long)oi->ip_blkno, oi->ip_open_count);

	/* Clear all other flags. */
	oi->ip_flags = 0;
	oi->ip_dir_start_lookup = 0;
	oi->ip_blkno = 0ULL;

	/*
	 * ip_jinode is used to track txns against this inode. The journal is
	 * flushed before it is shut down, so an inode cleaned up after that
	 * has nothing left to release. Hold the shutdown lock so a journal
	 * found here stays allocated until the release has finished.
	 */
	down_read(&osb->journal_shutdown_sem);
	if (osb->journal)
		jbd2_journal_release_jbd_inode(osb->journal->j_journal,
					       &oi->ip_jinode);
	up_read(&osb->journal_shutdown_sem);
}

void ocfs2_evict_inode(struct inode *inode)
{
	write_inode_now(inode, 1);

	if (!inode->i_nlink ||
	    (OCFS2_I(inode)->ip_flags & OCFS2_INODE_MAYBE_ORPHANED)) {
		ocfs2_delete_inode(inode);
	} else {
		truncate_inode_pages_final(&inode->i_data);
	}
	ocfs2_clear_inode(inode);
}

/*
 * This is called from our getattr.
 */
int ocfs2_inode_revalidate(struct dentry *dentry)
{
	struct inode *inode = d_inode(dentry);
	int status = 0;

	trace_ocfs2_inode_revalidate(inode,
		inode ? (unsigned long long)OCFS2_I(inode)->ip_blkno : 0ULL,
		inode ? (unsigned long long)OCFS2_I(inode)->ip_flags : 0);

	if (!inode) {
		status = -ENOENT;
		goto bail;
	}

	spin_lock(&OCFS2_I(inode)->ip_lock);
	if (OCFS2_I(inode)->ip_flags & OCFS2_INODE_DELETED) {
		spin_unlock(&OCFS2_I(inode)->ip_lock);
		status = -ENOENT;
		goto bail;
	}
	spin_unlock(&OCFS2_I(inode)->ip_lock);

	/* Let ocfs2_inode_lock do the work of updating our struct
	 * inode for us. */
	status = ocfs2_inode_lock(inode, NULL, 0);
	if (status < 0) {
		if (status != -ENOENT)
			mlog_errno(status);
		goto bail;
	}
	ocfs2_inode_unlock(inode, 0);
bail:
	return status;
}

/*
 * Updates a disk inode from a
 * struct inode.
 * Only takes ip_lock.
 */
int ocfs2_mark_inode_dirty(handle_t *handle,
			   struct inode *inode,
			   struct buffer_head *bh)
{
	int status;
	struct ocfs2_dinode *fe = (struct ocfs2_dinode *) bh->b_data;

	trace_ocfs2_mark_inode_dirty((unsigned long long)OCFS2_I(inode)->ip_blkno);

	status = ocfs2_journal_access_di(handle, INODE_CACHE(inode), bh,
					 OCFS2_JOURNAL_ACCESS_WRITE);
	if (status < 0) {
		mlog_errno(status);
		goto leave;
	}

	spin_lock(&OCFS2_I(inode)->ip_lock);
	fe->i_clusters = cpu_to_le32(OCFS2_I(inode)->ip_clusters);
	ocfs2_get_inode_flags(OCFS2_I(inode));
	fe->i_attr = cpu_to_le32(OCFS2_I(inode)->ip_attr);
	fe->i_dyn_features = cpu_to_le16(OCFS2_I(inode)->ip_dyn_features);
	spin_unlock(&OCFS2_I(inode)->ip_lock);

	fe->i_size = cpu_to_le64(i_size_read(inode));
	ocfs2_set_links_count(fe, inode->i_nlink);
	fe->i_uid = cpu_to_le32(i_uid_read(inode));
	fe->i_gid = cpu_to_le32(i_gid_read(inode));
	fe->i_mode = cpu_to_le16(inode->i_mode);
	fe->i_atime = cpu_to_le64(inode_get_atime_sec(inode));
	fe->i_atime_nsec = cpu_to_le32(inode_get_atime_nsec(inode));
	fe->i_ctime = cpu_to_le64(inode_get_ctime_sec(inode));
	fe->i_ctime_nsec = cpu_to_le32(inode_get_ctime_nsec(inode));
	fe->i_mtime = cpu_to_le64(inode_get_mtime_sec(inode));
	fe->i_mtime_nsec = cpu_to_le32(inode_get_mtime_nsec(inode));

	ocfs2_journal_dirty(handle, bh);
	ocfs2_update_inode_fsync_trans(handle, inode, 1);
leave:
	return status;
}

/*
 *
 * Updates a struct inode from a disk inode.
 * does no i/o, only takes ip_lock.
 */
void ocfs2_refresh_inode(struct inode *inode,
			 struct ocfs2_dinode *fe)
{
	spin_lock(&OCFS2_I(inode)->ip_lock);

	OCFS2_I(inode)->ip_clusters = le32_to_cpu(fe->i_clusters);
	OCFS2_I(inode)->ip_attr = le32_to_cpu(fe->i_attr);
	OCFS2_I(inode)->ip_dyn_features = le16_to_cpu(fe->i_dyn_features);
	ocfs2_set_inode_flags(inode);
	i_size_write(inode, le64_to_cpu(fe->i_size));
	set_nlink(inode, ocfs2_read_links_count(fe));
	i_uid_write(inode, le32_to_cpu(fe->i_uid));
	i_gid_write(inode, le32_to_cpu(fe->i_gid));
	inode->i_mode = le16_to_cpu(fe->i_mode);
	if (S_ISLNK(inode->i_mode) && le32_to_cpu(fe->i_clusters) == 0)
		inode->i_blocks = 0;
	else
		inode->i_blocks = ocfs2_inode_sector_count(inode);
	inode_set_atime(inode, le64_to_cpu(fe->i_atime),
			le32_to_cpu(fe->i_atime_nsec));
	inode_set_mtime(inode, le64_to_cpu(fe->i_mtime),
			le32_to_cpu(fe->i_mtime_nsec));
	inode_set_ctime(inode, le64_to_cpu(fe->i_ctime),
			le32_to_cpu(fe->i_ctime_nsec));

	spin_unlock(&OCFS2_I(inode)->ip_lock);
}

int ocfs2_validate_inode_block(struct super_block *sb,
			       struct buffer_head *bh)
{
	int rc;
	struct ocfs2_dinode *di = (struct ocfs2_dinode *)bh->b_data;

	trace_ocfs2_validate_inode_block((unsigned long long)bh->b_blocknr);

	BUG_ON(!buffer_uptodate(bh));

	/*
	 * If the ecc fails, we return the error but otherwise
	 * leave the filesystem running.  We know any error is
	 * local to this block.
	 */
	rc = ocfs2_validate_meta_ecc(sb, bh->b_data, &di->i_check);
	if (rc) {
		mlog(ML_ERROR, "Checksum failed for dinode %llu\n",
		     (unsigned long long)bh->b_blocknr);
		goto bail;
	}

	if (ocfs2_dinode_has_zero_nlink_or_mode(di)) {
		mlog(ML_ERROR, "Invalid dinode #%llu: "
			"Corrupt state (nlink = %u or mode = %u) detected!\n",
		        (unsigned long long)bh->b_blocknr,
			ocfs2_read_links_count(di), le16_to_cpu(di->i_mode));
		rc = -EFSCORRUPTED;
		goto bail;
	}
	/*
	 * Errors after here are fatal.
	 */

	rc = -EINVAL;

	if (!OCFS2_IS_VALID_DINODE(di)) {
		rc = ocfs2_error(sb, "Invalid dinode #%llu: signature = %.*s\n",
				 (unsigned long long)bh->b_blocknr, 7,
				 di->i_signature);
		goto bail;
	}

	if (ocfs2_dinode_has_wrong_blkno(di, bh->b_blocknr)) {
		rc = ocfs2_error(sb, "Invalid dinode #%llu: i_blkno is %llu\n",
				 (unsigned long long)bh->b_blocknr,
				 (unsigned long long)le64_to_cpu(di->i_blkno));
		goto bail;
	}

	if (ocfs2_dinode_has_no_valid_flag(di)) {
		rc = ocfs2_error(sb,
				 "Invalid dinode #%llu: OCFS2_VALID_FL not set\n",
				 (unsigned long long)bh->b_blocknr);
		goto bail;
	}

	if (ocfs2_dinode_has_wrong_fs_generation(sb, di)) {
		rc = ocfs2_error(sb,
				 "Invalid dinode #%llu: fs_generation is %u\n",
				 (unsigned long long)bh->b_blocknr,
				 le32_to_cpu(di->i_fs_generation));
		goto bail;
	}

	/*
	 * Only system inodes created by mkfs.ocfs2 are allocated from the
	 * global allocator and thus legitimately carry OCFS2_INVALID_SLOT.
	 * Regular inodes are always allocated from a per-slot suballocator.
	 * If a regular inode with OCFS2_INVALID_SLOT was accepted here,
	 * deleting it would pass the slot to get_local_system_inode() via
	 * ocfs2_remove_inode() and trigger BUG_ON(slot == OCFS2_INVALID_SLOT).
	 */
	if (ocfs2_dinode_has_invalid_suballoc_slot(di)) {
		rc = ocfs2_error(sb,
				 "Invalid dinode %llu: suballoc slot %u for non-system inode\n",
				 (unsigned long long)bh->b_blocknr,
				 le16_to_cpu(di->i_suballoc_slot));
		goto bail;
	}

	if (ocfs2_dinode_has_out_of_range_suballoc_slot(sb, di)) {
		rc = ocfs2_error(sb, "Invalid dinode %llu: suballoc slot %u\n",
				 (unsigned long long)bh->b_blocknr,
				 le16_to_cpu(di->i_suballoc_slot));
		goto bail;
	}

	/*
	 * A suballocator block group bitmap is contained in a single block
	 * and starts after the group descriptor header, so a valid suballoc
	 * bit can never exceed ocfs2_suballoc_bits_per_block().  Otherwise
	 * deleting the inode will pass the oversized bit to
	 * _ocfs2_free_suballoc_bits() via ocfs2_free_dinode() and trigger
	 * BUG_ON((count + start_bit) > ocfs2_bits_per_group(cl)), since any
	 * group holds at most ocfs2_suballoc_bits_per_block() bits.
	 */
	if (ocfs2_dinode_has_bad_suballoc_bit(sb, di)) {
		rc = ocfs2_error(sb, "Invalid dinode %llu: suballoc bit %u\n",
				 (unsigned long long)bh->b_blocknr,
				 le16_to_cpu(di->i_suballoc_bit));
		goto bail;
	}

	if (ocfs2_dinode_has_bad_orphaned_slot(sb, di)) {
		rc = ocfs2_error(sb, "Invalid dinode %llu: orphaned slot %u\n",
				 (unsigned long long)bh->b_blocknr,
				 le16_to_cpu(di->i_orphaned_slot));
		goto bail;
	}

	if (ocfs2_dinode_has_bad_dio_orphaned_slot(sb, di)) {
		rc = ocfs2_error(sb, "Invalid dinode %llu: DIO orphaned slot %u\n",
				 (unsigned long long)bh->b_blocknr,
				 le16_to_cpu(di->i_dio_orphaned_slot));
		goto bail;
	}

	/*
	 * Reject dinodes whose i_mode does not name one of the seven
	 * canonical POSIX file types.  ocfs2_populate_inode() copies
	 * i_mode verbatim into inode->i_mode and then dispatches via
	 * switch (mode & S_IFMT) to file/dir/symlink/special_file iops;
	 * an unrecognised type falls into ocfs2_special_file_iops with
	 * init_special_inode(), which interprets i_rdev.  Constrain the
	 * type here so the dispatch only ever sees a value mkfs.ocfs2 /
	 * VFS can produce.
	 */
	if (!ocfs2_valid_inode_mode(le16_to_cpu(di->i_mode))) {
		rc = ocfs2_error(sb,
				 "Invalid dinode #%llu: mode 0%o has unknown file type\n",
				 (unsigned long long)bh->b_blocknr,
				 le16_to_cpu(di->i_mode));
		goto bail;
	}

	/*
	 * id1.dev1.i_rdev is the device-number arm of the id1 union and
	 * is only meaningful for character and block device inodes.  For
	 * any other regular user-visible file type the on-disk value
	 * must be zero.  ocfs2_populate_inode() currently runs
	 *
	 *     inode->i_rdev = huge_decode_dev(le64_to_cpu(fe->id1.dev1.i_rdev));
	 *
	 * unconditionally, before the S_IFMT switch decides whether the
	 * inode is a special file.  As a result, an i_rdev value present
	 * on a non-device inode is silently published into the in-core
	 * inode; a subsequent forced re-read or in-core mode mutation
	 * (cluster peer with raw write access to the shared LUN,
	 * on-disk corruption, or a separately forged dinode) can then
	 * expose the attacker-controlled device number to
	 * init_special_inode() without ever showing an unusual i_mode
	 * at validation time.
	 *
	 * System inodes (OCFS2_SYSTEM_FL) legitimately use the bitmap1
	 * and journal1 arms of the same union (allocator i_used /
	 * i_total counters and the journal ij_flags /
	 * ij_recovery_generation pair); those bytes are not an i_rdev
	 * and must not be checked here.  Restrict the cross-check to
	 * non-system inodes, which is the full attacker-controllable
	 * surface.
	 */
	if (ocfs2_dinode_has_unexpected_rdev(di)) {
		rc = ocfs2_error(sb,
				 "Invalid dinode #%llu: non-device mode 0%o with i_rdev %llu\n",
				 (unsigned long long)bh->b_blocknr,
				 le16_to_cpu(di->i_mode),
				 (unsigned long long)le64_to_cpu(di->id1.dev1.i_rdev));
		goto bail;
	}

	/*
	 * Non-inline directories must not have i_size without allocated
	 * clusters: directory growth adds storage before advancing i_size,
	 * and readdir walks i_size block-by-block.  A forged directory
	 * with zero clusters and a huge i_size would repeatedly fault on
	 * holes while advancing through the claimed size.
	 *
	 * Non-inline regular files have the same invariant on non-sparse
	 * volumes.  Sparse regular files are different: truncate can
	 * legitimately grow i_size without allocating clusters, so keep
	 * the sparse-alloc carveout for S_IFREG only.  System inodes and
	 * inline-data dinodes have their own storage rules.
	 */
	if (ocfs2_dinode_has_size_without_clusters(sb, di)) {
		if (S_ISDIR(le16_to_cpu(di->i_mode)))
			rc = ocfs2_error(sb,
					 "Invalid dinode #%llu: directory i_size %llu with i_clusters 0 and no inline-data flag\n",
					 (unsigned long long)bh->b_blocknr,
					 (unsigned long long)le64_to_cpu(di->i_size));
		else
			rc = ocfs2_error(sb,
					 "Invalid dinode #%llu: regular file i_size %llu with i_clusters 0 and no inline-data flag on non-sparse volume\n",
					 (unsigned long long)bh->b_blocknr,
					 (unsigned long long)le64_to_cpu(di->i_size));
		goto bail;
	}

	rc = ocfs2_validate_inode_xattr(sb, bh->b_blocknr, di);
	if (rc)
		goto bail;

	if (ocfs2_dinode_has_inline_data(di)) {
		struct ocfs2_inline_data *data = &di->id2.i_data;

		if (ocfs2_dinode_has_inline_clusters(di)) {
			rc = ocfs2_error(sb,
					 "Invalid dinode %llu: %u clusters\n",
					 (unsigned long long)bh->b_blocknr,
					 le32_to_cpu(di->i_clusters));
			goto bail;
		}

		if (ocfs2_dinode_has_oversized_inline_data(sb, di)) {
			rc = ocfs2_error(sb,
					 "Invalid dinode #%llu: inline data id_count %u exceeds max %d\n",
					 (unsigned long long)bh->b_blocknr,
					 le16_to_cpu(data->id_count),
					 ocfs2_max_inline_data_with_xattr(sb, di));
			goto bail;
		}

		if (ocfs2_dinode_has_inline_size_over_count(di)) {
			rc = ocfs2_error(sb,
					 "Invalid dinode #%llu: inline data i_size %llu exceeds id_count %u\n",
					 (unsigned long long)bh->b_blocknr,
					 (unsigned long long)le64_to_cpu(di->i_size),
					 le16_to_cpu(data->id_count));
			goto bail;
		}
	}

	if (ocfs2_dinode_is_fast_symlink(di)) {
		int max_inline = ocfs2_fast_symlink_chars(sb);
		u64 i_size = le64_to_cpu(di->i_size);

		if (ocfs2_dinode_has_oversized_fast_symlink(sb, di)) {
			rc = ocfs2_error(sb,
					 "Invalid dinode #%llu: fast symlink i_size %llu exceeds max %d\n",
					 (unsigned long long)bh->b_blocknr,
					 (unsigned long long)i_size,
					 max_inline - 1);
			goto bail;
		}

		if (ocfs2_dinode_has_unterminated_fast_symlink(sb, di)) {
			rc = ocfs2_error(sb,
					 "Invalid dinode #%llu: fast symlink is not NUL-terminated at i_size %llu\n",
					 (unsigned long long)bh->b_blocknr,
					 (unsigned long long)i_size);
			goto bail;
		}
	}

	if (ocfs2_dinode_has_chain_list(di)) {
		struct ocfs2_chain_list *cl = &di->id2.i_chain;

		if (ocfs2_dinode_has_bad_chain_count(sb, di)) {
			rc = ocfs2_error(sb, "Invalid dinode %llu: chain list count %u\n",
					 (unsigned long long)bh->b_blocknr,
					 le16_to_cpu(cl->cl_count));
			goto bail;
		}
		if (ocfs2_dinode_has_bad_chain_next_free(di)) {
			rc = ocfs2_error(sb, "Invalid dinode %llu: chain list index %u\n",
					 (unsigned long long)bh->b_blocknr,
					 le16_to_cpu(cl->cl_next_free_rec));
			goto bail;
		}
		if (ocfs2_dinode_has_bad_chain_bpc(sb, di)) {
			rc = ocfs2_error(sb, "Invalid dinode %llu: bits per cluster %u\n",
					 (unsigned long long)bh->b_blocknr,
					 le16_to_cpu(cl->cl_bpc));
			goto bail;
		}
		if (ocfs2_dinode_has_bad_chain_cpg(sb, di)) {
			rc = ocfs2_error(sb, "Invalid dinode %llu: clusters per group %u\n",
					 (unsigned long long)bh->b_blocknr,
					 le16_to_cpu(cl->cl_cpg));
			goto bail;
		}
	}

	if (ocfs2_dinode_has_refcount_without_loc(di)) {
		rc = ocfs2_error(sb, "Inode #%llu has refcount flag but no i_refcount_loc\n",
				(unsigned long long)bh->b_blocknr);
		goto bail;
	}

	if (ocfs2_dinode_has_extents(di)) {
		struct ocfs2_extent_list *el = &di->id2.i_list;
		u16 count = le16_to_cpu(el->l_count);
		u16 next_free = le16_to_cpu(el->l_next_free_rec);

		if (ocfs2_dinode_has_zero_extent_count(di)) {
			rc = ocfs2_error(sb,
					 "Invalid dinode %llu: extent list l_count is zero\n",
					 (unsigned long long)bh->b_blocknr);
			goto bail;
		}
		if (ocfs2_dinode_has_oversized_extent_count(sb, di)) {
			rc = ocfs2_error(sb,
					 "Invalid dinode %llu: extent list l_count %u exceeds max %u\n",
					 (unsigned long long)bh->b_blocknr, count,
					 ocfs2_extent_recs_per_inode(sb));
			goto bail;
		}
		if (ocfs2_dinode_has_bad_extent_next_free(di)) {
			rc = ocfs2_error(sb,
					 "Invalid dinode %llu: extent list l_next_free_rec %u exceeds l_count %u\n",
					 (unsigned long long)bh->b_blocknr, next_free, count);
			goto bail;
		}
	}

	rc = 0;

bail:
	return rc;
}

static int ocfs2_filecheck_validate_inode_block(struct super_block *sb,
						struct buffer_head *bh)
{
	int rc = 0;
	struct ocfs2_dinode *di = (struct ocfs2_dinode *)bh->b_data;

	trace_ocfs2_filecheck_validate_inode_block(
		(unsigned long long)bh->b_blocknr);

	BUG_ON(!buffer_uptodate(bh));

	/*
	 * Call ocfs2_validate_meta_ecc() first since it has ecc repair
	 * function, but we should not return error immediately when ecc
	 * validation fails, because the reason is quite likely the invalid
	 * inode number inputted.
	 */
	rc = ocfs2_validate_meta_ecc(sb, bh->b_data, &di->i_check);
	if (rc) {
		mlog(ML_ERROR,
		     "Filecheck: checksum failed for dinode %llu\n",
		     (unsigned long long)bh->b_blocknr);
		rc = -OCFS2_FILECHECK_ERR_BLOCKECC;
	}

	if (!OCFS2_IS_VALID_DINODE(di)) {
		mlog(ML_ERROR,
		     "Filecheck: invalid dinode #%llu: signature = %.*s\n",
		     (unsigned long long)bh->b_blocknr, 7, di->i_signature);
		rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
		goto bail;
	} else if (rc)
		goto bail;

	if (ocfs2_dinode_has_wrong_blkno(di, bh->b_blocknr)) {
		mlog(ML_ERROR,
		     "Filecheck: invalid dinode #%llu: i_blkno is %llu\n",
		     (unsigned long long)bh->b_blocknr,
		     (unsigned long long)le64_to_cpu(di->i_blkno));
		rc = -OCFS2_FILECHECK_ERR_BLOCKNO;
		goto bail;
	}

	if (ocfs2_dinode_has_no_valid_flag(di)) {
		mlog(ML_ERROR,
		     "Filecheck: invalid dinode #%llu: OCFS2_VALID_FL "
		     "not set\n",
		     (unsigned long long)bh->b_blocknr);
		rc = -OCFS2_FILECHECK_ERR_VALIDFLAG;
		goto bail;
	}

	if (ocfs2_dinode_has_wrong_fs_generation(sb, di)) {
		mlog(ML_ERROR,
		     "Filecheck: invalid dinode #%llu: fs_generation is %u\n",
		     (unsigned long long)bh->b_blocknr,
		     le32_to_cpu(di->i_fs_generation));
		rc = -OCFS2_FILECHECK_ERR_GENERATION;
		goto bail;
	}

	if (ocfs2_dinode_has_zero_nlink_or_mode(di)) {
		mlog(ML_ERROR,
		     "Filecheck: invalid dinode #%llu: nlink = %u or mode = %u\n",
		     (unsigned long long)bh->b_blocknr,
		     ocfs2_read_links_count(di), le16_to_cpu(di->i_mode));
		rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
		goto bail;
	}

	if (ocfs2_dinode_has_invalid_suballoc_slot(di)) {
		mlog(ML_ERROR,
		     "Filecheck: invalid dinode #%llu: suballoc slot %u for non-system inode\n",
		     (unsigned long long)bh->b_blocknr,
		     le16_to_cpu(di->i_suballoc_slot));
		rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
		goto bail;
	}

	if (ocfs2_dinode_has_out_of_range_suballoc_slot(sb, di)) {
		mlog(ML_ERROR,
		     "Filecheck: invalid dinode #%llu: suballoc slot %u\n",
		     (unsigned long long)bh->b_blocknr,
		     le16_to_cpu(di->i_suballoc_slot));
		rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
		goto bail;
	}

	if (ocfs2_dinode_has_bad_suballoc_bit(sb, di)) {
		mlog(ML_ERROR,
		     "Filecheck: invalid dinode #%llu: suballoc bit %u\n",
		     (unsigned long long)bh->b_blocknr,
		     le16_to_cpu(di->i_suballoc_bit));
		rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
		goto bail;
	}

	if (ocfs2_dinode_has_bad_orphaned_slot(sb, di)) {
		mlog(ML_ERROR,
		     "Filecheck: invalid dinode #%llu: orphaned slot %u\n",
		     (unsigned long long)bh->b_blocknr,
		     le16_to_cpu(di->i_orphaned_slot));
		rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
		goto bail;
	}

	if (ocfs2_dinode_has_bad_dio_orphaned_slot(sb, di)) {
		mlog(ML_ERROR,
		     "Filecheck: invalid dinode #%llu: DIO orphaned slot %u\n",
		     (unsigned long long)bh->b_blocknr,
		     le16_to_cpu(di->i_dio_orphaned_slot));
		rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
		goto bail;
	}

	if (!ocfs2_valid_inode_mode(le16_to_cpu(di->i_mode))) {
		mlog(ML_ERROR,
		     "Filecheck: invalid dinode #%llu: mode 0%o has unknown file type\n",
		     (unsigned long long)bh->b_blocknr,
		     le16_to_cpu(di->i_mode));
		rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
		goto bail;
	}

	if (ocfs2_dinode_has_unexpected_rdev(di)) {
		mlog(ML_ERROR,
		     "Filecheck: invalid dinode #%llu: non-device mode 0%o with i_rdev %llu\n",
		     (unsigned long long)bh->b_blocknr,
		     le16_to_cpu(di->i_mode),
		     (unsigned long long)le64_to_cpu(di->id1.dev1.i_rdev));
		rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
		goto bail;
	}

	if (ocfs2_dinode_has_size_without_clusters(sb, di)) {
		if (S_ISDIR(le16_to_cpu(di->i_mode)))
			mlog(ML_ERROR,
			     "Filecheck: invalid dinode #%llu: directory i_size %llu with i_clusters 0 and no inline-data flag\n",
			     (unsigned long long)bh->b_blocknr,
			     (unsigned long long)le64_to_cpu(di->i_size));
		else
			mlog(ML_ERROR,
			     "Filecheck: invalid dinode #%llu: regular file i_size %llu with i_clusters 0 and no inline-data flag on non-sparse volume\n",
			     (unsigned long long)bh->b_blocknr,
			     (unsigned long long)le64_to_cpu(di->i_size));
		rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
		goto bail;
	}

	if (ocfs2_dinode_has_inline_data(di)) {
		struct ocfs2_inline_data *data = &di->id2.i_data;

		if (ocfs2_dinode_has_inline_clusters(di)) {
			mlog(ML_ERROR,
			     "Filecheck: invalid dinode #%llu: %u clusters\n",
			     (unsigned long long)bh->b_blocknr,
			     le32_to_cpu(di->i_clusters));
			rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
			goto bail;
		}

		if (ocfs2_dinode_has_oversized_inline_data(sb, di)) {
			mlog(ML_ERROR,
			     "Filecheck: invalid dinode #%llu: inline data id_count %u exceeds max %d\n",
			     (unsigned long long)bh->b_blocknr,
			     le16_to_cpu(data->id_count),
			     ocfs2_max_inline_data_with_xattr(sb, di));
			rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
			goto bail;
		}

		if (ocfs2_dinode_has_inline_size_over_count(di)) {
			mlog(ML_ERROR,
			     "Filecheck: invalid dinode #%llu: inline data i_size %llu exceeds id_count %u\n",
			     (unsigned long long)bh->b_blocknr,
			     (unsigned long long)le64_to_cpu(di->i_size),
			     le16_to_cpu(data->id_count));
			rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
			goto bail;
		}
	}

	if (ocfs2_dinode_is_fast_symlink(di)) {
		int max_inline = ocfs2_fast_symlink_chars(sb);
		u64 i_size = le64_to_cpu(di->i_size);

		if (ocfs2_dinode_has_oversized_fast_symlink(sb, di)) {
			mlog(ML_ERROR,
			     "Filecheck: invalid dinode #%llu: fast symlink i_size %llu exceeds max %d\n",
			     (unsigned long long)bh->b_blocknr,
			     (unsigned long long)i_size,
			     max_inline - 1);
			rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
			goto bail;
		}

		if (ocfs2_dinode_has_unterminated_fast_symlink(sb, di)) {
			mlog(ML_ERROR,
			     "Filecheck: invalid dinode #%llu: fast symlink is not NUL-terminated at i_size %llu\n",
			     (unsigned long long)bh->b_blocknr,
			     (unsigned long long)i_size);
			rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
			goto bail;
		}
	}

	if (ocfs2_dinode_has_chain_list(di)) {
		struct ocfs2_chain_list *cl = &di->id2.i_chain;

		if (ocfs2_dinode_has_bad_chain_count(sb, di)) {
			mlog(ML_ERROR,
			     "Filecheck: invalid dinode #%llu: chain list count %u\n",
			     (unsigned long long)bh->b_blocknr,
			     le16_to_cpu(cl->cl_count));
			rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
			goto bail;
		}

		if (ocfs2_dinode_has_bad_chain_next_free(di)) {
			mlog(ML_ERROR,
			     "Filecheck: invalid dinode #%llu: chain list index %u\n",
			     (unsigned long long)bh->b_blocknr,
			     le16_to_cpu(cl->cl_next_free_rec));
			rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
			goto bail;
		}

		if (ocfs2_dinode_has_bad_chain_bpc(sb, di)) {
			mlog(ML_ERROR,
			     "Filecheck: invalid dinode #%llu: bits per cluster %u\n",
			     (unsigned long long)bh->b_blocknr,
			     le16_to_cpu(cl->cl_bpc));
			rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
			goto bail;
		}

		if (ocfs2_dinode_has_bad_chain_cpg(sb, di)) {
			mlog(ML_ERROR,
			     "Filecheck: invalid dinode #%llu: clusters per group %u\n",
			     (unsigned long long)bh->b_blocknr,
			     le16_to_cpu(cl->cl_cpg));
			rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
			goto bail;
		}
	}

	if (ocfs2_dinode_has_refcount_without_loc(di)) {
		mlog(ML_ERROR,
		     "Filecheck: inode #%llu has refcount flag but no i_refcount_loc\n",
		     (unsigned long long)bh->b_blocknr);
		rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
		goto bail;
	}

	if (ocfs2_dinode_has_extents(di)) {
		struct ocfs2_extent_list *el = &di->id2.i_list;
		u16 count = le16_to_cpu(el->l_count);
		u16 next_free = le16_to_cpu(el->l_next_free_rec);

		if (ocfs2_dinode_has_zero_extent_count(di)) {
			mlog(ML_ERROR,
			     "Filecheck: invalid dinode #%llu: extent list l_count is zero\n",
			     (unsigned long long)bh->b_blocknr);
			rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
			goto bail;
		}

		if (ocfs2_dinode_has_oversized_extent_count(sb, di)) {
			mlog(ML_ERROR,
			     "Filecheck: invalid dinode #%llu: extent list l_count %u exceeds max %u\n",
			     (unsigned long long)bh->b_blocknr, count,
			     ocfs2_extent_recs_per_inode(sb));
			rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
			goto bail;
		}

		if (ocfs2_dinode_has_bad_extent_next_free(di)) {
			mlog(ML_ERROR,
			     "Filecheck: invalid dinode #%llu: extent list l_next_free_rec %u exceeds l_count %u\n",
			     (unsigned long long)bh->b_blocknr, next_free, count);
			rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
			goto bail;
		}
	}

bail:
	return rc;
}

static int ocfs2_filecheck_repair_inode_block(struct super_block *sb,
					      struct buffer_head *bh)
{
	int changed = 0;
	struct ocfs2_dinode *di = (struct ocfs2_dinode *)bh->b_data;
	void *orig;
	int rc;

	/*
	 * Snapshot the whole block before validating it, and keep the snapshot
	 * until the repair is known to be good.  ocfs2_validate_meta_ecc()
	 * mutates the block in place while attempting a hamming fix and leaves
	 * the flipped bit behind when the crc32 still fails, so a snapshot
	 * taken afterwards would record that stray flip rather than what was
	 * read from disk.  A field by field undo would not restore it either.
	 */
	orig = kmemdup(bh->b_data, sb->s_blocksize, GFP_NOFS);
	if (!orig)
		return -OCFS2_FILECHECK_ERR_FAILED;

	rc = ocfs2_filecheck_validate_inode_block(sb, bh);
	if (!rc)
		goto out_free;

	trace_ocfs2_filecheck_repair_inode_block(
		(unsigned long long)bh->b_blocknr);

	if (unlikely(ocfs2_emergency_state(OCFS2_SB(sb)))) {
		mlog(ML_ERROR,
		     "Filecheck: cannot repair dinode #%llu "
		     "on readonly filesystem\n",
		     (unsigned long long)bh->b_blocknr);
		rc = -OCFS2_FILECHECK_ERR_READONLY;
		goto out_restore;
	}

	if (buffer_jbd(bh)) {
		mlog(ML_ERROR,
		     "Filecheck: cannot repair dinode #%llu, "
		     "its buffer is in jbd\n",
		     (unsigned long long)bh->b_blocknr);
		rc = -OCFS2_FILECHECK_ERR_INJBD;
		goto out_restore;
	}

	if (!OCFS2_IS_VALID_DINODE(di)) {
		/* Cannot fix invalid inode block */
		rc = -OCFS2_FILECHECK_ERR_INVALIDINO;
		goto out_restore;
	}

	if (ocfs2_dinode_has_no_valid_flag(di)) {
		/* Cannot just add VALID_FL flag back as a fix,
		 * need more things to check here.
		 */
		rc = -OCFS2_FILECHECK_ERR_VALIDFLAG;
		goto out_restore;
	}

	/*
	 * A failed ecc check means the hamming fixup did not produce a crc32
	 * valid block, so the bit it flipped is bogus.  Undo that before
	 * repairing fields, otherwise the ecc recompute below would stamp the
	 * stray flip with a valid checksum and write it out.  An ecc check that
	 * passed leaves good data behind, a successful single bit fixup
	 * included, and must be kept.
	 */
	if (rc == -OCFS2_FILECHECK_ERR_BLOCKECC)
		memcpy(bh->b_data, orig, sb->s_blocksize);

	if (ocfs2_dinode_has_wrong_blkno(di, bh->b_blocknr)) {
		di->i_blkno = cpu_to_le64(bh->b_blocknr);
		changed = 1;
		mlog(ML_ERROR,
		     "Filecheck: reset dinode #%llu: i_blkno to %llu\n",
		     (unsigned long long)bh->b_blocknr,
		     (unsigned long long)le64_to_cpu(di->i_blkno));
	}

	if (ocfs2_dinode_has_wrong_fs_generation(sb, di)) {
		di->i_fs_generation = cpu_to_le32(OCFS2_SB(sb)->fs_generation);
		changed = 1;
		mlog(ML_ERROR,
		     "Filecheck: reset dinode #%llu: fs_generation to %u\n",
		     (unsigned long long)bh->b_blocknr,
		     le32_to_cpu(di->i_fs_generation));
	}

	/*
	 * Only copy l_count into l_next_free_rec when l_count itself is
	 * sane, otherwise the repair would spread the corruption to a
	 * second field and stamp it with a freshly computed ecc.
	 */
	if (ocfs2_dinode_has_extents(di) &&
	    !ocfs2_dinode_has_zero_extent_count(di) &&
	    !ocfs2_dinode_has_oversized_extent_count(sb, di) &&
	    ocfs2_dinode_has_bad_extent_next_free(di)) {
		di->id2.i_list.l_next_free_rec = di->id2.i_list.l_count;
		changed = 1;
		mlog(ML_ERROR,
		     "Filecheck: reset dinode #%llu: l_next_free_rec to %u\n",
		     (unsigned long long)bh->b_blocknr,
		     le16_to_cpu(di->id2.i_list.l_next_free_rec));
	}

	/*
	 * Recompute the ecc before revalidating, but do not mark the buffer
	 * dirty yet.  The initial validation already told us whether the ecc
	 * was bad, and any field repair above invalidates it anyway.
	 */
	if (changed || rc == -OCFS2_FILECHECK_ERR_BLOCKECC) {
		ocfs2_compute_meta_ecc(sb, bh->b_data, &di->i_check);
		mlog(ML_ERROR,
		     "Filecheck: reset dinode #%llu: compute meta ecc\n",
		     (unsigned long long)bh->b_blocknr);
	}

	/*
	 * Only i_blkno, fs_generation and l_next_free_rec are repairable, so
	 * report whatever is still wrong instead of claiming success.
	 *
	 * Validate before dirtying.  ocfs2_read_blocks() clears BH_Uptodate
	 * when the validate callback fails, and a dirty non-uptodate buffer
	 * left in the block device cache makes every later
	 * OCFS2_BH_IGNORE_CACHE read of this block skip the disk read and
	 * fail with -EIO.  ocfs2_read_locked_inode() also bails out before
	 * upgrading to an exclusive cluster lock and writing the block, so
	 * the repair would be flushed later without that lock.  Roll back
	 * instead, leaving the buffer clean.
	 */
	rc = ocfs2_filecheck_validate_inode_block(sb, bh);
	if (rc)
		goto out_restore;

	mark_buffer_dirty(bh);
	goto out_free;

out_restore:
	/* Leave the buffer exactly as it was read from disk. */
	memcpy(bh->b_data, orig, sb->s_blocksize);
out_free:
	kfree(orig);
	return rc;
}

static int
ocfs2_filecheck_read_inode_block_full(struct inode *inode,
				      struct buffer_head **bh,
				      int flags, int type)
{
	int rc;
	struct buffer_head *tmp = *bh;

	if (!type) /* Check inode block */
		rc = ocfs2_read_blocks(INODE_CACHE(inode),
				OCFS2_I(inode)->ip_blkno,
				1, &tmp, flags,
				ocfs2_filecheck_validate_inode_block);
	else /* Repair inode block */
		rc = ocfs2_read_blocks(INODE_CACHE(inode),
				OCFS2_I(inode)->ip_blkno,
				1, &tmp, flags,
				ocfs2_filecheck_repair_inode_block);

	/* If ocfs2_read_blocks() got us a new bh, pass it up. */
	if (!rc && !*bh)
		*bh = tmp;

	return rc;
}

int ocfs2_read_inode_block_full(struct inode *inode, struct buffer_head **bh,
				int flags)
{
	int rc;
	struct buffer_head *tmp = *bh;

	rc = ocfs2_read_blocks(INODE_CACHE(inode), OCFS2_I(inode)->ip_blkno,
			       1, &tmp, flags, ocfs2_validate_inode_block);

	/* If ocfs2_read_blocks() got us a new bh, pass it up. */
	if (!rc && !*bh)
		*bh = tmp;

	return rc;
}

int ocfs2_read_inode_block(struct inode *inode, struct buffer_head **bh)
{
	return ocfs2_read_inode_block_full(inode, bh, 0);
}


static u64 ocfs2_inode_cache_owner(struct ocfs2_caching_info *ci)
{
	struct ocfs2_inode_info *oi = cache_info_to_inode(ci);

	return oi->ip_blkno;
}

static struct super_block *ocfs2_inode_cache_get_super(struct ocfs2_caching_info *ci)
{
	struct ocfs2_inode_info *oi = cache_info_to_inode(ci);

	return oi->vfs_inode.i_sb;
}

static void ocfs2_inode_cache_lock(struct ocfs2_caching_info *ci)
__acquires(&oi->ip_lock)
{
	struct ocfs2_inode_info *oi = cache_info_to_inode(ci);

	spin_lock(&oi->ip_lock);
}

static void ocfs2_inode_cache_unlock(struct ocfs2_caching_info *ci)
__releases(&oi->ip_lock)
{
	struct ocfs2_inode_info *oi = cache_info_to_inode(ci);

	spin_unlock(&oi->ip_lock);
}

static void ocfs2_inode_cache_io_lock(struct ocfs2_caching_info *ci)
{
	struct ocfs2_inode_info *oi = cache_info_to_inode(ci);

	mutex_lock(&oi->ip_io_mutex);
}

static void ocfs2_inode_cache_io_unlock(struct ocfs2_caching_info *ci)
{
	struct ocfs2_inode_info *oi = cache_info_to_inode(ci);

	mutex_unlock(&oi->ip_io_mutex);
}

const struct ocfs2_caching_operations ocfs2_inode_caching_ops = {
	.co_owner		= ocfs2_inode_cache_owner,
	.co_get_super		= ocfs2_inode_cache_get_super,
	.co_cache_lock		= ocfs2_inode_cache_lock,
	.co_cache_unlock	= ocfs2_inode_cache_unlock,
	.co_io_lock		= ocfs2_inode_cache_io_lock,
	.co_io_unlock		= ocfs2_inode_cache_io_unlock,
};
