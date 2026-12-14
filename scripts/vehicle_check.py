#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Assertions for scripts/ci-vehicle.sh, evaluated on the host's candump of the shared bus.

The host bus (vcbus0) sees every frame either guest sends, so it is a neutral observer: the
checks below use only its timestamps (candump text format from scripts/cancap.py, monotonic
clock), never a guest's own report.

  vehicle_check.py nmt-start  DUMP NODE LIMIT_MS        NMT start -> heartbeat 0x05 within LIMIT_MS
  vehicle_check.py hb-period  DUMP NODE MAX_GAP_MS T0 T1
                              largest gap between heartbeats <= MAX_GAP_MS, counting the silence from
                              capture start T0 to the first heartbeat and from the last one to T1
  vehicle_check.py hb-loss    DUMP NODE PEER HB_MS MARGIN_MS
                              peer heartbeat stops -> NODE sends EMCY 0x8130 within HB_MS+MARGIN_MS
                              of the peer's last heartbeat, and its heartbeat shows pre-operational
  vehicle_check.py recovery   DUMP NODE DOWN UP MAX_RESUME_MS
                              DOWN/UP: host times of the link-down and link-up markers (each at or
                              after the real change). No heartbeat from NODE between DOWN and
                              UP - 0.3 s; heartbeats resume within MAX_RESUME_MS of UP; NODE is pre-operational after the
                              outage and operational again after the next NMT command
                              (start, reset node or reset communication)
  vehicle_check.py ecu-restart DUMP NODE PEER KILL_T MAX_GAP_MS T1
                              KILL_T: host time just after the kill returned. NODE's last heartbeat
                              before KILL_T is followed by silence, PEER's EMCY 0x8130 (heartbeat
                              timeout), exactly one boot-up, operational heartbeats at the stored
                              period up to T1 with no NMT command needed, and PEER clearing the
                              error; PEER's own heartbeat never has a gap over MAX_GAP_MS.
                              Reports pass/fail and counts only, never a restart time.
  vehicle_check.py sdo-rtt    DUMP NODE MAX_MS COUNT    COUNT SDO requests 0x600+NODE, each answered by
                                                        0x580+NODE within MAX_MS
  vehicle_check.py junit      CASES_TSV OUT_XML [SUITE] write JUnit XML from the case table (suite default virtual-vehicle)

