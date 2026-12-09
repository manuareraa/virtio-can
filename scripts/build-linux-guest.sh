#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Build the Linux peer guest for the virtio-can demo: a kernel.org stable kernel
# with the upstream virtio CAN driver built in (CONFIG_CAN_VIRTIO_CAN=y) and a
# tiny busybox initramfs carrying a static vcantool. Every step is logged to $LOG.
#   usage: build-linux-guest.sh
# EXTRA_BINS="path ..." adds more static binaries to /bin in the initramfs
# (scripts/ci-vehicle.sh uses it for the CANopen tester: canopend, cocomm).
# The kernel driver is only built and run here; its source is not read or used
# by this project (see CLEANROOM.md).
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
: "${KVER:=7.3.8}"
: "${VC_SRC:=$HOME/vc-src}"
: "${VC_BUILD:=$HOME/vc-build}"
: "${BUSYBOX:=/bin/busybox}"                           # statically linked (Ubuntu busybox-static)
: "${JOBS:=$(nproc)}"
: "${EXTRA_BINS:=}"
KSRC=$VC_SRC/linux-$KVER
OUT=$VC_BUILD/linuxvm
mkdir -p "$VC_BUILD/logs" "$OUT"
LOG=${LOG:-$VC_BUILD/logs/build-linux-guest-$(date +%Y%m%d-%H%M%S).log}
log() { echo "$(date "+%F %T") $*" | tee -a "$LOG"; }
run() { log "+ $*"; "$@" >> "$LOG" 2>&1 || { log "ERROR: '$*' failed (see $LOG)"; exit 1; }; }

log "=== build Linux $KVER guest into $OUT"
if [ ! -d "$KSRC" ]; then
	mkdir -p "$VC_SRC/linux-dl"; cd "$VC_SRC/linux-dl"
	MAJ=${KVER%%.*}
	run curl -sSfO "https://cdn.kernel.org/pub/linux/kernel/v$MAJ.x/linux-$KVER.tar.xz"
	run curl -sSfO "https://cdn.kernel.org/pub/linux/kernel/v$MAJ.x/sha256sums.asc"
	grep " linux-$KVER.tar.xz\$" sha256sums.asc | sha256sum -c - >> "$LOG" 2>&1 \
		|| { log "ERROR: sha256 mismatch for linux-$KVER.tar.xz"; exit 1; }
	log "sha256 OK for linux-$KVER.tar.xz"
	run tar -C "$VC_SRC" -xf "linux-$KVER.tar.xz"
fi

cd "$KSRC"
if [ ! -f .config ] || ! grep -q '^CONFIG_CAN_VIRTIO_CAN=y' .config; then
	run make defconfig
	run make kvm_guest.config
	run ./scripts/config -e CAN -e CAN_RAW -e CAN_DEV -e CAN_NETLINK -e CAN_VCAN \
		-e CAN_VIRTIO_CAN -e VIRTIO -e VIRTIO_PCI -e DEVTMPFS -e DEVTMPFS_MOUNT -e BLK_DEV_INITRD
	run make olddefconfig
fi
for o in CAN CAN_RAW CAN_VIRTIO_CAN VIRTIO_PCI; do
	grep -q "^CONFIG_$o=y" .config || { log "ERROR: CONFIG_$o is not =y"; exit 1; }
done
log "kernel config has CAN, CAN_RAW, CAN_VIRTIO_CAN, VIRTIO_PCI built in"
run make -j"$JOBS" bzImage
run cp arch/x86/boot/bzImage "$OUT/bzImage"

run make -C "$REPO/tools/vcantool" linux
TOOL=$REPO/tools/vcantool/vcantool.linux-x86_64
file "$TOOL" | grep -q "statically linked" || { log "ERROR: vcantool is not static"; exit 1; }
file "$BUSYBOX" | grep -q "statically linked" || { log "ERROR: $BUSYBOX is not static (apt install busybox-static)"; exit 1; }

R=$OUT/initramfs-root
rm -rf "$R"; mkdir -p "$R"/{bin,sbin,dev,proc,sys,tmp,etc}
cp "$BUSYBOX" "$R/bin/busybox"
for a in sh ip ifconfig mount udhcpc nc setsid poweroff timeout cat echo sleep grep ls dmesg ps kill wc; do
	ln -s busybox "$R/bin/$a"
done
cp "$TOOL" "$R/bin/vcantool"
for b in $EXTRA_BINS; do
	file "$b" | grep -q "statically linked" || { log "ERROR: $b is not static"; exit 1; }
	n=$(basename "$b"); n=${n%.linux-x86_64}
	cp "$b" "$R/bin/$n"; log "extra binary: /bin/$n ($(stat -c %s "$b") bytes)"
done
cat > "$R/init" <<'EOF'
#!/bin/sh
# virtio-can Linux peer: bring up can0 and offer a command shell on TCP 23
# (reachable only through QEMU user-net hostfwd on the host's 127.0.0.1).
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev 2>/dev/null
ip link set lo up
ip link set eth0 up && udhcpc -q -n -i eth0 -s /bin/true >/dev/null 2>&1
ip addr add 10.0.2.15/24 dev eth0 2>/dev/null
if ip link show can0 >/dev/null 2>&1; then
	ip link set can0 mtu 72 && ip link set can0 up
	echo "can0: $(ip link show can0 | head -1)"
else
	echo "can0: MISSING"
fi
dmesg | grep -i -E "virtio.?can" | sed 's/^/kmsg: /'
echo "LINUX-GUEST-READY"
setsid nc -ll -p 23 -e /bin/sh &
exec setsid sh -c 'exec sh </dev/ttyS0 >/dev/ttyS0 2>&1'
EOF
chmod +x "$R/init"
(cd "$R" && find . | cpio -o -H newc 2>/dev/null | gzip -9) > "$OUT/initramfs.cpio.gz"
log "initramfs: $(stat -c %s "$OUT/initramfs.cpio.gz") bytes; kernel: $(stat -c %s "$OUT/bzImage") bytes"
log "done; start it with scripts/run-linux-guest.sh start"
