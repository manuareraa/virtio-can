#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Start (or stop) the QNX 8 guest with a virtio-can device backed by
# vhost-device-can on a host vcan bus. Every step is logged to $LOG.
#   usage: run-qnx-guest.sh start|stop|status
set -euo pipefail
: "${VC_BUILD:=$HOME/vc-build}"                       # QEMU install, image, run dir
: "${QEMU:=$VC_BUILD/qemu-inst/bin/qemu-system-x86_64}"
: "${VHU:=$HOME/vc-src/vhost-device/target/release/vhost-device-can}"
: "${IMG:=$VC_BUILD/qnxvm/output}"                    # mkqnximage output dir
: "${BUS:=vcbus0}"                                     # host vcan interface
: "${SSH_PORT:=2240}"
: "${RAM:=1G}"
RUN=$VC_BUILD/run; mkdir -p "$RUN"
LOG=${LOG:-$RUN/run-qnx-guest.log}
log() { echo "$(date "+%F %T") $*" | tee -a "$LOG"; }

stop() {
	if [ -S "$RUN/qnx-mon.sock" ] && [ -f "$RUN/qnx-qemu.pid" ] && kill -0 "$(cat "$RUN/qnx-qemu.pid")" 2>/dev/null; then
		log "stopping QEMU pid $(cat "$RUN/qnx-qemu.pid") via monitor"
		qpid=$(cat "$RUN/qnx-qemu.pid")
		echo quit | socat - "UNIX-CONNECT:$RUN/qnx-mon.sock" >/dev/null 2>&1 || true
		# wait for exit so the ssh forward port is free for the next start
		for i in $(seq 40); do kill -0 "$qpid" 2>/dev/null || break; sleep 0.25; done
		if kill -0 "$qpid" 2>/dev/null; then log "QEMU still alive, sending TERM"; kill "$qpid" || true; sleep 1; fi
	fi
	if [ -f "$RUN/vhu-qnx.pid" ] && kill -0 "$(cat "$RUN/vhu-qnx.pid")" 2>/dev/null; then
		log "stopping vhost-device-can pid $(cat "$RUN/vhu-qnx.pid")"
		vpid=$(cat "$RUN/vhu-qnx.pid")
		kill "$vpid" || true
		for i in $(seq 20); do kill -0 "$vpid" 2>/dev/null || break; sleep 0.25; done
	fi
	rm -f "$RUN/qnx-qemu.pid" "$RUN/vhu-qnx.pid" "$RUN"/qnx.sock*
}

case "${1:-}" in
stop)   stop; exit 0 ;;
status) for p in qnx-qemu vhu-qnx; do f=$RUN/$p.pid; [ -f "$f" ] && kill -0 "$(cat "$f")" 2>/dev/null && echo "$p running pid $(cat "$f")" || echo "$p stopped"; done; exit 0 ;;
start)  ;;
*)      echo "usage: $0 start|stop|status" >&2; exit 2 ;;
esac

log "=== start QNX guest (bus $BUS, ssh 127.0.0.1:$SSH_PORT)"
stop
if ! ip link show "$BUS" >/dev/null 2>&1; then
	log "creating host vcan $BUS (sudo)"
	sudo ip link add "$BUS" type vcan
	sudo ip link set "$BUS" mtu 72      # CAN FD
	sudo ip link set up "$BUS"
fi
log "host bus: $(ip -br link show "$BUS")"
log "vhost-device-can: $VHU"
# own session: a signal to the caller's process group (e.g. timeout) must not kill the backend
setsid "$VHU" -s "$RUN/qnx.sock" -d "$BUS" -c 1 >> "$RUN/vhu-qnx.log" 2>&1 &
echo $! > "$RUN/vhu-qnx.pid"
for i in $(seq 50); do [ -S "$RUN/qnx.sock0" ] && break; sleep 0.1; done
[ -S "$RUN/qnx.sock0" ] || { log "ERROR: vhost-user socket not created"; exit 1; }
log "QEMU: $("$QEMU" --version | head -1)"
: > "$RUN/qnx-serial.log"
"$QEMU" -name vc-qnx -enable-kvm -cpu host -smp 2 -m "$RAM" \
	-object memory-backend-memfd,id=mem,size="$RAM",share=on -numa node,memdev=mem \
	-kernel "$IMG/ifs.bin" -drive file="$IMG/disk-qemu.vmdk",if=ide,id=drv0 \
	-netdev user,id=n0,hostfwd=tcp:127.0.0.1:"$SSH_PORT"-:22 -device virtio-net-pci,netdev=n0 \
	-chardev socket,id=can0,path="$RUN/qnx.sock0" \
	-device vhost-user-test-device-pci,chardev=can0,virtio-id=36,num_vqs=3,config_size=16 \
	-display none -serial file:"$RUN/qnx-serial.log" \
	-monitor unix:"$RUN/qnx-mon.sock",server,nowait \
	-pidfile "$RUN/qnx-qemu.pid" -daemonize >> "$RUN/qemu-qnx.log" 2>&1 \
	|| { log "ERROR: QEMU did not start: $(tail -1 "$RUN/qemu-qnx.log")"; exit 1; }
log "QEMU pid $(cat "$RUN/qnx-qemu.pid"); waiting for \"Startup complete\""
for i in $(seq 120); do grep -q "Startup complete" "$RUN/qnx-serial.log" && break; sleep 0.5; done
grep -q "Startup complete" "$RUN/qnx-serial.log" || { log "ERROR: guest did not finish startup"; exit 1; }
log "guest up: ssh -i $VC_BUILD/keys/vc_qnx -p $SSH_PORT root@127.0.0.1"
