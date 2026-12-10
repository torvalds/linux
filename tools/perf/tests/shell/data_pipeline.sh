#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# perf data pipeline tests

err=0
workdir=$(mktemp -d /tmp/__perf_test.data_pipeline.XXXXXX) || exit 2

cleanup() {
	rm -rf "${workdir}"
	trap - EXIT TERM INT
}

trap_cleanup() {
	echo "Unexpected signal in ${FUNCNAME[1]}"
	cleanup
	exit 1
}

# From here on every exit, signal or failure removes ${workdir}.
trap trap_cleanup EXIT TERM INT

# Keep the build-id cache changes made by the tests out of the user's
# ~/.debug and ~/.perfconfig.
export HOME="${workdir}/home"
mkdir -p "${HOME}" || { cleanup; exit 2; }

fail() {
	echo "[Fail] $*"
	err=1
}

# Print the build id of the row whose path (the rest of the line after
# the build id column) is $1.  Rows without a build id start with
# spaces, and paths may contain spaces, so match on the whole rest
# of the line instead of splitting it into fields.
buildid_for_path() {
	awk -v p="$1" '
		/^ / { sub(/^[[:space:]]+/, ""); next }
		{ id = $1; sub(/^[^[:space:]]+[[:space:]]+/, ""); if ($0 == p) print id }
	'
}

has_path() {
	awk -v p="$2" '
		{
			line = $0
			if (line ~ /^ /)
				sub(/^[[:space:]]+/, "", line)
			else
				sub(/^[^[:space:]]+[[:space:]]+/, "", line)
			if (line == p)
				found = 1
		}
		END { exit !found }
	' "$1"
}

perf_bin=$(readlink -f "$(command -v perf)") || {
	echo "[Skip] perf not found"
	cleanup
	exit 2
}

# A wrapper script (Debian's /usr/bin/perf) execs a versioned binary
# whose path, not the wrapper's, is what the build-id tables carry.
if [ "$(head -c 4 "${perf_bin}")" != $'\x7fELF' ]; then
	echo "[Skip] ${perf_bin} is not an ELF binary (wrapper script?)"
	cleanup
	exit 2
fi

if ! perf test -w noploop >/dev/null 2>&1; then
	echo "[Skip] perf test -w noploop is not available"
	cleanup
	exit 2
fi

test_buildid_cache_missing() {
	echo "Check build-id cache missing entries"
	local dir="${workdir}/missing"
	local cache="${dir}/cache"
	local data="${dir}/d.data"
	local missing="${dir}/missing.txt"
	local id

	mkdir -p "${dir}" || { fail "missing: cannot create ${dir}"; return; }

	# --no-buildid-mmap keeps build ids out of the mmap events, so the
	# data file needs the build-id table that -N skips caching.
	perf --buildid-dir "${cache}" record -N --no-buildid-mmap --buildid-all \
		-o "${data}" -e task-clock:u -- perf test -w noploop 2>/dev/null ||
		{ fail "missing: perf record failed"; return; }

	# The build id column of the row whose path is the perf binary.
	id=$(perf --buildid-dir "${cache}" buildid-list -i "${data}" |
	     buildid_for_path "${perf_bin}")
	if [ -z "${id}" ]; then
		fail "missing: no build id for ${perf_bin} in ${data}"
		return
	fi

	perf --buildid-dir "${cache}" buildid-cache --missing "${data}" \
		> "${missing}" 2>/dev/null ||
		{ fail "missing: perf buildid-cache --missing failed"; return; }

	# The build-id column is printed %-40s, so shorter ids are padded
	# and the row is matched by its first field, not the raw line.
	awk -v id="${id}" '$1 == id' "${missing}" | grep -q . ||
		{ fail "missing: ${id} ${perf_bin} not reported"; return; }

	perf --buildid-dir "${cache}" buildid-cache -a "${perf_bin}" ||
		{ fail "missing: cannot add ${perf_bin} to the cache"; return; }

	perf --buildid-dir "${cache}" buildid-cache --missing "${data}" \
		> "${missing}" 2>/dev/null ||
		{ fail "missing: perf buildid-cache --missing failed after add"; return; }

	if awk -v id="${id}" '$1 == id' "${missing}" | grep -q .; then
		fail "missing: ${id} still reported after adding ${perf_bin}"
		return
	fi

	echo "Check build-id cache missing entries [Success]"
}

