#!/bin/bash
#
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: BSD-2-Clause
#

set -e

export PATH="$PATH:/usr/local/sbin:/usr/sbin:/sbin"

cd "$(dirname "$0")"

INTERFACE=${1:-enp3s0}

ip link set dev "${INTERFACE}" up

# Start PTP
# As long as we only check cycle to cycle jitter, we do not need time sync
#../../scripts/ptp.sh "${INTERFACE}"
#sleep 30

# Configure flow
./flow.sh "${INTERFACE}"

# Step 1: Unidirectional Rx hardware-timestamp cycle-to-cycle jitter monitor (Rtc: PCP 4, FrameID 0x8000)
python3 ./rx_jitter.py -i "${INTERFACE}" --pcp 4 --frame-id 0x8000

# Step 2: Round-trip mirror application (uncomment below and comment rx_jitter.py above)
#cp ../../build/xdp_kern_*.o .
#if systemctl cat realtime.slice >/dev/null 2>&1; then
#  systemd-run --quiet --scope --slice=realtime.slice ../../build/mirror -c mirror.yaml >mirror.log 2>&1
#else
#  ../../build/mirror -c mirror.yaml >mirror.log 2>&1
#fi

exit 0
