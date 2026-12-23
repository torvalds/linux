// SPDX-License-Identifier: GPL-2.0
/*
 * Check that synthesizing MMAP2 events using the PROCMAP_QUERY ioctl gives the
 * same events as parsing the text of /proc/<pid>/maps.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/zalloc.h>
#include "debug.h"
#include "event.h"
#include "machine.h"
#include "symbol_conf.h"
#include "synthetic-events.h"
#include "tests.h"
#include "tool.h"

struct synth_events {
	struct perf_tool tool;
	union perf_event **events;
	size_t nr;
	size_t alloc;
};

static int process_event(const struct perf_tool *tool, union perf_event *event,
			 struct perf_sample *sample __maybe_unused,
			 struct machine *machine __maybe_unused)
{
	struct synth_events *se = container_of(tool, struct synth_events, tool);
	union perf_event *copy;

	if (se->nr == se->alloc) {
		size_t alloc = se->alloc ? se->alloc * 2 : 64;
		union perf_event **events = realloc(se->events, alloc * sizeof(*events));

		if (!events)
			return -ENOMEM;
		se->events = events;
		se->alloc = alloc;
	}
	copy = memdup(event, event->header.size);
	if (!copy)
		return -ENOMEM;
	se->events[se->nr++] = copy;
	return 0;
}

static void synth_events__exit(struct synth_events *se)
{
	for (size_t i = 0; i < se->nr; i++)
		free(se->events[i]);
	zfree(&se->events);
	se->nr = 0;
	se->alloc = 0;
}

/*
 * An id header trailer as when sample_id_all is set, so that its zeroing is
 * compared too.
 */
#define TEST_ID_HDR_SIZE (3 * sizeof(u64))

/*
 * Synthesize pid's MMAP2 events. The event buffer is filled with fill first so
 * that any byte of an event not written by synthesis, such as padding, differs
 * between the two synthesis runs and fails the comparison.
 */
static int synthesize(struct synth_events *se, pid_t pid, bool procmap_query,
		      bool mmap_data, int fill)
{
	bool saved_procmap_query = synthesize_procmap_query;
	struct machine machine;
	union perf_event *event;
	int err = -1;

	perf_tool__init(&se->tool, /*ordered_events=*/false);
	/* Use a new machine so DSO build ID caches aren't shared. */
	if (machine__init(&machine, "", HOST_KERNEL_ID) != 0)
		return -1;
	machine.id_hdr_size = TEST_ID_HDR_SIZE;

	event = malloc(sizeof(event->mmap2) + machine.id_hdr_size);
	if (!event)
		goto out_machine;
	memset(event, fill, sizeof(event->mmap2) + machine.id_hdr_size);

	synthesize_procmap_query = procmap_query;
	err = perf_event__synthesize_mmap_events(&se->tool, event, pid, pid,
						 process_event, &machine, mmap_data);
	synthesize_procmap_query = saved_procmap_query;

	free(event);
out_machine:
	machine__exit(&machine);
	return err;
}

static void print_event(const char *prefix, union perf_event *event)
{
	pr_debug("%s: ", prefix);
	if (verbose > 0)
		perf_event__fprintf_mmap2(event, debug_file());
}

/*
 * The gate VMA, such as [vsyscall] on x86-64 or [vectors] on 32-bit ARM, isn't
 * in the process' VMA tree; it is shown in /proc/<pid>/maps but not reported
 * by PROCMAP_QUERY, so it is ignored.
 */
static bool is_gate_vma(union perf_event *event)
{
	const char *name = event->mmap2.filename;

	return !strcmp(name, "[vsyscall]") || !strcmp(name, "[vectors]");
}

static int cmp_event(const void *a, const void *b)
{
	const union perf_event *ea = *(const union perf_event * const *)a;
	const union perf_event *eb = *(const union perf_event * const *)b;

	if (ea->mmap2.start != eb->mmap2.start)
		return ea->mmap2.start < eb->mmap2.start ? -1 : 1;
	if (ea->header.size != eb->header.size)
		return ea->header.size < eb->header.size ? -1 : 1;
	return memcmp(ea, eb, ea->header.size);
}

/* Is there an event for a mapping at addr? */
static bool has_mapping(const struct synth_events *se, u64 addr)
{
	for (size_t i = 0; i < se->nr; i++) {
		if (se->events[i]->mmap2.start == addr)
			return true;
	}
	return false;
}

