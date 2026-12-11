# Upstream notes

These came up while writing `devs-can-virtio.so` from the specification and
running it against rust-vmm `vhost-device-can`.

- **Spec items (S1-S7):** written so they can go to the OASIS VIRTIO TC
  (virtio-comment list) as they stand. Not sent yet. S1, S2 and S7 are still
  present on the spec's main branch (bb1dd2e, June 2026), checked 2026-12-07.
- **Backend items (B1, B2):** both were already reported upstream before we
  hit them, and both have open fix PRs (checked 2026-12-07): B1 is
  [#925](https://github.com/rust-vmm/vhost-device/issues/925) (fix in PR
  [#937](https://github.com/rust-vmm/vhost-device/pull/937)), B2 is
  [#923](https://github.com/rust-vmm/vhost-device/issues/923) (fix in PR
  [#924](https://github.com/rust-vmm/vhost-device/pull/924)). We found them on
  our own and wrote our own fixes; the patches here stay until the upstream
  fixes are merged. PR #924 also handles the EVENT_IDX busy loop (B2b).
  With PRs #924 and #937 merged onto ff9c679, `scripts/ci-check.sh` passes
  with both guests (10,000 frames each way, 0 lost) and a guest no longer
  receives its own frames (tested 2026-12-07). N1 is also reported upstream as
  [#1008](https://github.com/rust-vmm/vhost-device/issues/1008).

Spec references are to the `v1.4-cs01` tag of
[oasis-tcs/virtio-spec](https://github.com/oasis-tcs/virtio-spec) (commit
917e900), file `device-types/can/description.tex` unless noted.

## Specification: VIRTIO 1.4 CAN device

### S1. The late Tx ack feature has two names

The feature list defines `VIRTIO_CAN_F_LATE_TX_ACK (3)`. The "CAN Message
Transmission" normative text says "If feature VIRTIO_CAN_F_CAN_LATE_TX_ACK
has been negotiated". **Proposed fix:** use `VIRTIO_CAN_F_LATE_TX_ACK` in
both places.

### S2. `VIRTIO_CAN_OK` is not a defined result code

"CAN Message Transmission" twice says the request is marked used "with
\field{result} set to VIRTIO_CAN_OK". The result code used everywhere else is
`VIRTIO_CAN_RESULT_OK` (with `VIRTIO_CAN_RESULT_NOT_OK`). **Proposed fix:**
replace `VIRTIO_CAN_OK` with `VIRTIO_CAN_RESULT_OK`.

### S3. The minimum Rx buffer size is ambiguous

Driver requirement (Device Initialization): "buffers of at least the size of
struct virtio_can_rx". `struct virtio_can_rx` ends in a flexible array
`u8 sdu[]`, so its C size is the 16-byte header. A buffer of that size cannot
hold any payload. The intended minimum is presumably the header plus the
largest payload allowed by the negotiated features: 16 + 8 bytes, or 16 + 64
bytes with `VIRTIO_CAN_F_CAN_FD`. **Proposed fix:** "...buffers large enough
to hold struct virtio_can_rx with an \field{sdu} of the maximal possible
length (8 bytes, or 64 bytes if VIRTIO_CAN_F_CAN_FD has been negotiated)".
Also consider a device requirement covering what happens when a buffer is too
short: S3 interacts with backend note N1 below.

### S4. The conformance sections list almost nothing

`device-conformance.tex` lists only the "CAN Message Transmission" device
requirements. `driver-conformance.tex` lists only "Device Initialization".
The rules for controller mode (START/STOP via the Controlq), reception and
bus-off indication are descriptive text outside any normative block, so they
are in no conformance list. A device can claim conformance without
implementing reception or bus-off. **Proposed fix:** add `\devicenormative` /
`\drivernormative` blocks for Controller Mode, CAN Message Reception and
BusOff Indication, and list them in both conformance files.

### S5. `length` and `sdu` are undefined for RTR frames

`VIRTIO_CAN_FLAGS_RTR` exists, and `VIRTIO_CAN_F_RTR_FRAMES` requires classic
CAN. But nothing says what `length` means for an RTR frame. It could be the
requested data length (DLC) with no `sdu` bytes present, or `sdu` could carry
`length` bytes that are ignored. Drivers and devices can disagree here and
still each look conformant. **Proposed fix:** state that for an RTR frame,
`length` is the requested data length (0..8), no `sdu` bytes follow, and the
device MUST NOT read or write `sdu`.

### S6. The Tx request layout across descriptors is implied, not stated

A Tx request is `struct virtio_can_tx_out` (device-readable) followed by
`struct virtio_can_tx_in` (device-writable, one `result` byte). The text
shows both structs but never says that they are separate device-readable and
device-writable parts of one request. The Controlq has the same issue with
`virtio_can_control_out` / `_in`. **Proposed fix:** one sentence per queue,
following the wording other device types use: "The driver places a request
consisting of a device-readable struct virtio_can_tx_out followed by a
device-writable struct virtio_can_tx_in."

### S7. The Feature bits subsection has no label

```
\subsection{Feature bits}{Device Types / CAN Device / Feature bits}
```

The second brace group is not wrapped in `\label{sec:...}`, unlike every
other subsection in the file. It typesets as stray text and cannot be
referenced. **Proposed fix:**
`\subsection{Feature bits}\label{sec:Device Types / CAN Device / Feature bits}`.

## Backend: rust-vmm vhost-device-can (ff9c679)

The four defects below have fixes in this repository's
[`backend/patches`](../backend/patches), formatted with `git format-patch` so
they can be compared with upstream. B1 and B2 were already reported upstream;
B3 and B4 are new, found by our conformance matrix
([`scripts/ci-conformance.sh`](../scripts/ci-conformance.sh)) and not yet
reported (no upstream issue or PR found, searched 2026-12-11). Patch 0004 is
not a fix: it adds `VHOST_CAN_TEST_MODE`, a deterministic misbehaving-device
mode used only by that matrix. With patches 0001-0005 applied, all 42 unit
tests pass.

### B1. Guest Tx frames are echoed back to the same guest (patch 0001; upstream #925)

**Symptom:** every frame a guest transmits also arrives in that guest's own
Rxq. Measured: 100 frames sent, the QNX driver's `rx_ok` rose by 100, and a
QNX reader saw its own frames.

**Cause:** the backend writes guest Tx frames on one `CAN_RAW` socket and
reads frames for the guest from a second `CAN_RAW` socket on the same
interface. SocketCAN's local loopback delivers a frame sent on one socket to
every other socket on the interface, so the backend's Rx socket receives the
guest's own Tx frames. A real CAN controller does not report its own
transmissions as received frames.

**Fix:** receive on a duplicate of the Tx socket's file descriptor instead of
a second socket. `CAN_RAW_RECV_OWN_MSGS` is off by default, so the kernel
filters the socket's own frames, while other sockets on the interface (other
guests, host tools) still see them. The dup uses `SO_RCVTIMEO` instead of
`O_NONBLOCK`, so the Tx side keeps blocking semantics.

### B2. Rx descriptors leak when the frame FIFO is empty (patch 0002; upstream #923)

**Symptom:** with a Linux guest, reception stopped for good after a few
thousand frames. Frames were visible on the host interface, the backend
threads were alive and idle, and the guest got nothing more.

**Cause:** `process_rx_queue()` pops every available Rx descriptor
(`AvailIter::next()` advances `next_avail`; checked in virtio-queue 0.18.0).
`process_rx_requests()` then returns early when the frame FIFO is empty, so
the popped descriptors are never put on the used ring. One stale Rx eventfd
wakeup with an empty FIFO therefore leaks every outstanding guest Rx buffer.
After that the guest has no buffers left in the device and can never receive
again.

**Fix:** pop only as many descriptors as there are queued frames
(`rx_len()`).

**Follow-on (B2b), fixed in the same patch:** with `VIRTIO_RING_F_EVENT_IDX`
negotiated (Linux does; this repo's QNX driver does not), `handle_event`
loops while `enable_notification()` reports available descriptors. With the
first fix, unused Rx buffers correctly stay on the ring, so that loop spun at
94% CPU and never served the Txq. Linux Tx stalled after 3 frames with
`ENOBUFS`. The fix leaves the loop once the frame FIFO is empty.

**Tests:** two new unit tests. The first consumes 3 buffers on an empty FIFO
without the fix; the second hangs (over 60 s) without the follow-on fix. Both
pass with the patch.

### B3. Bus-off is reported in the wrong status bit (patch 0003; new)

The spec's device configuration layout defines `VIRTIO_CAN_S_CTRL_BUSOFF` as
bit 0 of `status` (`(1 << 0)`). The backend sets bit 2 instead, so a driver
written from the spec never sees bus-off. Still present on upstream main
(`50c73d0`), checked 2026-12-11.

**Test:** conformance case `busoff.status-bit` (host bus taken down while the
guest sends; `hw.vtcan.0.busoff` must go 0 → 1). Run D of the matrix runs the
same check against the unpatched backend and requires it to fail (busoff stays
0); see
[`results/20261211T073833Z-conformance`](../results/20261211T073833Z-conformance/summary.md).

### B4. RTR requests are sent as data frames (patch 0005; new)

When the guest sends a frame with `VIRTIO_CAN_FLAGS_RTR` (and
`VIRTIO_CAN_F_RTR_FRAMES` is negotiated), the backend builds an ordinary data
frame, so the bus carries `123#` (a data frame with no data) instead of the
remote request `123#R`. The upstream main branch builds the frame the same
way. The fix builds a remote frame when the RTR flag is set, and masks the
extended identifier with `CAN_EFF_MASK` before building the id.

**Test:** conformance case `rtr.tx` (QNX sends `123#R`; the host bus capture
must show `123#R`). It failed in the first run with patches 0001-0004
([`20261211T073519Z-conformance`](../results/20261211T073519Z-conformance/NOTE.md))
and passes with 0005. There is no unit test: the backend's test mock has no
CAN socket to inspect the frame type.

### Behaviour notes (not necessarily bugs)

- **N1. Rx always writes a full 80-byte frame**, header plus 64-byte `sdu`,
  even when `VIRTIO_CAN_F_CAN_FD` is not negotiated (upstream #1008). A driver that posts the
  classic minimum (16 + 8 bytes, see S3) gets a write beyond its buffer, or
  the device must fail the request. Suggest writing only `16 + length` bytes
  and reporting that as the used length.
- **N2. Any Tx send failure sets bus-off and stops the controller** with no
  configuration change notification (there is a TODO in the code). A driver
  only learns of it by re-reading the config `status`. Suggest sending a
  config change interrupt as the BusOff Indication section describes. (The
  vhost crate the backend uses, 0.18.1, has no call for raising one, so our
  test mode cannot either; the driver's config-interrupt path stays untested.)
- **N3. START while started, or STOP while stopped, returns
  `VIRTIO_CAN_RESULT_NOT_OK`.** The spec is silent. Returning OK would make
  the commands idempotent and simplify driver error handling.
- **N4. Tx completes synchronously** (when the host socket write returns),
  whether or not `VIRTIO_CAN_F_LATE_TX_ACK` is negotiated. The backend does
  not offer that feature, so this is consistent, but it lets a guest send far
  faster than any receiver can take frames. We measured 235,914 frames/s
  offered from Linux (run `20261206T140455Z`, row `limit-linux-to-qnx-unpaced`
  in [`results/20261206T140455Z/summary.md`](../results/20261206T140455Z/summary.md)).
- **N5. START/STOP do not change the host interface state.** The controller
  mode is tracked only inside the backend.
