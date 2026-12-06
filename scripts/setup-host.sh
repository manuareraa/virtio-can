#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# One-time host setup for the virtio-can demo on Ubuntu 24.04 (x86_64, KVM).
# Builds the pinned backend pieces and fetches the pinned sources:
#   - QEMU 11.1.4 from the release tarball (sha256 checked) -> $VC_BUILD/qemu-inst
#   - rust-vmm vhost-device at ff9c679 + backend/patches/*.patch -> vhost-device-can
#   - qnx/socketcan at 6e86ea4 (Apache-2.0 lib/can, used to build the QNX driver)
# Steps already done are skipped, so it is safe to re-run. Every step and its
# output go to $VC_BUILD/logs/setup-host-<time>.log.
#
#   usage: scripts/setup-host.sh [--no-qemu] [--no-backend] [--no-socketcan]
#
# Not done here: QNX SDP 8.0 (install it with the QNX Software Center under
# your own myQNX licence, default $HOME/qnx800) and the guest images
# (scripts/build-qnx-image.sh, scripts/build-linux-guest.sh).
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
: "${VC_BUILD:=$HOME/vc-build}"
: "${VC_SRC:=$HOME/vc-src}"
: "${JOBS:=$(nproc)}"
QEMU_VER=11.1.4
QEMU_SHA256=2ec793f6eb71425797906837e05f7539df2ba580810d5bcfcbb06f2dc9b07458
VHOST_URL=https://github.com/rust-vmm/vhost-device
VHOST_REV=ff9c679
SOCKETCAN_URL=https://github.com/qnx/socketcan
SOCKETCAN_REV=6e86ea4
DO_QEMU=1; DO_BACKEND=1; DO_SOCKETCAN=1
for a in "$@"; do
	case $a in
	--no-qemu) DO_QEMU=0 ;; --no-backend) DO_BACKEND=0 ;; --no-socketcan) DO_SOCKETCAN=0 ;;
	*) echo "usage: $0 [--no-qemu] [--no-backend] [--no-socketcan]" >&2; exit 2 ;;
	esac
done

mkdir -p "$VC_BUILD/logs" "$VC_SRC"
LOG=$VC_BUILD/logs/setup-host-$(date +%Y%m%d-%H%M%S).log
log() { echo "$(date "+%F %T") $*" | tee -a "$LOG"; }
run() { log "+ $*"; "$@" >> "$LOG" 2>&1 || { log "ERROR: '$*' failed (see $LOG)"; exit 1; }; }
log "=== virtio-can host setup (VC_BUILD=$VC_BUILD VC_SRC=$VC_SRC)"
log "host: $(uname -sr); $(. /etc/os-release && echo "$PRETTY_NAME")"
[ -e /dev/kvm ] || log "WARNING: /dev/kvm not found; the guests need KVM"

# --- packages ---------------------------------------------------------------
PKGS="build-essential git curl socat busybox-static iproute2 kmod can-utils netcat-openbsd file
      libglib2.0-dev ninja-build meson pkg-config libpixman-1-dev libslirp-dev python3-tomli
      flex bison bc libelf-dev libssl-dev cpio"
missing=$(for p in $PKGS; do dpkg -s "$p" >/dev/null 2>&1 || echo "$p"; done | tr '\n' ' ')
if [ -n "${missing// /}" ]; then
	log "installing packages (sudo): $missing"
	run sudo DEBIAN_FRONTEND=noninteractive apt-get install -y $missing
else
	log "packages: all present"
fi
grep -q '^vcan ' /proc/modules || run sudo modprobe vcan

