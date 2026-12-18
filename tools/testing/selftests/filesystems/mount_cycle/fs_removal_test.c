// SPDX-License-Identifier: GPL-2.0
/*
 * Some filesystems remove a name with d_invalidate() before anybody calls
 * dont_mount() on it: binfmt_misc when an entry is unregistered, btrfs
 * when a subvolume is deleted. A mount on the root of a bind of such a
 * name stays with the bind, as it does for unlink(), and a task whose cwd
 * is inside a deleted subvolume doesn't get the names below it back
 * without the mounts that covered them.
 *
 * The btrfs cases require root, a loop device and mkfs.btrfs.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <linux/btrfs.h>
#include <linux/loop.h>

#include "../../kselftest_harness.h"

#define PATH_LEN	192
#define IMAGE_SIZE	(256 << 20)

/* what nobody may read: what the mark covered */
#define SECRET	"SECRET"
#define MARK	"MARK"

static int write_file(const char *path, const char *s)
{
	ssize_t n = -1;
	int fd;

	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		n = write(fd, s, strlen(s));
		close(fd);
	}
	return n == (ssize_t)strlen(s) ? 0 : -1;
}

static int create_file(const char *path, const char *s)
{
	ssize_t n = -1;
	int fd;

	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd >= 0) {
		n = write(fd, s, strlen(s));
		close(fd);
	}
	return n == (ssize_t)strlen(s) ? 0 : -1;
}

/* What @path reads, "" and -1 if it can't be read. */
static int read_word(const char *path, char *buf, size_t len)
{
	ssize_t n = 0;
	int fd;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		n = read(fd, buf, len - 1);
		close(fd);
	}
	buf[n > 0 ? n : 0] = 0;
	return fd < 0 ? -1 : 0;
}

/* Root in a new user namespace with a copy of the mount namespace. */
static int enter_userns(void)
{
	uid_t uid = getuid();
	gid_t gid = getgid();
	char map[32];

	prctl(PR_SET_DUMPABLE, 1);
	if (unshare(CLONE_NEWUSER | CLONE_NEWNS))
		return -1;
	if (write_file("/proc/self/setgroups", "deny") && errno != ENOENT)
		return -1;
	snprintf(map, sizeof(map), "0 %d 1", uid);
	if (write_file("/proc/self/uid_map", map))
		return -1;
	snprintf(map, sizeof(map), "0 %d 1", gid);
	if (write_file("/proc/self/gid_map", map))
		return -1;
	return 0;
}

/*
 * A child with a mount namespace of its own: @what bound on @p and the mark
 * @mark on the root of that bind. Nothing is mounted on @what's name in
 * the parent's namespace, so the parent may remove it.
 */
struct bind_child {
	pid_t pid;
	int go;
	int res;
};

static int bind_child_start(struct bind_child *c, const char *what,
			    const char *p, const char *mark, const char *rd)
{
	int go[2], res[2];
	char ch = 0;

	if (pipe2(go, O_CLOEXEC) || pipe2(res, O_CLOEXEC))
		return -1;
	c->pid = fork();
	if (c->pid < 0)
		return -1;
	if (!c->pid) {
		char buf[32] = {};

		/* see the parent go away */
		close(go[1]);
		close(res[0]);
		if (unshare(CLONE_NEWNS) ||
		    mount(what, p, NULL, MS_BIND, NULL) ||
		    mount(mark, p, NULL, MS_BIND, NULL))
			_exit(1);
		if (read_word(rd, buf, sizeof(buf)) || strcmp(buf, MARK))
			_exit(2);
		if (write(res[1], &ch, 1) != 1 || read(go[0], &ch, 1) != 1)
			_exit(3);
		read_word(rd, buf, sizeof(buf));
		if (write(res[1], buf, sizeof(buf)) != sizeof(buf))
			_exit(4);
		_exit(0);
	}
	close(go[0]);
	close(res[1]);
	c->go = go[1];
	c->res = res[0];
	return read(c->res, &ch, 1) == 1 ? 0 : -1;
}

