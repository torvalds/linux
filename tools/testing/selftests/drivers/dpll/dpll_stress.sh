#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# DPLL subsystem stress test. Uses dpllsim to put the DPLL core under
# load.
#
# Copyright (c) 2026 Red Hat, Inc.

SCRIPTDIR=$(dirname "$(readlink -e "${BASH_SOURCE[0]}")")

source "$SCRIPTDIR/../../net/lib.sh"
source "$SCRIPTDIR/dpll_lib.sh"

ALL_TESTS="
	dpll_test_ref_tracker_probe
	test_rapid_create_delete
	test_concurrent_workers
	test_pin_state_flooding
	test_many_devices
	test_deploy_cycle
	test_ref_leaks
"

STRESS_ITERATIONS=${STRESS_ITERATIONS:-20}
STRESS_STATE_CHANGES=${STRESS_STATE_CHANGES:-50}
STRESS_DEVICES=${STRESS_DEVICES:-5}
# The simulator accepts up to 128 pins per device (DPLLSIM_MAX_PINS)
STRESS_PINS_PER_DEVICE=${STRESS_PINS_PER_DEVICE:-10}
STRESS_CONCURRENT_PROCS=${STRESS_CONCURRENT_PROCS:-4}
STRESS_WORKER_ITERATIONS=${STRESS_WORKER_ITERATIONS:-10}

# The leak check comes on top of the stress tests. In a full run its
# skip on a kernel without the reference tracker stays out of the exit
# status, see dpll_ref_tracker_log_skip. A run that TESTS restricts may
# hold nothing but the probe test and the leak check, so the skip counts
# there.
[ -n "${TESTS:-}" ] || REF_TRACKER_OPTIONAL=1

CREATED_DEVICES=()
BACKGROUND_PIDS=()
# Prefix of the name of a stress device, the clock-id follows
STRESS_DEV_PREFIX="st"
# Base clock-ids of the workers in flight, their devices are named
# $STRESS_DEV_PREFIX<base + iteration>
WORKER_BASES=()

track_device()
{
	CREATED_DEVICES+=("$1")
}

untrack_device()
{
	local name=$1 dev
	local remaining=()

	for dev in "${CREATED_DEVICES[@]}"; do
		[ "$dev" = "$name" ] || remaining+=("$dev")
	done
	CREATED_DEVICES=("${remaining[@]}")
}

# Remove whatever a worker started from the given base clock-id left
# behind, which is the device in flight when the worker had to be killed.
# A device that does not exist counts as deleted. Return 1 when a device
# could not be removed.
delete_worker_devices()
{
	local base=$1
	local i name ret=0

	for i in $(seq 1 "$STRESS_WORKER_ITERATIONS"); do
		name="$STRESS_DEV_PREFIX$((base + i))"
		if ! dpllsim_delete_device "$name"; then
			log_info "cannot delete device $name"
			ret=1
		fi
	done
	return "$ret"
}

# Return 0 when no device left behind by an earlier run uses one of the
# clock-ids a worker started from the given base clock-id would take.
# Such a device is not this run's, it must not be removed with the
# devices of the worker, and it may hold the clock-id, see
# dpllsim_alloc_clock_id.
worker_names_free()
{
	local base=$1
	local i

	for i in $(seq 1 "$STRESS_WORKER_ITERATIONS"); do
		dpllsim_clock_id_taken $((base + i)) && return 1
	done
	return 0
}

# Return 0 while the process is a running child of this shell. bash
# reaps a background child as soon as it exits and only keeps its status
# for a later wait, so the pid of a worker that is gone can be handed
# out again. A process that reused it has another parent, which is how
# it is told apart. That narrows the window in which a reused pid could
# be signalled to the moment between this check and the signal, it
# cannot close it. A child that has exited but was not reaped yet is a
# zombie, state Z in /proc/<pid>/stat, and counts as gone, or a wait on
# it would spin until the forced kill.
pid_running()
{
	local stat state ppid

	# The state and the parent pid follow the parenthesized command
	# name, which may contain spaces and parentheses. The ".*" is
	# greedy, so the expression strips everything up to the last ") "
	# of the line, and a ")" inside the name is harmless.
	stat=$(sed 's/^.*) //' "/proc/$1/stat" 2>/dev/null) || return 1
	read -r state ppid _ <<< "$stat"
	[ "$ppid" = "$$" ] && [ "$state" != "Z" ]
}

# Return 0 once none of the given processes runs any more, 1 when some
# still does after about five seconds.
pids_gone()
{
	local i pid alive

	for i in $(seq 1 50); do
		alive=0
		for pid in "$@"; do
			pid_running "$pid" && alive=1
		done
		[ "$alive" -eq 0 ] && return 0
		sleep 0.1
	done
	return 1
}

