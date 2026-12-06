/* SPDX-License-Identifier: Apache-2.0
 *
 * devs-can-virtio.so: VIRTIO 1.4 CAN device driver for QNX io-sock SocketCAN.
 *
 * One PCI function (vendor 0x1af4, device 0x1040 + 36) becomes one SocketCAN
 * interface (canN) through the qnx/socketcan board API (hw/libsockcan.h).
 * Written from the VIRTIO 1.4 specification text, section 5.21 "CAN Device".
 * See CLEANROOM.md for the sources used.
 *
 * Queues: 0 = Txq, 1 = Rxq, 2 = Controlq.
 *   Txq:  each slot is a 2-descriptor chain: device-readable virtio_can_tx_out
 *         (header + sdu) then device-writable virtio_can_tx_in (result).
 *   Rxq:  every descriptor is a device-writable 80-byte buffer (header + 64).
 *   Ctrlq: one request at a time, polled (START/STOP are rare).
 * Interrupts: MSI-X vector 0 = configuration change (bus-off), vector 1 =
 * Txq + Rxq. Falls back to legacy INTx with the ISR status register.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/endian.h>
#include <sys/bus.h>
#include <sys/rman.h>
#include <sys/mbuf.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/sysctl.h>
#include <machine/bus.h>
#include <machine/resource.h>
#include <net/if.h>
#include <net/if_var.h>
#include <net/if_clone.h>
#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>
#include <qnx/qnx_modload.h>
#include <hw/libsockcan.h>

#include "device_if.h"
#include "bus_if.h"
#include "vtpci.h"

#define VTCAN_QSIZE_MAX     256     /* descriptors per queue we will use */
#define VTCAN_SWQ_MAX       1024    /* frames queued in software when Txq is full */
#define VTCAN_TX_SLOT_SZ    96      /* 80-byte tx_out + 1-byte tx_in, padded */
#define VTCAN_TX_IN_OFF     80
#define VTCAN_RX_BUF_SZ     ((uint32_t)sizeof(struct virtio_can_frame))   /* 80 */
#define VTCAN_CTRL_TIMEOUT_US 1000000

static int vtcan_debug = 0;
static int s_drvr_ver = IOSOCK_VERSION_CUR;
static SYSCTL_NODE(_hw, OID_AUTO, vtcan, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "virtio-can driver");
SYSCTL_INT(_hw_vtcan, OID_AUTO, debug, CTLFLAG_RWTUN, &vtcan_debug, 0,
    "0 quiet, 1 state changes, 2 every frame");
SYSCTL_INT(_qnx_driver, OID_AUTO, vtcan, CTLFLAG_RD, &s_drvr_ver, 0, "Version");

struct vtcan_softc;

/* The socketcan device. sockcan_dev_t must come first (libsockcan.h). */
struct vtcan_ifc {
	sockcan_dev_t       sc;
	struct vtcan_softc *vsc;
};

struct vtcan_softc {
	device_t            dev;
	struct vtpci        vp;
	struct vtq          txq, rxq, ctlq;
	struct mtx          mtx;        /* queues, slots, state */
	struct mtx          ctl_mtx;    /* serialises control requests */

	struct vtcan_ifc   *ifc;
	struct ifnet       *ifp;

	/* DMA area: tx slots, rx buffers, control buffers */
	char               *dma;
	size_t              dmasize;
	bus_addr_t          dma_pa;
	uint16_t            ntx;        /* tx slots (Txq size / 2) */
	uint16_t            nrx;        /* rx buffers (Rxq size) */
	uint16_t            nfree;
	uint16_t           *free_slot;
	uint8_t            *slot_busy;
	char               *tx_area;
	char               *rx_area;
	struct virtio_can_control_out *ctl_out;
	struct virtio_can_control_in  *ctl_in;
	bus_addr_t          tx_pa, rx_pa, ctl_out_pa, ctl_in_pa;
	bool                ctl_broken;

	struct mbufq        swq;
	bool                started;
	bool                has_fd, has_rtr, has_late_ack;

	bool                msix;
	int                 nirq;
	struct resource    *irq[2];
	int                 irq_rid[2];
	void               *ih[2];

	/* statistics (sysctl dev.vtcan.N.*) */
	uint64_t            st_tx_ok, st_tx_nok, st_tx_qfull, st_tx_inval;
	uint64_t            st_rx_ok, st_rx_drop, st_busoff, st_irq;
};

static void vtcan_txeof_locked(struct vtcan_softc *);
static void vtcan_drain_swq_locked(struct vtcan_softc *);

/* ------------------------------------------------------------------ */
/* Frame conversion                                                    */
/* ------------------------------------------------------------------ */

/* SocketCAN frame (can_frame or canfd_frame in an mbuf) -> virtio_can_tx_out.
 * Returns 0 and the number of bytes to send, or an errno. */
