id: virtio-can-qemu-ci
title: Test a QNX 8.0 image against a virtual CAN bus in QEMU
summary: Boot a QNX 8.0 VM with a VIRTIO CAN device and a SocketCAN can0, share one virtual CAN bus with a Linux VM and the host, and finish with a pass/fail check a CI job can run.
categories: Automotive & Mobility, Drivers & Hardware
tags: intermediate
platforms: QEMU, Ubuntu
published: 2026-12-15
featured: false
status: draft
authors: virtio-can authors
feedback_link: https://github.com/qnx/codelabs/issues

<!--
Metadata in the qnx/codelabs format (markdown/markdown-template.md). In that repository this file
would live at markdown/virtio-can-qemu-ci/virtio-can-qemu-ci.md, matching the id.
-->

# Test a QNX 8.0 image against a virtual CAN bus in QEMU

- **Summary:** boot a QNX 8.0 virtual machine with a standard SocketCAN `can0`,
  put it on one virtual CAN bus with a Linux VM and the host, exchange classic
  and CAN FD frames, and finish with a pass/fail check that a CI job can run.
- **Duration:** about 60 minutes (most of it is one-time builds).
- **Level:** intermediate. You should be comfortable with a Linux shell.
- **QNX version:** QNX SDP 8.0, target x86_64 (QEMU/KVM), toolchain `qcc`
  (`-Vgcc_ntox86_64`).

## 1. Overview

Duration: 3:00

Car software that runs on QNX talks to the rest of the vehicle over CAN. CI
machines have no CAN hardware, so that code is often tested late, on a bench.
VIRTIO 1.4 defines a standard virtual CAN device. In this codelab you give a
QNX 8.0 virtual machine one, using the `devs-can-virtio.so` driver from this
repository, and test it the way a CI job would.

**What you will build**

```
 QNX 8.0 VM                         Linux VM
 io-sock + devs-can-virtio.so       stock virtio_can driver
 can0                               can0
   |  virtio-pci                      |  virtio-pci
 vhost-device-can                   vhost-device-can
   \________ host vcan "vcbus0" ______/
                   |
            host tools (candump, cansend)
```

**What you will learn**

- How a QNX io-sock driver module and the qnx/socketcan `mods-can.so` are added
  to a stock `mkqnximage` image.
- How to check that a QNX driver attached: `pidin`, `slog2info`, `ifconfig`,
  `sysctl`.
- How to send and receive SocketCAN frames on QNX with ordinary socket code.
- How to turn a bus test into a pass/fail exit code for CI.

**What you need**

- An x86_64 Linux machine (Ubuntu 24.04 tested, WSL2 works) with `/dev/kvm`,
  the `vcan` kernel module, sudo, about 15 GB of disk and 4 GB of free RAM.
- QNX SDP 8.0 installed with the QNX Software Center under your own myQNX
  licence (the free non-commercial licence is enough). The scripts expect it at
  `~/qnx800`; set `QNX_SDP=/path` otherwise.
- A clone of this repository. Run every command from its top directory.

Every script logs each step and its output to `~/vc-build/logs/`. If a step
fails, the newest log there says why.

## 2. Set up the host

Duration: 20:00 (mostly compiling QEMU and the backend, once)

```bash
scripts/setup-host.sh
```

This script:

1. installs the missing apt packages (compilers, meson, `can-utils`, ...);
2. downloads QEMU 11.1.4, checks its sha256 and builds it into `~/vc-build`;
3. clones rust-vmm `vhost-device` at a pinned commit, applies the two fixes in
   `backend/patches` and builds `vhost-device-can` (42 unit tests must pass);
4. checks out qnx/socketcan at a pinned commit (the `lib/can` module, Apache-2.0).

It is safe to run again; finished steps are skipped.

**Check:** the log ends with `=== setup done.`, and
`ls ~/vc-build/qemu-inst/bin/qemu-system-x86_64` finds QEMU.

## 3. Build the QNX image

Duration: 5:00

```bash
scripts/build-qnx-image.sh
```

The script sources `qnxsdp-env.sh`, then:

- builds `mods-can.so` (qnx/socketcan) and `devs-can-virtio.so`
  (`driver/can-virtio`, QNX recursive makefiles, `-Wall -Werror`);
- builds `vcantool`, a small SocketCAN test tool (`tools/vcantool/vcantool.c`);
- runs `mkqnximage --type=qemu --arch=x86_64` with two snippet files.

The snippets are the interesting part, because they are all you need to add a
network driver to a stock QNX image. `local/snippets/system_files.custom`
copies the files into the image:

