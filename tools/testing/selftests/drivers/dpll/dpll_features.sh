#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# DPLL pin feature tests. Exercises individual dpll_pin_ops callbacks,
# verifying get/set roundtrips through the netlink interface. By default
# a dpllsim device with a known pin layout is created. Set DPLL_DEV_ID or
# DPLL_DRIVER to run against an existing device instead, the checks that
# hold for the simulator alone then run only when the script created the
# device, which DPLL_DRIVER=dpllsim asks for.
#
# The tests reconfigure a spare input pin of the device and restore it
# afterwards, see pin_is_spare. A pin is taken only when it can be told
# from the reference of every device it is registered on, and the tests
# leave alone what could change the input a device uses. The state test
# runs in automatic mode only, and on a device the user provided it
# offers a disconnected pin to the automatic selection only when it
# ranks below the reference. A spare pin can still be selected while a
# test reconfigures it, when the reference fails meanwhile or when an
# unlocked device is about to lock to it. A pin that shares its input with
# another one, as U.FL2 does with SMA2 on E810-T, is not marked as such
# by any attribute, so it cannot be left out, and reconfiguring it
# changes the other pin too. The state test fails when it finds another
# pin changed, it cannot put that one back. So do not point the script
# at a device that must not be disturbed.
#
# Copyright (c) 2026 Red Hat, Inc.

SCRIPTDIR=$(dirname "$(readlink -e "${BASH_SOURCE[0]}")")

source "$SCRIPTDIR/../../net/lib.sh"
source "$SCRIPTDIR/dpll_lib.sh"

# The input pins of the device under test, read once it is known.
input_pins=()

ALL_TESTS="
	test_pin_state_transitions
	test_pin_priority_get_set
	test_pin_frequency_set_get
	test_pin_phase_adjust_set_get
"

##############################################################################
# Pin-level feature tests

# 1 while a test that tunes PIN_TUNE_ID may have left the pin at another
# value than the one it found. It is raised before a set of another value,
# a signal is handled only once the set returned, and lowered when the set
# was refused or the restore of the test went through.
TUNE_CHANGED=0

# Run a deferred restore of a test that tunes PIN_TUNE_ID while the pin is
# changed, the test returned early or its own restore was refused. A pin
# that holds the value the test found needs no write, and a device may
# refuse one for a reason of its own, ice while it resets, which would
# fail the run, see dpll_restore.
# $1...: setter and its arguments
tune_restore()
{
	[ "$TUNE_CHANGED" -eq 1 ] || return 0
	dpll_restore "$@"
}

# Print the direction of every other pin of the devices the given pin is
# registered on and whether it is disconnected there, one line per pin
# and device, sorted. That is what a state change of the pin must leave
# alone. A selectable pin and a connected one read the same, the
# automatic selection moves a pin between the two by itself. A pin
# registered on a pin has no parent-device nest and is not part of it.
# Return 1 when the pins cannot be dumped.
# $1: pin id
pins_around()
{
	local out

	out=$(dpll pin show -j 2>/dev/null) || return 1
	jq -r --argjson id "$1" '
		(.pin? // [.]) as $pins |
		[$pins[] | select(.id == $id) | .["parent-device"][]? |
		 .["parent-id"]] as $devs |
		[$pins[] | select(.id != $id) | .id as $pin |
		 .["parent-device"][]? |
		 select(.["parent-id"] as $d | $devs | index($d)) |
		 "pin \($pin) on device \(.["parent-id"]) \(.direction) " +
		 (if .state == "selectable" then "connected"
		  else .state end)] | sort | .[]' <<< "$out"
}

# Fail the running test when a pin is not what the snapshot of
# pins_around recorded around PIN_TUNE_ID, or when the pins cannot be
# dumped.
# $1: snapshot
pins_around_check()
{
	local now

	if ! now=$(pins_around "$PIN_TUNE_ID"); then
		check_err 1 "pin dump failed"
	elif [ "$now" != "$1" ]; then
		now=$(grep -vxF -f <(echo "$1") <<< "$now" | head -n 1)
		check_err 1 "another pin changed, ${now:-one is gone}"
	fi
}

# Return 0 when the pin ranks below the reference on every device it is
# registered on, a lower value ranks higher, so that offering it to the
# automatic selection cannot make any of them switch to it. A device
# that shows no reference counts against the pin, an unlocked one would
# lock to it. Return 1 otherwise and 2 when the pins could not be dumped.
# $1: pin id
pin_ranks_below_refs()
{
	local out

	out=$(dpll pin show -j 2>/dev/null) || return 2
	jq -e --argjson id "$1" '
		(.pin? // [.]) as $pins |
		[$pins[] | select(.id == $id) | .["parent-device"][]?] as $on |
		($on | length) > 0 and
		all($on[]; . as $mine |
			[$pins[] | .["parent-device"][]? |
			 select(.["parent-id"] == $mine["parent-id"] and
				.direction == "input" and
				(.state == "connected" or
				 .operstate == "active")) | .prio] as $refs |
			($refs | length) > 0 and
			($mine.prio | type) == "number" and
			all($refs[]; type == "number" and . < $mine.prio))' \
		<<< "$out" &> /dev/null || return 1
}

# Return 0 when PIN_TUNE_ID advertises the capability. Otherwise log the
# test, as failed when the pin could not be queried and as skipped or
# failed with the given reason when it lacks the capability, and return
# 1.
# $1: capability, $2: test name, $3: reason
pin_tune_capable()
{
	dpll_pin_has_capability "$PIN_TUNE_ID" "$1"
	case $? in
	0)
		return 0
		;;
	1)
		dpll_log_test_skip_or_fail "$2" "$3"
		;;
	*)
		check_err 1 "pin $PIN_TUNE_ID query failed"
		log_test "$2"
		;;
	esac
	return 1
}

