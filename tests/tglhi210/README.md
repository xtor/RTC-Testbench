<!--
Copyright (C) 2026 Intel Corporation

SPDX-License-Identifier: BSD-2-Clause
-->

# Intel I226 (`igc`) <-> Intel I210 (`igb`) 100 Mbps `AF_XDP` Strict Priority Test Scenario (`tglhi210`)

## Overview

This scenario validates cyclic `Rtc` PROFINET RT traffic at **100 Mbps** full duplex between an
Intel I226-LM (`igc`) mirror node and an Intel I210 (`igb`) reference node using **strict priority
(`mqprio`, without `taprio`)**, **`AF_XDP` copy mode** (`RtcXdpZcMode: false`, since mainline `igb`
does not support zero-copy) with `needs_wakeup` and preferred busy polling, PCIe `D0` / ASPM
disabled (`setup_pcie_d0_no_aspm`), and isolated CPU core **3** pinning. An inline TAP (such as
ProfiShark) may be placed between the two ports for external capture without modifying the endpoint
setup.

Execution is structured in two steps:

- **Step 1 (Unidirectional Tx -> Rx Jitter Baseline):** The reference (`igb`) node runs `reference`
  via `ref.sh` in the foreground, while the mirror (`igc`) node runs `mirror.sh` launching
  `rx_jitter.py` (`--pcp 4 --frame-id 0x8000`) to capture incoming `Rtc` frames (`VID 100`,
  `PCP 4`, `FrameID 0x8000`) with nanosecond MAC hardware Rx timestamps and display
  per-frame-position and global maximum cycle-to-cycle jitter (PTP time synchronization is
  commented out by default since cycle-to-cycle jitter only depends on local MAC Rx timestamps).
- **Step 2 (Round-Trip `reference` <-> `mirror`):** Uncomment `../../scripts/ptp.sh` and `sleep 30`
  in both `ref.sh` and `mirror.sh` (so `CLOCK_TAI` is synchronized across both nodes), and switch
  `mirror.sh` from `rx_jitter.py` to the commented `mirror` invocation using `mirror.yaml` to
  measure round-trip latency and frame loss.

## Scenario Parameters

| Parameter            | Value                                                  | Notes                                                    |
| -------------------- | ------------------------------------------------------ | -------------------------------------------------------- |
| Reference Interface  | `enp170s0` (`igb`, Intel I210)                         | Override via `$1` to `ref.sh`                            |
| Mirror Interface     | `enp3s0` (`igc`, Intel I226-LM)                        | Override via `$1` to `mirror.sh` (default in `flow.sh`)  |
| Link Speed           | `100Mb/s` Full Duplex, EEE off                         | Configured in `flow.sh`                                  |
| Clock ID             | `CLOCK_TAI`                                            | Synchronized via `ptp4l` (802.1AS) + `phc2sys` in Step 2 |
| Cycle Time           | `1 ms` (`1,000,000 ns`)                                | `ApplicationBaseCycleTimeNS: 1ms`                        |
| Tx / Rx Offsets      | Tx `800 us`, Rx `500 us`                               | `ApplicationTxBaseOffsetNS` / `ApplicationRxBaseOffsetNS`|
| Traffic Class        | `Rtc` (`VID 100`, `PCP 4`, FrameID `0x8000`)           | Unsecured PROFINET RT                                    |
| Burst Shape          | `1` frame/cycle, `RtcFrameLength: 124`                 | `128 B` wire frame w/ FCS (`11.84 us` on wire @ 100 Mbps)|
| Socket Mode          | `AF_XDP`, Copy Mode (`RtcXdpZcMode: false`)            | `RtcXdpWakeupMode: true`, `RtcXdpBusyPollMode: true`     |
| XDP Program          | `xdp_kern_profinet_vid100.o`                           | Loaded from `../../build/` by `ref.sh` / `mirror.sh`     |
| Reference Queues     | `RtcRxQueue: 2`, `RtcTxQueue: 2` (`igb`)               | `mqprio hw 0`, `RtcSocketPriority: 5`                    |
| Mirror Queues        | `RtcRxQueue: 1`, `RtcTxQueue: 1` (`igc`)               | `mqprio hw 1`, `RtcSocketPriority: 5`                    |
| RT Thread Placement  | Tx/Rx `SCHED_FIFO` prio `98` on CPU `3`                | Logger thread prio `1` on CPU `2`                        |
| Log File             | `/var/log/reference_vid100.log` / `mirror_vid100.log`  | `LogLevel: Info` (`reference` stdout/stderr -> `ref.log`)|

