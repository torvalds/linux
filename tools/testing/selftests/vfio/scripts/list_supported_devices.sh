#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later

source $(dirname -- "${BASH_SOURCE[0]}")/lib.sh

# Devices that have a driver in tools/testing/selftests/vfio/lib/drivers/.
# Keep in sync with the probe() routines in that directory. NVIDIA GPUs are
# matched separately in is_nv_gpu() because nv_falcon_probe() matches on
# vendor, PCI class, and PMC_BOOT_0 rather than PCI device ID.
readonly DEVICES=(
	"8086:0b25,Intel DSA SPR,dsa"
	"8086:11fb,Intel DSA GNR-D,dsa"
	"8086:1212,Intel DSA DMR,dsa"
	"8086:2021,Intel IOAT SKX,ioat"
	"8086:10c9,Intel 82576 Gigabit Ethernet Controller,igb"
	"15b3:1011,Mellanox Connect-IB,mlx5"
	"15b3:1012,Mellanox Connect-IB VF,mlx5"
	"15b3:1013,Mellanox ConnectX-4,mlx5"
	"15b3:1014,Mellanox ConnectX-4 VF,mlx5"
	"15b3:1015,Mellanox ConnectX-4LX,mlx5"
	"15b3:1016,Mellanox ConnectX-4LX VF,mlx5"
	"15b3:1017,Mellanox ConnectX-5,mlx5"
	"15b3:1018,Mellanox ConnectX-5 VF,mlx5"
	"15b3:1019,Mellanox ConnectX-5 Ex,mlx5"
	"15b3:101a,Mellanox ConnectX-5 Ex VF,mlx5"
	"15b3:101b,Mellanox ConnectX-6,mlx5"
	"15b3:101c,Mellanox ConnectX-6 VF,mlx5"
	"15b3:101d,Mellanox ConnectX-6 Dx,mlx5"
	"15b3:101e,Mellanox ConnectX-6 Dx VF,mlx5"
	"15b3:101f,Mellanox ConnectX-6 LX,mlx5"
	"15b3:1021,Mellanox ConnectX-7,mlx5"
	"15b3:1023,Mellanox ConnectX-8,mlx5"
	"15b3:1025,Mellanox ConnectX-9,mlx5"
	"15b3:1027,Mellanox ConnectX-10,mlx5"
	"15b3:2101,Mellanox ConnectX-10 NVLink-C2C,mlx5"
	"15b3:a2d2,Mellanox BlueField integrated ConnectX-5,mlx5"
	"15b3:a2d3,Mellanox BlueField integrated ConnectX-5 VF,mlx5"
	"15b3:a2d6,Mellanox BlueField-2 integrated ConnectX-6 Dx,mlx5"
	"15b3:a2dc,Mellanox BlueField-3 integrated ConnectX-7,mlx5"
	"15b3:a2df,Mellanox BlueField-4 integrated ConnectX-8,mlx5"
)

# Devices in DEVICES that are also on the vfio-pci denylist. Keep in sync with
# vfio_pci_dev_in_denylist() in drivers/vfio/pci/vfio_pci.c.
readonly DENYLIST=(
	"8086:0b25"
)

readonly DISABLE_DENYLIST=/sys/module/vfio_pci/parameters/disable_denylist
readonly VFIO_PCI_DRIVER=/sys/bus/pci/drivers/vfio-pci
readonly PCI_VENDOR_ID_NVIDIA=10de
readonly PCI_BASE_CLASS_DISPLAY=3

function is_vfio_pci_loaded() {
	[ -d "${VFIO_PCI_DRIVER}" ]
}

function is_denylisted() {
	local id

	for id in "${DENYLIST[@]}"; do
		[ "${id}" = "${1}" ] && return 0
	done

	return 1
}

function is_denylist_enforced() {
	local value

	read -r value 2>/dev/null < "${DISABLE_DENYLIST}"
	[ "${value}" != "Y" ]
}

function is_blocked() {
	if ! is_vfio_pci_loaded; then
		return 0
	fi

	is_denylisted "${1}" && is_denylist_enforced
}

function is_nv_gpu() {
	local bdf="${1}"
	local id="${2}"
	local class

	if [[ "${id}" != "${PCI_VENDOR_ID_NVIDIA}:"* ]]; then
		return 1
	fi

	read -r class < "/sys/bus/pci/devices/${bdf}/class"
	[ $((class >> 16)) -eq ${PCI_BASE_CLASS_DISPLAY} ]
}

function print_device_name_and_driver() {
	local bdf="${1}"
	local id="${2}"
	local entry

	for entry in "${DEVICES[@]}"; do
		if [ "${entry%%,*}" = "${id}" ]; then
			echo "${entry#*,}"
			return 0
		fi
	done

	if is_nv_gpu "${bdf}" "${id}"; then
		echo "NVIDIA GPU,nv_falcon"
		return 0
	fi

	return 1
}

denylisted_devices=()
allowed_devices=()
quiet_devices=()
nv_gpus=()
section_printed=""

