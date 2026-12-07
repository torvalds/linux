#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Helpers for DPLL selftests. Provides wrappers around the iproute2 dpll
# tool and around the dpllsim configfs interface for creating virtual DPLL
# devices. Sourcing this file only defines functions and variables. A
# script calls dpll_lib_check_prereqs first, then dpll_lib_lock unless it
# only reads a device the user named, and dpll_lib_init when it can run
# against an existing device. net/lib.sh
# must be sourced first, the library uses its exit codes, its logging
# and its busywait, the scripts its defer as well.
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
	if ! dpll pin help 2>&1 | grep -q "show"; then
		echo "SKIP: dpll tool too old, missing 'pin show'"
		exit "$ksft_skip"
	fi
}

# The scripts that create dpllsim devices share the one dpllsim directory
# and cannot run alongside each other, so each takes a lock on
# DPLL_LOCK_FILE before it mounts or creates anything and skips when
# another run holds it. A run of the feature tests against a device the
# user provided takes it as well, two of them would change the same
# pins. The workers a script forks inherit the open file and keep the
# lock until they exit. The file lives under /run rather than in the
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

# Print the usage block of the given command of the given object from
# the help of the dpll tool, "dpll pin set" for instance. The help lists
# one usage per command, each starting with "Usage: dpll <obj> <cmd>" or
# with "dpll <obj> <cmd>" indented under the first, possibly wrapped
# over further lines. The block starts at the line that names the
# command, with a space after the name so that a command whose name
# merely begins the same way does not match, and ends before the next
# line that names another command of the object, or at the end of the
# help when none follows. Return 1 when the help has no usage for the
# command, in which case nothing is printed.
__dpll_usage_block()
{
	local obj=$1
	local cmd=$2

	dpll "$obj" help 2>&1 | \
		awk -v start="[[:space:]]dpll $obj $cmd([[:space:]]|$)" \
		    -v other="[[:space:]]dpll $obj [a-z-]+([[:space:]]|$)" \
		    '$0 ~ start { s = 1; print; next }
		     s && $0 ~ other { exit }
		     s { print }
		     END { exit !s }'
}

