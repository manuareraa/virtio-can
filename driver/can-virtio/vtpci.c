/* SPDX-License-Identifier: Apache-2.0
 *
 * Minimal virtio-pci "modern" transport and split virtqueue for io-sock.
 * Written from the VIRTIO 1.4 specification (v1.4-cs01): 2.7 "Split
 * Virtqueues", 3.1 "Device Initialization", 4.1 "Virtio Over PCI Bus".
 * Uses the FreeBSD newbus/PCI API that QNX io-sock exports.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/endian.h>
#include <sys/bus.h>
#include <sys/rman.h>
#include <machine/bus.h>
#include <machine/resource.h>
#include <vm/vm.h>
#include <vm/pmap.h>
#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include "vtpci.h"

#define VTQ_ALIGN_USED  PAGE_SIZE

static struct resource *
vtpci_map_bar(struct vtpci *vp, int bar)
{
	if (bar < 0 || bar > PCIR_MAX_BAR_0)
		return (NULL);
	if (vp->bar[bar] != NULL)
		return (vp->bar[bar]);

	vp->bar_rid[bar] = PCIR_BAR(bar);
	vp->bar_type[bar] = SYS_RES_MEMORY;
	vp->bar[bar] = bus_alloc_resource_any(vp->dev, SYS_RES_MEMORY,
	    &vp->bar_rid[bar], RF_ACTIVE);
	if (vp->bar[bar] == NULL) {
		vp->bar_rid[bar] = PCIR_BAR(bar);
		vp->bar_type[bar] = SYS_RES_IOPORT;
		vp->bar[bar] = bus_alloc_resource_any(vp->dev, SYS_RES_IOPORT,
		    &vp->bar_rid[bar], RF_ACTIVE);
	}
	return (vp->bar[bar]);
}

/* Walk the vendor-specific capabilities (spec 4.1.4) and map the first
 * usable structure of each type. */
int
vtpci_init(struct vtpci *vp, device_t dev)
{
	struct vtpci_region *r;
	int ptr, err;

	memset(vp, 0, sizeof(*vp));
	vp->dev = dev;

	err = pci_find_cap(dev, PCIY_VENDOR, &ptr);
	while (err == 0) {
		uint8_t  type = pci_read_config(dev, ptr + VPCI_CAP_CFG_TYPE, 1);
		uint8_t  bar  = pci_read_config(dev, ptr + VPCI_CAP_BAR, 1);
		uint32_t off  = pci_read_config(dev, ptr + VPCI_CAP_OFFSET, 4);
		uint32_t len  = pci_read_config(dev, ptr + VPCI_CAP_LENGTH, 4);

		switch (type) {
		case VIRTIO_PCI_CAP_COMMON_CFG: r = &vp->common; break;
		case VIRTIO_PCI_CAP_NOTIFY_CFG: r = &vp->notify; break;
		case VIRTIO_PCI_CAP_ISR_CFG:    r = &vp->isr;    break;
		case VIRTIO_PCI_CAP_DEVICE_CFG: r = &vp->devcfg; break;
		default:                        r = NULL;        break;
		}
		if (r != NULL && r->res == NULL && bar <= PCIR_MAX_BAR_0) {
			struct resource *res = vtpci_map_bar(vp, bar);
			if (res != NULL && (rman_res_t)off + len <= rman_get_size(res)) {
				r->res = res;
				r->off = off;
				r->len = len;
				if (type == VIRTIO_PCI_CAP_NOTIFY_CFG)
					vp->notify_mult = pci_read_config(dev,
					    ptr + VPCI_NOTIFY_CAP_MULT, 4);
			}
		}
		err = pci_find_next_cap(dev, PCIY_VENDOR, ptr, &ptr);
	}

	if (vp->common.res == NULL || vp->notify.res == NULL ||
	    vp->isr.res == NULL || vp->devcfg.res == NULL ||
	    vp->common.len < 56 || vp->devcfg.len < 2) {
		device_printf(dev, "missing virtio-pci modern capabilities "
		    "(common %d notify %d isr %d device %d)\n",
		    vp->common.res != NULL, vp->notify.res != NULL,
		    vp->isr.res != NULL, vp->devcfg.res != NULL);
		vtpci_fini(vp);
		return (ENXIO);
	}
	return (0);
}

