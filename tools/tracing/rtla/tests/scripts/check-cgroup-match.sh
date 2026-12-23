#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# check-cgroup-match.sh <rtla_pid>
# Check that all workload threads are in the same cgroup as rtla.
. "$(dirname $0)/lib/get_workload_pids.sh"
rtla_pid=$1
rtla_cgroup=$(</proc/$rtla_pid/cgroup)
echo "RTLA cgroup: $rtla_cgroup"
for pid in $(get_workload_pids $rtla_pid)
do
    pid_cgroup=$(</proc/$pid/cgroup)
    echo "PID $pid cgroup: $pid_cgroup"
    if ! [ "$pid_cgroup" = "$rtla_cgroup" ]
    then
        echo "Mismatch!"
        exit 0
    fi
done
echo "cgroup matches for all workload PIDs"
