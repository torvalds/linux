#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# DPLL reference tracking test. With CONFIG_DPLL_REFCNT_TRACKER=y the DPLL
# core tracks device and pin references through ref_tracker; the debugfs
# files dpll_device@<ptr> / dpll_pin@<ptr> list the stack traces of
# currently unreleased references. This test records the entries that
# exist before it starts, registers dpllsim devices and verifies that
# every entry that appeared since is released again after unregistration.
#
# Copyright (c) 2026 Red Hat, Inc.

SCRIPTDIR=$(dirname "$(readlink -e "${BASH_SOURCE[0]}")")

source "$SCRIPTDIR/../../net/lib.sh"
source "$SCRIPTDIR/dpll_lib.sh"

ALL_TESTS="
	dpll_test_ref_tracker_probe
	test_basic_reftrack
"

CREATED_DEVICE=""

# The device stays recorded when its removal fails, so that the cleanup
# handler tries again.
destroy_device()
{
	[ -n "$CREATED_DEVICE" ] || return 0

	dpllsim_delete_device "$CREATED_DEVICE" || return 1
	CREATED_DEVICE=""
}

cleanup()
{
	# A second signal must not abort the teardown half way.
	trap '' INT TERM

	defer_scopes_cleanup
	destroy_device || log_info "cannot delete device $CREATED_DEVICE"
	# The device whose creation a signal interrupted is recorded by the
	# library alone, a double delete of a tracked one is harmless.
	if [ -n "$DPLLSIM_CREATED_NAME" ]; then
		dpllsim_delete_device "$DPLLSIM_CREATED_NAME" ||
			log_info "cannot delete device $DPLLSIM_CREATED_NAME"
	fi
	dpll_ref_tracker_cleanup
	dpll_lib_cleanup
}

##############################################################################

test_basic_reftrack()
{
	RET=0

	# The probe test found no tracker or could not confirm that it works.
	if [ "$REF_TRACKER" -eq 0 ]; then
		log_test_skip "DPLL basic reference tracking" \
			      "reference tracker not confirmed by the probe"
		return
	fi

	if ! dpllsim_setup_standard_device; then
		check_err 1 "cannot create dpllsim device"
		log_test "DPLL basic reference tracking"
		return
	fi
	CREATED_DEVICE=$DPLLSIM_CREATED_NAME

	# A device that could not be removed still holds its references,
	# the failure to report is that one.
	if ! destroy_device; then
		check_err 1 "cannot delete device $CREATED_DEVICE"
		log_test "DPLL basic reference tracking"
		return
	fi

	if ! dpll_device_wait_gone_by_clock_id "$DPLLSIM_CLOCK_ID" dpllsim; then
		check_err 1 "device still on netlink after delete"
	fi

	dpll_ref_tracker_check_leaks "$REF_SNAPSHOT"
	check_err $? "leaked references after device removal"

	log_test "DPLL basic reference tracking"
}

##############################################################################

dpll_lib_check_prereqs
# Another run would find the devices of this one left behind and see
# them as leaks, see the lock in the library.
dpll_lib_lock

# The module check and the probe test may mount configfs and debugfs, so
# the exit trap that unmounts them again has to be in place before. INT
# and TERM run the cleanup as well, so that a timeout imposed by the
# harness still removes the device, and ignore any further signal, an exit
# inside the cleanup would end the teardown half way. Their handler drops
# the exit trap and calls the cleanup itself, a signal that comes while
# the script exits is handled before the exit trap gets to the cleanup,
# and the exit of the handler would end the exit trap there.
trap cleanup EXIT
trap 'trap "" INT TERM; trap - EXIT; cleanup; exit 1' INT TERM
dpllsim_check_module

tests_run

exit $EXIT_STATUS