cleanup()
{
	# A second signal must not abort the teardown half way.
	trap '' INT TERM

	local pid dev base
	local pids=() shell_jobs=()

	# A worker forked right before the signal arrived may not be
	# recorded yet, so the jobs of the shell are taken as well.
	mapfile -t shell_jobs < <(jobs -p)
	mapfile -t pids < <(printf '%s\n' "${BACKGROUND_PIDS[@]}" \
				   "${shell_jobs[@]}" | grep . | sort -u)
	# Only a process that is still a running child of this shell is
	# signalled, see pid_running, a recorded pid may have been reused
	# since its worker finished.
	for pid in "${pids[@]}"; do
		pid_running "$pid" && kill "$pid" 2>/dev/null
	done
	# Give the workers a few seconds to run their exit traps, then
	# force the survivors and give those a few seconds to die. A
	# worker stuck in the kernel does not die of the forced kill
	# before whatever it waits for returns, and neither does a helper
	# it runs, the mkdir of a device for one, which outlives the
	# worker then. So only the workers that are gone are waited for
	# and the teardown goes on without the rest. The removal of what
	# such a worker or helper left behind can then fail or race with
	# it, which is logged like any other failed removal, and what a
	# stuck helper creates afterwards stays behind.
	pids_gone "${pids[@]}"
	for pid in "${pids[@]}"; do
		pid_running "$pid" && kill -KILL "$pid" 2>/dev/null
	done
	pids_gone "${pids[@]}"
	for pid in "${pids[@]}"; do
		if pid_running "$pid"; then
			log_info "worker $pid did not exit, giving up"
		else
			wait "$pid" 2>/dev/null
		fi
	done

	defer_scopes_cleanup
	for dev in "${CREATED_DEVICES[@]}"; do
		dpllsim_delete_device "$dev" ||
			log_info "cannot delete device $dev"
	done
	for base in "${WORKER_BASES[@]}"; do
		delete_worker_devices "$base"
	done
	# The device whose creation a signal interrupted is recorded by the
	# library alone, a double delete of a tracked one is harmless.
	if [ -n "$DPLLSIM_CREATED_NAME" ]; then
		dpllsim_delete_device "$DPLLSIM_CREATED_NAME" ||
			log_info "cannot delete device $DPLLSIM_CREATED_NAME"
	fi
	dpll_ref_tracker_cleanup
	dpll_lib_cleanup
}

# Pin type and a frequency the simulator supports for it.
STRESS_PIN_KINDS=(
	"gnss 1"
	"ext 10000000"
	"ext 25000000"
	"synce-eth-port 10000000"
	"int-oscillator 25000000"
	"mux 2048000"
)

# Create a device named after the given clock-id with the given pin count
# and deploy it. Sets DPLLSIM_CREATED_NAME. A device that fails half way
# and cannot be removed is tracked, so that the cleanup handler tries
# again, the next device takes DPLLSIM_CREATED_NAME over.
create_stress_device()
{
	local clock_id=$1
	local num_pins=$2
	local name="$STRESS_DEV_PREFIX$clock_id"
	local i type freq dir prio
	local dirs=(input output)

	if ! dpllsim_create_device "$name" "$clock_id"; then
		[ "$DPLLSIM_CREATED_NAME" = "$name" ] && track_device "$name"
		return 1
	fi

	# Always have at least one plain input pin, then random ones
	if ! dpllsim_add_pin "$name" ext0 ext 10000000 input 1; then
		dpllsim_delete_device "$name" || track_device "$name"
		return 1
	fi
	for ((i = 1; i < num_pins; i++)); do
		read -r type freq <<< \
			"${STRESS_PIN_KINDS[RANDOM % ${#STRESS_PIN_KINDS[@]}]}"
		# A MUX pin is an input selector, the simulator rejects an
		# output one
		dir=${dirs[RANDOM % 2]}
		[ "$type" = mux ] && dir=input
		# Only input pins accept a priority
		prio=""
		[ "$dir" = input ] && prio=$((RANDOM % 128))
		if ! dpllsim_add_pin "$name" "pin$i" "$type" "$freq" "$dir" \
				     "$prio"; then
			dpllsim_delete_device "$name" || track_device "$name"
			return 1
		fi
	done

	if ! dpllsim_deploy "$name"; then
		dpllsim_delete_device "$name" || track_device "$name"
		return 1
	fi
}

##############################################################################