static int
vtcan_encode(struct vtcan_softc *sc, struct mbuf *m, struct virtio_can_frame *f,
    uint32_t *outlen)
{
	union {
		struct can_frame   c;
		struct canfd_frame fd;
	} u;
	int mlen = m->m_pkthdr.len;
	uint32_t canid, flags = 0, len;

	if (mlen != (int)CAN_MTU && mlen != (int)CANFD_MTU)
		return (EINVAL);
	m_copydata(m, 0, mlen, (caddr_t)&u);
	canid = u.c.can_id;
	if (canid & CAN_ERR_FLAG)
		return (EINVAL);            /* error frames are receive-only */

	memset(f, 0, sizeof(f->hdr));
	if (mlen == (int)CANFD_MTU) {
		if (!sc->has_fd || sc->ifp->if_mtu != CANFD_MTU)
			return (EINVAL);
		if (canid & CAN_RTR_FLAG)
			return (EINVAL);    /* no remote frames in CAN FD */
		len = u.fd.len;
		if (len > VIRTIO_CAN_MAX_SDU_FD)
			return (EINVAL);
		flags |= VIRTIO_CAN_FLAGS_FD;
		memcpy(f->sdu, u.fd.data, len);
	} else {
		len = u.c.len;
		if (len > VIRTIO_CAN_MAX_SDU_CLASSIC)
			return (EINVAL);
		if (canid & CAN_RTR_FLAG) {
			if (!sc->has_rtr)
				return (EINVAL);
			flags |= VIRTIO_CAN_FLAGS_RTR;
			/* The spec does not define the sdu of an RTR frame; send
			 * length bytes of zeros so length always matches the
			 * bytes present. */
			memset(f->sdu, 0, len);
		} else {
			memcpy(f->sdu, u.c.data, len);
		}
		if (len == 8 && u.c.len8_dlc > 8 && u.c.len8_dlc <= CAN_MAX_RAW_DLC)
			f->hdr.reserved_classic_dlc = u.c.len8_dlc;
	}
	if (canid & CAN_EFF_FLAG) {
		flags |= VIRTIO_CAN_FLAGS_EXTENDED;
		canid &= CAN_EFF_MASK;
	} else {
		canid &= CAN_SFF_MASK;
	}
	f->hdr.msg_type = htole16(VIRTIO_CAN_TX);
	f->hdr.length   = htole16((uint16_t)len);
	f->hdr.flags    = htole32(flags);
	f->hdr.can_id   = htole32(canid);
	*outlen = (uint32_t)sizeof(f->hdr) + len;
	return (0);
}

/* virtio_can_rx -> new mbuf holding a can_frame / canfd_frame, or NULL. */
static struct mbuf *
vtcan_decode(struct vtcan_softc *sc, const struct virtio_can_frame *f, uint32_t used_len)
{
	uint32_t flags, canid, len;
	struct mbuf *m;

	if (used_len < sizeof(f->hdr) || le16toh(f->hdr.msg_type) != VIRTIO_CAN_RX)
		return (NULL);
	flags = le32toh(f->hdr.flags);
	canid = le32toh(f->hdr.can_id);
	len   = le16toh(f->hdr.length);
	if (flags & ~VIRTIO_CAN_FLAGS_KNOWN)
		return (NULL);
	if ((flags & VIRTIO_CAN_FLAGS_FD) && !sc->has_fd)
		return (NULL);
	if (len > ((flags & VIRTIO_CAN_FLAGS_FD) ? VIRTIO_CAN_MAX_SDU_FD : VIRTIO_CAN_MAX_SDU_CLASSIC))
		return (NULL);
	if (!(flags & VIRTIO_CAN_FLAGS_RTR) && used_len < sizeof(f->hdr) + len)
		return (NULL);
	if ((flags & VIRTIO_CAN_FLAGS_RTR) && (flags & VIRTIO_CAN_FLAGS_FD))
		return (NULL);

	if (flags & VIRTIO_CAN_FLAGS_EXTENDED)
		canid = (canid & CAN_EFF_MASK) | CAN_EFF_FLAG;
	else
		canid &= CAN_SFF_MASK;
	if (flags & VIRTIO_CAN_FLAGS_RTR)
		canid |= CAN_RTR_FLAG;

	m = m_gethdr(M_NOWAIT, MT_DATA);
	if (m == NULL)
		return (NULL);
	if (flags & VIRTIO_CAN_FLAGS_FD) {
		struct canfd_frame *cf = mtod(m, struct canfd_frame *);
		memset(cf, 0, CANFD_MTU);
		cf->can_id = canid;
		cf->len    = (uint8_t)len;
		cf->flags  = CANFD_FLAGS_FDF;
		memcpy(cf->data, f->sdu, len);
		m->m_len = CANFD_MTU;
	} else {
		struct can_frame *cf = mtod(m, struct can_frame *);
		memset(cf, 0, CAN_MTU);
		cf->can_id = canid;
		cf->len    = (uint8_t)len;
		if (!(flags & VIRTIO_CAN_FLAGS_RTR))
			memcpy(cf->data, f->sdu, len);
		if (len == 8 && f->hdr.reserved_classic_dlc > 8 &&
		    f->hdr.reserved_classic_dlc <= CAN_MAX_RAW_DLC)
			cf->len8_dlc = f->hdr.reserved_classic_dlc;
		m->m_len = CAN_MTU;
	}
	m->m_pkthdr.len   = m->m_len;
	m->m_pkthdr.rcvif = sc->ifp;
	return (m);
}

