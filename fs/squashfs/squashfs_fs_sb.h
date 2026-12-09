/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SQUASHFS_FS_SB
#define SQUASHFS_FS_SB
/*
 * Squashfs
 *
 * Copyright (c) 2002, 2003, 2004, 2005, 2006, 2007, 2008
 * Phillip Lougher <phillip@squashfs.org.uk>
 *
 * squashfs_fs_sb.h
 */

#include "squashfs_fs.h"

/*
 * Waiters for a cache entry sleep on wait_queue as exclusive waiters, so
 * freeing one entry wakes one task.  See squashfs_cache_get().
 *
 * num_waiters is only a hint used to skip pointless wakeups: it is
 * incremented before a task queues itself and decremented after it is woken,
 * so it can transiently exceed the number of queued tasks.  It never
 * undercounts them, which is what the wakeup paths rely on.
 */
struct squashfs_cache {
	char			*name;
	int			entries;
	int			curr_blk;
	int			next_blk;
	int			num_waiters;
	int			unused;
	int			block_size;
	int			pages;
	spinlock_t		lock;
	wait_queue_head_t	wait_queue;
	struct squashfs_cache_entry *entry;
};

struct squashfs_cache_entry {
	u64			block;
	int			length;
	int			refcount;
	u64			next_index;
	int			pending;
	int			error;
	int			num_waiters;
	wait_queue_head_t	wait_queue;
	struct squashfs_cache	*cache;
	void			**data;
	struct squashfs_page_actor	*actor;
};

struct squashfs_sb_info {
	const struct squashfs_decompressor	*decompressor;
	int					devblksize;
	int					devblksize_log2;
	struct squashfs_cache			*block_cache;
	struct squashfs_cache			*fragment_cache;
	struct squashfs_cache			*read_page;
	struct address_space			*cache_mapping;
	int					next_meta_index;
	__le64					*id_table;
	union {
		__le64				*fragment_index_array;
		struct squashfs_cache		*fragment_index_cache;
	};
	union {
		__le64				*xattr_id_array;
		struct squashfs_cache		*xattr_id_cache;
	};
	struct mutex				meta_index_mutex;
	struct meta_index			*meta_index;
	void					*stream;
	union {
		__le64				*inode_lookup_array;
		struct squashfs_cache		*inode_lookup_cache;
	};
	u64					inode_table;
	u64					directory_table;
	u64					directory_table_end;
	u64					fragment_table;
	u64					fragment_blocks_start;
	u64					xattr_table;
	u64					lookup_table;
	u64					lookup_blocks_start;
	u64					xattr_id_table;
	u64					xattr_id_blocks_start;
	unsigned int				block_size;
	unsigned short				block_log;
	long long				bytes_used;
	unsigned int				inodes;
	unsigned int				fragments;
	unsigned int				xattr_ids;
	unsigned int				ids;
	bool					panic_on_errors;
	const struct squashfs_decompressor_thread_ops *thread_ops;
	int					max_thread_num;
	bool					lookup_table_is_cache;
	bool					fragment_index_is_cache;
	bool					xattr_id_is_cache;
};
#endif
