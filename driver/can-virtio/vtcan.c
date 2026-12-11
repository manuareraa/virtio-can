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
 * PCI: the function is found and owned through the QNX pci-server API
 *   (qnxpci.c): as an io-sock PCI driver its probe was never called for
 *   this function (class 0x07/0x80; observed, see README "Platform
 *   finding"). The module is therefore a pseudo-device (DECLARE_MODULE),
 *   like the Apache-2.0 can-dummy board.
 * Interrupts: legacy INTx delivered as a pulse (InterruptAttachEvent) to a
 *   kthread that reads the ISR status register (read clears it), services
 *   the queues and unmasks the line.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/endian.h>
#include <sys/mbuf.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/sysctl.h>
#include <sys/kthread.h>
#include <sys/proc.h>
#include <machine/bus.h>
#include <net/if.h>
#include <net/if_var.h>
#include <net/if_clone.h>
#include <qnx/qnx_modload.h>
#include <hw/libsockcan.h>
#include <pthread.h>

#include "vtpci.h"

#define VTCAN_QSIZE_MAX     256     /* descriptors per queue we will use */
#define VTCAN_SWQ_MAX       1024    /* frames queued in software when Txq is full */
#define VTCAN_TX_SLOT_SZ    96      /* 80-byte tx_out + 1-byte tx_in, padded */
#define VTCAN_TX_IN_OFF     80
#define VTCAN_RX_BUF_SZ     ((uint32_t)sizeof(struct virtio_can_frame))   /* 80 */
#define VTCAN_CTRL_TIMEOUT_US 1000000
#define VTCAN_MAX_DEVS      8
#define VTCAN_INTR_PRIO     21      /* default interrupt thread priority (as io-sock's own threads);
                                       change at run time: sysctl -w hw.vtcan.N.irq_prio=P */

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
	char                name[16];   /* "vtcan0" */
	int                 unit;
	struct qpci         pci;
	struct qpci_intr    intr;
	pthread_t           itid;       /* interrupt kthread, 0 if none */
	int                 irq_prio;   /* its priority (hw.vtcan.N.irq_prio) */
	struct sysctl_ctx_list sctx;
	bool                sctx_init;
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
	bool                nok_pending;  /* a Tx completed NOT_OK since the last status check */
	bool                has_fd, has_rtr, has_late_ack;

	/* statistics (sysctl hw.vtcan.N.*) */
	uint64_t            st_tx_ok, st_tx_nok, st_tx_qfull, st_tx_inval;
	uint64_t            st_rx_ok, st_rx_drop, st_busoff, st_irq;
};

#define VTLOG(sc, fmt, ...) printf("%s: " fmt, (sc)->name, ##__VA_ARGS__)

