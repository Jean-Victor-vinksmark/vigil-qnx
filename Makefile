# Vigil — build for QNX 8.0 (source qnxsdp-env.sh first) or for the host.
#
#   make                 # QNX x86_64 (QEMU / VMware target)
#   make ARCH=aarch64le  # QNX aarch64 (Raspberry Pi 5)
#   make host            # Linux build of the portable parts (guardian, stubs)
#   make test            # host unit tests (vitals-core timing and clinical logic)
#   make linux-compare   # the vitals-core loop on Linux, for the jitter comparison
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

.PHONY: all host test linux-compare clean
# Lets each binary depend on the headers next to its main.c.
.SECONDEXPANSION:
all: $(addprefix $(OUT)/,$(QNX_BINS)) $(OUT)/core-probe

# On-target test client for vitals-core's "vigil/core" server.
$(OUT)/core-probe: tools/core-probe.c src/vitals-core/jitter.h include/vigil/protocol.h | $(OUT)
	$(QCC) $(CFLAGS) -o $@ $<

$(OUT)/%: src/%/main.c $$(wildcard src/%/*.h) include/vigil/protocol.h | $(OUT)
	$(QCC) $(CFLAGS) -o $@ $< -lm

host: $(addprefix build/host/,$(HOST_BINS))

# Same loop, same per-tick work and histogram as vitals-core, on Linux.
linux-compare: build/host/linux-compare
build/host/linux-compare: tools/linux-compare/main.c $(wildcard src/vitals-core/*.h) \
                          include/vigil/protocol.h | build/host
	$(CC) $(CFLAGS) -pthread -o $@ $< -lm

build/host/%: src/%/main.c include/vigil/protocol.h | build/host
	$(CC) $(CFLAGS) -o $@ $<

# vitals-core: the timing and clinical logic is plain C in src/vitals-core/*.h
# and is checked here on the host (no QNX needed).
CORE_TESTS := $(patsubst tests/vitals-core/%.c,build/test/vitals-core/%,\
                $(wildcard tests/vitals-core/test_*.c))
TESTS += $(CORE_TESTS)

test: $(TESTS)
	@for t in $(TESTS); do echo "== $$t"; ./$$t || exit 1; done

build/test/vitals-core/%: tests/vitals-core/%.c $(wildcard tests/vitals-core/*.h) \
                          $(wildcard src/vitals-core/*.h) include/vigil/protocol.h | build/test/vitals-core
	$(CC) $(CFLAGS) -pthread -o $@ $< -lm

$(OUT) build/host build/test/vitals-core:
	mkdir -p $@

clean:
	rm -rf build
