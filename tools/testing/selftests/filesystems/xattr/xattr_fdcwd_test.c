// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 Christian Brauner <brauner@kernel.org>
/*
 * Test AT_FDCWD handling of the f*xattr() and *xattrat() system calls.
 *
 * f*xattr() only take file descriptors and must fail with EBADF for
 * AT_FDCWD. *xattrat() with AT_FDCWD, an empty or NULL path and
 * AT_EMPTY_PATH operate on the current working directory.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
/* Must come before <sys/xattr.h> or struct xattr_args is hidden. */
#include <linux/xattr.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "../../kselftest_harness.h"

#define TEST_XATTR_NAME		"user.testattr"
#define TEST_XATTR_VALUE	"testvalue"

static const char *const empty_paths[] = { "", NULL };

static int sys_setxattrat(int dfd, const char *path, unsigned int at_flags,
			  const char *name, const void *value, size_t size,
			  int flags)
{
	struct xattr_args args = {
		.value	= (uintptr_t)value,
		.size	= size,
		.flags	= flags,
	};

	return syscall(__NR_setxattrat, dfd, path, at_flags, name, &args,
		       sizeof(args));
}

static ssize_t sys_getxattrat(int dfd, const char *path,
			      unsigned int at_flags, const char *name,
			      void *value, size_t size)
{
	struct xattr_args args = {
		.value	= (uintptr_t)value,
		.size	= size,
	};

	return syscall(__NR_getxattrat, dfd, path, at_flags, name, &args,
		       sizeof(args));
}

static ssize_t sys_listxattrat(int dfd, const char *path,
			       unsigned int at_flags, char *list, size_t size)
{
	return syscall(__NR_listxattrat, dfd, path, at_flags, list, size);
}

static int sys_removexattrat(int dfd, const char *path,
			     unsigned int at_flags, const char *name)
{
	return syscall(__NR_removexattrat, dfd, path, at_flags, name);
}

static bool list_has_name(const char *list, ssize_t len, const char *name)
{
	for (const char *p = list; p < list + len; p += strlen(p) + 1) {
		if (!strcmp(p, name))
			return true;
	}
	return false;
}

/* Each test runs in a fresh directory in /tmp that is its cwd. */
FIXTURE(xattr_fdcwd)
{
	char dir[PATH_MAX];
	int cwd_fd;
};

FIXTURE_SETUP(xattr_fdcwd)
{
	int ret;

	self->cwd_fd = open(".", O_PATH | O_DIRECTORY | O_CLOEXEC);
	ASSERT_GE(self->cwd_fd, 0);

	snprintf(self->dir, sizeof(self->dir), "/tmp/xattr_fdcwd_test.XXXXXX");
	ASSERT_NE(mkdtemp(self->dir), NULL);

	ret = setxattr(self->dir, TEST_XATTR_NAME, TEST_XATTR_VALUE,
		       strlen(TEST_XATTR_VALUE), 0);
	if (ret < 0 && errno == EOPNOTSUPP) {
		rmdir(self->dir);
		SKIP(return, "user.* xattrs not supported in /tmp");
	}
	ASSERT_EQ(ret, 0);
	ASSERT_EQ(removexattr(self->dir, TEST_XATTR_NAME), 0);

	ASSERT_EQ(chdir(self->dir), 0);
}

FIXTURE_TEARDOWN(xattr_fdcwd)
{
	EXPECT_EQ(fchdir(self->cwd_fd), 0);
	EXPECT_EQ(rmdir(self->dir), 0);
	close(self->cwd_fd);
}

TEST_F(xattr_fdcwd, fsetxattr)
{
	char buf[64];

	ASSERT_EQ(fsetxattr(AT_FDCWD, TEST_XATTR_NAME, TEST_XATTR_VALUE,
			    strlen(TEST_XATTR_VALUE), 0), -1);
	ASSERT_EQ(errno, EBADF);

	/* The cwd must not have been touched. */
	ASSERT_EQ(getxattr(".", TEST_XATTR_NAME, buf, sizeof(buf)), -1);
	ASSERT_EQ(errno, ENODATA);
}

TEST_F(xattr_fdcwd, fgetxattr)
{
	char buf[64];

	ASSERT_EQ(setxattr(".", TEST_XATTR_NAME, TEST_XATTR_VALUE,
			   strlen(TEST_XATTR_VALUE), 0), 0);

	ASSERT_EQ(fgetxattr(AT_FDCWD, TEST_XATTR_NAME, buf, sizeof(buf)), -1);
	ASSERT_EQ(errno, EBADF);
}

TEST_F(xattr_fdcwd, flistxattr)
{
	char list[256];

	ASSERT_EQ(setxattr(".", TEST_XATTR_NAME, TEST_XATTR_VALUE,
			   strlen(TEST_XATTR_VALUE), 0), 0);

	ASSERT_EQ(flistxattr(AT_FDCWD, list, sizeof(list)), -1);
	ASSERT_EQ(errno, EBADF);
}

