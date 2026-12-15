// SPDX-License-Identifier: GPL-2.0
/*
 * builtin-test.c
 *
 * Builtin regression testing command: ever growing number of sanity tests
 */
#include <ctype.h>
#include <fcntl.h>
#include <errno.h>
#ifdef HAVE_BACKTRACE_SUPPORT
#include <execinfo.h>
#endif
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "util/config.h"

#include <dirent.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/zalloc.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include <subcmd/exec-cmd.h>
#include <subcmd/parse-options.h>
#include <subcmd/run-command.h>

#include <sys/mman.h>

#include "builtin.h"
#include "color.h"
#include "config.h"
#include "debug.h"
#include "hist.h"
#include "intlist.h"
#include "string2.h"
#include "symbol.h"
#include "tests-scripts.h"
#include "tests.h"
#include "util/cap.h"
#include "util/event.h"
#include "util/mutex.h"
#include "util/rlimit.h"
#include "util/strbuf.h"
#include "util/term.h"

static const char *junit_filename;
static struct strbuf junit_xml_buf = STRBUF_INIT;

/*
 * Command line option to not fork the test running in the same process and
 * making them easier to debug.
 */
static bool dont_fork;
/* Fork the tests in parallel and wait for their completion. */
static bool sequential;
/* List what each test needs, set by the "requisites" subcommand. */
static bool list_requisites;
/* Number of times each test is run. */
static unsigned int runs_per_test = 1;
/* Number of lines to include in failure snippet. */
static unsigned int failure_snippet_lines = 10;
/* Timeout per test in seconds (0 for no timeout). */
static unsigned int test_timeout = 120;
/*
 * The tests mapping ring buffers take turns using their share of
 * kernel.perf_event_mlock_kb via this mutex, shared with the forked test
 * processes and robust so that a test killed while holding it doesn't leave
 * the budget locked, see mutex_init_pshared_robust().
 */
struct mlock_child_time {
	struct timespec start_time;
	bool started;
};

struct mlock_budget {
	struct mutex lock;
	size_t size;
	size_t nr_slots;
	size_t next_slot;
	struct mlock_child_time slots[];
};

static struct mlock_budget *mlock_budget;
const char *dso_to_test;
const char *test_objdump_path = "objdump";
static const char *workload_control;

/*
 * List of architecture specific tests. Not a weak symbol as the array length is
 * dependent on the initialization, as such GCC with LTO complains of
 * conflicting definitions with a weak symbol.
 */
#if defined(__i386__) || defined(__x86_64__) || defined(__aarch64__) || \
	defined(__powerpc64__) || defined(__riscv)
extern struct test_suite *arch_tests[];
#else
static struct test_suite *arch_tests[] = {
	NULL,
};
#endif

static struct test_suite *generic_tests[] = {
	&suite__vmlinux_matches_kallsyms,
	&suite__openat_syscall_event,
	&suite__openat_syscall_event_on_all_cpus,
	&suite__basic_mmap,
	&suite__mem,
	&suite__parse_events,
	&suite__uncore_event_sorting,
	&suite__expr,
	&suite__PERF_RECORD,
	&suite__pmu,
	&suite__pmu_events,
	&suite__hwmon_pmu,
	&suite__tool_pmu,
	&suite__dso_data,
	&suite__perf_evsel__roundtrip_name_test,
#ifdef HAVE_LIBTRACEEVENT
	&suite__perf_evsel__tp_sched_test,
	&suite__syscall_openat_tp_fields,
#endif
	&suite__hists_link,
	&suite__bp_signal,
	&suite__bp_signal_overflow,
	&suite__event_refresh,
	&suite__bp_accounting,
	&suite__wp,
	&suite__task_exit,
	&suite__sw_clock_freq,
	&suite__code_reading,
	&suite__sample_parsing,
	&suite__keep_tracking,
	&suite__parse_no_sample_id_all,
	&suite__hists_filter,
	&suite__mmap_thread_lookup,
	&suite__synthesize_procmap_query,
	&suite__thread_maps_share,
	&suite__thread_stack,
	&suite__hists_output,
	&suite__hists_cumulate,
#ifdef HAVE_LIBTRACEEVENT
	&suite__switch_tracking,
#endif
	&suite__fdarray__filter,
	&suite__fdarray__add,
	&suite__kmod_path__parse,
	&suite__thread_map,
	&suite__session_topology,
	&suite__thread_map_synthesize,
	&suite__thread_map_remove,
	&suite__cpu_map,
	&suite__synthesize_stat_config,
	&suite__synthesize_stat,
	&suite__synthesize_stat_round,
	&suite__event_update,
	&suite__event_times,
	&suite__backward_ring_buffer,
	&suite__sdt_event,
	&suite__is_printable_array,
	&suite__bitmap_print,
	&suite__perf_hooks,
	&suite__unit_number__scnprint,
	&suite__mem2node,
	&suite__time_utils,
	&suite__jit_write_elf,
	&suite__pfm,
	&suite__api_io,
	&suite__maps,
	&suite__demangle_java,
	&suite__demangle_ocaml,
	&suite__demangle_rust,
	&suite__parse_metric,
	&suite__pe_file_parsing,
	&suite__expand_cgroup_events,
	&suite__perf_time_to_tsc,
	&suite__dlfilter,
	&suite__sigtrap,
	&suite__event_groups,
	&suite__hybrid_merge,
	&suite__symbols,
	&suite__symbol_lazy,
	&suite__util,
	&suite__annotate_parse,
	&suite__subcmd_help,
	&suite__kallsyms_split,
	&suite__namespaces,
	&suite__cpuid_match,
	NULL,
};

static struct test_workload *workloads[] = {
	&workload__noploop,
	&workload__thloop,
	&workload__named_threads,
	&workload__leafloop,
	&workload__sqrtloop,
	&workload__brstack,
	&workload__datasym,
	&workload__landlock,
	&workload__traploop,
	&workload__branch_not_taken_loop,
	&workload__page_fault_loop,
	&workload__inlineloop,
	&workload__jitdump,
	&workload__context_switch_loop,
	&workload__deterministic,
	&workload__callchain,
	&workload__false_sharing,
	&workload__global_data,
	&workload__flex_array,
	&workload__regptr,

#ifdef HAVE_RUST_SUPPORT
	&workload__code_with_type,
#endif
};

struct workload_control {
	int ctl_fd;
	int ack_fd;
};

#define workloads__for_each(workload) \
	for (unsigned i = 0; i < ARRAY_SIZE(workloads) && ({ workload = workloads[i]; 1; }); i++)

#define test_suite__for_each_test_case(suite, idx)			\
	for (idx = 0; (suite)->test_cases && (suite)->test_cases[idx].name != NULL; idx++)

static void close_parent_fds(void)
{
	DIR *dir = opendir("/proc/self/fd");
	struct dirent *ent;

	while ((ent = readdir(dir))) {
		char *end;
		long fd;

		if (ent->d_type != DT_LNK)
			continue;

		if (!isdigit(ent->d_name[0]))
			continue;

		fd = strtol(ent->d_name, &end, 10);
		if (*end)
			continue;

		if (fd <= 3 || fd == dirfd(dir))
			continue;

		close(fd);
	}
	closedir(dir);
}

static void check_leaks(void)
{
	DIR *dir = opendir("/proc/self/fd");
	struct dirent *ent;
	int leaks = 0;

	while ((ent = readdir(dir))) {
		char path[PATH_MAX];
		char *end;
		long fd;
		ssize_t len;

		if (ent->d_type != DT_LNK)
			continue;

		if (!isdigit(ent->d_name[0]))
			continue;

		fd = strtol(ent->d_name, &end, 10);
		if (*end)
			continue;

		if (fd <= 3 || fd == dirfd(dir))
			continue;

		leaks++;
		len = readlinkat(dirfd(dir), ent->d_name, path, sizeof(path));
		if (len > 0 && (size_t)len < sizeof(path))
			path[len] = '\0';
		else
			strncpy(path, ent->d_name, sizeof(path));
		pr_err("Leak of file descriptor %s that opened: '%s'\n", ent->d_name, path);
	}
	closedir(dir);
	if (leaks)
		abort();
}

static int test_suite__num_test_cases(const struct test_suite *t)
{
	int num;

	test_suite__for_each_test_case(t, num);

	return num;
}

static const char *skip_reason(const struct test_suite *t, int test_case)
{
	if (!t->test_cases)
		return NULL;

	return t->test_cases[test_case >= 0 ? test_case : 0].skip_reason;
}

static const char *test_description(const struct test_suite *t, int test_case)
{
	if (t->test_cases && test_case >= 0)
		return t->test_cases[test_case].desc;

	return t->desc;
}

static test_fnptr test_function(const struct test_suite *t, int test_case)
{
	if (test_case <= 0)
		return t->test_cases[0].run_case;

	return t->test_cases[test_case].run_case;
}

static bool test_exclusive(const struct test_suite *t, int test_case)
{
	if (test_case <= 0)
		return t->test_cases[0].exclusive;

	return t->test_cases[test_case].exclusive;
}

static bool test_needs_mlock(const struct test_suite *t, int test_case)
{
	if (t->needs_mlock)
		return true;
	if (!t->test_cases || test_case < 0)
		return false;

	return t->test_cases[test_case].needs_mlock;
}

static void requisites__fprintf(FILE *fp, const struct test_suite *t, int test_case)
{
	bool needs_mlock, exclusive;

	if (test_case < 0)
		test_case = test_suite__num_test_cases(t) == 1 ? 0 : -1;

	if (test_case >= 0) {
		exclusive = test_exclusive(t, test_case);
		/* The catch-all implies every other requisite. */
		needs_mlock = test_needs_mlock(t, test_case) || exclusive;
	} else {
		exclusive = false;
		needs_mlock = t->needs_mlock;
	}

	if (!exclusive && !needs_mlock)
		return;

	fprintf(fp, " (");
	if (exclusive)
		fprintf(fp, "exclusive, ");
	fprintf(fp, "mlock)");
}

