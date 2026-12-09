/* SPDX-License-Identifier: Apache-2.0 */
/* QNX 8.0 compatibility shim for unmodified Linux SocketCAN code (virtio-can repo, compat/qnx).
 * Original work, written from the POSIX/Linux man-page API descriptions; no Linux source used. */
/* Force-included (-include qnx_compat.h) into every upstream file. Only setsockopt() is
 * redirected, so the Linux-only options in <asm/socket.h> can be accepted and reported. */
#ifndef QNXC_COMPAT_H
#define QNXC_COMPAT_H
#include <sys/types.h>
#include <sys/socket.h>
int qnxc_setsockopt(int fd, int level, int name, const void *val, socklen_t len);
#define setsockopt qnxc_setsockopt
#endif
