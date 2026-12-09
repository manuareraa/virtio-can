/* SPDX-License-Identifier: Apache-2.0 */
/* QNX 8.0 compatibility shim for unmodified Linux SocketCAN code (virtio-can repo, compat/qnx).
 * Original work, written from the POSIX/Linux man-page API descriptions; no Linux source used. */
#define bswap_16(x) __builtin_bswap16(x)
#define bswap_32(x) __builtin_bswap32(x)
#define bswap_64(x) __builtin_bswap64(x)
