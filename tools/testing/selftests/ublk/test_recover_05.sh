#!/bin/bash
# SPDX-License-Identifier: GPL-2.0

. "$(cd "$(dirname "$0")" && pwd)"/test_common.sh

ERR_CODE=0
CANCEL_PROG="$(_ublk_test_top_dir)/ublk_cancel_ready"

_prep_test "recover" "QUIESCE_DEV waits for the requests owned by the server"

if ! _have_feature "QUIESCE"; then
	_cleanup_test
	exit "$UBLK_SKIP_CODE"
fi

# fault_inject completes each request after 3 seconds, so QUIESCE_DEV runs
# while the server owns the write. The write has to complete and the
# device has to get QUIESCED without a second QUIESCE_DEV.
delayed_commit()
{
	local id pid state="" busy=0 i ret=255

	id=$(_add_ublk_dev -t fault_inject -q 1 -d 2 -r 1 \
		--no_auto_part_scan --delay_us 3000000) || return 255
	timeout 20 dd if=/dev/zero of="/dev/ublkb$id" oflag=direct \
		bs=4k count=1 > /dev/null 2>&1 &
	pid=$!
	for i in $(seq 1 40); do
		busy=$(awk '{ print $1 + $2 }' "/sys/block/ublkb$id/inflight")
		[ "$busy" -gt 0 ] && break
		sleep 0.05
	done
	if [ "$busy" -eq 0 ]; then
		echo "the write did not reach the server"
	elif ! "$UBLK_PROG" quiesce -n "$id"; then
		echo "QUIESCE_DEV failed"
	elif ! wait "$pid"; then
		echo "the write failed"
	else
		for i in $(seq 1 50); do
			state=$(_get_ublk_dev_state "$id")
			[ "$state" = "QUIESCED" ] && break
			sleep 0.1
		done
		echo "write done, device $state"
		[ "$state" = "QUIESCED" ] && ret=0
	fi
	kill "$pid" > /dev/null 2>&1
	"$UBLK_PROG" del -n "$id" > /dev/null 2>&1
	return "$ret"
}

# the quiesce_* modes are described in ublk_cancel_ready.c
for mode in delayed_commit quiesce_get_data quiesce_held_buf \
		quiesce_all_busy quiesce_server_exit quiesce_killed; do
	dmesg_before=$(dmesg | wc -l)
	if [ "$mode" = delayed_commit ]; then
		delayed_commit > "$UBLK_TMP" 2>&1
	else
		timeout 60 "$CANCEL_PROG" "$mode" > "$UBLK_TMP" 2>&1
	fi
	res=$?
	msg=""

	if dmesg | tail -n +"$((dmesg_before + 1))" | \
			grep -q -e "BUG:" -e "Oops" -e "WARNING:"; then
		msg="$mode: kernel oops/warning"
		ERR_CODE=255
	elif [ "$res" -eq "$UBLK_SKIP_CODE" ]; then
		[ "$ERR_CODE" -eq 0 ] && ERR_CODE=$UBLK_SKIP_CODE
	elif [ "$res" -ne 0 ]; then
		msg="$mode: failed ($res)"
		ERR_CODE=255
	fi
	# the output once: on failure, or always when not quiet
	[ -n "$msg" ] && echo "$msg"
	if [ -n "$msg" ] || [ "$UBLK_TEST_QUIET" -eq 0 ]; then
		cat "$UBLK_TMP"
	fi
done

_cleanup_test
_show_result $TID $ERR_CODE