static int compare(struct synth_events *text, struct synth_events *query, bool mmap_data)
{
	size_t i = 0, j = 0, compared = 0;
	int ret = TEST_OK;

	/*
	 * With data mmaps PROCMAP_QUERY finds the readable VMAs before the
	 * execute-only ones, so order the events by address.
	 */
	qsort(text->events, text->nr, sizeof(*text->events), cmp_event);
	qsort(query->events, query->nr, sizeof(*query->events), cmp_event);

	while (true) {
		while (i < text->nr && is_gate_vma(text->events[i]))
			i++;
		while (j < query->nr && is_gate_vma(query->events[j]))
			j++;
		if (i == text->nr || j == query->nr)
			break;

		if (text->events[i]->header.size != query->events[j]->header.size ||
		    memcmp(text->events[i], query->events[j], text->events[i]->header.size)) {
			pr_debug("MMAP2 event mismatch\n");
			print_event("text", text->events[i]);
			print_event("procmap_query", query->events[j]);
			ret = TEST_FAIL;
		}
		compared++;
		i++;
		j++;
	}
	if (i != text->nr || j != query->nr) {
		pr_debug("Number of MMAP2 events differs: text %zu procmap_query %zu\n",
			 text->nr, query->nr);
		ret = TEST_FAIL;
	}
	if (compared == 0) {
		pr_debug("No MMAP2 events compared\n");
		ret = TEST_FAIL;
	}
	pr_debug("Compared %zu MMAP2 events (mmap_data=%d, build IDs=%d)\n",
		 compared, mmap_data, !symbol_conf.no_buildid_mmap2);
	return ret;
}

/*
 * Fork a child that immediately stops itself so its VMA tree is frozen while
 * the parent runs both synthesis paths against it. This prevents the parent's
 * own allocations, ELF mmaps, or lazy library loading from mutating the target
 * process' mappings mid-test.
 */
static pid_t spawn_stopped_child(void)
{
	pid_t parent = getpid();
	pid_t child;
	int status;

	child = fork();
	if (child < 0)
		return -1;
	if (child == 0) {
		if (prctl(PR_SET_PDEATHSIG, SIGKILL) == 0 && getppid() == parent)
			raise(SIGSTOP);
		_exit(0);
	}

	while (waitpid(child, &status, WUNTRACED) < 0) {
		if (errno != EINTR) {
			kill(child, SIGKILL);
			while (waitpid(child, NULL, 0) < 0 && errno == EINTR)
				;
			return -1;
		}
	}
	if (!WIFSTOPPED(status))
		return -1;

	return child;
}

static int test__synthesize_procmap_query(struct test_suite *test __maybe_unused,
					  int subtest __maybe_unused)
{
	bool saved_no_buildid_mmap2 = symbol_conf.no_buildid_mmap2;
	unsigned int saved_proc_map_timeout = proc_map_timeout;
	long page_size = sysconf(_SC_PAGESIZE);
	int ret = TEST_OK;
	pid_t child;
	void *xonly;
	int fd;

	if (!perf_event__procmap_query_supported()) {
		pr_debug("PROCMAP_QUERY not supported\n");
		return TEST_SKIP;
	}

	/*
	 * Add an execute-only file mapping, that is found by a second
	 * PROCMAP_QUERY pass when synthesizing data mmaps. Some
	 * architectures may still report it as readable.
	 */
	fd = open("/proc/self/exe", O_RDONLY);
	if (fd < 0) {
		pr_debug("Failed to open /proc/self/exe\n");
		return TEST_FAIL;
	}
	xonly = mmap(NULL, page_size, PROT_EXEC, MAP_PRIVATE, fd, 0);
	close(fd);
	if (xonly == MAP_FAILED) {
		pr_debug("Failed to mmap an execute-only page\n");
		return TEST_FAIL;
	}

	child = spawn_stopped_child();
	if (child < 0) {
		pr_debug("Failed to spawn stopped child\n");
		munmap(xonly, page_size);
		return TEST_FAIL;
	}

	/* Avoid timeout truncation mismatches on heavily loaded systems. */
	proc_map_timeout = 60000;
	for (int i = 0; i < 4 && ret == TEST_OK; i++) {
		bool mmap_data = i & 1;
		struct synth_events text = {}, query = {};

		symbol_conf.no_buildid_mmap2 = i & 2;
		if (synthesize(&text, child, /*procmap_query=*/false, mmap_data, /*fill=*/0xaa) ||
		    synthesize(&query, child, /*procmap_query=*/true, mmap_data, /*fill=*/0x55)) {
			pr_debug("Synthesizing MMAP2 events failed\n");
			ret = TEST_FAIL;
		} else if (!has_mapping(&text, (u64)(uintptr_t)xonly) ||
			   !has_mapping(&query, (u64)(uintptr_t)xonly)) {
			pr_debug("Missing execute-only mapping at %p\n", xonly);
			ret = TEST_FAIL;
		} else {
			ret = compare(&text, &query, mmap_data);
		}
		synth_events__exit(&text);
		synth_events__exit(&query);
	}
	proc_map_timeout = saved_proc_map_timeout;
	symbol_conf.no_buildid_mmap2 = saved_no_buildid_mmap2;

	kill(child, SIGKILL);
	while (waitpid(child, NULL, 0) < 0 && errno == EINTR)
		;
	munmap(xonly, page_size);
	return ret;
}

DEFINE_SUITE("Synthesize MMAP2 events with PROCMAP_QUERY", synthesize_procmap_query);
