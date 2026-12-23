// SPDX-License-Identifier: GPL-2.0
#include <linux/bitmap.h>
#include <linux/compiler.h>
#include <linux/perf_event.h>
#include <linux/string.h>
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <internal/lib.h>
#include <perf/cpumap.h>
#include "cloexec.h"
#include "tests.h"
#include "evlist.h"
#include "evsel.h"
#include "debug.h"
#include "parse-events.h"
#include "pmu.h"
#include "pmus.h"
#include "thread_map.h"
#include "target.h"
#include "util/affinity.h"
#include "../perf-sys.h"

static int attach__enable_on_exec(struct evlist *evlist)
{
	struct evsel *evsel = evlist__last(evlist);
	struct target target = {};
	const char *argv[] = { "true", NULL, };
	char sbuf[STRERR_BUFSIZE];
	int err;

	pr_debug("attaching to spawned child, enable on exec\n");

	err = evlist__create_maps(evlist, &target);
	if (err < 0) {
		pr_debug("Not enough memory to create thread/cpu maps\n");
		return err;
	}

	err = evlist__prepare_workload(evlist, &target, argv, false, NULL);
	if (err < 0) {
		pr_debug("Couldn't run the workload!\n");
		return err;
	}

	evsel->core.attr.enable_on_exec = 1;

	err = evlist__open(evlist);
	if (err < 0) {
		pr_debug("perf_evlist__open: %s\n",
			 str_error_r(errno, sbuf, sizeof(sbuf)));
		return err;
	}

	return evlist__start_workload(evlist) == 1 ? TEST_OK : TEST_FAIL;
}

static int detach__enable_on_exec(struct evlist *evlist)
{
	waitpid(evlist__workload_pid(evlist), NULL, 0);
	return 0;
}

static int attach__current_disabled(struct evlist *evlist)
{
	struct evsel *evsel = evlist__last(evlist);
	struct perf_thread_map *threads;
	int err;

	pr_debug("attaching to current thread as disabled\n");

	threads = thread_map__new_by_tid(getpid());
	if (threads == NULL) {
		pr_debug("thread_map__new\n");
		return -1;
	}

	evsel->core.attr.disabled = 1;

	err = evsel__open_per_thread(evsel, threads);
	if (err) {
		pr_debug("Failed to open event cpu-clock:u\n");
		return err;
	}

	perf_thread_map__put(threads);
	return evsel__enable(evsel) == 0 ? TEST_OK : TEST_FAIL;
}

static int attach__current_enabled(struct evlist *evlist)
{
	struct evsel *evsel = evlist__last(evlist);
	struct perf_thread_map *threads;
	int err;

	pr_debug("attaching to current thread as enabled\n");

	threads = thread_map__new_by_tid(getpid());
	if (threads == NULL) {
		pr_debug("failed to call thread_map__new\n");
		return -1;
	}

	err = evsel__open_per_thread(evsel, threads);

	perf_thread_map__put(threads);
	return err == 0 ? TEST_OK : TEST_FAIL;
}

static int detach__disable(struct evlist *evlist)
{
	struct evsel *evsel = evlist__last(evlist);

	return evsel__enable(evsel);
}

static int attach__cpu_disabled(struct evlist *evlist)
{
	struct evsel *evsel = evlist__last(evlist);
	struct perf_cpu_map *cpus;
	int err;

	pr_debug("attaching to CPU 0 as enabled\n");

	cpus = perf_cpu_map__new("0");
	if (cpus == NULL) {
		pr_debug("failed to call perf_cpu_map__new\n");
		return -1;
	}

	evsel->core.attr.disabled = 1;

	err = evsel__open_per_cpu(evsel, cpus, -1);
	perf_cpu_map__put(cpus);
	if (err) {
		if (err == -EACCES)
			return TEST_SKIP;

		pr_debug("Failed to open event cpu-clock:u\n");
		return err;
	}

	return evsel__enable(evsel);
}

static int attach__cpu_enabled(struct evlist *evlist)
{
	struct evsel *evsel = evlist__last(evlist);
	struct perf_cpu_map *cpus;
	int err;

	pr_debug("attaching to CPU 0 as enabled\n");

	cpus = perf_cpu_map__new("0");
	if (cpus == NULL) {
		pr_debug("failed to call perf_cpu_map__new\n");
		return -1;
	}

	err = evsel__open_per_cpu(evsel, cpus, -1);
	perf_cpu_map__put(cpus);
	if (err == -EACCES)
		return TEST_SKIP;

	return err ? TEST_FAIL : TEST_OK;
}

