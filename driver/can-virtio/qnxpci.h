/* SPDX-License-Identifier: Apache-2.0
 *
 * Thin wrapper over the QNX pci-server client API (<pci/pci.h>) and QNX
 * interrupt events, for devs-can-virtio.so.
 *
 * Why this exists: on QNX 8.0, io-sock's mods-pci.so did not offer the
 * VIRTIO CAN function (class 0x07/0x80) to a DRIVER_MODULE(..., pci, ...)
 * driver: the probe was never called, while pci-tool listed the function.
 * (io-sock's PCI drivers are network drivers; other non-network classes,
 * such as a native CAN controller at 0x0c/0x09, were not tested.)
 * The driver therefore finds and owns its PCI function directly through
 * pci-server, the same way a QNX resource-manager driver does, and runs
 * as a pseudo-device module.
 *
 * This header uses only fixed-width C types so that it can be included from
 * the FreeBSD-flavoured io-sock code without pulling in QNX system headers.
 */
#ifndef QNXPCI_H
#define QNXPCI_H

#include <stdint.h>

#define QPCI_MAX_BAR 6

struct qpci_bar {
	volatile uint8_t *va;       /* NULL until mapped */
	uint64_t          pa;
	uint64_t          len;
	int               present;
	int               is_io;
};

struct qpci {
	void            *hdl;       /* pci_devhdl_t */
	uint32_t         bdf;       /* pci_bdf_t */
	struct qpci_bar  bar[QPCI_MAX_BAR];
	int              irq;       /* legacy INTx vector, -1 if none */
};

struct qpci_intr {
	int   chid;
	int   coid;
	int   iid;
	int   irq;
};

/* Find the idx'th function with vid:did (any class), attach to it as
 * exclusive owner, enable memory decoding and bus mastering and read its
 * BARs and INTx vector. Returns 0, ENODEV when there is no idx'th function,
 * or another errno. */
int  qpci_open(unsigned idx, uint16_t vid, uint16_t did, struct qpci *p);
void qpci_close(struct qpci *p);
int  qpci_cfg_read(struct qpci *p, unsigned off, unsigned width, uint32_t *val);
/* Map (once) and return a memory BAR, or NULL. */
volatile uint8_t *qpci_map_bar(struct qpci *p, int bar);
/* "pci0:0:4:0" style location for log messages. */
void qpci_location(struct qpci *p, char *buf, unsigned len);

/* Interrupt delivery as pulses on a private channel. The waiting thread calls
 * qpci_intr_wait() in a loop: 1 = interrupt (call qpci_intr_unmask() after
 * servicing), 0 = stop requested, -1 = error. */
int  qpci_intr_attach(struct qpci *p, int prio, struct qpci_intr *in);
int  qpci_intr_wait(struct qpci_intr *in);
void qpci_intr_unmask(struct qpci_intr *in);
void qpci_intr_stop(struct qpci_intr *in);
void qpci_intr_detach(struct qpci_intr *in);
/* Ask for I/O privilege on the calling thread (needed by some kernels for
 * InterruptUnmask). Returns 0 or errno. */
int  qpci_thread_io(void);

#endif /* QNXPCI_H */
