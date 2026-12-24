// SPDX-License-Identifier: LGPL-2.1
/*
 * The upper bound of the concurrency IDs while the thread count changes.
 *
 * A process grows to more threads than it has CPUs, then shrinks back to
 * one thread. After each step every thread visits every allowed CPU and
 * reads its mm_cid there. The largest value must stay below the number of
 * possible CPUs. That is the upper bound of an mm_cid, and it sizes the
 * per-CID data of user space.
 *
 * The kernel also aims at compact IDs. Its target is max_cids:
 *
 *     opt_cids = min(threads, allowed CPUs)
 *     max_cids = min(opt_cids + opt_cids / 4, possible CPUs)
 *
 * The slack above opt_cids gives the switch between the two ownership
 * modes some hysteresis. Threads that come and go near the limit then do
 * not cause a costly mode switch each time.
 *
 * The test prints the steps where the largest mm_cid reaches max_cids,
 * or reaches min(threads, allowed CPUs). These notes do not make it fail.
 *
 * The steps cross both ownership modes of the kernel. The tasks own the
 * IDs at first. The CPUs own them once there are more threads than
 * max_cids. The tasks own them again once the thread count drops below a
 * threshold.
 *
 * The number of IDs follows the union of the allowed CPUs of the threads,
 * which only grows. The affinity is therefore narrowed before the fork(2)
 * that creates the process under test.
 *
 * The widening case starts three threads on two CPUs, so the CPUs own the
 * IDs. The threads are then allowed on all CPUs. The kernel aims at giving
 * the IDs back to the tasks, so that three threads read an mm_cid below 3.
 * That is a target too: the case prints when it is missed.
 *
 * The io_uring case runs three threads and an io_uring SQPOLL thread in a
 * cpuset of two CPUs. The SQPOLL thread is a user worker (PF_USER_WORKER).
 * It never returns to user space and reads no mm_cid. It allows itself
 * all online CPUs, and these must not widen the allowed CPUs of the mm.
 * The CPUs then keep owning the IDs, and the three threads read an mm_cid
 * below 2. That is a target as well. The case needs root and the
 * cgroup v2 cpuset controller.
 *
 * The join case starts three threads in a cpuset of two CPUs, so the CPUs
 * own the IDs. The main thread then creates a task with
 * clone3(CLONE_VM | CLONE_VFORK | CLONE_INTO_CGROUP), into a cpuset of
 * all CPUs. The kernel gives the new task all CPUs before it joins the mm
 * in sched_mm_cid_fork(). So the join widens the allowed CPUs of the mm.
 * The new task exits at once. The three threads then move to the cpuset
 * of all CPUs. This adds no CPU to the mm: the join already added them.
 * The kernel aims at giving the IDs back to the tasks, as in the widening
 * case. The case prints when an mm_cid is not below 3. The case needs
 * root and the cgroup v2 cpuset controller.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "rseq.h"
#include "kselftest.h"

#define MAX_THREADS	1024
#define MAX_STEPS	64
#define WIDEN_THREADS	3
#define WIDEN_MIN_CPUS	8
#define WIDEN_SETTLE_US	20000
#define URING_CPUS	2
#define CHILD_SKIP	32

#ifndef __NR_clone3
#define __NR_clone3	435
#endif
#ifndef CLONE_INTO_CGROUP
#define CLONE_INTO_CGROUP	0x200000000ULL
#endif

/* struct clone_args of <linux/sched.h>, up to its cgroup field. */
struct clone_args_v2 {
	unsigned long long flags;
	unsigned long long pidfd;
	unsigned long long child_tid;
	unsigned long long parent_tid;
	unsigned long long exit_signal;
	unsigned long long stack;
	unsigned long long stack_size;
	unsigned long long tls;
	unsigned long long set_tid;
	unsigned long long set_tid_size;
	unsigned long long cgroup;
};
_Static_assert(sizeof(struct clone_args_v2) == 88, "struct clone_args");

/*
 * struct io_uring_params of <linux/io_uring.h>. The tools/include of
 * these tests hides the uapi stddef.h that this header needs.
 */