static int test_times(int (attach)(struct evlist *),
		      int (detach)(struct evlist *))
{
	struct perf_counts_values count;
	struct evlist *evlist = NULL;
	struct evsel *evsel;
	int err = -1, i;

	evlist = evlist__new();
	if (!evlist) {
		pr_debug("failed to create event list\n");
		goto out_err;
	}

	err = parse_event(evlist, "cpu-clock:u");
	if (err) {
		pr_debug("failed to parse event cpu-clock:u\n");
		goto out_err;
	}

	evsel = evlist__last(evlist);
	evsel->core.attr.read_format |=
		PERF_FORMAT_TOTAL_TIME_ENABLED |
		PERF_FORMAT_TOTAL_TIME_RUNNING;

	err = attach(evlist);
	if (err == TEST_SKIP) {
		pr_debug("  SKIP  : not enough rights\n");
		evlist__put(evlist);
		return err;
	}

	TEST_ASSERT_VAL("failed to attach", !err);

	for (i = 0; i < 100000000; i++) { }

	TEST_ASSERT_VAL("failed to detach", !detach(evlist));

	perf_evsel__read(&evsel->core, 0, 0, &count);

	err = !(count.ena == count.run);

	pr_debug("  %s: ena %" PRIu64", run %" PRIu64"\n",
		 !err ? "OK    " : "FAILED",
		 count.ena, count.run);

out_err:
	evlist__put(evlist);
	return !err ? TEST_OK : TEST_FAIL;
}

/*
 * This test creates software event 'cpu-clock'
 * attaches it in several ways (explained below)
 * and checks that enabled and running times
 * match.
 */
static int test__event_times(struct test_suite *test __maybe_unused, int subtest __maybe_unused)
{
	int err, ret = 0;

#define _T(attach, detach)			\
	err = test_times(attach, detach);	\
	if (err && (ret == TEST_OK || ret == TEST_SKIP))	\
		ret = err;

	/* attach on newly spawned process after exec */
	_T(attach__enable_on_exec,   detach__enable_on_exec)
	/* attach on current process as enabled */
	_T(attach__current_enabled,  detach__disable)
	/* attach on current process as disabled */
	_T(attach__current_disabled, detach__disable)
	/* attach on cpu as disabled */
	_T(attach__cpu_disabled,     detach__disable)
	/* attach on cpu as enabled */
	_T(attach__cpu_enabled,      detach__disable)

#undef _T
	return ret;
}

static int find_two_allowed_cpus(const struct affinity *aff, int *cpu0, int *cpu1)
{
	unsigned long c0, c1;

	c0 = find_first_bit(aff->orig_cpus, aff->cpu_set_bits);
	if (c0 >= aff->cpu_set_bits)
		return -1;

	c1 = find_next_bit(aff->orig_cpus, aff->cpu_set_bits, c0 + 1);
	if (c1 >= aff->cpu_set_bits)
		return -1;

	*cpu0 = (int)c0;
	*cpu1 = (int)c1;
	return 0;
}

static int first_allowed_pmu_cpu(const struct affinity *aff,
				 const struct perf_pmu *pmu)
{
	struct perf_cpu cpu;
	unsigned int idx;

	if (!pmu || !pmu->cpus || perf_cpu_map__is_empty(pmu->cpus)) {
		unsigned long c = find_first_bit(aff->orig_cpus, aff->cpu_set_bits);

		return c < aff->cpu_set_bits ? (int)c : -1;
	}

	perf_cpu_map__for_each_cpu(cpu, idx, pmu->cpus) {
		if (affinity__has_cpu(aff, cpu.cpu))
			return cpu.cpu;
	}
	return -1;
}

static uint64_t mono_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void burn_user_ms(unsigned int ms)
{
	uint64_t end = mono_ns() + (uint64_t)ms * 1000000ULL;

	while (mono_ns() < end) {
		for (int i = 0; i < 10000; i++)
			asm volatile("" : "+r"(i) :: "memory");
	}
}

struct read_times {
	uint64_t val;
	uint64_t ena;
	uint64_t run;
};

static int read_times(int fd, struct read_times *rt)
{
	return read(fd, rt, sizeof(*rt)) == (ssize_t)sizeof(*rt) ? 0 : -1;
}