Each check prints one line "PASS|FAIL <name>: <details>" and exits 0 (pass) or 1 (fail). A problem
with the test itself (empty capture, broken precondition, bad arguments, any exception) prints
"ERROR ..." and exits 2, so a negative control can never "fail as it must" by accident.
"""
import sys
import statistics
from xml.sax.saxutils import escape, quoteattr


class TestError(Exception):
    pass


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
    if not out:
        raise TestError(f"no CAN frames in {path}: capture did not run")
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
    h = hb(fr, node)
    if not [1 for t, s in h if s == 0x7F]:
        raise TestError(f"precondition: node {node} was not pre-operational at capture start")
    if [1 for t, s in h if s == 0x05]:
        pre = [t for t, i, d in fr if i == 0 and len(d) == 2 and d[0] == 0x01 and d[1] in (0, node)]
        if not pre or min(t for t, s in h if s == 0x05) < pre[0]:
            raise TestError(f"precondition: node {node} was operational before any NMT start to it")
    nmt = [t for t, i, d in fr if i == 0 and len(d) == 2 and d[0] == 0x01 and d[1] in (0, node)]
    if not nmt:
        targets = sorted({d[1] for t, i, d in fr if i == 0 and len(d) == 2 and d[0] == 1})
        done(False, "nmt-start", f"node {node} never reported operational (0x05): NMT start went only to node(s) {targets}")
    t0 = nmt[0]
    op = [t for t, s in h if t >= t0 and s == 0x05]
    if not op:
        done(False, "nmt-start", f"node {node} never reported operational (0x05) after NMT start")
    lat = op[0] - t0
    done(lat * 1000 <= limit_ms, "nmt-start", f"NMT start -> heartbeat 0x05 in {ms(lat)} (limit {limit_ms} ms)")


def hb_period(dump, node, max_gap_ms, t0, t1):
    if t1 - t0 < 1:
        raise TestError(f"capture window {t1 - t0:.3f} s is too short")
    h = [t for t, s in hb(frames(dump), node)]
    if len(h) < 2:
        done(False, "hb-period", f"only {len(h)} heartbeats from node {node} in {t1 - t0:.1f} s: gap {ms(t1 - t0)} or more")
    gaps = [b - a for a, b in zip(h, h[1:])]
    edges = [h[0] - t0, t1 - h[-1]]          # silence at either end of the capture counts too
    big = max(gaps + edges)
    done(big * 1000 <= max_gap_ms, "hb-period",
         f"{len(h)} heartbeats in {t1 - t0:.1f} s, gap median {ms(statistics.median(gaps))}, "
         f"max {ms(big)} including capture edges (limit {max_gap_ms} ms)")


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
    if react < 0.9 * hb_ms / 1000:
        done(False, "hb-loss", f"EMCY 0x8130 came {ms(react)} after the last node-{peer} heartbeat, before the "
                               f"{hb_ms} ms consumer time ran out: not a heartbeat-loss reaction")
    preop = [t for t, s in hb(fr, node) if t >= te and s == 0x7F]
    safe = preop and preop[0] - te <= 0.2
    limit = (hb_ms + margin_ms) / 1000
    ok = react <= limit and safe
    done(ok, "hb-loss",
         f"last node-{peer} heartbeat -> EMCY 0x8130 in {ms(react)} (consumer time {hb_ms} ms, limit {hb_ms + margin_ms} ms; "
         f"reaction after timeout {ms(react - hb_ms / 1000)}); "
         + (f"pre-operational heartbeat {ms(preop[0] - te)} after EMCY" if preop else "no pre-operational heartbeat after EMCY"))


def recovery(dump, node, out_start, out_end, max_resume_ms):
    if not 1.5 < out_end - out_start < 4:
        raise TestError(f"outage window {out_end - out_start:.3f} s is not about 2 s: link change markers wrong")
    fr = frames(dump)
    h = hb(fr, node)
    edge = out_end - 0.3        # the UP marker reaches the host at most 0.3 s after the real link-up
    inside = [t for t, s in h if out_start + 0.05 < t < edge]
    after = [(t, s) for t, s in h if t >= edge]
    if inside:
        done(False, "recovery", f"{len(inside)} heartbeats inside the outage: the node was not off the bus")
    if not after:
        done(False, "recovery", "heartbeats did not resume after the outage")
    resume = after[0][0] - out_end          # negative: heartbeat seen before the UP marker arrived
    rtxt = f"{ms(resume)} after" if resume >= 0 else f"{ms(-resume)} before"
    if resume * 1000 > max_resume_ms:
        done(False, "recovery", f"heartbeats resumed {rtxt} the link-up marker (limit {max_resume_ms} ms)")
    nmt = [(t, d[0]) for t, i, d in fr if i == 0 and len(d) == 2 and d[0] in (0x01, 0x81, 0x82) and d[1] in (0, node) and t >= edge]
    tn = nmt[0][0] if nmt else float("inf")
    preop = [t for t, s in after if s == 0x7F and t < tn]     # safe state reached before any NMT command
    if not preop:
        done(False, "recovery", "node did not report pre-operational (safe state) after the outage")
    if not nmt:
        done(False, "recovery", f"resumed {rtxt} the link-up marker, safe state 0x7F, but no NMT command was sent: node stays pre-operational")
    tn, cmd = nmt[0]
    name = {0x01: "NMT start", 0x81: "NMT reset node", 0x82: "NMT reset communication"}[cmd]
    boot = [t for t, s in after if s == 0x00 and t >= tn]
    op = [t for t, s in after if s == 0x05 and t >= tn]
    if not op:
        done(False, "recovery", f"node not operational after {name}")
    done(True, "recovery", f"off the bus for the whole outage; heartbeats resumed {rtxt} the link-up marker in safe state 0x7F; "
                           + (f"boot-up {ms(boot[0] - tn)} and " if boot else "")
                           + f"operational {ms(op[0] - tn)} after {name}")


def ecu_restart(dump, node, peer, kill_t, max_gap_ms, t1):
    """Pass/fail and counts only: no restart time is computed or printed (see README, scope)."""
    if kill_t <= 0:
        raise TestError("the kill command did not kill an ECU process (slay found none)")
    fr = frames(dump)
    h, ph = hb(fr, node), hb(fr, peer)
    before = [(t, s) for t, s in h if t < kill_t]
    if len(before) < 3 or before[-1][1] != 0x05:
        raise TestError(f"precondition: node {node} was not operational with a steady heartbeat before the kill")
    tl = before[-1][0]                        # last heartbeat of the old process
    pm = statistics.median(b[0] - a[0] for a, b in zip(before, before[1:]))
    if kill_t - tl > 1.0:                     # host time after the kill's ssh returned; heartbeats every ~0.1 s
        raise TestError(f"precondition: node {node} had stopped beating before the kill: the kill cannot be shown to cause the silence")
    if t1 - kill_t < 1:
        raise TestError(f"capture ends {t1 - kill_t:.3f} s after the kill: too short to judge a restart")
    boots = [t for t, s in h if s == 0x00 and t > tl]
    tb = boots[0] if boots else t1
    if [1 for t, s in h if tl < t < tb]:
        done(False, "ecu-restart", f"node {node} kept sending heartbeats after the kill: the process did not die")
    if not boots:
        done(False, "ecu-restart", f"node {node} went silent after the kill and sent no boot-up: nothing restarted it")
    if len(boots) > 1:
        done(False, "ecu-restart", f"{len(boots)} boot-ups after one kill: the node is restarting in a loop")
    lost = [t for t, i, d in fr if i == 0x80 + peer and len(d) == 8 and d[:2] == b"\x30\x81" and d[3] == 0x1B and tl < t < tb]
    if not lost:
        done(False, "ecu-restart", f"node {peer} did not report the heartbeat loss (no EMCY 0x8130 timeout before the boot-up)")
    after = [(t, s) for t, s in h if t > tb]
    if not after or after[-1][1] != 0x05:
        done(False, "ecu-restart", f"node {node} sent a boot-up but was not operational (0x05) at the end of the capture")
    first_op = next(k for k, (t, s) in enumerate(after) if s == 0x05)
    if any(s != 0x05 for t, s in after[first_op:]):
        done(False, "ecu-restart", f"node {node} left operational again after the restart")
    if [1 for t, i, d in fr if i == 0 and len(d) == 2 and d[1] in (0, node) and t > tl]:
        raise TestError(f"an NMT command to node {node} was sent after the kill: the case needs a restart with no command")
    cleared = [t for t, i, d in fr if i == 0x80 + peer and len(d) == 8 and d[:2] == b"\x00\x00" and d[3] == 0x1B and t > tb]
    if not cleared:
        done(False, "ecu-restart", f"node {peer} never cleared its heartbeat-loss error after the restart")
    ta = [t for t, s in after]
    big = max([b - a for a, b in zip([tb] + ta, ta)] + [t1 - ta[-1]])
    if big * 1000 > max_gap_ms:
        done(False, "ecu-restart", f"after the restart the heartbeat is not back to its stored period: a gap exceeds {max_gap_ms:g} ms")
    if len(ta) < 3 or not 0.7 * pm <= statistics.median(b - a for a, b in zip(ta, ta[1:])) <= 1.3 * pm:
        done(False, "ecu-restart", "after the restart the heartbeat period differs from the one before the kill by more than 30%: stored period not used")
    pt = [t for t, s in ph]
    if len(pt) < 2 or max([b - a for a, b in zip(pt, pt[1:])] + [pt[0] - fr[0][0], t1 - pt[-1]]) * 1000 > max_gap_ms:
        done(False, "ecu-restart", f"node {peer}'s own heartbeat was interrupted (gap over {max_gap_ms:g} ms): the rest of the bus was affected")
    done(True, "ecu-restart",
         f"node {node} killed (SIGKILL); node {peer} reported the heartbeat loss (EMCY 0x8130); 1 boot-up from the restarted "
         f"process; operational again with no NMT command, heartbeat at its stored period ({len(after)} heartbeats, within 30% of the period before the kill, "
         f"no gap over {max_gap_ms:g} ms); node {peer} cleared the error; node {peer}'s heartbeat never stopped ({len(pt)} heartbeats, "
         f"no gap over {max_gap_ms:g} ms)")


def sdo_rtt(dump, node, max_ms, count):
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
    done(lost == 0 and len(rtts) == count and big * 1000 <= max_ms, "sdo-rtt",
         f"{len(rtts)} SDO round trips (expected {count}), median {ms(statistics.median(rtts))}, max {ms(big)} (limit {max_ms} ms), unanswered {lost}")


def junit(tsv, out, suite="virtual-vehicle"):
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
        f.write(f'<testsuites><testsuite name={quoteattr(suite)} tests="{len(rows)}" failures="{fails}" errors="0" time="{tot:.3f}">\n')
        for name, verdict, secs, msg in rows:
            cls = suite + "." + name.split(".")[0]
            f.write(f'  <testcase classname={quoteattr(cls)} name={quoteattr(name)} time="{float(secs):.3f}">')
            if verdict != "PASS":
                f.write(f'<failure message={quoteattr(msg)}/>')
            f.write(f'<system-out>{escape(msg)}</system-out></testcase>\n')
        f.write('</testsuite></testsuites>\n')
    print(f"junit: {len(rows)} tests, {fails} failures -> {out}")


def main(a):
    try:
        run(a)
    except TestError as e:
        print(f"ERROR {a[0]}: {e}")
        sys.exit(2)
    except Exception as e:                       # a bug or bad input must never count as a FAIL
        print(f"ERROR {a[0] if a else ''}: {type(e).__name__}: {e}".replace("\n", " "))
        sys.exit(2)


def run(a):
    if len(a) < 2:
        print(__doc__)
        sys.exit(2)
    c = a[0]
    if c == "nmt-start":
        nmt_start(a[1], int(a[2]), float(a[3]))
    elif c == "hb-period":
        hb_period(a[1], int(a[2]), float(a[3]), float(a[4]), float(a[5]))
    elif c == "hb-loss":
        hb_loss(a[1], int(a[2]), int(a[3]), float(a[4]), float(a[5]))
    elif c == "recovery":
        recovery(a[1], int(a[2]), float(a[3]), float(a[4]), float(a[5]))
    elif c == "ecu-restart":
        ecu_restart(a[1], int(a[2]), int(a[3]), float(a[4]), float(a[5]), float(a[6]))
    elif c == "sdo-rtt":
        sdo_rtt(a[1], int(a[2]), float(a[3]), int(a[4]))
    elif c == "junit":
        junit(a[1], a[2], *a[3:4])
    else:
        print(__doc__)
        sys.exit(2)


if __name__ == "__main__":
    main(sys.argv[1:])