/* What the child reads through the bind now. */
static int bind_child_read(struct bind_child *c, char *buf, size_t len)
{
	char ch = 0, r[32];
	int ret = -1;

	if (write(c->go, &ch, 1) == 1 && read(c->res, r, sizeof(r)) == sizeof(r)) {
		snprintf(buf, len, "%s", r);
		ret = 0;
	}
	close(c->go);
	close(c->res);
	waitpid(c->pid, NULL, 0);
	return ret;
}

/*
 * Bind the loop device that LOOP_CTL_GET_FREE names to @ifd, its number in
 * @n; an fd for it. The device gives the file up when its last user is gone,
 * so nothing stays bound if the test dies before its teardown.
 */
static int loop_bind_free(int ifd, int *n)
{
	struct loop_config config = {
		.fd = ifd,
		.info.lo_flags = LO_FLAGS_AUTOCLEAR,
	};
	int cfd, lfd, err;
	char dev[32];

	cfd = open("/dev/loop-control", O_RDWR | O_CLOEXEC);
	if (cfd < 0)
		return -1;
	*n = ioctl(cfd, LOOP_CTL_GET_FREE);
	close(cfd);
	if (*n < 0)
		return -1;
	snprintf(dev, sizeof(dev), "/dev/loop%d", *n);
	lfd = open(dev, O_RDWR | O_CLOEXEC);
	if (lfd < 0)
		return -1;
	if (ioctl(lfd, LOOP_CONFIGURE, &config)) {
		err = errno;
		close(lfd);
		errno = err;
		return -1;
	}
	return lfd;
}

/* The device LOOP_CTL_GET_FREE names may be somebody else's a moment later. */
static int loop_bind(int ifd, int *n)
{
	int lfd = -1;

	for (int i = 0; i < 64 && lfd < 0; i++) {
		lfd = loop_bind_free(ifd, n);
		if (lfd < 0 && errno != EBUSY)
			return -1;
	}
	return lfd;
}

FIXTURE(fs_removal)
{
	char base[64];		/* a tmpfs with the mark, P and the btrfs image */
	char btrfs[96];		/* the btrfs mount, if a test made one */
};

FIXTURE_SETUP(fs_removal)
{
	char path[PATH_LEN];

	if (geteuid() != 0)
		SKIP(return, "test requires root");
	ASSERT_EQ(0, unshare(CLONE_NEWNS));
	ASSERT_EQ(0, mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL));
	/* nothing is left behind in the real /tmp, whatever fails below */
	ASSERT_EQ(0, mount("tmpfs", "/tmp", "tmpfs", 0, "size=1M"));
	strcpy(self->base, "/tmp/fs_removal_XXXXXX");
	ASSERT_NE(NULL, mkdtemp(self->base));
	ASSERT_EQ(0, mount("tmpfs", self->base, "tmpfs", 0, "size=512M"));
	snprintf(path, sizeof(path), "%s/mark", self->base);
	ASSERT_EQ(0, create_file(path, MARK));
	snprintf(path, sizeof(path), "%s/markdir", self->base);
	ASSERT_EQ(0, mkdir(path, 0755));
	snprintf(path, sizeof(path), "%s/markdir/MARK", self->base);
	ASSERT_EQ(0, create_file(path, MARK));
	snprintf(path, sizeof(path), "%s/P", self->base);
	ASSERT_EQ(0, create_file(path, ""));
	snprintf(path, sizeof(path), "%s/Pdir", self->base);
	ASSERT_EQ(0, mkdir(path, 0755));
}

FIXTURE_TEARDOWN(fs_removal)
{
	if (!self->base[0])
		return;
	/* the loop device goes with the last user of the btrfs */
	if (self->btrfs[0])
		umount2(self->btrfs, MNT_DETACH);
	umount2(self->base, MNT_DETACH);
	rmdir(self->base);
}

