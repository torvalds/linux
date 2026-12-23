// SPDX-License-Identifier: GPL-2.0-only
/*
 *
 * Copyright (C) 2017 Hari Bathini, IBM Corporation
 */

#include "namespaces.h"
#include "event.h"
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <asm/bug.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/zalloc.h>

static const char *perf_ns__names[] = {
	[NET_NS_INDEX]		= "net",
	[UTS_NS_INDEX]		= "uts",
	[IPC_NS_INDEX]		= "ipc",
	[PID_NS_INDEX]		= "pid",
	[USER_NS_INDEX]		= "user",
	[MNT_NS_INDEX]		= "mnt",
	[CGROUP_NS_INDEX]	= "cgroup",
};

const char *perf_ns__name(unsigned int id)
{
	if (id >= ARRAY_SIZE(perf_ns__names))
		return "UNKNOWN";
	return perf_ns__names[id];
}

struct namespaces *namespaces__new(struct perf_record_namespaces *event)
{
	struct namespaces *namespaces;
	u64 link_info_size = ((event ? event->nr_namespaces : NR_NAMESPACES) *
			      sizeof(struct perf_ns_link_info));

	namespaces = zalloc(sizeof(struct namespaces) + link_info_size);
	if (!namespaces)
		return NULL;

	namespaces->end_time = -1;

	if (event)
		memcpy(namespaces->link_info, event->link_info, link_info_size);

	return namespaces;
}

void namespaces__free(struct namespaces *namespaces)
{
	free(namespaces);
}

static DEFINE_MUTEX(host_proc_lock);
static int host_proc_fd __guarded_by(&host_proc_lock) = -1;
static unsigned int host_proc_refcnt __guarded_by(&host_proc_lock);

static int nsinfo__host_proc_get(void)
{
	int ret = 0;

	mutex_lock(&host_proc_lock);
	if (host_proc_refcnt == 0) {
		host_proc_fd = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (host_proc_fd < 0)
			ret = -1;
		else
			host_proc_refcnt = 1;
	} else {
		host_proc_refcnt++;
	}
	mutex_unlock(&host_proc_lock);
	return ret;
}

static void nsinfo__host_proc_put(void)
{
	mutex_lock(&host_proc_lock);
	if (host_proc_refcnt > 0 && --host_proc_refcnt == 0 &&
	    host_proc_fd >= 0) {
		close(host_proc_fd);
		host_proc_fd = -1;
	}
	mutex_unlock(&host_proc_lock);
}

static int nsinfo__proc_open(const char *rel_path, int flags)
{
	char path[64];
	int ret;

	mutex_lock(&host_proc_lock);
	if (host_proc_fd >= 0) {
		ret = openat(host_proc_fd, rel_path, flags);
	} else {
		scnprintf(path, sizeof(path), "/proc/%s", rel_path);
		ret = open(path, flags);
	}
	mutex_unlock(&host_proc_lock);
	return ret;
}

static int nsinfo__proc_stat(const char *rel_path, struct stat *st)
{
	char path[64];
	int ret;

	mutex_lock(&host_proc_lock);
	if (host_proc_fd >= 0) {
		ret = fstatat(host_proc_fd, rel_path, st, 0);
	} else {
		scnprintf(path, sizeof(path), "/proc/%s", rel_path);
		ret = stat(path, st);
	}
	mutex_unlock(&host_proc_lock);
	return ret;
}

ssize_t nsinfo__proc_readlink(const char *rel_path, char *buf, size_t size)
{
	char path[64];
	ssize_t ret;

	mutex_lock(&host_proc_lock);
	if (host_proc_fd >= 0) {
		ret = readlinkat(host_proc_fd, rel_path, buf, size);
	} else {
		scnprintf(path, sizeof(path), "/proc/%s", rel_path);
		ret = readlink(path, buf, size);
	}
	mutex_unlock(&host_proc_lock);
	return ret;
}

