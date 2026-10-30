#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# check-user-kernel-threads.sh <rtla_pid>
# Print counts of kernel and user rtla workload threads
. "$(dirname $0)/lib/get_workload_pids.sh"
kthreadd_pid=$(pgrep ^kthreadd$)
rtla_pid=$1
cnt_kernel=0
cnt_user=0
for pid in $(get_workload_pids $rtla_pid)
do
    if [ "$(echo $(ps -o ppid= $pid))" = "$kthreadd_pid" ]
    then
        ((++cnt_kernel))
    else
        ((++cnt_user))
    fi
done
echo "$cnt_kernel kernel threads, $cnt_user user threads"