test_buildid_cache_purge_all() {
	echo "Purge an isolated build-id cache"
	local dir="${workdir}/purge"
	local cache="${dir}/cache"
	local list="${dir}/list.txt"
	local id

	mkdir -p "${dir}" || { fail "purge: cannot create ${dir}"; return; }

	perf --buildid-dir "${cache}" buildid-cache -a "${perf_bin}" ||
		{ fail "purge: cannot add ${perf_bin} to the cache"; return; }

	id=$(perf --buildid-dir "${cache}" buildid-cache -l |
	     buildid_for_path "${perf_bin}")
	if [ -z "${id}" ]; then
		fail "purge: ${perf_bin} is not in the cache"
		return
	fi

	perf --buildid-dir "${cache}" buildid-cache -P ||
		{ fail "purge: perf buildid-cache --purge-all failed"; return; }

	perf --buildid-dir "${cache}" buildid-cache -l > "${list}" 2>/dev/null ||
		{ fail "purge: cannot list the cache after the purge"; return; }

	if [ -s "${list}" ]; then
		fail "purge: the cache is not empty after --purge-all"
		head -5 "${list}"
		return
	fi

	echo "Purge an isolated build-id cache [Success]"
}

test_buildid_list_hits() {
	echo "Check buildid-list --with-hits filtering"
	local dir="${workdir}/hits"
	local cache="${dir}/cache"
	local data="${dir}/d.data"
	local inj="${dir}/inj.data"
	local full="${dir}/full.txt"
	local hits="${dir}/hits.txt"
	local full_paths="${dir}/full.paths"
	local hits_paths="${dir}/hits.paths"
	local unhit="${dir}/unhit.txt"

	mkdir -p "${dir}" || { fail "hits: cannot create ${dir}"; return; }

	perf --buildid-dir "${cache}" record --no-buildid --no-buildid-mmap \
		-o "${data}" -e task-clock:u -- perf test -w noploop 2>/dev/null ||
		{ fail "hits: perf record failed"; return; }

	# --buildid-all adds a build-id table for every mapped DSO, including
	# the ones that were never sampled.
	perf --buildid-dir "${cache}" inject --buildid-all -i "${data}" \
		-o "${inj}" 2>/dev/null ||
		{ fail "hits: perf inject --buildid-all failed"; return; }

	perf --buildid-dir "${cache}" buildid-list -i "${inj}" > "${full}" ||
		{ fail "hits: perf buildid-list failed"; return; }
	perf --buildid-dir "${cache}" buildid-list -H -i "${inj}" > "${hits}" ||
		{ fail "hits: perf buildid-list --with-hits failed"; return; }

	has_path "${full}" "${perf_bin}" ||
		{ fail "hits: ${perf_bin} not in the full list"; return; }
	has_path "${hits}" "${perf_bin}" ||
		{ fail "hits: ${perf_bin} not in the --with-hits list"; return; }
	[ -n "$(buildid_for_path "${perf_bin}" < "${full}")" ] ||
		{ fail "hits: ${perf_bin} has no build id in the full list"; return; }
	[ -n "$(buildid_for_path "${perf_bin}" < "${hits}")" ] ||
		{ fail "hits: ${perf_bin} has no build id in the --with-hits list"; return; }

	# Rows without a build id have the id column empty, i.e. they
	# start with spaces; only rows starting with the id count below,
	# in both listings.  Paths are the rest of the line after the id
	# column, as they may contain spaces.
	# comm -13 keeps the full-list paths that the --with-hits list does
	# not have: mapped DSOs without samples.
	awk '
		/^ / { next }
		{ sub(/^[^[:space:]]+[[:space:]]+/, ""); print }
	' "${full}" | sort > "${full_paths}"
	awk '
		/^ / { next }
		{ sub(/^[^[:space:]]+[[:space:]]+/, ""); print }
	' "${hits}" | sort > "${hits_paths}"

	# With only one mapped DSO with a build id (a static build, no
	# vDSO) nothing can be unhit; skip instead of failing.
	if [ "$(wc -l < "${full_paths}")" -lt 2 ]; then
		echo "[Skip] hits: only one mapped DSO with a build id"
		return
	fi

	comm -13 "${hits_paths}" "${full_paths}" > "${unhit}"
	if [ ! -s "${unhit}" ]; then
		fail "hits: no mapped DSO without samples"
		return
	fi

	# comm -23 would keep hits-list paths absent from the full list:
	# --with-hits must not invent entries.
	if comm -23 "${hits_paths}" "${full_paths}" | grep -q .; then
		fail "hits: --with-hits listed a DSO absent from the full list"
		return
	fi

	# The build ids in the --with-hits listing must be the ones from
	# the full listing.
	awk '
		/^ / { next }
		{ id = $1; sub(/^[^[:space:]]+[[:space:]]+/, ""); print id " " $0 }
	' "${full}" | sort > "${dir}/full.ids"
	awk '
		/^ / { next }
		{ id = $1; sub(/^[^[:space:]]+[[:space:]]+/, ""); print id " " $0 }
	' "${hits}" | sort > "${dir}/hits.ids"
	if comm -23 "${dir}/hits.ids" "${dir}/full.ids" | grep -q .; then
		fail "hits: --with-hits reported a different build id"
		return
	fi

	echo "Check buildid-list --with-hits filtering [Success]"
}