/*
 * P is a bind of a binfmt_misc entry with the mark on its root, in a mount
 * namespace of its own. The entry is unregistered, binfmt_misc removes its
 * file with d_invalidate(), and the mark stays with P. Unprivileged users
 * get their own binfmt_misc instance, so this runs in a user namespace.
 */
TEST_F(fs_removal, binfmt_misc_entry_keeps_root_mount)
{
	char bm[96], path[PATH_LEN], p[PATH_LEN], mark[PATH_LEN], buf[32];
	struct bind_child c;

	if (enter_userns())
		SKIP(return, "test requires user namespaces");
	snprintf(bm, sizeof(bm), "%s/bm", self->base);
	ASSERT_EQ(0, mkdir(bm, 0755));
	if (mount("binfmt_misc", bm, "binfmt_misc", 0, NULL))
		SKIP(return, "no binfmt_misc instance in a user namespace: %s",
		     strerror(errno));
	snprintf(path, sizeof(path), "%s/register", bm);
	ASSERT_EQ(0, write_file(path, ":entry:E::fsremoval::/bin/true:"));

	snprintf(path, sizeof(path), "%s/entry", bm);
	snprintf(p, sizeof(p), "%s/P", self->base);
	snprintf(mark, sizeof(mark), "%s/mark", self->base);
	ASSERT_EQ(0, bind_child_start(&c, path, p, mark, p));
	ASSERT_EQ(0, write_file(path, "-1"));
	ASSERT_NE(0, access(path, F_OK));
	ASSERT_EQ(0, bind_child_read(&c, buf, sizeof(buf)));
	EXPECT_STREQ(MARK, buf) {
		TH_LOG("P reads \"%s\" under the mark after the entry went", buf);
	}
}

/* A btrfs on a loop device at base/B, false and the test skipped if not. */
static bool btrfs_up(struct __test_metadata *_metadata, FIXTURE_DATA(fs_removal) *self)
{
	char path[PATH_LEN], cmd[PATH_LEN * 2];
	int ifd, lfd, n, status, err, ret;

	if (access("/dev/loop-control", R_OK | W_OK))
		SKIP(return false, "test requires loop devices");
	snprintf(path, sizeof(path), "%s/image", self->base);
	ifd = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
	EXPECT_GE(ifd, 0);
	if (ifd < 0)
		return false;
	EXPECT_EQ(0, ftruncate(ifd, IMAGE_SIZE)) {
		close(ifd);
		return false;
	}
	snprintf(cmd, sizeof(cmd), "mkfs.btrfs -q -f %s >/dev/null 2>&1", path);
	status = system(cmd);
	if (status) {
		close(ifd);
		/* the shell didn't find it */
		if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
			SKIP(return false, "test requires mkfs.btrfs");
		EXPECT_EQ(0, status) {
			TH_LOG("mkfs.btrfs failed");
		}
		return false;
	}
	lfd = loop_bind(ifd, &n);
	err = errno;
	close(ifd);
	/* LOOP_CTL_GET_FREE named a device that has no node here */
	if (lfd < 0 && (err == ENOENT || err == ENXIO))
		SKIP(return false, "test requires the loop device nodes: %s",
		     strerror(err));
	EXPECT_GE(lfd, 0);
	if (lfd < 0)
		return false;

	snprintf(self->btrfs, sizeof(self->btrfs), "%s/B", self->base);
	EXPECT_EQ(0, mkdir(self->btrfs, 0755));
	snprintf(cmd, sizeof(cmd), "/dev/loop%d", n);
	ret = mount(cmd, self->btrfs, "btrfs", 0, NULL);
	err = errno;
	/* the btrfs holds the device now, if it got mounted */
	close(lfd);
	if (ret) {
		self->btrfs[0] = 0;
		if (err == ENODEV)
			SKIP(return false, "kernel has no btrfs");
		EXPECT_EQ(0, -1) {
			TH_LOG("mounting the image: %s", strerror(err));
		}
		return false;
	}
	return true;
}