# Return 0 when PIN_TUNE_ID is still a spare input, see pin_is_spare. The
# automatic selection may take it while the tests run, a test leaves it
# alone then. Otherwise log the test as skipped or failed, or as failed
# when the devices or the pins could not be dumped, and return 1.
# $1: test name
pin_tune_spare()
{
	pin_is_spare "$DPLL_DEV_ID" "$PIN_TUNE_ID"
	case $? in
	0)
		return 0
		;;
	1)
		dpll_log_test_skip_or_fail "$1" \
		    "the input pin is not spare any more"
		;;
	*)
		check_err 1 "device or pin dump failed"
		log_test "$1"
		;;
	esac
	return 1
}

test_pin_priority_get_set()
{
	local before target after reason candidate mode state operstate
	local label want
	local -a candidates

	RET=0

	if [ -z "$PIN_TUNE_ID" ]; then
		dpll_log_test_skip_or_fail "DPLL pin priority set/get" \
		    "no spare input pin"
		return
	fi
	if ! dpll_pin_set_supports prio; then
		log_test_skip "DPLL pin priority set/get" \
		    "dpll tool lacks pin set prio"
		return
	fi
	pin_tune_capable priority-can-change "DPLL pin priority set/get" \
			 "priority cannot change" || return
	pin_tune_spare "DPLL pin priority set/get" || return

	# A query that failed is not a pin without a priority.
	if ! before=$(dpll_pin_get_prio "$DPLL_DEV_ID" "$PIN_TUNE_ID"); then
		check_err 1 "pin $PIN_TUNE_ID query failed"
		log_test "DPLL pin priority set/get"
		return
	fi
	if [ -z "$before" ]; then
		dpll_log_test_skip_or_fail "DPLL pin priority set/get" \
		    "prio not reported"
		return
	fi
	if ! [[ "$before" =~ ^[0-9]+$ ]]; then
		check_err 1 "prio '$before' is not a number"
		log_test "DPLL pin priority set/get"
		return
	fi
	# On the device the script created the priority found is the one
	# the standard layout configured for the pin, the simulator
	# carried it from configfs to netlink when the device went live.
	if [ -n "$DPLL_CREATED_DEVICE" ]; then
		if ! label=$(dpll_pin_get_label "$PIN_TUNE_ID"); then
			check_err 1 "pin $PIN_TUNE_ID query failed"
			log_test "DPLL pin priority set/get"
			return
		fi
		want=$(dpllsim_standard_pin_prio "$label")
		if [ "$before" != "$want" ]; then
			check_err 1 \
			    "prio $before of pin '$label', configured '$want'"
			log_test "DPLL pin priority set/get"
			return
		fi
	fi
	# A device may report a priority it does not accept back, one that
	# marks an unused pin for instance, and the pin could not be
	# restored then. Writing the current value changes nothing, so
	# that is tried before the pin is touched.
	if ! dpll_pin_set_prio "$DPLL_DEV_ID" "$PIN_TUNE_ID" "$before"; then
		reason=${DPLL_LAST_ERR%%$'\n'*}
		dpll_log_test_skip_or_fail "DPLL pin priority set/get" \
		    "cannot write the current prio back${reason:+, $reason}"
		return
	fi
	TUNE_CHANGED=0
	defer tune_restore dpll_pin_set_prio "$DPLL_DEV_ID" "$PIN_TUNE_ID" \
	      "$before"

	# A lower value ranks higher, and in automatic mode a pin that is
	# selectable and outranks the reference takes over from it once its
	# signal qualifies. So the values above the current one are tried
	# first, and the ones that rank higher only when the selection does
	# not consider the pin, in manual mode or when it is disconnected.
	# The accepted range is not advertised, a refusal of all of them is
	# a skip on a device the user provided, the simulator accepts every
	# value tried here. No value above 255 is tried, ice hands the
	# priority to its firmware as 8 bits and a larger value would turn
	# into a small one, which ranks high. The last two, 1 and 7, lie in
	# the 0 to 14 zl3073x accepts, and one of them differs from the
	# current value whatever it is.
	mode=$(dpll_device_get_mode "$DPLL_DEV_ID")
	state=$(dpll_pin_get_state "$DPLL_DEV_ID" "$PIN_TUNE_ID")
	if ! operstate=$(dpll_pin_get_operstate "$DPLL_DEV_ID" \
		    "$PIN_TUNE_ID"); then
		check_err 1 "pin $PIN_TUNE_ID query failed"
		log_test "DPLL pin priority set/get"
		return
	fi
	if [ -z "$mode" ] || [ -z "$state" ]; then
		check_err 1 "device mode or pin state not reported"
		log_test "DPLL pin priority set/get"
		return
	fi
	# The selection may have taken the pin since pin_tune_spare
	# looked, as in the state test, and a priority that ranks lower
	# could make the device leave it for another input. zl3073x
	# keeps reporting the reference of automatic mode as selectable
	# and marks it by the operational state alone, so that is read
	# here too, where the tool prints one.
	case "$state" in
	disconnected|selectable)
		;;
	*)
		dpll_log_test_skip_or_fail "DPLL pin priority set/get" \
		    "the input pin is not spare any more"
		return
		;;
	esac
	if [ "$operstate" = active ]; then
		dpll_log_test_skip_or_fail "DPLL pin priority set/get" \
		    "the input pin is not spare any more"
		return
	fi
	candidates=("$((before + 1))" "$((before + 2))")
	if [ "$mode" != automatic ] || [ "$state" = disconnected ]; then
		candidates+=("$((before - 1))" 1 7)
	fi
	target=""
	reason="no value left to try"
	for candidate in "${candidates[@]}"; do
		[ "$candidate" -ge 0 ] && [ "$candidate" -le 255 ] &&
			[ "$candidate" != "$before" ] || continue
		TUNE_CHANGED=1
		if dpll_pin_set_prio "$DPLL_DEV_ID" "$PIN_TUNE_ID" \
				     "$candidate"; then
			target=$candidate
			break
		fi
		TUNE_CHANGED=0
		reason=${DPLL_LAST_ERR%%$'\n'*}
	done
	if [ -z "$target" ]; then
		dpll_log_test_skip_or_fail "DPLL pin priority set/get" \
		    "cannot set a new prio${reason:+, $reason}"
		return
	fi
	after=$(dpll_pin_get_prio "$DPLL_DEV_ID" "$PIN_TUNE_ID")
	if [ -z "$after" ]; then
		check_err 1 "cannot read the priority back"
	elif [ "$after" != "$target" ]; then
		check_err 1 "priority expected $target, got '$after'"
	fi

	# A refused restore is taken like in the state test, the deferred
	# one tries again.
	if ! dpll_pin_set_prio "$DPLL_DEV_ID" "$PIN_TUNE_ID" "$before"; then
		reason=${DPLL_LAST_ERR%%$'\n'*}
		reason=${reason:+, $reason}
		if [ "$RET" -eq 0 ]; then
			dpll_log_test_skip_or_fail \
			    "DPLL pin priority set/get" \
			    "cannot restore pin priority$reason"
			return
		fi
		check_err 1 "cannot restore pin priority$reason"
	else
		TUNE_CHANGED=0
	fi
	after=$(dpll_pin_get_prio "$DPLL_DEV_ID" "$PIN_TUNE_ID")
	if [ -z "$after" ]; then
		check_err 1 "cannot read the restored priority back"
	elif [ "$after" != "$before" ]; then
		check_err 1 "priority not restored, got '$after'"
	fi

	log_test "DPLL pin priority set/get"
}

