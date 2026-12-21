// SPDX-License-Identifier: GPL-2.0
/*
 * An object only gets ids that are mapped in the user namespace that owns
 * it: sb->s_user_ns for an inode, ipc_ns->user_ns for an ipc object, the
 * parent for a user namespace. Otherwise root of that user namespace would
 * see an owner it has no number for.
 *
 * A task that has just made a user namespace has no mapping for its own
 * euid/egid in it until uid_map/gid_map are written. Each test below tries
 * to make an object then, which must fail, and again once the ids are
 * mapped, which must work. That needs no privilege.
 *
 * Changing the ids of an existing object to unmapped ones can't be tested
 * that way: a task with no mapping has no valid ids to pass to chown() or
 * IPC_SET. The "outsider" tests do it as root of the parent user
 * namespace, which can name ids the owning user namespace does not map.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/mqueue.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mount.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../kselftest_harness.h"

/* Who owns the user namespace of the outsider tests, as the host sees it. */
#define OUTSIDER_NS_ROOT 4242

static int write_file(const char *path, const char *buf)
{
	ssize_t len = strlen(buf);
	ssize_t ret;
	int fd;

	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	ret = write(fd, buf, len);
	if (ret < 0)
		ret = -errno;
	close(fd);
	if (ret < 0)
		return ret;
	return ret == len ? 0 : -EIO;
}

/* Map uid/gid 0 of the user namespace of @pid to @uid/@gid. */
static int map_ids(pid_t pid, uid_t uid, gid_t gid)
{
	char path[64], map[64];
	int ret;

	snprintf(path, sizeof(path), "/proc/%d/setgroups", pid);
	ret = write_file(path, "deny");
	if (ret)
		return ret;
	snprintf(path, sizeof(path), "/proc/%d/uid_map", pid);
	snprintf(map, sizeof(map), "0 %u 1", uid);
	ret = write_file(path, map);
	if (ret)
		return ret;
	snprintf(path, sizeof(path), "/proc/%d/gid_map", pid);
	snprintf(map, sizeof(map), "0 %u 1", gid);
	return write_file(path, map);
}

/*
 * Make a user namespace, and the namespaces of @flags owned by it, in which
 * our euid/egid are not mapped. map_self() maps them later.
 */
static int unmapped(int flags, uid_t *uid, gid_t *gid)
{
	*uid = geteuid();
	*gid = getegid();
	if (unshare(CLONE_NEWUSER | flags))
		return -errno;
	return 0;
}

static int map_self(uid_t uid, gid_t gid)
{
	return map_ids(getpid(), uid, gid);
}

#define SKIP_UNLESS_UNSHARED(ret, what)					\
	do {								\
		if (ret)						\
			SKIP(return, "cannot unshare %s: %s", what,	\
			     strerror(-(ret)));				\
	} while (0)

/* Does @call fail with @err? */
#define EXPECT_FAILS(err, call)						\
	do {								\
		errno = 0;						\
		EXPECT_EQ(-1, (long)(call));				\
		EXPECT_EQ(err, errno);					\
	} while (0)

TEST(user_namespace)
{
	uid_t uid;
	gid_t gid;

	SKIP_UNLESS_UNSHARED(unmapped(0, &uid, &gid), "a user namespace");

	/* The creator of a user namespace needs a mapping in its parent. */
	EXPECT_FAILS(EPERM, unshare(CLONE_NEWUSER));

	ASSERT_EQ(0, map_self(uid, gid));
	EXPECT_EQ(0, unshare(CLONE_NEWUSER));
}

TEST(tmpfs)
{
	uid_t uid;
	gid_t gid;
	int ret;

	SKIP_UNLESS_UNSHARED(unmapped(CLONE_NEWNS, &uid, &gid),
			     "user and mount namespaces");
	ASSERT_EQ(0, mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL));
	ret = mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
	if (ret)
		SKIP(return, "cannot mount tmpfs: %s", strerror(errno));

	EXPECT_FAILS(EOVERFLOW, open("/tmp/file", O_CREAT | O_WRONLY, 0600));
	EXPECT_FAILS(EOVERFLOW, mkdir("/tmp/dir", 0700));

	ASSERT_EQ(0, map_self(uid, gid));
	ret = open("/tmp/file", O_CREAT | O_WRONLY, 0600);
	EXPECT_LE(0, ret);
	close(ret);
	EXPECT_EQ(0, mkdir("/tmp/dir", 0700));
}

