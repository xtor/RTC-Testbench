#!/usr/bin/env python3
#
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Capture incoming TsnHigh PROFINET frames via AF_PACKET recvmsg() with
# SO_TIMESTAMPING MAC hardware Rx timestamps (nanosecond precision) and report
# per-frame and global maximum cycle-to-cycle Rx jitter.
#

import argparse
import ctypes
import fcntl
import os
import select
import shutil
import signal
import socket
import struct
import sys
import time

ETH_P_ALL = 0x0003
ETH_P_8021Q = 0x8100
ETH_P_PROFINET_RT = 0x8892
TSN_HIGH_FRAMEID = 0x0100

SOL_PACKET = getattr(socket, "SOL_PACKET", 263)
PACKET_AUXDATA = 8
PACKET_OUTGOING = 4
TP_STATUS_VLAN_VALID = 1 << 4

SO_ATTACH_FILTER = getattr(socket, "SO_ATTACH_FILTER", 26)
SO_RCVBUFFORCE = getattr(socket, "SO_RCVBUFFORCE", 33)
SO_RXQ_OVFL = getattr(socket, "SO_RXQ_OVFL", 40)
SO_TIMESTAMPING_OLD = 37
SO_TIMESTAMPING_NEW = 65
SOF_TIMESTAMPING_RX_HARDWARE = 1 << 2
SOF_TIMESTAMPING_RAW_HARDWARE = 1 << 6

SIOCSHWTSTAMP = 0x89B0
SIOCGHWTSTAMP = 0x89B1
HWTSTAMP_FILTER_NONE = 0
HWTSTAMP_FILTER_ALL = 1

# Unsecured PROFINET RT header: FrameId(u16), CycleHigh(u16), FramePos(u16), CycleLow(u32)
RT_HEADER_STRUCT = struct.Struct(">HHHI")
VLAN_TCI_PROTO_STRUCT = struct.Struct(">HH")
AUXDATA_STRUCT = struct.Struct("=IIIHHHH")
SCM_TSTAMP_STRUCT = struct.Struct("qqqqqq")
OVFL_STRUCT = struct.Struct("=I")
HWTSTAMP_CFG_STRUCT = struct.Struct("=iii")


class SockFilter(ctypes.Structure):
    _fields_ = [
        ("code", ctypes.c_uint16),
        ("jt", ctypes.c_uint8),
        ("jf", ctypes.c_uint8),
        ("k", ctypes.c_uint32),
    ]


class SockFprog(ctypes.Structure):
    _fields_ = [
        ("len", ctypes.c_uint16),
        ("filter", ctypes.POINTER(SockFilter)),
    ]


class IfreqData(ctypes.Structure):
    _fields_ = [
        ("ifr_name", ctypes.c_char * 16),
        ("ifr_data", ctypes.c_void_p),
    ]


def attach_profinet_bpf(sock, vid, pcp, frame_id):
    expected_tci = ((pcp & 0x7) << 13) | (vid & 0x0FFF)
    insns = (SockFilter * 21)(
        SockFilter(0x20, 0, 0, 0xFFFFF004),  # ld pkt_type
        SockFilter(0x15, 18, 0, PACKET_OUTGOING),  # jeq #4 -> drop
        SockFilter(0x28, 0, 0, 12),  # ldh [12] (ethertype)
        SockFilter(0x15, 0, 7, ETH_P_PROFINET_RT),  # jeq #0x8892 -> 4, else -> 11
        SockFilter(0x20, 0, 0, 0xFFFFF030),  # ld vlan_tag_present
        SockFilter(0x15, 0, 14, 1),  # jeq #1 -> 6, else -> drop
        SockFilter(0x20, 0, 0, 0xFFFFF02C),  # ld vlan_tci
        SockFilter(0x54, 0, 0, 0xEFFF),  # and #0xefff (ignore DEI)
        SockFilter(0x15, 0, 11, expected_tci),  # jeq #tci -> 9, else -> drop
        SockFilter(0x28, 0, 0, 14),  # ldh [14] (FrameID)
        SockFilter(0x15, 8, 9, frame_id),  # jeq #fid -> accept, else -> drop
        SockFilter(0x15, 0, 8, ETH_P_8021Q),  # jeq #0x8100 -> 12, else -> drop
        SockFilter(0x28, 0, 0, 14),  # ldh [14] (inline TCI)
        SockFilter(0x54, 0, 0, 0xEFFF),  # and #0xefff
        SockFilter(0x15, 0, 5, expected_tci),  # jeq #tci -> 15, else -> drop
        SockFilter(0x28, 0, 0, 16),  # ldh [16] (inner ethertype)
        SockFilter(0x15, 0, 3, ETH_P_PROFINET_RT),  # jeq #0x8892 -> 17, else -> drop
        SockFilter(0x28, 0, 0, 18),  # ldh [18] (FrameID)
        SockFilter(0x15, 0, 1, frame_id),  # jeq #fid -> accept, else -> drop
        SockFilter(0x06, 0, 0, 0xFFFFFFFF),  # ret #-1 (accept)
        SockFilter(0x06, 0, 0, 0x00000000),  # ret #0 (drop)
    )
    fprog = SockFprog(len(insns), insns)
    sock.setsockopt(socket.SOL_SOCKET, SO_ATTACH_FILTER, bytes(fprog))


