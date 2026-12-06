/* SPDX-License-Identifier: Apache-2.0
 *
 * QNX pci-server and interrupt-event glue for devs-can-virtio.so.
 * Written from the QNX SDP 8.0 headers (<pci/pci.h>, <sys/neutrino.h>,
 * <sys/mman.h>) and their documentation. See qnxpci.h for why the driver
 * does not go through mods-pci.so.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/siginfo.h>
#include <pci/pci.h>

#include "qnxpci.h"

#define QPCI_PULSE_INTR  (_PULSE_CODE_MINAVAIL + 0)
#define QPCI_PULSE_STOP  (_PULSE_CODE_MINAVAIL + 1)

#define CMD_MEM          0x0002u
#define CMD_BUSMASTER    0x0004u
#define CMD_INTX_DISABLE 0x0400u

int
qpci_open(unsigned idx, uint16_t vid, uint16_t did, struct qpci *p)
{
	pci_bdf_t bdf;
	pci_err_t err;
	pci_ba_t ba[QPCI_MAX_BAR];
	pci_irq_t irq[1];
	int_t nba = QPCI_MAX_BAR, nirq = 1, i;
	pci_cmd_t cmd = 0, got = 0;

	memset(p, 0, sizeof(*p));
	p->irq = -1;
	bdf = pci_device_find(idx, vid, did, PCI_CCODE_ANY);
	if (bdf == PCI_BDF_NONE)
		return (ENODEV);
	p->bdf = bdf;
	p->hdl = pci_device_attach(bdf, pci_attachFlags_EXCLUSIVE_OWNER, &err);
	if (p->hdl == NULL)
		return (err != PCI_ERR_OK ? (int)err : EIO);

	err = pci_device_read_ba(p->hdl, &nba, ba, pci_reqType_e_UNSPECIFIED);
	if (err != PCI_ERR_OK) {
		qpci_close(p);
		return ((int)err);
	}
	for (i = 0; i < nba; i++) {
		int b = ba[i].bar_num;
		if (b < 0 || b >= QPCI_MAX_BAR)
			continue;
		p->bar[b].present = 1;
		p->bar[b].pa = ba[i].addr;
		p->bar[b].len = ba[i].size;
		p->bar[b].is_io = (ba[i].type == pci_asType_e_IO);
	}

	if (pci_device_read_irq(p->hdl, &nirq, irq) == PCI_ERR_OK && nirq >= 1)
		p->irq = irq[0];

	/* Memory decode + bus master on, INTx not masked. */
	if (pci_device_read_cmd(bdf, &cmd) == PCI_ERR_OK) {
		cmd = (pci_cmd_t)((cmd | CMD_MEM | CMD_BUSMASTER) & ~CMD_INTX_DISABLE);
		err = pci_device_write_cmd(p->hdl, cmd, &got);
		if (err != PCI_ERR_OK) {
			qpci_close(p);
			return ((int)err);
		}
	}
	return (0);
}

void
qpci_close(struct qpci *p)
{
	int i;

	for (i = 0; i < QPCI_MAX_BAR; i++) {
		if (p->bar[i].va != NULL)
			munmap_device_memory((void *)p->bar[i].va, p->bar[i].len);
		p->bar[i].va = NULL;
	}
	if (p->hdl != NULL)
		pci_device_detach(p->hdl);
	p->hdl = NULL;
}

int
qpci_cfg_read(struct qpci *p, unsigned off, unsigned width, uint32_t *val)
{
	pci_err_t err;

	switch (width) {
	case 1: { uint8_t v = 0;  err = pci_device_cfg_rd8(p->bdf, off, &v);  *val = v; break; }
	case 2: { uint16_t v = 0; err = pci_device_cfg_rd16(p->bdf, off, &v); *val = v; break; }
	case 4: { uint32_t v = 0; err = pci_device_cfg_rd32(p->bdf, off, &v); *val = v; break; }
	default: return (EINVAL);
	}
	return ((int)err);
}

volatile uint8_t *
qpci_map_bar(struct qpci *p, int bar)
{
	void *va;

	if (bar < 0 || bar >= QPCI_MAX_BAR || !p->bar[bar].present || p->bar[bar].is_io)
		return (NULL);
	if (p->bar[bar].va != NULL)
		return (p->bar[bar].va);
	va = mmap_device_memory(NULL, p->bar[bar].len, PROT_READ | PROT_WRITE | PROT_NOCACHE,
	    0, p->bar[bar].pa);
	if (va == MAP_FAILED)
		return (NULL);
	p->bar[bar].va = va;
	return (p->bar[bar].va);
}

void
qpci_location(struct qpci *p, char *buf, unsigned len)
{
	snprintf(buf, len, "pci%u:%u:%u", (unsigned)PCI_BUS(p->bdf),
	    (unsigned)PCI_DEV(p->bdf), (unsigned)PCI_FUNC(p->bdf));
}

int
qpci_intr_attach(struct qpci *p, int prio, struct qpci_intr *in)
{
	struct sigevent ev;

	memset(in, 0, sizeof(*in));
	in->chid = in->coid = in->iid = -1;
	in->irq = p->irq;
	if (p->irq < 0)
		return (ENXIO);
	/* Fixed priority: the receiving thread keeps its own priority (set by
	 * the caller) instead of taking the pulse priority. */
	in->chid = ChannelCreate(_NTO_CHF_PRIVATE | _NTO_CHF_FIXED_PRIORITY);
	if (in->chid == -1)
		return (errno);
	in->coid = ConnectAttach(0, 0, in->chid, _NTO_SIDE_CHANNEL, 0);
	if (in->coid == -1) {
		int e = errno;
		qpci_intr_detach(in);
		return (e);
	}
	SIGEV_PULSE_INIT(&ev, in->coid, prio, QPCI_PULSE_INTR, 0);
	SIGEV_MAKE_UPDATEABLE(&ev);
	if (MsgRegisterEvent(&ev, in->coid) == -1) {
		/* Older kernels or no secure events: an unregistered event still
		 * works there. */
		SIGEV_PULSE_INIT(&ev, in->coid, prio, QPCI_PULSE_INTR, 0);
	}
	in->iid = InterruptAttachEvent(p->irq, &ev, _NTO_INTR_FLAGS_TRK_MSK);
	if (in->iid == -1) {
		int e = errno;
		qpci_intr_detach(in);
		return (e);
	}
	return (0);
}

int
qpci_intr_wait(struct qpci_intr *in)
{
	struct _pulse pulse;

	for (;;) {
		if (MsgReceivePulse(in->chid, &pulse, sizeof(pulse), NULL) == -1) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		if (pulse.code == QPCI_PULSE_INTR)
			return (1);
		if (pulse.code == QPCI_PULSE_STOP)
			return (0);
	}
}

void
qpci_intr_unmask(struct qpci_intr *in)
{
	if (in->iid != -1)
		InterruptUnmask(in->irq, in->iid);
}

void
qpci_intr_stop(struct qpci_intr *in)
{
	if (in->coid != -1)
		MsgSendPulse(in->coid, -1, QPCI_PULSE_STOP, 0);
}

void
qpci_intr_detach(struct qpci_intr *in)
{
	if (in->iid != -1)
		InterruptDetach(in->iid);
	if (in->coid != -1)
		ConnectDetach(in->coid);
	if (in->chid != -1)
		ChannelDestroy(in->chid);
	in->iid = in->coid = in->chid = -1;
}

int
qpci_thread_io(void)
{
	return (ThreadCtl(_NTO_TCTL_IO, 0) == -1 ? errno : 0);
}