static int nsinfo__get_nspid(pid_t *tgid, pid_t *nstgid, bool *in_pidns,
			     const char *rel_path)
{
	FILE *f = NULL;
	char *statln = NULL;
	size_t linesz = 0;
	char *nspid;
	int fd;
	bool got_tgid = false;

	fd = nsinfo__proc_open(rel_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	f = fdopen(fd, "r");
	if (f == NULL) {
		close(fd);
		return -1;
	}

	while (getline(&statln, &linesz, f) != -1) {
		/* Use tgid if CONFIG_PID_NS is not defined. */
		if (strstarts(statln, "Tgid:\t")) {
			*tgid = (pid_t)strtol(strrchr(statln, '\t'), NULL, 10);
			*nstgid = *tgid;
			got_tgid = true;
		}

		if (strstarts(statln, "NStgid:\t")) {
			nspid = strrchr(statln, '\t');
			*nstgid = (pid_t)strtol(nspid, NULL, 10);
			/*
			 * If innermost tgid is not the first, process is in a different
			 * PID namespace.
			 */
			*in_pidns = (statln + sizeof("NStgid:") - 1) != nspid;
			break;
		}
	}

	fclose(f);
	free(statln);
	return got_tgid ? 0 : -1;
}

static int nsinfo__get_task_nspid(const struct nsinfo *nsi,
				  pid_t *tgid, pid_t *nstgid, bool *in_pidns)
{
	char spath[64];

	scnprintf(spath, sizeof(spath), "%d/task/%d/status",
		  nsinfo__pid(nsi), nsinfo__tid(nsi));
	return nsinfo__get_nspid(tgid, nstgid, in_pidns, spath);
}

static struct mutex *nsinfo__lock(const struct nsinfo *nsi)
	__returns_ctx_lock(&RC_CHK_ACCESS(nsi)->lock)
{
	return (struct mutex *)&RC_CHK_ACCESS(nsi)->lock;
}

static void nsinfo__clear_need_setns_locked(struct nsinfo *nsi)
	__must_hold(nsinfo__lock(nsi))
{
	RC_CHK_ACCESS(nsi)->inited = true;
	RC_CHK_ACCESS(nsi)->need_setns = false;
}

static void nsinfo__set_exited_locked(struct nsinfo *nsi)
	__must_hold(nsinfo__lock(nsi))
{
	RC_CHK_ACCESS(nsi)->exited = true;
	nsinfo__clear_need_setns_locked(nsi);
}

static int nsinfo__init_locked(struct nsinfo *nsi)
	__must_hold(nsinfo__lock(nsi))
{
	char newns[64];
	struct stat old_stat;
	struct stat new_stat;
	pid_t tgid = 0, nstgid = 0;
	bool in_pidns = false;

	if (RC_CHK_ACCESS(nsi)->exited)
		return -1;

	RC_CHK_ACCESS(nsi)->inited = true;

	/*
	 * Verify that the thread (pid, tid) still exists in /proc and its Tgid
	 * matches pid (guarding against PID/TID recycling), while resolving the
	 * innermost tgid if the process is in a different PID namespace.
	 */
	if (nsinfo__get_task_nspid(nsi, &tgid, &nstgid, &in_pidns) < 0 ||
	    tgid != nsinfo__pid(nsi)) {
		nsinfo__set_exited_locked(nsi);
		return -1;
	}

	RC_CHK_ACCESS(nsi)->tgid = tgid;
	RC_CHK_ACCESS(nsi)->nstgid = nstgid;
	RC_CHK_ACCESS(nsi)->in_pidns = in_pidns;

	if (nsinfo__proc_stat("self/ns/mnt", &old_stat) < 0)
		return -1;

	scnprintf(newns, sizeof(newns), "%d/task/%d/ns/mnt",
		  nsinfo__pid(nsi), nsinfo__tid(nsi));
	if (nsinfo__proc_stat(newns, &new_stat) < 0) {
		if (errno == ENOENT || errno == ESRCH)
			nsinfo__set_exited_locked(nsi);
		return -1;
	}

	/* Check if the mount namespaces differ, if so then indicate that we
	 * want to switch as part of looking up dso/map data.
	 */
	if (old_stat.st_ino != new_stat.st_ino) {
		RC_CHK_ACCESS(nsi)->need_setns = true;
		RC_CHK_ACCESS(nsi)->mntns_ino = new_stat.st_ino;
	}

	return 0;
}

int nsinfo__init(struct nsinfo *nsi)
{
	int rv;

	if (!nsi)
		return -1;

	mutex_lock(nsinfo__lock(nsi));
	rv = nsinfo__init_locked(nsi);
	mutex_unlock(nsinfo__lock(nsi));
	return rv;
}

static void nsinfo__ensure_init_locked(struct nsinfo *nsi)
	__must_hold(nsinfo__lock(nsi))
{
	if (!RC_CHK_ACCESS(nsi)->inited && !RC_CHK_ACCESS(nsi)->exited)
		nsinfo__init_locked(nsi);
}

static struct nsinfo *nsinfo__alloc(void)
{
	struct nsinfo *res;
	RC_STRUCT(nsinfo) *nsi;

	nsi = calloc(1, sizeof(*nsi));
	if (ADD_RC_CHK(res, nsi)) {
		refcount_set(&nsi->refcnt, 1);
		mutex_init(&nsi->lock);
	}

	return res;
}

struct nsinfo *nsinfo__new_thread(pid_t pid, pid_t tid)
{
	struct nsinfo *nsi;

	if (pid <= 0 || tid <= 0)
		return NULL;

	nsi = nsinfo__alloc();
	if (!nsi)
		return NULL;

	RC_CHK_ACCESS(nsi)->pid = pid;
	RC_CHK_ACCESS(nsi)->tid = tid;
	mutex_lock(nsinfo__lock(nsi));
	RC_CHK_ACCESS(nsi)->tgid = pid;
	RC_CHK_ACCESS(nsi)->nstgid = pid;
	mutex_unlock(nsinfo__lock(nsi));
	return nsi;
}

struct nsinfo *nsinfo__new(pid_t pid)
{
	return nsinfo__new_thread(pid, pid);
}

struct nsinfo *nsinfo__copy(const struct nsinfo *nsi)
{
	struct nsinfo *nnsi;
	pid_t pid, tid, tgid, nstgid;
	ino_t mntns_ino;
	bool inited, exited, need_setns, in_pidns;

	if (nsi == NULL)
		return NULL;

	nnsi = nsinfo__alloc();
	if (!nnsi)
		return NULL;

	mutex_lock(nsinfo__lock(nsi));
	pid = RC_CHK_ACCESS(nsi)->pid;
	tid = RC_CHK_ACCESS(nsi)->tid;
	tgid = RC_CHK_ACCESS(nsi)->tgid;
	nstgid = RC_CHK_ACCESS(nsi)->nstgid;
	mntns_ino = RC_CHK_ACCESS(nsi)->mntns_ino;
	inited = RC_CHK_ACCESS(nsi)->inited;
	exited = RC_CHK_ACCESS(nsi)->exited;
	need_setns = RC_CHK_ACCESS(nsi)->need_setns;
	in_pidns = RC_CHK_ACCESS(nsi)->in_pidns;
	mutex_unlock(nsinfo__lock(nsi));

	RC_CHK_ACCESS(nnsi)->pid = pid;
	RC_CHK_ACCESS(nnsi)->tid = tid;
	mutex_lock(nsinfo__lock(nnsi));
	RC_CHK_ACCESS(nnsi)->tgid = tgid;
	RC_CHK_ACCESS(nnsi)->nstgid = nstgid;
	RC_CHK_ACCESS(nnsi)->mntns_ino = mntns_ino;
	RC_CHK_ACCESS(nnsi)->inited = inited;
	RC_CHK_ACCESS(nnsi)->exited = exited;
	RC_CHK_ACCESS(nnsi)->need_setns = need_setns;
	RC_CHK_ACCESS(nnsi)->in_pidns = in_pidns;
	mutex_unlock(nsinfo__lock(nnsi));

	return nnsi;
}

static refcount_t *nsinfo__refcnt(struct nsinfo *nsi)
{
	return &RC_CHK_ACCESS(nsi)->refcnt;
}

static void nsinfo__delete(struct nsinfo *nsi)
{
	if (nsi) {
		WARN_ONCE(refcount_read(nsinfo__refcnt(nsi)) != 0, "nsinfo refcnt unbalanced\n");
		mutex_destroy(&RC_CHK_ACCESS(nsi)->lock);
		RC_CHK_FREE(nsi);
	}
}

struct nsinfo *nsinfo__get(struct nsinfo *nsi)
{
	struct nsinfo *result;

	if (RC_CHK_GET(result, nsi))
		refcount_inc(nsinfo__refcnt(nsi));

	return result;
}

void nsinfo__put(struct nsinfo *nsi)
{
	if (nsi && refcount_dec_and_test(nsinfo__refcnt(nsi)))
		nsinfo__delete(nsi);
	else
		RC_CHK_PUT(nsi);
}

bool nsinfo__inited(const struct nsinfo *nsi)
{
	bool ret;

	if (!nsi)
		return false;

	mutex_lock(nsinfo__lock(nsi));
	ret = RC_CHK_ACCESS(nsi)->inited;
	mutex_unlock(nsinfo__lock(nsi));
	return ret;
}

bool nsinfo__exited(const struct nsinfo *nsi)
{
	bool ret;

	if (!nsi)
		return false;

	mutex_lock(nsinfo__lock(nsi));
	ret = RC_CHK_ACCESS(nsi)->exited;
	mutex_unlock(nsinfo__lock(nsi));
	return ret;
}

ino_t nsinfo__mntns_ino(const struct nsinfo *nsi)
{
	ino_t ret;

	if (!nsi)
		return 0;

	mutex_lock(nsinfo__lock(nsi));
	nsinfo__ensure_init_locked((struct nsinfo *)nsi);
	ret = RC_CHK_ACCESS(nsi)->mntns_ino;
	mutex_unlock(nsinfo__lock(nsi));
	return ret;
}

bool nsinfo__need_setns(const struct nsinfo *nsi)
{
	bool ret;

	if (!nsi)
		return false;

	mutex_lock(nsinfo__lock(nsi));
	nsinfo__ensure_init_locked((struct nsinfo *)nsi);
	ret = !RC_CHK_ACCESS(nsi)->exited && RC_CHK_ACCESS(nsi)->need_setns;
	mutex_unlock(nsinfo__lock(nsi));
	return ret;
}

void nsinfo__clear_need_setns(struct nsinfo *nsi)
{
	if (!nsi)
		return;

	mutex_lock(nsinfo__lock(nsi));
	nsinfo__clear_need_setns_locked(nsi);
	mutex_unlock(nsinfo__lock(nsi));
}

void nsinfo__set_exited(struct nsinfo *nsi)
{
	if (!nsi)
		return;

	mutex_lock(nsinfo__lock(nsi));
	nsinfo__set_exited_locked(nsi);
	mutex_unlock(nsinfo__lock(nsi));
}

bool nsinfo__check_proc(struct nsinfo *nsi)
{
	pid_t tgid = 0, nstgid = 0;
	bool in_pidns = false;
	bool exited;

	if (!nsi)
		return false;

	mutex_lock(nsinfo__lock(nsi));
	exited = RC_CHK_ACCESS(nsi)->exited;
	mutex_unlock(nsinfo__lock(nsi));
	if (exited)
		return false;

	if (nsinfo__get_task_nspid(nsi, &tgid, &nstgid, &in_pidns) < 0 ||
	    tgid != nsinfo__pid(nsi)) {
		nsinfo__set_exited(nsi);
		return false;
	}

	return true;
}

pid_t nsinfo__tgid(const struct nsinfo *nsi)
{
	pid_t ret;

	mutex_lock(nsinfo__lock(nsi));
	nsinfo__ensure_init_locked((struct nsinfo *)nsi);
	ret = RC_CHK_ACCESS(nsi)->tgid;
	mutex_unlock(nsinfo__lock(nsi));
	return ret;
}

pid_t nsinfo__nstgid(const struct nsinfo *nsi)
{
	pid_t ret;

	mutex_lock(nsinfo__lock(nsi));
	nsinfo__ensure_init_locked((struct nsinfo *)nsi);
	ret = RC_CHK_ACCESS(nsi)->nstgid;
	mutex_unlock(nsinfo__lock(nsi));
	return ret;
}

pid_t nsinfo__pid(const struct nsinfo  *nsi)
{
	return RC_CHK_ACCESS(nsi)->pid;
}

pid_t nsinfo__tid(const struct nsinfo  *nsi)
{
	return RC_CHK_ACCESS(nsi)->tid;
}

bool nsinfo__in_pidns(const struct nsinfo *nsi)
{
	bool ret;

	mutex_lock(nsinfo__lock(nsi));
	nsinfo__ensure_init_locked((struct nsinfo *)nsi);
	ret = RC_CHK_ACCESS(nsi)->in_pidns;
	mutex_unlock(nsinfo__lock(nsi));
	return ret;
}

void nsinfo__set_in_pidns(struct nsinfo *nsi)
{
	mutex_lock(nsinfo__lock(nsi));
	RC_CHK_ACCESS(nsi)->in_pidns = true;
	mutex_unlock(nsinfo__lock(nsi));
}

void nsinfo__mountns_enter(struct nsinfo *nsi,
				  struct nscookie *nc)
{
	char curpath[PATH_MAX];
	char mntns_path[64];
	ino_t mntns_ino = 0;
	bool need_setns = false;
	struct stat st;
	int oldns = -1;
	int newns = -1;
	char *oldcwd = NULL;

	if (nc == NULL)
		return;

	nc->oldns = -1;
	nc->newns = -1;
	nc->oldcwd = NULL;

	if (!nsi)
		return;

	mutex_lock(nsinfo__lock(nsi));
	nsinfo__ensure_init_locked(nsi);
	if (!RC_CHK_ACCESS(nsi)->exited && RC_CHK_ACCESS(nsi)->need_setns) {
		need_setns = true;
		mntns_ino = RC_CHK_ACCESS(nsi)->mntns_ino;
	}
	mutex_unlock(nsinfo__lock(nsi));

	if (!need_setns)
		return;

	if (!nsinfo__check_proc(nsi))
		return;

	if (!getcwd(curpath, sizeof(curpath)))
		return;

	oldcwd = strdup(curpath);
	if (!oldcwd)
		return;

	/* Pin host /proc before entering any target mount namespace. */
	if (nsinfo__host_proc_get() < 0) {
		free(oldcwd);
		return;
	}

	oldns = nsinfo__proc_open("self/ns/mnt", O_RDONLY | O_CLOEXEC);
	if (oldns < 0)
		goto errout;

	scnprintf(mntns_path, sizeof(mntns_path), "%d/task/%d/ns/mnt",
		  nsinfo__pid(nsi), nsinfo__tid(nsi));
	newns = nsinfo__proc_open(mntns_path, O_RDONLY | O_CLOEXEC);
	if (newns < 0)
		goto errout;

	if (fstat(newns, &st) < 0 || st.st_ino != mntns_ino) {
		nsinfo__clear_need_setns(nsi);
		goto errout;
	}

	if (setns(newns, CLONE_NEWNS) < 0)
		goto errout;

	nc->oldcwd = oldcwd;
	nc->oldns = oldns;
	nc->newns = newns;
	return;

errout:
	nsinfo__host_proc_put();
	free(oldcwd);
	if (oldns > -1)
		close(oldns);
	if (newns > -1)
		close(newns);
}

void nsinfo__mountns_exit(struct nscookie *nc)
{
	if (nc == NULL || !nc->oldcwd)
		return;

	if (nc->oldns > -1) {
		setns(nc->oldns, CLONE_NEWNS);
		close(nc->oldns);
		nc->oldns = -1;
	}

	if (nc->newns > -1) {
		close(nc->newns);
		nc->newns = -1;
	}

	if (nc->oldcwd) {
		WARN_ON_ONCE(chdir(nc->oldcwd));
		zfree(&nc->oldcwd);
	}
	nsinfo__host_proc_put();
}

char *nsinfo__realpath(const char *path, struct nsinfo *nsi)
{
	char *rpath;
	struct nscookie nsc;

	nsinfo__mountns_enter(nsi, &nsc);
	rpath = realpath(path, NULL);
	nsinfo__mountns_exit(&nsc);

	return rpath;
}

int nsinfo__stat(const char *filename, struct stat *st, struct nsinfo *nsi)
{
	int ret;
	struct nscookie nsc;

	nsinfo__mountns_enter(nsi, &nsc);
	ret = stat(filename, st);
	nsinfo__mountns_exit(&nsc);

	return ret;
}

bool nsinfo__is_in_root_namespace(void)
{
	pid_t tgid = 0, nstgid = 0;
	bool in_pidns = false;

	nsinfo__get_nspid(&tgid, &nstgid, &in_pidns, "self/status");
	return !in_pidns;
}
