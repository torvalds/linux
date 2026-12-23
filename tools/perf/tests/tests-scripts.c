/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Shell test suite infrastructure for perf test.
 *
 * Shell tests live under tools/perf/tests/shell/. The framework supports two
 * layouts:
 *
 * 1) Standalone scripts: A .sh file placed directly in the shell/ directory
 *    becomes a test suite with a single test case. The suite name is taken
 *    from the script's description comment.
 *    Example: shell/record.sh -> "perf record tests"
 *
 * 2) Subdirectory suites: A subdirectory under shell/ containing .sh test
 *    scripts becomes a test suite. All scripts in the subdirectory (and deeper
 *    levels) are merged into one suite. When a subdirectory has multiple test
 *    cases, the suite name defaults to the directory name; when it has a
 *    single test case, the suite name matches that test case's description.
 *    Example: shell/coresight/ -> suite "coresight" with N test cases
 *
 * Script conventions:
 *    - Scripts must have a .sh extension and be executable.
 *    - Scripts must start with a #! shebang (typically #!/bin/bash).
 *    - The first non-shebang, non-SPDX comment line (after leading # and
 *      whitespace are stripped) is the description shown by 'perf test list'.
 *    - Appending requisites in parentheses at the end of the description
 *      (e.g. "(exclusive)" or "(no_mlock)") controls scheduling and resource
 *      accounting; see shell_test__requisites().
 *    - Exit code 0 = pass, 2 = skip, anything else = fail.
 *
 * Helper libraries:
 *    shell/common/  - Shared initialization (init.sh), settings (settings.sh),
 *                     pattern matching helpers, and result reporting functions.
 *    shell/lib/     - Reusable shell and Python helpers for specific features
 *                     (coresight, probes, stat output parsing, etc.).
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <linux/ctype.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/zalloc.h>
#include <string.h>
#include <stdlib.h>
#include <sys/types.h>
#include <unistd.h>
#include <subcmd/exec-cmd.h>
#include <subcmd/parse-options.h>
#include <subcmd/run-command.h>
#include <sys/stat.h>
#include <api/io.h>
#include "builtin.h"
#include "tests-scripts.h"
#include "color.h"
#include "debug.h"
#include "hist.h"
#include "intlist.h"
#include "string2.h"
#include "symbol.h"
#include "tests.h"
#include "util/rlimit.h"
#include "util/util.h"

static int shell_tests__dir_fd(void)
{
	struct stat st;
	char path[PATH_MAX], path2[PATH_MAX], *exec_path;
	ssize_t len;
	static const char * const devel_dirs[] = {
		"./tools/perf/tests/shell",
		"./tests/shell",
		"./source/tests/shell"
	};
	int fd;
	char *p;

	for (size_t i = 0; i < ARRAY_SIZE(devel_dirs); ++i) {
		fd = open(devel_dirs[i], O_PATH);

		if (fd >= 0)
			return fd;
	}

	/* Use directory of executable */
	len = readlink("/proc/self/exe", path2, sizeof(path2) - 1);
	if (len < 0)
		return -1;
	path2[len] = '\0';
	/* Follow another level of symlink if there */
	if (lstat(path2, &st) == 0 && (st.st_mode & S_IFMT) == S_IFLNK) {
		scnprintf(path, sizeof(path), "%s", path2);
		len = readlink(path, path2, sizeof(path2) - 1);
		if (len < 0)
			return -1;
		path2[len] = '\0';
	}
	/* Get directory */
	p = strrchr(path2, '/');
	if (p)
		*p = 0;
	scnprintf(path, sizeof(path), "%s/tests/shell", path2);
	fd = open(path, O_PATH);
	if (fd >= 0)
		return fd;
	scnprintf(path, sizeof(path), "%s/source/tests/shell", path2);
	fd = open(path, O_PATH);
	if (fd >= 0)
		return fd;

	/* Then installed path. */
	exec_path = get_argv_exec_path();
	scnprintf(path, sizeof(path), "%s/tests/shell", exec_path);
	free(exec_path);
	return open(path, O_PATH);
}

