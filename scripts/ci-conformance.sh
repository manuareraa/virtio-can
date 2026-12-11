#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# VIRTIO CAN (VIRTIO 1.4 section 5.21) conformance matrix for devs-can-virtio on the QNX 8.0 guest.
#
# The QNX guest is restarted once per backend mode. The backend is vhost-device-can with this
# repo's patches 0001-0005 (backend/patches/). Patch 0004 adds VHOST_CAN_TEST_MODE, a fixed
# (not random) misbehaving-device mode: the same frame id always gets the same fault, so every
# run is repeatable. A host capture of the virtual bus, the driver's counters
# (sysctl hw.vtcan.0.*), the QNX serial log and a QNX SocketCAN receiver are the observers.
#
#   usage: STOCK_VHU=<unpatched vhost-device-can> scripts/ci-conformance.sh
#
# Runs and cases (every case has a negative control that must come out the other way):
#   A  default mode
#      busoff.*        host bus taken down mid-send -> device sets VIRTIO_CAN_S_CTRL_BUSOFF and
#                      completes the Tx NOT_OK (5.21.6.4); the driver counts the bus-off, takes
#                      the link down, sends a CAN_ERR_BUSOFF error frame to QNX sockets, refuses
#                      new sends, and runs again after "ifconfig can0 down up".
#      busoff.control  same sends with the bus up: no bus-off, no error frame.
#      *.control       late-ack not negotiated; RTR send refused (RTR not negotiated); the ids
#                      0x7E1-0x7E8 arrive unharmed when the device does not corrupt them.
#   B  VHOST_CAN_TEST_MODE=late-ack,rtr,malformed-rx
#      late-ack.*      VIRTIO_CAN_F_LATE_TX_ACK negotiated; device holds every Tx 20 ms before
#                      marking it used; a 40-frame burst (more than the Txq slots) all arrives,
#                      in order, all completed OK.
#      rtr.*           VIRTIO_CAN_F_RTR_FRAMES negotiated; RTR goes out and comes in.
#      malformed-rx.*  device returns broken Rx buffers (short used length, classic length 9,
#                      undefined flag bit, wrong msg_type, RTR+FD, FD length 65, a used id
#                      outside the queue); the driver drops each one, counts it, and keeps
#                      receiving.
#   C  VHOST_CAN_TEST_MODE=no-fd,malformed-rx
#      classic-only.*  device offers no CAN FD: FD sends refused, classic works.
#      malformed-rx.rtr-unnegotiated  an RTR-flagged Rx frame without RTR negotiated is dropped
#                      (its control is run B, where the same frame is delivered).
#      ctrl.*          the backend dies while the driver waits on a control request: the
#                      request times out (1 s), ifconfig returns, the guest stays up, later
#                      control requests fail at once.   control: same with the backend alive.
#   D  stock (unpatched) backend, only if STOCK_VHU is set: the same bus-off check must FAIL,
#      because the stock backend reports bus-off in bit 2 instead of the spec's bit 0.
#
# Not covered: a config-change interrupt on bus-off. vhost-device-can (vhost crate 0.18.1) has
# no way to send one, so the driver finds bus-off through the NOT_OK completion instead.
#
# Output: results/<UTC time>-conformance/ with run.log (every command and its output), the
# host bus captures, the QNX receiver output, the serial and backend logs per run, cases.tsv,
# junit.xml and summary.md. Exit codes: 0 all pass, 1 a case failed, 2 setup problem.
set -uo pipefail
cd "$(dirname "$0")/.."
: "${VC_BUILD:=$HOME/vc-build}"
: "${QNX_KEY:=$VC_BUILD/keys/vc_qnx}"
: "${QNX_PORT:=2240}"
: "${BUS:=vcbus0}"
: "${CONF_VHU:=$HOME/vc-src/vhost-device/target/release/vhost-device-can}"   # with patches 0001-0005
: "${STOCK_VHU:=}"                                                           # optional, run D
: "${IMG:=$VC_BUILD/qnxvm/output}"                                           # image with this driver
RUNDIR=$VC_BUILD/run
OUT=results/$(date -u +%Y%m%dT%H%M%SZ)-conformance
mkdir -p "$OUT"
LOG=$OUT/run.log
CASES=$OUT/cases.tsv; : > "$CASES"
log() { echo "$(date -u "+%F %T.%3NZ") $*" | sed "s|$HOME|~|g" | tee -a "$LOG"; }
QSSH=(ssh -q -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=5 -i "$QNX_KEY" -p "$QNX_PORT" root@127.0.0.1)
qnx() { "${QSSH[@]}" "$@"; }
q() { local r; r=$(qnx "$*" 2>&1); local rc=$?; printf '  qnx# %s -> rc %s: %s\n' "$*" "$rc" "$(echo "$r" | tr '\n' '|')" >> "$LOG"; printf '%s\n' "$r"; return $rc; }
h() { printf '  host# %s\n' "$*" >> "$LOG"; "$@" >> "$LOG" 2>&1; }
now() { date +%s.%N; }
setup_fail() { log "SETUP: $*"; exit 2; }
st() { qnx "sysctl -n hw.vtcan.0.$1" 2>/dev/null | tr -d '\r'; }      # driver counter
RUN=""                                                                 # current run letter

