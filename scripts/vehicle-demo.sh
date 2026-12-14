#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Live demo of the virtual vehicle bus for a screen recording: the web view (scripts/busview.py) on
# the host bus, the CANopen tester on Linux, the CANopen ECU on QNX under a respawn loop, and a
# 100 frames/s sequence-numbered stream from QNX (vcantool flood, id 200). At KILL_AT seconds the
# ECU process is killed (SIGKILL); the page shows it go LOST, the tester's EMCY 0x8130, the boot-up
# of the restarted process and the tester clearing the error, while the stream keeps 0 lost.
#
#   usage: scripts/vehicle-demo.sh            then open http://127.0.0.1:${PORT:-8088}/
#   (from another machine: ssh -L 8088:127.0.0.1:8088 <this host>, then open the same URL)
#
# Needs one earlier run of scripts/ci-vehicle.sh (it builds canopend, copies it to the QNX guest
# and checks both guests). Writes results/<UTC time>-demo/ with the bus capture (candump-demo.log,
# replay with: scripts/busview.py --replay <that file>) and run.log. The web view keeps running
# after the scenario until Ctrl-C.
set -uo pipefail
cd "$(dirname "$0")/.."
: "${VC_BUILD:=$HOME/vc-build}"
: "${QNX_KEY:=$VC_BUILD/keys/vc_qnx}"
: "${QNX_PORT:=2240}"
: "${BUS:=vcbus0}"
: "${PORT:=8088}"
: "${KILL_AT:=15}"          # seconds after the start of the scenario
: "${DURATION:=35}"
ECU=4; TESTER=1; HB_MS=100; CONSUMER_MS=300
OUT=results/$(date -u +%Y%m%dT%H%M%SZ)-demo
mkdir -p "$OUT"
LOG=$OUT/run.log
log() { echo "$(date -u "+%F %T.%3NZ") $*" | sed "s|$HOME|~|g" | tee -a "$LOG"; }
qnx() { ssh -q -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=5 \
            -i "$QNX_KEY" -p "$QNX_PORT" root@127.0.0.1 "$@"; }
lnx() { scripts/run-linux-guest.sh sh "$*" | tr -d '\r'; }
co() { lnx "cocomm \"$*\" 2>&1" | sed 's/\x1b\[[0-9;]*m//g' | grep -v '^$' | tee -a "$LOG"; }
BV=""
cleanup() {
	qnx 'touch /tmp/ecu-stop; slay -f vcantool; slay -f canopend; sleep 1.5; slay -f canopend' >/dev/null 2>&1 || true
	lnx 'p=$(pidof canopend); [ -n "$p" ] && kill $p' >/dev/null 2>&1 || true
	[ -n "$BV" ] && kill "$BV" 2>/dev/null
	log "stopped; capture: $OUT/candump-demo.log"
}
trap cleanup EXIT
trap 'exit 0' INT TERM

case $(scripts/run-qnx-guest.sh status) in *"qnx-qemu running"*"vhu-qnx running"*) ;; *) echo "QNX guest not running: run scripts/ci-vehicle.sh first" >&2; exit 2 ;; esac
case $(scripts/run-linux-guest.sh status) in *"lnx-qemu running"*"vhu-lnx running"*) ;; *) echo "Linux guest not running: run scripts/ci-vehicle.sh first" >&2; exit 2 ;; esac
qnx 'test -x /tmp/canopend' || { echo "no /tmp/canopend on QNX: run scripts/ci-vehicle.sh first" >&2; exit 2; }

qnx 'touch /tmp/ecu-stop; slay -f vcantool >/dev/null 2>&1; slay -f canopend >/dev/null 2>&1; sleep 1.5; slay -f canopend >/dev/null 2>&1; ifconfig can0 mtu 72 up; true'
log "+ tester on Linux: canopend -i $TESTER"
lnx "p=\$(pidof canopend); [ -n \"\$p\" ] && kill \$p; sleep 0.5; setsid canopend -i $TESTER -s /tmp/od1- -c local-/tmp/CO_command_socket can0 > /tmp/tester.log 2>&1 < /dev/null &" >/dev/null
sleep 1
co "$TESTER w 0x1017 0 u16 $HB_MS" >/dev/null

log "+ ECU on QNX: canopend -i $ECU under a respawn loop (/tmp/ecu-supervisor.sh)"
qnx "rm -f /tmp/ecu-stop; cat > /tmp/ecu-supervisor.sh" <<-EOF
	while [ ! -f /tmp/ecu-stop ]; do
		on -p 10 ./canopend -i $ECU -s /tmp/od4- can0 >> /tmp/ecu.log 2>&1
		echo "supervisor: canopend exited, restarting" >> /tmp/ecu.log
		sleep 1
	done
EOF
qnx 'cd /tmp; (sh /tmp/ecu-supervisor.sh > /dev/null 2>&1 &)'
sleep 1.5
# the ECU's heartbeat settings, stored so the restarted process loads them (as in ci-vehicle.sh)
co "$ECU w 0x1017 0 u16 $HB_MS" >/dev/null
co "$ECU w 0x1016 1 u32 $(printf '0x%04X%04X' $TESTER $CONSUMER_MS)" >/dev/null
co "$ECU w 0x1010 1 vs save" >/dev/null
co "$ECU start" >/dev/null
co "$TESTER w 0x1016 1 u32 $(printf '0x%04X%04X' $ECU $CONSUMER_MS)" >/dev/null   # tester watches the ECU

sleep 1
# the web view starts once both nodes are up, so the page opens on a steady bus
python3 scripts/busview.py "$BUS" --port "$PORT" --save "$OUT/candump-demo.log" >> "$LOG" 2>&1 & BV=$!
sleep 0.5; kill -0 "$BV" 2>/dev/null || { echo "busview did not start (port $PORT in use?)" >&2; exit 2; }
log "web view: http://127.0.0.1:$PORT/  (live on $BUS, capture $OUT/candump-demo.log)"

log "+ stream on QNX: vcantool can0 flood -i 200 -r 100 (sequence-numbered, checked by the web view)"
qnx "cd /tmp; (on -p 8 vcantool can0 flood -i 200 -r 100 -n $(( (DURATION + 5) * 100 )) > /tmp/flood.log 2>&1 &)"

t0=$SECONDS
log "scenario: ECU killed at ${KILL_AT} s, end at ${DURATION} s"
while [ $((SECONDS - t0)) -lt "$KILL_AT" ]; do sleep 0.2; done
log "+ kill the ECU process: slay -s KILL canopend"
qnx 'slay -s KILL canopend' >/dev/null 2>&1
while [ $((SECONDS - t0)) -lt "$DURATION" ]; do sleep 0.2; done
qnx 'touch /tmp/ecu-stop; cat /tmp/flood.log' 2>&1 | tee -a "$LOG"
log "scenario done; web view still live at http://127.0.0.1:$PORT/ until Ctrl-C"
wait "$BV"
