#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Short write and read: the server completes a request with fewer bytes
# than asked.
#
# The loop target's backing file lives on a tmpfs with room for 16 blocks
# and one page. 17 blocks are written with O_DIRECT: the first 16 fit,
# and the server can store only one page of the last one, so it completes
# that request short. The kernel must complete only that page and requeue
# the rest, which then fails with ENOSPC. So the write must stop with
# ENOSPC at block 16, and every block reported as written must read back.
#
# Then the backing file is cut to one page and the first block is read:
# the server completes that read short, the rest reads nothing, so the
# read must fail, while a read of the first page alone must work.

. "$(cd "$(dirname "$0")" && pwd)"/test_common.sh

if ! _have_program cmp; then
	exit "$UBLK_SKIP_CODE"
fi

ERR_CODE=0
NR_RUN=0
STOP=0
HTLB_MNT=
OLD_NR_HP=

PS=$(getconf PAGESIZE)
BS=$((16 * PS))
NR_FIT=16
NR_BLKS=$((NR_FIT + 1))

_prep_test "loop" "short write and read must not be reported as complete"

MNT=$(_create_tmp_dir)
BACKFILE="${MNT}/backfile"
PATTERN="${UBLK_TEST_DIR}/pattern"
READBACK="${UBLK_TEST_DIR}/readback"
LOG="${UBLK_TEST_DIR}/io.log"

_mount_tmpfs() {
	if ! mount -t tmpfs -o size=$((NR_FIT * BS + PS)) tmpfs "$MNT"; then
		echo "can't mount tmpfs on $MNT"
		return 1
	fi
	truncate -s $((2 * NR_BLKS * BS)) "$BACKFILE"
}

_umount_tmpfs() {
	mountpoint -q "$MNT" || return 0
	rm -f "$BACKFILE"
	if ! umount "$MNT"; then
		echo "can't umount $MNT, stop here"
		STOP=1
		return 1
	fi
}

# Add the device on a fresh tmpfs, set DEV_ID. Returns the add result.
_setup_dev() {
	local ret

	_mount_tmpfs || return "$UBLK_SKIP_CODE"
	DEV_ID=$(_add_ublk_dev -t loop "$@" "$BACKFILE")
	ret=$?
	if [ "$ret" -ne 0 ]; then
		[ "$ret" -ne "$UBLK_SKIP_CODE" ] && echo "can't add ublk device: $*"
		_umount_tmpfs
		return "$ret"
	fi
}

_cleanup_htlb() {
	if [ -n "$HTLB_MNT" ]; then
		rm -f "$HTLB_MNT"/buf
		umount "$HTLB_MNT"
		_remove_tmp_dir "$HTLB_MNT"
		HTLB_MNT=
	fi
	if [ -n "$OLD_NR_HP" ]; then
		echo "$OLD_NR_HP" > /proc/sys/vm/nr_hugepages
		OLD_NR_HP=
	fi
}

# Don't leave the device, the mounts or the huge pages behind if interrupted.
# The signal trap runs only after the current command, so a device that is
# being added is in .ublk_devs by then.
_exit_cleanup() {
	local devs=()
	local dev_id

	[ -f "${UBLK_TEST_DIR}/.ublk_devs" ] &&
		mapfile -t devs < "${UBLK_TEST_DIR}/.ublk_devs"
	for dev_id in "${devs[@]}"; do
		_ublk_del_dev "$dev_id"
	done
	_umount_tmpfs
	_cleanup_htlb
}
trap _exit_cleanup EXIT
trap 'exit 1' INT TERM

# Cut the backing file to one page: a read of the first block is completed
# short and its rest reads nothing, so it must fail with EIO. The read
# command follows the device id.
_check_short_read() {
	local dev_id=$1
	shift

	truncate -s "$PS" "$BACKFILE"
	if "$@" > "$LOG" 2>&1; then
		echo "read past the end of the backing file didn't fail"
		return 1
	fi
	if ! grep -q "Input/output error" "$LOG"; then
		echo "read past the end of the backing file didn't fail with EIO"
		return 1
	fi
	dd if=/dev/ublkb"${dev_id}" of="$READBACK" bs="$PS" count=1 \
		iflag=direct status=none || return 1
}

_dd_read_blk() {
	LC_ALL=C dd if=/dev/ublkb"$1" of=/dev/null bs="$BS" count=1 iflag=direct
}

# Check that the first $2 blocks of /dev/ublkb$1 read back as $3
_check_readback() {
	local dev_id=$1
	local nr=$2
	local expect=$3

	dd if=/dev/ublkb"${dev_id}" of="$READBACK" bs="$BS" count="$nr" \
		iflag=direct status=none
	cmp "$READBACK" <(head -c $((nr * BS)) "$expect")
}

# Returns 0 on pass, UBLK_SKIP_CODE if the mode isn't supported, 255 on fail
_short_write_test() {
	local mode="${*:-copy}"
	local dev_id
	local nr_out
	local ret=0

	_setup_dev "$@" || return $?
	dev_id=$DEV_ID

	LC_ALL=C dd if="$PATTERN" of=/dev/ublkb"${dev_id}" bs="$BS" \
		count="$NR_BLKS" oflag=direct 2> "$LOG"
	nr_out=$(sed -n 's/^\([0-9]*\)+[0-9]* records out$/\1/p' "$LOG")
	nr_out=${nr_out:-0}

	if [ "$nr_out" -ne "$NR_FIT" ]; then
		echo "$mode: $nr_out blocks reported written, expected $NR_FIT"
		ret=255
	elif ! grep -q "No space left on device" "$LOG"; then
		echo "$mode: write didn't fail with ENOSPC"
		ret=255
	fi
	if ! _check_readback "$dev_id" "$nr_out" "$PATTERN"; then
		echo "$mode: data reported as written doesn't read back"
		ret=255
	fi
	[ "$ret" -ne 0 ] && cat "$LOG"

	if ! _check_short_read "$dev_id" _dd_read_blk "$dev_id" ||
	   ! cmp -n "$PS" "$READBACK" "$PATTERN"; then
		echo "$mode: short read isn't handled"
		cat "$LOG"
		ret=255
	fi

	_ublk_del_dev "${dev_id}"
	_umount_tmpfs || ret=255
	return $ret
}