# Log a skip of the test named $1 and return 1 unless every variable
# named by the further arguments holds a positive number, a test of zero
# rounds or devices would pass without testing anything.
stress_counts_valid()
{
	local name=$1 var

	shift
	for var in "$@"; do
		[[ "${!var}" =~ ^[1-9][0-9]*$ ]] && continue
		log_test_skip "$name" "$var is not a positive number"
		return 1
	done
}

test_rapid_create_delete()
{
	local i clock_id name

	RET=0

	stress_counts_valid \
	    "DPLL rapid create/delete ($STRESS_ITERATIONS iterations)" \
	    STRESS_ITERATIONS || return

	for i in $(seq 1 "$STRESS_ITERATIONS"); do
		dpllsim_alloc_clock_id; clock_id=$DPLLSIM_CLOCK_ID

		if ! create_stress_device "$clock_id" 5; then
			check_err 1 "failed to create device (iteration $i)"
			break
		fi
		name=$DPLLSIM_CREATED_NAME
		track_device "$name"

		if ! dpllsim_delete_device "$name"; then
			check_err 1 "failed to delete device (iteration $i)"
			break
		fi
		untrack_device "$name"
	done

	log_test "DPLL rapid create/delete ($STRESS_ITERATIONS iterations)"
}

# The exit trap of a worker. The worker runs in a subshell, so
# track_device() cannot reach CREATED_DEVICES of the parent. Remove the
# device in flight from the exit trap instead, or killing the worker
# leaks it. The trap saves the exit status first, so that the removal
# cannot mask a failed iteration. The handlers of TERM and INT pass it the
# status a shell reports for the signal, inside a trap $? would be the
# status of whatever ran last and an interrupted worker could pass for one
# that finished. They ignore any further signal first, or a second one
# would end the removal half way, and call it themselves, a signal that
# comes while the worker exits is handled before the exit trap gets to the
# removal, and the exit of the handler would end the exit trap there.
worker_exit()
{
	local status=${1:-$?}

	trap - EXIT
	trap '' TERM INT
	if [ -n "$DPLLSIM_CREATED_NAME" ]; then
		dpllsim_delete_device "$DPLLSIM_CREATED_NAME"
		DPLLSIM_CREATED_NAME=""
	fi
	exit "$status"
}

# Create and delete STRESS_WORKER_ITERATIONS devices with clock-ids
# following the given base, in a subshell. Each worker derives its own
# unique clock-ids from a range reserved for it, so its devices can never
# be confused with those of another worker or of the parent. The parent
# records the base of every worker, so that the device a killed worker
# left behind can be removed by name.
concurrent_worker()
{
	local base=$1
	local i name failed=0

	# The name of a device of the parent is inherited and must not be
	# removed by the exit trap of the worker.
	DPLLSIM_CREATED_NAME=""
	trap worker_exit EXIT
	# bash starts a worker with INT ignored, as it does every
	# asynchronous command without job control, but lets the worker trap
	# it. Only a signal ignored when the script started cannot be.
	trap 'trap "" TERM INT; worker_exit 143' TERM
	trap 'trap "" TERM INT; worker_exit 130' INT

	for i in $(seq 1 "$STRESS_WORKER_ITERATIONS"); do
		if ! create_stress_device $((base + i)) 3; then
			failed=$((failed + 1))
			continue
		fi
		name=$DPLLSIM_CREATED_NAME
		dpllsim_delete_device "$name" ||
			failed=$((failed + 1))
	done

	[ "$failed" -eq 0 ]
}

test_concurrent_workers()
{
	local pid base failed=0
	local -a remaining=()

	RET=0

	stress_counts_valid \
	    "DPLL concurrent workers ($STRESS_CONCURRENT_PROCS processes)" \
	    STRESS_CONCURRENT_PROCS STRESS_WORKER_ITERATIONS || return

	for _ in $(seq 1 "$STRESS_CONCURRENT_PROCS"); do
		# Devices an earlier run left behind may hold clock-ids, the
		# range moves past them as dpllsim_alloc_clock_id does for a
		# single one. There are only so many, a free range comes.
		while :; do
			dpllsim_alloc_clock_id_range \
				$((STRESS_WORKER_ITERATIONS + 1))
			base=$DPLLSIM_CLOCK_ID
			worker_names_free "$base" && break
		done
		WORKER_BASES+=("$base")
		concurrent_worker "$base" &
		BACKGROUND_PIDS+=($!)
	done

	for pid in "${BACKGROUND_PIDS[@]}"; do
		wait "$pid" || failed=1
	done
	BACKGROUND_PIDS=()

	check_err "$failed" "some concurrent workers failed"

	# A worker whose devices could not all be removed stays recorded,
	# so that the cleanup handler tries again.
	for base in "${WORKER_BASES[@]}"; do
		if ! delete_worker_devices "$base"; then
			check_err 1 "cannot delete the devices of worker $base"
			remaining+=("$base")
		fi
	done
	WORKER_BASES=("${remaining[@]}")

	log_test "DPLL concurrent workers ($STRESS_CONCURRENT_PROCS processes)"
}

