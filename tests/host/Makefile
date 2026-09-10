# Host-side tests for the vendored Beetle GPU + picograph shim.

ROOT   := ../..
BEETLE := $(ROOT)/lib/beetle-psx-gpu
SHIM   := $(ROOT)/src/modules/psx/beetle_shim

CC     ?= cc
CFLAGS ?= -O2 -g -Wall

INCLUDES := \
	-I$(SHIM) \
	-I$(BEETLE) \
	-I$(BEETLE)/rhi \
	-I$(BEETLE)/pgxp \
	-I$(BEETLE)/mednafen \
	-I$(BEETLE)/mednafen/psx \
	-I$(BEETLE)/libretro-common/include

GPU_DEPS := $(wildcard $(BEETLE)/mednafen/psx/gpu*.h $(BEETLE)/mednafen/psx/gpu*.c)

OBJS := build/gpu.o build/gpu_polygon_sub.o build/beetle_env.o build/beetle_gpu_smoke.o

all: build/beetle_gpu_smoke build/psx_vram_tier_test build/dtlh201a_flows_test

test: build/beetle_gpu_smoke build/psx_vram_tier_test build/dtlh201a_flows_test
	./build/beetle_gpu_smoke
	./build/psx_vram_tier_test
	./build/dtlh201a_flows_test

# Actual device scheduling/scanout regressions, with simulated hardware.
# The runners freshly compile the production functions and fail on defects.
regressions:
	python3 $(ROOT)/tests/run_psx_protocol_diagnostics.py
	python3 $(ROOT)/tests/run_psx_device_diagnostics.py --build-dir $(ROOT)/build/psx-port/device-diagnostics

build:
	mkdir -p build

build/gpu.o: $(BEETLE)/mednafen/psx/gpu.c $(GPU_DEPS) | build
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

build/gpu_polygon_sub.o: $(BEETLE)/mednafen/psx/gpu_polygon_sub.c | build
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

build/beetle_env.o: $(SHIM)/beetle_env.c | build
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

build/beetle_gpu_smoke.o: beetle_gpu_smoke.c | build
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

build/beetle_gpu_smoke: $(OBJS)
	$(CC) $(CFLAGS) $(OBJS) -o $@ -lm

build/psx_vram_tier.o: $(ROOT)/src/modules/psx/psx_vram_tier.cpp $(ROOT)/src/modules/psx/picograph_vram.h | build
	$(CXX) $(CFLAGS) -DPICOGRAPH_VRAM_TIER_HOST -I$(ROOT)/src -c $< -o $@

build/psx_vram_tier_test.o: psx_vram_tier_test.c $(ROOT)/src/modules/psx/picograph_vram.h | build
	$(CC) $(CFLAGS) -I$(ROOT)/src -c $< -o $@

build/psx_vram_tier_test: build/psx_vram_tier.o build/psx_vram_tier_test.o
	$(CXX) $(CFLAGS) build/psx_vram_tier.o build/psx_vram_tier_test.o -o $@

# The flows test drives the real bridge + Beetle + VRAM tier: this gpu.o is
# built exactly like the target's (accessor macros force-included), so the
# whole VRAM path runs under test too.
build/gpu_tier.o: $(BEETLE)/mednafen/psx/gpu.c $(GPU_DEPS) $(ROOT)/src/modules/psx/picograph_vram.h | build
	$(CC) $(CFLAGS) $(INCLUDES) -DPICOGRAPH_EXTERNAL_VRAM -include $(ROOT)/src/modules/psx/picograph_vram.h -c $< -o $@

build/dtlh201a_flows_test.o: dtlh201a_flows_test.cpp $(ROOT)/src/modules/psx/dtlh201a_bridge.h $(ROOT)/src/modules/psx/picograph_vram.h | build
	$(CXX) $(CFLAGS) $(INCLUDES) -I$(ROOT)/src -c $< -o $@

build/dtlh201a_flows_test: build/dtlh201a_flows_test.o build/gpu_tier.o build/gpu_polygon_sub.o build/beetle_env.o build/psx_vram_tier.o
	$(CXX) $(CFLAGS) $^ -o $@ -lm

clean:
	rm -rf build

.PHONY: all test regressions clean