_fio_read_blk() {
	LC_ALL=C fio --name=short_read --filename=/dev/ublkb"$1" --rw=read --bs="$BS" \
		--size="$BS" --direct=1 --ioengine=psync --mem=mmaphuge:"$2" \
		--hugepage-size="$3"
}

# Same with shmem zero copy: fio writes from a hugetlbfs buffer that kublk
# has registered, so the request pages are the server's buffer.
_short_write_shmem_zc_test() {
	local mode="--shmem_zc"
	local hp_size
	local htlb_file
	local dev_id
	local nr_ok=$NR_FIT
	local ret=0

	if ! _have_program fio || ! grep -q hugetlbfs /proc/filesystems; then
		return "$UBLK_SKIP_CODE"
	fi
	hp_size=$(awk '/^Hugepagesize:/ { print $2 * 1024 }' /proc/meminfo)
	# skip huge pages that are too small, or too big to spare a few
	if [ -z "$hp_size" ] || [ "$hp_size" -lt "$BS" ] ||
	   [ "$hp_size" -gt $((64 << 20)) ]; then
		return "$UBLK_SKIP_CODE"
	fi

	OLD_NR_HP=$(cat /proc/sys/vm/nr_hugepages)
	echo $((OLD_NR_HP + 4)) > /proc/sys/vm/nr_hugepages
	HTLB_MNT=$(_create_tmp_dir)
	htlb_file="${HTLB_MNT}/buf"
	if ! mount -t hugetlbfs none "$HTLB_MNT"; then
		_remove_tmp_dir "$HTLB_MNT"
		HTLB_MNT=
		_cleanup_htlb
		return "$UBLK_SKIP_CODE"
	fi
	# fails if the huge pages can't be had, or another test took them
	if ! fallocate -l "$hp_size" "$htlb_file"; then
		_cleanup_htlb
		return "$UBLK_SKIP_CODE"
	fi

	if _setup_dev --shmem_zc --htlb "$htlb_file"; then
		dev_id=$DEV_ID
		# fio fills each write buffer with 0x5a, which is 'Z'
		LC_ALL=C fio --name=short_write --filename=/dev/ublkb"${dev_id}" \
			--rw=write --bs="$BS" --size=$((NR_BLKS * BS)) \
			--direct=1 --ioengine=psync --mem=mmaphuge:"$htlb_file" \
			--hugepage-size="$hp_size" \
			--verify=pattern --verify_pattern=0x5a --do_verify=0 \
			> "$LOG" 2>&1
		if ! grep -q "No space left on device" "$LOG"; then
			echo "$mode: write didn't fail with ENOSPC"
			nr_ok=$NR_BLKS
			ret=255
		elif ! grep -q "write offset=$((NR_FIT * BS))," "$LOG"; then
			echo "$mode: write failed at the wrong offset"
			ret=255
		fi
		head -c $((NR_BLKS * BS)) /dev/zero | tr '\0' 'Z' > "$PATTERN.Z"
		if ! _check_readback "$dev_id" "$nr_ok" "$PATTERN.Z"; then
			echo "$mode: data reported as written doesn't read back"
			ret=255
		fi
		[ "$ret" -ne 0 ] && cat "$LOG"

		if ! _check_short_read "$dev_id" _fio_read_blk "$dev_id" \
				"$htlb_file" "$hp_size" ||
		   ! cmp -n "$PS" "$READBACK" "$PATTERN.Z"; then
			echo "$mode: short read isn't handled"
			cat "$LOG"
			ret=255
		fi
		rm -f "$PATTERN.Z"

		# Delete the device first so kublk releases the buffer
		_ublk_del_dev "${dev_id}"
		_umount_tmpfs || ret=255
	else
		ret=$?
	fi

	_cleanup_htlb
	return $ret
}

_run() {
	local ret

	[ "$STOP" -ne 0 ] && return
	"$@"
	ret=$?
	if [ "$ret" -eq 0 ]; then
		NR_RUN=$((NR_RUN + 1))
	elif [ "$ret" -ne "$UBLK_SKIP_CODE" ]; then
		NR_RUN=$((NR_RUN + 1))
		ERR_CODE=255
	fi
}

dd if=/dev/urandom of="$PATTERN" bs="$BS" count="$NR_BLKS" status=none

_run _short_write_test
_have_feature "USER_COPY" && _run _short_write_test -u
_have_feature "ZERO_COPY" && _run _short_write_test -z
_have_feature "AUTO_BUF_REG" && _run _short_write_test --auto_zc
_have_feature "BATCH_IO" && _run _short_write_test -b
_have_feature "SHMEM_ZC" && _run _short_write_shmem_zc_test

rm -f "$PATTERN" "$READBACK" "$LOG"
[ "$STOP" -eq 0 ] && _remove_tmp_dir "$MNT"
[ "$NR_RUN" -eq 0 ] && [ "$ERR_CODE" -eq 0 ] && ERR_CODE=$UBLK_SKIP_CODE
_cleanup_test
_show_result "$TID" "$ERR_CODE"