static bool perf_test__matches(const char *desc, int suite_num, int argc, const char *argv[])
{
	int i;

	if (argc == 0)
		return true;

	for (i = 0; i < argc; ++i) {
		char *end;
		long nr = strtoul(argv[i], &end, 10);

		if (*end == '\0') {
			if (nr == suite_num + 1)
				return true;
			continue;
		}

		if (strcasestr(desc, argv[i]))
			return true;
	}

	return false;
}

struct child_test {
	struct child_process process;
	struct test_suite *test;
	int suite_num;
	int test_case_num;
	struct strbuf err_output;
	int result;
	bool done;
	bool timed_out;
	bool sigkill_sent;
	struct timespec start_time;
	struct timespec end_time;
	struct timespec timeout_time;
	struct mlock_child_time *mlock_time;
};

static jmp_buf run_test_jmp_buf;

static void child_test_sig_handler(int sig)
{
#ifdef HAVE_BACKTRACE_SUPPORT
	void *stackdump[32];
	size_t stackdump_size;
#endif

	fprintf(stderr, "\n---- unexpected signal (%d) ----\n", sig);
#ifdef HAVE_BACKTRACE_SUPPORT
	stackdump_size = backtrace(stackdump, ARRAY_SIZE(stackdump));
	__dump_stack(stderr, stackdump, stackdump_size);
#endif
	siglongjmp(run_test_jmp_buf, sig);
}

static int run_test_case(struct child_test *child)
{
	return test_function(child->test, child->test_case_num)(child->test, child->test_case_num);
}

/* The thread safety analysis can't express a lock held conditionally. */
static int run_test_case_mlocked(struct child_test *child)
{
	int err;

	mutex_lock(&mlock_budget->lock);
	clock_gettime(CLOCK_MONOTONIC, &child->mlock_time->start_time);
	__atomic_store_n(&child->mlock_time->started, true, __ATOMIC_RELEASE);
	err = run_test_case(child);
	mutex_unlock(&mlock_budget->lock);

	return err;
}

/* Grace period between SIGTERM and SIGKILL for a timed out test. */
#define TEST_KILL_GRACE_SECS 1.0

static double timespec_diff_secs(const struct timespec *end, const struct timespec *start)
{
	return (end->tv_sec - start->tv_sec) + (end->tv_nsec - start->tv_nsec) / 1000000000.0;
}

/*
 * Reap subprocesses of the test, such as shell scripts running trap cleanup
 * handlers, for at most TEST_KILL_GRACE_SECS. The wait is bounded so that
 * subprocesses that ignore the signal can't hang the test, the parent kills
 * any that remain.
 */
static void wait_for_test_subprocesses(void)
{
	struct timespec start, now;

	clock_gettime(CLOCK_MONOTONIC, &start);
	for (;;) {
		pid_t pid = waitpid(-1, NULL, WNOHANG);

		if (pid > 0)
			continue;
		if (pid < 0 && errno != EINTR)
			break; /* ECHILD, no subprocesses remain. */
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (timespec_diff_secs(&now, &start) >= TEST_KILL_GRACE_SECS)
			break;
		usleep(10 * 1000);
	}
}

static int run_test_child(struct child_process *process)
{
	const int signals[] = {
		SIGABRT, SIGBUS, SIGFPE, SIGILL, SIGINT, SIGPIPE, SIGQUIT, SIGSEGV, SIGTERM,
	};
	struct child_test *child = container_of(process, struct child_test, process);
	int err, sig;

	/*
	 * Place the forked test into its own process group (pgid == pid) so
	 * that any subprocesses it spawns (e.g. shell tests running via
	 * system() and their child perf/workload processes) inherit this
	 * process group. On timeout or interruption, signaling -pid kills the
	 * entire test process tree without leaving orphaned background
	 * processes or affecting the parent perf process and other tests.
	 */
	setpgid(0, 0);
	close_parent_fds();

	sig = sigsetjmp(run_test_jmp_buf, 1);
	if (sig) {
		/* Received signal. */
		err = TEST_FAIL;
		goto err_out;
	}

	for (size_t i = 0; i < ARRAY_SIZE(signals); i++)
		signal(signals[i], child_test_sig_handler);

	pr_debug("---- start ----\n");
	pr_debug("test child forked, pid %d\n", getpid());

	if (child->mlock_time)
		err = run_test_case_mlocked(child);
	else
		err = run_test_case(child);

	pr_debug("---- end(%d) ----\n", err);

	check_leaks();
err_out:
	/*
	 * SIGTERM and SIGINT are sent by the parent to the whole process group,
	 * on timeout or interruption, so subprocesses were also signaled. Give
	 * them a chance to finish cleaning up before restoring SIG_DFL. Other
	 * failures don't signal subprocesses so don't wait for them.
	 */
	if (sig == SIGTERM || sig == SIGINT) {
		signal(SIGTERM, SIG_IGN);
		signal(SIGINT, SIG_IGN);
		wait_for_test_subprocesses();
	}
	for (size_t i = 0; i < ARRAY_SIZE(signals); i++)
		signal(signals[i], SIG_DFL);
	fflush(NULL);
	return -err;
}

#define TEST_RUNNING -4

static struct pollfd *global_pfds;
static size_t *global_pfd_indices;
static unsigned int summary_tests_passed;
static unsigned int summary_subtests_passed;
static unsigned int summary_tests_skipped;
static unsigned int summary_tests_timed_out;
static unsigned int summary_tests_failed;
static struct strbuf summary_timed_out_tests_buf = STRBUF_INIT;
static struct strbuf summary_failed_tests_buf = STRBUF_INIT;

static int strbuf_addstr_safe(struct strbuf *sb, const char *s);
static int __printf(2, 3) strbuf_addf_safe(struct strbuf *sb, const char *fmt, ...);