test_pin_state_transitions()
{
	local mode before state after reason may_pick changed operstate
	local around

	RET=0

	if [ -z "$PIN_TUNE_ID" ]; then
		dpll_log_test_skip_or_fail "DPLL pin state transitions" \
		    "no spare input pin"
		return
	fi
	if ! dpll_pin_set_supports state; then
		log_test_skip "DPLL pin state transitions" \
		    "dpll tool lacks pin set state"
		return
	fi
	pin_tune_capable state-can-change "DPLL pin state transitions" \
			 "state cannot change" || return

	# In automatic mode selectable and disconnected offer a pin to the
	# automatic selection or withdraw it, see
	# Documentation/driver-api/dpll.rst. The simulator runs in automatic
	# mode. Manual mode, where connecting the pin makes it the reference,
	# is not covered until the simulator can change its mode, a device
	# the user provided in that mode is a skip. The mode and the state of
	# a pin on a device are mandatory, an empty one is a query that
	# failed.
	mode=$(dpll_device_get_mode "$DPLL_DEV_ID")
	case "$mode" in
	automatic)
		;;
	"")
		check_err 1 "device mode not reported"
		log_test "DPLL pin state transitions"
		return
		;;
	*)
		dpll_log_test_skip_or_fail "DPLL pin state transitions" \
		    "device mode '$mode' not covered"
		return
		;;
	esac

	pin_tune_spare "DPLL pin state transitions" || return
	before=$(dpll_pin_get_state "$DPLL_DEV_ID" "$PIN_TUNE_ID")
	if ! operstate=$(dpll_pin_get_operstate "$DPLL_DEV_ID" \
		    "$PIN_TUNE_ID"); then
		check_err 1 "pin $PIN_TUNE_ID query failed"
		log_test "DPLL pin state transitions"
		return
	fi
	if [ -z "$before" ]; then
		check_err 1 "pin state not reported"
		log_test "DPLL pin state transitions"
		return
	fi
	# The selection may have taken the pin since pin_tune_spare
	# looked, ice reports it connected then, zl3073x keeps reporting
	# it selectable and marks it by the operational state alone, so
	# that is read here too, where the tool prints one. The test
	# would withdraw the reference, and the restore would write
	# connected, which ice takes for disabling the input.
	case "$before" in
	disconnected|selectable)
		;;
	*)
		dpll_log_test_skip_or_fail "DPLL pin state transitions" \
		    "the input pin is not spare any more"
		return
		;;
	esac
	if [ "$operstate" = active ]; then
		dpll_log_test_skip_or_fail "DPLL pin state transitions" \
		    "the input pin is not spare any more"
		return
	fi
	# Offering a disconnected pin to the automatic selection hands it
	# its priority, and with a better one than the reference it takes
	# over once its signal qualifies. A driver may share the state of a
	# pin between the devices it is registered on, ice does. So on a
	# device the user provided the pin is offered only when it ranks
	# below the reference on every one of them. A device without a
	# reference would lock to the pin and counts against it.
	if [ -z "$DPLL_CREATED_DEVICE" ] && [ "$before" = disconnected ]; then
		pin_ranks_below_refs "$PIN_TUNE_ID"
		case $? in
		0)
			;;
		1)
			log_test_skip "DPLL pin state transitions" \
			    "the spare input pin could be selected"
			return
			;;
		*)
			check_err 1 "pin dump failed"
			log_test "DPLL pin state transitions"
			return
			;;
		esac
	fi

	# The pin is not connected, see how PIN_TUNE_ID is picked, and the
	# test never connects it, the device keeps the reference it locked
	# to. The deferred restore runs only while the pin is in another state
	# than the test found, when the test returns early or its own
	# restore was refused. One that gets to the end puts the pin back
	# itself and checks it.
	# A device the user provided may pick the pin it was offered in
	# automatic mode as its reference, ice reports the pin connected
	# then, zl3073x keeps reporting it selectable. The simulator selects
	# no pin and reports the state it was set to.
	may_pick=""
	[ -z "$DPLL_CREATED_DEVICE" ] && may_pick=1
	# What the state changes must leave alone, compared wherever the
	# test ends from here on.
	if ! around=$(pins_around "$PIN_TUNE_ID"); then
		check_err 1 "pin dump failed"
		log_test "DPLL pin state transitions"
		return
	fi
	TUNE_CHANGED=0
	defer tune_restore dpll_pin_set_state "$DPLL_DEV_ID" "$PIN_TUNE_ID" \
	      "$before"

	# A driver may refuse a state the capability promises, for a
	# constraint the interface does not tell. On a device provided by
	# the user that is a skip with the reason the tool reported, on
	# the created device a failure, the simulator accepts both states.
	# The test ends there, whichever set was refused, a state that was
	# not set has nothing to read back and the deferred restore puts the
	# pin back when an earlier set changed it. A refusal after a
	# readback failed does not turn the test into a skip, see
	# dpll_log_test_skip_or_fail. A refused restore is treated the same
	# way when nothing failed before it, afterwards it is one more
	# failure. When the deferred restore is refused as well the run
	# fails, see dpll_restore. The other pins are compared before the
	# test ends on a refusal, a driver may refuse what it has half done.
	for state in disconnected selectable; do
		changed=$TUNE_CHANGED
		[ "$state" = "$before" ] || TUNE_CHANGED=1
		if ! dpll_pin_set_state "$DPLL_DEV_ID" "$PIN_TUNE_ID" \
					"$state"; then
			TUNE_CHANGED=$changed
			reason=${DPLL_LAST_ERR%%$'\n'*}
			pins_around_check "$around"
			dpll_log_test_skip_or_fail \
			    "DPLL pin state transitions" \
			    "cannot set pin state to $state${reason:+, $reason}"
			return
		fi
		[ "$state" = "$before" ] && TUNE_CHANGED=0
		after=$(dpll_pin_get_state "$DPLL_DEV_ID" "$PIN_TUNE_ID")
		if [ -z "$after" ]; then
			check_err 1 "cannot read the pin state back"
		elif [ "$after" != "$state" ] &&
		     [ "$may_pick/$state/$after" != 1/selectable/connected ]
		then
			check_err 1 "pin not $state, state '$after'"
		fi
	done
	# A pin the selection picked may report connected. A readback that
	# failed was reported above and leaves the state that was set.
	if [ -n "$after" ]; then
		state=$after
	fi

	# Connected is not a state of automatic mode and the simulator
	# refuses it. Hardware drivers are not held to that, ice for one
	# accepts it there, and a pin with the state-connected-override
	# capability would take over the reference, so the check runs on
	# the device the script created only.
	if [ -n "$DPLL_CREATED_DEVICE" ]; then
		changed=$TUNE_CHANGED
		TUNE_CHANGED=1
		if dpll_pin_set_state "$DPLL_DEV_ID" "$PIN_TUNE_ID" \
					connected; then
			check_err 1 "connected accepted in automatic mode"
		else
			TUNE_CHANGED=$changed
		fi
		after=$(dpll_pin_get_state "$DPLL_DEV_ID" "$PIN_TUNE_ID")
		if [ -z "$after" ]; then
			check_err 1 "cannot read the pin state back"
		elif [ "$after" != "$state" ]; then
			check_err 1 "refused state changed the pin to '$after'"
		fi
	fi

	if ! dpll_pin_set_state "$DPLL_DEV_ID" "$PIN_TUNE_ID" "$before"; then
		reason=${DPLL_LAST_ERR%%$'\n'*}
		reason=${reason:+, $reason}
		if [ "$RET" -eq 0 ]; then
			pins_around_check "$around"
			dpll_log_test_skip_or_fail \
			    "DPLL pin state transitions" \
			    "cannot set pin state to $before$reason"
			return
		fi
		check_err 1 "cannot restore pin state$reason"
	else
		TUNE_CHANGED=0
	fi
	# The automatic selection may pick a pin that is selectable again,
	# like it may in the loop above. A pin that shares its input with
	# another one, as U.FL2 does with SMA2 on E810-T, reads
	# disconnected once it is restored, while the partner pin stays
	# changed, so this readback cannot tell it from a pin that was
	# restored cleanly. The change shows on the partner pin alone,
	# which the comparison below looks at.
	after=$(dpll_pin_get_state "$DPLL_DEV_ID" "$PIN_TUNE_ID")
	if [ -z "$after" ]; then
		check_err 1 "cannot read the restored pin state back"
	elif [ "$after" != "$before" ] &&
	     [ "$may_pick/$before/$after" != 1/selectable/connected ]; then
		check_err 1 "pin state not restored, got '$after'"
	fi
	# The readback cannot see what the state changes did to a pin that
	# shares its input with this one, see the script header, so the
	# other pins are compared with what they were before the first
	# set. One that differs fails the test, nothing in the interface
	# tells what would put it back.
	pins_around_check "$around"

	log_test "DPLL pin state transitions"
}