#define IORING_SETUP_SQPOLL	(1U << 1)
struct uring_params {
	unsigned int	sq_entries;
	unsigned int	cq_entries;
	unsigned int	flags;
	unsigned int	sq_thread_cpu;
	unsigned int	sq_thread_idle;
	unsigned int	features;
	unsigned int	wq_fd;
	unsigned int	resv[3];
	unsigned int	sq_off[8];
	unsigned long long sq_user_addr;
	unsigned int	cq_off[8];
	unsigned long long cq_user_addr;
};
_Static_assert(sizeof(struct uring_params) == 120, "struct io_uring_params");

/*
 * Exit status of the process under test: a mask of the bound and of the
 * targets exceeded.
 */
#define OVER_POSSIBLE	1
#define OVER_MAX_CIDS	2
#define OVER_STRICT	4
#define CHILD_ERROR	64

struct worker {
	pthread_t	thread;
	int		stop;
	unsigned int	ack;
	unsigned int	max_cid;
	int		max_cpu;
};

static struct worker workers[MAX_THREADS];
static unsigned int epoch;
static cpu_set_t allowed;
static cpu_set_t all_cpus;
static int nr_allowed;
static int nr_possible;

/* Visit each allowed CPU and record the largest mm_cid read there. */
static void tour(struct worker *w)
{
	cpu_set_t one;
	int cpu;

	w->max_cid = 0;
	w->max_cpu = -1;
	for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
		unsigned int cid;

		if (!CPU_ISSET(cpu, &allowed))
			continue;
		CPU_ZERO(&one);
		CPU_SET(cpu, &one);
		if (sched_setaffinity(0, sizeof(one), &one))
			continue;
		cid = rseq_current_mm_cid();
		if (cid >= w->max_cid) {
			w->max_cid = cid;
			w->max_cpu = cpu;
		}
	}
	if (sched_setaffinity(0, sizeof(allowed), &allowed)) {
		fprintf(stderr, "sched_setaffinity: %s\n", strerror(errno));
		abort();
	}
}

static void *worker_fn(void *arg)
{
	struct worker *w = arg;
	unsigned int seen = RSEQ_READ_ONCE(w->ack);

	if (rseq_register_current_thread())
		abort();
	while (!RSEQ_READ_ONCE(w->stop)) {
		/* Read allowed after the epoch that publishes it. */
		unsigned int e = rseq_smp_load_acquire(&epoch);

		if (e == seen) {
			usleep(200);
			continue;
		}
		tour(w);
		seen = e;
		/* Publish max_cid and max_cpu to measure(). */
		rseq_smp_store_release(&w->ack, e);
	}
	rseq_unregister_current_thread();
	return NULL;
}

/* Run one tour on every thread. Return the largest mm_cid, and its CPU. */
static unsigned int measure(int nr_workers, int *cpu)
{
	unsigned int e = RSEQ_READ_ONCE(epoch) + 1;
	unsigned int max_cid;
	struct worker self;
	int i;

	/* Publish allowed to the workers with the new epoch. */
	rseq_smp_store_release(&epoch, e);
	tour(&self);
	max_cid = self.max_cid;
	*cpu = self.max_cpu;
	for (i = 0; i < nr_workers; i++) {
		while (rseq_smp_load_acquire(&workers[i].ack) != e)
			usleep(200);
		if (workers[i].max_cid > max_cid) {
			max_cid = workers[i].max_cid;
			*cpu = workers[i].max_cpu;
		}
	}
	return max_cid;
}

/*
 * Create or join threads to reach @target. Return 0, or the error number
 * after reporting it.
 */
static int set_workers(int *nr_workers, int target)
{
	int err;

	while (*nr_workers < target) {
		struct worker *w = &workers[*nr_workers];

		w->stop = 0;
		w->ack = RSEQ_READ_ONCE(epoch);
		err = pthread_create(&w->thread, NULL, worker_fn, w);
		if (err) {
			fprintf(stderr, "pthread_create: %s\n", strerror(err));
			return err;
		}
		(*nr_workers)++;
	}
	while (*nr_workers > target) {
		struct worker *w = &workers[*nr_workers - 1];

		RSEQ_WRITE_ONCE(w->stop, 1);
		err = pthread_join(w->thread, NULL);
		if (err) {
			fprintf(stderr, "pthread_join: %s\n", strerror(err));
			return err;
		}
		(*nr_workers)--;
	}
	return 0;
}

static unsigned int min_u(unsigned int a, unsigned int b)
{
	return a < b ? a : b;
}

