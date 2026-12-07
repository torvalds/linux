#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Helpers for DPLL selftests. Provides wrappers around the iproute2 dpll
# tool and around the dpllsim configfs interface for creating virtual DPLL
# devices. Sourcing this file only defines functions and variables. A
# script calls dpll_lib_check_prereqs first, then dpll_lib_lock unless it
# only reads a device the user named, and dpll_lib_init when it can run
# against an existing device. net/lib.sh
# must be sourced first, it provides ksft_skip, ksft_fail, busywait and
# log_info.
#
# Copyright (c) 2026 Red Hat, Inc.
#
# shellcheck disable=SC2034,SC2154 # the globals set here are read by the
# scripts and ksft_skip is defined by net/lib.sh

CONFIGFS_DIR="/sys/kernel/config"
DPLLSIM_CFG="$CONFIGFS_DIR/dpllsim"

# Next clock-id handed out by dpllsim_alloc_clock_id. The lookups of the
# dpllsim helpers match on the module name as well, which is what keeps
# the tests away from the devices of other drivers whatever clock-id
# those use. The random start only avoids collisions between runs, as
# the devices are named after their clock-id in configfs.
DPLLSIM_NEXT_CLOCK_ID=$((96000 + RANDOM))

##############################################################################
# Prerequisites and device selection

dpll_lib_check_prereqs()
{
	if [ "$EUID" -ne 0 ]; then
		echo "SKIP: must be run as root"
		exit "$ksft_skip"
	fi

	local cmd
	for cmd in jq dpll mountpoint; do
		if ! command -v "$cmd" &> /dev/null; then
			echo "SKIP: $cmd not found"
			exit "$ksft_skip"
		fi
	done

	# Every release of the dpll tool prints the help of an object
	# without connecting to the kernel, main() skips the netlink init
	# for it. A kernel without DPLL passes here and is a skip once the
	# device dump of dpll_lib_init fails, see __dpll_lib_dump_failed.
	if ! dpll device help 2>&1 | grep -q "show"; then
		echo "SKIP: dpll tool too old, missing 'device show'"
		exit "$ksft_skip"
	fi
}

# The scripts that create dpllsim devices share the one dpllsim directory
# and cannot run alongside each other, so each takes a lock on
# DPLL_LOCK_FILE before it mounts or creates anything and skips when
# another run holds it. The file lives under /run rather than in the
# world-writable /tmp, where a planted symlink could redirect the open.
DPLL_RUN_DIR="/run/dpll-selftest"
DPLL_LOCK_FILE="$DPLL_RUN_DIR/lock"
DPLL_LOCK_FD=""

# Create DPLL_RUN_DIR private when it is missing and make an existing
# one private too, whatever the umask, others that can write to it
# could plant a symlink in place of the lock file. An existing one has
# to be a directory of the user that runs the tests and no symlink, or
# making it private would not keep others out. Skip when any of that
# fails.
dpll_lib_run_dir()
{
	mkdir -m 0700 "$DPLL_RUN_DIR" 2>/dev/null
	if [ -L "$DPLL_RUN_DIR" ] || ! [ -d "$DPLL_RUN_DIR" ] ||
	   ! [ -O "$DPLL_RUN_DIR" ] ||
	   ! chmod 0700 "$DPLL_RUN_DIR" 2>/dev/null; then
		echo "SKIP: cannot set up $DPLL_RUN_DIR"
		exit "$ksft_skip"
	fi
}

dpll_lib_lock()
{
	if ! command -v flock &> /dev/null; then
		echo "SKIP: flock not found"
		exit "$ksft_skip"
	fi
	dpll_lib_run_dir
	# A redirection that fails makes exec return non-zero here, bash
	# exits the shell for it only in POSIX mode. A symlink in place of
	# the file is refused, and the file is opened for appending, so
	# that nothing is truncated should the name lead elsewhere.
	if [ -L "$DPLL_LOCK_FILE" ] ||
	   ! { exec {DPLL_LOCK_FD}>> "$DPLL_LOCK_FILE"; } 2>/dev/null; then
		echo "SKIP: cannot open $DPLL_LOCK_FILE"
		exit "$ksft_skip"
	fi
	if ! flock -n "$DPLL_LOCK_FD"; then
		echo "SKIP: another dpll selftest run is in progress"
		exit "$ksft_skip"
	fi
}

