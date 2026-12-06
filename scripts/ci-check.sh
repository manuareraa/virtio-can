#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Pass/fail bus check for CI: with both guests up, send sequence-numbered
# frames QNX -> Linux and Linux -> QNX and a short round-trip test, and exit 0
# only if nothing was lost, reordered, duplicated or corrupted. Every command
# and its output go to $VC_BUILD/logs/ci-check-<time>.log.
#
#   usage: scripts/ci-check.sh [frames]     (default 10000 per direction)
#
# Starts the guests if they are not running. Exit codes: 0 pass, 1 fail,
# 2 setup problem (guest or can0 not ready).
set -euo pipefail
cd "$(dirname "$0")/.."
: "${VC_BUILD:=$HOME/vc-build}"
: "${QNX_KEY:=$VC_BUILD/keys/vc_qnx}"
: "${QNX_PORT:=2240}"
: "${PACED_FPS:=10000}"
N=${1:-10000}
mkdir -p "$VC_BUILD/logs"
LOG=$VC_BUILD/logs/ci-check-$(date +%Y%m%d-%H%M%S).log
log() { echo "$(date "+%F %T") $*" | sed "s|$HOME|~|g" | tee -a "$LOG"; }
qnx() { ssh -q -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=5 \
            -i "$QNX_KEY" -p "$QNX_PORT" root@127.0.0.1 "$*"; }
lnx() { scripts/run-linux-guest.sh sh "$*" | tr -d '\r'; }
fail=0
result() {  # result NAME OUTPUT: pass if the check line shows all zeros
	local name=$1 out=$2
	printf '%s\n' "$out" | sed 's/^/    /' >> "$LOG"
	if printf '%s\n' "$out" | grep -E "received $N lost 0 reordered 0 duplicates 0 corrupt 0" >/dev/null; then
		log "PASS $name: $(printf '%s\n' "$out" | grep 'expected' | head -1)"
	else
		log "FAIL $name: $(printf '%s\n' "$out" | grep -E 'expected|error' | head -1)"
		fail=1
	fi
}

log "=== virtio-can CI check: $N frames per direction"
qst=$(scripts/run-qnx-guest.sh status); lst=$(scripts/run-linux-guest.sh status)
case $qst in *"qnx-qemu running"*"vhu-qnx running"*) ;; *) log "starting QNX guest"; scripts/run-qnx-guest.sh start >> "$LOG" 2>&1 ;; esac
case $lst in *"lnx-qemu running"*"vhu-lnx running"*) ;; *) log "starting Linux guest"; scripts/run-linux-guest.sh start >> "$LOG" 2>&1 ;; esac
ready=0
for i in $(seq 30); do
	if qnx 'slay -f vcantool >/dev/null 2>&1; ifconfig can0 mtu 72 up; ifconfig can0' 2>/dev/null | grep "UP.*mtu 72" >/dev/null; then ready=1; break; fi
	sleep 2
done
[ $ready = 1 ] || { log "SETUP: QNX can0 not up with mtu 72"; exit 2; }
lnx 'ip link show can0' | grep "UP.*mtu 72" >/dev/null || { log "SETUP: Linux can0 not up with mtu 72"; exit 2; }
log "QNX: $(qnx 'uname -sr') can0 up; Linux: $(lnx 'uname -r') can0 up"

# 1. QNX -> Linux (unpaced)
lnx "setsid vcantool can0 check -n $N -i 210 -t 5 > /tmp/ci-check.txt 2>&1 < /dev/null &" >/dev/null
sleep 1
log "+ qnx: vcantool can0 flood -n $N -i 210"
qnx "vcantool can0 flood -n $N -i 210" >> "$LOG" 2>&1 || true
for i in $(seq 60); do lnx 'ps | grep "[v]cantool can0 check" >/dev/null && echo busy || echo done' | grep done >/dev/null && break; sleep 1; done
result "qnx-to-linux" "$(lnx 'cat /tmp/ci-check.txt')"

# 2. Linux -> QNX (paced: CAN has no flow control, see README "Where it stops")
qnx "(vcantool can0 check -n $N -i 220 -t 5 > /tmp/ci-check.txt 2>&1 < /dev/null &)"
sleep 1
log "+ linux: vcantool can0 flood -n $N -i 220 -r $PACED_FPS"
lnx "vcantool can0 flood -n $N -i 220 -r $PACED_FPS" >> "$LOG" 2>&1 || true
for i in $(seq 60); do qnx 'pidin ar | grep "[v]cantool can0 check" >/dev/null && echo busy || echo done' | grep done >/dev/null && break; sleep 1; done
result "linux-to-qnx" "$(qnx 'cat /tmp/ci-check.txt')"

# 3. Round trip QNX -> Linux -> QNX
lnx 'setsid vcantool can0 echo -i 300 -t 5 > /dev/null 2>&1 < /dev/null &' >/dev/null
sleep 1
out=$(qnx 'vcantool can0 ping -n 500 -i 300' 2>&1 || true)
printf '%s\n' "$out" | sed 's/^/    /' >> "$LOG"
if printf '%s\n' "$out" | grep "ok 500 lost 0 mismatched 0" >/dev/null; then
	log "PASS round-trip: $(printf '%s\n' "$out" | grep rtt_us)"
else
	log "FAIL round-trip: $(printf '%s\n' "$out" | head -1)"; fail=1
fi

if [ $fail = 0 ]; then log "=== RESULT: PASS (log $LOG)"; else log "=== RESULT: FAIL (log $LOG)"; fi
exit $fail
