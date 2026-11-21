# Vigil — build for QNX 8.0 (source qnxsdp-env.sh first) or for the host.
#
#   make                 # QNX x86_64 (QEMU / VMware target)
#   make ARCH=aarch64le  # QNX aarch64 (Raspberry Pi 5)
#   make host            # Linux build of the portable parts (guardian, stubs)
#   make clean

ARCH    ?= x86_64
CFLAGS  ?= -O2 -Wall -Wextra -std=gnu11
CFLAGS  += -Iinclude
OUT     := build/$(ARCH)

QNX_BINS  := sensor-rm vitals-core guardian anomaly telemetry
HOST_BINS := guardian anomaly telemetry

ifeq ($(ARCH),aarch64le)
QCC := qcc -Vgcc_ntoaarch64le
else
QCC := qcc -Vgcc_ntox86_64
endif

.PHONY: all host clean
all: $(addprefix $(OUT)/,$(QNX_BINS))

$(OUT)/%: src/%/main.c include/vigil/protocol.h | $(OUT)
	$(QCC) $(CFLAGS) -o $@ $< -lm

host: $(addprefix build/host/,$(HOST_BINS))

build/host/%: src/%/main.c include/vigil/protocol.h | build/host
	$(CC) $(CFLAGS) -o $@ $<

$(OUT) build/host:
	mkdir -p $@

clean:
	rm -rf build