# Detect the DPLL device to test. DPLL_DEV_ID may be set by the user to
# force a specific device. Otherwise DPLL_DRIVER names the driver whose
# first device is taken, by the module name the device reports, dpllsim
# standing for a simulated device the script creates, and a system
# without a device of that driver is a skip. With neither set the first
# device that is not a dpllsim one is taken, so that an instance of the
# simulator left behind by an earlier run is not mistaken for hardware.
# A simulator that is built in reports the module name "kernel", an
# instance of it is taken like any other device. Sets DPLL_DEV_ID (may
# end up empty) and DPLL_MODULE_NAME. A device dump that fails must not
# be taken for a system without a device, see __dpll_lib_dump_failed.
dpll_lib_init()
{
	local out

	DPLL_MODULE_NAME=""

	if [ -n "${DPLL_DEV_ID:-}" ]; then
		# A device that is there but cannot be queried fails below,
		# only one missing from the dump is a skip.
		out=$(dpll device show -j 2>/dev/null) || __dpll_lib_dump_failed
		if ! jq -e --arg id "$DPLL_DEV_ID" \
		     'any(.device[]?; (.id | tostring) == $id)' \
		     <<< "$out" > /dev/null; then
			echo "SKIP: DPLL device \"$DPLL_DEV_ID\" not found"
			exit "$ksft_skip"
		fi
	elif [ "${DPLL_DRIVER:-}" = "dpllsim" ]; then
		DPLL_DEV_ID=""
	elif [ -n "${DPLL_DRIVER:-}" ]; then
		out=$(dpll device show -j 2>/dev/null) || __dpll_lib_dump_failed
		DPLL_DEV_ID=$(jq -r --arg mod "$DPLL_DRIVER" '[.device[]? |
				      select(.["module-name"] == $mod)
				     ][0].id // empty' <<< "$out")
		if [ -z "$DPLL_DEV_ID" ]; then
			echo "SKIP: no DPLL device of driver \"$DPLL_DRIVER\""
			exit "$ksft_skip"
		fi
	else
		out=$(dpll device show -j 2>/dev/null) || __dpll_lib_dump_failed
		DPLL_DEV_ID=$(jq -r '[.device[]? |
				      select(.["module-name"] != "dpllsim")
				     ][0].id // empty' <<< "$out")
	fi

	if [ -n "$DPLL_DEV_ID" ] &&
	   ! DPLL_MODULE_NAME=$(dpll_device_get_module "$DPLL_DEV_ID"); then
		echo "FAIL: cannot query DPLL device $DPLL_DEV_ID"
		exit "$ksft_fail"
	fi
}

# The device dump failed. The dpll tool reports a kernel without the
# DPLL netlink family with the same message in every release, such a
# kernel is a skip. With the family there the failed dump is a failure
# of what the tests cover, whichever drivers provide the devices. The
# simulator says nothing about it, other drivers select DPLL as well.
__dpll_lib_dump_failed()
{
	if { dpll device show -j > /dev/null; } 2>&1 |
	   grep -q "DPLL subsystem not available"; then
		echo "SKIP: DPLL subsystem not available"
		exit "$ksft_skip"
	fi
	echo "FAIL: cannot dump DPLL devices"
	exit "$ksft_fail"
}

##############################################################################
# Device queries
#
# "dpll device show id X -j" prints a flat object, a dump wraps its
# objects in {"device":[...]}. The helpers normalize with
# (.device[0]? // .) before extracting fields, so that either shape
# works. The tool is run first and jq only on what it printed, so that a
# failed query returns an error instead of the empty output a missing
# field produces too.

dpll_device_json()
{
	local dev_id=$1
	local out

	out=$(dpll device show id "$dev_id" -j 2>/dev/null) || return 1
	jq '(.device[0]? // .)' <<< "$out"
}

__dpll_device_field()
{
	local dev_id=$1; shift
	local out

	out=$(dpll device show id "$dev_id" -j 2>/dev/null) || return 1
	jq -r "(.device[0]? // .) | $1 // empty" <<< "$out"
}

dpll_device_get_module()
{
	__dpll_device_field "$1" '.["module-name"]'
}

# Look up the netlink device id by the clock-id chosen at create time,
# restricted to the devices of the given module when one is named. The
# clock-id is the only reliable handle on a device the test created, as
# netlink ids depend on what else exists, and the module name keeps a
# lookup for a dpllsim device from returning a device of another driver
# that happens to use the same clock-id. The tool prints the clock-id as
# a JSON number, which jq may round above 2^53. The clock-ids the tests
# hand out stay far below that, so the comparison of its string form is
# exact. Return 1 when the dump itself failed, a caller must not take
# that for a device that is gone.
# $1: clock-id, $2: module name (optional)
dpll_device_get_id_by_clock_id()
{
	local clock_id=$1
	local module=${2:-}
	local out

	out=$(dpll device show -j 2>/dev/null) || return 1
	jq -r --arg cid "$clock_id" --arg mod "$module" \
	   '[.device[]? |
	     select((.["clock-id"] | tostring) == $cid and
		    ($mod == "" or .["module-name"] == $mod))
	    ][0].id // empty' <<< "$out"
}

