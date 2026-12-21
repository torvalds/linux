// SPDX-License-Identifier: GPL-2.0
/*
 * A directory is removed while it is a mountpoint in another mount
 * namespace and something still holds it. A fuse server can bring it back
 * by handing out its nodeid again, under a new name, under its old name
 * or in a READDIRPLUS reply. A bind mount of it must not hang and
 * FUSE_NOTIFY_DELETE of the name it came back under must work.
 *
 * Requires root to mount fuse.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>
#include <linux/fuse.h>

#include "../../kselftest_harness.h"

#define NR_SERVERS	2
#define BIND_SECS	10

enum {
	ROOT_ID = FUSE_ROOT_ID,
	D_ID,		/* /d, removed and brought back */
};

/* how the server brings d back once it is removed */
enum {
	REVIVE_NONE,
	REVIVE_NEW_NAME,	/* LOOKUP("e") answers with d's nodeid */
	REVIVE_OLD_NAME,	/* LOOKUP("d") answers with d's nodeid */
	REVIVE_READDIRPLUS,	/* READDIRPLUS lists "e" with d's nodeid */
};

static int ffd = -1;
static char fmnt[128], xmnt[128];
static atomic_int d_removed;
static atomic_int revive;

static void reply(uint64_t unique, int error, const void *data, size_t len)
{
	struct fuse_out_header oh = {
		.len = sizeof(oh) + (error ? 0 : len),
		.error = error,
		.unique = unique,
	};
	struct iovec iov[2] = { { &oh, sizeof(oh) }, { (void *)data, len } };

	/* errors here are teardown races, the device is gone */
	if (writev(ffd, iov, (error || !len) ? 1 : 2) < 0)
		return;
}

static void fill_attr(struct fuse_attr *a, uint64_t id)
{
	memset(a, 0, sizeof(*a));
	a->ino = id;
	a->mode = S_IFDIR | 0755;
	a->nlink = 2;
	a->blksize = 4096;
}

static void fill_entry(struct fuse_entry_out *e, uint64_t id)
{
	memset(e, 0, sizeof(*e));
	e->nodeid = id;
	e->generation = 1;
	e->entry_valid = 3600;
	e->attr_valid = 3600;
	fill_attr(&e->attr, id);
}

static void lookup(struct fuse_in_header *ih, const char *name)
{
	int how = atomic_load(&revive);
	bool removed = atomic_load(&d_removed);
	struct fuse_entry_out e;

	if (ih->nodeid == ROOT_ID && !strcmp(name, "d") &&
	    (!removed || how == REVIVE_OLD_NAME)) {
		fill_entry(&e, D_ID);
		reply(ih->unique, 0, &e, sizeof(e));
	} else if (ih->nodeid == ROOT_ID && !strcmp(name, "e") && removed &&
		   (how == REVIVE_NEW_NAME || how == REVIVE_READDIRPLUS)) {
		fill_entry(&e, D_ID);
		reply(ih->unique, 0, &e, sizeof(e));
	} else {
		reply(ih->unique, -ENOENT, NULL, 0);
	}
}

/* list "e" with d's nodeid, nothing else */
static void readdirplus(struct fuse_in_header *ih, struct fuse_read_in *ri)
{
	char buf[256] = {};
	struct fuse_direntplus *dp = (void *)buf;
	size_t len;

	if (ih->nodeid != ROOT_ID || ri->offset ||
	    !atomic_load(&d_removed) || atomic_load(&revive) != REVIVE_READDIRPLUS) {
		reply(ih->unique, 0, NULL, 0);
		return;
	}
	fill_entry(&dp->entry_out, D_ID);
	dp->dirent.ino = D_ID;
	dp->dirent.off = 1;
	dp->dirent.namelen = 1;
	dp->dirent.type = DT_DIR;
	memcpy(dp->dirent.name, "e", 1);
	len = FUSE_DIRENTPLUS_SIZE(dp);
	reply(ih->unique, 0, buf, len <= ri->size ? len : 0);
}