def ensure_nic_rx_hwtstamp(sock, iface):
    cfg = ctypes.create_string_buffer(HWTSTAMP_CFG_STRUCT.size)
    ifr = IfreqData()
    ifr.ifr_name = iface.encode()[:15]
    ifr.ifr_data = ctypes.addressof(cfg)
    try:
        fcntl.ioctl(sock.fileno(), SIOCGHWTSTAMP, ifr)
        flags, tx_type, rx_filter = HWTSTAMP_CFG_STRUCT.unpack(cfg.raw)
    except OSError:
        flags, tx_type, rx_filter = 0, 0, HWTSTAMP_FILTER_NONE

    if rx_filter == HWTSTAMP_FILTER_NONE:
        cfg.raw = HWTSTAMP_CFG_STRUCT.pack(flags, tx_type, HWTSTAMP_FILTER_ALL)
        fcntl.ioctl(sock.fileno(), SIOCSHWTSTAMP, ifr)


class JitterTracker:
    def __init__(self, num_frames, cycle_ns):
        self.num_frames = num_frames
        self.cycle_ns = cycle_ns
        self.prev_burst = [None] * num_frames
        self.prev_ts = [0] * num_frames
        self.samples = [0] * num_frames
        self.missed = [0] * num_frames
        self.ooo = [0] * num_frames
        self.min_dt = [None] * num_frames
        self.max_dt = [None] * num_frames
        self.max_jitter = [None] * num_frames

        self.total_frames = 0
        self.total_samples = 0
        self.total_missed = 0
        self.total_ooo = 0
        self.unexpected_pos = 0
        self.missing_hw = 0
        self.global_max_jitter = None
        self.global_max_jitter_pos = None
        self.global_min_dt = None
        self.global_max_dt = None

    def record(self, burst_id, pos, ts_ns):
        self.total_frames += 1
        if pos >= self.num_frames:
            self.unexpected_pos += 1
            return

        pb = self.prev_burst[pos]
        if pb is not None:
            db = burst_id - pb
            if db == 1:
                dt = ts_ns - self.prev_ts[pos]
                jit = abs(dt - self.cycle_ns)
                self.samples[pos] += 1
                self.total_samples += 1

                if self.min_dt[pos] is None or dt < self.min_dt[pos]:
                    self.min_dt[pos] = dt
                if self.max_dt[pos] is None or dt > self.max_dt[pos]:
                    self.max_dt[pos] = dt
                if self.max_jitter[pos] is None or jit > self.max_jitter[pos]:
                    self.max_jitter[pos] = jit

                if self.global_min_dt is None or dt < self.global_min_dt:
                    self.global_min_dt = dt
                if self.global_max_dt is None or dt > self.global_max_dt:
                    self.global_max_dt = dt
                if self.global_max_jitter is None or jit > self.global_max_jitter:
                    self.global_max_jitter = jit
                    self.global_max_jitter_pos = pos
            elif db > 1:
                gap = db - 1
                self.missed[pos] += gap
                self.total_missed += gap
            else:
                self.ooo[pos] += 1
                self.total_ooo += 1
                # Ignore transient out-of-order packets, reset only on sender restart
                if not (burst_id < 16 and pb > 100):
                    return

        self.prev_burst[pos] = burst_id
        self.prev_ts[pos] = ts_ns