/* The process under test. Return a mask of the OVER_* values. */
static int run_child(const int *steps, int nr_steps)
{
	int nr_workers = 0, ret = 0, i;

	if (sched_getaffinity(0, sizeof(allowed), &allowed))
		return CHILD_ERROR;
	nr_allowed = CPU_COUNT(&allowed);

	for (i = 0; i < nr_steps; i++) {
		unsigned int threads = steps[i], opt, max_cids, strict, cid;
		int cpu, over = 0, err;

		err = set_workers(&nr_workers, threads - 1);
		if (err) {
			ret |= CHILD_ERROR;
			break;
		}
		/* The first tour lets every thread schedule on every CPU. */
		measure(nr_workers, &cpu);
		cid = measure(nr_workers, &cpu);

		opt = min_u(threads, nr_allowed);
		strict = opt;
		max_cids = min_u(opt + opt / 4, nr_possible);
		if (cid >= (unsigned int)nr_possible)
			over |= OVER_POSSIBLE;
		if (cid >= max_cids)
			over |= OVER_MAX_CIDS;
		if (cid >= strict)
			over |= OVER_STRICT;
		ksft_print_msg(
			"%4u threads on %d CPUs: largest mm_cid %u on CPU %d, max_cids %u, min(threads, CPUs) %u%s%s%s\n",
			       threads, nr_allowed, cid, cpu, max_cids, strict,
			       over & OVER_STRICT ? ", reaches min(threads, CPUs)" : "",
			       over & OVER_MAX_CIDS ? ", reaches max_cids" : "",
			       over & OVER_POSSIBLE ? ", at or above the possible CPUs" : "");
		ret |= over;
	}
	if (set_workers(&nr_workers, 0))
		ret |= CHILD_ERROR;
	return ret;
}

/*
 * The process under test of the widening case. It starts on two CPUs.
 * Return a mask of the OVER_* values.
 */
static int run_child_widen(void)
{
	int nr_workers = 0, ret = 0, cpu, err;
	unsigned int cid;

	if (sched_getaffinity(0, sizeof(allowed), &allowed))
		return CHILD_ERROR;
	nr_allowed = CPU_COUNT(&allowed);

	err = set_workers(&nr_workers, WIDEN_THREADS - 1);
	if (err)
		return CHILD_ERROR;
	measure(nr_workers, &cpu);
	cid = measure(nr_workers, &cpu);
	ksft_print_msg("%4d threads on %d CPUs: largest mm_cid %u on CPU %d\n",
		       WIDEN_THREADS, nr_allowed, cid, cpu);

	/* Each thread widens its own affinity at the end of its next tour. */
	allowed = all_cpus;
	nr_allowed = CPU_COUNT(&allowed);
	if (sched_setaffinity(0, sizeof(allowed), &allowed))
		ret |= CHILD_ERROR;
	measure(nr_workers, &cpu);
	/* The kernel changes the owners of the IDs from a work item. */
	usleep(WIDEN_SETTLE_US);
	measure(nr_workers, &cpu);
	cid = measure(nr_workers, &cpu);
	if (cid >= (unsigned int)nr_possible)
		ret |= OVER_POSSIBLE;
	if (cid >= WIDEN_THREADS)
		ret |= OVER_STRICT;
	ksft_print_msg("%4d threads widened to %d CPUs: largest mm_cid %u on CPU %d%s\n",
		       WIDEN_THREADS, nr_allowed, cid, cpu,
		       ret & OVER_STRICT ? ", above the thread count target" : "");
	if (set_workers(&nr_workers, 0))
		ret |= CHILD_ERROR;
	return ret;
}

/*
 * The process under test of the io_uring case. It starts on two CPUs.
 * Return a mask of the OVER_* values, or CHILD_SKIP without io_uring.
 */