CAP=""
cap_start() { candump -L "$BUS" > "$OUT/cap-$1.log" 2>&1 & CAP=$!; sleep 0.3; }
cap_stop() { sleep 0.3; [ -n "$CAP" ] && kill "$CAP" 2>/dev/null; wait "$CAP" 2>/dev/null; CAP=""; }
# QNX-side SocketCAN receiver (vcantool dump), error frames of class ERRMASK included
# (exits after IDLE seconds without a frame; rx_stop waits for that, then collects the output)
rx_start() { RXNAME=$1; RXIDLE=${3:-3}; qnx "rm -f /tmp/rx.txt; (vcantool can0 dump -e ${2:-0} -t $RXIDLE > /tmp/rx.txt 2>&1 &)"; sleep 0.5; }
rx_stop() { sleep $((RXIDLE + 1)); qnx 'slay -f vcantool >/dev/null 2>&1; cat /tmp/rx.txt' > "$OUT/qnx-rx-$RXNAME.txt" 2>&1; }
drvlog() { qnx 'slog2info' 2>/dev/null | grep -a 'vtcan0:'; }            # driver messages (slogger2)
cleanup() { cap_stop; ip link show "$BUS" 2>/dev/null | grep -q ',UP' || sudo -n ip link set "$BUS" up; }
trap cleanup EXIT

# record NAME VERDICT START MESSAGE
record() { local s; s=$(echo "$(now) - $3" | bc); printf '%s\t%s\t%.3f\t%s\n' "$1" "$2" "$s" "[run $RUN] $4" >> "$CASES"; log "$2 $1: $4"; }
# verdict NAME START CONDITION_RC MESSAGE: PASS when CONDITION_RC is 0
verdict() { if [ "$3" = 0 ]; then record "$1" PASS "$2" "$4"; else record "$1" FAIL "$2" "$4"; fi; }
has() { grep -q -- "$2" "$1" 2>/dev/null; }

guest() {  # guest MODE [VHU]: restart the QNX guest with the backend in test mode MODE
	local mode=$1 vhu=${2:-$CONF_VHU} i
	log "--- run $RUN: backend $(basename "$(dirname "$(dirname "$(dirname "$vhu")")")")/…/$(basename "$vhu"), VHOST_CAN_TEST_MODE='$mode'"
	scripts/run-qnx-guest.sh stop >> "$LOG" 2>&1
	sudo -n ip link set "$BUS" up
	: > "$RUNDIR/vhu-qnx.log"
	VHOST_CAN_TEST_MODE=$mode VHU=$vhu IMG=$IMG scripts/run-qnx-guest.sh start >> "$LOG" 2>&1 || setup_fail "QNX guest (run $RUN)"
	for i in $(seq 30); do qnx true 2>/dev/null && break; sleep 1; done
	if [ -n "$mode" ]; then grep -q "VHOST_CAN_TEST_MODE" "$RUNDIR/vhu-qnx.log" || setup_fail "backend did not take test mode '$mode' (is CONF_VHU built with patch 0004?)"; fi
	FEAT=$(st features)
	[ -n "$FEAT" ] || setup_fail "no hw.vtcan.0.features: driver not attached (run $RUN)"
	log "driver: $(drvlog | grep -o 'vtcan0: <VIRTIO CAN>.*' | tail -1)"
	log "negotiated features 0x$(printf '%x' "$FEAT")"
}
save_logs() { drvlog > "$OUT/driver-$RUN.log"; cp "$RUNDIR/vhu-qnx.log" "$OUT/backend-$RUN.log"; }
bit() { [ $(( ($1 >> $2) & 1 )) = 1 ]; }

