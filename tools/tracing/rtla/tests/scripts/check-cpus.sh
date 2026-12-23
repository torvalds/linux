#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# check-cpus.sh <rtla_pid> - print affinity of all rtla workload threads
. "$(dirname $0)/lib/get_workload_pids.sh"
rtla_pid=$1
echo -n "Affinity of threads: "
for pid in $(get_workload_pids $rtla_pid)
do
    echo -n $(taskset -c -p $pid | cut -d ':' -f 2)
done
echo
