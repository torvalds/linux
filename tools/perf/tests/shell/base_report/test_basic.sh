#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# perf_report :: Basic perf report options (exclusive)

#
#	test_basic of perf_report test
#	Author: Michael Petlan <mpetlan@redhat.com>
#
#	Description:
#
#		This test tests basic functionality of perf report command.
#
#

DIR_PATH="$(dirname $0)"
TEST_RESULT=0

# include working environment
. "$DIR_PATH/../common/init.sh"

prepare_report_data


### help message

if [ "$PARAM_GENERAL_HELP_TEXT_CHECK" = "y" ]; then
	# test that a help message is shown and looks reasonable
	$CMD_PERF report --help > $LOGS_DIR/basic_helpmsg.log 2> $LOGS_DIR/basic_helpmsg.err
	PERF_EXIT_CODE=$?

	"$DIR_PATH/../common/check_all_patterns_found.pl" \
		"PERF-REPORT" "NAME" "SYNOPSIS" "DESCRIPTION" "OPTIONS" \
		"OVERHEAD\s+CALCULATION" "SEE ALSO" < $LOGS_DIR/basic_helpmsg.log
	CHECK_EXIT_CODE=$?
	"$DIR_PATH/../common/check_all_patterns_found.pl" \
		"input" "verbose" "show-nr-samples" "show-cpu-utilization" \
		"threads" "comms" "pid" "tid" "dsos" "symbols" "symbol-filter" \
		< $LOGS_DIR/basic_helpmsg.log
	(( CHECK_EXIT_CODE += $? ))
	"$DIR_PATH/../common/check_all_patterns_found.pl" \
		"hide-unresolved" "sort" "fields" "parent" "exclude-other" \
		"column-widths" "field-separator" "dump-raw-trace" "children" \
		< $LOGS_DIR/basic_helpmsg.log
	(( CHECK_EXIT_CODE += $? ))
	"$DIR_PATH/../common/check_all_patterns_found.pl" \
		"call-graph" "max-stack" "inverted" "ignore-callees" "pretty" \
		"stdio" "tui" "gtk" "vmlinux" "kallsyms" "modules" \
		< $LOGS_DIR/basic_helpmsg.log
	(( CHECK_EXIT_CODE += $? ))
	"$DIR_PATH/../common/check_all_patterns_found.pl" \
		"force" "symfs" "cpu" "disassembler-style" "source" "asm-raw" \
		"show-total-period" "show-info" "branch-stack" "group" \
		< $LOGS_DIR/basic_helpmsg.log
	(( CHECK_EXIT_CODE += $? ))
	"$DIR_PATH/../common/check_all_patterns_found.pl" \
		"branch-history" "objdump" "demangle" "percent-limit" "percentage" \
		"header" "itrace" "full-source-path" "show-ref-call-graph" \
		< $LOGS_DIR/basic_helpmsg.log
	(( CHECK_EXIT_CODE += $? ))
	"$DIR_PATH/../common/check_no_patterns_found.pl" \
		"No manual entry for" < $LOGS_DIR/basic_helpmsg.err
	(( CHECK_EXIT_CODE += $? ))

	print_results $PERF_EXIT_CODE $CHECK_EXIT_CODE "help message"
	(( TEST_RESULT += $? ))
else
	print_testcase_skipped "help message"
fi


### basic execution

# test that perf report is even working
$CMD_PERF report -i $CURRENT_TEST_DIR/perf.data --stdio > $LOGS_DIR/basic_basic.log 2> $LOGS_DIR/basic_basic.err
PERF_EXIT_CODE=$?

REGEX_LOST_SAMPLES_INFO="#\s*Total Lost Samples:\s+$RE_NUMBER"
REGEX_SAMPLES_INFO="#\s*Samples:\s+(?:$RE_NUMBER)\w?\s+of\s+event\s+'$RE_EVENT_ANY'"
REGEX_LINES_HEADER="#\s*Children\s+Self\s+Command\s+Shared Object\s+Symbol"
REGEX_LINES="\s*$RE_NUMBER%\s+$RE_NUMBER%\s+\S+\s+\[kernel\.(?:vmlinux)|(?:kallsyms)\]\s+\[[k\.]\]\s+\w+"
"$DIR_PATH/../common/check_all_patterns_found.pl" \
	"$REGEX_LOST_SAMPLES_INFO" "$REGEX_SAMPLES_INFO" \
	"$REGEX_LINES_HEADER" "$REGEX_LINES" < $LOGS_DIR/basic_basic.log
CHECK_EXIT_CODE=$?
"$DIR_PATH/../common/check_errors_allowlisted.pl" \
	"$DIR_PATH/stderr-allowlist.txt" < $LOGS_DIR/basic_basic.err
(( CHECK_EXIT_CODE += $? ))

print_results $PERF_EXIT_CODE $CHECK_EXIT_CODE "basic execution"
(( TEST_RESULT += $? ))


### number of samples

# '--show-nr-samples' should show number of samples for each symbol
$CMD_PERF report --stdio -i $CURRENT_TEST_DIR/perf.data --show-nr-samples > $LOGS_DIR/basic_nrsamples.log 2> $LOGS_DIR/basic_nrsamples.err
PERF_EXIT_CODE=$?

REGEX_LINES_HEADER="#\s*Children\s+Self\s+Samples\s+Command\s+Shared Object\s+Symbol"
REGEX_LINES="\s*$RE_NUMBER%\s+$RE_NUMBER%\s+$RE_NUMBER\s+\S+\s+\[kernel\.(?:vmlinux)|(?:kallsyms)\]\s+\[[k\.]\]\s+\w+"
"$DIR_PATH/../common/check_all_patterns_found.pl" \
	"$REGEX_LINES_HEADER" "$REGEX_LINES" < $LOGS_DIR/basic_nrsamples.log
CHECK_EXIT_CODE=$?
"$DIR_PATH/../common/check_errors_allowlisted.pl" \
	"$DIR_PATH/stderr-allowlist.txt" < $LOGS_DIR/basic_nrsamples.err
(( CHECK_EXIT_CODE += $? ))

print_results $PERF_EXIT_CODE $CHECK_EXIT_CODE "number of samples"
(( TEST_RESULT += $? ))

# print overall results
print_overall_results "$TEST_RESULT"
exit $?
