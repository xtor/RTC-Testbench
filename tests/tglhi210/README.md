<!--
Copyright (C) 2026 Intel Corporation

SPDX-License-Identifier: BSD-2-Clause
-->

# Intel I226 (`igc`) 100 Mbps `AF_XDP` Zero-Copy & Strict Priority Test Scenario (`tglhi210`)

## Overview

This scenario validates cyclic `TsnHigh` PROFINET RT traffic over Intel I226-LM (`igc`) at **100 Mbps**
full duplex using **hardware-assisted strict priority (`mqprio hw 1`, without `taprio`)**,
**`AF_XDP` zero-copy** with `needs_wakeup` and preferred busy polling, and CPU core **3** pinning.

Execution is structured in two steps:

- **Step 1 (Unidirectional Tx -> Rx Jitter Baseline):** The transmitter runs `reference` via
  `ref.sh`, while the receiver runs `mirror.sh` launching `rx_jitter.py` to capture incoming frames
  with nanosecond MAC hardware Rx timestamps and display per-frame-position and global maximum
  cycle-to-cycle jitter.
- **Step 2 (Round-Trip `reference` <-> `mirror`):** Switch `mirror.sh` from `rx_jitter.py` to the
  commented `mirror` invocation using `mirror.yaml` to measure round-trip latency and frame loss.

## Scenario Parameters

| Parameter            | Value                                               | Notes                                        |
| -------------------- | --------------------------------------------------- | -------------------------------------------- |
| Interface            | `enp1s0`                                            | Override via `$1` to `ref.sh`/`mirror.sh`    |
| Link Speed           | `100Mb/s` Full Duplex, EEE off                      | Configured in `flow.sh` after `igc_start`    |
| Clock ID             | `CLOCK_TAI`                                         | Synchronized via `ptp4l` (802.1AS) + `phc2sys` |
| Cycle Time           | `1 ms` (`1,000,000 ns`)                             | `ApplicationBaseCycleTimeNS: 1ms`            |
| Tx / Rx Offsets      | Tx `800 us`, Rx `500 us`, Rx window `100 us`        | `Application*OffsetNS` / `ApplicationRxWindowNS` |
| Traffic Class        | `TsnHigh` (`VID 100`, `PCP 6`, FrameID `0x0100`)    | Unsecured PROFINET RT                        |
| Burst Shape          | `64` frames/cycle, `FrameLength: 60`                | `64 B` wire frame w/ FCS (`430.08 us` burst @ 100M) |
| Socket Mode          | `AF_XDP`, Zero-Copy (`ZcMode: true`)                | `WakeupMode: true`, `BusyPollMode: true`     |
| XDP Program          | `xdp_kern_profinet_vid100.o`                        | Loaded from `../../build/` by `ref.sh`/`mirror.sh` |
| HW Queues            | `TsnHighRxQueue: 3`, `TsnHighTxQueue: 3`            | `TsnHighSocketPriority: 7`                   |
| RT Thread Placement  | Tx/Rx `SCHED_FIFO` prio `98` on CPU `3`             | Logger thread prio `1` on CPU `1`            |
| Log File             | `/var/log/reference_vid100.log` / `mirror_vid100.log` | `LogLevel: Info`                           |

> **Note:** Update `TsnHighInterface` and `TsnHighDestination` in `reference.yaml` and
> `mirror.yaml` (and the interface name passed to `ref.sh` / `mirror.sh`) if adapting this scenario
> to different NICs or MAC addresses.

## Files

- `reference.yaml` — `reference` configuration (`TsnHigh` cyclic generator/checker on CPU `3`, Queue `3`).
- `mirror.yaml` — `mirror` configuration for Step 2 reflection on CPU `3`, Queue `3`.
- `flow.sh` — Configures PCIe D0/ASPM, `100Mb/s` link, NAPI deferral/busy polling, `mqprio hw 1`, idempotent Rx ntuple filters, ring sizes, and IRQ thread priorities.
- `ref.sh` — Starts `../../scripts/ptp.sh`, runs `flow.sh`, copies `xdp_kern_*.o`, and launches `reference` (in `realtime.slice` when available).
- `mirror.sh` — Starts `../../scripts/ptp.sh`, runs `flow.sh`, and runs Step 1 `rx_jitter.py` (Step 2 `mirror` launch is included commented out).
- `rx_jitter.py` — Python `AF_PACKET` `recvmsg()` + `SO_TIMESTAMPING` Rx cycle-to-cycle jitter monitor using nanosecond MAC HW Rx timestamps.
- `README.md` — Scenario documentation.

