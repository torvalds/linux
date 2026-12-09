// SPDX-License-Identifier: GPL-2.0
/*
 * Regression test for short FUSE_WRITE replies on the writeback path.
 *
 * A server may answer a FUSE_WRITE with error 0 and a fuse_write_out.size
 * smaller than the requested fuse_write_in.size.  On the page-cache write
 * path fuse_perform_write() turns that into -EIO, so write(2) fails.  On the
 * writeback path there is no caller left to return a partial count to: the
 * write(2) that dirtied the folios has already returned success, so a short
 * count there means the tail of the request was dropped and nothing will ever
 * resend it.  The only way to tell the application is an error on the mapping,
 * which fsync(2) then reports.
 *
 * fuse_writepage_end() used to look only at the reply's error field and ignore
 * out.size, so the dropped tail was silently lost: write(2), fsync(2) and
 * close(2) all succeeded while the bytes never reached the server.
 *
 * This is a raw /dev/fuse server (no libfuse) that negotiates
 * FUSE_WRITEBACK_CACHE and can be told to answer the first writeback write
 * with a short, zero, overlong or failing reply.  It only stores the number of
 * bytes it claims to have written, so the backing data really is incomplete.
 *
 * Needs privileges to mount fuse: either real root, or a user namespace with
 * a mount namespace, e.g. "unshare -rUm ./writeback_short_write_test".
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <linux/fuse.h>

#include "../../kselftest_harness.h"

#define FUSE_ROOT_ID	1
#define FILE_INO	2
#define MAX_WRITE	(128 * 1024)
#define BACKING_SIZE	(1024 * 1024)
#define PATTERN		'X'

/* How the server answers the first writeback (FUSE_WRITE_CACHE) write. */
enum reply_mode {
	REPLY_FULL,	/* out.size == in.size: everything stored */
	REPLY_HALF,	/* out.size == in.size / 2 */
	REPLY_ZERO,	/* out.size == 0 */
	REPLY_OVER,	/* out.size == in.size + 1, which is never valid */
	REPLY_ERROR,	/* error = -EIO, the already-working control */
};

/* Server state, shared with the responder thread. */
struct server {
	int fd;
	enum reply_mode mode;
	unsigned int wb_writes;		/* FUSE_WRITE_CACHE requests seen */
	uint64_t dropped_off;		/* bytes the first writeback write */
	uint64_t dropped_len;		/* claimed not to have stored */
	uint64_t size;
	unsigned char data[BACKING_SIZE];
};

static void reply(int fd, uint64_t unique, int error, void *data, size_t len)
{
	struct fuse_out_header oh = {
		.len = sizeof(oh) + (data ? len : 0),
		.error = error,
		.unique = unique,
	};
	struct iovec iov[2] = { { &oh, sizeof(oh) }, { data, len } };

	/* Errors here are teardown races (device closed on unmount); ignore. */
	if (writev(fd, iov, data ? 2 : 1) < 0)
		return;
}

static void fill_attr(struct fuse_attr *a, uint64_t ino, uint32_t mode,
		      uint64_t size)
{
	memset(a, 0, sizeof(*a));
	a->ino = ino;
	a->mode = mode;
	a->nlink = 1;
	a->size = size;
	a->blksize = sysconf(_SC_PAGESIZE);
}

/* Store the bytes the server claims to have written, and only those. */
static void store(struct server *s, uint64_t off, const void *data,
		  uint32_t len)
{
	if (off >= BACKING_SIZE)
		return;
	if (off + len > BACKING_SIZE)
		len = BACKING_SIZE - off;
	memcpy(s->data + off, data, len);
	if (off + len > s->size)
		s->size = off + len;
}

/*
 * Answer one writeback write according to s->mode.  Returns the value to put
 * in out.size, or -1 to fail the request instead.
 */
static int64_t short_count(struct server *s, uint32_t size)
{
	switch (s->mode) {
	case REPLY_HALF:
		return size / 2;
	case REPLY_ZERO:
		return 0;
	case REPLY_OVER:
		return (int64_t)size + 1;
	case REPLY_ERROR:
		return -1;
	case REPLY_FULL:
	default:
		return size;
	}
}

static void handle_write(struct server *s, struct fuse_in_header *ih)
{
	struct fuse_write_in *in = (void *)(ih + 1);
	struct fuse_write_out out = {0};
	uint64_t off = in->offset;
	uint32_t size = in->size;
	uint32_t stored;
	int64_t count;

	/*
	 * Writethrough writes are always honoured in full; only the first
	 * writeback write is manipulated, so a retry (if the kernel ever
	 * grows one) would succeed.
	 */
	if (!(in->write_flags & FUSE_WRITE_CACHE) || s->wb_writes++) {
		store(s, off, in + 1, size);
		out.size = size;
		reply(s->fd, ih->unique, 0, &out, sizeof(out));
		return;
	}

	count = short_count(s, size);
	if (count < 0) {
		reply(s->fd, ih->unique, -EIO, NULL, 0);
		return;
	}

	stored = count < (int64_t)size ? (uint32_t)count : size;
	store(s, off, in + 1, stored);
	s->dropped_off = off + stored;
	s->dropped_len = size - stored;

	out.size = count;
	reply(s->fd, ih->unique, 0, &out, sizeof(out));
}