> **Note:** Update `RtcInterface` and `RtcDestination` in `reference.yaml` and `mirror.yaml` (and
> the interface name passed to `ref.sh` / `mirror.sh`) if adapting this scenario to different hosts
> or NIC MAC addresses. Note that passing `$1` to `ref.sh` / `mirror.sh` only overrides the
> interface configured by `flow.sh` (and `rx_jitter.py` in Step 1); `reference` and `mirror` always
> read `RtcInterface` from their YAML files.

## Files

- `reference.yaml` — `reference` configuration (`igb` `enp170s0`, `Rtc` `1` x `124 B` in `AF_XDP` copy mode on CPU `3`, Queue `2`, `LogThreadCpu: 2`).
- `mirror.yaml` — `mirror` configuration for Step 2 (`igc` `enp3s0`, `Rtc` `1` x `124 B` in `AF_XDP` copy mode on CPU `3`, Queue `1`, `LogThreadCpu: 2`).
- `flow.sh` — Auto-detects `igc` vs `igb` and configures PCIe `D0` / no-ASPM (`setup_pcie_d0_no_aspm`), `100Mbps` full-duplex link, EEE off, immediate hard IRQs (`napi_defer_hard_irqs=0`, `gro_flush_timeout=0`, `rx-usecs 0` / `tx-usecs 0` by default for copy mode, with optional `$3=1` `XDP_ZC_BUSYPOLL` on `igc`), `mqprio`, idempotent Rx ntuple filters, ring sizes, and IRQ thread priorities.
- `ref.sh` — Runs `flow.sh`, waits `10 s` for link stabilization, copies `xdp_kern_*.o`, and launches `reference` in the foreground (`>ref.log 2>&1`, inside `realtime.slice` when available; `ptp.sh` is commented out for Step 1).
- `mirror.sh` — Runs `flow.sh` and immediately launches Step 1 `rx_jitter.py` matching `Rtc` (`--pcp 4 --frame-id 0x8000`; `ptp.sh` and Step 2 `mirror` launch are included commented out).
- `rx_jitter.py` — Python `AF_PACKET` `recvmsg()` + `SO_TIMESTAMPING` Rx cycle-to-cycle jitter monitor using nanosecond MAC HW Rx timestamps.

## Key Platform & Kernel Tuning (`flow.sh`)

### PCIe D0 & ASPM / L1 Substates Disabling (`setup_pcie_d0_no_aspm`)

`flow.sh` executes `setup_pcie_d0_no_aspm "${INTERFACE}"` on startup to walk the endpoint and
parent root port via sysfs and `setpci`, force PCIe power state `D0`, clear L1 PM Substates
(`L1.1`/`L1.2`), and disable `L0s`/`L1` and Clock PM in `LNKCTL`. Direct `setpci` configuration
prevents `~50-380 us` PCIe `L1`/`L1.2` wakeup latency stalls across inter-burst idle windows—even
on systems booted with `pcie_aspm=off` where Linux disables kernel ASPM control and leaves
BIOS-configured ASPM/L1SS enabled.

### Driver-Specific Queue & Priority Mapping (`flow.sh`)

`flow.sh` detects the interface driver (`igc` vs `igb`) and applies the matching queue layout (with
active `Rtc` traffic bolded):

