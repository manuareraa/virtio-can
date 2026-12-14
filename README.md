# virtio-can for QNX 8: `devs-can-virtio.so`

**The standard CAN bus between virtual ECUs, for QNX 8.** A clean-room
VIRTIO 1.4 CAN device driver for QNX 8.0's io-sock SocketCAN stack
([qnx/socketcan](https://github.com/qnx/socketcan)). With it, a QNX 8
virtual machine gets a `can0` interface that shares one virtual CAN bus with
Linux guests and host tools. Classic CAN and 64-byte CAN FD frames work in
both directions. Applications use real `AF_CAN` sockets in io-sock, with no
wrapper. Validated on QNX 8.0 in QEMU/KVM (x86_64; the driver also builds for
aarch64le); every number below comes from a log committed in this repo.

## In 30 seconds

- **Problem:** QNX ECU software is tested on real CAN hardware, or not at all
  until hardware exists. CI machines and cloud runners have no CAN bus.
  VIRTIO 1.4 (2026) defines a standard virtual CAN device, and Linux has a
  driver for it. We found no public QNX 8 implementation.
- **What we built:** `devs-can-virtio.so`, an io-sock driver module (about
  1,800 lines of C, Apache-2.0) written from the VIRTIO 1.4 specification.
  An unmodified QNX application using the standard SocketCAN API on `can0` now
  talks to a Linux VM and the host over one virtual bus.
- **Proof, from the committed logs in [`results/20261211T092452Z`](results/20261211T092452Z/summary.md) (current driver):**
  - 4 streams of 1,000,000 frames each (classic and FD64, both directions):
    0 lost, 0 reordered, 0 duplicates, 0 corrupt.
  - Round trip through our driver (QNX guest → Linux echo VM → back): p50
    387–402 µs, p99 560–618 µs over 40,000 echoes, 0 lost.
  - The driver dropped no frames (`rx_dropped 0`, `tx_queue_full 0`).
  - With every QNX CPU busy at application priority 10 and the driver's
    interrupt thread at priority 21 (settable at run time), the round trip is
    p50 403 µs (idle: 403 µs), p99 1,031 µs (idle: 669 µs); with the
    interrupt thread at the load's priority, p50 is about 4 ms
    ([`results/20261211T103315Z-rtload`](results/20261211T103315Z-rtload/summary.md)).
  - Scope: all timings here are of our own driver and test path on one QEMU
    host. They are not a benchmark of QNX components (io-sock included) and not
    a QNX-versus-Linux comparison.
- **Real ECU software on top, in CI:** a third-party CANopen stack
  (CANopenNode, Apache-2.0; source unchanged, built with our declared compat
  shim) runs as an ECU on QNX and is tested from a Linux
  VM by `scripts/ci-vehicle.sh`: NMT start, SDO, heartbeat-loss reaction,
  link-loss recovery, an ECU process crash with supervised restart, and a
  priority plan under load, 6 cases, each with a negative control, JUnit
  output ([`results/20261214T051105Z-vehicle`](results/20261214T051105Z-vehicle/summary.md)).
- **See the bus:** [`scripts/busview.py`](scripts/busview.py) is a live web
  view of the shared bus (node states from heartbeats, decoded emergency
  messages, a sequence-checked stream with lost/duplicate counts);
  [`scripts/vehicle-demo.sh`](scripts/vehicle-demo.sh) kills the QNX ECU
  while you watch. A recorded run replays without any VM
  ([Live bus view](#live-bus-view)).
- **Why VIRTIO, not an emulated CAN chip:** VIRTIO is the standard
  paravirtual device interface, and CAN is a device type in VIRTIO 1.4. A
  driver written to the spec, not to one emulated controller, works with any
  conforming VIRTIO CAN device. Today a guest gets one through rust-vmm's
  `vhost-device-can` backend and QEMU's vhost-user device (what we use); a
  QNX Hypervisor device is designed but not built. The driver plugs into io-sock's SocketCAN, so application code is
  the same on QNX and Linux: our test tool `vcantool` is one C file built for
  both.
- **Who it is for:** a team that wants to CI-test a QNX ECU image against a
  virtual vehicle bus: boot the image in QEMU, drive it with recorded or
  simulated CAN traffic from Linux, and check what it sends back. No hardware,
  same SocketCAN code as on the target.

## For judges: criteria at a glance

| Criterion | What to look at | Where |
|---|---|---|
| Technological implementation | Clean-room VIRTIO 1.4 CAN driver inside io-sock: split virtqueues, feature negotiation, CAN FD, RTR, late Tx acks, real bus-off (status bit, `CAN_ERR_BUSOFF` error frame, recovery), a fixed-priority interrupt thread; 4 × 1M frames, 0 lost, 0 reordered; a 23-case conformance matrix against a deliberately misbehaving device found and fixed 2 driver bugs and 2 new backend bugs | `driver/can-virtio/`, [Results](#results), [Conformance](#conformance-matrix-the-driver-against-a-misbehaving-device) |
| Design (a product) | One script sets up the host bus, scripts build both guest images, a metrics script writes raw logs and a pass/fail summary a CI job can use; a virtual-vehicle CI suite with JUnit output and a negative control per case; a live web view of the bus that also replays recorded runs; a 10-step codelab | `scripts/`, [Virtual vehicle](#virtual-vehicle-a-third-party-canopen-stack-on-qnx-in-ci), [`docs/CODELAB.md`](docs/CODELAB.md) |
| Impact, and why a real-time OS | CI tests of QNX ECU code with no CAN hardware: a third-party CANopen ECU stack (source unchanged) on QNX passes 6 bus-level cases, including a killed ECU process that restarts and is seen recovering on the bus; with every CPU busy at priority 10 and the driver's interrupt thread at 21, round-trip p50/p99 stay near idle; a wrong ECU priority plan fails the CI run | [Virtual vehicle](#virtual-vehicle-a-third-party-canopen-stack-on-qnx-in-ci), [Real-time behaviour](#real-time-behaviour-round-trip-under-full-cpu-load) |
| Innovation and AI | The standard CAN bus between virtual ECUs: the other QNX virtual-ECU entries we found use VIRTIO block, network and serial devices, DoIP or SOME/IP, and we found no VIRTIO CAN device in what they describe; no other public QNX 8 VIRTIO CAN driver found (public pages checked 2026-12-14); 7 spec defects written up; written with Claude under clean-room rules | [Defects found](#specification-and-backend-defects-found), [`CLEANROOM.md`](CLEANROOM.md) |
| QNX evidence | pci-server, `InterruptAttachEvent` pulses, io-sock module, qnx/socketcan board API, `mkqnximage` | [QNX evidence](#qnx-evidence) |

## Architecture

```
 QNX 8.0 guest (QEMU/KVM)                     Linux 7.3.8 guest (QEMU/KVM)
 +--------------------------------+           +-------------------------------+
 | app: vcantool / your ECU code  |           | app: vcantool, can-utils, ... |
 |   SocketCAN socket on can0     |           |   SocketCAN socket on can0    |
 | io-sock                        |           | Linux CAN core                |
 |   mods-can.so (qnx/socketcan)  |           |   virtio_can (stock kernel)   |
 |   devs-can-virtio.so  <- THIS  |           |                               |
 |     pci-server: BARs, INTx     |           |                               |
 |     3 split virtqueues:        |           |                               |
 |     Tx, Rx, control            |           |                               |
 +---------------|----------------+           +---------------|---------------+
     virtio-pci 1af4:1064 (vhost-user-test-device-pci, virtio-id 36)
                 |                                            |
       vhost-user socket                            vhost-user socket
                 |                                            |
   vhost-device-can (rust-vmm)                  vhost-device-can (rust-vmm)
                 |                                            |
                 +-------------- host vcan "vcbus0" ----------+
                                 (mtu 72: CAN FD)
                                       |
                            host tools (candump, CI checks, ...)
```

Each guest has its own `vhost-device-can` backend process. Both backends
attach to the same host `vcan` interface, so every frame one guest sends
reaches the other guest and any host socket on `vcbus0`.

Inside the driver ([`driver/can-virtio`](driver/can-virtio)):

| File | What it does |
|---|---|
| `virtio_can_spec.h` | Wire format from VIRTIO 1.4 section 5.21: feature bits, `virtio_can_tx_out`/`rx`/`control_out`, result and status codes |
| `vtpci.c/h` | virtio-pci "modern" transport (spec 4.1): finds the capabilities, maps BARs, negotiates features, sets up split virtqueues (spec 2.7) |
| `qnxpci.c/h` | QNX side: pci-server lookup (`pci_device_find`, `pci_device_attach`, `pci_device_read_ba`), `mmap_device_memory`, INTx as a pulse via `InterruptAttachEvent` |
| `vtcan.c` | The SocketCAN board: `sockcan_alloc`/`sockcan_register`/`sockcan_output`; Tx path with 32 virtqueue slots plus a 1,024-frame software queue; 64 Rx buffers of 80 bytes; control queue START/STOP with a 1 s timeout; bus-off handling; `hw.vtcan.N.*` sysctl counters and the `irq_prio` setting |

Design points:

- **Negotiated features:** `VERSION_1`, `CAN_CLASSIC`, `CAN_FD`, and
  `LATE_TX_ACK` if offered. With the demo backend the result is `0x100000003`.
  `EVENT_IDX` is not used, so every used-ring update raises an interrupt.
- **Interrupts:** legacy INTx is delivered as a pulse to a kernel thread
  (`kthread_add`). That thread completes Tx, refills Rx and calls
  `sockcan_output()`, in the way the Apache-2.0 `can-libcan` board does.
- **Interrupt priority:** the pulse channel is created with
  `_NTO_CHF_FIXED_PRIORITY`, so the interrupt thread keeps its own priority
  (default 21, above the default application priority of 10) instead of
  inheriting it from the pulse. `sysctl -w hw.vtcan.0.irq_prio=P` (1–254)
  changes it at run time; see "Real-time behaviour" below.
- **Robustness:** Rx buffers are always 80 bytes, so a backend that writes a
  full FD frame cannot overflow them. After a Tx `NOT_OK`, the driver re-reads
  the config status to catch bus-off, marks the link down and delivers a
  `CAN_ERR_BUSOFF` error frame. Rx frames with a flag combination, length or
  frame type that was not negotiated are dropped and counted. A control
  request that gets no answer fails after 1 s instead of hanging io-sock (seen
  when a backend was killed mid-run). All of this is tested in the
  [conformance matrix](#conformance-matrix-the-driver-against-a-misbehaving-device).
- **Up to 8 functions:** each VIRTIO CAN PCI function becomes `can0`, `can1`,
  and so on.

### Design choice: attaching through pci-server

The first version of the driver registered as an io-sock PCI driver
(`DRIVER_MODULE(..., pci, ...)`). In our setup its probe was not called for
the VIRTIO CAN function (class 0x07/0x80), which `pci-tool` listed. We did
not investigate further. `devs-can-virtio.so` instead finds and owns its
function through the public pci-server API, as a QNX resource-manager driver
does, and loads as a pseudo-device module (`SI_SUB_PSEUDO`, like the
Apache-2.0 `can-dummy` board).

## QNX evidence

Everything below runs on QNX 8.0 (SDP 8.0, x86_64 guest built with
`mkqnximage`):

- `devs-can-virtio.so` is built with `qcc` through the standard QNX recursive
  makefiles (`driver/can-virtio/common.mk`), for x86_64 and aarch64le, with
  `-Wall -Werror`. Only the x86_64 build has been run (in the QEMU guest).
- It loads into **io-sock** next to `mods-can.so` from qnx/socketcan:
  `io-sock ... -m /system/lib/dll/mods-can.so -d /system/lib/dll/devs-can-virtio.so`
  (set through `__IOSOCK_OPTIONS__` in the image, see
  `scripts/build-qnx-image.sh`).
- It uses the QNX **pci-server** client API (`<pci/pci.h>`, `libpci`) and
  `mmap_device_memory`. Interrupts arrive as **pulses**: `InterruptAttachEvent`,
  `MsgReceivePulse`, `InterruptUnmask`.
- It exposes FreeBSD-style **sysctl** counters (`sysctl hw.vtcan.0`) and its attach
  and error messages land in **slog2** (`slog2info | grep vtcan0`).
- `can0` is configured with the QNX `ifconfig` (`ifconfig can0 mtu 72 up`
  enables CAN FD). Applications use the QNX SocketCAN API
  (`<hw/socketcan.h>`).
- The demo and metric logs show `uname -sr` = `QNX 8.0.0` and the driver's
  counters before and after each run
  ([`env.txt`](results/20261206T145010Z/env.txt),
  [`sysctl-before.txt`](results/20261206T145010Z/sysctl-before.txt),
  [`sysctl-after.txt`](results/20261206T145010Z/sysctl-after.txt)).
- The real-time test uses QNX priority scheduling directly: `on -p` to start
  the load and the pinger at chosen priorities, and the driver's `irq_prio`
  sysctl to place its interrupt thread above, equal to or below the load.

## Build and run

Tested on Ubuntu 24.04 under WSL2 (x86_64, KVM) with QNX SDP 8.0. All scripts
log every step to `~/vc-build/logs/`.

**Prerequisites**

- An x86_64 Linux host with `/dev/kvm` and the `vcan` kernel module.
- QNX SDP 8.0, installed with the QNX Software Center under your own myQNX
  licence (default path `$HOME/qnx800`; override it with `QNX_SDP=`). The
  scripts use `qcc`, `mkqnximage`, io-sock and pci-server from the SDP; our
  host has the base `com.qnx.qnx800` package and
  `com.qnx.qnx800.quickstart.qemu`. The CAN stack is built from
  [qnx/socketcan](https://github.com/qnx/socketcan), not from a QNX package.

**Build only the driver** (if you already have a QNX target with io-sock and
`mods-can.so` from qnx/socketcan):

```bash
source ~/qnx800/qnxsdp-env.sh            # or wherever your SDP 8.0 is installed
git clone https://github.com/qnx/socketcan ~/vc-src/socketcan
git -C ~/vc-src/socketcan checkout 6e86ea4
make -C driver/can-virtio SOCKETCAN_DIR=$HOME/vc-src/socketcan
```

The x86_64 module is
`driver/can-virtio/nto/x86_64/dll/devs-can-virtio.so`; load it with
`io-sock -m mods-can.so -d /path/to/devs-can-virtio.so`.

**1. Host pieces (one time, safe to re-run)**

```bash
scripts/setup-host.sh
```

This installs missing apt packages and builds QEMU 11.1.4 from the release
tarball (sha256 checked). It clones rust-vmm `vhost-device` at `ff9c679`,
applies [`backend/patches`](backend/patches), builds `vhost-device-can` and
runs its unit tests (42 pass). It also checks out qnx/socketcan at `6e86ea4`.

**2. Guest images**

```bash
scripts/build-qnx-image.sh
```

```bash
scripts/build-linux-guest.sh
```

The QNX image is a stock `mkqnximage` QEMU image, with `mods-can.so`,
`devs-can-virtio.so` and `vcantool` added and io-sock set to load them.
Root ssh uses a throwaway key that the script generates. The Linux guest is
kernel.org 7.3.8 (sha256 checked) with `CONFIG_CAN_VIRTIO_CAN=y`, plus a
busybox initramfs.

**3. Start both guests**

```bash
scripts/run-qnx-guest.sh start
```

```bash
scripts/run-linux-guest.sh start
```

The first start creates the host bus (`sudo ip link add vcbus0 type vcan`, mtu
72) and one `vhost-device-can` per guest. Use `status` or `stop` to check or
stop them. Root ssh into the QNX guest is on 127.0.0.1:2240 with
`~/vc-build/keys/vc_qnx`; `scripts/run-linux-guest.sh sh 'cmd'` runs a
command in the Linux guest.

**4. Demo** (about a minute; `PAUSE=3` slows it down for recording)

```bash
scripts/demo.sh
```

It shows the driver attached on QNX, then classic and FD frames
QNX → Linux and Linux → QNX, a 2,000-frame round trip, and a 100,000-frame
loss and reorder check.

**5. Metrics** (full run about 5 minutes; `quick` uses 100k-frame streams)

```bash
scripts/metrics.sh
```

Results go to `results/<UTC time>/`: one raw log per measurement, the full
command log `metrics.log`, and a generated `summary.md`. To regenerate the
summary from the raw logs, run `scripts/metrics.sh summarize results/<dir>`.

**6. CI check** (pass/fail, about 10 seconds once the guests are up)

```bash
scripts/ci-check.sh
```

Starts the guests if needed, sends 10,000 sequence-numbered frames each way
(QNX → Linux unpaced, Linux → QNX paced at 10,000 fps) and 500 round trips,
and exits 0 only if nothing was lost, reordered, duplicated or corrupted (1 on
a failed check, 2 if a guest or `can0` is not ready). A CI job runs this after
building a new QNX image. A step-by-step tutorial is in
[`docs/CODELAB.md`](docs/CODELAB.md).

**7. Round trip under CPU load** (about 40 seconds)

```bash
scripts/rt-load.sh
```

Loads every QNX CPU with a busy loop at priority 10 and measures 2,000 round
trips with the driver's interrupt thread above, equal to and below the load.
Writes `results/<UTC time>-rtload/` (`rtload.log` and `summary.md`).

**Test tool:** [`tools/vcantool`](tools/vcantool) builds for both QNX and
Linux from one source file. It provides `send`, `dump`, `echo`, `ping` (RTT
percentiles), `flood` (optionally paced) and `check` (sequence-numbered loss,
reorder, duplicate and corruption check).

## Results

Run `20261211T092452Z`: driver `a3b696f` (the current driver, after the
conformance fixes D1/D2), backend `vhost-device-can` `ff9c679` plus patches
0001-0005 in `backend/patches` (local commit `eea81e6`), QEMU 11.1.4, host
i7-13620H (16 threads) on WSL2 Linux 6.18, QNX guest with 2 vCPUs. Another
project's test sweep was running on the same host during this run (host load
average about 5 at its end); that can only make these numbers worse. The raw
logs and generated tables are in
[`results/20261211T092452Z`](results/20261211T092452Z/summary.md). Earlier
full runs on the previous drivers gave the same zero-loss results:
`773ceab` ([`results/20261206T145010Z`](results/20261206T145010Z/summary.md):
p50 384–426 µs, p99 594–943 µs) and `1703df7`
([`results/20261206T140455Z`](results/20261206T140455Z/summary.md): p50
381–406 µs, p99 551–699 µs).

**Round trip.** One side pings and the other echoes. 10,000 frames per row:

| Pinger → echoer | Frame | Lost | p50 µs | p99 µs | p99.9 µs | max µs |
|---|---|---|---|---|---|---|
| Linux → QNX → Linux | classic 8 B | 0 | 394.0 | 618.0 | 929.7 | 1329.8 |
| Linux → QNX → Linux | FD 64 B | 0 | 401.9 | 607.2 | 871.3 | 1040.1 |
| QNX → Linux → QNX | classic 8 B | 0 | 387.0 | 560.1 | 686.5 | 918.7 |
| QNX → Linux → QNX | FD 64 B | 0 | 393.9 | 569.0 | 919.9 | 1098.0 |

Each round trip crosses two guests, two vhost-user backends and the host vcan
twice.

**Streams.** 1,000,000 sequence-numbered frames each:

| Stream | Sender | Received | Lost | Reordered | Dup | Corrupt | Receive rate |
|---|---|---|---|---|---|---|---|
| Linux → QNX, classic | paced at 20,000 fps | 1,000,000 | 0 | 0 | 0 | 0 | 19,322 fps |
| Linux → QNX, FD 64 B | paced at 20,000 fps | 1,000,000 | 0 | 0 | 0 | 0 | 19,322 fps |
| QNX → Linux, classic | unpaced, 13,073 fps | 1,000,000 | 0 | 0 | 0 | 0 | 13,531 fps |
| QNX → Linux, FD 64 B | unpaced, 13,320 fps | 1,000,000 | 0 | 0 | 0 | 0 | 13,788 fps |

For scale: a fully loaded 500 kbit/s classic CAN bus carries about 4,000
frames/s.

**Driver counters over the whole run** (`hw.vtcan.0`): `rx_ok` 2,072,072,
`tx_ok` 2,040,080, `rx_dropped` 0, `tx_queue_full` 0, `tx_not_ok` 0, `busoff` 0.
That is 2,000,000 stream frames received, plus 40,080 round-trip frames each
way, plus the 31,992 limit-run frames described below.

**Where it stops.** With no pacing, Linux's `virtio_can` completes a send as
soon as the backend writes it to the host socket, so it can offer 233,665
frames/s. In that 100,000-frame burst toward QNX, 31,992 frames reached the
driver and 24,072 reached the application. The driver passed on every frame
it received (`rx_dropped` 0). The other 68,008 never reached it. (Run
`20261206T145010Z` on the previous driver: 220,781 frames/s offered, 47,037
reached the driver, 22,743 the application. The split varies from run to
run.) This is
consistent with the backend running out of posted Rx buffers (the driver
keeps 64 posted) and dropping frames on the host side; compare rust-vmm
`vhost-device` issue #923 and PR #924 (Rx buffer handling). We did not instrument the
backend to confirm it. The gap between 31,992 and 24,072 is the
application's socket buffer overflowing. More Rx buffers would move the
limit, not remove it: CAN has no flow control, so a real bus behaves the same
way, and a receiver that falls behind loses frames.

## Real-time behaviour: round trip under full CPU load

An ECU is busy. The question is whether CAN traffic still gets through on time
when every CPU is running application code. `scripts/rt-load.sh` starts one
busy loop per QNX CPU at priority 10 (the default for applications), runs the
pinger at priority 30, and sets the driver's interrupt thread priority with
`sysctl hw.vtcan.0.irq_prio` before each case. Run
[`20261211T103315Z-rtload`](results/20261211T103315Z-rtload/summary.md) (driver `a3b696f`, 2 vCPUs;
the only re-run taken with nothing else running on the host, see its
[`NOTE.md`](results/20261211T103315Z-rtload/NOTE.md)):

| Case | Interrupt thread | Load | Pings | Lost | p50 µs | p99 µs | max µs |
|---|---|---|---|---|---|---|---|
| idle | 21 | none | 2,000 | 0 | 402.5 | 668.5 | 1150.0 |
| load, interrupt thread above it | 21 | 2 loops at 10 | 2,000 | 0 | 403.4 | 1031.2 | 2434.4 |
| load, interrupt thread equal | 10 | 2 loops at 10 | 2,000 | 0 | 3960.9 | 4866.9 | 8961.4 |
| load, interrupt thread below | 9 | 2 loops at 10 | 20 | 20 | – | – | – |

What it shows:

- **Above the load (the default):** interrupt thread at 21, load at 10.
  p50 is the same as idle (403 vs 403 µs). The tail is longer: p99 1,031 vs
  669 µs, p99.9 2,086 vs 1,129 µs, max 2,434 vs 1,150 µs. On the previous
  driver (`773ceab`,
  [`20261206T145521Z-rtload`](results/20261206T145521Z-rtload/summary.md))
  p99 under load was 685 µs (idle 666 µs). The driver changes since then are
  not on the ping path (they touch the failed-Tx and Rx RTR checks), so we
  read the higher p99 as run-to-run variation on a WSL2 host, but have only
  one clean re-run to show for it.
- **Equal:** the interrupt thread shares the CPUs round-robin with the load,
  so each frame waits for a timeslice: p50 rises about tenfold, to about
  4 ms.
- **Below:** interrupt thread at 9, load at 10. 20 of 20 pings got no reply
  while the load ran. After the load stops, the bus works again (the next run
  of `scripts/ci-check.sh` passed).

So in these runs the driver's round trip under load depended on one setting,
`hw.vtcan.N.irq_prio`, relative to the load's priority. The guest runs under
QEMU/KVM on a general-purpose host, so these figures show the scheduling
behaviour inside the guest, not hard real-time guarantees for the whole
system.

## Virtual vehicle: a third-party CANopen stack on QNX in CI

The driver is only useful if real ECU software runs on top of it. So we took
a third-party SocketCAN application we did not write, the CANopen stack
[CANopenNode](https://github.com/CANopenNode/CANopenNode) with its Linux
front end [CANopenLinux](https://github.com/CANopenNode/CANopenLinux)
(Apache-2.0), and built it for QNX 8.0 with `qcc` with **its source
unchanged**: the QNX build force-includes our declared compat header (see
"The shim" below). It runs as an ECU (CANopen node 4) in the QNX guest. A Linux
VM runs the same stack as the tester (node 1) and drives it with `cocomm`.
The host captures the bus, so every verdict comes from frames on the wire,
not from either side's own logs.

How to run it (after steps 1–3 of "Build and run" above):

1. Build the stack for both sides. `fetch` clones the pinned upstream
   revisions (CANopenLinux `f1348d4`, CANopenNode `ef9ac3a`) and prints
   their `git status`; the source stays unchanged.

   ```bash
   source ~/qnx800/qnxsdp-env.sh
   make -C compat/qnx CO_SRC=~/vc-build/vehicle/src/CANopenLinux OUT=~/vc-build/vehicle/build fetch all
   ```

2. Rebuild the Linux guest with the tester binaries in it, and restart it:

   ```bash
   EXTRA_BINS="$HOME/vc-build/vehicle/build/canopend.linux-x86_64 $HOME/vc-build/vehicle/build/cocomm.linux-x86_64" scripts/build-linux-guest.sh
   scripts/run-linux-guest.sh stop; scripts/run-linux-guest.sh start
   ```

3. Run the suite. It copies the QNX ECU binary into the running QNX guest
   (no image rebuild) and writes `results/<UTC time>-vehicle/` with
   `junit.xml`, `summary.md` and the raw logs. `QNX_SDP` (default
   `~/qnx800`) is only needed if the ECU binary is not built yet.

   ```bash
   scripts/ci-vehicle.sh
   ```

The script writes JUnit XML that any CI system can read. Every case has a
**negative control**: the same check run on a situation where it must fail.
A control passes only if the check fails with the expected reason, so a check
that always says PASS (or a capture that never ran) is caught. Run
[`20261214T051105Z-vehicle`](results/20261214T051105Z-vehicle/summary.md)
(15 of 15 passed, with the ECU restart case and its stricter checks) is the one
the table quotes. Two runs before it with the earlier checks,
[`20261214T040632Z-vehicle`](results/20261214T040632Z-vehicle/summary.md) and
[`20261214T034709Z-vehicle`](results/20261214T034709Z-vehicle/summary.md),
also passed 15 of 15. Earlier runs without the restart case:
[`20261209T060805Z-vehicle`](results/20261209T060805Z-vehicle/summary.md) and
[`20261209T103940Z-vehicle`](results/20261209T103940Z-vehicle/summary.md)
(13 of 13 each, timings in the same range).

| Case | What is checked on the bus | Result | Negative control |
|---|---|---|---|
| NMT start | Tester sends NMT start; ECU heartbeat shows operational; heartbeat every 100 ms | Operational 1.4 ms after NMT start; heartbeat gaps median 101.1 ms, max 102.1 ms | NMT start sent to node 5: node 4 must stay pre-operational |
| SDO round trip | 10 random 32-bit writes to object 0x1006, each read back; every request answered | 21 of 21 answered, median 0.6 ms, max 0.8 ms; all 10 values read back equal | Write to read-only 0x1000 must be refused with abort 0x06010002 |
| Heartbeat loss | Tester stops its heartbeat; ECU must send EMCY 0x8130 after its 300 ms consumer time and drop to pre-operational | EMCY 302.3 ms after the last tester heartbeat (2.3 ms after the consumer time); pre-operational 0.2 ms later | No heartbeat loss: no EMCY may appear |
| Link loss and recovery | `can0` taken down for 2 s on QNX; ECU must go silent, come back in its safe state (pre-operational), and run again after NMT reset communication | No heartbeat during the outage; heartbeats resumed in pre-operational 3.9 ms after link-up; operational 102.0 ms after reset communication | No NMT command after the outage: the ECU must stay in its safe state |
| ECU crash and supervised restart | The ECU process on QNX is killed (SIGKILL) under a respawn loop; the tester (consumer time 300 ms) must report the loss with EMCY 0x8130; exactly one boot-up; the ECU must come back operational on its own (stored parameters, no NMT command) with its 100 ms heartbeat; the tester must clear the error; the tester's own heartbeat must never stop | The tester reported EMCY 0x8130; 1 boot-up; operational again with no NMT command, 22 heartbeats at the period it had before the kill (within 30%), no gap over 150 ms; the tester cleared the error; its own heartbeat never stopped (44 heartbeats). Pass/fail and counts only | No supervisor: the killed ECU must not come back (no boot-up) |
| Priority plan under load | One busy loop per vCPU at priority 15; ECU at priority 25; heartbeat gaps stay under 150 ms | 58 heartbeats in 5.2 s, max gap 102.1 ms | ECU at priority 10, below the load: heartbeats must stall |

What it shows:

- **The driver carries real ECU software.** A stack written for Linux
  SocketCAN runs on QNX io-sock through `devs-can-virtio.so` with its source
  unchanged:
  network management, SDO transfers, heartbeat supervision and emergency
  messages, all checked on the wire.
- **The ECU reacts on time.** In the committed run the heartbeat-loss EMCY
  arrived 2.3 ms after the 300 ms consumer time ran out.
- **A crashed ECU process is caught and its recovery checked on the bus.**
  The whole reaction chain is checked from frames on the wire: the peer's
  heartbeat consumer raises the error, the restarted process boots, loads its
  stored settings, goes operational without help, and the peer clears the
  error. The case reports pass/fail and counts, not a restart time.
- **The priority plan is testable in CI.** With the ECU above the load its
  heartbeat keeps a 102.1 ms worst gap (limit 150 ms); put it below the load and the
  heartbeat stops for about 5 s (the whole load window), so the check fails. A
  wrong priority plan becomes a red CI job.

Honest notes:

- **The shim.** CANopenLinux uses Linux-only event calls (`epoll`,
  `eventfd`, `timerfd`). [`compat/qnx/`](compat/qnx/) is our own declared
  shim, original code under Apache-2.0: about 510 lines (including the Makefile), of which
  `qnx_compat.c` is 344 and the rest are small headers. It provides those
  calls on QNX with `poll()` and self-connected sockets. Its `setsockopt`
  wrapper accepts `SO_RXQ_OVFL` and `SO_TIMESTAMPING` and ignores them with a
  warning (so the stack gets no RX-overflow count on QNX), and skips a
  zero-length `CAN_RAW_FILTER`. The build force-includes one shim header (`-include qnx_compat.h`)
  that routes `setsockopt` to that wrapper. No CANopen source file is edited,
  and `make fetch` prints `git status` of the upstream tree to show it.
- **Link loss stands in for bus-off here.** This suite runs on the stock
  vcan bus, so the recovery case takes the interface down. (Real bus-off,
  raised by the device, is tested separately in the
  [conformance matrix](#conformance-matrix-the-driver-against-a-misbehaving-device).) As with bus-off, the ECU's sends
  fail. CANopenLinux then latches a transmit error in its error register, and
  in the upstream code only NMT reset communication clears it, so the test
  sends that.
- **Clock.** The capture ([`scripts/cancap.py`](scripts/cancap.py)) writes
  candump-format logs but puts the kernel's receive timestamps on the
  monotonic clock. On our WSL2 host, time sync steps the wall clock (we saw
  2.4 s backwards in the middle of a case), which broke candump-based
  intervals; the stricter checks caught it.
- **Timing.** The QNX guest runs under QEMU/KVM on a general-purpose host, so
  these timings show behaviour inside the guest, not hard real-time
  guarantees. Numbers are from one machine. They are timings of our test path
  and a third-party stack, not a benchmark of QNX components, and not a
  QNX-versus-Linux comparison.
- **The supervisor is ours.** Our QNX test image has no System Launch and
  Monitor (SLM) or High Availability Manager (HAM), so the restart case uses
  a five-line shell respawn loop that waits 1 s before each restart. SLM and
  HAM are QNX's tools for this job; we did not use them. The bus-level check
  would stay the same with either.

### Live bus view

[`scripts/busview.py`](scripts/busview.py) (Python standard library only)
shows the shared bus in a browser: each node's state from its heartbeat
("Lost" after three missed periods), NMT commands, emergency messages decoded
(code, error register, CANopenNode error bit), and a sequence-numbered
stream (the 64-bit counter `vcantool flood` puts in each frame) with lost,
duplicate and out-of-order counts. It listens on the host's `vcbus0`, as a
neutral observer, and binds to `127.0.0.1` only.
It has four panels: the bus topology (the two VMs, each node's state ring and
the drivers under them), bus health counters, a heartbeat timeline (the last
80 heartbeats per node, evenly spaced, with gaps drawn as fixed-width
breaks, so it shows order, not time), and a decoded event log. Fonts are Inter and JetBrains Mono,
bundled in `scripts/fonts/` under the SIL Open Font License, so it works
offline.

![busview during the ECU restart](docs/img/busview-ecu-restart.png)

*A recorded demo run replayed in the view: the break in the ECU's heartbeat,
its boot-up (blue), the tester's
EMCY 0x8130 and its "error cleared", and the stream from QNX with 0 lost. The
page and its data feed carry states and counts; no restart time is shown.*

Run it live (after one `scripts/ci-vehicle.sh` run, with both guests up):

```bash
scripts/vehicle-demo.sh        # then open http://127.0.0.1:8088/
```

It starts the tester and the supervised ECU, a 100 frames/s stream from QNX
(`vcantool can0 flood -i 200 -r 100`), kills the ECU process after 15 s and
saves the bus to `results/<UTC time>-demo/candump-demo.log`. A recorded run
replays with no VM and no CAN interface:

```bash
python3 scripts/busview.py --replay results/20261214T035146Z-demo/candump-demo.log
```

## Conformance matrix: the driver against a misbehaving device

A driver that only ever meets a well-behaved device is only half tested.
[`scripts/ci-conformance.sh`](scripts/ci-conformance.sh) runs the QNX driver
against our patched backend in deterministic test modes (patch 0004,
`VHOST_CAN_TEST_MODE`; no random fault injection) and checks the rules of
VIRTIO 1.4 section 5.21 (CAN device) that the driver has to follow. Every case has a
negative control: the same check run where the rule should not trigger.
Output is JUnit XML plus a summary.

Latest run: **23 passed, 0 failed**
([`results/20261211T073833Z-conformance`](results/20261211T073833Z-conformance/summary.md),
[`junit.xml`](results/20261211T073833Z-conformance/junit.xml)).

| Case | Spec rule | What the test checks | Control |
|---|---|---|---|
| Real bus-off | BusOff Indication: the device sets `VIRTIO_CAN_S_CTRL_BUSOFF`, the controller is STOPPED, pending Tx complete `NOT_OK` | host bus taken down mid-send: `hw.vtcan.0.busoff` 0 → 1, link loses RUNNING, next send gets "Network is down", a QNX SocketCAN app with `CAN_ERR_BUSOFF` in its error filter receives the error frame, `ifconfig can0 down up` recovers and frames flow again | bus up: no bus-off, no error frame; stock backend (bug B3): busoff stays 0 |
| Late Tx acks | `VIRTIO_CAN_F_LATE_TX_ACK`: the device may hold a Tx buffer until the frame is on the bus | device holds each ack 20 ms: 40 frames (more than the 32 Txq slots) reach the bus in order over 0.8 s, `tx_ok` +40, no errors, no queue-full drops | feature not offered → not negotiated |
| Classic only | Feature bits / CAN Message Reception: without `VIRTIO_CAN_F_CAN_FD` the maximum sdu length is 8 | FD send refused ("Message too long"), `mtu 72` refused, nothing FD on the bus | (FD works when offered: the main CI) |
| RTR frames | Feature bits: `VIRTIO_CAN_F_RTR_FRAMES` (classic frames only) | RTR sent from QNX arrives as `123#R`; RTR from the host arrives in QNX as RTR | not negotiated: send refused (`EINVAL`), `tx_invalid` +1 |
| Malformed Rx | CAN Message Reception: Rx flags mean the same as Tx flags; length limited by the negotiated features (plus our own rule: never trust device-written lengths and ids) | 6 bad frames (short used length, classic length 9, undefined flag, wrong msg_type, RTR+FD, FD length 65) dropped and counted; a used id beyond the queue size is logged and ignored, later frames still arrive; RTR-flagged Rx frame dropped when RTR is not negotiated | device not corrupting: 10/10 frames, 0 dropped |
| Backend dies in a control request | Controller Mode: START/STOP go through the control queue (the spec sets no timeout; our driver uses 1 s) | backend frozen then killed during STOP: request times out after 1 s, `ifconfig can0 down` returns, the guest keeps running, a later `up` fails cleanly | backend alive: no timeout |

Regression check after these driver changes (same image, patched backend):
`scripts/ci-check.sh` PASS, 10,000 frames each way, 0 lost
([log](results/20261211T073833Z-conformance/regression-ci-check.log)), and the
virtual-vehicle suite 13/13 (13 cases at that date; the restart cases came later)
([`20261211T074125Z-vehicle`](results/20261211T074125Z-vehicle/summary.md)).

Not covered: a configuration-change interrupt for bus-off (the backend's vhost
library has no API to raise one), so the driver's config-interrupt path is
untested; it finds bus-off through the failed-Tx path instead.

**Bugs this found**

- D1 (driver, fixed): bus-off found through a failed Tx did not mark the
  link down, and a `NOT_OK` reaped from process context (in the send path)
  could skip the status check. Fixed with a pending flag and a link-state
  change; the bus-off cases test it. The race window cannot be forced
  deterministically, so it is fixed by reasoning plus the e2e case.
- D2 (driver, fixed): an Rx frame with the RTR flag was delivered even when
  RTR was not negotiated. Old driver image: `7E7 RTR[02]` delivered,
  `rx_dropped` 0
  ([`d2-old-driver.txt`](results/20261211T073833Z-conformance/d2-old-driver.txt));
  fixed driver: dropped, `rx_dropped` +1 (`malformed-rx.rtr-unnegotiated`).
- B3 and B4 (backend): see [Defects found](#specification-and-backend-defects-found).

Run it:

```bash
CONF_VHU=/path/to/patched/vhost-device-can IMG=~/vc-build/qnxvm/output scripts/ci-conformance.sh
# optional: STOCK_VHU=/path/to/unpatched/vhost-device-can adds the run-D control
```

## Limits

- **Transport:** legacy INTx only (no MSI-X), memory BARs only, and no
  `EVENT_IDX`. DMA addresses are guest-physical, so there is no IOMMU or
  SMMU translation.
- **Throughput:** with no flow control, Linux → QNX at 20,000 frames/s
  (paced) and QNX → Linux unpaced (about 13,000–13,500 frames/s) were lossless over
  1M frames each on this host. Unpaced Linux → QNX loses frames (see "Where
  it stops"). 20,000 frames/s is five times a full 500 kbit/s bus, but it is
  not a stress-test ceiling.
- **Features:** RTR frames and `LATE_TX_ACK` work, but only the
  conformance test modes of our patched backend offer them; the demo backend
  offers neither. The device never raises a configuration-change interrupt
  for bus-off (vhost 0.18.1, used by the backend, has no API for it), so that
  path is untested; the driver finds bus-off by re-reading the status after a
  failed Tx, which is tested.
- **Backend:** `vhost-device-can` is still work in progress upstream. We run
  it with five local patches ([`backend/patches`](backend/patches); see
  below): fixes for two bugs already reported upstream, two new bugs we found
  (bus-off status bit, RTR sent as data), and a test-mode switch used only by
  the conformance matrix.
  Its START/STOP commands do not change the host interface.
- **Control queue:** START/STOP requests are polled for up to 1 s each. They
  run only when `can0` goes up or down, never on the data path.
- **Real time:** the host is a general-purpose OS (WSL2), so the under-load
  numbers show priority behaviour inside the QNX guest, not end-to-end
  real-time guarantees.
- **Test setup:** both guests run on one host under QEMU/KVM, and the numbers
  come from one machine (WSL2).
- **Virtual vehicle:** CANopenLinux needs our declared event-call shim
  ([`compat/qnx/`](compat/qnx/)), force-included at build time; the CANopen
  source is unchanged. In that suite, bus-off
  is simulated by taking the link down (real bus-off is covered by the
  conformance matrix). Recovery needs NMT reset communication because of how upstream
  CANopenLinux latches transmit errors.
- **QNX Hypervisor:** not tested on a QNX Hypervisor host in this entry; we
  had no bare-metal x86 machine or supported board for it. A
  `vdev-virtio-can` virtual device for the QNX Hypervisor is designed but not
  built.

## Specification and backend defects found

Details are in [`docs/upstream-notes.md`](docs/upstream-notes.md).

- **VIRTIO 1.4 (cs01) section 5.21, CAN device:**
  - S1: the late Tx ack feature has two names.
  - S2: `VIRTIO_CAN_OK` is used, but `VIRTIO_CAN_RESULT_OK` is the name defined.
  - S3: the minimum Rx buffer size is ambiguous because of the flexible
    `sdu[]`.
  - S4: the conformance sections list almost nothing.
  - S5: `length`/`sdu` is undefined for RTR frames.
  - S6: the device-readable/writable split of requests is implied, not
    stated.
  - S7: the Feature bits subsection is missing its `\label`.
  - Not yet sent to the VIRTIO TC. S1, S2 and S7 are still present on the
    spec's main branch (bb1dd2e, June 2026), checked 2026-12-07.
- **rust-vmm `vhost-device-can` (ff9c679):** B1 and B2 were already reported
  upstream before we hit them; we found them on our own while bringing up the
  driver, and carry our own fixes until the upstream fixes are merged.
  - B1: guest Tx frames are echoed back into the sender's own Rx queue.
    Upstream issue rust-vmm/vhost-device#925, fix in open PR #937. Our fix:
    patch 0001.
  - B2: Rx descriptors leak when the frame FIFO is empty, which permanently
    stops reception. Upstream issue #923, fix in open PR #924. Our fix,
    patch 0002, has unit tests that fail without it. With `EVENT_IDX`, our
    first version of the fix caused a busy loop, so it was extended (a test
    hangs without that part). PR #924 handles the same busy loop.
  - Upstream PRs tested (2026-12-07): ff9c679 with PRs #924 and #937 merged
    passes `scripts/ci-check.sh` with both guests (10,000 frames each way,
    0 lost), and a QNX guest no longer receives its own frames. Reported
    on both PRs on 2026-12-07.
  - B3 (new): the device reports bus-off in status bit 2, but the spec defines
    `VIRTIO_CAN_S_CTRL_BUSOFF` as bit 0, so a spec-following driver never
    sees bus-off. Still on upstream main (`50c73d0`, checked 2026-12-11). Our
    fix: patch 0003; run D of the conformance matrix is the negative control
    (stock backend: busoff counter stays 0).
  - B4 (new): an RTR request from the guest goes out on the bus as a data
    frame (`123#` instead of `123#R`). Still on upstream main. Our fix:
    patch 0005; the first conformance run
    ([`20261211T073519Z-conformance`](results/20261211T073519Z-conformance/NOTE.md))
    is the before evidence.
  - No upstream issue found for B3 or B4 (searched 2026-12-11); not yet
    reported.
  - Behaviour notes N1–N5, such as Rx always writing 80 bytes and Tx failure
    setting bus-off with no notification.

## Prior art

Other QNX hackathon entries also put CAN on QNX in QEMU, from what their public
pages say [checked 2026-12-09 and 2026-12-11]. `qnx-ctucanfd` drives QEMU's emulated CTU CAN
FD controller with a `libcan` driver and also puts QNX and Linux on one
virtual bus. `qvcan` is a virtual CAN resource manager inside one QNX system.
Canopy runs unchanged can-utils on QNX by wrapping their socket calls at link
time and routing them to its own `/dev/can0` daemon. vcockpit puts QNX and
Linux VMs side by side for a cockpit display. Other entries bring VIRTIO
drivers for other devices to QNX (sound, GPU, network, console, vsock, 9p).
Two entries build fleets of QNX virtual ECUs: HANGAR (QNX microVMs with its
own VIRTIO block, network and serial drivers, a hundred virtual ECUs in CI)
and openSDV (virtual ECUs on the QNX Hypervisor talking DoIP/UDS and SOME/IP)
[public pages checked 2026-12-14]. We did not find a CAN bus between their
virtual ECUs in what they describe; this driver is aimed at that kind of gap and
could complement both; we have not tested that.
This project targets the VIRTIO 1.4 **CAN** device (the standard
paravirtual interface, not one emulated chip) and plugs into io-sock's
SocketCAN, so standard SocketCAN code runs unchanged on real `AF_CAN` sockets
(its CAN socket calls go straight to io-sock, not through a wrapper) and
shares one bus with Linux VMs. We found no other public
QNX 8 VIRTIO CAN driver (searched 2026-12-14). On Linux, the kernel's `virtio_can` driver and
rust-vmm's `vhost-device-can` backend existed before this work; we use the backend and run
the Linux driver only as the peer VM (see `CLEANROOM.md`).

## How this differs from Phoenix CAN

Phoenix CAN is our separate entry, in the Low-level category. The two do not
share code.

| | Phoenix CAN | virtio-can (this repo) |
|---|---|---|
| Hardware | CTU CAN FD controller (`ctucan_pci`), a real CAN IP core | VIRTIO 1.4 CAN, a paravirtual device |
| QNX driver model | Two-process resource manager; `/dev/canN` with a devctl API | io-sock SocketCAN module; standard `can0` sockets |
| Focus | Fault tolerance: recovery from driver crashes and hangs, live update, QPLMS, secpol | Interoperability: QNX and Linux guests on one bus; VM and CI testing without CAN hardware |
| Category | Low-level | Automotive & Mobility |

## Licence and provenance

Copyright 2026 the virtio-can authors. Apache-2.0 (see [`LICENSE`](LICENSE)). [`CLEANROOM.md`](CLEANROOM.md) lists
every source used. The Linux virtio CAN driver source was never opened: the
Linux kernel is only run as the peer guest.
