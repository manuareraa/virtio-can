# Note on this run (written afterwards)

First run of `scripts/ci-conformance.sh`, kept because it is the "before" evidence for
backend bug B4: case `rtr.tx` FAILED here (QNX sent `123#R`, the host bus carried `123#`, a data
frame), with backend patches 0001-0004 only. Patch 0005 fixes it; the next run
(`20261211T073833Z-conformance`) passes 23/23.

The other three failures here were bugs in the test, not in the driver or backend, fixed before
the next run:
- `late-ack.burst` / `late-ack.delay-observed` read the counters as soon as `vcantool flood`
  returned, but with late Tx acks the sender returns long before the device completes the frames.
  The fixed case waits for `tx_ok` +40 and measures the spacing on the host bus.
- `malformed-rx.bogus-used-id` also required a backend `warn!` line that the backend does not log
  at its default level; the driver-side evidence (log line plus frames after it) passed.
