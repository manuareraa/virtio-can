#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Live view of the shared virtual CAN bus in a web page (Python standard library only).

  busview.py IFACE [--port 8088] [--save FILE]     watch a host CAN interface live (e.g. vcbus0)
  busview.py --replay FILE [--speed X] [--port N]  replay a capture (cancap.py / candump -ta -x text)
                                                    at its recorded pace, X times faster; loops

Open http://127.0.0.1:8088/ . The page shows, from the bus alone (nothing is asked of a guest):
  - every CANopen node seen: NMT state from its heartbeat, heartbeat count and period, and LOST
    when no heartbeat came for 3 periods (at least 300 ms);
  - a 10-second heartbeat timeline per node, so a crash and restart shows as a gap and a boot-up;
  - events: boot-ups, NMT commands, EMCY messages decoded (code, register, error bit), node lost
    and back, state changes;
  - a sequence-numbered stream (vcantool flood, 64-bit little-endian counter in bytes 0-7, id
    --seq-id, default 200): frames, frames/s, lost, duplicate and out-of-order counts;
  - total frames and frames/s on the bus.
It runs on the host, like scripts/cancap.py, so it is the same neutral observer the CI checks use.
Timestamps are on the monotonic clock (see cancap.py). The page binds to 127.0.0.1 only.
"""
import argparse
import collections
import http.server
import json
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
WINDOW = 10.0                       # seconds of timeline the page draws
STATES = {0x00: "boot-up", 0x04: "stopped", 0x05: "operational", 0x7F: "pre-operational"}
NMT = {0x01: "start", 0x02: "stop", 0x80: "enter pre-operational", 0x81: "reset node", 0x82: "reset communication"}
EMCY = {0x0000: "error cleared", 0x8110: "CAN overrun", 0x8120: "CAN error passive",
        0x8130: "heartbeat or life guard error", 0x8140: "recovered from bus-off", 0x8150: "CAN-ID collision",
        0x1000: "generic error", 0x5000: "device hardware", 0x6100: "internal software error"}
EMCY_BIT = {0x1B: "heartbeat consumer timeout", 0x1C: "heartbeat consumer: remote reset",
            0x12: "CAN TX overflow", 0x13: "TPDO outside SYNC window", 0x2F: "non-volatile memory (no stored parameters)"}


class Bus:
    """State of the bus as seen from the frames alone. All times are capture times (seconds)."""

    def __init__(self, seq_id, names):
        self.lock = threading.Lock()
        self.seq_id, self.names = seq_id, names
        self.now = 0.0
        self.total = 0
        self.recent = collections.deque()            # frame times in the last second
        self.nodes = {}                              # id -> dict
        self.ticks = collections.deque()             # (t, node, state) heartbeats in the window
        self.events = collections.deque(maxlen=40)
        self.seq = {"frames": 0, "lost": 0, "dup": 0, "reorder": 0, "next": None, "recent": collections.deque()}
        self.sdo = 0
        self.sync = 0

    def event(self, t, kind, text):
        self.events.appendleft({"t": t, "kind": kind, "text": text})

    def name(self, n):
        return self.names.get(n, f"node {n}")

    def frame(self, t, cid, data):
        with self.lock:
            self.now = max(self.now, t)
            self.total += 1
            self.recent.append(t)
            if cid == 0x000 and len(data) == 2:
                tgt = "all nodes" if data[1] == 0 else self.name(data[1])
                self.event(t, "nmt", f"NMT {NMT.get(data[0], hex(data[0]))} -> {tgt}")
            elif cid == 0x080:
                self.sync += 1
            elif 0x081 <= cid <= 0x0FF and len(data) == 8:
                n, code, reg, bit = cid - 0x80, data[0] | data[1] << 8, data[2], data[3]
                what = EMCY.get(code, "")
                why = EMCY_BIT.get(bit, "")
                kind = "ok" if code == 0 else "emcy"
                self.event(t, kind, f"{self.name(n)}: EMCY {code:04X} {what}" + (f": {why}" if why else "")
                                    + f" (error register {reg:02X}, bit {bit:02X})")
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
                                  "lost": False, "boots": 0}
        if nd["lost"]:
            nd["lost"] = False
            self.event(t, "ok", f"{self.name(n)}: heartbeat back")
        if nd["last"] is not None and s != 0x00 and nd["state"] != 0x00:
            nd["gaps"].append(t - nd["last"])
        if s == 0x00:
            nd["boots"] += 1
            self.event(t, "boot", f"{self.name(n)}: boot-up")
        elif nd["state"] is not None and s != nd["state"] and nd["state"] != 0x00:
            self.event(t, "state", f"{self.name(n)}: {STATES.get(nd['state'], hex(nd['state']))} -> {STATES.get(s, hex(s))}")
        elif nd["state"] == 0x00:
            self.event(t, "state", f"{self.name(n)}: {STATES.get(s, hex(s))}")
        nd.update(state=s, last=t, count=nd["count"] + 1)
        self.ticks.append((t, n, s))

    def sequence(self, t, v):
        q = self.seq
        q["frames"] += 1
        q["recent"].append(t)
        if q["next"] is None or v == 0:                 # first frame, or the sender restarted at 0
            q["next"] = v + 1
            return
        if v == q["next"]:
            q["next"] = v + 1
        elif v > q["next"]:
            q["lost"] += v - q["next"]
            self.event(t, "lost", f"stream {self.seq_id:03X}: {v - q['next']} frame(s) lost (sequence {q['next']}..{v - 1})")
            q["next"] = v + 1
        elif v == q["next"] - 1:
            q["dup"] += 1
        else:
            q["reorder"] += 1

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
                    self.event(nd["last"] + max(3 * p, 0.3), "lost", f"{self.name(n)}: LOST (no heartbeat for 3 periods)")
            for dq in (self.recent, self.seq["recent"]):
                while dq and dq[0] < t - 1:
                    dq.popleft()
            while self.ticks and self.ticks[0][0] < t - WINDOW:
                self.ticks.popleft()
            q = self.seq
            return {
                "now": t, "total": self.total, "fps": len(self.recent), "sdo": self.sdo, "sync": self.sync,
                "nodes": [{"id": n, "name": self.name(n), "state": STATES.get(nd["state"], hex(nd["state"] or 0)),
                           "code": nd["state"], "lost": nd["lost"], "count": nd["count"], "boots": nd["boots"],
                           "period_ms": round(self.period(nd) * 1000, 1) if self.period(nd) else None}
                          for n, nd in sorted(self.nodes.items())],
                "ticks": [[round(a - t, 3), n, s] for a, n, s in self.ticks],
                "events": [dict(e, ago=round(t - e["t"], 1)) for e in sorted(self.events, key=lambda e: -e["t"])],
                "seq": {"id": f"{self.seq_id:03X}", "frames": q["frames"], "fps": len(q["recent"]),
                        "lost": q["lost"], "dup": q["dup"], "reorder": q["reorder"]},
            }


def parse_line(line):
    """(t, id, data) from one candump -ta -x / cancap.py line, or None."""
    line = line.strip()
    if not line.startswith("("):
        return None
    try:
        ts, rest = line[1:].split(")", 1)
        p = rest.split()
        i = next(k for k, x in enumerate(p) if x.startswith("["))
        n = int(p[i].strip("[]"))
        return float(ts), int(p[i - 1], 16), bytes(int(b, 16) for b in p[i + 1:i + 1 + n])
    except (ValueError, StopIteration, IndexError):
        return None


def live(bus, iface, save):
    s = socket.socket(socket.AF_CAN, socket.SOCK_RAW, socket.CAN_RAW)
    s.setsockopt(SOL_CAN_RAW, CAN_RAW_FD_FRAMES, 1)
    s.setsockopt(socket.SOL_SOCKET, SO_TIMESTAMPNS, 1)
    s.bind((iface,))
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
        if can_id & 0x20000000:                    # error frame: not a data frame
            continue
        eff = can_id & 0x80000000
        cid = can_id & (0x1FFFFFFF if eff else 0x7FF)
        payload = data[8:8 + length]
        bus.frame(ts, cid, payload)
        if out:
            idtxt = f"{cid:08X}" if eff else f"{cid:03X}"
            out.write(f" ({ts:.6f})  {iface}  {idtxt}   [{length}]  {' '.join(f'{b:02X}' for b in payload)}\n")
            out.flush()


def replay(make_bus, holder, path, speed):
    with open(path, errors="replace") as f:
        rows = [r for r in map(parse_line, f) if r]
    if not rows:
        sys.exit(f"busview: no frames in {path}")
    while True:
        bus = make_bus()
        holder["bus"], holder["clock"] = bus, None
        t0, t_end, w0 = rows[0][0], rows[-1][0], time.monotonic()
        # the replay clock stops at the last frame, so the end of a capture is not shown as nodes going LOST
        holder["clock"] = lambda: min(t_end, t0 + (time.monotonic() - w0) * speed)
        for t, cid, data in rows:
            wait = (t - t0) / speed - (time.monotonic() - w0)
            if wait > 0:
                time.sleep(wait)
            bus.frame(t, cid, data)
        time.sleep(3)


PAGE = r"""<!doctype html><html lang="en"><head><meta charset="utf-8"><title>vcbus live view</title>
<meta name="viewport" content="width=device-width,initial-scale=1">
<style>
:root{--bg:#0d1420;--card:#152033;--line:#24344f;--text:#e6edf7;--mute:#8da0bd;--op:#2fbf71;--pre:#e7a531;--boot:#4ea1ff;--bad:#ff5468;--stop:#9a7bff}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--text);font:15px/1.4 system-ui,-apple-system,Segoe UI,Roboto,sans-serif}
header{display:flex;align-items:baseline;gap:16px;padding:18px 24px 6px}h1{font-size:20px;margin:0;font-weight:650}
.sub{color:var(--mute);font-size:13px}.mode{margin-left:auto;font-size:12px;padding:3px 10px;border-radius:99px;border:1px solid var(--line);color:var(--mute)}
.mode.live{color:var(--op);border-color:var(--op)}
main{display:grid;grid-template-columns:2fr 1fr;gap:16px;padding:12px 24px 24px}
.card{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:14px 16px}
.card h2{font-size:12px;letter-spacing:.08em;text-transform:uppercase;color:var(--mute);margin:0 0 10px;font-weight:600}
.nodes{display:grid;grid-template-columns:repeat(auto-fill,minmax(230px,1fr));gap:12px}
.node{border:1px solid var(--line);border-radius:10px;padding:12px}.node .nm{font-weight:600}
.badge{display:inline-block;margin:8px 0 6px;padding:4px 12px;border-radius:99px;font-weight:700;font-size:14px;color:#08111d}
.kv{color:var(--mute);font-size:13px}.kv b{color:var(--text);font-weight:600}
.stats{display:grid;grid-template-columns:repeat(3,1fr);gap:10px}.stat{border:1px solid var(--line);border-radius:10px;padding:10px}
.stat .v{font-size:26px;font-weight:700;font-variant-numeric:tabular-nums}.stat .l{color:var(--mute);font-size:12px}
.stat.good .v{color:var(--op)}.stat.badv .v{color:var(--bad)}
canvas{width:100%;display:block}
.ev{font-size:13px;max-height:520px;overflow:auto}.ev div{padding:5px 0;border-bottom:1px solid var(--line);display:flex;gap:8px}
.ev .a{color:var(--mute);min-width:54px;font-variant-numeric:tabular-nums}.ev .emcy,.ev .lost{color:var(--bad)}.ev .ok{color:var(--op)}
.ev .boot{color:var(--boot)}.ev .nmt{color:#c7d2e3}
.full{grid-column:1/-1}.legend{color:var(--mute);font-size:12px;display:flex;gap:14px;margin-top:6px}.legend i{display:inline-block;width:10px;height:10px;border-radius:2px;margin-right:5px;vertical-align:-1px}
</style></head><body>
<header><h1>Virtual vehicle CAN bus</h1><span class="sub" id="src"></span><span class="mode" id="mode"></span></header>
<main>
<div style="display:grid;gap:16px">
 <section class="card"><h2>Nodes (state from each node's heartbeat)</h2><div class="nodes" id="nodes"></div></section>
 <section class="card"><h2>Heartbeat timeline, last 10 s</h2><canvas id="tl" style="height:150px"></canvas>
  <div class="legend"><span><i style="background:var(--op)"></i>operational</span><span><i style="background:var(--pre)"></i>pre-operational</span><span><i style="background:var(--boot)"></i>boot-up</span><span><i style="background:var(--bad)"></i>lost</span></div></section>
 <section class="card"><h2>Bus and sequence-checked stream</h2><div class="stats" id="stats"></div></section>
</div>
<section class="card"><h2>Events</h2><div class="ev" id="ev"></div></section>
</main>
<script>
const C={operational:'--op','pre-operational':'--pre','boot-up':'--boot',stopped:'--stop'};
const css=v=>getComputedStyle(document.documentElement).getPropertyValue(v).trim();
const col={5:'--op',127:'--pre',0:'--boot',4:'--stop'};
const esc=s=>String(s).replace(/[&<>]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;'}[c]));
function stat(v,l,cls){return `<div class="stat ${cls||''}"><div class="v">${v}</div><div class="l">${l}</div></div>`}
function draw(s){
 const cv=document.getElementById('tl'),d=window.devicePixelRatio||1,W=cv.clientWidth,H=150,L=110;
 if(cv.width!=Math.round(W*d)||cv.height!=Math.round(H*d)){cv.width=Math.round(W*d);cv.height=Math.round(H*d)}
 const g=cv.getContext('2d');g.setTransform(d,0,0,d,0,0);
 g.clearRect(0,0,W,H);const rows=s.nodes.length||1,rh=Math.min(50,(H-22)/rows);
 g.textBaseline='middle';
 for(let i=0;i<=10;i++){const x=L+(W-L-10)*i/10;g.strokeStyle=css('--line');g.beginPath();g.moveTo(x,0);g.lineTo(x,H-18);g.stroke();
  g.fillStyle=css('--mute');g.font='11px system-ui';g.fillText((i-10)+' s',x-9,H-7)}
 s.nodes.forEach((n,r)=>{const y=r*rh+rh/2;g.fillStyle=css('--text');g.font='13px system-ui';g.fillText(n.name.split(' (')[0],4,y-8);g.fillStyle=css('--mute');g.font='11px system-ui';g.fillText('node '+n.id,4,y+9);
  if(n.lost){g.fillStyle=css('--bad');g.globalAlpha=.18;g.fillRect(L,y-rh/2+3,W-L-10,rh-6);g.globalAlpha=1}
  s.ticks.filter(t=>t[1]==n.id).forEach(t=>{const x=L+(W-L-10)*(1+t[0]/10);g.fillStyle=css(col[t[2]]||'--mute');
   const h=t[2]==0?rh-6:rh*0.55;g.fillRect(x-1,y-h/2,t[2]==0?4:2,h)})});
}
function render(s){
 document.getElementById('nodes').innerHTML=s.nodes.map(n=>{const c=n.lost?'--bad':(C[n.state]||'--mute');
  return `<div class="node"><div class="nm">${esc(n.name)}</div><span class="badge" style="background:var(${c})">${n.lost?'LOST':esc(n.state)}</span>
  <div class="kv">heartbeats <b>${n.count}</b> &middot; period <b>${n.period_ms??'-'} ms</b> &middot; boot-ups <b>${n.boots}</b></div></div>`}).join('')||'<div class="kv">waiting for heartbeats</div>';
 const q=s.seq;
 document.getElementById('stats').innerHTML=stat(s.total.toLocaleString(),'frames on the bus')+stat(s.fps,'frames/s now')+stat(s.sdo,'SDO frames')+
  stat(q.frames.toLocaleString(),'stream frames (id '+q.id+')')+stat(q.lost,'stream frames lost',q.frames?(q.lost?'badv':'good'):'')+
  stat(q.dup+' / '+q.reorder,'duplicate / out of order',q.frames?((q.dup||q.reorder)?'badv':'good'):'');
 document.getElementById('ev').innerHTML=s.events.map(e=>`<div><span class="a">-${e.ago.toFixed(1)} s</span><span class="${e.kind}">${esc(e.text)}</span></div>`).join('');
 draw(s);
}
fetch('info').then(r=>r.json()).then(i=>{document.getElementById('src').textContent=i.source;const m=document.getElementById('mode');m.textContent=i.mode;m.className='mode '+(i.mode=='LIVE'?'live':'')});
const es=new EventSource('events');es.onmessage=e=>render(JSON.parse(e.data));
</script></body></html>"""


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("iface", nargs="?", help="host CAN interface to watch live, e.g. vcbus0")
    ap.add_argument("--replay", help="capture file to replay instead of a live interface")
    ap.add_argument("--speed", type=float, default=1.0, help="replay speed factor (default 1)")
    ap.add_argument("--port", type=int, default=8088)
    ap.add_argument("--save", help="live mode: also append every frame to this file (cancap.py format)")
    ap.add_argument("--seq-id", default="200", help="CAN id (hex) of the sequence-numbered stream (default 200)")
    ap.add_argument("--name", action="append", default=[], metavar="N=TEXT",
                    help="label node N (default: 4='ECU on QNX (node 4)', 1='tester on Linux (node 1)')")
    a = ap.parse_args()
    if bool(a.iface) == bool(a.replay):
        ap.error("give either IFACE or --replay FILE")
    names = {4: "ECU on QNX (node 4)", 1: "tester on Linux (node 1)"}
    for x in a.name:
        k, _, v = x.partition("=")
        names[int(k)] = v
    seq_id = int(a.seq_id, 16)
    holder = {"bus": Bus(seq_id, names), "clock": None}
    info = {"mode": "REPLAY" if a.replay else "LIVE", "source": (f"replay of {a.replay} x{a.speed:g}" if a.replay else f"host interface {a.iface}")}
    if a.replay:
        threading.Thread(target=replay, args=(lambda: Bus(seq_id, names), holder, a.replay, a.speed), daemon=True).start()
    else:
        holder["clock"] = lambda: time.clock_gettime(time.CLOCK_MONOTONIC)
        threading.Thread(target=live, args=(holder["bus"], a.iface, a.save), daemon=True).start()

    def ticker():   # liveness and snapshots run here, so LOST is detected even with no page open
        while True:
            clock = holder["clock"]
            holder["snap"] = json.dumps(holder["bus"].tick(clock() if clock else 0.0)).encode()
            time.sleep(0.05)
    threading.Thread(target=ticker, daemon=True).start()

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
                self.send(PAGE.encode(), "text/html; charset=utf-8")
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