static struct vtcan_softc *vtcan_devs[VTCAN_MAX_DEVS];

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
	/* RTR frames are a negotiated frame type (VIRTIO_CAN_F_RTR_FRAMES) and
	 * Rx flags mean the same as Tx flags (5.21.6.3), so an RTR frame without
	 * the feature is a frame type we did not agree to: drop it like FD. */
	if ((flags & VIRTIO_CAN_FLAGS_RTR) && !sc->has_rtr)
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
		VTLOG(sc, "tx slot %u id 0x%x len %u\n", slot,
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

/* Returns true when this call found a new bus-off. */
static bool
vtcan_check_status_locked(struct vtcan_softc *sc, struct mbufq *errq)
{
	uint16_t st = vtpci_devcfg_read16(&sc->vp, 0);
	struct mbuf *m;

	if ((st & VIRTIO_CAN_S_CTRL_BUSOFF) == 0 || !sc->started)
		return (false);
	/* Spec 5.21.6.4: the controller is now STOPPED. */
	sc->started = false;
	sc->st_busoff++;
	sc->ifp->if_drv_flags &= ~IFF_DRV_RUNNING;
	mbufq_drain(&sc->swq);
	VTLOG(sc, "bus-off: controller stopped; "
	    "\"ifconfig %s down up\" restarts it\n", sc->ifp->if_xname);
	if ((m = vtcan_busoff_frame(sc)) != NULL)
		mbufq_enqueue(errq, m);
	return (true);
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
			VTLOG(sc, "bogus Txq used id %u\n", id);
			continue;
		}
		res = *(volatile uint8_t *)(sc->tx_area + (size_t)slot * VTCAN_TX_SLOT_SZ + VTCAN_TX_IN_OFF);
		if (res == VIRTIO_CAN_RESULT_OK) {
			sc->st_tx_ok++;
			if_inc_counter(sc->ifp, IFCOUNTER_OPACKETS, 1);
		} else {
			sc->st_tx_nok++;
			sc->nok_pending = true;   /* checked by vtcan_queue_work */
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
			VTLOG(sc, "bogus Rxq used id %u\n", id);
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
	bool busoff = false;

	mbufq_init(&q, INT_MAX);
	mtx_lock(&sc->mtx);
	sc->st_irq++;
	vtcan_txeof_locked(sc);
	vtcan_rxeof(sc, &q);
	/* A failed transmission may mean bus-off; the device may not raise a
	 * configuration interrupt for it, so look at the status too. The flag
	 * (not a counter delta) also covers a NOT_OK that vtcan_transmit reaped
	 * in process context before this interrupt ran. */
	if (config || sc->nok_pending) {
		sc->nok_pending = false;
		busoff = vtcan_check_status_locked(sc, &q);
	}
	mtx_unlock(&sc->mtx);
	if ((config || busoff) && sc->ifp != NULL &&
	    !(sc->ifp->if_drv_flags & IFF_DRV_RUNNING))
		if_link_state_change(sc->ifp, LINK_STATE_DOWN);
	vtcan_deliver(sc, &q);
}

static void
vtcan_intr_intx(struct vtcan_softc *sc)
{
	uint8_t isr = vtpci_read_isr(&sc->vp);   /* read clears it */

	if (isr == 0 || sc->ifp == NULL)
		return;                 /* shared line, not ours */
	vtcan_queue_work(sc, (isr & VPCI_ISR_CONFIG) != 0);
}

/* Interrupt service thread. A kthread (not a bare pthread) so that it may
 * call into the stack (sockcan_output), as the Apache-2.0 can-libcan board
 * does from its reader threads. */
static void
vtcan_intr_thread(void *arg)
{
	struct vtcan_softc *sc = arg;
	int r, e;

	if ((e = qpci_thread_io()) != 0 && vtcan_debug >= 1)
		VTLOG(sc, "ThreadCtl(_NTO_TCTL_IO) failed (%d)\n", e);
	while ((r = qpci_intr_wait(&sc->intr)) == 1) {
		vtcan_intr_intx(sc);
		qpci_intr_unmask(&sc->intr);
	}
	if (r < 0)
		VTLOG(sc, "interrupt wait failed, thread exiting\n");
	kthread_exit();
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
		VTLOG(sc, "control request 0x%04x timed out\n", msg);
		return (ETIMEDOUT);
	}
	res = *(volatile uint8_t *)&sc->ctl_in->result;
	err = (res == VIRTIO_CAN_RESULT_OK) ? 0 : EIO;
	mtx_unlock(&sc->ctl_mtx);
	if (vtcan_debug >= 1)
		VTLOG(sc, "control 0x%04x -> %u\n", msg, res);
	return (err);
}

