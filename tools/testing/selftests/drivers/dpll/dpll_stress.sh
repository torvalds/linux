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
	test_rapid_create_delete
	test_pin_state_flooding
	test_deploy_cycle
"

STRESS_ITERATIONS=${STRESS_ITERATIONS:-20}
STRESS_STATE_CHANGES=${STRESS_STATE_CHANGES:-50}

CREATED_DEVICES=()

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

cleanup()
{
	# A second signal must not abort the teardown half way.
	trap '' INT TERM

	local dev

	defer_scopes_cleanup
	for dev in "${CREATED_DEVICES[@]}"; do
		dpllsim_delete_device "$dev" ||
			log_info "cannot delete device $dev"
	done
	# The device whose creation a signal interrupted is recorded by the
	# library alone, a double delete of a tracked one is harmless.
	if [ -n "$DPLLSIM_CREATED_NAME" ]; then
		dpllsim_delete_device "$DPLLSIM_CREATED_NAME" ||
			log_info "cannot delete device $DPLLSIM_CREATED_NAME"
	fi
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
	local name="st$clock_id"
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

##############################################################################

dpll_lib_check_prereqs
# Another run would find the devices of this one left behind, see the
# lock in the library.
dpll_lib_lock

# The module check may mount configfs, so the exit trap that unmounts it
# again has to be in place before. INT and TERM run the cleanup as well,
# so that a timeout imposed by the harness still removes the devices, and
# ignore any further signal, an exit inside the cleanup would end the
# teardown half way. Their handler drops the exit trap and calls the
# cleanup itself, a signal that comes while the script exits is handled
# before the exit trap gets to the cleanup, and the exit of the handler
# would end the exit trap there.
trap cleanup EXIT
trap 'trap "" INT TERM; trap - EXIT; cleanup; exit 1' INT TERM
dpllsim_check_module

tests_run

exit $EXIT_STATUS
