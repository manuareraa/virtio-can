#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Measure the virtio-can demo bus: QNX 8 guest (devs-can-virtio.so) and Linux
# guest (virtio_can) on one host vcan bus. Every command and its full output is
# logged under results/<UTC timestamp>/; summary.md is generated from those logs.
#
#   usage: scripts/metrics.sh [quick]
#     quick: 100k-frame streams and 2000 pings instead of 1M and 10000
#
# Starts both guests if they are not running (scripts/run-*-guest.sh).
set -euo pipefail
cd "$(dirname "$0")/.."
REPO=$PWD
: "${VC_BUILD:=$HOME/vc-build}"
: "${QNX_KEY:=$VC_BUILD/keys/vc_qnx}"
: "${QNX_PORT:=2240}"
: "${BUS:=vcbus0}"
: "${VHU_SRC:=$HOME/vc-src/vhost-device}"
: "${PACED_FPS:=20000}"      # Linux -> QNX stream rate; probes: no loss to 30k classic, FD lost 0.1% at 30k
STREAM_N=1000000; PING_N=10000
[ "${1:-}" = quick ] && { STREAM_N=100000; PING_N=2000; }

OUT=$REPO/results/$(date -u +%Y%m%dT%H%M%SZ)
mkdir -p "$OUT"
LOG=$OUT/metrics.log
log() { echo "$(date -u "+%F %T")Z $*" | tee -a "$LOG"; }

qnx() {  # run a command in the QNX guest
	ssh -q -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=5 \
	    -i "$QNX_KEY" -p "$QNX_PORT" root@127.0.0.1 "$*"
}
lnx() {  # run a command in the Linux guest
	scripts/run-linux-guest.sh sh "$*" | tr -d '\r'
}
# step NAME WHERE CMD: run CMD in a guest, save output to NAME.txt and the log
step() {
	local name=$1 where=$2; shift 2
	log "[$name] $where: $*"
	"$where" "$@" > "$OUT/$name.txt" 2>&1 || true
	sed "s/^/    /" "$OUT/$name.txt" | tee -a "$LOG"
}

log "=== virtio-can metrics -> ${OUT#$REPO/} (streams $STREAM_N frames, pings $PING_N)"

# --- guests ---------------------------------------------------------------
qst=$(scripts/run-qnx-guest.sh status); lst=$(scripts/run-linux-guest.sh status)
# a guest counts as up only if both its QEMU and its vhost-device-can backend run
case $qst in *"qnx-qemu running"*"vhu-qnx running"*) ;; *) log "QNX guest not running: starting it"; scripts/run-qnx-guest.sh start | tee -a "$LOG" ;; esac
case $lst in *"lnx-qemu running"*"vhu-lnx running"*) ;; *) log "Linux guest not running: starting it"; scripts/run-linux-guest.sh start | tee -a "$LOG" ;; esac
# can0 appears once io-sock has loaded devs-can-virtio.so; FD needs mtu 72 (reset on every boot)
for i in $(seq 30); do
	qnx 'slay -f vcantool >/dev/null 2>&1; ifconfig can0 mtu 72 up' >/dev/null 2>&1 && \
	    qnx 'ifconfig can0' 2>/dev/null | grep "UP.*mtu 72" >/dev/null && break
	sleep 2
done
qnx 'ifconfig can0 | head -1' 2>&1 | grep "UP.*mtu 72" >/dev/null || { log "ERROR: QNX can0 is not up with mtu 72"; exit 1; }
lnx 'ip link show can0' | grep "UP.*mtu 72" >/dev/null || { log "ERROR: Linux can0 is not up with mtu 72"; exit 1; }
lnx 'for p in $(ps | grep "[v]cantool" | awk "{print \$1}"); do kill $p; done' >/dev/null || true
log "both guests up, can0 up with mtu 72 on each"

