/* SPDX-License-Identifier: Apache-2.0 */
/* QNX 8.0 compatibility shim for unmodified Linux SocketCAN code (virtio-can repo, compat/qnx).
 * Original work, written from the POSIX/Linux man-page API descriptions; no Linux source used. */
#ifndef QNXC_SYS_EVENTFD_H
#define QNXC_SYS_EVENTFD_H
#include <fcntl.h>
#define EFD_NONBLOCK O_NONBLOCK
#define EFD_CLOEXEC  0
int eventfd(unsigned int initval, int flags);
#endif
