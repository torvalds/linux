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

cleanup
exit ${err}