static int open_core_pmu_event_opts(const struct perf_pmu *pmu, pid_t pid,
				    int cpu, int group_fd, bool disabled,
				    bool pinned, bool exclusive)
{
	struct perf_pmus *pmus = host_pmus();
	struct {
		__u32 type;
		__u64 config;
	} candidates[3];
	unsigned long flags = perf_event_open_cloexec_flag();
	int nr_candidates = 0;

	if (perf_pmus__num_core_pmus(pmus) <= 1) {
		candidates[nr_candidates].type = PERF_TYPE_HARDWARE;
		candidates[nr_candidates].config = PERF_COUNT_HW_CPU_CYCLES;
		nr_candidates++;
	} else if (perf_pmus__supports_extended_type(pmus)) {
		candidates[nr_candidates].type = PERF_TYPE_HARDWARE;
		candidates[nr_candidates].config =
			((__u64)pmu->type << PERF_PMU_TYPE_SHIFT) |
			PERF_COUNT_HW_CPU_CYCLES;
		nr_candidates++;
	}
	candidates[nr_candidates].type = pmu->type;
	candidates[nr_candidates].config = 0x3c;
	nr_candidates++;
	candidates[nr_candidates].type = pmu->type;
	candidates[nr_candidates].config = 0;
	nr_candidates++;

	for (int i = 0; i < nr_candidates; i++) {
		struct perf_event_attr attr = {
			.type = candidates[i].type,
			.size = sizeof(attr),
			.config = candidates[i].config,
			.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED |
				       PERF_FORMAT_TOTAL_TIME_RUNNING,
			.disabled = disabled ? 1 : 0,
			.pinned = pinned ? 1 : 0,
			.exclusive = exclusive ? 1 : 0,
			.exclude_kernel = 1,
			.exclude_hv = 1,
		};
		int fd = sys_perf_event_open(&attr, pid, cpu, group_fd, flags);

		if (fd >= 0)
			return fd;
	}
	return -1;
}

static int open_core_pmu_event(const struct perf_pmu *pmu, pid_t pid, int cpu,
			       int group_fd, bool disabled)
{
	return open_core_pmu_event_opts(pmu, pid, cpu, group_fd, disabled,
					false, false);
}

/*
 * Verify that an event opened on both a task and a specific CPU remains in
 * PERF_EVENT_STATE_ON (accruing neither enabled nor running time) when enabled
 * or scheduled on other CPUs, including across fork() inheritance.
 */
static int test__event_times_task_and_cpu(struct test_suite *test __maybe_unused,
					  int subtest __maybe_unused)
{
	struct perf_event_attr attr = {
		.type = PERF_TYPE_SOFTWARE,
		.size = sizeof(attr),
		.config = PERF_COUNT_SW_CPU_CLOCK,
		.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED |
			       PERF_FORMAT_TOTAL_TIME_RUNNING,
		.disabled = 1,
		.inherit = 1,
		.exclude_kernel = 1,
		.exclude_hv = 1,
	};
	struct perf_event_mmap_page *up = MAP_FAILED;
	struct read_times rt0, rt_before, rt_after, rt_child;
	struct affinity aff = {};
	int cpu0, cpu1, fd = -1, status = 0;
	int ret = TEST_FAIL;
	pid_t pid;

	if (affinity__setup(&aff) < 0)
		return TEST_SKIP;

	if (find_two_allowed_cpus(&aff, &cpu0, &cpu1) < 0 ||
	    affinity__set(&aff, cpu1) < 0) {
		ret = TEST_SKIP;
		goto out;
	}

	fd = sys_perf_event_open(&attr, 0, cpu0, -1, perf_event_open_cloexec_flag());
	if (fd < 0) {
		ret = (errno == EACCES || errno == EPERM) ? TEST_SKIP : TEST_FAIL;
		goto out;
	}

	up = mmap(NULL, page_size, PROT_READ, MAP_SHARED, fd, 0);

	/* Enable while running on non-matching cpu1: must stay in ON state. */
	if (ioctl(fd, PERF_EVENT_IOC_ENABLE, 0) < 0)
		goto out;

	burn_user_ms(25);
	if (read_times(fd, &rt0) < 0)
		goto out;
	if (rt0.ena != 0 || rt0.run != 0) {
		pr_debug("FAILED: filtered CPU %d: ena=%" PRIu64 " run=%" PRIu64 "\n",
			 cpu1, rt0.ena, rt0.run);
		goto out;
	}
	if (up != MAP_FAILED && (up->time_enabled != 0 || up->time_running != 0)) {
		pr_debug("FAILED: userpage accrued time while ON: ena=%llu run=%llu\n",
			 (unsigned long long)up->time_enabled,
			 (unsigned long long)up->time_running);
		goto out;
	}

	/* Run on matching cpu0: enabled and running time must match. */
	if (affinity__set(&aff, cpu0) < 0)
		goto out;
	burn_user_ms(25);
	if (read_times(fd, &rt0) < 0 || rt0.run == 0 || rt0.ena != rt0.run) {
		pr_debug("FAILED: mismatch on matching CPU %d: ena=%" PRIu64 " run=%" PRIu64 "\n",
			 cpu0, rt0.ena, rt0.run);
		goto out;
	}

	/* Migrate back to cpu1: neither enabled nor running time may advance. */
	if (affinity__set(&aff, cpu1) < 0 || read_times(fd, &rt_before) < 0)
		goto out;
	burn_user_ms(25);
	if (read_times(fd, &rt_after) < 0)
		goto out;
	if (rt_after.ena != rt_before.ena || rt_after.run != rt_before.run ||
	    rt_after.ena != rt_after.run) {
		pr_debug("FAILED: CPU %d: %" PRIu64 "/%" PRIu64 " -> %" PRIu64 "/%" PRIu64 "\n",
			 cpu1, rt_before.ena, rt_before.run, rt_after.ena, rt_after.run);
		goto out;
	}

	/* Verify inherited child event also stays in ON state on cpu1. */
	pid = fork();
	if (pid < 0)
		goto out;
	if (pid == 0) {
		if (affinity__set(&aff, cpu0) < 0)
			_exit(1);
		burn_user_ms(20);
		if (affinity__set(&aff, cpu1) < 0)
			_exit(1);
		burn_user_ms(20);
		_exit(0);
	}
	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
		goto out;

	if (read_times(fd, &rt_child) < 0)
		goto out;
	if (rt_child.run <= rt_after.run || rt_child.ena != rt_child.run) {
		pr_debug("FAILED: inherited task+CPU mismatch: ena=%" PRIu64 " run=%" PRIu64 "\n",
			 rt_child.ena, rt_child.run);
		goto out;
	}

	ret = TEST_OK;
out:
	if (up != MAP_FAILED)
		munmap(up, page_size);
	if (fd >= 0)
		close(fd);
	affinity__cleanup(&aff);
	return ret;
}

