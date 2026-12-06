/* SPDX-License-Identifier: Apache-2.0
 *
 * Minimal virtio-pci "modern" transport and split virtqueue for io-sock,
 * written from the VIRTIO 1.4 specification (v1.4-cs01), sections 2.7 and 4.1.
 */
#ifndef VTPCI_H
#define VTPCI_H

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/rman.h>
#include <machine/bus.h>
#include <machine/resource.h>
#include "virtio_can_spec.h"

/* One virtio-pci structure located through a vendor capability. */
struct vtpci_region {
	struct resource *res;
	bus_size_t       off;
	uint32_t         len;
};

struct vtpci {
	device_t            dev;
	struct resource    *bar[PCIR_MAX_BAR_0 + 1];
	int                 bar_rid[PCIR_MAX_BAR_0 + 1];
	int                 bar_type[PCIR_MAX_BAR_0 + 1];
	struct vtpci_region common, notify, isr, devcfg;
	uint32_t            notify_mult;
	uint64_t            features;   /* negotiated */
};

struct vtq {
	uint16_t                        index;
	uint16_t                        size;
	void                           *mem;
	size_t                          memsize;
	bus_addr_t                      pa;
	struct vring_desc              *desc;
	volatile uint16_t              *avail_flags;
	volatile uint16_t              *avail_idx;
	volatile uint16_t              *avail_ring;
	volatile uint16_t              *used_flags;
	volatile uint16_t              *used_idx;
	volatile struct vring_used_elem *used_ring;
	uint16_t                        avail_shadow;   /* next avail idx to publish */
	uint16_t                        last_used;      /* next used idx to consume */
	bus_size_t                      notify_off;     /* in vp->notify.res */
};

int      vtpci_init(struct vtpci *vp, device_t dev);
void     vtpci_fini(struct vtpci *vp);
void     vtpci_reset(struct vtpci *vp);
uint8_t  vtpci_get_status(struct vtpci *vp);
void     vtpci_add_status(struct vtpci *vp, uint8_t bits);
uint64_t vtpci_device_features(struct vtpci *vp);
int      vtpci_negotiate(struct vtpci *vp, uint64_t want);
uint16_t vtpci_num_queues(struct vtpci *vp);
int      vtpci_set_config_vector(struct vtpci *vp, uint16_t vec);
uint8_t  vtpci_read_isr(struct vtpci *vp);
uint16_t vtpci_devcfg_read16(struct vtpci *vp, bus_size_t off);
bus_addr_t vtpci_dma_addr(struct vtpci *vp, void *va, size_t len);

int      vtq_alloc(struct vtpci *vp, struct vtq *q, uint16_t index, uint16_t maxsize, uint16_t vec);
void     vtq_free(struct vtq *q);
void     vtq_push(struct vtq *q, uint16_t head);
void     vtq_publish(struct vtq *q);
void     vtq_kick(struct vtpci *vp, struct vtq *q);
int      vtq_pop_used(struct vtq *q, uint32_t *id, uint32_t *len);

#endif /* VTPCI_H */
