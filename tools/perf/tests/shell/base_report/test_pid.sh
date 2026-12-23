#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# perf_report :: Filter by PID (exclusive)

#
#	test_pid of perf_report test
#	Author: Michael Petlan <mpetlan@redhat.com>
#
#	Description:
#
#		This test tests --pid= filtering of perf report command.
#
#

DIR_PATH="$(dirname "$0")"
TEST_RESULT=0

# include working environment
. "$DIR_PATH/../common/init.sh"

prepare_report_data


### pid

# '--pid=' should limit the output for a process with the given pid only
$CMD_PERF report --stdio -i "$CURRENT_TEST_DIR/perf.data" --pid=1 \
	> "$LOGS_DIR/basic_pid.log" 2> "$LOGS_DIR/basic_pid.err"
PERF_EXIT_CODE=$?

grep -P -v '^#' "$LOGS_DIR/basic_pid.log" | grep -P '\s+[\d\.]+%' | \
	"$DIR_PATH/../common/check_all_lines_matched.pl" "systemd|init"
CHECK_EXIT_CODE=$?
"$DIR_PATH/../common/check_errors_allowlisted.pl" \
	"$DIR_PATH/stderr-allowlist.txt" < "$LOGS_DIR/basic_pid.err"
(( CHECK_EXIT_CODE += $? ))

print_results $PERF_EXIT_CODE $CHECK_EXIT_CODE "pid"
(( TEST_RESULT += $? ))

# print overall results
print_overall_results "$TEST_RESULT"
exit $?
