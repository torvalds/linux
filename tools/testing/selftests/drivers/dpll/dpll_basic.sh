#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Basic DPLL subsystem test. Read-only validation of device and pin
# enumeration and of the properties exposed over netlink. Runs against a
# hardware DPLL device when one is present (or when DPLL_DEV_ID is set),
# otherwise against a freshly created dpllsim device. DPLL_DRIVER names
# the driver to take the device from, dpllsim for a created one although
# hardware is present.
#
# Copyright (c) 2026 Red Hat, Inc.

SCRIPTDIR=$(dirname "$(readlink -e "${BASH_SOURCE[0]}")")

source "$SCRIPTDIR/../../net/lib.sh"
source "$SCRIPTDIR/dpll_lib.sh"

ALL_TESTS="
	test_device_properties
	test_pin_enumeration
	test_pin_properties
	test_pin_state
"

# Fail on every entry of a pin id list that is not a number. The ids are
# taken from the dump as they are, so a pin without one shows up as the
# "null" jq prints for a missing field, not as an empty line. Return 1
# when any entry is invalid.
check_pin_ids()
{
	local id ret=0

	for id in "$@"; do
		if ! [[ "$id" =~ ^[0-9]+$ ]]; then
			check_err 1 "invalid pin id '$id'"
			ret=1
		fi
	done

	return "$ret"
}

test_device_properties()
{
	local json

	RET=0

	# A device that cannot be queried at all would be reported as one
	# that misses every attribute, so bail out on that first.
	if ! json=$(dpll_device_json "$DPLL_DEV_ID") || [ -z "$json" ]; then
		check_err 1 "device query failed"
		log_test "DPLL device properties"
		return
	fi

	local field
	for field in '.id' '.["module-name"]' '.["clock-id"]' '.type' \
		     '.mode' '.["lock-status"]'; do
		if ! jq -e "$field" <<< "$json" &> /dev/null; then
			check_err 1 "device is missing the $field attribute"
		fi
	done

	log_test "DPLL device properties"
}

test_pin_enumeration()
{
	local pin_ids

	RET=0

	# A dump that failed is not a device without pins.
	if ! dpll_pin_ids_read pin_ids dpll_pin_get_ids "$DPLL_DEV_ID"; then
		check_err 1 "pin dump failed"
		log_test "DPLL pin enumeration"
		return
	fi
	if [ "${#pin_ids[@]}" -eq 0 ]; then
		dpll_log_test_skip_or_fail "DPLL pin enumeration" \
		    "no pins found"
		return
	fi
	check_pin_ids "${pin_ids[@]}"

	log_test "DPLL pin enumeration (${#pin_ids[@]} pins)"
}

check_pin_properties()
{
	local pin_id=$1
	local json field

	# A pin that cannot be queried at all would be reported as one
	# that misses every attribute, so bail out on that first.
	if ! json=$(dpll_pin_json "$pin_id") || [ -z "$json" ]; then
		check_err 1 "pin $pin_id query failed"
		return
	fi

	# Frequency is optional, a pin without a frequency callback such
	# as a recovered clock pin does not report it.
	for field in '.id' '.type'; do
		if ! jq -e "$field" <<< "$json" &> /dev/null; then
			check_err 1 \
			    "pin $pin_id is missing the $field attribute"
		fi
	done

	# A pin registered on a parent pin has parent-pin nests and no
	# parent-device nest, see test_pin_state. When the device under
	# test is in the parent-device nest of a pin, that entry must carry
	# the direction. A pin can be registered on more than one device,
	# so match on parent-id instead of taking the first entry.
	if jq -e --argjson dev "$DPLL_DEV_ID" \
		'[.["parent-device"][]? | select(.["parent-id"] == $dev)] |
		 length > 0' <<< "$json" &> /dev/null; then
		if ! jq -e --argjson dev "$DPLL_DEV_ID" \
			'.["parent-device"][]? |
			 select(.["parent-id"] == $dev) | .direction' \
			<<< "$json" &> /dev/null; then
			check_err 1 \
			    "pin $pin_id parent-device is missing direction"
		fi
	fi
}