static int run_child_uring(void)
{
	struct uring_params params;
	int nr_workers = 0, ret = 0, cpu, fd;
	unsigned int cid;

	if (sched_getaffinity(0, sizeof(allowed), &allowed))
		return CHILD_ERROR;
	nr_allowed = CPU_COUNT(&allowed);

	/*
	 * Create the ring before tour() calls sched_setaffinity(). The SQPOLL
	 * thread inherits the mask which sched_setaffinity() requested, and
	 * its set_cpus_allowed_ptr() stays within it. It would then stay on
	 * the two CPUs and not widen the mm.
	 */
	memset(&params, 0, sizeof(params));
	params.flags = IORING_SETUP_SQPOLL;
	params.sq_thread_idle = 1000;
	fd = syscall(__NR_io_uring_setup, 4, &params);
	if (fd < 0) {
		ksft_print_msg("io_uring_setup: %s\n", strerror(errno));
		return CHILD_SKIP;
	}
	if (set_workers(&nr_workers, WIDEN_THREADS - 1)) {
		ret = CHILD_ERROR;
		goto out;
	}
	measure(nr_workers, &cpu);
	/* The kernel changes the owners of the IDs from a work item. */
	usleep(WIDEN_SETTLE_US);
	measure(nr_workers, &cpu);
	cid = measure(nr_workers, &cpu);
	if (cid >= (unsigned int)nr_possible)
		ret |= OVER_POSSIBLE;
	if (cid >= URING_CPUS)
		ret |= OVER_STRICT;
	ksft_print_msg("%4d threads on %d CPUs and SQPOLL: largest mm_cid %u on CPU %d%s\n",
		       WIDEN_THREADS, nr_allowed, cid, cpu,
		       ret & OVER_STRICT ? ", above the CPU count target" : "");
out:
	if (set_workers(&nr_workers, 0))
		ret |= CHILD_ERROR;
	close(fd);
	return ret;
}

static int write_file_at(int dirfd, const char *name, const char *val);

/*
 * Create a task that shares the mm, in the cgroup of the directory
 * @cgfd, and wait until it exits. The task runs on the stack of the
 * caller, as after vfork(2), so it exits at once without a function
 * call. Return its pid, or -errno.
 */
static long clone_vm_into_cgroup(int cgfd)
{
	struct clone_args_v2 args = {
		.flags		= CLONE_VM | CLONE_VFORK | CLONE_INTO_CGROUP,
		.exit_signal	= SIGCHLD,
		.cgroup		= cgfd,
	};
#if defined(__x86_64__)
	long ret;

	asm volatile ("syscall\n\t"
		      "test %%rax, %%rax\n\t"
		      "jnz 1f\n\t"
		      "mov %[nr_exit], %%eax\n\t"
		      "xor %%edi, %%edi\n\t"
		      "syscall\n\t"
		      "1:"
		      : "=a" (ret)
		      : "0" ((long)__NR_clone3), "D" (&args), "S" (sizeof(args)),
			[nr_exit] "i" (__NR_exit)
		      : "rcx", "r11", "memory");
	return ret;
#elif defined(__aarch64__)
	register long x0 asm("x0") = (long)&args;
	register long x1 asm("x1") = sizeof(args);
	register long x8 asm("x8") = __NR_clone3;

	asm volatile ("svc #0\n\t"
		      "cbnz x0, 1f\n\t"
		      "mov x8, %[nr_exit]\n\t"
		      "svc #0\n\t"
		      "1:"
		      : "+r" (x0), "+r" (x8)
		      : "r" (x1), [nr_exit] "i" (__NR_exit)
		      : "memory");
	return x0;
#else
	(void)args;
	return -EOPNOTSUPP;
#endif
}

/*
 * The process under test of the join case. It starts on two CPUs, in
 * a cpuset. @widefd is the directory of a cgroup of all CPUs. Return a
 * mask of the OVER_* values, or CHILD_SKIP without clone3().
 */
