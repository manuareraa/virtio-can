# Clean-room record

This file records what the code in this repository was written from, and what
was deliberately kept out. All code here is original work under Apache-2.0
(see `LICENSE`), except `backend/patches/*.patch`, which are changes to
rust-vmm vhost-device (Apache-2.0 OR BSD-3-Clause) and are offered under the
same terms as that project.

## Rules followed

1. No GPL code was copied, adapted, or read. The Linux virtio CAN driver
   (`drivers/net/can/virtio_can.c`) was **never opened**. A stock kernel.org
   kernel with `CONFIG_CAN_VIRTIO_CAN=y` is only *built and run* as the Linux
   peer guest in the demo (`scripts/build-linux-guest.sh`), which is ordinary
   use of a binary, not a source of code or design.
2. Files in qnx/socketcan that carry a proprietary BlackBerry header
   ("strictly prohibited") were not used as a source: `boards/can-vcan/*` and
   `sample/can-read/can-read.c`. Only the header comment was seen, enough to
   classify the licence.
3. Behaviour was taken from specifications and public API headers; code was
   written from scratch against them.

## Sources used

| Source | Version | Licence | Used for |
|---|---|---|---|
| OASIS VIRTIO specification ([oasis-tcs/virtio-spec](https://github.com/oasis-tcs/virtio-spec)) | tag `v1.4-cs01` (917e900) | OASIS IPR (spec text) | Wire format and device rules: 5.21 "CAN Device", 4.1 "Virtio Over PCI Bus", 2.7 "Split Virtqueues", 3.1 "Device Initialization". `virtio_can_spec.h`, `vtpci.c`, `vtcan.c` are written from this text. |
| qnx/socketcan ([qnx/socketcan](https://github.com/qnx/socketcan)) | 6e86ea4 | Apache-2.0 (`lib/can/*`, `hw/libsockcan.h`, `hw/socketcan.h`) | The board API the driver registers with (`sockcan_alloc`, `sockcan_register`, `sockcan_output`, `sockcan_fini`) and its documented behaviour. |
| qnx/socketcan Apache-2.0 examples | 6e86ea4 | Apache-2.0 | Patterns only (no code copied): `boards/can-dummy/*` (pseudo-device module glue: `DECLARE_MODULE(..., SI_SUB_PSEUDO, ...)` + `SYSUNINIT`), `boards/can-libcan/*` (`kthread_add` worker thread), `sample/can-write/can-write.c` and `apps/canctrl/main.c` (socket usage). |
| QNX SDP 8.0 headers and documentation | SDP 8.0 | QNX licence (headers are the public API) | `<pci/pci.h>` pci-server client API, `<sys/neutrino.h>` (`InterruptAttachEvent`, pulses, channels), `<sys/mman.h>` (`mmap_device_memory`), io-sock's FreeBSD-derived kernel headers (`sys/kthread.h`, `sys/sysctl.h`, `sys/mbuf.h`, `machine/bus.h`). |
| rust-vmm vhost-device ([rust-vmm/vhost-device](https://github.com/rust-vmm/vhost-device)) | ff9c679 | Apache-2.0 OR BSD-3-Clause | The vhost-user CAN backend used in the demo. Its source was read to understand backend behaviour and to write `backend/patches/0001` (Tx echo fix) and `0002` (Rx buffer leak and EVENT_IDX spin fix), and our own `0003` (bus-off status bit), `0004` (deterministic test mode for `scripts/ci-conformance.sh`) and `0005` (RTR sent as a remote frame), written from the spec text and the Apache-2.0 `socketcan` crate's API. |
| rust-vmm virtio-queue crate | 0.18.0 | Apache-2.0 OR BSD-3-Clause | Read to confirm that popping an available descriptor advances `next_avail` (basis of patch 0002). |
| CANopenLinux + CANopenNode | CANopenLinux f1348d4, CANopenNode ef9ac3a | Apache-2.0 | Third-party application for the virtual-vehicle CI scenario (`scripts/ci-vehicle.sh`). Not vendored: `make -C compat/qnx fetch` clones the pinned commits and the build compiles them **unmodified**. Their sources were read only to learn which Linux APIs they call and how the stack reacts to errors (e.g. that a failed CAN send latches a TX error that only a communication reset clears). |
| QEMU | 11.1.4 release tarball | GPL-2.0 | Run as a binary (`vhost-user-test-device-pci`); no QEMU source used. |
| Linux kernel | 7.3.8 (kernel.org, sha256 checked) | GPL-2.0 | Run as the Linux peer guest binary only (see rule 1). |

`tools/vcantool/vcantool.c` is written for this project against the SocketCAN
socket API (`hw/socketcan.h` on QNX, `linux/can.h` UAPI on Linux); no code
from can-utils or other CAN tools.

`compat/qnx/` is a declared compatibility shim, original work under Apache-2.0,
that lets the CANopenLinux tree build and run on QNX 8.0 with its source
unchanged (the QNX build force-includes `qnx_compat.h`): Linux header names,
`epoll`/`eventfd`/`timerfd` emulated on POSIX `poll()` and self-connected
datagram sockets, and a `setsockopt` wrapper that ignores `SO_RXQ_OVFL` and
`SO_TIMESTAMPING` with a warning and skips a zero-length `CAN_RAW_FILTER`.
It was written from the Linux man-page API descriptions and the QNX headers;
no Linux kernel or glibc source was used. `scripts/vehicle_check.py` (the
bus-capture assertions and JUnit writer) and `scripts/cancap.py` (a
monotonic-clock bus capture written from the Python `socket` documentation
and the SocketCAN socket API) are original work.

## Seen but not used

- kodebooth/qnx-virtio (037f84f, MIT): only its README and LICENSE were read,
  to check for prior art. It provides a virtio-gpio resource manager and
  virtio-pci/mmio helpers for QNX; it has no CAN device. No code taken.

## How the pci-server design choice was made

The driver's first version registered as a `DRIVER_MODULE(..., pci, ...)`
driver; in our setup its probe was not called for the VIRTIO CAN function
(see the README). This was observed behaviour only, and no QNX code was read
or copied to make the choice. The driver uses the public pci-server API
instead.
