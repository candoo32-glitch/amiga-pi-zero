CXX := arm-none-eabi-g++
AR := arm-none-eabi-ar
HOST_CXX ?= c++
CXXOPT ?= -O3

AMIGA_TARGET ?= zero
ifeq ($(AMIGA_TARGET),zero)
AMIGA_CPUFLAGS ?= -mcpu=arm1176jzf-s -marm -mfpu=vfp -mfloat-abi=hard
BUILD_DIR ?= build
else ifeq ($(AMIGA_TARGET),zero2)
AMIGA_CPUFLAGS ?= -mcpu=cortex-a53 -marm -mfpu=neon-fp-armv8 -mfloat-abi=hard
BUILD_DIR ?= build-zero2
else
$(error AMIGA_TARGET must be zero or zero2)
endif
CPPFLAGS += -Iinclude
ifneq ($(AMIGA_DISABLE_JIT),)
CPPFLAGS += -DAMIGA_DISABLE_JIT
endif
CXXFLAGS += $(CXXOPT) -std=gnu++11 -Wall -Wextra -Werror \
	-ffreestanding -fno-exceptions -fno-rtti -fno-threadsafe-statics \
	$(AMIGA_CPUFLAGS)

OBJECTS = $(BUILD_DIR)/adf_image.o $(BUILD_DIR)/memory_bus.o $(BUILD_DIR)/ecs_chipset.o \
	$(BUILD_DIR)/armv6_jit.o $(BUILD_DIR)/m68k_cpu.o \
	$(BUILD_DIR)/machine.o $(BUILD_DIR)/bmp_encoder.o

.PHONY: all clean keyboard-check adf-track-check aga-palette-check aga-scanout-check aga-web-transport-check video-metadata-check move16-model-check movec-model-check jit-accounting-check jit-compile-check copper-wait-check
all: $(BUILD_DIR)/libamiga-core.a

keyboard-check: $(BUILD_DIR)/keyboard-serial-test
	$<

adf-track-check: $(BUILD_DIR)/adf-track-test
	$<

aga-palette-check: $(BUILD_DIR)/aga-palette-test
	$<

aga-scanout-check: $(BUILD_DIR)/aga-scanout-test
	$<

aga-web-transport-check: $(BUILD_DIR)/aga-web-transport-test
	$<

video-metadata-check:
	node tests/video_metadata_test.js pi/index.html

move16-model-check: $(BUILD_DIR)/move16-model-test
	$<

movec-model-check: $(BUILD_DIR)/movec-model-test
	$<

jit-accounting-check: $(BUILD_DIR)/jit-accounting-test
	$<

jit-compile-check: $(BUILD_DIR)/jit-compile-test
	$<

copper-wait-check: $(BUILD_DIR)/copper-wait-skip-test
	$<

$(BUILD_DIR)/keyboard-serial-test: tests/keyboard_serial_test.cpp src/ecs_chipset.cpp src/adf_image.cpp src/memory_bus.cpp include/amiga/ecs_chipset.h | $(BUILD_DIR)
	$(HOST_CXX) -std=c++11 -O2 -Wall -Wextra -Werror -Iinclude $< src/ecs_chipset.cpp src/adf_image.cpp src/memory_bus.cpp -o $@

$(BUILD_DIR)/adf-track-test: tests/adf_track_test.cpp src/adf_image.cpp include/amiga/adf_image.h | $(BUILD_DIR)
	$(HOST_CXX) -std=c++11 -O2 -Wall -Wextra -Werror -Iinclude $< src/adf_image.cpp -o $@

$(BUILD_DIR)/aga-palette-test: tests/aga_palette_test.cpp src/ecs_chipset.cpp src/adf_image.cpp src/memory_bus.cpp include/amiga/ecs_chipset.h | $(BUILD_DIR)
	$(HOST_CXX) -std=c++11 -O2 -Wall -Wextra -Werror -Iinclude $< src/ecs_chipset.cpp src/adf_image.cpp src/memory_bus.cpp -o $@

$(BUILD_DIR)/aga-scanout-test: tests/aga_scanout_test.cpp src/ecs_chipset.cpp src/adf_image.cpp src/memory_bus.cpp include/amiga/ecs_chipset.h | $(BUILD_DIR)
	$(HOST_CXX) -std=c++11 -O2 -Wall -Wextra -Werror -Iinclude $< src/ecs_chipset.cpp src/adf_image.cpp src/memory_bus.cpp -o $@

