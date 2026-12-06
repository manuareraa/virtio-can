# SPDX-License-Identifier: Apache-2.0
# Build glue for devs-can-virtio.so (io-sock driver). Needs the QNX SDP 8.0
# environment (qnxsdp-env.sh) and the qnx/socketcan public headers.
ifndef QCONFIG
QCONFIG=qconfig.mk
endif
include $(QCONFIG)

define PINFO
PINFO DESCRIPTION=VIRTIO 1.4 CAN device driver for io-sock SocketCAN, virtio-pci modern
endef

# Path to a qnx/socketcan checkout (Apache-2.0). Default: ../../third_party/socketcan
SOCKETCAN_DIR ?= $(HOME)/vc-src/socketcan   # qnx/socketcan checkout (scripts/setup-host.sh)
EXTRA_INCVPATH += $(SOCKETCAN_DIR)/lib/can/public

# pci-server client library (qnxpci.c)
LIBS += pci

INTERFACE_PREFIX="can"

define DRIVER_SPECIFIC_OPTIONS

Each VIRTIO CAN PCI function (1af4:1064, found via pci-server) becomes one
interface (can0, can1, ...).
Loaded with: io-sock -m mods-can.so -d can-virtio
Sysctl: hw.vtcan.debug (0 = quiet, 1 = state changes, 2 = every frame)

endef

include devs/devs.mk
