#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Virtual-vehicle CI scenario: a third-party CANopen stack (CANopenNode via CANopenLinux,
# Apache-2.0; source unchanged, built with a force-included compat header) runs as the "ECU" on the QNX 8.0 guest over io-sock SocketCAN and
# devs-can-virtio. The Linux guest runs the same stack as the tester (node 1, CiA 309 gateway
# driven by cocomm). A capture of the shared bus on the host is the neutral, timestamped observer
# that every assertion is evaluated on (scripts/vehicle_check.py). It is taken with
# scripts/cancap.py, which prints candump-format lines but on the monotonic clock: the WSL2 host's
# wall clock is stepped by time sync (seen: 2.4 s backwards mid-case), which candump's wall-clock
# timestamps cannot survive.
#
#   usage: scripts/ci-vehicle.sh
#
# Cases (each has a negative control that must FAIL, proving the check can fail):
#   nmt-start   tester sends NMT start -> ECU heartbeat reports operational within 150 ms;
#               heartbeat period (100 ms) max gap <= 150 ms.     control: NMT start to node 5
#   sdo         10 random write/read round trips of 0x1006 match; every SDO answered <= 100 ms.
#                                                                 control: write read-only 0x1000
#   hb-loss     tester heartbeat stops -> ECU sends EMCY 0x8130 within 300 ms consumer time
#               + 100 ms and drops to pre-operational.             control: heartbeat keeps running
#   recovery    ECU's CAN link down for 2 s (stand-in for bus-off: a virtual bus has no error
#               frames) -> off the bus during the outage, heartbeats resume <= 1000 ms after
#               it in pre-operational. The failed sends latch a CAN TX error in the stack's
#               error register, which (by CANopenNode's design) only a communication reset
#               clears, so the tester sends NMT reset communication and the ECU must boot up
#               and return to operational.                      control: no NMT command sent
#   ecu-restart ECU process killed (SIGKILL) under a respawn loop -> tester's heartbeat consumer
#               reports the loss (EMCY 0x8130), one boot-up, operational again with stored
#               parameters and no NMT command, tester clears the error, tester heartbeat never
#               stops. Pass/fail and counts only, no restart time.  control: no respawn loop
#   rt-load     every QNX vCPU runs a busy loop at priority 15; ECU at priority 25 (above the
#               load) keeps heartbeat max gap <= 150 ms.        control: ECU at default 10
#
# Output: results/<UTC time>-vehicle/ with run.log (every command and its output), one raw
# bus capture (candump-*.log, candump text format) per case, the ECU and tester logs, junit.xml and summary.md.
# Exit codes: 0 all pass, 1 a case or control failed, 2 setup problem.
set -uo pipefail
cd "$(dirname "$0")/.."
REPO=$(pwd)
: "${VC_BUILD:=$HOME/vc-build}"
: "${QNX_KEY:=$VC_BUILD/keys/vc_qnx}"
: "${QNX_PORT:=2240}"
: "${BUS:=vcbus0}"
: "${CO_BUILD:=$VC_BUILD/vehicle/build}"         # canopend.qnx-x86_64 (make -C compat/qnx)
: "${QNX_SDP:=$HOME/qnx800}"                     # QNX SDP 8.0 install (only to build canopend)
ECU=4; TESTER=1; HB_MS=100; CONSUMER_MS=300
LOAD_PRIO=15; ECU_PRIO_OK=25; ECU_PRIO_BAD=10
OUT=results/$(date -u +%Y%m%dT%H%M%SZ)-vehicle
mkdir -p "$OUT"
LOG=$OUT/run.log
CASES=$OUT/cases.tsv; : > "$CASES"
log() { echo "$(date -u "+%F %T.%3NZ") $*" | sed "s|$HOME|~|g" | tee -a "$LOG"; }
qnx() { ssh -q -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=5 \
            -i "$QNX_KEY" -p "$QNX_PORT" root@127.0.0.1 "$@"; }