# --- environment ----------------------------------------------------------
{
	echo "driver commit: $(git -C "$REPO" rev-parse --short HEAD)$(git -C "$REPO" diff --quiet || echo ' (dirty)')"
	echo "backend: vhost-device-can $(git -C "$VHU_SRC" rev-parse --short HEAD 2>/dev/null || echo unknown) ($(git -C "$VHU_SRC" log -1 --format=%s 2>/dev/null || true))"
	echo "qemu: $("$VC_BUILD/qemu-inst/bin/qemu-system-x86_64" --version | head -1)"
	echo "host: $(uname -sr), $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | sed 's/^ //'), $(nproc) cpus"
	echo "host bus: $(ip -d link show "$BUS" | tr -s ' ' | head -2 | tr '\n' ' ')"
	echo "qnx guest: $(qnx 'uname -a') | $(qnx 'ifconfig can0 | head -1')"
	echo "linux guest: $(lnx 'uname -r') | $(lnx 'ip link show can0 | head -1')"
} > "$OUT/env.txt" 2>&1
sed "s/^/    /" "$OUT/env.txt" | tee -a "$LOG"
step sysctl-before qnx 'sysctl hw.vtcan.0'

# --- round trip -----------------------------------------------------------
# ping sends id 0x300 and waits for 0x301 from the peer's echo (1 s timeout per frame).
ping_pair() {  # NAME PINGER ECHOER FD
	local name=$1 pinger=$2 echoer=$3 fd=${4:-}
	if [ "$echoer" = qnx ]; then
		qnx '(vcantool can0 echo -i 300 -t 5 > /dev/null 2>&1 < /dev/null &)'
	else
		lnx 'setsid vcantool can0 echo -i 300 -t 5 > /dev/null 2>&1 < /dev/null &' >/dev/null
	fi
	sleep 1
	step "$name-warmup" "$pinger" "vcantool can0 ping -n 20 -i 300 $fd"
	grep -q "lost 0 mismatched 0" "$OUT/$name-warmup.txt" || { log "ERROR: warm-up ping failed, stopping"; exit 1; }
	step "$name" "$pinger" "vcantool can0 ping -n $PING_N -i 300 $fd"
	sleep 6   # echoer exits after 5 s idle
}
ping_pair rtt-linux-to-qnx-classic lnx qnx
ping_pair rtt-linux-to-qnx-fd64    lnx qnx --fd
ping_pair rtt-qnx-to-linux-classic qnx lnx
ping_pair rtt-qnx-to-linux-fd64    qnx lnx --fd

# --- streams: sequence-numbered frames, checked for loss/reorder/dup -------
stream() {  # NAME SENDER RECEIVER RATE FD
	local name=$1 tx=$2 rx=$3 rate=$4 fd=${5:-}
	if [ "$rx" = qnx ]; then
		qnx "(vcantool can0 check -n $STREAM_N -i 200 -t 5 > /tmp/$name.txt 2>&1 < /dev/null &)"
	else
		lnx "setsid vcantool can0 check -n $STREAM_N -i 200 -t 5 > /tmp/$name.txt 2>&1 < /dev/null &" >/dev/null
	fi
	local before=0
	[ "$rx" = qnx ] && before=$(qnx 'sysctl -n hw.vtcan.0.rx_ok')
	sleep 1
	step "$name-tx" "$tx" "vcantool can0 flood -n $STREAM_N -i 200 -r $rate $fd"
	# wait for the checker to finish (it exits 5 s after the last frame)
	for i in $(seq 60); do
		if [ "$rx" = qnx ]; then r=$(qnx 'pidin ar | grep -q "[v]cantool can0 check" && echo busy || echo done'); \
		else r=$(lnx 'ps | grep -q "[v]cantool can0 check" && echo busy || echo done'); fi
		[ "$r" = done ] && break; sleep 2
	done
	log "[$name-rx] $rx: check result"
	"$rx" "cat /tmp/$name.txt" > "$OUT/$name-rx.txt" 2>&1 || true
	# frames the QNX driver took off the Rx virtqueue during this stream (includes nothing else:
	# no other traffic runs at the same time)
	[ "$rx" = qnx ] && echo "driver: rx_ok delta $(( $(qnx 'sysctl -n hw.vtcan.0.rx_ok') - before ))" >> "$OUT/$name-rx.txt"
	sed "s/^/    /" "$OUT/$name-rx.txt" | tee -a "$LOG"
}
stream stream-linux-to-qnx-classic lnx qnx "$PACED_FPS"
stream stream-linux-to-qnx-fd64    lnx qnx "$PACED_FPS" --fd
stream stream-qnx-to-linux-classic qnx lnx 0
stream stream-qnx-to-linux-fd64    qnx lnx 0 --fd