static char *xml_escape(const char *str)
{
	struct strbuf buf = STRBUF_INIT;
	const unsigned char *p;
	char *res;

	if (!str)
		return strdup("");

	for (p = (const unsigned char *)str; *p; p++) {
		unsigned char c = *p;
		int err = 0;

		if (c == '&') {
			err = strbuf_addstr(&buf, "&amp;");
		} else if (c == '<') {
			err = strbuf_addstr(&buf, "&lt;");
		} else if (c == '>') {
			err = strbuf_addstr(&buf, "&gt;");
		} else if (c == '"') {
			err = strbuf_addstr(&buf, "&quot;");
		} else if (c == '\'') {
			err = strbuf_addstr(&buf, "&apos;");
		} else if ((c >= 0x20 && c <= 0x7e) || c == '\n' || c == '\t') {
			err = strbuf_addch(&buf, c);
		} else if (c >= 0xc2 && c <= 0xdf && (p[1] & 0xc0) == 0x80) {
			err = strbuf_add(&buf, p, 2);
			p += 1;
		} else if (c >= 0xe0 && c <= 0xef &&
			   (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80) {
			unsigned int cp = ((c & 0x0f) << 12) |
					  ((p[1] & 0x3f) << 6) |
					  (p[2] & 0x3f);

			if (cp >= 0x800 &&
			    (cp < 0xd800 || (cp >= 0xe000 && cp <= 0xfffd))) {
				err = strbuf_add(&buf, p, 3);
				p += 2;
			}
		} else if (c >= 0xf0 && c <= 0xf4 &&
			   (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80 &&
			   (p[3] & 0xc0) == 0x80) {
			unsigned int cp = ((c & 0x07) << 18) |
					  ((p[1] & 0x3f) << 12) |
					  ((p[2] & 0x3f) << 6) |
					  (p[3] & 0x3f);

			if (cp >= 0x10000 && cp <= 0x10ffff) {
				err = strbuf_add(&buf, p, 4);
				p += 3;
			}
		}
		if (err < 0) {
			strbuf_release(&buf);
			return NULL;
		}
	}
	res = strbuf_detach(&buf, NULL);
	return res ? res : strdup("");
}

static int get_term_width(void)
{
	struct winsize ws;
	int cols = 80;
	int term_width;

	/*
	 * If output is redirected to a file or piped, we don't need to wrap
	 * or truncate at all. Use a massive virtually infinite terminal width
	 * so descriptions are printed in full.
	 */
	if (!isatty(fileno(debug_file())))
		return 10000;

	get_term_dimensions(&ws);
	if (ws.ws_col > 0)
		cols = ws.ws_col;

	/*
	 * Limit description width to fit on a single line. We subtract 35
	 * columns of headroom to allocate space for:
	 * - The suite index prefix: e.g. " 10.100:" (8 characters) plus 1 space separator.
	 * - The trailing colon (1 character) and space before status (1 character).
	 * - The longest status results: e.g. "Skip (some metrics failed)" (26 characters)
	 *   or "Running (XX active)" (20 characters).
	 *
	 * A minimum description width of 10 is enforced to ensure names are
	 * legible even on very narrow consoles.
	 */
	term_width = cols - 35;
	if (term_width < 10)
		term_width = 10;

	return term_width;
}

static int get_max_desc_width(int width)
{
	int term_width = get_term_width();

	return width > term_width ? term_width : width;
}

static void append_junit_testcase(const char *classname, const char *testname,
				  int result, const char *skip_msg,
				  const char *err_output, double elapsed)
{
	char *escaped_err = xml_escape(err_output);
	char *escaped_class = xml_escape(classname);
	char *escaped_test = xml_escape(testname);

	if (!escaped_err || !escaped_class || !escaped_test)
		goto out;

	if (result == TEST_OK) {
		strbuf_addf(&junit_xml_buf,
			    "    <testcase classname=\"%s\" name=\"%s\" time=\"%.2f\"/>\n",
			    escaped_class, escaped_test, elapsed);
		goto out;
	}

	strbuf_addf(&junit_xml_buf,
		    "    <testcase classname=\"%s\" name=\"%s\" time=\"%.2f\">\n",
		    escaped_class, escaped_test, elapsed);
	if (result == TEST_TIMEOUT) {
		if (err_output && *err_output) {
			strbuf_addf(&junit_xml_buf,
				    "      <error message=\"TIMEOUT\" type=\"timeout\">\n%s\n      </error>\n",
				    escaped_err);
		} else {
			strbuf_addstr(&junit_xml_buf,
				      "      <error message=\"TIMEOUT\" type=\"timeout\"/>\n");
		}
	} else if (result != TEST_SKIP) {
		if (err_output && *err_output) {
			strbuf_addf(&junit_xml_buf,
				    "      <failure message=\"FAILED\" type=\"failure\">\n%s\n      </failure>\n",
				    escaped_err);
		} else {
			strbuf_addstr(&junit_xml_buf,
				      "      <failure message=\"FAILED\" type=\"failure\"/>\n");
		}
	} else {
		char *escaped_reason = xml_escape(skip_msg ? skip_msg : "Skip");

		if (escaped_reason) {
			if (err_output && *err_output) {
				strbuf_addf(&junit_xml_buf,
					    "      <skipped message=\"%s\">\n%s\n      </skipped>\n",
					    escaped_reason, escaped_err);
			} else {
				strbuf_addf(&junit_xml_buf,
					    "      <skipped message=\"%s\"/>\n",
					    escaped_reason);
			}
			free(escaped_reason);
		}
	}
	strbuf_addstr(&junit_xml_buf, "    </testcase>\n");
out:
	free(escaped_err);
	free(escaped_class);
	free(escaped_test);
}

static int print_test_result(struct test_suite *t, int curr_suite, int curr_test_case,
			     int result, int width, int running,
			     const char *err_output, double elapsed)
{
	int pad_width = get_max_desc_width(width);
	int term_width = get_term_width();

	if (test_suite__num_test_cases(t) > 1) {
		char prefix[32];
		int len = snprintf(prefix, sizeof(prefix), "%3d.%1d:",
				   curr_suite + 1, curr_test_case + 1);
		int pad = len >= 4 ? pad_width + 4 - len : pad_width;
		int trunc = len >= 4 ? term_width + 4 - len : term_width;

		pr_info("%s %-*.*s:", prefix, pad, trunc,
			test_description(t, curr_test_case));
	} else {
		pr_info("%3d: %-*.*s:", curr_suite + 1, pad_width, term_width,
			test_description(t, curr_test_case));
	}

	switch (result) {
	case TEST_RUNNING:
		color_fprintf(debug_file(), PERF_COLOR_YELLOW, " Running (%d active)\n", running);
		break;
	case TEST_OK:
		if (test_suite__num_test_cases(t) > 1)
			summary_subtests_passed++;
		else
			summary_tests_passed++;
		pr_info(" Ok\n");
		break;
	case TEST_SKIP: {
		const char *reason = skip_reason(t, curr_test_case);

		summary_tests_skipped++;
		if (reason)
			color_fprintf(debug_file(), PERF_COLOR_YELLOW, " Skip (%s)\n", reason);
		else
			color_fprintf(debug_file(), PERF_COLOR_YELLOW, " Skip\n");
	}
		break;
	case TEST_TIMEOUT:
		summary_tests_timed_out++;
		if (test_suite__num_test_cases(t) > 1)
			strbuf_addf_safe(&summary_timed_out_tests_buf, "  %3d.%1d: %s\n",
					 curr_suite + 1, curr_test_case + 1,
					 test_description(t, curr_test_case));
		else
			strbuf_addf_safe(&summary_timed_out_tests_buf, "  %3d: %s\n",
					 curr_suite + 1,
					 test_description(t, curr_test_case));
		color_fprintf(debug_file(), PERF_COLOR_RED, " TIMEOUT!\n");
		break;
	case TEST_FAIL:
	default:
		summary_tests_failed++;
		if (test_suite__num_test_cases(t) > 1)
			strbuf_addf_safe(&summary_failed_tests_buf, "  %3d.%1d: %s\n",
				    curr_suite + 1, curr_test_case + 1,
				    test_description(t, curr_test_case));
		else
			strbuf_addf_safe(&summary_failed_tests_buf, "  %3d: %s\n",
				    curr_suite + 1,
				    test_description(t, curr_test_case));
		color_fprintf(debug_file(), PERF_COLOR_RED, " FAILED!\n");
		break;
	}

	if (junit_filename && result != TEST_RUNNING) {
		append_junit_testcase(t->desc, test_description(t, curr_test_case),
				      result, skip_reason(t, curr_test_case),
				      err_output, elapsed);
	}

	return 0;
}

static const char * const fail_keywords[] = {
	"error", "fail", "segv", "abort",
	"signal", "fatal", "panic", "corrupt", "timeout", NULL
};

static const char *find_next_keyword(const char *str, size_t max_len, size_t *kw_len)
{
	const char *best = NULL;
	size_t best_len = 0;
	int k;

	for (k = 0; fail_keywords[k]; k++) {
		const char *s = str;
		size_t len = strlen(fail_keywords[k]);

		while ((size_t)(s - str) + len <= max_len) {
			size_t i;

			if (best && s >= best)
				break;

			for (i = 0; i < len; i++) {
				if (tolower(s[i]) != fail_keywords[k][i])
					break;
			}
			if (i == len) {
				if (!best || s < best) {
					best = s;
					best_len = len;
				}
				break;
			}
			s++;
		}
	}
	if (best) {
		*kw_len = best_len;
		return best;
	}
	return NULL;
}

static void print_line_highlighted(FILE *fp, const char *line, size_t len)
{
	const char *s = line;

	while (len > 0) {
		size_t kw_len = 0;
		const char *match = find_next_keyword(s, len, &kw_len);

		if (!match) {
			fwrite(s, 1, len, fp);
			break;
		}
		if (match > s)
			fwrite(s, 1, match - s, fp);
		if (perf_use_color_default)
			fprintf(fp, "%s", PERF_COLOR_RED);
		fwrite(match, 1, kw_len, fp);
		if (perf_use_color_default)
			fprintf(fp, "%s", PERF_COLOR_RESET);

		len -= (match + kw_len) - s;
		s = match + kw_len;
	}
}


static bool is_blank_line(const char *line, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (!isspace((unsigned char)line[i]))
			return false;
	}
	return true;
}

static bool is_stack_line(const char *line, size_t len)
{
	size_t i = 0;

	while (i < len && isspace((unsigned char)line[i]))
		i++;
	return i + 1 < len && line[i] == '#' && isdigit((unsigned char)line[i + 1]);
}

static bool is_ignorable_snippet_line(const char *line, size_t len)
{
	return is_blank_line(line, len) || is_stack_line(line, len);
}

static bool has_non_blank_between(const char **lines, const size_t *line_lens,
				  size_t start, size_t end)
{
	for (size_t j = start + 1; j < end; j++) {
		if (!is_blank_line(lines[j], line_lens[j]))
			return true;
	}
	return false;
}

static void pick_snippet_line(bool *pick, size_t idx, unsigned int *picked_count)
{
	if (!pick[idx] && *picked_count < failure_snippet_lines) {
		pick[idx] = true;
		(*picked_count)++;
	}
}

static void print_test_failure_snippet(FILE *fp, const char *buf)
{
	size_t num_lines = 0;
	size_t max_lines = 128;
	const char **lines = calloc(max_lines, sizeof(const char *));
	size_t *line_lens = calloc(max_lines, sizeof(size_t));
	const char *s = buf;
	size_t i;
	unsigned int picked_count = 0;
	bool *pick;
	int last_printed = -1;

	if (!lines || !line_lens) {
		free(lines); free(line_lens);
		fprintf(fp, "%s", buf);
		return;
	}

	while (*s) {
		const char *eol = strchr(s, '\n');
		size_t len;

		if (eol)
			len = eol - s + 1;
		else
			len = strlen(s);

		if (num_lines == max_lines) {
			const char **new_lines;
			size_t *new_lens;

			max_lines *= 2;
			new_lines = realloc(lines, max_lines * sizeof(const char *));
			if (!new_lines) {
				free(lines); free(line_lens);
				fprintf(fp, "%s", buf);
				return;
			}
			lines = new_lines;

			new_lens = realloc(line_lens, max_lines * sizeof(size_t));
			if (!new_lens) {
				free(lines); free(line_lens);
				fprintf(fp, "%s", buf);
				return;
			}
			line_lens = new_lens;
		}
		lines[num_lines] = s;
		line_lens[num_lines] = len;
		num_lines++;
		s += len;
	}

	if (num_lines <= failure_snippet_lines) {
		for (i = 0; i < num_lines; i++)
			print_line_highlighted(fp, lines[i], line_lens[i]);
		free(lines); free(line_lens);
		return;
	}

	pick = calloc(num_lines, sizeof(bool));
	if (!pick) {
		for (i = 0; i < num_lines; i++)
			print_line_highlighted(fp, lines[i], line_lens[i]);
		free(lines); free(line_lens);
		return;
	}

	/* Pass 0: Always pick the very first line */
	if (num_lines > 0)
		pick_snippet_line(pick, 0, &picked_count);

	/* Pass 1: Pick lines with failure keywords from start (Highest Priority) */
	for (i = 0; i < num_lines && picked_count < failure_snippet_lines; i++) {
		size_t dummy;

		if (is_ignorable_snippet_line(lines[i], line_lens[i]))
			continue;
		if (!find_next_keyword(lines[i], line_lens[i], &dummy))
			continue;

		pick_snippet_line(pick, i, &picked_count);
		/*
		 * For unexpected signals, prioritize the preceding non-blank
		 * line showing where the test had run to before the signal.
		 */
		if (!strncmp(lines[i], "---- unexpected signal", 22)) {
			size_t j = i;

			while (j > 0) {
				j--;
				if (!is_ignorable_snippet_line(lines[j], line_lens[j])) {
					pick_snippet_line(pick, j, &picked_count);
					break;
				}
			}
		}
		/* Prioritize getting the immediate next line for context */
		if (i + 1 < num_lines &&
		    !is_ignorable_snippet_line(lines[i + 1], line_lens[i + 1]))
			pick_snippet_line(pick, i + 1, &picked_count);
	}

	/*
	 * Pass 2: Fill remaining quota from the end backwards, skipping blank
	 * and stack trace lines so trailing test progress is shown instead of
	 * outermost stack frames like main/_start.
	 */
	i = num_lines;
	while (i > 0 && picked_count < failure_snippet_lines) {
		i--;
		if (!is_ignorable_snippet_line(lines[i], line_lens[i]))
			pick_snippet_line(pick, i, &picked_count);
	}

	/* Pass 3: Fallback to top stack frames if quota remains */
	for (i = 0; i < num_lines && picked_count < failure_snippet_lines; i++) {
		if (!is_blank_line(lines[i], line_lens[i]))
			pick_snippet_line(pick, i, &picked_count);
	}

	for (i = 0; i < num_lines; i++) {
		if (!pick[i])
			continue;
		if (last_printed != -1 &&
		    has_non_blank_between(lines, line_lens, last_printed, i)) {
			if (perf_use_color_default)
				fprintf(fp, "%s...%s\n", PERF_COLOR_BLUE, PERF_COLOR_RESET);
			else
				fprintf(fp, "...\n");
		}
		print_line_highlighted(fp, lines[i], line_lens[i]);
		last_printed = i;
	}

	free(pick);
	free(lines);
	free(line_lens);
}

static void kill_child_process(pid_t pid, int sig)
{
	if (kill(-pid, sig) < 0)
		kill(pid, sig);
}

static bool child_test__started(const struct child_test *child, struct timespec *start_time)
{
	if (child->mlock_time) {
		if (!__atomic_load_n(&child->mlock_time->started, __ATOMIC_ACQUIRE))
			return false;
		*start_time = child->mlock_time->start_time;
		return true;
	}
	*start_time = child->start_time;
	return true;
}

static double child_test__elapsed_secs(const struct child_test *child,
				       const struct timespec *end_time)
{
	struct timespec start_time;

	if (!child_test__started(child, &start_time))
		start_time = child->start_time;
	return timespec_diff_secs(end_time, &start_time);
}

static void check_child_timeout(struct child_test *child, const struct timespec *now)
{
	pid_t pid;

	/*
	 * Once the test process has exited, kill_timed_out_group() handles any
	 * remaining members of the process group before the test is reaped.
	 */
	if (!test_timeout || !child || child->done || child->process.finished)
		return;

	pid = child->process.pid;
	if (pid <= 0)
		return;

	if (!child->timed_out) {
		struct timespec start_time;

		if (!child_test__started(child, &start_time))
			return;

		if (timespec_diff_secs(now, &start_time) >= test_timeout) {
			child->timed_out = true;
			child->timeout_time = *now;
			pr_debug3("Timeout (%us) for test %d.%d (pid %d), sending SIGTERM\n",
				  test_timeout, child->suite_num + 1,
				  child->test_case_num + 1, pid);
			kill_child_process(pid, SIGTERM);
		}
	} else if (!child->sigkill_sent) {
		if (timespec_diff_secs(now, &child->timeout_time) >= TEST_KILL_GRACE_SECS) {
			child->sigkill_sent = true;
			pr_debug3("Sending SIGKILL to timed out test %d.%d (pid %d)\n",
				  child->suite_num + 1, child->test_case_num + 1, pid);
			kill_child_process(pid, SIGKILL);
		}
	}
}

/*
 * Kill subprocesses of a timed out test that outlived the test process, such
 * as ones that ignored SIGTERM. Must be called after check_if_command_finished()
 * reports the test process exited (/proc/<pid>/status state 'Z' on Linux) but
 * before finish_command() reaps it. The unreaped (zombie) test process still
 * holds its pid as the process group ID, so the ID can't be reused and
 * signaling -pid can't hit an unrelated group. If check_if_command_finished()
 * fell back to waitpid() and already reaped the process, process.finished is
 * set and signaling -pid is skipped as the PGID is no longer reserved.
 */
static void kill_timed_out_group(struct child_test *child)
{
	if (!child->timed_out || child->process.finished || child->process.pid <= 0)
		return;

	pr_debug3("Sending SIGKILL to remaining processes of timed out test %d.%d (pgid %d)\n",
		  child->suite_num + 1, child->test_case_num + 1, child->process.pid);
	kill(-child->process.pid, SIGKILL);
}

/*
 * Reaping a test process frees its pid, and so its process group ID, for
 * reuse. SIGINT and SIGTERM are blocked while a test process may be reaped so
 * that cmd_test_sig_handler() can't run between the reap and the update of
 * process.finished/pid, and then signal a reused pid or process group.
 */
static void block_term_signals(sigset_t *oldset)
{
	sigset_t set;

	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	sigprocmask(SIG_BLOCK, &set, oldset);
}

static int test_command_finished(struct child_test *child)
{
	sigset_t oldset;
	int ret;

	block_term_signals(&oldset);
	ret = check_if_command_finished(&child->process);
	sigprocmask(SIG_SETMASK, &oldset, NULL);
	return ret;
}

static int reap_child_test(struct child_test *child)
{
	sigset_t oldset;
	int ret;

	block_term_signals(&oldset);
	kill_timed_out_group(child);
	ret = finish_command(&child->process);
	child->process.pid = 0;
	sigprocmask(SIG_SETMASK, &oldset, NULL);
	return child->timed_out ? TEST_TIMEOUT : ret;
}

static void finish_test(struct child_test **child_tests, int running_test, int child_test_num,
		int width, int *last_suite_printed)
{
	struct child_test *child_test = child_tests[running_test];
	struct test_suite *t;
	int curr_suite, curr_test_case, err;
	bool err_done = false;
	struct strbuf err_output = STRBUF_INIT;
	int last_running = -1;
	int ret;
	struct timespec end_time;
	double elapsed;
	width = get_max_desc_width(width);

	if (child_test == NULL) {
		/* Test wasn't started. */
		return;
	}
	t = child_test->test;
	curr_suite = child_test->suite_num;
	curr_test_case = child_test->test_case_num;
	err = child_test->process.err;
	/*
	 * For test suites with subtests, display the suite name ahead of the
	 * sub test names.
	 */
	if (test_suite__num_test_cases(t) > 1 && *last_suite_printed != curr_suite)
		pr_info("%3d: %-*.*s:\n", curr_suite + 1, width, width,
			test_description(t, -1));
	*last_suite_printed = curr_suite;

	/*
	 * Busy loop reading from the child's stdout/stderr that are set to be
	 * non-blocking until EOF.
	 */
	if (err >= 0)
		fcntl(err, F_SETFL, O_NONBLOCK);
	if (verbose > 1) {
		if (test_suite__num_test_cases(t) > 1)
			pr_info("%3d.%1d: %s:\n", curr_suite + 1, curr_test_case + 1,
				test_description(t, curr_test_case));
		else
			pr_info("%3d: %s:\n", curr_suite + 1, test_description(t, -1));
	}
	while (!err_done) {
		struct pollfd pfds[1] = {
			{ .fd = err,
			  .events = POLLIN | POLLERR | POLLHUP | POLLNVAL,
			},
		};
		if (test_timeout > 0) {
			struct timespec now;

			clock_gettime(CLOCK_MONOTONIC, &now);
			check_child_timeout(child_test, &now);
		}
		if (perf_use_color_default) {
			int running = 0;

			for (int y = running_test; y < child_test_num; y++) {
				if (child_tests[y] == NULL)
					continue;
				if (test_command_finished(child_tests[y]) == 0)
					running++;
			}
			if (running != last_running) {
				if (last_running != -1) {
					/*
					 * Erase "Running (.. active)" line
					 * printed before poll/sleep.
					 */
					fprintf(debug_file(), PERF_COLOR_DELETE_LINE);
				}
				print_test_result(t, curr_suite, curr_test_case, TEST_RUNNING,
						  width, running, NULL, 0.0);
				last_running = running;
			}
		}

		err_done = true;
		if (err <= 0) {
			/* No child stderr to poll, sleep for 10ms for child to complete. */
			usleep(10 * 1000);
		} else {
			/* Poll to avoid excessive spinning, timeout set for 100ms. */
			poll(pfds, ARRAY_SIZE(pfds), /*timeout=*/100);
			if (pfds[0].revents) {
				char buf[512];
				ssize_t len;

				len = read(err, buf, sizeof(buf) - 1);

				if (len > 0) {
					err_done = false;
					buf[len] = '\0';
					strbuf_addstr_safe(&err_output, buf);
				} else if (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) {
					close(err);
					err = -1;
					child_test->process.err = -1;
				}
			}
		}
		if (err_done || child_test->timed_out)
			err_done = test_command_finished(child_test);
	}
	if (perf_use_color_default && last_running != -1) {
		/* Erase "Running (.. active)" line printed before poll/sleep. */
		fprintf(debug_file(), PERF_COLOR_DELETE_LINE);
	}
	/*
	 * Clean up child process before draining the pipe so that any
	 * surviving subprocesses in a timed out test's process group are
	 * killed by kill_timed_out_group() before reading until EOF.
	 */
	ret = reap_child_test(child_test);
	/* Drain any remaining data from the pipe. */
	if (err >= 0) {
		char buf[512];
		ssize_t len;

		while ((len = read(err, buf, sizeof(buf) - 1)) > 0) {
			buf[len] = '\0';
			strbuf_addstr_safe(&err_output, buf);
		}
	}
	if (child_test->err_output.len > 0) {
		struct strbuf merged = STRBUF_INIT;

		if (child_test->err_output.buf)
			strbuf_addstr_safe(&merged, child_test->err_output.buf);
		if (err_output.buf)
			strbuf_addstr_safe(&merged, err_output.buf);
		strbuf_release(&err_output);
		err_output = merged;
	}
	if (verbose > 1)
		fprintf(stderr, "%s", err_output.buf);
	else if (verbose == 1 && (ret == TEST_FAIL || ret == TEST_TIMEOUT))
		print_test_failure_snippet(stderr, err_output.buf);

	clock_gettime(CLOCK_MONOTONIC, &end_time);
	elapsed = child_test__elapsed_secs(child_test, &end_time);

	print_test_result(t, curr_suite, curr_test_case, ret, width, /*running=*/0,
			  err_output.buf, elapsed);
	strbuf_release(&err_output);
	strbuf_release(&child_test->err_output);
	if (err > 0)
		close(err);
	zfree(&child_tests[running_test]);
}

static int strbuf_addstr_safe(struct strbuf *sb, const char *s)
{
	sigset_t set, oldset;
	int ret;

	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	pthread_sigmask(SIG_BLOCK, &set, &oldset);
	ret = strbuf_addstr(sb, s);
	pthread_sigmask(SIG_SETMASK, &oldset, NULL);
	return ret;
}

static int __printf(2, 3) strbuf_addf_safe(struct strbuf *sb, const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	int len;
	sigset_t set, oldset;
	int ret;

	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	sigprocmask(SIG_BLOCK, &set, &oldset);

	va_start(ap, fmt);
	len = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);

	if (len < 0) {
		sigprocmask(SIG_SETMASK, &oldset, NULL);
		return len;
	}
	if ((size_t)len >= sizeof(buf)) {
		char *dynamic_buf = malloc(len + 1);

		if (!dynamic_buf) {
			sigprocmask(SIG_SETMASK, &oldset, NULL);
			return -ENOMEM;
		}
		va_start(ap, fmt);
		vsnprintf(dynamic_buf, len + 1, fmt, ap);
		va_end(ap);
		ret = strbuf_addstr(sb, dynamic_buf);
		free(dynamic_buf);
	} else {
		ret = strbuf_addstr(sb, buf);
	}

	sigprocmask(SIG_SETMASK, &oldset, NULL);
	return ret;
}