test_buildid_list_kernel_maps() {
	echo "Check buildid-list --kernel-maps"
	local dir="${workdir}/kmaps"
	local list="${dir}/maps.txt"
	local kernel_id sys_id

	mkdir -p "${dir}" || { fail "kmaps: cannot create ${dir}"; return; }

	if ! perf buildid-list --kernel-maps > "${list}" 2>/dev/null ||
	   [ ! -s "${list}" ]; then
		fail "kmaps: perf buildid-list --kernel-maps printed no maps"
		return
	fi

	# The build id of the [kernel.kallsyms] row of the listing.
	kernel_id=$(awk '$NF == "[kernel.kallsyms]" { print $1 }' "${list}")
	if [ -z "${kernel_id}" ]; then
		fail "kmaps: [kernel.kallsyms] is not listed"
		return
	fi

	# Kernel map lines carry two address columns and a bracketed name,
	# except for modules whose file is found under /lib/modules, which
	# are printed with the file path.
	if grep -vEq '^([0-9a-f]{40})?[[:space:]]+[0-9a-f]+[[:space:]]+[0-9a-f]+[[:space:]]+(\[[^]]+\]|/[^[:space:]]+)$' "${list}"; then
		fail "kmaps: unexpected line format"
		head -5 "${list}"
		return
	fi

	# Paths name kernel module files; anything else would be a
	# userspace DSO.
	if grep '/' "${list}" | grep -qvE '/(usr/)?lib/modules/'; then
		fail "kmaps: a userspace path was listed"
		return
	fi

	sys_id=$(perf buildid-list -k 2>/dev/null)
	if [ -n "${sys_id}" ] && [ "${kernel_id}" != "${sys_id}" ]; then
		fail "kmaps: ${kernel_id} does not match the kernel build id ${sys_id}"
		return
	fi

	echo "Check buildid-list --kernel-maps [Success]"
}

test_inject_build_ids() {
	echo "Inject build ids into a recording"
	local dir="${workdir}/inject"
	local cache="${dir}/cache"
	local data="${dir}/d.data"
	local inj="${dir}/inj.data"
	local header in_id out_id real_id

	mkdir -p "${dir}" || { fail "inject: cannot create ${dir}"; return; }

	perf --buildid-dir "${cache}" record --no-buildid --no-buildid-mmap \
		-o "${data}" -e task-clock:u -- perf test -w noploop 2>/dev/null ||
		{ fail "inject: perf record failed"; return; }

	header=$(perf report --header-only -i "${data}" 2>/dev/null) ||
		{ fail "inject: perf report --header-only failed"; return; }
	if ! printf '%s\n' "${header}" | grep -q 'missing features:.*BUILD_ID'; then
		fail "inject: the recording unexpectedly has a build-id table"
		return
	fi

	# The recording has no build id table, so its listing has the
	# perf binary with an empty id column: listed, but with no id.
	perf --buildid-dir "${cache}" buildid-list -i "${data}" \
		> "${dir}/in.txt" ||
		{ fail "inject: perf buildid-list failed"; return; }
	has_path "${dir}/in.txt" "${perf_bin}" ||
		{ fail "inject: ${perf_bin} is not listed in the recording"; return; }
	in_id=$(buildid_for_path "${perf_bin}" < "${dir}/in.txt")
	if [[ "${in_id}" =~ ^[0-9a-f]+$ ]]; then
		fail "inject: ${perf_bin} already has a build id in the recording"
		return
	fi

	perf --buildid-dir "${cache}" inject -b -i "${data}" -o "${inj}" \
		2>/dev/null ||
		{ fail "inject: perf inject -b failed"; return; }

	out_id=$(perf --buildid-dir "${cache}" buildid-list -i "${inj}" |
		 buildid_for_path "${perf_bin}")
	if [[ ! "${out_id}" =~ ^[0-9a-f]+$ ]]; then
		fail "inject: ${perf_bin} has no build id in the output"
		return
	fi

	header=$(perf report --header-only -i "${inj}" 2>/dev/null) ||
		{ fail "inject: perf report --header-only failed"; return; }
	if printf '%s\n' "${header}" | grep -q 'missing features:.*BUILD_ID'; then
		fail "inject: the output has no build-id table"
		return
	fi

	if command -v readelf >/dev/null; then
		real_id=$(LC_ALL=C readelf -n "${perf_bin}" 2>/dev/null |
			  awk '/Build ID:/ { print $3 }')
		# perf reads at most BUILD_ID_SIZE (20) bytes of the note,
		# so a longer id is truncated to 40 hex chars in the tables.
		if [ -n "${real_id}" ] && [ "${out_id}" != "${real_id:0:40}" ]; then
			fail "inject: ${out_id} does not match ${real_id}"
			return
		fi
	fi

	echo "Inject build ids into a recording [Success]"
}