test_pin_phase_adjust_set_get()
{
	local before target after json min max gran step reason msg changed
	local -a targets

	RET=0

	if [ -z "$PIN_TUNE_ID" ]; then
		dpll_log_test_skip_or_fail "DPLL pin phase-adjust set/get" \
		    "no spare input pin"
		return
	fi
	if ! dpll_pin_set_supports phase-adjust; then
		log_test_skip "DPLL pin phase-adjust set/get" \
		    "dpll tool lacks pin set phase-adjust"
		return
	fi
	pin_tune_spare "DPLL pin phase-adjust set/get" || return

	# A query that failed is not a pin without a phase adjust.
	if ! before=$(dpll_pin_get_phase_adjust "$PIN_TUNE_ID") ||
	   ! json=$(dpll_pin_json "$PIN_TUNE_ID"); then
		check_err 1 "pin $PIN_TUNE_ID query failed"
		log_test "DPLL pin phase-adjust set/get"
		return
	fi
	if [ -z "$before" ]; then
		dpll_log_test_skip_or_fail "DPLL pin phase-adjust set/get" \
		    "phase adjust not reported"
		return
	fi
	if ! [[ "$before" =~ ^-?[0-9]+$ ]]; then
		check_err 1 "phase adjust '$before' is not a number"
		log_test "DPLL pin phase-adjust set/get"
		return
	fi

	# Pick a target inside the advertised range different from the
	# current value and a multiple of the granularity.
	min=$(jq -r '.["phase-adjust-min"] // empty' <<< "$json")
	max=$(jq -r '.["phase-adjust-max"] // empty' <<< "$json")
	gran=$(jq -r '.["phase-adjust-gran"] // empty' <<< "$json")
	if [ -z "$min" ] || [ -z "$max" ]; then
		dpll_log_test_skip_or_fail "DPLL pin phase-adjust set/get" \
		    "no adjust range"
		return
	fi
	# The core refuses a value outside the range or off the
	# granularity, the current one included. A pin that sits at such a
	# value could not be put back, so bail out before the restore is
	# scheduled.
	if [ "$before" -lt "$min" ] || [ "$before" -gt "$max" ]; then
		dpll_log_test_skip_or_fail "DPLL pin phase-adjust set/get" \
		    "current phase adjust outside the adjust range"
		return
	fi
	if [ -n "$gran" ] && [ $((before % gran)) -ne 0 ]; then
		dpll_log_test_skip_or_fail "DPLL pin phase-adjust set/get" \
		    "current phase adjust not a granularity multiple"
		return
	fi
	# For a driver without a phase adjust setter the core refuses the
	# current value as well, writing it changes nothing otherwise. The
	# restore is deferred once that went through.
	if ! dpll_pin_set_phase_adjust "$PIN_TUNE_ID" "$before"; then
		reason=${DPLL_LAST_ERR%%$'\n'*}
		dpll_log_test_skip_or_fail "DPLL pin phase-adjust set/get" \
		    "cannot write the phase adjust back${reason:+, $reason}"
		return
	fi
	TUNE_CHANGED=0
	defer tune_restore dpll_pin_set_phase_adjust "$PIN_TUNE_ID" "$before"

	if [ -n "$DPLL_CREATED_DEVICE" ]; then
		# The simulator is checked at both ends of its range, the
		# negative one included. A missing granularity on it is
		# broken tooling, its driver reports one. Shell division
		# truncates towards zero, which already rounds a negative
		# bound up and a positive one down, towards the inside of
		# the range. The explicit steps below cover the opposite
		# case, a positive minimum or a negative maximum. An end
		# that still does not fit, or that is the current value, is
		# left out and the other one is checked on its own.
		if [ -z "$gran" ]; then
			dpll_log_test_skip_or_fail \
			    "DPLL pin phase-adjust set/get" \
			    "no phase-adjust granularity"
			return
		fi
		targets=()
		target=$((max / gran * gran))
		[ "$target" -gt "$max" ] && target=$((target - gran))
		[ "$target" != "$before" ] && [ "$target" -ge "$min" ] &&
			[ "$target" -le "$max" ] && targets+=("$target")
		target=$((min / gran * gran))
		[ "$target" -lt "$min" ] && target=$((target + gran))
		[ "$target" != "$before" ] && [ "$target" -ge "$min" ] &&
			[ "$target" -le "$max" ] && targets+=("$target")
	else
		# On hardware the end of the range can be a large phase step,
		# 2.1 ms on zl3073x, which the outputs see once the pin becomes
		# the reference. Step by the granularity, or by 1 ns when the
		# driver reports none, towards the inside of the range.
		step=${gran:-1000}
		targets=()
		target=$((before + step))
		[ "$target" -gt "$max" ] && target=$((before - step))
		[ "$target" != "$before" ] && [ "$target" -ge "$min" ] &&
			[ "$target" -le "$max" ] && targets+=("$target")
	fi
	if [ "${#targets[@]}" -eq 0 ]; then
		dpll_log_test_skip_or_fail "DPLL pin phase-adjust set/get" \
		    "range too narrow"
		return
	fi
	for target in "${targets[@]}"; do
		# A driver may enforce a granularity it does not report or
		# another constraint, a skip on a device the user provided,
		# the simulator accepts every value its range and granularity
		# allow. A refused set puts the changed flag back instead of
		# clearing it, an end checked before it may have left the pin
		# changed and the deferred restore has to stay armed for it.
		changed=$TUNE_CHANGED
		TUNE_CHANGED=1
		if ! dpll_pin_set_phase_adjust "$PIN_TUNE_ID" "$target"; then
			TUNE_CHANGED=$changed
			reason=${DPLL_LAST_ERR%%$'\n'*}
			msg="cannot set phase-adjust=$target"
			[ -n "$reason" ] && msg="$msg, $reason"
			dpll_log_test_skip_or_fail \
			    "DPLL pin phase-adjust set/get" "$msg"
			return
		fi
		after=$(dpll_pin_get_phase_adjust "$PIN_TUNE_ID")
		if [ -z "$after" ]; then
			check_err 1 "cannot read the phase adjust back"
		elif [ "$after" != "$target" ]; then
			check_err 1 "expected $target, got '$after'"
		fi

		# A refused restore is taken like in the state test, the
		# deferred one tries again.
		if ! dpll_pin_set_phase_adjust "$PIN_TUNE_ID" "$before"; then
			reason=${DPLL_LAST_ERR%%$'\n'*}
			reason=${reason:+, $reason}
			if [ "$RET" -eq 0 ]; then
				dpll_log_test_skip_or_fail \
				    "DPLL pin phase-adjust set/get" \
				    "cannot restore phase-adjust$reason"
				return
			fi
			check_err 1 "cannot restore phase-adjust$reason"
		else
			TUNE_CHANGED=0
		fi
		after=$(dpll_pin_get_phase_adjust "$PIN_TUNE_ID")
		if [ -z "$after" ]; then
			check_err 1 "cannot read the restored phase adjust back"
		elif [ "$after" != "$before" ]; then
			check_err 1 "phase-adjust not restored, got '$after'"
		fi
	done

	log_test "DPLL pin phase-adjust set/get"
}

