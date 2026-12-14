#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Live view of the shared virtual CAN bus in a web page (Python standard library only).

  busview.py IFACE [--port 8088] [--save FILE]     watch a host CAN interface live (e.g. vcbus0)
  busview.py --replay FILE [--speed X] [--port N]  replay a capture (cancap.py / candump -ta -x text)
                                                    at its recorded pace, X times faster; loops

Open http://127.0.0.1:8088/ . The page shows, from the bus alone (nothing is asked of a guest):
  - every CANopen node seen: NMT state from its heartbeat, heartbeat count and period, and LOST
    when no heartbeat came for 3 periods (at least 300 ms);
  - a 10-second heartbeat timeline per node, so a crash and restart shows as a gap and a boot-up
    (no time is printed for the gap or for events: this is a picture of the bus, not a benchmark);
  - events: boot-ups, NMT commands, EMCY messages decoded (code, register, error bit), node lost
    and back, state changes;
  - a sequence-numbered stream (vcantool flood, 64-bit little-endian counter in bytes 0-7, id
    --seq-id, default 200): frames, frames/s, lost, duplicate and out-of-order counts;
  - total frames and frames/s on the bus.
It runs on the host, like scripts/cancap.py, so it is the same neutral observer the CI checks use.
The page uses the Inter and JetBrains Mono fonts from scripts/fonts (SIL OFL 1.1, see fonts/OFL.txt).
Timestamps are on the monotonic clock (see cancap.py). The page binds to 127.0.0.1 only.
"""
import argparse
import collections
import http.server
import hashlib
import json
import math
import os
import pathlib
import socket
import socketserver
import statistics
import struct
import sys
import threading
import time

SO_TIMESTAMPNS = 35
CAN_RAW_FD_FRAMES = 5
SOL_CAN_RAW = 101
BEATS = 80                          # heartbeats per node on the timeline (by count, not time)
FONTS = pathlib.Path(__file__).resolve().parent / "fonts"   # OFL fonts for the page, see fonts/OFL.txt
STATES = {0x00: "Boot-up", 0x04: "Stopped", 0x05: "Operational", 0x7F: "Pre-operational"}
NMT = {0x01: "Start", 0x02: "Stop", 0x80: "Enter pre-operational", 0x81: "Reset node", 0x82: "Reset communication"}
EMCY = {0x0000: "Error cleared", 0x8110: "CAN overrun", 0x8120: "CAN error passive",
        0x8130: "Heartbeat or life guard error", 0x8140: "Recovered from bus-off", 0x8150: "CAN-ID collision",
        0x1000: "Generic error", 0x5000: "Device hardware error", 0x6100: "Internal software error"}
# CANopenNode error-status bits (CO_Emergency.h) that the tester and ECU in this repo can raise
EMCY_BIT = {0x12: "CAN TX bus-off", 0x13: "CAN RX buffer overflow", 0x14: "CAN TX overflow",
            0x15: "TPDO outside SYNC window", 0x1B: "Heartbeat consumer timeout",
            0x1C: "Heartbeat consumer: remote reset", 0x2F: "Non-volatile memory: no stored parameters"}
# Default labels for the virtio-can vehicle setup (scripts/ci-vehicle.sh, scripts/vehicle-demo.sh)
NODES = {4: {"title": "QNX ECU", "sub": "CANopenNode on the QNX 8.0 VM"},
         1: {"title": "Linux Tester", "sub": "CANopenNode on the Linux VM"}}
VMS = [{"key": "qnx", "title": "QNX 8.0 VM", "tag": "io-sock", "rows": [
            {"node": 4},
            {"stream": True, "label": "vcantool flood", "sub": "Sequence-numbered stream"},
            {"label": "devs-can-virtio.so", "sub": "Our VIRTIO CAN driver", "value": "can0"}]},
       {"key": "linux", "title": "Linux 7.3.8 VM", "tag": "SocketCAN", "rows": [
            {"node": 1},
            {"label": "cocomm", "sub": "Sends the tester's SDO and NMT commands", "value": "CiA 309"},
            {"label": "virtio_can", "sub": "Stock Linux kernel driver", "value": "can0"}]}]


class Bus:
    """State of the bus as seen from the frames alone. All times are capture times (seconds)."""

    def __init__(self, seq_id, names):
        self.lock = threading.Lock()
        self.seq_id, self.names = seq_id, names
        self.now = 0.0
        self.total = 0
        self.emcy = 0
        self.nmt = 0
        self.loss_ev = None                          # last stream-loss event, to merge bursts into one
        self.recent = collections.deque()            # frame times in the last second
        self.nodes = {}                              # id -> dict
        self.events = collections.deque(maxlen=40)
        self.seq = {"frames": 0, "lost": 0, "dup": 0, "reorder": 0, "next": None, "behind": 0,
                    "recent": collections.deque()}
        self.sdo = 0
        self.sync = 0

    def event(self, t, kind, label, who, cid, text, detail=""):
        e = {"t": t, "kind": kind, "label": label, "who": who, "id": f"0x{cid:03X}", "text": text, "detail": detail}
        self.events.appendleft(e)
        return e

    def name(self, n):
        return self.names.get(n, {}).get("title", f"Node {n}")

    def frame(self, t, cid, data, std=True):
        """One data frame. std=False (29-bit id) frames are counted but not decoded as CANopen."""
        with self.lock:
            self.now = max(self.now, t)
            self.total += 1
            self.recent.append(t)
            if not std:
                return
            if cid == 0x000 and len(data) == 2:
                tgt = "All nodes" if data[1] == 0 else self.name(data[1])
                self.nmt += 1
                self.event(t, "nmt", "NMT", "NMT command", cid, f"{NMT.get(data[0], f'Command {data[0]:02X}')} \u2192 {tgt}",
                           f"Command {data[0]:02X} to node {data[1]}")
            elif cid == 0x080:
                self.sync += 1
            elif 0x081 <= cid <= 0x0FF and len(data) == 8:
                n, code, reg, bit = cid - 0x80, data[0] | data[1] << 8, data[2], data[3]
                what = EMCY.get(code, f"Error code {code:04X}")
                why = EMCY_BIT.get(bit, "")
                if code:
                    self.emcy += 1
                self.event(t, "ok" if code == 0 else "emcy", "Cleared" if code == 0 else "EMCY", self.name(n), cid,
                           what + (f": {why}" if why and code else ""),
                           f"Code {code:04X} \u00b7 Register {reg:02X} \u00b7 Bit {bit:02X}")
            elif 0x701 <= cid <= 0x77F and len(data) == 1:
                self.heartbeat(t, cid - 0x700, data[0])
            elif 0x581 <= cid <= 0x67F:
                self.sdo += 1
            if cid == self.seq_id and len(data) >= 8:
                self.sequence(t, int.from_bytes(bytes(data[:8]), "little"))

    def heartbeat(self, t, n, s):
        nd = self.nodes.get(n)
        if nd is None:
            nd = self.nodes[n] = {"state": None, "last": None, "count": 0, "gaps": collections.deque(maxlen=20),
                                  "lost": False, "boots": 0, "hist": collections.deque(maxlen=BEATS + 1)}
        if nd["lost"]:
            nd["lost"] = False
            self.event(t, "ok", "Back", self.name(n), 0x700 + n, "Heartbeat back", "Heartbeats arriving again")
        if nd["last"] is not None and s != 0x00 and nd["state"] != 0x00:
            nd["gaps"].append(t - nd["last"])
        if s == 0x00:
            nd["boots"] += 1
            self.event(t, "boot", "Boot-up", self.name(n), 0x700 + n, "Boot-up", "Heartbeat state 00: the node started")
        elif nd["state"] is not None and s != nd["state"] and nd["state"] != 0x00:
            self.event(t, "state", "State", self.name(n), 0x700 + n,
                       f"{STATES.get(nd['state'], 'Unknown')} \u2192 {STATES.get(s, 'Unknown')}", f"Heartbeat state {s:02X}")
        elif nd["state"] == 0x00:
            self.event(t, "state", "State", self.name(n), 0x700 + n, STATES.get(s, "Unknown"),
                       f"First heartbeat after boot-up: state {s:02X}")
        nd.update(state=s, last=t, count=nd["count"] + 1)
        nd["hist"].append((t, s))

    def lane(self, nd):
        """The last BEATS heartbeat states, oldest first, with -1 where heartbeats stopped for 3+ periods.
        Gaps are markers, not widths: the timeline carries no times."""
        p, out, prev = max(3 * (self.period(nd) or 0.1), 0.3), [], None
        for t, s in nd["hist"]:
            if prev is not None and t - prev > p:
                out.append(-1)
            out.append(s)
            prev = t
        if nd["lost"]:
            out.append(-1)
        return out[-BEATS:]

    def sequence(self, t, v):
        q = self.seq
        q["frames"] += 1
        q["recent"].append(t)
        if q["next"] is None or v == 0:                 # first frame, or the sender restarted at 0
            q["next"], q["behind"] = v + 1, 0
            return
        if v == q["next"]:
            q["next"], q["behind"] = v + 1, 0
        elif v > q["next"]:
            k = min(v - q["next"], 1 << 32)             # a garbage counter must not make a 2^64 count
            q["lost"] += k
            e = self.loss_ev
            if e is not None and t - e["t"] < 1.0 and self.events and e in self.events:
                e["n"] += k                             # merge a burst into one event, so the log keeps its story
                e["text"] = f"{e['n']} stream frame{'s' if e['n'] != 1 else ''} lost"
                e["detail"] += f", {q['next']} to {v - 1}"
            else:
                self.loss_ev = self.event(t, "lost", "Lost", f"Stream {self.seq_id:03X}", self.seq_id,
                                          f"{k} stream frame{'s' if k != 1 else ''} lost", f"Missing {q['next']} to {v - 1}")
                self.loss_ev["n"] = k
            q["next"], q["behind"] = v + 1, 0
        elif v == q["next"] - 1:
            q["dup"] += 1
        else:
            q["reorder"] += 1
            q["behind"] += 1
            if q["behind"] >= 3:                        # the sender restarted lower: follow it
                q["next"], q["behind"] = v + 1, 0

    def period(self, nd):
        return statistics.median(nd["gaps"]) if nd["gaps"] else None

    def tick(self, now):
        """Advance the clock with no frame (liveness), then return a snapshot for the page."""
        with self.lock:
            self.now = max(self.now, now)
            t = self.now
            for n, nd in self.nodes.items():
                p = self.period(nd) or 0.1
                if not nd["lost"] and nd["last"] is not None and t - nd["last"] > max(3 * p, 0.3):
                    nd["lost"] = True
                    self.event(nd["last"] + max(3 * p, 0.3), "lost", "Lost", self.name(n), 0x700 + n, "Lost",
                               "No heartbeat for 3 periods")
            for dq in (self.recent, self.seq["recent"]):
                while dq and dq[0] < t - 1:
                    dq.popleft()
            q = self.seq
            return {
                "total": self.total, "fps": len(self.recent), "sdo": self.sdo, "sync": self.sync,
                "emcy": self.emcy, "nmt": self.nmt,
                "nodes": [{"id": n, "name": self.name(n), "sub": self.names.get(n, {}).get("sub", "CANopen node"),
                           "cid": f"0x{0x700 + n:03X}", "state": STATES.get(nd["state"], "Unknown"),
                           "code": nd["state"], "lost": nd["lost"], "count": nd["count"], "boots": nd["boots"],
                           "period_ms": round(self.period(nd) * 1000, 1) if self.period(nd) else None}
                          for n, nd in sorted(self.nodes.items())],
                "lanes": {str(n): self.lane(nd) for n, nd in self.nodes.items()},
                "events": [{k: e[k] for k in ("kind", "label", "who", "id", "text", "detail")}
                           for e in sorted(self.events, key=lambda e: -e["t"])],
                "seq": {"id": f"{self.seq_id:03X}", "frames": q["frames"], "fps": len(q["recent"]),
                        "lost": q["lost"], "dup": q["dup"], "reorder": q["reorder"]},
            }


def parse_line(line):
    """(t, id, data, std, iface) from one candump -ta -x / cancap.py line, or None. std: 11-bit id."""
    line = line.strip()
    if not line.startswith("("):
        return None
    try:
        ts, rest = line[1:].split(")", 1)
        p = rest.split()
        i = next(k for k, x in enumerate(p) if x.startswith("["))
        n = int(p[i].strip("[]"))
        t = float(ts)
        if not math.isfinite(t):
            return None
        return (t, int(p[i - 1], 16), bytes(int(b, 16) for b in p[i + 1:i + 1 + n]), len(p[i - 1]) <= 3,
                p[0] if i >= 2 else "")
    except (ValueError, StopIteration, IndexError):
        return None


def open_can(iface):
    s = socket.socket(socket.AF_CAN, socket.SOCK_RAW, socket.CAN_RAW)
    s.setsockopt(SOL_CAN_RAW, CAN_RAW_FD_FRAMES, 1)
    s.setsockopt(socket.SOL_SOCKET, SO_TIMESTAMPNS, 1)
    s.bind((iface,))
    return s


def guarded(fn, *args):
    """Thread body: if reading the bus fails, stop the whole program instead of showing a frozen page."""
    try:
        fn(*args)
    except BaseException as e:   # noqa: BLE001
        print(f"busview: {fn.__name__} stopped: {e!r}", file=sys.stderr, flush=True)
        os._exit(1)


def live(bus, s, iface, save):
    out = open(save, "a") if save else None
    while True:
        data, anc, _f, _a = s.recvmsg(72, socket.CMSG_SPACE(16))
        wall, mono = time.clock_gettime(time.CLOCK_REALTIME), time.clock_gettime(time.CLOCK_MONOTONIC)
        ts = mono
        for level, typ, val in anc:
            if level == socket.SOL_SOCKET and typ == SO_TIMESTAMPNS and len(val) >= 16:
                sec, nsec = struct.unpack("qq", val[:16])
                ts = sec + nsec / 1e9 + (mono - wall)
        can_id, length = struct.unpack("=IB", data[:5])
        if can_id & 0x60000000:                    # error frame or remote request: not a data frame
            continue
        eff = can_id & 0x80000000
        cid = can_id & (0x1FFFFFFF if eff else 0x7FF)
        payload = data[8:8 + length]
        bus.frame(ts, cid, payload, not eff)
        if out:
            idtxt = f"{cid:08X}" if eff else f"{cid:03X}"
            out.write(f" ({ts:.6f})  {iface}  {idtxt}   [{length}]  {' '.join(f'{b:02X}' for b in payload)}\n")
            out.flush()


def replay(make_bus, holder, path, speed):
    with open(path, errors="replace") as f:
        rows = [r for r in map(parse_line, f) if r]
    if not rows:
        sys.exit(f"busview: no frames in {path}")
    t0, t_end = rows[0][0], rows[-1][0]
    while True:
        bus, w0 = make_bus(), time.monotonic()
        # one assignment, so the ticker never pairs this bus with the last loop's clock; the replay clock
        # stops at the last frame, so the end of a capture is not shown as nodes going LOST
        holder["run"] = (bus, lambda w0=w0: min(t_end, t0 + (time.monotonic() - w0) * speed))
        for t, cid, data, std, _ in rows:
            wait = (t - t0) / speed - (time.monotonic() - w0)
            if wait > 0:
                time.sleep(wait)
            bus.frame(t, cid, data, std)
        time.sleep(3)


PAGE = r"""<!doctype html><html lang="en"><head><meta charset="utf-8"><title>virtio-can · Virtual Vehicle CAN Bus</title>
<meta name="viewport" content="width=device-width,initial-scale=1">
<style>
@font-face{font-family:Inter;src:url(fonts/inter-400.woff2) format("woff2");font-weight:400;font-display:block}
@font-face{font-family:Inter;src:url(fonts/inter-600.woff2) format("woff2");font-weight:600;font-display:block}
@font-face{font-family:"Inter Display";src:url(fonts/inter-display-700.woff2) format("woff2");font-weight:700;font-display:block}
@font-face{font-family:"JetBrains Mono";src:url(fonts/jetbrains-mono-500.woff2) format("woff2");font-weight:500;font-display:block}
:root{--bg:#060b16;--p1:rgba(20,32,56,.78);--p2:rgba(11,19,36,.86);--line:rgba(122,162,224,.14);--line2:rgba(122,162,224,.26);
--text:#e8eef9;--mute:#8396b5;--dim:#56688a;--acc:#38d4ff;--op:#34d399;--pre:#fbbf24;--boot:#60a5fa;--bad:#ff4d6d;--stop:#a78bfa;
--sans:Inter,system-ui,sans-serif;--disp:"Inter Display",Inter,system-ui,sans-serif;--mono:"JetBrains Mono",ui-monospace,monospace}
*{box-sizing:border-box}
html,body{margin:0;min-height:100%}
body{background:radial-gradient(1200px 600px at 12% -10%,#12305a 0%,transparent 60%),radial-gradient(900px 500px at 100% 0%,#0f2547 0%,transparent 55%),linear-gradient(180deg,#081124,#050912);
background-attachment:fixed;color:var(--text);font:400 14px/1.45 var(--sans);font-feature-settings:"cv11","ss01","tnum";-webkit-font-smoothing:antialiased}
.mono{font-family:var(--mono);font-weight:500;letter-spacing:.02em}
.top{display:flex;align-items:center;gap:20px;padding:13px 24px;border-bottom:1px solid var(--line);background:linear-gradient(180deg,rgba(10,20,40,.9),rgba(8,15,30,.6));backdrop-filter:blur(6px)}
.brand{display:flex;align-items:center;gap:14px}
.logo{width:40px;height:40px;border-radius:11px;display:grid;place-items:center;background:linear-gradient(140deg,rgba(56,212,255,.25),rgba(56,212,255,.04));border:1px solid rgba(56,212,255,.35);box-shadow:0 0 24px rgba(56,212,255,.18)}
.title{display:flex;align-items:center;gap:12px;font:700 21px/1.1 var(--disp);letter-spacing:-.01em}
.proj{color:var(--acc)}
.title .sep{width:1px;height:20px;background:var(--line2)}
.subt{color:var(--mute);font-size:11px;text-transform:uppercase;letter-spacing:.12em;margin-top:5px}
.hr{margin-left:auto;display:flex;align-items:center;gap:10px}
.pill{display:flex;align-items:center;gap:8px;padding:7px 13px;border-radius:9px;border:1px solid var(--line2);background:rgba(255,255,255,.03);color:var(--mute);font-size:12px}
.mode{color:var(--text);font-weight:600}
.mode i{width:8px;height:8px;border-radius:50%;background:var(--mute)}
.mode.live i{background:var(--op);box-shadow:0 0 0 0 rgba(52,211,153,.6);animation:ping 1.6s infinite}
.mode.replay i{background:var(--acc)}
@keyframes ping{0%{box-shadow:0 0 0 0 rgba(52,211,153,.55)}80%,100%{box-shadow:0 0 0 9px rgba(52,211,153,0)}}
main{display:grid;grid-template-columns:minmax(0,1.7fr) minmax(0,1fr);gap:14px;padding:14px 24px 12px}
.panel{background:linear-gradient(180deg,var(--p1),var(--p2));border:1px solid var(--line);border-radius:16px;padding:14px 16px 14px;box-shadow:0 10px 40px rgba(0,0,0,.25),inset 0 1px 0 rgba(255,255,255,.04)}
.ph{display:flex;align-items:baseline;gap:12px;margin-bottom:12px}
.ph h2{margin:0;font:600 14px/1 var(--sans);letter-spacing:.01em;display:flex;align-items:center;gap:10px}
.ph h2::before{content:"";width:3px;height:16px;border-radius:2px;background:var(--acc);box-shadow:0 0 10px var(--acc)}
.ph .meta{margin-left:auto;color:var(--dim);font:500 11px var(--mono);text-transform:uppercase;letter-spacing:.1em}
/* topology */
.topo{display:grid;grid-template-columns:1fr 1fr;gap:26px}
.vm{position:relative;border:1px solid var(--line2);border-radius:14px;padding:12px;background:linear-gradient(180deg,rgba(56,212,255,.045),rgba(255,255,255,.01))}
.vm::after{content:"";position:absolute;left:50%;bottom:-27px;width:2px;height:26px;background:linear-gradient(180deg,var(--line2),var(--acc))}
.vmh{display:flex;align-items:center;gap:10px;margin-bottom:12px}
.mark{width:28px;height:28px;border-radius:8px;display:grid;place-items:center;font:700 14px var(--disp);color:#04101f}
.vm.qnx .mark{background:linear-gradient(140deg,#38d4ff,#2a8cff)}
.vm.linux .mark{background:linear-gradient(140deg,#fbbf24,#f59e0b)}
.vmh b{font:600 15px var(--sans)}
.tag{margin-left:auto;font:500 10.5px var(--mono);text-transform:uppercase;letter-spacing:.1em;color:var(--mute);border:1px solid var(--line2);border-radius:6px;padding:3px 7px}
.node{display:grid;grid-template-columns:96px 1fr;gap:14px;align-items:center;padding:12px;border-radius:12px;background:rgba(4,10,22,.55);border:1px solid var(--line)}
.ring{position:relative;width:96px;height:96px}
.ring svg{position:absolute;inset:0;overflow:visible}
.ring .trk{fill:none;stroke:rgba(255,255,255,.07);stroke-width:7}
.ring .arc{fill:none;stroke-width:7;stroke-linecap:round;transition:stroke .3s;filter:drop-shadow(0 0 6px currentColor)}
.ring .orb{transform-origin:48px 48px;animation:spin 1.4s linear infinite}
.ring.lost .orb,.ring.none .orb{animation:none;opacity:0}
.ring.lost .arc{stroke-dasharray:6 7}
@keyframes spin{to{transform:rotate(360deg)}}
.rc{position:absolute;inset:0;display:grid;place-items:center;align-content:center;text-align:center}
.rc b{font:700 30px/1 var(--disp)}
.rc small{display:block;font:500 9.5px var(--mono);letter-spacing:.14em;color:var(--mute);margin-top:4px}
.nname{font:600 16px var(--sans)}
.nsub{color:var(--mute);font-size:12px;margin-top:1px}
.state{font:700 24px/1.15 var(--disp);margin:8px 0 6px;letter-spacing:-.01em}
.refs{display:flex;flex-wrap:wrap;gap:6px;font-size:10.5px;color:var(--mute)}
.refs span{border:1px solid var(--line);border-radius:6px;padding:2px 6px;background:rgba(255,255,255,.02)}
.refs span b{color:var(--text);font-weight:500}
.rows{margin-top:7px;display:grid;gap:6px}
.row{display:flex;align-items:center;gap:10px;padding:7px 12px;border-radius:10px;border:1px solid var(--line);background:rgba(4,10,22,.35)}
.row .rl{font:500 12.5px var(--mono);color:var(--text)}
.row .rs{color:var(--mute);font-size:12px}
.row .rv{margin-left:auto;font:500 12px var(--mono);color:var(--acc);text-align:right}
.row .rv.ok{color:var(--op)}
.bus{margin-top:27px;position:relative}
.wire{height:10px;border-radius:6px;background:linear-gradient(90deg,rgba(56,212,255,.25),rgba(56,212,255,.55),rgba(56,212,255,.25));box-shadow:0 0 18px rgba(56,212,255,.35);overflow:hidden;position:relative}
.wire::after{content:"";position:absolute;inset:0;background:repeating-linear-gradient(90deg,transparent 0 26px,rgba(255,255,255,.75) 26px 34px,transparent 34px 60px);animation:flow 1.1s linear infinite;opacity:.55}
.bus.idle .wire::after{animation-play-state:paused;opacity:.12}
@keyframes flow{to{transform:translateX(60px)}}
.wire::after{left:-60px}
.buslabel{display:flex;justify-content:center;gap:10px;margin-top:10px;font-size:11px;color:var(--mute);text-transform:uppercase;letter-spacing:.12em}
.buslabel b{color:var(--acc);font-weight:500}
.others{margin-top:12px;display:grid;grid-template-columns:repeat(auto-fill,minmax(260px,1fr));gap:10px}
/* tiles */
.tiles{display:grid;grid-template-columns:1fr 1fr;gap:10px}
.tile{position:relative;padding:11px 14px 10px;border-radius:12px;border:1px solid var(--line);background:rgba(4,10,22,.45)}
.tile .l{font-size:12px;color:var(--mute);font-weight:600}
.tile .v{font:700 27px/1.05 var(--disp);margin-top:5px;letter-spacing:-.01em;color:var(--text)}
.tile .v small{font:500 12px var(--mono);color:var(--mute);margin-left:6px;letter-spacing:0}
.tile .r{font:500 10.5px var(--mono);color:var(--dim);margin-top:6px;letter-spacing:.04em}
.tile.good .v{color:var(--op)}.tile.badv .v{color:var(--bad)}.tile.hot .v{color:var(--acc)}
.badge{position:absolute;top:11px;right:11px;font:500 9.5px var(--mono);text-transform:uppercase;letter-spacing:.1em;padding:3px 7px;border-radius:99px}
.badge.ok{color:var(--op);background:rgba(52,211,153,.12);border:1px solid rgba(52,211,153,.35)}
.badge.warn{color:var(--bad);background:rgba(255,77,109,.12);border:1px solid rgba(255,77,109,.4)}
/* timeline */
canvas{width:100%;display:block}
/* events */
.ev{display:grid;gap:5px;max-height:318px;overflow:auto;padding-right:4px}
.ev::-webkit-scrollbar{width:6px}.ev::-webkit-scrollbar-thumb{background:var(--line2);border-radius:3px}
.e{display:grid;grid-template-columns:10px 1fr auto;gap:11px;align-items:center;padding:6px 11px;border-radius:10px;border:1px solid var(--line);background:rgba(4,10,22,.45)}
.e .mk{width:10px;height:10px;border-radius:50%;background:var(--mute)}
.e .t{font-size:12.5px;line-height:1.35}.e .t b{font-weight:600}
.e .d{font:500 10px var(--mono);color:var(--mute);margin-top:1px}
.e .x{display:flex;flex-direction:column;align-items:flex-end;gap:2px}
.e .x .id{font:500 10.5px var(--mono);color:var(--dim)}
.kc{font:500 9.5px var(--mono);text-transform:uppercase;letter-spacing:.1em;padding:2px 7px;border-radius:99px;border:1px solid currentColor}
.k-emcy .mk,.k-lost .mk{background:var(--bad);box-shadow:0 0 10px var(--bad)}.k-emcy .kc,.k-lost .kc{color:var(--bad)}
.k-ok .mk{background:var(--op);box-shadow:0 0 10px var(--op)}.k-ok .kc{color:var(--op)}
.k-boot .mk{background:var(--boot);box-shadow:0 0 10px var(--boot)}.k-boot .kc{color:var(--boot)}
.k-state .mk{background:var(--acc)}.k-state .kc{color:var(--acc)}
.k-nmt .mk{background:var(--pre)}.k-nmt .kc{color:var(--pre)}
.empty{color:var(--dim);font-size:13px;padding:10px 2px}
/* status bar */
.status{display:flex;align-items:center;gap:22px;margin:0 24px 14px;padding:11px 16px;border:1px solid var(--line);border-radius:12px;background:rgba(8,15,30,.75);font-size:12px;color:var(--mute)}
.status .lg{display:flex;gap:16px;align-items:center}
.status .lg span{display:flex;align-items:center;gap:7px}
.status .lg i{width:9px;height:9px;border-radius:3px}
.status .rt{margin-left:auto;font:500 10.5px var(--mono);text-transform:uppercase;letter-spacing:.1em;color:var(--dim)}
.status .st b{color:var(--text);font-weight:600}
@media (max-width:1100px){main{grid-template-columns:1fr}.topo{grid-template-columns:1fr}.vm::after{display:none}}
</style></head><body>
<header class="top">
 <div class="brand">
  <div class="logo"><svg width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#38d4ff" stroke-width="1.8" stroke-linecap="round"><rect x="3" y="3" width="7" height="6" rx="1.5"/><rect x="14" y="3" width="7" height="6" rx="1.5"/><path d="M6.5 9v5M17.5 9v5M2 15h20M2 19h20" /></svg></div>
  <div><div class="title"><span class="proj">virtio-can</span><span class="sep"></span><span>Virtual Vehicle CAN Bus</span></div>
  <div class="subt mono" id="subt">CANopen · Host Observer</div></div>
 </div>
 <div class="hr"><div class="pill mono" id="src">Connecting</div><div class="pill mode" id="mode"><i></i><span>Connecting</span></div></div>
</header>
<main>
 <section class="panel"><div class="ph"><h2>Bus Topology</h2><span class="meta">Two VMs · One Shared CAN Bus</span></div>
  <div class="topo" id="topo"></div>
  <div class="bus idle" id="bus"><div class="wire"></div><div class="buslabel mono"><b id="ifc">vcbus0</b><span>Host vcan</span><span>·</span><span>vhost-device-can per VM</span><span>·</span><span>CAN FD MTU 72</span></div></div>
  <div class="others" id="others"></div>
 </section>
 <section class="panel"><div class="ph"><h2>Bus Health</h2><span class="meta">Measured on the host</span></div><div class="tiles" id="tiles"></div></section>
 <section class="panel"><div class="ph"><h2>Heartbeat Timeline</h2><span class="meta">Last 80 heartbeats per node · Gaps not to scale</span></div><canvas id="tl" style="height:236px"></canvas></section>
 <section class="panel"><div class="ph"><h2>Event Log</h2><span class="meta">Newest first · Decoded CANopen</span></div><div class="ev" id="ev"><div class="empty">Waiting for events</div></div></section>
</main>
<footer class="status">
 <span class="st" id="stl">Waiting for frames</span>
 <span class="lg"><span><i style="background:var(--op)"></i>Operational</span><span><i style="background:var(--pre)"></i>Pre-operational</span><span><i style="background:var(--boot)"></i>Boot-up</span><span><i style="background:var(--stop)"></i>Stopped</span><span><i style="background:var(--bad)"></i>Lost</span></span>
 <span class="rt">Read-only · Binds 127.0.0.1 · Python Standard Library</span>
</footer>
<script>
const $=id=>document.getElementById(id);
const esc=s=>String(s).replace(/[&<>"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]));
const css=v=>getComputedStyle(document.documentElement).getPropertyValue(v).trim();
const SC={5:'--op',127:'--pre',0:'--boot',4:'--stop'};
const fmt=n=>Number(n).toLocaleString('en-US');
let INFO=null;
function ring(id){return `<div class="ring none" id="ring${id}"><svg viewBox="0 0 96 96"><circle class="trk" cx="48" cy="48" r="40"/>
 <circle class="arc" id="arc${id}" cx="48" cy="48" r="40" stroke="var(--dim)"/>
 <g class="orb"><circle cx="48" cy="8" r="4.5" fill="#fff"/></g></svg><div class="rc"><b>${id}</b><small>NODE</small></div></div>`}
function nodeCard(id,title,sub){return `<div class="node" id="node${id}">${ring(id)}<div><div class="nname">${esc(title)}</div><div class="nsub">${esc(sub)}</div>
 <div class="state" id="st${id}" style="color:var(--dim)">Waiting</div><div class="refs mono" id="rf${id}"><span>Heartbeat <b>0x${(0x700+id).toString(16).toUpperCase()}</b></span></div></div></div>`}
function build(){
 const vms=INFO.vms||[];
 $('topo').innerHTML=vms.map(v=>`<div class="vm ${v.key}"><div class="vmh"><span class="mark">${v.key=='qnx'?'Q':'L'}</span><b>${esc(v.title)}</b><span class="tag">${esc(v.tag)}</span></div>
  ${v.rows.map(r=>r.node!=null?nodeCard(r.node,(INFO.names[r.node]||{}).title||('Node '+r.node),(INFO.names[r.node]||{}).sub||'CANopen node'):
   `<div class="rows"><div class="row"><div><div class="rl">${esc(r.label)}</div><div class="rs">${esc(r.sub)}</div></div><div class="rv" ${r.stream?'id="strow"':''}>${esc(r.value||'')}</div></div></div>`).join('')}</div>`).join('');
 $('ifc').textContent=INFO.iface;
}
function tile(l,v,r,cls,badge,unit){return `<div class="tile ${cls||''}">${badge||''}<div class="l">${l}</div><div class="v">${v}${unit?`<small>${unit}</small>`:''}</div><div class="r">${r}</div></div>`}
function nodeUpdate(n){
 const ringEl=$('ring'+n.id);
 if(!ringEl){ // a node the page has no VM slot for
  $('others').insertAdjacentHTML('beforeend',nodeCard(n.id,n.name,n.sub));
 }
 const c=n.lost?'--bad':(SC[n.code]||'--mute');
 $('ring'+n.id).className='ring '+(n.lost?'lost':'');
 const a=$('arc'+n.id);a.setAttribute('stroke',`var(${c})`);a.style.color=css(c);
 const st=$('st'+n.id);st.textContent=n.lost?'Lost':n.state;st.style.color=`var(${c})`;
 $('rf'+n.id).innerHTML=`<span>Heartbeat <b>${n.cid}</b></span><span>Period <b>${n.period_ms!=null?Math.round(n.period_ms)+' ms':'–'}</b></span><span>Beats <b>${fmt(n.count)}</b></span><span>Boot-ups <b>${n.boots}</b></span>`;
}
function render(s){
 s.nodes.forEach(nodeUpdate);
 const q=s.seq,chk=q.frames>0;
 const sr=$('strow');if(sr){sr.textContent=chk?`${fmt(q.frames)} frames · ${fmt(q.lost)} lost`:'Idle';sr.className='rv'+(chk&&!q.lost?' ok':'')}
 $('bus').className='bus'+(s.fps>0?'':' idle');
 $('tiles').innerHTML=
  tile('Frames on the Bus',fmt(s.total),'All CAN ids','hot')+
  tile('Bus Traffic',fmt(s.fps),'Frames in the last second','', '', 'Frames/s')+
  tile('Stream Frames',fmt(q.frames),`ID 0x${q.id} · 64-bit counter`)+
  tile('Stream Frames Lost',fmt(q.lost),'Sequence checked per frame',chk?(q.lost?'badv':'good'):'',chk?(q.lost?'<span class="badge warn">Gap</span>':'<span class="badge ok">Clean</span>'):'')+
  tile('Duplicate / Out of Order',`${fmt(q.dup)} / ${fmt(q.reorder)}`,'Same stream',chk?((q.dup||q.reorder)?'badv':'good'):'')+
  tile('Emergency Messages',fmt(s.emcy),'EMCY 0x081–0x0FF · Errors',s.emcy?'badv':'')+
  tile('NMT Commands',fmt(s.nmt),'ID 0x000 · From the master')+
  tile('SDO Frames',fmt(s.sdo),'ID 0x581–0x67F · Configuration');
 $('ev').innerHTML=s.events.length?s.events.map(e=>`<div class="e k-${e.kind}"><i class="mk"></i><div><div class="t"><b>${esc(e.who)}</b> · ${esc(e.text)}</div><div class="d">${esc(e.detail)}</div></div>
  <div class="x"><span class="kc">${esc(e.label)}</span><span class="id">${esc(e.id)}</span></div></div>`).join(''):'<div class="empty">Waiting for events</div>';
 const up=s.nodes.filter(n=>!n.lost).length;
 $('stl').innerHTML=`<b>${up}</b> of <b>${s.nodes.length}</b> nodes alive · Stream <b>${chk?(q.lost?fmt(q.lost)+' lost':'0 lost'):'idle'}</b>`;
 draw(s);
}
function draw(s){
 const cv=$('tl'),d=window.devicePixelRatio||1,W=cv.clientWidth,H=236,L=170,R=W-14,top=6,bot=H-22;
 if(cv.width!=Math.round(W*d)||cv.height!=Math.round(H*d)){cv.width=Math.round(W*d);cv.height=Math.round(H*d)}
 const g=cv.getContext('2d');g.setTransform(d,0,0,d,0,0);g.clearRect(0,0,W,H);
 const X=a=>L+(R-L)*(1+a/10);
 g.strokeStyle=css('--line');g.lineWidth=1;
 for(let i=0;i<=10;i++){const x=Math.round(X(i-10))+.5;g.beginPath();g.moveTo(x,top);g.lineTo(x,bot);g.stroke()}
 g.font='500 10.5px "JetBrains Mono"';g.fillStyle=css('--dim');g.textBaseline='alphabetic';
 g.textAlign='left';g.fillText('Older',L,H-6);g.textAlign='right';g.fillText('Newest',R,H-6);g.textAlign='left';
 const rows=Math.max(1,s.nodes.length),rh=Math.min(96,(bot-top)/rows);
 s.nodes.forEach((n,r)=>{
  const y0=top+r*rh+6,h=rh-12,ym=y0+h/2;
  g.fillStyle='rgba(4,10,22,.55)';g.beginPath();g.roundRect(L,y0,R-L,h,8);g.fill();
  g.textBaseline='middle';g.fillStyle=css('--text');g.font='600 13px Inter';g.fillText(n.name,0,ym-8);
  g.fillStyle=css('--mute');g.font='500 10.5px "JetBrains Mono"';g.fillText(`NODE ${n.id} · ${n.cid}`,0,ym+9);
  const ln=(s.lanes||{})[n.id]||[],gw=118,sw=(R-L-12-gw-8)/80;let x=R-6;
  for(let i=ln.length-1;i>=0&&x>L;i--){const c=ln[i];
   if(c<0){const x1=Math.max(L,x-gw),x2=x;g.fillStyle='rgba(255,77,109,.16)';g.fillRect(x1,y0,x2-x1,h);
    g.strokeStyle='rgba(255,77,109,.7)';g.setLineDash([4,4]);g.beginPath();g.moveTo(x1,y0);g.lineTo(x1,y0+h);g.moveTo(x2,y0);g.lineTo(x2,y0+h);g.stroke();g.setLineDash([]);
    g.fillStyle=css('--bad');g.font='600 11px Inter';g.textAlign='center';g.fillText('No Heartbeat',(x1+x2)/2,ym);g.textAlign='left';x-=gw+8;continue}
   const xc=x-sw/2,col=css(SC[c]||'--mute');g.fillStyle=col;
   if(c==0){g.shadowColor=col;g.shadowBlur=10;g.fillRect(xc-2,y0+2,4,h-4);g.shadowBlur=0;g.font='600 10.5px Inter';g.fillText('Boot-up',xc+6,y0+10)}
   else{const bh=h*.5;g.beginPath();g.roundRect(xc-1.25,ym-bh/2,2.5,bh,1.25);g.fill()}
   x-=sw}
 });
}
fetch('info').then(r=>r.json()).then(i=>{INFO=i;build();
 $('src').textContent=i.source;const m=$('mode');m.className='pill mode '+(i.mode=='LIVE'?'live':'replay');m.querySelector('span').textContent=i.mode=='LIVE'?'Live':'Replay';
 $('subt').textContent=`${i.iface} / CANopen / Sequence Stream ${i.seq_id} / Host Observer`;
 document.fonts.ready.then(()=>{const es=new EventSource('events');es.onmessage=e=>{const s=JSON.parse(e.data);if(s.build!=='__BUILD__'){location.reload();return}render(s)}});
});
</script></body></html>"""


BUILD = hashlib.sha1(PAGE.encode()).hexdigest()[:10]   # a page from an older server reloads itself
FONT_FILES = {"inter-400.woff2", "inter-600.woff2", "inter-display-700.woff2", "jetbrains-mono-500.woff2"}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("iface", nargs="?", help="host CAN interface to watch live, e.g. vcbus0")
    ap.add_argument("--replay", help="capture file to replay instead of a live interface")
    ap.add_argument("--speed", type=float, default=1.0, help="replay speed factor (default 1)")
    ap.add_argument("--port", type=int, default=8088)
    ap.add_argument("--save", help="live mode: also append every frame to this file (cancap.py format)")
    ap.add_argument("--seq-id", default="200", help="CAN id (hex) of the sequence-numbered stream (default 200)")
    ap.add_argument("--name", action="append", default=[], metavar="N=TEXT",
                    help="label node N (default: 4='QNX ECU', 1='Linux Tester')")
    a = ap.parse_args()
    if bool(a.iface) == bool(a.replay):
        ap.error("give either IFACE or --replay FILE")
    if a.speed <= 0:
        ap.error("--speed must be above 0")
    names = {k: dict(v) for k, v in NODES.items()}
    for x in a.name:
        k, _, v = x.partition("=")
        names.setdefault(int(k), {"sub": "CANopen node"})["title"] = v
    seq_id = int(a.seq_id, 16)
    holder = {"run": (Bus(seq_id, names), lambda: 0.0)}
    iface = a.iface
    if a.replay:
        with open(a.replay, errors="replace") as f:
            iface = next((r[4] for r in map(parse_line, f) if r and r[4]), "replay")
    info = {"mode": "REPLAY" if a.replay else "LIVE", "iface": iface, "seq_id": f"0x{seq_id:03X}",
            "source": (f"Replay of {pathlib.Path(a.replay).name} at {a.speed:g}x" if a.replay else f"Live on {a.iface}"),
            "vms": VMS, "names": {str(k): v for k, v in names.items()}}
    if a.replay:
        threading.Thread(target=guarded, args=(replay, lambda: Bus(seq_id, names), holder, a.replay, a.speed),
                         daemon=True).start()
    else:
        s = open_can(a.iface)        # fails here, before the page starts, if the interface is missing
        holder["run"] = (holder["run"][0], lambda: time.clock_gettime(time.CLOCK_MONOTONIC))
        threading.Thread(target=guarded, args=(live, holder["run"][0], s, a.iface, a.save), daemon=True).start()

    def ticker():   # liveness and snapshots run here, so LOST is detected even with no page open
        while True:
            bus, clock = holder["run"]
            holder["snap"] = json.dumps(dict(bus.tick(clock()), build=BUILD), allow_nan=False).encode()
            time.sleep(0.05)
    threading.Thread(target=guarded, args=(ticker,), daemon=True).start()

    class H(http.server.BaseHTTPRequestHandler):
        def log_message(self, *x):
            pass

        def send(self, body, ctype):
            self.send_response(200)
            self.send_header("Content-Type", ctype)
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            if self.path == "/":
                self.send(PAGE.replace("__BUILD__", BUILD).encode(), "text/html; charset=utf-8")
            elif self.path.startswith("/fonts/") and self.path[7:] in FONT_FILES and (FONTS / self.path[7:]).is_file():
                self.send((FONTS / self.path[7:]).read_bytes(), "font/woff2")
            elif self.path == "/info":
                self.send(json.dumps(info).encode(), "application/json")
            elif self.path == "/events":
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                try:
                    while True:
                        snap = holder.get("snap")
                        if snap is not None:
                            self.wfile.write(b"data: " + snap + b"\n\n")
                        self.wfile.flush()
                        time.sleep(0.1)
                except (BrokenPipeError, ConnectionResetError):
                    pass
            else:
                self.send_error(404)

    class S(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True
        allow_reuse_address = True

    srv = S(("127.0.0.1", a.port), H)
    print(f"busview: {info['source']} -> http://127.0.0.1:{a.port}/", flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