static char *shell_test__description(int dir_fd, const char *name)
{
	struct io io;
	char buf[128], *line = NULL;
	size_t line_len = 0;
	ssize_t len;
	char *desc = NULL;
	const char *spdx = "SPDX-License";

	io__init(&io, openat(dir_fd, name, O_RDONLY), buf, sizeof(buf));
	if (io.fd < 0)
		return NULL;

	while ((len = io__getline(&io, &line, &line_len)) > 0) {
		char *p = line;

		/* Skip leading whitespace */
		while (*p && isspace(*p))
			p++;

		/* Must be a comment */
		if (*p != '#')
			continue;
		p++;

		/* Skip shebang or SPDX lines */
		if (*p == '!' || (strstr(p, spdx) && strstr(p, "-Identifier:")))
			continue;

		/* Skip whitespace after # */
		while (*p && isspace(*p))
			p++;

		/* If we found non-empty text, this is the description! */
		if (*p && *p != '\n') {
			char *end = p + strlen(p);

			while (end > p && isspace(end[-1]))
				end--;
			*end = '\0';
			desc = strdup(p);
			break;
		}
	}
	free(line);
	close(io.fd);
	return desc;
}

/* Is this full file path a shell script */
static bool is_shell_script(int dir_fd, const char *path)
{
	const char *ext;

	ext = strrchr(path, '.');
	if (!ext)
		return false;
	if (!strcmp(ext, ".sh")) { /* Has .sh extension */
		if (faccessat(dir_fd, path, R_OK | X_OK, 0) == 0) /* Is executable */
			return true;
	}
	return false;
}

/* Is this file in this dir a shell script (for test purposes) */
static bool is_test_script(int dir_fd, const char *name)
{
	return is_shell_script(dir_fd, name);
}

/* Duplicate a string and fall over and die if we run out of memory */
static char *strdup_check(const char *str)
{
	char *newstr;

	newstr = strdup(str);
	if (!newstr) {
		pr_err("Out of memory while duplicating test script string\n");
		abort();
	}
	return newstr;
}