test_pin_frequency_set_get()
{
	local before target after reason json near=true

	RET=0

	if [ -z "$PIN_TUNE_ID" ]; then
		dpll_log_test_skip_or_fail "DPLL pin frequency set/get" \
		    "no spare input pin"
		return
	fi
	if ! dpll_pin_set_supports frequency; then
		log_test_skip "DPLL pin frequency set/get" \
		    "dpll tool lacks pin set frequency"
		return
	fi
	# zl3073x lists the current frequency of a reference whether or not
	# it can program it back, and reports the restore of one it cannot
	# as done, the pin would be left at the target with no way back.
	# Nothing in the dump tells such a pin beforehand, so the pins of
	# that driver are left alone, and those of a driver that is built
	# in, which reports the module name kernel and cannot be told from
	# it.
	case "$DPLL_MODULE_NAME" in
	zl3073x|kernel)
		log_test_skip "DPLL pin frequency set/get" \
		    "the driver may not restore the frequency"
		return
		;;
	esac
	pin_tune_spare "DPLL pin frequency set/get" || return

	# A selectable pin that outranks the reference and does not
	# qualify, because its nominal frequency does not match the signal
	# it carries, starts qualifying once the test sets the matching
	# frequency, and the device would leave its reference for it. On
	# a device the user provided the pin is taken only when it ranks
	# below the reference on every device it is registered on, the
	# check the state test runs before it offers a disconnected pin.
	# The simulator reports no reference, so the check does not run
	# there.
	if [ -z "$DPLL_CREATED_DEVICE" ]; then
		pin_ranks_below_refs "$PIN_TUNE_ID"
		case $? in
		0)
			;;
		1)
			log_test_skip "DPLL pin frequency set/get" \
			    "the spare input pin could take the reference"
			return
			;;
		*)
			check_err 1 "pin dump failed"
			log_test "DPLL pin frequency set/get"
			return
			;;
		esac
	fi

	# A query that failed is not a pin without a frequency.
	if ! before=$(dpll_pin_get_frequency "$PIN_TUNE_ID"); then
		check_err 1 "pin $PIN_TUNE_ID query failed"
		log_test "DPLL pin frequency set/get"
		return
	fi
	if [ -z "$before" ]; then
		dpll_log_test_skip_or_fail "DPLL pin frequency set/get" \
		    "frequency not reported"
		return
	fi
	if ! [[ "$before" =~ ^[0-9]+$ ]]; then
		check_err 1 "frequency '$before' is not a number"
		log_test "DPLL pin frequency set/get"
		return
	fi
	if ! json=$(dpll_pin_json "$PIN_TUNE_ID"); then
		check_err 1 "pin $PIN_TUNE_ID query failed"
		log_test "DPLL pin frequency set/get"
		return
	fi
	# The core refuses a frequency outside the supported ranges, the
	# current one included, and a driver may report one it does not
	# offer. Such a pin could not be restored, so bail out before it is
	# touched.
	if ! jq -e --argjson cur "$before" \
		'any(.["frequency-supported"][]?;
		     .["frequency-min"] <= $cur and
		     .["frequency-max"] >= $cur)' <<< "$json" &> /dev/null; then
		dpll_log_test_skip_or_fail "DPLL pin frequency set/get" \
		    "current frequency is not a supported one"
		return
	fi
	# A driver without a frequency setter refuses the current value as
	# well, writing it changes nothing otherwise. The restore is
	# deferred once that went through.
	if ! dpll_pin_set_frequency "$PIN_TUNE_ID" "$before"; then
		reason=${DPLL_LAST_ERR%%$'\n'*}
		dpll_log_test_skip_or_fail "DPLL pin frequency set/get" \
		    "cannot write the frequency back${reason:+, $reason}"
		return
	fi
	TUNE_CHANGED=0
	defer tune_restore dpll_pin_set_frequency "$PIN_TUNE_ID" "$before"

	# Pick a supported frequency different from the current one. Both
	# ends of every supported range are candidates, so a pin with a
	# single range still has an alternative unless it is one value wide.
	# On hardware the one closest to the current frequency is taken, an
	# end of a wide range is far from what the input carries, the
	# simulator is checked with the first one.
	[ -n "$DPLL_CREATED_DEVICE" ] && near=false
	target=$(jq -r --argjson cur "$before" --argjson near "$near" \
		    '[.["frequency-supported"][]? |
		      .["frequency-min"], .["frequency-max"] |
		      numbers | select(. != $cur)] |
		     if $near then min_by(if . > $cur then . - $cur
					  else $cur - . end)
		     else .[0] end // empty' <<< "$json")
	if [ -z "$target" ]; then
		dpll_log_test_skip_or_fail "DPLL pin frequency set/get" \
		    "no alternative supported frequency"
		return
	fi

	# A driver with constraints of its own may refuse the candidate, a
	# skip on a device the user provided, the simulator accepts every
	# advertised value.
	TUNE_CHANGED=1
	if ! dpll_pin_set_frequency "$PIN_TUNE_ID" "$target"; then
		TUNE_CHANGED=0
		reason=${DPLL_LAST_ERR%%$'\n'*}
		dpll_log_test_skip_or_fail "DPLL pin frequency set/get" \
		    "cannot set frequency=$target${reason:+, $reason}"
		return
	fi
	after=$(dpll_pin_get_frequency "$PIN_TUNE_ID")
	if [ -z "$after" ]; then
		check_err 1 "cannot read the frequency back"
	elif [ "$after" != "$target" ]; then
		check_err 1 "frequency expected $target, got '$after'"
	fi

	# A refused restore is taken like in the state test, the deferred
	# one tries again. A driver may also report a restore as done
	# without doing it, as zl3073x does for a frequency it cannot
	# factorize back into a base and a multiplier, see above. The pin
	# is left at the target then, which the readback reports and the
	# interface cannot undo.
	if ! dpll_pin_set_frequency "$PIN_TUNE_ID" "$before"; then
		reason=${DPLL_LAST_ERR%%$'\n'*}
		reason=${reason:+, $reason}
		if [ "$RET" -eq 0 ]; then
			dpll_log_test_skip_or_fail \
			    "DPLL pin frequency set/get" \
			    "cannot restore frequency$reason"
			return
		fi
		check_err 1 "cannot restore frequency$reason"
	else
		TUNE_CHANGED=0
	fi
	after=$(dpll_pin_get_frequency "$PIN_TUNE_ID")
	if [ -z "$after" ]; then
		check_err 1 "cannot read the restored frequency back"
	elif [ "$after" != "$before" ]; then
		check_err 1 "frequency not restored, got '$after'"
	fi

	log_test "DPLL pin frequency set/get"
}