/*
 * On hybrid / heterogeneous systems (>1 core PMU, including >2 CPU types),
 * iterate all core PMUs and verify per-task events on each core PMU do not
 * accrue enabled time while the task executes on CPUs belonging to any other
 * core PMU.
 */
static int test__event_times_hybrid(struct test_suite *test __maybe_unused,
				    int subtest __maybe_unused)
{
	struct perf_pmus *pmus = host_pmus();
	struct hybrid_pmu_entry {
		const struct perf_pmu *pmu;
		int cpu;
		int fd;
	} *entries = NULL;
	struct read_times *before = NULL, *after = NULL;
	struct perf_pmu *pmu = NULL;
	struct affinity aff = {};
	int max_pmus = perf_pmus__num_core_pmus(pmus);
	int nr_pmus = 0, checked_pairs = 0;
	int ret = TEST_FAIL;

	if (max_pmus <= 1)
		return TEST_SKIP;

	if (affinity__setup(&aff) < 0)
		return TEST_SKIP;

	entries = calloc(max_pmus, sizeof(*entries));
	if (entries) {
		for (int i = 0; i < max_pmus; i++)
			entries[i].fd = -1;
	}
	before = calloc(max_pmus, sizeof(*before));
	after = calloc(max_pmus, sizeof(*after));
	if (!entries || !before || !after)
		goto out;

	while ((pmu = perf_pmus__scan_core(pmus, pmu)) != NULL && nr_pmus < max_pmus) {
		int c;

		if (!pmu->cpus || perf_cpu_map__is_empty(pmu->cpus))
			continue;
		c = first_allowed_pmu_cpu(&aff, pmu);
		if (c < 0)
			continue;
		entries[nr_pmus].pmu = pmu;
		entries[nr_pmus].cpu = c;
		nr_pmus++;
	}

	if (nr_pmus < 2 || affinity__set(&aff, entries[0].cpu) < 0) {
		ret = TEST_SKIP;
		goto out;
	}

	for (int i = 0; i < nr_pmus; i++) {
		entries[i].fd = open_core_pmu_event(entries[i].pmu, 0, -1, -1, true);
		if (entries[i].fd < 0) {
			ret = TEST_SKIP;
			goto out;
		}
	}

	for (int i = 0; i < nr_pmus; i++) {
		if (ioctl(entries[i].fd, PERF_EVENT_IOC_ENABLE, 0) < 0)
			goto out;
	}

	for (int i = 0; i < nr_pmus; i++) {
		struct perf_cpu pc = { .cpu = entries[i].cpu };

		if (affinity__set(&aff, entries[i].cpu) < 0)
			goto out;

		for (int j = 0; j < nr_pmus; j++) {
			if (read_times(entries[j].fd, &before[j]) < 0)
				goto out;
		}

		if (i == 0) {
			for (int j = 1; j < nr_pmus; j++) {
				if (!perf_cpu_map__has(entries[j].pmu->cpus, pc) &&
				    (before[j].ena != 0 || before[j].run != 0)) {
					pr_debug("FAILED: %s accrued time before running\n",
						 entries[j].pmu->name);
					goto out;
				}
			}
		}

		burn_user_ms(25);

		for (int j = 0; j < nr_pmus; j++) {
			if (read_times(entries[j].fd, &after[j]) < 0)
				goto out;
		}

		if (after[i].ena <= before[i].ena) {
			pr_debug("FAILED: %s accrued 0 time on CPU %d\n",
				 entries[i].pmu->name, entries[i].cpu);
			goto out;
		}

		for (int j = 0; j < nr_pmus; j++) {
			if (j == i || perf_cpu_map__has(entries[j].pmu->cpus, pc))
				continue;
			checked_pairs++;
			if (after[j].ena != before[j].ena ||
			    after[j].run != before[j].run) {
				pr_debug("FAILED: on %s CPU %d, %s ena %" PRIu64 "->%" PRIu64 "\n",
					 entries[i].pmu->name, entries[i].cpu,
					 entries[j].pmu->name, before[j].ena, after[j].ena);
				goto out;
			}
		}
	}

	ret = checked_pairs > 0 ? TEST_OK : TEST_SKIP;
out:
	if (entries) {
		for (int i = 0; i < nr_pmus; i++) {
			if (entries[i].fd >= 0)
				close(entries[i].fd);
		}
		free(entries);
	}
	free(before);
	free(after);
	affinity__cleanup(&aff);
	return ret;
}

