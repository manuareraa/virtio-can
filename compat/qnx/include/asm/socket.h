/* SPDX-License-Identifier: Apache-2.0 */
/* QNX 8.0 compatibility shim for unmodified Linux SocketCAN code (virtio-can repo, compat/qnx).
 * Original work, written from the POSIX/Linux man-page API descriptions; no Linux source used. */
/* Linux-only SOL_SOCKET options. Values are private to this shim: qnxc_setsockopt() intercepts
 * them (io-sock does not support them) so they never reach io-sock. */
#ifndef QNXC_ASM_SOCKET_H
#define QNXC_ASM_SOCKET_H
#define SO_TIMESTAMPING 0x7ff1
#define SO_RXQ_OVFL     0x7ff2
#endif