static int run_child_join(int widefd)
{
	int nr_workers = 0, ret = 0, cpu, status;
	unsigned int cid;
	long pid;

	if (sched_getaffinity(0, sizeof(allowed), &allowed))
		return CHILD_ERROR;
	nr_allowed = CPU_COUNT(&allowed);

	if (set_workers(&nr_workers, WIDEN_THREADS - 1))
		return CHILD_ERROR;
	measure(nr_workers, &cpu);
	cid = measure(nr_workers, &cpu);
	ksft_print_msg("%4d threads on %d CPUs: largest mm_cid %u on CPU %d\n",
		       WIDEN_THREADS, nr_allowed, cid, cpu);

	/*
	 * The new task inherits the affinity which tour() requested last:
	 * the two CPUs. The kernel would intersect it with the wide cpuset,
	 * and the new task would not widen the mm. So request all CPUs. The
	 * cpuset still keeps this thread on the two CPUs.
	 */
	if (sched_setaffinity(0, sizeof(all_cpus), &all_cpus)) {
		ret = CHILD_ERROR;
		goto out;
	}
	pid = clone_vm_into_cgroup(widefd);
	if (pid < 0) {
		ksft_print_msg("clone3: %s\n", strerror(-pid));
		ret = CHILD_SKIP;
		goto out;
	}
	if (waitpid(pid, &status, 0) != pid) {
		ret = CHILD_ERROR;
		goto out;
	}

	/* Move the process into the wide cgroup of the new task. */
	if (write_file_at(widefd, "cgroup.procs", "0")) {
		ret = CHILD_ERROR;
		goto out;
	}
	allowed = all_cpus;
	nr_allowed = CPU_COUNT(&allowed);
	measure(nr_workers, &cpu);
	cid = measure(nr_workers, &cpu);
	if (cid >= (unsigned int)nr_possible)
		ret |= OVER_POSSIBLE;
	if (cid >= WIDEN_THREADS)
		ret |= OVER_STRICT;
	ksft_print_msg("%4d threads after a join on %d CPUs: largest mm_cid %u on CPU %d%s\n",
		       WIDEN_THREADS, nr_allowed, cid, cpu,
		       ret & OVER_STRICT ? ", above the thread count target" : "");
out:
	if (set_workers(&nr_workers, 0))
		ret |= CHILD_ERROR;
	return ret;
}

/* Keep the first @nr CPUs of @src in @dst. */
static int narrow_cpus(cpu_set_t *dst, const cpu_set_t *src, int nr)
{
	int cpu, taken = 0;

	CPU_ZERO(dst);
	for (cpu = 0; cpu < CPU_SETSIZE && taken < nr; cpu++) {
		if (!CPU_ISSET(cpu, src))
			continue;
		CPU_SET(cpu, dst);
		taken++;
	}
	return taken;
}

static int read_nr_possible(void)
{
	int first, last, total = 0;
	char sep;
	FILE *f;

	f = fopen("/sys/devices/system/cpu/possible", "r");
	if (!f)
		return -1;
	/* A list of ranges: "0-63" or "0,2-5". */
	while (fscanf(f, "%d", &first) == 1) {
		last = first;
		sep = '\n';
		if (fscanf(f, "%c", &sep) == 1 && sep == '-') {
			if (fscanf(f, "%d", &last) != 1)
				break;
			if (fscanf(f, "%c", &sep) != 1)
				sep = '\n';
		}
		total += last - first + 1;
		if (sep != ',')
			break;
	}
	fclose(f);
	return total;
}

/* Thread counts from 1 up to twice the CPUs plus two, and back to 1. */
static int make_steps(int *steps, int cpus)
{
	int top = 2 * cpus + 2, stride = 1, n = 0, t;

	if (top > MAX_THREADS)
		top = MAX_THREADS;
	/* Every count on a small set of CPUs, a fraction on a large one. */
	while (2 * (top / stride) + 1 > MAX_STEPS)
		stride++;
	for (t = 1; t < top; t += stride)
		steps[n++] = t;
	steps[n++] = top;
	for (t = top - stride; t > 1; t -= stride)
		steps[n++] = t;
	steps[n++] = 1;
	return n;
}

static void test_ramp(const cpu_set_t *all, int cpus, const char *name)
{
	int steps[MAX_STEPS + 2], nr_steps, status = 0;
	cpu_set_t narrow;
	pid_t child;

	if (narrow_cpus(&narrow, all, cpus) < cpus) {
		ksft_test_result_skip("%s: below the possible CPUs\n", name);
		return;
	}
	nr_steps = make_steps(steps, cpus);

	/* Narrowed before the fork(2): the union of allowed CPUs only grows. */
	if (sched_setaffinity(0, sizeof(narrow), &narrow))
		ksft_exit_fail_msg("sched_setaffinity: %s\n", strerror(errno));
	child = fork();
	if (!child)
		_exit(run_child(steps, nr_steps));
	if (child < 0)
		ksft_exit_fail_msg("fork: %s\n", strerror(errno));
	if (sched_setaffinity(0, sizeof(*all), all))
		ksft_exit_fail_msg("sched_setaffinity: %s\n", strerror(errno));
	if (waitpid(child, &status, 0) != child)
		ksft_exit_fail_msg("waitpid: %s\n", strerror(errno));
	if (!WIFEXITED(status) || (WEXITSTATUS(status) & CHILD_ERROR))
		ksft_exit_fail_msg("the process under test failed to run\n");

	status = WEXITSTATUS(status);
	/* The targets are reported. Only the bound decides the result. */
	if (status & OVER_MAX_CIDS)
		ksft_print_msg("%s: some steps reach max_cids\n", name);
	if (status & OVER_STRICT)
		ksft_print_msg("%s: some steps reach min(threads, CPUs)\n", name);
	ksft_test_result(!(status & OVER_POSSIBLE),
			 "%s: below the possible CPUs\n", name);
}