# The bus-off check, shared by run A (must pass) and run D (must fail with the stock backend).
# Writes 4 cases with prefix P. A bus outage happens between frame 01 and frame 02.
busoff_case() {
	local P=$1 t b0 n0 b1 n1 flags send3 rc fl2 cap1
	t=$(now); b0=$(st busoff); n0=$(st tx_not_ok)
	cap_start "$P-before"
	rx_start "$P" 0x40 6
	q 'vcantool can0 send 111#01' >/dev/null
	sleep 0.3; cap_stop
	h sudo -n ip link set "$BUS" down
	q 'vcantool can0 send 111#02' >/dev/null
	sleep 0.5
	b1=$(st busoff); n1=$(st tx_not_ok); flags=$(q 'ifconfig can0' | head -1)
	send3=$(q 'vcantool can0 send 111#03'); rc=$?
	h sudo -n ip link set "$BUS" up
	verdict "$P.status-bit" "$t" "$( [ $((b1 - b0)) = 1 ] && [ $((n1 - n0)) = 1 ]; echo $?)" \
		"bus down: hw.vtcan.0.busoff $b0 -> $b1, tx_not_ok $n0 -> $n1 (want +1 each)"
	verdict "$P.link-down" "$t" "$( [[ $flags != *RUNNING* ]] && [ "$rc" != 0 ]; echo $?)" \
		"after bus-off: '$flags'; next send rc $rc: $(echo "$send3" | tr '\n' ' ')"
	t=$(now)
	cap_start "$P-after"
	q 'ifconfig can0 down; ifconfig can0 up' >/dev/null
	fl2=$(q 'ifconfig can0' | head -1)
	q 'vcantool can0 send 111#04' >/dev/null
	cap_stop; rx_stop
	cap1=$(cat "$OUT/cap-$P-before.log" "$OUT/cap-$P-after.log" | grep -c ' 111#')
	verdict "$P.recovery" "$t" "$( [[ $fl2 == *RUNNING* ]] && has "$OUT/cap-$P-after.log" ' 111#04' && ! has "$OUT/cap-$P-after.log" ' 111#0[23]'; echo $?)" \
		"after 'ifconfig can0 down up': '$fl2'; frame 04 on the host bus: $(grep -c ' 111#04' "$OUT/cap-$P-after.log"); frames 02/03 on the bus: $(grep -c ' 111#0[23]' "$OUT/cap-$P-after.log")"
	verdict "$P.error-frame" "$t" "$(has "$OUT/qnx-rx-$P.txt" 'ERROR  00000040'; echo $?)" \
		"QNX SocketCAN receiver (CAN_RAW_ERR_FILTER CAN_ERR_BUSOFF) got: $(tr '\n' '|' < "$OUT/qnx-rx-$P.txt")"
}

log "=== VIRTIO CAN conformance: devs-can-virtio on QNX 8.0, backend vhost-device-can in test modes"
log "repo $(git rev-parse --short HEAD 2>/dev/null || echo unknown)$(git diff --quiet 2>/dev/null || echo ' (with local changes)')"
[ -x "$CONF_VHU" ] || setup_fail "no backend at $CONF_VHU (run scripts/setup-host.sh)"
sudo -n true 2>/dev/null || setup_fail "needs passwordless sudo to take $BUS down and up"
command -v candump >/dev/null && command -v cansend >/dev/null || setup_fail "needs can-utils (candump, cansend)"
log "backend $(sha256sum "$CONF_VHU" | cut -c1-16), image $IMG"

# ================================= run A: default device ======================================
RUN=A; guest ""
q 'ifconfig can0 mtu 72 up' >/dev/null
busoff_case busoff
t=$(now); b0=$(st busoff)
cap_start busoff-control; rx_start busoff-control 0x40 3
for i in 1 2 3 4; do q "vcantool can0 send 112#0$i" >/dev/null; done
cap_stop; rx_stop; b1=$(st busoff)
verdict busoff.control "$t" "$( [ "$b0" = "$b1" ] && ! has "$OUT/qnx-rx-busoff-control.txt" ERROR && [ "$(grep -c ' 112#' "$OUT/cap-busoff-control.log")" = 4 ]; echo $?)" \
	"bus up: busoff $b0 -> $b1, error frames $(grep -c ERROR "$OUT/qnx-rx-busoff-control.txt"), frames on the bus $(grep -c ' 112#' "$OUT/cap-busoff-control.log")/4"