static struct mbuf *
vtcan_busoff_frame(struct vtcan_softc *sc)
{
	struct mbuf *m = m_gethdr(M_NOWAIT, MT_DATA);
	struct can_frame *cf;

	if (m == NULL)
		return (NULL);
	cf = mtod(m, struct can_frame *);
	memset(cf, 0, CAN_MTU);
	cf->can_id = CAN_ERR_FLAG | CAN_ERR_BUSOFF;
	cf->len    = CAN_ERR_DLC;
	m->m_len = m->m_pkthdr.len = CAN_MTU;
	m->m_pkthdr.rcvif = sc->ifp;
	return (m);
}

static void
vtcan_deliver(struct vtcan_softc *sc, struct mbufq *q)
{
	struct mbuf *m;

	while ((m = mbufq_dequeue(q)) != NULL) {
		can_tag_data_t tag = {
			.flags  = (m->m_len > (int)CAN_MTU) ? CANMSG_FLAG_FD_FRAME : 0,
			.sender = NULL,
		};
		sockcan_output(&sc->ifc->sc, m, &tag);
	}
}

/* ------------------------------------------------------------------ */
/* Transmit                                                            */
/* ------------------------------------------------------------------ */

static int
vtcan_tx_slot_locked(struct vtcan_softc *sc, struct mbuf *m)
{
	struct virtio_can_frame *f;
	uint32_t len;
	uint16_t slot;
	int err;

	if (sc->nfree == 0)
		return (ENOBUFS);
	slot = sc->free_slot[sc->nfree - 1];
	f = (struct virtio_can_frame *)(sc->tx_area + (size_t)slot * VTCAN_TX_SLOT_SZ);
	err = vtcan_encode(sc, m, f, &len);
	if (err != 0)
		return (err);
	sc->nfree--;
	sc->slot_busy[slot] = 1;
	*(volatile uint8_t *)(sc->tx_area + (size_t)slot * VTCAN_TX_SLOT_SZ + VTCAN_TX_IN_OFF) = 0xff;
	sc->txq.desc[2 * slot].len = htole32(len);
	vtq_push(&sc->txq, (uint16_t)(2 * slot));
	if (vtcan_debug >= 2)
		device_printf(sc->dev, "tx slot %u id 0x%x len %u\n", slot,
		    le32toh(f->hdr.can_id), le16toh(f->hdr.length));
	return (0);
}

static int
vtcan_transmit(struct ifnet *ifp, struct mbuf *m)
{
	struct vtcan_ifc *ifc = ifp->if_softc;
	struct vtcan_softc *sc = ifc->vsc;
	struct virtio_can_frame probe;
	uint32_t len;
	int err;

	/* Validate up front so the sender sees EINVAL for bad frames. */
	err = vtcan_encode(sc, m, &probe, &len);
	if (err != 0) {
		sc->st_tx_inval++;
		m_freem(m);
		return (err);
	}

	mtx_lock(&sc->mtx);
	if (!sc->started) {
		mtx_unlock(&sc->mtx);
		m_freem(m);
		return (ENETDOWN);
	}
	vtcan_txeof_locked(sc);
	if (mbufq_len(&sc->swq) == 0 && vtcan_tx_slot_locked(sc, m) == 0) {
		vtq_publish(&sc->txq);
		vtq_kick(&sc->vp, &sc->txq);
		mtx_unlock(&sc->mtx);
		m_freem(m);
		return (0);
	}
	if (mbufq_enqueue(&sc->swq, m) != 0) {
		sc->st_tx_qfull++;
		mtx_unlock(&sc->mtx);
		m_freem(m);
		return (ENOBUFS);
	}
	mtx_unlock(&sc->mtx);
	return (0);
}

static void
vtcan_drain_swq_locked(struct vtcan_softc *sc)
{
	struct mbuf *m;
	int n = 0;

	while (sc->nfree > 0 && (m = mbufq_dequeue(&sc->swq)) != NULL) {
		if (vtcan_tx_slot_locked(sc, m) == 0)
			n++;
		else
			if_inc_counter(sc->ifp, IFCOUNTER_OERRORS, 1);
		m_freem(m);
	}
	if (n > 0) {
		vtq_publish(&sc->txq);
		vtq_kick(&sc->vp, &sc->txq);
	}
}

static void
vtcan_check_status_locked(struct vtcan_softc *sc, struct mbufq *errq)
{
	uint16_t st = vtpci_devcfg_read16(&sc->vp, 0);
	struct mbuf *m;

	if ((st & VIRTIO_CAN_S_CTRL_BUSOFF) == 0 || !sc->started)
		return;
	/* Spec 5.21.6.4: the controller is now STOPPED. */
	sc->started = false;
	sc->st_busoff++;
	sc->ifp->if_drv_flags &= ~IFF_DRV_RUNNING;
	mbufq_drain(&sc->swq);
	device_printf(sc->dev, "bus-off: controller stopped; "
	    "\"ifconfig %s down up\" restarts it\n", sc->ifp->if_xname);
	if ((m = vtcan_busoff_frame(sc)) != NULL)
		mbufq_enqueue(errq, m);
}