- **Reference (`igb`, Intel I210 on `enp170s0`):**
  Mainline `igb` does not support `TC_SETUP_QDISC_MQPRIO` (`mqprio hw 1`) and places highest Tx
  hardware ring priority on **Queue 0**:
  - **Tx (`mqprio num_tc 4 map 3 3 3 3 3 2 1 0 ... queues 1@0 1@1 1@2 1@3 hw 0`):**
    `SocketPriority 7` -> TC 0 -> Q0 (`TsnHigh`); `6` -> Q1 (`TsnLow`); **`SocketPriority 5` -> TC 2 -> Tx Q2 (`RTC`)**; default -> Q3 (`RTA` / PTP / Best Effort).
  - **Rx (`RXQUEUES=(3 0 1 2 3 3 3 3 3 3)`):**
    `PCP 6` -> Q0 (`TsnHigh`); `PCP 5` -> Q1 (`TsnLow`); **`PCP 4` -> Rx Q2 (`RTC`)**; others/PTP/LLDP -> Q3.

- **Mirror (`igc`, Intel I226-LM on `enp3s0`):**
  Upstream Linux `7.x` `igc` enforces increasing queue indices per TC in `mqprio` and programs
  `IGC_TXARB` so highest strict priority (`PRIO_0`) serves **Tx Queue 3** down to `PRIO_3` on **Tx Queue 0**:
  - **Tx (`mqprio num_tc 4 map 0 0 0 0 0 1 2 3 ... queues 1@0 1@1 1@2 1@3 hw 1`):**
    `SocketPriority 7` -> TC 3 -> Q3 (`TsnHigh`); `6` -> Q2 (`TsnLow`); **`SocketPriority 5` -> TC 1 -> Tx Q1 (`RTC`)**; default -> Q0 (`RTA` / PTP / Best Effort).
  - **Rx (`RXQUEUES=(0 3 2 1 0 0 0 0 0 0)`):**
    `PCP 6` -> Q3 (`TsnHigh`); `PCP 5` -> Q2 (`TsnLow`); **`PCP 4` -> Rx Q1 (`RTC`)**; others/PTP/LLDP -> Q0.

`flow.sh` deletes any prior root qdisc and existing `ethtool -N` rules before programming filters so
re-runs are idempotent.

### NAPI Interrupt Handling, Coalescing & Cpuset Slice (`realtime.slice`)

- Because `AF_XDP` copy mode (`RtcXdpZcMode: false`) allocates `sk_buff`s on Tx and relies on timely NAPI interrupts to reclaim completion descriptors without multi-millisecond watchdog stalls, `flow.sh` defaults to `XDP_ZC_BUSYPOLL=0` (`disable_napi_deferral`: `napi_defer_hard_irqs=0`, `gro_flush_timeout=0`, and `ethtool -C rx-usecs 0 tx-usecs 0`) on both `igb` and `igc`. On `igc`, passing `$3=1` (`./flow.sh enp3s0 1000000 1`) enables `napi_defer_hard_irqs` when testing `AF_XDP` zero-copy busy polling.
- Via `../lib/igb.sh` and `../lib/igc.sh`, `flow.sh` also configures `4096` Tx/Rx ring descriptors, `rx-vlan-offload off`, `combined 4` queues, EEE off, and raises interface IRQ threads to `SCHED_FIFO` priority `85`.
- On hosts where `user.slice` restricts `AllowedCPUs` and reserves isolated cores in `realtime.slice` (e.g., `2-11` on the reference host and `1-3,7` on the mirror host), `ref.sh` (and Step 2 `mirror.sh`) automatically run via `systemd-run --quiet --scope --slice=realtime.slice`. `LogThreadCpu` is set to `2` so the logger thread runs inside `realtime.slice` on both platforms without interfering with `Rtc` on core `3`.

## Step 1 Rx Jitter Monitor (`rx_jitter.py`)

`rx_jitter.py` measures per-frame-position and global maximum cycle-to-cycle Rx jitter in Step 1
using **nanosecond MAC hardware Rx timestamps**:

