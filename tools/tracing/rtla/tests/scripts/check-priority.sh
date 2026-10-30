#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# check-priority.sh <rtla_pid> <sched_policy> <sched_priority>
# Check that all rtla workload threads run with the given scheduling
# policy and priority.
. "$(dirname $0)/lib/get_workload_pids.sh"
rtla_pid=$1
for pid in $(get_workload_pids $rtla_pid)
do
  chrt -p $pid | cut -d ':' -f 2 | head -n1 | grep "^ $2\$" >/dev/null
  chrt -p $pid | cut -d ':' -f 2 | tail -n1 | grep "^ $3\$" >/dev/null
done && echo "Priorities are set correctly"