static void drain_child_process_err(struct child_test *child)
{
	char buf[512];
	ssize_t len;

	while ((len = read(child->process.err, buf, sizeof(buf) - 1)) > 0) {
		buf[len] = '\0';
		strbuf_addstr_safe(&child->err_output, buf);
	}
}

static void handle_child_pipe_activity(struct child_test *child, short revents)
{
	if (!revents)
		return;

	if (child->timed_out && test_command_finished(child))
		return;

	drain_child_process_err(child);
	/*
	 * If the child closed its end of the pipe (EOF) or encountered
	 * an error, close the file descriptor immediately and set it
	 * to -1. This removes it from the pfds array for subsequent
	 * iterations, preventing a tight CPU busy-loop while waiting
	 * for the process itself to exit.
	 */
	if (revents & (POLLHUP | POLLERR | POLLNVAL)) {
		close(child->process.err);
		child->process.err = -1;
	}
}

static int finish_tests_parallel(struct child_test **child_tests, size_t num_tests, int width,
				 int *last_suite_printed)
{
	size_t next_to_print = 0;
	struct pollfd *pfds;
	size_t *pfd_indices;
	size_t num_pfds = 0;
	int last_running = -1;
	size_t i;
	sigset_t set, oldset;

	width = get_max_desc_width(width);

	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);

	pthread_sigmask(SIG_BLOCK, &set, &oldset);
	global_pfds = calloc(num_tests, sizeof(*pfds));
	global_pfd_indices = calloc(num_tests, sizeof(*pfd_indices));
	pfds = global_pfds;
	pfd_indices = global_pfd_indices;
	if (!pfds || !pfd_indices) {
		free(pfds);
		free(pfd_indices);
		global_pfds = NULL;
		global_pfd_indices = NULL;
		pthread_sigmask(SIG_SETMASK, &oldset, NULL);
		return -ENOMEM;
	}
	pthread_sigmask(SIG_SETMASK, &oldset, NULL);

	for (i = 0; i < num_tests; i++) {
		struct child_test *child = child_tests[i];

		if (!child)
			continue;
		strbuf_init(&child->err_output, 0);
		if (child->process.err >= 0)
			fcntl(child->process.err, F_SETFL, O_NONBLOCK);
	}

	while (next_to_print < num_tests) {
		size_t running_count = 0;
		size_t p;
		struct timespec now;

		while (next_to_print < num_tests &&
		       (!child_tests[next_to_print] || child_tests[next_to_print]->done))
			next_to_print++;

		if (next_to_print >= num_tests)
			break;

		num_pfds = 0;
		if (test_timeout > 0)
			clock_gettime(CLOCK_MONOTONIC, &now);

		for (i = next_to_print; i < num_tests; i++) {
			struct child_test *child = child_tests[i];

			if (!child || child->done)
				continue;

			if (test_timeout > 0)
				check_child_timeout(child, &now);

			if (!test_command_finished(child))
				running_count++;

			if (child->process.err >= 0) {
				pfds[num_pfds].fd = child->process.err;
				pfds[num_pfds].events = POLLIN | POLLERR | POLLHUP | POLLNVAL;
				pfd_indices[num_pfds] = i;
				num_pfds++;
			}
		}

		if (perf_use_color_default && running_count != (size_t)last_running) {
			struct child_test *next_child = child_tests[next_to_print];

			if (last_running != -1)
				fprintf(debug_file(), PERF_COLOR_DELETE_LINE);

			if (next_child) {
				if (test_suite__num_test_cases(next_child->test) > 1 &&
				    *last_suite_printed != next_child->suite_num) {
					pr_info("%3d: %-*.*s:\n",
						next_child->suite_num + 1,
						width, width,
						test_description(
							next_child->test, -1));
					*last_suite_printed = next_child->suite_num;
				}
				print_test_result(next_child->test, next_child->suite_num,
						  next_child->test_case_num, TEST_RUNNING, width,
						  running_count, NULL, 0.0);
			}
			last_running = running_count;
		}

		if (num_pfds == 0) {
			if (running_count > 0)
				usleep(10 * 1000);
		} else {
			int pret = poll(pfds, num_pfds, 100);

			if (pret > 0) {
				for (p = 0; p < num_pfds; p++) {
					size_t idx = pfd_indices[p];

					handle_child_pipe_activity(child_tests[idx],
								   pfds[p].revents);
				}
			}
		}

		for (i = next_to_print; i < num_tests; i++) {
			struct child_test *child = child_tests[i];

			if (!child || child->done)
				continue;

			if (test_command_finished(child)) {
				child->result = reap_child_test(child);
				if (child->process.err >= 0) {
					drain_child_process_err(child);
					close(child->process.err);
					child->process.err = -1;
				}
				clock_gettime(CLOCK_MONOTONIC, &child->end_time);
				child->done = true;
			}
		}

		while (next_to_print < num_tests) {
			struct child_test *child = child_tests[next_to_print];
			double elapsed;

			if (!child) {
				next_to_print++;
				continue;
			}
			if (!child->done)
				break;

			if (perf_use_color_default && last_running != -1) {
				fprintf(debug_file(), PERF_COLOR_DELETE_LINE);
				last_running = -1;
			}

			if (test_suite__num_test_cases(child->test) > 1 &&
			    *last_suite_printed != child->suite_num) {
				pr_info("%3d: %-*.*s:\n", child->suite_num + 1,
					width, width,
					test_description(child->test, -1));
			}
			*last_suite_printed = child->suite_num;

			if (verbose > 1) {
				if (test_suite__num_test_cases(child->test) > 1) {
					pr_info("%3d.%1d: %s:\n", child->suite_num + 1,
						child->test_case_num + 1,
						test_description(child->test,
								 child->test_case_num));
				} else {
					pr_info("%3d: %s:\n", child->suite_num + 1,
						test_description(child->test, -1));
				}
			}

			if (verbose > 1)
				fprintf(stderr, "%s", child->err_output.buf);
			else if (verbose == 1 &&
				 (child->result == TEST_FAIL || child->result == TEST_TIMEOUT))
				print_test_failure_snippet(stderr, child->err_output.buf);

			elapsed = child_test__elapsed_secs(child, &child->end_time);

			print_test_result(child->test, child->suite_num, child->test_case_num,
					  child->result, width, 0, child->err_output.buf, elapsed);
			pthread_sigmask(SIG_BLOCK, &set, &oldset);
			strbuf_release(&child->err_output);
			child_tests[next_to_print] = NULL;
			zfree(&child);
			pthread_sigmask(SIG_SETMASK, &oldset, NULL);
			next_to_print++;
		}
	}

	pthread_sigmask(SIG_BLOCK, &set, &oldset);
	free(global_pfds);
	free(global_pfd_indices);
	global_pfds = NULL;
	global_pfd_indices = NULL;
	pthread_sigmask(SIG_SETMASK, &oldset, NULL);
	return 0;
}