t=$(now)
verdict late-ack.control "$t" "$(! bit "$FEAT" 3; echo $?)" "device does not offer it: VIRTIO_CAN_F_LATE_TX_ACK (bit 3) negotiated: $(( (FEAT >> 3) & 1 ))"
t=$(now); i0=$(st tx_invalid)
cap_start rtr-control; r=$(q 'vcantool can0 send 123#R'); rc=$?; cap_stop; i1=$(st tx_invalid)
verdict rtr.control "$t" "$(! bit "$FEAT" 2 && [ $((i1 - i0)) = 1 ] && ! has "$OUT/cap-rtr-control.log" '123#R'; echo $?)" \
	"RTR not negotiated (bit 2 = $(( (FEAT >> 2) & 1 ))): send rc $rc ($r), tx_invalid $i0 -> $i1, on the bus: $(grep -c '123#R' "$OUT/cap-rtr-control.log")"
t=$(now); d0=$(st rx_dropped)
rx_start malformed-control 0 3
for id in 7E0 7E1 7E2 7E3 7E4 7E5 7E6 7E7 7E8 7E9; do h cansend "$BUS" "$id#0102"; done
rx_stop; d1=$(st rx_dropped)
verdict malformed-rx.control "$t" "$( [ "$(grep -c ' 7E[0-9] ' "$OUT/qnx-rx-malformed-control.txt")" = 10 ] && [ "$d0" = "$d1" ]; echo $?)" \
	"device not corrupting: $(grep -c ' 7E[0-9] ' "$OUT/qnx-rx-malformed-control.txt")/10 of ids 7E0-7E9 received, rx_dropped $d0 -> $d1"
save_logs

# ======================= run B: late Tx ack, RTR, malformed Rx buffers ========================
RUN=B; guest "late-ack,rtr,malformed-rx"
q 'ifconfig can0 mtu 72 up' >/dev/null
t=$(now)
verdict late-ack.negotiated "$t" "$(bit "$FEAT" 3; echo $?)" "VIRTIO_CAN_F_LATE_TX_ACK (bit 3) negotiated: $(( (FEAT >> 3) & 1 )), features 0x$(printf '%x' "$FEAT")"
t=$(now); o0=$(st tx_ok); k0=$(st tx_not_ok); f0=$(st tx_queue_full)
cap_start late-ack
fl=$(q 'vcantool can0 flood -n 40 -i 321'); o_early=$(st tx_ok)
for i in $(seq 50); do [ $(( $(st tx_ok) - o0 )) -ge 40 ] && break; sleep 0.1; done
cap_stop; o1=$(st tx_ok); k1=$(st tx_not_ok); f1=$(st tx_queue_full)
# payload byte 0 is the sequence number: the bus must carry 00..27 in order
seqs=$(grep ' 321#' "$OUT/cap-late-ack.log" | sed 's/.*#\(..\).*/\1/' | tr '\n' ' ')
want=$(for i in $(seq 0 39); do printf '%02X ' "$i"; done)
verdict late-ack.burst "$t" "$( [ "$seqs" = "$want" ] && [ $((o1 - o0)) = 40 ] && [ "$k0" = "$k1" ] && [ "$f0" = "$f1" ]; echo $?)" \
	"40 frames (more than the 32 Txq slots, so the software queue is used): on the bus in order: $( [ "$seqs" = "$want" ] && echo yes || echo "no ($seqs)"); tx_ok +$((o1 - o0)), tx_not_ok +$((k1 - k0)), tx_queue_full +$((f1 - f0)); sender: $fl"
# The device holds each Tx 20 ms before marking it used and handles one at a time, so the 40
# frames reach the bus over >= 39 x 20 ms; and when the sender returns, most are not yet acked.
span=$(grep ' 321#' "$OUT/cap-late-ack.log" | sed -n '1s/^(\([0-9.]*\)).*/\1/p;$s/^(\([0-9.]*\)).*/\1/p' | tr '\n' ' ' | awk '{printf "%.3f", $2 - $1}')
verdict late-ack.delay-observed "$t" "$( [ "$(echo "${span:-0} >= 0.75" | bc)" = 1 ] && [ $((o_early - o0)) -lt 40 ]; echo $?)" \
	"first to last frame on the bus: ${span:-?} s (want >= 0.75 s for 40 acks held 20 ms each); tx_ok when the sender returned: +$((o_early - o0)) of 40, so completions came later"