static void *server(void *arg)
{
	size_t size = FUSE_MIN_READ_BUFFER + 65536;
	char *buf = malloc(size);
	struct fuse_in_header *ih = (void *)buf;
	void *in = buf + sizeof(*ih);

	if (!buf)
		return NULL;
	for (;;) {
		ssize_t n = read(ffd, buf, size);

		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (n < (ssize_t)sizeof(*ih))
			return NULL;	/* the mount is gone */

		switch (ih->opcode) {
		case FUSE_INIT: {
			struct fuse_init_out o = {
				.major = FUSE_KERNEL_VERSION,
				.minor = FUSE_KERNEL_MINOR_VERSION,
				.max_readahead = 65536,
				.max_write = 65536,
				.time_gran = 1,
				.flags = FUSE_DO_READDIRPLUS,
			};

			reply(ih->unique, 0, &o, sizeof(o));
			break;
		}
		case FUSE_LOOKUP:
			lookup(ih, in);
			break;
		case FUSE_GETATTR: {
			struct fuse_attr_out o = { .attr_valid = 3600 };

			fill_attr(&o.attr, ih->nodeid);
			reply(ih->unique, 0, &o, sizeof(o));
			break;
		}
		case FUSE_RMDIR:
			if (ih->nodeid == ROOT_ID && !strcmp(in, "d")) {
				atomic_store(&d_removed, 1);
				reply(ih->unique, 0, NULL, 0);
			} else {
				reply(ih->unique, -ENOENT, NULL, 0);
			}
			break;
		case FUSE_OPENDIR: {
			struct fuse_open_out o = { .fh = ih->nodeid };

			reply(ih->unique, 0, &o, sizeof(o));
			break;
		}
		case FUSE_READDIRPLUS:
			readdirplus(ih, in);
			break;
		case FUSE_READDIR:
			reply(ih->unique, 0, NULL, 0);
			break;
		case FUSE_RELEASEDIR:
		case FUSE_ACCESS:
			reply(ih->unique, 0, NULL, 0);
			break;
		case FUSE_FORGET:
		case FUSE_BATCH_FORGET:
		case FUSE_INTERRUPT:
			break;
		case FUSE_DESTROY:
			reply(ih->unique, 0, NULL, 0);
			return NULL;
		default:
			reply(ih->unique, -ENOSYS, NULL, 0);
			break;
		}
	}
}

FIXTURE(revive)
{
	char dir[64];
	pid_t ns2;
	int hold;
	int dfd;
};

FIXTURE_SETUP(revive)
{
	char opts[128];
	pthread_t t;

	self->ns2 = -1;
	self->hold = -1;
	self->dfd = -1;
	if (geteuid() != 0)
		SKIP(return, "need root to mount fuse");
	if (access("/dev/fuse", R_OK | W_OK))
		SKIP(return, "no /dev/fuse");

	ASSERT_EQ(0, unshare(CLONE_NEWNS));
	ASSERT_EQ(0, mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL));

	strcpy(self->dir, "/tmp/revive_removed_dir_XXXXXX");
	ASSERT_NE(NULL, mkdtemp(self->dir));
	ASSERT_EQ(0, mount("tmpfs", self->dir, "tmpfs", 0, "size=1M"));
	snprintf(fmnt, sizeof(fmnt), "%s/F", self->dir);
	snprintf(xmnt, sizeof(xmnt), "%s/x", self->dir);
	ASSERT_EQ(0, mkdir(fmnt, 0755));
	ASSERT_EQ(0, mkdir(xmnt, 0755));

	ffd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
	ASSERT_GE(ffd, 0);
	snprintf(opts, sizeof(opts), "fd=%d,rootmode=40000,user_id=0,group_id=0", ffd);
	ASSERT_EQ(0, mount("fuse", fmnt, "fuse", MS_NOSUID | MS_NODEV, opts));
	for (int i = 0; i < NR_SERVERS; i++)
		ASSERT_EQ(0, pthread_create(&t, NULL, server, NULL));
}

FIXTURE_TEARDOWN(revive)
{
	if (self->dfd >= 0)
		close(self->dfd);
	if (self->hold >= 0)
		close(self->hold);
	if (self->ns2 > 0)
		waitpid(self->ns2, NULL, 0);
	if (fmnt[0])
		umount2(fmnt, MNT_DETACH);
	if (self->dir[0]) {
		umount2(self->dir, MNT_DETACH);
		rmdir(self->dir);
	}
}

/*
 * Mount a tmpfs on d in another mount namespace, hold d and remove it.
 * The removal detaches the tmpfs and d keeps DCACHE_MOUNTED.
 */
static int remove_mounted_dir(FIXTURE_DATA(revive) *self)
{
	int ready[2], hold[2];
	char path[160], c;

	snprintf(path, sizeof(path), "%s/d", fmnt);
	if (pipe2(ready, O_CLOEXEC) || pipe2(hold, O_CLOEXEC))
		return -errno;
	self->ns2 = fork();
	if (self->ns2 < 0)
		return -errno;
	if (!self->ns2) {
		close(ready[0]);
		close(hold[1]);
		if (unshare(CLONE_NEWNS) ||
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) ||
		    mount("tmpfs", path, "tmpfs", 0, "size=1M"))
			_exit(1);
		c = 'M';
		if (write(ready[1], &c, 1) != 1)
			_exit(1);
		/* keep the mount namespace with the tmpfs on d */
		while (read(hold[0], &c, 1) > 0)
			;
		_exit(0);
	}
	close(ready[1]);
	close(hold[0]);
	self->hold = hold[1];
	if (read(ready[0], &c, 1) != 1) {
		close(ready[0]);
		return -EIO;
	}
	close(ready[0]);

	self->dfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (self->dfd < 0)
		return -errno;
	if (rmdir(path))
		return -errno;
	return 0;
}

