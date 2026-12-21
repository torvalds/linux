// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#include <linux/keyctl.h>
#include <linux/watch_queue.h>

#include "kselftest_harness.h"

/* Seconds a sleeping waiter gets to notice the loss notification. */
#define WAKE_TIMEOUT 10

enum waiter_type {
	WAIT_POLL,
	WAIT_EPOLL,
	WAIT_READ,
};

struct waiter {
	enum waiter_type type;
	int fd;
	pthread_t thread;
	pthread_barrier_t barrier;
	pid_t tid;
	ssize_t ret;
	struct pollfd pfd;
	struct epoll_event ev;
	struct watch_notification n[2];
};

FIXTURE(watch_queue)
{
	int fd_rd;
	int fd_wr;
	int keyring;
};

FIXTURE_SETUP(watch_queue)
{
	int fds[2];
	long ret;

	if (pipe2(fds, O_NOTIFICATION_PIPE | O_CLOEXEC)) {
		ASSERT_EQ(errno, ENOPKG);
		SKIP(return, "CONFIG_WATCH_QUEUE is not enabled");
	}
	self->fd_rd = fds[0];
	self->fd_wr = fds[1];

	/* The smallest queue holds one page of notifications. */
	ASSERT_EQ(ioctl(self->fd_rd, IOC_WATCH_QUEUE_SET_SIZE, 1), 0);

	self->keyring = syscall(__NR_add_key, "keyring", "watch_queue_test",
				NULL, 0, KEY_SPEC_PROCESS_KEYRING);
	if (self->keyring < 0 && errno == ENOSYS)
		SKIP(return, "CONFIG_KEYS is not enabled");
	ASSERT_GT(self->keyring, 0);

	ret = syscall(__NR_keyctl, KEYCTL_WATCH_KEY, self->keyring,
		      self->fd_rd, 0);
	if (ret < 0 && errno == EOPNOTSUPP)
		SKIP(return, "CONFIG_KEY_NOTIFICATIONS is not enabled");
	ASSERT_EQ(ret, 0);
}

FIXTURE_TEARDOWN(watch_queue)
{
	EXPECT_EQ(close(self->fd_rd), 0);
	EXPECT_EQ(close(self->fd_wr), 0);
}

/* Read without waiting, whatever the file flags say. */
static ssize_t read_nowait(int fd, void *buf, size_t len)
{
	struct iovec iov = { .iov_base = buf, .iov_len = len };

	return preadv2(fd, &iov, 1, -1, RWF_NOWAIT);
}

/* Post notifications until one is lost and return the bytes queued. */
static int overflow(struct __test_metadata *_metadata, int keyring, int fd)
{
	int queued = 0, prev;

	do {
		prev = queued;
		ASSERT_EQ(syscall(__NR_keyctl, KEYCTL_CLEAR, keyring), 0);
		ASSERT_EQ(ioctl(fd, FIONREAD, &queued), 0);
	} while (queued > prev);

	return queued;
}

/* Read what is queued, which leaves the loss notification pending. */
static ssize_t drain(int fd, int queued)
{
	ssize_t ret;
	char *buf;

	buf = malloc(queued);
	if (!buf)
		return -1;
	ret = read_nowait(fd, buf, queued);
	free(buf);
	return ret;
}

static bool is_loss(const struct watch_notification *n, ssize_t len)
{
	return len == (ssize_t)sizeof(*n) && n->type == WATCH_TYPE_META &&
	       n->subtype == WATCH_META_LOSS_NOTIFICATION;
}

/* The next read returns the loss notification and nothing else. */
static bool read_loss(int fd)
{
	struct watch_notification n[2];

	return is_loss(n, read_nowait(fd, n, sizeof(n)));
}

static char task_state(struct __test_metadata *_metadata, pid_t tid)
{
	char path[64], buf[128], *p;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
	f = fopen(path, "r");
	ASSERT_TRUE(f != NULL);
	ASSERT_TRUE(fgets(buf, sizeof(buf), f) != NULL);
	fclose(f);

	/* pid (comm) state ... */
	p = strrchr(buf, ')');
	ASSERT_TRUE(p != NULL);
	return p[2];
}

static void *waiter_fn(void *arg)
{
	struct waiter *w = arg;

	w->tid = gettid();
	pthread_barrier_wait(&w->barrier);

	switch (w->type) {
	case WAIT_POLL:
		w->pfd.fd = w->fd;
		w->pfd.events = POLLIN;
		w->ret = poll(&w->pfd, 1, -1);
		break;
	case WAIT_EPOLL:
		w->ret = epoll_wait(w->fd, &w->ev, 1, -1);
		break;
	case WAIT_READ:
		w->ret = read(w->fd, w->n, sizeof(w->n));
		break;
	}
	return NULL;
}

/* Start a waiter and return once it sleeps. */
static void waiter_start(struct __test_metadata *_metadata, struct waiter *w)
{
	ASSERT_EQ(pthread_barrier_init(&w->barrier, NULL, 2), 0);
	ASSERT_EQ(pthread_create(&w->thread, NULL, waiter_fn, w), 0);
	pthread_barrier_wait(&w->barrier);

	while (task_state(_metadata, w->tid) != 'S')
		sched_yield();
}

/* Share one CPU with the waiter. */
static void pin_cpu(struct __test_metadata *_metadata)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(sched_getcpu(), &set);
	ASSERT_EQ(sched_setaffinity(0, sizeof(set), &set), 0);
}