t=$(now)
verdict rtr.negotiated "$t" "$(bit "$FEAT" 2; echo $?)" "VIRTIO_CAN_F_RTR_FRAMES (bit 2) negotiated: $(( (FEAT >> 2) & 1 ))"
t=$(now); cap_start rtr-tx; r=$(q 'vcantool can0 send 123#R'); rc=$?; cap_stop
verdict rtr.tx "$t" "$( [ "$rc" = 0 ] && has "$OUT/cap-rtr-tx.log" ' 123#R'; echo $?)" \
	"QNX sent 123#R (rc $rc); on the host bus: $(grep '123#' "$OUT/cap-rtr-tx.log" | awk '{print $3}' | tr '\n' ' ')"
t=$(now); rx_start rtr-rx 0 3; h cansend "$BUS" 124#R; rx_stop
verdict rtr.rx "$t" "$(grep -q ' 124 RTR\[' "$OUT/qnx-rx-rtr-rx.txt"; echo $?)" \
	"host sent 124#R; QNX received: $(tr '\n' '|' < "$OUT/qnx-rx-rtr-rx.txt")"
t=$(now); d0=$(st rx_dropped); r0=$(st rx_ok)
rx_start malformed 0 3
for id in 7E0 7E1 7E2 7E3 7E4 7E5 7E6 7E7 7E8 7E9; do h cansend "$BUS" "$id#0102"; done
rx_stop; d1=$(st rx_dropped); r1=$(st rx_ok)
got=$(grep -o ' 7E[0-9] ' "$OUT/qnx-rx-malformed.txt" | tr -d ' ' | tr '\n' ' ')
verdict malformed-rx.dropped "$t" "$( [ "$got" = "7E0 7E4 7E7 7E9 " ] && [ $((d1 - d0)) = 6 ]; echo $?)" \
	"QNX received ids: $got(want 7E0 7E4 7E7 7E9); rx_dropped +$((d1 - d0)) (want 6: short used length, classic length 9, undefined flag, msg_type TX, RTR+FD, FD length 65)"
dl=$(drvlog)
verdict malformed-rx.bogus-used-id "$t" "$(echo "$dl" | grep -q 'bogus Rxq used id 71' && [[ $got == *"7E4 7E7 7E9"* ]]; echo $?)" \
	"device reported used id 71 (Rxq has 64): driver log '$(echo "$dl" | grep -o 'bogus Rxq used id [0-9]*' | head -1)', frames after it still received: $( [[ $got == *"7E4 7E7 7E9"* ]] && echo yes || echo no)"
verdict malformed-rx.rtr-negotiated "$t" "$(grep -q ' 7E7 RTR\[' "$OUT/qnx-rx-malformed.txt"; echo $?)" \
	"RTR negotiated: id 7E7 with the RTR flag is delivered as RTR: $(grep ' 7E7 ' "$OUT/qnx-rx-malformed.txt")"
save_logs

# =========================== run C: classic-only device, backend death ========================
RUN=C; guest "no-fd,malformed-rx"
t=$(now); m=$(q 'ifconfig can0 mtu 72' ); mrc=$?; q 'ifconfig can0 up' >/dev/null
verdict classic-only.negotiated "$t" "$(! bit "$FEAT" 1 && [ "$mrc" != 0 ]; echo $?)" \
	"VIRTIO_CAN_F_CAN_FD (bit 1) negotiated: $(( (FEAT >> 1) & 1 )); 'ifconfig can0 mtu 72' rc $mrc: $m"
t=$(now); cap_start classic-only; r=$(q 'vcantool can0 send 7AA##0102'); rc=$?; q 'vcantool can0 send 7AB#01' >/dev/null; cap_stop
verdict classic-only.fd-refused "$t" "$( [ "$rc" != 0 ] && ! has "$OUT/cap-classic-only.log" '7AA#' && has "$OUT/cap-classic-only.log" '7AB#01'; echo $?)" \
	"FD send rc $rc ($r); FD frame on the bus: $(grep -c '7AA#' "$OUT/cap-classic-only.log"); classic frame on the bus: $(grep -c '7AB#01' "$OUT/cap-classic-only.log")"
