# Vigil — build for QNX 8.0 (source qnxsdp-env.sh first) or for the host.
#
#   make                 # QNX x86_64 (QEMU / VMware target)
#   make ARCH=aarch64le  # QNX aarch64 (Raspberry Pi 5)
#   make host            # Linux build of the portable parts (guardian, stubs)
#   make test            # host tests: unit tests, then guardian on fake processes
#   make test-demo       # chaos.sh demo on fake processes, 3 times (2 min)
#   make linux-compare   # the vitals-core loop on Linux, for the jitter comparison
#   make model           # retrain anomaly v2 and rewrite src/anomaly/model.h
#   make test-sensor TARGET=root@<vm-ip>   # driver tests on the QNX target
#   make clean

ARCH    ?= x86_64
CFLAGS  ?= -O2 -Wall -Wextra -std=gnu11
CFLAGS  += -Iinclude
OUT     := build/$(ARCH)
VIGIL_H := $(wildcard include/vigil/*.h)

QNX_BINS  := sensor-rm vitals-core guardian anomaly telemetry
HOST_BINS := guardian anomaly telemetry

ifeq ($(ARCH),aarch64le)
QCC := qcc -Vgcc_ntoaarch64le
else
QCC := qcc -Vgcc_ntox86_64
endif

.PHONY: all host test test-demo test-sensor linux-compare model clean
# Lets each binary depend on the headers next to its main.c.
.SECONDEXPANSION:
all: $(addprefix $(OUT)/,$(QNX_BINS)) $(OUT)/core-probe $(OUT)/event-send $(OUT)/hog

# On-target test client for vitals-core's "vigil/core" server.
$(OUT)/core-probe: tools/core-probe.c src/vitals-core/jitter.h include/vigil/protocol.h | $(OUT)
	$(QCC) $(CFLAGS) -o $@ $<

# On-target test client for telemetry's "vigil/telemetry" server.
$(OUT)/event-send: tools/event-send.c include/vigil/protocol.h | $(OUT)
	$(QCC) $(CFLAGS) -o $@ $<

# CPU hog of chaos.sh, next to it on the target. Portable.
$(OUT)/hog: tools/chaos/hog.c | $(OUT)
	$(QCC) $(CFLAGS) -o $@ $<
build/host/hog: tools/chaos/hog.c | build/host
	$(CC) $(CFLAGS) -pthread -o $@ $<

# On QNX the socket functions and the system log are in their own libraries.
$(OUT)/telemetry: LDLIBS += -lsocket
$(OUT)/guardian: LDLIBS += -lslog2

$(OUT)/%: src/%/main.c $$(wildcard src/%/*.h) $(VIGIL_H) | $(OUT)
	$(QCC) $(CFLAGS) -o $@ $< -lm $(LDLIBS)

host: $(addprefix build/host/,$(HOST_BINS)) build/host/hog

# On the host guardian prints the JSON line telemetry would stream.
build/host/guardian: src/telemetry/json.h

# Same loop, same per-tick work and histogram as vitals-core, on Linux.
linux-compare: build/host/linux-compare
build/host/linux-compare: tools/linux-compare/main.c $(wildcard src/vitals-core/*.h) \
                          include/vigil/protocol.h | build/host
	$(CC) $(CFLAGS) -pthread -o $@ $< -lm

# anomaly v2 (#32): train on synthetic data, write the C header.
model: build/host/anomaly-train
	./build/host/anomaly-train src/anomaly/model.h
build/host/anomaly-train: tools/anomaly-train/main.c $(wildcard src/anomaly/*.h) \
                          include/vigil/protocol.h | build/host
	$(CC) $(CFLAGS) -o $@ $< -lm

build/host/%: src/%/main.c $$(wildcard src/%/*.h) $(VIGIL_H) | build/host
	$(CC) $(CFLAGS) -pthread -o $@ $< -lm

# Host unit tests: every tests/<module>/test_*.c builds to
# build/test/<module>/test_*, one folder per module so names never clash
# (anomaly and vitals-core both have a test_rpeak.c, for example).
TEST_MODULES := sensor-rm anomaly vitals-core telemetry guardian
TESTS := $(foreach m,$(TEST_MODULES),\
           $(patsubst tests/$(m)/%.c,build/test/$(m)/%,$(wildcard tests/$(m)/test_*.c)))

test: $(TESTS) build/host/guardian build/host/hog build/test/guardian/fake
	@for t in $(TESTS); do echo "== $$t"; ./$$t || exit 1; done
	@echo "== tests/guardian/run.sh"
	@sh tests/guardian/run.sh build/host/guardian build/test/guardian/fake \
	    build/host/hog build/test/guardian/run

test-demo: build/host/guardian build/test/guardian/fake build/host/hog
	@sh tests/guardian/demo.sh $^ build/test/guardian/demo 3

define test_rule
build/test/$(1)/%: tests/$(1)/%.c $$$$(wildcard tests/$(1)/*.h src/$(1)/*.h) \
                   $(VIGIL_H) | build/test/$(1)
	$$(CC) $$(CFLAGS) -pthread -o $$@ $$< -lm
endef
$(foreach m,$(TEST_MODULES),$(eval $(call test_rule,$(m))))

# On-target driver tests (cat, /dev/vigil/ctl, devctl latency, parallel
# clients, restart). With TARGET, copies the binaries and the script to
# $(TARGET_DIR) on the target and runs everything over ssh.
TARGET_DIR ?= /tmp/vigil-test
SENSOR_TEST_FILES := $(OUT)/sensor-rm $(OUT)/sensor-test tools/test-sensor.sh

test-sensor: $(OUT)/sensor-rm $(OUT)/sensor-test
ifdef TARGET
	ssh $(TARGET) mkdir -p $(TARGET_DIR)
	scp $(SENSOR_TEST_FILES) $(TARGET):$(TARGET_DIR)/
	ssh $(TARGET) sh $(TARGET_DIR)/test-sensor.sh $(TARGET_DIR)
else
	@echo "Built $(OUT)/sensor-test. Run everything on the target with:"
	@echo "  make test-sensor TARGET=root@<vm-ip>"
	@echo "or copy $(SENSOR_TEST_FILES) there and run: sh test-sensor.sh <dir>"
endif

$(OUT)/sensor-test: tools/sensor-test.c include/vigil/protocol.h | $(OUT)
	$(QCC) $(CFLAGS) -o $@ $<

$(OUT) build/host $(addprefix build/test/,$(TEST_MODULES)):
	mkdir -p $@

clean:
	rm -rf build
