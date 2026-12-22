#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Shared bring-up for the J1939 selftest wrappers. A wrapper sources this
# file and runs the test binary of the same name, without .sh:
#
#	source "$(dirname "$0")/j1939_lib.sh"
#
# By default it creates and deletes two vcan interfaces: CANIF (default vcan0)
# for the J1939 sockets and CANIF_RAW (default vcan1) for the CAN_RAW peer. It
# routes frames between them with the CAN gateway, runs the test binary through
# the kselftest net lib and reports the result. The tests send frames as other
# nodes, so they must not run on a real CAN bus. The test is skipped if an
# interface name does not start with "vcan".
#
# J1939_SHARED_IF=1 puts the peer on CANIF and needs no gateway. The peer may
# then read a frame before the stack has handled the echo of that frame, and a
# quick reply from the peer can cancel a TP session. Behind the gateway, with
# RPS turned off on CANIF_RAW, the peer reads each frame only after the stack
# has handled its echo; if RPS cannot be turned off, setup() warns.
#
# A wrapper whose test opens no CAN_RAW socket sets J1939_NO_PEER=1 before it
# sources this file. Then the library sets up no CANIF_RAW vcan and no
# gateway. A test that passes J1939_NEEDS_RAW fails at start.
#
# For the J1939_STRICT_TIMING timing mode, see j1939_helpers.h.

# shellcheck disable=SC2034 # used by tests_run in lib.sh
ALL_TESTS="j1939_run"

test_dir=$(dirname "$0")
net_dir=$test_dir/..
# shellcheck source=../lib.sh
source "$net_dir/lib.sh"

export CANIF=${CANIF:-"vcan0"}

# where the CAN_RAW peer runs: gateway (default), shared or none
if [ "${J1939_NO_PEER:-0}" = 1 ]; then
	export J1939_NO_PEER
	unset CANIF_RAW
	j1939_peer=none
elif [ "${J1939_SHARED_IF:-0}" = 1 ]; then
	export CANIF_RAW=$CANIF
	j1939_peer=shared
else
	export CANIF_RAW=${CANIF_RAW:-"vcan1"}
	j1939_peer=gateway
fi

J1939_TEST_PROG=$(basename "$0" .sh)

# Undo only what this script did: delete a vcan we created, and bring
# down an interface only if we brought it up. A failed setup() (e.g. an
# interface already exists) must not disturb a pre-existing interface.
created=()
brought_up=()

j1939_skip()
{
	echo "SKIP: $1"
	exit "$ksft_skip"
}

vcan_setup()
{
	local dev=$1

	if [[ $dev != vcan* ]]; then
		j1939_skip "interface name '$dev' does not start with vcan"
	fi

	if ip link show "$dev" >/dev/null 2>&1; then
		j1939_skip "$dev already exists; delete it and run the test again"
	fi

	if ! ip link add name "$dev" type vcan; then
		j1939_skip "cannot create $dev (no vcan support or no permission)"
	fi
	created+=("$dev")

	if ! ip link set dev "$dev" up; then
		j1939_skip "cannot bring up $dev"
	fi
	brought_up+=("$dev")
}

# With RPS, the peer could get a frame on another CPU before the stack
# has handled its echo. An empty mask reads as zeros and commas.
rps_off()
{
	local rps=/sys/class/net/$1/queues/rx-0/rps_cpus

	[ -e "$rps" ] || return 0
	[ -n "$(tr -d '0,\n' < "$rps")" ] || return 0
	echo 0 2>/dev/null > "$rps"
}

setup()
{
	local gw=$test_dir/j1939_gw
	local rc

	vcan_setup "$CANIF"

	# shared or none: no second vcan
	[ "$j1939_peer" = gateway ] || return 0

	if [ "$CANIF_RAW" = "$CANIF" ]; then
		j1939_skip "CANIF_RAW is CANIF ($CANIF); set another CANIF_RAW or J1939_SHARED_IF=1"
	fi

	vcan_setup "$CANIF_RAW"

	if ! rps_off "$CANIF_RAW"; then
		echo "WARNING: RPS stays on for $CANIF_RAW; the peer can overtake the stack's echo"
	fi

	# rtnetlink does not load can-gw on demand
	modprobe -q can-gw 2>/dev/null

	"$gw" "$CANIF" "$CANIF_RAW"
	rc=$?

	# shell: 126 not executable, 127 not found, 128+n killed by signal n
	if [ "$rc" -ge 126 ]; then
		echo "FAIL: $gw did not run or crashed (exit $rc)"
		exit "$ksft_fail"
	fi

	if [ "$rc" -ne 0 ]; then
		j1939_skip "cannot route $CANIF <-> $CANIF_RAW (can-gw?); try J1939_SHARED_IF=1"
	fi
}

cleanup()
{
	local dev

	for dev in "${brought_up[@]}"; do
		ip link set dev "$dev" down 2>/dev/null
	done
	for dev in "${created[@]}"; do
		ip link delete "$dev" 2>/dev/null
	done
}

j1939_run()
{
	local rc

	"$test_dir/$J1939_TEST_PROG"
	rc=$?

	# The test binary exits ksft_skip when it cannot run (see
	# j1939_test_main()); keep that a skip instead of letting check_err
	# turn any non-zero into a failure.
	if [ "$rc" -eq "$ksft_skip" ]; then
		ret_set_ksft_status "$ksft_skip" ""
	else
		check_err "$rc"
	fi
	log_test "$J1939_TEST_PROG"
}

trap cleanup EXIT
setup

tests_run

exit "$EXIT_STATUS"