static int pick_pmu_and_other_cpu(const struct perf_pmu *pmu,
				  const struct affinity *aff,
				  int *cpu0, int *cpu1, int *ev_cpu)
{
	struct perf_pmus *pmus = host_pmus();
	unsigned long c;

	*cpu0 = first_allowed_pmu_cpu(aff, pmu);
	*cpu1 = -1;
	if (*cpu0 < 0)
		return -1;

	if (perf_pmus__num_core_pmus(pmus) > 1 && pmu->cpus &&
	    !perf_cpu_map__is_empty(pmu->cpus)) {
		for_each_set_bit(c, aff->orig_cpus, aff->cpu_set_bits) {
			struct perf_cpu pc = { .cpu = (int)c };

			if (!perf_cpu_map__has(pmu->cpus, pc)) {
				*cpu1 = (int)c;
				break;
			}
		}
		*ev_cpu = -1;
	} else {
		for_each_set_bit(c, aff->orig_cpus, aff->cpu_set_bits) {
			if ((int)c != *cpu0) {
				*cpu1 = (int)c;
				break;
			}
		}
		*ev_cpu = *cpu0;
	}

	return *cpu1 >= 0 ? 0 : -1;
}

static int test_one_pmu_mux_migration(const struct perf_pmu *pmu,
				      struct affinity *aff)
{
	enum { NR_FLEX = 12, NR_CHECK = 14 };
	struct read_times before[NR_CHECK], after[NR_CHECK];
	int flex_fds[NR_FLEX];
	int leader_fd = -1, sib_fd = -1, dis_sib_fd = -1;
	int cpu0 = -1, cpu1 = -1, ev_cpu = -1;
	int ret = TEST_FAIL;

	for (int i = 0; i < NR_FLEX; i++)
		flex_fds[i] = -1;

	if (pick_pmu_and_other_cpu(pmu, aff, &cpu0, &cpu1, &ev_cpu) < 0 ||
	    affinity__set(aff, cpu0) < 0)
		return TEST_SKIP;

	for (int i = 0; i < NR_FLEX; i++) {
		flex_fds[i] = open_core_pmu_event(pmu, 0, ev_cpu, -1, false);
		if (flex_fds[i] < 0) {
			ret = TEST_SKIP;
			goto out;
		}
	}

	leader_fd = open_core_pmu_event(pmu, 0, ev_cpu, -1, false);
	if (leader_fd < 0) {
		ret = TEST_SKIP;
		goto out;
	}
	sib_fd = open_core_pmu_event(pmu, 0, ev_cpu, leader_fd, false);
	dis_sib_fd = open_core_pmu_event(pmu, 0, ev_cpu, leader_fd, true);
	if (sib_fd < 0 || dis_sib_fd < 0) {
		ret = TEST_SKIP;
		goto out;
	}

	if (ioctl(dis_sib_fd, PERF_EVENT_IOC_ENABLE, 0) < 0)
		goto out;

	burn_user_ms(30);

	/* Detach leader while group may be INACTIVE to exercise sibling promotion. */
	close(leader_fd);
	leader_fd = -1;
	burn_user_ms(10);

	if (affinity__set(aff, cpu1) < 0)
		goto out;

	for (int i = 0; i < NR_FLEX; i++) {
		if (read_times(flex_fds[i], &before[i]) < 0)
			goto out;
	}
	if (read_times(sib_fd, &before[NR_FLEX]) < 0 ||
	    read_times(dis_sib_fd, &before[NR_FLEX + 1]) < 0)
		goto out;

	burn_user_ms(20);

	for (int i = 0; i < NR_FLEX; i++) {
		if (read_times(flex_fds[i], &after[i]) < 0)
			goto out;
	}
	if (read_times(sib_fd, &after[NR_FLEX]) < 0 ||
	    read_times(dis_sib_fd, &after[NR_FLEX + 1]) < 0)
		goto out;

