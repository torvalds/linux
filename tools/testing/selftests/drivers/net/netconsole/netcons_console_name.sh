#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0

# Author: Chris Down <chris@chrisdown.name>

set -euo pipefail

SCRIPTDIR=$(dirname "$(readlink -e "${BASH_SOURCE[0]}")")

source "${SCRIPTDIR}"/../lib/sh/lib_netcons.sh

PREFIX=$(mktemp -u XXXXXXX)
TARGETS=("${PREFIX}_alpha" "${PREFIX}_beta")

function cleanup() {
	local T

	for T in "${TARGETS[@]}"
	do
		cleanup_netcons "${NETCONS_CONFIGFS}/${T}"
	done
	do_cleanup
}

modprobe netdevsim 2> /dev/null || true
modprobe netconsole 2> /dev/null || true

# Check for basic system dependency and exit if not found
check_for_dependencies
# Remove the namespace, interfaces and netconsole targets on exit
trap cleanup EXIT
# Create one namespace and two interfaces
set_network

for T in "${TARGETS[@]}"
do
	create_dynamic_target "extended" "${NETCONS_CONFIGFS}/${T}"
done

# /proc/consoles starts each line with the name and the index of a console
for T in "${TARGETS[@]}"
do
	NAME=$(cat "${NETCONS_CONFIGFS}/${T}/console_name")
	NR_CONSOLES=$(awk -v con="${NAME}" '$1 == con' /proc/consoles | wc -l)

	if [ "${NR_CONSOLES}" -ne 1 ]
	then
		echo "FAIL: /proc/consoles lists console ${NAME} of target ${T}" \
			"${NR_CONSOLES} times" >&2
		exit "${ksft_fail}"
	fi
done

exit "${EXIT_STATUS}"