/* Reclaim completed Txq chains. Called with sc->mtx held. */
static void
vtcan_txeof_locked(struct vtcan_softc *sc)
{
	uint32_t id, len;

	while (vtq_pop_used(&sc->txq, &id, &len)) {
		uint16_t slot = (uint16_t)(id / 2);
		uint8_t res;

		if ((id & 1) || slot >= sc->ntx || !sc->slot_busy[slot]) {
			device_printf(sc->dev, "bogus Txq used id %u\n", id);
			continue;
		}
		res = *(volatile uint8_t *)(sc->tx_area + (size_t)slot * VTCAN_TX_SLOT_SZ + VTCAN_TX_IN_OFF);
		if (res == VIRTIO_CAN_RESULT_OK) {
			sc->st_tx_ok++;
			if_inc_counter(sc->ifp, IFCOUNTER_OPACKETS, 1);
		} else {
			sc->st_tx_nok++;
			if_inc_counter(sc->ifp, IFCOUNTER_OERRORS, 1);
		}
		sc->slot_busy[slot] = 0;
		sc->free_slot[sc->nfree++] = slot;
	}
	if (sc->started && mbufq_len(&sc->swq) > 0)
		vtcan_drain_swq_locked(sc);
}

/* ------------------------------------------------------------------ */
/* Receive and interrupts                                              */
/* ------------------------------------------------------------------ */

static void
vtcan_rxeof(struct vtcan_softc *sc, struct mbufq *out)
{
	uint32_t id, len;
	int n = 0;

	while (vtq_pop_used(&sc->rxq, &id, &len)) {
		if (id >= sc->nrx) {
			device_printf(sc->dev, "bogus Rxq used id %u\n", id);
			continue;
		}
		if (sc->started) {
			struct mbuf *m = vtcan_decode(sc,
			    (struct virtio_can_frame *)(sc->rx_area + (size_t)id * VTCAN_RX_BUF_SZ), len);
			if (m != NULL && mbufq_enqueue(out, m) == 0) {
				sc->st_rx_ok++;
			} else {
				if (m != NULL)
					m_freem(m);
				sc->st_rx_drop++;
				if_inc_counter(sc->ifp, IFCOUNTER_IERRORS, 1);
			}
		}
		vtq_push(&sc->rxq, (uint16_t)id);   /* recycle the buffer */
		n++;
	}
	if (n > 0) {
		vtq_publish(&sc->rxq);
		vtq_kick(&sc->vp, &sc->rxq);
	}
}

static void
vtcan_queue_work(struct vtcan_softc *sc, bool config)
{
	struct mbufq q;
	uint64_t nok_before;

	mbufq_init(&q, INT_MAX);
	mtx_lock(&sc->mtx);
	sc->st_irq++;
	nok_before = sc->st_tx_nok;
	vtcan_txeof_locked(sc);
	vtcan_rxeof(sc, &q);
	/* A failed transmission may mean bus-off; the device may not raise a
	 * configuration interrupt for it, so look at the status too. */
	if (config || sc->st_tx_nok != nok_before)
		vtcan_check_status_locked(sc, &q);
	mtx_unlock(&sc->mtx);
	if (config && sc->ifp != NULL && !(sc->ifp->if_drv_flags & IFF_DRV_RUNNING))
		if_link_state_change(sc->ifp, LINK_STATE_DOWN);
	vtcan_deliver(sc, &q);
}

static void
vtcan_intr_vq(void *arg)
{
	struct vtcan_softc *sc = arg;

	if (sc->ifp != NULL)
		vtcan_queue_work(sc, false);
}

static void
vtcan_intr_config(void *arg)
{
	struct vtcan_softc *sc = arg;

	if (sc->ifp != NULL)
		vtcan_queue_work(sc, true);
}

static void
vtcan_intr_intx(void *arg)
{
	struct vtcan_softc *sc = arg;
	uint8_t isr = vtpci_read_isr(&sc->vp);   /* read clears it */

	if (isr == 0 || sc->ifp == NULL)
		return;
	vtcan_queue_work(sc, (isr & VPCI_ISR_CONFIG) != 0);
}

/* ------------------------------------------------------------------ */
/* Control queue                                                       */
/* ------------------------------------------------------------------ */

static int
vtcan_ctrl(struct vtcan_softc *sc, uint16_t msg)
{
	uint32_t id, len;
	int i, got = 0, err;
	uint8_t res;

	mtx_lock(&sc->ctl_mtx);
	if (sc->ctl_broken) {
		mtx_unlock(&sc->ctl_mtx);
		return (EIO);
	}
	sc->ctl_out->msg_type = htole16(msg);
	*(volatile uint8_t *)&sc->ctl_in->result = 0xff;
	vtq_push(&sc->ctlq, 0);
	vtq_publish(&sc->ctlq);
	vtq_kick(&sc->vp, &sc->ctlq);
	for (i = 0; i < VTCAN_CTRL_TIMEOUT_US / 10; i++) {
		if (vtq_pop_used(&sc->ctlq, &id, &len)) {
			got = 1;
			break;
		}
		DELAY(10);
	}
	if (!got) {
		/* The chain is still owned by the device: never reuse it. */
		sc->ctl_broken = true;
		mtx_unlock(&sc->ctl_mtx);
		device_printf(sc->dev, "control request 0x%04x timed out\n", msg);
		return (ETIMEDOUT);
	}
	res = *(volatile uint8_t *)&sc->ctl_in->result;
	err = (res == VIRTIO_CAN_RESULT_OK) ? 0 : EIO;
	mtx_unlock(&sc->ctl_mtx);
	if (vtcan_debug >= 1)
		device_printf(sc->dev, "control 0x%04x -> %u\n", msg, res);
	return (err);
}