$(BUILD_DIR)/aga-web-transport-test: tests/aga_web_transport_test.cpp include/amiga/indexed_video.h | $(BUILD_DIR)
	$(HOST_CXX) -std=c++11 -O2 -Wall -Wextra -Werror -Iinclude $< -o $@

$(BUILD_DIR)/move16-model-test: tests/move16_model_test.cpp src/m68k_cpu.cpp src/armv6_jit.cpp src/memory_bus.cpp include/amiga/m68k_cpu.h | $(BUILD_DIR)
	$(HOST_CXX) -std=c++11 -O2 -Wall -Wextra -Werror -Wno-unused-function -Iinclude $< src/m68k_cpu.cpp src/armv6_jit.cpp src/memory_bus.cpp -o $@

$(BUILD_DIR)/movec-model-test: tests/movec_model_test.cpp src/m68k_cpu.cpp src/armv6_jit.cpp src/memory_bus.cpp include/amiga/m68k_cpu.h | $(BUILD_DIR)
	$(HOST_CXX) -std=c++11 -O2 -Wall -Wextra -Werror -Wno-unused-function -Iinclude $< src/m68k_cpu.cpp src/armv6_jit.cpp src/memory_bus.cpp -o $@

$(BUILD_DIR)/jit-accounting-test: tests/jit_accounting_test.cpp src/m68k_cpu.cpp src/armv6_jit.cpp src/memory_bus.cpp include/amiga/m68k_cpu.h | $(BUILD_DIR)
	$(HOST_CXX) -std=c++11 -O2 -Wall -Wextra -Werror -Wno-unused-function -Iinclude $< src/m68k_cpu.cpp src/armv6_jit.cpp src/memory_bus.cpp -o $@

$(BUILD_DIR)/jit-compile-test: tests/jit_compile_test.cpp src/m68k_cpu.cpp src/armv6_jit.cpp src/memory_bus.cpp include/amiga/m68k_cpu.h | $(BUILD_DIR)
	$(HOST_CXX) -std=c++11 -O2 -Wall -Wextra -Werror -Wno-unused-function -DAMIGA_HOST_JIT_TEST -Iinclude $< src/m68k_cpu.cpp src/armv6_jit.cpp src/memory_bus.cpp -o $@

$(BUILD_DIR)/copper-wait-skip-test: tests/copper_wait_skip_test.cpp src/ecs_chipset.cpp src/adf_image.cpp src/memory_bus.cpp include/amiga/ecs_chipset.h | $(BUILD_DIR)
	$(HOST_CXX) -std=c++11 -O2 -Wall -Wextra -Werror -DAMIGA_ECS_TESTING -Iinclude $< src/ecs_chipset.cpp src/adf_image.cpp src/memory_bus.cpp -o $@

$(BUILD_DIR):
	mkdir -p $@

$(BUILD_DIR)/memory_bus.o: src/memory_bus.cpp include/amiga/memory_bus.h | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(BUILD_DIR)/adf_image.o: src/adf_image.cpp include/amiga/adf_image.h | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(BUILD_DIR)/ecs_chipset.o: src/ecs_chipset.cpp include/amiga/ecs_chipset.h include/amiga/memory_bus.h | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(BUILD_DIR)/armv6_jit.o: src/armv6_jit.cpp include/amiga/armv6_jit.h | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(BUILD_DIR)/m68k_cpu.o: src/m68k_cpu.cpp include/amiga/m68k_cpu.h include/amiga/memory_bus.h include/amiga/armv6_jit.h | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(BUILD_DIR)/machine.o: src/machine.cpp include/amiga/machine.h include/amiga/adf_image.h include/amiga/ecs_chipset.h include/amiga/m68k_cpu.h include/amiga/memory_bus.h | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(BUILD_DIR)/bmp_encoder.o: src/bmp_encoder.cpp include/amiga/bmp_encoder.h | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(BUILD_DIR)/libamiga-core.a: $(OBJECTS)
	$(AR) rcs $@ $^

clean:
	rm -rf $(BUILD_DIR)