lnx() { scripts/run-linux-guest.sh sh "$*" | tr -d '\r'; }
co() {  # co "4 read 0x1017 0 u16": CiA 309 command through the tester's gateway, colours removed
	local r; r=$(lnx "cocomm \"$*\" 2>&1" | sed 's/\x1b\[[0-9;]*m//g' | grep -v '^$')
	echo "  cocomm \"$*\" -> $r" | tee -a "$LOG" >/dev/null; printf '%s\n' "$r"
}
check() { python3 scripts/vehicle_check.py "$@"; }
now() { python3 scripts/cancap.py --now; }   # monotonic, same scale as the captures
setup_fail() { log "SETUP: $*"; exit 2; }

CAP=""; T0=0; T1=0   # T0/T1: monotonic time when the capture was surely running
cap_start() { python3 scripts/cancap.py "$BUS" > "$OUT/candump-$1.log" 2>&1 & CAP=$!; sleep 0.3; T0=$(now); }
cap_stop() { T1=$(now); sleep 0.3; [ -n "$CAP" ] && kill "$CAP" 2>/dev/null; wait "$CAP" 2>/dev/null; CAP=""; }
cleanup() {
	cap_stop
	qnx 'touch /tmp/ecu-stop; for p in $(cat /tmp/vehicle-hogs.pids 2>/dev/null); do kill $p; done; rm -f /tmp/vehicle-hogs.pids; slay -f canopend; sleep 1.5; slay -f canopend' >/dev/null 2>&1 || true
	lnx 'p=$(pidof canopend); [ -n "$p" ] && kill $p' >/dev/null 2>&1 || true
}
trap cleanup EXIT

# record NAME VERDICT START_TIME MESSAGE
record() { local s; s=$(echo "$(now) - $3" | bc); printf '%s\t%s\t%.3f\t%s\n' "$1" "$2" "$s" "$4" >> "$CASES"; log "$2 $1: $4"; }
# expect_pass NAME START CMD...: the check must pass (exit 0).
# expect_fail NAME START REASON CMD...: a negative control. The check must fail (exit 1, not 2 =
# test error) and its message must contain REASON, so it cannot pass by failing for another reason.
expect_pass() { local n=$1 t=$2 o; shift 2; o=$("$@" 2>&1 | tr '\n\t' '  '); local rc=${PIPESTATUS[0]}; printf '    %s\n' "$o" >> "$LOG"
	if [ "$rc" = 0 ]; then record "$n" PASS "$t" "$o"; else record "$n" FAIL "$t" "$o"; fi; }
expect_fail() { local n=$1 t=$2 why=$3 o; shift 3; o=$("$@" 2>&1 | tr '\n\t' '  '); local rc=${PIPESTATUS[0]}; printf '    %s\n' "$o" >> "$LOG"
	if [ "$rc" = 1 ] && [[ $o == *"$why"* ]]; then record "$n" PASS "$t" "check failed as it must: $o"
	else record "$n" FAIL "$t" "negative control did not fail as expected (rc $rc, wanted \"$why\"): $o"; fi; }

ecu_start() {  # ecu_start PRIO [RT_PRIO]: (re)start the ECU on QNX
	local rt=${2:+-p $2}
	qnx "slay -f canopend >/dev/null 2>&1; sleep 0.5; cd /tmp; (on -p $1 ./canopend $rt -i $ECU -s /tmp/od4- can0 >> /tmp/ecu.log 2>&1 &)"
	log "+ ECU: on -p $1 canopend $rt -i $ECU -s /tmp/od4- can0"
}
ecu_state() {  # print the ECU's last heartbeat state byte seen in 0.4 s
	timeout 0.4 candump -x "$BUS,$(printf '%03X' $((0x700 + ECU))):7FF" 2>/dev/null | tail -1 | awk '{print $NF}'
}
wait_state() {  # wait_state 05|7F [seconds]
	local i; for i in $(seq $((${2:-4} * 2))); do [ "$(ecu_state)" = "$1" ] && return 0; sleep 0.1; done; return 1
}

log "=== virtual-vehicle CI: ECU = CANopenNode on QNX (node $ECU), tester = CANopenNode on Linux (node $TESTER)"
log "repo $(git rev-parse --short HEAD 2>/dev/null || echo unknown)$(git diff --quiet 2>/dev/null || echo ' (with local changes)')"