# --- limit: unpaced Linux -> QNX (no flow control on CAN; expect loss) ------
N_SAVE=$STREAM_N; STREAM_N=100000
stream limit-linux-to-qnx-unpaced lnx qnx 0
STREAM_N=$N_SAVE

step sysctl-after qnx 'sysctl hw.vtcan.0'

# --- summary --------------------------------------------------------------
val() { grep -o "$2 [0-9.]*" "$OUT/$1.txt" | head -1 | awk '{print $NF}'; }
{
	echo "# virtio-can metrics, $(basename "$OUT")"
	echo
	echo "Generated by \`scripts/metrics.sh${1:+ $1}\` from the raw logs in this directory."
	echo
	echo '```'; cat "$OUT/env.txt"; echo '```'
	echo
	echo "## Round trip (ping -> peer echo -> back), $PING_N frames each"
	echo
	echo "| Direction | Frame | ok | lost | mismatched | p50 µs | p99 µs | p99.9 µs | max µs |"
	echo "|---|---|---|---|---|---|---|---|---|"
	for n in linux-to-qnx-classic linux-to-qnx-fd64 qnx-to-linux-classic qnx-to-linux-fd64; do
		f=rtt-$n
		echo "| ${n%-*} | ${n##*-} | $(val $f ok) | $(val $f lost) | $(val $f mismatched) | $(val $f p50) | $(val $f p99) | $(val $f p999) | $(val $f max) |"
	done
	echo
	echo "## Streams (sequence-numbered, checked for loss, reorder, duplicates, corruption)"
	echo
	echo "| Stream | Frames | Sender rate target | Sent fps | Reached QNX driver | Received by app | Lost | Reordered | Duplicates | Corrupt | Receive fps |"
	echo "|---|---|---|---|---|---|---|---|---|---|---|"
	for n in stream-linux-to-qnx-classic stream-linux-to-qnx-fd64 stream-qnx-to-linux-classic stream-qnx-to-linux-fd64 limit-linux-to-qnx-unpaced; do
		tgt=$(grep -o "target [0-9]*" "$OUT/$n-tx.txt" | awk '{print $2}'); [ "$tgt" = 0 ] && tgt=unpaced
		sent=$(grep -o "= [0-9]* frames/s" "$OUT/$n-tx.txt" | awk '{print $2}')
		rfps=$(grep -o "= [0-9]* frames/s" "$OUT/$n-rx.txt" | awk '{print $2}')
		echo "| $n | $(val $n-rx expected) | $tgt | $sent | $(val $n-rx delta || true) | $(val $n-rx received) | $(val $n-rx lost) | $(val $n-rx reordered) | $(val $n-rx duplicates) | $(val $n-rx corrupt) | $rfps |"
	done
	echo
	echo "## QNX driver counters (hw.vtcan.0), change over the run"
	echo
	echo "| Counter | Before | After | Delta |"
	echo "|---|---|---|---|"
	for c in interrupts rx_ok rx_dropped tx_ok tx_queue_full tx_not_ok tx_invalid busoff; do
		b=$(grep "\.$c:" "$OUT/sysctl-before.txt" | awk '{print $2}')
		a=$(grep "\.$c:" "$OUT/sysctl-after.txt" | awk '{print $2}')
		echo "| $c | $b | $a | $(( ${a:-0} - ${b:-0} )) |"
	done
} > "$OUT/summary.md"
log "summary: ${OUT#$REPO/}/summary.md"
cat "$OUT/summary.md"