	for (int i = 0; i < NR_CHECK; i++) {
		if (before[i].ena == 0) {
			pr_debug("FAILED: %s event %d accrued 0 enabled time on CPU %d\n",
				 pmu->name, i, cpu0);
			goto out;
		}
		if (after[i].ena != before[i].ena || after[i].run != before[i].run) {
			pr_debug("FAILED: %s event %d CPU %d: %" PRIu64 " -> %" PRIu64 "\n",
				 pmu->name, i, cpu1, before[i].ena, after[i].ena);
			goto out;
		}
	}

	ret = TEST_OK;
out:
	for (int i = 0; i < NR_FLEX; i++) {
		if (flex_fds[i] >= 0)
			close(flex_fds[i]);
	}
	if (leader_fd >= 0)
		close(leader_fd);
	if (sib_fd >= 0)
		close(sib_fd);
	if (dis_sib_fd >= 0)
		close(dis_sib_fd);
	return ret;
}

/*
 * Verify that flexible events and groups in PERF_EVENT_STATE_INACTIVE (on
 * epc->flexible_active), including promoted group siblings after leader
 * close, transition back to PERF_EVENT_STATE_ON on sched_out and do not accrue
 * enabled time after migrating to a filtered-out CPU across all core PMUs.
 */
static int test__event_times_mux_migration(struct test_suite *test __maybe_unused,
					   int subtest __maybe_unused)
{
	struct perf_pmus *pmus = host_pmus();
	struct perf_pmu *pmu = NULL;
	struct affinity aff = {};
	int tested = 0;
	int ret = TEST_SKIP;

	if (affinity__setup(&aff) < 0)
		return TEST_SKIP;

	while ((pmu = perf_pmus__scan_core(pmus, pmu)) != NULL) {
		int err = test_one_pmu_mux_migration(pmu, &aff);

		if (err == TEST_FAIL) {
			ret = TEST_FAIL;
			goto out;
		}
		if (err == TEST_OK)
			tested++;
	}

	if (tested > 0)
		ret = TEST_OK;
out:
	affinity__cleanup(&aff);
	return ret;
}

static int test_one_pmu_pinned_blocked_and_rollback(const struct perf_pmu *pmu,
						    struct affinity *aff)
{
	enum { NR_PIN_SIBS = 20, NR_BLOCKERS = 2 };
	struct read_times rt, before_l, after_l, before_s, after_s;
	int pin_fd = -1, flex_leader = -1, flex_dis_sib = -1;
	int pin_leader = -1, pin_dis_sib = -1;
	int pin_sibs[NR_PIN_SIBS], blockers[NR_BLOCKERS];
	int cpu0 = -1, cpu1 = -1, ev_cpu = -1, nr_sibs = 0;
	bool leader_error = false, rollback_checked = false;
	int ret = TEST_FAIL;
	ssize_t n;

	for (int i = 0; i < NR_PIN_SIBS; i++)
		pin_sibs[i] = -1;
	for (int i = 0; i < NR_BLOCKERS; i++)
		blockers[i] = -1;

	if (pick_pmu_and_other_cpu(pmu, aff, &cpu0, &cpu1, &ev_cpu) < 0 ||
	    affinity__set(aff, cpu0) < 0)
		return TEST_SKIP;

	/*
	 * Part 1: Hold the PMU with a pinned exclusive event so a flexible
	 * group stays in PERF_EVENT_STATE_INACTIVE, then enable a disabled
	 * sibling and verify it matches the INACTIVE leader and stops accruing
	 * enabled time after migrating to a filtered-out CPU.
	 */
	pin_fd = open_core_pmu_event_opts(pmu, 0, ev_cpu, -1, false, true, true);
	if (pin_fd < 0) {
		ret = TEST_SKIP;
		goto out;
	}
	burn_user_ms(10);
	if (read_times(pin_fd, &rt) < 0 || rt.run == 0) {
		ret = TEST_SKIP;
		goto out;
	}

	flex_leader = open_core_pmu_event(pmu, 0, ev_cpu, -1, false);
	if (flex_leader < 0) {
		ret = TEST_SKIP;
		goto out;
	}
	flex_dis_sib = open_core_pmu_event(pmu, 0, ev_cpu, flex_leader, true);
	if (flex_dis_sib < 0) {
		ret = TEST_SKIP;
		goto out;
	}

	burn_user_ms(15);
	if (read_times(flex_leader, &before_l) < 0 ||
	    read_times(flex_dis_sib, &before_s) < 0)
		goto out;
	if (before_l.ena == 0 || before_l.run != 0 ||
	    before_s.ena != 0 || before_s.run != 0) {
		pr_debug("FAILED: %s pre-enable: %" PRIu64 "/%" PRIu64 " %" PRIu64 "/%" PRIu64 "\n",
			 pmu->name, before_l.ena, before_l.run,
			 before_s.ena, before_s.run);
		goto out;
	}