def fmt_ns(val):
    return "-" if val is None else f"{val}"


def render_report(tracker, meta, sock_stats, elapsed, force_single_col=False):
    lines = []
    gmj = tracker.global_max_jitter
    gmj_str = (
        f"{gmj} ns ({gmj / 1000.0:.3f} us) @ frame {tracker.global_max_jitter_pos}"
        if gmj is not None
        else "-"
    )
    spread = (
        tracker.global_max_dt - tracker.global_min_dt
        if tracker.global_min_dt is not None
        else None
    )
    spread_str = (
        f"{spread} ns ({spread / 1000.0:.3f} us)" if spread is not None else "-"
    )

    lines.append(
        f"TsnHigh Rx Jitter Monitor | iface={meta['iface']} vid={meta['vid']} "
        f"pcp={meta['pcp']} frame_id=0x{meta['frame_id']:04x} "
        f"cycle={tracker.cycle_ns} ns | AF_PACKET recvmsg tstamp=mac_hw_raw (nano)"
    )
    lines.append(
        f"Elapsed: {elapsed:.1f}s | Frames: {tracker.total_frames} | "
        f"Valid Pairs: {tracker.total_samples} | Missed: {tracker.total_missed} | "
        f"OoO: {tracker.total_ooo} | BadPos: {tracker.unexpected_pos} | "
        f"MissingHW: {tracker.missing_hw} | "
        f"sock recv/drop: {sock_stats['recv']}/{sock_stats['drop']}"
    )
    lines.append(
        f"GLOBAL Max Cycle-to-Cycle Jitter |dt - T|: {gmj_str} | "
        f"dt min..max: {fmt_ns(tracker.global_min_dt)}..{fmt_ns(tracker.global_max_dt)} ns "
        f"(spread {spread_str})"
    )
    lines.append("")

    term_cols, term_lines = shutil.get_terminal_size((120, 40))
    use_two_col = (
        not force_single_col
        and tracker.num_frames == 64
        and term_lines < 74
        and term_cols >= 122
    )

    hdr_fmt = "{:>3} {:>8} {:>5} {:>10} {:>10} {:>11}"
    hdr = hdr_fmt.format(
        "Pos", "Samples", "Miss", "Min_dt_ns", "Max_dt_ns", "MaxJit_ns"
    )
    if use_two_col:
        half = tracker.num_frames // 2
        lines.append(f"{hdr}  |  {hdr}")
        lines.append("-" * len(hdr) + "--+--" + "-" * len(hdr))
        for i in range(half):
            left = hdr_fmt.format(
                i,
                tracker.samples[i],
                tracker.missed[i],
                fmt_ns(tracker.min_dt[i]),
                fmt_ns(tracker.max_dt[i]),
                fmt_ns(tracker.max_jitter[i]),
            )
            j = i + half
            right = hdr_fmt.format(
                j,
                tracker.samples[j],
                tracker.missed[j],
                fmt_ns(tracker.min_dt[j]),
                fmt_ns(tracker.max_dt[j]),
                fmt_ns(tracker.max_jitter[j]),
            )
            lines.append(f"{left}  |  {right}")
    else:
        lines.append(hdr)
        lines.append("-" * len(hdr))
        for i in range(tracker.num_frames):
            lines.append(
                hdr_fmt.format(
                    i,
                    tracker.samples[i],
                    tracker.missed[i],
                    fmt_ns(tracker.min_dt[i]),
                    fmt_ns(tracker.max_dt[i]),
                    fmt_ns(tracker.max_jitter[i]),
                )
            )
    return "\n".join(lines)