TEST(posix_mqueue)
{
	struct mq_attr attr = {
		.mq_maxmsg = 1,
		.mq_msgsize = 8,
	};
	uid_t uid;
	gid_t gid;
	int fd;

	SKIP_UNLESS_UNSHARED(unmapped(CLONE_NEWIPC, &uid, &gid),
			     "user and ipc namespaces");
	errno = 0;
	fd = syscall(__NR_mq_open, "q", O_CREAT | O_RDWR, 0600, &attr);
	if (fd < 0 && errno == ENOSYS)
		SKIP(return, "no POSIX message queues");

	/* A file on the mqueue filesystem of the ipc namespace. */
	EXPECT_EQ(-1, fd);
	EXPECT_EQ(EOVERFLOW, errno);

	ASSERT_EQ(0, map_self(uid, gid));
	fd = syscall(__NR_mq_open, "q", O_CREAT | O_RDWR, 0600, &attr);
	EXPECT_LE(0, fd);
	close(fd);
}

TEST(sysv_ipc)
{
	uid_t uid;
	gid_t gid;
	int id;

	SKIP_UNLESS_UNSHARED(unmapped(CLONE_NEWIPC, &uid, &gid),
			     "user and ipc namespaces");
	errno = 0;
	id = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
	if (id < 0 && errno == ENOSYS)
		SKIP(return, "no System V IPC");

	EXPECT_EQ(-1, id);
	EXPECT_EQ(EOVERFLOW, errno);
	EXPECT_FAILS(EOVERFLOW, msgget(1, IPC_CREAT | 0600));
	EXPECT_FAILS(EOVERFLOW, semget(IPC_PRIVATE, 1, IPC_CREAT | 0600));
	EXPECT_FAILS(EOVERFLOW, shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600));

	/* The ipc namespace goes with the test, and these with it. */
	ASSERT_EQ(0, map_self(uid, gid));
	EXPECT_LE(0, msgget(IPC_PRIVATE, IPC_CREAT | 0600));
	EXPECT_LE(0, msgget(1, IPC_CREAT | 0600));
	EXPECT_LE(0, semget(IPC_PRIVATE, 1, IPC_CREAT | 0600));
	EXPECT_LE(0, shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600));
}

/*
 * A child in user, ipc and mount namespaces whose uid/gid 0 is
 * OUTSIDER_NS_ROOT on the host, so that uid/gid 0 of the host, the test, is
 * not mapped there. The child, as root of it, made a message queue and a
 * file on a tmpfs, and waits until the test is done.
 */
FIXTURE(outsider) {
	pid_t pid;
	int done;		/* closed when the test is done */
	int msqid;
	char file[64];		/* the child's file, from here */
};

static void outsider_child(int ready, int maps_done, int done)
{
	int msqid, fd;
	char c = 0;

	if (unshare(CLONE_NEWUSER | CLONE_NEWIPC | CLONE_NEWNS))
		_exit(1);
	if (write(ready, &c, 1) != 1 || read(maps_done, &c, 1) != 1)
		_exit(2);
	if (setresgid(0, 0, 0) || setresuid(0, 0, 0))
		_exit(3);
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) ||
	    mount("tmpfs", "/tmp", "tmpfs", 0, NULL))
		_exit(4);
	fd = open("/tmp/file", O_CREAT | O_WRONLY, 0600);
	if (fd < 0)
		_exit(5);
	close(fd);
	msqid = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
	if (write(ready, &msqid, sizeof(msqid)) != sizeof(msqid))
		_exit(6);
	read(done, &c, 1);
	_exit(0);
}