# --- setup ------------------------------------------------------------------------------------
if [ ! -x "$CO_BUILD/canopend.qnx-x86_64" ]; then
	log "building canopend for QNX (make -C compat/qnx qnx)"
	[ -n "${QNX_HOST:-}" ] || . "$QNX_SDP/qnxsdp-env.sh" >/dev/null || setup_fail "cannot source $QNX_SDP/qnxsdp-env.sh (set QNX_SDP)"
	make -C compat/qnx qnx OUT="$CO_BUILD" >> "$LOG" 2>&1 || setup_fail "QNX build failed (see $LOG)"
fi
case $(scripts/run-qnx-guest.sh status) in *"qnx-qemu running"*"vhu-qnx running"*) ;; *) log "starting QNX guest"; scripts/run-qnx-guest.sh start >> "$LOG" 2>&1 || setup_fail "QNX guest" ;; esac
case $(scripts/run-linux-guest.sh status) in *"lnx-qemu running"*"vhu-lnx running"*) ;; *) log "starting Linux guest"; scripts/run-linux-guest.sh start >> "$LOG" 2>&1 || setup_fail "Linux guest" ;; esac
ready=0
for i in $(seq 30); do qnx 'ifconfig can0 mtu 72 up; ifconfig can0' 2>/dev/null | grep "UP.*mtu 72" >/dev/null && { ready=1; break; }; sleep 2; done
[ $ready = 1 ] || setup_fail "QNX can0 not up with mtu 72"
lnx 'ip link show can0' | grep "UP.*mtu 72" >/dev/null || setup_fail "Linux can0 not up with mtu 72"
lnx 'which canopend cocomm' | grep -c bin/ | grep -q 2 || setup_fail "tester binaries missing in the Linux guest; rebuild it with:
  EXTRA_BINS=\"$CO_BUILD/canopend.linux-x86_64 $CO_BUILD/cocomm.linux-x86_64\" scripts/build-linux-guest.sh && scripts/run-linux-guest.sh start"
NCPU=$(qnx 'pidin info' | grep -c '^Processor')
log "QNX: $(qnx 'uname -sr'), $NCPU vCPUs; Linux: $(lnx 'uname -r')"
qnx 'touch /tmp/ecu-stop; slay -f canopend >/dev/null 2>&1; sleep 1.5; slay -f canopend >/dev/null 2>&1; rm -f /tmp/ecu-stop'   # stops a respawn loop left by an aborted run; a running binary cannot be overwritten
scp -q -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -i "$QNX_KEY" -P "$QNX_PORT" \
	"$CO_BUILD/canopend.qnx-x86_64" root@127.0.0.1:/tmp/canopend || setup_fail "copy canopend to QNX"
log "ECU binary: $(sha256sum "$CO_BUILD/canopend.qnx-x86_64" | cut -c1-16) canopend.qnx-x86_64"

log "+ tester: canopend -i $TESTER -c local-/tmp/CO_command_socket can0"
lnx "p=\$(pidof canopend); [ -n \"\$p\" ] && kill \$p; sleep 0.5; rm -f /tmp/od1-* /tmp/tester.log; setsid canopend -i $TESTER -s /tmp/od1- -c local-/tmp/CO_command_socket can0 > /tmp/tester.log 2>&1 < /dev/null &" >/dev/null
sleep 1
co "$TESTER w 0x1017 0 u16 $HB_MS" | grep -q OK || setup_fail "tester gateway not answering"

# Fresh ECU: set heartbeat producer and consumer, store them, restart, check they persisted.
t=$(now)
qnx 'rm -f /tmp/od4-* /tmp/ecu.log'
ecu_start 10; sleep 1.5
co "$ECU w 0x1017 0 u16 $HB_MS" >/dev/null
co "$ECU w 0x1016 1 u32 $(printf '0x%04X%04X' $TESTER $CONSUMER_MS)" >/dev/null
co "$ECU w 0x1010 1 vs save" | grep -q OK || setup_fail "ECU did not store parameters"
ecu_start 10; sleep 1.5
r1017=$(co "$ECU r 0x1017 0 u16" | awk '{print $NF}'); r1016=$(co "$ECU r 0x1016 1 u32" | awk '{print $NF}')
r1001=$(co "$ECU r 0x1001 0 u8" | awk '{print $NF}')
if [ "$r1017" = "$HB_MS" ] && [ "$((r1016))" = "$(( (TESTER << 16) | CONSUMER_MS ))" ] && [ "$r1001" = 0 ] && wait_state 05; then
	record setup.restart PASS "$t" "parameters stored on QNX survived an ECU restart (0x1017=$r1017, 0x1016:1=$r1016), error register 0, ECU operational"
