#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# perf stat event groups mixing tool events and kernel events (no_mlock)

set -e
export LC_ALL=C

out=
stderr=
err=0
skipped=0

cleanup() {
  rm -f "${out}" "${stderr}"

  trap - EXIT TERM INT
}

trap_cleanup() {
  echo "Unexpected signal in ${FUNCNAME[1]}"
  cleanup
  exit 1
}
trap trap_cleanup EXIT TERM INT

out=$(mktemp /tmp/__perf_test.stat_tool_group.XXXXXX)
stderr=$(mktemp /tmp/__perf_test.stat_tool_group.XXXXXX)

# A tool event has no event in the kernel: perf reads it from a file such
# as /proc/stat, or computes it in perf itself, so it cannot be counted in
# a group that is opened with perf_event_open().  A strong group that
# mixes one with an event perf opens is refused, whatever the order; a
# weak group (:W) is split and the events are counted separately.

counted() {
  local name="$1" pattern

  pattern="^[[:space:]]*[0-9][0-9,.]*[[:space:]]+([^/ ]+/)?(${name})"
  pattern="${pattern}([/:][^ ]*)?([[:space:]]+\\([^)]*%\\))?[[:space:]]*$"
  grep -qE "${pattern}" "${out}"
}

syswide=1
if ! perf stat -a -e cycles -o /dev/null -- true 2> /dev/null; then
  syswide=0
fi

refused() {
  local group="$1" tool="$2" rc=0
  shift 2

  echo "Testing that perf stat refuses ${group}"
  perf stat "$@" -e "${group}" -o "${out}" -- true 2> "${stderr}" || rc=$?

  if [ "${rc}" != 22 ]; then
    echo "perf stat did not refuse ${group} (${rc})  [Failed]"
    cat "${stderr}"
    err=1
    return
  fi
  if ! grep -q "cannot be grouped with kernel events: ${tool}" "${stderr}"; then
    echo "perf stat refused ${group} without naming ${tool}  [Failed]"
    cat "${stderr}"
    err=1
  fi
  if ! grep -q "Put it outside the braces" "${stderr}"; then
    echo "perf stat refused ${group} without the hint  [Failed]"
    cat "${stderr}"
    err=1
  fi
}

split() {
  local group="$1" tool="$2" rc=0
  shift 2

  echo "Testing that perf stat splits weak ${group}"
  perf stat "$@" -e "${group}" -o "${out}" -- true 2> "${stderr}" || rc=$?

  if [ "${rc}" != 0 ]; then
    echo "perf stat failed on weak ${group} (${rc})  [Failed]"
    cat "${stderr}"
    err=1
    return
  fi
  if ! counted "${tool}"; then
    echo "perf stat did not count ${tool} in weak ${group}  [Failed]"
    cat "${out}"
    err=1
  fi
}

refused '{user_time,cycles}' user_time
refused '{cycles,user_time}' user_time
refused '{duration_time,cycles}' duration_time
refused '{cycles,duration_time}' duration_time

split '{user_time,cycles}:W' user_time
split '{cycles,user_time}:W' user_time
split '{duration_time,cycles}:W' duration_time
split '{cycles,duration_time}:W' duration_time

cpu=$(awk -F'[-,]' '{print $1; exit}' /sys/devices/system/cpu/online 2>/dev/null || true)
if [ -n "${cpu}" ]; then
  refused '{user_time,cycles}' user_time -C "${cpu}"
  split '{user_time,cycles}:W' user_time -C "${cpu}"
else
  echo "No online CPU, cannot test -C  [Skipped]"
  skipped=$((skipped + 1))
fi

refused '{user_time,cycles}' user_time -p $$

if [ "${syswide}" = 0 ]; then
  echo "perf stat cannot use -a here  [Skipped]"
  skipped=$((skipped + 1))
else
  refused '{user_time,cycles}' user_time -a
  split '{user_time,cycles}:W' user_time -a
fi

echo "Testing that a tool-only group is accepted"
if ! perf stat -e '{user_time,system_time}' -o "${out}" -- true 2> "${stderr}"; then
  echo "perf stat rejected a tool-only group  [Failed]"
  cat "${stderr}"
  err=1
elif ! counted user_time || ! counted system_time; then
  echo "perf stat did not count both tool events  [Failed]"
  cat "${out}"
  err=1
fi

echo "Testing that a tool event on its own is accepted"
if ! perf stat -e user_time -o "${out}" -- true; then
  echo "perf stat rejected a tool event on its own  [Failed]"
  err=1
elif ! counted user_time; then
  echo "perf stat did not print user_time  [Failed]"
  cat "${out}"
  err=1
fi

echo "Testing that the default events still work"
rc=0
perf stat -o "${out}" -- true 2> "${stderr}" || rc=$?
if [ "${rc}" != 0 ]; then
  echo "perf stat failed on default events (${rc})  [Failed]"
  cat "${stderr}"
  err=1
fi

cleanup

if [ "${err}" = 0 ] && [ "${skipped}" -gt 0 ]; then
  echo "perf stat tool event group test [Success] (${skipped} skipped)"
elif [ "${err}" = 0 ]; then
  echo "perf stat tool event group test [Success]"
else
  echo "perf stat tool event group test [Failed]"
fi

exit "${err}"
