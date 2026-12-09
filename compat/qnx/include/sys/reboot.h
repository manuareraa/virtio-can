/* SPDX-License-Identifier: Apache-2.0 */
/* QNX 8.0 compatibility shim for unmodified Linux SocketCAN code (virtio-can repo, compat/qnx).
 * Original work, written from the POSIX/Linux man-page API descriptions; no Linux source used. */
/* reboot() is only used for the optional "-r" NMT reset_node action; not supported here. */
#include <errno.h>
static inline int reboot(int cmd) { (void)cmd; errno = ENOSYS; return -1; }