# The two checks below fail when the lookup itself failed, so that a
# failed dump neither counts as a device that is present nor as one
# that is gone, the wait helpers keep polling instead.
__dpll_device_present_by_clock_id()
{
	local dev_id

	dev_id=$(dpll_device_get_id_by_clock_id "$@") || return 1
	[ -n "$dev_id" ] && echo "$dev_id"
}

__dpll_device_absent_by_clock_id()
{
	local dev_id

	dev_id=$(dpll_device_get_id_by_clock_id "$@") || return 1
	[ -z "$dev_id" ]
}

# Wait until a device with the given clock-id (and module, when given) is
# visible on netlink and print its netlink id. Callers must check the
# exit status rather than the output, busywait prints the output of the
# last failed check when it times out.
dpll_device_wait_by_clock_id()
{
	busywait "$BUSYWAIT_TIMEOUT" __dpll_device_present_by_clock_id "$@"
}

dpll_device_wait_gone_by_clock_id()
{
	busywait "$BUSYWAIT_TIMEOUT" __dpll_device_absent_by_clock_id "$@"
}

##############################################################################
# dpllsim configfs interface
#
# Each directory under $DPLLSIM_CFG is one simulated device. Writing 1 to
# <dev>/live registers the device with the DPLL core, writing 0
# unregisters it. The structure (clock_id) can only be changed while the
# device is not live.
#
# dpllsim_available loads the dpllsim module and mounts configfs when
# nothing else did. Scripts call dpll_lib_cleanup last from their exit
# trap to undo the mount, the module stays loaded. The only other trace
# the library leaves outside the dpllsim directory is DPLL_RUN_DIR with
# the lock file.

DPLLSIM_MOUNTED_CONFIGFS=0
# Name of the device dpllsim_create_device created last, empty again
# once dpllsim_delete_device deleted that device. Set here, so that a
# value inherited from the environment is never taken for a device of
# this run by a cleanup handler.
DPLLSIM_CREATED_NAME=""
# The device directories in DPLLSIM_CFG when dpllsim_check_module found
# the simulator, one per line. It stays unset until then, no script
# creates a device before. See dpll_lib_cleanup.
unset DPLLSIM_DEVICES_BEFORE

dpllsim_available()
{
	[ -d "$DPLLSIM_CFG" ] && return 0

	modprobe dpllsim &> /dev/null
	if ! mountpoint -q "$CONFIGFS_DIR"; then
		# Nothing had configfs mounted, so the cleanup unmounts it
		# again. Something that starts to use it meanwhile without
		# mounting it would lose it then, which is accepted, the
		# tests are not meant to run next to such a user. The mount
		# is recorded before it is made, so that a cleanup run by a
		# signal right after it knows about it.
		DPLLSIM_MOUNTED_CONFIGFS=1
		mount -t configfs none "$CONFIGFS_DIR" &> /dev/null ||
			DPLLSIM_MOUNTED_CONFIGFS=0
	fi
	[ -d "$DPLLSIM_CFG" ]
}

# Unmount configfs again when dpllsim_available mounted it. Call after
# the devices of the script are gone. A dpllsim device the script could
# not remove keeps the mount, so that what is left can be looked at. A
# device that was there before the script is not one it left behind.
dpll_lib_cleanup()
{
	local dev_path name

	[ "$DPLLSIM_MOUNTED_CONFIGFS" -eq 1 ] || return 0
	DPLLSIM_MOUNTED_CONFIGFS=0
	# The mount recorded up front may have failed.
	mountpoint -q "$CONFIGFS_DIR" || return 0

	for dev_path in "$DPLLSIM_CFG"/*/; do
		[ -d "$dev_path" ] || continue
		# Without the record the script created no device, and one in
		# the record was there before it.
		[ -n "${DPLLSIM_DEVICES_BEFORE+set}" ] || break
		grep -qxF -- "$dev_path" <<< "$DPLLSIM_DEVICES_BEFORE" &&
			continue
		name=$(basename "$dev_path")
		log_info "device $name left behind, $CONFIGFS_DIR kept mounted"
		return
	done
	umount "$CONFIGFS_DIR" 2>/dev/null ||
		log_info "cannot unmount $CONFIGFS_DIR"
}

# The scripts find the devices of the simulator by the module name they
# report, which is "kernel" for a driver that is built in, so the tests
# need dpllsim as a module. Records the devices that are there already in
# DPLLSIM_DEVICES_BEFORE.
dpllsim_check_module()
{
	if ! dpllsim_available; then
		echo "SKIP: dpllsim module not available"
		exit "$ksft_skip"
	fi
	DPLLSIM_DEVICES_BEFORE=$(compgen -G "$DPLLSIM_CFG/*/")
	if ! grep -q '^dpllsim ' /proc/modules 2>/dev/null; then
		echo "SKIP: dpllsim is built in, the tests need it as a module"
		exit "$ksft_skip"
	fi
}

