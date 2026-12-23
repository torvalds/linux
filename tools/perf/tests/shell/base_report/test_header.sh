#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# perf_report :: Header options (exclusive)

#
#	test_header of perf_report test
#	Author: Michael Petlan <mpetlan@redhat.com>
#
#	Description:
#
#		This test tests --header-only and header timestamp handling
#	of perf report command.
#
#

DIR_PATH="$(dirname "$0")"
TEST_RESULT=0

# include working environment
. "$DIR_PATH/../common/init.sh"

prepare_report_data

test -d "$HEADER_TAR_DIR" || mkdir -p "$HEADER_TAR_DIR"


### header

# '--header' and '--header-only' should show perf report header
$CMD_PERF report -i "$CURRENT_TEST_DIR/perf.data" --stdio --header-only \
	> "$LOGS_DIR/basic_header.log"
PERF_EXIT_CODE=$?

escape_re()
{
	printf '%s' "$1" | sed 's/[][\.^$*+?(){}|/]/\\&/g'
}

REGEX_LINE_TIMESTAMP="#\s+captured on\s*:\s*$RE_DATE_TIME"
REGEX_LINE_HOSTNAME="#\s+hostname\s*:\s*$(escape_re "$MY_HOSTNAME")\$"
REGEX_LINE_KERNEL="#\s+os release\s*:\s*$(escape_re "$MY_KERNEL_VERSION")\$"
REGEX_LINE_PERF="#\s+perf version\s*:\s*\S+"
REGEX_LINE_ARCH="#\s+arch\s*:\s*$(escape_re "$MY_ARCH")\$"
REGEX_LINE_CPUS_ONLINE="#\s+nrcpus online\s*:\s*$(escape_re "$MY_CPUS_ONLINE")\$"
REGEX_LINE_CPUS_AVAIL="#\s+nrcpus avail\s*:\s*$(escape_re "$MY_CPUS_AVAILABLE")\$"
# disable precise check for "nrcpus avail" in BASIC runmode
if [ "$PERFTOOL_TESTSUITE_RUNMODE" -lt "$RUNMODE_STANDARD" ]; then
	REGEX_LINE_CPUS_AVAIL="#\s+nrcpus avail\s*:\s*$RE_NUMBER\$"
fi
"$DIR_PATH/../common/check_all_patterns_found.pl" \
	"$REGEX_LINE_TIMESTAMP" "$REGEX_LINE_HOSTNAME" "$REGEX_LINE_KERNEL" \
	"$REGEX_LINE_PERF" "$REGEX_LINE_ARCH" "$REGEX_LINE_CPUS_ONLINE" \
	"$REGEX_LINE_CPUS_AVAIL" < "$LOGS_DIR/basic_header.log"
CHECK_EXIT_CODE=$?

print_results $PERF_EXIT_CODE $CHECK_EXIT_CODE "header"
(( TEST_RESULT += $? ))

# '--header' and '--header-only' should use creation time
OLD_TIMESTAMP=$($CMD_PERF report --stdio --header-only \
	-i "$CURRENT_TEST_DIR/perf.data" | grep "captured on")
PERF_EXIT_CODE=$?

(
	tar -C "$CURRENT_TEST_DIR" -c perf.data | xz > "$CURRENT_TEST_DIR/perf.data.tar.xz"
	xzcat "$CURRENT_TEST_DIR/perf.data.tar.xz" | tar x -C "$HEADER_TAR_DIR"
)
(( PERF_EXIT_CODE += $? ))

NEW_TIMESTAMP=$($CMD_PERF report --stdio --header-only \
	-i "$HEADER_TAR_DIR/perf.data" | grep "captured on")
(( PERF_EXIT_CODE += $? ))

test "$OLD_TIMESTAMP" = "$NEW_TIMESTAMP"
CHECK_EXIT_CODE=$?

print_results $PERF_EXIT_CODE $CHECK_EXIT_CODE "header timestamp"
(( TEST_RESULT += $? ))

# print overall results
print_overall_results "$TEST_RESULT"
exit $?