static int start_test(struct test_suite *test, int curr_suite, int curr_test_case,
		struct child_test **child, int width, int pass, int *last_suite_printed)
{
	int err;

	*child = NULL;
	if (dont_fork) {
		if (pass == 1) {
			struct timespec start_time, end_time;
			double elapsed;

			if (test_suite__num_test_cases(test) > 1 &&
			    *last_suite_printed != curr_suite) {
				int hdr_width = get_max_desc_width(width);

				pr_info("%3d: %-*.*s:\n", curr_suite + 1,
					hdr_width, hdr_width,
					test_description(test, -1));
			}
			*last_suite_printed = curr_suite;
			clock_gettime(CLOCK_MONOTONIC, &start_time);
			pr_debug("--- start ---\n");
			err = test_function(test, curr_test_case)(test, curr_test_case);
			pr_debug("---- end ----\n");
			clock_gettime(CLOCK_MONOTONIC, &end_time);
			elapsed = (end_time.tv_sec - start_time.tv_sec) +
				  (end_time.tv_nsec - start_time.tv_nsec) / 1000000000.0;
			print_test_result(test, curr_suite, curr_test_case, err, width,
					  /*running=*/0, NULL, elapsed);
		}
		return 0;
	}
	if (pass == 1 && !sequential && test_exclusive(test, curr_test_case)) {
		/* When parallel, skip exclusive tests on the first pass. */
		return 0;
	}
	if (pass != 1 && (sequential || !test_exclusive(test, curr_test_case))) {
		/* Sequential and non-exclusive tests were run on the first pass. */
		return 0;
	}
	*child = zalloc(sizeof(**child));
	if (!*child)
		return -ENOMEM;