t=$(now); d0=$(st rx_dropped)
rx_start rtr-unneg 0 3; h cansend "$BUS" 7E7#0102; h cansend "$BUS" 7E0#0102; rx_stop; d1=$(st rx_dropped)
verdict malformed-rx.rtr-unnegotiated "$t" "$(! has "$OUT/qnx-rx-rtr-unneg.txt" ' 7E7 ' && has "$OUT/qnx-rx-rtr-unneg.txt" ' 7E0 ' && [ $((d1 - d0)) = 1 ]; echo $?)" \
	"RTR not negotiated: RTR-flagged 7E7 received: $(grep -c ' 7E7 ' "$OUT/qnx-rx-rtr-unneg.txt"), good 7E0 received: $(grep -c ' 7E0 ' "$OUT/qnx-rx-rtr-unneg.txt"), rx_dropped +$((d1 - d0))"

t=$(now); n0=$(drvlog | grep -c 'timed out')
q 'ifconfig can0 down; ifconfig can0 up' >/dev/null; fl=$(q 'ifconfig can0' | head -1)
n1=$(drvlog | grep -c 'timed out')
verdict ctrl.control "$t" "$( [ "$n0" = "$n1" ] && [[ $fl == *RUNNING* ]]; echo $?)" \
	"backend alive: down/up gives no control timeout (log lines $n0 -> $n1), '$fl'"
t=$(now); vpid=$(cat "$RUNDIR/vhu-qnx.pid")
h kill -STOP "$vpid"
t0=$(now); r=$(timeout 20 "${QSSH[@]}" 'ifconfig can0 down; echo rc=$?' 2>&1); d=$(echo "$(now) - $t0" | bc)
h kill -KILL "$vpid"
sleep 0.5
alive=$(q 'uname -sr'); dl=$(drvlog); t1=$(now); up=$(q 'ifconfig can0 up; echo rc=$?'); d2=$(echo "$(now) - $t1" | bc); fl=$(q 'ifconfig can0' | head -1)
verdict ctrl.backend-dies "$t" "$(echo "$dl" | grep -q 'control request 0x0202 timed out' && [ "$(echo "$d < 5" | bc)" = 1 ] && [[ $alive == QNX* ]] && [ "$(echo "$d2 < 2" | bc)" = 1 ] && [[ $fl != *RUNNING* ]]; echo $?)" \
	"backend stopped then killed during STOP: driver log '$(echo "$dl" | grep -o 'control request 0x0202 timed out' | head -1)'; 'ifconfig can0 down' returned in $(printf '%.1f' "$d") s ($r); guest still answers ($alive); later 'ifconfig can0 up' returned in $(printf '%.2f' "$d2") s ($up), link '$fl'"
save_logs

# ============================ run D: stock backend (negative control) ==========================
if [ -n "$STOCK_VHU" ]; then
	RUN=D; guest "" "$STOCK_VHU"
	q 'ifconfig can0 mtu 72 up' >/dev/null
	t=$(now); b0=$(st busoff)
	busoff_case stock >/dev/null
	b1=$(st busoff)
	# the run-A check must fail here: the stock backend sets bit 2, the driver (per spec) reads bit 0
	r=$(grep -P '^stock\.status-bit\t' "$CASES" | cut -f2)
	sed -i '/^stock\./d' "$CASES"
	verdict busoff.stock-backend-control "$t" "$( [ "$r" = FAIL ] && [ "$b0" = "$b1" ]; echo $?)" \
		"unpatched backend: the busoff.status-bit check came out $r (must FAIL); busoff $b0 -> $b1"
	save_logs
else
	log "run D skipped (set STOCK_VHU to an unpatched vhost-device-can to run it)"
fi

scripts/run-qnx-guest.sh stop >> "$LOG" 2>&1
python3 scripts/vehicle_check.py junit "$CASES" "$OUT/junit.xml" virtio-can-conformance | tee -a "$LOG"
P=$(grep -c $'\tPASS\t' "$CASES"); F=$(grep -c $'\tFAIL\t' "$CASES")
{
	echo "# VIRTIO CAN conformance run $(basename "$OUT")"
	echo
	echo "devs-can-virtio on QNX 8.0 (x86_64 QEMU guest), vhost-device-can with backend/patches/0001-0005."
	echo "Repo $(git rev-parse --short HEAD 2>/dev/null || echo unknown). **$P passed, $F failed.**"
	echo
	echo "| case | verdict | evidence |"
	echo "|---|---|---|"
	awk -F'\t' '{gsub(/\|/, "\\|", $4); printf "| %s | %s | %s |\n", $1, $2, $4}' "$CASES"
} > "$OUT/summary.md"
log "=== $P passed, $F failed -> $OUT"
[ "$F" = 0 ]