static void *server_thread(void *arg)
{
	struct server *s = arg;
	static char buf[MAX_WRITE + 4096];

	for (;;) {
		ssize_t n = read(s->fd, buf, sizeof(buf));
		struct fuse_in_header *ih = (void *)buf;

		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			return NULL;	/* device closed on unmount */
		}
		if (n < (ssize_t)sizeof(*ih))
			continue;

		switch (ih->opcode) {
		case FUSE_INIT: {
			struct fuse_init_in *in = (void *)(ih + 1);
			struct fuse_init_out out = {0};

			out.major = FUSE_KERNEL_VERSION;
			out.minor = FUSE_KERNEL_MINOR_VERSION;
			out.max_readahead = in->max_readahead;
			out.max_write = MAX_WRITE;
			out.max_background = 16;
			out.congestion_threshold = 12;
			/* The configuration under test. */
			out.flags = FUSE_WRITEBACK_CACHE | FUSE_BIG_WRITES |
				    FUSE_MAX_PAGES;
			out.max_pages = MAX_WRITE / sysconf(_SC_PAGESIZE);
			reply(s->fd, ih->unique, 0, &out, sizeof(out));
			break;
		}
		case FUSE_GETATTR: {
			struct fuse_attr_out out = {0};
			int root = ih->nodeid == FUSE_ROOT_ID;

			out.attr_valid = 3600;
			fill_attr(&out.attr, ih->nodeid,
				  root ? (S_IFDIR | 0755) : (S_IFREG | 0644),
				  root ? 0 : s->size);
			reply(s->fd, ih->unique, 0, &out, sizeof(out));
			break;
		}
		case FUSE_LOOKUP: {
			struct fuse_entry_out out = {0};

			/* Every name exists and is the one test file. */
			out.nodeid = FILE_INO;
			out.attr_valid = 3600;
			out.entry_valid = 3600;
			fill_attr(&out.attr, FILE_INO, S_IFREG | 0644, s->size);
			reply(s->fd, ih->unique, 0, &out, sizeof(out));
			break;
		}
		case FUSE_OPEN:
		case FUSE_OPENDIR: {
			struct fuse_open_out out = {0};

			/* Plain cached I/O: no FOPEN_DIRECT_IO. */
			reply(s->fd, ih->unique, 0, &out, sizeof(out));
			break;
		}
		case FUSE_READ: {
			struct fuse_read_in *in = (void *)(ih + 1);
			uint64_t off = in->offset;
			uint32_t size = in->size;

			if (off >= BACKING_SIZE)
				size = 0;
			else if (off + size > BACKING_SIZE)
				size = BACKING_SIZE - off;
			reply(s->fd, ih->unique, 0, s->data + off, size);
			break;
		}
		case FUSE_WRITE:
			handle_write(s, ih);
			break;
		case FUSE_SETATTR: {
			struct fuse_setattr_in *in = (void *)(ih + 1);
			struct fuse_attr_out out = {0};

			if ((in->valid & FATTR_SIZE) && in->size <= BACKING_SIZE) {
				if (in->size > s->size)
					memset(s->data + s->size, 0,
					       in->size - s->size);
				s->size = in->size;
			}
			out.attr_valid = 3600;
			fill_attr(&out.attr, ih->nodeid, S_IFREG | 0644, s->size);
			reply(s->fd, ih->unique, 0, &out, sizeof(out));
			break;
		}
		case FUSE_FLUSH:
		case FUSE_RELEASE:
		case FUSE_RELEASEDIR:
		case FUSE_FSYNC:
		case FUSE_ACCESS:
			reply(s->fd, ih->unique, 0, NULL, 0);
			break;
		case FUSE_FORGET:
			break;
		default:
			reply(s->fd, ih->unique, -EOPNOTSUPP, NULL, 0);
			break;
		}
	}
}

FIXTURE(fuse_wb)
{
	struct server *srv;
	pthread_t thread;
	char dir[64];
	long page;
	int fd;
	int mounted;
};

