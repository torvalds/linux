#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Check that the ARP monitor keeps UP slaves up when it starts after they
# were enslaved: on bond up, and when arp_interval replaces miimon.
#
#  +------------------------+
#  |  bond0 192.0.2.1/24    |  h_ns
#  |  eth0          eth1    |
#  +---+-------------+------+
#      |             |
#  +---+-------------+------+
#  |  sw0           sw1     |  sw_ns
#  |  br0 192.0.2.254/24    |
#  +------------------------+

# shellcheck disable=SC2034,SC2329
ALL_TESTS="
	arp_monitor_start_on_open
	arp_monitor_start_on_interval_set
"
lib_dir=$(dirname "$0")
# shellcheck disable=SC1091
source "$lib_dir"/../../../net/lib.sh

require_command jq

# Assigned by setup_ns.
h_ns=""
sw_ns=""

ARP_INTERVAL=100
# Longer than arp_missed_max intervals, so the enslave seeds are stale.
ENSLAVE_WAIT=1
MONITOR_WAIT=1

setup_prepare()
{
	setup_ns h_ns sw_ns
	defer cleanup_ns "$h_ns" "$sw_ns"

	ip -n "$sw_ns" link add br0 type bridge
	ip -n "$sw_ns" link set br0 up
	ip -n "$sw_ns" addr add 192.0.2.254/24 dev br0

	for i in 0 1; do
		ip -n "$h_ns" link add "eth$i" type veth \
			peer name "sw$i" netns "$sw_ns"
		ip -n "$sw_ns" link set "sw$i" master br0
		ip -n "$sw_ns" link set "sw$i" up
	done
}

bond_create()
{
	ip -n "$h_ns" link add bond0 type bond mode active-backup \
		primary eth0 primary_reselect failure \
		arp_ip_target 192.0.2.254 "$@"
	defer ip -n "$h_ns" link del bond0
	ip -n "$h_ns" addr add 192.0.2.1/24 dev bond0
}

bond_enslave()
{
	ip -n "$h_ns" link set eth0 master bond0
	ip -n "$h_ns" link set eth1 master bond0
}

active_slave_get()
{
	ip -n "$h_ns" -d -j link show bond0 | \
		jq -r '.[].linkinfo.info_data.active_slave'
}

link_failures_get()
{
	local dev=$1; shift

	ip -n "$h_ns" -d -j link show "$dev" | \
		jq '.[].linkinfo.info_slave_data.link_failure_count'
}

active_slave_is()
{
	[[ $(active_slave_get) == "$1" ]]
}

slaves_check()
{
	local dev

	slowwait 5 active_slave_is eth0
	check_err $? "eth0 did not become the active slave"

	sleep "$MONITOR_WAIT"

	active_slave_is eth0
	check_err $? "eth0 is no longer the active slave"
	for dev in eth0 eth1; do
		[[ $(link_failures_get "$dev") == 0 ]]
		check_err $? "$dev went down when the ARP monitor started"
	done
}

arp_monitor_start_on_open()
{
	RET=0

	bond_create arp_interval "$ARP_INTERVAL" arp_validate all
	bond_enslave
	sleep "$ENSLAVE_WAIT"
	ip -n "$h_ns" link set bond0 up

	slaves_check

	log_test "ARP monitor started by bringing the bond up"
}

arp_monitor_start_on_interval_set()
{
	RET=0

	bond_create miimon 100
	ip -n "$h_ns" link set bond0 up
	bond_enslave
	slowwait 5 active_slave_is eth0
	check_err $? "eth0 did not become the active slave with miimon"
	sleep "$ENSLAVE_WAIT"
	# arp_validate and miimon cannot be set in one request.
	ip -n "$h_ns" link set bond0 type bond arp_interval "$ARP_INTERVAL" \
		arp_validate all
	check_err $? "Failed to switch to the ARP monitor"

	slaves_check

	log_test "ARP monitor started by setting arp_interval"
}

trap defer_scopes_cleanup EXIT

setup_prepare

tests_run

exit "$EXIT_STATUS"