## Platform, PCIe, Queue, and CPU Details

### PCIe D0 Active State and ASPM Disablement (`flow.sh`)

Before bringing `${INTERFACE}` up, `setup_pcie_d0_no_aspm` resolves `/sys/class/net/${INTERFACE}/device`
and walks the PCIe hierarchy up to its attached root port:

1. **Force D0 active state (top-down: root port -> intermediate bridges -> endpoint):**
   - Sets `/sys/bus/pci/devices/<bdf>/power/control` to `on` to prevent runtime PM suspension.
   - Clears `PMCSR` `PowerState` bits `[1:0]` (`CAP_PM+0x04.w=0:3`) via `setpci` (with a `10 ms` recovery delay if transitioning out of `D1`–`D3`) and verifies `D0`.
2. **Disable ASPM completely (bottom-up: endpoint -> intermediate bridges -> root port):**
   - Writes `0` to `/sys/bus/pci/devices/<bdf>/link/{l0s_aspm,l1_aspm,l1_1_aspm,l1_2_aspm,clkpm}` when present and writable.
   - Directly clears `L1SubCtl1` (`ECAP_L1PM+0x08.l=0:f` — disables `PCI-PM_L1.2`, `PCI-PM_L1.1`, `ASPM_L1.2`, `ASPM_L1.1`) and `LnkCtl` ASPM + ClockPM (`CAP_EXP+0x10.w=0:103` — disables `L0s`, `L1`, `ClockPM`) via `setpci` with readback verification.

Direct `setpci` configuration avoids ~380 us PCIe L1.2 wakeup latency stalls on platforms booted
with `pcie_aspm=off` where Linux disables kernel ASPM control and leaves BIOS-configured ASPM/L1SS
enabled.

### `igc` Strict Priority Queue Mapping (`mqprio hw 1`)

Upstream Linux `7.x` `igc` requires monotonically increasing queue indices per traffic class in
`mqprio` (`tc to queue mapping must preserve increasing priority`) and programs `IGC_TXARB` so that
highest strict priority (`PRIO_0`) serves **Tx Queue 3** down to `PRIO_3` on **Tx Queue 0**:

- **Tx (`mqprio num_tc 4 map 0 0 0 0 0 1 2 3 ... queues 1@0 1@1 1@2 1@3 hw 1`):**
  - `SocketPriority 7` -> TC 3 -> **Tx Q3** (`TsnHigh`, highest HW strict priority)
  - `SocketPriority 6` -> TC 2 -> **Tx Q2** (`TsnLow`)
  - `SocketPriority 5` -> TC 1 -> **Tx Q1** (`RTC`)
  - Default -> TC 0 -> **Tx Q0** (`RTA` / PTP / Best Effort)
- **Rx (`ethtool -N` via `igc_rx_queues_assign`):**
  - `flow.sh` deletes existing ntuple rules before programming `RXQUEUES=(0 3 2 1 0 0 0 0 0 0)` so re-runs are idempotent:
    - `PCP 6` (`TsnHigh`) -> **Rx Q3**
    - `PCP 5` (`TsnLow`) -> **Rx Q2**
    - `PCP 4` (`RTC`) -> **Rx Q1**
    - Other PCPs, PTP (`0x88f7`), LLDP (`0x88cc`) -> **Rx Q0**

### NAPI Busy Polling & Cpuset Slice (`realtime.slice`)

- `flow.sh` sets `napi_defer_hard_irqs=10`, `gro_flush_timeout=2000000` (`2 * 1 ms`), Tx/Rx rings to `4096` descriptors, `rx-vlan-offload off`, EEE off, and raises interface IRQ threads to `SCHED_FIFO` priority `85`.
- On hosts where `user.slice` restricts `AllowedCPUs` and reserves isolated cores (e.g. `1-3`) in `realtime.slice`, `ref.sh` (and Step 2 `mirror.sh`) automatically run via `systemd-run --quiet --scope --slice=realtime.slice`. `LogThreadCpu` is set to `1` so the logger thread runs inside the allowed isolated slice without interfering with `TsnHigh` on core `3`.

## Step 1 Rx Jitter Monitor (`rx_jitter.py`)

`rx_jitter.py` measures per-frame-position and global maximum cycle-to-cycle Rx jitter `|dt - T|`
using **nanosecond MAC hardware Rx timestamps**:

- **Timestamping & Socket Capture:**
  - Opens an `AF_PACKET` `SOCK_RAW` socket with protocol `0`, configures `SO_RCVBUFFORCE` (falling back to `SO_RCVBUF`), `SO_RXQ_OVFL` drop tracking, `PACKET_AUXDATA` VLAN metadata, `SIOCGHWTSTAMP`/`SIOCSHWTSTAMP` (`HWTSTAMP_FILTER_ALL`), and `SO_TIMESTAMPING` (`SOF_TIMESTAMPING_RX_HARDWARE | SOF_TIMESTAMPING_RAW_HARDWARE`), then attaches a classic BPF filter (`SO_ATTACH_FILTER`) matching incoming VLAN `100` / PCP `6` / EtherType `0x8892` / FrameID `0x0100` before `bind((iface, ETH_P_ALL))`.
  - Uses `SO_TIMESTAMPING` `SCM_TIMESTAMPING` raw hardware timestamps (`ts[2]`) exclusively (no `libpcap` `PACKET_MMAP` — which suffers from the unpatched kernel `af_packet.c:tpacket_get_timestamp()` vs `SKBTX_HW_TSTAMP_NETDEV` pointer bug on `igc` — and no software timestamps).
  - Keeps `flow.sh`'s `napi_defer_hard_irqs=10` and `gro_flush_timeout=2000000` intact because MAC hardware Rx timestamps are unaffected by NAPI deferral.

### `rx_jitter.py` Options

| Option             | Default     | Description                                       |
| ------------------ | ----------- | ------------------------------------------------- |
| `-i, --interface`  | `enp1s0`    | Rx network interface                              |
| `-n, --num-frames` | `64`        | Expected frames per burst (`Pos 0..N-1`)          |
| `-c, --cycle-ns`   | `1000000`   | Expected cycle time in nanoseconds                |
| `--vid`            | `100`       | Expected VLAN ID                                  |
| `--pcp`            | `6`         | Expected VLAN PCP                                 |
| `--frame-id`       | `0x0100`    | Expected PROFINET RT FrameID                      |
| `--buffer-mb`      | `16`        | Kernel `SO_RCVBUF` / `SO_RCVBUFFORCE` size in MiB |
| `--interval`       | `1.0`       | Live report refresh interval in seconds           |
| `--duration`       | `0.0`       | Optional capture duration in seconds (`0` = until signal) |
| `--cpu`            | `None`      | Optional CPU affinity                             |
| `--no-clear`       | `false`     | Disable ANSI screen clearing between refreshes    |

## Running the Scenario

### Prerequisites

- Both hosts connected directly (or via TSN bridge) on `enp1s0`, running a `PREEMPT_RT` kernel.
- Built `reference`, `mirror`, and `xdp_kern_profinet_vid100.o` in `../../build/`.
- `linuxptp` (`ptp4l`, `phc2sys`, `pmc`, `phc_ctl`) in `PATH` and `/etc/gPTP.cfg` installed.
- `ethtool`, `iproute2` (`tc`), `pciutils` (`setpci`), `bc`, and `python3` installed.

### Step 1 Execution

1. On the receiver (`mirror`) machine first:

   ```bash
   cd tests/tglhi210
   sudo ./mirror.sh enp1s0
   ```

2. On the transmitter (`reference`) machine second:

   ```bash
   cd tests/tglhi210
   sudo ./ref.sh enp1s0
   ```

3. Monitor:
   - Receiver terminal (`rx_jitter.py`) displays `Valid Pairs`, `Missed`, `OoO`, `BadPos`, `MissingHW`, `sock recv/drop`, global max cycle-to-cycle jitter `|dt - T|`, and per-position `Min_dt_ns`/`Max_dt_ns`/`MaxJit_ns`. Send `SIGINT`/`SIGTERM` (`Ctrl+C`) to print `=== Final Summary ===`.
   - Transmitter statistics are written to `ref.log` and `/var/log/reference_vid100.log`.

### Step 2 Execution (`reference` <-> `mirror`)

1. Stop Step 1 `rx_jitter.py` and `reference`.
2. In `mirror.sh`, comment out the `rx_jitter.py` line and uncomment the Step 2 `mirror` block.
3. Start `sudo ./mirror.sh enp1s0` on the mirror host first, then `sudo ./ref.sh enp1s0` on the reference host, and inspect `/var/log/reference_vid100.log` and `/var/log/mirror_vid100.log`.
