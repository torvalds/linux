// SPDX-License-Identifier: GPL-2.0
/*
 * io_uring SQPOLL uses create_io_thread() (args->fn + CLONE_VM) and
 * inherits GCS tracking via arch_dup_task_struct(). Without
 * gcs_reset_thread() on that path, worker exit runs deactivate_mm()
 * -> gcs_free() and unmaps the parent's GCS.
 *
 * close(2) on the ring only queues teardown; wait for the iou-sqp-*
 * thread to leave /proc/self/task so gcs_free() has finished before
 * counting VMAs.
 *
 * After enabling GCS, do not return from main() through libc frames
 * that were pushed before enable.
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/stddef.h>
#include <linux/io_uring.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <asm/hwcap.h>

#include "kselftest.h"
#include "gcs-util.h"

#ifndef HWCAP_GCS
#define HWCAP_GCS			(1UL << 32)
#endif

#ifndef __NR_io_uring_setup
#define __NR_io_uring_setup		425
#endif
#ifndef __NR_io_uring_enter
#define __NR_io_uring_enter		426
#endif

#define SQPOLL_WAIT_MS			5000

struct uring {
	int fd;
	struct io_uring_params params;
	void *sq;
	size_t sq_len;
	struct io_uring_sqe *sqes;
	size_t sqes_len;
};

static int count_ss_vmas(void)
{
	FILE *f;
	char line[256];
	int vmas = 0;

	f = fopen("/proc/self/smaps", "r");
	if (!f)
		ksft_exit_fail_msg("fopen /proc/self/smaps: %s\n",
				   strerror(errno));

	while (fgets(line, sizeof(line), f)) {
		if (!strncmp(line, "VmFlags:", 8) && strstr(line, " ss"))
			vmas++;
	}
	fclose(f);
	return vmas;
}

static bool has_iou_sqp(void)
{
	DIR *d;
	struct dirent *de;
	char path[96], comm[32];
	int fd, n;
	bool found = false;

	d = opendir("/proc/self/task");
	if (!d)
		return false;

	while ((de = readdir(d))) {
		if (de->d_name[0] < '1' || de->d_name[0] > '9')
			continue;
		if (snprintf(path, sizeof(path), "/proc/self/task/%s/comm",
			     de->d_name) >= (int)sizeof(path))
			continue;
		fd = open(path, O_RDONLY);
		if (fd < 0)
			continue;
		n = read(fd, comm, sizeof(comm) - 1);
		close(fd);
		if (n <= 0)
			continue;
		comm[n] = '\0';
		if (!strncmp(comm, "iou-sqp-", 8)) {
			found = true;
			break;
		}
	}
	closedir(d);
	return found;
}

static int wait_iou_sqp(bool want, int timeout_ms)
{
	int slept = 0;

	while (has_iou_sqp() != want) {
		if (slept >= timeout_ms)
			return -ETIMEDOUT;
		usleep(1000);
		slept++;
	}
	return 0;
}

static void uring_close(struct uring *r)
{
	if (r->sqes && r->sqes != MAP_FAILED) {
		munmap(r->sqes, r->sqes_len);
		r->sqes = MAP_FAILED;
	}
	if (r->sq && r->sq != MAP_FAILED) {
		munmap(r->sq, r->sq_len);
		r->sq = MAP_FAILED;
	}
	if (r->fd >= 0) {
		close(r->fd);
		r->fd = -1;
	}
}

static int uring_sqpoll_open(struct uring *r)
{
	size_t cq_len;
	int ret;

	memset(r, 0, sizeof(*r));
	r->fd = -1;
	r->sq = MAP_FAILED;
	r->sqes = MAP_FAILED;

	r->params.flags = IORING_SETUP_SQPOLL;
	r->params.sq_thread_idle = 100;
	r->fd = syscall(__NR_io_uring_setup, 8, &r->params);
	if (r->fd < 0)
		return -errno;

	if (!(r->params.features & IORING_FEAT_SINGLE_MMAP)) {
		ret = -EOPNOTSUPP;
		goto err;
	}

	r->sq_len = r->params.sq_off.array +
		    r->params.sq_entries * sizeof(unsigned int);
	cq_len = r->params.cq_off.cqes +
		 r->params.cq_entries * sizeof(struct io_uring_cqe);
	if (cq_len > r->sq_len)
		r->sq_len = cq_len;

	r->sq = mmap(NULL, r->sq_len, PROT_READ | PROT_WRITE,
		     MAP_SHARED | MAP_POPULATE, r->fd, IORING_OFF_SQ_RING);
	if (r->sq == MAP_FAILED) {
		ret = -errno;
		goto err;
	}

	r->sqes_len = r->params.sq_entries * sizeof(struct io_uring_sqe);
	r->sqes = mmap(NULL, r->sqes_len, PROT_READ | PROT_WRITE,
		       MAP_SHARED | MAP_POPULATE, r->fd, IORING_OFF_SQES);
	if (r->sqes == MAP_FAILED) {
		ret = -errno;
		goto err;
	}

	return 0;
err:
	uring_close(r);
	return ret;
}

int main(void)
{
	struct uring ring;
	unsigned long gcs_mode;
	long rc;
	int vmas0, vmas1;

	ksft_print_header();

	if (!(getauxval(AT_HWCAP) & HWCAP_GCS))
		ksft_exit_skip("GCS not supported\n");

	rc = my_syscall2(__NR_prctl, PR_GET_SHADOW_STACK_STATUS, &gcs_mode);
	if (rc)
		ksft_exit_fail_msg("PR_GET_SHADOW_STACK_STATUS: %ld\n", rc);

	if (!(gcs_mode & PR_SHADOW_STACK_ENABLE)) {
		rc = my_syscall2(__NR_prctl, PR_SET_SHADOW_STACK_STATUS,
				 PR_SHADOW_STACK_ENABLE);
		if (rc == -EOPNOTSUPP || rc == -EINVAL || rc == -EBUSY)
			ksft_exit_skip("cannot enable GCS: %ld\n", rc);
		if (rc)
			ksft_exit_fail_msg("PR_SET_SHADOW_STACK_STATUS: %ld\n",
					   rc);
	}

	rc = uring_sqpoll_open(&ring);
	if (rc == -ENOSYS || rc == -EINVAL || rc == -EPERM ||
	    rc == -EOPNOTSUPP || rc == -EACCES)
		ksft_exit_skip("io_uring SQPOLL unavailable: %s\n",
			       strerror(-rc));
	if (rc)
		ksft_exit_fail_msg("io_uring_setup SQPOLL: %s\n",
				   strerror(-rc));

	rc = syscall(__NR_io_uring_enter, ring.fd, 0, 0,
		     IORING_ENTER_SQ_WAKEUP, NULL, 0);
	if (rc < 0)
		ksft_exit_fail_msg("io_uring_enter SQ_WAKEUP: %s\n",
				   strerror(errno));

	if (wait_iou_sqp(true, SQPOLL_WAIT_MS)) {
		uring_close(&ring);
		ksft_exit_fail_msg("SQPOLL thread did not appear\n");
	}

	vmas0 = count_ss_vmas();
	if (vmas0 < 1) {
		uring_close(&ring);
		ksft_exit_fail_msg("expected a GCS VMA before worker exit\n");
	}

	ksft_set_plan(1);

	uring_close(&ring);

	if (wait_iou_sqp(false, SQPOLL_WAIT_MS))
		ksft_exit_fail_msg("SQPOLL thread did not exit\n");

	vmas1 = count_ss_vmas();
	ksft_test_result(vmas1 == vmas0,
			 "parent GCS VMA survives SQPOLL exit (%d -> %d)\n",
			 vmas0, vmas1);

	ksft_finished();
}