	if (ioctl(flex_dis_sib, PERF_EVENT_IOC_ENABLE, 0) < 0)
		goto out;
	burn_user_ms(20);
	if (read_times(flex_dis_sib, &after_s) < 0)
		goto out;
	if (after_s.ena == 0 || after_s.run != 0) {
		pr_debug("FAILED: %s INACTIVE sibling enable: ena=%" PRIu64 " run=%" PRIu64 "\n",
			 pmu->name, after_s.ena, after_s.run);
		goto out;
	}

	if (affinity__set(aff, cpu1) < 0 ||
	    read_times(flex_leader, &before_l) < 0 ||
	    read_times(flex_dis_sib, &before_s) < 0)
		goto out;
	burn_user_ms(20);
	if (read_times(flex_leader, &after_l) < 0 ||
	    read_times(flex_dis_sib, &after_s) < 0)
		goto out;
	if (after_l.ena != before_l.ena || after_l.run != before_l.run ||
	    after_s.ena != before_s.ena || after_s.run != before_s.run) {
		pr_debug("FAILED: %s pinned-blocked filtered CPU %d advanced\n",
			 pmu->name, cpu1);
		goto out;
	}

	close(flex_dis_sib);
	flex_dis_sib = -1;
	close(flex_leader);
	flex_leader = -1;
	close(pin_fd);
	pin_fd = -1;

	/*
	 * Part 2: Trigger group_sched_in() rollback of a pinned group
	 * (including a disabled tail sibling). Verify rolled-back siblings stay
	 * ON (not INACTIVE) and the disabled sibling stays OFF after
	 * re-enabling the leader on a filtered CPU and after detaching the
	 * leader.
	 *
	 * PMUs validate group size at perf_event_open() time, so grow the
	 * group until another sibling is rejected (or a cap is hit), keeping
	 * room for the disabled tail sibling. Earlier pinned blocker events
	 * hold counters so the group passes validation but cannot be
	 * scheduled. Part 2 is optional: if it can't be set up, the Part 1
	 * result stands.
	 */
	if (affinity__set(aff, cpu0) < 0)
		goto out;

	for (int i = 0; i < NR_BLOCKERS; i++) {
		blockers[i] = open_core_pmu_event_opts(pmu, 0, ev_cpu, -1, false, true, false);
		if (blockers[i] < 0)
			goto done;
	}
	pin_leader = open_core_pmu_event_opts(pmu, 0, ev_cpu, -1, true, true, false);
	if (pin_leader < 0)
		goto done;
	for (; nr_sibs < NR_PIN_SIBS; nr_sibs++) {
		int fd = open_core_pmu_event(pmu, 0, ev_cpu, pin_leader, false);

		if (fd < 0)
			break;
		pin_sibs[nr_sibs] = fd;
	}
	if (nr_sibs < NR_PIN_SIBS && nr_sibs > 0) {
		/* Make room for the disabled tail sibling. */
		nr_sibs--;
		close(pin_sibs[nr_sibs]);
		pin_sibs[nr_sibs] = -1;
	}
	if (nr_sibs == 0)
		goto done;
	pin_dis_sib = open_core_pmu_event(pmu, 0, ev_cpu, pin_leader, true);
	if (pin_dis_sib < 0)
		goto done;

	if (ioctl(pin_leader, PERF_EVENT_IOC_ENABLE, 0) < 0)
		goto out;
	burn_user_ms(15);

