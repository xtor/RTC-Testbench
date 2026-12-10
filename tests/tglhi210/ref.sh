#!/bin/bash
#
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: BSD-2-Clause
#

set -e

export PATH="$PATH:/usr/local/sbin:/usr/sbin:/sbin"

cd "$(dirname "$0")"

INTERFACE=${1:-enp170s0}

ip link set dev "${INTERFACE}" up

# Start PTP
# As long as we only check cycle to cycle jitter, we do not need time sync
#../../scripts/ptp.sh "${INTERFACE}"
#sleep 30

# Configure flow
./flow.sh "${INTERFACE}"
sleep 30

# Start one instance of reference application
cp ../../build/xdp_kern_*.o .
if systemctl cat realtime.slice >/dev/null 2>&1; then
  systemd-run --quiet --scope --slice=realtime.slice ../../build/reference -c reference.yaml >ref.log 2>&1
else
  ../../build/reference -c reference.yaml >ref.log 2>&1
fi

exit 0
