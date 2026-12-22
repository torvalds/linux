#!/bin/bash
# SPDX-License-Identifier: GPL-2.0

# test_j1939_base opens no CAN_RAW socket
# shellcheck disable=SC2034 # read by j1939_lib.sh
J1939_NO_PEER=1
source "$(dirname "$0")/j1939_lib.sh"