test_pin_state_flooding()
{
	local clock_id name dev_id pin_ids pin_id i last state fails=0
	local changes=$STRESS_STATE_CHANGES
	# The states of automatic mode, the mode the simulator runs in. A
	# fresh pin is disconnected, so the flood ends on selectable, the
	# last change takes states[0] whatever their number, and the
	# readback after it catches a setter that stores nothing.
	local states=(selectable disconnected)

	RET=0

	# The readback compares with the last change, so there has to be
	# one.
	stress_counts_valid "DPLL pin state flooding" STRESS_STATE_CHANGES ||
		return
	if ! dpll_pin_set_supports state; then
		log_test_skip "DPLL pin state flooding" \
			      "dpll tool lacks pin set state"
		return
	fi

	dpllsim_alloc_clock_id; clock_id=$DPLLSIM_CLOCK_ID
	if ! create_stress_device "$clock_id" 10; then
		check_err 1 "cannot create device"
		log_test "DPLL pin state flooding"
		return
	fi
	name=$DPLLSIM_CREATED_NAME
	track_device "$name"

	if ! dev_id=$(dpll_device_wait_by_clock_id "$clock_id" dpllsim); then
		check_err 1 "device not visible on netlink"
	else
		if ! dpll_pin_ids_read pin_ids dpll_pin_find_by_direction \
				       "$dev_id" input; then
			check_err 1 "pin dump failed"
		elif [ "${#pin_ids[@]}" -eq 0 ]; then
			check_err 1 "no input pin on stress device"
		else
			pin_id=${pin_ids[0]}
			for i in $(seq 1 "$changes"); do
				last=${states[(changes - i) % 2]}
				dpll_pin_set_state "$dev_id" "$pin_id" \
						   "$last" ||
					fails=$((fails + 1))
			done
			if [ "$fails" -gt 0 ]; then
				check_err 1 \
				    "$fails of $changes state changes failed"
			fi
			state=$(dpll_pin_get_state "$dev_id" "$pin_id")
			if [ -z "$state" ]; then
				check_err 1 "cannot read the pin state back"
			elif [ "$state" != "$last" ]; then
				check_err 1 \
				    "state expected '$last', got '$state'"
			fi
		fi
	fi

	if dpllsim_delete_device "$name"; then
		untrack_device "$name"
	else
		check_err 1 "cannot delete device $name"
	fi

	log_test "DPLL pin state flooding"
}

test_many_devices()
{
	local i clock_id created=0 visible dev_id pin_ids
	local test_devs=() clock_ids=()

	RET=0

	stress_counts_valid "DPLL many devices ($STRESS_DEVICES devices)" \
	    STRESS_DEVICES STRESS_PINS_PER_DEVICE || return
	if [ "$STRESS_PINS_PER_DEVICE" -gt 128 ]; then
		log_test_skip "DPLL many devices ($STRESS_DEVICES devices)" \
			      "STRESS_PINS_PER_DEVICE is above 128"
		return
	fi

	for i in $(seq 1 "$STRESS_DEVICES"); do
		dpllsim_alloc_clock_id; clock_id=$DPLLSIM_CLOCK_ID
		create_stress_device "$clock_id" \
				     "$STRESS_PINS_PER_DEVICE" || break
		track_device "$DPLLSIM_CREATED_NAME"
		test_devs+=("$DPLLSIM_CREATED_NAME")
		clock_ids+=("$clock_id")
		created=$((created + 1))
	done

	if [ "$created" -lt "$STRESS_DEVICES" ]; then
		check_err 1 "created only $created of $STRESS_DEVICES devices"
	fi

	# Every created device must be visible on netlink with all its
	# pins.
	visible=0
	for clock_id in "${clock_ids[@]}"; do
		dev_id=$(dpll_device_wait_by_clock_id "$clock_id" dpllsim) ||
			continue
		visible=$((visible + 1))
		if ! dpll_pin_ids_read pin_ids dpll_pin_get_ids "$dev_id"; then
			check_err 1 "pin dump failed"
		elif [ "${#pin_ids[@]}" -ne "$STRESS_PINS_PER_DEVICE" ]; then
			check_err 1 "device $dev_id has ${#pin_ids[@]} pins"
		fi
	done
	if [ "$visible" -ne "$created" ]; then
		check_err 1 "only $visible of $created devices visible"
	fi

	for i in "${test_devs[@]}"; do
		if dpllsim_delete_device "$i"; then
			untrack_device "$i"
		else
			check_err 1 "cannot delete device $i"
		fi
	done

	log_test "DPLL many devices ($STRESS_DEVICES devices)"
}

