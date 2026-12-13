#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Test: shmem_zc with -g (UBLK_F_NEED_GET_DATA) on loop target
#
# UBLK_F_NEED_GET_DATA is cleared when UBLK_F_SHMEM_ZC is set, so
# zero-copy writes from the registered hugetlbfs buffer keep iod->addr
# intact and non-matching writes fall back to the buffer passed by
# FETCH_REQ / COMMIT_AND_FETCH_REQ.

. "$(cd "$(dirname "$0")" && pwd)"/test_common.sh

ERR_CODE=0
HTLB_MNT=
OLD_NR_HP=

_cleanup_htlb() {
	if [ -n "$HTLB_MNT" ]; then
		rm -f "$HTLB_MNT"/ublk_buf
		umount "$HTLB_MNT"
		rmdir "$HTLB_MNT"
		HTLB_MNT=
	fi
	if [ -n "$OLD_NR_HP" ]; then
		echo "$OLD_NR_HP" > /proc/sys/vm/nr_hugepages
		OLD_NR_HP=
	fi
}

_exit_cleanup() {
	local devs=()
	local dev_id

	[ -f "${UBLK_TEST_DIR}/.ublk_devs" ] &&
		mapfile -t devs < "${UBLK_TEST_DIR}/.ublk_devs"
	for dev_id in "${devs[@]}"; do
		_ublk_del_dev "$dev_id"
	done
	rm -f "${UBLK_TEST_DIR}/.ublk_devs"
	_cleanup_htlb
	_remove_files
	[ -n "${UBLK_TEST_DIR:-}" ] && [ -d "${UBLK_TEST_DIR}" ] &&
		rmdir "${UBLK_TEST_DIR}" 2>/dev/null || true
}

_prep_test "shmem_zc" "loop target shmem zero-copy with -g test"

trap _exit_cleanup EXIT
trap 'exit 1' INT TERM

if ! _have_program fio; then
	echo "SKIP: fio not available"
	exit "$UBLK_SKIP_CODE"
fi

if ! _have_feature "SHMEM_ZC"; then
	echo "SKIP: SHMEM_ZC not supported"
	exit "$UBLK_SKIP_CODE"
fi

if ! grep -q hugetlbfs /proc/filesystems; then
	echo "SKIP: hugetlbfs not supported"
	exit "$UBLK_SKIP_CODE"
fi

HP_SIZE=$(awk '/^Hugepagesize:/ { print $2 * 1024 }' /proc/meminfo)
if [ -z "$HP_SIZE" ] || [ "$HP_SIZE" -lt 8192 ] ||
   [ "$HP_SIZE" -gt $((64 << 20)) ]; then
	echo "SKIP: unsupported hugepage size"
	exit "$UBLK_SKIP_CODE"
fi

HTLB_SIZE=$((HP_SIZE < (4 << 20) ? 4 << 20 : HP_SIZE))
NR_NEED=$((HTLB_SIZE / HP_SIZE + 2))

OLD_NR_HP=$(cat /proc/sys/vm/nr_hugepages)
echo $((OLD_NR_HP + NR_NEED)) > /proc/sys/vm/nr_hugepages
NR_HP=$(cat /proc/sys/vm/nr_hugepages)
if [ "$NR_HP" -lt $((OLD_NR_HP + HTLB_SIZE / HP_SIZE)) ]; then
	echo "SKIP: cannot allocate hugepages"
	exit "$UBLK_SKIP_CODE"
fi

HTLB_MNT=$(mktemp -d "${UBLK_TEST_DIR}/htlb_mnt_XXXXXX")
if ! mount -t hugetlbfs none "$HTLB_MNT"; then
	echo "SKIP: cannot mount hugetlbfs"
	rmdir "$HTLB_MNT"
	HTLB_MNT=
	exit "$UBLK_SKIP_CODE"
fi

HTLB_FILE="$HTLB_MNT/ublk_buf"
if ! fallocate -l "$HTLB_SIZE" "$HTLB_FILE"; then
	echo "SKIP: cannot allocate hugetlbfs buffer"
	exit "$UBLK_SKIP_CODE"
fi

_create_backfile 0 16M
BACKFILE="${UBLK_BACKFILES[0]}"

dev_id=$(_add_ublk_dev -t loop --shmem_zc --htlb "$HTLB_FILE" -g "$BACKFILE")
_check_add_dev "$TID" $?

# Zero-copy writes and reads using the registered hugetlbfs buffer
_run_fio_verify_io --filename=/dev/ublkb"${dev_id}" \
	--size=16M \
	--mem=mmaphuge:"$HTLB_FILE" \
	--hugepage-size="$HP_SIZE"
ERR_CODE=$?

# Non-matching anonymous buffers fall back to the FETCH_REQ copy buffer
if [ "$ERR_CODE" -eq 0 ]; then
	_run_fio_verify_io --filename=/dev/ublkb"${dev_id}" \
		--size=16M
	ERR_CODE=$?
fi

# Verify UBLK_F_NEED_GET_DATA (0x4) was cleared during ADD_DEV
if [ "$ERR_CODE" -eq 0 ]; then
	flags=$(_get_ublk_dev_flags "${dev_id}")
	if [ -z "$flags" ] || [ $((flags & 4)) -ne 0 ]; then
		echo "UBLK_F_NEED_GET_DATA not cleared (flags=$flags)"
		ERR_CODE=255
	fi
fi

# Delete device first so daemon releases the htlb mmap
_ublk_del_dev "${dev_id}"
_cleanup_htlb

_cleanup_test

_show_result "$TID" "$ERR_CODE"