/* A woken waiter on our CPU doesn't get to run while we are realtime. */
static int set_realtime(bool on)
{
	int policy = on ? SCHED_FIFO : SCHED_OTHER;
	struct sched_param param = {
		.sched_priority = sched_get_priority_min(policy),
	};

	return sched_setscheduler(0, policy, &param);
}

/* The read after the one that emptied the queue reports the loss. */
TEST_F(watch_queue, loss_read)
{
	struct watch_notification n;
	int queued;

	queued = overflow(_metadata, self->keyring, self->fd_rd);
	ASSERT_GT(queued, 0);
	ASSERT_EQ(drain(self->fd_rd, queued), queued);

	ASSERT_TRUE(read_loss(self->fd_rd));
	ASSERT_EQ(read_nowait(self->fd_rd, &n, sizeof(n)), -1);
	ASSERT_EQ(errno, EAGAIN);
}

/* An empty queue with a pending loss notification is readable. */
TEST_F(watch_queue, loss_poll)
{
	struct pollfd pfd = { .fd = self->fd_rd, .events = POLLIN };
	struct epoll_event ev = { .events = EPOLLIN };
	int epfd, queued;

	epfd = epoll_create1(EPOLL_CLOEXEC);
	ASSERT_GE(epfd, 0);
	ASSERT_EQ(epoll_ctl(epfd, EPOLL_CTL_ADD, self->fd_rd, &ev), 0);

	queued = overflow(_metadata, self->keyring, self->fd_rd);
	ASSERT_EQ(drain(self->fd_rd, queued), queued);

	ASSERT_EQ(poll(&pfd, 1, 0), 1);
	ASSERT_EQ(pfd.revents, POLLIN);
	ASSERT_EQ(epoll_wait(epfd, &ev, 1, 0), 1);
	ASSERT_EQ(ev.events, EPOLLIN);

	ASSERT_TRUE(read_loss(self->fd_rd));

	ASSERT_EQ(poll(&pfd, 1, 0), 0);
	ASSERT_EQ(epoll_wait(epfd, &ev, 1, 0), 0);
	EXPECT_EQ(close(epfd), 0);
}

/*
 * An edge-triggered waiter that was told about the queued notifications sleeps
 * while they are still queued. It is woken when the loss becomes pending.
 */
TEST_F_TIMEOUT(watch_queue, loss_wakes_epoll_et, WAKE_TIMEOUT)
{
	struct epoll_event ev = { .events = EPOLLIN | EPOLLET };
	struct waiter w = { .type = WAIT_EPOLL };
	int queued;

	w.fd = epoll_create1(EPOLL_CLOEXEC);
	ASSERT_GE(w.fd, 0);
	ASSERT_EQ(epoll_ctl(w.fd, EPOLL_CTL_ADD, self->fd_rd, &ev), 0);

	queued = overflow(_metadata, self->keyring, self->fd_rd);
	ASSERT_EQ(epoll_wait(w.fd, &ev, 1, 0), 1);

	waiter_start(_metadata, &w);
	ASSERT_EQ(drain(self->fd_rd, queued), queued);

	ASSERT_EQ(pthread_join(w.thread, NULL), 0);
	ASSERT_EQ(w.ret, 1);
	ASSERT_EQ(w.ev.events, EPOLLIN);
	ASSERT_TRUE(read_loss(self->fd_rd));
	EXPECT_EQ(close(w.fd), 0);
}

/*
 * A task sleeping in poll() is woken by the first notification. If it only
 * gets to look once the queue has been drained it has to see the loss.
 */
TEST_F_TIMEOUT(watch_queue, loss_wakes_poll, WAKE_TIMEOUT)
{
	struct waiter w = { .type = WAIT_POLL, .fd = self->fd_rd };
	int queued;

	pin_cpu(_metadata);
	waiter_start(_metadata, &w);
	if (set_realtime(true))
		SKIP(return, "Can't keep the waiter off the CPU");

	queued = overflow(_metadata, self->keyring, self->fd_rd);
	ASSERT_EQ(drain(self->fd_rd, queued), queued);
	ASSERT_EQ(set_realtime(false), 0);

	ASSERT_EQ(pthread_join(w.thread, NULL), 0);
	ASSERT_EQ(w.ret, 1);
	ASSERT_EQ(w.pfd.revents, POLLIN);
	ASSERT_TRUE(read_loss(self->fd_rd));
}

/* The same for a task sleeping in read(). */
TEST_F_TIMEOUT(watch_queue, loss_wakes_read, WAKE_TIMEOUT)
{
	struct waiter w = { .type = WAIT_READ, .fd = self->fd_rd };
	int queued;

	pin_cpu(_metadata);
	waiter_start(_metadata, &w);
	if (set_realtime(true))
		SKIP(return, "Can't keep the waiter off the CPU");

	queued = overflow(_metadata, self->keyring, self->fd_rd);
	drain(self->fd_rd, queued);
	ASSERT_EQ(set_realtime(false), 0);

	ASSERT_EQ(pthread_join(w.thread, NULL), 0);
	if (w.ret > 0 && w.n[0].type != WATCH_TYPE_META)
		SKIP(return, "The waiter ran before the queue was drained");
	ASSERT_TRUE(is_loss(w.n, w.ret));
}

TEST_HARNESS_MAIN