FIXTURE_SETUP(fuse_wb)
{
	char opts[128];
	pthread_t t;

	if (geteuid() != 0)
		SKIP(return, "need root or 'unshare -rUm' to mount fuse");

	self->page = sysconf(_SC_PAGESIZE);
	self->fd = -1;

	self->srv = mmap(NULL, sizeof(*self->srv), PROT_READ | PROT_WRITE,
			 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(MAP_FAILED, self->srv);

	self->srv->fd = open("/dev/fuse", O_RDWR);
	ASSERT_GE(self->srv->fd, 0);

	strcpy(self->dir, "/tmp/fuse_wbshort_XXXXXX");
	ASSERT_NE(NULL, mkdtemp(self->dir));

	snprintf(opts, sizeof(opts),
		 "fd=%d,rootmode=40000,user_id=0,group_id=0",
		 self->srv->fd);
	ASSERT_EQ(0, mount("fuse", self->dir, "fuse", 0, opts));
	self->mounted = 1;

	ASSERT_EQ(0, pthread_create(&t, NULL, server_thread, self->srv));
	self->thread = t;
}

FIXTURE_TEARDOWN(fuse_wb)
{
	if (self->fd >= 0)
		close(self->fd);
	if (self->mounted)
		umount2(self->dir, MNT_DETACH);
	if (self->srv && self->srv != MAP_FAILED) {
		if (self->srv->fd > 0)
			close(self->srv->fd);
		munmap(self->srv, sizeof(*self->srv));
	}
	if (self->dir[0])
		rmdir(self->dir);
}

/*
 * Dirty @len bytes of the test file through the page cache.  In writeback
 * mode write(2) only fills the page cache, so it must report success whatever
 * the server is about to answer; the FUSE_WRITE goes out from writeback.
 */
static void dirty_file(struct __test_metadata *_metadata,
		       FIXTURE_DATA(fuse_wb) * self, enum reply_mode mode,
		       size_t len)
{
	char path[128];
	char *buf;

	self->srv->mode = mode;

	snprintf(path, sizeof(path), "%s/file", self->dir);
	self->fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	ASSERT_GE(self->fd, 0);

	buf = malloc(len);
	ASSERT_NE(NULL, buf);
	memset(buf, PATTERN, len);
	ASSERT_EQ((ssize_t)len, write(self->fd, buf, len));
	free(buf);
}

/* The bytes the server said it had not written must really be missing. */
static void assert_tail_dropped(struct __test_metadata *_metadata,
				FIXTURE_DATA(fuse_wb) * self)
{
	uint64_t i;

	ASSERT_NE(0ULL, self->srv->dropped_len);
	for (i = 0; i < self->srv->dropped_len; i++)
		ASSERT_EQ(0, self->srv->data[self->srv->dropped_off + i]);
}

/* A short reply to a single-folio writeback write must fail fsync(). */
TEST_F(fuse_wb, short_write)
{
	dirty_file(_metadata, self, REPLY_HALF, self->page);

	ASSERT_EQ(-1, fsync(self->fd));
	ASSERT_EQ(EIO, errno);

	/* Guard against the write having gone out writethrough instead. */
	ASSERT_NE(0u, self->srv->wb_writes);
	assert_tail_dropped(_metadata, self);
}

/* The whole request dropped: out.size == 0. */
TEST_F(fuse_wb, zero_write)
{
	dirty_file(_metadata, self, REPLY_ZERO, self->page);

	ASSERT_EQ(-1, fsync(self->fd));
	ASSERT_EQ(EIO, errno);

	ASSERT_NE(0u, self->srv->wb_writes);
	assert_tail_dropped(_metadata, self);
}

/* A multi-folio writeback request, as a passthrough server would see. */
TEST_F(fuse_wb, short_write_multi_folio)
{
	dirty_file(_metadata, self, REPLY_HALF, 64 * 1024);

	ASSERT_EQ(-1, fsync(self->fd));
	ASSERT_EQ(EIO, errno);

	ASSERT_NE(0u, self->srv->wb_writes);
	assert_tail_dropped(_metadata, self);
}

/*
 * out.size larger than in.size is never valid; the direct-I/O completion has
 * rejected it since commit 8aab336b14c1 ("fuse: verify write return").
 */
TEST_F(fuse_wb, overlong_write)
{
	dirty_file(_metadata, self, REPLY_OVER, self->page);

	ASSERT_EQ(-1, fsync(self->fd));
	ASSERT_EQ(EIO, errno);

	ASSERT_NE(0u, self->srv->wb_writes);
}

/* Control: an error reply has always been reported by fsync(). */
TEST_F(fuse_wb, error_write)
{
	dirty_file(_metadata, self, REPLY_ERROR, self->page);

	ASSERT_EQ(-1, fsync(self->fd));
	ASSERT_EQ(EIO, errno);

	ASSERT_NE(0u, self->srv->wb_writes);
}

/* Control: a full reply must still succeed, and the data must be there. */
TEST_F(fuse_wb, full_write)
{
	long i;

	dirty_file(_metadata, self, REPLY_FULL, self->page);

	ASSERT_EQ(0, fsync(self->fd));

	ASSERT_NE(0u, self->srv->wb_writes);
	ASSERT_EQ(0ULL, self->srv->dropped_len);
	for (i = 0; i < self->page; i++)
		ASSERT_EQ(PATTERN, self->srv->data[i]);
}

TEST_HARNESS_MAIN
