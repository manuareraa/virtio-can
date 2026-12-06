#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Start (or stop) the Linux peer guest with a virtio-can device backed by its
# own vhost-device-can instance on the same host vcan bus as the QNX guest.
# Every step is logged to $LOG.
#   usage: run-linux-guest.sh start|stop|status|sh 'command'
set -euo pipefail
: "${VC_BUILD:=$HOME/vc-build}"
: "${QEMU:=$VC_BUILD/qemu-inst/bin/qemu-system-x86_64}"
: "${VHU:=$HOME/vc-src/vhost-device/target/release/vhost-device-can}"
: "${IMG:=$VC_BUILD/linuxvm}"                        # bzImage + initramfs.cpio.gz
: "${BUS:=vcbus0}"
: "${SH_PORT:=2341}"                                  # guest command shell, host 127.0.0.1 only
: "${RAM:=512M}"
RUN=$VC_BUILD/run; mkdir -p "$RUN"
LOG=${LOG:-$RUN/run-linux-guest.log}
log() { echo "$(date "+%F %T") $*" | tee -a "$LOG"; }

stop() {
	if [ -S "$RUN/lnx-mon.sock" ] && [ -f "$RUN/lnx-qemu.pid" ] && kill -0 "$(cat "$RUN/lnx-qemu.pid")" 2>/dev/null; then
		qpid=$(cat "$RUN/lnx-qemu.pid")
		log "stopping QEMU pid $qpid via monitor"
		echo quit | socat - "UNIX-CONNECT:$RUN/lnx-mon.sock" >/dev/null 2>&1 || true
		for i in $(seq 40); do kill -0 "$qpid" 2>/dev/null || break; sleep 0.25; done
		if kill -0 "$qpid" 2>/dev/null; then log "QEMU still alive, sending TERM"; kill "$qpid" || true; sleep 1; fi
	fi
	if [ -f "$RUN/vhu-lnx.pid" ] && kill -0 "$(cat "$RUN/vhu-lnx.pid")" 2>/dev/null; then
		vpid=$(cat "$RUN/vhu-lnx.pid")
		log "stopping vhost-device-can pid $vpid"
		kill "$vpid" || true
		for i in $(seq 20); do kill -0 "$vpid" 2>/dev/null || break; sleep 0.25; done
	fi
	rm -f "$RUN/lnx-qemu.pid" "$RUN/vhu-lnx.pid" "$RUN"/lnx.sock*
}

case "${1:-}" in
stop)   stop; exit 0 ;;
status) for p in lnx-qemu vhu-lnx; do f=$RUN/$p.pid; [ -f "$f" ] && kill -0 "$(cat "$f")" 2>/dev/null && echo "$p running pid $(cat "$f")" || echo "$p stopped"; done; exit 0 ;;
sh)     shift; printf '%s\nexit\n' "$*" | nc -w 120 127.0.0.1 "$SH_PORT"; exit $? ;;
start)  ;;
*)      echo "usage: $0 start|stop|status|sh 'command'" >&2; exit 2 ;;
esac

stop
log "=== start Linux guest (bus $BUS, shell 127.0.0.1:$SH_PORT)"
if ! ip link show "$BUS" >/dev/null 2>&1; then
	log "creating host vcan $BUS (sudo)"
	sudo modprobe vcan
	sudo ip link add dev "$BUS" type vcan
	sudo ip link set "$BUS" mtu 72 up
fi
log "host bus: $(ip -br link show "$BUS")"
# own session: a signal to the caller's process group (e.g. timeout) must not kill the backend
setsid "$VHU" -s "$RUN/lnx.sock" -d "$BUS" -c 1 >> "$RUN/vhu-lnx.log" 2>&1 &
echo $! > "$RUN/vhu-lnx.pid"
for i in $(seq 50); do [ -S "$RUN/lnx.sock0" ] && break; sleep 0.1; done
[ -S "$RUN/lnx.sock0" ] || { log "ERROR: vhost-user socket not created"; exit 1; }
log "QEMU: $("$QEMU" --version | head -1); kernel $(file -b "$IMG/bzImage" | grep -o 'version [^ ]*')"
: > "$RUN/lnx-serial.log"
"$QEMU" -name vc-linux -enable-kvm -cpu host -smp 2 -m "$RAM" \
	-object memory-backend-memfd,id=mem,size="$RAM",share=on -numa node,memdev=mem \
	-kernel "$IMG/bzImage" -initrd "$IMG/initramfs.cpio.gz" \
	-append "console=ttyS0 quiet panic=-1" \
	-netdev user,id=n0,hostfwd=tcp:127.0.0.1:"$SH_PORT"-:23 -device virtio-net-pci,netdev=n0 \
	-chardev socket,id=vhu0,path="$RUN/lnx.sock0" \
	-device vhost-user-test-device-pci,chardev=vhu0,virtio-id=36,num_vqs=3,config_size=16 \
	-display none -serial file:"$RUN/lnx-serial.log" \
	-monitor unix:"$RUN/lnx-mon.sock",server,nowait \
	-pidfile "$RUN/lnx-qemu.pid" -daemonize >> "$RUN/qemu-lnx.log" 2>&1 \
	|| { log "ERROR: QEMU did not start: $(tail -1 "$RUN/qemu-lnx.log")"; exit 1; }
log "QEMU pid $(cat "$RUN/lnx-qemu.pid"); waiting for LINUX-GUEST-READY"
for i in $(seq 120); do grep -q "LINUX-GUEST-READY" "$RUN/lnx-serial.log" && break; sleep 0.5; done
grep -q "LINUX-GUEST-READY" "$RUN/lnx-serial.log" || { log "ERROR: guest did not come up"; exit 1; }
grep -E "^(can0|kmsg):" "$RUN/lnx-serial.log" | while read -r l; do log "guest $l"; done
log "guest up: $0 sh 'command'"
