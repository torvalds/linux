# SPDX-License-Identifier: GPL-2.0-or-later
set -e

source $(dirname -- "${BASH_SOURCE[0]}")/lib.sh

function usage() {
	cat >&2 <<EOF
Usage: $0 [-f] [-h] segment:bus:device.function ...

Options:
  -f  Unbind devices that are currently bound to a driver other than vfio-pci.
  -h  Print this help message.
EOF
}

function main() {
	local device_bdfs=()
	local device_bdf
	local device_dir
	local force=""
	local numvfs
	local driver
	local opt

	while getopts "fh" opt; do
		case "${opt}" in
		f) force="true" ;;
		h) usage; exit 0 ;;
		*) usage; exit 1 ;;
		esac
	done
	shift $((OPTIND - 1))

	device_bdfs=("$@")
	if [ ${#device_bdfs[@]} -eq 0 ]; then
		usage
		exit 1
	fi

	for device_bdf in "${device_bdfs[@]}"; do
		test -d /sys/bus/pci/devices/${device_bdf}

		if [ "${force}" ]; then
			continue
		fi

		driver=$(get_driver ${device_bdf})
		if [ "${driver}" ] && [ "${driver}" != "vfio-pci" ]; then
			echo "${device_bdf} is bound to ${driver}, pass -f to unbind it." >&2
			exit 1
		fi
	done

	for device_bdf in "${device_bdfs[@]}"; do
		device_dir=${DEVICES_DIR}/${device_bdf}
		if [ -d "${device_dir}" ]; then
			echo "${device_bdf} has already been set up, exiting."
			exit 0
		fi

		mkdir -p ${device_dir}

		numvfs=$(get_sriov_numvfs ${device_bdf})
		if [ "${numvfs}" ]; then
			set_sriov_numvfs ${device_bdf} 0
			echo ${numvfs} > ${device_dir}/sriov_numvfs
		fi

		driver=$(get_driver ${device_bdf})
		if [ "${driver}" ]; then
			unbind ${device_bdf} ${driver}
			echo ${driver} > ${device_dir}/driver
		fi

		set_driver_override ${device_bdf} vfio-pci
		touch ${device_dir}/driver_override

		bind ${device_bdf} vfio-pci
		touch ${device_dir}/vfio-pci
	done
}

main "$@"