static int
vtcan_start(struct vtcan_softc *sc)
{
	int err = vtcan_ctrl(sc, VIRTIO_CAN_SET_CTRL_MODE_START);

	if (err != 0)
		return (err);
	mtx_lock(&sc->mtx);
	sc->started = true;
	sc->ifp->if_drv_flags |= IFF_DRV_RUNNING;
	mtx_unlock(&sc->mtx);
	if_link_state_change(sc->ifp, LINK_STATE_UP);
	return (0);
}

static int
vtcan_stop(struct vtcan_softc *sc)
{
	bool was;
	int err = 0;

	mtx_lock(&sc->mtx);
	was = sc->started;
	sc->started = false;
	sc->ifp->if_drv_flags &= ~IFF_DRV_RUNNING;
	mbufq_drain(&sc->swq);
	mtx_unlock(&sc->mtx);
	if (was)
		err = vtcan_ctrl(sc, VIRTIO_CAN_SET_CTRL_MODE_STOP);
	mtx_lock(&sc->mtx);
	vtcan_txeof_locked(sc);   /* pending TX complete NOT_OK after STOP */
	mtx_unlock(&sc->mtx);
	if_link_state_change(sc->ifp, LINK_STATE_DOWN);
	return (err);
}

/* ------------------------------------------------------------------ */
/* ifnet hooks                                                          */
/* ------------------------------------------------------------------ */

static void
vtcan_qflush(struct ifnet *ifp)
{
	struct vtcan_softc *sc = ((struct vtcan_ifc *)ifp->if_softc)->vsc;

	mtx_lock(&sc->mtx);
	mbufq_drain(&sc->swq);
	mtx_unlock(&sc->mtx);
}

static int
vtcan_ioctl(struct ifnet *ifp, u_long cmd, caddr_t data)
{
	struct vtcan_ifc *ifc = ifp->if_softc;
	struct vtcan_softc *sc = ifc->vsc;
	struct ifreq *ifr = (struct ifreq *)data;
	int err = 0;

	switch (cmd) {
	case SIOCSIFFLAGS:
		if (ifp->if_flags & IFF_UP) {
			if (!(ifp->if_drv_flags & IFF_DRV_RUNNING))
				err = vtcan_start(sc);
		} else if (ifp->if_drv_flags & IFF_DRV_RUNNING) {
			err = vtcan_stop(sc);
		}
		break;
	case SIOCSIFMTU:
		if (ifr->ifr_mtu == (int)CAN_MTU) {
			ifp->if_mtu = CAN_MTU;
			ifc->sc.enabled_caps &= ~CANIFC_CAP_CANFD;
		} else if (ifr->ifr_mtu == (int)CANFD_MTU && sc->has_fd) {
			ifp->if_mtu = CANFD_MTU;
			ifc->sc.enabled_caps |= CANIFC_CAP_CANFD;
		} else {
			err = EINVAL;
		}
		break;
	default:
		err = EINVAL;
		break;
	}
	return (err);
}

/* ------------------------------------------------------------------ */
/* newbus                                                              */
/* ------------------------------------------------------------------ */

static int
vtcan_probe(device_t dev)
{
	uint16_t d;

	if (pci_get_vendor(dev) != VIRTIO_PCI_VENDOR_ID)
		return (ENXIO);
	d = pci_get_device(dev);
	if (d != VIRTIO_PCI_MODERN_BASE + VIRTIO_ID_CAN &&
	    !(d >= 0x1000 && d <= 0x103f && pci_get_subdevice(dev) == VIRTIO_ID_CAN))
		return (ENXIO);
	device_set_desc(dev, "VIRTIO CAN (virtio-pci modern)");
	return (BUS_PROBE_DEFAULT);
}

static int vtcan_detach(device_t dev);

static int
vtcan_setup_irq(struct vtcan_softc *sc)
{
	device_t dev = sc->dev;
	int cnt = 2, err, i;

	if (pci_msix_count(dev) >= 2 && pci_alloc_msix(dev, &cnt) == 0) {
		if (cnt == 2) {
			sc->msix = true;
		} else {
			pci_release_msi(dev);
		}
	}
	if (sc->msix) {
		sc->nirq = 2;
		for (i = 0; i < 2; i++) {
			sc->irq_rid[i] = i + 1;
			sc->irq[i] = bus_alloc_resource_any(dev, SYS_RES_IRQ,
			    &sc->irq_rid[i], RF_ACTIVE);
			if (sc->irq[i] == NULL)
				return (ENXIO);
		}
		if (vtpci_set_config_vector(&sc->vp, 0) != 0)
			return (ENXIO);
	} else {
		sc->nirq = 1;
		sc->irq_rid[0] = 0;
		sc->irq[0] = bus_alloc_resource_any(dev, SYS_RES_IRQ,
		    &sc->irq_rid[0], RF_ACTIVE | RF_SHAREABLE);
		if (sc->irq[0] == NULL)
			return (ENXIO);
	}
	(void)err;
	return (0);
}