# Return 0 when the dpll tool knows the given "pin set" keyword, such as
# state or frequency. A test that sets something checks its keyword
# first and skips on a tool that is too old for it. Only the "pin set"
# usage is searched, a keyword that only "pin show" knows must not
# count, and the keyword must follow a blank or an opening bracket and
# be followed by a blank or the end of the line, a hyphenated compound
# that contains it does not count.
dpll_pin_set_supports()
{
	local usage

	usage=$(__dpll_usage_block pin set) || return 1
	grep -qE "(^|[[:space:][])$1([[:space:]]|$)" <<< "$usage"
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

# Name of the dpllsim device a script created as the device under test,
# set by the script next to DPLL_DEV_ID. Empty when the user provided
# the device.
DPLL_CREATED_DEVICE=""

# The layout and the capabilities of the device a script created are
# known, so a missing pin, attribute or capability the tests look at
# can only mean a failed query or broken tooling. Report such a
# condition as a failure on the created device and as a skip on a
# device the user provided, where it is a property of the hardware.
# A test that recorded a failure before stays failed on either, a skip
# would hide that failure.
# $1: test name, $2: reason
dpll_log_test_skip_or_fail()
{
	local name=$1
	local reason=$2

	if [ -n "$DPLL_CREATED_DEVICE" ]; then
		check_err 1 "$reason on the device created by the test"
		log_test "$name"
	elif [ "$RET" -ne 0 ]; then
		# The failed test reports the message of its first failure,
		# so this reason is logged next to it.
		log_test "$name"
		log_info "$name: $reason"
	else
		log_test_skip "$name" "$reason"
	fi
}

##############################################################################
# Device queries
#
# "dpll device show id X -j" prints a flat object, a dump wraps its
# objects in {"device":[...]}. The helpers normalize with
# (.device[0]? // .) before extracting fields, so that either shape
# works, same for pins. The device helpers run the tool first and jq
# only on what it printed, so that a failed query returns an error
# instead of the empty output a missing field produces too.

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

dpll_device_get_mode()
{
	__dpll_device_field "$1" '.mode'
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
# Pin queries
#
# Attributes of the pin itself are read by pin id alone. Attributes that
# live in the parent-device nest (state, prio, ...) take the device id
# first and the pin id second, the device id selects the nest. The helpers
# that work on the full pin dump normalize its shape like the id-based
# ones do, with (.pin? // [.]), so that a flat object would work too.
# Like the device queries, every helper runs the tool first and jq only
# on what it printed, and returns an error when the tool failed.

dpll_pin_json()
{
	local pin_id=$1
	local out

	out=$(dpll pin show id "$pin_id" -j 2>/dev/null) || return 1
	jq '(.pin[0]? // .)' <<< "$out"
}

__dpll_pin_field()
{
	local pin_id=$1; shift
	local out

	out=$(dpll pin show id "$pin_id" -j 2>/dev/null) || return 1
	jq -r "(.pin[0]? // .) | $1 // empty" <<< "$out"
}

# Fields living in the parent-device nest matching the given device
__dpll_pin_dev_field()
{
	local dev_id=$1
	local pin_id=$2; shift 2
	local out

	out=$(dpll pin show id "$pin_id" -j 2>/dev/null) || return 1
	jq -r --argjson dev "$dev_id" \
	   "(.pin[0]? // .) | .[\"parent-device\"][]? |
	    select(.[\"parent-id\"] == \$dev) | $1 // empty" <<< "$out"
}

# Print ids of all pins belonging to the device, one per line: pins
# registered on the device directly plus pins registered on those pins
# (MUX children), followed recursively so that children of children are
# included too. The filter of "pin show" by device is spelled "device"
# in iproute2 up to 7.0 and "parent-device" from 7.1 on, so filter the
# full dump with jq.
dpll_pin_get_ids()
{
	local dev_id=$1
	local out

	out=$(dpll pin show -j 2>/dev/null) || return 1
	jq -r --argjson dev "$dev_id" '
		(.pin? // [.]) as $pins |
		def children($ids):
			[$pins[] | select(any(.["parent-pin"][]?;
					     .["parent-id"] as $p |
					     $ids | index($p))) | .id];
		def closure($ids):
			(($ids + children($ids)) | unique) as $n |
			if ($n | length) == ($ids | length) then $ids
			else closure($n) end;
		closure([$pins[] |
			 select(any(.["parent-device"][]?;
				    .["parent-id"] == $dev)) | .id])
		as $all |
		$pins[] | select(.id as $i | $all | index($i)) | .id' \
		<<< "$out"
}

# Print ids of all non-MUX pins of the device with the given direction
# (input/output), one per line. Direction lives in the parent-device nest.
dpll_pin_find_by_direction()
{
	local dev_id=$1
	local dir=$2
	local out

	out=$(dpll pin show -j 2>/dev/null) || return 1
	jq -r --argjson dev "$dev_id" --arg dir "$dir" \
	   '(.pin? // [.])[] | select(.type != "mux") |
	    select(.["parent-device"][]? |
		   (.["parent-id"] == $dev and .direction == $dir)) |
	    .id' <<< "$out"
}

# Run a helper that prints one pin id per line, dpll_pin_get_ids or
# dpll_pin_find_by_direction with its arguments, and store the ids in the
# array named by $1. Return 1 when the helper failed, the status a
# process substitution or a pipeline would drop, so that a caller can
# tell a failed dump from a device without such pins.
# $1: array name, $2...: helper and its arguments
dpll_pin_ids_read()
{
	local -n __dpll_ids=$1; shift
	local out

	__dpll_ids=()
	out=$("$@") || return 1
	[ -z "$out" ] || mapfile -t __dpll_ids <<< "$out"
}

dpll_pin_get_frequency()
{
	__dpll_pin_field "$1" '.frequency'
}

dpll_pin_get_state()
{
	__dpll_pin_dev_field "$1" "$2" '.state'
}

# Empty when the tool prints no operational state of the pin on the
# device, iproute2 up to 7.1 does not.
dpll_pin_get_operstate()
{
	__dpll_pin_dev_field "$1" "$2" '.operstate'
}

# Return 0 when the pin advertises the given capability, named as
# iproute2 prints it (state-can-change, priority-can-change, ...), 1
# when it does not and 2 when the pin could not be queried.
dpll_pin_has_capability()
{
	local pin_id=$1
	local name=$2
	local out

	out=$(dpll pin show id "$pin_id" -j 2>/dev/null) || return 2
	# jq exits 1 when the pin does not advertise the capability and
	# fails on output the tool should not print, which is a failed
	# query like the failure of the tool itself.
	jq -e --arg name "$name" \
	   '(.pin[0]? // .) | (.capabilities // []) | index($name) != null' \
	   <<< "$out" &> /dev/null
	case $? in
	0)
		return 0
		;;
	1)
		return 1
		;;
	*)
		return 2
		;;
	esac
}

dpll_pin_get_label()
{
	__dpll_pin_field "$1" '.["board-label"]'
}

dpll_pin_get_prio()
{
	__dpll_pin_dev_field "$1" "$2" '.prio'
}

dpll_pin_get_phase_adjust()
{
	__dpll_pin_field "$1" '.["phase-adjust"]'
}

##############################################################################
# Pin setters
#
# Every setter returns the status of the tool and keeps what the tool
# printed on stderr in DPLL_LAST_ERR, the "Error: ..." line that carries
# the extack message of the kernel, so that a caller can tell a refusal
# it may skip on from a failure.

DPLL_LAST_ERR=""

# Run a setter that puts a pin back and log when it fails. The scripts
# defer their restores through this, defer reports nothing about what
# it runs and a pin left changed would go unnoticed. A failed restore
# fails the run, since the test that deferred it has logged its result
# already and defer drops the status. The status of the setter is
# returned as well, DEFER_PAUSE_ON_FAIL stops on a failed restore.
# $1...: setter and its arguments
dpll_restore()
{
	local reason

	"$@" && return 0
	reason=${DPLL_LAST_ERR%%$'\n'*}
	log_info "restore failed: $*${reason:+, $reason}"
	EXIT_STATUS=$(ksft_exit_status_merge "$EXIT_STATUS" "$ksft_fail")
	return 1
}

# $3: connected / disconnected / selectable
dpll_pin_set_state()
{
	local dev_id=$1
	local pin_id=$2
	local state=$3

	DPLL_LAST_ERR=$(dpll pin set id "$pin_id" parent-device "$dev_id" \
			     state "$state" 2>&1 >/dev/null)
}

dpll_pin_set_prio()
{
	local dev_id=$1
	local pin_id=$2
	local prio=$3

	DPLL_LAST_ERR=$(dpll pin set id "$pin_id" parent-device "$dev_id" \
			     prio "$prio" 2>&1 >/dev/null)
}

# $2: frequency in Hz
dpll_pin_set_frequency()
{
	local pin_id=$1
	local frequency=$2

	DPLL_LAST_ERR=$(dpll pin set id "$pin_id" frequency "$frequency" \
			     2>&1 >/dev/null)
}

# $2: phase adjust in ps. The separator keeps the tool from taking a
# negative value for an option of its own.
dpll_pin_set_phase_adjust()
{
	local pin_id=$1
	local phase_adjust=$2

	DPLL_LAST_ERR=$(dpll pin set id "$pin_id" phase-adjust -- \
			     "$phase_adjust" 2>&1 >/dev/null)
}

##############################################################################
# dpllsim configfs interface
#
# Each directory under $DPLLSIM_CFG is one simulated device; its pins are
# directories under <dev>/pins/. Writing 1 to <dev>/live registers the
# device and its pins with the DPLL core, writing 0 unregisters them. The
# structure (pins, clock_id, pin attributes) can only be changed while the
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

# $1: device name, $2: pin name (becomes the board-label), $3: type (gnss,
# int-oscillator, ext, synce-eth-port, mux), $4: frequency in Hz,
# $5: direction (input/output), $6: prio (optional, input pins only).
# The priority is written only when one is given, so a pin without one
# keeps the default of the simulator.
dpllsim_add_pin()
{
	local dev=$1
	local pin=$2
	local type=$3
	local frequency=$4
	local direction=$5
	local prio=${6:-}
	local pin_path="$DPLLSIM_CFG/$dev/pins/$pin"

	mkdir "$pin_path" 2>/dev/null || return 1

	if ! echo "$type" 2>/dev/null > "$pin_path/type" ||
	   ! echo "$frequency" 2>/dev/null > "$pin_path/frequency" ||
	   ! echo "$direction" 2>/dev/null > "$pin_path/direction" ||
	   { [ -n "$prio" ] &&
	     ! echo "$prio" 2>/dev/null > "$pin_path/prio"; }; then
		rmdir "$pin_path" 2>/dev/null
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

# Take the device offline and remove it together with all its pins.
# Every step is attempted even when an earlier one failed, the return
# value is non-zero when any did. A device that does not exist counts
# as deleted, and so does a part of it that is gone by the time its
# step runs, the live file of the undeploy and the pin or device
# directory of an rmdir, so that a removal running concurrently, or an
# earlier one whose later steps failed, does not turn into a spurious
# failure here.
# A device this reports as deleted is dropped from DPLLSIM_CREATED_NAME,
# a cleanup handler that found its name there later would remove a
# directory someone else created under that name since.
dpllsim_delete_device()
{
	local dev_path="$DPLLSIM_CFG/$1"
	local pin_path ret=0

	if [ -d "$dev_path" ]; then
		dpllsim_undeploy "$1" || [ ! -e "$dev_path/live" ] || ret=1
		for pin_path in "$dev_path"/pins/*/; do
			[ -d "$pin_path" ] || continue
			rmdir "$pin_path" || [ ! -d "$pin_path" ] || ret=1
		done
		rmdir "$dev_path" || [ ! -d "$dev_path" ] || ret=1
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

# Set DPLLSIM_CLOCK_ID to the first of $1 consecutive clock-ids unique
# within this test run and move the allocator past them, for a worker
# that derives the clock-ids of its devices from it. A device the parent
# creates afterwards cannot collide with one of the worker. Must not be
# called from a subshell, the move of the allocator would be lost.
dpllsim_alloc_clock_id_range()
{
	DPLLSIM_CLOCK_ID=$DPLLSIM_NEXT_CLOCK_ID
	DPLLSIM_NEXT_CLOCK_ID=$((DPLLSIM_NEXT_CLOCK_ID + $1))
}

# Print the priority the standard layout gives the input pin of the
# given name, nothing for another name.
dpllsim_standard_pin_prio()
{
	case $1 in
	gnss0)
		echo 0
		;;
	ext0)
		echo 1
		;;
	esac
}

# Add the pins of the standard layout, see below, to a device that is
# not live. Return 1 when a pin cannot be added.
dpllsim_add_standard_pins()
{
	dpllsim_add_pin "$1" gnss0 gnss 1 input \
			"$(dpllsim_standard_pin_prio gnss0)" &&
	dpllsim_add_pin "$1" ext0 ext 10000000 input \
			"$(dpllsim_standard_pin_prio ext0)" &&
	dpllsim_add_pin "$1" out0 ext 10000000 output
}

# Create a device with the standard 3-pin layout, deploy it and resolve
# the netlink device id. Sets DPLLSIM_CREATED_NAME, DPLLSIM_CLOCK_ID and
# DPLLSIM_DEV_ID.
#   gnss0: GNSS, 1 Hz, input, prio 0
#   ext0: EXT, 10 MHz, input, prio 1
#   out0: EXT, 10 MHz, output
dpllsim_setup_standard_device()
{
	local clock_id name

	dpllsim_alloc_clock_id
	clock_id=$DPLLSIM_CLOCK_ID
	name="std$clock_id"
	dpllsim_create_device "$name" "$clock_id" || return 1

	if ! dpllsim_add_standard_pins "$name"; then
		dpllsim_delete_device "$name"
		return 1
	fi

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