static void test_widen(const cpu_set_t *all)
{
	const char *name = "widened from 2 CPUs: below the possible CPUs";
	cpu_set_t narrow;
	int status = 0;
	pid_t child;

	/* With fewer CPUs the kernel keeps the CPUs as owners of the IDs. */
	if (CPU_COUNT(all) < WIDEN_MIN_CPUS || nr_possible < WIDEN_MIN_CPUS) {
		ksft_test_result_skip("%s: fewer than %d CPUs\n", name, WIDEN_MIN_CPUS);
		return;
	}
	narrow_cpus(&narrow, all, 2);
	all_cpus = *all;
	if (sched_setaffinity(0, sizeof(narrow), &narrow))
		ksft_exit_fail_msg("sched_setaffinity: %s\n", strerror(errno));
	child = fork();
	if (!child)
		_exit(run_child_widen());
	if (child < 0)
		ksft_exit_fail_msg("fork: %s\n", strerror(errno));
	if (sched_setaffinity(0, sizeof(*all), all))
		ksft_exit_fail_msg("sched_setaffinity: %s\n", strerror(errno));
	if (waitpid(child, &status, 0) != child)
		ksft_exit_fail_msg("waitpid: %s\n", strerror(errno));
	if (!WIFEXITED(status) || (WEXITSTATUS(status) & CHILD_ERROR))
		ksft_exit_fail_msg("the process under test failed to run\n");
	/* The thread count is a target. Only the bound decides the result. */
	if (WEXITSTATUS(status) & OVER_STRICT)
		ksft_print_msg("widened from 2 CPUs: above the thread count target\n");
	ksft_test_result(!(WEXITSTATUS(status) & OVER_POSSIBLE), "%s\n", name);
}

/* Write @val to the file @name of the directory @dir. Return 0 or -1. */
static int write_file(const char *dir, const char *name, const char *val)
{
	char path[PATH_MAX];
	ssize_t len = strlen(val);
	int fd, ret = 0;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	if (write(fd, val, len) != len)
		ret = -1;
	close(fd);
	return ret;
}

/* Write @val to the file @name of the directory fd @dirfd. Return 0 or -1. */
static int write_file_at(int dirfd, const char *name, const char *val)
{
	ssize_t len = strlen(val);
	int fd, ret = 0;

	fd = openat(dirfd, name, O_WRONLY);
	if (fd < 0)
		return -1;
	if (write(fd, val, len) != len)
		ret = -1;
	close(fd);
	return ret;
}

/* Read the file @name of @dir into @buf. Return 0 or -1. */
static int read_file(const char *dir, const char *name, char *buf, size_t size)
{
	char path[PATH_MAX];
	ssize_t len;
	int fd;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	len = read(fd, buf, size - 1);
	close(fd);
	if (len < 0)
		return -1;
	buf[len] = '\0';
	return 0;
}

/* Find the mount point of cgroup v2 in @root. Return 0 or -1. */
static int find_cgroup2(char *root, size_t size)
{
	char line[PATH_MAX + 128], dir[PATH_MAX], type[64];
	FILE *f = fopen("/proc/self/mounts", "r");
	int ret = -1;

	while (f && ret && fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%*s %4095s %63s", dir, type) == 2 &&
		    !strcmp(type, "cgroup2")) {
			snprintf(root, size, "%s", dir);
			ret = 0;
		}
	}
	if (f)
		fclose(f);
	return ret;
}

/*
 * Make the cpuset @cg of two CPUs of @all, under the cgroup v2 root
 * @root. Set *@added if the cpuset controller had to be enabled. Return
 * 0, or -1 if the system has no such cpuset.
 */
