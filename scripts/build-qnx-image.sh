#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Build the QNX 8.0 x86_64 QEMU guest image used by the virtio-can demo:
# a stock mkqnximage image whose io-sock also loads mods-can.so (qnx/socketcan)
# and devs-can-virtio.so (this repo), plus vcantool in /system/bin.
# Every step is logged to $LOG.
#   usage: build-qnx-image.sh            (needs QNX SDP 8.0; sources qnxsdp-env.sh)
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
: "${QNX_SDP:=$HOME/qnx800}"                          # QNX SDP 8.0 install
: "${SOCKETCAN_DIR:=$HOME/vc-src/socketcan}"         # github.com/qnx/socketcan checkout (scripts/setup-host.sh)
: "${VC_BUILD:=$HOME/vc-build}"
: "${IMGDIR:=$VC_BUILD/qnxvm}"                        # mkqnximage working dir (output/ inside)
: "${KEY:=$VC_BUILD/keys/vc_qnx}"                     # throwaway test key for root ssh into the guest
mkdir -p "$VC_BUILD/logs"
LOG=${LOG:-$VC_BUILD/logs/build-qnx-image-$(date +%Y%m%d-%H%M%S).log}
log() { echo "$(date "+%F %T") $*" | tee -a "$LOG"; }
run() { log "+ $*"; "$@" >> "$LOG" 2>&1 || { log "ERROR: '$*' failed (see $LOG)"; exit 1; }; }

log "=== build QNX guest image in $IMGDIR (repo $REPO)"
# shellcheck disable=SC1091
source "$QNX_SDP/qnxsdp-env.sh" > /dev/null
log "qcc: $(qcc -V 2>&1 | head -1 || true)"

DRV=$REPO/driver/can-virtio/nto/x86_64/dll/devs-can-virtio.so
MODS=$SOCKETCAN_DIR/lib/can/nto/x86_64/dll/mods-can.so
TOOL=$REPO/tools/vcantool/vcantool.qnx-x86_64
[ -f "$MODS" ] || run make -C "$SOCKETCAN_DIR/lib/can"
run make -C "$REPO/driver/can-virtio" SOCKETCAN_DIR="$SOCKETCAN_DIR"
run make -C "$REPO/tools/vcantool" SOCKETCAN_DIR="$SOCKETCAN_DIR" qnx   # rebuilds only if vcantool.c changed
for f in "$DRV" "$MODS" "$TOOL"; do
	[ -f "$f" ] || { log "ERROR: missing $f"; exit 1; }
	log "input: $f ($(stat -c %s "$f") bytes, sha256 $(sha256sum "$f" | cut -c1-16))"
done

if [ ! -f "$KEY" ]; then
	mkdir -p "$(dirname "$KEY")"
	run ssh-keygen -q -t ed25519 -N "" -C vc-qnx-test -f "$KEY"
fi

mkdir -p "$IMGDIR/local/snippets"
cd "$IMGDIR"
log "writing local/snippets/system_files.custom and definitions.custom"
cat > local/snippets/system_files.custom <<EOF
[perms=0755] lib/dll/mods-can.so=$MODS
[perms=0755] lib/dll/devs-can-virtio.so=$DRV
[perms=0755] bin/vcantool=$TOOL
EOF
cat > local/snippets/definitions.custom <<'EOF'
#define __IOSOCK_OPTIONS__ -m /system/lib/dll/mods-can.so -d /system/lib/dll/devs-can-virtio.so
EOF
if [ ! -f local/options ]; then
	run mkqnximage --noprompt --type=qemu --arch=x86_64 --hostname=qnxecu --ip=dhcp \
		--ram=1G --cpu=2 --ssh-ident="$KEY.pub" --build
else
	run mkqnximage --noprompt --build
fi
log "image: $(ls -l output/ifs.bin output/disk-qemu.vmdk | awk '{print $5, $9}' | tr '\n' ' ')"
log "done; start it with scripts/run-qnx-guest.sh start (IMG=$IMGDIR/output)"
