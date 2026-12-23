#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# perf_report :: Latency profiling

#
#	test_latency of perf_report test
#	Author: Dmitry Vyukov <dvyukov@google.com>
#
#	Description:
#
#		This test tests latency profiling report output of perf report.
#
#

DIR_PATH="$(dirname "$0")"
TEST_RESULT=0

# include working environment
. "$DIR_PATH/../common/init.sh"

prepare_latency_data


### latency profiling

# Record with --latency should record with context switches.
$CMD_PERF report -i "$CURRENT_TEST_DIR/perf.data.1" --stdio --header-only \
	> "$LOGS_DIR/latency_header.log"
PERF_EXIT_CODE=$?

"$DIR_PATH/../common/check_all_patterns_found.pl" \
	", context_switch = 1, " < "$LOGS_DIR/latency_header.log"
CHECK_EXIT_CODE=$?

print_results $PERF_EXIT_CODE $CHECK_EXIT_CODE "latency header"
(( TEST_RESULT += $? ))

# The default report for latency profile should show Overhead and Latency fields (in that order).
$CMD_PERF report --stdio -i "$CURRENT_TEST_DIR/perf.data.1" \
	> "$LOGS_DIR/latency_default.log" 2> "$LOGS_DIR/latency_default.err"
PERF_EXIT_CODE=$?

"$DIR_PATH/../common/check_all_patterns_found.pl" \
	"# Overhead   Latency  Command" < "$LOGS_DIR/latency_default.log"
CHECK_EXIT_CODE=$?
"$DIR_PATH/../common/check_errors_allowlisted.pl" \
	"$DIR_PATH/stderr-allowlist.txt" < "$LOGS_DIR/latency_default.err"
(( CHECK_EXIT_CODE += $? ))

print_results $PERF_EXIT_CODE $CHECK_EXIT_CODE "default report for latency profile"
(( TEST_RESULT += $? ))

# The latency report for latency profile should show Latency and Overhead fields (in that order).
$CMD_PERF report --latency --stdio -i "$CURRENT_TEST_DIR/perf.data.1" \
	> "$LOGS_DIR/latency_latency.log" 2> "$LOGS_DIR/latency_latency.err"
PERF_EXIT_CODE=$?

"$DIR_PATH/../common/check_all_patterns_found.pl" \
	"#  Latency  Overhead  Command" < "$LOGS_DIR/latency_latency.log"
CHECK_EXIT_CODE=$?
"$DIR_PATH/../common/check_errors_allowlisted.pl" \
	"$DIR_PATH/stderr-allowlist.txt" < "$LOGS_DIR/latency_latency.err"
(( CHECK_EXIT_CODE += $? ))

print_results $PERF_EXIT_CODE $CHECK_EXIT_CODE "latency report for latency profile"
(( TEST_RESULT += $? ))

# print overall results
print_overall_results "$TEST_RESULT"
exit $?
