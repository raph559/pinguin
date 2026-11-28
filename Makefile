# Host (AArch64 Linux) build of the native layer. Source ~/.cache/pinguin-native/env.sh first;
# tools/host-toolchain.sh writes it.
MD_SYSROOT ?= $(HOME)/.cache/pinguin-native/sysroot
MD_QEMU ?= $(MD_SYSROOT)/usr/bin/qemu-aarch64-static
MD_LD ?= $(MD_SYSROOT)/usr/lib/llvm-18/bin/ld.lld

BUILD := build/linux
CC := clang --target=aarch64-linux-gnu --sysroot=$(MD_SYSROOT)
LDFLAGS := -fuse-ld=$(MD_LD)
CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-field-initializers -Iinclude -Icore -Ihost -I$(BUILD)
GUEST_CFLAGS := -static-pie -fPIE -nostdlib -ffreestanding -fno-stack-protector -O1

CORE_C := $(wildcard core/*.c)
CORE_S := $(wildcard core/*_linux.S)
LIB_OBJ := $(CORE_C:%.c=$(BUILD)/%.o) $(CORE_S:%.S=$(BUILD)/%.o) $(patsubst %.c,$(BUILD)/%.o,$(wildcard host/host_linux.c))
UNIT_OBJ := $(patsubst %.c,$(BUILD)/%.o,$(wildcard tests/unit/*.c))
GUESTS := $(patsubst tests/guest/%.c,$(BUILD)/guest/%,$(wildcard tests/guest/*.c))

.PHONY: all check guests clean
all: $(BUILD)/mdlinux $(BUILD)/unit guests

$(BUILD)/%.o: %.c $(wildcard core/*.h host/*.h include/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/mdlinux: $(BUILD)/frontend/main_linux.o $(LIB_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ -lpthread

$(BUILD)/unit: $(UNIT_OBJ) $(LIB_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ -lpthread

$(BUILD)/guest/%: tests/guest/%.c
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) $(GUEST_CFLAGS) -o $@ $<

guests: $(GUESTS)

check: $(BUILD)/unit
	$(MD_QEMU) -L $(MD_SYSROOT)/usr/aarch64-linux-gnu $(BUILD)/unit $(T)

clean:
	rm -rf build
