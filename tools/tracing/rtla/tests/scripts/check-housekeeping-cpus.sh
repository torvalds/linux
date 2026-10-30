#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# check-housekeeping-cpus.sh <rtla_pid> - print affinity of the rtla process
rtla_pid=$1
echo "Affinity of threads:$(taskset -c -p $rtla_pid | cut -d ':' -f 2)"