# $1: device name, $2: clock-id. Sets DPLLSIM_CREATED_NAME once the
# directory is created, so that the cleanup handler of a script can
# remove a device whose creation a signal interrupted before the script
# recorded it. The name stays set once the device is complete, until
# dpllsim_delete_device deletes it or the next device takes the name
# over, and when the directory of a device that failed half way cannot
# be removed.
dpllsim_create_device()
{
	local name=$1
	local clock_id=$2
	local dev_path="$DPLLSIM_CFG/$name"

	# A directory of that name was left behind by something else and
	# must never be recorded as a device of this run.
	[ -e "$dev_path" ] && return 1

	if ! mkdir "$dev_path" 2>/dev/null; then
		return 1
	fi
	# Record the name only once the directory is this run's, so that
	# the cleanup cannot point at a directory another user created
	# with the same name between the check and the mkdir. A signal
	# between the mkdir and the record leaks an empty directory of
	# this run instead, which no later run conflicts with.
	DPLLSIM_CREATED_NAME=$name
	if ! echo "$clock_id" 2>/dev/null > "$dev_path/clock_id"; then
		rmdir "$dev_path" 2>/dev/null && DPLLSIM_CREATED_NAME=""
		return 1
	fi
}

dpllsim_deploy()
{
	echo 1 2>/dev/null > "$DPLLSIM_CFG/$1/live"
}

dpllsim_undeploy()
{
	echo 0 2>/dev/null > "$DPLLSIM_CFG/$1/live"
}

# Take the device offline and remove it. Every step is attempted even
# when an earlier one failed, the return value is non-zero when any did.
# A device that does not exist counts as deleted.
# A device this reports as deleted is dropped from DPLLSIM_CREATED_NAME,
# a cleanup handler that found its name there later would remove a
# directory someone else created under that name since.
dpllsim_delete_device()
{
	local dev_path="$DPLLSIM_CFG/$1"
	local ret=0

	if [ -d "$dev_path" ]; then
		dpllsim_undeploy "$1" || ret=1
		rmdir "$dev_path" || ret=1
	fi
	if [ "$ret" -eq 0 ] && [ "$DPLLSIM_CREATED_NAME" = "$1" ]; then
		DPLLSIM_CREATED_NAME=""
	fi

	return "$ret"
}

# Return 0 when a device in DPLLSIM_CFG, of this run or not, holds the
# given clock-id or has a directory name that ends with it. The
# simulator refuses a live instance with a clock-id another live one
# uses, and the tests name their devices after their clock-id.
dpllsim_clock_id_taken()
{
	local f

	compgen -G "$DPLLSIM_CFG/*$1" > /dev/null && return 0
	for f in "$DPLLSIM_CFG"/*/clock_id; do
		[ -f "$f" ] || continue
		[ "$(cat "$f" 2>/dev/null)" = "$1" ] && return 0
	done
	return 1
}

# Set DPLLSIM_CLOCK_ID to a clock-id unique within this test run that no
# device in DPLLSIM_CFG takes yet, see dpllsim_clock_id_taken. Must
# not be called from a subshell, the counter increment would be lost.
dpllsim_alloc_clock_id()
{
	while dpllsim_clock_id_taken "$DPLLSIM_NEXT_CLOCK_ID"; do
		DPLLSIM_NEXT_CLOCK_ID=$((DPLLSIM_NEXT_CLOCK_ID + 1))
	done
	DPLLSIM_CLOCK_ID=$((DPLLSIM_NEXT_CLOCK_ID++))
}

# Create a device, deploy it and resolve the netlink device id. Sets
# DPLLSIM_CREATED_NAME, DPLLSIM_CLOCK_ID and DPLLSIM_DEV_ID.
dpllsim_setup_standard_device()
{
	local clock_id name

	dpllsim_alloc_clock_id
	clock_id=$DPLLSIM_CLOCK_ID
	name="std$clock_id"
	dpllsim_create_device "$name" "$clock_id" || return 1

	if ! dpllsim_deploy "$name"; then
		dpllsim_delete_device "$name"
		return 1
	fi

	if ! DPLLSIM_DEV_ID=$(dpll_device_wait_by_clock_id "$clock_id" \
							  dpllsim); then
		dpllsim_delete_device "$name"
		return 1
	fi
}
