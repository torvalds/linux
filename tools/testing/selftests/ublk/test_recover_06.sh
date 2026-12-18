#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# STOP_DEV, QUIESCE_DEV and killing ublk server while the block layer
# emulates FUA writes.
#
# The loop target has volatile cache but no FUA, so an O_DSYNC direct
# write is done as the data, then a post-flush. Without I/O scheduler the
# write keeps its tag after ublk ends the data, and the post-flush can't be
# dispatched while the queue is quiesced. STOP_DEV must not wait for such
# a write, and QUIESCE_DEV must not time out on it. ublk server may have
# fetched the tag of such a write again, and that command has to be
# canceled when the server is killed. A quiesced device is recovered by a
# new server before it is deleted.

. "$(cd "$(dirname "$0")" && pwd)"/test_common.sh

ERR_CODE=0

if ! _have_program fio || ! fio --enghelp=io_uring > /dev/null 2>&1; then
	exit "$UBLK_SKIP_CODE"
fi

_prep_test "recover" "stop, quiesce and kill with emulated FUA writes in flight"

_create_backfile 0 256M
ADD_ARGS=(-t loop -r 1 "${UBLK_BACKFILES[0]}")

# return 0 on success, 1 on failure, 2 on a hang, 4 to skip
stop_with_fua_writes()
{
	local mode=$1
	local id=$2
	local q=/sys/block/ublkb"$id"/queue
	local fio_pid pid state i busy ret=0

	if [ "$(cat "$q"/write_cache)" != "write back" ] || \
			[ "$(cat "$q"/fua)" != 0 ]; then
		return 4
	fi
	echo none > "$q"/scheduler

	fio --name=fua --filename=/dev/ublkb"$id" --rw=randwrite --bs=4k \
		--direct=1 --ioengine=io_uring --iodepth=8 --sync=dsync \
		--time_based --runtime=60 > /dev/null 2>&1 &
	fio_pid=$!
	for i in $(seq 1 50); do
		busy=$(awk '{ print $1 + $2 }' /sys/block/ublkb"$id"/inflight)
		[ "$busy" -gt 0 ] && break
		sleep 0.1
	done
	sleep 0.5

	if [ "$mode" = kill ]; then
		kill -9 "$(_get_ublk_daemon_pid "$id")"
	else
		# output to a file: a hung kublk must not hold the test's stdout
		"$UBLK_PROG" "$mode" -n "$id" > "$UBLK_TMP" 2>&1 &
		pid=$!
		for i in $(seq 1 300); do
			kill -0 "$pid" 2> /dev/null || break
			sleep 0.1
		done
		if kill -0 "$pid" 2> /dev/null; then
			echo "$mode: still blocked after 30 seconds"
			kill "$fio_pid" 2> /dev/null
			return 2
		fi
		if ! wait "$pid"; then
			echo "$mode failed"
			cat "$UBLK_TMP"
			ret=1
		fi
	fi

	if [ "$ret" -eq 0 ] && [ "$mode" != stop ]; then
		for i in $(seq 1 300); do
			state=$(_get_ublk_dev_state "$id")
			[ "$state" = "QUIESCED" ] && break
			sleep 0.1
		done
		if [ "$state" != "QUIESCED" ] && [ "$mode" = kill ]; then
			echo "kill: device still $state after 30 seconds"
			kill "$fio_pid" 2> /dev/null
			return 2
		elif [ "$state" != "QUIESCED" ]; then
			echo "quiesce left the device $state"
			ret=1
		else
			state=$(_recover_ublk_dev -n "$id" "${ADD_ARGS[@]}")
			if [ "$state" != "LIVE" ]; then
				echo "recovery left the device $state"
				ret=1
			fi
		fi
	fi

	kill "$fio_pid" 2> /dev/null
	_ublk_del_dev "$id" > /dev/null 2>&1
	wait "$fio_pid" 2> /dev/null
	return "$ret"
}

for mode in stop quiesce kill; do
	if [ "$mode" = quiesce ] && ! _have_feature "QUIESCE"; then
		continue
	fi
	for i in 1 2 3; do
		dev_id=$(_add_ublk_dev "${ADD_ARGS[@]}")
		_check_add_dev "$TID" $?

		stop_with_fua_writes "$mode" "$dev_id"
		res=$?
		if [ "$res" -eq 4 ]; then
			_ublk_del_dev "$dev_id"
			_cleanup_test
			exit "$UBLK_SKIP_CODE"
		elif [ "$res" -eq 2 ]; then
			# the device can't be deleted any more, exit right away
			_show_result "$TID" 255
		elif [ "$res" -ne 0 ]; then
			ERR_CODE=255
		fi
	done
done

_cleanup_test
_show_result "$TID" "$ERR_CODE"