static int make_cpuset(const char *root, char *cg, size_t size,
		       const cpu_set_t *all, bool *added)
{
	char buf[256], cpus[32];
	cpu_set_t two;
	int cpu, n = 0;

	*added = false;
	if (read_file(root, "cgroup.controllers", buf, sizeof(buf)) ||
	    !strstr(buf, "cpuset"))
		return -1;
	if (read_file(root, "cgroup.subtree_control", buf, sizeof(buf)))
		return -1;
	if (!strstr(buf, "cpuset")) {
		if (write_file(root, "cgroup.subtree_control", "+cpuset"))
			return -1;
		*added = true;
	}
	snprintf(cg, size, "%s/mm_cid_bound_test", root);
	if (mkdir(cg, 0755) && errno != EEXIST)
		return -1;
	narrow_cpus(&two, all, URING_CPUS);
	for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
		if (CPU_ISSET(cpu, &two))
			n += snprintf(cpus + n, sizeof(cpus) - n, n ? ",%d" : "%d", cpu);
	}
	return write_file(cg, "cpuset.cpus", cpus);
}

static void remove_cpuset(const char *root, const char *cg, bool added)
{
	if (rmdir(cg))
		ksft_print_msg("rmdir %s: %s\n", cg, strerror(errno));
	if (added && write_file(root, "cgroup.subtree_control", "-cpuset"))
		ksft_print_msg("the cpuset controller stays enabled\n");
}

static void test_uring(const cpu_set_t *all)
{
	const char *name = "io_uring SQPOLL thread in a cpuset of 2 CPUs: below the possible CPUs";
	char root[PATH_MAX], cg[PATH_MAX + 32] = "";
	bool added = false;
	int status = 0;
	pid_t child;

	/* No CPU outside the cpuset: the SQPOLL thread cannot widen the mm. */
	if (CPU_COUNT(all) <= URING_CPUS) {
		ksft_test_result_skip("%s: needs more than %d CPUs\n", name, URING_CPUS);
		return;
	}
	/* A cpuset, not sched_setaffinity(): see run_child_uring(). */
	if (find_cgroup2(root, sizeof(root))) {
		ksft_test_result_skip("%s: no cgroup v2\n", name);
		return;
	}
	if (make_cpuset(root, cg, sizeof(cg), all, &added)) {
		ksft_print_msg("cpuset of 2 CPUs: %s\n", strerror(errno));
		if (cg[0])
			rmdir(cg);
		if (added)
			write_file(root, "cgroup.subtree_control", "-cpuset");
		ksft_test_result_skip("%s: no cgroup v2 cpuset\n", name);
		return;
	}
	child = fork();
	if (!child) {
		pid_t pid;

		if (write_file(cg, "cgroup.procs", "0"))
			_exit(CHILD_ERROR);
		/*
		 * The allowed CPUs of an mm only grow, so this one keeps all
		 * CPUs. A new mm starts with the two CPUs of the cpuset.
		 */
		pid = fork();
		if (!pid)
			_exit(run_child_uring());
		if (pid < 0 || waitpid(pid, &status, 0) != pid ||
		    !WIFEXITED(status))
			_exit(CHILD_ERROR);
		_exit(WEXITSTATUS(status));
	}
	if (child < 0)
		ksft_exit_fail_msg("fork: %s\n", strerror(errno));
	if (waitpid(child, &status, 0) != child)
		ksft_exit_fail_msg("waitpid: %s\n", strerror(errno));
	remove_cpuset(root, cg, added);
	if (!WIFEXITED(status) || (WEXITSTATUS(status) & CHILD_ERROR))
		ksft_exit_fail_msg("the process under test failed to run\n");
	if (WEXITSTATUS(status) & CHILD_SKIP) {
		ksft_test_result_skip("%s: no io_uring\n", name);
		return;
	}
	/* The CPU count is a target. Only the bound decides the result. */
	if (WEXITSTATUS(status) & OVER_STRICT)
		ksft_print_msg("SQPOLL in a cpuset of 2 CPUs: above the CPU count target\n");
	ksft_test_result(!(WEXITSTATUS(status) & OVER_POSSIBLE), "%s\n", name);
}