test_pin_properties()
{
	local pin_ids pin_id

	RET=0

	if ! dpll_pin_ids_read pin_ids dpll_pin_get_ids "$DPLL_DEV_ID"; then
		check_err 1 "pin dump failed"
		log_test "DPLL pin properties"
		return
	fi
	if [ "${#pin_ids[@]}" -eq 0 ]; then
		dpll_log_test_skip_or_fail "DPLL pin properties" "no pins found"
		return
	fi
	if ! check_pin_ids "${pin_ids[@]}"; then
		log_test "DPLL pin properties"
		return
	fi

	for pin_id in "${pin_ids[@]}"; do
		check_pin_properties "$pin_id"
	done

	log_test "DPLL pin properties (${#pin_ids[@]} pins)"
}

test_pin_state()
{
	local pin_ids pin_id state

	RET=0

	if ! dpll_pin_ids_read pin_ids dpll_pin_find_by_direction \
			       "$DPLL_DEV_ID" input; then
		check_err 1 "pin dump failed"
		log_test "DPLL pin state"
		return
	fi
	pin_id=${pin_ids[0]:-}
	if [ -z "$pin_id" ]; then
		dpll_log_test_skip_or_fail "DPLL pin state" "no input pin"
		return
	fi

	# The pin was found through its parent-device nest for this device
	# and the state is mandatory there, so an empty value is a failed
	# query rather than a state. A pin registered on another pin, a
	# recovered clock of ice for one, is not among the pins found.
	# dpll_pin_on_pin_register() adds it to the devices of its parent,
	# but dpll_cmd_pin_get_one() puts out parent-device nests only for
	# a pin without parent pins, a pin on a pin gets parent-pin nests.
	state=$(dpll_pin_get_state "$DPLL_DEV_ID" "$pin_id")
	case "$state" in
	"")
		check_err 1 "cannot read the state of pin $pin_id"
		;;
	connected|disconnected|selectable)
		;;
	*)
		check_err 1 "pin $pin_id reports invalid state '$state'"
		;;
	esac

	log_test "DPLL pin state"
}

##############################################################################

cleanup()
{
	# A second signal must not abort the teardown half way.
	trap '' INT TERM

	if [ -n "$DPLL_CREATED_DEVICE" ]; then
		dpllsim_delete_device "$DPLL_CREATED_DEVICE" ||
			log_info "cannot delete device $DPLL_CREATED_DEVICE"
	fi
	# The device whose creation a signal interrupted is recorded by the
	# library alone, a double delete of a tracked one is harmless.
	if [ -n "$DPLLSIM_CREATED_NAME" ]; then
		dpllsim_delete_device "$DPLLSIM_CREATED_NAME" ||
			log_info "cannot delete device $DPLLSIM_CREATED_NAME"
	fi
	dpll_lib_cleanup
}

dpll_lib_check_prereqs
# Another run would find the devices of this one left behind, see the
# lock in the library. A run against a device the user named, by
# DPLL_DEV_ID or by a hardware driver in DPLL_DRIVER, only reads that
# device and goes without the lock.
if [ -z "${DPLL_DEV_ID:-}" ] &&
   { [ -z "${DPLL_DRIVER:-}" ] || [ "$DPLL_DRIVER" = dpllsim ]; }; then
	dpll_lib_lock
fi

# The module check may mount configfs, so the exit trap that unmounts it
# again has to be in place before. INT and TERM run the cleanup as well,
# so that a timeout imposed by the harness still removes the device, and
# ignore any further signal, an exit inside the cleanup would end the
# teardown half way. Their handler drops the exit trap and calls the
# cleanup itself, a signal that comes while the script exits is handled
# before the exit trap gets to the cleanup, and the exit of the handler
# would end the exit trap there.
trap cleanup EXIT
trap 'trap "" INT TERM; trap - EXIT; cleanup; exit 1' INT TERM

dpll_lib_init

# With the module there, a device that cannot be created, registered or
# found on netlink is a failure of what the test covers, not a skip.
if [ -z "$DPLL_DEV_ID" ]; then
	dpllsim_check_module
	if ! dpllsim_setup_standard_device; then
		echo "FAIL: cannot create dpllsim device"
		exit "$ksft_fail"
	fi
	DPLL_DEV_ID=$DPLLSIM_DEV_ID
	DPLL_CREATED_DEVICE=$DPLLSIM_CREATED_NAME
	DPLL_MODULE_NAME="dpllsim"
fi

log_info "testing DPLL device $DPLL_DEV_ID (module $DPLL_MODULE_NAME)"

tests_run

exit $EXIT_STATUS