- **Timestamping & Socket Capture:**
  - Opens an `AF_PACKET` `SOCK_RAW` socket with protocol `0`, configures `SO_RCVBUFFORCE` (falling back to `SO_RCVBUF`), `SO_RXQ_OVFL` drop tracking, `PACKET_AUXDATA` VLAN metadata, `SIOCGHWTSTAMP`/`SIOCSHWTSTAMP` (`HWTSTAMP_FILTER_ALL`), and `SO_TIMESTAMPING` (`SOF_TIMESTAMPING_RX_HARDWARE | SOF_TIMESTAMPING_RAW_HARDWARE`), then attaches a classic BPF filter (`SO_ATTACH_FILTER`) matching the requested VLAN / PCP / EtherType `0x8892` / FrameID (`VID 100` / `PCP 4` / `FrameID 0x8000` as invoked by `mirror.sh`) before `bind((iface, ETH_P_ALL))`.
  - Uses `SO_TIMESTAMPING` `SCM_TIMESTAMPING` raw hardware timestamps (`ts[2]`) exclusively (no `libpcap` `PACKET_MMAP` and no software timestamps).
  - Relies on MAC hardware Rx timestamps latched at frame arrival, paired with `flow.sh`'s immediate NAPI interrupt settings (`napi_defer_hard_irqs=0`, `gro_flush_timeout=0`, `rx-usecs 0`).

### `rx_jitter.py` Options

| Option             | Default     | Description                                                        |
| ------------------ | ----------- | ------------------------------------------------------------------ |
| `-i, --interface`  | `enp3s0`    | Rx network interface                                               |
| `-n, --num-frames` | `1`         | Expected frames per burst (`Pos 0..N-1`)                           |
| `-c, --cycle-ns`   | `1000000`   | Expected cycle time in nanoseconds                                 |
| `--vid`            | `100`       | Expected VLAN ID                                                   |
| `--pcp`            | `6`         | Expected VLAN PCP (`mirror.sh` passes `--pcp 4` for `Rtc`)         |
| `--frame-id`       | `0x0100`    | Expected PROFINET FrameID (`mirror.sh` passes `0x8000` for `Rtc`)  |
| `--interval`       | `1.0`       | Display refresh interval in seconds                                |

## Running the Scenario

### Prerequisites

- Both hosts connected (`enp3s0` <-> `enp170s0`, optionally via an inline ProfiShark TAP) and running a `PREEMPT_RT` kernel.
- Built `reference`, `mirror`, and `xdp_kern_profinet_vid100.o` in `../../build/` (pass `PKG_CONFIG_PATH=/usr/local/lib/pkgconfig` to `cmake` if `libxdp` is installed under `/usr/local`).
- `ethtool`, `iproute2` (`tc`), `pciutils` (`setpci`), `bc`, and `python3` installed on both nodes.
- For **Step 2** (round-trip `CLOCK_TAI` synchronization): `linuxptp` (`ptp4l`, `phc2sys`, `pmc`, `phc_ctl`) in `PATH` and `/etc/gPTP.cfg` installed on both nodes. If an inline TAP (e.g., ProfiShark) adds `> 800 ns` P2P path delay, verify `ptp4l` `delay` and raise `neighborPropDelayThresh` in `/etc/gPTP.cfg` if `ptp4l` does not enter `asCapable`.

### Step 1 Execution

1. On the mirror (`i226`, `enp3s0`) machine first:

   ```bash
   cd tests/tglhi210
   sudo ./mirror.sh enp3s0
   ```

2. On the reference (`i210`, `enp170s0`) machine second (runs `reference` in the foreground after a `10 s` link-settle sleep; use `Ctrl+C` or stop the process to finish):

   ```bash
   cd tests/tglhi210
   sudo ./ref.sh enp170s0
   ```

3. Monitor:
   - Live cycle-to-cycle Rx jitter statistics printed by `rx_jitter.py` on the mirror console.
   - `ref.log` and `/var/log/reference_vid100.log` on the reference machine.

### Step 2 Execution

1. Stop Step 1 `rx_jitter.py` and `reference`.
2. Uncomment `../../scripts/ptp.sh "${INTERFACE}"` and `sleep 30` in both `mirror.sh` and `ref.sh` so `CLOCK_TAI` is synchronized between both endpoints.
3. In `mirror.sh`, comment out the `rx_jitter.py` line and uncomment the Step 2 `mirror` block.
4. Start `sudo ./mirror.sh enp3s0` on the mirror host first, then `sudo ./ref.sh enp170s0` on the reference host, and inspect `/var/log/reference_vid100.log` and `/var/log/mirror_vid100.log`.
