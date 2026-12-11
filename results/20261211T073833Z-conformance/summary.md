# VIRTIO CAN conformance run 20261211T073833Z-conformance

devs-can-virtio on QNX 8.0 (x86_64 QEMU guest), vhost-device-can with backend/patches/0001-0005.
Repo 3445422. **23 passed, 0 failed.**

| case | verdict | evidence |
|---|---|---|
| busoff.status-bit | PASS | [run A] bus down: hw.vtcan.0.busoff 0 -> 1, tx_not_ok 0 -> 1 (want +1 each) |
| busoff.link-down | PASS | [run A] after bus-off: 'can0: flags=1<UP> metric 0 mtu 72'; next send rc 1: write: Network is down  |
| busoff.recovery | PASS | [run A] after 'ifconfig can0 down up': 'can0: flags=41<UP,RUNNING> metric 0 mtu 72'; frame 04 on the host bus: 1; frames 02/03 on the bus: 0 |
| busoff.error-frame | PASS | [run A] QNX SocketCAN receiver (CAN_RAW_ERR_FILTER CAN_ERR_BUSOFF) got:      111   [01]  01\|     111   [01]  02\|ERROR  00000040   [08]  00 00 00 00 00 00 00 00\|     111   [01]  04\| |
| busoff.control | PASS | [run A] bus up: busoff 1 -> 1, error frames 0, frames on the bus 4/4 |
| late-ack.control | PASS | [run A] device does not offer it: VIRTIO_CAN_F_LATE_TX_ACK (bit 3) negotiated: 0 |
| rtr.control | PASS | [run A] RTR not negotiated (bit 2 = 0): send rc 1 (write: Invalid argument), tx_invalid 0 -> 1, on the bus: 0 |
| malformed-rx.control | PASS | [run A] device not corrupting: 10/10 of ids 7E0-7E9 received, rx_dropped 0 -> 0 |
| late-ack.negotiated | PASS | [run B] VIRTIO_CAN_F_LATE_TX_ACK (bit 3) negotiated: 1, features 0x10000000f |
| late-ack.burst | PASS | [run B] 40 frames (more than the 32 Txq slots, so the software queue is used): on the bus in order: yes; tx_ok +40, tx_not_ok +0, tx_queue_full +0; sender: flood: sent 40 classic8 frames in 0.001 s = 40123 frames/s (target 0, 0 = unpaced; ENOBUFS retries 0) |
| late-ack.delay-observed | PASS | [run B] first to last frame on the bus: 0.805 s (want >= 0.75 s for 40 acks held 20 ms each); tx_ok when the sender returned: +1 of 40, so completions came later |
| rtr.negotiated | PASS | [run B] VIRTIO_CAN_F_RTR_FRAMES (bit 2) negotiated: 1 |
| rtr.tx | PASS | [run B] QNX sent 123#R (rc 0); on the host bus: 123#R  |
| rtr.rx | PASS | [run B] host sent 124#R; QNX received:      124 RTR[00] \| |
| malformed-rx.dropped | PASS | [run B] QNX received ids: 7E0 7E4 7E7 7E9 (want 7E0 7E4 7E7 7E9); rx_dropped +6 (want 6: short used length, classic length 9, undefined flag, msg_type TX, RTR+FD, FD length 65) |
| malformed-rx.bogus-used-id | PASS | [run B] device reported used id 71 (Rxq has 64): driver log 'bogus Rxq used id 71', frames after it still received: yes |
| malformed-rx.rtr-negotiated | PASS | [run B] RTR negotiated: id 7E7 with the RTR flag is delivered as RTR:      7E7 RTR[02]  |
| classic-only.negotiated | PASS | [run C] VIRTIO_CAN_F_CAN_FD (bit 1) negotiated: 0; 'ifconfig can0 mtu 72' rc 1: ifconfig: ioctl SIOCSIFMTU (set mtu): Invalid argument |
| classic-only.fd-refused | PASS | [run C] FD send rc 1 (write: Message too long); FD frame on the bus: 0; classic frame on the bus: 1 |
| malformed-rx.rtr-unnegotiated | PASS | [run C] RTR not negotiated: RTR-flagged 7E7 received: 0, good 7E0 received: 1, rx_dropped +1 |
| ctrl.control | PASS | [run C] backend alive: down/up gives no control timeout (log lines 0 -> 0), 'can0: flags=41<UP,RUNNING> metric 0 mtu 16' |
| ctrl.backend-dies | PASS | [run C] backend stopped then killed during STOP: driver log 'control request 0x0202 timed out'; 'ifconfig can0 down' returned in 1.1 s (rc=0); guest still answers (QNX 8.0.0); later 'ifconfig can0 up' returned in 0.12 s (rc=0), link 'can0: flags=1<UP> metric 0 mtu 16' |
| busoff.stock-backend-control | PASS | [run D] unpatched backend: the busoff.status-bit check came out FAIL (must FAIL); busoff 0 -> 0 |