	(*child)->test = test;
	(*child)->suite_num = curr_suite;
	(*child)->test_case_num = curr_test_case;
	(*child)->process.pid = -1;
	(*child)->process.no_stdin = 1;
	(*child)->process.in = -1;
	(*child)->process.out = -1;
	(*child)->process.err = -1;
	if (verbose <= 0) {
		(*child)->process.no_stdout = 1;
		(*child)->process.no_stderr = 1;
	} else {
		(*child)->process.stdout_to_stderr = 1;
	}
	(*child)->process.no_exec_cmd = run_test_child;
	if (mlock_budget && test_needs_mlock(test, curr_test_case) &&
	    !sequential && pass == 1 &&
	    mlock_budget->next_slot < mlock_budget->nr_slots)
		(*child)->mlock_time = &mlock_budget->slots[mlock_budget->next_slot++];
	clock_gettime(CLOCK_MONOTONIC, &(*child)->start_time);
	err = start_command(&(*child)->process);
	if (err)
		return err;
	/*
	 * Also set the child's process group in the parent to avoid a race if
	 * the parent signals -pid before the child executes setpgid(0, 0).
	 */
	setpgid((*child)->process.pid, (*child)->process.pid);
	if (sequential || pass == 2) {
		finish_test(child, /*running_test=*/0, /*child_test_num=*/1,
			    width, last_suite_printed);
		return 0;
	}
	return 0;
}

/* State outside of __cmd_test for the sake of the signal handler. */

static size_t num_tests;
static struct child_test **child_tests;
static jmp_buf cmd_test_jmp_buf;

static void cmd_test_sig_handler(int sig)
{
	siglongjmp(cmd_test_jmp_buf, sig);
}

