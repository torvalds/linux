// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../kselftest_harness.h"
#include "../filesystems/utils.h"

/* Park a child in a new user namespace owned by us, return a pidfd to it. */
static int park_in_userns(pid_t *pid)
{
	int pipefd[2];
	char c;

	if (pipe(pipefd))
		return -1;

	*pid = fork();
	if (*pid < 0)
		return -1;

	if (*pid == 0) {
		close(pipefd[0]);
		if (unshare(CLONE_NEWUSER))
			_exit(1);
		if (write(pipefd[1], "1", 1) != 1)
			_exit(1);
		pause();
		_exit(0);
	}

	close(pipefd[1]);
	if (read(pipefd[0], &c, 1) != 1)
		return -1;
	close(pipefd[0]);

	return syscall(SYS_pidfd_open, *pid, 0);
}

/*
 * Without CAP_SYS_CHROOT a chrooted task can neither create nor join a
 * user namespace.
 */
TEST(setns_userns_from_chroot)
{
	pid_t pid;
	int pidfd;

	ASSERT_EQ(enter_userns(), 0);
	pidfd = park_in_userns(&pid);
	ASSERT_GE(pidfd, 0);
	ASSERT_EQ(enter_jail(), 0);

	/* Owning the user namespace is enough to join it, no caps needed. */
	ASSERT_TRUE(caps_down());

	ASSERT_EQ(unshare(CLONE_NEWUSER), -1);
	ASSERT_EQ(errno, EPERM);

	ASSERT_EQ(setns(pidfd, CLONE_NEWUSER), -1);
	ASSERT_EQ(errno, EPERM);

	ASSERT_EQ(kill(pid, SIGKILL), 0);
	ASSERT_EQ(waitpid(pid, NULL, 0), pid);
}

/* With CAP_SYS_CHROOT it could leave the chroot anyway so joining works. */
TEST(setns_userns_from_chroot_with_cap_sys_chroot)
{
	pid_t pid;
	int pidfd;

	ASSERT_EQ(enter_userns(), 0);
	pidfd = park_in_userns(&pid);
	ASSERT_GE(pidfd, 0);
	ASSERT_EQ(enter_jail(), 0);

	ASSERT_EQ(setns(pidfd, CLONE_NEWUSER), 0);

	ASSERT_EQ(kill(pid, SIGKILL), 0);
	ASSERT_EQ(waitpid(pid, NULL, 0), pid);
}

/* Without a chroot joining keeps working. */
TEST(setns_userns)
{
	pid_t pid;
	int pidfd;

	ASSERT_EQ(enter_userns(), 0);
	pidfd = park_in_userns(&pid);
	ASSERT_GE(pidfd, 0);
	ASSERT_TRUE(caps_down());

	ASSERT_EQ(setns(pidfd, CLONE_NEWUSER), 0);

	ASSERT_EQ(kill(pid, SIGKILL), 0);
	ASSERT_EQ(waitpid(pid, NULL, 0), pid);
}

TEST_HARNESS_MAIN