static void test_join(const cpu_set_t *all)
{
	const char *name = "join from a wider cpuset: below the possible CPUs";
	char root[PATH_MAX], cg[PATH_MAX + 32] = "", wide[PATH_MAX + 32];
	bool added = false;
	int status = 0, widefd;
	pid_t child;

	/* With fewer CPUs the kernel keeps the CPUs as owners of the IDs. */
	if (CPU_COUNT(all) < WIDEN_MIN_CPUS || nr_possible < WIDEN_MIN_CPUS) {
		ksft_test_result_skip("%s: fewer than %d CPUs\n", name, WIDEN_MIN_CPUS);
		return;
	}
	if (find_cgroup2(root, sizeof(root))) {
		ksft_test_result_skip("%s: no cgroup v2\n", name);
		return;
	}
	if (make_cpuset(root, cg, sizeof(cg), all, &added)) {
		ksft_print_msg("cpuset of 2 CPUs: %s\n", strerror(errno));
		if (cg[0])
			rmdir(cg);
		if (added)
			write_file(root, "cgroup.subtree_control", "-cpuset");
		ksft_test_result_skip("%s: no cgroup v2 cpuset\n", name);
		return;
	}
	/* A cpuset with no CPUs of its own has all the CPUs of the root. */
	snprintf(wide, sizeof(wide), "%s/mm_cid_bound_test_wide", root);
	if (mkdir(wide, 0755) && errno != EEXIST) {
		ksft_print_msg("mkdir %s: %s\n", wide, strerror(errno));
		remove_cpuset(root, cg, added);
		ksft_exit_fail_msg("cannot make a cpuset of all CPUs\n");
	}
	widefd = open(wide, O_RDONLY | O_DIRECTORY);
	if (widefd < 0) {
		ksft_print_msg("open %s: %s\n", wide, strerror(errno));
		rmdir(wide);
		remove_cpuset(root, cg, added);
		ksft_exit_fail_msg("cannot make a cpuset of all CPUs\n");
	}
	all_cpus = *all;

	child = fork();
	if (!child) {
		pid_t pid;

		if (write_file(cg, "cgroup.procs", "0"))
			_exit(CHILD_ERROR);
		/* A new mm starts with the two CPUs of the cpuset. */
		pid = fork();
		if (!pid)
			_exit(run_child_join(widefd));
		if (pid < 0 || waitpid(pid, &status, 0) != pid ||
		    !WIFEXITED(status))
			_exit(CHILD_ERROR);
		_exit(WEXITSTATUS(status));
	}
	if (child < 0)
		ksft_exit_fail_msg("fork: %s\n", strerror(errno));
	if (waitpid(child, &status, 0) != child)
		ksft_exit_fail_msg("waitpid: %s\n", strerror(errno));
	close(widefd);
	if (rmdir(wide))
		ksft_print_msg("rmdir %s: %s\n", wide, strerror(errno));
	remove_cpuset(root, cg, added);
	if (!WIFEXITED(status) || (WEXITSTATUS(status) & CHILD_ERROR))
		ksft_exit_fail_msg("the process under test failed to run\n");
	if (WEXITSTATUS(status) & CHILD_SKIP) {
		ksft_test_result_skip("%s: no clone3() into a cgroup\n", name);
		return;
	}
	/* The thread count is a target. Only the bound decides the result. */
	if (WEXITSTATUS(status) & OVER_STRICT)
		ksft_print_msg("join from a wider cpuset: above the thread count target\n");
	ksft_test_result(!(WEXITSTATUS(status) & OVER_POSSIBLE), "%s\n", name);
}

int main(void)
{
	cpu_set_t all;
	int nr_all;

	ksft_print_header();
	ksft_set_plan(6);

	if (!rseq_available())
		ksft_exit_skip("rseq is unavailable\n");
	if (rseq_register_current_thread())
		ksft_exit_fail_msg("rseq_register_current_thread: %s\n", strerror(errno));
	if (!rseq_mm_cid_available())
		ksft_exit_skip("the rseq mm_cid field is unavailable\n");
	if (sched_getaffinity(0, sizeof(all), &all))
		ksft_exit_fail_msg("sched_getaffinity: %s\n", strerror(errno));
	nr_possible = read_nr_possible();
	if (nr_possible <= 0)
		ksft_exit_skip("cannot read the possible CPUs\n");
	nr_all = CPU_COUNT(&all);
	ksft_print_msg("%d possible CPUs, %d allowed\n", nr_possible, nr_all);

	test_ramp(&all, 2, "2 CPUs");
	test_ramp(&all, 4, "4 CPUs");
	test_ramp(&all, nr_all, "all CPUs");
	test_widen(&all);
	test_uring(&all);
	test_join(&all);
	ksft_finished();
}
