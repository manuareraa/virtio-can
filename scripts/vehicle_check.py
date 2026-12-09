#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Assertions for scripts/ci-vehicle.sh, evaluated on the host's candump of the shared bus.

The host bus (vcbus0) sees every frame either guest sends, so it is a neutral observer: the
checks below use only its timestamps (`candump -ta -x`), never a guest's own report.

  vehicle_check.py nmt-start  DUMP NODE LIMIT_MS        NMT start -> heartbeat 0x05 within LIMIT_MS
  vehicle_check.py hb-period  DUMP NODE MAX_GAP_MS      largest gap between heartbeats <= MAX_GAP_MS
  vehicle_check.py hb-loss    DUMP NODE PEER HB_MS MARGIN_MS
                              peer heartbeat stops -> NODE sends EMCY 0x8130 within HB_MS+MARGIN_MS
                              of the peer's last heartbeat, and its heartbeat shows pre-operational
  vehicle_check.py recovery   DUMP NODE OUT_START OUT_END MAX_RESUME_MS
                              no heartbeat from NODE inside the outage window; heartbeats resume
                              within MAX_RESUME_MS of its end; NODE is pre-operational after the
                              outage and operational again after the next NMT command
                              (start, reset node or reset communication)
  vehicle_check.py sdo-rtt    DUMP NODE MAX_MS          every SDO request 0x600+NODE gets a reply
                                                        0x580+NODE within MAX_MS
  vehicle_check.py junit      CASES_TSV OUT_XML         write JUnit XML from the case table