def write_screen(text, is_tty):
    try:
        if is_tty:
            sys.stdout.write("\033[H\033[J" + text + "\n")
        else:
            sys.stdout.write(text + "\n\n")
        sys.stdout.flush()
        return True
    except BrokenPipeError:
        try:
            sys.stdout = open(os.devnull, "w")
        except OSError:
            pass
        return False


def write_summary(text, is_tty):
    try:
        if is_tty:
            sys.stdout.write("\033[H\033[J")
        sys.stdout.write("\n=== Final Summary ===\n" + text + "\n")
        sys.stdout.flush()
    except BrokenPipeError:
        try:
            sys.stdout = open(os.devnull, "w")
        except OSError:
            pass


def parse_args():
    parser = argparse.ArgumentParser(
        description=(
            "Measure per-frame and global cycle-to-cycle Rx jitter using "
            "AF_PACKET recvmsg() and SO_TIMESTAMPING MAC HW timestamps."
        )
    )
    parser.add_argument(
        "-i", "--interface", default="enp1s0", help="Rx network interface"
    )
    parser.add_argument(
        "-n", "--num-frames", type=int, default=64, help="Frames per burst"
    )
    parser.add_argument(
        "-c",
        "--cycle-ns",
        type=int,
        default=1_000_000,
        help="Expected cycle time in ns",
    )
    parser.add_argument("--vid", type=int, default=100, help="Expected VLAN ID")
    parser.add_argument("--pcp", type=int, default=6, help="Expected VLAN PCP")
    parser.add_argument(
        "--frame-id",
        type=lambda x: int(x, 0),
        default=TSN_HIGH_FRAMEID,
        help="Expected PROFINET FrameID (e.g. 0x0100)",
    )
    parser.add_argument(
        "--buffer-mb",
        type=int,
        default=16,
        help="Kernel socket receive buffer size in MiB",
    )
    parser.add_argument(
        "--interval", type=float, default=1.0, help="Screen refresh interval in seconds"
    )
    parser.add_argument(
        "--duration",
        type=float,
        default=0.0,
        help="Optional capture duration in seconds",
    )
    parser.add_argument("--cpu", type=int, default=None, help="Optional CPU affinity")
    parser.add_argument(
        "--no-clear", action="store_true", help="Do not clear screen between refreshes"
    )
    return parser.parse_args()