test_inject_known_build_ids() {
	echo "Override injected build ids from a list"
	local dir="${workdir}/known"
	local cache="${dir}/cache"
	local data="${dir}/d.data"
	local plain="${dir}/plain.data"
	local known="${dir}/known.data"
	local list="${dir}/build-ids.txt"
	# Use a synthetic 20 byte id, so matching it proves the mapping
	# replaced the recorded build id even at full length.
	local fake="0123456789abcdef0123456789abcdef01234567"
	local real_id known_id

	mkdir -p "${dir}" || { fail "known: cannot create ${dir}"; return; }

	perf --buildid-dir "${cache}" record --no-buildid --no-buildid-mmap \
		-o "${data}" -e task-clock:u -- perf test -w noploop 2>/dev/null ||
		{ fail "known: perf record failed"; return; }

	perf --buildid-dir "${cache}" inject --buildid-all -i "${data}" \
		-o "${plain}" 2>/dev/null ||
		{ fail "known: perf inject --buildid-all failed"; return; }

	real_id=$(perf --buildid-dir "${cache}" buildid-list -i "${plain}" |
		  buildid_for_path "${perf_bin}")
	if [[ ! "${real_id}" =~ ^[0-9a-f]+$ ]]; then
		fail "known: cannot resolve the real build id of ${perf_bin}"
		return
	fi

	printf '%s %s\n' "${fake}" "${perf_bin}" > "${list}"

	perf --buildid-dir "${cache}" inject --buildid-all \
		--known-build-ids "file://${list}" -i "${data}" -o "${known}" \
		2>/dev/null ||
		{ fail "known: perf inject --known-build-ids failed"; return; }

	known_id=$(perf --buildid-dir "${cache}" buildid-list -i "${known}" |
		   buildid_for_path "${perf_bin}")
	if [ "${known_id}" != "${fake}" ]; then
		fail "known: ${perf_bin} has build id '${known_id}', not ${fake}"
		return
	fi

	echo "Override injected build ids from a list [Success]"
}

test_archive() {
	echo "Archive a userspace workload recording"
	local dir="${workdir}/archive"
	local cache="${dir}/cache"
	local data="${dir}/d.data"
	local id

	mkdir -p "${dir}" || { fail "archive: cannot create ${dir}"; return; }

	if ! command -v tar >/dev/null || ! command -v bzip2 >/dev/null; then
		echo "[Skip] archive: tar or bzip2 not installed"
		return
	fi

	perf --buildid-dir "${cache}" record -o "${data}" -e task-clock:u -- \
		perf test -w noploop 2>/dev/null ||
		{ fail "archive: perf record failed"; return; }

	id=$(perf --buildid-dir "${cache}" buildid-list -i "${data}" |
	     buildid_for_path "${perf_bin}")
	if [ -z "${id}" ]; then
		fail "archive: no build id for ${perf_bin} in ${data}"
		return
	fi

	perf --buildid-dir "${cache}" buildid-cache -a "${perf_bin}" ||
		{ fail "archive: cannot add ${perf_bin} to the cache"; return; }

	( cd "${dir}" && perf --buildid-dir "${cache}" archive d.data ) \
		> "${dir}/archive.log" 2>&1 ||
		{ fail "archive: perf archive failed"; return; }

	[ -s "${dir}/d.data.tar.bz2" ] ||
		{ fail "archive: d.data.tar.bz2 was not created"; return; }

	if ! tar tf "${dir}/d.data.tar.bz2" > "${dir}/tar.list" 2>/dev/null ||
	   ! grep -q "^\.build-id/${id:0:2}/${id:2}$" "${dir}/tar.list"; then
		fail "archive: tar does not list .build-id/${id:0:2}/${id:2}"
		return
	fi

	echo "Archive a userspace workload recording [Success]"
}

test_archive
test_buildid_cache_missing
test_buildid_cache_purge_all
test_buildid_list_hits
test_buildid_list_kernel_maps
test_inject_build_ids
test_inject_known_build_ids

cleanup
exit ${err}
