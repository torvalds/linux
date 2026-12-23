#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# perf_report :: Show CPU utilization (exclusive)

#
#	test_cpu_utilization of perf_report test
#	Author: Michael Petlan <mpetlan@redhat.com>
#
#	Description:
#
#		This test tests --showcpuutilization of perf report command.
#
#

DIR_PATH="$(dirname "$0")"
TEST_RESULT=0

# include working environment
. "$DIR_PATH/../common/init.sh"

prepare_report_data


### show CPU utilization

# '--showcpuutilization' should show percentage for both system and userspace mode
$CMD_PERF report -i "$CURRENT_TEST_DIR/perf.data" --stdio --showcpuutilization \
	> "$LOGS_DIR/basic_cpuut.log" 2> "$LOGS_DIR/basic_cpuut.err"
PERF_EXIT_CODE=$?

REGEX_LINES_HEADER="#\s*Children\s+Self\s+sys\s+usr\s+Command\s+Shared Object\s+Symbol"
REGEX_LINES="\s*$RE_NUMBER%\s+$RE_NUMBER%\s+$RE_NUMBER%\s+$RE_NUMBER%"
REGEX_LINES+="\s+\S+\s+\[kernel\.(?:vmlinux)|(?:kallsyms)\]\s+\[[k\.]\]\s+\w+"
"$DIR_PATH/../common/check_all_patterns_found.pl" \
	"$REGEX_LINES_HEADER" "$REGEX_LINES" < "$LOGS_DIR/basic_cpuut.log"
CHECK_EXIT_CODE=$?
"$DIR_PATH/../common/check_errors_allowlisted.pl" \
	"$DIR_PATH/stderr-allowlist.txt" < "$LOGS_DIR/basic_cpuut.err"
(( CHECK_EXIT_CODE += $? ))

print_results $PERF_EXIT_CODE $CHECK_EXIT_CODE "show CPU utilization"
(( TEST_RESULT += $? ))

# TODO: $CMD_PERF report -n --showcpuutilization -TUxDg 2> 01.log

# print overall results
print_overall_results "$TEST_RESULT"
exit $?