Each check prints one line "PASS|FAIL <name>: <details>" and exits 0 (pass) or 1 (fail).
"""
import sys
import statistics
from xml.sax.saxutils import escape, quoteattr


def frames(path):
    """Yield (t, can_id, data bytes) from `candump -ta -x` output."""
    out = []
    with open(path, errors="replace") as f:
        for line in f:
            # " (1796794955.559241)  vcbus0  TX - -  701   [1]  7F"
            line = line.strip()
            if not line.startswith("("):
                continue
            try:
                ts, rest = line[1:].split(")", 1)
                parts = rest.split()
                i = parts.index(next(p for p in parts if p.startswith("[")))
                can_id = int(parts[i - 1], 16)
                n = int(parts[i].strip("[]"))
                data = bytes(int(b, 16) for b in parts[i + 1:i + 1 + n])
                out.append((float(ts), can_id, data))
            except (ValueError, StopIteration, IndexError):
                continue
    return out


def hb(fr, node):
    return [(t, d[0]) for t, i, d in fr if i == 0x700 + node and len(d) == 1]


def done(ok, name, msg):
    print(f"{'PASS' if ok else 'FAIL'} {name}: {msg}")
    sys.exit(0 if ok else 1)


def ms(x):
    return f"{x * 1000:.1f} ms"


def nmt_start(dump, node, limit_ms):
    fr = frames(dump)
    nmt = [t for t, i, d in fr if i == 0 and len(d) == 2 and d[0] == 0x01]
    if not nmt:
        done(False, "nmt-start", "no NMT start frame on the bus")
    t0 = nmt[0]
    op = [t for t, s in hb(fr, node) if t >= t0 and s == 0x05]
    if not op:
        targets = sorted({d[1] for t, i, d in fr if i == 0 and len(d) == 2 and d[0] == 1})
        done(False, "nmt-start", f"node {node} never reported operational (0x05) after NMT start to node(s) {targets}")
    lat = op[0] - t0
    done(lat * 1000 <= limit_ms, "nmt-start", f"NMT start -> heartbeat 0x05 in {ms(lat)} (limit {limit_ms} ms)")


def hb_period(dump, node, max_gap_ms):
    h = [t for t, s in hb(frames(dump), node)]
    if len(h) < 3:
        done(False, "hb-period", f"only {len(h)} heartbeats from node {node}")
    gaps = [b - a for a, b in zip(h, h[1:])]
    big = max(gaps)
    done(big * 1000 <= max_gap_ms, "hb-period",
         f"{len(h)} heartbeats, gap median {ms(statistics.median(gaps))}, max {ms(big)} (limit {max_gap_ms} ms)")


def hb_loss(dump, node, peer, hb_ms, margin_ms):
    fr = frames(dump)
    emcy = [(t, d) for t, i, d in fr if i == 0x80 + node and len(d) == 8 and d[0] == 0x30 and d[1] == 0x81]
    if not emcy:
        done(False, "hb-loss", f"no EMCY 0x8130 (heartbeat consumer) from node {node}")
    te = emcy[0][0]
    before = [t for t, s in hb(fr, peer) if t < te]
    if not before:
        done(False, "hb-loss", f"no heartbeat from node {peer} before the EMCY")
    tl = before[-1]
    react = te - tl
    preop = [t for t, s in hb(fr, node) if t >= te and s == 0x7F]
    safe = preop and preop[0] - te <= 0.2
    limit = (hb_ms + margin_ms) / 1000
    ok = react <= limit and safe
    done(ok, "hb-loss",
         f"last node-{peer} heartbeat -> EMCY 0x8130 in {ms(react)} (consumer time {hb_ms} ms, limit {hb_ms + margin_ms} ms; "
         f"reaction after timeout {ms(react - hb_ms / 1000)}); "
         + (f"pre-operational heartbeat {ms(preop[0] - te)} after EMCY" if preop else "no pre-operational heartbeat after EMCY"))


def recovery(dump, node, out_start, out_end, max_resume_ms):
    fr = frames(dump)
    h = hb(fr, node)
    inside = [t for t, s in h if out_start + 0.05 < t < out_end]
    after = [(t, s) for t, s in h if t >= out_end]
    if inside:
        done(False, "recovery", f"{len(inside)} heartbeats inside the outage: the node was not off the bus")
    if not after:
        done(False, "recovery", "heartbeats did not resume after the outage")
    resume = after[0][0] - out_end
    if resume * 1000 > max_resume_ms:
        done(False, "recovery", f"heartbeats resumed {ms(resume)} after the outage (limit {max_resume_ms} ms)")
    preop = [t for t, s in after if s == 0x7F]
    nmt = [(t, d[0]) for t, i, d in fr if i == 0 and len(d) == 2 and d[0] in (0x01, 0x81, 0x82) and d[1] in (0, node) and t >= out_end]
    if not preop:
        done(False, "recovery", "node did not report pre-operational (safe state) after the outage")
    if not nmt:
        done(False, "recovery", f"resumed in {ms(resume)}, safe state 0x7F, but no NMT command was sent: node stays pre-operational")
    tn, cmd = nmt[0]
    name = {0x01: "NMT start", 0x81: "NMT reset node", 0x82: "NMT reset communication"}[cmd]
    boot = [t for t, s in after if s == 0x00 and t >= tn]
    op = [t for t, s in after if s == 0x05 and t >= tn]
    if not op:
        done(False, "recovery", f"node not operational after {name}")
    done(True, "recovery", f"off the bus for the whole outage; heartbeats resumed {ms(resume)} after it in safe state 0x7F; "
                           + (f"boot-up {ms(boot[0] - tn)} and " if boot else "")
                           + f"operational {ms(op[0] - tn)} after {name}")


def sdo_rtt(dump, node, max_ms):
    fr = frames(dump)
    rtts, pend, lost = [], None, 0
    for t, i, d in fr:
        if i == 0x600 + node:
            if pend is not None:
                lost += 1
            pend = t
        elif i == 0x580 + node and pend is not None:
            rtts.append(t - pend)
            pend = None
    if pend is not None:
        lost += 1
    if not rtts:
        done(False, "sdo-rtt", "no SDO request/response pairs")
    big = max(rtts)
    done(lost == 0 and big * 1000 <= max_ms, "sdo-rtt",
         f"{len(rtts)} SDO round trips, median {ms(statistics.median(rtts))}, max {ms(big)} (limit {max_ms} ms), unanswered {lost}")


def junit(tsv, out):
    rows = []
    with open(tsv) as f:
        for line in f:
            p = line.rstrip("\n").split("\t")
            if len(p) >= 4:
                rows.append(p[:4])     # name, verdict (PASS/FAIL), seconds, message
    fails = sum(1 for r in rows if r[1] != "PASS")
    tot = sum(float(r[2]) for r in rows)
    with open(out, "w") as f:
        f.write('<?xml version="1.0" encoding="UTF-8"?>\n')
        f.write(f'<testsuites><testsuite name="virtual-vehicle" tests="{len(rows)}" failures="{fails}" errors="0" time="{tot:.3f}">\n')
        for name, verdict, secs, msg in rows:
            cls = "virtual-vehicle." + name.split(".")[0]
            f.write(f'  <testcase classname={quoteattr(cls)} name={quoteattr(name)} time="{float(secs):.3f}">')
            if verdict != "PASS":
                f.write(f'<failure message={quoteattr(msg)}/>')
            f.write(f'<system-out>{escape(msg)}</system-out></testcase>\n')
        f.write('</testsuite></testsuites>\n')
    print(f"junit: {len(rows)} tests, {fails} failures -> {out}")


def main(a):
    if len(a) < 2:
        print(__doc__)
        sys.exit(2)
    c = a[0]
    if c == "nmt-start":
        nmt_start(a[1], int(a[2]), float(a[3]))
    elif c == "hb-period":
        hb_period(a[1], int(a[2]), float(a[3]))
    elif c == "hb-loss":
        hb_loss(a[1], int(a[2]), int(a[3]), float(a[4]), float(a[5]))
    elif c == "recovery":
        recovery(a[1], int(a[2]), float(a[3]), float(a[4]), float(a[5]))
    elif c == "sdo-rtt":
        sdo_rtt(a[1], int(a[2]), float(a[3]))
    elif c == "junit":
        junit(a[1], a[2])
    else:
        print(__doc__)
        sys.exit(2)


if __name__ == "__main__":
    main(sys.argv[1:])