void
vtpci_fini(struct vtpci *vp)
{
	int i;

	for (i = 0; i <= PCIR_MAX_BAR_0; i++) {
		if (vp->bar[i] != NULL) {
			bus_release_resource(vp->dev, vp->bar_type[i],
			    vp->bar_rid[i], vp->bar[i]);
			vp->bar[i] = NULL;
		}
	}
	vp->common.res = vp->notify.res = vp->isr.res = vp->devcfg.res = NULL;
}

#define CR1(o)    bus_read_1(vp->common.res, vp->common.off + (o))
#define CR2(o)    le16toh(bus_read_2(vp->common.res, vp->common.off + (o)))
#define CR4(o)    le32toh(bus_read_4(vp->common.res, vp->common.off + (o)))
#define CW1(o, v) bus_write_1(vp->common.res, vp->common.off + (o), (v))
#define CW2(o, v) bus_write_2(vp->common.res, vp->common.off + (o), htole16(v))
#define CW4(o, v) bus_write_4(vp->common.res, vp->common.off + (o), htole32(v))

uint8_t
vtpci_get_status(struct vtpci *vp)
{
	return (CR1(VPCI_COMMON_STATUS));
}

/* Spec 4.1.4.3.2: after writing 0 the driver waits until 0 reads back. */
void
vtpci_reset(struct vtpci *vp)
{
	int i;

	CW1(VPCI_COMMON_STATUS, 0);
	for (i = 0; i < 100000 && CR1(VPCI_COMMON_STATUS) != 0; i++)
		DELAY(10);
}

void
vtpci_add_status(struct vtpci *vp, uint8_t bits)
{
	CW1(VPCI_COMMON_STATUS, CR1(VPCI_COMMON_STATUS) | bits);
}

uint64_t
vtpci_device_features(struct vtpci *vp)
{
	uint64_t lo, hi;

	CW4(VPCI_COMMON_DFSELECT, 0);
	lo = CR4(VPCI_COMMON_DF);
	CW4(VPCI_COMMON_DFSELECT, 1);
	hi = CR4(VPCI_COMMON_DF);
	return (lo | (hi << 32));
}

/* Spec 3.1.1 steps 4-6. Returns 0 with vp->features set, or ENXIO. */
int
vtpci_negotiate(struct vtpci *vp, uint64_t want)
{
	uint64_t f = vtpci_device_features(vp) & want;

	CW4(VPCI_COMMON_GFSELECT, 0);
	CW4(VPCI_COMMON_GF, (uint32_t)f);
	CW4(VPCI_COMMON_GFSELECT, 1);
	CW4(VPCI_COMMON_GF, (uint32_t)(f >> 32));
	vtpci_add_status(vp, VIRTIO_STATUS_FEATURES_OK);
	if ((vtpci_get_status(vp) & VIRTIO_STATUS_FEATURES_OK) == 0)
		return (ENXIO);
	vp->features = f;
	return (0);
}

uint16_t
vtpci_num_queues(struct vtpci *vp)
{
	return (CR2(VPCI_COMMON_NUMQ));
}

int
vtpci_set_config_vector(struct vtpci *vp, uint16_t vec)
{
	CW2(VPCI_COMMON_MSIX, vec);
	return (CR2(VPCI_COMMON_MSIX) == vec ? 0 : ENXIO);
}

uint8_t
vtpci_read_isr(struct vtpci *vp)
{
	return (bus_read_1(vp->isr.res, vp->isr.off));
}

uint16_t
vtpci_devcfg_read16(struct vtpci *vp, bus_size_t off)
{
	return (le16toh(bus_read_2(vp->devcfg.res, vp->devcfg.off + off)));
}

/* Physical (bus) address of driver memory. io-sock exposes pci_translate_dma
 * for platforms with an IOMMU/SMMU; identity elsewhere. */
bus_addr_t
vtpci_dma_addr(struct vtpci *vp, void *va, size_t len)
{
	bus_addr_t pa = (bus_addr_t)vtophys(va), out = pa;

	if (pci_translate_dma(vp->dev, pa, len, &out) != 0)
		out = pa;
	return (out);
}