FIXTURE_SETUP(outsider)
{
	int ready[2], maps_done[2], done[2];
	char path[64], c;
	int fd;

	self->pid = -1;
	self->done = -1;
	if (geteuid())
		SKIP(return, "needs root");

	ASSERT_EQ(0, pipe(ready));
	ASSERT_EQ(0, pipe(maps_done));
	ASSERT_EQ(0, pipe(done));
	self->pid = fork();
	ASSERT_LE(0, self->pid);
	if (!self->pid) {
		close(ready[0]);
		close(maps_done[1]);
		close(done[1]);
		outsider_child(ready[1], maps_done[0], done[0]);
	}
	close(ready[1]);
	close(maps_done[0]);
	close(done[0]);
	self->done = done[1];

	if (read(ready[0], &c, 1) != 1)
		SKIP(return, "cannot unshare user, ipc and mount namespaces");
	if (map_ids(self->pid, OUTSIDER_NS_ROOT, OUTSIDER_NS_ROOT))
		SKIP(return, "cannot map ids to %d", OUTSIDER_NS_ROOT);
	ASSERT_EQ(1, write(maps_done[1], &c, 1));
	if (read(ready[0], &self->msqid, sizeof(self->msqid)) !=
	    sizeof(self->msqid))
		SKIP(return, "cannot set up the outsider");
	close(ready[0]);
	close(maps_done[1]);

	snprintf(self->file, sizeof(self->file), "/proc/%d/root/tmp/file",
		 self->pid);
	snprintf(path, sizeof(path), "/proc/%d/ns/ipc", self->pid);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, setns(fd, CLONE_NEWIPC));
	close(fd);
}

FIXTURE_TEARDOWN(outsider)
{
	if (self->done >= 0)
		close(self->done);
	if (self->pid > 0)
		waitpid(self->pid, NULL, 0);
}

TEST_F(outsider, sysv_ipc_create)
{
	if (self->msqid < 0)
		SKIP(return, "no System V IPC");
	EXPECT_FAILS(EOVERFLOW, msgget(IPC_PRIVATE, IPC_CREAT | 0600));
	EXPECT_FAILS(EOVERFLOW, semget(IPC_PRIVATE, 1, IPC_CREAT | 0600));
	EXPECT_FAILS(EOVERFLOW, shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600));
}

static int msq_set_ids(int msqid, uid_t uid, gid_t gid)
{
	struct msqid_ds ds;

	if (msgctl(msqid, IPC_STAT, &ds))
		return -1;
	ds.msg_perm.uid = uid;
	ds.msg_perm.gid = gid;
	return msgctl(msqid, IPC_SET, &ds);
}

TEST_F(outsider, sysv_ipc_set)
{
	struct msqid_ds ds;

	if (self->msqid < 0)
		SKIP(return, "no System V IPC");
	EXPECT_FAILS(EOVERFLOW, msq_set_ids(self->msqid, 0, 0));
	EXPECT_FAILS(EOVERFLOW, msq_set_ids(self->msqid, 0, OUTSIDER_NS_ROOT));
	EXPECT_FAILS(EOVERFLOW, msq_set_ids(self->msqid, OUTSIDER_NS_ROOT, 0));
	EXPECT_EQ(0, msq_set_ids(self->msqid, OUTSIDER_NS_ROOT,
				 OUTSIDER_NS_ROOT));

	ASSERT_EQ(0, msgctl(self->msqid, IPC_STAT, &ds));
	EXPECT_EQ(OUTSIDER_NS_ROOT, ds.msg_perm.uid);
	EXPECT_EQ(OUTSIDER_NS_ROOT, ds.msg_perm.gid);
}

TEST_F(outsider, tmpfs_chown)
{
	EXPECT_FAILS(EOVERFLOW, chown(self->file, 0, 0));
	EXPECT_FAILS(EOVERFLOW, chown(self->file, 0, OUTSIDER_NS_ROOT));
	EXPECT_FAILS(EOVERFLOW, chown(self->file, OUTSIDER_NS_ROOT, 0));
	EXPECT_EQ(0, chown(self->file, OUTSIDER_NS_ROOT, OUTSIDER_NS_ROOT));
}

TEST_HARNESS_MAIN
