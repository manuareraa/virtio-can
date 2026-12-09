/* SPDX-License-Identifier: Apache-2.0 */
/* QNX 8.0 compatibility shim for unmodified Linux SocketCAN code (virtio-can repo, compat/qnx).
 * Original work, written from the POSIX/Linux man-page API descriptions; no Linux source used. */
#define __LITTLE_ENDIAN 1234
#define __BIG_ENDIAN    4321
#if defined(__LITTLEENDIAN__) || defined(__x86_64__) || defined(__AARCH64EL__)
#define __BYTE_ORDER __LITTLE_ENDIAN
#else
#define __BYTE_ORDER __BIG_ENDIAN
#endif