# --- QEMU ---------------------------------------------------------------------
QEMU_BIN=$VC_BUILD/qemu-inst/bin/qemu-system-x86_64
if [ $DO_QEMU = 1 ]; then
	if [ -x "$QEMU_BIN" ] && "$QEMU_BIN" --version | grep "version $QEMU_VER" >/dev/null; then
		log "QEMU $QEMU_VER already installed: $QEMU_BIN"
	else
		cd "$VC_BUILD"
		[ -f qemu-$QEMU_VER.tar.xz ] || run curl -sSfLO https://download.qemu.org/qemu-$QEMU_VER.tar.xz
		got=$(sha256sum qemu-$QEMU_VER.tar.xz | cut -d' ' -f1)
		[ "$got" = "$QEMU_SHA256" ] || { log "ERROR: qemu-$QEMU_VER.tar.xz sha256 $got, expected $QEMU_SHA256"; exit 1; }
		log "qemu-$QEMU_VER.tar.xz sha256 OK"
		[ -d qemu-$QEMU_VER ] || run tar xf qemu-$QEMU_VER.tar.xz
		cd qemu-$QEMU_VER
		run ./configure --prefix="$VC_BUILD/qemu-inst" --target-list=x86_64-softmmu \
		    --enable-kvm --enable-slirp --disable-docs --disable-werror
		log "building QEMU (takes a while)"
		run make -j"$JOBS"
		run make install
	fi
	"$QEMU_BIN" -device help 2>/dev/null | grep vhost-user-test-device-pci >/dev/null \
	    || { log "ERROR: QEMU lacks vhost-user-test-device-pci"; exit 1; }
	log "QEMU: $("$QEMU_BIN" --version | head -1); has vhost-user-test-device-pci"
fi

# --- vhost-device-can --------------------------------------------------------
if [ $DO_BACKEND = 1 ]; then
	if ! command -v cargo >/dev/null 2>&1 && [ -f "$HOME/.cargo/env" ]; then . "$HOME/.cargo/env"; fi
	if ! command -v cargo >/dev/null 2>&1; then
		log "cargo not found: installing a minimal Rust toolchain with rustup (https://rustup.rs)"
		curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs -o "$VC_BUILD/rustup-init.sh"
		run sh "$VC_BUILD/rustup-init.sh" -y --profile minimal
		. "$HOME/.cargo/env"
	fi
	log "rust: $(cargo --version)"
	D=$VC_SRC/vhost-device
	[ -d "$D/.git" ] || run git clone "$VHOST_URL" "$D"
	cd "$D"
	git cat-file -e "$VHOST_REV^{commit}" 2>/dev/null || run git fetch origin
	# Apply each repo patch once, on a local branch based on the pinned commit.
	if ! git merge-base --is-ancestor "$VHOST_REV" HEAD 2>/dev/null; then
		[ -z "$(git status --porcelain)" ] || { log "ERROR: $D has local changes; not touching it"; exit 1; }
		run git checkout -B virtio-can-demo "$VHOST_REV"
	fi
	applied=$(git log -p "$VHOST_REV"..HEAD | git patch-id --stable | cut -d' ' -f1)
	for p in "$REPO"/backend/patches/*.patch; do
		id=$(git patch-id --stable < "$p" | cut -d' ' -f1)
		if [ -n "$id" ] && printf '%s\n' "$applied" | grep -xF "$id" >/dev/null; then
			log "patch already applied: $(basename "$p")"
		else
			run git -c user.name=virtio-can -c user.email=noreply@example.invalid am "$p"
		fi
	done
	log "vhost-device at $(git rev-parse --short HEAD) ($(git log -1 --format=%s))"
	log "building vhost-device-can (release)"
	run cargo build --release -p vhost-device-can
	log "running vhost-device-can unit tests"
	run cargo test --release -p vhost-device-can
	log "tests: $(grep -o '[0-9]* passed; [0-9]* failed' "$LOG" | awk '{p += $1; f += $3} END {print p " passed, " f " failed"}')"
	log "backend: $D/target/release/vhost-device-can"
fi

# --- qnx/socketcan --------------------------------------------------------------
if [ $DO_SOCKETCAN = 1 ]; then
	S=$VC_SRC/socketcan
	[ -d "$S/.git" ] || run git clone "$SOCKETCAN_URL" "$S"
	cd "$S"
	if [ "$(git rev-parse --short=7 HEAD)" != "$SOCKETCAN_REV" ]; then
		git cat-file -e "$SOCKETCAN_REV^{commit}" 2>/dev/null || run git fetch origin
		[ -z "$(git status --porcelain --untracked-files=no)" ] || { log "ERROR: $S has local changes; not touching it"; exit 1; }
		run git checkout --detach "$SOCKETCAN_REV"
	fi
	log "qnx/socketcan at $(git rev-parse --short HEAD) ($S)"
fi

log "=== setup done. Next: scripts/build-qnx-image.sh, scripts/build-linux-guest.sh"