static int
vtcan_hook_irq(struct vtcan_softc *sc)
{
	int err;

	if (sc->msix) {
		err = bus_setup_intr(sc->dev, sc->irq[0], INTR_TYPE_NET | INTR_MPSAFE,
		    NULL, vtcan_intr_config, sc, &sc->ih[0]);
		if (err == 0)
			err = bus_setup_intr(sc->dev, sc->irq[1], INTR_TYPE_NET | INTR_MPSAFE,
			    NULL, vtcan_intr_vq, sc, &sc->ih[1]);
	} else {
		err = bus_setup_intr(sc->dev, sc->irq[0], INTR_TYPE_NET | INTR_MPSAFE,
		    NULL, vtcan_intr_intx, sc, &sc->ih[0]);
	}
	return (err);
}

static int
vtcan_setup_dma(struct vtcan_softc *sc)
{
	size_t tx_sz, rx_sz, off;
	uint16_t i;

	sc->ntx = sc->txq.size / 2;
	sc->nrx = sc->rxq.size;
	tx_sz = (size_t)sc->ntx * VTCAN_TX_SLOT_SZ;
	rx_sz = (size_t)sc->nrx * VTCAN_RX_BUF_SZ;
	sc->dmasize = roundup2(tx_sz + rx_sz + 64, PAGE_SIZE);
	sc->dma = contigmalloc(sc->dmasize, M_DEVBUF, M_NOWAIT | M_ZERO, 0,
	    ~(vm_paddr_t)0, PAGE_SIZE, 0);
	if (sc->dma == NULL)
		return (ENOMEM);
	sc->dma_pa = vtpci_dma_addr(&sc->vp, sc->dma, sc->dmasize);

	off = 0;
	sc->tx_area = sc->dma + off;  sc->tx_pa = sc->dma_pa + off;  off += tx_sz;
	sc->rx_area = sc->dma + off;  sc->rx_pa = sc->dma_pa + off;  off += rx_sz;
	off = roundup2(off, 16);
	sc->ctl_out = (void *)(sc->dma + off); sc->ctl_out_pa = sc->dma_pa + off; off += 16;
	sc->ctl_in  = (void *)(sc->dma + off); sc->ctl_in_pa  = sc->dma_pa + off;

	sc->free_slot = malloc(sizeof(uint16_t) * sc->ntx, M_DEVBUF, M_WAITOK | M_ZERO);
	sc->slot_busy = malloc(sc->ntx, M_DEVBUF, M_WAITOK | M_ZERO);

	/* Txq: fixed 2-descriptor chains, slot i = descriptors 2i, 2i+1. */
	for (i = 0; i < sc->ntx; i++) {
		bus_addr_t pa = sc->tx_pa + (bus_addr_t)i * VTCAN_TX_SLOT_SZ;
		struct vring_desc *d0 = &sc->txq.desc[2 * i], *d1 = d0 + 1;

		d0->addr  = htole64(pa);
		d0->len   = htole32(sizeof(struct virtio_can_frame_hdr));
		d0->flags = htole16(VRING_DESC_F_NEXT);
		d0->next  = htole16(2 * i + 1);
		d1->addr  = htole64(pa + VTCAN_TX_IN_OFF);
		d1->len   = htole32(sizeof(struct virtio_can_tx_in));
		d1->flags = htole16(VRING_DESC_F_WRITE);
		d1->next  = 0;
		sc->free_slot[sc->nfree++] = (uint16_t)(sc->ntx - 1 - i);
	}
	/* Rxq: one device-writable buffer per descriptor, all posted. */
	for (i = 0; i < sc->nrx; i++) {
		struct vring_desc *d = &sc->rxq.desc[i];

		d->addr  = htole64(sc->rx_pa + (bus_addr_t)i * VTCAN_RX_BUF_SZ);
		d->len   = htole32(VTCAN_RX_BUF_SZ);
		d->flags = htole16(VRING_DESC_F_WRITE);
		d->next  = 0;
		vtq_push(&sc->rxq, i);
	}
	vtq_publish(&sc->rxq);
	/* Ctrlq: descriptor 0 (out) -> 1 (in). */
	sc->ctlq.desc[0].addr  = htole64(sc->ctl_out_pa);
	sc->ctlq.desc[0].len   = htole32(sizeof(struct virtio_can_control_out));
	sc->ctlq.desc[0].flags = htole16(VRING_DESC_F_NEXT);
	sc->ctlq.desc[0].next  = htole16(1);
	sc->ctlq.desc[1].addr  = htole64(sc->ctl_in_pa);
	sc->ctlq.desc[1].len   = htole32(sizeof(struct virtio_can_control_in));
	sc->ctlq.desc[1].flags = htole16(VRING_DESC_F_WRITE);
	return (0);
}

