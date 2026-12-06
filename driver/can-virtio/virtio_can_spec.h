/* SPDX-License-Identifier: Apache-2.0
 *
 * Constants and wire structures for the VIRTIO CAN device and the
 * virtio-pci "modern" transport, written from the OASIS VIRTIO 1.4
 * specification text (tag v1.4-cs01): sections "CAN Device" and
 * "Virtio Over PCI Bus", and "Split Virtqueues". No code was copied from
 * any other implementation. See CLEANROOM.md.
 */
#ifndef VIRTIO_CAN_SPEC_H
#define VIRTIO_CAN_SPEC_H

#include <sys/types.h>

/* ---- Generic virtio (spec 2.1, 6) ---- */
#define VIRTIO_STATUS_ACKNOWLEDGE   1u
#define VIRTIO_STATUS_DRIVER        2u
#define VIRTIO_STATUS_DRIVER_OK     4u
#define VIRTIO_STATUS_FEATURES_OK   8u
#define VIRTIO_STATUS_NEEDS_RESET   64u
#define VIRTIO_STATUS_FAILED        128u

#define VIRTIO_F_VERSION_1          32  /* bit number */

/* ---- virtio-pci modern transport (spec 4.1) ---- */
#define VIRTIO_PCI_VENDOR_ID        0x1af4
#define VIRTIO_PCI_MODERN_BASE      0x1040  /* + device id */
#define VIRTIO_ID_CAN               36

#define VIRTIO_PCI_CAP_COMMON_CFG   1
#define VIRTIO_PCI_CAP_NOTIFY_CFG   2
#define VIRTIO_PCI_CAP_ISR_CFG      3
#define VIRTIO_PCI_CAP_DEVICE_CFG   4

/* struct virtio_pci_cap field offsets (from the capability start) */
#define VPCI_CAP_CFG_TYPE           3
#define VPCI_CAP_BAR                4
#define VPCI_CAP_OFFSET             8
#define VPCI_CAP_LENGTH             12
#define VPCI_NOTIFY_CAP_MULT        16  /* notify_off_multiplier */

/* struct virtio_pci_common_cfg field offsets */
#define VPCI_COMMON_DFSELECT        0   /* le32 device_feature_select */
#define VPCI_COMMON_DF              4   /* le32 device_feature */
#define VPCI_COMMON_GFSELECT        8   /* le32 driver_feature_select */
#define VPCI_COMMON_GF              12  /* le32 driver_feature */
#define VPCI_COMMON_MSIX            16  /* le16 config_msix_vector */
#define VPCI_COMMON_NUMQ            18  /* le16 num_queues */
#define VPCI_COMMON_STATUS          20  /* u8 device_status */
#define VPCI_COMMON_CFGGEN          21  /* u8 config_generation */
#define VPCI_COMMON_Q_SELECT        22  /* le16 queue_select */
#define VPCI_COMMON_Q_SIZE          24  /* le16 queue_size */
#define VPCI_COMMON_Q_MSIX          26  /* le16 queue_msix_vector */
#define VPCI_COMMON_Q_ENABLE        28  /* le16 queue_enable */
#define VPCI_COMMON_Q_NOFF          30  /* le16 queue_notify_off */
#define VPCI_COMMON_Q_DESCLO        32  /* le64 queue_desc */
#define VPCI_COMMON_Q_DESCHI        36
#define VPCI_COMMON_Q_AVAILLO       40  /* le64 queue_driver */
#define VPCI_COMMON_Q_AVAILHI       44
#define VPCI_COMMON_Q_USEDLO        48  /* le64 queue_device */
#define VPCI_COMMON_Q_USEDHI        52

#define VPCI_ISR_QUEUE              0x1
#define VPCI_ISR_CONFIG             0x2
#define VIRTIO_MSI_NO_VECTOR        0xffff

/* ---- Split virtqueue (spec 2.7) ---- */
#define VRING_DESC_F_NEXT           1
#define VRING_DESC_F_WRITE          2
#define VRING_USED_F_NO_NOTIFY      1
#define VRING_AVAIL_F_NO_INTERRUPT  1

struct vring_desc {
	uint64_t addr;
	uint32_t len;
	uint16_t flags;
	uint16_t next;
} __packed;

struct vring_used_elem {
	uint32_t id;
	uint32_t len;
} __packed;

/* avail: le16 flags, le16 idx, le16 ring[N], le16 used_event (2-byte aligned)
 * used:  le16 flags, le16 idx, elem ring[N], le16 avail_event (4-byte aligned)
 * desc:  16-byte aligned. */

/* ---- CAN device (spec 5.21) ---- */
#define VIRTIO_CAN_QUEUE_TX         0
#define VIRTIO_CAN_QUEUE_RX         1
#define VIRTIO_CAN_QUEUE_CTRL       2
#define VIRTIO_CAN_NUM_QUEUES       3

#define VIRTIO_CAN_F_CAN_CLASSIC    0
#define VIRTIO_CAN_F_CAN_FD         1
#define VIRTIO_CAN_F_RTR_FRAMES     2
#define VIRTIO_CAN_F_LATE_TX_ACK    3

#define VIRTIO_CAN_S_CTRL_BUSOFF    (1u << 0)

#define VIRTIO_CAN_RESULT_OK        0
#define VIRTIO_CAN_RESULT_NOT_OK    1

#define VIRTIO_CAN_SET_CTRL_MODE_START  0x0201
#define VIRTIO_CAN_SET_CTRL_MODE_STOP   0x0202

#define VIRTIO_CAN_TX               0x0001
#define VIRTIO_CAN_RX               0x0101

#define VIRTIO_CAN_FLAGS_RTR        0x2000
#define VIRTIO_CAN_FLAGS_FD         0x4000
#define VIRTIO_CAN_FLAGS_EXTENDED   0x8000
#define VIRTIO_CAN_FLAGS_KNOWN      (VIRTIO_CAN_FLAGS_RTR | VIRTIO_CAN_FLAGS_FD | VIRTIO_CAN_FLAGS_EXTENDED)

#define VIRTIO_CAN_MAX_SDU_CLASSIC  8
#define VIRTIO_CAN_MAX_SDU_FD       64

/* Common header of struct virtio_can_tx_out and struct virtio_can_rx. */
struct virtio_can_frame_hdr {
	uint16_t msg_type;
	uint16_t length;
	uint8_t  reserved_classic_dlc;
	uint8_t  padding;
	uint16_t reserved_xl_priority;
	uint32_t flags;
	uint32_t can_id;
} __packed;

/* Header plus the largest SDU we negotiate (CAN FD). The spec only says Rxq
 * buffers must be "at least the size of struct virtio_can_rx", which ends in
 * a flexible array; we always post header + 64 bytes. */
struct virtio_can_frame {
	struct virtio_can_frame_hdr hdr;
	uint8_t sdu[VIRTIO_CAN_MAX_SDU_FD];
} __packed;

struct virtio_can_tx_in      { uint8_t result; } __packed;
struct virtio_can_control_out { uint16_t msg_type; } __packed;
struct virtio_can_control_in  { uint8_t result; } __packed;

_Static_assert(sizeof(struct virtio_can_frame_hdr) == 16, "virtio_can header must be 16 bytes");
_Static_assert(sizeof(struct vring_desc) == 16, "vring_desc must be 16 bytes");

#endif /* VIRTIO_CAN_SPEC_H */