/* -errno of a bind mount of @src on x, -ETIMEDOUT if it doesn't come back */
static int bind_with_timeout(const char *src)
{
	struct pollfd pfd;
	int p[2], ret = 0;
	pid_t pid;

	if (pipe2(p, O_CLOEXEC))
		return -errno;
	pid = fork();
	if (pid < 0)
		return -errno;
	if (!pid) {
		ret = mount(src, xmnt, NULL, MS_BIND, NULL) ? -errno : 0;
		_exit(write(p[1], &ret, sizeof(ret)) == sizeof(ret) ? 0 : 1);
	}
	close(p[1]);
	pfd = (struct pollfd){ .fd = p[0], .events = POLLIN };
	if (poll(&pfd, 1, BIND_SECS * 1000) != 1 ||
	    read(p[0], &ret, sizeof(ret)) != sizeof(ret)) {
		/* a task spinning in the kernel can't be killed, leave it */
		close(p[0]);
		return -ETIMEDOUT;
	}
	close(p[0]);
	waitpid(pid, NULL, 0);
	if (!ret)
		umount2(xmnt, MNT_DETACH);
	return ret;
}

/* does the held fd name @path, i.e. was the removed dentry hashed again */
static bool came_back_as(int dfd, const char *path)
{
	char proc[64], link[256] = {};

	snprintf(proc, sizeof(proc), "/proc/self/fd/%d", dfd);
	if (readlink(proc, link, sizeof(link) - 1) < 0)
		return false;
	return !strcmp(link, path);
}

static void revive_and_bind(struct __test_metadata *_metadata,
			    FIXTURE_DATA(revive) *self, int how, const char *name)
{
	char path[160];
	struct stat st;
	bool back;
	int ret;

	atomic_store(&revive, how);
	ASSERT_EQ(0, remove_mounted_dir(self));
	snprintf(path, sizeof(path), "%s/%s", fmnt, name);

	if (how == REVIVE_READDIRPLUS) {
		DIR *dir = opendir(fmnt);

		ASSERT_NE(NULL, dir);
		while (readdir(dir))
			;
		closedir(dir);
	} else {
		stat(path, &st);
	}
	back = came_back_as(self->dfd, path);
	if (!back)
		TH_LOG("the removed directory was not brought back as %s", path);

	ret = bind_with_timeout(path);
	ASSERT_NE(-ETIMEDOUT, ret) {
		TH_LOG("bind mount of %s did not return", path);
	}
	/*
	 * Before commit aad0a8ec0312 ("namespace: allow bind mounts of
	 * ephemeral procfs files again") d_set_mounted() refuses the
	 * cant_mount() dentry, after it the bind works. The harness macros
	 * end in a for loop, the braces are needed.
	 */
	if (back) {
		EXPECT_TRUE(ret == 0 || ret == -ENOENT) {
			TH_LOG("bind mount of %s: %s", path, strerror(-ret));
		}
	} else {
		EXPECT_NE(0, ret);
	}
}

/* The removed directory is unlinked: binding it through the held fd fails. */
TEST_F(revive, bind_through_fd)
{
	char src[64];

	ASSERT_EQ(0, remove_mounted_dir(self));
	snprintf(src, sizeof(src), "/proc/self/fd/%d", self->dfd);
	EXPECT_EQ(-ENOENT, bind_with_timeout(src));
}

TEST_F(revive, back_under_new_name)
{
	revive_and_bind(_metadata, self, REVIVE_NEW_NAME, "e");
}

TEST_F(revive, back_under_old_name)
{
	revive_and_bind(_metadata, self, REVIVE_OLD_NAME, "d");
}

/* No lookup at all: the READDIRPLUS reply alone hashes it again. */
TEST_F(revive, back_through_readdirplus)
{
	revive_and_bind(_metadata, self, REVIVE_READDIRPLUS, "e");
}

/* Nothing is mounted on it, so the server can delete it again. */
TEST_F(revive, notify_delete_revived)
{
	struct {
		struct fuse_out_header oh;
		struct fuse_notify_delete_out arg;
		char name[2];
	} __attribute__((packed)) msg = {
		.oh = { .len = sizeof(msg), .error = FUSE_NOTIFY_DELETE },
		.arg = { .parent = ROOT_ID, .child = D_ID, .namelen = 1 },
		.name = "e",
	};
	char path[160];
	struct stat st;

	atomic_store(&revive, REVIVE_NEW_NAME);
	ASSERT_EQ(0, remove_mounted_dir(self));
	snprintf(path, sizeof(path), "%s/e", fmnt);
	stat(path, &st);
	if (!came_back_as(self->dfd, path))
		SKIP(return, "the removed directory was not brought back");
	EXPECT_EQ((ssize_t)sizeof(msg), write(ffd, &msg, sizeof(msg))) {
		TH_LOG("FUSE_NOTIFY_DELETE of %s: %s", path, strerror(errno));
	}
}

TEST_HARNESS_MAIN
