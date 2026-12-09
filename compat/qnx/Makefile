# SPDX-License-Identifier: Apache-2.0
# Build CANopenLinux + CANopenNode (canopend) for QNX 8.0 with their source unchanged, plus the same
# tree for Linux as the tester. The only QNX-specific code is this directory (compat/qnx): the QNX
# build force-includes include/qnx_compat.h and links qnx_compat.c.
#   make CO_SRC=<CANopenLinux checkout> OUT=<build dir> [fetch] [qnx] [linux]
# `make fetch` clones the exact upstream commits the committed results were made with.
CO_SRC ?= $(HOME)/vc-build/vehicle/src/CANopenLinux
OUT ?= $(HOME)/vc-build/vehicle/build
SOCKETCAN_DIR ?= $(HOME)/vc-src/socketcan
HERE := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
CANOPEN = $(CO_SRC)/CANopenNode
SRCS = $(CO_SRC)/CO_driver.c $(CO_SRC)/CO_error.c $(CO_SRC)/CO_epoll_interface.c $(CO_SRC)/CO_storageLinux.c \
  $(CANOPEN)/301/CO_ODinterface.c $(CANOPEN)/301/CO_NMT_Heartbeat.c $(CANOPEN)/301/CO_HBconsumer.c \
  $(CANOPEN)/301/CO_Emergency.c $(CANOPEN)/301/CO_SDOserver.c $(CANOPEN)/301/CO_SDOclient.c \
  $(CANOPEN)/301/CO_TIME.c $(CANOPEN)/301/CO_SYNC.c $(CANOPEN)/301/CO_PDO.c $(CANOPEN)/301/crc16-ccitt.c \
  $(CANOPEN)/301/CO_fifo.c $(CANOPEN)/303/CO_LEDs.c $(CANOPEN)/304/CO_GFC.c $(CANOPEN)/304/CO_SRDO.c \
  $(CANOPEN)/305/CO_LSSslave.c $(CANOPEN)/305/CO_LSSmaster.c $(CANOPEN)/309/CO_gateway_ascii.c \
  $(CANOPEN)/storage/CO_storage.c $(CANOPEN)/extra/CO_trace.c $(CANOPEN)/CANopen.c \
  $(CANOPEN)/example/OD.c $(CO_SRC)/CO_main_basic.c
INC = -I$(CO_SRC) -I$(CANOPEN) -I$(CANOPEN)/example
DEFS = -DCO_CONFIG_DEBUG=0
CO_LINUX_REV = f1348d4
CO_NODE_REV = ef9ac3a
all: qnx linux
fetch:
	test -d $(CO_SRC) || git clone https://github.com/CANopenNode/CANopenLinux.git $(CO_SRC)
	git -C $(CO_SRC) checkout -q $(CO_LINUX_REV)
	git -C $(CO_SRC) submodule update --init -q
	git -C $(CANOPEN) checkout -q $(CO_NODE_REV)
	git -C $(CO_SRC) log -1 --format='CANopenLinux %h'
	git -C $(CANOPEN) log -1 --format='CANopenNode %h'
	git -C $(CO_SRC) status --short --ignore-submodules=none
qnx: $(OUT)/canopend.qnx-x86_64
linux: $(OUT)/canopend.linux-x86_64 $(OUT)/cocomm.linux-x86_64
$(OUT)/canopend.qnx-x86_64: $(SRCS) $(HERE)qnx_compat.c $(wildcard $(HERE)include/*.h $(HERE)include/*/*.h)
	mkdir -p $(OUT)
	qcc -Vgcc_ntox86_64 -O2 -std=gnu11 -D_QNX_SOURCE $(DEFS) -I$(HERE)include -I$(SOCKETCAN_DIR)/lib/can/public \
	  -include qnx_compat.h $(INC) -o $@ $(SRCS) $(HERE)qnx_compat.c -lsocket
$(OUT)/canopend.linux-x86_64: $(SRCS)
	mkdir -p $(OUT)
	gcc -O2 -std=gnu11 $(DEFS) $(INC) -static -o $@ $(SRCS) -lpthread
$(OUT)/cocomm.linux-x86_64: $(wildcard $(CO_SRC)/cocomm/*.c)
	gcc -O2 -std=gnu11 -static -o $@ $^
.PHONY: all fetch qnx linux
