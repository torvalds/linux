// SPDX-License-Identifier: GPL-2.0
/*
 * Reading a directory holds nothing that anybody else waits for while the
 * entries are copied to the caller: a readdir stuck in the page fault of
 * its buffer stalls neither a create nor a lookup in that directory.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include "../kselftest_harness.h"
#include "readdir_hold.h"

FIXTURE(readdir_fault) {
	struct readdir_hold hold;
	char dir[64];
	int dfd;
};

FIXTURE_VARIANT(readdir_fault) {
	long nr;
};

FIXTURE_VARIANT_ADD(readdir_fault, getdents64) {
	.nr = __NR_getdents64,
};

#ifdef __NR_getdents
FIXTURE_VARIANT_ADD(readdir_fault, getdents) {
	.nr = __NR_getdents,
};
#endif

#ifdef __NR_readdir
FIXTURE_VARIANT_ADD(readdir_fault, readdir) {
	.nr = __NR_readdir,
};
#endif

FIXTURE_SETUP(readdir_fault)
{
	if (geteuid())
		SKIP(return, "test requires root");
	if (readdir_hold_init(&self->hold))
		SKIP(return, "test requires userfaultfd");
	snprintf(self->dir, sizeof(self->dir), "/tmp/readdir_fault.XXXXXX");
	ASSERT_TRUE(mkdtemp(self->dir) != NULL) {
		readdir_hold_destroy(&self->hold);
	}
	self->dfd = open(self->dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ASSERT_GE(self->dfd, 0) {
		rmdir(self->dir);
		readdir_hold_destroy(&self->hold);
	}
}

FIXTURE_TEARDOWN(readdir_fault)
{
	/* the helper's create */
	unlinkat(self->dfd, "x", AT_REMOVEDIR);
	close(self->dfd);
	rmdir(self->dir);
	readdir_hold_destroy(&self->hold);
}

TEST_F(readdir_fault, stalls_nobody)
{
	bool stalled;

	self->hold.nr = variant->nr;
	ASSERT_EQ(readdir_hold_check(&self->hold, self->dfd, &stalled), 0);
	EXPECT_FALSE(stalled);
}

TEST_HARNESS_MAIN