test_deploy_cycle()
{
	local clock_id name i

	RET=0

	stress_counts_valid "DPLL deploy/undeploy cycling" \
	    STRESS_ITERATIONS || return

	dpllsim_alloc_clock_id; clock_id=$DPLLSIM_CLOCK_ID
	name="cycle$clock_id"
	if ! dpllsim_create_device "$name" "$clock_id"; then
		# Kept for the cleanup handler when it failed half way and
		# could not be removed, see create_stress_device.
		[ "$DPLLSIM_CREATED_NAME" = "$name" ] && track_device "$name"
		check_err 1 "cannot create device"
		log_test "DPLL deploy/undeploy cycling"
		return
	fi
	track_device "$name"

	if ! dpllsim_add_standard_pins "$name"; then
		check_err 1 "cannot add pins"
		log_test "DPLL deploy/undeploy cycling"
		return
	fi

	# The live write registers or unregisters the device before it
	# returns, so a wait passes at its first look and one that times
	# out ends the loop, the waits cannot add up to more than one
	# timeout.
	for i in $(seq 1 "$STRESS_ITERATIONS"); do
		if ! dpllsim_deploy "$name"; then
			check_err 1 "deploy failed (iteration $i)"
			break
		fi
		if ! dpll_device_wait_by_clock_id "$clock_id" dpllsim \
		     > /dev/null; then
			check_err 1 "device not on netlink (iteration $i)"
			break
		fi
		if ! dpllsim_undeploy "$name"; then
			check_err 1 "undeploy failed (iteration $i)"
			break
		fi
		if ! dpll_device_wait_gone_by_clock_id "$clock_id" dpllsim; then
			check_err 1 "device still on netlink (iteration $i)"
			break
		fi
	done

	if dpllsim_delete_device "$name"; then
		untrack_device "$name"
	else
		check_err 1 "cannot delete device $name"
	fi

	log_test "DPLL deploy/undeploy cycling"
}

test_ref_leaks()
{
	local dev left=0

	RET=0

	# The probe test found no tracker or could not confirm that it works.
	if [ "$REF_TRACKER" -eq 0 ]; then
		dpll_ref_tracker_log_skip "DPLL stress ref_tracker check" \
		    "reference tracker not confirmed by the probe"
		return
	fi

	# A device that could not be removed still holds its references,
	# the failure to report is that one. A worker leaves such a
	# device untracked, so the directory of the simulator is looked
	# at, like the cleanup of the library does. A device that was
	# there before the script is in DPLLSIM_DEVICES_BEFORE, its
	# references are in the snapshot and do not count.
	[ "${#CREATED_DEVICES[@]}" -gt 0 ] && left=1
	for dev in "$DPLLSIM_CFG"/*/; do
		[ -d "$dev" ] || continue
		grep -qxF -- "$dev" <<< "$DPLLSIM_DEVICES_BEFORE" || left=1
	done
	if [ "$left" -eq 1 ]; then
		log_test_skip "DPLL stress ref_tracker check" \
			      "device from an earlier test still present"
		return
	fi

	dpll_ref_tracker_check_leaks "$REF_SNAPSHOT"
	check_err $? "leaked DPLL references after stress"

	log_test "DPLL stress ref_tracker check"
}

##############################################################################

dpll_lib_check_prereqs
# Another run would find the devices of this one left behind and see
# them as leaks, see the lock in the library.
dpll_lib_lock

# The module check and the probe test may mount configfs and debugfs, so
# the exit trap that unmounts them again has to be in place before. INT
# and TERM run the cleanup as well, so that a timeout imposed by the
# harness still removes the devices, and ignore any further signal, an
# exit inside the cleanup would end the teardown half way. Their handler
# drops the exit trap and calls the cleanup itself, a signal that comes
# while the script exits is handled before the exit trap gets to the
# cleanup, and the exit of the handler would end the exit trap there.
trap cleanup EXIT
trap 'trap "" INT TERM; trap - EXIT; cleanup; exit 1' INT TERM
dpllsim_check_module

tests_run

exit $EXIT_STATUS