```
[perms=0755] lib/dll/mods-can.so=.../mods-can.so
[perms=0755] lib/dll/devs-can-virtio.so=.../devs-can-virtio.so
[perms=0755] bin/vcantool=.../vcantool.qnx-x86_64
```

`local/snippets/definitions.custom` tells io-sock to load the CAN stack and the
driver at boot:

```
#define __IOSOCK_OPTIONS__ -m /system/lib/dll/mods-can.so -d /system/lib/dll/devs-can-virtio.so
```

The image gets root ssh with a throwaway key at `~/vc-build/keys/vc_qnx`.

**Check:** the log ends with `image: ... output/ifs.bin ... output/disk-qemu.vmdk`.

## 4. Build the Linux peer

Duration: 10:00

```bash
scripts/build-linux-guest.sh
```

The Linux VM is the "other ECU" on the bus. The script downloads kernel 7.3.8
from kernel.org (sha256 checked), builds it with `CONFIG_CAN_VIRTIO_CAN=y`, and
packs a busybox initramfs that includes `vcantool` built for Linux.

**Check:** the log ends with `done; start it with scripts/run-linux-guest.sh start`.

## 5. Boot both machines on one bus

Duration: 2:00

```bash
scripts/run-qnx-guest.sh start
```

```bash
scripts/run-linux-guest.sh start
```

The first start creates the host bus `vcbus0` (a `vcan` interface with MTU 72,
so CAN FD fits) and one `vhost-device-can` process per VM. Each QEMU gets a
`vhost-user-test-device-pci` with VIRTIO device ID 36 (CAN), connected to its
backend over a Unix socket. The QNX VM boots in a few seconds.

Make a shortcut for the QNX shell:

```bash
qnx() { ssh -q -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -i ~/vc-build/keys/vc_qnx -p 2240 root@127.0.0.1 "$@"; }
```

**Check:** both `status` commands print `running` for the VM and its backend:

```bash
scripts/run-qnx-guest.sh status
```

```bash
scripts/run-linux-guest.sh status
```

## 6. Check that the driver attached on QNX

Duration: 5:00

```bash
qnx 'uname -sr; pidin -p io-sock arg | tail -1'
```

You should see `QNX 8.0.0` and an io-sock command line ending in
`-m /system/lib/dll/mods-can.so -d /system/lib/dll/devs-can-virtio.so`.

```bash
qnx 'slog2info | grep vtcan0: | head -2'
```

The driver logs one line when it attaches, for example:

```
vtcan0: <VIRTIO CAN> at pci0:4:0 -> can0: features 0x100000003 (classic 1 fd 1 rtr 0 late_tx_ack 0), txq 64 rxq 64 ctrlq 64, INTx irq 11
```

It found the PCI function through the QNX pci-server, negotiated VIRTIO 1.0
plus classic CAN and CAN FD, and registered `can0` with io-sock. Its interrupt
arrives as a pulse (`InterruptAttachEvent`) on a kernel thread inside io-sock.
If `slog2info` prints nothing, the log buffer has wrapped (it holds a limited
number of entries); restart the QNX VM with `stop` and `start` to see the line.

```bash
qnx 'ifconfig can0 mtu 72 up; ifconfig can0; sysctl hw.vtcan.0'
```

`mtu 72` means CAN FD frames are allowed. The `hw.vtcan.0.*` sysctls are the
driver's own counters: `tx_ok`, `rx_ok`, `rx_dropped`, `tx_queue_full`,
`busoff`, `interrupts` and others.

## 7. Send frames between QNX, Linux and the host

Duration: 8:00

Open a second terminal and watch the whole bus from the host:

```bash
candump -td vcbus0
```

**QNX → everyone.** In the first terminal, start a receiver on Linux, then send
from QNX:

```bash
scripts/run-linux-guest.sh sh 'setsid vcantool can0 dump -n 2 -t 5 > /tmp/d.txt 2>&1 < /dev/null &'
```

```bash
qnx 'vcantool can0 send 123#DEADBEEF01020304; vcantool can0 send 456##000102030405060708090A0B0C0D0E0F'
```

```bash
scripts/run-linux-guest.sh sh 'sleep 1; cat /tmp/d.txt'
```

Linux prints both frames byte for byte: a classic frame (one `#`) and a
16-byte CAN FD frame (`##`). `candump` on the host shows them too.

**Host → QNX.** Start a receiver on QNX in the background, then send from the
host with `cansend`:

```bash
qnx '(vcantool can0 dump -n 1 -t 10 > /tmp/d.txt 2>&1 < /dev/null &)'
```

```bash
cansend vcbus0 18FEF100#1122334455667788
```

```bash
qnx 'cat /tmp/d.txt'
```

QNX received an extended-ID (29-bit) frame. Note the QNX side is a normal
SocketCAN program: `socket(PF_CAN, SOCK_RAW, CAN_RAW)`, `bind`, `read`, using
the `hw/socketcan.h` header from qnx/socketcan. The same `vcantool.c` builds
for Linux with `linux/can.h`.

**Round trip.** Linux echoes frames with ID 0x300 back as 0x301; QNX measures
the round-trip time:

```bash
scripts/run-linux-guest.sh sh 'setsid vcantool can0 echo -i 300 -t 5 > /dev/null 2>&1 < /dev/null &'
```

```bash
qnx 'vcantool can0 ping -n 1000 -i 300'
```

Expect `ok 1000 lost 0 mismatched 0` and a p50 of a few hundred microseconds; the frame
crosses two VMs and two backends each way.

## 8. A loss and ordering test

Duration: 5:00

CAN applications care about two things a quick `send` does not show: frames
must not be lost, and they must arrive in order. `vcantool flood` sends frames
carrying a 64-bit sequence number and `vcantool check` verifies them.

```bash
scripts/run-linux-guest.sh sh 'setsid vcantool can0 check -n 100000 -i 210 -t 5 > /tmp/c.txt 2>&1 < /dev/null &'
```

```bash
qnx 'vcantool can0 flood -n 100000 -i 210'
```

The checker stops 5 seconds after the last frame (`-t 5`), so wait a few
seconds before reading its result:

```bash
scripts/run-linux-guest.sh sh 'sleep 7; cat /tmp/c.txt'
```

You want `lost 0 reordered 0 duplicates 0 corrupt 0`. Then look at the driver
counters again (`qnx 'sysctl hw.vtcan.0'`): `tx_ok` went up by 100,000 (plus
the frames from step 7), and `tx_queue_full` and `rx_dropped` are still 0.

A word on limits: real CAN has no flow control, and neither does this virtual
bus. A 500 kbit/s bus carries about 4,000 frames per second. If a sender goes
far faster than the receiver can read (the Linux driver can offer over 200,000
frames per second), frames are dropped in the host's socket buffers. That is
why the CI check below paces the Linux → QNX direction. The README section
"Where it stops" has the measurements.

## 9. Turn it into a CI check

Duration: 3:00

`scripts/ci-check.sh` wraps steps 5 to 8 into one command with an exit code:

```bash
scripts/ci-check.sh
```

It starts the VMs if they are not running, waits for `can0` on both sides, then
runs three checks and prints `PASS` or `FAIL` for each:

```
PASS qnx-to-linux: check: expected 10000 received 10000 lost 0 reordered 0 duplicates 0 corrupt 0 other_ids 0
PASS linux-to-qnx: check: expected 10000 received 10000 lost 0 reordered 0 duplicates 0 corrupt 0 other_ids 0
PASS round-trip: rtt_us min 303.6 p50 375.9 p90 454.8 p99 827.7 p999 1315.0 max 1315.0
=== RESULT: PASS (log ~/vc-build/logs/ci-check-<time>.log)
```

Exit code 0 means pass, 1 means a check failed, 2 means a VM or `can0` was not
ready. To see a failure, flood Linux → QNX unpaced with more frames than the
socket buffer holds:

```bash
PACED_FPS=0 scripts/ci-check.sh 50000; echo "exit $?"
```

`linux-to-qnx` now reports lost frames and the script exits 1. In a real
pipeline the job would be: build your QNX image with your application added
(step 3, one more line in `system_files.custom`), boot it (step 5), run your
application's own bus test the way `ci-check.sh` runs `vcantool`, and fail the
build on a non-zero exit code. For longer runs and a results table, see
`scripts/metrics.sh`.

## 10. Clean up and next steps

Duration: 1:00

```bash
scripts/run-qnx-guest.sh stop
```

```bash
scripts/run-linux-guest.sh stop
```

To remove the host bus as well: `sudo ip link del vcbus0`.

**Next steps**

- Read `driver/can-virtio/vtcan.c` to see a complete io-sock CAN driver: the
  virtqueues, feature negotiation, START/STOP on the control queue, bus-off,
  and the `lib/can` board API.
- Read `docs/upstream-notes.md` for the spec and backend defects found while
  writing it.
- Replace `vcantool` with your own SocketCAN application and its tests.
