// SPDX-License-Identifier: GPL-2.0
/*
 * Once a directory has been read to its end getdents64() says so without
 * asking the filesystem again until the position is moved. Moving it has
 * to bring the listing back.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include "../kselftest_harness.h"

/* enough for a read with a small buffer to need many calls */
#define NR_FILES	600

/* where tmpfs, procfs and sysfs park a directory read to its end */
#define END_POS		((off_t)INT_MAX)

struct listing {
	int nr;
	char names[NR_FILES + 8][24];
	off_t offs[NR_FILES + 8];
};

FIXTURE(readdir_eof) {
	char dir[64];
	bool mounted;
	int dfd;
	char *buf;
	struct listing first, again;
};

FIXTURE_VARIANT(readdir_eof) {
	size_t bufsz;
};

/* what musl reads with */
FIXTURE_VARIANT_ADD(readdir_eof, buf_2k) {
	.bufsz = 2048,
};

/* what glibc reads with */
FIXTURE_VARIANT_ADD(readdir_eof, buf_32k) {
	.bufsz = 32768,
};

FIXTURE_VARIANT_ADD(readdir_eof, buf_1m) {
	.bufsz = 1048576,
};

FIXTURE_SETUP(readdir_eof)
{
	char name[32];
	int i, fd;

	self->dfd = -1;
	if (geteuid())
		SKIP(return, "test requires root");
	ASSERT_EQ(unshare(CLONE_NEWNS), 0);
	ASSERT_EQ(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL), 0);
	snprintf(self->dir, sizeof(self->dir), "/tmp/readdir_eof.XXXXXX");
	ASSERT_TRUE(mkdtemp(self->dir) != NULL);
	ASSERT_EQ(mount("tmpfs", self->dir, "tmpfs", 0, NULL), 0);
	self->mounted = true;
	self->dfd = open(self->dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ASSERT_GE(self->dfd, 0);
	for (i = 0; i < NR_FILES; i++) {
		snprintf(name, sizeof(name), "file-%04d", i);
		fd = openat(self->dfd, name, O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
		ASSERT_GE(fd, 0);
		close(fd);
	}
	self->buf = malloc(variant->bufsz);
	ASSERT_TRUE(self->buf != NULL);
}

FIXTURE_TEARDOWN(readdir_eof)
{
	free(self->buf);
	if (self->dfd >= 0)
		close(self->dfd);
	if (self->mounted)
		umount2(self->dir, MNT_DETACH);
	rmdir(self->dir);
}

/* Read from where @fd is to the end. Returns 0 once getdents64() did. */
static int list(int fd, char *buf, size_t bufsz, struct listing *l)
{
	struct dirent64 *d;
	long ret, pos;

	l->nr = 0;
	for (;;) {
		ret = syscall(__NR_getdents64, fd, buf, bufsz);
		if (ret <= 0)
			return ret;
		for (pos = 0; pos < ret; pos += d->d_reclen) {
			d = (struct dirent64 *)(buf + pos);
			if (l->nr == NR_FILES + 8)
				return -E2BIG;
			snprintf(l->names[l->nr], sizeof(l->names[0]), "%.*s",
				 (int)sizeof(l->names[0]) - 1, d->d_name);
			l->offs[l->nr] = d->d_off;
			l->nr++;
		}
	}
}

#define LIST(fd, l) list(fd, self->buf, variant->bufsz, l)
#define GETDENTS(fd) syscall(__NR_getdents64, fd, self->buf, variant->bufsz)

TEST_F(readdir_eof, stays_at_the_end)
{
	ASSERT_EQ(LIST(self->dfd, &self->first), 0);
	EXPECT_EQ(self->first.nr, NR_FILES + 2);
	EXPECT_EQ(GETDENTS(self->dfd), 0);
	EXPECT_EQ(GETDENTS(self->dfd), 0);
}

TEST_F(readdir_eof, rewind)
{
	int fd;

	ASSERT_EQ(LIST(self->dfd, &self->first), 0);
	ASSERT_EQ(GETDENTS(self->dfd), 0);

	fd = openat(self->dfd, "new", O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
	ASSERT_GE(fd, 0);
	close(fd);

	ASSERT_EQ(lseek(self->dfd, 0, SEEK_SET), 0);
	ASSERT_EQ(LIST(self->dfd, &self->again), 0);
	EXPECT_EQ(self->again.nr, self->first.nr + 1);
}

TEST_F(readdir_eof, seek_to_an_entry)
{
	int i, from = NR_FILES / 2;

	ASSERT_EQ(LIST(self->dfd, &self->first), 0);
	ASSERT_EQ(self->first.nr, NR_FILES + 2);
	ASSERT_EQ(GETDENTS(self->dfd), 0);

	/* the listing goes on behind the entry whose d_off this is */
	ASSERT_EQ(lseek(self->dfd, self->first.offs[from], SEEK_SET),
		  self->first.offs[from]);
	ASSERT_EQ(LIST(self->dfd, &self->again), 0);
	ASSERT_EQ(self->again.nr, self->first.nr - from - 1);
	for (i = 0; i < self->again.nr; i++)
		ASSERT_STREQ(self->again.names[i],
			     self->first.names[from + 1 + i]);
}

TEST_F(readdir_eof, tell_at_the_end)
{
	ASSERT_EQ(LIST(self->dfd, &self->first), 0);
	ASSERT_EQ(GETDENTS(self->dfd), 0);

	/* telldir() */
	ASSERT_GE(lseek(self->dfd, 0, SEEK_CUR), 0);
	EXPECT_EQ(GETDENTS(self->dfd), 0);
	EXPECT_EQ(GETDENTS(self->dfd), 0);

	ASSERT_EQ(lseek(self->dfd, 0, SEEK_SET), 0);
	ASSERT_EQ(LIST(self->dfd, &self->again), 0);
	EXPECT_EQ(self->again.nr, self->first.nr);
}

TEST_F(readdir_eof, end_position)
{
	ASSERT_EQ(LIST(self->dfd, &self->first), 0);
	ASSERT_EQ(self->first.nr, NR_FILES + 2);

	/* the last entry and telldir() say where the end is */
	EXPECT_EQ(self->first.offs[self->first.nr - 1], END_POS);
	EXPECT_EQ(lseek(self->dfd, 0, SEEK_CUR), END_POS);
}

TEST_F(readdir_eof, seek_to_the_end)
{
	ASSERT_EQ(LIST(self->dfd, &self->first), 0);

	/* seekdir() to the end from the start */
	ASSERT_EQ(lseek(self->dfd, 0, SEEK_SET), 0);
	ASSERT_EQ(lseek(self->dfd, END_POS, SEEK_SET), END_POS);
	EXPECT_EQ(GETDENTS(self->dfd), 0);
	EXPECT_EQ(GETDENTS(self->dfd), 0);
	EXPECT_EQ(lseek(self->dfd, 0, SEEK_CUR), END_POS);

	ASSERT_EQ(lseek(self->dfd, 0, SEEK_SET), 0);
	ASSERT_EQ(LIST(self->dfd, &self->again), 0);
	EXPECT_EQ(self->again.nr, NR_FILES + 2);
}

TEST_F(readdir_eof, dir_stream)
{
	struct dirent *d;
	long end;
	DIR *dir;
	int fd, nr = 0;

	fd = dup(self->dfd);
	ASSERT_GE(fd, 0);
	dir = fdopendir(fd);
	ASSERT_TRUE(dir != NULL);

	errno = 0;
	while (readdir(dir))
		nr++;
	ASSERT_EQ(errno, 0);
	ASSERT_EQ(nr, NR_FILES + 2);
	end = telldir(dir);

	/* seekdir() to what telldir() said at the end, after a rewind */
	rewinddir(dir);
	ASSERT_TRUE(readdir(dir) != NULL);
	seekdir(dir, end);
	errno = 0;
	d = readdir(dir);
	EXPECT_TRUE(d == NULL);
	EXPECT_EQ(errno, 0);
	EXPECT_EQ(lseek(fd, 0, SEEK_CUR), END_POS);
	closedir(dir);
}

TEST_F(readdir_eof, shared_with_a_dup)
{
	int fd;

	fd = dup(self->dfd);
	ASSERT_GE(fd, 0);

	ASSERT_EQ(LIST(self->dfd, &self->first), 0);
	EXPECT_EQ(GETDENTS(fd), 0);

	ASSERT_EQ(lseek(fd, 0, SEEK_SET), 0);
	ASSERT_EQ(LIST(self->dfd, &self->again), 0);
	EXPECT_EQ(self->again.nr, self->first.nr);
	EXPECT_EQ(GETDENTS(fd), 0);
	close(fd);
}

TEST_F(readdir_eof, removed_directory)
{
	int fd;

	ASSERT_EQ(mkdirat(self->dfd, "sub", 0700), 0);
	fd = openat(self->dfd, "sub", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ASSERT_GE(fd, 0);

	ASSERT_EQ(LIST(fd, &self->first), 0);
	EXPECT_EQ(self->first.nr, 2);
	EXPECT_EQ(GETDENTS(fd), 0);

	ASSERT_EQ(unlinkat(self->dfd, "sub", AT_REMOVEDIR), 0);
	EXPECT_EQ(GETDENTS(fd), -1);
	EXPECT_EQ(errno, ENOENT);
	close(fd);
}

/* Read @fd to its end. Returns the number of entries, looks for @name. */
static long read_to_end(int fd, char *buf, size_t bufsz, off_t *last,
			const char *name, bool *found)
{
	struct dirent64 *d;
	long ret, pos, nr = 0;

	for (;;) {
		ret = syscall(__NR_getdents64, fd, buf, bufsz);
		if (ret < 0)
			return ret;
		if (!ret)
			return nr;
		for (pos = 0; pos < ret; pos += d->d_reclen) {
			d = (struct dirent64 *)(buf + pos);
			if (name && !strcmp(d->d_name, name))
				*found = true;
			*last = d->d_off;
			nr++;
		}
	}
}

/* directories that had no end position of their own */
FIXTURE(readdir_eof_pseudo) {
	int dfd;
	char buf[32768];
};

FIXTURE_VARIANT(readdir_eof_pseudo) {
	const char *path;
};

/* procfs, a generic directory */
FIXTURE_VARIANT_ADD(readdir_eof_pseudo, proc_net) {
	.path = "/proc/self/net",
};

/* procfs, its entries and then the pids */
FIXTURE_VARIANT_ADD(readdir_eof_pseudo, proc) {
	.path = "/proc",
};

/* kernfs */
FIXTURE_VARIANT_ADD(readdir_eof_pseudo, sysfs) {
	.path = "/sys/kernel",
};

FIXTURE_SETUP(readdir_eof_pseudo)
{
	self->dfd = open(variant->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (self->dfd < 0)
		SKIP(return, "%s: %s", variant->path, strerror(errno));
}

FIXTURE_TEARDOWN(readdir_eof_pseudo)
{
	if (self->dfd >= 0)
		close(self->dfd);
}

TEST_F(readdir_eof_pseudo, end_position)
{
	off_t last = 0;

	ASSERT_GT(read_to_end(self->dfd, self->buf, sizeof(self->buf), &last,
			      NULL, NULL), 2);
	EXPECT_EQ(last, END_POS);
	EXPECT_EQ(lseek(self->dfd, 0, SEEK_CUR), END_POS);
}

TEST_F(readdir_eof_pseudo, seek_to_the_end)
{
	off_t last = 0;

	ASSERT_EQ(lseek(self->dfd, END_POS, SEEK_SET), END_POS);
	EXPECT_EQ(read_to_end(self->dfd, self->buf, sizeof(self->buf), &last,
			      NULL, NULL), 0);
	EXPECT_EQ(lseek(self->dfd, 0, SEEK_CUR), END_POS);

	ASSERT_EQ(lseek(self->dfd, 0, SEEK_SET), 0);
	EXPECT_GT(read_to_end(self->dfd, self->buf, sizeof(self->buf), &last,
			      NULL, NULL), 2);
}

/* /proc lists its pids from 256 on, after its own entries */
TEST(proc_pids_behind_the_entries)
{
	char buf[32768], pid[16];
	bool found = false;
	off_t last = 0;
	int fd;

	fd = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		SKIP(return, "/proc: %s", strerror(errno));
	snprintf(pid, sizeof(pid), "%d", getpid());

	/* a position between the two still gets the pids */
	ASSERT_EQ(lseek(fd, 255, SEEK_SET), 255);
	EXPECT_GT(read_to_end(fd, buf, sizeof(buf), &last, pid, &found), 0);
	EXPECT_TRUE(found);
	close(fd);
}

TEST_HARNESS_MAIN
