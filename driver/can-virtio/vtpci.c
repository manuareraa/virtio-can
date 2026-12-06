/* SPDX-License-Identifier: Apache-2.0
 *
 * Minimal virtio-pci "modern" transport and split virtqueue for io-sock.
 * Written from the VIRTIO 1.4 specification (v1.4-cs01): 2.7 "Split
 * Virtqueues", 3.1 "Device Initialization", 4.1 "Virtio Over PCI Bus".
 * PCI access goes through qnxpci.c (QNX pci-server); MMIO is plain volatile
 * access to BARs mapped with mmap_device_memory().
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/endian.h>
#include <machine/bus.h>
#include <vm/vm.h>
#include <vm/pmap.h>

#include "vtpci.h"

#define VTQ_ALIGN_USED  PAGE_SIZE

/* PCI configuration space (PCI Local Bus 3.0, 6.7 capabilities list). */
#define CFG_STATUS          0x06
#define CFG_STATUS_CAPLIST  0x10
#define CFG_CAP_PTR         0x34
#define CAP_ID_VENDOR       0x09

static uint32_t
cfg(struct vtpci *vp, unsigned off, unsigned width)
{
	uint32_t v = 0;

	if (qpci_cfg_read(vp->pci, off, width, &v) != 0)
		return (0);
	return (v);
}

/* Walk the vendor-specific capabilities (spec 4.1.4) and map the first
 * usable structure of each type. */
int
vtpci_init(struct vtpci *vp, struct qpci *pci, const char *name)
{
	struct vtpci_region *r;
	unsigned ptr, guard = 0;

	memset(vp, 0, sizeof(*vp));
	vp->pci = pci;

	if ((cfg(vp, CFG_STATUS, 2) & CFG_STATUS_CAPLIST) == 0)
		ptr = 0;
	else
		ptr = cfg(vp, CFG_CAP_PTR, 1) & 0xfc;
	while (ptr >= 0x40 && guard++ < 48) {
		uint8_t  id   = cfg(vp, ptr, 1);
		uint8_t  type = cfg(vp, ptr + VPCI_CAP_CFG_TYPE, 1);
		uint8_t  bar  = cfg(vp, ptr + VPCI_CAP_BAR, 1);
		uint32_t off  = cfg(vp, ptr + VPCI_CAP_OFFSET, 4);
		uint32_t len  = cfg(vp, ptr + VPCI_CAP_LENGTH, 4);

		if (id == CAP_ID_VENDOR) {
			switch (type) {
			case VIRTIO_PCI_CAP_COMMON_CFG: r = &vp->common; break;
			case VIRTIO_PCI_CAP_NOTIFY_CFG: r = &vp->notify; break;
			case VIRTIO_PCI_CAP_ISR_CFG:    r = &vp->isr;    break;
			case VIRTIO_PCI_CAP_DEVICE_CFG: r = &vp->devcfg; break;
			default:                        r = NULL;        break;
			}
			/* Spec 4.1.4: ignore structures in BARs we cannot use; take
			 * the first usable one of each type. */
			if (r != NULL && r->base == NULL && bar < QPCI_MAX_BAR) {
				volatile uint8_t *va = qpci_map_bar(pci, bar);
				if (va != NULL && (uint64_t)off + len <= pci->bar[bar].len) {
					r->base = va + off;
					r->len = len;
					if (type == VIRTIO_PCI_CAP_NOTIFY_CFG)
						vp->notify_mult = cfg(vp, ptr + VPCI_NOTIFY_CAP_MULT, 4);
				}
			}
		}
		ptr = cfg(vp, ptr + 1, 1) & 0xfc;
	}

	if (vp->common.base == NULL || vp->notify.base == NULL ||
	    vp->isr.base == NULL || vp->devcfg.base == NULL ||
	    vp->common.len < 56 || vp->devcfg.len < 2) {
		printf("%s: missing virtio-pci modern capabilities "
		    "(common %d notify %d isr %d device %d)\n", name,
		    vp->common.base != NULL, vp->notify.base != NULL,
		    vp->isr.base != NULL, vp->devcfg.base != NULL);
		return (ENXIO);
	}
	return (0);
}

/* BAR mappings belong to struct qpci and go away with qpci_close(). */
void
vtpci_fini(struct vtpci *vp)
{
	vp->common.base = vp->notify.base = vp->isr.base = vp->devcfg.base = NULL;
}

static inline uint8_t  rd1(volatile uint8_t *p) { return (*p); }
static inline uint16_t rd2(volatile uint8_t *p) { return (le16toh(*(volatile uint16_t *)p)); }
static inline uint32_t rd4(volatile uint8_t *p) { return (le32toh(*(volatile uint32_t *)p)); }
static inline void wr1(volatile uint8_t *p, uint8_t v)  { *p = v; }
static inline void wr2(volatile uint8_t *p, uint16_t v) { *(volatile uint16_t *)p = htole16(v); }
static inline void wr4(volatile uint8_t *p, uint32_t v) { *(volatile uint32_t *)p = htole32(v); }

#define CR1(o)    rd1(vp->common.base + (o))
#define CR2(o)    rd2(vp->common.base + (o))
#define CR4(o)    rd4(vp->common.base + (o))
#define CW1(o, v) wr1(vp->common.base + (o), (v))
#define CW2(o, v) wr2(vp->common.base + (o), (v))
#define CW4(o, v) wr4(vp->common.base + (o), (v))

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
	return (rd1(vp->isr.base));
}

uint16_t
vtpci_devcfg_read16(struct vtpci *vp, uint32_t off)
{
	return (rd2(vp->devcfg.base + off));
}

/* Bus address of driver memory. No IOMMU/SMMU translation: the guest-physical
 * address is the bus address on the platforms this driver targets (see
 * README "Limits"). */
bus_addr_t
vtpci_dma_addr(void *va)
{
	return ((bus_addr_t)vtophys(va));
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
	if (size > maxsize || (size & (size - 1)) != 0) {
		/* Split virtqueue sizes are powers of 2 and the ring index math
		 * below relies on it. The driver may lower Queue Size: use the
		 * largest power of 2 <= min(size, maxsize). */
		if (size > maxsize)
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
	q->pa = vtpci_dma_addr(q->mem);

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
	if ((uint64_t)noff * vp->notify_mult + 2 > vp->notify.len) {
		vtq_free(q);
		return (ENXIO);
	}
	q->notify = (volatile uint16_t *)(vp->notify.base + (size_t)noff * vp->notify_mult);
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
		*q->notify = htole16(q->index);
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
