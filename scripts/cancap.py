#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Capture a host CAN interface in `candump -ta -x` text format, with MONOTONIC timestamps.

  cancap.py IFACE          print every frame on IFACE until killed
  cancap.py --now          print the current CLOCK_MONOTONIC time (same scale as the captures)

Why not candump: candump prints the kernel's receive timestamp on the wall clock
(CLOCK_REALTIME). On a WSL2 host the wall clock is stepped by time sync, at times by
2-3 s backwards in the middle of a test, which corrupts any interval measured across the
step. This tool keeps the kernel's precise receive timestamp (SO_TIMESTAMPNS) but maps it
onto CLOCK_MONOTONIC with the wall-to-monotonic offset read at receive time, so intervals
stay correct across clock steps. Output lines look like candump's, so any candump reader works.
"""
import socket
import struct
import sys
import time

SO_TIMESTAMPNS = 35
CAN_RAW_FD_FRAMES = 5
SOL_CAN_RAW = 101


def main(argv):
    if len(argv) == 2 and argv[1] == "--now":
        print(f"{time.clock_gettime(time.CLOCK_MONOTONIC):.6f}")
        return 0
    if len(argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    iface = argv[1]
    s = socket.socket(socket.AF_CAN, socket.SOCK_RAW, socket.CAN_RAW)
    s.setsockopt(SOL_CAN_RAW, CAN_RAW_FD_FRAMES, 1)
    s.setsockopt(socket.SOL_SOCKET, SO_TIMESTAMPNS, 1)
    s.bind((iface,))
    out = sys.stdout
    while True:
        data, anc, _flags, _addr = s.recvmsg(72, socket.CMSG_SPACE(16))
        wall = time.clock_gettime(time.CLOCK_REALTIME)
        mono = time.clock_gettime(time.CLOCK_MONOTONIC)
        ts = mono                                   # fallback: user-space receive time
        for level, typ, val in anc:
            if level == socket.SOL_SOCKET and typ == SO_TIMESTAMPNS and len(val) >= 16:
                sec, nsec = struct.unpack("qq", val[:16])
                ts = sec + nsec / 1e9 + (mono - wall)   # kernel stamp on the monotonic scale
        can_id, length = struct.unpack("=IB", data[:5])
        payload = data[8:8 + length]
        eff = can_id & 0x80000000
        cid = can_id & (0x1FFFFFFF if eff else 0x7FF)
        idtxt = f"{cid:08X}" if eff else f"{cid:03X}"
        lentxt = f"[{length:02d}]" if len(data) == 72 else f"[{length}]"
        out.write(f" ({ts:.6f})  {iface}  {idtxt}   {lentxt}  {' '.join(f'{b:02X}' for b in payload)}\n")
        out.flush()


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except KeyboardInterrupt:
        sys.exit(0)
