#!/bin/bash
#
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Setup the Tx and Rx traffic flows for Intel i226 (igc) and Intel i210 (igb)
# at 100Mbps using strict priority (mqprio), PCIe D0/no-ASPM, and driver-appropriate
# NAPI / interrupt coalescing settings.
#

set -e

export PATH="$PATH:/usr/local/sbin:/usr/sbin:/sbin"

source ../lib/common.sh
source ../lib/igb.sh
source ../lib/igc.sh

#
# Command line arguments.
#
INTERFACE=$1
CYCLETIME_NS=$2
XDP_ZC_BUSYPOLL=$3

[ -z "$INTERFACE" ] && INTERFACE="enp3s0"        # default: enp3s0
[ -z "$CYCLETIME_NS" ] && CYCLETIME_NS="1000000" # default: 1ms
# Enable NAPI hard-IRQ deferral only when AF_XDP zero-copy busy polling is used
# (e.g. XDP_ZC_BUSYPOLL=1 on igc). Copy mode (ZcMode=false) relies on timely NAPI
# interrupts to reclaim sk_buff completions and avoid multi-millisecond stalls.
if [ -z "$XDP_ZC_BUSYPOLL" ]; then
  XDP_ZC_BUSYPOLL=0
fi

setup_pcie_d0_no_aspm() {
  local iface=$1
  local dev_path cur node attr pmcsr val l1ctl
  local -a chain_bottom_up=()
  local -a chain_top_down=()
  local i

  dev_path=$(readlink -f "/sys/class/net/${iface}/device" 2>/dev/null || true)
  if [ -z "$dev_path" ] || [[ "$dev_path" != *"/pci"* ]]; then
    return 0
  fi

  # Walk PCIe hierarchy from endpoint up to the attached root port.
  cur="$dev_path"
  while [ -n "$cur" ] && [ "$cur" != "/" ]; do
    node=$(basename "$cur")
    if [[ "$node" =~ ^[0-9a-fA-F]{4}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\.[0-9a-fA-F]$ ]]; then
      chain_bottom_up+=("$node")
      cur=$(dirname "$cur")
    else
      break
    fi
  done

  if [ "${#chain_bottom_up[@]}" -eq 0 ]; then
    return 0
  fi

  for ((i = ${#chain_bottom_up[@]} - 1; i >= 0; i--)); do
    chain_top_down+=("${chain_bottom_up[$i]}")
  done

  # 1. Force D0 active state top-down (root port -> intermediate bridges -> endpoint).
  for node in "${chain_top_down[@]}"; do
    if [ -w "/sys/bus/pci/devices/${node}/power/control" ]; then
      echo on >"/sys/bus/pci/devices/${node}/power/control" 2>/dev/null || true
    fi

    if command -v setpci >/dev/null 2>&1; then
      pmcsr=$(setpci -s "$node" CAP_PM+0x04.w 2>/dev/null || true)
      if [ -n "$pmcsr" ] && [ $((0x${pmcsr} & 0x3)) -ne 0 ]; then
        setpci -s "$node" CAP_PM+0x04.w=0:3 || true
        sleep 0.01
        pmcsr=$(setpci -s "$node" CAP_PM+0x04.w 2>/dev/null || true)
        if [ -n "$pmcsr" ] && [ $((0x${pmcsr} & 0x3)) -ne 0 ]; then
          echo "Warning: ${node} failed to enter D0 (PMCSR=0x${pmcsr})" >&2
        fi
      fi
    fi
  done

  # 2. Disable ASPM completely bottom-up (endpoint -> intermediate bridges -> root port).
  for node in "${chain_bottom_up[@]}"; do
    for attr in l0s_aspm l1_aspm l1_1_aspm l1_2_aspm clkpm; do
      if [ -w "/sys/bus/pci/devices/${node}/link/${attr}" ]; then
        echo 0 >"/sys/bus/pci/devices/${node}/link/${attr}" 2>/dev/null || true
      fi
    done

    # Direct PCI config space override (essential when pcie_aspm=off leaves BIOS ASPM enabled).
    if command -v setpci >/dev/null 2>&1; then
      l1ctl=$(setpci -s "$node" ECAP_L1PM+0x08.l 2>/dev/null || true)
      if [ -n "$l1ctl" ] && [ $((0x${l1ctl} & 0xf)) -ne 0 ]; then
        setpci -s "$node" ECAP_L1PM+0x08.l=0:f || true
        l1ctl=$(setpci -s "$node" ECAP_L1PM+0x08.l 2>/dev/null || true)
        if [ -n "$l1ctl" ] && [ $((0x${l1ctl} & 0xf)) -ne 0 ]; then
          echo "Warning: ${node} failed to clear L1SubCtl1 (0x${l1ctl})" >&2
        fi
      fi

      val=$(setpci -s "$node" CAP_EXP+0x10.w 2>/dev/null || true)
      if [ -n "$val" ] && [ $((0x${val} & 0x103)) -ne 0 ]; then
        setpci -s "$node" CAP_EXP+0x10.w=0:103 || true
        val=$(setpci -s "$node" CAP_EXP+0x10.w 2>/dev/null || true)
        if [ -n "$val" ] && [ $((0x${val} & 0x103)) -ne 0 ]; then
          echo "Warning: ${node} failed to clear ASPM/ClkPM (LnkCtl=0x${val})" >&2
        fi
      fi
    fi
  done
}

disable_napi_deferral() {
  local iface=$1

  if [ -w "/sys/class/net/${iface}/napi_defer_hard_irqs" ]; then
    echo 0 >"/sys/class/net/${iface}/napi_defer_hard_irqs"
  fi
  if [ -w "/sys/class/net/${iface}/gro_flush_timeout" ]; then
    echo 0 >"/sys/class/net/${iface}/gro_flush_timeout"
  fi
}

DRIVER=$(basename "$(readlink -f "/sys/class/net/${INTERFACE}/device/driver" 2>/dev/null || true)")
if [ "$DRIVER" != "igc" ] && [ "$DRIVER" != "igb" ]; then
  echo "Unsupported driver '${DRIVER:-unknown}' for interface ${INTERFACE}; expected igc or igb." >&2
  exit 1
fi

# Prevent PCIe L1/L1.2 wakeup stalls (~50-380us) across inter-burst idle windows.
setup_pcie_d0_no_aspm "${INTERFACE}"

ip link set dev "${INTERFACE}" up

load_kernel_modules

#
# Clear any previous root qdisc (e.g. taprio) before configuring mqprio.
#
tc qdisc del dev "${INTERFACE}" root 2>/dev/null || true

#
# Clear existing Rx ntuple rules so flow.sh is idempotent across re-runs.
#
for rule in $(ethtool -n "${INTERFACE}" 2>/dev/null | awk '/^Filter:/ { print $2 }'); do
  ethtool -N "${INTERFACE}" delete "${rule}" || true
done

if [ "$DRIVER" = "igc" ]; then
  igc_start "${INTERFACE}"

  # Apply NAPI deferral after igc_start() so driver defaults cannot overwrite sysfs;
  # default to immediate hard IRQs (XDP_ZC_BUSYPOLL=0) when running AF_XDP copy mode.
  if [ "$XDP_ZC_BUSYPOLL" = "1" ]; then
    napi_defer_hard_irqs "${INTERFACE}" "${CYCLETIME_NS}"
  else
    disable_napi_deferral "${INTERFACE}"
    ethtool -C "${INTERFACE}" rx-usecs 0 tx-usecs 0 2>/dev/null || \
      ethtool -C "${INTERFACE}" rx-usecs 0 2>/dev/null || true
  fi

  # Ensure 100Mbps full duplex and EEE disabled.
  ethtool -s "${INTERFACE}" speed 100 autoneg on duplex full
  ethtool --set-eee "${INTERFACE}" eee off 2>/dev/null || true

  #
  # Tx Assignment with hardware-assisted strict priority (no taprio).
  # Upstream igc requires increasing queue offsets per TC and programs IGC_TXARB
  # with PRIO_0 (highest strict priority) on Tx Q 3 down to PRIO_3 on Tx Q 0.
  #
  # SocketPriority 7 -> TC 3 -> Tx Q 3 - TsnHigh (highest HW priority)
  # SocketPriority 6 -> TC 2 -> Tx Q 2 - TsnLow
  # SocketPriority 5 -> TC 1 -> Tx Q 1 - RTC
  # Everything else  -> TC 0 -> Tx Q 0 - RTA / PTP / Best Effort (lowest)
  #
  tc qdisc replace dev "${INTERFACE}" handle 100 parent root mqprio num_tc 4 \
    map 0 0 0 0 0 1 2 3 0 0 0 0 0 0 0 0 \
    queues 1@0 1@1 1@2 1@3 \
    hw 1

  #
  # Rx Queues Assignment.
  #
  # PCP 6 (TsnHigh)      -> Rx Q 3
  # PCP 5 (TsnLow)       -> Rx Q 2
  # PCP 4 (RTC)          -> Rx Q 1
  # Everything else/PTP  -> Rx Q 0
  #
  RXQUEUES=(0 3 2 1 0 0 0 0 0 0)
  igc_rx_queues_assign "${INTERFACE}" RXQUEUES

  igc_end "${INTERFACE}"
else
  igb_start "${INTERFACE}"

  # Mainline igb runs AF_XDP in copy mode (ZcMode=false) and requires immediate
  # NAPI interrupts (no napi_defer_hard_irqs / gro_flush_timeout timer batching)
  # to reclaim sk_buff Tx completions without multi-millisecond jitter stalls.
  # Applied after igb_start() so any coalescing defaults from ../lib/igb.sh are overridden.
  disable_napi_deferral "${INTERFACE}"
  ethtool -C "${INTERFACE}" rx-usecs 0 tx-usecs 0 2>/dev/null || \
    ethtool -C "${INTERFACE}" rx-usecs 0 2>/dev/null || true

  # Enforce 100Mbps full duplex and disable EEE when supported.
  ethtool -s "${INTERFACE}" speed 100 autoneg on duplex full
  ethtool --set-eee "${INTERFACE}" eee off 2>/dev/null || true

  #
  # Tx Assignment with strict priority (mainline igb does not offload mqprio hw 1).
  #
  # SocketPriority 7 -> TC 0 -> Tx Q 0 - TsnHigh
  # SocketPriority 6 -> TC 1 -> Tx Q 1 - TsnLow
  # SocketPriority 5 -> TC 2 -> Tx Q 2 - RTC
  # Everything else  -> TC 3 -> Tx Q 3 - RTA / PTP / Best Effort
  #
  tc qdisc replace dev "${INTERFACE}" handle 100 parent root mqprio num_tc 4 \
    map 3 3 3 3 3 2 1 0 3 3 3 3 3 3 3 3 \
    queues 1@0 1@1 1@2 1@3 \
    hw 0

  #
  # Rx Queues Assignment.
  #
  # PCP 6 (TsnHigh)      -> Rx Q 0
  # PCP 5 (TsnLow)       -> Rx Q 1
  # PCP 4 (RTC)          -> Rx Q 2
  # Everything else/PTP  -> Rx Q 3
  #
  RXQUEUES=(3 0 1 2 3 3 3 3 3 3)
  igb_rx_queues_assign "${INTERFACE}" RXQUEUES

  igb_end "${INTERFACE}"
fi

setup_irqs "${INTERFACE}"

exit 0
