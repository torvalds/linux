// SPDX-License-Identifier: GPL-2.0
/*
 *  linux/fs/readdir.c
 *
 *  Copyright (C) 1995  Linus Torvalds
 */

#include <linux/stddef.h>
#include <linux/kernel.h>
#include <linux/export.h>
#include <linux/time.h>
#include <linux/mm.h>
#include <linux/errno.h>
#include <linux/stat.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fsnotify.h>
#include <linux/dirent.h>
#include <linux/security.h>
#include <linux/syscalls.h>
#include <linux/unistd.h>
#include <linux/compat.h>
#include <linux/uaccess.h>
#include <linux/sizes.h>
#include <linux/unaligned.h>

#include <asm/word-at-a-time.h>

#define dirent_size(dirent, len) offsetof(typeof(*(dirent)), d_name[len])

/*
 * Some filesystems were never converted to '->iterate_shared()'
 * and their directory iterators want the inode lock held for
 * writing. This wrapper allows for converting from the shared
 * semantics to the exclusive inode use.
 */
int wrap_directory_iterator(struct file *file,
			    struct dir_context *ctx,
			    int (*iter)(struct file *, struct dir_context *))
{
	struct inode *inode = file_inode(file);
	int ret;

	/*
	 * We'd love to have an 'inode_upgrade_trylock()' operation,
	 * see the comment in mmap_upgrade_trylock() in mm/memory.c.
	 *
	 * But considering this is for "filesystems that never got
	 * converted", it really doesn't matter.
	 *
	 * Also note that since we have to return with the lock held
	 * for reading, we can't use the "killable()" locking here,
	 * since we do need to get the lock even if we're dying.
	 *
	 * We could do the write part killably and then get the read
	 * lock unconditionally if it mattered, but see above on why
	 * this does the very simplistic conversion.
	 */
	up_read(&inode->i_rwsem);
	down_write(&inode->i_rwsem);

	/*
	 * Since we dropped the inode lock, we should do the
	 * DEADDIR test again. See 'iterate_dir()' below.
	 *
	 * Note that we don't need to re-do the f_pos games,
	 * since the file must be locked wrt f_pos anyway.
	 */
	ret = -ENOENT;
	if (!IS_DEADDIR(inode))
		ret = iter(file, ctx);

	downgrade_write(&inode->i_rwsem);
	return ret;
}
EXPORT_SYMBOL(wrap_directory_iterator);

/*
 * Where a directory that was read to its end is parked, 0 if it isn't.
 *
 * Most directories never get anywhere near INT_MAX and are parked there with
 * FOP_DIR_EOF. ext4 and btrfs positions use 63 bits for a caller that can take
 * them, such a caller is parked at LLONG_MAX with FOP_DIR_EOF64. A caller that
 * has to fit the position into 32 bits can't, see dir_pos_is_32bit(). The
 * directory's ->llseek() has to accept the position.
 */
loff_t dir_eof_pos(const struct file *file)
{
	fop_flags_t flags = file->f_op->fop_flags;

	if ((flags & FOP_DIR_EOF64) && !dir_pos_is_32bit(file))
		return LLONG_MAX;
	if (flags & FOP_DIR_EOF)
		return INT_MAX;
	return 0;
}
EXPORT_SYMBOL(dir_eof_pos);

/* Whether @file can be read, once for a whole call. */
static int iterate_dir_permission(struct file *file)
{
	int res;

	if (!file->f_op->iterate_shared)
		return -ENOTDIR;

	res = security_file_permission(file, MAY_READ);
	if (res)
		return res;

	return fsnotify_file_perm(file, MAY_READ);
}

/* One pass over the directory. */
static int iterate_dir_pass(struct file *file, struct dir_context *ctx)
{
	struct inode *inode = file_inode(file);
	/* never an entry, never removed: nothing for the lock to keep still */
	bool locked = !(file->f_op->fop_flags & FOP_IMMUTABLE);
	int res;

	if (locked) {
		res = down_read_killable(&inode->i_rwsem);
		if (res)
			return res;
	}

	res = -ENOENT;
	if (!IS_DEADDIR(inode)) {
		ctx->pos = file->f_pos;
		ctx->eof = false;
		res = file->f_op->iterate_shared(file, ctx);
		if (res >= 0 && ctx->eof) {
			loff_t eof = dir_eof_pos(file);

			/* Never back, a directory can end past it. */
			if (eof && ctx->pos <= eof)
				ctx->pos = eof;
		}
		file->f_pos = ctx->pos;
	}
	if (locked)
		inode_unlock_shared(inode);
	return res;
}