static void
vtcan_add_sysctls(struct vtcan_softc *sc)
{
	struct sysctl_ctx_list *ctx = device_get_sysctl_ctx(sc->dev);
	struct sysctl_oid_list *kids = SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev));

	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "features", CTLFLAG_RD,
	    &sc->vp.features, 0, "negotiated virtio feature bits");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "tx_ok", CTLFLAG_RD, &sc->st_tx_ok, 0, "TX completed OK");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "tx_not_ok", CTLFLAG_RD, &sc->st_tx_nok, 0, "TX completed NOT_OK");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "tx_queue_full", CTLFLAG_RD, &sc->st_tx_qfull, 0, "TX dropped, software queue full");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "tx_invalid", CTLFLAG_RD, &sc->st_tx_inval, 0, "TX rejected as invalid");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "rx_ok", CTLFLAG_RD, &sc->st_rx_ok, 0, "RX delivered");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "rx_dropped", CTLFLAG_RD, &sc->st_rx_drop, 0, "RX dropped (invalid or no mbuf)");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "busoff", CTLFLAG_RD, &sc->st_busoff, 0, "bus-off events");
	SYSCTL_ADD_U64(ctx, kids, OID_AUTO, "interrupts", CTLFLAG_RD, &sc->st_irq, 0, "interrupts handled");
	SYSCTL_ADD_U16(ctx, kids, OID_AUTO, "tx_slots", CTLFLAG_RD, &sc->ntx, 0, "TX slots in Txq");
	SYSCTL_ADD_U16(ctx, kids, OID_AUTO, "rx_buffers", CTLFLAG_RD, &sc->nrx, 0, "RX buffers in Rxq");
	SYSCTL_ADD_BOOL(ctx, kids, OID_AUTO, "msix", CTLFLAG_RD, &sc->msix, 0, "using MSI-X");
}

static int
vtcan_attach(device_t dev)
{
	struct vtcan_softc *sc = device_get_softc(dev);
	struct ifc_data ifd;
	uint64_t want, df;
	uint16_t vq_vec;
	int err;

	sc->dev = dev;
	mtx_init(&sc->mtx, device_get_nameunit(dev), "vtcan", MTX_DEF);
	mtx_init(&sc->ctl_mtx, "vtcan ctrl", NULL, MTX_DEF);
	mbufq_init(&sc->swq, VTCAN_SWQ_MAX);
	pci_enable_busmaster(dev);

	err = vtpci_init(&sc->vp, dev);
	if (err != 0)
		goto fail;

	/* Spec 3.1.1 */
	vtpci_reset(&sc->vp);
	vtpci_add_status(&sc->vp, VIRTIO_STATUS_ACKNOWLEDGE);
	vtpci_add_status(&sc->vp, VIRTIO_STATUS_DRIVER);

	df = vtpci_device_features(&sc->vp);
	if (!(df & (1ULL << VIRTIO_F_VERSION_1)) ||
	    !(df & ((1ULL << VIRTIO_CAN_F_CAN_CLASSIC) | (1ULL << VIRTIO_CAN_F_CAN_FD)))) {
		device_printf(dev, "device features 0x%jx lack VERSION_1 or CAN_CLASSIC/CAN_FD\n",
		    (uintmax_t)df);
		err = ENXIO;
		goto fail;
	}
	want = (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_CAN_F_CAN_CLASSIC) |
	    (1ULL << VIRTIO_CAN_F_CAN_FD) | (1ULL << VIRTIO_CAN_F_LATE_TX_ACK);
	if (df & (1ULL << VIRTIO_CAN_F_CAN_CLASSIC))
		want |= 1ULL << VIRTIO_CAN_F_RTR_FRAMES;   /* RTR requires CLASSIC */
	err = vtpci_negotiate(&sc->vp, want);
	if (err != 0) {
		device_printf(dev, "device refused FEATURES_OK\n");
		goto fail;
	}
	sc->has_fd       = (sc->vp.features & (1ULL << VIRTIO_CAN_F_CAN_FD)) != 0;
	sc->has_rtr      = (sc->vp.features & (1ULL << VIRTIO_CAN_F_RTR_FRAMES)) != 0;
	sc->has_late_ack = (sc->vp.features & (1ULL << VIRTIO_CAN_F_LATE_TX_ACK)) != 0;

	if (vtpci_num_queues(&sc->vp) < VIRTIO_CAN_NUM_QUEUES) {
		device_printf(dev, "device has %u queues, need 3\n", vtpci_num_queues(&sc->vp));
		err = ENXIO;
		goto fail;
	}

	err = vtcan_setup_irq(sc);
	if (err != 0) {
		device_printf(dev, "interrupt setup failed\n");
		goto fail;
	}
	vq_vec = sc->msix ? 1 : VIRTIO_MSI_NO_VECTOR;
	if ((err = vtq_alloc(&sc->vp, &sc->txq, VIRTIO_CAN_QUEUE_TX, VTCAN_QSIZE_MAX, vq_vec)) != 0 ||
	    (err = vtq_alloc(&sc->vp, &sc->rxq, VIRTIO_CAN_QUEUE_RX, VTCAN_QSIZE_MAX, vq_vec)) != 0 ||
	    (err = vtq_alloc(&sc->vp, &sc->ctlq, VIRTIO_CAN_QUEUE_CTRL, VTCAN_QSIZE_MAX,
	        VIRTIO_MSI_NO_VECTOR)) != 0) {
		device_printf(dev, "virtqueue setup failed (%d)\n", err);
		goto fail;
	}
	if (sc->txq.size < 2 || sc->ctlq.size < 2) {
		err = ENXIO;
		goto fail;
	}
	err = vtcan_setup_dma(sc);
	if (err != 0)
		goto fail;

	ifd.flags  = 0;
	ifd.unit   = device_get_unit(dev);
	ifd.params = NULL;
	sc->ifc = (struct vtcan_ifc *)sockcan_alloc("can", &ifd, sizeof(struct vtcan_ifc));
	if (sc->ifc == NULL) {
		err = ENOMEM;
		goto fail;
	}
	sc->ifc->vsc = sc;
	sc->ifc->sc.caps = CANIFC_CAP_UP | (sc->has_fd ? CANIFC_CAP_CANFD : 0);
	sc->ifc->sc.enabled_caps = CANIFC_CAP_UP;
	sc->ifp = sc->ifc->sc.ifp;
	sc->ifp->if_transmit = vtcan_transmit;
	sc->ifp->if_qflush   = vtcan_qflush;
	sc->ifp->if_ioctl    = vtcan_ioctl;

	err = vtcan_hook_irq(sc);
	if (err != 0) {
		device_printf(dev, "bus_setup_intr failed (%d)\n", err);
		goto fail;
	}
	vtpci_add_status(&sc->vp, VIRTIO_STATUS_DRIVER_OK);
	vtq_kick(&sc->vp, &sc->rxq);
	sockcan_register(&sc->ifc->sc);
	vtcan_add_sysctls(sc);

	device_printf(dev, "%s: features 0x%jx (classic %d fd %d rtr %d late_tx_ack %d), "
	    "txq %u rxq %u ctrlq %u, %s\n", sc->ifp->if_xname, (uintmax_t)sc->vp.features,
	    (int)((sc->vp.features >> VIRTIO_CAN_F_CAN_CLASSIC) & 1), sc->has_fd, sc->has_rtr,
	    sc->has_late_ack, sc->txq.size, sc->rxq.size, sc->ctlq.size,
	    sc->msix ? "MSI-X" : "INTx");
	return (0);

fail:
	if (sc->vp.common.res != NULL)
		vtpci_add_status(&sc->vp, VIRTIO_STATUS_FAILED);
	vtcan_detach(dev);
	return (err);
}