static int subvol_ioctl(const char *btrfs, unsigned long cmd, const char *name)
{
	struct btrfs_ioctl_vol_args args = {};
	int fd, ret;

	strncpy(args.name, name, sizeof(args.name) - 1);
	fd = open(btrfs, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ret = ioctl(fd, cmd, &args);
	close(fd);
	return ret;
}

/*
 * Pdir is a bind of an empty subvolume with the mark directory on its root,
 * in a mount namespace of its own. rmdir() of the subvolume deletes it with
 * d_invalidate() from inside ->rmdir() and the mark stays with Pdir.
 */
TEST_F(fs_removal, subvolume_rmdir_keeps_root_mount)
{
	char sv[PATH_LEN], p[PATH_LEN], mark[PATH_LEN], rd[PATH_LEN], buf[32];
	struct bind_child c;

	if (!btrfs_up(_metadata, self))
		return;
	ASSERT_EQ(0, subvol_ioctl(self->btrfs, BTRFS_IOC_SUBVOL_CREATE, "sv"));
	snprintf(sv, sizeof(sv), "%s/sv", self->btrfs);
	snprintf(p, sizeof(p), "%s/Pdir", self->base);
	snprintf(mark, sizeof(mark), "%s/markdir", self->base);
	snprintf(rd, sizeof(rd), "%s/Pdir/MARK", self->base);
	ASSERT_EQ(0, bind_child_start(&c, sv, p, mark, rd));
	ASSERT_EQ(0, rmdir(sv));
	ASSERT_EQ(0, bind_child_read(&c, buf, sizeof(buf)));
	EXPECT_STREQ(MARK, buf) {
		TH_LOG("the mark on Pdir is gone");
	}
}

/*
 * P is a bind of a file in a subvolume with the mark on its root, in a
 * mount namespace of its own. BTRFS_IOC_SNAP_DESTROY of the subvolume
 * d_invalidate()s it and the mark stays with P.
 */
TEST_F(fs_removal, snap_destroy_keeps_root_mount)
{
	char f[PATH_LEN], p[PATH_LEN], mark[PATH_LEN], buf[32];
	struct bind_child c;

	if (!btrfs_up(_metadata, self))
		return;
	ASSERT_EQ(0, subvol_ioctl(self->btrfs, BTRFS_IOC_SUBVOL_CREATE, "sv"));
	snprintf(f, sizeof(f), "%s/sv/f", self->btrfs);
	ASSERT_EQ(0, create_file(f, SECRET));
	snprintf(p, sizeof(p), "%s/P", self->base);
	snprintf(mark, sizeof(mark), "%s/mark", self->base);
	ASSERT_EQ(0, bind_child_start(&c, f, p, mark, p));
	ASSERT_EQ(0, subvol_ioctl(self->btrfs, BTRFS_IOC_SNAP_DESTROY, "sv"));
	ASSERT_EQ(0, bind_child_read(&c, buf, sizeof(buf)));
	EXPECT_STREQ(MARK, buf) {
		TH_LOG("P reads \"%s\" under the mark after the subvolume went", buf);
	}
}

/*
 * A child in its own mount namespace has the mark on sv/e/secret, its cwd on
 * sv/e and the file held open. After BTRFS_IOC_SNAP_DESTROY the mark is gone
 * with the name, and a new lookup of secret from the cwd must not hand out
 * what it covered: btrfs refuses lookups in a deleted subvolume. Nor may a
 * name that is still on disk look free: rename and link onto plain and a
 * create fail the same way, and plain stays listed once.
 */
TEST_F(fs_removal, snap_destroy_cwd_finds_nothing)
{
	char e[PATH_LEN], path[PATH_LEN], mark[PATH_LEN];
	struct { int err[6]; char buf[3][16]; int plain; } r = {};
	int ready[2], go[2], res[2];
	char c = 0;
	pid_t pid;

	if (!btrfs_up(_metadata, self))
		return;
	ASSERT_EQ(0, subvol_ioctl(self->btrfs, BTRFS_IOC_SUBVOL_CREATE, "sv"));
	snprintf(e, sizeof(e), "%s/sv/e", self->btrfs);
	ASSERT_EQ(0, mkdir(e, 0755));
	snprintf(path, sizeof(path), "%s/sv/e/secret", self->btrfs);
	ASSERT_EQ(0, create_file(path, SECRET));
	snprintf(path, sizeof(path), "%s/sv/e/plain", self->btrfs);
	ASSERT_EQ(0, create_file(path, SECRET));
	snprintf(path, sizeof(path), "%s/sv/e/held", self->btrfs);
	ASSERT_EQ(0, create_file(path, SECRET));
	snprintf(path, sizeof(path), "%s/sv/e/secret", self->btrfs);
	snprintf(mark, sizeof(mark), "%s/mark", self->base);

	ASSERT_EQ(0, pipe2(ready, O_CLOEXEC));
	ASSERT_EQ(0, pipe2(go, O_CLOEXEC));
	ASSERT_EQ(0, pipe2(res, O_CLOEXEC));
	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid) {
		struct dirent *de;
		DIR *dir;
		int held, fd;

		/* see the parent go away */
		close(ready[0]);
		close(go[1]);
		close(res[0]);
		if (unshare(CLONE_NEWNS) || mount(mark, path, NULL, MS_BIND, NULL) ||
		    chdir(e))
			_exit(1);
		held = open("held", O_RDONLY | O_CLOEXEC);
		if (held < 0)
			_exit(1);
		r.err[0] = read_word("secret", r.buf[0], sizeof(r.buf[0])) ? errno : 0;
		if (write(ready[1], &c, 1) != 1 || read(go[0], &c, 1) != 1)
			_exit(1);
		r.err[1] = read_word("secret", r.buf[1], sizeof(r.buf[1])) ? errno : 0;
		r.err[2] = read_word("plain", r.buf[2], sizeof(r.buf[2])) ? errno : 0;
		r.err[3] = rename("held", "plain") ? errno : 0;
		r.err[4] = link("held", "plain") ? errno : 0;
		fd = open("new", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
		r.err[5] = fd < 0 ? errno : 0;
		dir = opendir(".");
		while (dir && (de = readdir(dir)))
			r.plain += !strcmp(de->d_name, "plain");
		if (write(res[1], &r, sizeof(r)) != sizeof(r))
			_exit(1);
		_exit(0);
	}
	close(ready[1]);
	close(go[0]);
	close(res[1]);
	ASSERT_EQ(1, read(ready[0], &c, 1));
	EXPECT_EQ(0, subvol_ioctl(self->btrfs, BTRFS_IOC_SNAP_DESTROY, "sv")) {
		TH_LOG("deleting the subvolume: %s", strerror(errno));
	}
	ASSERT_EQ(1, write(go[1], &c, 1));
	ASSERT_EQ((ssize_t)sizeof(r), read(res[0], &r, sizeof(r)));
	waitpid(pid, NULL, 0);

	EXPECT_EQ(0, r.err[0]);
	EXPECT_STREQ(MARK, r.buf[0]);
	EXPECT_EQ(ENOENT, r.err[1]) {
		TH_LOG("secret below the deleted subvolume: %s \"%s\"",
		       r.err[1] ? strerror(r.err[1]) : "opened", r.buf[1]);
	}
	/* nothing covered it, but it is gone just as well */
	EXPECT_EQ(ENOENT, r.err[2]);
	/* and still on disk: not free to rename, link or create over */
	EXPECT_EQ(ENOENT, r.err[3]);
	EXPECT_EQ(ENOENT, r.err[4]);
	EXPECT_EQ(ENOENT, r.err[5]);
	EXPECT_EQ(1, r.plain);
}

TEST_HARNESS_MAIN
