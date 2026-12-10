#!/bin/bash
# perf list tests (no_mlock)
# SPDX-License-Identifier: GPL-2.0

set -e

shelldir=$(dirname "$0")

list_output=$(mktemp /tmp/__perf_test.list_output.json.XXXXX)
list_options_dir=""
nr_passed=0
nr_skipped=0

cleanup() {
  rm -f "${list_output}"
  if [ -n "${list_options_dir}" ]; then
    rm -rf "${list_options_dir}"
  fi

  trap - EXIT TERM INT
}

trap_cleanup() {
  cleanup
  exit 1
}
trap trap_cleanup EXIT TERM INT

test_list_json() {
  echo "Json output test"
  # Generate perf list json output into list_output file.
  perf list -j -o "${list_output}"
  # Validate the json using python, redirect the json copy to /dev/null as
  # otherwise the test may block writing to stdout.  The python setup
  # exits with 2 when python is missing, so run it in a subshell: only
  # this subtest needs python.
  local rc=0
  ( . "${shelldir}"/lib/setup_python.sh; $PYTHON -m json.tool "${list_output}" /dev/null ) || rc=$?
  if [ "${rc}" -eq 2 ]; then
    echo "[Skip] json: python not available"
    nr_skipped=$((nr_skipped + 1))
    return 0
  fi
  if [ "${rc}" -ne 0 ]; then
    return "${rc}"
  fi
  nr_passed=$((nr_passed + 1))
  echo "Json output test [Success]"
}

test_list_options() {
  echo "Check perf list options"
  local dir="${list_options_dir}"
  local plain unit details deprecated

  if [ -z "${dir}" ]; then
    dir=$(mktemp -d /tmp/__perf_test.list_options.XXXXXX)
    list_options_dir="${dir}"
  fi
  plain="${dir}/plain.txt"
  unit="${dir}/unit.txt"
  details="${dir}/details.txt"
  deprecated="${dir}/deprecated.txt"

  # Capture the plain listing, the deprecated listing and the plain
  # listing again, back to back and before the other checks: dynamic
  # events (probe tracepoints, DRM clients) can appear or disappear
  # while other tests run in parallel, and a plain-only line would
  # then look like --deprecated lost events.  Only lines present in
  # both plain captures are required in the deprecated listing, so
  # an event that appears or disappears between the captures is not
  # reported as lost by --deprecated.
  if ! perf list --no-desc > "${plain}" 2>/dev/null; then
    echo "[Fail] list: perf list failed"
    return 1
  fi
  if [ ! -s "${plain}" ]; then
    echo "[Skip] list: perf list produced no events"
    nr_skipped=$((nr_skipped + 1))
    return 0
  fi
  perf list --no-desc --deprecated > "${deprecated}" 2>/dev/null ||
    { echo "[Fail] list: perf list --deprecated failed"; return 1; }
  if ! perf list --no-desc > "${dir}/plain2.txt" 2>/dev/null ||
     [ ! -s "${dir}/plain2.txt" ]; then
    echo "[Fail] list: perf list failed"
    return 1
  fi

  sed '/^$/d' "${plain}" | sort > "${dir}/plain.sorted"
  sed '/^$/d' "${dir}/plain2.txt" | sort > "${dir}/plain2.sorted"
  sed '/^$/d' "${deprecated}" | sort > "${dir}/deprecated.sorted"

  comm -12 "${dir}/plain.sorted" "${dir}/plain2.sorted" > "${dir}/plain_both.sorted"

  if comm -23 "${dir}/plain_both.sorted" "${dir}/deprecated.sorted" | grep -q .; then
    echo "[Fail] list: --deprecated lost events from the default listing"
    comm -23 "${dir}/plain_both.sorted" "${dir}/deprecated.sorted" | head -5
    return 1
  fi

  # --unit lists a single PMU.  The software PMU is part of perf, so
  # it is available on every architecture.
  if ! perf list --unit software > "${unit}" 2>/dev/null; then
    echo "[Fail] list: perf list --unit software failed"
    return 1
  fi
  if ! grep -qx '  task-clock' "${unit}"; then
    echo "[Fail] list: task-clock is not listed for the software PMU"
    return 1
  fi
  if grep 'Unit: ' "${unit}" | grep -qv 'Unit: software'; then
    echo "[Fail] list: --unit software printed an event from another unit"
    return 1
  fi

  # --details prints the encoding used internally by each event, which
  # the default listing does not show.  task-clock is a software event
  # built into perf, so its encoding is seen on every architecture.
  perf list --details > "${details}" 2>/dev/null ||
    { echo "[Fail] list: perf list --details failed"; return 1; }

  if ! grep -qx '        software/config=1/' "${details}"; then
    echo "[Fail] list: --details did not print the task-clock encoding"
    return 1
  fi
  if grep -qF '        software/config=1/' "${plain}"; then
    echo "[Fail] list: the default listing printed event details"
    return 1
  fi
  if ! grep -qx '  task-clock' "${plain}"; then
    echo "[Fail] list: task-clock is missing from the default listing"
    return 1
  fi

  if ! comm -13 "${dir}/plain_both.sorted" "${dir}/deprecated.sorted" | grep -q .; then
    echo "list: note: no deprecated events on this system"
  fi

  nr_passed=$((nr_passed + 1))
  echo "Check perf list options [Success]"
}

test_list_options
test_list_json
cleanup
if [ "${nr_passed}" -eq 0 ] && [ "${nr_skipped}" -gt 0 ]; then
  exit 2
fi
exit 0