	/* read() returns 0 (EOF) for an event in PERF_EVENT_STATE_ERROR. */
	n = read(pin_leader, &rt, sizeof(rt));
	if (n == 0) {
		leader_error = true;
		rt.ena = rt.run = 0;
	} else if (n != (ssize_t)sizeof(rt)) {
		goto out;
	}
	if (leader_error || rt.run == 0) {
		if (rt.ena != 0) {
			pr_debug("FAILED: %s pinned ERROR leader accrued ena=%" PRIu64 "\n",
				 pmu->name, rt.ena);
			goto out;
		}
		for (int i = 0; i < nr_sibs; i++) {
			if (read_times(pin_sibs[i], &rt) < 0)
				goto out;
			if (rt.ena != 0 || rt.run != 0) {
				pr_debug("FAILED: %s rollback sib %d: %" PRIu64 "/%" PRIu64 "\n",
					 pmu->name, i, rt.ena, rt.run);
				goto out;
			}
		}
		if (read_times(pin_dis_sib, &rt) < 0 || rt.ena != 0 || rt.run != 0) {
			pr_debug("FAILED: %s rollback dis sib: ena=%" PRIu64 " run=%" PRIu64 "\n",
				 pmu->name, rt.ena, rt.run);
			goto out;
		}

		/*
		 * Re-enable leader while filtered out on cpu1: moves leader
		 * ERROR -> ON; siblings must remain ON/OFF and accrue 0 time.
		 */
		if (affinity__set(aff, cpu1) < 0 ||
		    ioctl(pin_leader, PERF_EVENT_IOC_ENABLE, 0) < 0)
			goto out;
		burn_user_ms(20);

		for (int i = 0; i < nr_sibs; i++) {
			if (read_times(pin_sibs[i], &rt) < 0)
				goto out;
			if (rt.ena != 0 || rt.run != 0) {
				pr_debug("FAILED: %s filtered CPU %d sib %d: ena=%" PRIu64 "\n",
					 pmu->name, cpu1, i, rt.ena);
				goto out;
			}
		}
		if (read_times(pin_dis_sib, &rt) < 0 || rt.ena != 0 || rt.run != 0) {
			pr_debug("FAILED: %s filtered CPU %d dis sib: ena=%" PRIu64 "\n",
				 pmu->name, cpu1, rt.ena);
			goto out;
		}

		/*
		 * Detach leader on cpu1, then return to cpu0: disabled tail
		 * sibling must still be OFF and accrue 0 enabled/running time.
		 */
		close(pin_leader);
		pin_leader = -1;
		burn_user_ms(15);
		if (read_times(pin_sibs[0], &rt) < 0 || rt.ena != 0 || rt.run != 0) {
			pr_debug("FAILED: %s promoted sib CPU %d: ena=%" PRIu64 "\n",
				 pmu->name, cpu1, rt.ena);
			goto out;
		}

		if (affinity__set(aff, cpu0) < 0)
			goto out;
		burn_user_ms(15);
		if (read_times(pin_dis_sib, &rt) < 0 || rt.ena != 0 || rt.run != 0) {
			pr_debug("FAILED: %s tail sib enabled: ena=%" PRIu64 " run=%" PRIu64 "\n",
				 pmu->name, rt.ena, rt.run);
			goto out;
		}
		rollback_checked = true;
	}

done:
	if (!rollback_checked)
		pr_debug("%s: pinned group rollback not triggered, checks skipped\n", pmu->name);
	ret = TEST_OK;
out:
	if (flex_dis_sib >= 0)
		close(flex_dis_sib);
	if (flex_leader >= 0)
		close(flex_leader);
	if (pin_fd >= 0)
		close(pin_fd);
	if (pin_dis_sib >= 0)
		close(pin_dis_sib);
	for (int i = 0; i < NR_PIN_SIBS; i++) {
		if (pin_sibs[i] >= 0)
			close(pin_sibs[i]);
	}
	if (pin_leader >= 0)
		close(pin_leader);
	for (int i = 0; i < NR_BLOCKERS; i++) {
		if (blockers[i] >= 0)
			close(blockers[i]);
	}
	return ret;
}

/*
 * Verify enabling a disabled sibling while its group leader is INACTIVE
 * (blocked by a pinned exclusive event) and partial group_sched_in() rollback
 * of an oversized pinned group across all core PMUs.
 */
static int test__event_times_pinned_rollback(struct test_suite *test __maybe_unused,
					     int subtest __maybe_unused)
{
	struct perf_pmus *pmus = host_pmus();
	struct perf_pmu *pmu = NULL;
	struct affinity aff = {};
	int tested = 0;
	int ret = TEST_SKIP;

	if (affinity__setup(&aff) < 0)
		return TEST_SKIP;

	while ((pmu = perf_pmus__scan_core(pmus, pmu)) != NULL) {
		int err = test_one_pmu_pinned_blocked_and_rollback(pmu, &aff);

		if (err == TEST_FAIL) {
			ret = TEST_FAIL;
			goto out;
		}
		if (err == TEST_OK)
			tested++;
	}

	if (tested > 0)
		ret = TEST_OK;
out:
	affinity__cleanup(&aff);
	return ret;
}

static struct test_case tests__event_times[] = {
	TEST_CASE("Basic event times", event_times),
	TEST_CASE_REASON("Task and CPU filtered event times",
			 event_times_task_and_cpu,
			 "permissions or <2 allowed CPUs"),
	TEST_CASE_REASON("Hybrid PMU filtered event times",
			 event_times_hybrid,
			 "not hybrid or permissions"),
	TEST_CASE_REASON_EXCLUSIVE("Multiplexed and group filtered event times",
				   event_times_mux_migration,
				   "no hardware PMU or <2 allowed CPUs"),
	TEST_CASE_REASON_EXCLUSIVE("Pinned-blocked and group rollback event times",
				   event_times_pinned_rollback,
				   "no hardware PMU or <2 allowed CPUs"),
	{	.name = NULL, }
};

struct test_suite suite__event_times = {
	.desc = "Event times",
	.test_cases = tests__event_times,
	.needs_mlock = true,
};