/* Spec 4.1.5.1.3: select the queue, size it, give it memory, enable it. */
int
vtq_alloc(struct vtpci *vp, struct vtq *q, uint16_t index, uint16_t maxsize, uint16_t vec)
{
	size_t desc_sz, avail_sz, used_off, used_sz;
	uint16_t size, noff;
	char *base;

	memset(q, 0, sizeof(*q));
	CW2(VPCI_COMMON_Q_SELECT, index);
	size = CR2(VPCI_COMMON_Q_SIZE);
	if (size == 0)
		return (ENOENT);
	if (size > maxsize) {
		/* Queue sizes in split mode need not be powers of 2 in 1.x, but
		 * keep them so for simplicity: largest power of 2 <= maxsize. */
		size = maxsize;
		while (size & (size - 1))
			size &= size - 1;
		CW2(VPCI_COMMON_Q_SIZE, size);
	}

	desc_sz  = 16u * size;
	avail_sz = 6u + 2u * size;
	used_off = roundup2(desc_sz + avail_sz, VTQ_ALIGN_USED);
	used_sz  = 6u + 8u * size;
	q->memsize = roundup2(used_off + used_sz, PAGE_SIZE);
	q->mem = contigmalloc(q->memsize, M_DEVBUF, M_NOWAIT | M_ZERO, 0,
	    ~(vm_paddr_t)0, PAGE_SIZE, 0);
	if (q->mem == NULL)
		return (ENOMEM);
	q->pa = vtpci_dma_addr(vp, q->mem, q->memsize);

	base = q->mem;
	q->index       = index;
	q->size        = size;
	q->desc        = (struct vring_desc *)base;
	q->avail_flags = (volatile uint16_t *)(base + desc_sz);
	q->avail_idx   = q->avail_flags + 1;
	q->avail_ring  = q->avail_flags + 2;
	q->used_flags  = (volatile uint16_t *)(base + used_off);
	q->used_idx    = q->used_flags + 1;
	q->used_ring   = (volatile struct vring_used_elem *)(base + used_off + 4);

	CW4(VPCI_COMMON_Q_DESCLO,  (uint32_t)q->pa);
	CW4(VPCI_COMMON_Q_DESCHI,  (uint32_t)((uint64_t)q->pa >> 32));
	CW4(VPCI_COMMON_Q_AVAILLO, (uint32_t)(q->pa + desc_sz));
	CW4(VPCI_COMMON_Q_AVAILHI, (uint32_t)((uint64_t)(q->pa + desc_sz) >> 32));
	CW4(VPCI_COMMON_Q_USEDLO,  (uint32_t)(q->pa + used_off));
	CW4(VPCI_COMMON_Q_USEDHI,  (uint32_t)((uint64_t)(q->pa + used_off) >> 32));
	CW2(VPCI_COMMON_Q_MSIX, vec);
	if (vec != VIRTIO_MSI_NO_VECTOR && CR2(VPCI_COMMON_Q_MSIX) != vec) {
		vtq_free(q);
		return (ENXIO);
	}
	noff = CR2(VPCI_COMMON_Q_NOFF);
	q->notify_off = vp->notify.off + (bus_size_t)noff * vp->notify_mult;
	if (q->notify_off + 2 > vp->notify.off + vp->notify.len) {
		vtq_free(q);
		return (ENXIO);
	}
	CW2(VPCI_COMMON_Q_ENABLE, 1);
	return (0);
}

void
vtq_free(struct vtq *q)
{
	if (q->mem != NULL)
		contigfree(q->mem, q->memsize, M_DEVBUF);
	q->mem = NULL;
}

/* Place a descriptor chain head in the next avail slot (not yet visible). */
void
vtq_push(struct vtq *q, uint16_t head)
{
	q->avail_ring[q->avail_shadow % q->size] = htole16(head);
	q->avail_shadow++;
}

/* Make pushed entries visible to the device (spec 2.7.13.2: the ring entry
 * must be visible before idx). */
void
vtq_publish(struct vtq *q)
{
	__atomic_thread_fence(__ATOMIC_RELEASE);
	*q->avail_idx = htole16(q->avail_shadow);
}

/* Notify unless the device asked not to be (spec 2.7.10 without
 * VIRTIO_F_EVENT_IDX). A full fence orders the idx store before the flags
 * load (spec 2.7.13.3). */
void
vtq_kick(struct vtpci *vp, struct vtq *q)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if ((le16toh(*q->used_flags) & VRING_USED_F_NO_NOTIFY) == 0)
		bus_write_2(vp->notify.res, q->notify_off, htole16(q->index));
}

int
vtq_pop_used(struct vtq *q, uint32_t *id, uint32_t *len)
{
	volatile struct vring_used_elem *e;

	if (q->last_used == le16toh(*q->used_idx))
		return (0);
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	e = &q->used_ring[q->last_used % q->size];
	*id  = le32toh(e->id);
	*len = le32toh(e->len);
	q->last_used++;
	return (1);
}
