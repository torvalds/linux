#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# perf_report :: Symbol filtering (exclusive)

#
#	test_symbols of perf_report test
#	Author: Michael Petlan <mpetlan@redhat.com>
#
#	Description:
#
#		This test tests --symbols and --symbol-filter options
#	of perf report command.
#
#

DIR_PATH="$(dirname "$0")"
TEST_RESULT=0

# include working environment
. "$DIR_PATH/../common/init.sh"

prepare_report_data


### non-existing symbol

# '--symbols' should show only the given symbols
$CMD_PERF report --stdio -i "$CURRENT_TEST_DIR/perf.data" \
	--symbols=dummynonexistingsymbol \
	> "$LOGS_DIR/basic_symbols.log" 2> "$LOGS_DIR/basic_symbols.err"
PERF_EXIT_CODE=$?

"$DIR_PATH/../common/check_all_lines_matched.pl" \
	"$RE_LINE_EMPTY" "$RE_LINE_COMMENT" < "$LOGS_DIR/basic_symbols.log"
CHECK_EXIT_CODE=$?
"$DIR_PATH/../common/check_errors_allowlisted.pl" \
	"$DIR_PATH/stderr-allowlist.txt" < "$LOGS_DIR/basic_symbols.err"
(( CHECK_EXIT_CODE += $? ))

print_results $PERF_EXIT_CODE $CHECK_EXIT_CODE "non-existing symbol"
(( TEST_RESULT += $? ))


### symbol filter

# '--symbol-filter' should filter symbols based on substrings
$CMD_PERF report --stdio -i "$CURRENT_TEST_DIR/perf.data" --symbol-filter=map \
	> "$LOGS_DIR/basic_symbolfilter.log" 2> "$LOGS_DIR/basic_symbolfilter.err"
PERF_EXIT_CODE=$?

grep -P -v '^#' "$LOGS_DIR/basic_symbolfilter.log" | grep -P '\s+[\d\.]+%' | \
	"$DIR_PATH/../common/check_all_lines_matched.pl" "\[[k\.]\]\s+.*map"
CHECK_EXIT_CODE=$?
"$DIR_PATH/../common/check_errors_allowlisted.pl" \
	"$DIR_PATH/stderr-allowlist.txt" < "$LOGS_DIR/basic_symbolfilter.err"
(( CHECK_EXIT_CODE += $? ))

print_results $PERF_EXIT_CODE $CHECK_EXIT_CODE "symbol filter"
(( TEST_RESULT += $? ))

# print overall results
print_overall_results "$TEST_RESULT"
exit $?