# Print a section header and indented device lines.
# ${1}: Section header text.
# ${2}...: Formatted device lines to print under the header.
# Return 0 if at least one device line was printed. Return 1 otherwise.
function print_section() {
	local header="${1}"
	local device

	shift
	if [ $# -eq 0 ]; then
		return 1
	fi

	[ "${section_printed}" ] && echo
	section_printed="true"

	echo "${header}"
	for device in "$@"; do
		echo "  ${device}"
	done
}

# Keep in sync with nv_gpu_arch_lookup() in
# tools/testing/selftests/vfio/lib/drivers/nv_falcon/nv_falcon.c.
function print_nv_falcon_note() {
	echo
	echo "  nv_falcon supports Kepler, Maxwell, Pascal, Volta, Turing, Ampere,"
	echo "  Ada, and Hopper GPUs. It does not support send_msi() and will skip"
	echo "  tests that try to send MSIs."
}

function print_denylist_note() {
	echo
	echo "  To use denylisted devices, load vfio-pci with disable_denylist=Y"
	echo "  (or boot the kernel with vfio_pci.disable_denylist=Y)."
}

function usage() {
	cat >&2 <<EOF
Usage: $0 [-q] [-a] [-h]

Options:
  -q  Print only the PCI addresses of usable devices.
  -a  Include unusable devices when used with -q.
  -h  Print this help message.
EOF
}

function format_device_line() {
	local current_driver
	local driver="${4}"
	local name="${3}"
	local bdf="${1}"
	local id="${2}"
	local binding

	current_driver=$(get_driver "${bdf}")
	if [ "${current_driver}" ]; then
		binding="bound to ${current_driver}"
	else
		binding="unbound"
	fi

	echo "${bdf} - ${name} [${id}] - lib/drivers/${driver}/${driver}.c (${binding})"
}

# Scan /sys/bus/pci/devices for supported devices. Populate quiet_devices in
# quiet mode, or allowed_devices, nv_gpus, and denylisted_devices otherwise.
# ${1}: Non-empty to enable quiet mode.
# ${2}: Non-empty to include unusable devices in quiet mode.
function scan_devices() {
	local quiet="${1}"
	local all="${2}"
	local vendor
	local driver
	local device
	local entry
	local line
	local name
	local bdf
	local id

	for bdf in $(ls /sys/bus/pci/devices); do
		read -r vendor < "/sys/bus/pci/devices/${bdf}/vendor"
		read -r device < "/sys/bus/pci/devices/${bdf}/device"
		printf -v id "%04x:%04x" "${vendor}" "${device}"

		entry=$(print_device_name_and_driver "${bdf}" "${id}") || continue

		if [ "${quiet}" ]; then
			if [ "${all}" ] || ! is_blocked "${id}"; then
				quiet_devices+=("${bdf}")
			fi
			continue
		fi

		IFS=',' read -r name driver <<< "${entry}"
		line=$(format_device_line "${bdf}" "${id}" "${name}" "${driver}")
		if is_denylisted "${id}"; then
			denylisted_devices+=("${line}")
		elif [ "${driver}" = "nv_falcon" ]; then
			nv_gpus+=("${line}")
		else
			allowed_devices+=("${line}")
		fi
	done
}

function print_devices() {
	if ! is_vfio_pci_loaded; then
		if print_section "Unusable (available, but vfio-pci not loaded):" \
				"${allowed_devices[@]}" "${nv_gpus[@]}" && \
		   [ ${#nv_gpus[@]} -gt 0 ]; then
			print_nv_falcon_note
		fi

		if print_section \
			"Unusable (available, but vfio-pci not loaded, and denylisted by the kernel):" \
			"${denylisted_devices[@]}"; then
			print_denylist_note
		fi
		return
	fi

	print_section "Supported:" "${allowed_devices[@]}"

	if ! is_denylist_enforced; then
		print_section "Supported (on denylist, but denylist disabled):" \
			"${denylisted_devices[@]}"
	fi

	if print_section "Possibly supported (depends on GPU architecture):" \
			"${nv_gpus[@]}"; then
		print_nv_falcon_note
	fi

	if is_denylist_enforced && \
	   print_section "Unusable (available, but denylisted by the kernel):" \
			 "${denylisted_devices[@]}"; then
		print_denylist_note
	fi
}

function main() {
	local printed=""
	local quiet=""
	local all=""
	local bdf
	local opt

	while getopts "qah" opt; do
		case "${opt}" in
			q) quiet="true" ;;
			a) all="true" ;;
			h) usage; exit 0 ;;
			\?) usage; exit 1 ;;
		esac
	done

	if [ "${all}" ] && [ -z "${quiet}" ]; then
		usage
		exit 1
	fi

	scan_devices "${quiet}" "${all}"

	if [ "${quiet}" ]; then
		for bdf in "${quiet_devices[@]}"; do
			echo "${bdf}"
			printed="true"
		done
	elif [ ${#allowed_devices[@]} -gt 0 ] || \
	     [ ${#nv_gpus[@]} -gt 0 ] || \
	     [ ${#denylisted_devices[@]} -gt 0 ]; then
		print_devices
		printed="true"
	fi

	if [ -z "${printed}" ]; then
		if [ "${quiet}" ] && [ -z "${all}" ]; then
			echo "No usable devices found (run without -q for details)" >&2
		else
			echo "No devices with a VFIO selftest driver found." >&2
		fi
		return 1
	fi
}

main "$@"
