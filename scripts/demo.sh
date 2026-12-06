#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Live demo: a QNX 8 guest (devs-can-virtio.so) and a Linux guest (virtio_can)
# exchange classic and FD frames on one virtual CAN bus. Each step prints the
# command it runs; everything is also logged to $VC_BUILD/logs/demo-<time>.log.
#
#   usage: scripts/demo.sh            (PAUSE=3 waits 3 s between steps, for recording)
#
# Starts both guests if needed. Takes about a minute.
set -euo pipefail
cd "$(dirname "$0")/.."
: "${VC_BUILD:=$HOME/vc-build}"
: "${QNX_KEY:=$VC_BUILD/keys/vc_qnx}"
: "${QNX_PORT:=2240}"
: "${BUS:=vcbus0}"
: "${PAUSE:=0}"
mkdir -p "$VC_BUILD/logs"
LOG=$VC_BUILD/logs/demo-$(date +%Y%m%d-%H%M%S).log
B=$'\e[1m'; C=$'\e[36m'; G=$'\e[32m'; N=$'\e[0m'
say()  { printf '\n%s== %s%s\n' "$B" "$*" "$N" | tee -a "$LOG"; [ "$PAUSE" = 0 ] || sleep "$PAUSE"; }
qnx()  { ssh -q -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=5 \
             -i "$QNX_KEY" -p "$QNX_PORT" root@127.0.0.1 "$*"; }
lnx()  { scripts/run-linux-guest.sh sh "$*" | tr -d '\r'; }
show() {  # show WHERE CMD: print the prompt and command, run it in that guest
	local where=$1; shift
	printf '%s%s#%s %s\n' "$C" "$where" "$N" "$*" | tee -a "$LOG"
	"$where" "$@" 2>&1 | tee -a "$LOG" || true
}

say "0. Setup: one host vcan bus, two guests, one vhost-device-can backend each"
qst=$(scripts/run-qnx-guest.sh status); lst=$(scripts/run-linux-guest.sh status)
case $qst in *"qnx-qemu running"*"vhu-qnx running"*) ;; *) scripts/run-qnx-guest.sh start >> "$LOG" 2>&1 ;; esac
case $lst in *"lnx-qemu running"*"vhu-lnx running"*) ;; *) scripts/run-linux-guest.sh start >> "$LOG" 2>&1 ;; esac
for i in $(seq 30); do
	qnx 'slay -f vcantool >/dev/null 2>&1; ifconfig can0 mtu 72 up' >/dev/null 2>&1 && \
	    qnx 'ifconfig can0' 2>/dev/null | grep "UP.*mtu 72" >/dev/null && break
	sleep 2
done
printf '%shost#%s ip -br link show %s\n' "$C" "$N" "$BUS" | tee -a "$LOG"
ip -br link show "$BUS" | tee -a "$LOG"
printf '%shost#%s backends and VMs\n' "$C" "$N" | tee -a "$LOG"
ps -eo pid,args | grep -E "[v]host-device-can|[q]emu-system.*-name vc-" | \
    sed -E "s|$HOME|~|g; s|(-name [^ ]+).*|\1 ...|" | tee -a "$LOG"

say "1. QNX 8: our driver attached the virtio CAN PCI function and registered can0"
show qnx 'uname -sr'
show qnx 'pidin -p io-sock arg | tail -1'
show qnx 'slog2info | grep "vtcan0:" | head -2'   # attach messages (present after a fresh boot)
show qnx 'ifconfig can0 | head -1'
show qnx 'sysctl hw.vtcan.0.features hw.vtcan.0.irq hw.vtcan.0.rx_buffers hw.vtcan.0.tx_slots'

say "2. Linux: the stock virtio_can driver on the same bus"
show lnx 'uname -r; ip link show can0 | head -1'

say "3. QNX -> Linux: one classic and one 64-byte FD frame"
lnx 'setsid vcantool can0 dump -n 2 -t 10 > /tmp/demo-dump.txt 2>&1 < /dev/null &' >/dev/null
sleep 1
show qnx 'vcantool can0 send 123#DEADBEEF01020304'
show qnx 'vcantool can0 send 456##000102030405060708090A0B0C0D0E0F101112131415161718191A1B1C1D1E1F202122232425262728292A2B2C2D2E2F303132333435363738393A3B3C3D3E3F'
sleep 1
show lnx 'cat /tmp/demo-dump.txt'

say "4. Linux -> QNX: the same the other way"
qnx '(vcantool can0 dump -n 2 -t 10 > /tmp/demo-dump.txt 2>&1 < /dev/null &)'
sleep 1
show lnx 'vcantool can0 send 18FEF100#1122334455667788'
show lnx 'vcantool can0 send 7A0##CAFEF00DCAFEF00DCAFEF00DCAFEF00DCAFEF00DCAFEF00DCAFEF00DCAFEF00D'
sleep 1
show qnx 'cat /tmp/demo-dump.txt'

say "5. Round trip QNX -> Linux -> QNX, 2000 frames (Linux echoes id 0x300 as 0x301)"
lnx 'setsid vcantool can0 echo -i 300 -t 5 > /dev/null 2>&1 < /dev/null &' >/dev/null
sleep 1
show qnx 'vcantool can0 ping -n 2000 -i 300'
sleep 6

say "6. 100,000 sequence-numbered frames QNX -> Linux, checked for loss and reordering"
lnx 'setsid vcantool can0 check -n 100000 -i 200 -t 5 > /tmp/demo-check.txt 2>&1 < /dev/null &' >/dev/null
sleep 1
show qnx 'vcantool can0 flood -n 100000 -i 200'
for i in $(seq 30); do lnx 'ps | grep "[v]cantool can0 check" >/dev/null && echo busy || echo done' | grep done >/dev/null && break; sleep 1; done
show lnx 'cat /tmp/demo-check.txt'

say "7. QNX driver counters"
show qnx 'sysctl hw.vtcan.0 | grep -E "rx_ok|rx_dropped|tx_ok|tx_queue_full|interrupts"'

printf '\n%sDemo done.%s Log: %s\n' "$G" "$N" "${LOG/#$HOME/\~}" | tee -a "$LOG"
