#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# perf_report :: Parallelism histogram

#
#	test_parallelism of perf_report test
#	Author: Dmitry Vyukov <dvyukov@google.com>
#
#	Description:
#
#		This test tests parallelism histogram output of perf report.
#
#

DIR_PATH="$(dirname "$0")"
TEST_RESULT=0

# include working environment
. "$DIR_PATH/../common/init.sh"

prepare_latency_data


### parallelism histogram

# Ensure parallelism histogram with parallelism filter does not fail/crash.
$CMD_PERF report --hierarchy --sort latency,parallelism,comm,symbol \
	--parallelism=1,2 --stdio -i "$CURRENT_TEST_DIR/perf.data.1" \
	> "$LOGS_DIR/parallelism_hierarchy.log" \
	2> "$LOGS_DIR/parallelism_hierarchy.err"
PERF_EXIT_CODE=$?

"$DIR_PATH/../common/check_all_patterns_found.pl" \
	"#           Latency  Parallelism / Command / Symbol" \
	< "$LOGS_DIR/parallelism_hierarchy.log"
CHECK_EXIT_CODE=$?
"$DIR_PATH/../common/check_errors_allowlisted.pl" \
	"$DIR_PATH/stderr-allowlist.txt" < "$LOGS_DIR/parallelism_hierarchy.err"
(( CHECK_EXIT_CODE += $? ))

print_results $PERF_EXIT_CODE $CHECK_EXIT_CODE "parallelism histogram"
(( TEST_RESULT += $? ))

# print overall results
print_overall_results "$TEST_RESULT"
exit $?