##############################################################################

cleanup()
{
	# A second signal must not abort the teardown half way.
	trap '' INT TERM

	# Run the pending restores of an interrupted test first, the device
	# they apply to may be one the user provided.
	defer_scopes_cleanup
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
# lock in the library.
dpll_lib_lock

# The module check may mount configfs, so the exit trap that unmounts it
# again has to be in place before. INT and TERM run the cleanup as well,
# so that a timeout imposed by the harness still restores the device, and
# ignore any further signal, an exit inside the cleanup would end the
# teardown half way. Their handler drops the exit trap and calls the
# cleanup itself, a signal that comes while the script exits is handled
# before the exit trap gets to the cleanup, and the exit of the handler
# would end the exit trap there.
trap cleanup EXIT
trap 'trap "" INT TERM; trap - EXIT; cleanup; exit 1' INT TERM

if [ -n "${DPLL_DEV_ID:-}" ] || [ -n "${DPLL_DRIVER:-}" ]; then
	dpll_lib_init
fi
# With the module there, a device that cannot be created, registered or
# found on netlink is a failure of what the tests cover, not a skip.
if [ -z "${DPLL_DEV_ID:-}" ]; then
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

# Return 0 when the pin is a spare input of the device, one a test can
# reconfigure without touching a reference. That takes all of this:
# - The pin is disconnected or selectable on the device, and no device it
#   is registered on reports it as connected or, where the tool prints
#   the operational state, as active. What a test changes on a pin, the
#   frequency for one, is shared by all its devices.
# - Every device it is registered on shows which input it uses, or
#   reports the lock status unlocked, which the uAPI defines as not
#   locked to any valid input yet. A device that is locked or in holdover
#   has or had a reference, and when no input shows as connected or
#   active the pin cannot be told from it. zl3073x marks the reference of
#   automatic mode by the operational state alone, which iproute2 up to
#   7.1 does not print. The pins are dumped before the devices, so that
#   a device locking in between keeps its pins out of the check instead
#   of passing them on a stale unlocked status.
# - It is not the NCO input of zl3073x, connecting that puts the channel
#   in NCO mode. No iproute2 release names that pin type so far, the
#   tool prints it as unknown, so a pin of a type the tool cannot name
#   is left alone as well.
# - It is in no connected reference sync pair, neither as the pin that
#   carries the base frequency, whose dump lists the pair, nor as the
#   sync source, which only the dump of the other pin names. A tool
#   that prints no reference-sync nests leaves a pair invisible to
#   this, the header says not to point the script at a device that
#   must not be disturbed.
# Return 1 when the pin is not spare and 2 when the devices or the pins
# could not be dumped.
# $1: device id, $2: pin id
pin_is_spare()
{
	local devs pins

	pins=$(dpll pin show -j 2>/dev/null) || return 2
	devs=$(dpll device show -j 2>/dev/null) || return 2
	jq -e -s --argjson dev "$1" --argjson id "$2" '
		(.[0].device? // [.[0]]) as $devs |
		(.[1].pin? // [.[1]]) as $pins |
		[$pins[] | .["parent-device"][]? |
		 select(.direction == "input" and
			(.state == "connected" or .operstate == "active")) |
		 .["parent-id"]] as $shown |
		[$devs[] | select(.["lock-status"] != "unlocked") | .id]
		as $held |
		($pins[] | select(.id == $id)) as $pin |
		[$pin["parent-device"][]?] as $on |
		$pin.type != "int-nco" and $pin.type != "unknown" and
		all($pin["reference-sync"][]?; .state != "connected") and
		all($pins[] | .["reference-sync"][]?;
		    .id != $id or .state != "connected") and
		any($on[]; .["parent-id"] == $dev and
			   (.state == "disconnected" or
			    .state == "selectable")) and
		all($on[]; .state != "connected" and
			   .operstate != "active" and
			   (.["parent-id"] as $p |
			    ($shown | index($p)) != null or
			    ($held | index($p)) == null))' \
		<<< "$devs"$'\n'"$pins" &> /dev/null || return 1
}

# PIN_TUNE_ID is the input pin the tests reconfigure. It must not be a
# reference, so it is taken from the spare inputs, see pin_is_spare.
# When the first dumped input pin and another one both qualify the other
# one is taken, drivers tend to list their primary reference first.
# Tests that need the pin skip when there is none rather than
# reconfiguring a reference. A dump that fails is a failure, not a
# device without a spare pin.
pick_tune_pin()
{
	local pin_id

	PIN_TUNE_ID=""
	for pin_id in "${input_pins[@]}"; do
		pin_is_spare "$DPLL_DEV_ID" "$pin_id"
		case $? in
		0)
			;;
		1)
			continue
			;;
		*)
			echo "FAIL: cannot dump the DPLL devices and pins"
			exit "$ksft_fail"
			;;
		esac
		PIN_TUNE_ID=$pin_id
		[ "$pin_id" != "${input_pins[0]}" ] && return
	done
}

# A dump that failed is not a device without input pins.
if ! dpll_pin_ids_read input_pins dpll_pin_find_by_direction \
		       "$DPLL_DEV_ID" input; then
	echo "FAIL: cannot dump the pins of DPLL device $DPLL_DEV_ID"
	exit "$ksft_fail"
fi
pick_tune_pin

tests_run

exit $EXIT_STATUS