/* Check if dirent entry is a directory using file descriptor, handling DT_UNKNOWN case */
static bool is_directory_fd(int dir_fd, struct dirent *ent)
{
	struct stat st;

	if (ent->d_type == DT_DIR)
		return true;

	if (ent->d_type != DT_UNKNOWN)
		return false;

	/* Stat without following symlinks to match d_type behavior */
	if (fstatat(dir_fd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
		return false;

	return S_ISDIR(st.st_mode);
}

/* Free the whole structure of test_suite with its test_cases */
static void free_suite(struct test_suite *suite)
{
	if (!suite)
		return;

	if (suite->test_cases) {
		int num = 0;

		while (suite->test_cases[num].name) { /* Last case has name set to NULL */
			free((void *)suite->test_cases[num].name);
			free((void *)suite->test_cases[num].desc);
			num++;
		}
		free(suite->test_cases);
	}
	free((void *)suite->desc);
	free(suite);
}

static int run_shell_script(const char *file)
{
	const char *argv[3];
	struct child_process cmd = {
		.argv = argv,
	};

	argv[0] = file;
	argv[1] = verbose ? "-v" : NULL;
	argv[2] = NULL;

	return run_command(&cmd);
}

static int shell_test__run(struct test_suite *test, int subtest)
{
	const char *file;
	int err;

	/* Get absolute file path */
	if (subtest >= 0)
		file = test->test_cases[subtest].name;
	else	/* Single test case */
		file = test->test_cases[0].name;

	err = run_shell_script(file);
	if (!err)
		return TEST_OK;

	return err == -2 ? TEST_SKIP : TEST_FAIL;
}

void free_script_test_suite(struct test_suite *suite)
{
	if (suite && suite->test_cases &&
	    suite->test_cases[0].run_case == shell_test__run)
		free_suite(suite);
}

void free_script_test_suites(struct test_suite **suites)
{
	if (!suites)
		return;

	for (size_t i = 0; suites[i]; i++)
		free_suite(suites[i]);
	free(suites);
}

/*
 * The requisites are a comma separated list in the parens ending the
 * description line, e.g. "perf stat tests (no_mlock)": "exclusive" is the
 * catch-all, implying every other requisite, "no_mlock" waives the default of
 * needing room in the per user budget set in kernel.perf_event_mlock_kb.
 */
static void shell_test__requisites(char *desc, bool *exclusive, bool *needs_mlock)
{
	char *lparen, *rparen, *requisites, *token, *tokp;
	bool known = false;

	/* Only a list closing the description line is taken for requisites. */
	rparen = strrchr(desc, ')');
	if (rparen == NULL || rparen[1] != '\0')
		return;

	lparen = strrchr(desc, '(');
	if (lparen == NULL || lparen > rparen)
		return;

	/* Tokenize a copy: a list with nothing recognized leaves desc alone. */
	requisites = strndup(lparen + 1, rparen - lparen - 1);
	if (requisites == NULL) {
		pr_err("Failed to copy the requisites of '%s'\n", desc);
		return;
	}

	for (token = strtok_r(requisites, ",", &tokp); token;
	     token = strtok_r(NULL, ",", &tokp)) {
		char *end = token + strlen(token);
		const char *requisite = token;
		bool waived;

		while (isspace(*token))
			token++;
		while (end > token && isspace(end[-1]))
			end--;
		*end = '\0';

		/* A "no_" prefix waives the requisite named after it. */
		waived = strncmp(token, "no_", sizeof("no_") - 1) == 0;
		if (waived)
			token += sizeof("no_") - 1;

		if (!strcmp(token, "mlock")) {
			*needs_mlock = !waived;
		} else if (!strcmp(token, "exclusive") && !waived) {
			*exclusive = true;
		} else {
			pr_debug("Ignoring %s requisite '%s' in '%s'\n",
				 strcmp(token, "exclusive") == 0 ? "a waived" : "an unknown",
				 requisite, desc);
			continue;
		}

		known = true;
	}

	zfree(&requisites);

	if (!known)
		return;

	/* Drop the list and the space before it from the description. */
	*lparen = '\0';
	if (lparen > desc && isspace(lparen[-1]))
		lparen[-1] = '\0';

	/* The catch-all implies every other requisite, whatever the order. */
	if (*exclusive)
		*needs_mlock = true;
}

static struct test_suite *alloc_test_suite(void)
{
	struct test_suite *test_suite = zalloc(sizeof(*test_suite));

	if (!test_suite)
		pr_err("Out of memory while building script test suite list\n");
	return test_suite;
}

static void append_suite(struct test_suite ***result,
			 size_t *result_sz, struct test_suite *test_suite)
{
	struct test_suite **result_tmp;

	/*
	 * Realloc is good enough, though we could realloc by chunks, not that
	 * anyone will ever measure performance here.
	 */
	result_tmp = realloc(*result, (*result_sz + 1) * sizeof(*result_tmp));
	if (result_tmp == NULL) {
		pr_err("Out of memory while building script test suite list\n");
		free_suite(test_suite);
		return;
	}

	/* Add file to end and NULL terminate the struct array */
	*result = result_tmp;
	(*result)[*result_sz] = test_suite;
	(*result_sz)++;
}

static void append_script_to_suite(int dir_fd, const char *name, char *desc,
				   struct test_suite *test_suite, size_t *tc_count)
{
	char file_name[PATH_MAX], link[128];
	struct test_case *tests;
	ssize_t len;
	size_t name_len = strlen(name);
	/* Shell tests run perf, that maps ring buffers, so they need the budget. */
	bool exclusive = false, needs_mlock = true;

	if (!test_suite) {
		free(desc);
		return;
	}

	/* Get path to the test script */
	snprintf(link, sizeof(link), "/proc/%d/fd/%d", getpid(), dir_fd);
	len = readlink(link, file_name, sizeof(file_name) - 1);
	if (len < 0 || name_len >= sizeof(file_name) - 1 ||
	    (size_t)len > sizeof(file_name) - name_len - 2) {
		pr_err("Failed to readlink %s or path too long\n", link);
		free(desc);
		return;
	}
	file_name[len++] = '/';
	strcpy(&file_name[len], name);

	/* Requires an empty test case at the end */
	tests = realloc(test_suite->test_cases, (*tc_count + 2) * sizeof(*tests));
	if (!tests) {
		pr_err("Out of memory while building script test suite list\n");
		free(desc);
		return;
	}
	test_suite->test_cases = tests;

	memset(&tests[*tc_count], 0, 2 * sizeof(*tests));
	shell_test__requisites(desc, &exclusive, &needs_mlock);
	tests[*tc_count].name = strdup_check(file_name);
	tests[*tc_count].exclusive = exclusive;
	tests[*tc_count].needs_mlock = needs_mlock;
	tests[*tc_count].desc = desc;
	tests[*tc_count].run_case = shell_test__run;

	(*tc_count)++;
}

static void append_scripts_in_subdir(int dir_fd,
				     struct test_suite *suite,
				     size_t *tc_count)
{
	struct dirent **entlist;
	struct dirent *ent;
	int n_dirs, i;

	/* List files, sorted by alpha */
	n_dirs = scandirat(dir_fd, ".", &entlist, NULL, alphasort);
	if (n_dirs == -1)
		return;
	for (i = 0; i < n_dirs && (ent = entlist[i]); i++) {
		int fd;

		if (ent->d_name[0] == '.')
			continue; /* Skip hidden files */
		if (is_test_script(dir_fd, ent->d_name)) { /* It's a test */
			char *desc = shell_test__description(dir_fd, ent->d_name);

			if (desc) /* It has a desc line - valid script */
				append_script_to_suite(dir_fd, ent->d_name, desc, suite, tc_count);
			continue;
		}

		if (!is_directory_fd(dir_fd, ent))
			continue;

		fd = openat(dir_fd, ent->d_name, O_PATH);
		if (fd < 0)
			continue;

		/* Recurse into the dir */
		append_scripts_in_subdir(fd, suite, tc_count);
		close(fd);
	}
	for (i = 0; i < n_dirs; i++) /* Clean up */
		zfree(&entlist[i]);
	free(entlist);
}

static void append_suites_in_dir(int dir_fd,
				 struct test_suite ***result,
				 size_t *result_sz)
{
	struct dirent **entlist;
	struct dirent *ent;
	int n_dirs, i;

	/* List files, sorted by alpha */
	n_dirs = scandirat(dir_fd, ".", &entlist, NULL, alphasort);
	if (n_dirs == -1)
		return;
	for (i = 0; i < n_dirs && (ent = entlist[i]); i++) {
		int fd;
		struct test_suite *test_suite;
		size_t cases_count = 0;

		if (ent->d_name[0] == '.')
			continue; /* Skip hidden files */
		if (is_test_script(dir_fd, ent->d_name)) { /* It's a test */
			char *desc = shell_test__description(dir_fd, ent->d_name);

			if (desc) { /* It has a desc line - valid script */
				/* Create a test suite with a single test case */
				test_suite = alloc_test_suite();
				if (!test_suite) {
					free(desc);
					continue;
				}
				append_script_to_suite(dir_fd, ent->d_name, desc,
						       test_suite, &cases_count);

				if (cases_count) {
					test_suite->desc = strdup_check(
							test_suite->test_cases[0].desc);
					append_suite(result, result_sz, test_suite);
				} else { /* Wasn't able to create the test case */
					free_suite(test_suite);
				}
			}
			continue;
		}

		if (!is_directory_fd(dir_fd, ent))
			continue;

		/* Scan subdir for test cases */
		fd = openat(dir_fd, ent->d_name, O_PATH);
		if (fd < 0)
			continue;
		test_suite = alloc_test_suite();
		if (!test_suite) {
			close(fd);
			continue;
		}

		append_scripts_in_subdir(fd, test_suite, &cases_count);
		if (cases_count == 0) {
			free_suite(test_suite);
			close(fd);
			continue;
		}

		/* Match single-case suite name to its test case description */
		if (cases_count == 1)
			test_suite->desc = strdup_check(test_suite->test_cases[0].desc);
		else
			test_suite->desc = strdup_check(ent->d_name);

		append_suite(result, result_sz, test_suite);
		close(fd);
	}
	for (i = 0; i < n_dirs; i++) /* Clean up */
		zfree(&entlist[i]);
	free(entlist);
}

struct test_suite **create_script_test_suites(void)
{
	struct test_suite **result = NULL, **result_tmp;
	size_t result_sz = 0;
	int dir_fd = shell_tests__dir_fd(); /* Walk  dir */

	/*
	 * Append scripts if fd is good, otherwise return a NULL terminated zero
	 * length array.
	 */
	if (dir_fd >= 0)
		append_suites_in_dir(dir_fd, &result, &result_sz);

	result_tmp = realloc(result, (result_sz + 1) * sizeof(*result_tmp));
	if (result_tmp == NULL) {
		pr_err("Out of memory while building script test suite list\n");
		abort();
	}
	/* NULL terminate the test suite array. */
	result = result_tmp;
	result[result_sz] = NULL;
	if (dir_fd >= 0)
		close(dir_fd);
	return result;
}