static void write_junit_xml(const struct timespec *start_time, time_t start_realtime)
{
	unsigned int total = summary_tests_passed + summary_subtests_passed +
			     summary_tests_skipped + summary_tests_timed_out +
			     summary_tests_failed;
	struct timespec end_time;
	double elapsed;
	struct tm tm;
	char timestamp[32];
	struct utsname uts;
	bool have_uts;
	char *escaped_host;
	FILE *fp;
	int fd;

	fd = open(junit_filename, O_CREAT | O_TRUNC | O_WRONLY | O_NOFOLLOW, 0644);
	if (fd < 0) {
		pr_err("Failed to open %s for writing junit XML output: %s\n",
		       junit_filename, strerror(errno));
		return;
	}

	fp = fdopen(fd, "w");
	if (!fp) {
		close(fd);
		pr_err("Failed to associate stream with fd for %s: %s\n",
		       junit_filename, strerror(errno));
		return;
	}

	have_uts = uname(&uts) == 0;
	escaped_host = xml_escape(have_uts && uts.nodename[0] ? uts.nodename : "localhost");

	clock_gettime(CLOCK_MONOTONIC, &end_time);
	elapsed = (end_time.tv_sec - start_time->tv_sec) +
		  (end_time.tv_nsec - start_time->tv_nsec) / 1000000000.0;
	if (!gmtime_r(&start_realtime, &tm) ||
	    !strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%S", &tm))
		snprintf(timestamp, sizeof(timestamp), "1970-01-01T00:00:00");

	fprintf(fp, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n");
	fprintf(fp, "<testsuites>\n");
	fprintf(fp,
		"  <testsuite name=\"perf-tests\" package=\"perf-tests\" id=\"0\" timestamp=\"%s\" hostname=\"%s\" tests=\"%u\" failures=\"%u\" errors=\"%u\" skipped=\"%u\" time=\"%.2f\">\n",
		timestamp, escaped_host ?: "localhost", total, summary_tests_failed,
		summary_tests_timed_out, summary_tests_skipped, elapsed);
	free(escaped_host);
	if (have_uts) {
		char *sysname = xml_escape(uts.sysname);
		char *release = xml_escape(uts.release);
		char *version = xml_escape(uts.version);
		char *machine = xml_escape(uts.machine);

		fprintf(fp, "    <properties>\n");
		if (sysname)
			fprintf(fp, "      <property name=\"sysname\" value=\"%s\"/>\n", sysname);
		if (release)
			fprintf(fp, "      <property name=\"release\" value=\"%s\"/>\n", release);
		if (version)
			fprintf(fp, "      <property name=\"version\" value=\"%s\"/>\n", version);
		if (machine)
			fprintf(fp, "      <property name=\"machine\" value=\"%s\"/>\n", machine);
		fprintf(fp, "    </properties>\n");
		free(sysname);
		free(release);
		free(version);
		free(machine);
	} else {
		fprintf(fp, "    <properties/>\n");
	}
	fprintf(fp, "%s", junit_xml_buf.buf);
	fprintf(fp, "    <system-out/>\n");
	fprintf(fp, "    <system-err/>\n");
	fprintf(fp, "  </testsuite>\n");
	fprintf(fp, "</testsuites>\n");
	fclose(fp);
	pr_info("Wrote junit XML output to %s\n", junit_filename);
}

static void print_tests_summary(const struct timespec *start_time, time_t start_realtime)
{
	pr_info("\n=== Test Summary ===\n");
	pr_info("Passed main tests : %u\n", summary_tests_passed);
	pr_info("Passed subtests   : %u\n", summary_subtests_passed);
	pr_info("Skipped tests     : %u\n", summary_tests_skipped);
	if (summary_tests_timed_out > 0) {
		color_fprintf(debug_file(), PERF_COLOR_RED, "Timed out tests   : %u\n",
			      summary_tests_timed_out);
		pr_info("List of timed out tests:\n");
		pr_info("%s", summary_timed_out_tests_buf.buf);
	} else {
		color_fprintf(debug_file(), PERF_COLOR_GREEN, "Timed out tests   : 0\n");
	}
	if (summary_tests_failed > 0) {
		color_fprintf(debug_file(), PERF_COLOR_RED, "Failed tests      : %u\n",
			      summary_tests_failed);
		pr_info("List of failed tests:\n");
		pr_info("%s", summary_failed_tests_buf.buf);
	} else {
		color_fprintf(debug_file(), PERF_COLOR_GREEN, "Failed tests      : 0\n");
	}

	if (junit_filename)
		write_junit_xml(start_time, start_realtime);

	strbuf_release(&junit_xml_buf);
	strbuf_release(&summary_timed_out_tests_buf);
	strbuf_release(&summary_failed_tests_buf);
}

static int __cmd_test(struct test_suite **suites, int argc, const char *argv[],
		      struct intlist *skiplist)
{
	static int width = 0;
	struct timespec suite_start_time;
	time_t suite_start_realtime;
	int last_suite_printed;
	int err = 0;

	clock_gettime(CLOCK_MONOTONIC, &suite_start_time);
	suite_start_realtime = time(NULL);

	for (struct test_suite **t = suites; *t; t++) {
		int i, len = strlen(test_description(*t, -1));

		if (width < len)
			width = len;

		test_suite__for_each_test_case(*t, i) {
			len = strlen(test_description(*t, i));
			if (width < len)
				width = len;
			num_tests += runs_per_test;
		}
	}
	child_tests = calloc(num_tests, sizeof(*child_tests));
	if (!child_tests)
		return -ENOMEM;

	err = sigsetjmp(cmd_test_jmp_buf, 1);
	if (err) {
		pr_err("\nSignal (%d) while running tests.\nTerminating tests with the same signal\n",
		       err);
		for (size_t x = 0; x < num_tests; x++) {
			struct child_test *child_test = child_tests[x];

			/*
			 * Reaped tests have finished set, or pid cleared, as
			 * reaping is done with SIGINT/SIGTERM blocked. Don't
			 * signal them as their pid/pgid may have been reused.
			 */
			if (!child_test || child_test->process.pid <= 0 ||
			    child_test->process.finished)
				continue;

			pr_debug3("Killing %d pid %d\n",
				  child_test->suite_num + 1,
				  child_test->process.pid);
			kill_child_process(child_test->process.pid, err);
		}
		goto err_out;
	}
	signal(SIGINT, cmd_test_sig_handler);
	signal(SIGTERM, cmd_test_sig_handler);

	/*
	 * In parallel mode pass 1 runs non-exclusive tests in parallel, pass 2
	 * runs the exclusive tests sequentially. In other modes all tests are
	 * run in pass 1.
	 */
	last_suite_printed = -1;

	for (int pass = 1; pass <= 2; pass++) {
		int child_test_num = 0;
		int curr_suite = 0;

		for (struct test_suite **t = suites; *t; t++, curr_suite++) {
			int curr_test_case;
			bool suite_matched = false;

			if (!perf_test__matches(test_description(*t, -1), curr_suite, argc, argv)) {
				/*
				 * Test suite shouldn't be run based on
				 * description. See if any test case should.
				 */
				bool skip = true;

				test_suite__for_each_test_case(*t, curr_test_case) {
					if (perf_test__matches(test_description(*t, curr_test_case),
							       curr_suite, argc, argv)) {
						skip = false;
						break;
					}
				}
				if (skip)
					continue;
			} else {
				suite_matched = true;
			}

			if (intlist__find(skiplist, curr_suite + 1)) {
				if (pass == 1) {
					int pad_width = get_max_desc_width(width);
					int term_width = get_term_width();

					pr_info("%3d: %-*.*s:", curr_suite + 1,
						pad_width, term_width,
						test_description(*t, -1));
					color_fprintf(debug_file(), PERF_COLOR_YELLOW,
						      " Skip (user override)\n");
					summary_tests_skipped++;
					if (junit_filename) {
						const char *desc = test_description(*t, -1);

						append_junit_testcase(desc, desc, TEST_SKIP,
								      "user override", NULL, 0.0);
					}
					last_suite_printed = -1;
				}
				continue;
			}

			for (unsigned int run = 0; run < runs_per_test; run++) {
				test_suite__for_each_test_case(*t, curr_test_case) {
					if (!suite_matched &&
					    !perf_test__matches(test_description(*t, curr_test_case),
								curr_suite, argc, argv))
						continue;
					err = start_test(*t, curr_suite, curr_test_case,
							 &child_tests[child_test_num++],
							 width, pass, &last_suite_printed);
					if (err)
						goto err_out;
				}
			}
		}
		if (!sequential) {
			/* Parallel mode starts tests but doesn't finish them. Do that now. */
			err = finish_tests_parallel(child_tests, num_tests, width,
						    &last_suite_printed);
			if (err)
				goto err_out;
		}
	}
err_out:
	signal(SIGINT, SIG_DFL);
	signal(SIGTERM, SIG_DFL);
	if (err) {
		int err_last_suite = -1;

		pr_err("Internal test harness failure. Completing any started tests:\n:");
		for (size_t x = 0; x < num_tests; x++)
			finish_test(child_tests, x, num_tests, width, &err_last_suite);
	}
	print_tests_summary(&suite_start_time, suite_start_realtime);
	free(global_pfds);
	free(global_pfd_indices);
	global_pfds = NULL;
	global_pfd_indices = NULL;
	free(child_tests);
	return err;
}

static int perf_test__list(FILE *fp, struct test_suite **suites, int argc, const char **argv)
{
	int curr_suite = 0;

	for (struct test_suite **t = suites; *t; t++, curr_suite++) {
		int curr_test_case;
		bool suite_matched = perf_test__matches(test_description(*t, -1),
							curr_suite, argc, argv);

		if (!suite_matched) {
			bool skip = true;

			test_suite__for_each_test_case(*t, curr_test_case) {
				if (perf_test__matches(test_description(*t, curr_test_case),
						       curr_suite, argc, argv)) {
					skip = false;
					break;
				}
			}
			if (skip)
				continue;
		}

		fprintf(fp, "%3d: %s", curr_suite + 1, test_description(*t, -1));
		if (list_requisites)
			requisites__fprintf(fp, *t, /*test_case=*/-1);
		fprintf(fp, "\n");

		if (test_suite__num_test_cases(*t) <= 1)
			continue;

		test_suite__for_each_test_case(*t, curr_test_case) {
			if (!suite_matched &&
			    !perf_test__matches(test_description(*t, curr_test_case),
						curr_suite, argc, argv))
				continue;

			fprintf(fp, "%3d.%1d: %s", curr_suite + 1, curr_test_case + 1,
				test_description(*t, curr_test_case));
			if (list_requisites)
				requisites__fprintf(fp, *t, curr_test_case);
			fprintf(fp, "\n");
		}
	}
	return 0;
}

static int workloads__fprintf_list(FILE *fp)
{
	struct test_workload *twl;
	int printed = 0;

	workloads__for_each(twl)
		printed += fprintf(fp, "%s\n", twl->name);

	return printed;
}

static int perf_control_open_fifo(struct workload_control *ctl, const char *str)
{
	char *s, *p;
	int ret;

	if (strncmp(str, "fifo:", 5))
		return -EINVAL;

	str += 5;
	if (!*str || *str == ',')
		return -EINVAL;

	s = strdup(str);
	if (!s)
		return -ENOMEM;

	p = strchr(s, ',');
	if (p)
		*p = '\0';

	ctl->ctl_fd = open(s, O_WRONLY | O_CLOEXEC);
	if (ctl->ctl_fd < 0) {
		ret = -errno;
		pr_err("Failed to open workload control FIFO '%s': %m\n", s);
		free(s);
		return ret;
	}

	if (p && *++p) {
		ctl->ack_fd = open(p, O_RDONLY | O_CLOEXEC);
		if (ctl->ack_fd < 0) {
			ret = -errno;
			pr_err("Failed to open workload control ack FIFO '%s': %m\n", p);
			close(ctl->ctl_fd);
			ctl->ctl_fd = -1;
			free(s);
			return ret;
		}
	}

	free(s);
	return 0;
}

static int perf_control_open(struct workload_control *ctl)
{
	int ret;

	if (!workload_control)
		return 0;

	ret = perf_control_open_fifo(ctl, workload_control);

	if (ret == -EINVAL) {
		pr_err("Unsupported workload control spec '%s', expected fifo:ctl-fifo[,ack-fifo]\n",
			workload_control);
	}

	return ret;
}

static void perf_control_close(struct workload_control *ctl)
{
	if (ctl->ctl_fd >= 0) {
		close(ctl->ctl_fd);
		ctl->ctl_fd = -1;
	}
	if (ctl->ack_fd >= 0) {
		close(ctl->ack_fd);
		ctl->ack_fd = -1;
	}
}

static int perf_control_write_cmd(int fd, const char *cmd)
{
	size_t len = strlen(cmd);
	ssize_t ret;

	while (len) {
		ret = write(fd, cmd, len);
		if (ret < 0) {
			if (errno == EINTR)
				continue;
			pr_err("Failed to write perf control command: %m\n");
			return -1;
		}

		if (!ret) {
			pr_err("Failed to write perf control command: short write\n");
			return -1;
		}

		cmd += ret;
		len -= ret;
	}

	return 0;
}

static int perf_control_read_ack(int fd)
{
	char buf[16];
	ssize_t ret;

	do {
		ret = read(fd, buf, sizeof(buf) - 1);
	} while (ret < 0 && errno == EINTR);

	if (ret < 0) {
		pr_err("Failed to read perf control ack: %m\n");
		return -1;
	}

	if (!ret) {
		pr_err("Unexpected EOF while reading perf control ack\n");
		return -1;
	}

	buf[ret] = '\0';
	for (ssize_t i = 0; i < ret; i++) {
		if (buf[i] == '\n' || buf[i] == '\0') {
			buf[i] = '\0';
			break;
		}
	}

	if (strcmp(buf, "ack")) {
		pr_err("Unexpected perf control ack: %s\n", buf);
		return -1;
	}

	return 0;
}

static int perf_control_send(struct workload_control *ctl, const char *cmd)
{
	if (ctl->ctl_fd < 0)
		return 0;

	if (perf_control_write_cmd(ctl->ctl_fd, cmd))
		return -1;

	if (ctl->ack_fd >= 0 && perf_control_read_ack(ctl->ack_fd))
		return -1;

	return 0;
}

static int run_workload(const char *work, int argc, const char **argv)
{
	struct test_workload *twl;

	workloads__for_each(twl) {
		struct workload_control ctl = {
			.ctl_fd = -1,
			.ack_fd = -1,
		};
		int control_ret, ret;

		if (strcmp(twl->name, work))
			continue;

		ret = perf_control_open(&ctl);
		if (ret)
			return ret;

		if (perf_control_send(&ctl, "enable\n")) {
			perf_control_close(&ctl);
			return -1;
		}

		ret = twl->func(argc, argv);

		control_ret = perf_control_send(&ctl, "disable\n");
		perf_control_close(&ctl);
		if (control_ret)
			return -1;

		return ret;
	}

	pr_info("No workload found: %s\n", work);
	return -1;
}

/*
 * Owns the string test_objdump_path points at when it came from the config. It
 * is reachable for the lifetime of the process so leak checking won't report
 * it.
 */
static char *test_objdump_config_path;

static int perf_test__config(const char *var, const char *value,
			     void *data __maybe_unused)
{
	if (!strcmp(var, "annotate.objdump")) {
		/*
		 * The config, and so value, is freed by perf_config__exit()
		 * below, take a copy that lives as long as the tests.
		 */
		char *dup = strdup(value);

		if (!dup)
			return -ENOMEM;

		free(test_objdump_config_path);
		test_objdump_config_path = dup;
		test_objdump_path = dup;
	}

	return 0;
}

static void free_suites(struct test_suite **suites)
{
	if (!suites)
		return;

	for (size_t i = 0; suites[i]; i++)
		free_script_test_suite(suites[i]);
	free(suites);
}

static struct test_suite **build_suites(void)
{
	struct test_suite **script_suites = create_script_test_suites();
	struct test_suite **suites[] = {
		generic_tests,
		arch_tests,
		script_suites,
	};
	struct test_suite **result;
	struct test_suite *t;
	size_t n = 0, num_suites = 0;

	if (!script_suites)
		return NULL;

#define for_each_suite(suite)						\
	for (size_t i = 0, j = 0; i < ARRAY_SIZE(suites); i++, j = 0)	\
		while ((suite = suites[i][j++]) != NULL)

	for_each_suite(t) {
		if (t->setup) {
			int ret = t->setup(t);

			if (ret < 0) {
				free_script_test_suites(script_suites);
				errno = -ret;
				return NULL;
			}
		}
		num_suites++;
	}

	result = calloc(num_suites + 1, sizeof(struct test_suite *));
	if (!result) {
		int saved_errno = errno;

		free_script_test_suites(script_suites);
		errno = saved_errno;
		return NULL;
	}

	/*
	 * Order suites as: purely parallel, mixed (both parallel and
	 * exclusive subtests), and purely exclusive. This keeps suite
	 * numbering aligned with pass 1 (parallel) and pass 2 (exclusive).
	 */
	for (int pass = 1; pass <= 3; pass++) {
		for_each_suite(t) {
			bool has_parallel = false, has_exclusive = false;
			int curr_test_case;

			test_suite__for_each_test_case(t, curr_test_case) {
				if (test_exclusive(t, curr_test_case))
					has_exclusive = true;
				else
					has_parallel = true;
			}
			if ((pass == 1 && !has_exclusive) ||
			    (pass == 2 && has_parallel && has_exclusive) ||
			    (pass == 3 && !has_parallel && has_exclusive))
				result[n++] = t;
		}
	}
	free(script_suites);
	return result;
#undef for_each_suite
}

static size_t perf_test__count_mlock_budget(struct test_suite **suites, int argc,
					    const char *argv[], struct intlist *skiplist)
{
	size_t sharing = 0;

	/* The selection rules mirrored here are __cmd_test()'s: when they change, change both. */
	for (int curr_suite = 0; suites[curr_suite]; curr_suite++) {
		struct test_suite *t = suites[curr_suite];
		int curr_test_case;
		bool suite_matched;

		if (intlist__find(skiplist, curr_suite + 1))
			continue;

		suite_matched = perf_test__matches(test_description(t, /*test_case=*/-1),
						   curr_suite, argc, argv);
		test_suite__for_each_test_case(t, curr_test_case) {
			if (!test_needs_mlock(t, curr_test_case) ||
			    test_exclusive(t, curr_test_case))
				continue;

			if (suite_matched ||
			    perf_test__matches(test_description(t, curr_test_case),
					       curr_suite, argc, argv))
				sharing += runs_per_test;
		}
	}
	return sharing;
}

/*
 * Once the per user budget set in kernel.perf_event_mlock_kb is spent, what
 * maps on top of it is charged against RLIMIT_MEMLOCK and the mapping is
 * refused with EPERM when that runs out too, but only for the processes the
 * kernel is paranoid about and that have no CAP_IPC_LOCK to lift the check,
 * see perf_mmap_calc_limits() in the kernel: used by
 * perf_test__setup_mlock_budget() below, that has nothing to take turns on
 * when neither applies.
 */
static bool perf_test__mlock_budget_exhaustible(void)
{
	if (perf_cap__capable(CAP_IPC_LOCK))
		return false;

	return perf_event_paranoid() > -1;
}

static void perf_test__setup_mlock_budget(struct test_suite **suites, int argc,
					  const char *argv[], struct intlist *skiplist)
{
	size_t sharing, size;

	/* Nothing can be denied the budget, nothing to take turns for. */
	if (!perf_test__mlock_budget_exhaustible()) {
		pr_debug3("Not taking turns using the perf mlock budget: nothing can exhaust it\n");
		return;
	}

	/* Nothing runs at the same time, nothing to share the budget with. */
	if (sequential)
		return;

	sharing = perf_test__count_mlock_budget(suites, argc, argv, skiplist);
	if (sharing <= 1)
		return;

	size = sizeof(*mlock_budget) + sharing * sizeof(mlock_budget->slots[0]);
	mlock_budget = mmap(NULL, size, PROT_READ | PROT_WRITE,
			    MAP_SHARED | MAP_ANONYMOUS, /*fd=*/-1, /*offset=*/0);
	if (mlock_budget == MAP_FAILED) {
		mlock_budget = NULL;
		pr_err("Failed to map the shared area used to take turns using the perf mlock budget\n");
		return;
	}
	mlock_budget->size = size;
	mlock_budget->nr_slots = sharing;

	if (!mutex_init_pshared_robust(&mlock_budget->lock)) {
		munmap(mlock_budget, size);
		mlock_budget = NULL;
		pr_debug3("Not taking turns using the perf mlock budget\n");
	}
}

static void perf_test__teardown_mlock_budget(void)
{
	if (!mlock_budget)
		return;

	mutex_destroy(&mlock_budget->lock);
	munmap(mlock_budget, mlock_budget->size);
	mlock_budget = NULL;
}

int cmd_test(int argc, const char **argv)
{
	const char *test_usage[] = {
	"perf test [<options>] [{list|requisites} [<test-name-fragment>]|"
	"[<test-name-fragments>|<test-numbers>]]",
	NULL,
	};
	const char *skip = NULL;
	const char *workload = NULL;
	bool list_workloads = false;
	const struct option test_options[] = {
	OPT_STRING('s', "skip", &skip, "tests", "tests to skip"),
	OPT_INCR('v', "verbose", &verbose,
		    "be more verbose (show symbol address, etc)"),
	OPT_BOOLEAN('F', "dont-fork", &dont_fork,
		    "Do not fork for testcase"),
	OPT_BOOLEAN('S', "sequential", &sequential,
		    "Run the tests one after another rather than in parallel"),
	OPT_UINTEGER('r', "runs-per-test", &runs_per_test,
		     "Run each test the given number of times, default 1"),
	OPT_UINTEGER('t', "timeout", &test_timeout,
		     "Timeout for each test in seconds, default 120s (0 to disable)"),
	OPT_STRING('w', "workload", &workload, "work", "workload to run for testing, use '--list-workloads' to list the available ones."),
	OPT_STRING(0, "record-ctl", &workload_control, "fifo:ctl-fifo[,ack-fifo]",
		   "Write enable to the fifo just before running the workload and disable after, with optional ack from ack-fifo"),
	OPT_BOOLEAN(0, "list-workloads", &list_workloads, "List the available builtin workloads to use with -w/--workload"),
	OPT_STRING(0, "dso", &dso_to_test, "dso", "dso to test"),
	OPT_STRING(0, "objdump", &test_objdump_path, "path",
		   "objdump binary to use for disassembly and annotations"),
	OPT_UINTEGER(0, "failure-snippet-lines", &failure_snippet_lines,
		     "Number of lines to include in failure snippet, default 10"),
	OPT_STRING_OPTARG('j', "junit", &junit_filename, "file",
			  "Generate junit XML output, default test.xml", "test.xml"),
	OPT_END()
	};
	const char * const test_subcommands[] = { "list", "requisites", NULL };
	struct intlist *skiplist = NULL;
	struct test_suite **suites;
	int ret;

	ret = hists__init();
	if (ret < 0)
                return ret;

	/* Read test related config, like annotate.objdump, before isolating. */
	ret = perf_config(perf_test__config, NULL);
	if (ret < 0)
		return ret;

	/*
	 * Isolate the test suite from the user's ~/.perfconfig to ensure
	 * behavior isn't impacted by custom variables (e.g. core.hybrid-merge
	 * or core.lazy-load-symbols).
	 * Setting PERF_CONFIG isolates the perf commands run by the shell
	 * tests, config_exclusive_filename does the same for this process.
	 * Config values already read by main's perf_config are reset here.
	 */
	if (setenv("PERF_CONFIG", "/dev/null", 1) < 0)
		return -1;
	config_exclusive_filename = "/dev/null";
	perf_config__exit();
	symbol_conf.hybrid_merge = false;
	symbol_conf.lazy_load_symbols = false;

	/* Unbuffered output */
	setvbuf(stdout, NULL, _IONBF, 0);

	argc = parse_options_subcommand(argc, argv, test_options, test_subcommands, test_usage, 0);
	if (argc >= 1 && (!strcmp(argv[0], "list") || !strcmp(argv[0], "requisites"))) {
		suites = build_suites();
		if (!suites)
			return errno ? -errno : -ENOMEM;
		list_requisites = !strcmp(argv[0], "requisites");
		ret = perf_test__list(stdout, suites, argc - 1, argv + 1);
		free_suites(suites);
		return ret;
	}

	if (workload)
		return run_workload(workload, argc, argv);

	if (list_workloads) {
		workloads__fprintf_list(stdout);
		return 0;
	}

	if (dont_fork) {
		sequential = true;
		test_timeout = 0;
	}

	symbol_conf.try_vmlinux_path = true;


	if (symbol__init(NULL) < 0)
		return -1;

	if (skip != NULL)
		skiplist = intlist__new(skip);
	/*
	 * Tests that create BPF maps, for instance, need more than the 64K
	 * default:
	 */
	rlimit__bump_memlock();

	suites = build_suites();
	if (!suites) {
		int err = errno;

		intlist__delete(skiplist);
		return err ? -err : -ENOMEM;
	}
	perf_test__setup_mlock_budget(suites, argc, argv, skiplist);
	ret = __cmd_test(suites, argc, argv, skiplist);
	perf_test__teardown_mlock_budget();
	free_suites(suites);
	intlist__delete(skiplist);
	return ret;
}