TEST_F(xattr_fdcwd, fremovexattr)
{
	char buf[64];

	ASSERT_EQ(setxattr(".", TEST_XATTR_NAME, TEST_XATTR_VALUE,
			   strlen(TEST_XATTR_VALUE), 0), 0);

	ASSERT_EQ(fremovexattr(AT_FDCWD, TEST_XATTR_NAME), -1);
	ASSERT_EQ(errno, EBADF);

	/* The cwd must not have been touched. */
	ASSERT_EQ(getxattr(".", TEST_XATTR_NAME, buf, sizeof(buf)),
		  (ssize_t)strlen(TEST_XATTR_VALUE));
}

TEST_F(xattr_fdcwd, setxattrat)
{
	char buf[64];

	for (size_t i = 0; i < ARRAY_SIZE(empty_paths); i++) {
		ASSERT_EQ(sys_setxattrat(AT_FDCWD, empty_paths[i],
					 AT_EMPTY_PATH, TEST_XATTR_NAME,
					 TEST_XATTR_VALUE,
					 strlen(TEST_XATTR_VALUE), 0), 0);

		ASSERT_EQ(getxattr(".", TEST_XATTR_NAME, buf, sizeof(buf)),
			  (ssize_t)strlen(TEST_XATTR_VALUE));
		ASSERT_EQ(memcmp(buf, TEST_XATTR_VALUE,
				 strlen(TEST_XATTR_VALUE)), 0);
		ASSERT_EQ(removexattr(".", TEST_XATTR_NAME), 0);
	}
}

TEST_F(xattr_fdcwd, getxattrat)
{
	char buf[64];

	ASSERT_EQ(setxattr(".", TEST_XATTR_NAME, TEST_XATTR_VALUE,
			   strlen(TEST_XATTR_VALUE), 0), 0);

	for (size_t i = 0; i < ARRAY_SIZE(empty_paths); i++) {
		memset(buf, 0, sizeof(buf));
		ASSERT_EQ(sys_getxattrat(AT_FDCWD, empty_paths[i],
					 AT_EMPTY_PATH, TEST_XATTR_NAME,
					 buf, sizeof(buf)),
			  (ssize_t)strlen(TEST_XATTR_VALUE));
		ASSERT_EQ(memcmp(buf, TEST_XATTR_VALUE,
				 strlen(TEST_XATTR_VALUE)), 0);
	}
}

TEST_F(xattr_fdcwd, listxattrat)
{
	char list[256];
	ssize_t len;

	ASSERT_EQ(setxattr(".", TEST_XATTR_NAME, TEST_XATTR_VALUE,
			   strlen(TEST_XATTR_VALUE), 0), 0);

	for (size_t i = 0; i < ARRAY_SIZE(empty_paths); i++) {
		len = sys_listxattrat(AT_FDCWD, empty_paths[i], AT_EMPTY_PATH,
				      list, sizeof(list));
		ASSERT_GT(len, 0) {
			TH_LOG("listxattrat() failed: %s", strerror(errno));
		}
		ASSERT_TRUE(list_has_name(list, len, TEST_XATTR_NAME));
	}
}

TEST_F(xattr_fdcwd, removexattrat)
{
	char buf[64];

	for (size_t i = 0; i < ARRAY_SIZE(empty_paths); i++) {
		ASSERT_EQ(setxattr(".", TEST_XATTR_NAME, TEST_XATTR_VALUE,
				   strlen(TEST_XATTR_VALUE), 0), 0);

		ASSERT_EQ(sys_removexattrat(AT_FDCWD, empty_paths[i],
					    AT_EMPTY_PATH, TEST_XATTR_NAME), 0) {
			TH_LOG("removexattrat() failed: %s", strerror(errno));
		}

		ASSERT_EQ(getxattr(".", TEST_XATTR_NAME, buf, sizeof(buf)), -1);
		ASSERT_EQ(errno, ENODATA);
	}
}

/* AT_FDCWD is special, any other negative dfd is still a bad fd. */
TEST_F(xattr_fdcwd, xattrat_bad_dfd)
{
	char buf[256];

	for (size_t i = 0; i < ARRAY_SIZE(empty_paths); i++) {
		ASSERT_EQ(sys_setxattrat(-1, empty_paths[i], AT_EMPTY_PATH,
					 TEST_XATTR_NAME, TEST_XATTR_VALUE,
					 strlen(TEST_XATTR_VALUE), 0), -1);
		ASSERT_EQ(errno, EBADF);

		ASSERT_EQ(sys_getxattrat(-1, empty_paths[i], AT_EMPTY_PATH,
					 TEST_XATTR_NAME, buf, sizeof(buf)), -1);
		ASSERT_EQ(errno, EBADF);

		ASSERT_EQ(sys_listxattrat(-1, empty_paths[i], AT_EMPTY_PATH,
					  buf, sizeof(buf)), -1);
		ASSERT_EQ(errno, EBADF);

		ASSERT_EQ(sys_removexattrat(-1, empty_paths[i], AT_EMPTY_PATH,
					    TEST_XATTR_NAME), -1);
		ASSERT_EQ(errno, EBADF);
	}
}

TEST_HARNESS_MAIN