static int
vtcan_detach(device_t dev)
{
	struct vtcan_softc *sc = device_get_softc(dev);
	int i;

	if (sc->ifp != NULL && (sc->ifp->if_drv_flags & IFF_DRV_RUNNING))
		vtcan_stop(sc);
	if (sc->vp.common.res != NULL)
		vtpci_reset(&sc->vp);         /* device stops using our memory */
	for (i = 0; i < 2; i++) {
		if (sc->ih[i] != NULL)
			bus_teardown_intr(dev, sc->irq[i], sc->ih[i]);
		if (sc->irq[i] != NULL)
			bus_release_resource(dev, SYS_RES_IRQ, sc->irq_rid[i], sc->irq[i]);
		sc->ih[i] = NULL;
		sc->irq[i] = NULL;
	}
	if (sc->msix)
		pci_release_msi(dev);
	if (sc->ifc != NULL) {
		struct ifnet *ifp = sc->ifp;
		if (ifp != NULL && ifp->if_index != 0)
			if_detach(ifp);
		if_free(ifp);
		sockcan_fini(&sc->ifc->sc);
		sc->ifc = NULL;
		sc->ifp = NULL;
	}
	mbufq_drain(&sc->swq);
	vtq_free(&sc->txq);
	vtq_free(&sc->rxq);
	vtq_free(&sc->ctlq);
	if (sc->dma != NULL)
		contigfree(sc->dma, sc->dmasize, M_DEVBUF);
	sc->dma = NULL;
	free(sc->free_slot, M_DEVBUF);
	free(sc->slot_busy, M_DEVBUF);
	sc->free_slot = NULL;
	sc->slot_busy = NULL;
	vtpci_fini(&sc->vp);
	if (mtx_initialized(&sc->mtx))
		mtx_destroy(&sc->mtx);
	if (mtx_initialized(&sc->ctl_mtx))
		mtx_destroy(&sc->ctl_mtx);
	return (0);
}

static device_method_t vtcan_methods[] = {
	DEVMETHOD(device_probe,  vtcan_probe),
	DEVMETHOD(device_attach, vtcan_attach),
	DEVMETHOD(device_detach, vtcan_detach),
	DEVMETHOD_END
};

static driver_t vtcan_driver = {
	"vtcan",
	vtcan_methods,
	sizeof(struct vtcan_softc),
};

DRIVER_MODULE(vtcan, pci, vtcan_driver, NULL, NULL);
MODULE_DEPEND(vtcan, can, 1, 1, 1);
MODULE_VERSION(vtcan, 1);

struct _iosock_module_version iosock_module_version = IOSOCK_MODULE_VER_SYM_INIT;
