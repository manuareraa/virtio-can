# Build: make qnx (needs qnxsdp-env.sh and SOCKETCAN_DIR) or make linux
SOCKETCAN_DIR ?= ../../third_party/socketcan
CFLAGS_COMMON = -O2 -Wall -Wextra -Werror -std=gnu11
all: qnx linux
qnx: vcantool.qnx-x86_64
linux: vcantool.linux-x86_64
vcantool.qnx-x86_64: vcantool.c
	qcc -Vgcc_ntox86_64 $(CFLAGS_COMMON) -I$(SOCKETCAN_DIR)/lib/can/public -o $@ $< -lsocket
vcantool.linux-x86_64: vcantool.c
	gcc $(CFLAGS_COMMON) -static -o $@ $<
clean:
	rm -f vcantool.qnx-* vcantool.linux-*
.PHONY: all qnx linux clean
