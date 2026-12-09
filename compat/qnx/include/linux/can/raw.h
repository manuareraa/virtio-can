/* SPDX-License-Identifier: Apache-2.0 */
/* QNX 8.0 compatibility shim for unmodified Linux SocketCAN code (virtio-can repo, compat/qnx).
 * Original work, written from the POSIX/Linux man-page API descriptions; no Linux source used. */
/* io-sock SocketCAN (qnx/socketcan, Apache-2.0) defines the Linux SocketCAN API in one header. */
#include <hw/socketcan.h>
#ifndef CAN_ERR_CRTL_ACTIVE
#define CAN_ERR_CRTL_ACTIVE 0x40 /* "back to error active", absent from io-sock socketcan.h */
#endif