else
	record setup.restart FAIL "$t" "after restart 0x1017=$r1017 0x1016:1=$r1016 0x1001=$r1001 state=$(ecu_state)"
	setup_fail "ECU not in a clean operational state"
fi

# --- 1. NMT start + heartbeat period ------------------------------------------------------------
log "--- case nmt-start"
co "$ECU preop" >/dev/null; wait_state 7F || log "warning: ECU not pre-operational"
t=$(now); cap_start nmt-start-control
co "5 start" >/dev/null; sleep 0.5
cap_stop; expect_fail nmt-start.negative-control "$t" "NMT start went only to node(s) [5]" check nmt-start "$OUT/candump-nmt-start-control.log" $ECU 150
t=$(now); cap_start nmt-start
co "$ECU start" >/dev/null; sleep 3
cap_stop; expect_pass nmt-start "$t" check nmt-start "$OUT/candump-nmt-start.log" $ECU 150
expect_pass nmt-start.hb-period "$t" check hb-period "$OUT/candump-nmt-start.log" $ECU 150 "$T0" "$T1"

# --- 2. SDO round trip ------------------------------------------------------------------------
log "--- case sdo"
t=$(now); cap_start sdo; bad=0
for i in $(seq 10); do
	v=$(( (RANDOM << 15 | RANDOM) & 0x7FFFFFFF ))
	co "$ECU w 0x1006 0 u32 $v" | grep -q OK || bad=$((bad + 1))
	r=$(co "$ECU r 0x1006 0 u32" | awk '{print $NF}'); [ "$r" = "$v" ] || bad=$((bad + 1))
done
co "$ECU w 0x1006 0 u32 0" >/dev/null
cap_stop
if [ $bad = 0 ]; then record sdo.values PASS "$t" "10 random values written to 0x1006 and read back equal"
else record sdo.values FAIL "$t" "$bad of 20 SDO transfers failed or mismatched"; fi
expect_pass sdo.rtt "$t" check sdo-rtt "$OUT/candump-sdo.log" $ECU 100 21   # 10 writes + 10 reads + reset
t=$(now)
r=$(co "$ECU w 0x1000 0 u32 0x12345678")
case $r in *0x06010002*) record sdo.negative-control PASS "$t" "write to read-only 0x1000 refused as it must: $r" ;;
           *) record sdo.negative-control FAIL "$t" "write to read-only 0x1000 not refused: $r" ;; esac

# --- 3. heartbeat loss ------------------------------------------------------------------------
log "--- case hb-loss"
t=$(now); cap_start hb-loss-control
sleep 1.2
cap_stop; expect_fail hb-loss.negative-control "$t" "no EMCY 0x8130" check hb-loss "$OUT/candump-hb-loss-control.log" $ECU $TESTER $CONSUMER_MS 100
t=$(now); cap_start hb-loss
co "$TESTER w 0x1017 0 u16 0" >/dev/null; sleep 1.2
cap_stop; expect_pass hb-loss "$t" check hb-loss "$OUT/candump-hb-loss.log" $ECU $TESTER $CONSUMER_MS 100
co "$TESTER w 0x1017 0 u16 $HB_MS" >/dev/null; sleep 0.5; co "$ECU start" >/dev/null; wait_state 05 || log "warning: ECU not operational after hb-loss"

