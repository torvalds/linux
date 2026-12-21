// SPDX-License-Identifier: GPL-2.0
/*
 * Verify that SCX_ENQ_CPU_SELECTED reliably tells ops.enqueue() whether
 * ops.select_cpu() was called, including for queued (wakelist) wakeups.
 */
#include <bpf/bpf.h>
#include <scx/common.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>
#include "enq_cpu_selected.bpf.skel.h"
#include "scx_test.h"

#define MAX_PAIRS	4
/* ops.select_cpu() is skipped for tasks that can only run on one CPU */
#define CPUS_PER_TASK	2
#define WARMUP_MS	200
#define RUN_MS		2000

static int nr_pairs;
static cpu_set_t masks[MAX_PAIRS * 2];

/*
 * Give each task its own CPUS_PER_TASK CPUs so that every wakeup crosses CPUs
 * and the wakee's CPU has nothing else to run. ttwu_queue_cond() requires the
 * latter for queueing a wakeup between CPUs sharing the LLC.
 */
static int setup_masks(void)
{
	int i, cpu, nr_cpus = 0;
	cpu_set_t allowed;

	if (sched_getaffinity(0, sizeof(allowed), &allowed))
		return -errno;

	for (i = 0; i < MAX_PAIRS * 2; i++)
		CPU_ZERO(&masks[i]);

	for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
		if (nr_cpus == MAX_PAIRS * 2 * CPUS_PER_TASK)
			break;
		if (!CPU_ISSET(cpu, &allowed))
			continue;
		CPU_SET(cpu, &masks[nr_cpus / CPUS_PER_TASK]);
		nr_cpus++;
	}

	return nr_cpus / (2 * CPUS_PER_TASK);
}

static enum scx_test_status setup(void **ctx)
{
	struct enq_cpu_selected *skel;

	nr_pairs = setup_masks();
	SCX_FAIL_IF(nr_pairs < 0, "Failed to get CPU affinity");
	if (!nr_pairs) {
		fprintf(stderr, "Needs at least %d CPUs, skipping\n",
			2 * CPUS_PER_TASK);
		return SCX_TEST_SKIP;
	}

	skel = enq_cpu_selected__open();
	SCX_FAIL_IF(!skel, "Failed to open");
	SCX_ENUM_INIT(skel);
	if (enq_cpu_selected__load(skel)) {
		enq_cpu_selected__destroy(skel);
		SCX_FAIL("Failed to load skel");
	}

	*ctx = skel;

	return SCX_TEST_PASS;
}

/* Bounce a byte back and forth between two tasks to generate wakeups. */
static void pingpong(int rfd, int wfd, bool initiator, const cpu_set_t *mask)
{
	char c = 0;

	if (sched_setaffinity(0, sizeof(*mask), mask))
		exit(1);

	if (initiator && write(wfd, &c, 1) != 1)
		exit(1);

	while (true) {
		if (read(rfd, &c, 1) != 1)
			exit(1);
		if (write(wfd, &c, 1) != 1)
			exit(1);
	}
}

static int spawn_pair(pid_t *pids, const cpu_set_t *pair_masks)
{
	int a2b[2], b2a[2];
	int err;

	if (pipe(a2b))
		return -errno;

	if (pipe(b2a)) {
		err = -errno;
		goto err_close_a2b;
	}

	pids[0] = fork();
	if (pids[0] < 0) {
		err = -errno;
		goto err_close_b2a;
	}
	if (!pids[0]) {
		close(a2b[0]);
		close(b2a[1]);
		pingpong(b2a[0], a2b[1], true, &pair_masks[0]);
	}

	pids[1] = fork();
	if (pids[1] < 0) {
		err = -errno;
		goto err_close_b2a;
	}
	if (!pids[1]) {
		close(a2b[1]);
		close(b2a[0]);
		pingpong(a2b[0], b2a[1], false, &pair_masks[1]);
	}

	err = 0;
err_close_b2a:
	close(b2a[0]);
	close(b2a[1]);
err_close_a2b:
	close(a2b[0]);
	close(a2b[1]);
	return err;
}

static enum scx_test_status run(void *ctx)
{
	struct enq_cpu_selected *skel = ctx;
	pid_t pids[MAX_PAIRS * 2] = {};
	enum scx_test_status ret = SCX_TEST_PASS;
	struct bpf_link *link;
	int i;

	link = bpf_map__attach_struct_ops(skel->maps.enq_cpu_selected_ops);
	SCX_FAIL_IF(!link, "Failed to attach scheduler");

	for (i = 0; i < nr_pairs; i++) {
		if (spawn_pair(&pids[i * 2], &masks[i * 2])) {
			SCX_ERR("Failed to spawn workers");
			ret = SCX_TEST_FAIL;
			goto out;
		}
	}

	/* skip the wakeups racing the scheduler enable */
	usleep(WARMUP_MS * 1000);
	skel->bss->nr_selected = 0;
	skel->bss->nr_queued = 0;
	skel->bss->nr_missing = 0;
	skel->bss->nr_spurious = 0;

	usleep(RUN_MS * 1000);

	fprintf(stderr, "selected=%llu queued=%llu missing=%llu spurious=%llu\n",
		(unsigned long long)skel->bss->nr_selected,
		(unsigned long long)skel->bss->nr_queued,
		(unsigned long long)skel->bss->nr_missing,
		(unsigned long long)skel->bss->nr_spurious);

	if (skel->bss->nr_missing || skel->bss->nr_spurious) {
		SCX_ERR("SCX_ENQ_CPU_SELECTED doesn't match ops.select_cpu() calls");
		ret = SCX_TEST_FAIL;
	} else if (!skel->bss->nr_queued) {
		fprintf(stderr, "No queued wakeups observed, skipping\n");
		ret = SCX_TEST_SKIP;
	}

	if (skel->data->uei.kind != EXIT_KIND(SCX_EXIT_NONE)) {
		SCX_ERR("Scheduler exited unexpectedly (kind=%llu)",
			(unsigned long long)skel->data->uei.kind);
		ret = SCX_TEST_FAIL;
	}
out:
	for (i = 0; i < nr_pairs * 2; i++) {
		if (pids[i] > 0) {
			kill(pids[i], SIGKILL);
			waitpid(pids[i], NULL, 0);
		}
	}
	bpf_link__destroy(link);

	return ret;
}

static void cleanup(void *ctx)
{
	struct enq_cpu_selected *skel = ctx;

	enq_cpu_selected__destroy(skel);
}

struct scx_test enq_cpu_selected = {
	.name = "enq_cpu_selected",
	.description = "Verify SCX_ENQ_CPU_SELECTED on queued wakeups",
	.setup = setup,
	.run = run,
	.cleanup = cleanup,
};
REGISTER_SCX_TEST(&enq_cpu_selected)