/* Once for a whole call, unless the directory went away. */
static void iterate_dir_accessed(struct file *file)
{
	if (IS_DEADDIR(file_inode(file)))
		return;
	fsnotify_access(file);
	file_accessed(file);
}

int iterate_dir(struct file *file, struct dir_context *ctx)
{
	int res = iterate_dir_permission(file);

	if (res)
		return res;
	res = iterate_dir_pass(file, ctx);
	iterate_dir_accessed(file);
	return res;
}
EXPORT_SYMBOL(iterate_dir);

/*
 * Names are short and there is one per entry. Copy them inline and look for
 * a '/' on the way, so that a name is only walked once.
 */
static __always_inline bool copy_dirent_name(char *dst, const char *src,
					     unsigned int len)
{
	const struct word_at_a_time constants = WORD_AT_A_TIME_CONSTANTS;
	unsigned long word, bits, slash = 0;

	while (len >= sizeof(unsigned long)) {
		word = get_unaligned((const unsigned long *)src);
		put_unaligned(word, (unsigned long *)dst);
		slash |= has_zero(word ^ REPEAT_BYTE('/'), &bits, &constants);
		dst += sizeof(unsigned long);
		src += sizeof(unsigned long);
		len -= sizeof(unsigned long);
	}
	/* The bytes above a short word are zero and so not a '/'. */
	if (len & sizeof(u32)) {
		word = get_unaligned((const u32 *)src);
		put_unaligned(word, (u32 *)dst);
		slash |= has_zero(word ^ REPEAT_BYTE('/'), &bits, &constants);
		dst += sizeof(u32);
		src += sizeof(u32);
	}
	if (len & sizeof(u16)) {
		word = get_unaligned((const u16 *)src);
		put_unaligned(word, (u16 *)dst);
		slash |= has_zero(word ^ REPEAT_BYTE('/'), &bits, &constants);
		dst += sizeof(u16);
		src += sizeof(u16);
	}
	if (len & sizeof(u8)) {
		*dst = *src;
		slash |= *src == '/';
	}
	return !slash;
}

/*
 * POSIX says that a dirent name cannot contain NULL or a '/'.
 *
 * It's not 100% clear what we should really do in this case.
 * The filesystem is clearly corrupted, but returning a hard
 * error means that you now don't see any of the other names
 * either, so that isn't a perfect alternative.
 *
 * And if you return an error, what error do you use? Several
 * filesystems seem to have decided on EUCLEAN being the error
 * code for EFSCORRUPTED, and that may be the error to use. Or
 * just EIO, which is perhaps more obvious to users.
 *
 * In order to see the other file names in the directory, the
 * caller might want to make this a "soft" error: skip the
 * entry, and return the error at the end instead.
 *
 * Note that this should likely do a "memchr(name, 0, len)"
 * check too, since that would be filesystem corruption as
 * well. However, that case can't actually confuse user space,
 * which has to do a strlen() on the name anyway to find the
 * filename length, and the above "soft error" worry means
 * that it's probably better left alone until we have that
 * issue clarified.
 *
 * Note the PATH_MAX check - it's arbitrary but the real
 * kernel limit on a possible path component, not NAME_MAX,
 * which is the technical standard limit.
 *
 * The length is checked before anything is written. The '/' is
 * looked for by copy_dirent_name() while it copies the name.
 */
static int verify_dirent_namelen(int len)
{
	if (len <= 0 || len >= PATH_MAX)
		return -EIO;
	return 0;
}

/*
 * Traditional linux readdir() handling..
 *
 * "count=1" is a special case, meaning that the buffer is one
 * dirent-structure in size and that the code can't handle more
 * anyway. Thus the special "fillonedir()" function for that
 * case (the low-level handlers don't need to care about this).
 */

#ifdef __ARCH_WANT_OLD_READDIR

struct old_linux_dirent {
	unsigned long	d_ino;
	unsigned long	d_offset;
	unsigned short	d_namlen;
	char		d_name[];
};

struct readdir_callback {
	struct dir_context ctx;
	struct old_linux_dirent *dirent;
	int result;
};

static bool fillonedir(struct dir_context *ctx, const char *name, int namlen,
		      loff_t offset, u64 ino, unsigned int d_type)
{
	struct readdir_callback *buf =
		container_of(ctx, struct readdir_callback, ctx);
	struct old_linux_dirent *dirent;
	unsigned long d_ino;

	if (buf->result)
		return false;
	buf->result = verify_dirent_namelen(namlen);
	if (buf->result)
		return false;
	d_ino = ino;
	if (sizeof(d_ino) < sizeof(ino) && d_ino != ino) {
		buf->result = -EOVERFLOW;
		return false;
	}
	dirent = buf->dirent;
	*dirent = (struct old_linux_dirent) {
		.d_ino = d_ino,
		.d_offset = offset,
		.d_namlen = namlen,
	};
	if (unlikely(!copy_dirent_name(dirent->d_name, name, namlen))) {
		buf->result = -EIO;
		return false;
	}
	dirent->d_name[namlen] = 0;
	buf->result++;
	return true;
}