# --- 4. bus outage -> recovery ------------------------------------------------------------------
# recovery_run NAME SEND_START(0/1)
recovery_run() {
	cap_start "$1"
	local a b
	# QNX prints a marker right after each link change; the host stamps each marker as it arrives.
	# The DOWN stamp is at or after the real link-down, the UP stamp at or after the real link-up.
	local a="" b="" line
	while read -r line; do
		case "$line" in DOWN*) a=$(now) ;; UP*) b=$(now) ;; esac
	done < <(qnx 'ifconfig can0 down && echo DOWN && sleep 2 && ifconfig can0 up && echo UP' 2>&1)
	[ -n "$a" ] && [ -n "$b" ] || log "warning: link down/up markers missing (down '$a', up '$b')"
	sleep 1
	[ "$2" = 1 ] && co "$ECU reset comm" >/dev/null
	sleep 1
	cap_stop
	echo "${a:-0} ${b:-0}"
}
log "--- case recovery"
t=$(now); w=$(recovery_run recovery-control 0)
expect_fail recovery.negative-control "$t" "no NMT command was sent" check recovery "$OUT/candump-recovery-control.log" $ECU $w 1000
co "$ECU reset comm" >/dev/null; wait_state 05 || log "warning: ECU not operational after recovery control"
t=$(now); w=$(recovery_run recovery 1)
expect_pass recovery "$t" check recovery "$OUT/candump-recovery.log" $ECU $w 1000

# --- 5. ECU process crash -> supervised restart ---------------------------------------------------
# The ECU runs under a minimal respawn loop of ours (QNX's own supervisors, SLM and HAM, are not in
# this image). The case kills the ECU process with SIGKILL and checks on the bus capture that the
# tester's heartbeat consumer reports the loss, the restarted ECU boots up and returns to operational
# with its stored parameters and no NMT command, the tester clears the error, and the tester's own
# heartbeat never stops. Pass/fail and counts only: no restart time is measured or published (the
# restart path runs QNX components). Control: the same kill with no supervisor must FAIL.
ecu_supervised() {  # start the ECU under the respawn loop (1 s back-off between restarts)
	qnx "touch /tmp/ecu-stop; slay -f canopend >/dev/null 2>&1; sleep 1.5; slay -f canopend >/dev/null 2>&1; rm -f /tmp/ecu-stop; cat > /tmp/ecu-supervisor.sh" <<-EOF
		while [ ! -f /tmp/ecu-stop ]; do
			on -p 10 ./canopend -i $ECU -s /tmp/od4- can0 >> /tmp/ecu.log 2>&1
			echo "supervisor: canopend exited, restarting" >> /tmp/ecu.log
			sleep 1
		done
	EOF
	qnx 'cd /tmp; (sh /tmp/ecu-supervisor.sh > /dev/null 2>&1 &)'
	log "+ ECU: canopend -i $ECU under /tmp/ecu-supervisor.sh (respawn loop)"
}
supervisor_stop() { qnx 'touch /tmp/ecu-stop; slay -f canopend >/dev/null 2>&1; sleep 1.5; slay -f canopend >/dev/null 2>&1; true'; }
# restart_run NAME SUPERVISED(0/1): prints "KILL_T T1": the host time taken right after the kill
# returned, and the capture end (runs in a subshell, so T1 must be passed back)
restart_run() {
	local k
	{
		if [ "$2" = 1 ]; then ecu_supervised; else ecu_start 10; fi
		wait_state 05 6 || log "warning: ECU not operational before the kill"
		co "$TESTER w 0x1016 1 u32 $(printf '0x%04X%04X' $ECU $CONSUMER_MS)"   # tester watches the ECU
		sleep 0.5
		cap_start "$1"; sleep 1
		n=$(qnx 'slay -s KILL canopend >/dev/null 2>&1; echo $?'); k=$(now)   # QNX slay exits with the number it killed
		[ "$n" = 1 ] || k=0                                                    # 0 tells the check the kill failed
		sleep 3
		cap_stop
		co "$TESTER w 0x1016 1 u32 0"
	} > /dev/null
	echo "$k $T1"
}
log "--- case ecu-restart"
t=$(now); read -r k t1 <<< "$(restart_run ecu-restart-control 0)"; [ -n "$t1" ] || { k=0; t1=0; }   # a failed run must not shift the arguments
expect_fail ecu-restart.negative-control "$t" "went silent after the kill and sent no boot-up" check ecu-restart "$OUT/candump-ecu-restart-control.log" $ECU $TESTER "$k" 150 "$t1"
t=$(now); read -r k t1 <<< "$(restart_run ecu-restart 1)"; [ -n "$t1" ] || { k=0; t1=0; }
expect_pass ecu-restart "$t" check ecu-restart "$OUT/candump-ecu-restart.log" $ECU $TESTER "$k" 150 "$t1"
supervisor_stop