def main():
    args = parse_args()
    if args.cpu is not None:
        os.sched_setaffinity(0, {args.cpu})

    stop = False

    def on_signal(_signum, _frame):
        nonlocal stop
        stop = True

    signal.signal(signal.SIGINT, on_signal)
    signal.signal(signal.SIGTERM, on_signal)

    sock = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, 0)
    tracker = JitterTracker(args.num_frames, args.cycle_ns)
    sock_stats = {"recv": 0, "drop": 0}
    meta = {
        "iface": args.interface,
        "vid": args.vid,
        "pcp": args.pcp,
        "frame_id": args.frame_id,
    }
    is_tty = sys.stdout.isatty() and not args.no_clear
    t_start = time.monotonic()

    try:
        try:
            sock.setsockopt(
                socket.SOL_SOCKET, SO_RCVBUFFORCE, args.buffer_mb * 1024 * 1024
            )
        except OSError:
            sock.setsockopt(
                socket.SOL_SOCKET, socket.SO_RCVBUF, args.buffer_mb * 1024 * 1024
            )

        sock.setsockopt(socket.SOL_SOCKET, SO_RXQ_OVFL, 1)
        sock.setsockopt(SOL_PACKET, PACKET_AUXDATA, 1)
        ensure_nic_rx_hwtstamp(sock, args.interface)

        ts_flags = SOF_TIMESTAMPING_RX_HARDWARE | SOF_TIMESTAMPING_RAW_HARDWARE
        sock.setsockopt(socket.SOL_SOCKET, SO_TIMESTAMPING_OLD, ts_flags)
        attach_profinet_bpf(sock, args.vid, args.pcp, args.frame_id)
        sock.setblocking(False)
        sock.bind((args.interface, ETH_P_ALL))

        poller = select.poll()
        poller.register(sock.fileno(), select.POLLIN)

        unpack_vlan = VLAN_TCI_PROTO_STRUCT.unpack_from
        unpack_rt = RT_HEADER_STRUCT.unpack_from
        unpack_aux = AUXDATA_STRUCT.unpack_from
        unpack_ts = SCM_TSTAMP_STRUCT.unpack_from
        unpack_ovfl = OVFL_STRUCT.unpack_from
        expected_vid = args.vid
        expected_pcp = args.pcp
        expected_fid = args.frame_id

        t_start = time.monotonic()
        t_next_print = t_start + args.interval
        queue_empty = True
        warned_missing_hw = False

        while not stop:
            if queue_empty:
                poller.poll(50)
                if stop:
                    break

            queue_empty = False
            for _ in range(1024):
                if stop:
                    break
                try:
                    data, ancdata, _flags, addr = sock.recvmsg(128, 1024)
                except BlockingIOError:
                    queue_empty = True
                    break

                if len(addr) >= 3 and addr[2] == PACKET_OUTGOING:
                    continue

                dlen = len(data)
                if dlen < 24:
                    continue

                sock_stats["recv"] += 1
                vlan_ok = False
                rt_offset = -1
                hw_ns = None

                ethertype = int.from_bytes(data[12:14], "big")
                if ethertype == ETH_P_8021Q and dlen >= 28:
                    tci, inner_proto = unpack_vlan(data, 14)
                    if inner_proto == ETH_P_PROFINET_RT:
                        vlan_ok = (tci & 0x0FFF) == expected_vid and (
                            (tci >> 13) & 0x7
                        ) == expected_pcp
                        rt_offset = 18
                elif ethertype == ETH_P_PROFINET_RT:
                    rt_offset = 14

                for lvl, typ, val in ancdata:
                    if lvl == SOL_PACKET and typ == PACKET_AUXDATA and len(val) >= 20:
                        tp_status, _, _, _, _, tci, _ = unpack_aux(val, 0)
                        if (tp_status & TP_STATUS_VLAN_VALID) and rt_offset == 14:
                            vlan_ok = (tci & 0x0FFF) == expected_vid and (
                                (tci >> 13) & 0x7
                            ) == expected_pcp
                    elif (
                        lvl == socket.SOL_SOCKET
                        and typ in (SO_TIMESTAMPING_OLD, SO_TIMESTAMPING_NEW)
                        and len(val) >= 48
                    ):
                        _, _, _, _, hw_sec, hw_nsec = unpack_ts(val, 0)
                        if hw_sec or hw_nsec:
                            hw_ns = hw_sec * 1_000_000_000 + hw_nsec
                    elif (
                        lvl == socket.SOL_SOCKET
                        and typ == SO_RXQ_OVFL
                        and len(val) >= 4
                    ):
                        sock_stats["drop"] = unpack_ovfl(val, 0)[0]

                if rt_offset < 0 or not vlan_ok or dlen < rt_offset + 10:
                    continue

                fid, cycle_high, frame_pos, cycle_low = unpack_rt(data, rt_offset)
                if fid != expected_fid:
                    continue

                if hw_ns is None:
                    tracker.missing_hw += 1
                    if not warned_missing_hw:
                        print(
                            "Warning: received matching frame without MAC HW Rx timestamp",
                            file=sys.stderr,
                        )
                        warned_missing_hw = True
                    continue

                burst_id = (cycle_high << 32) | cycle_low
                tracker.record(burst_id, frame_pos, hw_ns)

            now = time.monotonic()
            if args.duration > 0.0 and (now - t_start) >= args.duration:
                break
            if now >= t_next_print:
                out = render_report(tracker, meta, sock_stats, now - t_start)
                if not write_screen(out, is_tty):
                    break
                t_next_print = now + args.interval
    finally:
        elapsed = time.monotonic() - t_start
        final_out = render_report(
            tracker, meta, sock_stats, elapsed, force_single_col=True
        )
        write_summary(final_out, is_tty)
        sock.close()


if __name__ == "__main__":
    main()
