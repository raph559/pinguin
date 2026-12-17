# Host (AArch64 Linux) build of the native layer. Source ~/.cache/pinguin/env.sh first;
# tools/host-toolchain.sh writes it.
PINGUIN_SYSROOT ?= $(HOME)/.cache/pinguin/sysroot
PINGUIN_QEMU ?= $(PINGUIN_SYSROOT)/usr/bin/qemu-aarch64-static
PINGUIN_LD ?= $(PINGUIN_SYSROOT)/usr/lib/llvm-18/bin/ld.lld
PINGUIN_KHR ?= $(HOME)/.cache/pinguin/khr/usr/include

BUILD := build/linux
CC := clang --target=aarch64-linux-gnu --sysroot=$(PINGUIN_SYSROOT)
LDFLAGS := -fuse-ld=$(PINGUIN_LD)
CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-field-initializers -Iinclude -Icore -Ihost -Igl -Ivk -I$(BUILD)
GUEST_CFLAGS := -static-pie -fPIE -nostdlib -ffreestanding -fno-stack-protector -O1

CORE_C := $(wildcard core/*.c)
CORE_S := $(wildcard core/*_linux.S)
LIB_OBJ := $(CORE_C:%.c=$(BUILD)/%.o) $(CORE_S:%.S=$(BUILD)/%.o) $(patsubst %.c,$(BUILD)/%.o,$(wildcard host/host_linux.c))
UNIT_OBJ := $(patsubst %.c,$(BUILD)/%.o,$(wildcard tests/unit/*.c))
GUESTS := $(patsubst tests/guest/%.c,$(BUILD)/guest/%,$(wildcard tests/guest/*.c))
# x86 programs for FEX (tests/x86): freestanding, raw system calls, no x86 libc needed to build them.
X86_GUESTS := $(patsubst tests/x86/%.c,$(BUILD)/x86/%,$(wildcard tests/x86/*.c))
GL_LIBS := $(BUILD)/gl/libGLESv2.so.2 $(BUILD)/gl/libEGL.so.1
VK_FILES := $(BUILD)/vk/libvulkan.so.1 $(BUILD)/vk/vkprobe $(BUILD)/vk/gldepth $(BUILD)/vk/sdlgpu
STEAM_TOOLS := $(BUILD)/steam/renice

.PHONY: all check guests gl vk steam clean
all: $(BUILD)/pinguin-linux $(BUILD)/unit guests gl vk steam $(BUILD)/selftest/subpage $(BUILD)/selftest/pagekeep \
     $(BUILD)/selftest/borrowed $(BUILD)/selftest/jitfork \
     $(BUILD)/selftest/famtest $(BUILD)/selftest/chain-zygote $(BUILD)/selftest/famprot $(BUILD)/selftest/famreuse \
     $(BUILD)/selftest/famcode $(BUILD)/selftest/fampool $(BUILD)/selftest/forkbusy $(BUILD)/selftest/famstats \
     $(BUILD)/selftest/famrender

$(BUILD)/%.o: %.c $(wildcard core/*.h host/*.h include/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/pinguin-linux: $(BUILD)/frontend/main_linux.o $(BUILD)/gl/host_gl.o $(BUILD)/vk/host_vk.o $(LIB_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ -lpthread -ldl

$(BUILD)/runner-lifetime: $(BUILD)/tests/runner_lifetime.o $(LIB_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ -lpthread -ldl

$(BUILD)/runner-session: $(BUILD)/tests/runner_session.o $(LIB_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ -lpthread -ldl

$(BUILD)/translation-index: $(BUILD)/selftest/translation_index.o $(LIB_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ -lpthread -ldl

$(BUILD)/gl/host_gl.o: gl/host_gl.c gl/host_gl.h gl/generated/gl_functions.h include/pinguin.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Igl -c $< -o $@

$(BUILD)/vk/host_vk.o: vk/host_vk.c vk/host_vk.h vk/generated/vk_functions.h include/pinguin.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# The guest Vulkan library that forwards to the host (vk/gen.py writes vk/generated), and a program that checks it.
$(BUILD)/vk/libvulkan.so.1: vk/guest_vulkan.c vk/guest_wsi.c vk/guest_wsi.h vk/guest_debug.c vk/generated/vk_stubs.S \
    vk/generated/vk_functions.h vk/merge_inputs.c vk/merge_inputs.h
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIC -O2 -Wall -Wextra -Werror -Wno-unused-parameter -Wno-fuse-ld-path -I$(PINGUIN_KHR) -Ivk -shared \
	    -Wl,-soname,libvulkan.so.1 -Wl,-Bsymbolic -o $@ vk/guest_vulkan.c vk/guest_wsi.c vk/guest_debug.c vk/merge_inputs.c vk/generated/vk_stubs.S \
	    -ldl -lpthread

# Write protection one 4 KiB page at a time, as FEX uses it (tests/test_native_mm.py).
$(BUILD)/selftest/jitfork: selftest/jitfork.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -pthread -Wall -Wextra -Werror -Wno-unused-parameter -Wno-fuse-ld-path -o $@ $<

# Processes forked without exec, all alive at once, and Garry's Mod's zygote (tests/test_native_family.py).
$(BUILD)/selftest/famtest: selftest/famtest.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -Wall -Wextra -Werror -Wno-fuse-ld-path -o $@ $<

$(BUILD)/selftest/famprot: selftest/famprot.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -Wall -Wextra -Werror -Wno-fuse-ld-path -o $@ $<

$(BUILD)/selftest/famreuse: selftest/famreuse.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -Wall -Wextra -Werror -Wno-fuse-ld-path -o $@ $<

$(BUILD)/selftest/famcode: selftest/famcode.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -Wall -Wextra -Werror -Wno-fuse-ld-path -o $@ $<

$(BUILD)/selftest/famrender: selftest/famrender.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -Wall -Wextra -Werror -Wno-fuse-ld-path -o $@ $<

$(BUILD)/selftest/famstats: selftest/famstats.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -Wall -Wextra -Werror -Wno-fuse-ld-path -o $@ $<

$(BUILD)/selftest/fampool: selftest/fampool.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -Wall -Wextra -Werror -Wno-fuse-ld-path -o $@ $<

# Threads busy in their own code while their process forks (tests/test_native_threads.py).
$(BUILD)/selftest/forkbusy: selftest/forkbusy.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -pthread -Wall -Wextra -Werror -Wno-fuse-ld-path -o $@ $<

$(BUILD)/selftest/chain-zygote: selftest/chain_zygote.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -pthread -Wall -Wextra -Werror -Wno-fuse-ld-path -o $@ $<

$(BUILD)/selftest/borrowed: selftest/borrowed.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -Wall -Wextra -Werror -Wno-unused-parameter -Wno-fuse-ld-path -o $@ $<

$(BUILD)/selftest/subpage: selftest/subpage.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -Wall -Wextra -Werror -Wno-unused-parameter -Wno-fuse-ld-path -o $@ $<

$(BUILD)/selftest/pagekeep: selftest/pagekeep.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -Wall -Wextra -Werror -Wno-fuse-ld-path -o $@ $<

# Says whether OpenGL's depth test works, by reading back what it drew.
$(BUILD)/vk/gldepth: selftest/gldepth.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -pthread -Wall -Wextra -Werror -Wno-fuse-ld-path -o $@ $< -ldl

# Presents frames with SDL3's GPU API on Vulkan (FNA3D's path), SDL3 opened at run time.
$(BUILD)/vk/sdlgpu: selftest/sdlgpu.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -Wall -Wextra -Werror -Wno-fuse-ld-path -o $@ $< -ldl

$(BUILD)/vk/vkprobe: selftest/vkprobe.c $(BUILD)/vk/libvulkan.so.1
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -Wall -Wextra -Werror -Wno-fuse-ld-path -I$(PINGUIN_KHR) -o $@ $< $(BUILD)/vk/libvulkan.so.1

$(BUILD)/vk/vk-orphan: tests/fixtures/vk_orphan.c $(BUILD)/vk/libvulkan.so.1
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -Wall -Wextra -Werror -Wno-fuse-ld-path -I$(PINGUIN_KHR) -o $@ $< $(BUILD)/vk/libvulkan.so.1

$(BUILD)/vk/vk-turn: tests/fixtures/vk_turn.c $(BUILD)/vk/libvulkan.so.1
	$(CC) $(LDFLAGS) -fPIE -pie -O1 -pthread -Wall -Wextra -Werror -Wno-fuse-ld-path -I$(PINGUIN_KHR) -o $@ $< $(BUILD)/vk/libvulkan.so.1

$(BUILD)/vk/vk-limit.so: tests/fixtures/vk_limit.c $(BUILD)/vk/libvulkan.so.1
	$(CC) $(LDFLAGS) -fPIC -shared -Wall -Wextra -Werror -Wno-fuse-ld-path -I$(PINGUIN_KHR) -o $@ $< $(BUILD)/vk/libvulkan.so.1

# The guest GLES/EGL libraries that forward to the host (gl/gen.py writes gl/generated).
$(BUILD)/gl/libGLESv2.so.2: gl/generated/gles_stubs.S
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -shared -nostdlib -Wl,-soname,libGLESv2.so.2 -o $@ $<

$(BUILD)/gl/libEGL.so.1: gl/guest_egl.c gl/generated/egl_stubs.S gl/generated/gl_functions.h
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIC -O2 -Wall -Wextra -Werror -Wno-unused-parameter -Wno-fuse-ld-path -I$(PINGUIN_KHR) -Igl -shared 	    -Wl,-soname,libEGL.so.1 -o $@ gl/guest_egl.c gl/generated/egl_stubs.S -ldl -lpthread

gl: $(GL_LIBS)

vk: $(VK_FILES)

$(BUILD)/tests/unit/test_audio.o: ios/Engine/AudioRing.h ios/Engine/AudioRaw.h

$(BUILD)/unit: $(UNIT_OBJ) $(LIB_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ -lpthread -lm

$(BUILD)/guest/%: tests/guest/%.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $(GUEST_CFLAGS) -o $@ $<

# i386 (names ending in 32) or x86-64, static, entered at _start.
$(BUILD)/x86/%: tests/x86/%.c
	@mkdir -p $(dir $@)
	clang --target=$(if $(filter %32,$*),i386,x86_64)-linux-gnu -O1 -ffreestanding -fno-stack-protector -fno-pic \
		-nostdlib -static --ld-path=$(PINGUIN_LD) -Wl,-e,_start -Wall -Wextra -Werror -Wno-pointer-to-int-cast -o $@ $<

$(BUILD)/steam/renice: steam/renice.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -fPIE -pie -O2 -Wall -Wextra -Werror -Wno-unused-parameter -Wno-fuse-ld-path -o $@ $<

steam: $(STEAM_TOOLS)

guests: $(GUESTS) $(X86_GUESTS)

check: $(BUILD)/unit
	$(PINGUIN_QEMU) -L $(PINGUIN_SYSROOT)/usr/aarch64-linux-gnu $(BUILD)/unit $(T)

clean:
	rm -rf build