# --- 6. priority plan under CPU load ------------------------------------------------------------
# load_run NAME ECU_PRIO: restart the ECU at ECU_PRIO, then 5 s of one busy loop per vCPU at
# LOAD_PRIO. The controlling shell runs at 40 so it can always stop the load.
load_run() {
	ecu_start "$2" "$(( $2 + 1 ))"; wait_state 05 6 || log "warning: ECU not operational before load"
	cap_start "$1"
	# The script is copied first and run from a file: the busy loops starve sshd, so a shell that
	# read its script through ssh (sh -s) could never reach the line that stops them.
	qnx "cat > /tmp/vehicle-load.sh" <<-EOF
		pids=""; i=0
		while [ \$i -lt $NCPU ]; do on -p ${LOAD_PRIO}r sh -c 'while :; do :; done' & pids="\$pids \$!"; i=\$((i + 1)); done
		echo "\$pids" > /tmp/vehicle-hogs.pids
		echo "load: $NCPU busy loops at prio $LOAD_PRIO:\$pids"
		sleep 5
		n=0; for p in \$pids; do kill -0 \$p 2>/dev/null && n=\$((n + 1)); done
		echo "load: \$n busy loops still running at the end"
		kill \$pids; rm -f /tmp/vehicle-hogs.pids
	EOF
	local out; out=$(qnx "on -p 40 sh /tmp/vehicle-load.sh" 2>&1)
	cap_stop
	printf '%s\n' "$out" >> "$LOG"
	# check only this run's output, not the accumulated log
	printf '%s\n' "$out" | grep -q "load: $NCPU busy loops still running" || log "warning: not all busy loops ran for the whole window"
	sleep 0.5
	local left; left=$(qnx "pidin arg | grep -c 'while :; do'" | tr -d '\r')
	[ "${left:-0}" -le 1 ] || log "warning: $((left - 1)) busy loops may be left behind on QNX (pidin arg)"
}
log "--- case rt-load"
t=$(now); load_run rt-load "$ECU_PRIO_OK"
expect_pass rt-load "$t" check hb-period "$OUT/candump-rt-load.log" $ECU 150 "$T0" "$T1"
t=$(now); load_run rt-load-control "$ECU_PRIO_BAD"
expect_fail rt-load.negative-control "$t" "FAIL hb-period" check hb-period "$OUT/candump-rt-load-control.log" $ECU 150 "$T0" "$T1"

# --- report -----------------------------------------------------------------------------------
qnx 'slay -f canopend; sleep 0.3; cat /tmp/ecu.log' > "$OUT/ecu-qnx.log" 2>&1
lnx 'cat /tmp/tester.log' > "$OUT/tester-linux.log" 2>&1
check junit "$CASES" "$OUT/junit.xml" | tee -a "$LOG"; [ "${PIPESTATUS[0]}" = 0 ] || setup_fail "junit.xml not written"
nfail=$(awk -F'\t' '$2 != "PASS"' "$CASES" | wc -l)
{
	echo "# Virtual-vehicle CI run"
	echo
	echo "Generated by scripts/ci-vehicle.sh. ECU: CANopenNode (CANopenLinux f1348d4, source unchanged) on QNX 8.0 over io-sock"
	echo "and devs-can-virtio, node $ECU. Tester: the same stack on Linux, node $TESTER. All times are from the host's bus capture (monotonic clock)"
	echo "of $BUS. A negative control passes when its check fails, as it must."
	echo
	echo "| test | verdict | details |"
	echo "|---|---|---|"
	awk -F'\t' '{ gsub(/\|/, "/", $4); printf "| %s | %s | %s |\n", $1, $2, $4 }' "$CASES"
	echo
	echo "Result: $(wc -l < "$CASES") tests, $nfail failed."
} > "$OUT/summary.md"
log "=== done: $OUT ($nfail failed)"
cat "$OUT/summary.md"
[ "$nfail" = 0 ]