static int
vtcan_start(struct vtcan_softc *sc)
{
	int err = vtcan_ctrl(sc, VIRTIO_CAN_SET_CTRL_MODE_START);

	if (err != 0)
		return (err);
	mtx_lock(&sc->mtx);
	sc->nok_pending = false;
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
/* Attach / detach                                                     */
/* ------------------------------------------------------------------ */

static void vtcan_detach(struct vtcan_softc *sc);

/* INTx only: tell the device not to use MSI-X vectors (spec 4.1.5.1.2). */
static int
vtcan_setup_irq(struct vtcan_softc *sc)
{
	if (sc->pci.irq < 0) {
		VTLOG(sc, "no INTx interrupt assigned\n");
		return (ENXIO);
	}
	(void)vtpci_set_config_vector(&sc->vp, VIRTIO_MSI_NO_VECTOR);
	return (0);
}

static int
vtcan_hook_irq(struct vtcan_softc *sc)
{
	struct thread *td;
	int err;

	err = qpci_intr_attach(&sc->pci, sc->irq_prio, &sc->intr);
	if (err != 0)
		return (err);
	err = kthread_add(vtcan_intr_thread, sc, &proc0, &td, KTHREAD_JOIN, 0,
	    "%s_intr", sc->name);
	if (err != 0) {
		qpci_intr_detach(&sc->intr);
		return (err);
	}
	sc->itid = (pthread_t)td->td_pt_tid;
	/* The interrupt channel has fixed priority (qnxpci.c), so this, not the
	 * pulse, sets the priority the interrupt work runs at. */
	if ((err = pthread_setschedprio(sc->itid, sc->irq_prio)) != 0)
		VTLOG(sc, "pthread_setschedprio(%d) failed (%d)\n", sc->irq_prio, err);
	return (0);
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
	sc->dma_pa = vtpci_dma_addr(sc->dma);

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

/* hw.vtcan.N.irq_prio: priority of the interrupt thread, which does all Rx
 * and Tx-completion work. Lets an integrator rank CAN against the rest of
 * the system; a write takes effect at once. */
static int
vtcan_sysctl_irq_prio(SYSCTL_HANDLER_ARGS)
{
	struct vtcan_softc *sc = arg1;
	int prio = sc->irq_prio, err;

	err = sysctl_handle_int(oidp, &prio, 0, req);
	if (err != 0 || req->newptr == NULL)
		return (err);
	if (prio < 1 || prio > 254)
		return (EINVAL);
	if (sc->itid != 0 && (err = pthread_setschedprio(sc->itid, prio)) != 0)
		return (err);
	sc->irq_prio = prio;
	if (vtcan_debug >= 1)
		VTLOG(sc, "interrupt thread priority %d\n", prio);
	return (0);
}

static void
vtcan_add_sysctls(struct vtcan_softc *sc)
{
	struct sysctl_ctx_list *ctx = &sc->sctx;
	struct sysctl_oid_list *kids;
	struct sysctl_oid *node;
	char unit[8];

	snprintf(unit, sizeof(unit), "%d", sc->unit);
	sysctl_ctx_init(ctx);
	sc->sctx_init = true;
	node = SYSCTL_ADD_NODE(ctx, SYSCTL_STATIC_CHILDREN(_hw_vtcan), OID_AUTO, unit,
	    CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, "VIRTIO CAN device");
	if (node == NULL)
		return;
	kids = SYSCTL_CHILDREN(node);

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
	SYSCTL_ADD_INT(ctx, kids, OID_AUTO, "irq", CTLFLAG_RD, &sc->pci.irq, 0, "INTx vector");
	SYSCTL_ADD_PROC(ctx, kids, OID_AUTO, "irq_prio", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE,
	    sc, 0, vtcan_sysctl_irq_prio, "I", "interrupt thread priority (1-254), takes effect at once");
}

/* Attach the idx'th VIRTIO CAN PCI function. ENODEV = no such function. */
static int
vtcan_attach(int idx, struct vtcan_softc **out)
{
	struct vtcan_softc *sc;
	struct ifc_data ifd;
	uint64_t want, df;
	uint16_t vq_vec;
	char loc[32];
	int err;

	*out = NULL;
	sc = malloc(sizeof(*sc), M_DEVBUF, M_WAITOK | M_ZERO);
	/* 0 is a valid channel/connection id: mark "not attached" so that
	 * vtcan_detach() after an early failure does not detach io-sock's own. */
	sc->intr.chid = sc->intr.coid = sc->intr.iid = -1;
	sc->irq_prio = VTCAN_INTR_PRIO;
	sc->unit = idx;
	snprintf(sc->name, sizeof(sc->name), "vtcan%d", idx);
	err = qpci_open((unsigned)idx, VIRTIO_PCI_VENDOR_ID,
	    VIRTIO_PCI_MODERN_BASE + VIRTIO_ID_CAN, &sc->pci);
	if (err != 0) {
		if (err != ENODEV)
			VTLOG(sc, "pci_device_attach failed (%d)\n", err);
		free(sc, M_DEVBUF);
		return (err);
	}
	qpci_location(&sc->pci, loc, sizeof(loc));
	mtx_init(&sc->mtx, sc->name, "vtcan", MTX_DEF);
	mtx_init(&sc->ctl_mtx, "vtcan ctrl", NULL, MTX_DEF);
	mbufq_init(&sc->swq, VTCAN_SWQ_MAX);

	err = vtpci_init(&sc->vp, &sc->pci, sc->name);
	if (err != 0)
		goto fail;

	/* Spec 3.1.1 */
	vtpci_reset(&sc->vp);
	vtpci_add_status(&sc->vp, VIRTIO_STATUS_ACKNOWLEDGE);
	vtpci_add_status(&sc->vp, VIRTIO_STATUS_DRIVER);

	df = vtpci_device_features(&sc->vp);
	if (!(df & (1ULL << VIRTIO_F_VERSION_1)) ||
	    !(df & ((1ULL << VIRTIO_CAN_F_CAN_CLASSIC) | (1ULL << VIRTIO_CAN_F_CAN_FD)))) {
		VTLOG(sc, "device features 0x%jx lack VERSION_1 or CAN_CLASSIC/CAN_FD\n",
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
		VTLOG(sc, "device refused FEATURES_OK\n");
		goto fail;
	}
	sc->has_fd       = (sc->vp.features & (1ULL << VIRTIO_CAN_F_CAN_FD)) != 0;
	sc->has_rtr      = (sc->vp.features & (1ULL << VIRTIO_CAN_F_RTR_FRAMES)) != 0;
	sc->has_late_ack = (sc->vp.features & (1ULL << VIRTIO_CAN_F_LATE_TX_ACK)) != 0;

	if (vtpci_num_queues(&sc->vp) < VIRTIO_CAN_NUM_QUEUES) {
		VTLOG(sc, "device has %u queues, need 3\n", vtpci_num_queues(&sc->vp));
		err = ENXIO;
		goto fail;
	}

	err = vtcan_setup_irq(sc);
	if (err != 0) {
		VTLOG(sc, "interrupt setup failed\n");
		goto fail;
	}
	vq_vec = VIRTIO_MSI_NO_VECTOR;
	if ((err = vtq_alloc(&sc->vp, &sc->txq, VIRTIO_CAN_QUEUE_TX, VTCAN_QSIZE_MAX, vq_vec)) != 0 ||
	    (err = vtq_alloc(&sc->vp, &sc->rxq, VIRTIO_CAN_QUEUE_RX, VTCAN_QSIZE_MAX, vq_vec)) != 0 ||
	    (err = vtq_alloc(&sc->vp, &sc->ctlq, VIRTIO_CAN_QUEUE_CTRL, VTCAN_QSIZE_MAX,
	        VIRTIO_MSI_NO_VECTOR)) != 0) {
		VTLOG(sc, "virtqueue setup failed (%d)\n", err);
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
	ifd.unit   = idx;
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
		VTLOG(sc, "interrupt hookup failed (%d)\n", err);
		goto fail;
	}
	vtpci_add_status(&sc->vp, VIRTIO_STATUS_DRIVER_OK);
	vtq_kick(&sc->vp, &sc->rxq);
	sockcan_register(&sc->ifc->sc);
	vtcan_add_sysctls(sc);

	VTLOG(sc, "<VIRTIO CAN> at %s -> %s: features 0x%jx (classic %d fd %d rtr %d "
	    "late_tx_ack %d), txq %u rxq %u ctrlq %u, INTx irq %d\n", loc,
	    sc->ifp->if_xname, (uintmax_t)sc->vp.features,
	    (int)((sc->vp.features >> VIRTIO_CAN_F_CAN_CLASSIC) & 1), sc->has_fd, sc->has_rtr,
	    sc->has_late_ack, sc->txq.size, sc->rxq.size, sc->ctlq.size, sc->pci.irq);
	*out = sc;
	return (0);

fail:
	if (sc->vp.common.base != NULL)
		vtpci_add_status(&sc->vp, VIRTIO_STATUS_FAILED);
	vtcan_detach(sc);
	return (err);
}

/* Undo vtcan_attach, also from a partly completed attach; frees sc. */
static void
vtcan_detach(struct vtcan_softc *sc)
{
	if (sc->sctx_init)
		sysctl_ctx_free(&sc->sctx);
	sc->sctx_init = false;
	if (sc->ifp != NULL && (sc->ifp->if_drv_flags & IFF_DRV_RUNNING))
		vtcan_stop(sc);
	if (sc->vp.common.base != NULL)
		vtpci_reset(&sc->vp);         /* device stops using our memory */
	if (sc->itid != 0) {
		qpci_intr_stop(&sc->intr);
		pthread_join(sc->itid, NULL);
		sc->itid = 0;
	}
	qpci_intr_detach(&sc->intr);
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
	qpci_close(&sc->pci);
	if (mtx_initialized(&sc->mtx))
		mtx_destroy(&sc->mtx);
	if (mtx_initialized(&sc->ctl_mtx))
		mtx_destroy(&sc->ctl_mtx);
	free(sc, M_DEVBUF);
}

/* ------------------------------------------------------------------ */
/* Module glue                                                         */
/* ------------------------------------------------------------------ */

static int
vtcan_load(void)
{
	int i, n = 0, err;

	for (i = 0; i < VTCAN_MAX_DEVS; i++) {
		err = vtcan_attach(i, &vtcan_devs[i]);
		if (err == ENODEV)
			break;
		if (err == 0)
			n++;
	}
	if (n == 0)
		printf("vtcan: no VIRTIO CAN PCI function (%04x:%04x) found\n",
		    VIRTIO_PCI_VENDOR_ID, VIRTIO_PCI_MODERN_BASE + VIRTIO_ID_CAN);
	return (0);
}

static void
vtcan_unload(void *arg __unused)
{
	int i;

	for (i = 0; i < VTCAN_MAX_DEVS; i++) {
		if (vtcan_devs[i] != NULL)
			vtcan_detach(vtcan_devs[i]);
		vtcan_devs[i] = NULL;
	}
}

static int
vtcan_modevent(module_t mod __unused, int what, void *arg __unused)
{
	switch (what) {
	case MOD_LOAD:
		return (vtcan_load());
	case MOD_UNLOAD:
		return (0);             /* devices go in vtcan_unload (SYSUNINIT) */
	default:
		return (EOPNOTSUPP);
	}
}

static moduledata_t vtcan_moduledata = { "vtcan", vtcan_modevent, NULL };

DECLARE_MODULE(vtcan, vtcan_moduledata, SI_SUB_PSEUDO, SI_ORDER_ANY);
MODULE_DEPEND(vtcan, can, 1, 1, 1);
MODULE_VERSION(vtcan, 1);
SYSUNINIT(vtcan_unload, SI_SUB_DRIVERS, SI_ORDER_ANY, vtcan_unload, NULL);

struct _iosock_module_version iosock_module_version = IOSOCK_MODULE_VER_SYM_INIT;
