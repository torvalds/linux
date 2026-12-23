#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# get_workload_pids <rtla_pid> - print PIDs of all rtla workload threads
#
# Kernel threads are children of kthreadd. User threads are children of
# the rtla process itself, so its PID is needed to find them.
get_workload_pids() {
    local rtla_pid=$1

    # kernel threads
    pgrep -P $(pgrep ^kthreadd$) -f '^\[?(osnoise|timerlat)/[0-9]+\]?$'
    # user threads, excluding this script and the intermediate shell
    # running it, if any
    pgrep -P $rtla_pid | grep -vE "^($$|$PPID)$"
}