SYSCALL_DEFINE3(old_readdir, unsigned int, fd,
		struct old_linux_dirent __user *, dirent, unsigned int, count)
{
	CLASS(fd_pos, f)(fd);

	if (fd_empty(f))
		return -EBADF;

	/* verify_dirent_namelen() limits the name to PATH_MAX - 1 */
	struct old_linux_dirent *kbuf __free(kfree) =
		kmalloc(dirent_size(kbuf, PATH_MAX), GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	struct readdir_callback buf = {
		.ctx.actor = fillonedir,
		.ctx.count = 1, /* Hint to fs: just one entry. */
		.ctx.atomic = true,
		.dirent = kbuf,
	};

	int error = iterate_dir(fd_file(f), &buf.ctx);
	if (buf.result < 0)
		return buf.result;
	/* No entry, even if ->iterate_shared() returned > 0 */
	if (!buf.result)
		return min(error, 0);

	if (copy_to_user(dirent, kbuf, dirent_size(kbuf, kbuf->d_namlen + 1)))
		return -EFAULT;
	return 1;
}

#endif /* __ARCH_WANT_OLD_READDIR */

/* The entry with the longest name has to fit. */
#define GETDENTS_BUFSIZE	SZ_8K
static_assert(GETDENTS_BUFSIZE >=
	      ALIGN(sizeof(struct linux_dirent64) + PATH_MAX, sizeof(u64)));

/* What a call of the getdents family collects its entries in. */
struct getdents_buf {
	struct dir_context ctx;
	void *curr;	/* where the next entry goes */
	void *prev;	/* the last entry, @curr if there is none */
	int need;	/* size of the entry that didn't fit anymore */
	int error;
};

/*
 * getdents(), getdents64() and the compat getdents() only differ in the
 * layout of their entries: @actor writes one into the kernel buffer and
 * @set_off sets the offset in the last one.
 */
static int do_getdents(unsigned int fd, void __user *dirent, unsigned int count,
		       filldir_t actor, void (*set_off)(void *last, loff_t off))
{
	CLASS(fd_pos, f)(fd);
	void *kbuf __free(kfree) = NULL;
	struct getdents_buf buf = {
		.ctx.actor = actor,
		.ctx.atomic = true,
	};
	int len, left, size, copied = 0, error;
	loff_t eof;

	if (fd_empty(f))
		return -EBADF;

	/* Read to its end and nobody has moved it since. */
	eof = dir_eof_pos(fd_file(f));
	if (eof && fd_file(f)->f_pos == eof)
		return IS_DEADDIR(file_inode(fd_file(f))) ? -ENOENT : 0;

	/* Checked and reported once for the call, not for every pass. */
	error = iterate_dir_permission(fd_file(f));
	if (error)
		return error;

	left = min_t(unsigned int, count, INT_MAX);
	/* Most directories fit into 4k. */
	size = min(left, SZ_4K);
	kbuf = kmalloc(size, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	do {
		/* A larger directory or entry, go on with 8k. */
		if (buf.need && size < GETDENTS_BUFSIZE) {
			size = GETDENTS_BUFSIZE;
			kfree(kbuf);
			kbuf = kmalloc(size, GFP_KERNEL);
			if (!kbuf) {
				error = -ENOMEM;
				break;
			}
		}

		buf.curr = kbuf;
		buf.prev = kbuf;
		buf.need = 0;
		buf.error = 0;
		buf.ctx.count = min(left, size);
		buf.ctx.total = left;

		error = iterate_dir_pass(fd_file(f), &buf.ctx);
		if (error >= 0)
			error = buf.error;
		len = buf.curr - kbuf;
		if (len) {
			set_off(buf.prev, buf.ctx.pos);
			/* These entries are gone, don't report the ones before. */
			if (copy_to_user(dirent + copied, kbuf, len)) {
				copied = 0;
				error = -EFAULT;
				break;
			}
			copied += len;
			left -= len;
		}
		/*
		 * Go on if @kbuf was full and the caller has room for the entry.
		 * A signal ends the call once it has something to return.
		 */
	} while (buf.need && buf.need <= left &&
		 !(copied && signal_pending(current)));

	iterate_dir_accessed(fd_file(f));
	/* The filesystem may have kept something for the next pass. */
	if (buf.ctx.done)
		buf.ctx.done(&buf.ctx);
	return copied ?: error;
}

/*
 * New, all-improved, singing, dancing, iBCS2-compliant getdents()
 * interface. 
 */
struct linux_dirent {
	unsigned long	d_ino;
	unsigned long	d_off;
	unsigned short	d_reclen;
	char		d_name[];
};

static bool filldir(struct dir_context *ctx, const char *name, int namlen,
		   loff_t offset, u64 ino, unsigned int d_type)
{
	struct linux_dirent *dirent, *prev;
	struct getdents_buf *buf = container_of(ctx, struct getdents_buf, ctx);
	unsigned long d_ino;
	int reclen = ALIGN(dirent_size(dirent, namlen + 2), sizeof(long));

	buf->error = verify_dirent_namelen(namlen);
	if (unlikely(buf->error))
		return false;
	buf->error = -EINVAL;	/* only used if we fail.. */
	if (reclen > ctx->count) {
		buf->need = reclen;
		return false;
	}
	d_ino = ino;
	if (sizeof(d_ino) < sizeof(ino) && d_ino != ino) {
		buf->error = -EOVERFLOW;
		return false;
	}

	dirent = buf->curr;
	prev = buf->prev;

	/* This might be 'dirent->d_off', but if so it will get overwritten */
	prev->d_off = offset;

	// Clear the padding
	void *end = (void *)dirent + reclen;
	memset(end - sizeof(long), 0, sizeof(long));

	*dirent = (struct linux_dirent) {
		.d_ino = d_ino,
		.d_reclen = reclen,
	};
	if (unlikely(!copy_dirent_name(dirent->d_name, name, namlen))) {
		buf->error = -EIO;
		return false;
	}
	// d_type is the last byte, so the NUL can be before the cleared word
	dirent->d_name[namlen] = 0;
	*(char *)(end - 1) = d_type;

	// Update for the next entry
	buf->curr = end;
	buf->prev = dirent;
	ctx->count -= reclen;
	return true;
}

static void filldir_set_off(void *last, loff_t off)
{
	struct linux_dirent *dirent = last;

	dirent->d_off = off;
}

SYSCALL_DEFINE3(getdents, unsigned int, fd,
		struct linux_dirent __user *, dirent, unsigned int, count)
{
	return do_getdents(fd, dirent, count, filldir, filldir_set_off);
}

static bool filldir64(struct dir_context *ctx, const char *name, int namlen,
		     loff_t offset, u64 ino, unsigned int d_type)
{
	struct linux_dirent64 *dirent, *prev;
	struct getdents_buf *buf = container_of(ctx, struct getdents_buf, ctx);
	int reclen = ALIGN(dirent_size(dirent, namlen + 1), sizeof(u64));

	buf->error = verify_dirent_namelen(namlen);
	if (unlikely(buf->error))
		return false;
	buf->error = -EINVAL;	/* only used if we fail.. */
	if (reclen > ctx->count) {
		buf->need = reclen;
		return false;
	}

	dirent = buf->curr;
	prev = buf->prev;

	/* This might be 'dirent->d_off', but if so it will get overwritten */
	prev->d_off = offset;

	// Clear the padding
	void *end = (void *)dirent + reclen;
	memset(end - sizeof(u64), 0, sizeof(u64));

	// Use a structure initializer to clear and padding
	// inside 'struct linux_dirent64'
	*dirent = (struct linux_dirent64) {
		.d_ino = ino,
		.d_reclen = reclen,
		.d_type = d_type,
	};
	if (unlikely(!copy_dirent_name(dirent->d_name, name, namlen))) {
		buf->error = -EIO;
		return false;
	}

	// Update for the next entry
	buf->curr = end;
	buf->prev = dirent;
	ctx->count -= reclen;
	return true;
}

static void filldir64_set_off(void *last, loff_t off)
{
	struct linux_dirent64 *dirent = last;

	dirent->d_off = off;
}

SYSCALL_DEFINE3(getdents64, unsigned int, fd,
		struct linux_dirent64 __user *, dirent, unsigned int, count)
{
	return do_getdents(fd, dirent, count, filldir64, filldir64_set_off);
}

#ifdef CONFIG_COMPAT
struct compat_old_linux_dirent {
	compat_ulong_t	d_ino;
	compat_ulong_t	d_offset;
	unsigned short	d_namlen;
	char		d_name[];
};

struct compat_readdir_callback {
	struct dir_context ctx;
	struct compat_old_linux_dirent *dirent;
	int result;
};

static bool compat_fillonedir(struct dir_context *ctx, const char *name,
			     int namlen, loff_t offset, u64 ino,
			     unsigned int d_type)
{
	struct compat_readdir_callback *buf =
		container_of(ctx, struct compat_readdir_callback, ctx);
	struct compat_old_linux_dirent *dirent;
	compat_ulong_t d_ino;

	if (buf->result)
		return false;
	buf->result = verify_dirent_namelen(namlen);
	if (buf->result)
		return false;
	d_ino = ino;
	if (sizeof(d_ino) < sizeof(ino) && d_ino != ino) {
		buf->result = -EOVERFLOW;
		return false;
	}
	dirent = buf->dirent;
	*dirent = (struct compat_old_linux_dirent) {
		.d_ino = d_ino,
		.d_offset = offset,
		.d_namlen = namlen,
	};
	if (unlikely(!copy_dirent_name(dirent->d_name, name, namlen))) {
		buf->result = -EIO;
		return false;
	}
	dirent->d_name[namlen] = 0;
	buf->result++;
	return true;
}

COMPAT_SYSCALL_DEFINE3(old_readdir, unsigned int, fd,
		struct compat_old_linux_dirent __user *, dirent, unsigned int, count)
{
	CLASS(fd_pos, f)(fd);

	if (fd_empty(f))
		return -EBADF;

	/* verify_dirent_namelen() limits the name to PATH_MAX - 1 */
	struct compat_old_linux_dirent *kbuf __free(kfree) =
		kmalloc(dirent_size(kbuf, PATH_MAX), GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	struct compat_readdir_callback buf = {
		.ctx.actor = compat_fillonedir,
		.ctx.count = 1, /* Hint to fs: just one entry. */
		.ctx.atomic = true,
		.dirent = kbuf,
	};

	int error = iterate_dir(fd_file(f), &buf.ctx);
	if (buf.result < 0)
		return buf.result;
	/* No entry, even if ->iterate_shared() returned > 0 */
	if (!buf.result)
		return min(error, 0);

	if (copy_to_user(dirent, kbuf, dirent_size(kbuf, kbuf->d_namlen + 1)))
		return -EFAULT;
	return 1;
}

struct compat_linux_dirent {
	compat_ulong_t	d_ino;
	compat_ulong_t	d_off;
	unsigned short	d_reclen;
	char		d_name[];
};

static bool compat_filldir(struct dir_context *ctx, const char *name, int namlen,
		loff_t offset, u64 ino, unsigned int d_type)
{
	struct compat_linux_dirent *dirent, *prev;
	struct getdents_buf *buf = container_of(ctx, struct getdents_buf, ctx);
	compat_ulong_t d_ino;
	int reclen = ALIGN(dirent_size(dirent, namlen + 2), sizeof(compat_long_t));

	buf->error = verify_dirent_namelen(namlen);
	if (unlikely(buf->error))
		return false;
	buf->error = -EINVAL;	/* only used if we fail.. */
	if (reclen > ctx->count) {
		buf->need = reclen;
		return false;
	}
	d_ino = ino;
	if (sizeof(d_ino) < sizeof(ino) && d_ino != ino) {
		buf->error = -EOVERFLOW;
		return false;
	}

	dirent = buf->curr;
	prev = buf->prev;

	/* This might be 'dirent->d_off', but if so it will get overwritten */
	prev->d_off = offset;

	// Clear the padding
	void *end = (void *)dirent + reclen;
	memset(end - sizeof(compat_long_t), 0, sizeof(compat_long_t));

	*dirent = (struct compat_linux_dirent) {
		.d_ino = d_ino,
		.d_reclen = reclen,
	};
	if (unlikely(!copy_dirent_name(dirent->d_name, name, namlen))) {
		buf->error = -EIO;
		return false;
	}
	// d_type is the last byte, so the NUL can be before the cleared word
	dirent->d_name[namlen] = 0;
	*(char *)(end - 1) = d_type;

	// Update for the next entry
	buf->curr = end;
	buf->prev = dirent;
	ctx->count -= reclen;
	return true;
}

static void compat_filldir_set_off(void *last, loff_t off)
{
	struct compat_linux_dirent *dirent = last;

	dirent->d_off = off;
}

COMPAT_SYSCALL_DEFINE3(getdents, unsigned int, fd,
		struct compat_linux_dirent __user *, dirent, unsigned int, count)
{
	return do_getdents(fd, dirent, count, compat_filldir,
			   compat_filldir_set_off);
}
#endif
